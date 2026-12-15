#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

// GFX10 supplies S,T in [1,2] and a face number. Undo the division by
// the major axis in face order +X,-X,+Y,-Y,+Z,-Z before sampling.
void AppendCubeHelper(const ImageProgram& program, std::string& source)
{
    if (program.directTextureRead ||
        std::any_of(program.views.begin(),program.views.end(),[](const auto& v){return v.kind==Kind::TextureCube;}))
        source+="float3 cubeDirection(float3 stf){float2 uv=stf.xy*2.0f-3.0f;"
            "float u=uv.x,v=uv.y;uint f=uint(stf.z);"
            "return f==1?float3(-1,-v,u):f==2?float3(u,1,v):f==3?float3(u,-1,-v):"
            "f==4?float3(u,-v,1):f==5?float3(-u,-v,-1):float3(1,-v,-u);}\n";
}

// Only proven descriptor fields are available as scalar data.
// In particular, slot selectors, addresses, format and tiling are never
// observable as numbers. Check the live word, not its seven neighbours:
// guest code may reuse a dead SGPR before extracting another field.
std::string Emitter::DimensionWord(UINT src, UINT needed)
{
    const int tag=state.s[src];
    // A direct descriptor's NUM_RECORDS is a complete scalar word.
    // Resolve its type from the live heap, never from an SGPR address.
    // Only compute currently binds a general register fault UAV.
    if (src%4==2 && tag==HeapWord(src-2,2,false) && !graphicsStage) {
        if (!state.descriptorDefined[src] || !out.directBufferRead ||
            out.directRegister!=UINT_MAX || !DirectDescriptor(src-2)) return {};
        out.directBufferCount=out.registerFaults=true;
        return "measureBuffer(heapOffset["+to_string(src/4)+"])";
    }
    const bool heap=tag==static_cast<int>(HeapTexture+src);
    if (!state.descriptorDefined[src] || (!heap && (tag<0 || tag>=HeapBuffer))) return {};
    const UINT word=heap ? src%4 : UINT(tag)%8;
    UINT index=UINT(tag)/8;
    // The table binding proves a byte-address SRV or UAV and its logical
    // stride. Neither an unbounded root SRV nor a direct heap tag does.
    if (!heap && word==2 && index<out.views.size()) {
        // NUM_RECORDS is measured on the RAW twin when a typed access
        // specialized the primary entry first.
        UINT structured=index;
        if (out.views[index].kind==Kind::UintSrv)
            for (UINT i=0;i<out.views.size();++i)
                if (out.views[i].kind==Kind::Structured &&
                    out.views[i].table==out.views[index].table &&
                    out.views[i].ordinal==out.views[index].ordinal) structured=i;
        const auto type=out.views[structured].kind;
        if (type==Kind::Structured || type==Kind::BufferUav) {
            if (!out.views[structured].stride || !UseView(structured,type)) return {};
            RequireIdentity(src,1);
            measured.set(structured);
            return "records"+to_string(structured);
        }
    }
    constexpr UINT known[]{0,0xc0000000u,0x3fffffffu,0x000ff000u,0x0000ffffu,0,0,0};
    if (!known[word] || (needed&~known[word])) return {};
    if (heap) {
        // The direct heap load snapshots the index and its dimensions
        // together. Require the same heap selection at every loop edge.
        if (state.s[src-word]!=static_cast<int>(HeapTexture+src-word)) return {};
        RequireIdentity(src-word,4);
        // SMEM can consume just the width or height, with no later MIMG
        // to supply DIM. Measure the actual typed view in that case too.
        if (!graphicsStage)
            for (const auto& shape:imageShapes) out.directTextureLoadMask|=1u<<shape.dim;
        return S(src);
    }
    if (index>=out.views.size()) return {};
    const auto type=out.views[index].kind;
    if (type==Kind::None || (word==4 && type==Kind::TextureCube) ||
        std::none_of(imageShapes.begin(),imageShapes.end(),[&](const auto& shape) {
            return type==shape.srv || type==shape.uav;
        }) || !UseView(index,type)) return {};
    RequireIdentity(src,1);
    measured.set(index);
    const auto name="extent"+to_string(index);
    // All dimensions here are view-relative and already decremented.
    if (word==1) return "("+name+".x<<30)";
    if (word==2) return "(("+name+".x>>2)|("+name+".y<<14))";
    if (word==3) return "("+name+".w<<16)";
    return name+".z";
}

void Emitter::DeclareRecordCount(UINT index, std::string& declarations) const
{
    if (!measured[index]) return;
    // MatchesNativeViews checks the RAW start, stride and divisibility.
    // ByteAddressBuffer measures the visible view, not its allocation.
    const auto id=to_string(index), count="records"+id;
    declarations+="uint "+count+";r"+id+".GetDimensions("+count+");\n";
    if (out.views[index].stride>1) declarations+=count+"/="+Bits(out.views[index].stride)+";\n";
}

// Infer the resource type after all accesses have been seen. An image
// load can feed a packed integer store through the same UAV. Keeping its
// register value as bits lets the final handle serve both operations.
bool Emitter::DeclareImage(UINT index, const std::string& handle, std::string& declarations)
{
    const auto& view=out.views[index];
    const auto type=view.kind;
    const auto shape=std::find_if(imageShapes.begin(),imageShapes.end(),[&](const auto& s) {
        return type==s.srv || type==s.uav;
    });
    if (type==Kind::None || shape==imageShapes.end()) return false;
    const auto id=to_string(index);
    const bool srv=type==shape->srv;
    const std::string texture=shape->texture;
    const std::string position=shape->coords==1 ? "uint" : "uint"+to_string(shape->coords);
    if (view.scalarUintUav && (srv || view.uint4 || view.alternateUav ||
        wideReads[index] || halfAccess[index])) return false;
    // A flagged view permits an XY read of the same 64-bit texel before
    // the interlock. Ordinary stores and DWORD atomics cannot set this bit.
    if (view.atomic64 && (type!=Kind::Surface || view.uint4 || view.scalarUintUav ||
        view.alternateUav || !imageWrites[index])) return false;
    const auto primary=(srv ? "" : "RW")+texture+
        (view.atomic64 ? "<uint64_t>" : view.scalarUintUav ? "<uint>" : view.uint4 ? "<uint4>" : "<float4>");
    const auto select="[branch]if((viewMask"+to_string(index/32)+"&"+Bits(1u<<(index%32))+")!=0u)";
    const auto access=[&](const std::string& main, const std::string& scalar) {
        if (view.scalarUintUav) return primary+" t="+handle+";"+scalar;
        const auto normal=primary+" t="+handle+";"+main;
        if (!view.alternateUav) return normal;
        // Never instantiate an incompatible descriptor on the other arm.
        return select+"{RW"+texture+"<uint> t="+handle+";"+scalar+"}else{"+normal+"}";
    };
    // Graphics resources already have a global register declaration.
    // Compute also needs a typed lvalue for Interlocked operations.
    if ((srv || view.scalarUintUav || view.atomic64) && !graphicsStage)
        declarations+=primary+" r"+id+"="+handle+";\n";
    if (imageReads[index] && !view.atomic64) {
        // Scalar UINT is selected only for an X-only read, so the other
        // three words are unreachable in the consuming DMASK.
        out.source+="uint4 readView"+id+"("+position+" p){"+
            access("return asuint(t.Load(p));","return uint4(t.Load(p),0u,0u,0u);")+"}\n";
    }
    if (imageWrites[index] && !view.atomic64) {
        out.source+="void writeView"+id+"("+position+" p,uint4 x){"+
            access(view.uint4 ? "t[p]=x;" : "t[p]=asfloat(x);","t[p]=x.x;")+"}\n";
    }
    if (measured[index]) {
        // Declare one measurement per view read as numeric data. A UAV
        // exposes a single mip and omits both LOD parameters.
        std::string get=".GetDimensions(";
        get+=srv ? "0u,w" : "w";
        if (shape->coords>=2) get+=",h";
        if (shape->coords==3 && type!=Kind::TextureCube) get+=",d";
        if (srv) get+=",n";
        get+=");";
        const auto name="extent"+id;
        declarations+="uint4 "+name+";{uint w,h=1u,d=1u,n=1u;"+
            (srv ? "r"+id+get : access("t"+get,"t"+get))+
            name+"=max(uint4(w,h,d,n),1u)-1u;}\n";
    }
    return true;
}

// SQ_IMG_SAMP carries a comparison function even on ordinary samples.
// The operation decides whether the four words name a comparison sampler.
static bool SelectSampler(ImageProgram& out, const std::array<UINT,4>& words,
                          bool compare, bool gatherLz, UINT& slot)
{
    if (out.samplerBindings.empty()) return false;
    const auto [a,lod,f,border]=words;
    const UINT mag=(f>>20)&3, minFilter=(f>>22)&3, mip=(f>>26)&3;
    const UINT aniso=(a>>9)&7, reduction=(a>>29)&3;
    // Reject reserved fields and custom border tables. The descriptor
    // describes fixed-point LODs and a signed 14-bit bias, all in 1/256.
    if (mip==3 || aniso>4 || reduction==3 || (compare && reduction) ||
        (a&~0x60007fffu) || lod>>24 || (f&~0x1cf03fffu) ||
        (border&0x3fffffff) || (border>>30)>2) return false;
    translated_shader_cache::StaticSamplerSpec decoded{};
    constexpr UINT address[]{1,2,3,5,0,0,4,0};
    for (UINT i=0;i<3;++i) {
        decoded.address[i]=address[(a>>(3*i))&7];
        if (!decoded.address[i]) return false;
    }
    const UINT mode=compare ? 1u : reduction ? reduction+1 : 0u;
    decoded.filter=(mode<<7) | (mag>=2 || minFilter>=2 ? 0x55u :
                                (minFilter<<4)|(mag<<2)|UINT(mip==2));
    decoded.comparison=((a>>12)&7)+1;
    decoded.maxAnisotropy=1u<<aniso;
    decoded.minLod=mip ? (lod&4095)/256.f : 0.f;
    decoded.maxLod=mip ? ((lod>>12)&4095)/256.f : 0.f;
    decoded.mipLodBias=(int((f&0x3fff)^0x2000)-0x2000)/256.f;
    decoded.border=border>>30;
    if (decoded.minLod>decoded.maxLod || decoded.mipLodBias<D3D12_MIP_LOD_BIAS_MIN ||
        decoded.mipLodBias>D3D12_MIP_LOD_BIAS_MAX) return false;

    using Spec=translated_shader_cache::StaticSamplerSpec;
    const auto exact=[&](const Spec& spec) {
        return decoded.filter==spec.filter && decoded.mipLodBias==spec.mipLodBias &&
               decoded.minLod==spec.minLod && decoded.maxLod==spec.maxLod &&
               decoded.maxAnisotropy==spec.maxAnisotropy && decoded.border==spec.border &&
               (!compare || decoded.comparison==spec.comparison) &&
               std::equal(std::begin(decoded.address),std::end(decoded.address),spec.address);
    };
    // A previous GATHER4_LZ may have used a root sampler with different
    // inactive fields. Never carry that proof into a filtered sample.
    for (slot=0;slot<out.samplerWords.size();++slot) {
        const auto& spec=out.samplers[slot];
        if (out.samplerWords[slot]==words && ((spec.filter&0x180)==0x80)==compare &&
            (gatherLz || exact(spec))) return true;
    }
    if (slot>=64) return false;
    const Spec* matched=nullptr;
    if (out.samplerBindings.front().inlineState) {
        // Only a proven physical remap can admit an inline-only key.
        // Consume one reflection entry per distinct state in use order.
        if (slot>=out.samplerBindings.size() ||
            std::any_of(out.samplerBindings.begin(),out.samplerBindings.end(),
                        [](const auto& b){return !b.inlineState;})) return false;
        out.samplerBindings[slot].referenced=true;
        matched=&decoded;
    } else {
        // Keep exact root checks, including aliases, for ordinary layouts.
        for (auto& binding:out.samplerBindings) {
            if (binding.inlineState) return false;
            const auto& spec=binding.spec;
            if (!exact(spec)) continue;
            binding.referenced=true;
            if (!matched) matched=&spec;
        }
        // A level-zero 2D footprint returns four unfiltered taps. Array
        // slices are indices, so neither form addresses W. The compiler
        // can materialize a point sampler with WRAP in the unused field.
        // Keep the actual root descriptor and require a unique candidate,
        // matching every active field. Comparison and reduction are distinct.
        if (!matched && gatherLz && decoded.filter==D3D12_FILTER_MIN_MAG_MIP_POINT &&
            decoded.maxAnisotropy==1 && decoded.minLod==0 && decoded.mipLodBias==0) {
            NativeStaticSampler *candidate=nullptr, *point=nullptr;
            bool ambiguous=false;
            for (auto& binding:out.samplerBindings) {
                const auto& spec=binding.spec;
                if ((spec.filter&~0x55u) || ((spec.filter&0x40) && spec.filter!=D3D12_FILTER_ANISOTROPIC) ||
                    !std::has_single_bit(spec.maxAnisotropy) || spec.maxAnisotropy>16 ||
                    spec.address[2]<D3D12_TEXTURE_ADDRESS_MODE_WRAP ||
                    spec.address[2]>D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE ||
                    (decoded.address[2]!=D3D12_TEXTURE_ADDRESS_MODE_WRAP && decoded.address[2]!=spec.address[2]) ||
                    decoded.address[0]!=spec.address[0] || decoded.address[1]!=spec.address[1] ||
                    decoded.border!=spec.border || decoded.mipLodBias!=spec.mipLodBias ||
                    decoded.minLod!=spec.minLod || decoded.maxLod!=spec.maxLod) continue;
                // A validated PRIV record can distinguish two otherwise
                // equivalent footprints. Require its full address tuple:
                // do not combine a missing W and an ambiguous filter.
                if (binding.compactPoint && decoded.address[2]==spec.address[2]) {
                    if (point) return false;
                    point=&binding;
                }
                ambiguous|=candidate!=nullptr;
                candidate=&binding;
            }
            if (ambiguous) candidate=point;
            if (candidate) {
                candidate->referenced=true;
                matched=&candidate->spec;
            }
        }
    }
    if (!matched) return false;
    out.samplerWords.push_back(words);
    out.samplers.push_back(*matched);
    return true;
}

// Desktop Gather has no explicit LOD. Reconstruct the four taps in the
// selected mip's texel grid. Dimensions are relative to the leased SRV,
// including views whose first visible mip is not the resource's mip 0.
static std::string MipGather(const std::string& texture, const std::string& xy,
                             const std::string& level, const std::string& offset, UINT channel,
                             const translated_shader_cache::StaticSamplerSpec& spec, std::string& body)
{
    // GetDimensions at level 0 supplies the mip count and the base extent.
    // Clip to the sampler range, round to nearest even, then clip to the
    // visible mip count. A non-power-of-two mip chain rounds extents down.
    body+="uint gw,gh,gn;"+texture+".GetDimensions(0u,gw,gh,gn);"
          "uint gm=min(max(gn,1u)-1u,uint(round(clamp(asfloat("+level+"),0.0f,asfloat("+
          to_string(std::bit_cast<UINT>(spec.maxLod))+"u)))));"
          "float2 extent=float2(max(uint2(gw,gh)>>gm,1u));"
          "float2 p0=floor("+xy+"*extent-0.5f)+"+offset+",p1=p0+1.0f;"
          "int2 g0=int2(clamp(p0,0.0f,extent-1.0f)),g1=int2(clamp(p1,0.0f,extent-1.0f));\n";
    const bool borderX=spec.address[0]==D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    const bool borderY=spec.address[1]==D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    const bool white=spec.border==D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE ||
        (spec.border==D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK && channel==3);
    const auto tap=[&](UINT x, UINT y) {
        // Clamp the actual load in either mode. Border substitution must
        // be per tap: a footprint can straddle the edge in just one axis.
        std::string outside;
        if (borderX) outside="p"+to_string(x)+".x<0||p"+to_string(x)+".x>=extent.x";
        if (borderX && borderY) outside+="||";
        if (borderY) outside+="p"+to_string(y)+".y<0||p"+to_string(y)+".y>=extent.y";
        const auto value=texture+".Load(int3(g"+to_string(x)+".x,g"+to_string(y)+".y,gm))["+
                         to_string(channel)+"]";
        return outside.empty() ? value : "("+outside+"?"+(white ? "1.0f:" : "0.0f:")+value+")";
    };
    return "float4("+tap(0,1)+","+tap(1,1)+","+tap(1,0)+","+tap(0,0)+")";
}

// A 3D gradient pair plus XYZ and a LOD clamp takes ten addresses.
// BVH tests take eleven or twelve. NSA keeps the first VGPR in VADDR
// and packs the rest low byte first.
struct ImageAddress {
    UINT first, nsa;
    std::array<UINT,3> extra{};

    ImageAddress(Emitter& e, UINT op, UINT coord) : first(coord), nsa((op>>1)&3)
    {
        for (UINT i=0;i<nsa;++i) extra[i]=e.Next();
    }

    bool Valid(UINT count) const
    {
        if (!nsa) return first+count<=256;
        // Do not eat an instruction as an extra address word, or accept
        // a nonzero padding byte as part of a shorter operand list.
        if (count<2 || count>12 || nsa!=(count+2)/4) return false;
        const UINT tail=(count-1)%4;
        return !tail || !(extra[nsa-1]>>(8*tail));
    }
    UINT Source(UINT i) const
    {
        if (!nsa || !i) return 256+first+i;
        return 256+((extra[(i-1)/4]>>(8*((i-1)%4)))&255);
    }
};

// Convert after DMASK compaction. D16 pairs consecutive returned
// components in one VGPR and leaves an unpaired high half zero.
static UINT ImageWords(UINT mask, bool d16)
{
    const UINT channels=std::popcount(mask);
    return d16 ? (channels+1)/2 : channels;
}

static void PublishImage(Emitter& e, UINT dst, UINT mask, bool d16, const std::string& name)
{
    const UINT width=ImageWords(mask,d16);
    const auto swizzle=Emitter::SwizzleMask(mask);
    if (!d16) {
        e.PublishLoad(dst,width,name+"."+swizzle);
        return;
    }
    const auto half=[&](size_t i) {
        return "halfNearestEven("+name+"."+swizzle[i]+")";
    };
    const auto pair=[&](size_t i) {
        return i+1<swizzle.size() ? "("+half(i)+"|("+half(i+1)+"<<16))" : half(i);
    };
    e.PublishLoad(dst,width,width==1 ? pair(0) : "uint2("+pair(0)+","+pair(2)+")");
}

// Never construct a handle for an incompatible slot, including a cube
// viewed as an array. SMEM snapshots the byte offset before any later SGPR
// overwrite. A failed dimension, alignment or range check leaves zero.
static std::string DirectRead(const ImageShape& shape, const std::string& offset,
                              const std::string& result, const std::string& expression,
                              bool checked=false, const std::string& prefix={})
{
    const auto tag=checked ? "imageTag" : "textureTag("+offset+")";
    return "[branch]if("+tag+"=="+Emitter::Bits(shape.heapTag)+"){"+
        shape.texture+"<float4> directImage=ResourceDescriptorHeap[NonUniformResourceIndex("+
        offset+">>5)];"+prefix+result+"=asuint("+expression+");}\n";
}

// Only compute has a general fault UAV. A rejected numeric class must
// neither instantiate a resource handle nor publish a guest destination.
static bool BeginImageCheck(Emitter& e, const ImageShape& shape, const std::string& offset,
                            bool floatOnly)
{
    if (!e.out.directTextureRead || e.out.directRegister!=UINT_MAX) return false;
    e.out.directTextureLoadMask|=1u<<shape.dim;
    e.out.registerFaults=true;
    if (e.masked) e.body+="if(active)";
    e.body+="{uint imageTag;[branch]if(checkImage("+offset+","+Emitter::Bits(shape.heapTag)+
            (floatOnly ? ",true" : ",false")+",imageTag,jump)){";
    e.checkedImageRead=true;
    return true;
}

// All predecessors must supply a complete, retired tuple. A joined tag
// alone cannot prove a loop-carried choice set, so require a fresh tuple
// on every path inside the loop. Use the same proof for reads and writes.
static ViewSet TableImages(Emitter& e, UINT base)
{
    const auto choices=e.state.ImageChoices(base);
    if (choices.none()) return {};
    for (UINT i=base;i<base+8;++i) if (e.state.pendingScalar[i]) return {};
    if (e.state.s[base]!=JoinedImage) e.RequireIdentity(base,8);
    else for (const auto& loop:e.loops)
        for (UINT i=base;i<base+8;++i) if (e.state.descriptorDefined[i]<=loop.header) return {};
    return choices;
}

// Branch around the actual operation, never merge resource handles.
// The alternatives are exhaustive by State::Merge, so the final arm
// always reads a proven view. Publish one VMEM result at the join.
template<class Read>
static void JoinedRead(Emitter& e, UINT base, const ViewSet& choices,
                       const std::string& result, const Read& read)
{
    e.body+="uint4 "+result+";\n";
    size_t remaining=choices.count();
    for (UINT i=0;i<choices.size() && remaining;++i) {
        if (!choices[i]) continue;
        if (--remaining) e.body+="[branch]if("+e.S(base)+"=="+e.Bits(i)+")";
        e.body+="{"+result+"="+read(i)+";}";
        e.body+=remaining ? "else " : "\n";
    }
}

// A folded descriptor field must have a single value on every intervening
// backedge. If its definition predates all open headers, CloseLoop has
// already validated its passage through each preceding sibling.
static bool DescriptorLiteral(Emitter& e, UINT i)
{
    if (e.state.s[i]==Zero || e.state.s[i]==Immediate) return true;
    if (e.state.s[i]!=LoopInput) return false;
    const UINT headers=e.state.literalHeaders[i];
    if (headers>>e.loops.size()) return false;
    for (size_t depth=0;depth<e.loops.size();++depth) {
        if (!(headers&(1u<<depth))) continue;
        auto& loop=e.loops[depth];
        if (loop.initial[i]!=LoopInput || loop.literals[i]!=e.state.literals[i]) return false;
        loop.required.set(i);
    }
    return true;
}

bool Emitter::SampleImage(UINT op, UINT arg, const ImageShape& shape,
                          const std::bitset<256>* quadInputs)
{
    const UINT coord=arg&255, dst=(arg>>8)&255, base=((arg>>16)&31)*4, ss=((arg>>21)&31)*4;
    const UINT channel=(op>>8)&15, raw=op&~0x00000f3eu;
    // CL follows its base opcode, including B (0x25) -> B_CL (0x26).
    // It adds a minimum mip operand without changing the derivative mode.
    const bool lodClamp=raw==0xf0840000 || raw==0xf08c0000 || raw==0xf0980000 || raw==0xf0a40000;
    const UINT opcode=lodClamp ? raw-0x40000u : raw;
    const bool implicit=opcode==0xf0800000, query=opcode==0xf1800000;
    const bool bias=opcode==0xf0940000, compareImplicit=opcode==0xf0a00000;
    const bool quadSample=implicit || bias;
    const bool compare=opcode==0xf0bc0000 || compareImplicit;
    const bool gradient=opcode==0xf0880000;
    const bool zeroLod=opcode==0xf09c0000, explicitGather=(opcode&~0x00400000u)==0xf1100000;
    const bool gather=explicitGather || (opcode&~0x00400000u)==0xf11c0000;
    const bool packed=(arg&0x40000000)!=0, d16=(arg>>31)!=0;
    const bool array=shape.srv==Kind::Texture2DArray, flat=shape.srv==Kind::Texture2D;
    const bool cube=shape.srv==Kind::TextureCube;
    const bool direct=base<106 && state.s[base]==HeapWord(base,0,true);
    const bool joined=base<106 && state.s[base]==JoinedImage;
    ViewSet choices;
    // Gather selects one component of four taps. Comparison only reads
    // the first component, with an extra reference VGPR before the UVs.
    const UINT result=gather ? 15u : channel;
    UINT index=0;
    // Only a PS can obtain rasterizer derivatives. The separate compute
    // quad path cannot be used for VS/MS. Gather here always names a mip.
    if ((!implicit && !query && !bias && !compare && !gradient && !zeroLod && !gather && opcode!=0xf0900000) ||
        ((query || compareImplicit || (quadSample && graphicsStage)) && !pixelShader) ||
        (query && ((channel&~3u) || d16 || cube)) ||
        (arg&0x3c000000) || !channel || dst+ImageWords(result,d16)>256 ||
        (quadSample && threads%4) || (compare && ((!flat && !array) || channel!=1)) ||
        (gather && !flat && (!array || explicitGather)) ||
        (packed && !query && ((!flat && !array && !cube) || compare || explicitGather)) ||
        (quadInputs && (!pixelShader || compareImplicit)) ||
        ss>102) return false;
    if (direct) {
        // Validate all eight words, including any clobber after SMEM.
        // The checks above already restrict an explicit gather to a flat
        // Texture2D, and the gather branch below requires one channel,
        // a static sampler and CLAMP/BORDER addressing. Reuse that
        // contract with the heap handle instead of the table handle.
        if (!HeapImage(base)) return false;
    } else if (joined) {
        // A joined handle may vary across a quad. Form color gradients
        // once, before choosing the receiver. Comparison and LOD queries
        // cannot use this path because they still need host derivatives.
        if (!quadSample && !zeroLod && opcode!=0xf0900000 && !gradient && opcode!=0xf0bc0000)
            return false;
        choices=TableImages(*this,base);
        if (choices.none()) return false;
        for (UINT i=0;i<choices.size();++i)
            if (choices[i] && !UseView(i,shape.srv)) return false;
    } else if (!Descriptor(base,8,shape.srv,index)) return false;
    const bool dynamicSampler=state.s[ss]==DynamicSampler;
    // The new selector paths cannot rely on parked waves or a
    // partially active compute quad for their spatial coordinates.
    if ((joined || dynamicSampler) && quadSample && !pixelShader &&
        (masked || guarded || earlyExit)) return false;
    const bool rootSampler=state.s[ss]>=RootSampler && state.s[ss]<DynamicSampler;
    const bool joinedSampler=state.s[ss]==JoinedSampler;
    const bool heapSampler=dynamicSampler || rootSampler || joinedSampler ||
        (state.s[ss]>=HeapSampler && state.s[ss]<RootWord);
    // GET_LOD has no explicit-gradient form. A partial quad can evaluate
    // the query before EXEC only with a static SRV and sampler. Descriptor
    // and SelectSampler still validate every word and the root contract.
    const bool quadQuery=query && quadInputs;
    if (quadQuery && (direct || joined || heapSampler)) return false;
    if (heapSampler && (explicitGather || (state.s[ss]-HeapSampler)%4)) return false;
    // All four words must name the same live slot or prove an inline
    // state on every path. Mixed or partly overwritten tuples are invalid.
    for (UINT i=ss;i<ss+4;++i) {
        if (state.pendingScalar[i]) return false;
        if (heapSampler) {
            if (state.s[i]!=state.s[ss]+int(i-ss)) return false;
            continue;
        }
        if (!DescriptorLiteral(*this,i)) return false;
    }
    UINT slot=0;
    std::string samplerIndex;
    if (heapSampler) {
        // Close validates every possible sampler against this instruction,
        // even when the current dispatch only executes one of the edges.
        const auto requireSlot=[&](UINT candidate, UINT root=UINT_MAX, UINT word=0) {
            auto& slots=out.directSamplerSlots;
            const auto it=std::find_if(slots.begin(),slots.end(),[&](const auto& use){
                return use.slot==candidate && use.root==root && use.dword==word;
            });
            if (it==slots.end()) slots.push_back({candidate,compare,gather,root,word});
            else {
                if (it->comparison!=compare) return false;
                it->gather|=gather;
            }
            return true;
        };
        if (dynamicSampler) {
            if ((graphicsStage && !pixelShader) || query || compareImplicit ||
                out.directRegister!=UINT_MAX) return false;
            RequireIdentity(ss,4);
            out.dynamicSampler=out.registerFaults=true;
            samplerIndex="NonUniformResourceIndex("+S(ss)+">>4)";
        } else if (joinedSampler) {
            // Joined tags alone cannot prove the same alternatives at a
            // backedge. Require all four words to be reloaded in the loop.
            for (const auto& loop:loops)
                for (UINT i=ss;i<ss+4;++i) if (state.descriptorDefined[i]<=loop.header) return false;
            const auto candidates=state.SamplerChoices(ss);
            if (candidates.none()) return false;
            for (UINT i=0;i<candidates.size();++i)
                if (candidates[i] && !requireSlot(i)) return false;
            samplerIndex="NonUniformResourceIndex("+S(ss)+")";
        } else {
            RequireIdentity(ss,4);
            if (rootSampler) {
                const auto key=UINT(state.s[ss]-RootSampler)/4;
                const UINT root=key/32, word=key%32;
                if (!requireSlot(0,root,word)) return false;
                samplerIndex="root"+to_string(root)+"_"+to_string(word);
            } else {
                slot=UINT(state.s[ss]-HeapSampler)/4;
                if (!requireSlot(slot)) return false;
                samplerIndex=Bits(slot);
            }
        }
    } else if (out.samplerBindings.empty() ||
               !SelectSampler(out,{state.literals[ss],state.literals[ss+1],
                                   state.literals[ss+2],state.literals[ss+3]},
                              compare,gather && !explicitGather,slot)) return false;
    const auto sampler=heapSampler ? std::string("liveSampler") : "samp"+to_string(slot);
    const auto name="sampled"+to_string(temp++);
    // Joined reads supply the receiver separately in each arm.
    const auto texture=direct ? std::string("directImage") : joined ? "" : "r"+to_string(index);
    const ImageAddress address{*this,op,coord};
    const auto operand=[&](UINT i) {
        const UINT src=address.Source(i);
        if (!graphicsStage && !quadSample && HasLocalImageWord(src)) return V(src-256);
        return Read(src,0);
    };
    // Offset or depth reference come before the coordinates as a full
    // word. A16 packs both coordinates and the optional trailing LOD.
    const bool offset=gather && (op&0x400000);
    // IMAGE_SAMPLE_D supplies dPdx, then dPdy, then the position.
    // The array index never contributes to a gradient. A16 packs the
    // position independently of G16, which has its own opcode.
    // Explicit cube derivatives are face-local (dS,dT). Implicit
    // derivatives instead operate on the reconstructed XYZ direction.
    const UINT components=shape.coords-UINT(array || (cube && gradient));
    const UINT first=gradient ? 2*components : UINT(offset || compare || bias);
    // CalculateLOD takes spatial coordinates only, never an array slice.
    const UINT coordsCount=shape.coords-UINT(query && array);
    const UINT count=coordsCount+(lodClamp || opcode==0xf0900000 || explicitGather);
    if (!address.Valid(first+(packed ? (count+1)/2 : count))) return false;
    const auto component=[&](UINT i) {
        if (!packed) return "asfloat("+operand(first+i)+")";
        return "f16tof32("+operand(first+i/2)+(i%2 ? ">>16)" : "&65535u)");
    };
    std::string coords=component(0);
    if (coordsCount>1) {
        coords="float"+to_string(coordsCount)+"("+coords+","+component(1);
        if (coordsCount==3) coords+=","+component(2);
        coords+=")";
    }
    if (cube) coords="cubeDirection("+coords+")";
    // DXIL samples take the minimum LOD after the spatial offset.
    // Cubes omit that argument and array slices have no offset or gradient.
    std::string finish=")";
    if (lodClamp) {
        finish=cube ? "," : components==1 ? ",0," : components==2 ? ",int2(0,0)," : ",int3(0,0,0),";
        finish+=component(shape.coords)+")";
    }
    std::string sample;
    // MipGather emits its dimension and tap setup into the body. For a
    // direct heap handle that setup must stay inside the tag guard below,
    // where directImage is declared, so collect it separately there.
    std::string gatherPrefix;
    // In a narrowed VS/MS wave only selected lanes have coordinates.
    // PS quad execution and compute's wave reads have their own guards.
    const size_t accessStart=body.size();
    body+=graphicsStage && !pixelShader && masked ? "if(active){" : "{";
    // A direct heap access branches on the per-lane texture tag even
    // with a static sampler. Obtain gradients before that branch too.
    const bool pixelGrad=pixelShader && quadSample && (quadInputs || dynamicSampler || direct || joined);
    // All spatial components must be available in one execution domain.
    // A scalar arm retaining whole quads can use its own definitions.
    // Otherwise gradients need all corners at the enclosing split.
    const auto defined=[&](const std::bitset<256>& sources) {
        for (UINT i=0;i<components;++i) {
            // A16 still reserves a complete word for the leading bias.
            const UINT reg=address.Source(first+(packed ? i/2 : i))-256;
            if (!sources[reg]) return false;
        }
        return true;
    };
    // GET_LOD and implicit samples read the same spatial footprint.
    // With a split, all inactive corners must retain definitions for
    // those words. An EXEC-local overwrite affects only its own lanes.
    bool split=false;
    if (pixelGrad || quadQuery) {
        const bool local=quadInputs && defined(*quadInputs);
        split=!local && quadSplit!=std::string::npos;
        if (split ? pixelPaths.empty() || !defined(quadSources) : quadInputs && !local) return false;
    }
    std::string computeGradients;
    if (pixelGrad) {
        // A narrowed EXEC still sees the other lanes' retained VGPR bits
        // for implicit derivatives. Read only proven whole-quad inputs
        // before the active branch. No helper forms an inactive handle.
        const auto type=components==1 ? std::string("float") : "float"+to_string(components);
        const auto spatial=array ? "float2("+component(0)+","+component(1)+")" : coords;
        if (split) {
            // Reconverge after the selected ALU writes. Inactive
            // corners contribute their retained VGPRs. Resume only
            // the taken paths before accessing any descriptors.
            const auto vars=type+" "+name+"UV="+spatial+","+name+"X=ddx_coarse("+name+
                "UV),"+name+"Y=ddy_coarse("+name+"UV);\n";
            body.insert(accessStart,AcrossPixelPaths(vars));
            body+=type+" gx="+name+"X,gy="+name+"Y;\n";
        } else {
            body+=type+" spatial="+spatial+",gx=ddx_coarse(spatial),gy=ddy_coarse(spatial);\n";
        }
    } else if (!pixelShader && quadSample) {
        // GFX10 uses one spatial gradient pair per four consecutive
        // lanes. Materialize it before any sampler, image or view guard:
        // WaveReadLaneAt cannot read lanes excluded by those branches.
        quadLanes=true;
        const auto type=shape.coords==1 ? std::string("float") : "float"+to_string(shape.coords);
        const auto spatial=array ? "coord.xy" : "coord";
        computeGradients=type+" coord="+coords+";uint q=WaveGetLaneIndex()&~3u;";
        computeGradients+=std::string(array ? "float2" : type)+" origin=WaveReadLaneAt("+spatial+",q),"
              "gx=WaveReadLaneAt("+spatial+",q+1u)-origin,gy=WaveReadLaneAt("+spatial+",q+2u)-origin;";
    }
    // Preserve the existing sampler declaration order (and compiler
    // input identity) when no dynamic guard can split the quad.
    if (dynamicSampler) body+=computeGradients;
    // CalculateLevelOfDetail needs every corner. PublishImage uses Put
    // to preserve the old destination on lanes outside the guest EXEC.
    const bool guard=(quadInputs && !quadQuery) || dynamicSampler;
    if (guard) body+="if(active){";
    if (dynamicSampler) {
        const UINT required=(compare ? 2u : 1u)|(gather ? 4u : 0u);
        // Inactive lanes must not form a handle, including on a
        // waterfall iteration where another lane selected the sampler.
        body+="[branch]if(validSampler("+S(ss)+","+Bits(required)+")){";
    }
    if (heapSampler) {
        body+=compare ? "SamplerComparisonState " : "SamplerState ";
        body+="liveSampler=SamplerDescriptorHeap["+samplerIndex+"];\n";
    }
    if (!dynamicSampler) body+=computeGradients;
    const auto leadingFloat=[&]() {
        return packed ? "f16tof32("+operand(0)+"&65535u)" : "asfloat("+operand(0)+")";
    };
    // Scaling both spatial gradients by 2^bias moves the selected mip
    // without changing anisotropy. Apply the instruction bias per lane
    // after forming differences, never to the input coordinates or slice.
    // Match the D3D12 SampleBias range before exponentiation. The
    // sampler descriptor's independent bias is still applied by hardware.
    const auto scaleGradients=[&]() {
        if (bias) body+="float lodScale=exp2(clamp("+leadingFloat()+
                        ",-16.0f,15.99f));gx*=lodScale;gy*=lodScale;\n";
    };
    if (query) {
        // GFX10 DMASK X asks for the clamped LOD and Y for the raw
        // derivative result. Keep both before compacting the destination.
        const auto args="("+sampler+","+coords+")";
        sample="float4("+texture+".CalculateLevelOfDetail"+args+","+
               texture+".CalculateLevelOfDetailUnclamped"+args+",0.0f,0.0f)";
        if (quadQuery && split) {
            // CalculateLOD has no explicit-gradient variant. Only the
            // statically bound query may run outside the scalar arms.
            // Restore the taken edges before publishing any VGPRs.
            body.insert(accessStart,AcrossPixelPaths("float4 "+name+"Lod="+sample+";\n"));
            sample=name+"Lod";
        }
    } else if (gradient) {
        const auto derivative=[&](UINT src) {
            std::string value="asfloat("+operand(src)+")";
            if (components==1) return value;
            for (UINT i=1;i<components;++i) value+=",asfloat("+operand(src+i)+")";
            const auto vector="float"+to_string(components)+"("+value+")";
            if (!cube) return vector;
            // Differentiate cubeDirection on the chosen face. The major
            // axis is constant and the two tangent axes scale by two.
            // Preserve both axes for anisotropic filtering.
            const std::string id=src ? "dy" : "dx";
            body+="float2 "+id+"=2.0f*"+vector+";\n";
            const auto u=id+".x",v=id+".y";
            return "(face==1u?float3(0,-"+v+","+u+"):face==2u?float3("+u+",0,"+v+
                   "):face==3u?float3("+u+",0,-"+v+"):face==4u?float3("+u+",-"+v+
                   ",0):face==5u?float3(-"+u+",-"+v+",0):float3(0,-"+v+",-"+u+"))";
        };
        if (cube) body+="uint face=uint("+component(2)+");\n";
        sample=texture+".SampleGrad("+sampler+","+coords+","+derivative(0)+","+derivative(components)+finish;
    } else if (compareImplicit || (bias && pixelShader && !pixelGrad)) {
        sample=texture+(bias ? ".SampleBias(" : ".SampleCmp(")+sampler+","+coords+","+leadingFloat()+finish;
    } else if (quadSample && pixelShader && !pixelGrad) {
        sample=texture+".Sample("+sampler+","+coords+finish;
    } else if (quadSample) {
        scaleGradients();
        sample=texture+".SampleGrad("+sampler+","+(pixelShader ? coords : "coord")+",gx,gy"+finish;
    } else if (compare) {
        sample=texture+".SampleCmpLevelZero("+sampler+","+coords+",asfloat("+operand(0)+"))";
    } else if (!gather) {
        const auto level=zeroLod ? "0.0f" : component(shape.coords);
        sample=texture+".SampleLevel("+sampler+","+coords+","+level+")";
    } else {
        if (!std::has_single_bit(channel) || (!heapSampler && out.samplers[slot].minLod!=0)) return false;
        // Signed six-bit offsets occupy the low bits of consecutive bytes.
        std::string delta="int2(0,0)";
        if (offset) {
            const auto word=operand(0);
            delta="int2(asint("+word+"<<26)>>26,asint("+word+"<<18)>>26)";
        }
        const UINT source=std::countr_zero(channel);
        if (explicitGather) {
            const auto& spec=out.samplers[slot];
            for (UINT axis=0;axis<2;++axis)
                if (spec.address[axis]!=D3D12_TEXTURE_ADDRESS_MODE_CLAMP &&
                    spec.address[axis]!=D3D12_TEXTURE_ADDRESS_MODE_BORDER) return false;
            sample=MipGather(texture,coords,operand(first+2),delta,source,spec,
                             direct ? gatherPrefix : body);
        } else {
            constexpr const char* channels[]{"Red","Green","Blue","Alpha"};
            sample=texture+".Gather"+channels[source]+"("+sampler+","+coords+(offset ? ","+delta : "")+")";
        }
    }
    // Capture all coordinates before writing overlapping destination VGPRs.
    if (direct) {
        const auto heapAddress="heapOffset["+to_string(base/4)+"]";
        if (!graphicsStage && !BeginImageCheck(*this,shape,heapAddress,true)) return false;
        body+="uint4 "+name+"=0u;"+DirectRead(shape,heapAddress,name,sample,!graphicsStage,gatherPrefix);
    } else if (joined) {
        JoinedRead(*this,base,choices,name,[&](UINT i){return "asuint(r"+to_string(i)+sample+")";});
    } else body+="uint4 "+name+"=asuint("+sample+");\n";
    PublishImage(*this,dst,result,d16,name);
    if (direct && !graphicsStage) body+="}}";
    if (dynamicSampler) {
        // A helper invocation can supply derivatives, but cannot report
        // a visible fault. Never form a handle for its invalid offset.
        body+=pixelShader ? "}else{if(!IsHelperLane()){" : "}else{";
        body+="uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"
              "0xf3000000u|(("+S(ss)+">>4)&0xffffffu),prev);";
        body+=pixelShader ? "}discard;}" : "jump=~0u;}";
    }
    if (guard) body+="}";
    body+="}\n";
    if ((dynamicSampler || direct) && !graphicsStage) {
        // Park a faulting lane without returning before any LDS barriers.
        earlyExit=true;
        EndBlock();
    }
    sampled|=!heapSampler;
    return valid;
}

bool Emitter::HeapImage(UINT base)
{
    if (base+8>106) return false;
    for (UINT i=0;i<8;++i)
        if (state.pendingScalar[base+i] || state.s[base+i]!=HeapWord(base,i,true))
            return false;
    RequireIdentity(base,8);
    return true;
}

// Table and direct stores use the same VGPR packing. D16 carries two
// floating-point channels per word, independently of A16 coordinates.
static std::string ImageStoreData(Emitter& e, UINT data, bool d16)
{
    std::string value="uint4(";
    for (UINT i=0;i<4;++i) {
        if (i) value+=",";
        const auto word=e.Read(256+data+(d16 ? i/2 : i),0);
        value+=d16 ? "asuint(f16tof32("+word+(i%2 ? ">>16))" : "&65535u))") : word;
    }
    return value+")";
}

bool Emitter::DirectImage(UINT op, UINT arg, UINT base, const ImageShape& shape)
{
    const UINT mask=(op>>8)&15, data=(arg>>8)&255, x=arg&255;
    const bool query=(op&~0xf38u)==0xf0381000, mip=op&0x40000;
    const bool d16=(arg>>31)!=0;
    if ((op&~2u)==0xf0201f08u) {
        // A heap descriptor can change between dispatches. Prove the
        // complete SMEM tuple here, then check its live UAV type on GPU.
        if (graphicsStage || !out.directTextureRead || out.directRegister!=UINT_MAX ||
            (arg&0x3fe00000u) || data+ImageWords(mask,d16)>256 || !HeapImage(base)) return false;
        const bool a16=(arg&0x40000000u)!=0;
        const ImageAddress address{*this,op,x};
        if (!address.Valid(a16 ? 1u : 2u)) return false;
        const auto first=Read(address.Source(0),0);
        const auto pos=a16 ? "uint2("+first+"&65535u,"+first+">>16)" :
                             "uint2("+first+","+Read(address.Source(1),0)+")";
        const auto values=ImageStoreData(*this,data,d16);
        if (!valid) return false;
        const auto offset="heapOffset["+to_string(base/4)+"]";
        body+="[branch]if(active){[branch]if(!storeImage2D("+offset+","+pos+","+values+
            (d16 ? ",true" : ",false")+")){"
            "uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"
            "0xf9000000u|(("+offset+">>5)&0xffffffu),prev);jump=~0u;}}\n";
        out.registerFaults=out.directTextureStore=hasStore=earlyExit=true;
        EndBlock();
        return valid;
    }
    if ((!query && (shape.srv==Kind::TextureCube || (op&~0x40f3au)!=0xf0001000)) || (arg&0x7fe00000) ||
        (query && d16) || !mask || data+ImageWords(mask,d16)>256 || !HeapImage(base)) return false;
    const ImageAddress address{*this,op,x};
    if (!address.Valid(query ? 1u : shape.coords+mip)) return false;
    const auto name="image"+to_string(temp++), offset="heapOffset["+to_string(base/4)+"]";
    const auto first=Read(256+x,0);
    if (!graphicsStage && !BeginImageCheck(*this,shape,offset,d16)) return false;
    body+="uint4 "+name+"=0u;";
    if (masked && graphicsStage) body+="if(active){";
    if (query) body+=name+"=measureImage("+offset+","+first+","+Bits(shape.heapTag)+");\n";
    else {
        auto position="int"+to_string(shape.coords+1)+"("+first;
        for (UINT i=1;i<shape.coords;++i) position+=","+Read(address.Source(i),0);
        position+=","+(mip ? Read(address.Source(shape.coords),0) : "0u")+")";
        if (graphicsStage) body+=DirectRead(shape,offset,name,"directImage.Load("+position+")");
        else body+=name+"=loadImage"+to_string(shape.dim)+"("+offset+",imageTag,"+position+");\n";
    }
    if (masked && graphicsStage) body+="}\n";
    // Match table loads: compact DMASK before packing D16 pairs.
    PublishImage(*this,data,mask,d16,name);
    if (!graphicsStage) {
        body+="}}\n";
        earlyExit=true;
        EndBlock();
    }
    return valid;
}

std::string Emitter::SwizzleMask(UINT mask)
{
    std::string channels;
    for (UINT i=0;i<4;++i) if (mask&(1u<<i)) channels+="xyzw"[i];
    return channels;
}

// Match LARP's image_atomic rules. CMPSWAP uses two input words for a
// single DWORD. The same DMASK on a binary operation means a 64-bit
// texel, which cannot be implemented through an R32_UINT binding.
static bool AtomicSurface(Emitter& e, UINT op, UINT arg, const ImageAddress& address,
                          const ImageShape& shape)
{
    const UINT data=(arg>>8)&255, base=((arg>>16)&31)*4;
    const bool returns=(op&0x2000u)!=0;
    // DIM is decoded by Image. Keep DMASK in the opcode key. GLC and
    // one NSA extension are independent of the texel width.
    const UINT encoding=op&~0x203au;
    std::string_view method;
    switch (encoding) {
    case 0xf03c1100: method="InterlockedExchange"; break;
    case 0xf0401300: method="InterlockedCompareExchange"; break;
    case 0xf0441100:
    case 0xf0481100: method="InterlockedAdd"; break;
    case 0xf0541100: method="InterlockedMin"; break;
    case 0xf05c1100:
    case 0xf05c1300: method="InterlockedMax"; break;
    case 0xf0601100: method="InterlockedAnd"; break;
    case 0xf0641100: method="InterlockedOr"; break;
    case 0xf0681100: method="InterlockedXor"; break;
    default: return false;
    }
    const bool compare=encoding==0xf0401300;
    const bool wide=encoding==0xf05c1300;
    UINT index=0;
    if (shape.uav==Kind::None || (wide && shape.uav!=Kind::Surface) ||
        (arg&0xffe00000u) || ((compare || wide) && data==255) || !address.Valid(shape.coords) ||
        !e.Descriptor(base,8,shape.uav,index)) return false;
    auto& view=e.out.views[index];
    if (view.atomic64!=wide || e.wideReads[index] || e.halfAccess[index]) return false;
    if (wide) {
        if (view.scalarUintUav || view.uint4) return false;
        e.imageWrites.set(index);
    } else {
        // A full store can already use the scalar X path. An interlock
        // on that view fixes the type for every access, even earlier
        // stores. Close must now see precisely R32_UINT.
        if (e.imageWrites[index] && !view.scalarUintUav && !view.alternateUav) return false;
        view.uint4=false;
        view.scalarUintUav=true;
    }
    view.alternateUav=false;

    // Read the complete address and replacement before publishing the
    // old value. The guest may reuse VDATA as one of the coordinates.
    auto coords=e.Read(address.Source(0),0);
    for (UINT i=1;i<shape.coords;++i) coords+=","+e.Read(address.Source(i),0);
    auto value=e.Read(256+data,0);
    if (compare) value=e.Read(257+data,0)+","+value;
    // Little-endian VGPR pair. One typed 64-bit interlock preserves
    // ordering between contenders even when their high words differ.
    if (wide) value="(uint64_t("+value+")|(uint64_t("+e.Read(257+data,0)+")<<32u))";
    if (encoding==0xf0481100) value="(0u-"+value+")";
    if (!e.valid) return false;
    const auto resource="r"+to_string(index), old="old"+to_string(e.temp++);
    const bool needOld=returns || compare || encoding==0xf03c1100;
    if (needOld) e.body+=(wide ? "uint64_t " : "uint ")+old+"=0u;\n";
    if (e.masked) e.body+="if(active)";
    const auto type=shape.coords==1 ? std::string("uint") : "uint"+to_string(shape.coords);
    const std::string extent=shape.coords==1 ? "w" : shape.coords==2 ? "w,h" : "w,h,d";
    const auto bounds=shape.coords==1 ? "pos<w" : shape.coords==2 ? "pos.x<w&&pos.y<h" :
                      "pos.x<w&&pos.y<h&&pos.z<d";
    e.body+="{"+type+" pos="+type+"("+coords+");uint "+extent+";"+resource+".GetDimensions("+extent+");"
        "if("+bounds+") "+std::string(method)+"("+resource+"[pos],"+value+
        (needOld ? ","+old : "")+");}\n";
    if (returns && wide) e.PublishLoad(data,2,"uint2(uint("+old+"),uint("+old+">>32u))",true);
    else if (returns) e.PublishLoad(data,1,old,true);
    e.hasStore=true;
    return e.valid;
}

// As in LARP intersect, the descriptor identifies the address space.
// The wide form adds a high pointer VGPR before the ray's ten operands.
static bool IntersectNode(Emitter& e, UINT op, UINT arg)
{
    // Require R128, UNORM, all four return words and full-width inputs.
    const UINT dst=(arg>>8)&255, base=((arg>>16)&31)*4;
    const bool wide=(op&~6u)==0xf19c9f01u;
    if (e.graphicsStage || (!wide && (op&~6u)!=0xf1989f01u) ||
        arg>>21 || dst>252 || base+4>106) return false;
    const ImageAddress address{e,op,arg&255};
    const UINT ray=wide ? 2 : 1;
    if (!e.valid || !address.Valid(ray+10)) return false;
    for (UINT i=0;i<4;++i)
        if (e.state.PendingVector(dst+i) || e.state.pendingScalar[base+i]) return false;
    std::array<std::string,12> words;
    for (UINT i=0;i<ray+10;++i) words[i]=e.Read(address.Source(i),0);
    if (!e.valid) return false;
    const auto triple=[&](UINT i) {
        return "asfloat(uint3("+words[i]+","+words[i+1]+","+words[i+2]+"))";
    };
    std::string test;
    if (e.state.s[base]>=0) {
        // A RAW table view has a 32-bit byte range and its own strict
        // binding rules. Never reinterpret the table token as a VA.
        UINT index=0;
        if (wide || !e.Descriptor(base,4,Kind::Bvh,index) || e.out.views[index].guestAddress)
            return false;
        e.out.views[index].variableAddress=true;
        test="guestNodeChecked(r"+to_string(index)+","+words[0];
    } else {
        // SGPRs contain a 40-bit base, sorted-box flag, full node range
        // and type 8 with barycentric returns. The low base word can
        // change between traversals, including switches to a BLAS.
        UINT low;
        if (e.state.s[base]!=Data && e.state.s[base]!=LoopInput &&
            !e.state.Constant(base,0,low)) return false;
        for (UINT i=base+1;i<base+4;++i) if (!DescriptorLiteral(e,i)) return false;
        const UINT flags=e.state.literals[base+1];
        if ((flags&~255u)!=0x80000000u || e.state.literals[base+2]!=UINT_MAX ||
            e.state.literals[base+3]!=0x890003ffu || !e.GuestMemory()) return false;
        test="guestNodeMemoryChecked(uint2("+e.Read(base,0)+","+e.Bits(flags&255u)+
             "),uint2("+words[0]+","+(wide ? words[1] : "0u")+")";
    }
    e.out.registerFaults=true;
    // Snapshot the entire result before VDATA overwrites any input.
    // A failed access publishes no VGPRs. Park the offending lane
    // without returning early across group barriers.
    e.body+="[branch]if(active){uint4 nodeResult;[branch]if("+test+",asfloat("+
        words[ray]+"),"+triple(ray+1)+","+triple(ray+4)+","+triple(ray+7)+",nodeResult)){\n";
    e.PublishLoad(dst,4,"nodeResult",true);
    e.body+="}else{uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"
        "0xf7000000u|("+words[0]+"&0xffffffu),prev);jump=~0u;}}\n";
    e.earlyExit=true;
    e.EndBlock();
    return e.valid;
}

bool Emitter::Image(UINT op, const std::bitset<256>* quadInputs)
{
    const UINT arg = Next(), data = (arg>>8)&255, addr = arg&255, base = ((arg>>16)&31)*4;
    // The opcode's high bit lives in bit 0. Neither BVH form has a
    // texture dimension, so decode before any descriptor or shape test.
    const UINT mimg=((op>>18)&127)|((op&1)<<7);
    if (mimg==0xe6 || mimg==0xe7) return IntersectNode(*this,op,arg);
    const auto shape=std::find_if(imageShapes.begin(),imageShapes.end(),
        [op](const auto& image) { return image.dim==((op>>3)&7); });
    if (shape==imageShapes.end()) return false;
    if (!(op&0x1000)) return SampleImage(op,arg,*shape,quadInputs);
    if (base<106 && state.s[base]==HeapWord(base,0,true)) return DirectImage(op,arg,base,*shape);
    // Cubes have no integer texel Load or UAV form. In a load/store,
    // A16 packs two unsigned coordinates while D16 packs data separately.
    const bool packed=(arg&0x40000000)!=0, d16=(arg>>31)!=0;
    // A16 non-mip 2D-array loads pack unsigned X/Y in the first
    // VGPR and the array slice in the low half of the second.
    const bool packedArray=packed && shape->srv==Kind::Texture2DArray;
    if (shape->srv==Kind::TextureCube || (packed && shape->coords!=2 && !packedArray)) return false;
    const bool mip = (op&0x40000)!=0;
    const ImageAddress address{*this,op,addr};
    const auto operand=[&](UINT i) { return Read(address.Source(i),0); };
    const auto position=[&]() {
        const auto x=operand(0);
        if (packedArray) return "uint3("+x+"&65535u,"+x+">>16,"+operand(1)+"&65535u)";
        if (packed) return "uint2("+x+"&65535u,"+x+">>16)";
        if (shape->coords==1) return x;
        if (shape->coords==2) return "uint2("+x+","+operand(1)+")";
        return "uint3("+x+","+operand(1)+","+operand(2)+")";
    };
    if ((op&~0x00040f3au)==0xf0001000 && !(arg&0x3fe00000)) {
        const UINT mask = (op>>8)&15;
        const auto candidates=TableImages(*this,base);
        if (candidates.none() || !mask || data+ImageWords(mask,d16)>256 || (packed && mip) ||
            !address.Valid(packed ? (shape->coords+1)/2 : shape->coords+mip)) return false;
        // A single MIMG load has one address convention. Do not mix
        // view-relative SRV mip coordinates with a UAV's selected mip.
        bool srv=false;
        UINT selected=UINT_MAX;
        size_t remaining=candidates.count();
        for (UINT index=0;index<out.views.size() && remaining;++index) {
            if (!candidates[index]) continue;
            if (selected==UINT_MAX) {
                selected=index;
                srv=out.views[index].kind==shape->srv;
                if (!srv && (mip || packedArray)) return false;
            }
            if (!UseView(index,srv ? shape->srv : shape->uav)) return false;
            --remaining;
            if (srv) continue;
            auto& view=out.views[index];
            if (view.atomic64) {
                // Preserve both DWORDs from a single UAV access. A pair of
                // independent loads could tear across another lane's UMAX.
                if (view.kind!=Kind::Surface || mask!=3 || d16 || candidates.count()!=1) return false;
                view.alternateUav=false;
                imageReads.set(index);
                const auto name="pair"+to_string(temp++);
                if (masked) body+="if(active){\n";
                body+="uint64_t "+name+"=r"+to_string(index)+".Load("+position()+");\n";
                PublishLoad(data,2,"uint2(uint("+name+"),uint("+name+">>32u))",true);
                if (masked) body+="}\n";
                return valid;
            }
            if ((d16 && view.uint4) || (view.scalarUintUav && (d16 || mask!=1)))
                return false;
            imageReads.set(index);
            if (mask!=1) wideReads.set(index);
            if (d16) halfAccess.set(index);
            view.alternateUav=view.uint4 && !wideReads[index];
        }
        if (remaining) return false;
        auto coords=position();
        // Load is view-relative. SRVs append a mip (zero for IMAGE_LOAD),
        // while the UAV descriptor already names a single mip.
        if (srv) coords="int"+to_string(shape->coords+1)+"("+coords+","+
                        (mip ? operand(shape->coords) : "0")+")";
        const auto name = "texel"+to_string(temp++);
        // Address VGPRs may alias the data destination. Evaluate the
        // complete load once before publishing its packed components.
        const auto read=[&](UINT index) {
            return srv ? "asuint(r"+to_string(index)+".Load("+coords+"))" :
                         "readView"+to_string(index)+"("+coords+")";
        };
        if (candidates.count()==1) body+="uint4 "+name+"="+read(selected)+";\n";
        else JoinedRead(*this,base,candidates,name,read);
        PublishImage(*this,data,mask,d16,name);
        return valid;
    }
    if (packedArray) return false;
    const UINT opcode=(op>>18)&127;
    if (opcode>=0x0f && opcode<=0x1f) return AtomicSurface(*this,op,arg,address,*shape);
    const Kind target=shape->uav;
    if ((op&~0x3au)!=0xf0201f00 || (arg&0x3fe00000) || data>(d16 ? 254u : 252u) ||
        !address.Valid(packed ? 1u : shape->coords)) return false;
    const auto choices=TableImages(*this,base);
    if (choices.none()) return false;
    const auto coords=position();
    // A full integer pack is meaningful only through a matching UINT
    // view. The command recorder checks the actual leased UAV format.
    const bool integer = !d16 && state.packed[data] && state.packed[data+1] &&
                         state.packed[data+2] && state.packed[data+3] &&
                         !(state.zero[data] && state.zero[data+1] && state.zero[data+2] && state.zero[data+3]);
    const auto value=ImageStoreData(*this,data,d16);
    // Each path must bind a valid UAV of the requested dimension.
    // Only the path selected by SMEM performs the store.
    size_t remaining=choices.count();
    for (UINT i=0;i<out.views.size() && remaining;++i) {
        if (!choices[i]) continue;
        if (!UseView(i,target)) return false;
        --remaining;
        auto& view=out.views[i];
        if (view.atomic64 || (view.scalarUintUav && d16)) return false;
        imageWrites.set(i);
        if (d16) halfAccess.set(i);
        view.uint4=view.uint4 || (integer && !view.scalarUintUav);
        if (view.uint4 && halfAccess[i]) return false;
        // A packed value requires UINT on every path, including prior
        // reads or a subsequent clear with an immediate. A scalar UINT
        // handle can also represent a pure 2D store's first component.
        view.alternateUav=!view.scalarUintUav &&
                          (view.uint4 ? !wideReads[i] : target==Kind::Surface && !imageReads[i]);
        if (masked) body+="if(active) ";
        if (choices.count()>1) body+="if("+S(base)+"=="+Bits(i)+") ";
        body+="writeView"+to_string(i)+"("+coords+","+value+");\n";
    }
    if (remaining) return false;
    hasStore = true;
    return valid;
}

} // namespace pc_compat::compute_detail::rdna
