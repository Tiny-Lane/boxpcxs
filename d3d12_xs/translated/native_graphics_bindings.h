#pragma once

#include "native_graphics_io.h"

namespace pc_compat::native_shader {

// A graphics root is already present on the desktop stream. Retain its
// logical registers and spaces, while resolving SMEM through physical
// descriptor offsets. This path must never require the compute remap.
inline bool GraphicsBindings(compute_detail::rdna::Emitter& emitter, Bytes psv, Stage stage,
                             std::string& source, GraphicsSignature& signature)
{
    using compute_detail::ContainsRange;
    using compute_detail::ReadPod;
    using namespace compute_detail::rdna;
    const auto& program=emitter.program;
    const auto p=program.payload;
    const auto r=program.record;
    if (!program.resources && psv.empty()) return true;
    UINT info=0, count=0, stride=0, ranges=0;
    uint64_t layout=0, used=0;
    if (!ReadPod(psv,0,info) || info<36 || !ReadPod(psv,4ull+info,count) ||
        psv[28]!=static_cast<UINT>(stage) || count!=program.resources ||
        count>compute_detail::ImageProgram::maxViews) return false;
    if (!count) return true;
    if (!ReadPod(psv,8ull+info,stride) || stride!=24 || !ContainsRange(psv.size(),12ull+info,24ull*count) ||
        !ReadPod(p,r+40,layout) || !ReadPod(p,r+48,used) || !ReadPod(p,r+56,ranges) || !ranges ||
        !ContainsRange(p.size(),layout,20ull*ranges) || !ContainsRange(p.size(),used,20ull*count) ||
        (layout<used+20ull*count && used<layout+20ull*ranges)) return false;
    const size_t end=(program.code.data()-p.data())+program.code.size();
    if (layout<end || used<end) return false;
    // Implicit heap bases occupy SGPRs but have no PSV resource record.
    for (UINT j=0;j<ranges;++j) {
        std::array<UINT,5> entry{};
        if (!ReadPod(p,layout+20ull*j,entry)) return false;
        if (entry[0]!=6) continue;
        // The root layout is shared by all stages. Declaring a sampler
        // base on a vertex stage does not imply it performs a sample.
        if (entry[4]>=32) return false;
        const UINT user=entry[4]+(stage==Stage::Mesh ? 8u : 0u);
        if (entry[1] || entry[2]!=1 || entry[3] ||
            emitter.state.s[user]!=Unknown || emitter.out.heapRegisters[1]!=UINT_MAX) return false;
        emitter.state.s[user]=SamplerHeap;
        emitter.out.heapRegisters[1]=user;
    }
    std::bitset<compute_detail::ImageProgram::maxViews> consumed;
    for (UINT i=0; i<count; ++i) {
        std::array<UINT,5> binding{};
        if (!ReadPod(p,used+20ull*i,binding)) return false;
        const auto [type,offset,reg,step,identity]=binding;
        const UINT words=identity&255, slot=identity>>16, first=(identity>>8)&255;
        if (slot>=32 || first>=32 || reg==UINT_MAX || offset%8 || offset/8>UINT16_MAX) return false;
        // A matching register is insufficient: the layout and resource
        // tables must also agree on the slot, SGPR and dword address.
        bool declared=false;
        const bool constant=type==2;
        UINT width=0;
        for (UINT j=0;j<ranges;++j) {
            std::array<UINT,5> entry{};
            if (!ReadPod(p,layout+20ull*j,entry)) return false;
            if (entry[0]!=(constant ? 0u : 3u) || entry[1]!=offset || entry[4]!=(identity>>8)) continue;
            if (declared || !entry[2] || (!constant && entry[2]!=1) || entry[3]!=reg) return false;
            width=entry[2];
            declared=true;
        }
        if (!declared) return false;
        UINT match=UINT_MAX, space=0;
        View view;
        view.table=static_cast<uint8_t>(slot);
        view.ordinal=static_cast<uint16_t>(offset/8);
        std::string storage;
        for (UINT j=0; j<count; ++j) {
            std::array<UINT,6> reflection{};
            if (!ReadPod(psv,12ull+info+24ull*j,reflection)) return false;
            const auto [kind,bank,lo,hi,shape,flags]=reflection;
            if (reg!=lo || lo!=hi || flags) continue;
            if (constant && words==4 && !step && !offset && kind==2 && shape==13) {
                if (width>32-first) return false;
            } else if (type==0x302 && words==4 && !step && kind==2 && shape==13) {
                view.kind=Kind::Constants;
                storage="ConstantBuffer<Constants> ";
            } else if (type==0x300 && words==4 && ((step==1 && kind==4 && shape==11) ||
                       (step && !(step&15) && step<=D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES &&
                        kind==5 && shape==12))) {
                // PrepareRawBufferView publishes a DWORD RAW SRV for a
                // structured view when its start is 16-byte aligned.
                // Require that for every possible FirstElement and
                // retain the original stride for vector addressing.
                view.kind=Kind::Structured;
                view.stride=step;
                storage="ByteAddressBuffer ";
            } else if (type==0x300 && words==8 && step==4 && kind==3) {
                // The shape table is shared with MIMG, including array
                // and volume distinctions. No typed-to-raw alias here.
                for (const auto& image : compute_detail::imageShapes)
                    if (image.psv==shape) view.kind=image.srv;
                switch (view.kind) {
                case Kind::Texture1D: storage="Texture1D<float4> "; break;
                case Kind::Texture2D: storage="Texture2D<float4> "; break;
                case Kind::Texture3D: storage="Texture3D<float4> "; break;
                case Kind::Texture2DArray: storage="Texture2DArray<float4> "; break;
                default: return false;
                }
            } else continue;
            if (match!=UINT_MAX || consumed[j]) return false;
            match=j;
            space=bank;
        }
        if (match==UINT_MAX) return false;
        consumed.set(match);
        const UINT user=first+(stage==Stage::Mesh ? 8u : 0u);
        if (constant) {
            // Scalars in a cbuffer pack consecutively. Keep the original
            // parameter index separately from its HLSL register number.
            auto& blocks=signature.layout.constants;
            for (const auto& block:blocks) if (block.slot==slot) return false;
            blocks.push_back({slot,width,reg,space});
            const auto prefix="root"+to_string(slot);
            source+="cbuffer "+prefix+":register(b"+to_string(reg)+",space"+to_string(space)+"){";
            for (UINT k=0;k<width;++k) {
                if (emitter.state.s[user+k]!=Unknown) return false;
                emitter.state.s[user+k]=RootWord+int(slot*32+k);
                const auto word=prefix+"_"+to_string(k);
                source+="uint "+word+";";
                emitter.body+=emitter.S(user+k)+"="+word+";\n";
            }
            source+="};\n";
            continue;
        }
        auto& pointer=emitter.state.s[user];
        const int tableId=Table-static_cast<int>(slot);
        if (pointer!=Unknown && pointer!=tableId) return false;
        for (const auto& other : emitter.out.views)
            if (view.table==other.table && view.ordinal==other.ordinal) return false;
        pointer=tableId;
        signature.registers.push_back({reg,space});
        const auto id=emitter.out.views.size();
        emitter.out.views.push_back(view);
        source+=storage+"r"+to_string(id)+":register("+(view.kind==Kind::Constants ? "b" : "t")+
                to_string(reg)+",space"+to_string(space)+");\n";
    }
    return true;
}

} // namespace pc_compat::native_shader
