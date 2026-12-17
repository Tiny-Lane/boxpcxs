#pragma once

#include "../compute/compute_internal.h"

#include <bit>

namespace pc_compat::native_shader {

using Bytes = std::span<const uint8_t>;
using HostCode = std::shared_ptr<const std::vector<uint8_t>>;
enum class Stage : UINT { Pixel = 0, Vertex = 1, Compute = 5, Mesh = 13, Amplification = 14 };
// Minimum PS profile required by the emitted operations. Heap indexing
// independently raises the target to at least SM 6.6.
enum class PixelProfile : uint8_t { Default, Barycentrics, Helpers, HelperWaves };

// PS cannot force WaveSize. Each logical Wave32 must fit inside a
// hardware wave, including helpers. Check the actual PSO owner, since
// translated DXIL can be shared across devices.
inline bool SupportsPixelHelperWaves(ID3D12Device* device) noexcept
{
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_7};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves{};
    return device && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,&model,sizeof(model))) &&
        model.HighestShaderModel>=D3D_SHADER_MODEL_6_7 &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1,&waves,sizeof(waves))) &&
        waves.WaveOps && waves.WaveLaneCountMin>=32 && waves.WaveLaneCountMax<=128;
}

// PKRTZ always truncates. Interpolation can request the same rounding
// through MODE. Keep infinities distinct from saturated finite values
// and quiet NaNs while preserving the sign and upper payload bits.
inline constexpr char truncateHelper[]=
    "uint halfTowardZero(uint x){uint s=(x>>16)&0x8000u,a=x&0x7fffffffu;"
    "if(a>=0x7f800000u)return s|(a==0x7f800000u?0x7c00u:0x7e00u|((a>>13)&511u));"
    "if(a>=0x47800000u)return s|0x7bffu;"
    "if(a>=0x38800000u)return s|((a-0x38000000u)>>13);"
    "if(a<0x33800000u)return s;"
    "return s|(((a&0x7fffffu)|0x800000u)>>(126u-(a>>23)));}\n";

// Stage-independent ALU and constant-buffer operations use the same
// intrinsics regardless of where their input registers came from.
inline constexpr char registerHelpers[] =
    // Four 16-bit partial products avoid a shaderInt64 requirement.
    "uint highProduct(uint a,uint b){uint al=a&65535u,ah=a>>16,bl=b&65535u,bh=b>>16;"
    "uint m=ah*bl+((al*bl)>>16);return ah*bh+(m>>16)+(((m&65535u)+al*bh)>>16);}\n"
    // f32tof16 permits truncation. GFX10's default is nearest even.
    // Round the mantissa with the retained LSB, including subnormals.
    // A NaN keeps its sign and upper payload bits and becomes quiet.
    "uint halfNearestEven(uint x){uint s=(x>>16)&0x8000u,a=x&0x7fffffffu;"
    "if(a>0x7f800000u)return s|0x7e00u|((a>>13)&511u);"
    "if(a>=0x477ff000u)return s|0x7c00u;"
    "if(a<=0x33000000u)return s;"
    "uint m=a>=0x38800000u?a-0x38000000u:(a&0x7fffffu)|0x800000u;"
    "uint n=a>=0x38800000u?13u:126u-(a>>23);"
    "return s|((m+(1u<<(n-1u))-1u+((m>>n)&1u))>>n);}\n"
    "uint permute(uint a,uint b,uint s){uint r=0;[unroll]for(uint i=0;i<32;i+=8){"
    "uint k=(s>>i)&255u;uint p=k<8?((k<4?b:a)>>((k&3)*8)):"
    "k<12?(0u-(((k<10?b:a)>>(15+16*(k&1)))&1u)):k==12?0u:255u;"
    "r|=(p&255u)<<i;}return r;}\n"
    "float legacyMul(float a,float b){return a==0||b==0?0.0:a*b;}\n"
    "float median3(float a,float b,float c){return max(min(a,b),min(max(a,b),c));}\n"
    "struct Constants{uint4 words[4096];};\n";

struct GraphicsSignature {
    translated_shader_cache::NativeGraphicsLayout layout;
    // Only needed while matching each physical view to the original root.
    struct ResourceRegister {
        UINT reg, space;
        D3D12_DESCRIPTOR_RANGE_TYPE type;
        bool declarationOnly=false;
    };
    std::vector<ResourceRegister> registers;
    compute_detail::GraphicsRootDictionary dictionary;
    std::vector<compute_detail::NativeStaticSampler> staticSamplers;
    std::array<uint8_t,32> varyingMasks{};
    // varyingMasks already retains the component count. Keep the row
    // identity as well, since an ordinary parameter can be just as wide.
    UINT clipRows=0, halfRows=0, cullRows=0;
    // Flat float inputs affect DXC register packing even if the producer
    // and consumer have identical logical row masks.
    UINT flatRows=0;
    UINT compactClip=0;
    UINT payloadBytes=0;
    bool directBufferRead=false, directTextureRead=false;
    // Cross-wave MS export coverage needs a host-only fault UAV when
    // per-wave output predicates depend on runtime data.
    bool meshExportFaults=false;
    // Dynamic VS register and constant table reads use the same
    // fence-owned fault word with vertex visibility.
    bool vertexFaults=false;
    bool dynamicSampler=false;
    PixelProfile pixelProfile=PixelProfile::Default;
    UINT inputElements = 0;
    UINT colorTargets = 0;
    UINT uintTargets = 0, intTargets = 0;
    bool writesDepth = false;
};

// Offsets belong to the decompressed payload. Keep the allocation alive
// until all stage metadata has been validated and consumed.
struct Program {
    std::vector<uint8_t> storage;
    Bytes payload, code, io;
    uint64_t record = 0;
    UINT resources = 0;
};

HRESULT Unpack(Bytes part, Stage stage, Program& out);
HRESULT Compile(std::string source, Stage stage, bool heapIndexed, HostCode& out,
                PixelProfile pixelProfile=PixelProfile::Default);
// Deterministic-failure cache counters for telemetry (see NativeFailureCache).
[[nodiscard]] uint64_t NativeFailureCacheHits() noexcept;
[[nodiscard]] uint64_t NativeFailureCacheStored() noexcept;
bool TranslateGraphics(const D3D12_SHADER_BYTECODE& bc, Stage stage, HostCode& out, UINT& varyingRows,
                       GraphicsSignature* signature = nullptr, UINT consumerFlatRows = 0) noexcept;

// Inline operands are register bit patterns. A later instruction decides
// whether to interpret those bits as an integer or a floating-point value.
inline bool InlineBits(UINT src, UINT& bits) noexcept
{
    constexpr float values[] = {0.5f, -0.5f, 1.f, -1.f, 2.f, -2.f, 4.f, -4.f};
    if (src >= 128 && src <= 192) bits = src - 128;
    else if (src >= 193 && src <= 208) bits = 192u - src;
    else if (src >= 240 && src < 248) bits = std::bit_cast<UINT>(values[src - 240]);
    else if (src == 248) bits = 0x3e22f983u; // GFX10 inline 1/(2*pi)
    else return false;
    return true;
}

// A VOP3 nop may encode a single trailing literal shared by its operands.
inline bool SkipVectorNop(Bytes code, size_t& at) noexcept
{
    UINT operand = 0;
    if (!compute_detail::ReadPod(code, at + 4, operand)) return false;
    at += 4;
    if ((operand & 511) == 255 || ((operand >> 9) & 511) == 255 ||
        ((operand >> 18) & 511) == 255) at += 4;
    return at < code.size();
}

} // namespace pc_compat::native_shader
