#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

// LARP's immediate sampler key is the four SQ_IMG_SAMP words plus the
// instruction's comparison mode. All operations accepted here are ordinary
// samples or gathers. The unused comparison function in word 0 does not
// turn one of these instructions into a comparison sample.
static bool SelectSampler(ImageProgram& out, const std::array<UINT,4>& words, UINT& slot)
{
    const auto it=std::find(out.samplerWords.begin(),out.samplerWords.end(),words);
    slot=static_cast<UINT>(it-out.samplerWords.begin());
    if (it!=out.samplerWords.end()) return true;
    if (slot>=64) return false;
    const auto [a,lod,f,border]=words;
    const UINT mag=(f>>20)&3, minFilter=(f>>22)&3, mip=(f>>26)&3;
    if (mag>1 || minFilter>1 || !mip || mip>2 || (a&~0x71ffu) || lod>>24 ||
        (f&~0x1cf00000u) || (border&0x3fffffff) || (border>>30)>2) return false;
    constexpr UINT address[]{1,2,3,5,0,0,4,0};
    const auto matches=[&](const translated_shader_cache::StaticSamplerSpec& spec) {
        if (spec.filter!=((minFilter<<4)|(mag<<2)|(mip==2)) || spec.mipLodBias!=0 ||
            spec.minLod!=(lod&4095)/256.f || spec.maxLod!=((lod>>12)&4095)/256.f ||
            spec.maxAnisotropy!=1 || spec.border!=(border>>30)) return false;
        for (UINT i=0;i<3;++i) {
            const auto mode=address[(a>>(3*i))&7];
            if (!mode || mode!=spec.address[i]) return false;
        }
        return true;
    };
    // Different registers may supply identical state. Account for each
    // alias, but allocate only one slot for this instruction's tuple.
    const translated_shader_cache::StaticSamplerSpec* matched=nullptr;
    for (auto& binding:out.samplerBindings) {
        if (!matches(binding.spec)) continue;
        binding.referenced=true;
        if (!matched) matched=&binding.spec;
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

bool Emitter::Sample2D(UINT op, UINT arg)
{
    const UINT coord=arg&255, dst=(arg>>8)&255, base=((arg>>16)&31)*4, ss=((arg>>21)&31)*4;
    const UINT channel=(op>>8)&15, opcode=op&~0x00000f02u;
    const bool zeroLod=opcode==0xf09c0008, explicitGather=(opcode&~0x00400000u)==0xf1100008;
    const bool gather=explicitGather || (opcode&~0x00400000u)==0xf11c0008;
    const bool separate=(op&2)!=0, packed=(arg&0x40000000)!=0;
    // For gather DMASK selects one source component, not the result width.
    const UINT width=gather ? 4u : std::popcount(channel);
    UINT index = 0;
    if ((!zeroLod && !gather && opcode!=0xf0900008) || (arg&0xbc000000) ||
        (packed && (!zeroLod || separate)) || !channel || dst+width>256 ||
        ss>102 || out.samplerBindings.empty() ||
        !Descriptor(base,8,Kind::Texture2D,index)) return false;
    // The inline SQ_IMG_SAMP words and the registered root sampler
    // must describe the same ordinary, non-comparison filter.
    for (UINT i=ss;i<ss+4;++i)
        if (state.pendingScalar[i] || (state.s[i]!=Zero && state.s[i]!=Immediate)) return false;
    UINT slot=0;
    if (!SelectSampler(out,{state.literals[ss],state.literals[ss+1],
                            state.literals[ss+2],state.literals[ss+3]},slot)) return false;
    const auto& spec=out.samplers[slot];
    const auto sampler="samp"+to_string(slot);
    const auto name="sampled"+to_string(temp++);
    const auto texture="r"+to_string(index);
    std::string sample;
    const UINT nsa=separate ? Next() : 0;
    if (!gather) {
        // IMAGE_SAMPLE_LZ has only XY. IMAGE_SAMPLE_L appends the LOD
        // after Y. NSA encodes these extra register indices low byte first.
        if (nsa>>(zeroLod ? 8 : 16)) return false;
        const auto x=Read(256+coord,0);
        std::string xy;
        if (packed) {
            // A16 packs normalized X and Y as low/high binary16 halves.
            xy="float2(f16tof32("+x+"&65535u),f16tof32("+x+">>16))";
        } else {
            const UINT y=separate ? nsa&255 : coord+1;
            xy="asfloat(uint2("+x+","+Read(256+y,0)+"))";
        }
        const auto level=zeroLod ? "0.0f" : "asfloat("+Read(256+(separate ? nsa>>8 : coord+2),0)+")";
        sample=texture+".SampleLevel("+sampler+","+xy+","+level+")";
    } else {
        const bool offset=(op&0x400000)!=0;
        if (!std::has_single_bit(channel) || spec.minLod!=0) return false;
        // Address operands are [offset,] X, Y [,LOD]. NSA names all
        // operands after the first, one byte per register.
        const UINT first=offset ? 1u : 0u;
        if (nsa>>(8*(first+1+explicitGather))) return false;
        const auto operand=[&](UINT i) {
            return Read(256+(separate && i ? (nsa>>(8*(i-1)))&255 : coord+i),0);
        };
        const auto xy="asfloat(uint2("+operand(first)+","+operand(first+1)+"))";
        // GFX10 encodes signed six-bit offsets in the low bits of two
        // bytes. Gather returns (lo,hi), (hi,hi), (hi,lo), (lo,lo).
        std::string delta="int2(0,0)";
        if (offset) {
            const auto word=operand(0);
            delta="int2(asint("+word+"<<26)>>26,asint("+word+"<<18)>>26)";
        }
        const UINT component=std::countr_zero(channel);
        if (explicitGather) {
            for (UINT axis=0;axis<2;++axis)
                if (spec.address[axis]!=D3D12_TEXTURE_ADDRESS_MODE_CLAMP &&
                    spec.address[axis]!=D3D12_TEXTURE_ADDRESS_MODE_BORDER) return false;
            body+="{";
            sample=MipGather(texture,xy,operand(first+2),delta,component,spec,body);
        } else {
            constexpr const char* channels[]{"Red","Green","Blue","Alpha"};
            sample=texture+".Gather"+channels[component]+"("+sampler+","+xy+(offset ? ","+delta : "")+")";
        }
    }
    // Snapshot all coordinates before a possibly overlapping destination.
    // Each MIMG issue advances vmcnt once, regardless of selected channels.
    body += "uint4 "+name+"=asuint("+sample+");\n";
    PublishLoad(dst,width,gather ? name : name+"."+SwizzleMask(channel));
    if (explicitGather) body+="}\n";
    sampled=true;
    return valid;
}

bool Emitter::DirectImage(UINT op, UINT arg, UINT base)
{
    const UINT mask=(op>>8)&15, data=(arg>>8)&255, x=arg&255;
    const bool query=(op&~0xf00u)==0xf0381008, separate=op&2, mip=op&0x40000;
    if ((!query && (op&0xfffbf0fd)!=0xf0001008) || (arg&0xffe00000) ||
        !mask || data+std::popcount(mask)>256 || base+8>106) return false;
    for (UINT i=0;i<8;++i)
        if (state.pendingScalar[base+i] || state.s[base+i]!=HeapWord(base,i,true))
            return false;
    RequireIdentity(base,8);
    const auto name="image"+to_string(temp++), offset="heapOffset["+to_string(base/4)+"]";
    const auto first=Read(256+x,0);
    body+="uint4 "+name+"=0u;";
    if (masked) body+="if(active)";
    if (query) body+=name+"=measure2D("+offset+","+first+");\n";
    else {
        const UINT nsa=separate ? Next() : 0;
        if (nsa>>(mip ? 16 : 8)) return false;
        const auto y=Read(256+(separate ? nsa&255 : x+1),0);
        const auto level=mip ? Read(256+(separate ? nsa>>8 : x+2),0) : "0u";
        body+=name+"=fetch2D("+offset+",int3("+first+","+y+","+level+"));\n";
    }
    // DMASK compacts selected channels into consecutive VGPRs.
    const auto compact=SwizzleMask(mask);
    PublishLoad(data,static_cast<UINT>(compact.size()),name+"."+compact);
    return valid;
}

std::string Emitter::SwizzleMask(UINT mask)
{
    std::string channels;
    for (UINT i=0;i<4;++i) if (mask&(1u<<i)) channels+="xyzw"[i];
    return channels;
}

bool Emitter::Image(UINT op)
{
    const UINT arg = Next(), data = (arg>>8)&255, addr = arg&255, base = ((arg>>16)&31)*4;
    if (base<106 && state.s[base]>=HeapTexture) return DirectImage(op,arg,base);
    // Sampling and gather use normalized coordinates. Loads and stores
    // below require UNORM (integer texel addresses).
    if (!(op&0x1000)) return Sample2D(op,arg);
    UINT index = 0;
    const bool separate = (op&2)!=0;
    const bool mip = (op&0x40000)!=0;
    if ((op&0xfffbf0fd)==0xf0001008 && !(arg&0xbfe00000)) {
        const UINT mask = (op>>8)&15;
        const bool packed = (arg>>30)!=0;
        const bool srv = Descriptor(base,8,Kind::Texture2D,index);
        if (!mask || data+std::popcount(mask)>256 ||
            (!srv && (mip || !Descriptor(base,8,Kind::Surface,index))) ||
            (packed && (separate || mip))) return false;
        if (!srv) {
            if (out.views[index].uint4) return false;
            out.views[index].alternateUav=false;
            floatAccess.set(index);
        }
        const UINT nsa = separate ? Next() : 0;
        if (nsa>>(mip ? 16 : 8)) return false;
        const UINT y = separate ? nsa&255 : addr+1, level = separate ? nsa>>8 : addr+2;
        const std::string x = Read(256+addr,0);
        const std::string xy = packed ? "uint2("+x+"&65535u,"+x+">>16)" :
                                        "uint2("+x+","+Read(256+y,0)+")";
        const std::string lod = mip ? Read(256+level,0) : "0";
        const auto name = "texel"+to_string(temp++);
        // Address VGPRs may alias the data destination. Evaluate the
        // complete load once before publishing its packed components.
        const auto coords = srv ? "int3("+xy+","+lod+")" : xy;
        body += "uint4 "+name+"=asuint(r"+to_string(index)+".Load("+coords+"));\n";
        PublishLoad(data,std::popcount(mask),name+"."+SwizzleMask(mask));
        return valid;
    }
    Kind target;
    switch (op) {
    case 0xf0201f00: target=Kind::Line; break;
    case 0xf0201f08: case 0xf0201f0a: target=Kind::Surface; break;
    case 0xf0201f10: case 0xf0201f12: target=Kind::Volume; break;
    default: return false;
    }
    if ((arg&0xffe00000) || data>252 || !Descriptor(base,8,target,index)) return false;
    const UINT nsa = separate ? Next() : 0;
    if (nsa>>(target==Kind::Volume ? 16 : 8)) return false;
    const UINT y = separate ? nsa&255 : addr+1, z = separate ? nsa>>8 : addr+2;
    std::string coords = Read(256+addr,0);
    if (target==Kind::Surface) coords="uint2("+coords+","+Read(256+y,0)+")";
    if (target==Kind::Volume) coords="uint3("+coords+","+Read(256+y,0)+","+Read(256+z,0)+")";
    if (masked) body += "if(active) ";
    // A full integer pack is meaningful only through a matching UINT
    // view. The command recorder checks the actual leased UAV format.
    const bool integer = state.packed[data] && state.packed[data+1] &&
                         state.packed[data+2] && state.packed[data+3] &&
                         !(state.zero[data] && state.zero[data+1] && state.zero[data+2] && state.zero[data+3]);
    if (integer) {
        if (target!=Kind::Surface || floatAccess[index]) return false;
        out.views[index].uint4=true;
        out.views[index].alternateUav=false;
    } else {
        if (out.views[index].uint4) return false;
        floatAccess.set(index);
    }
    // Keep all four source words intact until the instruction sees the
    // selected handle. An R32_UINT view consumes X without a float cast.
    if (!integer && target==Kind::Surface) body+="writeView"+to_string(index)+"("+coords+",uint4(";
    else body += "r"+to_string(index)+"["+coords+"]="+(integer ? "uint4(" : "asfloat(uint4(");
    for (UINT i=0; i<4; ++i) body += (i ? "," : "")+Read(256+data+i,0);
    body += integer ? ");\n" : "));\n";
    hasStore = true;
    return valid;
}

} // namespace pc_compat::compute_detail::rdna
