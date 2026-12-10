// RDNA2 texture detiling for standard additive and verified GF(2) modes.
// Both build profiles use the same addressing for XOR, thin/thick volume
// slabs and mip tails. Keep DetileParams in sync with DetileRootConstants.
cbuffer DetileParams : register(b0)
{
    uint g_widthElems;
    uint g_heightElems;
    uint g_dstRowPitch;
    uint g_tilesX;
    uint g_tilesY;
    uint g_inMipTail;
    uint g_srcLimitBytes;
    uint g_dstLimitBytes;
    uint g_depthSlices;
    uint g_dstSlicePitch;
    uint g_elemBytesAndFlags;
    uint g_xCount;
    uint g_yCount;
    uint g_zCount;
    uint g_xBitsPacked;
    uint g_yBitsPacked;
    uint g_zBitsPacked;
    uint g_tailX;
    uint g_tailY;
    uint g_tailBaseBytes;
    uint g_slabStrideBytes;
    uint g_xorArraySlice;
    uint2 g_xorPadding;
    uint4 g_xorMasks[4];
};

ByteAddressBuffer g_src : register(t0);
RWByteAddressBuffer g_dst : register(u0);

uint EncodeBitsBranchless(uint coord, uint packedBits)
{
    uint encoded = 0u;
    [unroll]
    for (uint i = 0u; i < 8u; ++i)
    {
        uint bitPos = (packedBits >> (i * 4u)) & 0xFu;
        encoded |= ((coord >> i) & 1u) << bitPos;
    }
    return encoded;
}

uint XorPair(uint coord, uint masks)
{
    return ((0u - (coord & 1u)) & (masks & 0xFFFFu)) ^
           ((0u - ((coord >> 1u) & 1u)) & (masks >> 16u));
}
uint XorX(uint coord)
{
    return XorPair(coord, g_xorMasks[0].x) ^ XorPair(coord >> 2u, g_xorMasks[0].y) ^
           XorPair(coord >> 4u, g_xorMasks[0].z) ^ XorPair(coord >> 6u, g_xorMasks[0].w) ^
           XorPair(coord >> 8u, g_xorMasks[1].x) ^ XorPair(coord >> 10u, g_xorMasks[1].y);
}
uint XorY(uint coord)
{
    return XorPair(coord, g_xorMasks[1].z) ^ XorPair(coord >> 2u, g_xorMasks[1].w) ^
           XorPair(coord >> 4u, g_xorMasks[2].x) ^ XorPair(coord >> 6u, g_xorMasks[2].y) ^
           XorPair(coord >> 8u, g_xorMasks[2].z) ^ XorPair(coord >> 10u, g_xorMasks[2].w);
}
uint XorZ(uint coord)
{
    return XorPair(coord, g_xorMasks[3].x) ^ XorPair(coord >> 2u, g_xorMasks[3].y) ^
           XorPair(coord >> 4u, g_xorMasks[3].z) ^ XorPair(coord >> 6u, g_xorMasks[3].w);
}

bool ComputeYzBaseElems(
    uint y, uint z, uint is3d, uint isThin3d,
    out uint outYzBaseElems, out uint outYzBits, out uint outTileElems,
    out uint outXc, out uint outSlabBaseBytes)
{
    outXc = min(g_xCount, 8u);
    uint yc = min(g_yCount, 8u);
    uint zc = (is3d != 0u) ? min(g_zCount, 8u) : 0u;
    bool tail = g_inMipTail != 0u;
    bool volume = is3d != 0u || isThin3d != 0u;
    outTileElems = 1u << (outXc + yc + zc);
    outSlabBaseBytes = volume ? ((z >> zc) * g_slabStrideBytes) : 0u;
    outYzBaseElems = tail ? 0u : ((y >> yc) * g_tilesX * outTileElems);
    outYzBits = 0u;
    if ((g_elemBytesAndFlags & 0x800u) != 0u)
    {
        uint addressZ = volume ? z : g_xorArraySlice;
        uint yy = y + (tail ? g_tailY : 0u);
        outYzBits = XorY(yy) ^ XorZ(addressZ);
    }
    else
    {
        uint ly = tail ? (y + g_tailY) : (y & ((1u << yc) - 1u));
        outYzBits = EncodeBitsBranchless(ly, g_yBitsPacked);
        if (is3d != 0u)
            outYzBits |= EncodeBitsBranchless(z & ((1u << zc) - 1u), g_zBitsPacked);
    }
    return tail || (g_tilesX != 0u && (is3d == 0u || g_tilesY != 0u));
}

uint ComputeSrcByteOffsetFromYz(
    uint x, uint yzBaseElems, uint yzBits, uint tileElems,
    uint xc, uint elemBytes, uint slabBaseBytes)
{
    bool tail = g_inMipTail != 0u;
    uint tx = tail ? 0u : (x >> xc);
    uint result = 0xFFFFFFFFu;
    if ((g_elemBytesAndFlags & 0x800u) != 0u)
    {
        uint xx = x + (tail ? g_tailX : 0u);
        uint localBytes = XorX(xx) ^ yzBits;
        if (localBytes < tileElems * elemBytes)
            result = slabBaseBytes + (yzBaseElems + tx * tileElems) * elemBytes + localBytes;
    }
    else
    {
        uint lx = tail ? (x + g_tailX) : (x & ((1u << xc) - 1u));
        uint inTile = EncodeBitsBranchless(lx, g_xBitsPacked) | yzBits;
        uint inSlabBytes = (yzBaseElems + tx * tileElems + inTile) * elemBytes;
        if (inSlabBytes >= g_tailBaseBytes)
            result = slabBaseBytes + (inSlabBytes - g_tailBaseBytes);
    }
    return result;
}

#if defined(DETILE_WAVE32)
[WaveSize(32)]
#endif
[numthreads(8, 4, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    uint y = dtid.y;
    uint z = dtid.z;
    if (y >= g_heightElems || z >= g_depthSlices) return;

    uint elemBytes = g_elemBytesAndFlags & 0xFFu;
    uint is3d = (g_elemBytesAndFlags & 0x100u);
    uint expandB4G4R4A4 = (g_elemBytesAndFlags & 0x200u);
    uint isThin3d = (g_elemBytesAndFlags & 0x400u);
    uint dstRowBase = z * g_dstSlicePitch + y * g_dstRowPitch;
    uint yzBaseElems = 0u, yzBits = 0u, tileElems = 0u, xc = 0u, slabBaseBytes = 0u;
    bool addrValid = ComputeYzBaseElems(y, z, is3d, isThin3d, yzBaseElems, yzBits, tileElems, xc, slabBaseBytes);

    if (expandB4G4R4A4 != 0u)
    {
        uint x = dtid.x;
        if (x >= g_widthElems) return;
        uint dstOff = dstRowBase + x * 4u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 4u)
        {
            uint srcOff = addrValid ? ComputeSrcByteOffsetFromYz(x, yzBaseElems, yzBits, tileElems, xc, 2u, slabBaseBytes) : 0xFFFFFFFFu;
            uint packed = (srcOff <= g_srcLimitBytes && (g_srcLimitBytes - srcOff) >= 2u)
                ? ((g_src.Load(srcOff & ~3u) >> ((srcOff & 2u) * 8u)) & 0xFFFFu) : 0u;
            uint b4 = (packed >> 0u) & 0xFu;
            uint g4 = (packed >> 4u) & 0xFu;
            uint r4 = (packed >> 8u) & 0xFu;
            uint a4 = (packed >> 12u) & 0xFu;
            uint rgba = ((r4 << 4u) | r4)
                      | (((g4 << 4u) | g4) << 8u)
                      | (((b4 << 4u) | b4) << 16u)
                      | (((a4 << 4u) | a4) << 24u);
            g_dst.Store(dstOff, rgba);
        }
    }
    else if (elemBytes == 16u)
    {
        uint x = dtid.x;
        if (x >= g_widthElems) return;
        uint dstOff = dstRowBase + x * 16u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 16u)
        {
            uint srcOff = addrValid ? ComputeSrcByteOffsetFromYz(x, yzBaseElems, yzBits, tileElems, xc, 16u, slabBaseBytes) : 0xFFFFFFFFu;
            uint4 val = (srcOff <= g_srcLimitBytes && (g_srcLimitBytes - srcOff) >= 16u)
                ? g_src.Load4(srcOff) : uint4(0u, 0u, 0u, 0u);
            g_dst.Store4(dstOff, val);
        }
    }
    else if (elemBytes == 8u)
    {
        uint x = dtid.x;
        if (x >= g_widthElems) return;
        uint dstOff = dstRowBase + x * 8u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 8u)
        {
            uint srcOff = addrValid ? ComputeSrcByteOffsetFromYz(x, yzBaseElems, yzBits, tileElems, xc, 8u, slabBaseBytes) : 0xFFFFFFFFu;
            uint2 val = (srcOff <= g_srcLimitBytes && (g_srcLimitBytes - srcOff) >= 8u)
                ? g_src.Load2(srcOff) : uint2(0u, 0u);
            g_dst.Store2(dstOff, val);
        }
    }
    else if (elemBytes == 4u)
    {
        uint x = dtid.x;
        if (x >= g_widthElems) return;
        uint dstOff = dstRowBase + x * 4u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 4u)
        {
            uint srcOff = addrValid ? ComputeSrcByteOffsetFromYz(x, yzBaseElems, yzBits, tileElems, xc, 4u, slabBaseBytes) : 0xFFFFFFFFu;
            uint val = (srcOff <= g_srcLimitBytes && (g_srcLimitBytes - srcOff) >= 4u)
                ? g_src.Load(srcOff) : 0u;
            g_dst.Store(dstOff, val);
        }
    }
    else if (elemBytes == 2u)
    {
        uint wordX = dtid.x;
        uint x0 = wordX * 2u;
        if (x0 >= g_widthElems) return;
        uint dstOff = dstRowBase + wordX * 4u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 4u)
        {
            uint s0 = addrValid ? ComputeSrcByteOffsetFromYz(x0, yzBaseElems, yzBits, tileElems, xc, 2u, slabBaseBytes) : 0xFFFFFFFFu;
            uint aligned0 = s0 & ~3u;
            bool ok0 = (s0 <= g_srcLimitBytes) && ((g_srcLimitBytes - s0) >= 2u);
            uint word0 = ok0 ? g_src.Load(aligned0) : 0u;
            uint v0 = ok0 ? ((word0 >> ((s0 & 2u) * 8u)) & 0xFFFFu) : 0u;
            uint v1 = 0u;
            if (x0 + 1u < g_widthElems && addrValid)
            {
                uint s1 = ComputeSrcByteOffsetFromYz(x0 + 1u, yzBaseElems, yzBits, tileElems, xc, 2u, slabBaseBytes);
                if (s1 <= g_srcLimitBytes && (g_srcLimitBytes - s1) >= 2u)
                {
                    uint aligned1 = s1 & ~3u;
                    uint word1 = (ok0 && aligned1 == aligned0) ? word0 : g_src.Load(aligned1);
                    v1 = (word1 >> ((s1 & 2u) * 8u)) & 0xFFFFu;
                }
            }
            g_dst.Store(dstOff, v0 | (v1 << 16u));
        }
    }
    else if (elemBytes == 1u)
    {
        uint wordX = dtid.x;
        uint x0 = wordX * 4u;
        if (x0 >= g_widthElems) return;
        uint dstOff = dstRowBase + wordX * 4u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 4u)
        {
            uint packed = 0u;
            uint cachedAligned = 0xFFFFFFFFu;
            uint cachedWord = 0u;
            [unroll]
            for (uint k = 0u; k < 4u; ++k)
            {
                if (x0 + k < g_widthElems && addrValid)
                {
                    uint sk = ComputeSrcByteOffsetFromYz(x0 + k, yzBaseElems, yzBits, tileElems, xc, 1u, slabBaseBytes);
                    if (sk < g_srcLimitBytes)
                    {
                        uint aligned = sk & ~3u;
                        if (aligned != cachedAligned) { cachedAligned = aligned; cachedWord = g_src.Load(aligned); }
                        uint bk = (cachedWord >> ((sk & 3u) * 8u)) & 0xFFu;
                        packed |= (bk << (k * 8u));
                    }
                }
            }
            g_dst.Store(dstOff, packed);
        }
    }
}
