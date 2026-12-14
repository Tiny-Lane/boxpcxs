#include "native_image.h"

#include <algorithm>
#include <bitset>

namespace pc_compat::compute_detail {

using native_shader::Bytes;
using View = translated_shader_cache::NativeView;
using Kind = View::Kind;
using Words = std::array<UINT, 5>;

// Build an independent physical contract before considering a different
// logical root. A partial declaration still supports the ordinary matching
// path, but cannot establish a remap for an unseen register or sampler.
static NativeRootLayout CompleteRootLayout(const native_shader::Program& program,
    size_t layout, UINT ranges, const std::array<UINT,2>& heaps) noexcept
{
    NativeRootLayout result;
    std::array<std::bitset<NativeRootLayout::maxDescriptors>,32> offsets{};
    std::bitset<256> samplerSlots;
    UINT samplerCount=0;
    for (UINT j=0;j<ranges;++j) {
        Words declaration{};
        if (!ReadPod(program.payload,layout+j*20ull,declaration)) return {};
        const auto [kind,offset,count,reg,user]=declaration;
        const UINT slot=user>>8, first=user&255;
        if (kind==5 || kind==6) continue; // Validated independently below.
        if (reg==UINT_MAX) return {};
        if (kind==4) {
            if (offset || count || first || slot>=samplerSlots.size() || samplerSlots.test(slot)) return {};
            samplerSlots.set(slot);
            samplerCount=(std::max)(samplerCount,slot+1);
            continue;
        }
        if (slot>=result.params.size()) return {};
        auto& param=result.params[slot];
        if (kind==0) {
            if (offset || !count || count>32 || param.firstUser!=UINT_MAX) return {};
            param.constantCount=count;
        } else if (kind==3) {
            const UINT index=offset/8;
            if (count!=1 || offset%8 || index>=offsets[slot].size() || offsets[slot].test(index) ||
                param.constantCount || (param.firstUser!=UINT_MAX && param.firstUser!=first)) return {};
            offsets[slot].set(index);
            param.descriptors=(std::max)(param.descriptors,index+1);
        } else return {};
        param.firstUser=first;
        result.count=(std::max)(result.count,slot+1);
    }
    if (!result.count || samplerSlots.count()!=samplerCount) return {};

    // COMPUTE_PGM_RSRC2.USER_SGPR bounds all arguments. The first user
    // register is shader-specific. Require an uninterrupted sequence of
    // table pointers and constant blocks followed by the implicit heaps.
    UINT config=0;
    if (!ReadPod(program.io,36,config)) return {};
    const UINT limit=(config>>1)&31;
    UINT cursor=result.params[0].firstUser;
    for (UINT slot=0;slot<result.count;++slot) {
        const auto& param=result.params[slot];
        if (cursor>=limit || param.firstUser!=cursor || offsets[slot].count()!=param.descriptors) return {};
        cursor+=param.descriptors ? 1u : param.constantCount;
    }
    for (size_t i=0;i<heaps.size();++i) {
        if (heaps[i]==UINT_MAX) continue;
        if (heaps[i]!=cursor++) return {};
        result.heapFlags|=i ? D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED
                            : D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    }
    if (cursor!=limit) return {};
    return result;
}

// The shader's user SGPR can move before s_load. Cross-check the physical
// address, declaration and reflection independently of the registered root.
bool ReadImageBindings(const native_shader::Program& program, Bytes psv, Bytes root,
                       ImageProgram& out)
{
    const auto p = program.payload;
    const auto r = program.record;
    UINT size = 0, count = 0, stride = 0, ranges = 0;
    uint64_t layout = 0, used = 0;
    if (!program.resources) return true;
    if (program.resources>ImageProgram::maxViews || !ReadPod(p,r+40,layout) || !ReadPod(p,r+48,used) ||
        !ReadPod(p,r+56,ranges) || !ranges) return false;
    if (psv.empty()) {
        // Only a single, direct raw UAV has an unambiguous binding without
        // reflection. Never infer a table layout or an alternate space.
        if (program.resources!=1 || out.group!=std::array<UINT,3>{1,1,1}) return false;
        count=1;
    } else if (!ReadPod(psv, 0, size) || size < 48 || size > psv.size()-4 || psv[28] != 5 ||
        !ReadPod(psv, 4ull+size, count) || count != program.resources ||
        !ReadPod(psv, 8ull+size, stride) || stride != 24 ||
        !ContainsRange(psv.size(), 12ull+size, count*24ull) ||
        ParseGuestComputePsv0ThreadGroupDimensions(psv) != out.group) return false;

    const size_t start = program.code.data() - p.data();
    const auto overlaps = [&](uint64_t off, uint64_t len) {
        return off < r+136 || (off < start+program.code.size() && off+len > start);
    };
    if (!ContainsRange(p.size(),layout,ranges*20ull) || !ContainsRange(p.size(),used,count*20ull) ||
        overlaps(layout, ranges*20ull) || overlaps(used, count*20ull) ||
        (layout < used+count*20ull && used < layout+ranges*20ull)) return false;
    namespace cache = translated_shader_cache;
    std::array<NativeTableRange,ImageProgram::maxViews> required{};
    std::bitset<256> samplerSlots;
    UINT numRequired=0;
    std::bitset<ImageProgram::maxViews> matched;
    std::bitset<32> occupied;
    for (UINT i=0; i<count; ++i) {
        Words b{};
        if (!ReadPod(p,used+i*20ull,b) || b[1]%8 ||
            b[1]/8>=NativeRootLayout::maxDescriptors || b[4]>>24) return false;
        const bool sampler=b[0]==0x401, constant=b[0]==2;
        const UINT user=(b[4]>>8)&255, slot=b[4]>>16;
        if (sampler && (samplerSlots.test(slot) || b[1] || b[3] || (b[4]&65535)!=4)) return false;
        if (constant && (b[1] || b[2]==UINT_MAX || b[3] || (b[4]&255)!=4)) return false;
        if (!sampler && user>=occupied.size()) return false;
        const UINT rootType=sampler ? 4u : constant ? 0u : 3u;
        UINT words=sampler ? 0u : 1u;
        bool found=false;
        for (UINT j=0;j<ranges;++j) {
            Words range{};
            if (!ReadPod(p,layout+j*20ull,range)) return false;
            if (range[0]!=rootType || range[1]!=b[1] || range[4]!=(b[4]>>8)) continue;
            if (found || range[3]!=b[2]) return false;
            // The used CBV record is four words even for an argument of
            // one DWORD. The layout and registered root must agree exactly.
            if (constant) {
                words=range[2];
                if (!words || words>occupied.size()-user) return false;
            } else if (range[2]!=words) return false;
            found=true;
        }
        if (!found) return false;
        View view{};
        view.table=static_cast<uint8_t>(slot);
        view.ordinal=static_cast<uint16_t>(b[1]/8);
        UINT access=0;
        bool resolved=false;
        if (psv.empty()) {
            if (b[0]!=0x303 || b[1] || b[2]==UINT_MAX || b[3]!=1 || (b[4]&255)!=4) return false;
            view.kind=Kind::BufferUav;
            view.stride=1;
            out.directRegister=b[2];
            required[numRequired++]={D3D12_DESCRIPTOR_RANGE_TYPE_UAV,0,b[2],slot};
            access=kShaderTableAccessBufferUav;
            resolved=true;
        }
        for (UINT j=0;!resolved && j<count;++j) {
            std::array<UINT,6> reflection{};
            if (!ReadPod(psv,12ull+size+j*24ull,reflection)) return false;
            const auto [type,space,lo,hi,shape,flags]=reflection;
            if (lo!=b[2] || hi!=lo || flags || matched.test(j)) continue;
            if (sampler) {
                if (type!=1 || shape!=14) continue;
                // FSSM has its own ordinals. PSV maps each declaration to
                // a unique (register, space) pair, independent of root order.
                for (const auto& binding:out.samplerBindings)
                    if (binding.reg==lo && binding.space==space) return false;
                samplerSlots.set(slot);
                out.samplerBindings.push_back({lo,space});
            } else {
                const UINT width=b[4]&255;
                const bool structured=b[3] && !(b[3]%4) &&
                    b[3]<=D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES && shape==12;
                const bool raw=b[3]==1 && shape==11;
                // As in LARP's buffer lowering, an unformatted DWORD load
                // reads bits, even when PSV declares a typed buffer. Keep
                // the element stride for address arithmetic and require a
                // RAW alias at Close. A FORMAT load requires a typed view.
                const bool dwordBuffer=type==3 && shape==10 && b[3]==4;
                D3D12_DESCRIPTOR_RANGE_TYPE rangeType;
                if ((constant || b[0]==0x302) && !b[3] && width==4 && type==2 && shape==13) {
                    view.kind=Kind::Constants;
                    rangeType=D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
                    access=kShaderTableAccessCbv;
                } else if (b[0]==0x300 && width==4 &&
                           ((type==5 && structured) || (type==4 && raw) || dwordBuffer)) {
                    view.kind=dwordBuffer ? Kind::DwordSrv : Kind::Structured;
                    view.stride=b[3];
                    rangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                    access=kShaderTableAccessBufferSrv;
                } else if (b[0]==0x303 && width==4 && ((type==8 && structured) || (type==7 && raw))) {
                    view.kind=Kind::BufferUav;
                    view.stride=b[3];
                    rangeType=D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                    access=kShaderTableAccessBufferUav;
                } else if (b[0]==0x303 && b[3]==4 && width==4 && type==6 && shape==10) {
                    view.kind=Kind::UintUav;
                    view.stride=4;
                    rangeType=D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                    access=kShaderTableAccessBufferUav;
                } else if (b[3]==4 && width==8 &&
                           ((b[0]==0x300 && type==3) || (b[0]==0x303 && type==6))) {
                    const bool srv=type==3;
                    for (const auto& image:imageShapes)
                        if (image.psv==shape) view.kind=srv ? image.srv : image.uav;
                    if (view.kind==Kind::None) continue;
                    rangeType=srv ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                    access=srv ? kShaderTableAccessTextureSrv : kShaderTableAccessTextureUav;
                } else continue;
                required[numRequired++]={rangeType,space,UINT_MAX,slot,
                                         constant ? lo : UINT_MAX,constant ? words : 0u,
                                         constant ? UINT_MAX : UINT(view.ordinal),lo};
            }
            matched.set(j);
            resolved=true;
        }
        if (!resolved) return false;
        if (sampler) continue;

        // A guest SGPR belongs to exactly one root argument. Host constants
        // are packed by argument, independent of the order in the signature.
        const auto kind=constant ? cache::kRootKindConstants : cache::kRootKindTable;
        bool exists=false;
        for (const auto& input : out.inputs) {
            if (input.slot==slot) {
                if (constant || input.rootKind!=kind || out.userRegisters[input.index]!=user) return false;
                exists=true;
            }
        }
        if (!exists) {
            for (UINT word=0;word<words;++word) {
                const UINT id=static_cast<UINT>(out.inputs.size());
                if (occupied.test(user+word) || id>=out.userRegisters.size()) return false;
                occupied.set(user+word);
                out.inputs.push_back({id,view.table,kind,0,word});
                out.userRegisters[id]=user+word;
            }
            if (!constant) out.spans.push_back({view.table,false,0,kShaderTableAccessClassified});
        }
        if (constant) continue;
        for (const auto& other : out.views)
            if (other.table==slot && other.ordinal==view.ordinal) return false;
        for (auto& span : out.spans) if (span.slot==slot) {
            span.accessFlags |= static_cast<uint8_t>(access);
            span.hasCbv |= access==kShaderTableAccessCbv;
            span.descriptors=(std::max)(span.descriptors,1u+view.ordinal);
        }
        out.flags|=access;
        out.views.push_back(view);
    }

    for (UINT j=0;j<ranges;++j) {
        Words range{};
        if (!ReadPod(p,layout+j*20ull,range)) return false;
        if (range[0]!=5 && range[0]!=6) continue;
        const UINT reg=range[4];
        if (range[1] || range[2]!=1 || range[3] || reg>=occupied.size() ||
            out.heapRegisters[range[0]-5]!=UINT_MAX || occupied.test(reg)) return false;
        occupied.set(reg);
        out.heapRegisters[range[0]-5]=reg;
    }

    const auto full=psv.empty() ? NativeRootLayout{} :
        CompleteRootLayout(program,layout,ranges,out.heapRegisters);
    // A complete table already proves every offset in the accessed prefix.
    // For partial layouts prove just the prefix before ordinary matching.
    if (!full.count) for (const auto& span : out.spans) {
        std::bitset<NativeRootLayout::maxDescriptors> declared;
        const auto input=std::find_if(out.inputs.begin(),out.inputs.end(),
                                      [&](const auto& u){return u.slot==span.slot;});
        if (input==out.inputs.end()) return false;
        const UINT key=out.userRegisters[input->index]+(UINT(span.slot)<<8);
        for (UINT j=0;j<ranges;++j) {
            Words range{};
            if (!ReadPod(p,layout+j*20ull,range)) return false;
            if (range[0]!=3 || range[4]!=key || range[1]>=span.descriptors*8) continue;
            if (range[1]%8 || range[2]!=1 || declared.test(range[1]/8)) return false;
            declared.set(range[1]/8);
        }
        if (declared.count()!=span.descriptors) return false;
    }
    return (out.flags & (kShaderTableAccessTextureUav|kShaderTableAccessBufferUav)) &&
           HasComputeTableRanges(root,{required.data(),numRequired},out.samplerBindings,full);
}
} // namespace pc_compat::compute_detail
