#pragma once

#include "../translated/native_program.h"

namespace pc_compat::compute_detail {

// Map one verified guest descriptor table. The ordinal is physical, derived
// from FSSM dword offsets. Logical binding IDs come from independent PSV0.
struct ImageProgram {
    std::string source;
    std::array<UINT, 3> group{};
    UINT table = 0;
    UINT flags = 0;
    std::vector<translated_shader_cache::NativeImageView> views;
    std::vector<translated_shader_cache::StaticSamplerSpec> samplers;
};

bool ReadImageBindings(const native_shader::Program& program, native_shader::Bytes psv,
                       native_shader::Bytes root, ImageProgram& out, UINT& user);
bool LowerImageProgram(const native_shader::Program& program, native_shader::Bytes psv,
                       native_shader::Bytes root, ImageProgram& out);

} // namespace pc_compat::compute_detail
