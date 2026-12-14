#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

// A descriptor's type is known when its table is resolved, after DXC and
// PSO creation. As in LARP's guarded buffer lowering, instantiate each
// handle only on the branch where the bound view has that exact class.
// Mixed accesses use the primary type unconditionally.
static std::string StoreHelper(const View& view, size_t index, const std::string& handle)
{
    const bool buffer=view.kind==Kind::UintUav;
    std::string code="void writeView"+to_string(index)+
                     (buffer ? "(uint x){" : "(uint2 p,uint4 x){");
    if (view.alternateUav) {
        code+="[branch]if((viewMask"+to_string(index/32)+"&"+to_string(1u<<(index%32))+"u)!=0u){";
        if (buffer)
            code+="RWByteAddressBuffer raw="+handle+";uint n;raw.GetDimensions(n);if(n>=4u)raw.Store(0u,x);";
        else
            code+="RWTexture2D<uint> dstUint="+handle+";dstUint[p]=x.x;";
        code+="}else{";
    }
    if (buffer)
        code+="RWBuffer<uint> typed="+handle+";uint n;typed.GetDimensions(n);if(n!=0u)typed[0u]=x;";
    else
        code+="RWTexture2D<float4> color="+handle+";color[p]=asfloat(x);";
    return code+(view.alternateUav ? "}}\n" : "}\n");
}

bool Emitter::Run(UINT config, UINT wave)
{
    const auto [x,y,z]=out.group;
    waveSize=wave;
    threads=x*y*z;
    UINT sys = (config>>1)&31;
    localWords=((config>>15)&511)*128;
    if (((config>>11)&3)==3 || (config&1) || localWords>8192) return false;
    for (UINT i=0;i<out.heapRegisters.size();++i) {
        const UINT reg=out.heapRegisters[i];
        if (reg==UINT_MAX) continue;
        if (reg>=sys) return false;
        state.s[reg]=i ? SamplerHeap : ResourceHeap;
    }
    for (const auto& input : out.inputs) {
        const UINT user=out.userRegisters[input.index];
        if (user>=sys) return false;
        if (input.rootKind==translated_shader_cache::kRootKindTable)
            state.s[user]=Table-input.slot;
        else {
            state.s[user]=Data;
            body+=S(user)+"=ud"+to_string(input.index)+";\n";
        }
    }
    for (UINT i=0; out.directRegister==UINT_MAX && i<3; ++i) {
        if (config&(128u<<i)) {
            body += S(sys)+"=group["+to_string(i)+"];\n";
            state.s[sys++]=Data;
        }
        if (i<=((config>>11)&3)) Put(i,"local["+to_string(i)+"]");
    }
    bool ended = false;
    out.rejection={"schedule"};
    if (!schedule.Arrange(code)) return false;
    out.rejection={"control-flow"};
    headers=schedule.loops;
    boundaries.resize(code.size()/4);
    // The direct forms use VCC or a scalar sentinel comparison.
    // Preheaders with a separate update are handled by Preheader.
    for (size_t i=1; !schedule.Active() && i<boundaries.size(); ++i) {
        UINT word=0, prev=0;
        if (!ReadPod(code,i*4,word) || !(word&0x8000)) continue;
        const UINT kind=word>>16, distance=65536-(word&65535);
        if (distance<=1 || distance>i+1) continue;
        if (kind==0xbf84) {
            if (!ReadPod(code,(i-1)*4,prev)) return false;
            if ((prev>>8)!=0xbf06c1 && !IsCounterLoop(code,i+1-distance,i)) continue;
        } else if (kind!=0xbf86 && kind!=0xbf87) continue;
        headers.emplace(i+1-distance,i);
    }
    while (pc<code.size()/4) {
        const auto start = pc;
        boundaries[start]=true;
        if (!targets.empty() && targets.begin()->first<pc) return false;
        const auto next = targets.find(pc);
        if (next!=targets.end()) {
            // One edge can keep a mask in SGPRs while the fall-through
            // path spills it and restores both halves with READLANE.
            // Reconstruct the predicate inside the fall-through guard,
            // before merging, so the bypassed wave keeps its original mask.
            if (reachable && guarded && waveSize==64) {
                const auto& incoming=next->second.s;
                for (UINT i=0;i<106;i+=2) {
                    if (incoming[i]!=Predicate || incoming[i+1]!=Predicate ||
                        state.s[i]!=Data || state.s[i+1]!=Data ||
                        state.pendingScalar[i] || state.pendingScalar[i+1]) continue;
                    body+=Mask(i)+"="+PredicateSource(i)+";\n";
                    state.s[i]=state.s[i+1]=Predicate;
                }
            }
            EndBlock();
            if (pc==epilogue.join && localWords)
                body+="GroupMemoryBarrierWithGroupSync();\n";
            if (reachable) state.Merge(next->second);
            else state=next->second;
            targets.erase(next);
            reachable=true;
            blockStart=pc;
        }
        if (headers.contains(pc) && !OpenLoop(pc,pc,0,false)) return false;
        const UINT op = Next();
        if (ended) {
            // A counted data block may follow a second S_ENDPGM.
            // Validate the terminator and its extent before skipping
            // any data, and never permit a branch into the trailer.
            if (op==0xbf810000) {
                if (!CountedTrailer(code,pc,pc)) return false;
                continue;
            }
            if (op!=0xbf9f0000) return false;
            continue;
        }
        if (!reachable && op==0xbf800000) continue;
        if (!reachable) return false;
        if (op==0xbf810000) {
            EndBlock();
            if (!loops.empty()) return false;
            if (targets.empty()) ended=true;
            else {
                // S_ENDPGM may terminate one wave before a final store
                // performed by another. Park it without skipping barriers.
                body+="if(jump<="+to_string(start)+"u) jump=~0u;\n";
                reachable=false;
                earlyExit=true;
            }
            continue;
        }
        // Forward jumps skip complete basic blocks. The branch condition
        // is uniform across a wave, including VCCZ and VCCNZ.
        BeginBlock(start);
        if (!Instruction(op) || !valid || !schedule.Consumed(start,pc) || body.size()>440000) {
            const bool reordered=schedule.Active() || !epilogue.storage.empty();
            out.rejection={reordered ? "scheduled-instruction" : "instruction",start,op};
            return false;
        }
    }
    out.rejection={"finalize"};
    if (!ended || (program.resources && !hasStore) || accessed.count()!=out.views.size() ||
        sampled!=!out.samplerBindings.empty() ||
        std::any_of(out.samplerBindings.begin(),out.samplerBindings.end(),
                    [](const auto& binding){return !binding.referenced;})) return false;
    // Each group-index range of 64 lanes has a separate vote. The
    // third barrier protects readers from resets by the next vote.
    const bool groupVote = reduces && wave==64 && x*y*z>32;
    const UINT waves=(threads+wave-1)/wave;
    if (localWords+snapshots*threads+(groupVote ? waves : 0)+
        (exchange ? threads : 0)+(ballots ? 2*waves : 0)+
        (firstActive ? waves+threads : 0)+UINT(runtimeLoop)>8192) return false;
    if (groupVote) {
        out.source =
            "groupshared uint votes["+to_string((x*y*z+63)/64)+"];\n"
            "bool anyLane(bool p,uint i){uint w=i>>6;if((i&63)==0)votes[w]=0;"
            "GroupMemoryBarrierWithGroupSync();if(p)InterlockedOr(votes[w],1u);"
            "GroupMemoryBarrierWithGroupSync();bool result=votes[w]!=0;"
            "GroupMemoryBarrierWithGroupSync();return result;}\n";
    } else if (reduces) {
        out.source = "bool anyLane(bool p,uint i){return WaveActiveAnyTrue(p);}\n";
    }
    if (exchange) out.source+="groupshared uint exchangeWords["+to_string(threads)+"];"
        "uint pickWord(uint v,uint i,uint k){exchangeWords[i]=v;GroupMemoryBarrierWithGroupSync();"
        "uint x=exchangeWords[(i&~"+Bits(wave-1)+")+k];GroupMemoryBarrierWithGroupSync();return x;}\n";
    if (ballots) out.source+="groupshared uint maskWords["+to_string(2*waves)+"];"
        "uint2 guestMask(bool p,uint i){uint w=i>>5;if(!(i&31u))maskWords[w]=0;"
        "GroupMemoryBarrierWithGroupSync();if(p)InterlockedOr(maskWords[w],1u<<(i&31u));"
        "GroupMemoryBarrierWithGroupSync();uint2 m=uint2(maskWords[w&~1u],maskWords[w|1u]);"
        "GroupMemoryBarrierWithGroupSync();return m;}\n";
    if (runtimeLoop) out.source+=
        "groupshared uint running;bool groupAny(bool a,uint i){if(i==0)running=0;"
        "GroupMemoryBarrierWithGroupSync();if(a)InterlockedOr(running,1u);"
        "GroupMemoryBarrierWithGroupSync();bool b=running!=0;GroupMemoryBarrierWithGroupSync();return b;}\n";
    if (firstActive) out.source+="groupshared uint firstIndex["+to_string(waves)+"],"
        "firstWords["+to_string(threads)+"];uint firstActiveWord(uint v,bool a,uint i){"
        "uint w=i/"+Bits(wave)+";if(i%"+Bits(wave)+"==0)firstIndex[w]=0xffffffffu;"
        "firstWords[i]=v;GroupMemoryBarrierWithGroupSync();if(a)InterlockedMin(firstIndex[w],i);"
        "GroupMemoryBarrierWithGroupSync();uint k=firstIndex[w];uint x=0;if(k<"+Bits(threads)+")"
        "x=firstWords[k];GroupMemoryBarrierWithGroupSync();return x;}\n";
    if (localWords) out.source+="groupshared uint lds["+to_string(localWords)+"];\n";
    if (readsCode) {
        // Only materialize the trailing table. Emitting the instruction
        // stream as a per-thread array would multiply its size by group size.
        const size_t first=schedule.tableStart;
        out.source+="static const uint codeWords["+to_string(program.code.size()/4-first)+"]={";
        for (size_t i=first;i<program.code.size()/4;++i) {
            UINT word=0;
            if (!ReadPod(program.code,i*4,word)) return false;
            if (i!=first) out.source+=",";
            out.source+=Bits(word);
        }
        out.source+="};\n";
    }
    // Root synthesis consumes this exact first-use order in register space 0.
    for (size_t i=0;i<out.samplers.size();++i)
        out.source+="SamplerState samp"+to_string(i)+":register(s"+to_string(i)+");\n";
    if (snapshots) out.source += "groupshared uint lanes["+to_string(snapshots)+"]["+
                                 to_string(threads)+"];\n";
    const bool direct=out.directRegister!=UINT_MAX;
    if (direct) {
        out.source+="RWByteAddressBuffer r0:register(u"+to_string(out.directRegister)+");\n";
    } else if (!out.inputs.empty()) {
        out.source+="cbuffer User:register(b0){";
        for (const auto& input : out.inputs) out.source+="uint ud"+to_string(input.index)+";";
        const UINT maskWords=translated_shader_cache::NativeUavMaskDwords(out.views);
        for (UINT i=0;i<maskWords;++i) out.source+="uint viewMask"+to_string(i)+";";
        out.source+="};\n";
    }
    out.source +=
        // Four 16-bit partial products avoid a shaderInt64 requirement.
        "uint highProduct(uint a,uint b){uint al=a&65535u,ah=a>>16,bl=b&65535u,bh=b>>16;"
        "uint m=ah*bl+((al*bl)>>16);return ah*bh+(m>>16)+(((m&65535u)+al*bh)>>16);}\n"
        "uint permute(uint a,uint b,uint s){uint r=0;[unroll]for(uint i=0;i<32;i+=8){"
        "uint k=(s>>i)&255u;uint p=k<8?((k<4?b:a)>>((k&3)*8)):"
        "k<12?(0u-(((k<10?b:a)>>(15+16*(k&1)))&1u)):k==12?0u:255u;"
        "r|=(p&255u)<<i;}return r;}\n"
        "float legacyMul(float a,float b){return a==0||b==0?0.0:a*b;}\n"
        "float median3(float a,float b,float c){return max(min(a,b),min(max(a,b),c));}\n"
        "struct Constants{uint4 words[4096];};\n";
    const bool heapRead=out.directBufferRead || out.directTextureRead;
    if (heapRead) out.source+="ByteAddressBuffer heapStrides:register(t255,space1);\n"
        "uint directCount(){return heapStrides.Load("+Bits(stride_layout::directCountOffset)+");}\n";
    if (out.directBufferRead) out.source+=
        "bool isRawBuffer(uint o){if((o&31u)||(o>>5)>=directCount())return false;"
        "uint stride=heapStrides.Load((o>>5)*4u);"
        "return stride==1u||(stride>=4u&&stride<=2048u&&(stride&3u)==0u);}\n";
    if (out.directTextureRead) out.source+=
        "bool isTexture(uint o){if((o&31u)||(o>>5)>=directCount())return false;"
        "return heapStrides.Load((o>>5)*4u)=="+Bits(stride_layout::texture2D)+";}\n"
        "uint4 measure2D(uint o,uint lod){[branch]if(!isTexture(o))return 0u;"
        "Texture2D<float4> t=ResourceDescriptorHeap[NonUniformResourceIndex(o>>5)];"
        "uint w,h,n;t.GetDimensions(lod,w,h,n);return uint4(w,h,1u,n);}\n"
        "uint4 fetch2D(uint o,int3 p){[branch]if(!isTexture(o))return 0u;"
        "Texture2D<float4> t=ResourceDescriptorHeap[NonUniformResourceIndex(o>>5)];"
        "return asuint(t.Load(p));}\n";
    std::string declarations;
    for (size_t i=0; !direct && i<out.views.size(); ++i) {
        const auto& view=out.views[i];
        const auto type=view.kind;
        const auto input=std::find_if(out.inputs.begin(),out.inputs.end(),
            [&](const auto& arg){return arg.slot==view.table;});
        if (input==out.inputs.end() || type==Kind::None || type==Kind::DwordSrv) return false;
        const auto handle="ResourceDescriptorHeap[(ud"+to_string(input->index)+
                          ">>5)+"+to_string(view.ordinal)+"]";
        if (type==Kind::UintUav || (type==Kind::Surface && !view.uint4)) {
            out.source+=StoreHelper(view,i,handle);
            if (view.alternateUav) continue;
        }
        declarations += type==Kind::Constants ? "ConstantBuffer<Constants> " :
                      type==Kind::Structured ? "ByteAddressBuffer " :
                      type==Kind::UintSrv ? "Buffer<uint> " :
                      type==Kind::BufferUav ? "RWByteAddressBuffer " :
                      type==Kind::UintUav ? "RWBuffer<uint> " :
                      type==Kind::Line ? "RWTexture1D<float4> " :
                      type==Kind::Surface ? (out.views[i].uint4 ? "RWTexture2D<uint4> " : "RWTexture2D<float4> ") :
                      type==Kind::Volume ? "RWTexture3D<float4> " : "Texture2D<float4> ";
        declarations+="r"+to_string(i)+"="+handle+";\n";
    }
    if (!direct && program.resources) out.source+="[WaveSize(32)]";
    out.source +=
        "[numthreads("+to_string(x)+","+to_string(y)+","+to_string(z)+")]"
        "void main(uint3 group:SV_GroupID,uint3 local:SV_GroupThreadID,uint lane:SV_GroupIndex){\n"
        "uint s[106],v[256]=(uint[256])0,jump=0;bool mask[108],scc=false,active=true;mask[106]=false;\n";
    if (heapRead) out.source+="uint heapOffset[26];\n";
    out.source += declarations;
    out.source += body+"}";
    out.rejection={};
    return true;
}

} // namespace pc_compat::compute_detail::rdna

namespace pc_compat::compute_detail {

using native_shader::Bytes;

bool LowerImageProgram(const native_shader::Program& program, Bytes psv, Bytes root, ImageProgram& out)
{
    out.rejection={"group"};
    UINT config=0, flags=0;
    if (!ReadPod(program.io,36,config) || !ReadPod(program.io,40,out.group) ||
        !ReadPod(program.payload,program.record+20,flags)) return false;
    const auto [x,y,z]=out.group;
    if (!x || !y || !z || x>1024 || y>1024 || z>64 || x*y*z>1024) return false;
    out.rejection={"bindings"};
    if (!ReadImageBindings(program,psv,root,out)) return false;
    out.rejection={"user-data"};
    rdna::Emitter emitter{program,out};
    return emitter.Run(config,(flags&32) ? 32 : 64);
}
} // namespace pc_compat::compute_detail
