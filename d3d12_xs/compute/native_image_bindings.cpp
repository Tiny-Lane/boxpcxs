#include "native_image.h"

#include <algorithm>
#include <bitset>

namespace pc_compat::compute_detail {

using native_shader::Bytes;
using View = translated_shader_cache::NativeView;
using Kind = View::Kind;
using Words = std::array<UINT, 5>;

// A root SRV supplies a two-word address, not a table holding a four-word
// buffer descriptor. LARP's Source::Built resolves it by user-data identity.
// Check unused declarations too: no other parameter may own either word.
bool RawRootSrvLayout(Bytes layout, UINT slot, UINT first, UINT reg) noexcept
{
    if (first>=31) return false;
    bool found=false;
    for (size_t at=0;at<layout.size();at+=20) {
        std::array<UINT,5> entry{};
        if (!compute_detail::ReadPod(layout,at,entry)) return false;
        const auto [kind,offset,words,baseReg,user]=entry;
        const UINT start=user&255;
        if (kind==4) {
            // Immediate sampler slots have their own numbering and no SGPRs.
            if (offset || words || start) return false;
            continue;
        }
        if (start>=32 || !words || words>32-start) return false;
        if (kind==5 || kind==6) {
            if (offset || words!=1 || baseReg || user!=start) return false;
        } else {
            if (kind!=0 && kind!=1 && kind!=3) return false;
            if ((kind==0 && offset) || (kind==1 && (offset || words!=2)) ||
                (kind==3 && (offset%8 || words!=1))) return false;
            if ((user>>8)==slot) {
                if (found || kind!=1 || start!=first || baseReg!=reg) return false;
                found=true;
                continue;
            }
        }
        if (start<first+2 && first<start+words) return false;
    }
    return found;
}

// The compact console root ends in nine-byte static sampler records.
// Fields are the D3D12 filter, three address nibbles, comparison,
// anisotropy/border, three biased LOD values and a space/register key.
// Bias and maximum LOD use eighths with a bias of 24. Only the zero
// minimum form has a verified mapping to the four inline SQ words.
bool ReadCompactSampler(const uint8_t* p, translated_shader_cache::StaticSamplerSpec& spec) noexcept
{
    spec.filter=p[0]|(UINT(p[1])<<8);
    if ((spec.filter&~0x1d5u) || ((spec.filter&0x40) && (spec.filter&0x55)!=0x55)) return false;
    spec.address[0]=p[2]&15;
    spec.address[1]=p[2]>>4;
    spec.address[2]=p[3]&15;
    for (UINT address:spec.address)
        if (address<D3D12_TEXTURE_ADDRESS_MODE_WRAP || address>D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)
            return false;
    spec.comparison=p[3]>>4;
    spec.maxAnisotropy=p[4]&31;
    spec.border=p[4]>>5;
    if (!spec.comparison || spec.comparison>8 || !std::has_single_bit(spec.maxAnisotropy) ||
        spec.maxAnisotropy>16 || spec.border>2 || p[6]!=24 || p[7]<24) return false;
    spec.mipLodBias=(p[5]-24)/8.f;
    spec.minLod=0.f;
    spec.maxLod=(p[7]-24)/8.f;
    return spec.mipLodBias<=D3D12_MIP_LOD_BIAS_MAX;
}

// Graphics uses the embedded root. Compute treats its sampler records as
// candidates until the registered root independently proves a remap.
// All sampler ordinals must agree, including declarations absent from PSV.
bool ResolveCompactSamplers(Bytes container, UINT params, Bytes declarations,
                            std::span<const UINT> slots, std::span<NativeStaticSampler> bindings,
                            native_shader::Stage stage)
{
    const bool compute=stage==native_shader::Stage::Compute;
    Bytes priv;
    if (slots.size()!=bindings.size() || bindings.empty() ||
        (compute && !params) ||
        !translated_shader_cache::detail::FindDxbcChunk(container,"PRIV",priv,true) ||
        priv.size()<12 || priv.size()%4 || priv[0]!=0xdc || priv[1]!=0xe2 ||
        priv[2]!=params || priv[3]>(compute ? 0 : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) ||
        !priv[7]) return false;
    const UINT count=priv[7];
    std::array<UINT,256> regs{};
    std::bitset<256> seen;
    UINT heaps=0;
    for (size_t at=0;at<declarations.size();at+=20) {
        Words words{};
        if (!ReadPod(declarations,at,words)) return false;
        if (words[0]==5) heaps|=D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        if (words[0]==6) heaps|=D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
        if (words[0]!=4) continue;
        const UINT slot=words[4]>>8;
        if (slot>=count || seen[slot] || words[1] || words[2] || (words[4]&255) || words[3]>=64)
            return false;
        regs[slot]=words[3];
        seen.set(slot);
    }
    if (seen.count()!=count || (heaps>>8)!=priv[4]) return false;

    // The variable-length parameter section is followed by the table
    // and zero to three alignment bytes. Require a unique complete fit,
    // including every unused register and every reflected sampler space.
    const size_t bytes=9ull*count;
    size_t first=0;
    for (size_t pad=0;pad<4 && priv.size()>=12+bytes+pad;++pad) {
        if (pad && priv[priv.size()-pad]) break;
        const size_t start=priv.size()-pad-bytes;
        std::bitset<256> keys;
        for (UINT i=0;i<count;++i) {
            const auto* rec=priv.data()+start+i*9;
            translated_shader_cache::StaticSamplerSpec spec{};
            if ((rec[8]&63u)!=regs[i] || keys[rec[8]] || !ReadCompactSampler(rec,spec)) break;
            keys.set(rec[8]);
        }
        if (keys.count()!=count) continue;
        if (first) return false;
        first=start;
    }
    if (!first) return false;
    seen.reset();
    for (size_t i=0;i<bindings.size();++i) {
        if (slots[i]>=count || seen[slots[i]]) return false;
        seen.set(slots[i]);
        const auto* rec=priv.data()+first+slots[i]*9;
        if ((rec[8]&63u)!=bindings[i].reg || (UINT(rec[8])>>6)!=bindings[i].space) return false;
    }
    // Reuse exact descriptor matching in SelectSampler. Each physical
    // state still needs a real MIMG consumer, including comparison mode.
    for (size_t i=0;i<bindings.size();++i) {
        ReadCompactSampler(priv.data()+first+slots[i]*9,bindings[i].spec);
        bindings[i].inlineState=false;
    }
    return true;
}

// Build an independent physical contract before considering a different
// logical root. A partial declaration still supports the ordinary matching
// path, but cannot establish a remap for an unseen register or sampler.
NativeRootLayout CompleteRootLayout(Bytes declarations, Bytes container,
                                    UINT limit, const std::array<UINT,2>& heaps) noexcept
{
    NativeRootLayout result;
    if (!limit || limit>32 || declarations.size()%20) return {};
    std::array<std::bitset<NativeRootLayout::maxDescriptors>,32> offsets{};
    std::bitset<256> samplerSlots;
    UINT samplerCount=0;
    for (size_t at=0;at<declarations.size();at+=20) {
        Words declaration{};
        if (!ReadPod(declarations,at,declaration)) return {};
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
        } else if (kind==1) {
            if (offset || count!=2 || param.firstUser!=UINT_MAX) return {};
            param.rootSrv=true;
        } else if (kind==3) {
            const UINT index=offset/8;
            if (count!=1 || offset%8 || index>=offsets[slot].size() || offsets[slot].test(index) ||
                param.rootSrv || param.constantCount || (param.firstUser!=UINT_MAX && param.firstUser!=first)) return {};
            offsets[slot].set(index);
            param.descriptors=(std::max)(param.descriptors,index+1);
        } else return {};
        param.firstUser=first;
        result.count=(std::max)(result.count,slot+1);
    }
    if (!result.count || samplerSlots.count()!=samplerCount) return {};

    // Each stage supplies its own user SGPR limit and heap offsets within
    // that window. Require an uninterrupted sequence of
    // table pointers and constant blocks followed by the implicit heaps.
    UINT cursor=result.params[0].firstUser;
    for (UINT slot=0;slot<result.count;++slot) {
        const auto& param=result.params[slot];
        if (cursor>=limit || param.firstUser!=cursor || offsets[slot].count()!=param.descriptors) return {};
        cursor+=param.descriptors ? 1u : param.rootSrv ? 2u : param.constantCount;
    }
    for (size_t i=0;i<heaps.size();++i) {
        if (heaps[i]==UINT_MAX) continue;
        if (heaps[i]!=cursor++) return {};
        result.heapFlags|=i ? D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED
                            : D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    }
    if (cursor!=limit) return {};
    result.declarations=declarations;
    result.container=container;
    return result;
}

// The shader's user SGPR can move before s_load. Cross-check the physical
// address, declaration and reflection independently of the registered root.
bool ReadImageBindings(const native_shader::Program& program, Bytes psv, Bytes root,
                       ImageProgram& out, Bytes container, const ImageProgram* measured)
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
    std::array<UINT,ImageProgram::maxViews> samplerOrdinals{};
    std::bitset<256> samplerSlots;
    UINT numRequired=0;
    UINT viewIndex=0;
    std::bitset<ImageProgram::maxViews> unusedRanges;
    std::bitset<ImageProgram::maxViews> matched;
    std::bitset<32> occupied;
    for (UINT i=0; i<count; ++i) {
        Words b{};
        if (!ReadPod(p,used+i*20ull,b) || b[1]%8 ||
            b[1]/8>=NativeRootLayout::maxDescriptors || b[4]>>24) return false;
        const bool sampler=b[0]==0x401, constant=b[0]==2, rootSrv=b[0]==0x100;
        const UINT user=(b[4]>>8)&255, slot=b[4]>>16;
        if (sampler && (samplerSlots.test(slot) || b[1] || b[3] || (b[4]&65535)!=4)) return false;
        if (constant && (b[1] || b[2]==UINT_MAX || b[3] || (b[4]&255)!=4)) return false;
        if (!sampler && user>=occupied.size()) return false;
        if (rootSrv && (psv.empty() || b[1] || b[2]==UINT_MAX || b[3]!=1 || (b[4]&255)!=4 ||
            !RawRootSrvLayout(p.subspan(layout,20ull*ranges),slot,user,b[2]))) return false;
        const UINT rootType=sampler ? 4u : constant ? 0u : rootSrv ? 1u : 3u;
        UINT words=sampler ? 0u : rootSrv ? 2u : 1u;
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
            if (lo!=b[2] || hi!=lo || matched.test(j)) continue;
            // UsedByAtomic64 must agree with the guest feature flags and
            // the exact typed UAV. DeclareImage verifies the actual write.
            if (flags) {
                if (flags!=1 || b[0]!=0x303 || b[3]!=4 || (b[4]&255)!=8 || type!=6 || shape!=2)
                    continue;
                Bytes sfi;
                UINT64 features=0;
                constexpr UINT64 atomicFeatures=0x00408000u;
                if (!cache::detail::FindDxbcChunk(container,"SFI0",sfi) ||
                    !ReadPod(sfi,0,features) || (features&atomicFeatures)!=atomicFeatures) return false;
                view.atomic64=true;
            }
            if (sampler) {
                if (type!=1 || shape!=14) continue;
                // FSSM has its own ordinals. PSV maps each declaration to
                // a unique (register, space) pair, independent of root order.
                for (const auto& binding:out.samplerBindings)
                    if (binding.reg==lo && binding.space==space) return false;
                samplerSlots.set(slot);
                samplerOrdinals[out.samplerBindings.size()]=slot;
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
                if (rootSrv && type==4 && raw) {
                    view.kind=Kind::RootSrv;
                    view.stride=1;
                    rangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                    access=kShaderTableAccessBufferSrv;
                } else if ((constant || b[0]==0x302) && !b[3] && width==4 && type==2 && shape==13) {
                    view.kind=Kind::Constants;
                    rangeType=D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
                    access=kShaderTableAccessCbv;
                } else if (b[0]==0x300 && width==4 && b[3]==4 && type==4 && shape==16) {
                    // PSV identifies a raytracing structure. FSSM counts
                    // DWORDs but the software traversal reads byte offsets.
                    // An ordinary buffer load cannot consume this binding.
                    view.kind=Kind::Bvh;
                    view.stride=1;
                    view.bytes=64;
                    rangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                    access=kShaderTableAccessBufferSrv;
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
                                         constant || rootSrv ? UINT_MAX : UINT(view.ordinal),lo,rootSrv};
            }
            matched.set(j);
            resolved=true;
        }
        if (!resolved) return false;
        if (sampler) continue;

        // Rebuild table spans, flags and host input indices in one pass.
        // FSSM offsets and guest SGPR numbers always retain their values.
        // Keep every entry in required[] until PRIV has verified it.
        if (measured && !constant && measured->unusedViews[viewIndex++]) {
            if ((b[0]!=0x300 && b[0]!=0x302) || !numRequired) return false;
            unusedRanges.set(numRequired-1);
            continue;
        }

        // A guest SGPR belongs to exactly one root argument. Host constants
        // are packed by argument, independent of the order in the signature.
        const auto kind=constant ? cache::kRootKindConstants :
                        rootSrv ? cache::kRootKindOther : cache::kRootKindTable;
        bool exists=false;
        for (const auto& input : out.inputs) {
            if (input.slot==slot) {
                if (constant || rootSrv || input.rootKind!=kind || out.userRegisters[input.index]!=user) return false;
                exists=true;
            }
        }
        if (!exists) {
            for (UINT word=0;word<words;++word) {
                const UINT id=static_cast<UINT>(out.inputs.size());
                if (occupied.test(user+word) || id>=out.userRegisters.size()) return false;
                occupied.set(user+word);
                // Both guest SGPRs name this SRV. The only host DWORD is the
                // bias from the aligned, bounded raw view to the title VA.
                if (rootSrv && word) continue;
                out.inputs.push_back({id,view.table,kind,rootSrv ? cache::kUserViewBias : 0u,word});
                out.userRegisters[id]=user+word;
            }
            if (!constant && !rootSrv) out.spans.push_back({view.table,false,0,kShaderTableAccessClassified});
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

    UINT config=0;
    const auto full=psv.empty() || !ReadPod(program.io,36,config) ? NativeRootLayout{} :
        CompleteRootLayout(p.subspan(layout,ranges*20ull),container,(config>>1)&31,out.heapRegisters);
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
    // No static UAV in PSV requires independent proof of heap indexing
    // below. Run must lower either a direct store or a checked image read.
    if (!(out.flags & (kShaderTableAccessTextureUav|kShaderTableAccessBufferUav)) &&
        !(full.heapFlags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)) return false;
    std::vector<NativeStaticSampler> compact;
    if (full.count && !out.samplerBindings.empty()) {
        compact=out.samplerBindings;
        if (!ResolveCompactSamplers(container,full.count,p.subspan(layout,ranges*20ull),
                                    {samplerOrdinals.data(),compact.size()},compact,
                                    native_shader::Stage::Compute)) compact.clear();
    }
    if (measured) {
        if (unusedRanges.none() || unusedRanges.count()!=measured->unusedViews.count() ||
            measured->samplerBindings.size()!=out.samplerBindings.size() ||
            !HasCompleteImageDictionary(root,full,{required.data(),numRequired},
                                        measured->samplerBindings,compact)) return false;
        // Recheck the reduced signature independently. A removed resource
        // cannot be the only witness for a shifted table or sampler.
        UINT kept=0;
        for (UINT i=0;i<numRequired;++i)
            if (!unusedRanges[i]) required[kept++]=required[i];
        numRequired=kept;
        kept=0;
        for (size_t i=0;i<compact.size();++i) {
            if (!measured->samplerBindings[i].referenced) continue;
            out.samplerBindings[kept]=out.samplerBindings[i];
            compact[kept++]=compact[i];
        }
        out.samplerBindings.resize(kept);
        compact.resize(kept);
    }
    // Only the complete original PSV/FSSM table can request a proof by
    // typed buffer usage. RAW aliases and cropped tables cannot attest it.
    const bool typed=!measured && out.samplerBindings.empty() && out.spans.size()==1 &&
        std::all_of(out.views.begin(),out.views.end(),[](const auto& v) {
            return v.stride==4 && (v.kind==Kind::DwordSrv || v.kind==Kind::UintUav);
        });
    return HasComputeTableRanges(root,{required.data(),numRequired},out.samplerBindings,full,compact,
                                 typed ? &out.requireTypedStores : nullptr);
}
} // namespace pc_compat::compute_detail
