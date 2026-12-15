#pragma once

#include "native_graphics_io.h"

namespace pc_compat::native_shader {

// An NGG wave has eight system SGPRs before its user-data window.
inline constexpr UINT kMeshUserBase=8;

// A graphics root is already present on the desktop stream. Retain its
// logical registers and spaces, while resolving SMEM through physical
// descriptor offsets. This path must never require the compute remap.
inline bool GraphicsBindings(compute_detail::rdna::Emitter& emitter, Bytes psv, Stage stage,
                             std::string& source, GraphicsSignature& signature, Bytes container)
{
    using compute_detail::ContainsRange;
    using compute_detail::ReadPod;
    using namespace compute_detail::rdna;
    const auto& program=emitter.program;
    const auto p=program.payload;
    const auto r=program.record;
    UINT info=0, count=0, stride=0, ranges=0;
    uint64_t layout=0, used=0;
    if (!psv.empty() && (!ReadPod(psv,0,info) || info<36 || !ReadPod(psv,4ull+info,count) ||
        psv[28]!=static_cast<UINT>(stage))) return false;
    if (count!=program.resources || count>compute_detail::ImageProgram::maxViews ||
        !ReadPod(p,r+56,ranges)) return false;
    if (!ranges) return !count;
    const size_t end=(program.code.data()-p.data())+program.code.size();
    if (!ReadPod(p,r+40,layout) || layout<end || !ContainsRange(p.size(),layout,20ull*ranges)) return false;
    if (count && (!ReadPod(psv,8ull+info,stride) || stride!=24 ||
        !ContainsRange(psv.size(),12ull+info,24ull*count) || !ReadPod(p,r+48,used) ||
        used<end || !ContainsRange(p.size(),used,20ull*count) ||
        (layout<used+20ull*count && used<layout+20ull*ranges))) return false;
    const UINT userBase=stage==Stage::Mesh ? kMeshUserBase : 0u;
    // The shared root can supply either implicit heap even when the stage
    // has no PSV resources. Preserve the SGPR identity through moves.
    // Check overlap with unused declarations in either layout order.
    std::bitset<32> declared, heaps, rootSlots;
    for (UINT j=0;j<ranges;++j) {
        std::array<UINT,5> entry{};
        if (!ReadPod(p,layout+20ull*j,entry)) return false;
        const auto [kind,offset,words,reg,identity]=entry;
        const UINT first=identity&255;
        if (kind==4) {
            if (offset || words || first) return false;
            continue;
        }
        if (first>=32 || !words || words>32-first) return false;
        if (kind!=5 && kind!=6) {
            if (kind>3 || (identity>>8)>=rootSlots.size()) return false;
            rootSlots.set(identity>>8);
            for (UINT k=0;k<words;++k) declared.set(first+k);
            continue;
        }
        const UINT user=first+userBase;
        auto& base=emitter.out.heapRegisters[kind-5];
        if (offset || words!=1 || reg || identity!=first || base!=UINT_MAX ||
            emitter.state.s[user]!=Unknown) return false;
        heaps.set(first);
        emitter.state.s[user]=kind==5 ? ResourceHeap : SamplerHeap;
        base=user;
    }
    if ((declared&heaps).any()) return false;
    // VINTRP's primitive mask follows the entire user-data region, even
    // when a root declaration is not consumed by this pixel program.
    if (stage==Stage::Pixel) {
        UINT flags=0;
        if (!ReadPod(p,r+20,flags) || (flags>>16)>32 || ((declared|heaps)>>(flags>>16)).any())
            return false;
    }
    std::bitset<compute_detail::ImageProgram::maxViews> consumed;
    std::array<UINT,compute_detail::ImageProgram::maxViews> samplerOrdinals{};
    auto& samplers=emitter.out.samplerBindings;
    for (UINT i=0; i<count; ++i) {
        std::array<UINT,5> binding{};
        if (!ReadPod(p,used+20ull*i,binding)) return false;
        const auto [type,offset,reg,step,identity]=binding;
        const UINT words=identity&255, slot=identity>>16, first=(identity>>8)&255;
        const bool sampler=type==0x401;
        if (slot>=(sampler ? 256u : 32u) || first>=32 || reg==UINT_MAX || offset%8 || offset/8>UINT16_MAX)
            return false;
        // A matching register is insufficient: the layout and resource
        // tables must also agree on the slot, SGPR and dword address.
        const bool constant=type==2, rootSrv=type==0x100;
        UINT width=0;
        if (sampler) {
            // A static sampler has an independent ordinal and consumes
            // no user SGPR. PRIV checks the complete declaration table.
            if (offset || step || first || words!=4) return false;
        } else if (rootSrv) {
            // The used-resource width describes the assembled descriptor,
            // not the two SGPRs or the length of the underlying resource.
            if (words!=4 || offset || step!=1 ||
                !compute_detail::RawRootSrvLayout(p.subspan(layout,20ull*ranges),slot,first,reg)) return false;
        } else {
            for (UINT j=0;j<ranges;++j) {
                std::array<UINT,5> entry{};
                if (!ReadPod(p,layout+20ull*j,entry)) return false;
                if (entry[0]!=(constant ? 0u : 3u) || entry[1]!=offset || entry[4]!=(identity>>8)) continue;
                if (width || !entry[2] || (!constant && entry[2]!=1) || entry[3]!=reg) return false;
                width=entry[2];
            }
            if (!width) return false;
        }
        UINT match=UINT_MAX, space=0;
        View view;
        view.table=static_cast<uint8_t>(slot);
        view.ordinal=static_cast<uint16_t>(offset/8);
        for (UINT j=0; j<count; ++j) {
            std::array<UINT,6> reflection{};
            if (!ReadPod(psv,12ull+info+24ull*j,reflection)) return false;
            const auto [kind,bank,lo,hi,shape,flags]=reflection;
            // Check the full stage, including CBVs declared before or after
            // the root SRV. The PSO also checks the complete guest root.
            if (rootSrv && kind==2 && bank==translated_shader_cache::kNativeRootBoundSpace &&
                lo<=slot && slot<=hi) return false;
            if (reg!=lo || lo!=hi) continue;
            // PSV UsedByAtomic64 is valid only on a typed 2D UAV here.
            // DeclareImage also requires a wide atomic on this same view.
            if (flags && !(flags==1 && type==0x303 && words==8 && step==4 && kind==6 && shape==2))
                continue;
            if (sampler && kind==1 && shape==14) {
                // The same register in multiple spaces is ambiguous
                // here. The uniqueness check below applies to it too.
            } else if (constant && words==4 && !step && !offset && kind==2 && shape==13) {
                if (width>32-first) return false;
            } else if (rootSrv && kind==4 && shape==11) {
                view.kind=Kind::RootSrv;
                view.stride=step;
            } else if (type==0x302 && words==4 && !step && kind==2 && shape==13) {
                view.kind=Kind::Constants;
            } else if (words==4 && step==4 && shape==10 &&
                       ((type==0x300 && kind==3) || (type==0x303 && kind==6))) {
                // The low FSSM byte identifies the resource class and
                // the next byte the root type. A table UAV (0x303)
                // needs a UAV reflection even if tN and uN coincide.
                view.kind=kind==6 ? Kind::UintUav : Kind::DwordSrv;
                view.stride=step;
            } else if (words==4 &&
                       ((step==1 && shape==11 && ((type==0x300 && kind==4) || (type==0x303 && kind==7))) ||
                        (step && !(step&3) && step<=D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES &&
                         shape==12 && ((type==0x300 && kind==5) || (type==0x303 && kind==8))))) {
                // A DWORD stride need not be a multiple of the RAW base
                // alignment. Keep the guest stride for VMEM. The exact
                // RAW view, including its start, is checked at draw time.
                view.kind=type==0x303 ? Kind::BufferUav : Kind::Structured;
                view.stride=step;
            } else if (words==8 && step==4 && ((type==0x300 && kind==3) || (type==0x303 && kind==6))) {
                // The shape table is shared with MIMG, including array
                // and volume distinctions. No typed-to-raw alias here.
                // An unknown shape (e.g. PSV 9) stays Kind::None and is
                // registered declaration-only; any actual use still
                // rejects None in UseView, DimensionWord and
                // FinishGraphicsBindings.
                bool known=false;
                for (const auto& image : compute_detail::imageShapes)
                    if (image.psv==shape) {
                        known=true;
                        view.kind=kind==6 ? image.uav : image.srv;
                    }
                if (known && view.kind==Kind::None) return false;
                view.atomic64=flags==1;
            } else continue;
            if (match!=UINT_MAX || consumed[j]) return false;
            match=j;
            space=bank;
        }
        if (match==UINT_MAX) return false;
        consumed.set(match);
        if (sampler) {
            samplerOrdinals[samplers.size()]=slot;
            samplers.push_back({reg,space});
            continue;
        }
        const UINT user=first+userBase;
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
        for (const auto& other : emitter.out.views)
            if (view.table==other.table && view.ordinal==other.ordinal) return false;
        const auto id=emitter.out.views.size();
        if (rootSrv) {
            // Preserve only the low/high identities. No guest VA enters
            // HLSL and the consuming instructions must prove each access.
            if (emitter.state.s[user]!=Unknown || emitter.state.s[user+1]!=Unknown) return false;
            emitter.state.s[user]=static_cast<int>(8*id);
            emitter.state.s[user+1]=static_cast<int>(8*id+1);
            // A root SRV has no descriptor length. Dynamic loads guard
            // against a host-provided byte count for this exact root slot.
            const auto suffix=to_string(slot);
            source+="cbuffer RootBound"+suffix+":register(b"+suffix+",space"+
                to_string(translated_shader_cache::kNativeRootBoundSpace)+"){uint rootBytes"+suffix+";};\n";
        } else {
            auto& pointer=emitter.state.s[user];
            const int tableId=Table-static_cast<int>(slot);
            if (pointer!=Unknown && pointer!=tableId) return false;
            pointer=tableId;
        }
        const auto rangeType=type==0x303 ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV :
            type==0x302 ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        signature.registers.push_back({reg,space,rangeType});
        emitter.out.views.push_back(view);
    }
    if (samplers.empty()) return true;
    const auto params=static_cast<UINT>(rootSlots.count());
    if ((rootSlots>>params).any()) return false;
    return compute_detail::ResolveCompactSamplers(container,params,p.subspan(layout,20ull*ranges),
                                                  {samplerOrdinals.data(),samplers.size()},samplers,stage);
}

// A mesh or pixel stage can reflect a superset of its descriptor reads.
// Prove the complete physical dictionary first. A fetched descriptor with
// no verified consumer still signals a gap in tracking, even after an
// overwrite. The PSO checks every declaration against the original root.
inline bool ProveGraphicsDictionary(const compute_detail::rdna::Emitter& e, Bytes container,
                                    UINT userLimit, GraphicsSignature& signature, bool mesh)
{
    using namespace compute_detail;
    const auto& image=e.out;
    if ((mesh && (image.directBufferRead || image.directTextureRead || image.dynamicSampler)) ||
        image.views.size()!=signature.registers.size() || (image.tableLoads & ~e.accessed).any())
        return false;
    uint64_t start=0;
    UINT count=0;
    const auto& program=e.program;
    // Even without an AS payload the PRS and shared program record
    // must agree on the extent of the mesh user-data window.
    uint8_t users=0;
    if ((mesh && (!ReadPod(program.io,0x44e,users) || users!=userLimit)) ||
        !ReadPod(program.payload,program.record+40,start) ||
        !ReadPod(program.payload,program.record+56,count) ||
        !ContainsRange(program.payload.size(),start,20ull*count)) return false;
    auto heaps=image.heapRegisters;
    for (auto& reg:heaps) if (mesh && reg!=UINT_MAX) {
        if (reg<kMeshUserBase) return false;
        reg-=kMeshUserBase;
    }
    const auto layout=CompleteRootLayout(program.payload.subspan(start,20ull*count),container,userLimit,heaps);
    // The first eight user words are dispatch arguments, independent
    // of the eight system SGPRs preceding the user-data window.
    if (!layout.count || layout.params[0].firstUser<8 ||
        image.views.size()+signature.layout.constants.size()>ImageProgram::maxViews)
        return false;
    std::array<NativeTableRange,ImageProgram::maxViews> required{};
    size_t n=0;
    for (const auto& c:signature.layout.constants)
        required[n++]={D3D12_DESCRIPTOR_RANGE_TYPE_CBV,c.space,UINT_MAX,c.slot,c.reg,c.count,UINT_MAX,c.reg};
    for (size_t i=0;i<image.views.size();++i) {
        const auto& view=image.views[i];
        const auto& binding=signature.registers[i];
        using Kind=translated_shader_cache::NativeView::Kind;
        const bool root=view.kind==Kind::RootSrv;
        if (!e.accessed[i]) {
            // A table CBV is distinct from a root constant. GraphicsBindings
            // checked PSV kind 13 and FSSM 0x302. The table-load mask above
            // rules out even a fetched descriptor with no later consumer.
            const bool tableCbv=!mesh && e.pixelShader && view.kind==Kind::Constants &&
                binding.type==D3D12_DESCRIPTOR_RANGE_TYPE_CBV && !view.stride;
            if (root || (!tableCbv && binding.type!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV) ||
                e.measured[i] || view.variableAddress || view.bytes) return false;
        }
        required[n++]={binding.type,binding.space,UINT_MAX,view.table,UINT_MAX,0,
                       root ? UINT_MAX : UINT(view.ordinal),binding.reg,root};
    }
    // ResolveCompactSamplers has already decoded all PRIV states and
    // matched their PSV keys. Unlike compute, graphics retains the guest
    // root. Require its exact sampler states separately at PSO creation.
    if (mesh) {
        if (!HasEmbeddedImageDictionary(layout,{required.data(),n})) return false;
    } else if (!ReadGraphicsDictionary(layout,{required.data(),n},signature.dictionary)) return false;
    for (size_t i=0;i<image.views.size();++i) signature.registers[i].declarationOnly=!e.accessed[i];
    return true;
}

// A host sampler is a distinct four-word state in first-use order. The
// graphics root keeps the original logical registers. Bind the state to
// one referenced declaration. Keep the entire set for the PSO even if
// the only sampled state came from a heap rather than a static slot.
inline bool FinishStaticSamplers(const compute_detail::ImageProgram& resources,
                                 std::string& source, GraphicsSignature& signature)
{
    const auto& bindings=resources.samplerBindings;
    if (bindings.empty()) return resources.samplers.empty();
    // Only a complete mesh or pixel dictionary can publish a declaration-only
    // view. Keep unreferenced sampler records for exact RTS0 matching at
    // PSO creation, without emitting HLSL handles for those records.
    const bool complete=std::any_of(signature.registers.begin(),signature.registers.end(),
                                   [](const auto& r){return r.declarationOnly;});
    if (resources.samplers.size()!=resources.samplerWords.size() ||
        std::any_of(bindings.begin(),bindings.end(),[&](const auto& b){
            return b.inlineState || (!b.referenced && !complete) || (b.referenced && resources.samplers.empty());
        }))
        return false;
    std::bitset<compute_detail::ImageProgram::maxViews> claimed;
    for (size_t i=0;i<resources.samplers.size();++i) {
        const auto& spec=resources.samplers[i];
        size_t j=0;
        for (;j<bindings.size();++j) {
            const auto& other=bindings[j].spec;
            if (bindings[j].referenced && !claimed[j] && spec.filter==other.filter && spec.mipLodBias==other.mipLodBias &&
                spec.maxAnisotropy==other.maxAnisotropy && spec.comparison==other.comparison &&
                spec.border==other.border && spec.minLod==other.minLod && spec.maxLod==other.maxLod &&
                std::equal(std::begin(spec.address),std::end(spec.address),other.address)) break;
        }
        if (j==bindings.size()) return false;
        claimed.set(j);
        const auto& key=bindings[j];
        source+=(spec.filter&0x180)==0x80 ? "SamplerComparisonState " : "SamplerState ";
        source+="samp"+std::to_string(i)+":register(s"+std::to_string(key.reg)+",space"+
                std::to_string(key.space)+");\n";
    }
    signature.staticSamplers=bindings;
    return true;
}

// FORMAT and unformatted loads can share the same FSSM/PSV declaration.
// Emit the HLSL resource only after the instructions establish its access
// class and channel count. The live descriptor is checked at draw time.
inline bool FinishGraphicsBindings(compute_detail::rdna::Emitter& emitter,
                                   std::string& source, GraphicsSignature& signature)
{
    using compute_detail::rdna::Kind;
    using std::to_string;
    auto& resources=emitter.out;
    std::string measurements;
    if (resources.views.size()!=signature.registers.size() || !FinishStaticSamplers(resources,source,signature))
        return false;
    for (size_t id=0;id<resources.views.size();++id) {
        auto& view=resources.views[id];
        const auto& binding=signature.registers[id];
        // Avoid even a synthetic GetDimensions on an untouched SRV.
        if (binding.declarationOnly) continue;
        const auto reg=binding.reg, space=binding.space;
        const auto name="r"+to_string(id);
        char prefix='t';
        bool imageUav=false;
        switch (view.kind) {
        case Kind::Constants: prefix='b'; source+="ConstantBuffer<Constants> "; break;
        case Kind::Structured:
            // A fixed SMEM byte offset never scales by the resource stride.
            // A single indexed, typed or measured use invalidates this proof.
            view.fixedScalarBytes=emitter.fixedScalarReads[id] && !emitter.otherBufferReads[id] &&
                !emitter.measured[id] && !emitter.dwordSrv[id] && !view.variableAddress && view.bytes;
            [[fallthrough]];
        case Kind::RootSrv: source+="ByteAddressBuffer "; break;
        case Kind::BufferUav: prefix='u'; source+="RWByteAddressBuffer "; break;
        case Kind::UintUav:
        case Kind::UintSrv:
            if (view.floatChannels>4) return false;
            if (view.kind==Kind::UintUav) {
                prefix='u';
                source+="RW";
            }
            if (!view.floatChannels) source+="Buffer<uint> ";
            else {
                source+="Buffer<float";
                if (view.floatChannels>1) source+=to_string(view.floatChannels);
                source+="> ";
            }
            break;
        default: {
            const auto& shapes=compute_detail::imageShapes;
            const auto shape=std::find_if(shapes.begin(),shapes.end(),[&](const auto& entry) {
                return view.kind==entry.srv || view.kind==entry.uav;
            });
            if (view.kind==Kind::None || shape==shapes.end()) return false;
            imageUav=view.kind==shape->uav;
            if (imageUav) {
                prefix='u';
                source+="RW";
            }
            source+=shape->texture;
            source+=view.atomic64 ? "<uint64_t> " : view.scalarUintUav ? "<uint> " :
                view.uint4 ? "<uint4> " : "<float4> ";
            break;
        }
        }
        source+=name+":register("+prefix+to_string(reg)+",space"+to_string(space)+");\n";
        // The original graphics root has no compute view-mask constants.
        // Publish one exact type and require the same live view at Close.
        if (prefix=='u') view.alternateUav=false;
        if (view.kind==Kind::UintUav && !view.floatChannels && view.bytes==4) {
            // A non-indexed FORMAT store uses element zero. Keep the same
            // bounds guard as the dynamic path, without a RAW alias.
            source+="void writeView"+to_string(id)+"(uint x){uint n;"+name+
                    ".GetDimensions(n);if(n!=0u)"+name+"[0u]=x;}\n";
        }
        if (view.kind==Kind::Structured || view.kind==Kind::BufferUav)
            emitter.DeclareRecordCount(UINT(id),measurements);
        else if ((imageUav || emitter.measured[id]) && !emitter.DeclareImage(UINT(id),name,measurements))
            return false;
    }
    // DeclareImage emits read/write helpers referencing the global uN
    // declarations above, before main and outside guest control flow.
    source+=resources.source;
    // Read each measured SRV once per invocation, before any guest
    // control flow. DimensionWord refers to the same view-relative data.
    if (!measurements.empty()) emitter.body.insert(0,measurements);
    compute_detail::rdna::AppendCubeHelper(resources,source);
    return true;
}

} // namespace pc_compat::native_shader
