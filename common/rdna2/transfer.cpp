#include "transfer.h"
#include "rdna2_fast_transfer.h"

#include <array>

namespace rdna2 {
namespace {

// Build the layout LUTs and check the address equations once per linked module.
constexpr FastPattern2D buildFastPattern2D(const Pattern& pat, UINT bpeShift) noexcept {
    FastPattern2D out{};
    out.base = &pat;
    out.bpeShift = bpeShift;
    out.bpe = 1u << bpeShift;
    out.xShift = pat.xCount;
    out.yShift = pat.yCount;
    out.tileW = pat.width();
    out.tileH = pat.height();
    out.xMask = out.tileW - 1u;
    out.yMask = out.tileH - 1u;
    out.tileBytes = out.tileW * out.tileH * out.bpe;
    out.tileBytesShift = out.xShift + out.yShift + bpeShift;
    out.tileBytesMask = out.tileBytes - 1u;

    UINT contigBits = 0u;
    while (contigBits < pat.xCount && pat.xBits[contigBits] == contigBits) {
        ++contigBits;
    }
    out.contigElems = 1u << contigBits;
    out.contigBytes = out.contigElems * out.bpe;

    const UINT maxX = out.tileW <= 256u ? out.tileW : 256u;
    const UINT maxY = out.tileH <= 256u ? out.tileH : 256u;
    for (UINT x = 0u; x < maxX; ++x) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.xCount; ++i) {
            idx |= ((x >> i) & 1u) << pat.xBits[i];
        }
        out.xByte[x] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT y = 0u; y < maxY; ++y) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.yCount; ++i) {
            idx |= ((y >> i) & 1u) << pat.yBits[i];
        }
        out.yByte[y] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT nib = 0u; nib < 4u; ++nib) {
        const UINT shift = nib * 4u;
        for (UINT v = 0u; v < 16u; ++v) {
            const UINT idx = v << shift;
            UINT dx = 0u, dy = 0u;
            pat.decode(idx, dx, dy);
            out.decX[nib][v] = static_cast<uint8_t>(dx);
            out.decY[nib][v] = static_cast<uint8_t>(dy);
        }
    }
    return out;
}

constexpr FastPattern3D buildFastPattern3D(const Pattern3D& pat, UINT bpeShift) noexcept {
    FastPattern3D out{};
    out.base = &pat;
    out.bpeShift = bpeShift;
    out.bpe = 1u << bpeShift;
    out.xShift = pat.xCount;
    out.yShift = pat.yCount;
    out.zShift = pat.zCount;
    out.tileW = pat.width();
    out.tileH = pat.height();
    out.tileD = pat.depth();
    out.xMask = out.tileW - 1u;
    out.yMask = out.tileH - 1u;
    out.zMask = out.tileD - 1u;
    out.tileBytes = pat.elements() * out.bpe;
    out.tileBytesShift = out.xShift + out.yShift + out.zShift + bpeShift;
    out.tileBytesMask = out.tileBytes - 1u;

    UINT contigBits = 0u;
    while (contigBits < pat.xCount && pat.xBits[contigBits] == contigBits) {
        ++contigBits;
    }
    out.contigElems = 1u << contigBits;
    out.contigBytes = out.contigElems * out.bpe;

    const UINT maxX = out.tileW <= 64u ? out.tileW : 64u;
    const UINT maxY = out.tileH <= 32u ? out.tileH : 32u;
    const UINT maxZ = out.tileD <= 32u ? out.tileD : 32u;
    for (UINT x = 0u; x < maxX; ++x) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.xCount; ++i) {
            idx |= ((x >> i) & 1u) << pat.xBits[i];
        }
        out.xByte[x] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT y = 0u; y < maxY; ++y) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.yCount; ++i) {
            idx |= ((y >> i) & 1u) << pat.yBits[i];
        }
        out.yByte[y] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT z = 0u; z < maxZ; ++z) {
        UINT idx = 0u;
        for (UINT i = 0u; i < pat.zCount; ++i) {
            idx |= ((z >> i) & 1u) << pat.zBits[i];
        }
        out.zByte[z] = static_cast<uint16_t>(idx << bpeShift);
    }
    for (UINT nib = 0u; nib < 4u; ++nib) {
        const UINT shift = nib * 4u;
        for (UINT v = 0u; v < 16u; ++v) {
            const UINT idx = v << shift;
            UINT dx = 0u, dy = 0u, dz = 0u;
            pat.decode(idx, dx, dy, dz);
            out.decX[nib][v] = static_cast<uint8_t>(dx);
            out.decY[nib][v] = static_cast<uint8_t>(dy);
            out.decZ[nib][v] = static_cast<uint8_t>(dz);
        }
    }
    return out;
}

template <const Pattern (&Table)[5]>
constexpr std::array<FastPattern2D, 5> buildFastTable2D() noexcept {
    return {
        buildFastPattern2D(Table[0], 0u),
        buildFastPattern2D(Table[1], 1u),
        buildFastPattern2D(Table[2], 2u),
        buildFastPattern2D(Table[3], 3u),
        buildFastPattern2D(Table[4], 4u),
    };
}

template <const Pattern3D (&Table)[5]>
constexpr std::array<FastPattern3D, 5> buildFastTable3D() noexcept {
    return {
        buildFastPattern3D(Table[0], 0u),
        buildFastPattern3D(Table[1], 1u),
        buildFastPattern3D(Table[2], 2u),
        buildFastPattern3D(Table[3], 3u),
        buildFastPattern3D(Table[4], 4u),
    };
}

constexpr auto kFast256B_S = buildFastTable2D<tile256B_S>();
constexpr auto kFast256B_D = buildFastTable2D<tile256B_D>();
constexpr auto kFast4KiB_S = buildFastTable2D<tile4KiB_S>();
constexpr auto kFast4KiB_D = buildFastTable2D<tile4KiB_D>();
constexpr auto kFast64KiB_S = buildFastTable2D<tile64KiB_S>();
constexpr auto kFast64KiB_D = buildFastTable2D<tile64KiB_D>();

constexpr auto kFast256B_3D = buildFastTable3D<tile256B_3D>();
constexpr auto kFast4KiB_3D = buildFastTable3D<tile4KiB_3D>();
constexpr auto kFast64KiB_3D = buildFastTable3D<tile64KiB_3D>();

constexpr bool validateFastTables() noexcept {
    const auto validChunk = [](UINT c) constexpr noexcept {
        return c == 1u || c == 2u || c == 4u || c == 8u || c == 16u || c == 32u;
    };
    for (size_t i = 0u; i < 5u; ++i) {
        const UINT microW2D = kMicroBlock256_2D[i][0];
        const UINT microW3D = kMicroBlock256_3D[i][0];
        if (!validChunk(kFast256B_S[i].contigBytes) || !validChunk(kFast256B_D[i].contigBytes) ||
            !validChunk(kFast4KiB_S[i].contigBytes) || !validChunk(kFast4KiB_D[i].contigBytes) ||
            !validChunk(kFast64KiB_S[i].contigBytes) || !validChunk(kFast64KiB_D[i].contigBytes) ||
            !validChunk(kFast256B_3D[i].contigBytes) || !validChunk(kFast4KiB_3D[i].contigBytes) ||
            !validChunk(kFast64KiB_3D[i].contigBytes)) {
            return false;
        }
        if ((microW2D % kFast256B_S[i].contigElems) != 0u || (microW2D % kFast256B_D[i].contigElems) != 0u ||
            (microW2D % kFast4KiB_S[i].contigElems) != 0u || (microW2D % kFast4KiB_D[i].contigElems) != 0u ||
            (microW2D % kFast64KiB_S[i].contigElems) != 0u || (microW2D % kFast64KiB_D[i].contigElems) != 0u ||
            (microW3D % kFast256B_3D[i].contigElems) != 0u || (microW3D % kFast4KiB_3D[i].contigElems) != 0u ||
            (microW3D % kFast64KiB_3D[i].contigElems) != 0u) {
            return false;
        }
    }
    return true;
}
static_assert(validateFastTables(), "All RDNA2 fast patterns must have valid aligned chunk sizes");

// Exact additive fast patterns only (never resolves XOR/T or metadata-only Z).
constexpr const FastPattern2D* ordinaryFastPattern2D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    if (!isValidElementBytes(bytes)) return nullptr;
    const auto index = static_cast<size_t>(std::countr_zero(bytes));
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S: return &kFast256B_S[index];
    case XG_SWIZZLE_MODE_256B_D: return &kFast256B_D[index];
    case XG_SWIZZLE_MODE_4KB_S: return &kFast4KiB_S[index];
    case XG_SWIZZLE_MODE_4KB_D: return &kFast4KiB_D[index];
    case XG_SWIZZLE_MODE_64KB_S: return &kFast64KiB_S[index];
    case XG_SWIZZLE_MODE_64KB_D: return &kFast64KiB_D[index];
    default: return nullptr;
    }
}

constexpr const FastPattern3D* ordinaryFastPattern3D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    if (!isValidElementBytes(bytes)) return nullptr;
    const auto index = static_cast<size_t>(std::countr_zero(bytes));
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S: return &kFast256B_3D[index];
    case XG_SWIZZLE_MODE_4KB_S: return &kFast4KiB_3D[index];
    case XG_SWIZZLE_MODE_64KB_S: return &kFast64KiB_3D[index];
    default: return nullptr;
    }
}

// Block geometry fast patterns (for XOR/T and explicit metadata-only queries).
// Never use these LUTs for additive addressing unless addressKind == Standard.
constexpr const FastPattern2D* findGeometryFastPattern2D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    return ordinaryFastPattern2D(geometryMode2D(mode), bytes);
}

constexpr const FastPattern3D* findGeometryFastPattern3D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    return ordinaryFastPattern3D(geometryMode3D(mode), bytes);
}

// Compile-time verification of every Gen9 GF(2) XOR equation against its
// canonical block geometry (uniqueness, element alignment, tile bounds, bijection).
constexpr bool verifyAllGen9XorEquations() noexcept {
    constexpr size_t count = sizeof(kGen9XorEquations) / sizeof(kGen9XorEquations[0]);
    for (size_t i = 0u; i < count; ++i) {
        const auto& eq = kGen9XorEquations[i];
        if ((eq.dimension != XG_RESOURCE_DIMENSION_TEXTURE2D &&
             eq.dimension != XG_RESOURCE_DIMENSION_TEXTURE3D) ||
            !isValidElementBytes(eq.bytes)) {
            return false;
        }
        for (size_t j = i + 1u; j < count; ++j) {
            if (kGen9XorEquations[j].dimension == eq.dimension &&
                kGen9XorEquations[j].bytes == eq.bytes &&
                kGen9XorEquations[j].mode == eq.mode) {
                return false;
            }
        }
        const auto mode = static_cast<XG_SWIZZLE_MODE>(eq.mode);
        const UINT bpeShift = static_cast<UINT>(std::countr_zero(eq.bytes));
        UINT xBits = 0u, yBits = 0u, zBits = 0u, tileBytes = 0u;
        if (eq.dimension == XG_RESOURCE_DIMENSION_TEXTURE2D) {
            const auto* fp = findGeometryFastPattern2D(mode, eq.bytes);
            if (!fp) return false;
            xBits = fp->xShift;
            yBits = fp->yShift;
            zBits = 0u;
            tileBytes = fp->tileBytes;
        } else {
            const auto* fp = findGeometryFastPattern3D(mode, eq.bytes);
            if (!fp) return false;
            xBits = fp->xShift;
            yBits = fp->yShift;
            zBits = fp->zShift;
            tileBytes = fp->tileBytes;
        }
        if (tileBytes != 4096u && tileBytes != 65536u) {
            return false;
        }
        const UINT bpeMask = eq.bytes - 1u;
        for (UINT k = 0u; k < 11u; ++k) {
            if (eq.x[k] >= tileBytes || (eq.x[k] & bpeMask) != 0u) return false;
            if (eq.y[k] >= tileBytes || (eq.y[k] & bpeMask) != 0u) return false;
        }
        for (UINT k = 0u; k < 8u; ++k) {
            if (eq.z[k] >= tileBytes || (eq.z[k] & bpeMask) != 0u) return false;
        }
        XorInverse inv{};
        if (!buildXorInverse(eq, bpeShift, xBits, yBits, zBits, inv)) {
            return false;
        }
    }
    return true;
}
static_assert(verifyAllGen9XorEquations(),
              "All Gen9 XOR equations must be unique, aligned, tile-bounded GF(2) bijections");

} // namespace

const FastPattern2D* geometryFastPattern2D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    return findGeometryFastPattern2D(mode, bytes);
}

const FastPattern3D* geometryFastPattern3D(XG_SWIZZLE_MODE mode, UINT bytes) noexcept {
    return findGeometryFastPattern3D(mode, bytes);
}

// Map a Pattern / Pattern3D table pointer to its precomputed FastPattern table.
const FastPattern2D* fastPattern2DForPattern(const Pattern* pat, UINT bytes) noexcept {
    if (!pat || !isValidElementBytes(bytes)) return nullptr;
    const auto index = static_cast<size_t>(std::countr_zero(bytes));
    if (pat == &tile256B_S[index]) return &kFast256B_S[index];
    if (pat == &tile256B_D[index]) return &kFast256B_D[index];
    if (pat == &tile4KiB_S[index]) return &kFast4KiB_S[index];
    if (pat == &tile4KiB_D[index]) return &kFast4KiB_D[index];
    if (pat == &tile64KiB_S[index]) return &kFast64KiB_S[index];
    if (pat == &tile64KiB_D[index]) return &kFast64KiB_D[index];
    return nullptr;
}

const FastPattern3D* fastPattern3DForPattern(const Pattern3D* pat, UINT bytes) noexcept {
    if (!pat || !isValidElementBytes(bytes)) return nullptr;
    const auto index = static_cast<size_t>(std::countr_zero(bytes));
    if (pat == &tile256B_3D[index]) return &kFast256B_3D[index];
    if (pat == &tile4KiB_3D[index]) return &kFast4KiB_3D[index];
    if (pat == &tile64KiB_3D[index]) return &kFast64KiB_3D[index];
    return nullptr;
}

LayoutStatus resolveSwizzlePlan(
    XG_RESOURCE_DIMENSION dimension,
    XG_SWIZZLE_MODE mode,
    UINT bytesPerElement,
    bool allowMetadataOnly,
    SwizzlePlan& out) noexcept
{
    out = {};
    const bool oneDimensional = (dimension == XG_RESOURCE_DIMENSION_TEXTURE1D);
    const bool twoDimensional = (dimension == XG_RESOURCE_DIMENSION_TEXTURE2D);
    const bool volume = (dimension == XG_RESOURCE_DIMENSION_TEXTURE3D);
    if (!oneDimensional && !twoDimensional && !volume) {
        return LayoutStatus::UnsupportedDimension;
    }
    if (!isValidElementBytes(bytesPerElement)) {
        return LayoutStatus::UnsupportedFormat;
    }
    if (mode == XG_SWIZZLE_MODE_LINEAR) {
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Linear;
        out.blockW = kLinearAlignment / bytesPerElement;
        out.blockH = 1u;
        out.blockD = 1u;
        out.baseAlignmentBytes = kLinearAlignment;
        out.tiled = false;
        return LayoutStatus::Ok;
    }
    if (static_cast<UINT>(mode) > static_cast<UINT>(XG_SWIZZLE_MODE_VAR_R_X)) {
        return LayoutStatus::UnsupportedSwizzle;
    }
    if (isZOrderMode(mode) && bytesPerElement == 16u) {
        return LayoutStatus::UnsupportedZSwizzleElementSize;
    }

    if (oneDimensional || twoDimensional) {
        // Gen9 RDNA2 / GDKX 261000 treats tiled TEXTURE1D identically to thin
        // TEXTURE2D (height == 1, y == 0) across verified 2D Standard and XOR
        // swizzles, while keeping 4KB_Z / 64KB_Z metadata-only restricted to 2D.
        if (const auto* fp = ordinaryFastPattern2D(mode, bytesPerElement)) {
            out.mode = mode;
            out.addressKind = SwizzleAddressKind::Standard;
            out.fast2d = fp;
            out.pattern2d = fp->base;
            out.blockW = fp->base->pitchWidth;
            out.blockH = fp->base->pitchHeight;
            out.blockD = 1u;
            out.baseAlignmentBytes = fp->tileBytes;
            out.tiled = true;
            return LayoutStatus::Ok;
        }
        if (const auto* eq = xorEquation(XG_RESOURCE_DIMENSION_TEXTURE2D, bytesPerElement, static_cast<UINT>(mode))) {
            const auto* fp = findGeometryFastPattern2D(mode, bytesPerElement);
            if (!fp) return oneDimensional ? LayoutStatus::Unsupported1DSwizzle : LayoutStatus::UnsupportedSwizzle;
            out.mode = mode;
            out.addressKind = SwizzleAddressKind::Xor;
            out.xorEq = eq;
            out.fast2d = fp;
            out.pattern2d = fp->base;
            out.blockW = fp->base->pitchWidth;
            out.blockH = fp->base->pitchHeight;
            out.blockD = 1u;
            out.baseAlignmentBytes = fp->tileBytes;
            out.tiled = true;
            return LayoutStatus::Ok;
        }
        if (twoDimensional && allowMetadataOnly && (mode == XG_SWIZZLE_MODE_4KB_Z || mode == XG_SWIZZLE_MODE_64KB_Z)) {
            const auto index = static_cast<size_t>(std::countr_zero(bytesPerElement));
            const auto* fp = (mode == XG_SWIZZLE_MODE_4KB_Z) ? &kFast4KiB_S[index] : &kFast64KiB_S[index];
            out.mode = mode;
            out.addressKind = SwizzleAddressKind::Unavailable;
            out.fast2d = fp;
            out.pattern2d = fp->base;
            out.blockW = fp->base->pitchWidth;
            out.blockH = fp->base->pitchHeight;
            out.blockD = 1u;
            out.baseAlignmentBytes = fp->tileBytes;
            out.tiled = true;
            return LayoutStatus::Ok;
        }
        return oneDimensional ? LayoutStatus::Unsupported1DSwizzle : LayoutStatus::UnsupportedSwizzle;
    }

    // Volume (TEXTURE3D).
    if (isThinVolumeMode(mode)) {
        // Gen9 Z_X and R_X volume swizzles are thin: one 2D chain per depth slice.
        const auto* eq = xorEquation(XG_RESOURCE_DIMENSION_TEXTURE2D, bytesPerElement, static_cast<UINT>(mode));
        const auto* fp = findGeometryFastPattern2D(mode, bytesPerElement);
        if (!eq || !fp) return LayoutStatus::UnsupportedSwizzle;
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Xor;
        out.xorEq = eq;
        out.fast2d = fp;
        out.pattern2d = fp->base;
        out.blockW = fp->base->pitchWidth;
        out.blockH = fp->base->pitchHeight;
        out.blockD = 1u;
        out.baseAlignmentBytes = fp->tileBytes;
        out.thinVolume = true;
        out.tiled = true;
        return LayoutStatus::Ok;
    }
    if (const auto* fp3 = ordinaryFastPattern3D(mode, bytesPerElement)) {
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Standard;
        out.fast3d = fp3;
        out.pattern3d = fp3->base;
        out.blockW = fp3->tileW;
        out.blockH = fp3->tileH;
        out.blockD = fp3->tileD;
        out.baseAlignmentBytes = fp3->tileBytes;
        out.tiled = true;
        return LayoutStatus::Ok;
    }
    if (const auto* eq = xorEquation(XG_RESOURCE_DIMENSION_TEXTURE3D, bytesPerElement, static_cast<UINT>(mode))) {
        const auto* fp3 = findGeometryFastPattern3D(mode, bytesPerElement);
        if (!fp3) return LayoutStatus::UnsupportedSwizzle;
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Xor;
        out.xorEq = eq;
        out.fast3d = fp3;
        out.pattern3d = fp3->base;
        out.blockW = fp3->tileW;
        out.blockH = fp3->tileH;
        out.blockD = fp3->tileD;
        out.baseAlignmentBytes = fp3->tileBytes;
        out.tiled = true;
        return LayoutStatus::Ok;
    }
    if (allowMetadataOnly && mode == XG_SWIZZLE_MODE_64KB_D_X) {
        // SDK reports layout metadata with EquationIndex = UINT32_MAX for 3D 64KB_D_X at 8B/16B.
        const auto* fp3 = findGeometryFastPattern3D(mode, bytesPerElement);
        if (!fp3) return LayoutStatus::UnsupportedSwizzle;
        out.mode = mode;
        out.addressKind = SwizzleAddressKind::Unavailable;
        out.fast3d = fp3;
        out.pattern3d = fp3->base;
        out.blockW = fp3->tileW;
        out.blockH = fp3->tileH;
        out.blockD = fp3->tileD;
        out.baseAlignmentBytes = fp3->tileBytes;
        out.tiled = true;
        return LayoutStatus::Ok;
    }
    return LayoutStatus::UnsupportedSwizzle;
}

namespace fast_transfer {
namespace {

constexpr UINT computeXorContigElems(const XorEquation& eq, UINT bpeShift, UINT xShift) noexcept {
    UINT otherBitsMask = 0u;
    for (UINT i = 0u; i < 11u; ++i) otherBitsMask |= eq.y[i];
    for (UINT i = 0u; i < 8u; ++i) otherBitsMask |= eq.z[i];
    UINT contigBits = 0u;
    while (contigBits < xShift) {
        const UINT expectedBit = 1u << (bpeShift + contigBits);
        if (eq.x[contigBits] != expectedBit || (otherBitsMask & expectedBit) != 0u) {
            break;
        }
        bool hitElsewhere = false;
        for (UINT j = 0u; j < 11u; ++j) {
            if (j != contigBits && (eq.x[j] & expectedBit) != 0u) {
                hitElsewhere = true;
                break;
            }
        }
        if (hitElsewhere) break;
        ++contigBits;
    }
    return 1u << contigBits;
}

constexpr FastXorEntry buildFastXorEntry(const XorEquation& eq) noexcept {
    FastXorEntry out{};
    const auto mode = static_cast<XG_SWIZZLE_MODE>(eq.mode);
    const UINT bpeShift = static_cast<UINT>(std::countr_zero(eq.bytes));
    out.bpe = static_cast<uint8_t>(eq.bytes);
    out.bpeShift = static_cast<uint8_t>(bpeShift);
    if (eq.dimension == XG_RESOURCE_DIMENSION_TEXTURE2D) {
        const auto* fp = findGeometryFastPattern2D(mode, eq.bytes);
        out.xShift = static_cast<uint8_t>(fp->xShift);
        out.yShift = static_cast<uint8_t>(fp->yShift);
        out.zShift = 0u;
        out.tileW = fp->tileW;
        out.tileH = fp->tileH;
        out.tileD = 1u;
        out.tileBytes = fp->tileBytes;
        out.tileBytesShift = fp->tileBytesShift;
        out.microXShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_2D[bpeShift][0]));
        out.microYShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_2D[bpeShift][1]));
        out.microZShift = 0u;
        out.micro2d = classifyMicro2D(eq.bytes, eq.x, eq.y);
    } else {
        const auto* fp = findGeometryFastPattern3D(mode, eq.bytes);
        out.xShift = static_cast<uint8_t>(fp->xShift);
        out.yShift = static_cast<uint8_t>(fp->yShift);
        out.zShift = static_cast<uint8_t>(fp->zShift);
        out.tileW = fp->tileW;
        out.tileH = fp->tileH;
        out.tileD = fp->tileD;
        out.tileBytes = fp->tileBytes;
        out.tileBytesShift = fp->tileBytesShift;
        out.microXShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_3D[bpeShift][0]));
        out.microYShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_3D[bpeShift][1]));
        out.microZShift = static_cast<uint8_t>(std::countr_zero(kMicroBlock256_3D[bpeShift][2]));
        out.micro3d = classifyMicro3D(eq.bytes, eq.x, eq.y, eq.z);
    }
    const UINT ce = computeXorContigElems(eq, bpeShift, out.xShift);
    out.contigElems = static_cast<uint8_t>(ce);
    out.contigBytes = static_cast<uint8_t>(ce * eq.bytes);
    for (UINT mx = 0u; mx < out.tileW; ++mx) {
        out.xLocal[mx] = static_cast<uint16_t>(XorEquation::contribution(mx, eq.x, out.xShift));
    }
    for (UINT my = 0u; my < out.tileH; ++my) {
        out.yLocal[my] = static_cast<uint16_t>(XorEquation::contribution(my, eq.y, out.yShift));
    }
    for (UINT mz = 0u; mz < out.tileD; ++mz) {
        out.zLocal[mz] = static_cast<uint16_t>(XorEquation::contribution(mz, eq.z, out.zShift));
    }
    const UINT numMicroX = out.tileW >> out.microXShift;
    const UINT numMicroY = out.tileH >> out.microYShift;
    const UINT numMicroZ = out.tileD >> out.microZShift;
    for (UINT bx = 0u; bx < numMicroX; ++bx) {
        out.microX[bx] = out.xLocal[bx << out.microXShift];
    }
    for (UINT by = 0u; by < numMicroY; ++by) {
        out.microY[by] = out.yLocal[by << out.microYShift];
    }
    for (UINT bz = 0u; bz < numMicroZ; ++bz) {
        out.microZ[bz] = out.zLocal[bz << out.microZShift];
    }
    return out;
}

constexpr size_t kGen9XorCount = sizeof(kGen9XorEquations) / sizeof(kGen9XorEquations[0]);

constexpr std::array<FastXorEntry, kGen9XorCount> buildAllFastXorEntries() noexcept {
    std::array<FastXorEntry, kGen9XorCount> table{};
    for (size_t i = 0u; i < kGen9XorCount; ++i) {
        table[i] = buildFastXorEntry(kGen9XorEquations[i]);
    }
    return table;
}

constexpr auto kFastXorTable = buildAllFastXorEntries();

constexpr const FastXorEntry* fastXorFor(const XorEquation* eq) noexcept {
    if (!eq) return nullptr;
    const ptrdiff_t idx = eq - kGen9XorEquations;
    if (idx < 0 || static_cast<size_t>(idx) >= kGen9XorCount) return nullptr;
    return &kFastXorTable[static_cast<size_t>(idx)];
}

// Compile-time proof that EVERY Gen9 XOR equation and additive 2D/3D pattern
// satisfies the 256-byte atomic micro-tile invariant (low bits strictly < 256,
// high/pipe/bank/slice XOR bits strictly multiples of 256) and that every 2D
// mode maps to a dedicated SSE2 micro-tile kernel.
constexpr bool verifyMicroTileInvariants() noexcept {
    for (size_t i = 0u; i < kGen9XorCount; ++i) {
        const auto& eq = kGen9XorEquations[i];
        const auto& fe = kFastXorTable[i];
        if (eq.dimension == XG_RESOURCE_DIMENSION_TEXTURE2D && fe.micro2d == Micro2DKind::Generic) {
            return false;
        }
        for (UINT b = 0u; b < fe.microXShift; ++b) {
            if (eq.x[b] >= 256u) return false;
        }
        for (UINT b = fe.microXShift; b < 11u; ++b) {
            if ((eq.x[b] & 0xFFu) != 0u) return false;
        }
        for (UINT b = 0u; b < fe.microYShift; ++b) {
            if (eq.y[b] >= 256u) return false;
        }
        for (UINT b = fe.microYShift; b < 11u; ++b) {
            if ((eq.y[b] & 0xFFu) != 0u) return false;
        }
        for (UINT b = 0u; b < fe.microZShift; ++b) {
            if (eq.z[b] >= 256u) return false;
        }
        for (UINT b = fe.microZShift; b < 8u; ++b) {
            if ((eq.z[b] & 0xFFu) != 0u) return false;
        }
    }
    const auto check2DTable = [](const Pattern (&tbl)[5]) constexpr noexcept -> bool {
        for (UINT s = 0u; s < 5u; ++s) {
            if (classifyPattern2D(tbl[s], s) == Micro2DKind::Generic) return false;
            const UINT mx = static_cast<UINT>(std::countr_zero(kMicroBlock256_2D[s][0]));
            const UINT my = static_cast<UINT>(std::countr_zero(kMicroBlock256_2D[s][1]));
            for (UINT b = 0u; b < mx; ++b) {
                if ((tbl[s].xBits[b] + s) >= 8u) return false;
            }
            for (UINT b = mx; b < tbl[s].xCount; ++b) {
                if ((tbl[s].xBits[b] + s) < 8u) return false;
            }
            for (UINT b = 0u; b < my; ++b) {
                if ((tbl[s].yBits[b] + s) >= 8u) return false;
            }
            for (UINT b = my; b < tbl[s].yCount; ++b) {
                if ((tbl[s].yBits[b] + s) < 8u) return false;
            }
        }
        return true;
    };
    return check2DTable(tile256B_S) && check2DTable(tile256B_D) &&
           check2DTable(tile4KiB_S) && check2DTable(tile4KiB_D) &&
           check2DTable(tile64KiB_S) && check2DTable(tile64KiB_D);
}
static_assert(verifyMicroTileInvariants(),
              "All RDNA2 2D/3D swizzle modes must preserve atomic 256-byte micro-tiles");

} // namespace
} // namespace fast_transfer

namespace transfer_detail {

template <bool Into, bool ExpandB4G4R4A4>
__forceinline void copyElement(TiledBytePtr<Into> tiledBase, LinearBytePtr<Into> linearBase,
                               size_t tiledOff, size_t linearOff, UINT srcBpe) noexcept {
    if constexpr (!Into && ExpandB4G4R4A4) {
        uint16_t packed = 0u;
        std::memcpy(&packed, tiledBase + tiledOff, sizeof(packed));
        convertB4G4R4A4ToR8G8B8A8(packed, linearBase + linearOff);
    } else {
        switch (srcBpe) {
        case 1u:  copyFixed<Into, 1u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 2u:  copyFixed<Into, 2u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 4u:  copyFixed<Into, 4u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 8u:  copyFixed<Into, 8u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 16u: copyFixed<Into, 16u>(tiledBase, linearBase, tiledOff, linearOff); break;
        default:
            if constexpr (Into) {
                std::memcpy(tiledBase + tiledOff, linearBase + linearOff, srcBpe);
            } else {
                std::memcpy(linearBase + linearOff, tiledBase + tiledOff, srcBpe);
            }
            break;
        }
    }
}

// Overflow-checked validation of a 2D/3D linear buffer footprint.

// Advance by whole physical slabs; reserve only the active window of the
// last slab so mip chains and guard pages between slabs are never touched.
inline bool validateTiledSpan(size_t count, size_t stride, size_t bytes, size_t capacity) noexcept
{
    return count && bytes && (count == 1u ||
        (stride >= bytes && stride <= (SIZE_MAX - bytes) / (count - 1u))) &&
        (count - 1u) * stride + bytes <= capacity;
}

inline size_t tileRowSpan(UINT width, UINT height, UINT pitch,
                          UINT tileW, UINT tileH, size_t tileBytes,
                          bool tail, UINT tailX, UINT tailY) noexcept
{
    if (tail) return width <= tileW && height <= tileH &&
        tailX <= tileW - width && tailY <= tileH - height ? tileBytes : 0u;
    if (pitch < width || (pitch & (tileW - 1u)) != 0u) return 0u;
    const size_t tilesX = pitch / tileW;
    const size_t tilesY = (static_cast<size_t>(height) + tileH - 1u) / tileH;
    if (tilesX == 0u || tilesY > SIZE_MAX / tilesX || tilesX * tilesY > SIZE_MAX / tileBytes)
        return 0u;
    return tilesX * tilesY * tileBytes;
}

inline bool validPaddedHeight(UINT height, UINT padded, UINT tileHeight) noexcept
{
    return padded == 0u || (padded >= height && (padded & (tileHeight - 1u)) == 0u);
}

inline bool validTransferElements(UINT tiledBytes, UINT linearBytes, bool expand) noexcept
{
    return expand ? tiledBytes == 2u && linearBytes == 4u : tiledBytes == linearBytes;
}

// Additive addressing is separable on X and Y. Evaluate each axis once to
// bound all active elements before touching a compact 2D mip-tail window.
inline bool validateCompactTail(const FastPattern2D& pat, const Tiled2DTransferDesc& d) noexcept
{
    UINT minX = UINT_MAX, maxX = 0u, minY = UINT_MAX, maxY = 0u;
    for (UINT x = 0u; x < d.widthElements; ++x) {
        const UINT offset = pat.xByte[d.tailX + x];
        minX = (std::min)(minX, offset);
        maxX = (std::max)(maxX, offset);
    }
    for (UINT y = 0u; y < d.heightElements; ++y) {
        const UINT offset = pat.yByte[d.tailY + y];
        minY = (std::min)(minY, offset);
        maxY = (std::max)(maxY, offset);
    }
    if (minX + minY < d.tailBaseBytes) return false;
    const size_t span = maxX + maxY - d.tailBaseBytes + pat.bpe;
    return span <= d.tiledSliceLimitBytes &&
        validateTiledSpan(d.depthSlices, d.tiledSliceStrideBytes, span, d.tiledCapacityBytes);
}

template <bool Into, bool Expand, class Offset>
void copyElements(UINT width, UINT height, UINT depth, UINT sourceBytes, UINT linearBytes,
                  size_t rowPitch, size_t slicePitch, TiledBytePtr<Into> tiled,
                  LinearBytePtr<Into> linear, Offset offset) noexcept
{
    for (UINT z = 0u; z < depth; ++z) {
        for (UINT y = 0u; y < height; ++y) {
            const size_t linearRow = size_t(z) * slicePitch + size_t(y) * rowPitch;
            const auto tiledRowOffset = offset(y, z);
            for (UINT x = 0u; x < width; ++x) {
                copyElement<Into, Expand>(tiled, linear, tiledRowOffset(x),
                    linearRow + size_t(x) * linearBytes, sourceBytes);
            }
        }
    }
}

} // namespace transfer_detail

template <bool Into, bool ExpandB4G4R4A4>
bool transferLinearSubresource(
    const LinearTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4), "B4G4R4A4 expansion is only valid when detiling");
    if (!tiledBase || !linearBase) return false;
    if constexpr (ExpandB4G4R4A4) {
        if (d.srcElemBytes != 2u || d.linearElemBytes != 4u) return false;
    } else {
        if (d.srcElemBytes != d.linearElemBytes) return false;
    }
    if (!transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.srcElemBytes, d.tiledRowPitchBytes, d.tiledSliceStrideBytes, d.tiledCapacityBytes) ||
        !transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.linearElemBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }

    const size_t srcRowBytes = static_cast<size_t>(d.widthElements) * d.srcElemBytes;
    if constexpr (!ExpandB4G4R4A4) {
        const bool tightRows = (d.linearRowPitchBytes == srcRowBytes && d.tiledRowPitchBytes == srcRowBytes);
        if (tightRows) {
            const size_t activeSliceBytes = static_cast<size_t>(d.heightElements) * srcRowBytes;
            if (d.depthSlices == 1u ||
                (d.linearSlicePitchBytes == activeSliceBytes &&
                 d.tiledSliceStrideBytes == activeSliceBytes)) {
                const size_t totalBytes = static_cast<size_t>(d.depthSlices) * activeSliceBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase, linearBase, totalBytes);
                } else {
                    std::memcpy(linearBase, tiledBase, totalBytes);
                }
                return true;
            }
            for (UINT z = 0u; z < d.depthSlices; ++z) {
                const size_t tiledOff = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
                const size_t linearOff = static_cast<size_t>(z) * d.linearSlicePitchBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase + tiledOff, linearBase + linearOff, activeSliceBytes);
                } else {
                    std::memcpy(linearBase + linearOff, tiledBase + tiledOff, activeSliceBytes);
                }
            }
            return true;
        }
        for (UINT z = 0u; z < d.depthSlices; ++z) {
            const size_t tiledSlice = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
            const size_t linearSlice = static_cast<size_t>(z) * d.linearSlicePitchBytes;
            for (UINT y = 0u; y < d.heightElements; ++y) {
                const size_t tiledOff = tiledSlice + static_cast<size_t>(y) * d.tiledRowPitchBytes;
                const size_t linearOff = linearSlice + static_cast<size_t>(y) * d.linearRowPitchBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase + tiledOff, linearBase + linearOff, srcRowBytes);
                } else {
                    std::memcpy(linearBase + linearOff, tiledBase + tiledOff, srcRowBytes);
                }
            }
        }
        return true;
    } else {
        for (UINT z = 0u; z < d.depthSlices; ++z) {
            const size_t tiledSlice = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
            const size_t linearSlice = static_cast<size_t>(z) * d.linearSlicePitchBytes;
            for (UINT y = 0u; y < d.heightElements; ++y) {
                const size_t tiledRow = tiledSlice + static_cast<size_t>(y) * d.tiledRowPitchBytes;
                const size_t linearRow = linearSlice + static_cast<size_t>(y) * d.linearRowPitchBytes;
                for (UINT x = 0u; x < d.widthElements; ++x) {
                    transfer_detail::copyElement<false, true>(
                        tiledBase, linearBase,
                        tiledRow + static_cast<size_t>(x) * 2u,
                        linearRow + static_cast<size_t>(x) * 4u, 2u);
                }
            }
        }
        return true;
    }
}

template <bool Into, bool ExpandB4G4R4A4>
bool transferTiled2DSubresource(
    const FastPattern2D& pat,
    const Tiled2DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4));
    using namespace transfer_detail;
    if (!tiledBase || !linearBase || !pat.tileW || !pat.tileH || !pat.tileBytes ||
        !validTransferElements(pat.bpe, d.linearElemBytes, ExpandB4G4R4A4) ||
        !validateLinearSpan(d.widthElements, d.heightElements, d.depthSlices, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }
    const size_t sliceBytes = tileRowSpan(d.widthElements, d.heightElements, d.pitchElements,
        pat.tileW, pat.tileH, pat.tileBytes, d.inMipTail, d.tailX, d.tailY);
    if (!sliceBytes) return false;

    // Tail windows may begin inside the tile and may omit unrelated data.
    // A SIMD kernel based at the whole tile is valid only when all of it is accessible.
    const bool hasFullSlices = d.tailBaseBytes == 0u && sliceBytes <= d.tiledSliceLimitBytes &&
        validateTiledSpan(d.depthSlices, d.tiledSliceStrideBytes, sliceBytes, d.tiledCapacityBytes);
    if (d.inMipTail && !hasFullSlices) {
        if (!validateCompactTail(pat, d)) return false;
    } else if (!hasFullSlices || (!d.inMipTail &&
               !validPaddedHeight(d.heightElements, d.paddedHeightElements, pat.tileH))) {
        return false;
    }

    if constexpr (!ExpandB4G4R4A4) {
        if (hasFullSlices) {
            fast_transfer::transferTiled2DFast<Into>(pat, d, tiledBase, linearBase);
            return true;
        }
    }
    copyElements<Into, ExpandB4G4R4A4>(
        d.widthElements, d.heightElements, d.depthSlices, pat.bpe, d.linearElemBytes,
        d.linearRowPitchBytes, d.linearSlicePitchBytes, tiledBase, linearBase, [&](UINT y, UINT z) {
            const size_t slice = size_t(z) * d.tiledSliceStrideBytes;

            const size_t tilesX = d.pitchElements >> pat.xShift;
            const size_t row = slice + (d.inMipTail ? pat.yByte[d.tailY + y] :
                size_t(y >> pat.yShift) * tilesX * pat.tileBytes + pat.yByte[y & pat.yMask]);
            return [&, row](UINT x) {
                return d.inMipTail ? row + pat.xByte[d.tailX + x] - d.tailBaseBytes :
                    row + size_t(x >> pat.xShift) * pat.tileBytes + pat.xByte[x & pat.xMask];
            };
        });
    return true;
}

template <bool Into, bool ExpandB4G4R4A4>
bool transferTiled3DSubresource(
    const FastPattern3D& pat,
    const Tiled3DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4));
    using namespace transfer_detail;
    if (!tiledBase || !linearBase || !pat.tileW || !pat.tileH || !pat.tileD || !pat.tileBytes ||
        !validTransferElements(pat.bpe, d.linearElemBytes, ExpandB4G4R4A4) ||
        (d.paddedDepth && d.paddedDepth < d.depthSlices) ||
        !validateLinearSpan(d.widthElements, d.heightElements, d.depthSlices, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }
    const size_t slabBytes = tileRowSpan(d.widthElements, d.heightElements, d.pitchElements,
        pat.tileW, pat.tileH, pat.tileBytes, d.inMipTail, d.tailX, d.tailY);
    if ((!d.inMipTail && !validPaddedHeight(d.heightElements, d.paddedHeightElements, pat.tileH)) ||
        slabBytes > d.tiledSlabLimitBytes ||
        !validateTiledSpan(computeTotalSlabs(d.depthSlices, pat.tileD),
            d.tiledSlabStrideBytes, slabBytes, d.tiledCapacityBytes)) {
        return false;
    }

    if constexpr (!ExpandB4G4R4A4) {
        fast_transfer::transferTiled3DFast<Into>(pat, d, tiledBase, linearBase);
    } else {
        copyElements<Into, ExpandB4G4R4A4>(
            d.widthElements, d.heightElements, d.depthSlices, pat.bpe, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, tiledBase, linearBase, [&](UINT y, UINT z) {
                const size_t slab = size_t(z >> pat.zShift) * d.tiledSlabStrideBytes + pat.zByte[z & pat.zMask];
                const size_t tilesX = d.pitchElements >> pat.xShift;
                const size_t row = slab + (d.inMipTail ? pat.yByte[d.tailY + y] :
                    size_t(y >> pat.yShift) * tilesX * pat.tileBytes + pat.yByte[y & pat.yMask]);
                return [&, row](UINT x) {
                    return d.inMipTail ? row + pat.xByte[d.tailX + x] :
                        row + size_t(x >> pat.xShift) * pat.tileBytes + pat.xByte[x & pat.xMask];
                };
            });
    }
    return true;
}

template <bool Into, bool ExpandB4G4R4A4>
bool transferXorSubresource(
    const XorEquation& eq,
    const XorTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4));
    using namespace transfer_detail;
    const auto* fast = fast_transfer::fastXorFor(&eq);
    if (!tiledBase || !linearBase || !fast || fast->bpe != d.srcElemBytes ||
        fast->tileW != d.tileW || fast->tileH != d.tileH || fast->tileD != d.tileD ||
        fast->tileBytes != d.tileBytes ||
        !validTransferElements(d.srcElemBytes, d.linearElemBytes, ExpandB4G4R4A4) ||
        (!d.volume && d.depthSlices != 1u) ||
        !validateLinearSpan(d.widthElements, d.heightElements, d.depthSlices, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }
    const size_t slabBytes = tileRowSpan(d.widthElements, d.heightElements, d.pitchElements,
        d.tileW, d.tileH, d.tileBytes, d.inMipTail, d.tailX, d.tailY);
    if (slabBytes > d.tiledSlabLimitBytes ||
        !validateTiledSpan(computeTotalSlabs(d.depthSlices, d.tileD),
            d.tiledSlabStrideBytes, slabBytes, d.tiledCapacityBytes)) {
        return false;
    }

    if constexpr (!ExpandB4G4R4A4) {
        fast_transfer::transferXorFast<Into>(eq, *fast, d, tiledBase, linearBase);
    } else {
        // Packed B4G4R4A4 expands element-wise. Keep the same exact XOR address
        // (including high coordinate bits) as SIMD, without copying adjacent pixels.
        copyElements<Into, ExpandB4G4R4A4>(
            d.widthElements, d.heightElements, d.depthSlices, d.srcElemBytes, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, tiledBase, linearBase, [&](UINT y, UINT z) {
                const size_t slab = size_t(z >> fast->zShift) * d.tiledSlabStrideBytes;
                const auto row = xorTileRow(eq, fast->xShift, fast->yShift, d.pitchElements >> fast->xShift,
                    d.tileBytes, d.inMipTail, d.tailX, d.tailY, y, d.volume ? z : d.arraySlice);
                return [&, slab, row](UINT x) { return slab + row.tileBase(x) + row.local(eq, x); };
            });
    }
    return true;
}

template bool transferLinearSubresource<true, false>(
    const LinearTransferDesc&, TiledBytePtr<true>, LinearBytePtr<true>) noexcept;

template bool transferLinearSubresource<false, false>(
    const LinearTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferLinearSubresource<false, true>(
    const LinearTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferTiled2DSubresource<true, false>(
    const FastPattern2D&, const Tiled2DTransferDesc&, TiledBytePtr<true>, LinearBytePtr<true>) noexcept;

template bool transferTiled2DSubresource<false, false>(
    const FastPattern2D&, const Tiled2DTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferTiled2DSubresource<false, true>(
    const FastPattern2D&, const Tiled2DTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferTiled3DSubresource<true, false>(
    const FastPattern3D&, const Tiled3DTransferDesc&, TiledBytePtr<true>, LinearBytePtr<true>) noexcept;

template bool transferTiled3DSubresource<false, false>(
    const FastPattern3D&, const Tiled3DTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferTiled3DSubresource<false, true>(
    const FastPattern3D&, const Tiled3DTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferXorSubresource<true, false>(
    const XorEquation&, const XorTransferDesc&, TiledBytePtr<true>, LinearBytePtr<true>) noexcept;

template bool transferXorSubresource<false, false>(
    const XorEquation&, const XorTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferXorSubresource<false, true>(
    const XorEquation&, const XorTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

} // namespace rdna2
