#include "rdna2_detile_cs.h"
#include "compute_wave32_dxil.h"

#include "../scarlett_vram_budget.h"
#include "../uma_upload/uma_upload_memory.h"

#include <d3d12sdklayers.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <cwchar>
#include <new>
#include <utility>
#include <vector>

namespace pc_compat {

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT64 AlignUpU64(UINT64 value, UINT64 alignment) noexcept
{
    return (value + alignment - 1ull) & ~(alignment - 1ull);
}

// {7B3C51D9-2E84-4F6A-B108-3E9D7A4C62F1}
constexpr GUID kDetileVramBudgetTagGuid = {
    0x7B3C51D9u, 0x2E84u, 0x4F6Au,
    {0xB1u, 0x08u, 0x3Eu, 0x9Du, 0x7Au, 0x4Cu, 0x62u, 0xF1u},
};

class DetileVramBudgetTag final : public IUnknown {
public:
    DetileVramBudgetTag(
        std::weak_ptr<pc_compat::ScarlettVramBudget> budget,
        UINT64 bytes,
        bool isStaging) noexcept
        : budget_(std::move(budget)), bytes_(bytes), isStaging_(isStaging)
    {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (IsEqualIID(iid, __uuidof(IUnknown))) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

    void Arm() noexcept { armed_ = true; }
    ULONG RefCount() const noexcept { return refs_.load(std::memory_order_acquire); }

private:
    ~DetileVramBudgetTag() noexcept
    {
        if (!armed_ || bytes_ == 0u) {
            return;
        }
        if (auto b = budget_.lock()) {
            if (isStaging_) {
                b->RecordStagingFree(bytes_);
            } else {
                b->RecordInternalL1Free(bytes_);
            }
        }
    }

    std::atomic<ULONG> refs_{1u};
    std::weak_ptr<pc_compat::ScarlettVramBudget> budget_;
    UINT64 bytes_ = 0u;
    bool isStaging_ = false;
    bool armed_ = false;
};

void TrackDetileObjectVram(ID3D12Object* obj, UINT64 bytes, bool isStaging) noexcept
{
    if (!obj || bytes == 0u) {
        return;
    }
    auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance();
    if (!budget) {
        return;
    }
    ComPtr<DetileVramBudgetTag> tag;
    tag.Attach(new (std::nothrow) DetileVramBudgetTag(budget, bytes, isStaging));
    if (!tag) {
        return;
    }
    const HRESULT hr = obj->SetPrivateDataInterface(kDetileVramBudgetTagGuid, tag.Get());
    if (SUCCEEDED(hr) && tag->RefCount() >= 2u) {
        if (isStaging) {
            budget->RecordStagingAlloc(bytes);
        } else {
            budget->RecordInternalL1Alloc(bytes);
        }
        tag->Arm();
    }
}

HRESULT LoadPinnedSystem32Module(const wchar_t* suffix, size_t suffixCharsWithNull, HMODULE& outModule) noexcept
{
    outModule = nullptr;
    wchar_t path[MAX_PATH]{};
    const UINT dirLen = GetSystemDirectoryW(path, MAX_PATH);
    if (dirLen == 0u || dirLen + suffixCharsWithNull > MAX_PATH) {
        return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
    }
    std::memcpy(path + dirLen, suffix, suffixCharsWithNull * sizeof(wchar_t));
    HMODULE loaded = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(loaded),
            &pinned)) {
        const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        FreeLibrary(loaded);
        return hr;
    }
    FreeLibrary(loaded);
    outModule = pinned;
    return S_OK;
}

struct SystemD3DCompilerProc {
    HRESULT status = E_FAIL;
    decltype(&D3DCompile) compile = nullptr;
};

const SystemD3DCompilerProc& GetSystemD3DCompiler() noexcept
{
    static const SystemD3DCompilerProc kProc = []() noexcept -> SystemD3DCompilerProc {
        SystemD3DCompilerProc proc{};
        constexpr wchar_t kSuffix[] = L"\\d3dcompiler_47.dll";
        HMODULE mod = nullptr;
        proc.status = LoadPinnedSystem32Module(kSuffix, ARRAYSIZE(kSuffix), mod);
        if (FAILED(proc.status)) {
            return proc;
        }
        proc.compile = std::bit_cast<decltype(&D3DCompile)>(GetProcAddress(mod, "D3DCompile"));
        proc.status = proc.compile ? S_OK : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        return proc;
    }();
    return kProc;
}

struct SystemD3D12SerializeProc {
    HRESULT status = E_FAIL;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeV1 = nullptr;
};

const SystemD3D12SerializeProc& GetSystemD3D12Serialize() noexcept
{
    static const SystemD3D12SerializeProc kProc = []() noexcept -> SystemD3D12SerializeProc {
        SystemD3D12SerializeProc proc{};
        constexpr wchar_t kSuffix[] = L"\\d3d12.dll";
        HMODULE mod = nullptr;
        proc.status = LoadPinnedSystem32Module(kSuffix, ARRAYSIZE(kSuffix), mod);
        if (FAILED(proc.status)) {
            return proc;
        }
        proc.serializeV1 = std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            GetProcAddress(mod, "D3D12SerializeRootSignature"));
        proc.status = proc.serializeV1 ? S_OK : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        return proc;
    }();
    return kProc;
}

// Clean-room cs_5_0 compute shader for RDNA2 1D/2D/Array/Cube/3D swizzle detiling.
// Matches uma_upload_detail::DetileSubresourceToStaging / rdna2::Pattern::encode and
// rdna2::Pattern3D::encode bit-for-bit across 256B/4KB/64KB (_S/_D/_R and _3D)
// microtiles, mip-tails, 1B/2B/4B/8B/16B elements, and B4G4R4A4->RGBA8 expansion.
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

bool ComputeYzBaseElems(
    uint y,
    uint z,
    uint is3d,
    uint isThin3d,
    out uint outYzBaseElems,
    out uint outYzBits,
    out uint outTileElems,
    out uint outXc,
    out uint outSlabBaseBytes)
{
    outXc = min(g_xCount, 8u);
    outYzBaseElems = 0u;
    outYzBits = 0u;
    outTileElems = 0u;
    outSlabBaseBytes = 0u;
    uint yc = min(g_yCount, 8u);
    if (is3d != 0u)
    {
        uint zc = min(g_zCount, 8u);
        outTileElems = 1u << (outXc + yc + zc);
        uint tz = z >> zc;
        uint lz = z & ((1u << zc) - 1u);
        outSlabBaseBytes = tz * g_slabStrideBytes;
        if (g_inMipTail != 0u)
        {
            uint lyTail = y + g_tailY;
            outYzBits = EncodeBitsBranchless(lyTail, g_yBitsPacked) | EncodeBitsBranchless(lz, g_zBitsPacked);
            return true;
        }
        if (g_tilesX == 0u || g_tilesY == 0u)
        {
            return false;
        }
        uint ty = y >> yc;
        uint ly = y & ((1u << yc) - 1u);
        outYzBaseElems = (ty * g_tilesX) * outTileElems;
        outYzBits = EncodeBitsBranchless(ly, g_yBitsPacked) | EncodeBitsBranchless(lz, g_zBitsPacked);
        return true;
    }
    outTileElems = 1u << (outXc + yc);
    outSlabBaseBytes = (isThin3d != 0u) ? (z * g_slabStrideBytes) : 0u;
    if (g_inMipTail != 0u)
    {
        uint lyTail = y + g_tailY;
        outYzBits = EncodeBitsBranchless(lyTail, g_yBitsPacked);
        return true;
    }
    if (g_tilesX == 0u)
    {
        return false;
    }
    uint ty2 = y >> yc;
    uint ly2 = y & ((1u << yc) - 1u);
    outYzBaseElems = (ty2 * g_tilesX) * outTileElems;
    outYzBits = EncodeBitsBranchless(ly2, g_yBitsPacked);
    return true;
}

uint ComputeSrcByteOffsetFromYz(
    uint x,
    uint yzBaseElems,
    uint yzBits,
    uint tileElems,
    uint xc,
    uint elemBytes,
    uint slabBaseBytes)
{
    uint tx = (g_inMipTail != 0u) ? 0u : (x >> xc);
    uint lx = (g_inMipTail != 0u) ? (x + g_tailX) : (x & ((1u << xc) - 1u));
    uint inTile = EncodeBitsBranchless(lx, g_xBitsPacked) | yzBits;
    uint inSlabBytes = (yzBaseElems + tx * tileElems + inTile) * elemBytes;
    if (inSlabBytes < g_tailBaseBytes)
    {
        return 0xFFFFFFFFu;
    }
    return slabBaseBytes + (inSlabBytes - g_tailBaseBytes);
}

[numthreads(8, 4, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    uint y = dtid.y;
    uint z = dtid.z;
    if (y >= g_heightElems || z >= g_depthSlices)
    {
        return;
    }

    uint elemBytes = g_elemBytesAndFlags & 0xFFu;
    uint is3d = (g_elemBytesAndFlags & 0x100u);
    uint expandB4G4R4A4 = (g_elemBytesAndFlags & 0x200u);
    uint isThin3d = (g_elemBytesAndFlags & 0x400u);
    uint dstRowBase = z * g_dstSlicePitch + y * g_dstRowPitch;
    uint yzBaseElems = 0u;
    uint yzBits = 0u;
    uint tileElems = 0u;
    uint xc = 0u;
    uint slabBaseBytes = 0u;
    bool addrValid = ComputeYzBaseElems(y, z, is3d, isThin3d, yzBaseElems, yzBits, tileElems, xc, slabBaseBytes);

    if (expandB4G4R4A4 != 0u)
    {
        uint x = dtid.x;
        if (x >= g_widthElems)
        {
            return;
        }
        uint dstOff = dstRowBase + x * 4u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 4u)
        {
            uint srcOff = addrValid ? ComputeSrcByteOffsetFromYz(x, yzBaseElems, yzBits, tileElems, xc, 2u, slabBaseBytes) : 0xFFFFFFFFu;
            uint packed = (srcOff <= g_srcLimitBytes && (g_srcLimitBytes - srcOff) >= 2u)
                ? ((g_src.Load(srcOff & ~3u) >> ((srcOff & 2u) * 8u)) & 0xFFFFu)
                : 0u;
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
        if (x >= g_widthElems)
        {
            return;
        }
        uint dstOff = dstRowBase + x * 16u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 16u)
        {
            uint srcOff = addrValid ? ComputeSrcByteOffsetFromYz(x, yzBaseElems, yzBits, tileElems, xc, 16u, slabBaseBytes) : 0xFFFFFFFFu;
            uint4 val = (srcOff <= g_srcLimitBytes && (g_srcLimitBytes - srcOff) >= 16u)
                ? g_src.Load4(srcOff)
                : uint4(0u, 0u, 0u, 0u);
            g_dst.Store4(dstOff, val);
        }
    }
    else if (elemBytes == 8u)
    {
        uint x = dtid.x;
        if (x >= g_widthElems)
        {
            return;
        }
        uint dstOff = dstRowBase + x * 8u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 8u)
        {
            uint srcOff = addrValid ? ComputeSrcByteOffsetFromYz(x, yzBaseElems, yzBits, tileElems, xc, 8u, slabBaseBytes) : 0xFFFFFFFFu;
            uint2 val = (srcOff <= g_srcLimitBytes && (g_srcLimitBytes - srcOff) >= 8u)
                ? g_src.Load2(srcOff)
                : uint2(0u, 0u);
            g_dst.Store2(dstOff, val);
        }
    }
    else if (elemBytes == 4u)
    {
        uint x = dtid.x;
        if (x >= g_widthElems)
        {
            return;
        }
        uint dstOff = dstRowBase + x * 4u;
        if (dstOff <= g_dstLimitBytes && (g_dstLimitBytes - dstOff) >= 4u)
        {
            uint srcOff = addrValid ? ComputeSrcByteOffsetFromYz(x, yzBaseElems, yzBits, tileElems, xc, 4u, slabBaseBytes) : 0xFFFFFFFFu;
            uint val = (srcOff <= g_srcLimitBytes && (g_srcLimitBytes - srcOff) >= 4u)
                ? g_src.Load(srcOff)
                : 0u;
            g_dst.Store(dstOff, val);
        }
    }
    else if (elemBytes == 2u)
    {
        uint wordX = dtid.x;
        uint x0 = wordX * 2u;
        if (x0 >= g_widthElems)
        {
            return;
        }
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
        if (x0 >= g_widthElems)
        {
            return;
        }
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
                        if (aligned != cachedAligned)
                        {
                            cachedAligned = aligned;
                            cachedWord = g_src.Load(aligned);
                        }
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

struct CompiledDetileBytecode {
    HRESULT status = E_FAIL;
    std::vector<uint8_t> bytecode;
};

std::atomic<UINT64> gBytecodeCompileCount{0u};
std::atomic<UINT64> gPsoCompileCount{0u};

const CompiledDetileBytecode& GetCompiledDetileBytecode() noexcept
{
    static const CompiledDetileBytecode kCached = []() noexcept -> CompiledDetileBytecode {
        CompiledDetileBytecode out{};
        const auto& compiler = GetSystemD3DCompiler();
        if (FAILED(compiler.status) || !compiler.compile) {
            out.status = FAILED(compiler.status) ? compiler.status : E_FAIL;
            return out;
        }
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = compiler.compile(
            kRdna2DetileHlsl,
            sizeof(kRdna2DetileHlsl) - 1u,
            "rdna2_detile_cs.hlsl",
            nullptr,
            nullptr,
            "main",
            "cs_5_0",
            D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS,
            0u,
            code.GetAddressOf(),
            errors.GetAddressOf());
        if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
            out.status = FAILED(hr) ? hr : E_FAIL;
            return out;
        }
        try {
            const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
            out.bytecode.assign(bytes, bytes + code->GetBufferSize());
            out.status = S_OK;
            gBytecodeCompileCount.fetch_add(1u, std::memory_order_relaxed);
        } catch (...) {
            out.status = E_OUTOFMEMORY;
        }
        return out;
    }();
    return kCached;
}

constexpr UINT32 kDetileFlag3D = 0x100u;
constexpr UINT32 kDetileFlagExpandB4G4R4A4 = 0x200u;
constexpr UINT32 kDetileFlagThin3D = 0x400u;

struct DetileRootConstants {
    UINT32 widthElems = 0u;
    UINT32 heightElems = 0u;
    UINT32 dstRowPitch = 0u;
    UINT32 tilesX = 0u;
    UINT32 tilesY = 0u;
    UINT32 inMipTail = 0u;
    UINT32 srcLimitBytes = 0u;
    UINT32 dstLimitBytes = 0u;
    UINT32 depthSlices = 1u;
    UINT32 dstSlicePitch = 0u;
    UINT32 elemBytesAndFlags = 0u;
    UINT32 xCount = 0u;
    UINT32 yCount = 0u;
    UINT32 zCount = 0u;
    UINT32 xBitsPacked = 0u;
    UINT32 yBitsPacked = 0u;
    UINT32 zBitsPacked = 0u;
    UINT32 tailX = 0u;
    UINT32 tailY = 0u;
    UINT32 tailBaseBytes = 0u;
    UINT32 slabStrideBytes = 0u;
};
static_assert(sizeof(DetileRootConstants) == 21u * sizeof(UINT32));
constexpr UINT kPerMipDetileRootConstantCount = 10u;
constexpr UINT kTailDetileRootConstantOffset = 17u;
constexpr UINT kTailDetileRootConstantCount = 4u;

struct SerializedDetileRootSignature {
    HRESULT status = E_FAIL;
    std::vector<uint8_t> blob;
};

const SerializedDetileRootSignature& GetSerializedDetileRootSignature() noexcept
{
    static const SerializedDetileRootSignature kCached = []() noexcept -> SerializedDetileRootSignature {
        SerializedDetileRootSignature out{};
        const auto& serializer = GetSystemD3D12Serialize();
        if (FAILED(serializer.status) || !serializer.serializeV1) {
            out.status = FAILED(serializer.status) ? serializer.status : E_FAIL;
            return out;
        }

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0u;
        params[0].Constants.RegisterSpace = 0u;
        params[0].Constants.Num32BitValues = static_cast<UINT>(sizeof(DetileRootConstants) / sizeof(UINT32));
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.ShaderRegister = 0u;
        params[1].Descriptor.RegisterSpace = 0u;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor.ShaderRegister = 0u;
        params[2].Descriptor.RegisterSpace = 0u;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = ARRAYSIZE(params);
        rsDesc.pParameters = params;
        rsDesc.NumStaticSamplers = 0u;
        rsDesc.pStaticSamplers = nullptr;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rsBlob;
        ComPtr<ID3DBlob> rsError;
        const HRESULT hr = serializer.serializeV1(
            &rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, rsBlob.GetAddressOf(), rsError.GetAddressOf());
        if (FAILED(hr) || !rsBlob || rsBlob->GetBufferSize() == 0u) {
            out.status = FAILED(hr) ? hr : E_FAIL;
            return out;
        }
        try {
            const auto* bytes = static_cast<const uint8_t*>(rsBlob->GetBufferPointer());
            out.blob.assign(bytes, bytes + rsBlob->GetBufferSize());
            out.status = S_OK;
        } catch (...) {
            out.status = E_OUTOFMEMORY;
        }
        return out;
    }();
    return kCached;
}

bool PackPattern2D(const rdna2::Pattern& pat, UINT32& outXPacked, UINT32& outYPacked) noexcept
{
    if (pat.xCount > 8u || pat.yCount > 8u) {
        return false;
    }
    UINT32 xPacked = 0u;
    for (UINT i = 0u; i < pat.xCount; ++i) {
        if (pat.xBits[i] >= 16u) {
            return false;
        }
        xPacked |= (pat.xBits[i] & 0xFu) << (i * 4u);
    }
    UINT32 yPacked = 0u;
    for (UINT i = 0u; i < pat.yCount; ++i) {
        if (pat.yBits[i] >= 16u) {
            return false;
        }
        yPacked |= (pat.yBits[i] & 0xFu) << (i * 4u);
    }
    outXPacked = xPacked;
    outYPacked = yPacked;
    return true;
}

bool PackPattern3D(
    const rdna2::Pattern3D& pat,
    UINT32& outXPacked,
    UINT32& outYPacked,
    UINT32& outZPacked) noexcept
{
    if (pat.xCount > 8u || pat.yCount > 8u || pat.zCount > 8u) {
        return false;
    }
    UINT32 xPacked = 0u;
    for (UINT i = 0u; i < pat.xCount; ++i) {
        if (pat.xBits[i] >= 16u) {
            return false;
        }
        xPacked |= (pat.xBits[i] & 0xFu) << (i * 4u);
    }
    UINT32 yPacked = 0u;
    for (UINT i = 0u; i < pat.yCount; ++i) {
        if (pat.yBits[i] >= 16u) {
            return false;
        }
        yPacked |= (pat.yBits[i] & 0xFu) << (i * 4u);
    }
    UINT32 zPacked = 0u;
    for (UINT i = 0u; i < pat.zCount; ++i) {
        if (pat.zBits[i] >= 16u) {
            return false;
        }
        zPacked |= (pat.zBits[i] & 0xFu) << (i * 4u);
    }
    outXPacked = xPacked;
    outYPacked = yPacked;
    outZPacked = zPacked;
    return true;
}

bool IsUploadableDestinationHeap(ID3D12Resource& dest) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    if (FAILED(dest.GetHeapProperties(&heap, nullptr))) {
        return false;
    }
    if (heap.Type == D3D12_HEAP_TYPE_DEFAULT) {
        return true;
    }
    return heap.Type == D3D12_HEAP_TYPE_CUSTOM &&
           heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
           (heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 ||
            heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L1);
}

bool IsComputeCompatibleState(D3D12_RESOURCE_STATES state) noexcept
{
    constexpr D3D12_RESOURCE_STATES kPixelOnlyMask =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_RENDER_TARGET |
        D3D12_RESOURCE_STATE_DEPTH_WRITE |
        D3D12_RESOURCE_STATE_DEPTH_READ |
        D3D12_RESOURCE_STATE_STREAM_OUT |
        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
        D3D12_RESOURCE_STATE_INDEX_BUFFER |
        D3D12_RESOURCE_STATE_RESOLVE_DEST |
        D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    return (state & kPixelOnlyMask) == 0;
}

struct SubresourceDetileSpan {
    UINT subresource = 0u;
    UINT level = 0u;
    UINT slice = 0u;
    size_t umaOffsetBytes = 0u;
    size_t umaReadBytes = 0u;
    UINT64 uploadSliceOffset = 0ull;
    uint64_t validatedCpuVa = 0ull;
    UINT slabCount = 1u;
    size_t slabCopyBytes = 0u;
    size_t slabUmaStrideBytes = 0u;
};

bool ComputeSubresourceSlabParams(
    const ScarlettTextureLayout& layout,
    const ScarlettMipLayout& mip,
    UINT& outSlabCount,
    size_t& outSlabCopyBytes,
    size_t& outSlabUmaStrideBytes,
    size_t& outPackedBytes) noexcept
{
    outSlabCount = 1u;
    outSlabCopyBytes = 0u;
    outSlabUmaStrideBytes = 0u;
    outPackedBytes = 0u;
    const bool isThick3d = (layout.volume && layout.pattern3d != nullptr);
    const bool isThin3d = (layout.volume && layout.pattern2d != nullptr);
    if (isThick3d) {
        const UINT tileD = layout.pattern3d->depth();
        if (tileD == 0u || mip.realDepth == 0u) {
            return false;
        }
        outSlabCount = (mip.realDepth + tileD - 1u) / tileD;
        outSlabCopyBytes = mip.inMipTail
            ? static_cast<size_t>(layout.baseAlignmentBytes)
            : (mip.slice2DSizeBytes * static_cast<size_t>(tileD));
        outSlabUmaStrideBytes = (outSlabCount > 1u) ? layout.arrayStrideBytes : outSlabCopyBytes;
    } else if (isThin3d) {
        if (mip.realDepth == 0u) {
            return false;
        }
        outSlabCount = mip.realDepth;
        outSlabCopyBytes = mip.slice2DSizeBytes;
        outSlabUmaStrideBytes = (outSlabCount > 1u) ? layout.arrayStrideBytes : outSlabCopyBytes;
    } else {
        outSlabCount = 1u;
        outSlabCopyBytes = mip.slice2DSizeBytes;
        outSlabUmaStrideBytes = outSlabCopyBytes;
    }
    if (outSlabCount == 0u || outSlabCopyBytes == 0u ||
        outSlabCopyBytes > SIZE_MAX / static_cast<size_t>(outSlabCount)) {
        return false;
    }
    outPackedBytes = outSlabCopyBytes * static_cast<size_t>(outSlabCount);
    return true;
}

bool ValidateSubresourceDetileSpan(
    UINT_PTR srcBaseAddr,
    bool skipRangeValidation,
    SubresourceDetileSpan& span) noexcept
{
    if (span.slabCount == 0u || span.slabCopyBytes == 0u) {
        return false;
    }
    const bool singleContiguous =
        (span.slabCount == 1u) || (span.slabUmaStrideBytes == span.slabCopyBytes);
    if (singleContiguous) {
        if (span.umaOffsetBytes > UINTPTR_MAX - srcBaseAddr ||
            span.umaReadBytes > UINTPTR_MAX - (srcBaseAddr + span.umaOffsetBytes)) {
            return false;
        }
        if (!skipRangeValidation) {
            const void* spanPtr = reinterpret_cast<const void*>(srcBaseAddr + span.umaOffsetBytes);
            uint64_t validatedCpuVa = 0ull;
            if (!uma_upload::FastIsUmaRangeReadableZeroExcept(
                    static_cast<uint64_t>(reinterpret_cast<UINT_PTR>(spanPtr)),
                    span.umaReadBytes,
                    &validatedCpuVa) ||
                validatedCpuVa == 0ull) {
                return false;
            }
            span.validatedCpuVa = validatedCpuVa;
        }
        return true;
    }

    for (UINT s = 0u; s < span.slabCount; ++s) {
        if (span.slabUmaStrideBytes > 0u &&
            static_cast<size_t>(s) > (SIZE_MAX - span.umaOffsetBytes) / span.slabUmaStrideBytes) {
            return false;
        }
        const size_t slabOff = span.umaOffsetBytes + static_cast<size_t>(s) * span.slabUmaStrideBytes;
        if (slabOff > UINTPTR_MAX - srcBaseAddr ||
            span.slabCopyBytes > UINTPTR_MAX - (srcBaseAddr + slabOff)) {
            return false;
        }
        if (!skipRangeValidation) {
            const void* slabPtr = reinterpret_cast<const void*>(srcBaseAddr + slabOff);
            uint64_t validatedCpuVa = 0ull;
            if (!uma_upload::FastIsUmaRangeReadableZeroExcept(
                    static_cast<uint64_t>(reinterpret_cast<UINT_PTR>(slabPtr)),
                    span.slabCopyBytes,
                    &validatedCpuVa) ||
                validatedCpuVa == 0ull) {
                return false;
            }
            if (s == 0u) {
                span.validatedCpuVa = validatedCpuVa;
            }
        }
    }
    return true;
}

bool CopySubresourceDetileSpan(
    UINT_PTR srcBaseAddr,
    bool skipRangeValidation,
    const SubresourceDetileSpan& span,
    std::byte* dstPtr) noexcept
{
    const bool singleContiguous =
        (span.slabCount == 1u) || (span.slabUmaStrideBytes == span.slabCopyBytes);
    if (singleContiguous) {
        const void* spanPtr = skipRangeValidation
            ? reinterpret_cast<const void*>(srcBaseAddr + span.umaOffsetBytes)
            : reinterpret_cast<const void*>(static_cast<uintptr_t>(span.validatedCpuVa));
        const bool ok = uma_upload_detail::CopyUmaBytesGuarded(spanPtr, dstPtr, span.umaReadBytes);
        if (!ok) {
            if (!skipRangeValidation) {
                const uint64_t origVa = static_cast<uint64_t>(srcBaseAddr + span.umaOffsetBytes);
                uma_upload_detail::InvalidateUmaIntervalCacheSlot(origVa);
                if (span.validatedCpuVa != origVa) {
                    uma_upload_detail::InvalidateUmaIntervalCacheSlot(span.validatedCpuVa);
                }
            }
            return false;
        }
    } else {
        for (UINT s = 0u; s < span.slabCount; ++s) {
            const size_t slabOff = span.umaOffsetBytes + static_cast<size_t>(s) * span.slabUmaStrideBytes;
            const uint64_t origVa = static_cast<uint64_t>(srcBaseAddr + slabOff);
            const void* slabPtr = nullptr;
            uint64_t validatedCpuVa = origVa;
            if (skipRangeValidation) {
                slabPtr = reinterpret_cast<const void*>(srcBaseAddr + slabOff);
            } else if (s == 0u && span.validatedCpuVa != 0ull) {
                validatedCpuVa = span.validatedCpuVa;
                slabPtr = reinterpret_cast<const void*>(static_cast<uintptr_t>(validatedCpuVa));
            } else {
                if (!uma_upload::FastIsUmaRangeReadableZeroExcept(
                        origVa, span.slabCopyBytes, &validatedCpuVa) ||
                    validatedCpuVa == 0ull) {
                    return false;
                }
                slabPtr = reinterpret_cast<const void*>(static_cast<uintptr_t>(validatedCpuVa));
            }
            std::byte* slabDst = dstPtr + static_cast<size_t>(s) * span.slabCopyBytes;
            if (!uma_upload_detail::CopyUmaBytesGuarded(slabPtr, slabDst, span.slabCopyBytes)) {
                if (!skipRangeValidation) {
                    uma_upload_detail::InvalidateUmaIntervalCacheSlot(origVa);
                    if (validatedCpuVa != origVa) {
                        uma_upload_detail::InvalidateUmaIntervalCacheSlot(validatedCpuVa);
                    }
                }
                return false;
            }
        }
    }
    // Zero-pad tail up to 4-byte boundary for safe ByteAddressBuffer::Load on 1B/2B subresources.
    const size_t tailRem = span.umaReadBytes & 3u;
    if (tailRem != 0u) {
        std::memset(dstPtr + span.umaReadBytes, 0, 4u - tailRem);
    }
    return true;
}

bool IsDetileWave32EnvEnabled() noexcept
{
    wchar_t buf[8]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_COMPUTE_WAVE32", buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (len == 1u && buf[0] == L'0') {
        return false;
    }
    return true;
}

bool QueryDetileDeviceWave32Sm66(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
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
    const bool supported =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
        static_cast<UINT>(sm.HighestShaderModel) >= static_cast<UINT>(D3D_SHADER_MODEL_6_6) &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1))) &&
        opts1.WaveOps != FALSE &&
        opts1.WaveLaneCountMin <= 32u &&
        opts1.WaveLaneCountMax >= 32u;
    if (filterPushed && infoQueue) {
        infoQueue->PopStorageFilter();
    }
    return supported;
}

Rdna2DetileCs::DetileRejectReason ValidateDetileAndPackPatternByListType(
    D3D12_COMMAND_LIST_TYPE listType,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const ScarlettTextureLayout& layout,
    UINT firstSubresource,
    UINT subresourceCount,
    UINT64 minBytesThreshold,
    const D3D12_RESOURCE_DESC* precomputedNativeDesc,
    UINT64* outTotalSwizzledBytes,
    UINT32* outXPacked,
    UINT32* outYPacked,
    UINT32* outZPacked) noexcept
{
    if (outTotalSwizzledBytes) {
        *outTotalSwizzledBytes = 0ull;
    }
    if (outXPacked) *outXPacked = 0u;
    if (outYPacked) *outYPacked = 0u;
    if (outZPacked) *outZPacked = 0u;

    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return Rdna2DetileCs::DetileRejectReason::ListType;
    }
    if ((!layout.pattern2d && !layout.pattern3d) ||
        (!layout.volume && !layout.pattern2d)) {
        return Rdna2DetileCs::DetileRejectReason::VolumeOrLinear;
    }
    const UINT elemBytes = layout.format.bytes;
    if (elemBytes != 1u && elemBytes != 2u && elemBytes != 4u && elemBytes != 8u && elemBytes != 16u) {
        return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
    }
    const bool isThick3d = (layout.volume && layout.pattern3d != nullptr);
    UINT32 xPacked = 0u;
    UINT32 yPacked = 0u;
    UINT32 zPacked = 0u;
    if (isThick3d) {
        if (!PackPattern3D(*layout.pattern3d, xPacked, yPacked, zPacked)) {
            return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
        }
    } else if (!layout.pattern2d || !PackPattern2D(*layout.pattern2d, xPacked, yPacked)) {
        return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
    }

    const D3D12_RESOURCE_DESC nativeDesc =
        precomputedNativeDesc ? *precomputedNativeDesc : destTexture.GetDesc();
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
    }
    const bool expandB4G4R4A4 =
        uma_upload_detail::IsB4G4R4A4Expansion(scarlettDesc.Format, nativeDesc.Format);
    if (nativeDesc.Dimension != scarlettDesc.Dimension ||
        nativeDesc.Width != scarlettDesc.Width ||
        nativeDesc.Height != scarlettDesc.Height ||
        nativeDesc.DepthOrArraySize != scarlettDesc.DepthOrArraySize ||
        nativeDesc.SampleDesc.Count > 1u ||
        scarlettDesc.SampleDesc.Count > 1u ||
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        uma_upload_detail::IsDepthOrMultiPlaneFormat(nativeDesc.Format) ||
        uma_upload_detail::IsDepthOrMultiPlaneFormat(scarlettDesc.Format) ||
        !IsUploadableDestinationHeap(destTexture)) {
        return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
    }

    const rdna2::Format srcFmt = rdna2::describe(scarlettDesc.Format);
    const rdna2::Format dstFmt = rdna2::describe(nativeDesc.Format);
    if (srcFmt.bytes == 0u || dstFmt.bytes == 0u) {
        return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
    }
    if (!expandB4G4R4A4 && (srcFmt.bytes != dstFmt.bytes || srcFmt.texels != dstFmt.texels)) {
        return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
    }

    const UINT nativeMips = nativeDesc.MipLevels;
    const UINT nativeSlices = layout.volume ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
    if (nativeMips == 0u || nativeSlices == 0u) {
        return Rdna2DetileCs::DetileRejectReason::SubresourceRange;
    }
    const UINT totalNativeSubresources = nativeMips * nativeSlices;
    if (firstSubresource >= totalNativeSubresources) {
        return Rdna2DetileCs::DetileRejectReason::SubresourceRange;
    }
    const UINT count = (subresourceCount == UINT_MAX)
        ? (totalNativeSubresources - firstSubresource)
        : subresourceCount;
    if (count == 0u || count > totalNativeSubresources - firstSubresource) {
        return Rdna2DetileCs::DetileRejectReason::SubresourceRange;
    }

    UINT64 totalSwizzledBytes = 0ull;
    for (UINT i = 0u; i < count; ++i) {
        const UINT sub = firstSubresource + i;
        const UINT level = sub % nativeMips;
        const UINT slice = layout.volume ? 0u : (sub / nativeMips);
        if (level >= layout.mipLevels || level >= std::size(layout.mips) || slice >= layout.slices) {
            return Rdna2DetileCs::DetileRejectReason::SubresourceRange;
        }
        const auto& mip = layout.mips[level];
        if (mip.slice2DSizeBytes == 0u || mip.widthElements == 0u || mip.heightElements == 0u) {
            return Rdna2DetileCs::DetileRejectReason::SubresourceRange;
        }
        UINT64 subSwizzledBytes = 0ull;
        if (isThick3d) {
            const auto& pat3 = *layout.pattern3d;
            if (mip.realDepth == 0u || mip.paddedDepth < mip.realDepth ||
                mip.paddedDepth < pat3.depth() || (mip.paddedDepth % pat3.depth()) != 0u) {
                return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
            }
            const UINT64 slabCount =
                static_cast<UINT64>((mip.realDepth + pat3.depth() - 1u) / pat3.depth());
            if (mip.inMipTail) {
                if (mip.widthElements > pat3.width() || mip.heightElements > pat3.height() ||
                    mip.tailX > pat3.width() - mip.widthElements ||
                    mip.tailY > pat3.height() - mip.heightElements ||
                    layout.baseAlignmentBytes == 0u) {
                    return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
                }
                subSwizzledBytes = static_cast<UINT64>(layout.baseAlignmentBytes) * slabCount;
            } else {
                if (mip.pitchElements < pat3.width() || (mip.pitchElements % pat3.width()) != 0u ||
                    mip.paddedHeightElements < pat3.height() || (mip.paddedHeightElements % pat3.height()) != 0u) {
                    return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
                }
                subSwizzledBytes = static_cast<UINT64>(mip.slice2DSizeBytes) *
                                   static_cast<UINT64>(pat3.depth()) * slabCount;
            }
        } else {
            const auto& pat2 = *layout.pattern2d;
            if (mip.inMipTail) {
                if (mip.widthElements > pat2.width() || mip.heightElements > pat2.height() ||
                    mip.tailX > pat2.width() - mip.widthElements ||
                    mip.tailY > pat2.height() - mip.heightElements) {
                    return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
                }
            } else {
                if (mip.pitchElements < pat2.width() || (mip.pitchElements % pat2.width()) != 0u) {
                    return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
                }
            }
            const UINT64 sliceCount = layout.volume ? static_cast<UINT64>(mip.realDepth) : 1ull;
            if (sliceCount == 0ull) {
                return Rdna2DetileCs::DetileRejectReason::FormatOrDesc;
            }
            subSwizzledBytes = static_cast<UINT64>(mip.slice2DSizeBytes) * sliceCount;
        }
        if (subSwizzledBytes == 0ull ||
            subSwizzledBytes > Rdna2DetileCs::kMaxSingleDetileBytes ||
            subSwizzledBytes > UINT32_MAX ||
            totalSwizzledBytes > Rdna2DetileCs::kMaxSingleDetileBytes - subSwizzledBytes) {
            return Rdna2DetileCs::DetileRejectReason::ExceedsMaxBytes;
        }
        totalSwizzledBytes += subSwizzledBytes;
    }
    if (outTotalSwizzledBytes) {
        *outTotalSwizzledBytes = totalSwizzledBytes;
    }
    if (outXPacked) *outXPacked = xPacked;
    if (outYPacked) *outYPacked = yPacked;
    if (outZPacked) *outZPacked = zPacked;
    return (totalSwizzledBytes >= minBytesThreshold)
        ? Rdna2DetileCs::DetileRejectReason::Supported
        : Rdna2DetileCs::DetileRejectReason::BelowThreshold;
}

} // namespace

struct Rdna2DetileCs::SharedDevicePsoEntry {
    std::mutex mutex;
    std::condition_variable cv;
    bool completed = false;
    bool building = false;
    bool allowWave32 = true;
    bool usedWave32 = false;
    HRESULT status = E_PENDING;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pipelineState;
    ComPtr<ID3D12PipelineState> extendedPipelineState;

    struct RegistryKey {
        ID3D12Device* device = nullptr;
        bool allowWave32 = true;
    };

    static std::mutex& RegistryMutex() noexcept
    {
        static std::mutex m;
        return m;
    }

    static std::vector<std::pair<RegistryKey, std::weak_ptr<SharedDevicePsoEntry>>>& Registry() noexcept
    {
        static std::vector<std::pair<RegistryKey, std::weak_ptr<SharedDevicePsoEntry>>> r;
        return r;
    }

    static std::shared_ptr<SharedDevicePsoEntry> AcquireOrCreate(
        ID3D12Device* dev,
        bool& outIsBuilder) noexcept
    {
        outIsBuilder = false;
        if (!dev) {
            return nullptr;
        }
        const bool wantWave32 = IsDetileWave32EnvEnabled();
        std::lock_guard<std::mutex> regLock(RegistryMutex());
        auto& reg = Registry();
        reg.erase(
            std::remove_if(
                reg.begin(),
                reg.end(),
                [](const auto& kv) noexcept { return kv.second.expired(); }),
            reg.end());

        for (auto& kv : reg) {
            if (kv.first.device == dev && kv.first.allowWave32 == wantWave32) {
                if (auto existing = kv.second.lock()) {
                    std::lock_guard<std::mutex> entryLock(existing->mutex);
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
            created->allowWave32 = wantWave32;
            created->building = true;
            reg.emplace_back(RegistryKey{dev, wantWave32}, std::weak_ptr<SharedDevicePsoEntry>(created));
            outIsBuilder = true;
            return created;
        } catch (...) {
            return nullptr;
        }
    }

    bool IsCompleted() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        return completed;
    }

    HRESULT Wait() noexcept
    {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this]() noexcept { return completed; });
        return status;
    }

    void FailBuild(HRESULT hr) noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            status = FAILED(hr) ? hr : E_FAIL;
            building = false;
            completed = true;
        }
        cv.notify_all();
    }

    HRESULT Build() noexcept
    {
        HRESULT hr = S_OK;
        ComPtr<ID3D12RootSignature> rootSig;
        ComPtr<ID3D12PipelineState> pso;
        bool builtWave32 = false;

        const SerializedDetileRootSignature& rsBlob = GetSerializedDetileRootSignature();
        if (FAILED(rsBlob.status) || rsBlob.blob.empty()) {
            hr = FAILED(rsBlob.status) ? rsBlob.status : E_FAIL;
        }

        if (SUCCEEDED(hr)) {
            hr = device->CreateRootSignature(
                0u, rsBlob.blob.data(), rsBlob.blob.size(),
                IID_PPV_ARGS(rootSig.GetAddressOf()));
            if (SUCCEEDED(hr) && !rootSig) {
                hr = E_FAIL;
            }
        }

        if (SUCCEEDED(hr) && allowWave32 && QueryDetileDeviceWave32Sm66(device.Get())) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = rootSig.Get();
            psoDesc.CS.pShaderBytecode = compute_wave32::kRdna2DetileWave32Dxil;
            psoDesc.CS.BytecodeLength = sizeof(compute_wave32::kRdna2DetileWave32Dxil);
            const HRESULT w32Hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pso.GetAddressOf()));
            if (SUCCEEDED(w32Hr) && pso) {
                builtWave32 = true;
                gPsoCompileCount.fetch_add(1u, std::memory_order_relaxed);
            } else {
                pso.Reset();
            }
        }

        if (SUCCEEDED(hr) && !pso) {
            const auto& bytecode = GetCompiledDetileBytecode();
            if (FAILED(bytecode.status) || bytecode.bytecode.empty()) {
                hr = FAILED(bytecode.status) ? bytecode.status : E_FAIL;
            } else {
                D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
                psoDesc.pRootSignature = rootSig.Get();
                psoDesc.CS.pShaderBytecode = bytecode.bytecode.data();
                psoDesc.CS.BytecodeLength = bytecode.bytecode.size();
                hr = device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pso.GetAddressOf()));
                if (SUCCEEDED(hr) && !pso) {
                    hr = E_FAIL;
                }
                if (SUCCEEDED(hr)) {
                    gPsoCompileCount.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (SUCCEEDED(hr)) {
                rootSignature = std::move(rootSig);
                pipelineState = std::move(pso);
                usedWave32 = builtWave32;
            }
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
            std::lock_guard<std::mutex> lock(mutex);
            if (extendedPipelineState) {
                return extendedPipelineState.Get();
            }
            if (!usedWave32 && pipelineState) {
                extendedPipelineState = pipelineState;
                return extendedPipelineState.Get();
            }
            dev = device;
            rs = rootSignature;
        }
        if (!dev || !rs) {
            return nullptr;
        }
        const auto& bytecode = GetCompiledDetileBytecode();
        if (FAILED(bytecode.status) || bytecode.bytecode.empty()) {
            return nullptr;
        }
        ComPtr<ID3D12PipelineState> built;
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = rs.Get();
        psoDesc.CS.pShaderBytecode = bytecode.bytecode.data();
        psoDesc.CS.BytecodeLength = bytecode.bytecode.size();
        if (FAILED(dev->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(built.GetAddressOf()))) || !built) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (!extendedPipelineState) {
            extendedPipelineState = std::move(built);
        }
        return extendedPipelineState.Get();
    }
};

bool Rdna2DetileCs::IsEnvEnabled() noexcept
{
    static const bool kEnabled = []() noexcept -> bool {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_GPU_DETILE",
            buf,
            static_cast<DWORD>(ARRAYSIZE(buf)));
        if (len == 1u && buf[0] == L'0') {
            return false;
        }
        return true;
    }();
    return kEnabled;
}

bool Rdna2DetileCs::IsBakeInputsEnvEnabled() noexcept
{
    static const bool kEnabled = []() noexcept -> bool {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_ASYNC_DETILE_BAKE_INPUTS",
            buf,
            static_cast<DWORD>(ARRAYSIZE(buf)));
        if (len == 1u && buf[0] == L'0') {
            return false;
        }
        return true;
    }();
    return kEnabled;
}

UINT64 Rdna2DetileCs::DefaultMinGpuDetileBytes() noexcept
{
    static const UINT64 kThreshold = []() noexcept -> UINT64 {
        wchar_t buf[32]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_GPU_DETILE_MIN_BYTES",
            buf,
            static_cast<DWORD>(ARRAYSIZE(buf)));
        if (len > 0u && len < ARRAYSIZE(buf)) {
            wchar_t* end = nullptr;
            const unsigned long long parsed = std::wcstoull(buf, &end, 10);
            if (end != buf && *end == L'\0') {
                return (std::min)(static_cast<UINT64>(parsed), kMaxSingleDetileBytes);
            }
        }
        return kDefaultMinGpuDetileBytes;
    }();
    return kThreshold;
}

std::shared_ptr<Rdna2DetileCs> Rdna2DetileCs::Create(ID3D12Device* device) noexcept
{
    if (!device) {
        return nullptr;
    }
    try {
        auto inst = std::make_shared<Rdna2DetileCs>();
        if (FAILED(inst->Initialize(device))) {
            return nullptr;
        }
        return inst;
    } catch (...) {
        return nullptr;
    }
}

std::shared_ptr<Rdna2DetileCs> Rdna2DetileCs::CreateAsync(ID3D12Device* device) noexcept
{
    if (!device) {
        return nullptr;
    }
    try {
        auto inst = std::make_shared<Rdna2DetileCs>();
        if (FAILED(inst->StartAsyncWarmup(device))) {
            return nullptr;
        }
        return inst;
    } catch (...) {
        return nullptr;
    }
}

UINT64 Rdna2DetileCs::DiagnosticPsoCompileCount() noexcept
{
    return gPsoCompileCount.load(std::memory_order_acquire);
}

UINT64 Rdna2DetileCs::DiagnosticBytecodeCompileCount() noexcept
{
    return gBytecodeCompileCount.load(std::memory_order_acquire);
}

Rdna2DetileCs::MappedUploadChunk::~MappedUploadChunk() noexcept
{
    if (resource && data) {
        resource->Unmap(0u, nullptr);
        data = nullptr;
    }
}

Rdna2DetileCs::~Rdna2DetileCs() noexcept
{
    ShutdownWarmup();
    ready_.store(false, std::memory_order_release);
    std::vector<std::shared_ptr<MappedUploadChunk>> droppedUploads;
    std::shared_ptr<MappedUploadChunk> droppedActiveUpload;
    {
        std::lock_guard<std::mutex> lock(uploadPoolMutex_);
        droppedUploads.swap(retiredUploadChunks_);
        droppedActiveUpload = std::move(uploadChunk_);
        uploadChunkUsed_ = 0ull;
    }
    droppedUploads.clear();
    droppedActiveUpload.reset();

    std::vector<UavSlice> droppedUavRetired;
    ComPtr<ID3D12Resource> droppedActiveUav;
    std::vector<PooledUavEntry> droppedUavPool;
    {
        std::lock_guard<std::mutex> lock(uavPoolMutex_);
        droppedUavRetired.swap(retiredUavChunks_);
        droppedActiveUav = std::move(uavChunk_.resource);
        uavChunk_ = {};
        uavChunkUsed_ = 0ull;
        droppedUavPool.swap(uavPool_);
        uavPoolTotalBytes_ = 0ull;
    }
    droppedUavRetired.clear();
    droppedActiveUav.Reset();
    droppedUavPool.clear();

    extendedPipelineState_.Reset();
    pipelineState_.Reset();
    rootSignature_.Reset();
    sharedPsoEntry_.reset();
    device_.Reset();
}

void Rdna2DetileCs::JoinWarmupThread() noexcept
{
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(warmupThreadMutex_);
        if (warmupThread_.joinable() && warmupThread_.get_id() != std::this_thread::get_id()) {
            toJoin = std::move(warmupThread_);
        } else if (warmupThread_.joinable()) {
            try {
                warmupThread_.detach();
            } catch (...) {
            }
        }
    }
    if (toJoin.joinable()) {
        try {
            toJoin.join();
        } catch (...) {
            if (toJoin.joinable()) {
                try {
                    toJoin.detach();
                } catch (...) {
                }
            }
        }
    }
}

void Rdna2DetileCs::ShutdownWarmup() noexcept
{
    JoinWarmupThread();
}

HRESULT Rdna2DetileCs::StartAsyncWarmup(ID3D12Device* device) noexcept
{
    if (!device) {
        return E_INVALIDARG;
    }
    if (ready_.load(std::memory_order_acquire)) {
        return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
    }

    std::lock_guard<std::mutex> threadLock(warmupThreadMutex_);
    {
        std::lock_guard<std::mutex> initLock(initMutex_);
        if (ready_.load(std::memory_order_relaxed)) {
            return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
        }
        if (warmupStarted_.load(std::memory_order_relaxed)) {
            return (warmupDevice_ == device) ? S_OK : E_UNEXPECTED;
        }
        warmupDevice_ = device;
        warmupDone_ = false;
        warmupStatus_ = E_PENDING;
        warmupStarted_.store(true, std::memory_order_release);
    }

    bool isBuilder = false;
    auto entry = SharedDevicePsoEntry::AcquireOrCreate(device, isBuilder);
    if (!entry) {
        {
            std::lock_guard<std::mutex> initLock(initMutex_);
            warmupStatus_ = E_OUTOFMEMORY;
            warmupDone_ = true;
            warmupComplete_.store(true, std::memory_order_release);
        }
        initCv_.notify_all();
        return E_OUTOFMEMORY;
    }

    // Fast path: if another warm-up or Rdna2DetileCs instance on this device already
    // finished compiling the PSO, publish immediately without spawning a thread.
    if (!isBuilder && entry->IsCompleted()) {
        const HRESULT hr = entry->Wait();
        {
            std::lock_guard<std::mutex> initLock(initMutex_);
            if (SUCCEEDED(hr)) {
                device_ = entry->device;
                rootSignature_ = entry->rootSignature;
                pipelineState_ = entry->pipelineState;
                sharedPsoEntry_ = entry;
                usingWave32_.store(entry->usedWave32, std::memory_order_release);
                psoCacheHits_.fetch_add(1u, std::memory_order_relaxed);
                ready_.store(true, std::memory_order_release);
            }
            warmupStatus_ = hr;
            warmupDone_ = true;
            warmupComplete_.store(true, std::memory_order_release);
        }
        initCv_.notify_all();
        return hr;
    }

    try {
        warmupThread_ = std::thread([this, entry, isBuilder]() noexcept {
            const HRESULT hr = isBuilder ? entry->Build() : entry->Wait();
            {
                std::lock_guard<std::mutex> initLock(initMutex_);
                if (SUCCEEDED(hr)) {
                    device_ = entry->device;
                    rootSignature_ = entry->rootSignature;
                    pipelineState_ = entry->pipelineState;
                    sharedPsoEntry_ = entry;
                    usingWave32_.store(entry->usedWave32, std::memory_order_release);
                    if (isBuilder) {
                        psoCompilations_.fetch_add(1u, std::memory_order_relaxed);
                    } else {
                        psoCacheHits_.fetch_add(1u, std::memory_order_relaxed);
                    }
                    ready_.store(true, std::memory_order_release);
                }
                warmupStatus_ = hr;
                warmupDone_ = true;
                warmupComplete_.store(true, std::memory_order_release);
            }
            initCv_.notify_all();
        });
    } catch (...) {
        if (isBuilder) {
            entry->FailBuild(E_OUTOFMEMORY);
        }
        {
            std::lock_guard<std::mutex> initLock(initMutex_);
            warmupStatus_ = E_OUTOFMEMORY;
            warmupDone_ = true;
            warmupComplete_.store(true, std::memory_order_release);
        }
        initCv_.notify_all();
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

bool Rdna2DetileCs::IsWarmupComplete() const noexcept
{
    return warmupComplete_.load(std::memory_order_acquire) || ready_.load(std::memory_order_acquire);
}

HRESULT Rdna2DetileCs::WaitForWarmup() noexcept
{
    HRESULT status = E_UNEXPECTED;
    {
        std::unique_lock<std::mutex> initLock(initMutex_);
        if (!warmupStarted_.load(std::memory_order_acquire)) {
            return ready_.load(std::memory_order_acquire) ? S_OK : E_UNEXPECTED;
        }
        initCv_.wait(initLock, [this]() noexcept { return warmupDone_; });
        status = warmupStatus_;
    }
    JoinWarmupThread();
    return status;
}

HRESULT Rdna2DetileCs::Initialize(ID3D12Device* device) noexcept
{
    if (!device) {
        return E_INVALIDARG;
    }
    if (ready_.load(std::memory_order_acquire)) {
        return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
    }

    {
        std::unique_lock<std::mutex> initLock(initMutex_);
        if (ready_.load(std::memory_order_relaxed)) {
            return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
        }
        if (warmupStarted_.load(std::memory_order_relaxed)) {
            if (warmupDevice_ != device) {
                return E_UNEXPECTED;
            }
            initCv_.wait(initLock, [this]() noexcept { return warmupDone_; });
            const HRESULT status = warmupStatus_;
            initLock.unlock();
            JoinWarmupThread();
            return status;
        }
        warmupDevice_ = device;
        warmupDone_ = false;
        warmupStatus_ = E_PENDING;
        warmupStarted_.store(true, std::memory_order_release);
    }

    bool isBuilder = false;
    auto entry = SharedDevicePsoEntry::AcquireOrCreate(device, isBuilder);
    HRESULT hr = E_OUTOFMEMORY;
    if (entry) {
        hr = isBuilder ? entry->Build() : entry->Wait();
    }

    {
        std::lock_guard<std::mutex> initLock(initMutex_);
        if (SUCCEEDED(hr) && entry) {
            device_ = entry->device;
            rootSignature_ = entry->rootSignature;
            pipelineState_ = entry->pipelineState;
            usingWave32_.store(entry->usedWave32, std::memory_order_release);
            sharedPsoEntry_ = std::move(entry);
            if (isBuilder) {
                psoCompilations_.fetch_add(1u, std::memory_order_relaxed);
            } else {
                psoCacheHits_.fetch_add(1u, std::memory_order_relaxed);
            }
            ready_.store(true, std::memory_order_release);
        }
        warmupStatus_ = hr;
        warmupDone_ = true;
        warmupComplete_.store(true, std::memory_order_release);
    }
    initCv_.notify_all();
    return hr;
}

bool Rdna2DetileCs::IsReady() const noexcept
{
    return ready_.load(std::memory_order_acquire);
}

bool Rdna2DetileCs::IsUsingWave32Pipeline() const noexcept
{
    return usingWave32_.load(std::memory_order_acquire);
}

HRESULT Rdna2DetileCs::EnsureReadyForRecording() noexcept
{
    if (ready_.load(std::memory_order_acquire)) {
        return S_OK;
    }
    if (warmupStarted_.load(std::memory_order_acquire)) {
        const HRESULT hr = WaitForWarmup();
        if (SUCCEEDED(hr) && ready_.load(std::memory_order_acquire)) {
            return S_OK;
        }
        return FAILED(hr) ? hr : E_UNEXPECTED;
    }
    return E_UNEXPECTED;
}

ID3D12PipelineState* Rdna2DetileCs::ResolveDispatchPipelineState(bool needsExtended) noexcept
{
    if (!needsExtended || !usingWave32_.load(std::memory_order_acquire)) {
        return pipelineState_.Get();
    }
    std::lock_guard<std::mutex> lock(initMutex_);
    if (extendedPipelineState_) {
        return extendedPipelineState_.Get();
    }
    if (!sharedPsoEntry_) {
        return nullptr;
    }
    ID3D12PipelineState* pso = sharedPsoEntry_->EnsureExtendedPipelineState();
    if (pso) {
        extendedPipelineState_ = pso;
    }
    return extendedPipelineState_.Get();
}

Rdna2DetileCs::DetileRejectReason Rdna2DetileCs::CanDetileWithReason(
    ID3D12GraphicsCommandList& list,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const ScarlettTextureLayout& layout,
    UINT firstSubresource,
    UINT subresourceCount,
    UINT64 minBytesThreshold,
    const D3D12_RESOURCE_DESC* precomputedNativeDesc,
    UINT64* outTotalSwizzledBytes) noexcept
{
    return ValidateDetileAndPackPatternByListType(
        list.GetType(), destTexture, scarlettDesc, layout, firstSubresource, subresourceCount,
        minBytesThreshold, precomputedNativeDesc, outTotalSwizzledBytes,
        nullptr, nullptr, nullptr);
}

bool Rdna2DetileCs::CanDetile(
    ID3D12GraphicsCommandList& list,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const ScarlettTextureLayout& layout,
    UINT firstSubresource,
    UINT subresourceCount,
    UINT64 minBytesThreshold) noexcept
{
    return CanDetileWithReason(
               list, destTexture, scarlettDesc, layout,
               firstSubresource, subresourceCount, minBytesThreshold) == DetileRejectReason::Supported;
}

HRESULT Rdna2DetileCs::CreateMappedUploadChunk(UINT64 bytes, std::shared_ptr<MappedUploadChunk>& outChunk) noexcept
{
    outChunk.reset();
    if (!device_ || bytes == 0ull || bytes > kMaxSingleDetileBytes) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const D3D12_HEAP_PROPERTIES heap{
        D3D12_HEAP_TYPE_UPLOAD,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN,
        1u,
        1u};
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_BUFFER,
        0ull,
        bytes,
        1u,
        1u,
        1u,
        DXGI_FORMAT_UNKNOWN,
        {1u, 0u},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> res;
    HRESULT hr = device_->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(res.GetAddressOf()));
    if (FAILED(hr) || !res) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    void* mapped = nullptr;
    constexpr D3D12_RANGE noRead{0u, 0u};
    hr = res->Map(0u, &noRead, &mapped);
    if (FAILED(hr) || !mapped) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    try {
        auto chunk = std::make_shared<MappedUploadChunk>();
        chunk->gpuBase = res->GetGPUVirtualAddress();
        chunk->resource = std::move(res);
        chunk->data = static_cast<std::byte*>(mapped);
        chunk->capacityBytes = bytes;
        TrackDetileObjectVram(
            chunk->resource.Get(),
            AlignUpU64(bytes, 64ull * 1024ull),
            /*isStaging=*/true);
        outChunk = std::move(chunk);
    } catch (...) {
        res->Unmap(0u, nullptr);
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

HRESULT Rdna2DetileCs::AcquireUploadSlice(UINT64 bytes, UploadSlice& outSlice) noexcept
{
    outSlice = {};
    const UINT64 alignedBytes = AlignUpU64(bytes, 256ull);
    if (alignedBytes == 0ull || alignedBytes > kMaxSingleDetileBytes) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (alignedBytes <= kMaxPooledUploadBytes) {
        // Dropped chunk is destroyed AFTER uploadPoolMutex_ unlocks; if any worker thread
        // still holds an UploadSlice to it, MappedUploadChunk::~MappedUploadChunk defers
        // Unmap(0, nullptr) until the last shared_ptr holder drops it.
        std::shared_ptr<MappedUploadChunk> droppedChunk;
        {
            std::lock_guard<std::mutex> lock(uploadPoolMutex_);
            const UINT64 alignedOffset = AlignUpU64(uploadChunkUsed_, 256ull);
            if (!uploadChunk_ || !uploadChunk_->resource || !uploadChunk_->data ||
                alignedBytes > kUploadChunkBytes - alignedOffset) {
                // First try to recycle an idle retired chunk before evicting or allocating.
                // Both shared_ptr use_count() == 1 (zero in-flight UploadSlice CPU writers) AND
                // COM refcount == 1 (zero retainedResources / in-flight GPU batches) must hold.
                std::shared_ptr<MappedUploadChunk> recycled;
                for (size_t i = 0u; i < retiredUploadChunks_.size(); ++i) {
                    auto& cand = retiredUploadChunks_[i];
                    if (!cand || !cand->resource || !cand->data || cand.use_count() != 1) {
                        continue;
                    }
                    const ULONG refsAfterAdd = cand->resource->AddRef();
                    cand->resource->Release();
                    if (refsAfterAdd == 2u) {
                        recycled = std::move(cand);
                        if (uploadChunk_ && uploadChunk_->resource) {
                            cand = std::move(uploadChunk_);
                        } else {
                            retiredUploadChunks_.erase(
                                retiredUploadChunks_.begin() + static_cast<std::ptrdiff_t>(i));
                        }
                        break;
                    }
                }
                if (recycled) {
                    uploadChunk_ = std::move(recycled);
                    uploadChunkUsed_ = 0ull;
                } else {
                    if (uploadChunk_ && uploadChunk_->resource) {
                        try {
                            if (retiredUploadChunks_.size() >= kMaxRetiredUploadChunks) {
                                // Prefer dropping a retired chunk with no active CPU writers;
                                // even if all have active writers, dropping the pool's shared_ptr
                                // transfers final Unmap() ownership safely via RAII.
                                size_t evictIdx = 0u;
                                for (size_t i = 0u; i < retiredUploadChunks_.size(); ++i) {
                                    if (!retiredUploadChunks_[i] || retiredUploadChunks_[i].use_count() == 1) {
                                        evictIdx = i;
                                        break;
                                    }
                                }
                                droppedChunk = std::move(retiredUploadChunks_[evictIdx]);
                                retiredUploadChunks_.erase(
                                    retiredUploadChunks_.begin() + static_cast<std::ptrdiff_t>(evictIdx));
                            }
                            retiredUploadChunks_.push_back(std::move(uploadChunk_));
                        } catch (...) {
                            droppedChunk = std::move(uploadChunk_);
                        }
                    }
                    uploadChunk_.reset();
                    uploadChunkUsed_ = 0ull;
                    std::shared_ptr<MappedUploadChunk> freshChunk;
                    if (SUCCEEDED(CreateMappedUploadChunk(kUploadChunkBytes, freshChunk)) && freshChunk) {
                        uploadChunk_ = std::move(freshChunk);
                        uploadChunkUsed_ = 0ull;
                        uploadPoolMisses_.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
            const UINT64 offset = AlignUpU64(uploadChunkUsed_, 256ull);
            if (uploadChunk_ && uploadChunk_->resource && uploadChunk_->data &&
                alignedBytes <= kUploadChunkBytes - offset) {
                outSlice.chunk = uploadChunk_;
                outSlice.data = uploadChunk_->data + offset;
                outSlice.offset = offset;
                outSlice.gpuBase = uploadChunk_->gpuBase + offset;
                outSlice.dedicated = false;
                uploadChunkUsed_ = offset + alignedBytes;
                uploadPoolHits_.fetch_add(1u, std::memory_order_relaxed);
                return S_OK;
            }
        }
    }

    std::shared_ptr<MappedUploadChunk> dedicatedChunk;
    const HRESULT hr = CreateMappedUploadChunk(alignedBytes, dedicatedChunk);
    if (SUCCEEDED(hr) && dedicatedChunk) {
        outSlice.data = dedicatedChunk->data;
        outSlice.offset = 0ull;
        outSlice.gpuBase = dedicatedChunk->gpuBase;
        outSlice.chunk = std::move(dedicatedChunk);
        outSlice.dedicated = true;
        uploadPoolMisses_.fetch_add(1u, std::memory_order_relaxed);
    }
    return hr;
}

HRESULT Rdna2DetileCs::CreateDefaultUavBuffer(UINT64 bytes, ComPtr<ID3D12Resource>& outBuf) noexcept
{
    outBuf.Reset();
    if (!device_ || bytes == 0ull || bytes > kMaxSingleDetileBytes) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN,
        1u,
        1u};
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_BUFFER,
        0ull,
        bytes,
        1u,
        1u,
        1u,
        DXGI_FORMAT_UNKNOWN,
        {1u, 0u},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    // D3D12 DEFAULT buffers always start in COMMON (passing UNORDERED_ACCESS triggers Warning #1328);
    // the first Dispatch implicitly promotes COMMON -> UNORDERED_ACCESS on DIRECT/COMPUTE lists.
    const HRESULT hr = device_->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(outBuf.GetAddressOf()));
    if (SUCCEEDED(hr) && outBuf) {
        TrackDetileObjectVram(
            outBuf.Get(),
            AlignUpU64(bytes, 64ull * 1024ull),
            /*isStaging=*/false);
    }
    return hr;
}

HRESULT Rdna2DetileCs::AcquireUavSlice(UINT64 bytes, UavSlice& outSlice) noexcept
{
    outSlice = {};
    const UINT64 alignedBytes = AlignUpU64(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (alignedBytes == 0ull || alignedBytes > kMaxSingleDetileBytes) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (alignedBytes <= kMaxPooledUavSliceBytes) {
        ComPtr<ID3D12Resource> droppedUav;
        {
            std::lock_guard<std::mutex> lock(uavPoolMutex_);
            const UINT64 alignedOffset = AlignUpU64(uavChunkUsed_, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            if (!uavChunk_.resource || alignedBytes > kUavChunkBytes - alignedOffset) {
                UavSlice recycled{};
                for (size_t i = 0u; i < retiredUavChunks_.size(); ++i) {
                    auto& cand = retiredUavChunks_[i];
                    if (!cand.resource) {
                        continue;
                    }
                    const ULONG refsAfterAdd = cand.resource->AddRef();
                    cand.resource->Release();
                    if (refsAfterAdd == 2u) {
                        recycled = std::move(cand);
                        if (uavChunk_.resource) {
                            cand = std::move(uavChunk_);
                        } else {
                            retiredUavChunks_.erase(
                                retiredUavChunks_.begin() + static_cast<std::ptrdiff_t>(i));
                        }
                        break;
                    }
                }
                if (recycled.resource) {
                    uavChunk_ = std::move(recycled);
                    uavChunkUsed_ = 0ull;
                } else {
                    if (uavChunk_.resource) {
                        try {
                            if (retiredUavChunks_.size() >= kMaxRetiredUavChunks) {
                                droppedUav = std::move(retiredUavChunks_.front().resource);
                                retiredUavChunks_.erase(retiredUavChunks_.begin());
                            }
                            retiredUavChunks_.push_back(std::move(uavChunk_));
                        } catch (...) {
                            droppedUav = std::move(uavChunk_.resource);
                        }
                    }
                    uavChunk_ = {};
                    uavChunkUsed_ = 0ull;
                    ComPtr<ID3D12Resource> freshBuf;
                    if (SUCCEEDED(CreateDefaultUavBuffer(kUavChunkBytes, freshBuf)) && freshBuf) {
                        uavChunk_.gpuBase = freshBuf->GetGPUVirtualAddress();
                        uavChunk_.resource = std::move(freshBuf);
                        uavChunk_.offset = 0ull;
                        uavChunkUsed_ = 0ull;
                        uavPoolMisses_.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            }
            const UINT64 offset = AlignUpU64(uavChunkUsed_, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            if (uavChunk_.resource && alignedBytes <= kUavChunkBytes - offset) {
                outSlice.resource = uavChunk_.resource;
                outSlice.offset = offset;
                outSlice.gpuBase = uavChunk_.gpuBase + offset;
                uavChunkUsed_ = offset + alignedBytes;
                uavPoolHits_.fetch_add(1u, std::memory_order_relaxed);
                return S_OK;
            }
        }
    }

    ComPtr<ID3D12Resource> dedicated;
    const HRESULT hr = AcquireUavOutputBuffer(alignedBytes, dedicated);
    if (SUCCEEDED(hr) && dedicated) {
        outSlice.gpuBase = dedicated->GetGPUVirtualAddress();
        outSlice.resource = std::move(dedicated);
        outSlice.offset = 0ull;
    }
    return hr;
}

HRESULT Rdna2DetileCs::AcquireUavOutputBuffer(UINT64 bytes, ComPtr<ID3D12Resource>& outBuf) noexcept
{
    outBuf.Reset();
    if (!device_ || bytes == 0ull || bytes > kMaxSingleDetileBytes) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    constexpr UINT64 kOversizedUavGranularity = 1024ull * 1024ull;
    const UINT64 alignedGranular = AlignUpU64((std::max)(bytes, kOversizedUavGranularity), kOversizedUavGranularity);
    const UINT64 bucketBytes = (alignedGranular <= kMaxSingleDetileBytes)
        ? alignedGranular
        : AlignUpU64(bytes, 256ull);
    const UINT64 maxReuseBytes = (bucketBytes <= kMaxSingleDetileBytes - 4ull * kOversizedUavGranularity)
        ? (bucketBytes + 4ull * kOversizedUavGranularity)
        : kMaxSingleDetileBytes;

    {
        std::lock_guard<std::mutex> lock(uavPoolMutex_);
        size_t bestIdx = SIZE_MAX;
        UINT64 bestSize = UINT64_MAX;
        for (size_t i = 0u; i < uavPool_.size(); ++i) {
            auto& entry = uavPool_[i];
            if (!entry.resource || entry.sizeBytes < bytes || entry.sizeBytes > maxReuseBytes) {
                continue;
            }
            // Refcount == 1 (only uavPool_ holds it) guarantees every prior command list and
            // GPU submission batch that retained this buffer has completed and released it,
            // so the buffer has decayed back to D3D12_RESOURCE_STATE_COMMON and will implicitly
            // promote to D3D12_RESOURCE_STATE_UNORDERED_ACCESS on the next Dispatch (while
            // same-CL/same-batch reuses inherit UNORDERED_ACCESS from the post-copy barrier).
            const ULONG refsAfterAdd = entry.resource->AddRef();
            entry.resource->Release();
            if (refsAfterAdd == 2u && entry.sizeBytes < bestSize) {
                bestIdx = i;
                bestSize = entry.sizeBytes;
            }
        }
        if (bestIdx != SIZE_MAX) {
            outBuf = uavPool_[bestIdx].resource;
            uavPoolHits_.fetch_add(1u, std::memory_order_relaxed);
            return S_OK;
        }
    }

    const UINT64 allocBytes = (bucketBytes <= kMaxSingleDetileBytes) ? bucketBytes : AlignUpU64(bytes, 256ull);
    ComPtr<ID3D12Resource> created;
    const HRESULT hr = CreateDefaultUavBuffer(allocBytes, created);
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    uavPoolMisses_.fetch_add(1u, std::memory_order_relaxed);

    if (allocBytes <= (kMaxPooledUavTotalBytes / 2ull)) {
        std::vector<ComPtr<ID3D12Resource>> droppedUavs;
        {
            std::lock_guard<std::mutex> lock(uavPoolMutex_);
            while (!uavPool_.empty() &&
                   (uavPool_.size() >= kMaxPooledUavBuffers ||
                    uavPoolTotalBytes_ + allocBytes > kMaxPooledUavTotalBytes)) {
                size_t evictIdx = 0u;
                for (size_t i = 0u; i < uavPool_.size(); ++i) {
                    auto& cand = uavPool_[i];
                    if (!cand.resource) {
                        evictIdx = i;
                        break;
                    }
                    const ULONG refsAfterAdd = cand.resource->AddRef();
                    cand.resource->Release();
                    if (refsAfterAdd == 2u) {
                        evictIdx = i;
                        break;
                    }
                }
                uavPoolTotalBytes_ = (uavPoolTotalBytes_ >= uavPool_[evictIdx].sizeBytes)
                    ? (uavPoolTotalBytes_ - uavPool_[evictIdx].sizeBytes)
                    : 0ull;
                try {
                    droppedUavs.push_back(std::move(uavPool_[evictIdx].resource));
                } catch (...) {
                }
                uavPool_.erase(uavPool_.begin() + static_cast<std::ptrdiff_t>(evictIdx));
            }
            try {
                uavPool_.push_back(PooledUavEntry{created, allocBytes});
                uavPoolTotalBytes_ += allocBytes;
            } catch (...) {
            }
        }
    }
    outBuf = std::move(created);
    return S_OK;
}

HRESULT Rdna2DetileCs::RecordTextureDetileUpload(
    ID3D12GraphicsCommandList& list,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc,
    D3D12_RESOURCE_STATES currentState,
    std::vector<ComPtr<ID3D12Resource>>& retainedResources,
    UINT firstSubresource,
    UINT subresourceCount,
    bool skipRangeValidation,
    const ScarlettTextureLayout* precomputedLayout,
    UINT64 minBytesThreshold,
    const D3D12_RESOURCE_DESC* precomputedNativeDesc,
    DetileRejectReason* outRejectReason) noexcept
{
    return RecordTextureDetileUploadInternal(
        list, destTexture, scarlettDesc, cpuSrc, currentState, retainedResources,
        firstSubresource, subresourceCount, skipRangeValidation, precomputedLayout,
        minBytesThreshold, precomputedNativeDesc, outRejectReason, nullptr);
}

HRESULT Rdna2DetileCs::RecordTextureDetileUploadInternal(
    ID3D12GraphicsCommandList& list,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc,
    D3D12_RESOURCE_STATES currentState,
    std::vector<ComPtr<ID3D12Resource>>& retainedResources,
    UINT firstSubresource,
    UINT subresourceCount,
    bool skipRangeValidation,
    const ScarlettTextureLayout* precomputedLayout,
    UINT64 minBytesThreshold,
    const D3D12_RESOURCE_DESC* precomputedNativeDesc,
    DetileRejectReason* outRejectReason,
    const BakedUploadInput* bakedInput) noexcept
{
    const auto failWith = [&](DetileRejectReason reason, HRESULT hr) noexcept -> HRESULT {
        if (outRejectReason) {
            *outRejectReason = reason;
        }
        return hr;
    };
    if (outRejectReason) {
        *outRejectReason = DetileRejectReason::Supported;
    }
    if (FAILED(EnsureReadyForRecording())) {
        return failWith(DetileRejectReason::NotReady, E_UNEXPECTED);
    }
    const bool useBakedInput = (bakedInput != nullptr && bakedInput->IsValid());
    if (!useBakedInput && !cpuSrc) {
        return failWith(DetileRejectReason::UnreadableOrError, E_POINTER);
    }
    const D3D12_COMMAND_LIST_TYPE listType = list.GetType();
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return failWith(DetileRejectReason::ListType, DXGI_ERROR_UNSUPPORTED);
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE && !IsComputeCompatibleState(currentState)) {
        return failWith(DetileRejectReason::ListType, DXGI_ERROR_UNSUPPORTED);
    }

    ScarlettTextureLayout computedLayout{};
    const ScarlettTextureLayout* layoutPtr = precomputedLayout;
    if (!layoutPtr) {
        const HRESULT layoutHr = ComputeScarlettTextureLayout(scarlettDesc, computedLayout);
        if (FAILED(layoutHr)) {
            return failWith(DetileRejectReason::FormatOrDesc, layoutHr);
        }
        layoutPtr = &computedLayout;
    }
    const ScarlettTextureLayout& layout = *layoutPtr;

    const D3D12_RESOURCE_DESC nativeDesc =
        precomputedNativeDesc ? *precomputedNativeDesc : destTexture.GetDesc();
    UINT32 xBitsPacked = 0u;
    UINT32 yBitsPacked = 0u;
    UINT32 zBitsPacked = 0u;
    const DetileRejectReason canReason = ValidateDetileAndPackPatternByListType(
        listType, destTexture, scarlettDesc, layout, firstSubresource, subresourceCount,
        minBytesThreshold, &nativeDesc, nullptr,
        &xBitsPacked, &yBitsPacked, &zBitsPacked);
    if (canReason != DetileRejectReason::Supported) {
        return failWith(canReason, DXGI_ERROR_UNSUPPORTED);
    }

    const bool is3d = layout.volume;
    const bool isThick3d = (layout.volume && layout.pattern3d != nullptr);
    const bool isThin3d = (layout.volume && layout.pattern2d != nullptr);
    const bool expandB4G4R4A4 =
        uma_upload_detail::IsB4G4R4A4Expansion(scarlettDesc.Format, nativeDesc.Format);
    const UINT dstElemBytes = expandB4G4R4A4 ? 4u : layout.format.bytes;
    const UINT nativeMips = nativeDesc.MipLevels;
    const UINT nativeSlices = is3d ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
    const UINT totalNativeSubresources = nativeMips * nativeSlices;
    const UINT count = (subresourceCount == UINT_MAX)
        ? (totalNativeSubresources - firstSubresource)
        : subresourceCount;

    constexpr UINT kInlineSubresources = 16u;
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kInlineSubresources> inlineFootprints{};
    std::array<UINT, kInlineSubresources> inlineNumRows{};
    std::array<UINT64, kInlineSubresources> inlineRowSizes{};
    std::array<SubresourceDetileSpan, kInlineSubresources> inlineSpans{};
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> heapFootprints;
    std::vector<UINT> heapNumRows;
    std::vector<UINT64> heapRowSizes;
    std::vector<SubresourceDetileSpan> heapSpans;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT* footprints = inlineFootprints.data();
    UINT* numRows = inlineNumRows.data();
    UINT64* rowSizesInBytes = inlineRowSizes.data();
    SubresourceDetileSpan* spans = inlineSpans.data();
    if (count > kInlineSubresources) {
        try {
            heapFootprints.resize(count);
            heapNumRows.resize(count);
            heapRowSizes.resize(count);
            heapSpans.resize(count);
        } catch (...) {
            return failWith(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
        }
        footprints = heapFootprints.data();
        numRows = heapNumRows.data();
        rowSizesInBytes = heapRowSizes.data();
        spans = heapSpans.data();
    }

    UINT64 totalStagingBytes = 0ull;
    device_->GetCopyableFootprints(
        &nativeDesc, firstSubresource, count, 0ull,
        footprints, numRows, rowSizesInBytes, &totalStagingBytes);
    if (totalStagingBytes == 0ull || totalStagingBytes == UINT64_MAX ||
        totalStagingBytes > kMaxSingleDetileBytes) {
        return failWith(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
    }

    UINT64 requiredDstBufferBytes = totalStagingBytes;
    UINT64 totalUploadPackedBytes = 0ull;
    UINT64 totalRawSrcBytes = 0ull;
    bool needsExtendedShader = isThin3d;
    const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(cpuSrc);
    for (UINT i = 0u; i < count; ++i) {
        const UINT sub = firstSubresource + i;
        const UINT level = sub % nativeMips;
        const UINT slice = is3d ? 0u : (sub / nativeMips);
        const auto& mip = layout.mips[level];
        if (mip.inMipTail) {
            needsExtendedShader = true;
        }
        const UINT expectedDepth = is3d ? mip.realDepth : 1u;
        const UINT64 expectedRowBytes =
            static_cast<UINT64>(mip.widthElements) * static_cast<UINT64>(dstElemBytes);
        if (numRows[i] != mip.heightElements ||
            rowSizesInBytes[i] != expectedRowBytes ||
            footprints[i].Footprint.Depth != expectedDepth ||
            footprints[i].Footprint.RowPitch < expectedRowBytes ||
            (footprints[i].Footprint.RowPitch & 3u) != 0u) {
            return failWith(DetileRejectReason::FormatOrDesc, DXGI_ERROR_UNSUPPORTED);
        }
        // Ensure every 4-byte aligned UAV Store on the last row stays strictly in-bounds.
        const UINT64 dstSlicePitch =
            static_cast<UINT64>(numRows[i]) * static_cast<UINT64>(footprints[i].Footprint.RowPitch);
        const UINT64 dstSubBytes = static_cast<UINT64>(expectedDepth) * dstSlicePitch;
        if (dstSlicePitch > UINT32_MAX || dstSubBytes > UINT32_MAX) {
            return failWith(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
        }
        const UINT64 subDstEnd = footprints[i].Offset + dstSubBytes;
        if (subDstEnd > requiredDstBufferBytes) {
            requiredDstBufferBytes = subDstEnd;
        }

        const size_t umaOffset = mip.offsetBytes + size_t(slice) * layout.arrayStrideBytes;
        UINT slabCount = 1u;
        size_t slabCopyBytes = 0u;
        size_t slabUmaStrideBytes = 0u;
        size_t umaBytes = 0u;
        if (!ComputeSubresourceSlabParams(
                layout, mip, slabCount, slabCopyBytes, slabUmaStrideBytes, umaBytes)) {
            return failWith(DetileRejectReason::FormatOrDesc, DXGI_ERROR_UNSUPPORTED);
        }
        const UINT64 uploadSliceOffset = AlignUpU64(totalUploadPackedBytes, 256ull);
        const UINT64 uploadSliceAlignedBytes = AlignUpU64(static_cast<UINT64>(umaBytes), 256ull);
        if (uploadSliceAlignedBytes > kMaxSingleDetileBytes ||
            uploadSliceOffset > kMaxSingleDetileBytes - uploadSliceAlignedBytes) {
            return failWith(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
        }
        SubresourceDetileSpan span{
            sub, level, slice, umaOffset, umaBytes, uploadSliceOffset, 0ull,
            slabCount, slabCopyBytes, slabUmaStrideBytes};
        if (useBakedInput) {
            if (bakedInput->firstSubresource != firstSubresource ||
                bakedInput->subresourceCount != count ||
                bakedInput->subresourceRawBytes[i] != umaBytes ||
                bakedInput->subresourceOffsets[i] > bakedInput->totalPackedBytes ||
                umaBytes > bakedInput->totalPackedBytes - bakedInput->subresourceOffsets[i]) {
                return failWith(DetileRejectReason::UnreadableOrError, E_INVALIDARG);
            }
            span.uploadSliceOffset = bakedInput->subresourceOffsets[i];
        } else {
            if (!ValidateSubresourceDetileSpan(srcBaseAddr, skipRangeValidation, span)) {
                return failWith(DetileRejectReason::UnreadableOrError, HRESULT_FROM_WIN32(ERROR_NOACCESS));
            }
        }
        spans[i] = span;
        totalUploadPackedBytes = uploadSliceOffset + uploadSliceAlignedBytes;
        totalRawSrcBytes += umaBytes;
    }

    ID3D12PipelineState* dispatchPso = ResolveDispatchPipelineState(needsExtendedShader);
    if (!dispatchPso) {
        return failWith(DetileRejectReason::NotReady, E_FAIL);
    }

    requiredDstBufferBytes = AlignUpU64(requiredDstBufferBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (requiredDstBufferBytes > kMaxSingleDetileBytes) {
        return failWith(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
    }

    UploadSlice uploadSlice{};
    HRESULT hr = S_OK;
    if (useBakedInput) {
        uploadSlice.gpuBase = bakedInput->gpuBase;
    } else {
        hr = AcquireUploadSlice(totalUploadPackedBytes, uploadSlice);
        if (FAILED(hr) || !uploadSlice.chunk || !uploadSlice.data) {
            return failWith(DetileRejectReason::UnreadableOrError, FAILED(hr) ? hr : E_FAIL);
        }

        bool copyOk = true;
        for (UINT i = 0u; i < count; ++i) {
            const auto& span = spans[i];
            std::byte* dstPtr = uploadSlice.data + span.uploadSliceOffset;
            if (!CopySubresourceDetileSpan(srcBaseAddr, skipRangeValidation, span, dstPtr)) {
                copyOk = false;
                break;
            }
        }
        if (uploadSlice.dedicated && uploadSlice.chunk && uploadSlice.chunk->resource && uploadSlice.chunk->data) {
            const D3D12_RANGE writtenRange{0u, copyOk ? static_cast<SIZE_T>(totalUploadPackedBytes) : 0u};
            uploadSlice.chunk->resource->Unmap(0u, &writtenRange);
            uploadSlice.chunk->data = nullptr;
            uploadSlice.data = nullptr;
        }
        if (!copyOk) {
            return failWith(DetileRejectReason::UnreadableOrError, HRESULT_FROM_WIN32(ERROR_NOACCESS));
        }
    }

    UavSlice uavSlice{};
    hr = AcquireUavSlice(requiredDstBufferBytes, uavSlice);
    if (FAILED(hr) || !uavSlice.resource) {
        return failWith(DetileRejectReason::UnreadableOrError, FAILED(hr) ? hr : E_FAIL);
    }

    // Reserve keepalive storage BEFORE recording any GPU commands.
    try {
        retainedResources.reserve(retainedResources.size() + 2u);
    } catch (...) {
        return failWith(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
    }

    const bool allSubresources = (firstSubresource == 0u && count == totalNativeSubresources);
    const size_t texBarriers = (currentState == D3D12_RESOURCE_STATE_COPY_DEST)
        ? 0u
        : (allSubresources ? 1u : static_cast<size_t>(count));
    const size_t totalBarriers = 1u + texBarriers;
    std::array<D3D12_RESOURCE_BARRIER, kInlineSubresources + 1u> inlinePreBarriers{};
    std::vector<D3D12_RESOURCE_BARRIER> heapPreBarriers;
    D3D12_RESOURCE_BARRIER* preBarriers = inlinePreBarriers.data();
    if (totalBarriers > inlinePreBarriers.size()) {
        try {
            heapPreBarriers.resize(totalBarriers);
        } catch (...) {
            return failWith(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
        }
        preBarriers = heapPreBarriers.data();
    }

    // 1. Dispatch GPU Compute Shader to detile all subresources in parallel.
    list.SetComputeRootSignature(rootSignature_.Get());
    list.SetPipelineState(dispatchPso);

    const D3D12_GPU_VIRTUAL_ADDRESS uavGpuBase = uavSlice.gpuBase;
    const UINT elemBytes = layout.format.bytes;
    const UINT tileW = isThick3d ? layout.pattern3d->width() : layout.pattern2d->width();
    const UINT tileH = isThick3d ? layout.pattern3d->height() : layout.pattern2d->height();

    DetileRootConstants rc{};
    rc.elemBytesAndFlags =
        elemBytes |
        (isThick3d ? kDetileFlag3D : 0u) |
        (isThin3d ? kDetileFlagThin3D : 0u) |
        (expandB4G4R4A4 ? kDetileFlagExpandB4G4R4A4 : 0u);
    rc.xCount = isThick3d ? layout.pattern3d->xCount : layout.pattern2d->xCount;
    rc.yCount = isThick3d ? layout.pattern3d->yCount : layout.pattern2d->yCount;
    rc.zCount = isThick3d ? layout.pattern3d->zCount : 0u;
    rc.xBitsPacked = xBitsPacked;
    rc.yBitsPacked = yBitsPacked;
    rc.zBitsPacked = zBitsPacked;
    UINT32 prevMipWords[kPerMipDetileRootConstantCount]{};
    UINT32 prevTailWords[kTailDetileRootConstantCount]{};
    bool hasPrevMipWords = false;

    for (UINT i = 0u; i < count; ++i) {
        const auto& span = spans[i];
        const auto& mip = layout.mips[span.level];
        const UINT expectedDepth = is3d ? mip.realDepth : 1u;
        const UINT tilesX = mip.inMipTail ? 1u : (mip.pitchElements / tileW);
        const UINT tilesY = isThick3d ? (mip.inMipTail ? 1u : (mip.paddedHeightElements / tileH)) : 0u;
        const UINT64 dstSlicePitch =
            static_cast<UINT64>(mip.heightElements) * static_cast<UINT64>(footprints[i].Footprint.RowPitch);
        const UINT64 dstSubBytes = static_cast<UINT64>(expectedDepth) * dstSlicePitch;

        rc.widthElems = mip.widthElements;
        rc.heightElems = mip.heightElements;
        rc.dstRowPitch = footprints[i].Footprint.RowPitch;
        rc.tilesX = tilesX;
        rc.tilesY = tilesY;
        rc.inMipTail = mip.inMipTail ? 1u : 0u;
        rc.srcLimitBytes = static_cast<UINT32>(span.umaReadBytes);
        rc.dstLimitBytes = static_cast<UINT32>(dstSubBytes);
        rc.depthSlices = expectedDepth;
        rc.dstSlicePitch = is3d ? static_cast<UINT32>(dstSlicePitch) : 0u;
        rc.tailX = mip.inMipTail ? mip.tailX : 0u;
        rc.tailY = mip.inMipTail ? mip.tailY : 0u;
        rc.tailBaseBytes = (!isThick3d && mip.inMipTail) ? static_cast<UINT32>(mip.offsetBytes) : 0u;
        rc.slabStrideBytes = is3d ? static_cast<UINT32>(span.slabCopyBytes) : 0u;

        if (i == 0u) {
            list.SetComputeRoot32BitConstants(
                0u, static_cast<UINT>(sizeof(rc) / sizeof(UINT32)), &rc, 0u);
            std::memcpy(prevMipWords, &rc, sizeof(prevMipWords));
            std::memcpy(prevTailWords, &rc.tailX, sizeof(prevTailWords));
            hasPrevMipWords = true;
        } else {
            if (!hasPrevMipWords || std::memcmp(prevMipWords, &rc, sizeof(prevMipWords)) != 0) {
                list.SetComputeRoot32BitConstants(0u, kPerMipDetileRootConstantCount, &rc, 0u);
                std::memcpy(prevMipWords, &rc, sizeof(prevMipWords));
            }
            if (!hasPrevMipWords || std::memcmp(prevTailWords, &rc.tailX, sizeof(prevTailWords)) != 0) {
                list.SetComputeRoot32BitConstants(
                    0u, kTailDetileRootConstantCount, &rc.tailX, kTailDetileRootConstantOffset);
                std::memcpy(prevTailWords, &rc.tailX, sizeof(prevTailWords));
            }
            hasPrevMipWords = true;
        }
        list.SetComputeRootShaderResourceView(1u, uploadSlice.gpuBase + span.uploadSliceOffset);
        list.SetComputeRootUnorderedAccessView(2u, uavGpuBase + footprints[i].Offset);

        UINT threadsX = mip.widthElements;
        if (!expandB4G4R4A4 && elemBytes == 2u) {
            threadsX = (mip.widthElements + 1u) >> 1u;
        } else if (!expandB4G4R4A4 && elemBytes == 1u) {
            threadsX = (mip.widthElements + 3u) >> 2u;
        }
        const UINT groupsX = (threadsX + 7u) >> 3u;
        const UINT groupsY = (mip.heightElements + 3u) >> 2u;
        list.Dispatch(groupsX, groupsY, expectedDepth);
    }

    // 2. Transition UAV buffer (UNORDERED_ACCESS -> COPY_SOURCE) & destTexture (-> COPY_DEST).
    size_t barrierCount = 0u;
    {
        D3D12_RESOURCE_BARRIER uavToCopy{};
        uavToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        uavToCopy.Transition.pResource = uavSlice.resource.Get();
        uavToCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        uavToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        uavToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        preBarriers[barrierCount++] = uavToCopy;

        if (currentState != D3D12_RESOURCE_STATE_COPY_DEST) {
            if (allSubresources) {
                D3D12_RESOURCE_BARRIER texToCopy{};
                texToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                texToCopy.Transition.pResource = &destTexture;
                texToCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                texToCopy.Transition.StateBefore = currentState;
                texToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                preBarriers[barrierCount++] = texToCopy;
            } else {
                for (UINT i = 0u; i < count; ++i) {
                    D3D12_RESOURCE_BARRIER texToCopy{};
                    texToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    texToCopy.Transition.pResource = &destTexture;
                    texToCopy.Transition.Subresource = firstSubresource + i;
                    texToCopy.Transition.StateBefore = currentState;
                    texToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    preBarriers[barrierCount++] = texToCopy;
                }
            }
        }
        list.ResourceBarrier(static_cast<UINT>(barrierCount), preBarriers);
    }

    // 3. CopyTextureRegion from linear DEFAULT UAV buffer into destination texture.
    for (UINT i = 0u; i < count; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = &destTexture;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = firstSubresource + i;

        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = uavSlice.resource.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = footprints[i];
        srcLoc.PlacedFootprint.Offset += uavSlice.offset;

        list.CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
    }

    // 4. Restore UAV buffer (COPY_SOURCE -> UNORDERED_ACCESS) & destTexture (-> currentState).
    for (size_t i = 0u; i < barrierCount; ++i) {
        std::swap(preBarriers[i].Transition.StateBefore, preBarriers[i].Transition.StateAfter);
    }
    list.ResourceBarrier(static_cast<UINT>(barrierCount), preBarriers);

    const auto retainDedup = [&](ComPtr<ID3D12Resource>&& res) noexcept {
        if (!res) {
            return;
        }
        const size_t n = retainedResources.size();
        const size_t scanStart = (n > 16u) ? (n - 16u) : 0u;
        for (size_t k = scanStart; k < n; ++k) {
            if (retainedResources[k].Get() == res.Get()) {
                return;
            }
        }
        try {
            retainedResources.push_back(std::move(res));
        } catch (...) {
        }
    };
    if (useBakedInput) {
        ComPtr<ID3D12Resource> bakedKeepAlive = bakedInput->uploadResource;
        retainDedup(std::move(bakedKeepAlive));
        bakedInputsUsed_.fetch_add(1u, std::memory_order_relaxed);
        bakedInputBytes_.fetch_add(totalRawSrcBytes, std::memory_order_relaxed);
    } else if (uploadSlice.chunk && uploadSlice.chunk->resource) {
        ComPtr<ID3D12Resource> uploadKeepAlive = uploadSlice.chunk->resource;
        retainDedup(std::move(uploadKeepAlive));
    }
    retainDedup(std::move(uavSlice.resource));

    uploads_.fetch_add(1u, std::memory_order_relaxed);
    dispatches_.fetch_add(count, std::memory_order_relaxed);
    srcBytesCopied_.fetch_add(totalRawSrcBytes, std::memory_order_relaxed);
    dstBytesDetiled_.fetch_add(totalStagingBytes, std::memory_order_relaxed);
    barrierCalls_.fetch_add(2u, std::memory_order_relaxed);
    barrierTransitions_.fetch_add(static_cast<UINT64>(barrierCount) * 2ull, std::memory_order_relaxed);
    psoSetCalls_.fetch_add(1u, std::memory_order_relaxed);
    return S_OK;
}

HRESULT Rdna2DetileCs::RecordTextureDetileUploadBatch(
    ID3D12GraphicsCommandList& list,
    const DetileUploadRequest* requests,
    size_t requestCount,
    std::vector<ComPtr<ID3D12Resource>>& retainedResources,
    HRESULT* outResults) noexcept
{
    if (requestCount == 0u) {
        return S_OK;
    }
    if (!requests) {
        return E_POINTER;
    }
    if (requestCount == 1u) {
        const auto& req = requests[0];
        HRESULT hr = E_INVALIDARG;
        if (req.destTexture && req.scarlettDesc) {
            hr = RecordTextureDetileUploadInternal(
                list, *req.destTexture, *req.scarlettDesc, req.cpuSrc, req.currentState,
                retainedResources, req.firstSubresource, req.subresourceCount,
                req.skipRangeValidation, req.precomputedLayout, req.minBytesThreshold,
                req.precomputedNativeDesc, req.outRejectReason, req.bakedInput);
        } else if (req.outRejectReason) {
            *req.outRejectReason = DetileRejectReason::UnreadableOrError;
        }
        if (outResults) {
            outResults[0] = hr;
        }
        return hr;
    }
    if (FAILED(EnsureReadyForRecording())) {
        for (size_t i = 0u; i < requestCount; ++i) {
            if (requests[i].outRejectReason) {
                *requests[i].outRejectReason = DetileRejectReason::NotReady;
            }
            if (outResults) {
                outResults[i] = E_UNEXPECTED;
            }
        }
        return E_UNEXPECTED;
    }
    const D3D12_COMMAND_LIST_TYPE listType = list.GetType();
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        for (size_t i = 0u; i < requestCount; ++i) {
            if (requests[i].outRejectReason) {
                *requests[i].outRejectReason = DetileRejectReason::ListType;
            }
            if (outResults) {
                outResults[i] = DXGI_ERROR_UNSUPPORTED;
            }
        }
        return DXGI_ERROR_UNSUPPORTED;
    }

    struct PreparedItem {
        size_t reqIndex = 0u;
        ID3D12Resource* destTexture = nullptr;
        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        UINT firstSubresource = 0u;
        UINT count = 0u;
        bool allSubresources = false;
        bool is3d = false;
        bool isThick3d = false;
        bool isThin3d = false;
        bool needsExtendedShader = false;
        bool expandB4G4R4A4 = false;
        const ScarlettTextureLayout* layout = nullptr;
        UINT32 xBitsPacked = 0u;
        UINT32 yBitsPacked = 0u;
        UINT32 zBitsPacked = 0u;
        size_t spanStart = 0u;
        UINT64 uploadPackedBytes = 0ull;
        UINT64 uploadBatchOffset = 0ull;
        size_t uploadRunIndex = SIZE_MAX;
        UINT64 requiredDstBufferBytes = 0ull;
        UINT64 uavBatchOffset = 0ull;
        size_t uavRunIndex = SIZE_MAX;
        const void* cpuSrc = nullptr;
        bool skipRangeValidation = false;
        bool useBakedInput = false;
        const BakedUploadInput* bakedInput = nullptr;
        bool valid = true;
        UploadSlice uploadSlice{};
        UavSlice uavSlice{};
        UINT64 totalRawSrcBytes = 0ull;
        UINT64 totalStagingBytes = 0ull;
    };

    struct PooledRun {
        UINT64 totalBytes = 0ull;
        size_t itemCount = 0u;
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
        return E_OUTOFMEMORY;
    }

    constexpr UINT kInlineSubresources = 16u;
    std::array<UINT, kInlineSubresources> inlineNumRows{};
    std::array<UINT64, kInlineSubresources> inlineRowSizes{};
    std::vector<UINT> scratchNumRows;
    std::vector<UINT64> scratchRowSizes;
    std::vector<PooledRun> uploadRuns;

    for (size_t r = 0u; r < requestCount; ++r) {
        const auto& req = requests[r];
        const auto failItem = [&](DetileRejectReason reason, HRESULT hr) noexcept {
            if (req.outRejectReason) {
                *req.outRejectReason = reason;
            }
            if (outResults) {
                outResults[r] = hr;
            }
        };
        if (req.outRejectReason) {
            *req.outRejectReason = DetileRejectReason::Supported;
        }
        const bool hasBakedInput = (req.bakedInput != nullptr && req.bakedInput->IsValid());
        if (!req.destTexture || !req.scarlettDesc || (!hasBakedInput && !req.cpuSrc)) {
            failItem(DetileRejectReason::UnreadableOrError, E_POINTER);
            continue;
        }
        if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE && !IsComputeCompatibleState(req.currentState)) {
            failItem(DetileRejectReason::ListType, DXGI_ERROR_UNSUPPORTED);
            continue;
        }

        PreparedItem item{};
        item.reqIndex = r;
        item.destTexture = req.destTexture;
        item.currentState = req.currentState;
        item.firstSubresource = req.firstSubresource;
        item.cpuSrc = req.cpuSrc;
        item.skipRangeValidation = req.skipRangeValidation;
        item.useBakedInput = hasBakedInput;
        item.bakedInput = hasBakedInput ? req.bakedInput : nullptr;
        std::unique_ptr<ScarlettTextureLayout> computedOwnedLayout;
        if (req.precomputedLayout) {
            item.layout = req.precomputedLayout;
        } else {
            try {
                computedOwnedLayout = std::make_unique<ScarlettTextureLayout>();
            } catch (...) {
                failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
                continue;
            }
            const HRESULT layoutHr = ComputeScarlettTextureLayout(*req.scarlettDesc, *computedOwnedLayout);
            if (FAILED(layoutHr)) {
                failItem(DetileRejectReason::FormatOrDesc, layoutHr);
                continue;
            }
            item.layout = computedOwnedLayout.get();
        }
        const ScarlettTextureLayout& layout = *item.layout;
        const D3D12_RESOURCE_DESC nativeDesc =
            req.precomputedNativeDesc ? *req.precomputedNativeDesc : req.destTexture->GetDesc();
        const DetileRejectReason canReason = ValidateDetileAndPackPatternByListType(
            listType, *req.destTexture, *req.scarlettDesc, layout,
            req.firstSubresource, req.subresourceCount, req.minBytesThreshold, &nativeDesc,
            nullptr, &item.xBitsPacked, &item.yBitsPacked, &item.zBitsPacked);
        if (canReason != DetileRejectReason::Supported) {
            failItem(canReason, DXGI_ERROR_UNSUPPORTED);
            continue;
        }
        item.is3d = layout.volume;
        item.isThick3d = (layout.volume && layout.pattern3d != nullptr);
        item.isThin3d = (layout.volume && layout.pattern2d != nullptr);
        item.needsExtendedShader = item.isThin3d;
        item.expandB4G4R4A4 =
            uma_upload_detail::IsB4G4R4A4Expansion(req.scarlettDesc->Format, nativeDesc.Format);
        const UINT nativeMips = nativeDesc.MipLevels;
        const UINT nativeSlices = item.is3d ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
        const UINT totalNativeSubresources = nativeMips * nativeSlices;
        const UINT count = (req.subresourceCount == UINT_MAX)
            ? (totalNativeSubresources - req.firstSubresource)
            : req.subresourceCount;
        item.count = count;
        item.allSubresources = (req.firstSubresource == 0u && count == totalNativeSubresources);

        // Coalesce disjoint subresource ranges on the same texture into the single batch;
        // only defer to serial fallback if subresources overlap or states conflict.
        bool duplicateConflict = false;
        const UINT reqSubEnd = item.firstSubresource + item.count;
        for (auto& existing : prepared) {
            if (existing.destTexture != req.destTexture) {
                continue;
            }
            const UINT exEnd = existing.firstSubresource + existing.count;
            const bool overlaps = (item.firstSubresource < exEnd) && (existing.firstSubresource < reqSubEnd);
            if (overlaps || existing.currentState != req.currentState) {
                duplicateConflict = true;
                break;
            }
            existing.allSubresources = false;
            item.allSubresources = false;
        }
        if (duplicateConflict) {
            try {
                deferredDuplicates.push_back(r);
            } catch (...) {
                failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
            }
            continue;
        }

        const size_t spanStart = batchFootprints.size();
        item.spanStart = spanStart;
        UINT* numRows = inlineNumRows.data();
        UINT64* rowSizesInBytes = inlineRowSizes.data();
        try {
            batchFootprints.resize(spanStart + count);
            batchSpans.resize(spanStart + count);
            if (count > kInlineSubresources) {
                scratchNumRows.resize(count);
                scratchRowSizes.resize(count);
                numRows = scratchNumRows.data();
                rowSizesInBytes = scratchRowSizes.data();
            }
        } catch (...) {
            batchFootprints.resize(spanStart);
            batchSpans.resize(spanStart);
            failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
            continue;
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT* itemFootprints = batchFootprints.data() + spanStart;
        SubresourceDetileSpan* itemSpans = batchSpans.data() + spanStart;
        UINT64 totalStagingBytes = 0ull;
        device_->GetCopyableFootprints(
            &nativeDesc, req.firstSubresource, count, 0ull,
            itemFootprints, numRows, rowSizesInBytes, &totalStagingBytes);
        if (totalStagingBytes == 0ull || totalStagingBytes == UINT64_MAX ||
            totalStagingBytes > kMaxSingleDetileBytes) {
            batchFootprints.resize(spanStart);
            batchSpans.resize(spanStart);
            failItem(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
            continue;
        }

        UINT64 requiredDstBufferBytes = totalStagingBytes;
        UINT64 totalUploadPackedBytes = 0ull;
        UINT64 totalRawSrcBytes = 0ull;
        const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(req.cpuSrc);
        const UINT dstElemBytes = item.expandB4G4R4A4 ? 4u : layout.format.bytes;
        bool spanOk = true;
        for (UINT i = 0u; i < count; ++i) {
            const UINT sub = req.firstSubresource + i;
            const UINT level = sub % nativeMips;
            const UINT slice = item.is3d ? 0u : (sub / nativeMips);
            const auto& mip = layout.mips[level];
            if (mip.inMipTail) {
                item.needsExtendedShader = true;
            }
            const UINT expectedDepth = item.is3d ? mip.realDepth : 1u;
            const UINT64 expectedRowBytes =
                static_cast<UINT64>(mip.widthElements) * static_cast<UINT64>(dstElemBytes);
            if (numRows[i] != mip.heightElements ||
                rowSizesInBytes[i] != expectedRowBytes ||
                itemFootprints[i].Footprint.Depth != expectedDepth ||
                itemFootprints[i].Footprint.RowPitch < expectedRowBytes ||
                (itemFootprints[i].Footprint.RowPitch & 3u) != 0u) {
                failItem(DetileRejectReason::FormatOrDesc, DXGI_ERROR_UNSUPPORTED);
                spanOk = false;
                break;
            }
            const UINT64 dstSlicePitch =
                static_cast<UINT64>(numRows[i]) * static_cast<UINT64>(itemFootprints[i].Footprint.RowPitch);
            const UINT64 dstSubBytes = static_cast<UINT64>(expectedDepth) * dstSlicePitch;
            if (dstSlicePitch > UINT32_MAX || dstSubBytes > UINT32_MAX) {
                failItem(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
                spanOk = false;
                break;
            }
            const UINT64 subDstEnd = itemFootprints[i].Offset + dstSubBytes;
            if (subDstEnd > requiredDstBufferBytes) {
                requiredDstBufferBytes = subDstEnd;
            }
            const size_t umaOffset = mip.offsetBytes + size_t(slice) * layout.arrayStrideBytes;
            UINT slabCount = 1u;
            size_t slabCopyBytes = 0u;
            size_t slabUmaStrideBytes = 0u;
            size_t umaBytes = 0u;
            if (!ComputeSubresourceSlabParams(
                    layout, mip, slabCount, slabCopyBytes, slabUmaStrideBytes, umaBytes)) {
                failItem(DetileRejectReason::FormatOrDesc, DXGI_ERROR_UNSUPPORTED);
                spanOk = false;
                break;
            }
            const UINT64 uploadSliceOffset = AlignUpU64(totalUploadPackedBytes, 256ull);
            const UINT64 uploadSliceAlignedBytes = AlignUpU64(static_cast<UINT64>(umaBytes), 256ull);
            if (uploadSliceAlignedBytes > kMaxSingleDetileBytes ||
                uploadSliceOffset > kMaxSingleDetileBytes - uploadSliceAlignedBytes) {
                failItem(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
                spanOk = false;
                break;
            }
            SubresourceDetileSpan span{
                sub, level, slice, umaOffset, umaBytes, uploadSliceOffset, 0ull,
                slabCount, slabCopyBytes, slabUmaStrideBytes};
            if (item.useBakedInput) {
                if (item.bakedInput->firstSubresource != req.firstSubresource ||
                    item.bakedInput->subresourceCount != count ||
                    item.bakedInput->subresourceRawBytes[i] != umaBytes ||
                    item.bakedInput->subresourceOffsets[i] > item.bakedInput->totalPackedBytes ||
                    umaBytes > item.bakedInput->totalPackedBytes - item.bakedInput->subresourceOffsets[i]) {
                    failItem(DetileRejectReason::UnreadableOrError, E_INVALIDARG);
                    spanOk = false;
                    break;
                }
                span.uploadSliceOffset = item.bakedInput->subresourceOffsets[i];
            } else {
                if (!ValidateSubresourceDetileSpan(srcBaseAddr, req.skipRangeValidation, span)) {
                    failItem(DetileRejectReason::UnreadableOrError, HRESULT_FROM_WIN32(ERROR_NOACCESS));
                    spanOk = false;
                    break;
                }
            }
            itemSpans[i] = span;
            totalUploadPackedBytes = uploadSliceOffset + uploadSliceAlignedBytes;
            totalRawSrcBytes += umaBytes;
        }
        if (!spanOk) {
            batchFootprints.resize(spanStart);
            batchSpans.resize(spanStart);
            continue;
        }
        requiredDstBufferBytes = AlignUpU64(requiredDstBufferBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (requiredDstBufferBytes > kMaxSingleDetileBytes) {
            batchFootprints.resize(spanStart);
            batchSpans.resize(spanStart);
            failItem(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
            continue;
        }

        item.uploadPackedBytes = totalUploadPackedBytes;
        item.requiredDstBufferBytes = requiredDstBufferBytes;
        item.totalRawSrcBytes = totalRawSrcBytes;
        item.totalStagingBytes = totalStagingBytes;
        if (!item.useBakedInput &&
            totalUploadPackedBytes > 0ull && totalUploadPackedBytes <= kMaxPooledUploadBytes) {
            if (!uploadRuns.empty()) {
                const UINT64 off = AlignUpU64(uploadRuns.back().totalBytes, 256ull);
                if (off <= kMaxPooledUploadBytes - totalUploadPackedBytes) {
                    item.uploadRunIndex = uploadRuns.size() - 1u;
                    item.uploadBatchOffset = off;
                    uploadRuns.back().totalBytes = off + totalUploadPackedBytes;
                    ++uploadRuns.back().itemCount;
                }
            }
            if (item.uploadRunIndex == SIZE_MAX) {
                try {
                    item.uploadRunIndex = uploadRuns.size();
                    item.uploadBatchOffset = 0ull;
                    uploadRuns.push_back(PooledRun{totalUploadPackedBytes, 1u});
                } catch (...) {
                    item.uploadRunIndex = SIZE_MAX;
                }
            }
        }
        try {
            if (computedOwnedLayout) {
                ownedLayouts.push_back(std::move(computedOwnedLayout));
            }
            prepared.push_back(std::move(item));
        } catch (...) {
            batchFootprints.resize(spanStart);
            batchSpans.resize(spanStart);
            failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
            continue;
        }
    }

    // Stage 2: Acquire upload staging slice(s) (1 combined pool lock for typical batches <= 16 MiB),
    // copy swizzled UMA spans, then acquire UAV slice(s) (1 combined pool lock for <= 16 MiB).
    std::vector<UploadSlice> runUploadSlices;
    std::vector<size_t> runUploadValidCounts;
    if (!uploadRuns.empty()) {
        try {
            runUploadSlices.resize(uploadRuns.size());
            runUploadValidCounts.assign(uploadRuns.size(), 0u);
            for (size_t ri = 0u; ri < uploadRuns.size(); ++ri) {
                if (uploadRuns[ri].itemCount > 1u && uploadRuns[ri].totalBytes > 0ull) {
                    UploadSlice slice{};
                    if (SUCCEEDED(AcquireUploadSlice(uploadRuns[ri].totalBytes, slice)) &&
                        slice.chunk && slice.data) {
                        runUploadSlices[ri] = std::move(slice);
                    }
                }
            }
        } catch (...) {
            runUploadSlices.clear();
            runUploadValidCounts.clear();
        }
    }

    size_t validCount = 0u;
    std::vector<PooledRun> uavRuns;
    for (auto& item : prepared) {
        const auto failPrepared = [&](DetileRejectReason reason, HRESULT hr) noexcept {
            item.valid = false;
            if (requests[item.reqIndex].outRejectReason) {
                *requests[item.reqIndex].outRejectReason = reason;
            }
            if (outResults) {
                outResults[item.reqIndex] = hr;
            }
        };
        if (item.useBakedInput) {
            item.uploadSlice.gpuBase = item.bakedInput->gpuBase;
            item.uploadSlice.dedicated = false;
        } else {
            std::byte* itemDstBase = nullptr;
            const bool itemUsesRunUpload =
                item.uploadRunIndex < runUploadSlices.size() &&
                runUploadSlices[item.uploadRunIndex].chunk &&
                runUploadSlices[item.uploadRunIndex].data;
            if (itemUsesRunUpload) {
                const auto& runSlice = runUploadSlices[item.uploadRunIndex];
                item.uploadSlice.data = runSlice.data + item.uploadBatchOffset;
                item.uploadSlice.offset = runSlice.offset + item.uploadBatchOffset;
                item.uploadSlice.gpuBase = runSlice.gpuBase + item.uploadBatchOffset;
                item.uploadSlice.dedicated = false;
                itemDstBase = item.uploadSlice.data;
            } else {
                const HRESULT hr = AcquireUploadSlice(item.uploadPackedBytes, item.uploadSlice);
                if (FAILED(hr) || !item.uploadSlice.chunk || !item.uploadSlice.data) {
                    failPrepared(DetileRejectReason::UnreadableOrError, FAILED(hr) ? hr : E_FAIL);
                    continue;
                }
                itemDstBase = item.uploadSlice.data;
            }

            const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(item.cpuSrc);
            const SubresourceDetileSpan* itemSpans = batchSpans.data() + item.spanStart;
            bool copyOk = true;
            for (UINT i = 0u; i < item.count; ++i) {
                const auto& span = itemSpans[i];
                std::byte* dstPtr = itemDstBase + span.uploadSliceOffset;
                if (!CopySubresourceDetileSpan(srcBaseAddr, item.skipRangeValidation, span, dstPtr)) {
                    copyOk = false;
                    break;
                }
            }
            if (!itemUsesRunUpload && item.uploadSlice.dedicated && item.uploadSlice.chunk &&
                item.uploadSlice.chunk->resource && item.uploadSlice.chunk->data) {
                const D3D12_RANGE writtenRange{0u, copyOk ? static_cast<SIZE_T>(item.uploadPackedBytes) : 0u};
                item.uploadSlice.chunk->resource->Unmap(0u, &writtenRange);
                item.uploadSlice.chunk->data = nullptr;
                item.uploadSlice.data = nullptr;
            }
            if (!copyOk) {
                failPrepared(DetileRejectReason::UnreadableOrError, HRESULT_FROM_WIN32(ERROR_NOACCESS));
                continue;
            }
            if (itemUsesRunUpload) {
                ++runUploadValidCounts[item.uploadRunIndex];
            }
        }
        ++validCount;
        if (item.requiredDstBufferBytes > 0ull && item.requiredDstBufferBytes <= kMaxPooledUavSliceBytes) {
            if (!uavRuns.empty()) {
                const UINT64 off = AlignUpU64(uavRuns.back().totalBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
                if (off <= kMaxPooledUavSliceBytes - item.requiredDstBufferBytes) {
                    item.uavRunIndex = uavRuns.size() - 1u;
                    item.uavBatchOffset = off;
                    uavRuns.back().totalBytes = off + item.requiredDstBufferBytes;
                    ++uavRuns.back().itemCount;
                }
            }
            if (item.uavRunIndex == SIZE_MAX) {
                try {
                    item.uavRunIndex = uavRuns.size();
                    item.uavBatchOffset = 0ull;
                    uavRuns.push_back(PooledRun{item.requiredDstBufferBytes, 1u});
                } catch (...) {
                    item.uavRunIndex = SIZE_MAX;
                }
            }
        }
    }
    for (size_t ri = 0u; ri < runUploadSlices.size(); ++ri) {
        auto& runSlice = runUploadSlices[ri];
        if (runSlice.dedicated && runSlice.chunk && runSlice.chunk->resource && runSlice.chunk->data) {
            const D3D12_RANGE writtenRange{
                0u,
                (runUploadValidCounts[ri] > 0u) ? static_cast<SIZE_T>(uploadRuns[ri].totalBytes) : 0u};
            runSlice.chunk->resource->Unmap(0u, &writtenRange);
            runSlice.chunk->data = nullptr;
            runSlice.data = nullptr;
        }
    }

    std::vector<UavSlice> runUavSlices;
    if (validCount > 0u && !uavRuns.empty()) {
        try {
            runUavSlices.resize(uavRuns.size());
            for (size_t ri = 0u; ri < uavRuns.size(); ++ri) {
                if (uavRuns[ri].itemCount > 1u && uavRuns[ri].totalBytes > 0ull) {
                    UavSlice slice{};
                    if (SUCCEEDED(AcquireUavSlice(uavRuns[ri].totalBytes, slice)) && slice.resource) {
                        runUavSlices[ri] = std::move(slice);
                    }
                }
            }
        } catch (...) {
            runUavSlices.clear();
        }
    }
    size_t readyCount = 0u;
    for (auto& item : prepared) {
        if (!item.valid) {
            continue;
        }
        if (item.uavRunIndex < runUavSlices.size() && runUavSlices[item.uavRunIndex].resource) {
            const auto& runSlice = runUavSlices[item.uavRunIndex];
            item.uavSlice.resource = runSlice.resource;
            item.uavSlice.offset = runSlice.offset + item.uavBatchOffset;
            item.uavSlice.gpuBase = runSlice.gpuBase + item.uavBatchOffset;
            ++readyCount;
        } else {
            const HRESULT hr = AcquireUavSlice(item.requiredDstBufferBytes, item.uavSlice);
            if (FAILED(hr) || !item.uavSlice.resource) {
                item.valid = false;
                if (requests[item.reqIndex].outRejectReason) {
                    *requests[item.reqIndex].outRejectReason = DetileRejectReason::UnreadableOrError;
                }
                if (outResults) {
                    outResults[item.reqIndex] = FAILED(hr) ? hr : E_FAIL;
                }
                continue;
            }
            ++readyCount;
        }
    }

    UINT64 succeededCount = 0ull;
    if (readyCount > 0u) {
        bool batchNeedsExtendedShader = false;
        size_t maxBarrierCount = 0u;
        for (const auto& item : prepared) {
            if (!item.valid) {
                continue;
            }
            if (item.needsExtendedShader) {
                batchNeedsExtendedShader = true;
            }
            maxBarrierCount += 1u;
            if (item.currentState != D3D12_RESOURCE_STATE_COPY_DEST) {
                maxBarrierCount += item.allSubresources ? 1u : static_cast<size_t>(item.count);
            }
        }
        ID3D12PipelineState* batchDispatchPso = ResolveDispatchPipelineState(batchNeedsExtendedShader);
        if (!batchDispatchPso) {
            for (const auto& item : prepared) {
                if (!item.valid) {
                    continue;
                }
                if (requests[item.reqIndex].outRejectReason) {
                    *requests[item.reqIndex].outRejectReason = DetileRejectReason::NotReady;
                }
                if (outResults) {
                    outResults[item.reqIndex] = E_FAIL;
                }
            }
            return E_FAIL;
        }
        std::vector<D3D12_RESOURCE_BARRIER> barriers;
        try {
            const size_t retainSlots =
                runUploadSlices.size() + runUavSlices.size() + readyCount * 2u;
            retainedResources.reserve(retainedResources.size() + retainSlots);
            barriers.reserve(maxBarrierCount);
        } catch (...) {
            for (const auto& item : prepared) {
                if (!item.valid) {
                    continue;
                }
                if (requests[item.reqIndex].outRejectReason) {
                    *requests[item.reqIndex].outRejectReason = DetileRejectReason::UnreadableOrError;
                }
                if (outResults) {
                    outResults[item.reqIndex] = E_OUTOFMEMORY;
                }
            }
            return E_OUTOFMEMORY;
        }

        // 1. Set Compute RS + PSO once and dispatch all subresources of all batched textures.
        list.SetComputeRootSignature(rootSignature_.Get());
        list.SetPipelineState(batchDispatchPso);

        UINT64 batchDispatches = 0ull;
        UINT64 batchRawBytes = 0ull;
        UINT64 batchStagingBytes = 0ull;
        bool hasPrevPattern = false;
        bool hasPrevMipWords = false;
        UINT32 prevMipWords[kPerMipDetileRootConstantCount]{};
        UINT32 prevTailWords[kTailDetileRootConstantCount]{};
        UINT32 prevElemBytesAndFlags = 0u;
        UINT32 prevXCount = 0u;
        UINT32 prevYCount = 0u;
        UINT32 prevZCount = 0u;
        UINT32 prevXBitsPacked = 0u;
        UINT32 prevYBitsPacked = 0u;
        UINT32 prevZBitsPacked = 0u;
        for (const auto& item : prepared) {
            if (!item.valid) {
                continue;
            }
            const ScarlettTextureLayout& layout = *item.layout;
            const UINT elemBytes = layout.format.bytes;
            const UINT tileW = item.isThick3d ? layout.pattern3d->width() : layout.pattern2d->width();
            const UINT tileH = item.isThick3d ? layout.pattern3d->height() : layout.pattern2d->height();
            const UINT32 elemBytesAndFlags =
                elemBytes |
                (item.isThick3d ? kDetileFlag3D : 0u) |
                (item.isThin3d ? kDetileFlagThin3D : 0u) |
                (item.expandB4G4R4A4 ? kDetileFlagExpandB4G4R4A4 : 0u);
            const UINT xCount = item.isThick3d ? layout.pattern3d->xCount : layout.pattern2d->xCount;
            const UINT yCount = item.isThick3d ? layout.pattern3d->yCount : layout.pattern2d->yCount;
            const UINT zCount = item.isThick3d ? layout.pattern3d->zCount : 0u;
            const bool patternSameAsPrev =
                hasPrevPattern &&
                prevElemBytesAndFlags == elemBytesAndFlags &&
                prevXCount == xCount &&
                prevYCount == yCount &&
                prevZCount == zCount &&
                prevXBitsPacked == item.xBitsPacked &&
                prevYBitsPacked == item.yBitsPacked &&
                prevZBitsPacked == item.zBitsPacked;
            DetileRootConstants rc{};
            rc.elemBytesAndFlags = elemBytesAndFlags;
            rc.xCount = xCount;
            rc.yCount = yCount;
            rc.zCount = zCount;
            rc.xBitsPacked = item.xBitsPacked;
            rc.yBitsPacked = item.yBitsPacked;
            rc.zBitsPacked = item.zBitsPacked;
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* itemFootprints = batchFootprints.data() + item.spanStart;
            const SubresourceDetileSpan* itemSpans = batchSpans.data() + item.spanStart;

            for (UINT i = 0u; i < item.count; ++i) {
                const auto& span = itemSpans[i];
                const auto& mip = layout.mips[span.level];
                const UINT expectedDepth = item.is3d ? mip.realDepth : 1u;
                const UINT tilesX = mip.inMipTail ? 1u : (mip.pitchElements / tileW);
                const UINT tilesY = item.isThick3d
                    ? (mip.inMipTail ? 1u : (mip.paddedHeightElements / tileH))
                    : 0u;
                const UINT64 dstSlicePitch =
                    static_cast<UINT64>(mip.heightElements) *
                    static_cast<UINT64>(itemFootprints[i].Footprint.RowPitch);
                const UINT64 dstSubBytes = static_cast<UINT64>(expectedDepth) * dstSlicePitch;
                rc.widthElems = mip.widthElements;
                rc.heightElems = mip.heightElements;
                rc.dstRowPitch = itemFootprints[i].Footprint.RowPitch;
                rc.tilesX = tilesX;
                rc.tilesY = tilesY;
                rc.inMipTail = mip.inMipTail ? 1u : 0u;
                rc.srcLimitBytes = static_cast<UINT32>(span.umaReadBytes);
                rc.dstLimitBytes = static_cast<UINT32>(dstSubBytes);
                rc.depthSlices = expectedDepth;
                rc.dstSlicePitch = item.is3d ? static_cast<UINT32>(dstSlicePitch) : 0u;
                rc.tailX = mip.inMipTail ? mip.tailX : 0u;
                rc.tailY = mip.inMipTail ? mip.tailY : 0u;
                rc.tailBaseBytes = (!item.isThick3d && mip.inMipTail) ? static_cast<UINT32>(mip.offsetBytes) : 0u;
                rc.slabStrideBytes = item.is3d ? static_cast<UINT32>(span.slabCopyBytes) : 0u;

                if (i == 0u && !patternSameAsPrev) {
                    list.SetComputeRoot32BitConstants(
                        0u, static_cast<UINT>(sizeof(rc) / sizeof(UINT32)), &rc, 0u);
                    std::memcpy(prevMipWords, &rc, sizeof(prevMipWords));
                    std::memcpy(prevTailWords, &rc.tailX, sizeof(prevTailWords));
                    hasPrevMipWords = true;
                } else {
                    if (!hasPrevMipWords || std::memcmp(prevMipWords, &rc, sizeof(prevMipWords)) != 0) {
                        list.SetComputeRoot32BitConstants(0u, kPerMipDetileRootConstantCount, &rc, 0u);
                        std::memcpy(prevMipWords, &rc, sizeof(prevMipWords));
                    }
                    if (!hasPrevMipWords || std::memcmp(prevTailWords, &rc.tailX, sizeof(prevTailWords)) != 0) {
                        list.SetComputeRoot32BitConstants(
                            0u, kTailDetileRootConstantCount, &rc.tailX, kTailDetileRootConstantOffset);
                        std::memcpy(prevTailWords, &rc.tailX, sizeof(prevTailWords));
                    }
                    hasPrevMipWords = true;
                }
                list.SetComputeRootShaderResourceView(1u, item.uploadSlice.gpuBase + span.uploadSliceOffset);
                list.SetComputeRootUnorderedAccessView(2u, item.uavSlice.gpuBase + itemFootprints[i].Offset);

                UINT threadsX = mip.widthElements;
                if (!item.expandB4G4R4A4 && elemBytes == 2u) {
                    threadsX = (mip.widthElements + 1u) >> 1u;
                } else if (!item.expandB4G4R4A4 && elemBytes == 1u) {
                    threadsX = (mip.widthElements + 3u) >> 2u;
                }
                const UINT groupsX = (threadsX + 7u) >> 3u;
                const UINT groupsY = (mip.heightElements + 3u) >> 2u;
                list.Dispatch(groupsX, groupsY, expectedDepth);
            }
            hasPrevPattern = true;
            prevElemBytesAndFlags = elemBytesAndFlags;
            prevXCount = xCount;
            prevYCount = yCount;
            prevZCount = zCount;
            prevXBitsPacked = item.xBitsPacked;
            prevYBitsPacked = item.yBitsPacked;
            prevZBitsPacked = item.zBitsPacked;
            batchDispatches += item.count;
            batchRawBytes += item.totalRawSrcBytes;
            batchStagingBytes += item.totalStagingBytes;
        }

        // 2. Single batched pre-copy barrier: deduplicated UAV buffers + all destination textures.
        for (const auto& item : prepared) {
            if (!item.valid) {
                continue;
            }
            ID3D12Resource* uavRes = item.uavSlice.resource.Get();
            if (uavRes) {
                bool uavSeen = false;
                for (const auto& b : barriers) {
                    if (b.Transition.pResource == uavRes) {
                        uavSeen = true;
                        break;
                    }
                }
                if (!uavSeen) {
                    D3D12_RESOURCE_BARRIER uavToCopy{};
                    uavToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    uavToCopy.Transition.pResource = uavRes;
                    uavToCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    uavToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    uavToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    barriers.push_back(uavToCopy);
                }
            }
            if (item.currentState != D3D12_RESOURCE_STATE_COPY_DEST) {
                if (item.allSubresources) {
                    D3D12_RESOURCE_BARRIER texToCopy{};
                    texToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    texToCopy.Transition.pResource = item.destTexture;
                    texToCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    texToCopy.Transition.StateBefore = item.currentState;
                    texToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    barriers.push_back(texToCopy);
                } else {
                    for (UINT i = 0u; i < item.count; ++i) {
                        D3D12_RESOURCE_BARRIER texToCopy{};
                        texToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        texToCopy.Transition.pResource = item.destTexture;
                        texToCopy.Transition.Subresource = item.firstSubresource + i;
                        texToCopy.Transition.StateBefore = item.currentState;
                        texToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                        barriers.push_back(texToCopy);
                    }
                }
            }
        }
        list.ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

        // 3. CopyTextureRegion loop for every batched texture/subresource.
        for (const auto& item : prepared) {
            if (!item.valid) {
                continue;
            }
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* itemFootprints = batchFootprints.data() + item.spanStart;
            for (UINT i = 0u; i < item.count; ++i) {
                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = item.destTexture;
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = item.firstSubresource + i;

                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.pResource = item.uavSlice.resource.Get();
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint = itemFootprints[i];
                srcLoc.PlacedFootprint.Offset += item.uavSlice.offset;

                list.CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
            }
        }

        // 4. Single batched post-copy barrier reversing all transitions in place.
        for (auto& b : barriers) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        }
        list.ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

        const auto retainDedup = [&](ComPtr<ID3D12Resource>&& res) noexcept {
            if (!res) {
                return;
            }
            const size_t n = retainedResources.size();
            const size_t scanStart = (n > 16u) ? (n - 16u) : 0u;
            for (size_t k = scanStart; k < n; ++k) {
                if (retainedResources[k].Get() == res.Get()) {
                    return;
                }
            }
            try {
                retainedResources.push_back(std::move(res));
            } catch (...) {
            }
        };
        for (size_t ri = 0u; ri < runUploadSlices.size(); ++ri) {
            if (runUploadValidCounts[ri] > 0u &&
                runUploadSlices[ri].chunk && runUploadSlices[ri].chunk->resource) {
                ComPtr<ID3D12Resource> uploadKeepAlive = runUploadSlices[ri].chunk->resource;
                retainDedup(std::move(uploadKeepAlive));
            }
        }
        for (auto& uavRun : runUavSlices) {
            if (uavRun.resource) {
                retainDedup(std::move(uavRun.resource));
            }
        }
        for (auto& item : prepared) {
            if (!item.valid) {
                continue;
            }
            const bool itemUsedRunUpload =
                item.uploadRunIndex < runUploadSlices.size() &&
                runUploadSlices[item.uploadRunIndex].chunk;
            if (item.useBakedInput && item.bakedInput && item.bakedInput->uploadResource) {
                ComPtr<ID3D12Resource> bakedKeepAlive = item.bakedInput->uploadResource;
                retainDedup(std::move(bakedKeepAlive));
                bakedInputsUsed_.fetch_add(1u, std::memory_order_relaxed);
                bakedInputBytes_.fetch_add(item.totalRawSrcBytes, std::memory_order_relaxed);
            } else if (!itemUsedRunUpload && item.uploadSlice.chunk && item.uploadSlice.chunk->resource) {
                ComPtr<ID3D12Resource> uploadKeepAlive = item.uploadSlice.chunk->resource;
                retainDedup(std::move(uploadKeepAlive));
            }
            if (item.uavSlice.resource) {
                retainDedup(std::move(item.uavSlice.resource));
            }
            if (outResults) {
                outResults[item.reqIndex] = S_OK;
            }
            ++succeededCount;
        }
        uploads_.fetch_add(static_cast<UINT64>(readyCount), std::memory_order_relaxed);
        dispatches_.fetch_add(batchDispatches, std::memory_order_relaxed);
        srcBytesCopied_.fetch_add(batchRawBytes, std::memory_order_relaxed);
        dstBytesDetiled_.fetch_add(batchStagingBytes, std::memory_order_relaxed);
        barrierCalls_.fetch_add(2u, std::memory_order_relaxed);
        barrierTransitions_.fetch_add(static_cast<UINT64>(barriers.size()) * 2ull, std::memory_order_relaxed);
        batchCalls_.fetch_add(1u, std::memory_order_relaxed);
        psoSetCalls_.fetch_add(1u, std::memory_order_relaxed);
    }

    for (const size_t dupIdx : deferredDuplicates) {
        const auto& req = requests[dupIdx];
        const HRESULT dupHr = RecordTextureDetileUploadInternal(
            list, *req.destTexture, *req.scarlettDesc, req.cpuSrc, req.currentState,
            retainedResources, req.firstSubresource, req.subresourceCount,
            req.skipRangeValidation, req.precomputedLayout, req.minBytesThreshold,
            req.precomputedNativeDesc, req.outRejectReason, req.bakedInput);
        if (outResults) {
            outResults[dupIdx] = dupHr;
        }
        if (SUCCEEDED(dupHr)) {
            ++succeededCount;
        }
    }

    return (succeededCount > 0ull) ? S_OK : DXGI_ERROR_UNSUPPORTED;
}

HRESULT Rdna2DetileCs::BakeUploadInput(
    D3D12_COMMAND_LIST_TYPE targetListType,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc,
    D3D12_RESOURCE_STATES currentState,
    BakedUploadInput& outBaked,
    UINT firstSubresource,
    UINT subresourceCount,
    bool skipRangeValidation,
    const ScarlettTextureLayout* precomputedLayout,
    UINT64 minBytesThreshold,
    const D3D12_RESOURCE_DESC* precomputedNativeDesc,
    DetileRejectReason* outRejectReason) noexcept
{
    outBaked = {};
    DetileUploadRequest req{};
    req.destTexture = &destTexture;
    req.scarlettDesc = &scarlettDesc;
    req.cpuSrc = cpuSrc;
    req.currentState = currentState;
    req.firstSubresource = firstSubresource;
    req.subresourceCount = subresourceCount;
    req.skipRangeValidation = skipRangeValidation;
    req.precomputedLayout = precomputedLayout;
    req.minBytesThreshold = minBytesThreshold;
    req.precomputedNativeDesc = precomputedNativeDesc;
    req.outRejectReason = outRejectReason;

    std::vector<BakedUploadInput> bakedVec;
    HRESULT hr = E_FAIL;
    const HRESULT batchHr = BakeUploadInputBatch(targetListType, &req, 1u, bakedVec, &hr);
    if (SUCCEEDED(hr) && !bakedVec.empty() && bakedVec[0].IsValid()) {
        outBaked = std::move(bakedVec[0]);
        return S_OK;
    }
    return FAILED(hr) ? hr : batchHr;
}

HRESULT Rdna2DetileCs::BakeUploadInputBatch(
    D3D12_COMMAND_LIST_TYPE targetListType,
    const DetileUploadRequest* requests,
    size_t requestCount,
    std::vector<BakedUploadInput>& outBaked,
    HRESULT* outResults) noexcept
{
    outBaked.clear();
    if (requestCount == 0u) {
        return S_OK;
    }
    if (!requests) {
        return E_POINTER;
    }
    try {
        outBaked.resize(requestCount);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    if (FAILED(EnsureReadyForRecording())) {
        for (size_t i = 0u; i < requestCount; ++i) {
            if (requests[i].outRejectReason) {
                *requests[i].outRejectReason = DetileRejectReason::NotReady;
            }
            if (outResults) {
                outResults[i] = E_UNEXPECTED;
            }
        }
        return E_UNEXPECTED;
    }
    if (targetListType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        targetListType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        for (size_t i = 0u; i < requestCount; ++i) {
            if (requests[i].outRejectReason) {
                *requests[i].outRejectReason = DetileRejectReason::ListType;
            }
            if (outResults) {
                outResults[i] = DXGI_ERROR_UNSUPPORTED;
            }
        }
        return DXGI_ERROR_UNSUPPORTED;
    }

    struct BakeItem {
        size_t reqIndex = 0u;
        UINT firstSubresource = 0u;
        UINT count = 0u;
        size_t spanStart = 0u;
        UINT64 uploadPackedBytes = 0ull;
        UINT64 totalRawSrcBytes = 0ull;
        UINT64 uploadBatchOffset = 0ull;
        size_t uploadRunIndex = SIZE_MAX;
        const void* cpuSrc = nullptr;
        bool skipRangeValidation = false;
    };
    struct BakeRun {
        UINT64 totalBytes = 0ull;
        size_t itemCount = 0u;
    };

    std::vector<BakeItem> items;
    std::vector<SubresourceDetileSpan> allSpans;
    std::vector<BakeRun> uploadRuns;
    try {
        items.reserve(requestCount);
        allSpans.reserve(requestCount * 4u);
    } catch (...) {
        return E_OUTOFMEMORY;
    }

    for (size_t r = 0u; r < requestCount; ++r) {
        const auto& req = requests[r];
        const auto failReq = [&](DetileRejectReason reason, HRESULT hr) noexcept {
            if (req.outRejectReason) {
                *req.outRejectReason = reason;
            }
            if (outResults) {
                outResults[r] = hr;
            }
        };
        if (req.outRejectReason) {
            *req.outRejectReason = DetileRejectReason::Supported;
        }
        if (req.bakedInput && req.bakedInput->IsValid()) {
            try {
                outBaked[r] = *req.bakedInput;
            } catch (...) {
                failReq(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
                continue;
            }
            if (outResults) {
                outResults[r] = S_OK;
            }
            continue;
        }
        if (!req.destTexture || !req.scarlettDesc || !req.cpuSrc) {
            failReq(DetileRejectReason::UnreadableOrError, E_POINTER);
            continue;
        }
        if (targetListType == D3D12_COMMAND_LIST_TYPE_COMPUTE &&
            !IsComputeCompatibleState(req.currentState)) {
            failReq(DetileRejectReason::ListType, DXGI_ERROR_UNSUPPORTED);
            continue;
        }
        ScarlettTextureLayout computedLayout{};
        const ScarlettTextureLayout* layoutPtr = req.precomputedLayout;
        if (!layoutPtr) {
            const HRESULT layHr = ComputeScarlettTextureLayout(*req.scarlettDesc, computedLayout);
            if (FAILED(layHr)) {
                failReq(DetileRejectReason::FormatOrDesc, layHr);
                continue;
            }
            layoutPtr = &computedLayout;
        }
        const ScarlettTextureLayout& layout = *layoutPtr;
        const D3D12_RESOURCE_DESC nativeDesc =
            req.precomputedNativeDesc ? *req.precomputedNativeDesc : req.destTexture->GetDesc();
        const DetileRejectReason canReason = ValidateDetileAndPackPatternByListType(
            targetListType, *req.destTexture, *req.scarlettDesc, layout,
            req.firstSubresource, req.subresourceCount, req.minBytesThreshold, &nativeDesc,
            nullptr, nullptr, nullptr, nullptr);
        if (canReason != DetileRejectReason::Supported) {
            failReq(canReason, DXGI_ERROR_UNSUPPORTED);
            continue;
        }
        const bool is3d = layout.volume;
        const UINT nativeMips = nativeDesc.MipLevels;
        const UINT nativeSlices = is3d ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
        const UINT totalNativeSubresources = nativeMips * nativeSlices;
        const UINT count = (req.subresourceCount == UINT_MAX)
            ? (totalNativeSubresources - req.firstSubresource)
            : req.subresourceCount;
        const size_t spanStart = allSpans.size();
        try {
            allSpans.resize(spanStart + count);
        } catch (...) {
            failReq(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
            continue;
        }
        UINT64 totalUploadPackedBytes = 0ull;
        UINT64 totalRawSrcBytes = 0ull;
        const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(req.cpuSrc);
        bool spanOk = true;
        for (UINT i = 0u; i < count; ++i) {
            const UINT sub = req.firstSubresource + i;
            const UINT level = sub % nativeMips;
            const UINT slice = is3d ? 0u : (sub / nativeMips);
            const auto& mip = layout.mips[level];
            const size_t umaOffset = mip.offsetBytes + size_t(slice) * layout.arrayStrideBytes;
            UINT slabCount = 1u;
            size_t slabCopyBytes = 0u;
            size_t slabUmaStrideBytes = 0u;
            size_t umaBytes = 0u;
            if (!ComputeSubresourceSlabParams(
                    layout, mip, slabCount, slabCopyBytes, slabUmaStrideBytes, umaBytes)) {
                failReq(DetileRejectReason::FormatOrDesc, DXGI_ERROR_UNSUPPORTED);
                spanOk = false;
                break;
            }
            const UINT64 uploadSliceOffset = AlignUpU64(totalUploadPackedBytes, 256ull);
            const UINT64 uploadSliceAlignedBytes = AlignUpU64(static_cast<UINT64>(umaBytes), 256ull);
            if (uploadSliceAlignedBytes > kMaxSingleDetileBytes ||
                uploadSliceOffset > kMaxSingleDetileBytes - uploadSliceAlignedBytes) {
                failReq(DetileRejectReason::ExceedsMaxBytes, DXGI_ERROR_UNSUPPORTED);
                spanOk = false;
                break;
            }
            SubresourceDetileSpan span{
                sub, level, slice, umaOffset, umaBytes, uploadSliceOffset, 0ull,
                slabCount, slabCopyBytes, slabUmaStrideBytes};
            if (!ValidateSubresourceDetileSpan(srcBaseAddr, req.skipRangeValidation, span)) {
                failReq(DetileRejectReason::UnreadableOrError, HRESULT_FROM_WIN32(ERROR_NOACCESS));
                spanOk = false;
                break;
            }
            allSpans[spanStart + i] = span;
            totalUploadPackedBytes = uploadSliceOffset + uploadSliceAlignedBytes;
            totalRawSrcBytes += umaBytes;
        }
        if (!spanOk) {
            allSpans.resize(spanStart);
            continue;
        }
        BakeItem item{};
        item.reqIndex = r;
        item.firstSubresource = req.firstSubresource;
        item.count = count;
        item.spanStart = spanStart;
        item.uploadPackedBytes = totalUploadPackedBytes;
        item.totalRawSrcBytes = totalRawSrcBytes;
        item.cpuSrc = req.cpuSrc;
        item.skipRangeValidation = req.skipRangeValidation;
        if (totalUploadPackedBytes > 0ull && totalUploadPackedBytes <= kMaxPooledUploadBytes) {
            if (!uploadRuns.empty()) {
                const UINT64 off = AlignUpU64(uploadRuns.back().totalBytes, 256ull);
                if (off <= kMaxPooledUploadBytes - totalUploadPackedBytes) {
                    item.uploadRunIndex = uploadRuns.size() - 1u;
                    item.uploadBatchOffset = off;
                    uploadRuns.back().totalBytes = off + totalUploadPackedBytes;
                    ++uploadRuns.back().itemCount;
                }
            }
            if (item.uploadRunIndex == SIZE_MAX) {
                try {
                    item.uploadRunIndex = uploadRuns.size();
                    item.uploadBatchOffset = 0ull;
                    uploadRuns.push_back(BakeRun{totalUploadPackedBytes, 1u});
                } catch (...) {
                    item.uploadRunIndex = SIZE_MAX;
                }
            }
        }
        try {
            items.push_back(item);
        } catch (...) {
            allSpans.resize(spanStart);
            failReq(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
        }
    }

    std::vector<UploadSlice> runUploadSlices;
    std::vector<size_t> runValidCounts;
    if (!uploadRuns.empty()) {
        try {
            runUploadSlices.resize(uploadRuns.size());
            runValidCounts.assign(uploadRuns.size(), 0u);
            for (size_t ri = 0u; ri < uploadRuns.size(); ++ri) {
                if (uploadRuns[ri].itemCount > 1u && uploadRuns[ri].totalBytes > 0ull) {
                    UploadSlice sl{};
                    if (SUCCEEDED(AcquireUploadSlice(uploadRuns[ri].totalBytes, sl)) &&
                        sl.chunk && sl.data) {
                        runUploadSlices[ri] = std::move(sl);
                    }
                }
            }
        } catch (...) {
            runUploadSlices.clear();
            runValidCounts.clear();
        }
    }

    size_t bakedOkCount = 0u;
    for (size_t r = 0u; r < requestCount; ++r) {
        if (outBaked[r].IsValid()) {
            ++bakedOkCount;
        }
    }
    for (const auto& item : items) {
        const auto failItem = [&](DetileRejectReason reason, HRESULT hr) noexcept {
            if (requests[item.reqIndex].outRejectReason) {
                *requests[item.reqIndex].outRejectReason = reason;
            }
            if (outResults) {
                outResults[item.reqIndex] = hr;
            }
        };
        UploadSlice slice{};
        const bool usesRun =
            item.uploadRunIndex < runUploadSlices.size() &&
            runUploadSlices[item.uploadRunIndex].chunk &&
            runUploadSlices[item.uploadRunIndex].data;
        if (usesRun) {
            const auto& runSl = runUploadSlices[item.uploadRunIndex];
            slice.chunk = runSl.chunk;
            slice.data = runSl.data + item.uploadBatchOffset;
            slice.offset = runSl.offset + item.uploadBatchOffset;
            slice.gpuBase = runSl.gpuBase + item.uploadBatchOffset;
            slice.dedicated = false;
        } else {
            const HRESULT hr = AcquireUploadSlice(item.uploadPackedBytes, slice);
            if (FAILED(hr) || !slice.chunk || !slice.data) {
                failItem(DetileRejectReason::UnreadableOrError, FAILED(hr) ? hr : E_FAIL);
                continue;
            }
        }

        const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(item.cpuSrc);
        const SubresourceDetileSpan* itemSpans = allSpans.data() + item.spanStart;
        bool copyOk = true;
        for (UINT i = 0u; i < item.count; ++i) {
            const auto& span = itemSpans[i];
            std::byte* dstPtr = slice.data + span.uploadSliceOffset;
            if (!CopySubresourceDetileSpan(srcBaseAddr, item.skipRangeValidation, span, dstPtr)) {
                copyOk = false;
                break;
            }
        }
        if (!usesRun && slice.dedicated && slice.chunk && slice.chunk->resource && slice.chunk->data) {
            const D3D12_RANGE writtenRange{0u, copyOk ? static_cast<SIZE_T>(item.uploadPackedBytes) : 0u};
            slice.chunk->resource->Unmap(0u, &writtenRange);
            slice.chunk->data = nullptr;
            slice.data = nullptr;
        }
        if (!copyOk) {
            failItem(DetileRejectReason::UnreadableOrError, HRESULT_FROM_WIN32(ERROR_NOACCESS));
            continue;
        }

        BakedUploadInput baked{};
        baked.uploadResource = slice.chunk->resource;
        baked.gpuBase = slice.gpuBase;
        baked.totalPackedBytes = item.uploadPackedBytes;
        baked.totalRawSrcBytes = item.totalRawSrcBytes;
        baked.firstSubresource = item.firstSubresource;
        baked.subresourceCount = item.count;
        baked.chunkKeepAlive = slice.chunk;
        try {
            baked.subresourceOffsets.resize(item.count);
            baked.subresourceRawBytes.resize(item.count);
            for (UINT i = 0u; i < item.count; ++i) {
                baked.subresourceOffsets[i] = itemSpans[i].uploadSliceOffset;
                baked.subresourceRawBytes[i] = itemSpans[i].umaReadBytes;
            }
        } catch (...) {
            failItem(DetileRejectReason::UnreadableOrError, E_OUTOFMEMORY);
            continue;
        }
        outBaked[item.reqIndex] = std::move(baked);
        if (outResults) {
            outResults[item.reqIndex] = S_OK;
        }
        if (usesRun) {
            ++runValidCounts[item.uploadRunIndex];
        }
        ++bakedOkCount;
    }

    for (size_t ri = 0u; ri < runUploadSlices.size(); ++ri) {
        auto& runSl = runUploadSlices[ri];
        if (runSl.dedicated && runSl.chunk && runSl.chunk->resource && runSl.chunk->data) {
            const D3D12_RANGE writtenRange{
                0u,
                (runValidCounts[ri] > 0u) ? static_cast<SIZE_T>(uploadRuns[ri].totalBytes) : 0u};
            runSl.chunk->resource->Unmap(0u, &writtenRange);
            runSl.chunk->data = nullptr;
            runSl.data = nullptr;
        }
    }

    return (bakedOkCount > 0u) ? S_OK : DXGI_ERROR_UNSUPPORTED;
}

Rdna2DetileCs::Stats Rdna2DetileCs::SnapshotStats() const noexcept
{
    Stats s{};
    s.uploads = uploads_.load(std::memory_order_relaxed);
    s.dispatches = dispatches_.load(std::memory_order_relaxed);
    s.srcBytesCopied = srcBytesCopied_.load(std::memory_order_relaxed);
    s.dstBytesDetiled = dstBytesDetiled_.load(std::memory_order_relaxed);
    s.uavPoolHits = uavPoolHits_.load(std::memory_order_relaxed);
    s.uavPoolMisses = uavPoolMisses_.load(std::memory_order_relaxed);
    s.uploadPoolHits = uploadPoolHits_.load(std::memory_order_relaxed);
    s.uploadPoolMisses = uploadPoolMisses_.load(std::memory_order_relaxed);
    s.barrierCalls = barrierCalls_.load(std::memory_order_relaxed);
    s.barrierTransitions = barrierTransitions_.load(std::memory_order_relaxed);
    s.batchCalls = batchCalls_.load(std::memory_order_relaxed);
    s.psoSetCalls = psoSetCalls_.load(std::memory_order_relaxed);
    s.psoCacheHits = psoCacheHits_.load(std::memory_order_relaxed);
    s.psoCompilations = psoCompilations_.load(std::memory_order_relaxed);
    s.bakedInputsUsed = bakedInputsUsed_.load(std::memory_order_relaxed);
    s.bakedInputBytes = bakedInputBytes_.load(std::memory_order_relaxed);
    return s;
}

// ---------------------------------------------------------------------------
// Rdna2DetilePsoWarmup
// ---------------------------------------------------------------------------

Rdna2DetilePsoWarmup::~Rdna2DetilePsoWarmup() noexcept
{
    Shutdown();
}

HRESULT Rdna2DetilePsoWarmup::Start(ID3D12Device* device) noexcept
{
    if (!device) {
        return E_INVALIDARG;
    }
    std::lock_guard<std::mutex> threadLock(threadMutex_);
    {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        if (started_.load(std::memory_order_relaxed)) {
            return (targetDevice_ == device) ? S_OK : E_UNEXPECTED;
        }
        targetDevice_ = device;
        done_ = false;
        status_ = E_PENDING;
        started_.store(true, std::memory_order_release);
    }

    bool isBuilder = false;
    auto entry = Rdna2DetileCs::SharedDevicePsoEntry::AcquireOrCreate(device, isBuilder);
    if (!entry) {
        {
            std::lock_guard<std::mutex> stateLock(stateMutex_);
            status_ = E_OUTOFMEMORY;
            done_ = true;
            complete_.store(true, std::memory_order_release);
        }
        stateCv_.notify_all();
        return E_OUTOFMEMORY;
    }

    if (!isBuilder && entry->IsCompleted()) {
        const HRESULT hr = entry->Wait();
        {
            std::lock_guard<std::mutex> stateLock(stateMutex_);
            if (SUCCEEDED(hr)) {
                entry_ = std::move(entry);
            }
            status_ = hr;
            done_ = true;
            complete_.store(true, std::memory_order_release);
        }
        stateCv_.notify_all();
        return hr;
    }

    try {
        worker_ = std::thread([this, entry, isBuilder]() noexcept {
            const HRESULT hr = isBuilder ? entry->Build() : entry->Wait();
            {
                std::lock_guard<std::mutex> stateLock(stateMutex_);
                if (SUCCEEDED(hr)) {
                    entry_ = entry;
                }
                status_ = hr;
                done_ = true;
                complete_.store(true, std::memory_order_release);
            }
            stateCv_.notify_all();
        });
    } catch (...) {
        if (isBuilder) {
            entry->FailBuild(E_OUTOFMEMORY);
        }
        {
            std::lock_guard<std::mutex> stateLock(stateMutex_);
            status_ = E_OUTOFMEMORY;
            done_ = true;
            complete_.store(true, std::memory_order_release);
        }
        stateCv_.notify_all();
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

bool Rdna2DetilePsoWarmup::IsComplete() const noexcept
{
    return complete_.load(std::memory_order_acquire);
}

HRESULT Rdna2DetilePsoWarmup::Wait() noexcept
{
    HRESULT status = E_UNEXPECTED;
    {
        std::unique_lock<std::mutex> stateLock(stateMutex_);
        if (!started_.load(std::memory_order_acquire)) {
            return E_UNEXPECTED;
        }
        stateCv_.wait(stateLock, [this]() noexcept { return done_; });
        status = status_;
    }
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> threadLock(threadMutex_);
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
            toJoin = std::move(worker_);
        }
    }
    if (toJoin.joinable()) {
        try {
            toJoin.join();
        } catch (...) {
            if (toJoin.joinable()) {
                try {
                    toJoin.detach();
                } catch (...) {
                }
            }
        }
    }
    return status;
}

void Rdna2DetilePsoWarmup::Shutdown() noexcept
{
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> threadLock(threadMutex_);
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
            toJoin = std::move(worker_);
        } else if (worker_.joinable()) {
            try {
                worker_.detach();
            } catch (...) {
            }
        }
    }
    if (toJoin.joinable()) {
        try {
            toJoin.join();
        } catch (...) {
            if (toJoin.joinable()) {
                try {
                    toJoin.detach();
                } catch (...) {
                }
            }
        }
    }
    std::shared_ptr<Rdna2DetileCs::SharedDevicePsoEntry> droppedEntry;
    {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        droppedEntry = std::move(entry_);
        started_.store(false, std::memory_order_release);
        complete_.store(false, std::memory_order_release);
        done_ = false;
        status_ = E_PENDING;
        targetDevice_ = nullptr;
    }
    droppedEntry.reset();
}

UINT32 ReadAsyncCoalesceWindowEnvUs() noexcept
{
    wchar_t buf[32]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_ASYNC_DETILE_COALESCE_US", buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u || len >= std::size(buf)) {
        return 0u;
    }
    wchar_t* endPtr = nullptr;
    const unsigned long long val = std::wcstoull(buf, &endPtr, 10);
    if (endPtr == buf || *endPtr != L'\0') {
        return 0u;
    }
    return static_cast<UINT32>((std::min)(val, 5000ull));
}

UINT64 EstimateTextureJobBytes(const Rdna2AsyncTextureUploader::TextureUploadJob& job) noexcept
{
    if (job.precomputedLayout && job.precomputedLayout->totalSizeBytes > 0u) {
        return static_cast<UINT64>(job.precomputedLayout->totalSizeBytes);
    }
    if (job.scarlettDesc) {
        const rdna2::Format fmt = rdna2::describe(job.scarlettDesc->Format);
        if (fmt.bytes > 0u && fmt.texels > 0u) {
            const UINT64 ew = (job.scarlettDesc->Width + fmt.texels - 1u) / fmt.texels;
            const UINT64 eh = (static_cast<UINT64>(job.scarlettDesc->Height) + fmt.texels - 1u) / fmt.texels;
            const UINT64 depth = (std::max)(UINT64{1u}, static_cast<UINT64>(job.scarlettDesc->DepthOrArraySize));
            return ew * eh * depth * fmt.bytes;
        }
    }
    return 4096ull;
}

// ---------------------------------------------------------------------------
// Rdna2AsyncTextureUploader
// ---------------------------------------------------------------------------

std::shared_ptr<Rdna2AsyncTextureUploader> Rdna2AsyncTextureUploader::Create(
    ID3D12Device* device,
    const Options& options) noexcept
{
    if (!device) {
        return nullptr;
    }
    try {
        auto inst = std::make_shared<Rdna2AsyncTextureUploader>();
        if (FAILED(inst->Initialize(device, options))) {
            return nullptr;
        }
        return inst;
    } catch (...) {
        return nullptr;
    }
}

Rdna2AsyncTextureUploader::~Rdna2AsyncTextureUploader() noexcept
{
    Shutdown();
}

HRESULT Rdna2AsyncTextureUploader::Initialize(ID3D12Device* device, const Options& options) noexcept
{
    if (!device) {
        return E_INVALIDARG;
    }
    if (ready_.load(std::memory_order_acquire)) {
        return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (ready_.load(std::memory_order_relaxed)) {
        return (device_.Get() == device) ? S_OK : E_UNEXPECTED;
    }
    shutdownRequested_.store(false, std::memory_order_release);

    D3D12_COMMAND_LIST_TYPE chosenType = options.preferredQueueType;
    if (chosenType != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        chosenType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        chosenType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    }

    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = chosenType;
    qdesc.Priority = options.queuePriority;
    qdesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    qdesc.NodeMask = 0u;

    HRESULT hr = device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(queue.GetAddressOf()));
    if (FAILED(hr) && chosenType == D3D12_COMMAND_LIST_TYPE_COMPUTE && options.allowDirectFallback) {
        chosenType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qdesc.Type = chosenType;
        hr = device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(queue.GetAddressOf()));
    }
    if (FAILED(hr) || !queue) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    ComPtr<ID3D12Fence> fence;
    hr = device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    if (FAILED(hr) || !fence) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    // Dedicated Rdna2DetileCs instance owns upload/UAV staging pools strictly for this
    // async queue (zero cross-queue buffer state hazards) while automatically reusing
    // the device's warmed-up root signature and compute PSO.
    auto detiler = Rdna2DetileCs::Create(device);
    if (!detiler || !detiler->IsReady()) {
        CloseHandle(ev);
        return E_FAIL;
    }

    const size_t ringCount = (std::clamp)(options.ringSize, kMinRingSize, kMaxRingSize);
    std::vector<RingSlot> ring;
    try {
        ring.resize(ringCount);
    } catch (...) {
        CloseHandle(ev);
        return E_OUTOFMEMORY;
    }

    for (size_t i = 0u; i < ringCount; ++i) {
        auto& slot = ring[i];
        hr = device->CreateCommandAllocator(chosenType, IID_PPV_ARGS(slot.allocator.GetAddressOf()));
        if (FAILED(hr) || !slot.allocator) {
            CloseHandle(ev);
            return FAILED(hr) ? hr : E_FAIL;
        }
        hr = device->CreateCommandList(
            0u, chosenType, slot.allocator.Get(), nullptr, IID_PPV_ARGS(slot.list.GetAddressOf()));
        if (FAILED(hr) || !slot.list) {
            CloseHandle(ev);
            return FAILED(hr) ? hr : E_FAIL;
        }
        hr = slot.list->Close();
        if (FAILED(hr)) {
            CloseHandle(ev);
            return hr;
        }
    }

    HANDLE prevEv = fenceEvent_.exchange(ev, std::memory_order_acq_rel);
    if (prevEv) {
        CloseHandle(prevEv);
    }

    device_ = device;
    queue_ = std::move(queue);
    fence_ = std::move(fence);
    detiler_ = std::move(detiler);
    ring_ = std::move(ring);
    queueType_ = chosenType;
    coalesceWindowUs_ = (options.coalesceWindowUs > 0u)
        ? (std::min)(options.coalesceWindowUs, 5000u)
        : ReadAsyncCoalesceWindowEnvUs();
    maxCoalescedJobs_ = (std::max)(size_t{1u}, options.maxCoalescedJobs);
    maxCoalescedBytes_ = (std::max)(UINT64{64ull * 1024ull}, options.maxCoalescedBytes);
    nextSlotCursor_ = 0u;
    nextFenceValue_ = 1ull;
    {
        std::lock_guard<std::mutex> burstLock(burstMutex_);
        leaderActive_ = false;
        pendingSubmits_.clear();
        deferredBatches_.clear();
        deferredJobCount_ = 0u;
        deferredByteCount_ = 0ull;
    }
    lastSubmittedFence_.store(0ull, std::memory_order_release);
    lastCompletedFence_.store(0ull, std::memory_order_release);
    executeCalls_.store(0ull, std::memory_order_release);
    coalescedBatches_.store(0ull, std::memory_order_release);
    ready_.store(true, std::memory_order_release);
    return S_OK;
}

bool Rdna2AsyncTextureUploader::IsReady() const noexcept
{
    return ready_.load(std::memory_order_acquire) && !shutdownRequested_.load(std::memory_order_acquire);
}

D3D12_COMMAND_LIST_TYPE Rdna2AsyncTextureUploader::QueueType() const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return queueType_;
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
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fence = fence_;
    }
    if (!fence) {
        return lastCompletedFence_.load(std::memory_order_acquire);
    }
    const UINT64 val = fence->GetCompletedValue();
    if (val == UINT64_MAX) {
        return lastCompletedFence_.load(std::memory_order_acquire);
    }
    return val;
}

UINT64 Rdna2AsyncTextureUploader::GetLastSubmittedFenceValue() const noexcept
{
    return lastSubmittedFence_.load(std::memory_order_acquire);
}

void Rdna2AsyncTextureUploader::CollectCompletedLocked(
    UINT64 completedFence,
    bool deviceRemoved,
    std::vector<CompletedCallbackItem>& outCallbacks) noexcept
{
    std::vector<size_t> completedIndices;
    for (size_t i = 0u; i < ring_.size(); ++i) {
        const auto& slot = ring_[i];
        if (slot.inFlight && (deviceRemoved || slot.fenceValue <= completedFence)) {
            try {
                completedIndices.push_back(i);
            } catch (...) {
                break;
            }
        }
    }
    std::sort(
        completedIndices.begin(),
        completedIndices.end(),
        [this](size_t a, size_t b) noexcept {
            return ring_[a].fenceValue < ring_[b].fenceValue;
        });

    UINT64 maxCompleted = lastCompletedFence_.load(std::memory_order_relaxed);
    for (size_t idx : completedIndices) {
        auto& slot = ring_[idx];
        if (!deviceRemoved && slot.fenceValue > maxCompleted) {
            maxCompleted = slot.fenceValue;
        }
        for (auto& cbItem : slot.completedCallbacks) {
            if (deviceRemoved) {
                cbItem.completion.batchResult = DXGI_ERROR_DEVICE_REMOVED;
            }
            if (cbItem.callback) {
                try {
                    outCallbacks.push_back(std::move(cbItem));
                } catch (...) {
                }
            }
        }
        const size_t logicalCount = (slot.logicalBatchCount > 0u) ? slot.logicalBatchCount : 1u;
        slot.completedCallbacks.clear();
        slot.logicalBatchCount = 0u;
        slot.retainedResources.clear();
        slot.fenceValue = 0ull;
        slot.inFlight = false;
        batchesCompleted_.fetch_add(static_cast<UINT64>(logicalCount), std::memory_order_relaxed);
    }
    if (!deviceRemoved) {
        if (completedFence > maxCompleted) {
            maxCompleted = completedFence;
        }
        lastCompletedFence_.store(maxCompleted, std::memory_order_release);
    }
}

void Rdna2AsyncTextureUploader::DispatchCompletedCallbacks(
    std::vector<CompletedCallbackItem>& callbacks) noexcept
{
    for (auto& item : callbacks) {
        if (item.callback) {
            try {
                item.callback(item.completion);
            } catch (...) {
            }
        }
    }
    callbacks.clear();
}

size_t Rdna2AsyncTextureUploader::PollCompleted() noexcept
{
    std::vector<CompletedCallbackItem> callbacks;
    size_t completedCount = 0u;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!fence_ || ring_.empty()) {
            return 0u;
        }
        const UINT64 rawCompleted = fence_->GetCompletedValue();
        const bool deviceRemoved = (rawCompleted == UINT64_MAX);
        const UINT64 beforeBatches = batchesCompleted_.load(std::memory_order_relaxed);
        CollectCompletedLocked(deviceRemoved ? 0ull : rawCompleted, deviceRemoved, callbacks);
        const UINT64 afterBatches = batchesCompleted_.load(std::memory_order_relaxed);
        completedCount = static_cast<size_t>(afterBatches - beforeBatches);
    }
    DispatchCompletedCallbacks(callbacks);
    return completedCount;
}

HRESULT Rdna2AsyncTextureUploader::WaitForFence(UINT64 fenceValue, DWORD timeoutMs) noexcept
{
    if (fenceValue == 0ull) {
        PollCompleted();
        return S_OK;
    }

    ComPtr<ID3D12Fence> fence;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fence = fence_;
    }
    if (!fence) {
        return E_UNEXPECTED;
    }

    const UINT64 current = fence->GetCompletedValue();
    if (current == UINT64_MAX) {
        PollCompleted();
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (current < fenceValue) {
        HANDLE ev = fenceEvent_.exchange(nullptr, std::memory_order_acq_rel);
        bool tempEvent = false;
        if (!ev) {
            ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!ev) {
                return HRESULT_FROM_WIN32(GetLastError());
            }
            tempEvent = true;
        } else {
            ResetEvent(ev);
        }

        const HRESULT setHr = fence->SetEventOnCompletion(fenceValue, ev);
        DWORD waitRes = WAIT_FAILED;
        if (SUCCEEDED(setHr)) {
            waitRes = WaitForSingleObject(ev, timeoutMs);
        }

        if (!tempEvent && !shutdownRequested_.load(std::memory_order_acquire)) {
            HANDLE prev = fenceEvent_.exchange(ev, std::memory_order_acq_rel);
            if (prev) {
                CloseHandle(prev);
            }
        } else {
            CloseHandle(ev);
        }

        if (FAILED(setHr)) {
            PollCompleted();
            return setHr;
        }
        if (waitRes == WAIT_TIMEOUT) {
            PollCompleted();
            return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        }
        if (waitRes != WAIT_OBJECT_0) {
            PollCompleted();
            return HRESULT_FROM_WIN32(GetLastError());
        }
    }

    const UINT64 after = fence->GetCompletedValue();
    PollCompleted();
    if (after == UINT64_MAX) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    return (after >= fenceValue) ? S_OK : E_FAIL;
}

HRESULT Rdna2AsyncTextureUploader::QueueGpuWait(
    ID3D12CommandQueue* consumerQueue,
    UINT64 targetFenceValue) noexcept
{
    if (!consumerQueue) {
        return E_POINTER;
    }
    if (!IsReady()) {
        return S_FALSE;
    }
    const UINT64 waitVal = (targetFenceValue != 0ull)
        ? targetFenceValue
        : lastSubmittedFence_.load(std::memory_order_acquire);
    if (waitVal == 0ull) {
        return S_OK;
    }
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> ownQueue;
    ComPtr<ID3D12Fence> fence;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ready_.load(std::memory_order_relaxed) || !fence_ || !queue_) {
            return S_FALSE;
        }
        dev = device_;
        ownQueue = queue_;
        fence = fence_;
    }
    if (consumerQueue == ownQueue.Get()) {
        return S_OK;
    }
    const UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (completed >= waitVal) {
        return S_OK;
    }
    if (dev) {
        ComPtr<ID3D12Device> consumerDev;
        if (FAILED(consumerQueue->GetDevice(IID_PPV_ARGS(consumerDev.GetAddressOf()))) ||
            !consumerDev) {
            return E_INVALIDARG;
        }
        if (consumerDev.Get() != dev.Get()) {
            ComPtr<IUnknown> consumerUnk;
            ComPtr<IUnknown> ownUnk;
            if (FAILED(consumerDev.As(&consumerUnk)) ||
                FAILED(dev.As(&ownUnk)) ||
                consumerUnk.Get() != ownUnk.Get()) {
                return E_INVALIDARG;
            }
        }
    }
    return consumerQueue->Wait(fence.Get(), waitVal);
}

void Rdna2AsyncTextureUploader::SetUnpacedLoadingMode(bool unpaced) noexcept
{
    unpacedLoadingMode_.store(unpaced, std::memory_order_release);
}

bool Rdna2AsyncTextureUploader::IsUnpacedLoadingMode() const noexcept
{
    return unpacedLoadingMode_.load(std::memory_order_acquire);
}

void Rdna2AsyncTextureUploader::ExecuteCoalescedWave(
    std::vector<PendingSubmit*>& waveSubmits,
    std::vector<DeferredBatch>& waveDeferred,
    UINT64* outWaveFence,
    std::vector<CompletedCallbackItem>& outCompletedCallbacks) noexcept
{
    if (outWaveFence) {
        *outWaveFence = 0ull;
    }
    const auto failAllSubmits = [&](HRESULT hr) noexcept {
        for (auto* ps : waveSubmits) {
            if (!ps) {
                continue;
            }
            ps->result = hr;
            ps->fenceValue = 0ull;
            try {
                ps->jobResults.assign(ps->jobs.size(), hr);
            } catch (...) {
            }
        }
    };

    struct WaveSlice {
        size_t offset = 0u;
        size_t count = 0u;
        PendingSubmit* submit = nullptr;
        size_t deferredIndex = SIZE_MAX;
    };

    size_t totalJobs = 0u;
    std::vector<WaveSlice> slices;
    try {
        slices.reserve(waveSubmits.size() + waveDeferred.size());
        for (size_t di = 0u; di < waveDeferred.size(); ++di) {
            const size_t n = waveDeferred[di].jobs.size();
            if (n == 0u) {
                continue;
            }
            slices.push_back(WaveSlice{totalJobs, n, nullptr, di});
            totalJobs += n;
        }
        for (auto* ps : waveSubmits) {
            if (!ps || ps->jobs.empty()) {
                continue;
            }
            slices.push_back(WaveSlice{totalJobs, ps->jobs.size(), ps, SIZE_MAX});
            totalJobs += ps->jobs.size();
        }
    } catch (...) {
        failAllSubmits(E_OUTOFMEMORY);
        return;
    }
    if (totalJobs == 0u) {
        return;
    }

    std::vector<Rdna2DetileCs::DetileUploadRequest> reqs;
    std::vector<size_t> activeToGlobalIdx;
    std::vector<HRESULT> activeResults;
    std::vector<HRESULT> jobResults;
    std::vector<Rdna2DetileCs::DetileRejectReason> rejectReasons;
    std::vector<uint64_t> userTags;
    try {
        reqs.reserve(totalJobs);
        activeToGlobalIdx.reserve(totalJobs);
        jobResults.assign(totalJobs, E_FAIL);
        rejectReasons.assign(totalJobs, Rdna2DetileCs::DetileRejectReason::NotReady);
        userTags.resize(totalJobs);
    } catch (...) {
        failAllSubmits(E_OUTOFMEMORY);
        return;
    }

    for (const auto& sl : slices) {
        if (sl.submit) {
            for (size_t i = 0u; i < sl.count; ++i) {
                const size_t dstIdx = sl.offset + i;
                const auto& j = sl.submit->jobs[i];
                userTags[dstIdx] = j.userTag;
                const bool hasPreBaked =
                    sl.submit->hasBakedInputs &&
                    i < sl.submit->bakedInputs.size() &&
                    i < sl.submit->bakeResults.size() &&
                    i < sl.submit->bakeRejectReasons.size();
                if (hasPreBaked && FAILED(sl.submit->bakeResults[i])) {
                    jobResults[dstIdx] = sl.submit->bakeResults[i];
                    rejectReasons[dstIdx] = sl.submit->bakeRejectReasons[i];
                    continue;
                }
                Rdna2DetileCs::DetileUploadRequest r{};
                r.destTexture = j.destTexture;
                r.scarlettDesc = j.scarlettDesc;
                if (hasPreBaked && sl.submit->bakedInputs[i].IsValid()) {
                    r.cpuSrc = nullptr;
                    r.bakedInput = &sl.submit->bakedInputs[i];
                } else if (j.bakedInput && j.bakedInput->IsValid()) {
                    r.cpuSrc = nullptr;
                    r.bakedInput = j.bakedInput;
                } else {
                    r.cpuSrc = j.cpuSrc;
                    r.bakedInput = nullptr;
                }
                r.currentState = j.currentState;
                r.firstSubresource = j.firstSubresource;
                r.subresourceCount = j.subresourceCount;
                r.skipRangeValidation = j.skipRangeValidation;
                r.precomputedLayout = j.precomputedLayout;
                r.minBytesThreshold = j.minBytesThreshold;
                r.precomputedNativeDesc = j.precomputedNativeDesc;
                r.outRejectReason = &rejectReasons[dstIdx];
                reqs.push_back(r);
                activeToGlobalIdx.push_back(dstIdx);
            }
        } else {
            const auto& db = waveDeferred[sl.deferredIndex];
            for (size_t i = 0u; i < sl.count; ++i) {
                const size_t dstIdx = sl.offset + i;
                const auto& j = db.jobs[i];
                userTags[dstIdx] = j.userTag;
                if (j.bakeFailed) {
                    jobResults[dstIdx] = j.bakeFailureHr;
                    rejectReasons[dstIdx] = j.bakeRejectReason;
                    continue;
                }
                Rdna2DetileCs::DetileUploadRequest r{};
                r.destTexture = j.destTexture.Get();
                r.scarlettDesc = &j.scarlettDesc;
                if (j.hasBakedInput && j.bakedInput.IsValid()) {
                    r.cpuSrc = nullptr;
                    r.bakedInput = &j.bakedInput;
                } else {
                    r.cpuSrc = j.cpuSrc;
                    r.bakedInput = nullptr;
                }
                r.currentState = j.currentState;
                r.firstSubresource = j.firstSubresource;
                r.subresourceCount = j.subresourceCount;
                r.skipRangeValidation = j.skipRangeValidation;
                r.precomputedLayout = j.hasLayout ? &j.layout : nullptr;
                r.minBytesThreshold = j.minBytesThreshold;
                r.precomputedNativeDesc = j.hasNativeDesc ? &j.nativeDesc : nullptr;
                r.outRejectReason = &rejectReasons[dstIdx];
                reqs.push_back(r);
                activeToGlobalIdx.push_back(dstIdx);
            }
        }
    }

    if (reqs.empty()) {
        jobsSubmitted_.fetch_add(static_cast<UINT64>(totalJobs), std::memory_order_relaxed);
        jobsRejected_.fetch_add(static_cast<UINT64>(totalJobs), std::memory_order_relaxed);
        for (const auto& sl : slices) {
            if (!sl.submit) {
                continue;
            }
            HRESULT firstSliceErr = DXGI_ERROR_UNSUPPORTED;
            for (size_t i = 0u; i < sl.count; ++i) {
                if (FAILED(jobResults[sl.offset + i])) {
                    firstSliceErr = jobResults[sl.offset + i];
                    break;
                }
            }
            sl.submit->result = firstSliceErr;
            sl.submit->fenceValue = 0ull;
            try {
                sl.submit->jobResults.assign(
                    jobResults.begin() + static_cast<std::ptrdiff_t>(sl.offset),
                    jobResults.begin() + static_cast<std::ptrdiff_t>(sl.offset + sl.count));
            } catch (...) {
            }
        }
        return;
    }

    try {
        activeResults.assign(reqs.size(), E_FAIL);
    } catch (...) {
        failAllSubmits(E_OUTOFMEMORY);
        return;
    }

    HRESULT waveHr = E_FAIL;
    UINT64 waveFence = 0ull;

    for (;;) {
        UINT64 waitTargetFence = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!ready_.load(std::memory_order_acquire) ||
                !queue_ || !fence_ || !detiler_ || ring_.empty()) {
                waveHr = E_UNEXPECTED;
                break;
            }

            const UINT64 rawCompleted = fence_->GetCompletedValue();
            const bool deviceRemoved = (rawCompleted == UINT64_MAX);
            CollectCompletedLocked(deviceRemoved ? 0ull : rawCompleted, deviceRemoved, outCompletedCallbacks);
            if (deviceRemoved) {
                waveHr = DXGI_ERROR_DEVICE_REMOVED;
                break;
            }

            size_t slotIdx = SIZE_MAX;
            for (size_t offset = 0u; offset < ring_.size(); ++offset) {
                const size_t cand = (nextSlotCursor_ + offset) % ring_.size();
                if (!ring_[cand].inFlight) {
                    slotIdx = cand;
                    break;
                }
            }

            if (slotIdx == SIZE_MAX) {
                UINT64 oldestFence = UINT64_MAX;
                for (const auto& s : ring_) {
                    if (s.inFlight && s.fenceValue < oldestFence) {
                        oldestFence = s.fenceValue;
                    }
                }
                waitTargetFence = (oldestFence == UINT64_MAX) ? 0ull : oldestFence;
                ringStalls_.fetch_add(1u, std::memory_order_relaxed);
            } else {
                auto& slot = ring_[slotIdx];
                slot.retainedResources.clear();
                slot.completedCallbacks.clear();
                slot.logicalBatchCount = 0u;
                HRESULT hr = slot.allocator->Reset();
                if (FAILED(hr)) {
                    waveHr = hr;
                    break;
                }
                hr = slot.list->Reset(slot.allocator.Get(), nullptr);
                if (FAILED(hr)) {
                    waveHr = hr;
                    break;
                }

                const HRESULT recordHr = detiler_->RecordTextureDetileUploadBatch(
                    *slot.list.Get(),
                    reqs.data(),
                    reqs.size(),
                    slot.retainedResources,
                    activeResults.data());

                for (size_t ai = 0u; ai < activeToGlobalIdx.size(); ++ai) {
                    jobResults[activeToGlobalIdx[ai]] = activeResults[ai];
                }
                size_t succeededJobs = 0u;
                for (size_t i = 0u; i < jobResults.size(); ++i) {
                    if (SUCCEEDED(jobResults[i])) {
                        ++succeededJobs;
                    }
                }
                jobsSubmitted_.fetch_add(static_cast<UINT64>(totalJobs), std::memory_order_relaxed);

                if (FAILED(recordHr) || succeededJobs == 0u) {
                    (void)slot.list->Close();
                    slot.retainedResources.clear();
                    jobsRejected_.fetch_add(static_cast<UINT64>(totalJobs), std::memory_order_relaxed);
                    waveHr = FAILED(recordHr) ? recordHr : DXGI_ERROR_UNSUPPORTED;
                    break;
                }

                // Keep every succeeded destination texture alive until this batch's fence completes.
                try {
                    slot.retainedResources.reserve(slot.retainedResources.size() + succeededJobs);
                    for (size_t i = 0u; i < reqs.size(); ++i) {
                        if (!SUCCEEDED(activeResults[i]) || !reqs[i].destTexture) {
                            continue;
                        }
                        ID3D12Resource* texPtr = reqs[i].destTexture;
                        bool alreadyRetained = false;
                        for (const auto& existing : slot.retainedResources) {
                            if (existing.Get() == texPtr) {
                                alreadyRetained = true;
                                break;
                            }
                        }
                        if (!alreadyRetained) {
                            ComPtr<ID3D12Resource> keepAlive = texPtr;
                            slot.retainedResources.push_back(std::move(keepAlive));
                        }
                    }
                } catch (...) {
                    (void)slot.list->Close();
                    slot.retainedResources.clear();
                    waveHr = E_OUTOFMEMORY;
                    break;
                }

                hr = slot.list->Close();
                if (FAILED(hr)) {
                    slot.retainedResources.clear();
                    waveHr = hr;
                    break;
                }

                ID3D12CommandList* execLists[] = {slot.list.Get()};
                queue_->ExecuteCommandLists(1u, execLists);

                const UINT64 fenceVal = nextFenceValue_++;
                hr = queue_->Signal(fence_.Get(), fenceVal);
                if (FAILED(hr)) {
                    slot.retainedResources.clear();
                    waveHr = hr;
                    break;
                }

                size_t logicalSucceededBatches = 0u;
                for (const auto& sl : slices) {
                    size_t sliceSucceeded = 0u;
                    HRESULT firstSliceErr = DXGI_ERROR_UNSUPPORTED;
                    for (size_t i = 0u; i < sl.count; ++i) {
                        const HRESULT jhr = jobResults[sl.offset + i];
                        if (SUCCEEDED(jhr)) {
                            ++sliceSucceeded;
                        } else if (firstSliceErr == DXGI_ERROR_UNSUPPORTED) {
                            firstSliceErr = jhr;
                        }
                    }

                    if (sl.submit) {
                        try {
                            sl.submit->jobResults.assign(
                                jobResults.begin() + static_cast<std::ptrdiff_t>(sl.offset),
                                jobResults.begin() + static_cast<std::ptrdiff_t>(sl.offset + sl.count));
                        } catch (...) {
                        }
                        if (sliceSucceeded > 0u) {
                            sl.submit->result = S_OK;
                            sl.submit->fenceValue = fenceVal;
                        } else {
                            sl.submit->result = firstSliceErr;
                            sl.submit->fenceValue = 0ull;
                        }
                    }

                    if (sliceSucceeded > 0u) {
                        ++logicalSucceededBatches;
                        CompletionCallback cb = sl.submit
                            ? std::move(sl.submit->completionCallback)
                            : std::move(waveDeferred[sl.deferredIndex].completionCallback);
                        if (cb) {
                            try {
                                BatchCompletion comp{};
                                comp.fenceValue = fenceVal;
                                comp.batchResult = S_OK;
                                comp.jobResults.assign(
                                    jobResults.begin() + static_cast<std::ptrdiff_t>(sl.offset),
                                    jobResults.begin() + static_cast<std::ptrdiff_t>(sl.offset + sl.count));
                                comp.rejectReasons.assign(
                                    rejectReasons.begin() + static_cast<std::ptrdiff_t>(sl.offset),
                                    rejectReasons.begin() + static_cast<std::ptrdiff_t>(sl.offset + sl.count));
                                comp.userTags.assign(
                                    userTags.begin() + static_cast<std::ptrdiff_t>(sl.offset),
                                    userTags.begin() + static_cast<std::ptrdiff_t>(sl.offset + sl.count));
                                comp.succeededJobs = sliceSucceeded;
                                slot.completedCallbacks.push_back(
                                    CompletedCallbackItem{std::move(cb), std::move(comp)});
                            } catch (...) {
                            }
                        }
                    }
                }

                slot.logicalBatchCount = (logicalSucceededBatches > 0u) ? logicalSucceededBatches : 1u;
                slot.fenceValue = fenceVal;
                slot.inFlight = true;

                nextSlotCursor_ = (slotIdx + 1u) % ring_.size();
                waveFence = fenceVal;
                executeCalls_.fetch_add(1u, std::memory_order_relaxed);
                batchesSubmitted_.fetch_add(
                    static_cast<UINT64>(slot.logicalBatchCount), std::memory_order_relaxed);
                if (slot.logicalBatchCount > 1u) {
                    coalescedBatches_.fetch_add(
                        static_cast<UINT64>(slot.logicalBatchCount - 1u), std::memory_order_relaxed);
                }
                jobsSucceeded_.fetch_add(static_cast<UINT64>(succeededJobs), std::memory_order_relaxed);
                jobsRejected_.fetch_add(
                    static_cast<UINT64>(totalJobs - succeededJobs), std::memory_order_relaxed);
                lastSubmittedFence_.store(fenceVal, std::memory_order_release);
                waveHr = S_OK;
                break;
            }
        }

        DispatchCompletedCallbacks(outCompletedCallbacks);
        if (waitTargetFence == 0ull) {
            waveHr = E_UNEXPECTED;
            break;
        }
        const HRESULT waitHr = WaitForFence(waitTargetFence, INFINITE);
        if (FAILED(waitHr)) {
            waveHr = waitHr;
            break;
        }
    }

    if (FAILED(waveHr)) {
        for (const auto& sl : slices) {
            if (!sl.submit) {
                continue;
            }
            HRESULT firstSliceErr = waveHr;
            for (size_t i = 0u; i < sl.count; ++i) {
                if (FAILED(jobResults[sl.offset + i])) {
                    firstSliceErr = jobResults[sl.offset + i];
                    break;
                }
            }
            sl.submit->result = firstSliceErr;
            sl.submit->fenceValue = 0ull;
            try {
                sl.submit->jobResults.assign(
                    jobResults.begin() + static_cast<std::ptrdiff_t>(sl.offset),
                    jobResults.begin() + static_cast<std::ptrdiff_t>(sl.offset + sl.count));
            } catch (...) {
            }
        }
    }
    if (SUCCEEDED(waveHr) && outWaveFence) {
        *outWaveFence = waveFence;
    }
}

HRESULT Rdna2AsyncTextureUploader::SubmitBatch(
    std::span<const TextureUploadJob> jobs,
    CompletionCallback completionCallback,
    UINT64* outFenceValue,
    std::vector<HRESULT>* outJobResults) noexcept
{
    if (outFenceValue) {
        *outFenceValue = 0ull;
    }
    if (outJobResults) {
        outJobResults->clear();
    }
    if (!IsReady()) {
        return E_UNEXPECTED;
    }
    if (jobs.empty()) {
        const UINT64 latest = lastSubmittedFence_.load(std::memory_order_acquire);
        if (outFenceValue) {
            *outFenceValue = latest;
        }
        if (completionCallback) {
            BatchCompletion empty{};
            empty.fenceValue = latest;
            empty.batchResult = S_OK;
            try {
                completionCallback(empty);
            } catch (...) {
            }
        }
        return S_OK;
    }

    PendingSubmit node{};
    node.jobs = jobs;
    node.completionCallback = std::move(completionCallback);
    UINT64 estBytes = 0ull;
    for (const auto& j : jobs) {
        const UINT64 jb = EstimateTextureJobBytes(j);
        estBytes = (jb <= UINT64_MAX - estBytes) ? (estBytes + jb) : UINT64_MAX;
    }
    node.estimatedBytes = estBytes;

    // BAKE_INPUTS snapshot guard: snapshot volatile title CPU bytes into compact immutable
    // UPLOAD staging memory immediately at enqueue time (outside burstMutex_ / mutex_) so
    // concurrent streaming writes can never corrupt queued GPU detile inputs.
    if (Rdna2DetileCs::IsBakeInputsEnvEnabled()) {
        std::shared_ptr<Rdna2DetileCs> localDetiler;
        D3D12_COMMAND_LIST_TYPE localQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ready_.load(std::memory_order_relaxed)) {
                localDetiler = detiler_;
                localQueueType = queueType_;
            }
        }
        if (localDetiler && localDetiler->IsReady()) {
            try {
                std::vector<Rdna2DetileCs::DetileUploadRequest> bakeReqs(jobs.size());
                node.bakeResults.assign(jobs.size(), E_FAIL);
                node.bakeRejectReasons.assign(jobs.size(), Rdna2DetileCs::DetileRejectReason::NotReady);
                for (size_t i = 0u; i < jobs.size(); ++i) {
                    const auto& j = jobs[i];
                    auto& r = bakeReqs[i];
                    r.destTexture = j.destTexture;
                    r.scarlettDesc = j.scarlettDesc;
                    r.cpuSrc = j.cpuSrc;
                    r.currentState = j.currentState;
                    r.firstSubresource = j.firstSubresource;
                    r.subresourceCount = j.subresourceCount;
                    r.skipRangeValidation = j.skipRangeValidation;
                    r.precomputedLayout = j.precomputedLayout;
                    r.minBytesThreshold = j.minBytesThreshold;
                    r.precomputedNativeDesc = j.precomputedNativeDesc;
                    r.outRejectReason = &node.bakeRejectReasons[i];
                    r.bakedInput = j.bakedInput;
                }
                (void)localDetiler->BakeUploadInputBatch(
                    localQueueType,
                    bakeReqs.data(),
                    bakeReqs.size(),
                    node.bakedInputs,
                    node.bakeResults.data());
                node.hasBakedInputs = (node.bakedInputs.size() == jobs.size());
                UINT64 bakedCount = 0ull;
                UINT64 bakedByteSum = 0ull;
                for (size_t i = 0u; i < node.bakedInputs.size(); ++i) {
                    if (SUCCEEDED(node.bakeResults[i]) && node.bakedInputs[i].IsValid()) {
                        ++bakedCount;
                        bakedByteSum += node.bakedInputs[i].totalRawSrcBytes;
                    }
                }
                if (bakedCount > 0ull) {
                    bakedJobs_.fetch_add(bakedCount, std::memory_order_relaxed);
                    bakedBytes_.fetch_add(bakedByteSum, std::memory_order_relaxed);
                }
            } catch (...) {
                node.hasBakedInputs = false;
                node.bakedInputs.clear();
                node.bakeResults.clear();
                node.bakeRejectReasons.clear();
            }
        }
    }

    std::vector<CompletedCallbackItem> completedToDispatch;
    {
        std::unique_lock<std::mutex> burstLock(burstMutex_);
        if (!IsReady()) {
            return E_UNEXPECTED;
        }
        try {
            pendingSubmits_.push_back(&node);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        if (leaderActive_) {
            burstCv_.notify_all();
        }

        while (!node.done) {
            if (!leaderActive_) {
                leaderActive_ = true;

                const bool unpaced = unpacedLoadingMode_.load(std::memory_order_acquire);
                const size_t effMaxJobs = unpaced
                    ? (std::min)(maxCoalescedJobs_ * 4u, size_t{256u})
                    : maxCoalescedJobs_;
                const UINT64 effMaxBytes = unpaced
                    ? (std::min)(maxCoalescedBytes_ * 4ull, 64ull * 1024ull * 1024ull)
                    : maxCoalescedBytes_;

                if (!unpaced && coalesceWindowUs_ > 0u && !shutdownRequested_.load(std::memory_order_acquire)) {
                    const auto currentQueuedStats = [&]() noexcept -> std::pair<size_t, UINT64> {
                        size_t jCount = deferredJobCount_;
                        UINT64 bCount = deferredByteCount_;
                        for (const auto* ps : pendingSubmits_) {
                            jCount += ps->jobs.size();
                            bCount = (ps->estimatedBytes <= UINT64_MAX - bCount)
                                ? (bCount + ps->estimatedBytes)
                                : UINT64_MAX;
                        }
                        return {jCount, bCount};
                    };
                    const auto [qJobs, qBytes] = currentQueuedStats();
                    if (qJobs < effMaxJobs && qBytes < effMaxBytes) {
                        const auto deadline =
                            std::chrono::steady_clock::now() + std::chrono::microseconds(coalesceWindowUs_);
                        burstCv_.wait_until(burstLock, deadline, [&]() noexcept {
                            if (shutdownRequested_.load(std::memory_order_acquire)) {
                                return true;
                            }
                            const auto [curJobs, curBytes] = currentQueuedStats();
                            return curJobs >= effMaxJobs || curBytes >= effMaxBytes;
                        });
                    }
                }

                std::vector<PendingSubmit*> waveSubmits;
                std::vector<DeferredBatch> waveDeferred;
                size_t waveJobs = 0u;
                UINT64 waveBytes = 0ull;

                // Piggyback any pending deferred batches first (preserving FIFO order).
                while (!deferredBatches_.empty()) {
                    const auto& front = deferredBatches_.front();
                    if (waveJobs > 0u &&
                        (waveJobs + front.jobs.size() > effMaxJobs ||
                         (front.estimatedBytes > 0ull &&
                          waveBytes + front.estimatedBytes > effMaxBytes))) {
                        break;
                    }
                    try {
                        waveDeferred.push_back(std::move(deferredBatches_.front()));
                        deferredBatches_.pop_front();
                        waveJobs += waveDeferred.back().jobs.size();
                        waveBytes += waveDeferred.back().estimatedBytes;
                        deferredJobCount_ = (deferredJobCount_ >= waveDeferred.back().jobs.size())
                            ? (deferredJobCount_ - waveDeferred.back().jobs.size())
                            : 0u;
                        deferredByteCount_ = (deferredByteCount_ >= waveDeferred.back().estimatedBytes)
                            ? (deferredByteCount_ - waveDeferred.back().estimatedBytes)
                            : 0ull;
                    } catch (...) {
                        break;
                    }
                }

                while (!pendingSubmits_.empty()) {
                    PendingSubmit* cand = pendingSubmits_.front();
                    if (waveJobs > 0u &&
                        (waveJobs + cand->jobs.size() > effMaxJobs ||
                         (cand->estimatedBytes > 0ull &&
                          waveBytes + cand->estimatedBytes > effMaxBytes))) {
                        break;
                    }
                    try {
                        waveSubmits.push_back(cand);
                    } catch (...) {
                        if (waveSubmits.empty() && waveDeferred.empty()) {
                            cand->result = E_OUTOFMEMORY;
                            cand->done = true;
                            pendingSubmits_.pop_front();
                        }
                        break;
                    }
                    cand->claimed = true;
                    pendingSubmits_.pop_front();
                    waveJobs += cand->jobs.size();
                    waveBytes = (cand->estimatedBytes <= UINT64_MAX - waveBytes)
                        ? (waveBytes + cand->estimatedBytes)
                        : UINT64_MAX;
                }

                burstLock.unlock();

                UINT64 waveFence = 0ull;
                if (!waveSubmits.empty() || !waveDeferred.empty()) {
                    ExecuteCoalescedWave(waveSubmits, waveDeferred, &waveFence, completedToDispatch);
                }
                waveDeferred.clear();

                burstLock.lock();
                for (auto* ps : waveSubmits) {
                    ps->done = true;
                }
                leaderActive_ = false;
                burstCv_.notify_all();
            } else {
                burstCv_.wait(burstLock, [&]() noexcept {
                    return node.done || (!leaderActive_ && !node.claimed);
                });
            }
        }
    }

    DispatchCompletedCallbacks(completedToDispatch);
    if (outJobResults && !node.jobResults.empty()) {
        try {
            *outJobResults = std::move(node.jobResults);
        } catch (...) {
        }
    }
    if (SUCCEEDED(node.result) && outFenceValue) {
        *outFenceValue = node.fenceValue;
    }
    return node.result;
}

HRESULT Rdna2AsyncTextureUploader::EnqueueBatch(
    std::span<const TextureUploadJob> jobs,
    CompletionCallback completionCallback,
    size_t* outEnqueuedJobs) noexcept
{
    if (outEnqueuedJobs) {
        *outEnqueuedJobs = 0u;
    }
    if (!IsReady()) {
        return E_UNEXPECTED;
    }
    if (jobs.empty()) {
        return S_OK;
    }

    DeferredBatch batch{};
    batch.completionCallback = std::move(completionCallback);
    UINT64 estBytes = 0ull;
    try {
        batch.jobs.reserve(jobs.size());
        for (const auto& j : jobs) {
            const bool hasCallerBaked = (j.bakedInput != nullptr && j.bakedInput->IsValid());
            if (!j.destTexture || !j.scarlettDesc || (!hasCallerBaked && !j.cpuSrc)) {
                continue;
            }
            DeferredOwnedJob owned{};
            owned.destTexture = j.destTexture;
            owned.scarlettDesc = *j.scarlettDesc;
            if (j.precomputedLayout) {
                owned.hasLayout = true;
                owned.layout = *j.precomputedLayout;
            }
            if (j.precomputedNativeDesc) {
                owned.hasNativeDesc = true;
                owned.nativeDesc = *j.precomputedNativeDesc;
            }
            if (hasCallerBaked) {
                owned.bakedInput = *j.bakedInput;
                owned.hasBakedInput = true;
                owned.cpuSrc = nullptr;
            } else {
                owned.cpuSrc = j.cpuSrc;
            }
            owned.currentState = j.currentState;
            owned.firstSubresource = j.firstSubresource;
            owned.subresourceCount = j.subresourceCount;
            owned.skipRangeValidation = j.skipRangeValidation;
            owned.minBytesThreshold = j.minBytesThreshold;
            owned.userTag = j.userTag;
            const UINT64 jb = EstimateTextureJobBytes(j);
            estBytes = (jb <= UINT64_MAX - estBytes) ? (estBytes + jb) : UINT64_MAX;
            batch.jobs.push_back(std::move(owned));
        }
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    if (batch.jobs.empty()) {
        return E_INVALIDARG;
    }

    // BAKE_INPUTS snapshot guard: immediately snapshot volatile title CPU bytes into compact
    // immutable UPLOAD staging memory at EnqueueBatch time so live title streaming writes
    // after EnqueueBatch returns can never corrupt queued async GPU detile uploads.
    if (Rdna2DetileCs::IsBakeInputsEnvEnabled()) {
        std::shared_ptr<Rdna2DetileCs> localDetiler;
        D3D12_COMMAND_LIST_TYPE localQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ready_.load(std::memory_order_relaxed)) {
                localDetiler = detiler_;
                localQueueType = queueType_;
            }
        }
        if (localDetiler && localDetiler->IsReady()) {
            try {
                const size_t n = batch.jobs.size();
                std::vector<Rdna2DetileCs::DetileUploadRequest> bakeReqs(n);
                std::vector<Rdna2DetileCs::BakedUploadInput> bakedVec;
                std::vector<HRESULT> bakeHrs(n, E_FAIL);
                std::vector<Rdna2DetileCs::DetileRejectReason> bakeReasons(
                    n, Rdna2DetileCs::DetileRejectReason::NotReady);
                for (size_t i = 0u; i < n; ++i) {
                    const auto& o = batch.jobs[i];
                    auto& r = bakeReqs[i];
                    r.destTexture = o.destTexture.Get();
                    r.scarlettDesc = &o.scarlettDesc;
                    r.cpuSrc = o.cpuSrc;
                    r.currentState = o.currentState;
                    r.firstSubresource = o.firstSubresource;
                    r.subresourceCount = o.subresourceCount;
                    r.skipRangeValidation = o.skipRangeValidation;
                    r.precomputedLayout = o.hasLayout ? &o.layout : nullptr;
                    r.minBytesThreshold = o.minBytesThreshold;
                    r.precomputedNativeDesc = o.hasNativeDesc ? &o.nativeDesc : nullptr;
                    r.outRejectReason = &bakeReasons[i];
                    r.bakedInput = o.hasBakedInput ? &o.bakedInput : nullptr;
                }
                (void)localDetiler->BakeUploadInputBatch(
                    localQueueType, bakeReqs.data(), n, bakedVec, bakeHrs.data());
                UINT64 bakedCount = 0ull;
                UINT64 bakedByteSum = 0ull;
                for (size_t i = 0u; i < n; ++i) {
                    auto& o = batch.jobs[i];
                    if (i < bakedVec.size() && SUCCEEDED(bakeHrs[i]) && bakedVec[i].IsValid()) {
                        o.bakedInput = std::move(bakedVec[i]);
                        o.hasBakedInput = true;
                        o.bakeFailed = false;
                        o.cpuSrc = nullptr;
                        ++bakedCount;
                        bakedByteSum += o.bakedInput.totalRawSrcBytes;
                    } else {
                        o.hasBakedInput = false;
                        o.bakeFailed = true;
                        o.bakeFailureHr = FAILED(bakeHrs[i]) ? bakeHrs[i] : DXGI_ERROR_UNSUPPORTED;
                        o.bakeRejectReason = bakeReasons[i];
                        o.cpuSrc = nullptr;
                    }
                }
                if (bakedCount > 0ull) {
                    bakedJobs_.fetch_add(bakedCount, std::memory_order_relaxed);
                    bakedBytes_.fetch_add(bakedByteSum, std::memory_order_relaxed);
                }
            } catch (...) {
                return E_OUTOFMEMORY;
            }
        }
    }

    batch.estimatedBytes = estBytes;
    const size_t acceptedCount = batch.jobs.size();

    bool shouldAutoFlush = false;
    {
        std::lock_guard<std::mutex> burstLock(burstMutex_);
        if (!IsReady()) {
            return E_UNEXPECTED;
        }
        try {
            deferredBatches_.push_back(std::move(batch));
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        deferredJobCount_ += acceptedCount;
        deferredByteCount_ = (estBytes <= UINT64_MAX - deferredByteCount_)
            ? (deferredByteCount_ + estBytes)
            : UINT64_MAX;
        const bool unpaced = unpacedLoadingMode_.load(std::memory_order_acquire);
        const size_t effMaxJobs = unpaced
            ? (std::min)(maxCoalescedJobs_ * 4u, size_t{256u})
            : maxCoalescedJobs_;
        const UINT64 effMaxBytes = unpaced
            ? (std::min)(maxCoalescedBytes_ * 4ull, 64ull * 1024ull * 1024ull)
            : maxCoalescedBytes_;
        shouldAutoFlush =
            (deferredJobCount_ >= effMaxJobs || deferredByteCount_ >= effMaxBytes);
        burstCv_.notify_all();
    }

    if (outEnqueuedJobs) {
        *outEnqueuedJobs = acceptedCount;
    }
    if (shouldAutoFlush) {
        (void)FlushQueued(nullptr);
    }
    return S_OK;
}

HRESULT Rdna2AsyncTextureUploader::FlushQueued(UINT64* outFenceValue) noexcept
{
    if (outFenceValue) {
        *outFenceValue = 0ull;
    }
    if (!ready_.load(std::memory_order_acquire)) {
        return E_UNEXPECTED;
    }

    UINT64 finalFence = lastSubmittedFence_.load(std::memory_order_acquire);
    HRESULT flushHr = S_OK;
    std::vector<CompletedCallbackItem> completedToDispatch;
    {
        std::unique_lock<std::mutex> burstLock(burstMutex_);
        while (!deferredBatches_.empty()) {
            if (leaderActive_) {
                burstCv_.wait(burstLock, [&]() noexcept {
                    return !leaderActive_ || deferredBatches_.empty();
                });
                continue;
            }
            leaderActive_ = true;
            const bool unpaced = unpacedLoadingMode_.load(std::memory_order_acquire);
            const size_t effMaxJobs = unpaced
                ? (std::min)(maxCoalescedJobs_ * 4u, size_t{256u})
                : maxCoalescedJobs_;
            const UINT64 effMaxBytes = unpaced
                ? (std::min)(maxCoalescedBytes_ * 4ull, 64ull * 1024ull * 1024ull)
                : maxCoalescedBytes_;
            std::vector<PendingSubmit*> waveSubmits;
            std::vector<DeferredBatch> waveDeferred;
            size_t waveJobs = 0u;
            UINT64 waveBytes = 0ull;

            while (!deferredBatches_.empty()) {
                const auto& front = deferredBatches_.front();
                if (waveJobs > 0u &&
                    (waveJobs + front.jobs.size() > effMaxJobs ||
                     (front.estimatedBytes > 0ull &&
                      waveBytes + front.estimatedBytes > effMaxBytes))) {
                    break;
                }
                try {
                    waveDeferred.push_back(std::move(deferredBatches_.front()));
                    deferredBatches_.pop_front();
                    waveJobs += waveDeferred.back().jobs.size();
                    waveBytes += waveDeferred.back().estimatedBytes;
                    deferredJobCount_ = (deferredJobCount_ >= waveDeferred.back().jobs.size())
                        ? (deferredJobCount_ - waveDeferred.back().jobs.size())
                        : 0u;
                    deferredByteCount_ = (deferredByteCount_ >= waveDeferred.back().estimatedBytes)
                        ? (deferredByteCount_ - waveDeferred.back().estimatedBytes)
                        : 0ull;
                } catch (...) {
                    break;
                }
            }

            while (!pendingSubmits_.empty()) {
                PendingSubmit* cand = pendingSubmits_.front();
                if (waveJobs > 0u &&
                    (waveJobs + cand->jobs.size() > effMaxJobs ||
                     (cand->estimatedBytes > 0ull &&
                      waveBytes + cand->estimatedBytes > effMaxBytes))) {
                    break;
                }
                try {
                    waveSubmits.push_back(cand);
                } catch (...) {
                    break;
                }
                cand->claimed = true;
                pendingSubmits_.pop_front();
                waveJobs += cand->jobs.size();
                waveBytes = (cand->estimatedBytes <= UINT64_MAX - waveBytes)
                    ? (waveBytes + cand->estimatedBytes)
                    : UINT64_MAX;
            }

            burstLock.unlock();

            const bool waveEmpty = waveSubmits.empty() && waveDeferred.empty();
            UINT64 waveFence = 0ull;
            if (!waveEmpty) {
                ExecuteCoalescedWave(waveSubmits, waveDeferred, &waveFence, completedToDispatch);
                if (waveFence > finalFence) {
                    finalFence = waveFence;
                }
            }
            waveDeferred.clear();

            burstLock.lock();
            for (auto* ps : waveSubmits) {
                ps->done = true;
            }
            leaderActive_ = false;
            burstCv_.notify_all();
            if (waveEmpty) {
                flushHr = E_OUTOFMEMORY;
                break;
            }
        }
    }
    DispatchCompletedCallbacks(completedToDispatch);
    if (outFenceValue) {
        *outFenceValue = finalFence;
    }
    return flushHr;
}

size_t Rdna2AsyncTextureUploader::PendingQueuedBatchCount() const noexcept
{
    std::lock_guard<std::mutex> burstLock(burstMutex_);
    return deferredBatches_.size();
}

void Rdna2AsyncTextureUploader::Shutdown() noexcept
{
    if (ready_.load(std::memory_order_acquire) && !shutdownRequested_.load(std::memory_order_acquire)) {
        (void)FlushQueued(nullptr);
    }
    shutdownRequested_.store(true, std::memory_order_release);
    {
        std::unique_lock<std::mutex> burstLock(burstMutex_);
        burstCv_.notify_all();
        burstCv_.wait(burstLock, [&]() noexcept {
            return !leaderActive_ && pendingSubmits_.empty();
        });
        deferredBatches_.clear();
        deferredJobCount_ = 0u;
        deferredByteCount_ = 0ull;
    }
    const UINT64 pendingFence = lastSubmittedFence_.load(std::memory_order_acquire);
    if (pendingFence > 0ull) {
        (void)WaitForFence(pendingFence, INFINITE);
    } else {
        (void)PollCompleted();
    }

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
        slot.logicalBatchCount = 0u;
        slot.retainedResources.clear();
        slot.list.Reset();
        slot.allocator.Reset();
    }
    droppedRing.clear();
    droppedDetiler.reset();
    droppedFence.Reset();
    droppedQueue.Reset();
    droppedDevice.Reset();

    HANDLE ev = fenceEvent_.exchange(nullptr, std::memory_order_acq_rel);
    if (ev) {
        CloseHandle(ev);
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
    s.coalescedBatches = coalescedBatches_.load(std::memory_order_relaxed);
    s.bakedJobs = bakedJobs_.load(std::memory_order_relaxed);
    s.bakedBytes = bakedBytes_.load(std::memory_order_relaxed);
    s.unpacedLoadingMode = unpacedLoadingMode_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        s.activeQueueType = queueType_;
    }
    return s;
}

Rdna2DetileCs::Stats Rdna2AsyncTextureUploader::SnapshotDetilerStats() const noexcept
{
    std::shared_ptr<Rdna2DetileCs> detiler;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        detiler = detiler_;
    }
    return detiler ? detiler->SnapshotStats() : Rdna2DetileCs::Stats{};
}

} // namespace pc_compat
