#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

bool Emitter::Sample2D(UINT op, UINT arg)
{
    const UINT coord=arg&255, dst=(arg>>8)&255, base=((arg>>16)&31)*4, ss=((arg>>21)&31)*4;
    const UINT channel=(op>>8)&15, opcode=op&~0x00000f02u;
    const bool zeroLod=opcode==0xf09c0008, gather=(opcode&~0x00400000u)==0xf11c0008;
    const bool separate=(op&2)!=0, packed=(arg&0x40000000)!=0;
    // For gather DMASK selects one source component, not the result width.
    const UINT width=gather ? 4u : std::popcount(channel);
    UINT index = 0;
    if ((!zeroLod && !gather && opcode!=0xf0900008) || (arg&0xbc000000) ||
        (packed && (!zeroLod || separate)) || !channel || dst+width>256 ||
        ss>102 || out.samplers.size()!=1 ||
        !Descriptor(base,8,Kind::Texture2D,index)) return false;
    // The inline SQ_IMG_SAMP words and the registered root sampler
    // must describe the same ordinary, non-comparison filter.
    for (UINT i=ss;i<ss+4;++i)
        if (state.pendingScalar[i] || (state.s[i]!=Zero && state.s[i]!=Immediate)) return false;
    const UINT a=state.literals[ss], lod=state.literals[ss+1];
    const UINT f=state.literals[ss+2], border=state.literals[ss+3];
    const auto& spec=out.samplers.front();
    const UINT mag=(f>>20)&3, minFilter=(f>>22)&3, mip=(f>>26)&3;
    if (mag>1 || minFilter>1 || !mip || mip>2 || (a&~0x71ffu) || lod>>24 ||
        (f&~0x1cf00000u) || (border&0x3fffffff) || (border>>30)>2 ||
        spec.filter!=((minFilter<<4)|(mag<<2)|(mip==2)) || spec.mipLodBias!=0 ||
        spec.minLod!=(lod&4095)/256.f || spec.maxLod!=((lod>>12)&4095)/256.f ||
        spec.maxAnisotropy!=1 || spec.border!=(border>>30)) return false;
    constexpr UINT address[]{1,2,3,5,0,0,4,0};
    for (UINT i=0;i<3;++i) if (address[(a>>(3*i))&7]!=spec.address[i]) return false;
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
        sample=texture+".SampleLevel(samp,"+xy+","+level+")";
    } else {
        const bool offset=(op&0x400000)!=0;
        if (!std::has_single_bit(channel) || spec.minLod!=0) return false;
        if (nsa>>(offset ? 16 : 8)) return false;
        const UINT x=offset ? (separate ? nsa&255 : coord+1) : coord;
        const UINT y=separate ? nsa>>(offset ? 8 : 0) : x+1;
        // GFX10 encodes signed six-bit offsets in the low bits of two
        // bytes. Gather returns (lo,hi), (hi,hi), (hi,lo), (lo,lo).
        constexpr const char* channels[]{"Red","Green","Blue","Alpha"};
        sample=texture+".Gather"+channels[std::countr_zero(channel)]+"(samp,asfloat(uint2("+
               Read(256+x,0)+","+Read(256+y,0)+"))";
        if (offset) {
            const auto word=Read(256+coord,0);
            sample+=",int2(asint("+word+"<<26)>>26,asint("+word+"<<18)>>26)";
        }
        sample+=")";
    }
    // Snapshot all coordinates before a possibly overlapping destination.
    // Each MIMG issue advances vmcnt once, regardless of selected channels.
    body += "uint4 "+name+"=asuint("+sample+");\n";
    PublishLoad(dst,width,gather ? name : name+"."+SwizzleMask(channel));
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
    } else {
        if (out.views[index].uint4) return false;
        floatAccess.set(index);
    }
    body += "r"+to_string(index)+"["+coords+"]="+(integer ? "uint4(" : "asfloat(uint4(");
    for (UINT i=0; i<4; ++i) body += (i ? "," : "")+Read(256+data+i,0);
    body += integer ? ");\n" : "));\n";
    hasStore = true;
    return valid;
}

} // namespace pc_compat::compute_detail::rdna
