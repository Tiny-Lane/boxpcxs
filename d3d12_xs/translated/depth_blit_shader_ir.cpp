#include "depth_blit_shader_ir.h"

#include <array>
#include <charconv>
#include <new>

namespace pc_compat::translated_shader_cache::owned_depth_blit {
namespace {

// The two stages have different position roles: the vertex stage exports clip
// coordinates, while the rasterizer supplies window coordinates to the PS.
enum class Semantic : std::uint8_t { VertexIdU32, PositionF32x4, DepthF32 };
enum class VertexOp : std::uint8_t { SelectOnEqualU32 };
enum class CoordinateOp : std::uint8_t { TruncateWindowXYToI32 };
enum class PixelOp : std::uint8_t { LoadTexture2DArrayF32 };

struct F32Bits { std::uint32_t bits; };
struct VertexSelect {
    VertexOp op;
    std::uint32_t vertexId;
    F32Bits onEqual;
    F32Bits otherwise;
};

struct VertexStage {
    Semantic input;
    std::array<VertexSelect, 2> xy;
    F32Bits z;
    F32Bits w;
    Semantic output;
};

struct PixelStage {
    Semantic input;
    CoordinateOp coordinates;
    PixelOp op;
    std::uint32_t textureRegister;
    std::uint32_t registerSpace;
    std::int32_t viewSlice;
    std::int32_t viewMip;
    Semantic output;
};

constexpr F32Bits kMinusOne{0xbf800000u};
constexpr F32Bits kPlusThree{0x40400000u};
constexpr VertexStage kVertex{
    Semantic::VertexIdU32,
    {VertexSelect{VertexOp::SelectOnEqualU32, 1u, kPlusThree, kMinusOne},
     VertexSelect{VertexOp::SelectOnEqualU32, 2u, kPlusThree, kMinusOne}},
    {0x00000000u}, {0x3f800000u}, Semantic::PositionF32x4};

// Per-subresource SRVs expose one slice and one mip. The zeroes are relative
// to that SRV, not slice/mip zero of the underlying allocation.
constexpr PixelStage kPixel{
    Semantic::PositionF32x4, CoordinateOp::TruncateWindowXYToI32, PixelOp::LoadTexture2DArrayF32,
    0u, 0u, 0, 0, Semantic::DepthF32};

constexpr bool SupportedLiteral(F32Bits value) noexcept
{
    const auto exponent = value.bits & 0x7f800000u;
    return exponent != 0x7f800000u && (exponent || !(value.bits & 0x007fffffu));
}

constexpr bool Supported(const VertexStage& vs, const PixelStage& ps) noexcept
{
    if (vs.input != Semantic::VertexIdU32 || vs.output != Semantic::PositionF32x4 ||
        ps.input != vs.output || ps.output != Semantic::DepthF32 ||
        !SupportedLiteral(vs.z) || !SupportedLiteral(vs.w) ||
        ps.coordinates != CoordinateOp::TruncateWindowXYToI32 ||
        ps.op != PixelOp::LoadTexture2DArrayF32 ||
        ps.textureRegister != 0u || ps.registerSpace != 0u || ps.viewSlice != 0 || ps.viewMip != 0)
        return false;
    for (const auto& select : vs.xy) {
        if (select.op != VertexOp::SelectOnEqualU32 || select.vertexId > 2u ||
            !SupportedLiteral(select.onEqual) || !SupportedLiteral(select.otherwise))
            return false;
    }
    return true;
}

template<class Integer>
void AppendInteger(std::string& out, Integer n)
{
    char digits[12]; // complete 32-bit signed or unsigned literal
    const auto result = std::to_chars(digits, digits + sizeof(digits), n);
    out.append(digits, static_cast<std::size_t>(result.ptr - digits));
}

void AppendFloat(std::string& out, F32Bits value)
{
    constexpr char hex[] = "0123456789abcdef";
    out += "asfloat(0x";
    for (int shift = 28; shift >= 0; shift -= 4)
        out += hex[(value.bits >> shift) & 15u];
    out += "u)";
}

void EmitSelect(std::string& out, const VertexSelect& op)
{
    out += "(vertex_id == ";
    AppendInteger(out, op.vertexId);
    out += "u ? ";
    AppendFloat(out, op.onEqual);
    out += " : ";
    AppendFloat(out, op.otherwise);
    out += ')';
}

void EmitVertex(std::string& out, const VertexStage& stage)
{
    out += "float4 vs_main(uint vertex_id : SV_VertexID) : SV_Position {\n"
           "    return float4(";
    EmitSelect(out, stage.xy[0]);
    out += ", ";
    EmitSelect(out, stage.xy[1]);
    out += ", ";
    AppendFloat(out, stage.z);
    out += ", ";
    AppendFloat(out, stage.w);
    out += ");\n}\n";
}

void EmitPixel(std::string& out, const PixelStage& stage)
{
    out += "Texture2DArray<float> depth_source : register(t";
    AppendInteger(out, stage.textureRegister);
    out += ", space";
    AppendInteger(out, stage.registerSpace);
    out += ");\nfloat ps_main(float4 position : SV_Position) : SV_Depth {\n"
           "    int2 packed_xy = int2(position.xy);\n"
           "    return depth_source.Load(int4(packed_xy, ";
    AppendInteger(out, stage.viewSlice);
    out += ", ";
    AppendInteger(out, stage.viewMip);
    out += "));\n}\n";
}

} // namespace

DepthBlitLowerStatus LowerD24FloatDepthBlit(DepthBlitShaderText& out) noexcept
{
    out.vertex.clear();
    out.pixel.clear();
    if (!Supported(kVertex, kPixel)) return DepthBlitLowerStatus::Unsupported;
    try {
        DepthBlitShaderText candidate;
        EmitVertex(candidate.vertex, kVertex);
        EmitPixel(candidate.pixel, kPixel);
        out.vertex.swap(candidate.vertex);
        out.pixel.swap(candidate.pixel);
        return DepthBlitLowerStatus::Success;
    } catch (const std::bad_alloc&) {
        return DepthBlitLowerStatus::OutOfMemory;
    } catch (...) {
        return DepthBlitLowerStatus::Unsupported;
    }
}

} // namespace pc_compat::translated_shader_cache::owned_depth_blit
