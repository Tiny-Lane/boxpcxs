#include "depth_seed_shader_ir.h"

#include <charconv>
#include <cstdint>
#include <new>

namespace pc_compat::translated_shader_cache::owned_cpp_compute {
namespace {

struct Binding {
    std::uint32_t slot;
    std::uint32_t space;
};

// This typed program is deliberately fixed: a guarded 2D dispatch reads a
// packed depth word, decodes UNORM24 to f32, and stores to a one-slice view.
struct GuardXY {
    Binding extentAndPitch;
    std::uint32_t groupWidth;
    std::uint32_t groupHeight;
};
struct LoadD24 {
    Binding rawPlane;
    std::uint32_t bytesPerPixel;
    std::uint32_t depthMask;
};
struct RoundD24ToF32 {
    std::uint32_t binaryScaleBits;
};
struct StoreF32Array {
    Binding typedUav;
    std::uint32_t viewSlice;
};
struct DepthSeedProgram {
    GuardXY guard;
    LoadD24 load;
    RoundD24ToF32 convert;
    StoreF32Array store;
};

constexpr DepthSeedProgram kSeed{
    {{0u, 0u}, 8u, 8u},
    {{0u, 0u}, 4u, 0x00FFFFFFu},
    {0x33800000u}, // f32 bits of 2^-24.
    {{0u, 0u}, 0u},
};

void AppendNumber(std::string& out, std::uint32_t value)
{
    char digits[10]; // A u32 has at most ten decimal digits.
    const auto result = std::to_chars(digits, digits + sizeof(digits), value);
    out.append(digits, result.ptr);
}

void AppendBinding(std::string& out, char kind, Binding binding)
{
    out += " : register(";
    out += kind;
    AppendNumber(out, binding.slot);
    out += ", space";
    AppendNumber(out, binding.space);
    out += ")";
}

void Emit(std::string& out, const DepthSeedProgram& ir)
{
    out += "ByteAddressBuffer g_footprint";
    AppendBinding(out, 't', ir.load.rawPlane);
    out += ";\nRWTexture2DArray<float> g_seedFloat";
    AppendBinding(out, 'u', ir.store.typedUav);
    out += ";\ncbuffer SeedConstants";
    AppendBinding(out, 'b', ir.guard.extentAndPitch);
    out += " { uint g_width; uint g_height; uint g_pitch; };\n[numthreads(";
    AppendNumber(out, ir.guard.groupWidth);
    out += ", ";
    AppendNumber(out, ir.guard.groupHeight);
    out += ", 1)]\nvoid SeedFloat32(uint3 tid : SV_DispatchThreadID) {\n"
           "    if (tid.x >= g_width || tid.y >= g_height) return;\n"
           "    uint texel_byte = tid.y * g_pitch + tid.x * ";
    AppendNumber(out, ir.load.bytesPerPixel);
    out += "u;\n    uint d24 = g_footprint.Load(texel_byte) & ";
    AppendNumber(out, ir.load.depthMask);
    // The power-of-two scaling is exact; for each nonzero D24 code the
    // normalized nearest f32 is the next value above that exact binary point.
    out += "u;\n    uint scaled_bits = asuint(float(d24) * asfloat(";
    AppendNumber(out, ir.convert.binaryScaleBits);
    out += "u));\n    float depth = asfloat(scaled_bits + uint(d24 != 0u));\n"
           "    g_seedFloat[uint3(tid.xy, ";
    AppendNumber(out, ir.store.viewSlice);
    out += "u)] = depth;\n}\n";
}

} // namespace

DepthSeedIrStatus LowerDepthSeedFloat32(std::string& out) noexcept
{
    out.clear();
    try {
        std::string generated;
        generated.reserve(560u);
        Emit(generated, kSeed);
        out.swap(generated);
        return DepthSeedIrStatus::Success;
    } catch (const std::bad_alloc&) {
        return DepthSeedIrStatus::OutOfMemory;
    } catch (...) {
        return DepthSeedIrStatus::Unsupported;
    }
}

} // namespace pc_compat::translated_shader_cache::owned_cpp_compute
