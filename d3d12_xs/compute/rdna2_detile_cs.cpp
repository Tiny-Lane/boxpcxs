#include "rdna2_detile_cs.h"
#include "compute_wave32_dxil.h"

#include "../scarlett_fence_wait.h"
#include "../scarlett_vram_budget.h"
#include "../srv_backing/uma_reserved_tile_pool.h"
#include "../translated/translated_runtime_helpers.h"
#include "../uma_upload/uma_subresource_transfer.h"
#include "../uma_upload/uma_texture_transfer_plan.h"

#include <d3d12sdklayers.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwchar>
#include <new>
#include <utility>
#include <vector>

namespace pc_compat {

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT64 AlignUpU64(UINT64 v, UINT64 align) noexcept
{
    return (v + align - 1ull) & ~(align - 1ull);
}

pool_core::PooledBufferRecycler::Config MakeUploadRecyclerConfig() noexcept
{
    pool_core::PooledBufferRecycler::Config cfg{};
    cfg.heapType = D3D12_HEAP_TYPE_UPLOAD;
    cfg.initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
    cfg.resourceFlags = D3D12_RESOURCE_FLAG_NONE;
    cfg.persistentMap = true;
    cfg.policy.maxEntries = 16u;
    cfg.policy.maxTotalBytes = 32ull * 1024ull * 1024ull;
    cfg.policy.maxEntryBytes = 8ull * 1024ull * 1024ull;
    cfg.policy.bucketAlignBytes = 64ull * 1024ull;
    cfg.policy.maxReuseMultiplier = 4u;
    cfg.policy.budgetKind = pool_core::PoolBudgetKind::Staging;
    return cfg;
}

pool_core::PooledBufferRecycler::Config MakeUavRecyclerConfig() noexcept
{
    pool_core::PooledBufferRecycler::Config cfg{};
    cfg.heapType = D3D12_HEAP_TYPE_DEFAULT;
    cfg.initialState = D3D12_RESOURCE_STATE_COMMON;
    cfg.resourceFlags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    cfg.persistentMap = false;
    cfg.policy.maxEntries = 16u;
    cfg.policy.maxTotalBytes = 32ull * 1024ull * 1024ull;
    cfg.policy.maxEntryBytes = 8ull * 1024ull * 1024ull;
    cfg.policy.bucketAlignBytes = 64ull * 1024ull;
    cfg.policy.maxReuseMultiplier = 4u;
    cfg.policy.budgetKind = pool_core::PoolBudgetKind::Internal;
    return cfg;
}

// Clean-room cs_5_0 compute shader for RDNA2 1D/2D/Array/Cube/3D swizzle detiling.
// Matches uma_upload_detail::DetileSubresourceToStaging / rdna2::Pattern::encode and
// rdna2::Pattern3D::encode for additive modes, and rdna2::XorEquation for
// measured GF(2) modes, including mip-tails and 1/2/4/8/16-byte elements.
constexpr char kRdna2DetileHlsl[] = R"hlsl(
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
)hlsl";

constexpr UINT32 kDetileFlag3D = 0x100u;
constexpr UINT32 kDetileFlagExpandB4G4R4A4 = 0x200u;
constexpr UINT32 kDetileFlagThin3D = 0x400u;
constexpr UINT32 kDetileFlagXor = 0x800u;

struct DetileRootConstants {
    UINT32 widthElems = 0u, heightElems = 0u, dstRowPitch = 0u;
    UINT32 tilesX = 0u, tilesY = 0u, inMipTail = 0u;
    UINT32 srcLimitBytes = 0u, dstLimitBytes = 0u;
    UINT32 depthSlices = 1u, dstSlicePitch = 0u;
    UINT32 elemBytesAndFlags = 0u;
    UINT32 xCount = 0u, yCount = 0u, zCount = 0u;
    UINT32 xBitsPacked = 0u, yBitsPacked = 0u, zBitsPacked = 0u;
    UINT32 tailX = 0u, tailY = 0u, tailBaseBytes = 0u;
    UINT32 slabStrideBytes = 0u, xorArraySlice = 0u;
    UINT32 xorPadding[2]{};
    UINT32 xorMasks[16]{};
};
static_assert(sizeof(DetileRootConstants) == 40u * sizeof(UINT32));
static_assert(offsetof(DetileRootConstants, xorMasks) == 24u * sizeof(UINT32));

constexpr UINT kPerMipDetileRootConstantCount = 10u;
constexpr UINT kTailDetileRootConstantOffset = 17u;
constexpr UINT kTailDetileRootConstantCount = 5u;

void SetMipConstants(DetileRootConstants& rc, const ScarlettTextureLayout& layout,
    UINT level, UINT slice, size_t rawBytes, size_t segmentBytes, UINT rowPitch) noexcept
{
    const auto& mip = layout.mips[level];
    const bool thick = layout.pattern3d != nullptr;
    const UINT tileW = thick ? layout.pattern3d->width() : layout.pattern2d->width();
    const UINT tileH = thick ? layout.pattern3d->height() : layout.pattern2d->height();
    const UINT depth = layout.volume ? mip.realDepth : 1u;
    const UINT slicePitch = mip.heightElements * rowPitch;
    rc.widthElems = mip.widthElements;
    rc.heightElems = mip.heightElements;
    rc.dstRowPitch = rowPitch;
    rc.tilesX = mip.inMipTail ? 1u : mip.pitchElements / tileW;
    rc.tilesY = thick ? (mip.inMipTail ? 1u : mip.paddedHeightElements / tileH) : 0u;
    rc.inMipTail = mip.inMipTail ? 1u : 0u;
    rc.srcLimitBytes = static_cast<UINT32>(rawBytes);
    rc.dstLimitBytes = depth * slicePitch;
    rc.depthSlices = depth;
    rc.dstSlicePitch = layout.volume ? slicePitch : 0u;
    rc.tailX = mip.inMipTail ? mip.tailX : 0u;
    rc.tailY = mip.inMipTail ? mip.tailY : 0u;
    rc.tailBaseBytes = (!thick && mip.inMipTail) ? static_cast<UINT32>(mip.offsetBytes) : 0u;
    rc.slabStrideBytes = layout.volume ? static_cast<UINT32>(segmentBytes) : 0u;
    rc.xorArraySlice = (layout.xorEquation && !layout.volume) ? slice : 0u;
}

void DispatchDetileMip(ID3D12GraphicsCommandList& list, const DetileRootConstants& rc) noexcept
{
    UINT threadsX = rc.widthElems;
    if (!(rc.elemBytesAndFlags & kDetileFlagExpandB4G4R4A4)) {
        const UINT elemBytes = rc.elemBytesAndFlags & 0xFFu;
        if (elemBytes == 2u) threadsX = (threadsX + 1u) >> 1u;
        else if (elemBytes == 1u) threadsX = (threadsX + 3u) >> 2u;
    }
    list.Dispatch((threadsX + 7u) >> 3u, (rc.heightElems + 3u) >> 2u, rc.depthSlices);
}

struct CachedBlob {
    HRESULT status = E_FAIL;
    std::vector<uint8_t> bytes;
};

const CachedBlob& GetCompiledDetileBytecode() noexcept
{
    static const CachedBlob kCached = []() noexcept -> CachedBlob {
        CachedBlob out{};
        constexpr UINT kFlags =
            D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS;
        out.status = translated_detail::CompileOrLoadCachedDxbc(
            "rdna2_detile_cs50", kRdna2DetileHlsl, sizeof(kRdna2DetileHlsl) - 1u,
            "main", "cs_5_0", kFlags, nullptr, out.bytes) ? S_OK : E_FAIL;
        return out;
    }();
    return kCached;
}

const CachedBlob& GetSerializedDetileRootSignature() noexcept
{
    static const CachedBlob kCached = []() noexcept -> CachedBlob {
        CachedBlob out{};
        const auto& serializer = translated_detail::GetSystemD3D12Serialize();
        if (FAILED(serializer.status) || !serializer.serializeV1) {
            out.status = FAILED(serializer.status) ? serializer.status : E_FAIL;
            return out;
        }
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0u, 0u, static_cast<UINT>(sizeof(DetileRootConstants) / sizeof(UINT32))};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        const D3D12_ROOT_SIGNATURE_DESC rsDesc{ARRAYSIZE(params), params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> rsBlob, rsErr;
        const HRESULT hr = serializer.serializeV1(
            &rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, rsBlob.GetAddressOf(), rsErr.GetAddressOf());
        if (FAILED(hr) || !rsBlob || rsBlob->GetBufferSize() == 0u) {
            out.status = FAILED(hr) ? hr : E_FAIL;
            return out;
        }
        try {
            const auto* p = static_cast<const uint8_t*>(rsBlob->GetBufferPointer());
            out.bytes.assign(p, p + rsBlob->GetBufferSize());
            out.status = S_OK;
        } catch (...) {
            out.status = E_OUTOFMEMORY;
        }
        return out;
    }();
    return kCached;
}

bool QueryDetileDeviceWave32Sm66(ID3D12Device* device) noexcept
{
    if (!device) return false;
    ComPtr<ID3D12InfoQueue> infoQueue;
    bool filterPushed = false;
    D3D12_MESSAGE_ID suppressId = static_cast<D3D12_MESSAGE_ID>(989);
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(infoQueue.GetAddressOf()))) && infoQueue) {
        D3D12_INFO_QUEUE_FILTER filter{};
        filter.DenyList.NumIDs = 1u;
        filter.DenyList.pIDList = &suppressId;
        filterPushed = SUCCEEDED(infoQueue->PushStorageFilter(&filter));
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1{};
    const bool ok =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
        static_cast<UINT>(sm.HighestShaderModel) >= static_cast<UINT>(D3D_SHADER_MODEL_6_6) &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1))) &&
        opts1.WaveOps != FALSE && opts1.WaveLaneCountMin <= 32u && opts1.WaveLaneCountMax >= 32u;
    if (filterPushed && infoQueue) infoQueue->PopStorageFilter();
    return ok;
}

HRESULT CreateDetileComputePso(ID3D12Device* dev, ID3D12RootSignature* rs,
    const void* code, size_t len, ComPtr<ID3D12PipelineState>& outPso) noexcept
{
    outPso.Reset();
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs;
    desc.CS = {code, len};
    const HRESULT hr = dev->CreateComputePipelineState(&desc, IID_PPV_ARGS(outPso.GetAddressOf()));
    return (SUCCEEDED(hr) && outPso) ? S_OK : (FAILED(hr) ? hr : E_FAIL);
}

bool PackPatternAxis(const UINT (&bits)[8], UINT count, UINT32& outPacked) noexcept
{
    if (count > 8u) return false;
    UINT32 packed = 0u;
    for (UINT i = 0u; i < count; ++i) {
        if (bits[i] >= 16u) return false;
        packed |= (bits[i] & 0xFu) << (i * 4u);
    }
    outPacked = packed;
    return true;
}

bool IsComputeCompatibleState(D3D12_RESOURCE_STATES state) noexcept
{
    constexpr D3D12_RESOURCE_STATES kPixelOnly =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_RENDER_TARGET |
        D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ |
        D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
        D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_RESOLVE_DEST |
        D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    return (state & kPixelOnly) == 0;
}

D3D12_RESOURCE_BARRIER MakeTransitionBarrier(ID3D12Resource* res, UINT sub,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {res, sub, before, after};
    return b;
}

void JoinOrDetachThread(std::thread& t) noexcept
{
    if (!t.joinable()) return;
    try { t.join(); } catch (...) { if (t.joinable()) { try { t.detach(); } catch (...) {} } }
}

struct SubresourceDetileSpan {
    UINT subresource = 0u, level = 0u, slice = 0u;
    size_t umaOffsetBytes = 0u, umaReadBytes = 0u;
    UINT64 uploadSliceOffset = 0ull;
    ScarlettSubresourceStorage storage{};
    bool duplicateUpload = false;
};

bool BuildDetileUploadSpans(
    const ScarlettTextureLayout& layout, UINT nativeMips, UINT firstSub, UINT count,
    const void* cpuSrc, bool skipRangeValidation,
    const Rdna2DetileCs::BakedUploadInput* baked,
    SubresourceDetileSpan* outSpans, UINT64& outPackedBytes, UINT64& outRawBytes,
    Rdna2DetileCs::DetileRejectReason& outReject, HRESULT& outHr) noexcept
{
    outPackedBytes = 0ull;
    outRawBytes = 0ull;
    outReject = Rdna2DetileCs::DetileRejectReason::Supported;
    outHr = S_OK;
    const UINT_PTR srcBase = reinterpret_cast<UINT_PTR>(cpuSrc);
    for (UINT i = 0u; i < count; ++i) {
        const UINT sub = firstSub + i;
        const UINT level = sub % nativeMips;
        const UINT slice = layout.volume ? 0u : (sub / nativeMips);
        const auto& mip = layout.mips[level];
        const size_t umaOff = mip.offsetBytes + static_cast<size_t>(slice) * layout.arrayStrideBytes;
        const auto storage = layout.SubresourceStorage(mip);
        const size_t umaBytes = storage.PackedBytes();
        if (!umaBytes || !storage.SpanBytes()) {
            outReject = Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
            outHr = DXGI_ERROR_UNSUPPORTED;
            return false;
        }
        bool reused = false;
        UINT64 sliceOff = AlignUpU64(outPackedBytes, 256ull);
        const UINT64 sliceAligned = AlignUpU64(static_cast<UINT64>(umaBytes), 256ull);
        if (!baked) {
            for (UINT prev = 0u; prev < i; ++prev) {
                const auto& e = outSpans[prev];
                if (e.umaOffsetBytes == umaOff && e.umaReadBytes == umaBytes &&
                    e.storage.count == storage.count &&
                    e.storage.segmentBytes == storage.segmentBytes &&
                    e.storage.strideBytes == storage.strideBytes) {
                    reused = true;
                    sliceOff = e.uploadSliceOffset;
                    break;
                }
            }
        }
        if (!reused && (sliceAligned > Rdna2DetileCs::kMaxSingleDetileBytes ||
                        sliceOff > Rdna2DetileCs::kMaxSingleDetileBytes - sliceAligned)) {
            outReject = Rdna2DetileCs::DetileRejectReason::ExceedsMaxBytes;
            outHr = DXGI_ERROR_UNSUPPORTED;
            return false;
        }
        SubresourceDetileSpan span{sub, level, slice, umaOff, umaBytes, sliceOff, storage, reused};
        if (baked) {
            const UINT64 bOff = baked->subresourceOffsets[i];
            const UINT64 bBytes = (static_cast<UINT64>(umaBytes) + 3ull) & ~3ull;
            if (baked->firstSubresource != firstSub || baked->subresourceCount != count ||
                baked->subresourceRawBytes[i] != umaBytes || (bOff & 3ull) ||
                bOff > baked->totalPackedBytes || bBytes > baked->totalPackedBytes - bOff ||
                bOff > UINT64_MAX - baked->gpuBase || ((baked->gpuBase + bOff) & 3ull)) {
                outReject = Rdna2DetileCs::DetileRejectReason::UnreadableOrError;
                outHr = E_INVALIDARG;
                return false;
            }
            span.uploadSliceOffset = bOff;
        } else if (!reused) {
            if (umaOff > UINTPTR_MAX - srcBase ||
                !uma_upload_detail::VisitStorageSegments(storage, srcBase + umaOff,
                    [&](uintptr_t va, size_t, size_t bytes) noexcept {
                        return skipRangeValidation || uma_upload::FastIsUmaRangeReadableZeroExcept(va, bytes);
                    })) {
                outReject = Rdna2DetileCs::DetileRejectReason::UnreadableOrError;
                outHr = HRESULT_FROM_WIN32(ERROR_NOACCESS);
                return false;
            }
        }
        outSpans[i] = span;
        if (!reused) {
            outPackedBytes = sliceOff + sliceAligned;
            outRawBytes += umaBytes;
        }
    }
    return true;
}

bool CopyDetileSpansToUpload(const void* cpuSrc, bool skipRangeValidation,
    const SubresourceDetileSpan* spans, UINT count, std::byte* dstBase) noexcept
{
    const UINT_PTR srcBase = reinterpret_cast<UINT_PTR>(cpuSrc);
    for (UINT i = 0u; i < count; ++i) {
        if (spans[i].duplicateUpload) continue;
        if (spans[i].umaOffsetBytes > UINTPTR_MAX - srcBase ||
            !uma_upload_detail::CopyPackedSubresource(spans[i].storage,
                reinterpret_cast<const std::byte*>(srcBase + spans[i].umaOffsetBytes),
                dstBase + spans[i].uploadSliceOffset, skipRangeValidation)) {
            return false;
        }
        // ByteAddressBuffer::Load requires a full final DWORD even for 1B/2B elements.
        const size_t tailRem = spans[i].umaReadBytes & 3u;
        if (tailRem) std::memset(dstBase + spans[i].uploadSliceOffset + spans[i].umaReadBytes, 0, 4u - tailRem);
    }
    return true;
}

void UnmapIfDedicatedUpload(pool_core::PooledBufferRecycler::AcquiredBuffer& buf, UINT64 writtenBytes) noexcept
{
    if (!buf.pooled && buf.resource && buf.mapped) {
        const D3D12_RANGE written{0u, static_cast<SIZE_T>(writtenBytes)};
        buf.resource->Unmap(0u, &written);
        buf.mapped = nullptr;
    }
}

Rdna2DetileCs::DetileRejectReason ValidateDetileRequest(
    D3D12_COMMAND_LIST_TYPE listType, ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc, const ScarlettTextureLayout& layout,
    UINT firstSub, UINT subCount, UINT64 minBytesThreshold,
    const D3D12_RESOURCE_DESC& nativeDesc,
    UINT32* outX, UINT32* outY, UINT32* outZ) noexcept
{
    using R = Rdna2DetileCs::DetileRejectReason;
    if (outX) *outX = 0u;
    if (outY) *outY = 0u;
    if (outZ) *outZ = 0u;
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return R::ListType;
    }
    if ((!layout.pattern2d && !layout.pattern3d) || (!layout.volume && !layout.pattern2d)) {
        return R::VolumeOrLinear;
    }
    const UINT elemBytes = layout.format.bytes;
    if (elemBytes != 1u && elemBytes != 2u && elemBytes != 4u && elemBytes != 8u && elemBytes != 16u) {
        return R::FormatOrDesc;
    }
    const bool isThick3d = (layout.volume && layout.pattern3d != nullptr);
    UINT32 xP = 0u, yP = 0u, zP = 0u;
    const bool patOk = isThick3d
        ? (PackPatternAxis(layout.pattern3d->xBits, layout.pattern3d->xCount, xP) &&
           PackPatternAxis(layout.pattern3d->yBits, layout.pattern3d->yCount, yP) &&
           PackPatternAxis(layout.pattern3d->zBits, layout.pattern3d->zCount, zP))
        : (layout.pattern2d &&
           PackPatternAxis(layout.pattern2d->xBits, layout.pattern2d->xCount, xP) &&
           PackPatternAxis(layout.pattern2d->yBits, layout.pattern2d->yCount, yP));
    if (!patOk) return R::FormatOrDesc;

    uma_upload_detail::TextureTransferValidation descVal{};
    if (FAILED(uma_upload_detail::ValidateTextureTransferDescs(
            destTexture, nativeDesc, scarlettDesc, true, true, descVal))) {
        return R::FormatOrDesc;
    }
    UINT nativeMips = 0u, nativeSlices = 0u, totalSubs = 0u, count = 0u;
    if (FAILED(uma_upload_detail::NormalizeTextureSubresourceRange(
            layout, nativeDesc, firstSub, subCount, nativeMips, nativeSlices, totalSubs, count))) {
        return R::SubresourceRange;
    }
    const UINT tileW = isThick3d ? layout.pattern3d->width() : layout.pattern2d->width();
    const UINT tileH = isThick3d ? layout.pattern3d->height() : layout.pattern2d->height();
    UINT64 totalSwizzled = 0ull;
    for (UINT i = 0u; i < count; ++i) {
        const UINT sub = firstSub + i;
        const UINT level = sub % nativeMips;
        const UINT slice = layout.volume ? 0u : (sub / nativeMips);
        if (level >= layout.mipLevels || level >= std::size(layout.mips) || slice >= layout.slices) {
            return R::SubresourceRange;
        }
        const auto& mip = layout.mips[level];
        if (!mip.slice2DSizeBytes || !mip.widthElements || !mip.heightElements) return R::SubresourceRange;
        if (mip.inMipTail) {
            if (mip.widthElements > tileW || mip.heightElements > tileH ||
                mip.tailX > tileW - mip.widthElements || mip.tailY > tileH - mip.heightElements) {
                return R::FormatOrDesc;
            }
        } else if (mip.pitchElements < tileW || (mip.pitchElements % tileW) != 0u) {
            return R::FormatOrDesc;
        }
        UINT64 subBytes = 0ull;
        if (isThick3d) {
            const UINT tileD = layout.pattern3d->depth();
            if (!mip.realDepth || mip.paddedDepth < mip.realDepth ||
                mip.paddedDepth < tileD || (mip.paddedDepth % tileD) != 0u) {
                return R::FormatOrDesc;
            }
            const UINT64 slabs = static_cast<UINT64>((mip.realDepth + tileD - 1u) / tileD);
            if (mip.inMipTail) {
                if (!layout.baseAlignmentBytes) return R::FormatOrDesc;
                subBytes = static_cast<UINT64>(layout.baseAlignmentBytes) * slabs;
            } else {
                if (mip.paddedHeightElements < tileH || (mip.paddedHeightElements % tileH) != 0u) return R::FormatOrDesc;
                subBytes = static_cast<UINT64>(mip.slice2DSizeBytes) * tileD * slabs;
            }
        } else {
            const UINT64 slices3d = layout.volume ? static_cast<UINT64>(mip.realDepth) : 1ull;
            if (!slices3d) return R::FormatOrDesc;
            subBytes = static_cast<UINT64>(mip.slice2DSizeBytes) * slices3d;
        }
        if (!subBytes || subBytes > Rdna2DetileCs::kMaxSingleDetileBytes || subBytes > UINT32_MAX ||
            totalSwizzled > Rdna2DetileCs::kMaxSingleDetileBytes - subBytes) {
            return R::ExceedsMaxBytes;
        }
        totalSwizzled += subBytes;
    }
    if (outX) *outX = xP;
    if (outY) *outY = yP;
    if (outZ) *outZ = zP;
    return (totalSwizzled >= minBytesThreshold) ? R::Supported : R::BelowThreshold;
}

void FailDetileRequests(const Rdna2DetileCs::DetileUploadRequest* reqs, size_t n,
    Rdna2DetileCs::DetileRejectReason reason, HRESULT hr, HRESULT* outResults) noexcept
{
    for (size_t i = 0u; i < n; ++i) {
        if (reqs[i].outRejectReason) *reqs[i].outRejectReason = reason;
        if (outResults) outResults[i] = hr;
    }
}

void ReportDetileItemFailure(const Rdna2DetileCs::DetileUploadRequest* reqs, size_t idx,
    Rdna2DetileCs::DetileRejectReason reason, HRESULT hr, HRESULT* outResults,
    size_t reqCount = 0u, HRESULT* singleHr = nullptr) noexcept
{
    if (reqs[idx].outRejectReason) *reqs[idx].outRejectReason = reason;
    if (outResults) outResults[idx] = hr;
    if (singleHr && reqCount == 1u) *singleHr = hr;
}

} // namespace

// ---------------------------------------------------------------------------
// Rdna2DetileCs::SharedDevicePsoEntry
// ---------------------------------------------------------------------------

struct Rdna2DetileCs::SharedDevicePsoEntry {
    std::mutex mutex;
    std::condition_variable cv;
    bool completed = false;
    bool building = false;
    bool usedWave32 = false;
    HRESULT status = E_PENDING;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pipelineState;
    ComPtr<ID3D12PipelineState> extendedPipelineState;

    static std::shared_ptr<SharedDevicePsoEntry> AcquireOrCreate(ID3D12Device* dev, bool& outIsBuilder) noexcept
    {
        outIsBuilder = false;
        if (!dev) return nullptr;
        static std::mutex s_regMutex;
        static std::vector<std::pair<ID3D12Device*, std::weak_ptr<SharedDevicePsoEntry>>> s_reg;
        std::lock_guard<std::mutex> lock(s_regMutex);
        s_reg.erase(std::remove_if(s_reg.begin(), s_reg.end(),
            [](const auto& kv) noexcept { return kv.second.expired(); }), s_reg.end());
        for (auto& kv : s_reg) {
            if (kv.first == dev) {
                if (auto existing = kv.second.lock()) {
                    std::lock_guard<std::mutex> elock(existing->mutex);
                    if (existing->completed && FAILED(existing->status) && !existing->building) {
                        existing->completed = false;
                        existing->building = true;
                        existing->status = E_PENDING;
                        outIsBuilder = true;
                    }
                    return existing;
                }
            }
        }
        try {
            auto created = std::make_shared<SharedDevicePsoEntry>();
            created->device = dev;
            created->building = true;
            s_reg.emplace_back(dev, created);
            outIsBuilder = true;
            return created;
        } catch (...) {
            return nullptr;
        }
    }

    bool IsCompleted() noexcept { std::lock_guard<std::mutex> l(mutex); return completed; }
    HRESULT Wait() noexcept
    {
        std::unique_lock<std::mutex> l(mutex);
        cv.wait(l, [this]() noexcept { return completed; });
        return status;
    }
    void FailBuild(HRESULT hr) noexcept
    {
        { std::lock_guard<std::mutex> l(mutex); status = FAILED(hr) ? hr : E_FAIL; building = false; completed = true; }
        cv.notify_all();
    }

    HRESULT Build() noexcept
    {
        HRESULT hr = S_OK;
        ComPtr<ID3D12RootSignature> rs;
        ComPtr<ID3D12PipelineState> pso;
        bool builtWave32 = false;
        const CachedBlob& rsBlob = GetSerializedDetileRootSignature();
        if (FAILED(rsBlob.status) || rsBlob.bytes.empty()) {
            hr = FAILED(rsBlob.status) ? rsBlob.status : E_FAIL;
        } else {
            hr = device->CreateRootSignature(0u, rsBlob.bytes.data(), rsBlob.bytes.size(), IID_PPV_ARGS(rs.GetAddressOf()));
            if (SUCCEEDED(hr) && !rs) hr = E_FAIL;
        }
        if (SUCCEEDED(hr) && QueryDetileDeviceWave32Sm66(device.Get())) {
            if (SUCCEEDED(CreateDetileComputePso(device.Get(), rs.Get(),
                    compute_wave32::kRdna2DetileWave32Dxil, sizeof(compute_wave32::kRdna2DetileWave32Dxil), pso))) {
                builtWave32 = true;
            } else {
                pso.Reset();
            }
        }
        if (SUCCEEDED(hr) && !pso) {
            const auto& bc = GetCompiledDetileBytecode();
            hr = (FAILED(bc.status) || bc.bytes.empty())
                ? (FAILED(bc.status) ? bc.status : E_FAIL)
                : CreateDetileComputePso(device.Get(), rs.Get(), bc.bytes.data(), bc.bytes.size(), pso);
        }
        {
            std::lock_guard<std::mutex> l(mutex);
            if (SUCCEEDED(hr)) { rootSignature = std::move(rs); pipelineState = std::move(pso); usedWave32 = builtWave32; }
            status = hr;
            building = false;
            completed = true;
        }
        cv.notify_all();
        return hr;
    }

    ID3D12PipelineState* EnsureExtendedPipelineState() noexcept
    {
        ComPtr<ID3D12Device> dev;
        ComPtr<ID3D12RootSignature> rs;
        {
            std::lock_guard<std::mutex> l(mutex);
            if (extendedPipelineState) return extendedPipelineState.Get();
            if (!usedWave32 && pipelineState) { extendedPipelineState = pipelineState; return extendedPipelineState.Get(); }
            dev = device;
            rs = rootSignature;
        }
        if (!dev || !rs) return nullptr;
        const auto& bc = GetCompiledDetileBytecode();
        if (FAILED(bc.status) || bc.bytes.empty()) return nullptr;
        ComPtr<ID3D12PipelineState> built;
        if (FAILED(CreateDetileComputePso(dev.Get(), rs.Get(), bc.bytes.data(), bc.bytes.size(), built))) {
            return nullptr;
        }
        std::lock_guard<std::mutex> l(mutex);
        if (!extendedPipelineState) extendedPipelineState = std::move(built);
        return extendedPipelineState.Get();
    }
};

// ---------------------------------------------------------------------------
// Rdna2DetileCs
// ---------------------------------------------------------------------------

bool Rdna2DetileCs::IsEnvEnabled() noexcept
{
    static const bool kEnabled = []() noexcept -> bool {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_GPU_DETILE", buf, ARRAYSIZE(buf));
        return !(len == 1u && buf[0] == L'0');
    }();
    return kEnabled;
}

UINT64 Rdna2DetileCs::DefaultMinGpuDetileBytes() noexcept
{
    static const UINT64 kThreshold = []() noexcept -> UINT64 {
        wchar_t buf[32]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_GPU_DETILE_MIN_BYTES", buf, ARRAYSIZE(buf));
        if (len > 0u && len < ARRAYSIZE(buf)) {
            wchar_t* end = nullptr;
            const unsigned long long parsed = std::wcstoull(buf, &end, 10);
            if (end != buf && *end == L'\0') return (std::min)(static_cast<UINT64>(parsed), kMaxSingleDetileBytes);
        }
        return kDefaultMinGpuDetileBytes;
    }();
    return kThreshold;
}

std::shared_ptr<Rdna2DetileCs> Rdna2DetileCs::Create(ID3D12Device* device) noexcept
{
    if (!device) return nullptr;
    try {
        auto inst = std::make_shared<Rdna2DetileCs>();
        return SUCCEEDED(inst->Initialize(device)) ? inst : nullptr;
    } catch (...) {
        return nullptr;
    }
}

Rdna2DetileCs::Rdna2DetileCs() noexcept
    : uploadRecycler_(MakeUploadRecyclerConfig()),
      uavRecycler_(MakeUavRecyclerConfig())
{
}

Rdna2DetileCs::~Rdna2DetileCs() noexcept
{
    ready_.store(false, std::memory_order_release);
    uploadRecycler_.Clear();
    uavRecycler_.Clear();
    extendedPipelineState_.Reset();
    pipelineState_.Reset();
    rootSignature_.Reset();
    sharedPsoEntry_.reset();
    device_.Reset();
}

HRESULT Rdna2DetileCs::Initialize(ID3D12Device* device) noexcept
{
    if (!device) return E_INVALIDARG;
    if (ready_.load(std::memory_order_acquire)) return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
    std::lock_guard<std::mutex> lock(initMutex_);
    if (ready_.load(std::memory_order_relaxed)) return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
    bool isBuilder = false;
    auto entry = SharedDevicePsoEntry::AcquireOrCreate(device, isBuilder);
    const HRESULT hr = entry ? (isBuilder ? entry->Build() : entry->Wait()) : E_OUTOFMEMORY;
    if (SUCCEEDED(hr) && entry) {
        device_ = entry->device;
        rootSignature_ = entry->rootSignature;
        pipelineState_ = entry->pipelineState;
        usingWave32_.store(entry->usedWave32, std::memory_order_release);
        sharedPsoEntry_ = std::move(entry);
        (isBuilder ? psoCompilations_ : psoCacheHits_).fetch_add(1u, std::memory_order_relaxed);
        ready_.store(true, std::memory_order_release);
    }
    return hr;
}

bool Rdna2DetileCs::IsReady() const noexcept { return ready_.load(std::memory_order_acquire); }

ID3D12PipelineState* Rdna2DetileCs::ResolveDispatchPipelineState(bool needsExtended) noexcept
{
    if (!needsExtended || !usingWave32_.load(std::memory_order_acquire)) return pipelineState_.Get();
    std::lock_guard<std::mutex> lock(initMutex_);
    if (!extendedPipelineState_ && sharedPsoEntry_) {
        extendedPipelineState_ = sharedPsoEntry_->EnsureExtendedPipelineState();
    }
    return extendedPipelineState_.Get();
}

HRESULT Rdna2DetileCs::AcquireUploadBuffer(
    UINT64 bytes, pool_core::PooledBufferRecycler::AcquiredBuffer& out) noexcept
{
    const UINT64 aligned = AlignUpU64(bytes, 256ull);
    if (!aligned || aligned > kMaxSingleDetileBytes) return DXGI_ERROR_UNSUPPORTED;
    const HRESULT hr = uploadRecycler_.Acquire(device_.Get(), aligned, out);
    if (SUCCEEDED(hr) && out.resource) {
        (out.reused ? uploadPoolHits_ : uploadPoolMisses_).fetch_add(1u, std::memory_order_relaxed);
        if (!out.pooled) {
            pool_core::AttachVramBudgetTag(
                out.resource.Get(), AlignUpU64(out.capacityBytes, 64ull * 1024ull),
                pool_core::PoolBudgetKind::Staging);
        }
    }
    return hr;
}

HRESULT Rdna2DetileCs::AcquireUavBuffer(
    UINT64 bytes, pool_core::PooledBufferRecycler::AcquiredBuffer& out) noexcept
{
    const UINT64 aligned = AlignUpU64(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (!aligned || aligned > kMaxSingleDetileBytes) return DXGI_ERROR_UNSUPPORTED;
    const HRESULT hr = uavRecycler_.Acquire(device_.Get(), aligned, out);
    if (SUCCEEDED(hr) && out.resource) {
        (out.reused ? uavPoolHits_ : uavPoolMisses_).fetch_add(1u, std::memory_order_relaxed);
        if (!out.pooled) {
            pool_core::AttachVramBudgetTag(
                out.resource.Get(), AlignUpU64(out.capacityBytes, 64ull * 1024ull),
                pool_core::PoolBudgetKind::Internal);
        }
    }
    return hr;
}

HRESULT Rdna2DetileCs::RecordTextureDetileUpload(
    ID3D12GraphicsCommandList& list, ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc, const void* cpuSrc,
    D3D12_RESOURCE_STATES currentState, std::vector<ComPtr<ID3D12Resource>>& retainedResources,
    UINT firstSubresource, UINT subresourceCount, bool skipRangeValidation,
    const ScarlettTextureLayout* precomputedLayout, UINT64 minBytesThreshold,
    const D3D12_RESOURCE_DESC* precomputedNativeDesc, DetileRejectReason* outRejectReason) noexcept
{
    DetileUploadRequest req{
        &destTexture, &scarlettDesc, cpuSrc, currentState, firstSubresource, subresourceCount,
        skipRangeValidation, precomputedLayout, minBytesThreshold, precomputedNativeDesc,
        outRejectReason, nullptr};
    return RecordTextureDetileUploadBatch(list, &req, 1u, retainedResources, nullptr);
}

HRESULT Rdna2DetileCs::RecordTextureDetileUploadBatch(
    ID3D12GraphicsCommandList& list, const DetileUploadRequest* requests, size_t requestCount,
    std::vector<ComPtr<ID3D12Resource>>& retainedResources, HRESULT* outResults) noexcept
{
    if (requestCount == 0u) return S_OK;
    if (!requests) return E_POINTER;
    if (!IsReady()) { FailDetileRequests(requests, requestCount, DetileRejectReason::NotReady, E_UNEXPECTED, outResults); return E_UNEXPECTED; }
    const D3D12_COMMAND_LIST_TYPE listType = list.GetType();
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        FailDetileRequests(requests, requestCount, DetileRejectReason::ListType, DXGI_ERROR_UNSUPPORTED, outResults);
        return DXGI_ERROR_UNSUPPORTED;
    }

    struct PreparedItem {
        size_t reqIndex = 0u, spanStart = 0u;
        ID3D12Resource* destTexture = nullptr;
        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        UINT firstSub = 0u, count = 0u;
        bool allSubs = false, is3d = false, isThick3d = false, isThin3d = false;
        bool needsExtended = false, expandB4 = false, skipVal = false, useBaked = false, valid = true;
        const ScarlettTextureLayout* layout = nullptr;
        const void* cpuSrc = nullptr;
        const BakedUploadInput* baked = nullptr;
        UINT32 xBits = 0u, yBits = 0u, zBits = 0u;
        UINT64 uploadPackedBytes = 0ull, uploadBatchOff = UINT64_MAX, dstBytes = 0ull, uavBatchOff = UINT64_MAX;
        UINT64 totalRawBytes = 0ull, totalStagingBytes = 0ull, uavOff = 0ull;
        uint32_t uavWave = 0u;
        bool usesOversizedUav = false;
        D3D12_GPU_VIRTUAL_ADDRESS uploadGpuBase = 0ull, uavGpuBase = 0ull;
        ComPtr<ID3D12Resource> ownUploadRes, uavRes;
    };

    std::vector<PreparedItem> prepared;
    std::vector<std::unique_ptr<ScarlettTextureLayout>> ownedLayouts;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> batchFootprints;
    std::vector<SubresourceDetileSpan> batchSpans;
    std::vector<size_t> deferredDuplicates;
    try {
        prepared.reserve(requestCount);
        batchFootprints.reserve(requestCount * 4u);
        batchSpans.reserve(requestCount * 4u);
    } catch (...) {
        FailDetileRequests(requests, requestCount, DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY, outResults);
        return E_OUTOFMEMORY;
    }

    std::array<UINT, 16u> inlineNumRows{};
    std::array<UINT64, 16u> inlineRowSizes{};
    std::vector<UINT> scratchNumRows;
    std::vector<UINT64> scratchRowSizes;
    UINT64 combinedUploadBytes = 0ull;
    HRESULT singleItemHr = DXGI_ERROR_UNSUPPORTED;

    for (size_t r = 0u; r < requestCount; ++r) {
        const auto& req = requests[r];
        const auto failItem = [&](DetileRejectReason reason, HRESULT hr) noexcept {
            ReportDetileItemFailure(requests, r, reason, hr, outResults, requestCount, &singleItemHr);
        };
        if (req.outRejectReason) *req.outRejectReason = DetileRejectReason::Supported;
        const bool hasBaked = (req.bakedInput != nullptr && req.bakedInput->IsValid());
        if (!req.destTexture || !req.scarlettDesc || (!hasBaked && !req.cpuSrc)) {
            failItem(DetileRejectReason::UnreadableOrError, (!req.destTexture || !req.scarlettDesc) ? E_INVALIDARG : E_POINTER);
            continue;
        }
        if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE && !IsComputeCompatibleState(req.currentState)) {
            failItem(DetileRejectReason::ListType, DXGI_ERROR_UNSUPPORTED);
            continue;
        }
        std::unique_ptr<ScarlettTextureLayout> ownedLay;
        const ScarlettTextureLayout* layPtr = req.precomputedLayout;
        if (!layPtr) {
            try { ownedLay = std::make_unique<ScarlettTextureLayout>(); } catch (...) {
                failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
                continue;
            }
            if (const HRESULT lhr = ComputeScarlettTextureLayout(*req.scarlettDesc, *ownedLay); FAILED(lhr)) {
                failItem(DetileRejectReason::FormatOrDesc, lhr);
                continue;
            }
            layPtr = ownedLay.get();
        }
        const ScarlettTextureLayout& layout = *layPtr;
        const D3D12_RESOURCE_DESC nativeDesc = req.precomputedNativeDesc ? *req.precomputedNativeDesc : req.destTexture->GetDesc();
        PreparedItem item{};
        item.reqIndex = r; item.destTexture = req.destTexture; item.currentState = req.currentState;
        item.firstSub = req.firstSubresource; item.layout = layPtr; item.cpuSrc = req.cpuSrc;
        item.skipVal = req.skipRangeValidation; item.useBaked = hasBaked; item.baked = hasBaked ? req.bakedInput : nullptr;
        const DetileRejectReason canReason = ValidateDetileRequest(
            listType, *req.destTexture, *req.scarlettDesc, layout, req.firstSubresource, req.subresourceCount,
            req.minBytesThreshold, nativeDesc, &item.xBits, &item.yBits, &item.zBits);
        if (canReason != DetileRejectReason::Supported) { failItem(canReason, DXGI_ERROR_UNSUPPORTED); continue; }
        item.is3d = layout.volume;
        item.isThick3d = (layout.volume && layout.pattern3d != nullptr);
        item.isThin3d = (layout.volume && layout.pattern2d != nullptr);
        item.needsExtended = item.isThin3d || (layout.xorEquation != nullptr);
        item.expandB4 = uma_upload_detail::IsB4G4R4A4Expansion(req.scarlettDesc->Format, nativeDesc.Format);
        const UINT nativeMips = nativeDesc.MipLevels;
        const UINT totalSubs = nativeMips * (item.is3d ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize));
        item.count = (req.subresourceCount == UINT_MAX) ? (totalSubs - req.firstSubresource) : req.subresourceCount;
        item.allSubs = (req.firstSubresource == 0u && item.count == totalSubs);

        bool dupConflict = false;
        const UINT reqEnd = item.firstSub + item.count;
        for (auto& ex : prepared) {
            if (ex.destTexture != req.destTexture) continue;
            if (((item.firstSub < ex.firstSub + ex.count) && (ex.firstSub < reqEnd)) || ex.currentState != req.currentState) {
                dupConflict = true; break;
            }
            ex.allSubs = item.allSubs = false;
        }
        if (dupConflict) {
            try { deferredDuplicates.push_back(r); } catch (...) { failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY); }
            continue;
        }
        const size_t spanStart = batchFootprints.size();
        item.spanStart = spanStart;
        UINT* numRows = inlineNumRows.data();
        UINT64* rowSizes = inlineRowSizes.data();
        try {
            batchFootprints.resize(spanStart + item.count);
            batchSpans.resize(spanStart + item.count);
            if (item.count > inlineNumRows.size()) {
                scratchNumRows.resize(item.count); scratchRowSizes.resize(item.count);
                numRows = scratchNumRows.data(); rowSizes = scratchRowSizes.data();
            }
        } catch (...) {
            batchFootprints.resize(spanStart); batchSpans.resize(spanStart);
            failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
            continue;
        }
        auto* fps = batchFootprints.data() + spanStart;
        auto* spans = batchSpans.data() + spanStart;
        UINT64 totalStaging = 0ull;
        device_->GetCopyableFootprints(&nativeDesc, item.firstSub, item.count, 0ull, fps, numRows, rowSizes, &totalStaging);
        if (!totalStaging || totalStaging == UINT64_MAX || totalStaging > kMaxSingleDetileBytes) {
            batchFootprints.resize(spanStart); batchSpans.resize(spanStart);
            failItem(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
            continue;
        }
        UINT64 reqDstBytes = totalStaging;
        const UINT dstElemBytes = item.expandB4 ? 4u : layout.format.bytes;
        bool spanOk = true;
        for (UINT i = 0u; i < item.count; ++i) {
            const auto& mip = layout.mips[(item.firstSub + i) % nativeMips];
            if (mip.inMipTail) item.needsExtended = true;
            const UINT expDepth = item.is3d ? mip.realDepth : 1u;
            const UINT64 expRow = static_cast<UINT64>(mip.widthElements) * dstElemBytes;
            if (numRows[i] != mip.heightElements || rowSizes[i] != expRow ||
                fps[i].Footprint.Depth != expDepth || fps[i].Footprint.RowPitch < expRow || (fps[i].Footprint.RowPitch & 3u)) {
                failItem(DetileRejectReason::FormatOrDesc, DXGI_ERROR_UNSUPPORTED);
                spanOk = false; break;
            }
            const UINT64 sliceP = static_cast<UINT64>(numRows[i]) * fps[i].Footprint.RowPitch;
            const UINT64 subB = static_cast<UINT64>(expDepth) * sliceP;
            if (sliceP > UINT32_MAX || subB > UINT32_MAX) {
                failItem(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
                spanOk = false; break;
            }
            reqDstBytes = (std::max)(reqDstBytes, fps[i].Offset + subB);
        }
        if (spanOk) {
            DetileRejectReason spanRej = DetileRejectReason::Supported;
            HRESULT spanHr = S_OK;
            if (!BuildDetileUploadSpans(layout, nativeMips, item.firstSub, item.count, req.cpuSrc,
                    req.skipRangeValidation, item.baked, spans, item.uploadPackedBytes, item.totalRawBytes, spanRej, spanHr)) {
                failItem(spanRej, spanHr); spanOk = false;
            }
        }
        reqDstBytes = AlignUpU64(reqDstBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (!spanOk || reqDstBytes > kMaxSingleDetileBytes) {
            if (spanOk) failItem(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
            batchFootprints.resize(spanStart); batchSpans.resize(spanStart);
            continue;
        }
        item.dstBytes = reqDstBytes; item.totalStagingBytes = totalStaging;
        if (!item.useBaked && item.uploadPackedBytes > 0ull) {
            const UINT64 off = AlignUpU64(combinedUploadBytes, 256ull);
            if (off <= kMaxPooledBatchBytes && item.uploadPackedBytes <= kMaxPooledBatchBytes - off) {
                item.uploadBatchOff = off; combinedUploadBytes = off + item.uploadPackedBytes;
            }
        }
        try {
            if (ownedLay) ownedLayouts.push_back(std::move(ownedLay));
            prepared.push_back(std::move(item));
        } catch (...) {
            batchFootprints.resize(spanStart); batchSpans.resize(spanStart);
            failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
        }
    }

    pool_core::PooledBufferRecycler::AcquiredBuffer sharedUpload{};
    if (combinedUploadBytes > 0ull && FAILED(AcquireUploadBuffer(combinedUploadBytes, sharedUpload))) sharedUpload = {};
    uint32_t nextPooledWave = 0u;
    UINT64 curPooledWaveBytes = 0ull;
    UINT64 maxPooledWaveBytes = 0ull;
    UINT64 maxOversizedUavBytes = 0ull;
    size_t validCount = 0u;
    for (auto& item : prepared) {
        const auto failPrep = [&](DetileRejectReason reason, HRESULT hr) noexcept {
            item.valid = false;
            ReportDetileItemFailure(requests, item.reqIndex, reason, hr, outResults, requestCount, &singleItemHr);
        };
        if (item.useBaked) {
            item.uploadGpuBase = item.baked->gpuBase;
        } else {
            const bool useShared = (item.uploadBatchOff != UINT64_MAX && sharedUpload.resource && sharedUpload.mapped);
            pool_core::PooledBufferRecycler::AcquiredBuffer ownBuf{};
            std::byte* dstPtr = nullptr;
            if (useShared) {
                dstPtr = sharedUpload.mapped + item.uploadBatchOff;
                item.uploadGpuBase = sharedUpload.resource->GetGPUVirtualAddress() + item.uploadBatchOff;
            } else {
                const HRESULT hr = AcquireUploadBuffer(item.uploadPackedBytes, ownBuf);
                if (FAILED(hr) || !ownBuf.resource || !ownBuf.mapped) {
                    failPrep(DetileRejectReason::UnreadableOrError, FAILED(hr) ? hr : E_FAIL); continue;
                }
                dstPtr = ownBuf.mapped;
                item.uploadGpuBase = ownBuf.resource->GetGPUVirtualAddress();
            }
            const bool copyOk = CopyDetileSpansToUpload(item.cpuSrc, item.skipVal, batchSpans.data() + item.spanStart, item.count, dstPtr);
            if (!useShared) UnmapIfDedicatedUpload(ownBuf, copyOk ? item.uploadPackedBytes : 0ull);
            if (!copyOk) { failPrep(DetileRejectReason::UnreadableOrError, HRESULT_FROM_WIN32(ERROR_NOACCESS)); continue; }
            if (!useShared) item.ownUploadRes = std::move(ownBuf.resource);
        }
        ++validCount;
        // Partition items into <= kMaxPooledBatchBytes (8 MiB) waves that sequentially reuse a single
        // pooled scratch UAV buffer on this command list (eliminating unpooled InternalL1 UAV spikes).
        if (item.dstBytes <= kMaxPooledBatchBytes) {
            UINT64 uOff = AlignUpU64(curPooledWaveBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            if (curPooledWaveBytes > 0ull &&
                (uOff > kMaxPooledBatchBytes || item.dstBytes > kMaxPooledBatchBytes - uOff)) {
                ++nextPooledWave;
                curPooledWaveBytes = 0ull;
                uOff = 0ull;
            }
            item.uavWave = nextPooledWave;
            item.uavBatchOff = uOff;
            item.usesOversizedUav = false;
            curPooledWaveBytes = uOff + item.dstBytes;
            maxPooledWaveBytes = (std::max)(maxPooledWaveBytes, curPooledWaveBytes);
        } else {
            item.usesOversizedUav = true;
            item.uavBatchOff = 0ull;
            maxOversizedUavBytes = (std::max)(maxOversizedUavBytes, item.dstBytes);
        }
    }
    UnmapIfDedicatedUpload(sharedUpload, validCount > 0u ? combinedUploadBytes : 0ull);

    const uint32_t pooledWaveCount = (maxPooledWaveBytes > 0ull) ? (nextPooledWave + 1u) : 0u;
    uint32_t totalWaveCount = pooledWaveCount;
    for (auto& item : prepared) {
        if (item.valid && item.usesOversizedUav) {
            item.uavWave = totalWaveCount++;
        }
    }

    pool_core::PooledBufferRecycler::AcquiredBuffer sharedUav{};
    if (validCount > 0u && maxPooledWaveBytes > 0ull && FAILED(AcquireUavBuffer(maxPooledWaveBytes, sharedUav))) {
        sharedUav = {};
    }
    pool_core::PooledBufferRecycler::AcquiredBuffer oversizedUav{};
    if (validCount > 0u && maxOversizedUavBytes > 0ull && FAILED(AcquireUavBuffer(maxOversizedUavBytes, oversizedUav))) {
        oversizedUav = {};
    }
    size_t readyCount = 0u;
    for (auto& item : prepared) {
        if (!item.valid) continue;
        if (!item.usesOversizedUav && item.uavBatchOff != UINT64_MAX && sharedUav.resource) {
            item.uavRes = sharedUav.resource; item.uavOff = item.uavBatchOff;
            item.uavGpuBase = sharedUav.resource->GetGPUVirtualAddress() + item.uavBatchOff;
        } else if (item.usesOversizedUav && oversizedUav.resource) {
            item.uavRes = oversizedUav.resource; item.uavOff = 0ull;
            item.uavGpuBase = oversizedUav.resource->GetGPUVirtualAddress();
        } else {
            pool_core::PooledBufferRecycler::AcquiredBuffer ownUav{};
            const HRESULT hr = AcquireUavBuffer(item.dstBytes, ownUav);
            if (FAILED(hr) || !ownUav.resource) {
                item.valid = false;
                ReportDetileItemFailure(requests, item.reqIndex, DetileRejectReason::UnreadableOrError,
                    FAILED(hr) ? hr : E_FAIL, outResults, requestCount, &singleItemHr);
                continue;
            }
            item.uavGpuBase = ownUav.resource->GetGPUVirtualAddress();
            item.uavRes = std::move(ownUav.resource); item.uavOff = 0ull;
        }
        ++readyCount;
    }

    UINT64 succeededCount = 0ull;
    if (readyCount > 0u && totalWaveCount > 0u) {
        bool needExt = false;
        size_t maxBarriers = 0u;
        for (const auto& it : prepared) {
            if (!it.valid) continue;
            needExt |= it.needsExtended;
            maxBarriers += 1u + (it.currentState != D3D12_RESOURCE_STATE_COPY_DEST ? (it.allSubs ? 1u : it.count) : 0u);
        }
        const auto failAllValid = [&](DetileRejectReason reason, HRESULT hr) noexcept {
            for (const auto& it : prepared) {
                if (!it.valid) continue;
                if (requests[it.reqIndex].outRejectReason) *requests[it.reqIndex].outRejectReason = reason;
                if (outResults) outResults[it.reqIndex] = hr;
            }
            return hr;
        };
        ID3D12PipelineState* pso = ResolveDispatchPipelineState(needExt);
        if (!pso) return failAllValid(DetileRejectReason::NotReady, E_FAIL);
        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        try { retainedResources.reserve(retainedResources.size() + readyCount * 2u + 3u); barriers.reserve(maxBarriers); }
        catch (...) { return failAllValid(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY); }

        list.SetComputeRootSignature(rootSignature_.Get());
        list.SetPipelineState(pso);

        struct PatKey {
            UINT32 flags = 0u, xc = 0u, yc = 0u, zc = 0u, xb = 0u, yb = 0u, zb = 0u;
            const rdna2::XorEquation* xorEq = nullptr;
            bool operator==(const PatKey&) const noexcept = default;
        };
        UINT64 batchDispatches = 0ull, batchRaw = 0ull, batchStaging = 0ull;
        UINT64 totalBarrierCalls = 0ull, totalBarrierTransitions = 0ull;
        bool hasPrevPat = false, hasPrevMip = false;
        PatKey prevPat{};
        UINT32 prevMipW[kPerMipDetileRootConstantCount]{}, prevTailW[kTailDetileRootConstantCount]{};

        for (uint32_t wave = 0u; wave < totalWaveCount; ++wave) {
            bool waveHasItems = false;
            for (const auto& item : prepared) {
                if (!item.valid || item.uavWave != wave) continue;
                waveHasItems = true;
                const ScarlettTextureLayout& layout = *item.layout;
                const PatKey pk{
                    layout.format.bytes | (item.isThick3d ? kDetileFlag3D : 0u) | (item.isThin3d ? kDetileFlagThin3D : 0u) |
                        (layout.xorEquation ? kDetileFlagXor : 0u) | (item.expandB4 ? kDetileFlagExpandB4G4R4A4 : 0u),
                    item.isThick3d ? layout.pattern3d->xCount : layout.pattern2d->xCount,
                    item.isThick3d ? layout.pattern3d->yCount : layout.pattern2d->yCount,
                    item.isThick3d ? layout.pattern3d->zCount : 0u, item.xBits, item.yBits, item.zBits, layout.xorEquation};
                const bool samePat = hasPrevPat && (prevPat == pk);
                DetileRootConstants rc{};
                rc.elemBytesAndFlags = pk.flags; rc.xCount = pk.xc; rc.yCount = pk.yc; rc.zCount = pk.zc;
                rc.xBitsPacked = pk.xb; rc.yBitsPacked = pk.yb; rc.zBitsPacked = pk.zb;
                if (layout.xorEquation) rdna2::packXorMasksForGpu(*layout.xorEquation, rc.xorMasks);
                const auto* fps = batchFootprints.data() + item.spanStart;
                const auto* spans = batchSpans.data() + item.spanStart;
                for (UINT i = 0u; i < item.count; ++i) {
                    SetMipConstants(rc, layout, spans[i].level, spans[i].slice, spans[i].umaReadBytes, spans[i].storage.segmentBytes, fps[i].Footprint.RowPitch);
                    if (i == 0u && !samePat) {
                        list.SetComputeRoot32BitConstants(0u, static_cast<UINT>(sizeof(rc) / sizeof(UINT32)), &rc, 0u);
                        std::memcpy(prevMipW, &rc, sizeof(prevMipW));
                        std::memcpy(prevTailW, &rc.tailX, sizeof(prevTailW));
                    } else {
                        if (!hasPrevMip || std::memcmp(prevMipW, &rc, sizeof(prevMipW)) != 0) {
                            list.SetComputeRoot32BitConstants(0u, kPerMipDetileRootConstantCount, &rc, 0u);
                            std::memcpy(prevMipW, &rc, sizeof(prevMipW));
                        }
                        if (!hasPrevMip || std::memcmp(prevTailW, &rc.tailX, sizeof(prevTailW)) != 0) {
                            list.SetComputeRoot32BitConstants(0u, kTailDetileRootConstantCount, &rc.tailX, kTailDetileRootConstantOffset);
                            std::memcpy(prevTailW, &rc.tailX, sizeof(prevTailW));
                        }
                    }
                    hasPrevMip = true;
                    list.SetComputeRootShaderResourceView(1u, item.uploadGpuBase + spans[i].uploadSliceOffset);
                    list.SetComputeRootUnorderedAccessView(2u, item.uavGpuBase + fps[i].Offset);
                    DispatchDetileMip(list, rc);
                }
                hasPrevPat = true; prevPat = pk;
                batchDispatches += item.count; batchRaw += item.totalRawBytes; batchStaging += item.totalStagingBytes;
            }
            if (!waveHasItems) continue;

            barriers.clear();
            for (const auto& item : prepared) {
                if (!item.valid || item.uavWave != wave) continue;
                if (ID3D12Resource* uav = item.uavRes.Get()) {
                    if (std::none_of(barriers.begin(), barriers.end(), [uav](const auto& b) noexcept { return b.Transition.pResource == uav; })) {
                        barriers.push_back(MakeTransitionBarrier(uav, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE));
                    }
                }
                if (item.currentState != D3D12_RESOURCE_STATE_COPY_DEST) {
                    if (item.allSubs) {
                        barriers.push_back(MakeTransitionBarrier(item.destTexture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            item.currentState, D3D12_RESOURCE_STATE_COPY_DEST));
                    } else {
                        for (UINT i = 0u; i < item.count; ++i) {
                            barriers.push_back(MakeTransitionBarrier(item.destTexture, item.firstSub + i,
                                item.currentState, D3D12_RESOURCE_STATE_COPY_DEST));
                        }
                    }
                }
            }
            list.ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

            for (const auto& item : prepared) {
                if (!item.valid || item.uavWave != wave) continue;
                const auto* fps = batchFootprints.data() + item.spanStart;
                for (UINT i = 0u; i < item.count; ++i) {
                    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                    dst.pResource = item.destTexture; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = item.firstSub + i;
                    src.pResource = item.uavRes.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    src.PlacedFootprint = fps[i]; src.PlacedFootprint.Offset += item.uavOff;
                    list.CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
                }
            }
            for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list.ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
            totalBarrierCalls += 2ull;
            totalBarrierTransitions += static_cast<UINT64>(barriers.size()) * 2ull;
        }

        const auto retainDedup = [&](ComPtr<ID3D12Resource>&& res) noexcept {
            if (!res) return;
            const size_t n = retainedResources.size();
            for (size_t k = (n > 16u) ? (n - 16u) : 0u; k < n; ++k) if (retainedResources[k].Get() == res.Get()) return;
            try { retainedResources.push_back(std::move(res)); } catch (...) {}
        };
        if (sharedUpload.resource) retainDedup(std::move(sharedUpload.resource));
        if (sharedUav.resource) retainDedup(std::move(sharedUav.resource));
        if (oversizedUav.resource) retainDedup(std::move(oversizedUav.resource));
        for (auto& item : prepared) {
            if (!item.valid) continue;
            if (item.useBaked && item.baked && item.baked->uploadResource) {
                retainDedup(ComPtr<ID3D12Resource>(item.baked->uploadResource));
                bakedInputsUsed_.fetch_add(1u, std::memory_order_relaxed);
                bakedInputBytes_.fetch_add(item.totalRawBytes, std::memory_order_relaxed);
            } else if (item.ownUploadRes) {
                retainDedup(std::move(item.ownUploadRes));
            }
            retainDedup(std::move(item.uavRes));
            if (outResults) outResults[item.reqIndex] = S_OK;
            ++succeededCount;
        }
        uploads_.fetch_add(static_cast<UINT64>(readyCount), std::memory_order_relaxed);
        dispatches_.fetch_add(batchDispatches, std::memory_order_relaxed);
        srcBytesCopied_.fetch_add(batchRaw, std::memory_order_relaxed);
        dstBytesDetiled_.fetch_add(batchStaging, std::memory_order_relaxed);
        barrierCalls_.fetch_add(totalBarrierCalls, std::memory_order_relaxed);
        barrierTransitions_.fetch_add(totalBarrierTransitions, std::memory_order_relaxed);
        if (requestCount > 1u) batchCalls_.fetch_add(1u, std::memory_order_relaxed);
        psoSetCalls_.fetch_add(1u, std::memory_order_relaxed);
    }

    for (const size_t dupIdx : deferredDuplicates) {
        HRESULT dupHr = E_FAIL;
        const HRESULT callHr = RecordTextureDetileUploadBatch(list, &requests[dupIdx], 1u, retainedResources, &dupHr);
        if (FAILED(callHr) && SUCCEEDED(dupHr)) dupHr = callHr;
        if (outResults) outResults[dupIdx] = dupHr;
        if (SUCCEEDED(dupHr)) ++succeededCount;
    }
    return (succeededCount > 0ull) ? S_OK : ((requestCount == 1u) ? singleItemHr : DXGI_ERROR_UNSUPPORTED);
}

HRESULT Rdna2DetileCs::BakeUploadInputBatch(
    D3D12_COMMAND_LIST_TYPE targetListType, const DetileUploadRequest* requests,
    size_t requestCount, std::vector<BakedUploadInput>& outBaked, HRESULT* outResults) noexcept
{
    outBaked.clear();
    if (requestCount == 0u) return S_OK;
    if (!requests) return E_POINTER;
    try { outBaked.resize(requestCount); } catch (...) { return E_OUTOFMEMORY; }
    if (!IsReady()) { FailDetileRequests(requests, requestCount, DetileRejectReason::NotReady, E_UNEXPECTED, outResults); return E_UNEXPECTED; }
    if (targetListType != D3D12_COMMAND_LIST_TYPE_DIRECT && targetListType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        FailDetileRequests(requests, requestCount, DetileRejectReason::ListType, DXGI_ERROR_UNSUPPORTED, outResults);
        return DXGI_ERROR_UNSUPPORTED;
    }
    struct BakeItem {
        size_t reqIndex = 0u, spanStart = 0u;
        UINT firstSub = 0u, count = 0u;
        UINT64 packedBytes = 0ull, rawBytes = 0ull, batchOff = UINT64_MAX;
        const void* cpuSrc = nullptr;
        bool skipVal = false;
    };
    std::vector<BakeItem> items;
    std::vector<SubresourceDetileSpan> allSpans;
    try { items.reserve(requestCount); allSpans.reserve(requestCount * 4u); } catch (...) { return E_OUTOFMEMORY; }
    UINT64 combinedBytes = 0ull;
    for (size_t r = 0u; r < requestCount; ++r) {
        const auto& req = requests[r];
        const auto failReq = [&](DetileRejectReason reason, HRESULT hr) noexcept { ReportDetileItemFailure(requests, r, reason, hr, outResults); };
        if (req.outRejectReason) *req.outRejectReason = DetileRejectReason::Supported;
        if (req.bakedInput && req.bakedInput->IsValid()) {
            try { outBaked[r] = *req.bakedInput; if (outResults) outResults[r] = S_OK; } catch (...) { failReq(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY); }
            continue;
        }
        if (!req.destTexture || !req.scarlettDesc || !req.cpuSrc) { failReq(DetileRejectReason::UnreadableOrError, E_POINTER); continue; }
        if (targetListType == D3D12_COMMAND_LIST_TYPE_COMPUTE && !IsComputeCompatibleState(req.currentState)) {
            failReq(DetileRejectReason::ListType, DXGI_ERROR_UNSUPPORTED); continue;
        }
        ScarlettTextureLayout localLay{};
        const ScarlettTextureLayout* layPtr = req.precomputedLayout;
        if (!layPtr) {
            if (const HRESULT lhr = ComputeScarlettTextureLayout(*req.scarlettDesc, localLay); FAILED(lhr)) { failReq(DetileRejectReason::FormatOrDesc, lhr); continue; }
            layPtr = &localLay;
        }
        const D3D12_RESOURCE_DESC nativeDesc = req.precomputedNativeDesc ? *req.precomputedNativeDesc : req.destTexture->GetDesc();
        const DetileRejectReason canReason = ValidateDetileRequest(
            targetListType, *req.destTexture, *req.scarlettDesc, *layPtr, req.firstSubresource, req.subresourceCount,
            req.minBytesThreshold, nativeDesc, nullptr, nullptr, nullptr);
        if (canReason != DetileRejectReason::Supported) { failReq(canReason, DXGI_ERROR_UNSUPPORTED); continue; }
        const UINT nativeMips = nativeDesc.MipLevels;
        const UINT totalSubs = nativeMips * (layPtr->volume ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize));
        const UINT count = (req.subresourceCount == UINT_MAX) ? (totalSubs - req.firstSubresource) : req.subresourceCount;
        const size_t spanStart = allSpans.size();
        try { allSpans.resize(spanStart + count); } catch (...) { failReq(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY); continue; }
        UINT64 packedB = 0ull, rawB = 0ull;
        DetileRejectReason spanRej = DetileRejectReason::Supported;
        HRESULT spanHr = S_OK;
        if (!BuildDetileUploadSpans(*layPtr, nativeMips, req.firstSubresource, count, req.cpuSrc,
                req.skipRangeValidation, nullptr, allSpans.data() + spanStart, packedB, rawB, spanRej, spanHr)) {
            failReq(spanRej, spanHr); allSpans.resize(spanStart); continue;
        }
        UINT64 bOff = UINT64_MAX;
        const UINT64 alignedOff = AlignUpU64(combinedBytes, 256ull);
        if (packedB > 0ull && alignedOff <= kMaxPooledBatchBytes && packedB <= kMaxPooledBatchBytes - alignedOff) {
            bOff = alignedOff; combinedBytes = alignedOff + packedB;
        }
        try { items.push_back(BakeItem{r, spanStart, req.firstSubresource, count, packedB, rawB, bOff, req.cpuSrc, req.skipRangeValidation}); }
        catch (...) { allSpans.resize(spanStart); failReq(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY); }
    }

    pool_core::PooledBufferRecycler::AcquiredBuffer sharedBuf{};
    if (combinedBytes > 0ull && FAILED(AcquireUploadBuffer(combinedBytes, sharedBuf))) sharedBuf = {};
    size_t bakedOk = 0u;
    for (const auto& b : outBaked) if (b.IsValid()) ++bakedOk;
    for (const auto& item : items) {
        const auto failItem = [&](DetileRejectReason reason, HRESULT hr) noexcept { ReportDetileItemFailure(requests, item.reqIndex, reason, hr, outResults); };
        const bool useShared = (item.batchOff != UINT64_MAX && sharedBuf.resource && sharedBuf.mapped);
        pool_core::PooledBufferRecycler::AcquiredBuffer ownBuf{};
        std::byte* dstPtr = nullptr;
        ComPtr<ID3D12Resource> res;
        D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0ull;
        if (useShared) {
            dstPtr = sharedBuf.mapped + item.batchOff; res = sharedBuf.resource;
            gpuBase = sharedBuf.resource->GetGPUVirtualAddress() + item.batchOff;
        } else {
            const HRESULT hr = AcquireUploadBuffer(item.packedBytes, ownBuf);
            if (FAILED(hr) || !ownBuf.resource || !ownBuf.mapped) { failItem(DetileRejectReason::UnreadableOrError, FAILED(hr) ? hr : E_FAIL); continue; }
            dstPtr = ownBuf.mapped; res = ownBuf.resource; gpuBase = ownBuf.resource->GetGPUVirtualAddress();
        }
        const auto* spans = allSpans.data() + item.spanStart;
        const bool ok = CopyDetileSpansToUpload(item.cpuSrc, item.skipVal, spans, item.count, dstPtr);
        if (!useShared) UnmapIfDedicatedUpload(ownBuf, ok ? item.packedBytes : 0ull);
        if (!ok) { failItem(DetileRejectReason::UnreadableOrError, HRESULT_FROM_WIN32(ERROR_NOACCESS)); continue; }
        BakedUploadInput baked{};
        baked.uploadResource = std::move(res); baked.gpuBase = gpuBase;
        baked.totalPackedBytes = item.packedBytes; baked.totalRawSrcBytes = item.rawBytes;
        baked.firstSubresource = item.firstSub; baked.subresourceCount = item.count;
        try {
            baked.subresourceOffsets.resize(item.count); baked.subresourceRawBytes.resize(item.count);
            for (UINT i = 0u; i < item.count; ++i) {
                baked.subresourceOffsets[i] = spans[i].uploadSliceOffset;
                baked.subresourceRawBytes[i] = spans[i].umaReadBytes;
            }
        } catch (...) { failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY); continue; }
        outBaked[item.reqIndex] = std::move(baked);
        if (outResults) outResults[item.reqIndex] = S_OK;
        ++bakedOk;
    }
    UnmapIfDedicatedUpload(sharedBuf, bakedOk > 0u ? combinedBytes : 0ull);
    return (bakedOk > 0u) ? S_OK : DXGI_ERROR_UNSUPPORTED;
}

UINT64 Rdna2DetileCs::TrimIdleChunks(bool dropActiveIfIdle, UINT64* outFreedUavBytes) noexcept
{
    const UINT64 target = dropActiveIfIdle ? 0ull : (2ull * 1024ull * 1024ull);
    const UINT64 freedUpload = uploadRecycler_.TrimToBytes(target);
    const UINT64 freedUav = uavRecycler_.TrimToBytes(target);
    if (outFreedUavBytes) *outFreedUavBytes = freedUav;
    return freedUpload;
}

Rdna2DetileCs::Stats Rdna2DetileCs::SnapshotStats() const noexcept
{
    return Stats{
        uploads_.load(std::memory_order_relaxed),
        dispatches_.load(std::memory_order_relaxed),
        srcBytesCopied_.load(std::memory_order_relaxed),
        dstBytesDetiled_.load(std::memory_order_relaxed),
        uavPoolHits_.load(std::memory_order_relaxed),
        uavPoolMisses_.load(std::memory_order_relaxed),
        uploadPoolHits_.load(std::memory_order_relaxed),
        uploadPoolMisses_.load(std::memory_order_relaxed),
        barrierCalls_.load(std::memory_order_relaxed),
        barrierTransitions_.load(std::memory_order_relaxed),
        batchCalls_.load(std::memory_order_relaxed),
        psoSetCalls_.load(std::memory_order_relaxed),
        psoCacheHits_.load(std::memory_order_relaxed),
        psoCompilations_.load(std::memory_order_relaxed),
        bakedInputsUsed_.load(std::memory_order_relaxed),
        bakedInputBytes_.load(std::memory_order_relaxed),
    };
}

// ---------------------------------------------------------------------------
// Rdna2DetilePsoWarmup
// ---------------------------------------------------------------------------

Rdna2DetilePsoWarmup::~Rdna2DetilePsoWarmup() noexcept { Shutdown(); }

HRESULT Rdna2DetilePsoWarmup::Start(ID3D12Device* device) noexcept
{
    if (!device) return E_INVALIDARG;
    std::lock_guard<std::mutex> tLock(threadMutex_);
    {
        std::lock_guard<std::mutex> sLock(stateMutex_);
        if (started_.load(std::memory_order_relaxed)) return (targetDevice_ == device) ? S_OK : E_UNEXPECTED;
        targetDevice_ = device;
        done_ = false;
        status_ = E_PENDING;
        started_.store(true, std::memory_order_release);
    }
    const auto finishNow = [&](HRESULT hr, std::shared_ptr<Rdna2DetileCs::SharedDevicePsoEntry> built) noexcept {
        { std::lock_guard<std::mutex> sLock(stateMutex_); if (SUCCEEDED(hr)) entry_ = std::move(built); status_ = hr; done_ = true; }
        stateCv_.notify_all();
        return hr;
    };
    bool isBuilder = false;
    auto entry = Rdna2DetileCs::SharedDevicePsoEntry::AcquireOrCreate(device, isBuilder);
    if (!entry) return finishNow(E_OUTOFMEMORY, nullptr);
    if (!isBuilder && entry->IsCompleted()) {
        const HRESULT hr = entry->Wait();
        return finishNow(hr, std::move(entry));
    }
    try {
        worker_ = std::thread([this, entry, isBuilder]() noexcept {
            const HRESULT hr = isBuilder ? entry->Build() : entry->Wait();
            { std::lock_guard<std::mutex> sLock(stateMutex_); if (SUCCEEDED(hr)) entry_ = entry; status_ = hr; done_ = true; }
            stateCv_.notify_all();
        });
    } catch (...) {
        if (isBuilder) entry->FailBuild(E_OUTOFMEMORY);
        return finishNow(E_OUTOFMEMORY, nullptr);
    }
    return S_OK;
}

HRESULT Rdna2DetilePsoWarmup::Wait() noexcept
{
    HRESULT status = E_UNEXPECTED;
    {
        std::unique_lock<std::mutex> sLock(stateMutex_);
        if (!started_.load(std::memory_order_acquire)) return E_UNEXPECTED;
        stateCv_.wait(sLock, [this]() noexcept { return done_; });
        status = status_;
    }
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> tLock(threadMutex_);
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) toJoin = std::move(worker_);
    }
    JoinOrDetachThread(toJoin);
    return status;
}

void Rdna2DetilePsoWarmup::Shutdown() noexcept
{
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> tLock(threadMutex_);
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) toJoin = std::move(worker_);
        else if (worker_.joinable()) { try { worker_.detach(); } catch (...) {} }
    }
    JoinOrDetachThread(toJoin);
    std::shared_ptr<Rdna2DetileCs::SharedDevicePsoEntry> dropped;
    {
        std::lock_guard<std::mutex> sLock(stateMutex_);
        dropped = std::move(entry_);
        started_.store(false, std::memory_order_release);
        done_ = false;
        status_ = E_PENDING;
        targetDevice_ = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Rdna2AsyncTextureUploader
// ---------------------------------------------------------------------------

std::shared_ptr<Rdna2AsyncTextureUploader> Rdna2AsyncTextureUploader::Create(
    ID3D12Device* device, const Options& options) noexcept
{
    if (!device) return nullptr;
    try {
        auto inst = std::make_shared<Rdna2AsyncTextureUploader>();
        return SUCCEEDED(inst->Initialize(device, options)) ? inst : nullptr;
    } catch (...) {
        return nullptr;
    }
}

Rdna2AsyncTextureUploader::~Rdna2AsyncTextureUploader() noexcept { Shutdown(); }

HRESULT Rdna2AsyncTextureUploader::Initialize(ID3D12Device* device, const Options& options) noexcept
{
    if (!device) return E_INVALIDARG;
    if (ready_.load(std::memory_order_acquire)) return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
    std::lock_guard<std::mutex> lock(mutex_);
    if (ready_.load(std::memory_order_relaxed)) return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
    shutdownRequested_.store(false, std::memory_order_release);

    D3D12_COMMAND_LIST_TYPE chosenType = options.preferredQueueType;
    if (chosenType != D3D12_COMMAND_LIST_TYPE_COMPUTE && chosenType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        chosenType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    }
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qdesc{chosenType, options.queuePriority, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    HRESULT hr = device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(queue.GetAddressOf()));
    if (FAILED(hr) && chosenType == D3D12_COMMAND_LIST_TYPE_COMPUTE && options.allowDirectFallback) {
        chosenType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qdesc.Type = chosenType;
        hr = device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(queue.GetAddressOf()));
    }
    if (FAILED(hr) || !queue) return FAILED(hr) ? hr : E_FAIL;

    ComPtr<ID3D12Fence> fence;
    hr = device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    if (FAILED(hr) || !fence) return FAILED(hr) ? hr : E_FAIL;

    auto detiler = Rdna2DetileCs::Create(device);
    if (!detiler || !detiler->IsReady()) return E_FAIL;

    const size_t ringCount = (std::clamp)(options.ringSize, kMinRingSize, kMaxRingSize);
    std::vector<RingSlot> ring;
    try { ring.resize(ringCount); } catch (...) { return E_OUTOFMEMORY; }
    for (auto& slot : ring) {
        if (FAILED(hr = device->CreateCommandAllocator(chosenType, IID_PPV_ARGS(slot.allocator.GetAddressOf()))) || !slot.allocator) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        if (FAILED(hr = device->CreateCommandList(0u, chosenType, slot.allocator.Get(), nullptr, IID_PPV_ARGS(slot.list.GetAddressOf()))) || !slot.list) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        if (FAILED(hr = slot.list->Close())) return hr;
    }

    device_ = device;
    queue_ = std::move(queue);
    fence_ = std::move(fence);
    detiler_ = std::move(detiler);
    ring_ = std::move(ring);
    queueType_ = chosenType;
    nextSlotCursor_ = 0u;
    nextFenceValue_ = 1ull;
    lastSubmittedFence_.store(0ull, std::memory_order_release);
    lastCompletedFence_.store(0ull, std::memory_order_release);
    lastSubmitTickMs_.store(0ull, std::memory_order_release);
    executeCalls_.store(0ull, std::memory_order_release);
    ready_.store(true, std::memory_order_release);
    return S_OK;
}

bool Rdna2AsyncTextureUploader::IsReady() const noexcept
{
    return ready_.load(std::memory_order_acquire) && !shutdownRequested_.load(std::memory_order_acquire);
}

ID3D12CommandQueue* Rdna2AsyncTextureUploader::GetCommandQueue() const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.Get();
}

ID3D12Fence* Rdna2AsyncTextureUploader::GetFence() const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return fence_.Get();
}

UINT64 Rdna2AsyncTextureUploader::GetCompletedFenceValue() const noexcept
{
    ComPtr<ID3D12Fence> fence;
    { std::lock_guard<std::mutex> lock(mutex_); fence = fence_; }
    const UINT64 val = fence ? fence->GetCompletedValue() : UINT64_MAX;
    return (val != UINT64_MAX) ? val : lastCompletedFence_.load(std::memory_order_acquire);
}

UINT64 Rdna2AsyncTextureUploader::GetLastSubmittedFenceValue() const noexcept
{
    return lastSubmittedFence_.load(std::memory_order_acquire);
}

void Rdna2AsyncTextureUploader::CollectCompletedLocked(
    UINT64 completedFence, bool deviceRemoved, std::vector<CompletedCallbackItem>& outCallbacks) noexcept
{
    std::vector<size_t> done;
    for (size_t i = 0u; i < ring_.size(); ++i) {
        if (ring_[i].inFlight && (deviceRemoved || ring_[i].fenceValue <= completedFence)) {
            try { done.push_back(i); } catch (...) { break; }
        }
    }
    std::sort(done.begin(), done.end(),
        [this](size_t a, size_t b) noexcept { return ring_[a].fenceValue < ring_[b].fenceValue; });
    UINT64 maxCompleted = lastCompletedFence_.load(std::memory_order_relaxed);
    for (size_t idx : done) {
        auto& slot = ring_[idx];
        if (!deviceRemoved && slot.fenceValue > maxCompleted) maxCompleted = slot.fenceValue;
        for (auto& cb : slot.completedCallbacks) {
            if (deviceRemoved) cb.completion.batchResult = DXGI_ERROR_DEVICE_REMOVED;
            if (cb.callback) { try { outCallbacks.push_back(std::move(cb)); } catch (...) {} }
        }
        slot.completedCallbacks.clear();
        slot.retainedResources.clear();
        slot.fenceValue = 0ull;
        slot.inFlight = false;
        batchesCompleted_.fetch_add(1u, std::memory_order_relaxed);
    }
    if (!deviceRemoved) lastCompletedFence_.store((std::max)(maxCompleted, completedFence), std::memory_order_release);
}

void Rdna2AsyncTextureUploader::DispatchCompletedCallbacks(std::vector<CompletedCallbackItem>& callbacks) noexcept
{
    for (auto& item : callbacks) {
        if (item.callback) { try { item.callback(item.completion); } catch (...) {} }
    }
    callbacks.clear();
}

size_t Rdna2AsyncTextureUploader::PollCompleted() noexcept
{
    std::vector<CompletedCallbackItem> callbacks;
    std::shared_ptr<Rdna2DetileCs> idleDetiler;
    size_t completedCount = 0u;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!fence_ || ring_.empty()) return 0u;
        const UINT64 raw = fence_->GetCompletedValue();
        const bool removed = (raw == UINT64_MAX);
        const UINT64 before = batchesCompleted_.load(std::memory_order_relaxed);
        CollectCompletedLocked(removed ? 0ull : raw, removed, callbacks);
        completedCount = static_cast<size_t>(batchesCompleted_.load(std::memory_order_relaxed) - before);
        const bool anyInFlight = std::any_of(ring_.begin(), ring_.end(),
            [](const RingSlot& s) noexcept { return s.inFlight; });
        if (!anyInFlight && detiler_) idleDetiler = detiler_;
    }
    DispatchCompletedCallbacks(callbacks);
    if (idleDetiler) {
        const UINT64 lastSubmit = lastSubmitTickMs_.load(std::memory_order_acquire);
        const bool longIdle = (lastSubmit != 0ull) && ((GetTickCount64() - lastSubmit) >= 2000ull);
        if (completedCount > 0u || longIdle) static_cast<void>(idleDetiler->TrimIdleChunks(longIdle));
    }
    return completedCount;
}

UINT64 Rdna2AsyncTextureUploader::TrimIdleStaging(bool dropActiveIfIdle) noexcept
{
    std::shared_ptr<Rdna2DetileCs> local;
    { std::lock_guard<std::mutex> lock(mutex_); local = detiler_; }
    return local ? local->TrimIdleChunks(dropActiveIfIdle) : 0ull;
}

HRESULT Rdna2AsyncTextureUploader::WaitForFence(UINT64 fenceValue, DWORD timeoutMs) noexcept
{
    if (fenceValue == 0ull) { PollCompleted(); return S_OK; }
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Device> device;
    { std::lock_guard<std::mutex> lock(mutex_); fence = fence_; device = device_; }
    if (!fence) return E_UNEXPECTED;
    const HRESULT hr = WaitForFenceProgress(fence.Get(), fenceValue, timeoutMs, device.Get());
    PollCompleted();
    return hr;
}

HRESULT Rdna2AsyncTextureUploader::QueueGpuWait(ID3D12CommandQueue* consumerQueue, UINT64 targetFenceValue) noexcept
{
    if (!consumerQueue) return E_POINTER;
    if (!IsReady()) return S_FALSE;
    if (targetFenceValue == 0ull && lastSubmittedFence_.load(std::memory_order_acquire) == 0ull) return S_OK;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> ownQueue;
    ComPtr<ID3D12Fence> fence;
    UINT64 waitVal = targetFenceValue;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ready_.load(std::memory_order_relaxed) || !fence_ || !queue_) return S_FALSE;
        if (waitVal == 0ull) waitVal = lastSubmittedFence_.load(std::memory_order_acquire);
        if (waitVal == 0ull) return S_OK;
        dev = device_; ownQueue = queue_; fence = fence_;
    }
    if (consumerQueue == ownQueue.Get()) return S_OK;
    const UINT64 completed = fence->GetCompletedValue();
    if (completed != UINT64_MAX && completed >= waitVal) return S_OK;
    if (dev) {
        ComPtr<ID3D12Device> cDev;
        const HRESULT hr = consumerQueue->GetDevice(IID_PPV_ARGS(cDev.GetAddressOf()));
        if (FAILED(hr)) return hr;
        if (!cDev) return E_UNEXPECTED;
        const HRESULT match = CheckFenceDeviceIdentity(cDev.Get(), dev.Get());
        if (FAILED(match)) return match;
        if (match == S_FALSE) return targetFenceValue == 0ull ? S_FALSE : E_INVALIDARG;
    }
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    return consumerQueue->Wait(fence.Get(), waitVal);
}

void Rdna2AsyncTextureUploader::SetUnpacedLoadingMode(bool unpaced) noexcept
{
    unpacedLoadingMode_.store(unpaced, std::memory_order_release);
}

HRESULT Rdna2AsyncTextureUploader::SubmitBatch(
    std::span<const TextureUploadJob> jobs, CompletionCallback completionCallback,
    UINT64* outFenceValue, std::vector<HRESULT>* outJobResults, bool* outDependencyWaitFailed) noexcept
{
    if (outFenceValue) *outFenceValue = 0ull;
    if (outJobResults) outJobResults->clear();
    if (outDependencyWaitFailed) *outDependencyWaitFailed = false;
    if (!IsReady()) return E_UNEXPECTED;
    if (jobs.empty()) {
        const UINT64 latest = lastSubmittedFence_.load(std::memory_order_acquire);
        if (outFenceValue) *outFenceValue = latest;
        if (completionCallback) {
            BatchCompletion empty{};
            empty.fenceValue = latest;
            try { completionCallback(empty); } catch (...) {}
        }
        return S_OK;
    }

    std::vector<Rdna2DetileCs::DetileUploadRequest> reqs;
    std::vector<HRESULT> jobResults;
    std::vector<Rdna2DetileCs::DetileRejectReason> rejectReasons;
    std::vector<uint64_t> userTags;
    try {
        reqs.resize(jobs.size());
        jobResults.assign(jobs.size(), E_FAIL);
        rejectReasons.assign(jobs.size(), Rdna2DetileCs::DetileRejectReason::NotReady);
        userTags.resize(jobs.size());
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    for (size_t i = 0u; i < jobs.size(); ++i) {
        const auto& j = jobs[i];
        userTags[i] = j.userTag;
        const bool hasBaked = (j.bakedInput && j.bakedInput->IsValid());
        reqs[i] = Rdna2DetileCs::DetileUploadRequest{
            j.destTexture, j.scarlettDesc, hasBaked ? nullptr : j.cpuSrc, j.currentState,
            j.firstSubresource, j.subresourceCount, j.skipRangeValidation, j.precomputedLayout,
            j.minBytesThreshold, j.precomputedNativeDesc, &rejectReasons[i],
            hasBaked ? j.bakedInput : nullptr};
    }

    constexpr DWORD kAcquireBudgetMs = 250u;
    const UINT64 acquireStarted = GetTickCount64();
    std::vector<CompletedCallbackItem> completedToDispatch;
    HRESULT result = E_FAIL;
    UINT64 signaledFence = 0ull;

    {
        std::lock_guard<std::mutex> submitLock(submitMutex_);
        for (;;) {
            UINT64 waitTarget = 0ull;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!IsReady() || !queue_ || !fence_ || !detiler_ || ring_.empty()) {
                    result = E_UNEXPECTED;
                    break;
                }
                const UINT64 raw = fence_->GetCompletedValue();
                const bool removed = (raw == UINT64_MAX);
                CollectCompletedLocked(removed ? 0ull : raw, removed, completedToDispatch);
                if (removed) { result = DXGI_ERROR_DEVICE_REMOVED; break; }

                bool anyInFlight = false;
                size_t slotIdx = SIZE_MAX;
                for (size_t off = 0u; off < ring_.size(); ++off) {
                    const size_t cand = (nextSlotCursor_ + off) % ring_.size();
                    if (ring_[cand].inFlight) {
                        anyInFlight = true;
                    } else if (slotIdx == SIZE_MAX) {
                        slotIdx = cand;
                    }
                }
                // Backpressure async detile ring when InternalL1 nears its ceiling so
                // concurrent batches drain and recycle UAVs instead of spiking over cap.
                if (slotIdx != SIZE_MAX && anyInFlight) {
                    if (const auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
                        const UINT64 internalSoftCap = (budget->InternalL1CeilingBytes() * 3ull) / 4ull;
                        if (budget->LiveInternalL1Bytes() >= internalSoftCap) {
                            slotIdx = SIZE_MAX;
                        }
                    }
                }
                if (slotIdx == SIZE_MAX) {
                    UINT64 oldest = UINT64_MAX;
                    for (const auto& s : ring_) {
                        if (s.inFlight && s.fenceValue < oldest) oldest = s.fenceValue;
                    }
                    waitTarget = (oldest == UINT64_MAX) ? 0ull : oldest;
                    if (!waitTarget) { result = E_UNEXPECTED; break; }
                    ringStalls_.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    auto& slot = ring_[slotIdx];
                    slot.retainedResources.clear();
                    slot.completedCallbacks.clear();
                    HRESULT hr = slot.allocator->Reset();
                    if (FAILED(hr) || FAILED(hr = slot.list->Reset(slot.allocator.Get(), nullptr))) {
                        result = hr;
                        break;
                    }
                    const HRESULT recHr = detiler_->RecordTextureDetileUploadBatch(
                        *slot.list.Get(), reqs.data(), reqs.size(), slot.retainedResources, jobResults.data());
                    size_t okCount = 0u;
                    for (HRESULT jhr : jobResults) { if (SUCCEEDED(jhr)) ++okCount; }
                    jobsSubmitted_.fetch_add(static_cast<UINT64>(jobs.size()), std::memory_order_relaxed);
                    if (FAILED(recHr) || okCount == 0u) {
                        (void)slot.list->Close();
                        slot.retainedResources.clear();
                        jobsRejected_.fetch_add(static_cast<UINT64>(jobs.size()), std::memory_order_relaxed);
                        result = FAILED(recHr) ? recHr : DXGI_ERROR_UNSUPPORTED;
                        break;
                    }
                    try {
                        slot.retainedResources.reserve(slot.retainedResources.size() + okCount);
                        for (size_t i = 0u; i < reqs.size(); ++i) {
                            if (!SUCCEEDED(jobResults[i]) || !reqs[i].destTexture) continue;
                            ID3D12Resource* tex = reqs[i].destTexture;
                            const bool seen = std::any_of(slot.retainedResources.begin(), slot.retainedResources.end(),
                                [tex](const ComPtr<ID3D12Resource>& r) noexcept { return r.Get() == tex; });
                            if (!seen) slot.retainedResources.emplace_back(tex);
                        }
                    } catch (...) {
                        (void)slot.list->Close();
                        slot.retainedResources.clear();
                        result = E_OUTOFMEMORY;
                        break;
                    }
                    if (FAILED(hr = slot.list->Close())) {
                        slot.retainedResources.clear();
                        result = hr;
                        break;
                    }
                    for (size_t i = 0u; i < reqs.size(); ++i) {
                        if (SUCCEEDED(jobResults[i]) && reqs[i].destTexture) {
                            hr = srv_backing::UmaReservedTilePool::Instance().QueueGpuWaitForResource(
                                reqs[i].destTexture, queue_.Get());
                            if (FAILED(hr)) break;
                        }
                    }
                    if (FAILED(hr)) {
                        if (outDependencyWaitFailed) *outDependencyWaitFailed = true;
                        slot.retainedResources.clear();
                        result = hr;
                        break;
                    }
                    ID3D12CommandList* lists[] = {slot.list.Get()};
                    queue_->ExecuteCommandLists(1u, lists);
                    const UINT64 fenceVal = nextFenceValue_++;
                    if (FAILED(hr = queue_->Signal(fence_.Get(), fenceVal))) {
                        slot.retainedResources.clear();
                        result = hr;
                        break;
                    }
                    if (completionCallback) {
                        try {
                            BatchCompletion comp{fenceVal, S_OK, jobResults, std::move(rejectReasons),
                                                 std::move(userTags), okCount};
                            slot.completedCallbacks.push_back(CompletedCallbackItem{std::move(completionCallback), std::move(comp)});
                        } catch (...) {}
                    }
                    slot.fenceValue = fenceVal;
                    slot.inFlight = true;
                    nextSlotCursor_ = (slotIdx + 1u) % ring_.size();
                    executeCalls_.fetch_add(1u, std::memory_order_relaxed);
                    batchesSubmitted_.fetch_add(1u, std::memory_order_relaxed);
                    jobsSucceeded_.fetch_add(static_cast<UINT64>(okCount), std::memory_order_relaxed);
                    jobsRejected_.fetch_add(static_cast<UINT64>(jobs.size() - okCount), std::memory_order_relaxed);
                    lastSubmittedFence_.store(fenceVal, std::memory_order_release);
                    lastSubmitTickMs_.store(GetTickCount64(), std::memory_order_release);
                    signaledFence = fenceVal;
                    result = S_OK;
                    break;
                }
            }
            DispatchCompletedCallbacks(completedToDispatch);
            const UINT64 elapsed = GetTickCount64() - acquireStarted;
            if (shutdownRequested_.load(std::memory_order_acquire) || elapsed >= kAcquireBudgetMs) {
                result = E_PENDING;
                break;
            }
            const HRESULT wHr = WaitForFence(waitTarget, static_cast<DWORD>(kAcquireBudgetMs - elapsed));
            if (FAILED(wHr)) {
                result = (wHr == HRESULT_FROM_WIN32(ERROR_TIMEOUT)) ? E_PENDING : wHr;
                break;
            }
        }
    }

    DispatchCompletedCallbacks(completedToDispatch);
    if (result == E_PENDING) std::fill(jobResults.begin(), jobResults.end(), E_PENDING);
    if (outJobResults) {
        try { *outJobResults = std::move(jobResults); } catch (...) {}
    }
    if (SUCCEEDED(result) && outFenceValue) *outFenceValue = signaledFence;
    return result;
}

void Rdna2AsyncTextureUploader::Shutdown() noexcept
{
    shutdownRequested_.store(true, std::memory_order_release);
    { std::lock_guard<std::mutex> submitLock(submitMutex_); }
    const UINT64 pending = lastSubmittedFence_.load(std::memory_order_acquire);
    if (pending > 0ull) (void)WaitForFence(pending, INFINITE);
    else (void)PollCompleted();

    std::vector<RingSlot> droppedRing;
    std::shared_ptr<Rdna2DetileCs> droppedDetiler;
    ComPtr<ID3D12Fence> droppedFence;
    ComPtr<ID3D12CommandQueue> droppedQueue;
    ComPtr<ID3D12Device> droppedDevice;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_.store(false, std::memory_order_release);
        droppedRing.swap(ring_);
        droppedDetiler = std::move(detiler_);
        droppedFence = std::move(fence_);
        droppedQueue = std::move(queue_);
        droppedDevice = std::move(device_);
        nextSlotCursor_ = 0u;
    }
    for (auto& slot : droppedRing) {
        slot.completedCallbacks.clear();
        slot.retainedResources.clear();
        slot.list.Reset();
        slot.allocator.Reset();
    }
}

Rdna2AsyncTextureUploader::Stats Rdna2AsyncTextureUploader::SnapshotStats() const noexcept
{
    Stats s{};
    s.batchesSubmitted = batchesSubmitted_.load(std::memory_order_relaxed);
    s.batchesCompleted = batchesCompleted_.load(std::memory_order_relaxed);
    s.jobsSubmitted = jobsSubmitted_.load(std::memory_order_relaxed);
    s.jobsSucceeded = jobsSucceeded_.load(std::memory_order_relaxed);
    s.jobsRejected = jobsRejected_.load(std::memory_order_relaxed);
    s.ringStalls = ringStalls_.load(std::memory_order_relaxed);
    s.lastSubmittedFence = lastSubmittedFence_.load(std::memory_order_acquire);
    s.lastCompletedFence = lastCompletedFence_.load(std::memory_order_acquire);
    s.executeCalls = executeCalls_.load(std::memory_order_relaxed);
    s.unpacedLoadingMode = unpacedLoadingMode_.load(std::memory_order_acquire);
    { std::lock_guard<std::mutex> lock(mutex_); s.activeQueueType = queueType_; }
    return s;
}

} // namespace pc_compat
