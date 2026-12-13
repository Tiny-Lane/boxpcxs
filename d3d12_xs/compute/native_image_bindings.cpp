#include "native_image.h"

#include <bitset>

namespace pc_compat::compute_detail {

using native_shader::Bytes;
using View = translated_shader_cache::NativeImageView;
using Kind = View::Kind;
using Words = std::array<UINT, 5>;

// The shader's user SGPR can move before s_load. Cross-check the physical
// address, declaration and reflection independently of the registered root.
bool ReadImageBindings(const native_shader::Program& program, Bytes psv, Bytes root,
                  ImageProgram& out, UINT& user)
{
    const auto p = program.payload;
    const auto r = program.record;
    UINT size = 0, count = 0, stride = 0, ranges = 0;
    uint64_t layout = 0, used = 0;
    if (!program.resources || program.resources > 32 ||
        !ReadPod(p, r+40, layout) || !ReadPod(p, r+48, used) || !ReadPod(p, r+56, ranges) ||
        !ReadPod(psv, 0, size) || size < 48 || size > psv.size()-4 || psv[28] != 5 ||
        !ReadPod(psv, 4ull+size, count) || count != program.resources ||
        !ReadPod(psv, 8ull+size, stride) || stride != 24 ||
        !ContainsRange(psv.size(), 12ull+size, count*24ull) ||
        ParseGuestComputePsv0ThreadGroupDimensions(psv) != out.group) return false;

    const size_t start = program.code.data() - p.data();
    const auto overlaps = [&](uint64_t off, uint64_t len) {
        return off < r+136 || (off < start+program.code.size() && off+len > start);
    };
    if (overlaps(layout, ranges*20ull) || overlaps(used, count*20ull) ||
        (layout < used+count*20ull && used < layout+ranges*20ull)) return false;
    out.views.resize(32);
    std::array<NativeTableRange,32> required{};
    NativeStaticSampler binding{};
    bool hasSampler = false;
    UINT viewCount = 0;
    std::bitset<32> matched;
    out.flags = kShaderTableAccessClassified;
    for (UINT i=0; i<count; ++i) {
        Words b{};
        if (!ReadPod(p, used+i*20ull, b) || b[1]%8 || b[1]/8 >= out.views.size() || b[4]>>24) return false;
        const bool sampler = b[0]==0x401;
        if (!sampler && !viewCount) {
            user = (b[4]>>8)&255;
            out.table = b[4]>>16;
        }
        if (sampler) {
            if (hasSampler || b[1] || b[3] || (b[4]&65535)!=4) return false;
        } else if ((b[4]>>8) != user + (out.table<<8)) return false;
        const Words expected = sampler ? Words{4,0,0,b[2],b[4]>>8} :
                                         Words{3,b[1],1,b[2],b[4]>>8};
        bool found = false;
        for (UINT j=0; j<ranges; ++j) {
            Words range{};
            if (!ReadPod(p, layout+j*20ull, range)) return false;
            if (range != expected) continue;
            if (found) return false;
            found = true;
        }
        auto& view = out.views[b[1]/8];
        if (!found || (!sampler && view.kind != Kind::None)) return false;
        for (UINT j=0; j<count; ++j) {
            std::array<UINT,6> reflection{};
            if (!ReadPod(psv, 12ull+size+j*24ull, reflection)) return false;
            const auto [type, space, lo, hi, shape, flags] = reflection;
            if (lo != b[2] || hi != lo || flags || matched.test(j)) continue;
            if (sampler) {
                if (type!=1 || shape!=14) continue;
                binding = {lo,space};
                hasSampler = true;
                matched.set(j);
                break;
            }
            D3D12_DESCRIPTOR_RANGE_TYPE rangeType;
            if (b[0] == 0x302 && !b[3] && (b[4]&255)==4 && type==2 && shape==13) {
                view.kind = Kind::Constants;
                rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
                out.flags |= kShaderTableAccessCbv;
            } else if (b[0]==0x300 && b[3] && b[3]%4==0 &&
                       b[3]<=D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES &&
                       (b[4]&255)==4 && type==5 && shape==12) {
                view.kind = Kind::Structured;
                view.stride = b[3];
                rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                out.flags |= kShaderTableAccessBufferSrv;
            } else if (b[0]==0x300 && b[3]==4 && (b[4]&255)==8 && type==3 && shape==2) {
                view.kind = Kind::Texture2D;
                rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                out.flags |= kShaderTableAccessTextureSrv;
            } else if (b[0]==0x303 && b[3]==4 && (b[4]&255)==8 && type==6 &&
                       (shape==1 || shape==2 || shape==4)) {
                view.kind = shape==1 ? Kind::Line : shape==2 ? Kind::Surface : Kind::Volume;
                rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                out.flags |= kShaderTableAccessTextureUav;
            } else continue;
            required[viewCount++] = {rangeType, space};
            matched.set(j);
            break;
        }
        if (sampler ? !hasSampler : view.kind==Kind::None) return false;
    }
    // Layout includes unused ranges. Preserve their physical offsets and
    // require one declaration per heap slot, even for holes in the used set.
    while (!out.views.empty() && out.views.back().kind==Kind::None) out.views.pop_back();
    std::bitset<32> declared;
    for (UINT j=0;j<ranges;++j) {
        Words range{};
        if (!ReadPod(p,layout+j*20ull,range)) return false;
        if (range[0]!=3 || range[4]!=user+(out.table<<8) || range[1]>=out.views.size()*8) continue;
        if (range[1]%8 || range[2]!=1 || declared.test(range[1]/8)) return false;
        declared.set(range[1]/8);
    }
    if (declared.count()!=out.views.size()) return false;
    if (!(out.flags & kShaderTableAccessTextureUav) ||
        !HasComputeTableRanges(root, out.table, {required.data(),viewCount},
                               hasSampler ? &binding : nullptr)) return false;
    if (hasSampler) out.samplers.push_back(binding.spec);
    return true;
}

} // namespace pc_compat::compute_detail
