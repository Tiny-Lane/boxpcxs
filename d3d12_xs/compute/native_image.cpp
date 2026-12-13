#include "native_image.h"
#include "native_control_flow.h"
#include "native_schedule.h"
#include "../descriptors/stride_layout.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <map>
#include <optional>

namespace pc_compat::compute_detail {
namespace {

using native_shader::Bytes;
using std::to_string;
using View = translated_shader_cache::NativeView;
using Kind = View::Kind;
// SGPRs can hold a scalar word, a lane predicate, or part of a descriptor. Keep
// these distinct and intersect definite assignments at each join.
enum Value : int {
    Unknown = -1, Data = -2, Zero = -4, Predicate = -5, Immediate = -6,
    ResourceHeap = -7, SamplerHeap = -8, Table = -64, HeapBuffer = ImageProgram::maxViews*8, HeapTexture = HeapBuffer+108,
    HeapTextureTail = HeapTexture+108
};
struct State {
    std::array<int, 108> s;
    std::array<UINT,108> literals{};
    // If every incoming edge reloads a descriptor inside this loop, a
    // prior iteration need not carry that descriptor around the latch.
    std::array<size_t,108> descriptorDefined{};
    std::bitset<256> v, conditional, uniform, packed, zero;
    // One-based age among ordered VM loads. A wait for N outstanding
    // loads retires only results older than the N youngest instructions.
    std::array<uint8_t,256> pendingBuffer{};
    bool scc = false, uniformScc = false;
    int knownScc = -1;
    std::optional<UINT> m0;
    std::bitset<108> pendingScalar;
    State() { s.fill(Unknown); }

    bool Constant(UINT src, UINT literal, UINT& value) const
    {
        if (src<106 && (s[src]==Zero || s[src]==Immediate)) value=literals[src];
        else if (src==255) value=literal;
        else return native_shader::InlineBits(src,value);
        return true;
    }

    void SetConstant(UINT dst, UINT bits)
    {
        s[dst]=bits ? Immediate : Zero;
        literals[dst]=bits;
    }

    void Merge(const State& other)
    {
        for (size_t i=0; i<s.size(); ++i) {
            descriptorDefined[i]=(std::min)(descriptorDefined[i],other.descriptorDefined[i]);
            if (s[i] == other.s[i] && (s[i]!=Immediate || literals[i]==other.literals[i])) continue;
            const auto word = [](int x) { return x==Data || x==Zero || x==Immediate; };
            s[i] = word(s[i]) && word(other.s[i]) ? Data : Unknown;
        }
        // A lane can leave a masked retry loop with a value that the
        // lanes taking the early exit never needed. Keep those definitions
        // separate from unconditional values and from never-written VGPRs.
        conditional |= other.conditional | (v ^ other.v);
        v &= other.v;
        uniform &= other.uniform;
        packed &= other.packed;
        zero &= other.zero;
        for (size_t i=0;i<pendingBuffer.size();++i) {
            auto& age=pendingBuffer[i];
            const auto incoming=other.pendingBuffer[i];
            if (!age || (incoming && incoming<age)) age=incoming;
        }
        if (knownScc!=other.knownScc) knownScc=-1;
        if (m0!=other.m0) m0.reset();
        pendingScalar |= other.pendingScalar;
        scc &= other.scc;
        uniformScc &= other.uniformScc;
    }
};

struct Emitter {
    const native_shader::Program& program;
    ImageProgram& out;
    Bytes code=program.code;
    SharedEpilogue epilogue;
    ComputeSchedule schedule;
    State state;
    std::map<size_t, State> targets;
    std::bitset<ImageProgram::maxViews> accessed;
    std::string body;
    size_t pc = 0;
    bool valid = true, reachable = true, guarded = false, hasStore = false, reduces = false;
    bool masked = false;
    UINT temp = 0;
    UINT waveSize = 0, threads = 0, snapshots = 0;
    UINT localWords = 0;
    std::array<UINT,256> snapshot{};
    bool sampled = false;
    std::bitset<ImageProgram::maxViews> floatAccess;
    size_t blockStart = 0;
    UINT repeats = 0;
    std::vector<bool> boundaries;
    // Some loops branch over their update on entry. A runtime back edge
    // must name that update exactly and close the innermost loop first.
    struct Loop {
        size_t updatePc, header;
        UINT update;
        std::array<int,108> initial;
        std::bitset<108> required;
    };
    std::vector<Loop> loops;
    bool runtimeLoop = false, firstActive = false;
    // A loop whose only entry is its first instruction needs a guard
    // even when no forward branch has been seen yet. Confirm the predicted
    // edge at decode time so a literal cannot be mistaken for a branch.
    std::map<size_t,size_t> headers;
    bool exchange = false, ballots = false, earlyExit = false;

    void RequireIdentity(UINT reg, UINT count)
    {
        for (auto& loop : loops)
            for (UINT i=reg;i<reg+count;++i)
                if (state.descriptorDefined[i]<=loop.header && loop.initial[i]==state.s[i]) loop.required.set(i);
    }

    UINT Next()
    {
        UINT word = 0;
        if (!ReadPod(code, pc*4, word)) valid = false;
        ++pc;
        return word;
    }
    static std::string V(UINT i) { return "v[" + to_string(i) + "]"; }
    static std::string S(UINT i) { return "s[" + to_string(i) + "]"; }
    static std::string Mask(UINT i) { return "mask[" + to_string(i) + "]"; }
    static std::string Bits(UINT value) { return to_string(value)+"u"; }
    std::string Read(UINT src, UINT literal)
    {
        if (src<106 && state.pendingScalar[src]) { valid=false; return {}; }
        if (src < 106 && (state.s[src]==Data || state.s[src]==Zero || state.s[src]==Immediate)) return S(src);
        if (src<106 && state.s[src]==static_cast<int>(HeapTexture+src)) {
            // The native image descriptor carries view-relative dimensions.
            // Never manufacture its guest base address, format or tile mode.
            const UINT component=src%4;
            if (component && state.s[src-component]==static_cast<int>(HeapTexture+src-component)) {
                RequireIdentity(src-component,4);
                return S(src);
            }
        }
        if (src >= 256 && src < 512 && !state.pendingBuffer[src-256] &&
            (state.v[src-256] || (masked && state.conditional[src-256]))) return V(src-256);
        if (src == 255) return Bits(literal);
        UINT value = 0;
        if (native_shader::InlineBits(src,value)) return Bits(value);
        valid = false;
        return {};
    }
    void Put(UINT dst, std::string rhs, bool packed=false)
    {
        state.v.set(dst);
        state.conditional.reset(dst);
        state.packed.set(dst,packed);
        state.zero.reset(dst);
        snapshot[dst]=0;
        state.uniform.reset(dst);
        if (masked) body += "if(active) ";
        body += V(dst)+"="+rhs+";\n";
    }

    bool Descriptor(UINT first, UINT count, Kind expected, UINT& index)
    {
        if (first+count>106 || state.s[first]<0 || state.s[first]%8) return false;
        for (UINT i=0;i<count;++i) if (state.pendingScalar[first+i]) return false;
        index = static_cast<UINT>(state.s[first])/8;
        if (index>=out.views.size()) return false;
        for (UINT i=1; i<count; ++i)
            if (state.s[first+i] != state.s[first]+static_cast<int>(i)) return false;
        if (out.views[index].kind != expected) return false;
        RequireIdentity(first,count);
        accessed.set(index);
        return true;
    }

    // A pair of adjacent four-DWORD loads must not become a synthetic
    // eight-DWORD image. Keep a distinct tag on its upper half.
    static int HeapWord(UINT first, UINT component, bool texture)
    {
        const int tag=texture ? (component<4 ? HeapTexture : HeapTextureTail) : HeapBuffer;
        return tag+static_cast<int>(first+component);
    }

    bool ScalarLoad(UINT op)
    {
        const UINT arg = Next(), kind = (op>>18)&255, dst = (op>>6)&127, base = (op&63)*2;
        if ((op&0x3e000) || (arg&0x1e00003) || base+1>=106) return false;
        const UINT scalar = arg>>25;
        // SMEM adds a signed 21-bit displacement to the original SGPR.
        // Resolve constant descriptor offsets before matching physical slots.
        UINT offset = ((arg & 0x1fffff)^0x100000u)-0x100000u;
        UINT addend = 0;
        const bool fixed = scalar==125 || (scalar<106 && state.Constant(scalar,0,addend));
        if (fixed) offset+=addend;
        if (offset%4) return false;
        if (kind == 2 || kind == 3) {
            if (state.s[base]==ResourceHeap) {
                const UINT width=1u<<kind;
                if (state.s[base+1]!=Zero || dst+width>106 || (dst&3) ||
                    fixed || scalar>=106 || state.s[scalar]!=Data || offset%32) return false;
                // Snapshot the byte offset at SMEM issue. The offset SGPR
                // may be overwritten by this very descriptor load.
                RequireIdentity(base,2);
                body+="heapOffset["+to_string(dst/4)+"]="+Read(scalar,0)+"+"+Bits(offset)+";\n";
                const bool texture=width==8;
                if (texture) {
                    out.directTextureRead=true;
                    const auto dims="dims"+to_string(temp++);
                    // GFX10 splits width-1 over two DWORDs. The host SRV
                    // already starts at its first visible mip (base=0).
                    body+="uint4 "+dims+"=measure2D(heapOffset["+to_string(dst/4)+"],0u);\n"+
                        S(dst+1)+"=(max(1u,"+dims+".x)-1u)<<30;\n"+
                        S(dst+2)+"=((max(1u,"+dims+".x)-1u)>>2)|((max(1u,"+dims+".y)-1u)<<14);\n"+
                        S(dst+3)+"=0x90000facu|((max(1u,"+dims+".w)-1u)<<16);\n";
                } else out.directBufferRead=true;
                for (UINT i=0; i<width; ++i) {
                    state.descriptorDefined[dst+i]=pc;
                    state.s[dst+i]=HeapWord(dst,i,texture);
                    state.pendingScalar.set(dst+i);
                }
                return valid;
            }
            if (!fixed || state.s[base]>Table || state.s[base+1]!=Zero || offset%32 || (dst&3)) return false;
            RequireIdentity(base,2);
            const UINT table=Table-state.s[base], width=1u<<kind;
            const auto it=std::find_if(out.views.begin(),out.views.end(),[&](const auto& v) {
                return v.table==table && v.ordinal==offset/32;
            });
            if (it==out.views.end() || dst+width>106) return false;
            const UINT index=static_cast<UINT>(it-out.views.begin());
            const auto type = out.views[index].kind;
            if (type==Kind::None) return false;
            const bool buffer=type==Kind::Constants || type==Kind::Structured ||
                              type==Kind::BufferUav || type==Kind::UintUav;
            if (width != (buffer ? 4u : 8u)) return false;
            for (UINT i=0; i<width; ++i) {
                state.s[dst+i]=static_cast<int>(8*index+i);
                state.descriptorDefined[dst+i]=pc;
            }
            for (UINT i=0; i<width; ++i) state.pendingScalar.set(dst+i);
            return true;
        }
        UINT index = 0;
        if (kind<8 || kind>12) return false;
        const bool structured = Descriptor(base,4,Kind::Structured,index);
        if (!structured && !Descriptor(base,4,Kind::Constants,index)) return false;
        const UINT width = 1u<<(kind-8);
        if (dst+width>106 || (fixed && offset>65536-width*4)) return false;
        auto& end = out.views[index].bytes;
        for (UINT i=0; i<width; ++i) state.pendingScalar.set(dst+i);
        std::string address;
        if (fixed) end = (std::max)(end, offset+width*4);
        else {
            if (scalar>=106 || state.s[scalar]!=Data) return false;
            // Capture before writing any destination, including a SOFFSET
            // which aliases the low word of this load. SMEM ignores bits 0:1.
            address="base"+to_string(temp++);
            body+="uint "+address+"=("+S(scalar)+"+"+Bits(offset)+")&~3u;\n";
        }
        const auto resource="r"+to_string(index);
        for (UINT i=0; i<width; ++i) {
            state.s[dst+i] = Data;
            const auto byte = fixed ? Bits(offset+i*4) : "("+address+"+"+Bits(i*4)+")";
            body += S(dst+i)+"=";
            if (!fixed) body += address+"<="+Bits((structured ? UINT_MAX-3 : 65532)-i*4)+"?";
            if (structured) body += resource+".Load("+byte+")";
            else body += resource+".words["+byte+">>4][("+byte+">>2)&3u]";
            body+=fixed ? ";\n" : ":0u;\n";
        }
        return true;
    }

    void PublishLoad(UINT data, UINT width, const std::string& value)
    {
        for (auto& age:state.pendingBuffer) if (age && age<64) ++age;
        for (UINT i=0;i<width;++i) {
            Put(data+i,value+(width==1 ? "" : "["+to_string(i)+"]"));
            state.pendingBuffer[data+i]=1;
        }
    }

    bool DirectBufferLoad(UINT base, UINT data, UINT addr, UINT width, UINT offset)
    {
        for (UINT i=0;i<4;++i) {
            if (state.pendingScalar[base+i] || state.s[base+i]!=HeapWord(base,i,false))
                return false;
        }
        RequireIdentity(base,4);
        const auto value="direct"+to_string(temp++);
        const auto suffix=width==1 ? std::string{} : to_string(width);
        // The t255 mirror is zero outside the direct-visible prefix. Check
        // the untyped stride and extent before indexing.
        // Snapshot the element before publishing any overlapping VGPRs.
        body+="uint"+suffix+" "+value+"=0u;{uint byteOffset=heapOffset["+to_string(base/4)+
              "],slot=byteOffset>>5,element="+Read(256+addr,0)+";[branch] if("+
              std::string(masked ? "active&&" : "")+
              "(byteOffset&31u)==0u&&slot<directCount()){uint stride=heapStrides.Load(slot*4u);"
              "[branch] if(stride>="+Bits(offset+4*width)+"&&stride<=2048u&&(stride&3u)==0u){"
              "ByteAddressBuffer raw=ResourceDescriptorHeap[NonUniformResourceIndex(slot)];"
              "uint bytes;raw.GetDimensions(bytes);if(element<bytes/stride)"+value+
              "=raw.Load"+suffix+"(element*stride+"+Bits(offset)+");}}}\n";
        PublishLoad(data,width,value);
        return valid;
    }

    bool Buffer(UINT op)
    {
        const UINT arg=Next(), data=(arg>>8)&255, base=((arg>>16)&31)*4;
        const UINT addr=arg&255, opcode=(op>>18)&127;
        const bool load=opcode>=12 && opcode<=15, atomic=opcode==50 || opcode==54 || opcode==58;
        const bool store=opcode>=28 && opcode<=31;
        const bool indexEnabled=(op&0x2000)!=0, offsetEnabled=(op&0x1000)!=0;
        const bool returns=atomic && (op&0x4000);
        constexpr UINT widths[]{1,2,4,3};
        const UINT width=atomic ? 1 : widths[opcode&3], offset=op&4095, end=offset+4*width;
        UINT index=0;
        if ((arg&0xe00000) || (op&0x38000) || (!atomic && (op&0x4000)) ||
            (offset&3) || data+width>256 ||
            (!indexEnabled && !offsetEnabled && addr)) return false;
        if (op==0xe0100000 || op==0xe01c0000) {
            // Format stores use the bound channel count. R32_UINT consumes
            // only X, even for an XYZW instruction. Validate the whole source.
            const UINT components=op==0xe0100000 ? 1 : 4;
            if (arg>>24!=128 || data+components>256 || !Descriptor(base,4,Kind::UintUav,index)) return false;
            for (UINT i=0;i<components;++i) if (!state.v[data+i] || state.pendingBuffer[data+i]) return false;
            out.views[index].bytes=4;
            if (masked) body+="if(active) ";
            body+="r"+to_string(index)+"[0]="+V(data)+";\n";
            hasStore=true;
            return true;
        }
        if (!store && !load && !atomic) return false;
        if (base<106 && state.s[base]>=HeapBuffer)
            return load && indexEnabled && !offsetEnabled && (arg>>24)==128 &&
                   DirectBufferLoad(base,data,addr,width,offset);
        if (atomic && indexEnabled && !offsetEnabled && !offset && arg>>24==128 &&
            Descriptor(base,4,Kind::UintUav,index)) {
            auto& view=out.views[index];
            view.variableAddress=true;
            const auto r="r"+to_string(index), id=to_string(temp++);
            const auto element=Read(256+addr,0), operand=Read(256+data,0);
            body+="uint count"+id+";"+r+".GetDimensions(count"+id+");\n";
            if (returns) body+="uint old"+id+"=0u;\n";
            body+="if("+std::string(masked ? "active&&" : "")+element+"<count"+id+") "+
                (opcode==58 ? "InterlockedOr(" : opcode==54 ? "InterlockedMin(" : "InterlockedAdd(")+r+"["+element+"],"+operand+
                (returns ? ",old"+id : "")+");\n";
            if (returns) PublishLoad(data,1,"old"+id);
            hasStore=true;
            return valid;
        }
        if (!(load && Descriptor(base,4,Kind::Structured,index)) &&
            !Descriptor(base,4,Kind::BufferUav,index)) return false;
        auto& view=out.views[index];
        const bool structured=view.stride!=1;
        if ((structured && end>view.stride) || (!structured && indexEnabled)) return false;
        const std::string resource="r"+to_string(index);
        const auto id=to_string(temp++);
        std::string address=Bits(offset), condition;
        const UINT scalar=arg>>24;
        if (!indexEnabled && !offsetEnabled && scalar==128) {
            view.bytes=(std::max)(view.bytes,end);
        } else {
            view.variableAddress=true;
            // Structured buffers are published as raw views. Keep the
            // element check before multiplication so a large guest index
            // cannot wrap to the first element. Snapshot all inputs since
            // the address VGPR can also be the first result register.
            if (scalar!=128 && (scalar>=106 || structured)) return false;
            std::string off=offsetEnabled ? Read(256+addr+UINT(indexEnabled),0) : "0u";
            if (scalar!=128) {
                const auto so=Read(scalar,0);
                condition=off+"<=~"+so+"&&";
                off="("+off+"+"+so+")";
            }
            const auto n="bytes"+id, at="addr"+id, ok="inside"+id;
            body+="uint "+n+";"+resource+".GetDimensions("+n+");\n";
            const auto element=indexEnabled ? Read(256+addr,0) : "0u";
            if (structured) {
                condition+=element+"<"+n+"/"+Bits(view.stride)+"&&"+off+"<="+Bits(view.stride-end);
                address=element+"*"+Bits(view.stride)+"+"+address;
            } else condition+=n+">="+Bits(end)+"&&"+off+"<="+n+"-"+Bits(end);
            body+="bool "+ok+"="+condition+"&&("+off+"&3u)==0;uint "+at+"="+address+"+"+off+";\n";
            condition=ok;
            address=at;
        }
        const auto suffix=width==1 ? std::string{} : to_string(width);
        if (load) {
            const auto value="loaded"+id;
            body+="uint"+suffix+" "+value+"=0u;\n";
            if (masked) condition=condition.empty() ? "active" : "active&&"+condition;
            if (!condition.empty()) body+="if("+condition+") ";
            body+=value+"="+resource+".Load"+suffix+"("+address+");\n";
            PublishLoad(data,width,value);
            return valid;
        }
        if (returns) body+="uint old"+id+"=0u;\n";
        if (masked) condition=condition.empty() ? "active" : "active&&"+condition;
        if (!condition.empty()) body+="if("+condition+") ";
        if (atomic) {
            body+=resource+(opcode==58 ? ".InterlockedOr(" : opcode==54 ? ".InterlockedMin(" : ".InterlockedAdd(")+address+","+Read(256+data,0);
            if (returns) body+=",old"+id;
            body+=");\n";
            if (returns) {
                Put(data,"old"+id);
                state.pendingBuffer[data]=1;
            }
        } else {
            body+=resource+".Store"+suffix+"("+address+",uint"+suffix+"(";
            for (UINT i=0;i<width;++i) body+=(i ? "," : "")+Read(256+data+i,0);
            body+="));\n";
        }
        hasStore=true;
        return valid;
    }

    bool Sample2D(UINT op, UINT arg)
    {
        const UINT coord=arg&255, dst=(arg>>8)&255, base=((arg>>16)&31)*4, ss=((arg>>21)&31)*4;
        UINT index = 0;
        if ((arg>>26) || dst>252 || ss>102 || out.samplers.size()!=1 ||
            !Descriptor(base,8,Kind::Texture2D,index)) return false;
        // The inline SQ_IMG_SAMP words and the registered root sampler
        // must describe the same ordinary, non-comparison filter.
        for (UINT i=ss;i<ss+4;++i)
            if (state.s[i]!=Zero && state.s[i]!=Immediate) return false;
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
        if (op==0xf0900f08) {
            if (coord>253) return false;
            sample=texture+".SampleLevel(samp,asfloat(uint2("+Read(256+coord,0)+","+
                   Read(257+coord,0)+")),asfloat("+Read(258+coord,0)+"))";
        } else {
            const UINT channel=(op>>8)&15;
            const bool offset=(op&0x400000)!=0, separate=(op&2)!=0;
            if (!std::has_single_bit(channel) || spec.minLod!=0) return false;
            const UINT nsa=separate ? Next() : 0;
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
        body += "uint4 "+name+"=asuint("+sample+");\n";
        for (UINT i=0;i<4;++i) Put(dst+i,name+"["+to_string(i)+"]");
        sampled=true;
        return valid;
    }

    // SV_GroupIndex is the guest lane number for a single complete wave.
    // Cache each immutable source version once, even when a later read
    // selects another lane. All barriers must be reached by every thread.
    std::string Lanes(UINT reg)
    {
        if (!state.v[reg] || state.pendingBuffer[reg] || masked || guarded || !targets.empty() ||
            threads!=waveSize) {
            valid=false;
            return {};
        }
        auto& slot=snapshot[reg];
        if (!slot) {
            slot=++snapshots;
            if (snapshots*threads>8192) { valid=false; return {}; }
            body += "lanes["+to_string(slot-1)+"][lane]="+V(reg)+";GroupMemoryBarrierWithGroupSync();\n";
        }
        return "lanes["+to_string(slot-1)+"]";
    }

    bool Swizzle(UINT op)
    {
        const UINT arg=Next(), dst=arg>>24;
        if (arg&0xffff00) return false;
        const auto source=Lanes(arg&255);
        std::string location;
        if (op&0x8000) {
            location="(lane&~3u)|(("+Bits(op&255)+">>((lane&3u)*2u))&3u)";
        } else {
            location="(lane&~31u)|(((lane&"+Bits(op&31)+")|"+Bits((op>>5)&31)+")^"+
                     Bits((op>>10)&31)+")";
        }
        Put(dst,source+"["+location+"]");
        return valid;
    }

    bool LocalMemory(UINT op)
    {
        const UINT kind=(op>>18)&255;
        const bool load=kind>=54 && kind<=56;
        const bool atomic=kind==7 || kind==10 || kind==32 || kind==48;
        if (!localWords || (!load && !atomic && (kind<13 || kind>15)) || (op&0x30000)) return false;
        const auto arg=Next();
        const UINT addr=arg&255, first=(arg>>8)&255, second=(arg>>16)&255, dst=arg>>24;
        const bool pair=!atomic && kind!=13 && kind!=54;
        if (atomic ? ((kind!=48 && second) || ((kind==7 || kind==10) && dst)) :
            load ? (first || second || (pair && dst==255)) : (dst || (!pair && second))) return false;
        // DS_READ2 and DS_WRITE2 encode two independent dword offsets.
        // The ST64 variants scale each by 64 dwords, not 64 bytes.
        const UINT scale=(kind==15 || kind==56) ? 256 : 4;
        const UINT offsets[]{pair ? (op&255)*scale : op&65535, ((op>>8)&255)*scale};
        const auto base="ldsBase"+to_string(temp++);
        body+="uint "+base+"="+Read(256+addr,0)+";\n";
        for (UINT i=0;i<(pair ? 2u : 1u);++i) {
            const UINT off=offsets[i];
            if (off%4 || off>=localWords*4) return false;
            const auto ok="("+base+"&3u)==0&&"+base+"<"+Bits(localWords*4-off);
            const auto at="lds[("+base+"+"+Bits(off)+")>>2]";
            if (kind==7 || kind==10) {
                body+="if("+std::string(masked ? "active&&" : "")+ok+") "+
                      (kind==7 ? "InterlockedMin(" : "InterlockedOr(")+
                      at+","+Read(256+first,0)+");\n";
            } else if (atomic) {
                // The previous value is written after reading both operands.
                // In particular DATA1 and VDST can be the same VGPR.
                const auto old="previous"+to_string(temp++);
                body+="uint "+old+"=0u;if("+std::string(masked ? "active&&" : "")+ok+") ";
                body+=std::string(kind==32 ? "InterlockedAdd(" : "InterlockedCompareExchange(")+
                      at+","+Read(256+first,0)+","+(kind==48 ? Read(256+second,0)+"," : "")+old+");\n";
                Put(dst,old,true);
            } else if (load) {
                // Capture the complete address before a destination clobbers it.
                Put(dst+i,"("+ok+")?"+at+":0u");
            } else {
                body+="if("+std::string(masked ? "active&&" : "")+ok+") "+at+"="+
                      Read(256+(i ? second : first),0)+";\n";
            }
        }
        return valid;
    }

    bool DirectImage(UINT op, UINT arg, UINT base)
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

    static std::string SwizzleMask(UINT mask)
    {
        std::string channels;
        for (UINT i=0;i<4;++i) if (mask&(1u<<i)) channels+="xyzw"[i];
        return channels;
    }

    bool Image(UINT op)
    {
        const UINT arg = Next(), data = (arg>>8)&255, addr = arg&255, base = ((arg>>16)&31)*4;
        if (base<106 && state.s[base]>=HeapTexture) return DirectImage(op,arg,base);
        if (op==0xf0900f08 || (op&~0x00400f02u)==0xf11c0008) return Sample2D(op,arg);
        UINT index = 0;
        const bool separate = (op&2)!=0;
        const bool mip = (op&0x40000)!=0;
        if ((op&0xfffbf0fd)==0xf0001008 && !(arg&0xbfe00000)) {
            const UINT mask = (op>>8)&15;
            const bool packed = (arg>>30)!=0;
            const bool srv = Descriptor(base,8,Kind::Texture2D,index);
            if (!mask || (!srv && (mip || !Descriptor(base,8,Kind::Surface,index))) ||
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
            UINT dst = data;
            for (UINT i=0; i<4; ++i) if (mask & (1u<<i)) {
                if (dst>=256) return false;
                Put(dst++,name+"["+to_string(i)+"]");
            }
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
    // DPP8 and DPP16 operate within an aligned host half-wave. EXEC is
    // guest state: every host lane participates before a masked write.
    bool AddPermuted(UINT op, UINT dst, UINT src)
    {
        if (threads%32 || !program.resources) return false;
        const UINT ext=Next(), ctrl=(ext>>8)&511;
        const auto a=Read(256+(ext&255),0), b=Read(256+((op>>9)&255),0);
        std::string pick, inside;
        const bool row=src==250;
        if (!row) {
            pick="(l&24u)|((" +Bits(ext>>8)+">>((l&7u)*3u))&7u)";
        } else {
            if ((ext&0xfff20000u)!=0xff000000u) return false;
            if (ctrl==0x140 || ctrl==0x141) pick="l^"+Bits(ctrl==0x140 ? 15 : 7);
            else if (ctrl>0x110 && ctrl<0x120) {
                inside="(l&15u)>="+Bits(ctrl&15);
                pick="(l-"+Bits(ctrl&15)+")&31u";
            } else return false;
        }
        const bool inactive=row ? (ext&0x40000)!=0 : src==234;
        const bool zero=row && (ext&0x80000)!=0;
        if ((!inside.empty() && !zero) && !state.v[dst]) return false;
        body+="{uint l=WaveGetLaneIndex(),k="+pick+";uint value=WaveReadLaneAt("+a+",k);";
        if (!inactive) body+="if(!WaveReadLaneAt(active,k))value=0u;";
        if (!inside.empty()) body+="if(!("+inside+"))value=0u;";
        if (!inside.empty() && !zero) body+="if("+inside+")";
        Put(dst,b+"+value",true);
        body+="}\n";
        return valid;
    }

    bool Vector(UINT op)
    {
        if ((op>>16)==0xcc20) {
            // V_FMA_MIX_F32 selects the width of each source separately.
            // In this encoding NEG_HI means absolute value, before NEG.
            const UINT fields=Next(), half=((fields>>27)&3)|((op>>12)&4);
            std::array<std::string,3> values;
            std::optional<UINT> literal;
            for (UINT i=0;i<3;++i) {
                const UINT reg=(fields>>(9*i))&511;
                if (reg==255 && !literal) literal=Next();
                auto input=Read(reg,literal.value_or(0));
                if ((half>>i)&1) {
                    if (reg<256 && reg>=106) return false;
                    input="f16tof32("+input+(((op>>(11+i))&1) ? ">>16)" : "&65535u)");
                } else input="asfloat("+input+")";
                if ((op>>(8+i))&1) input="abs("+input+")";
                if ((fields>>(29+i))&1) input="-"+input;
                values[i]=std::move(input);
            }
            auto result="mad("+values[0]+","+values[1]+","+values[2]+")";
            if (op&0x8000) result="saturate("+result+")";
            Put(op&255,"asuint("+result+")");
            return valid;
        }
        const bool extended = (op>>26)==0x35;
        const UINT tag = op>>25;
        const bool unary = tag==63, compare = tag==62;
        const UINT kind = extended ? (op>>16)&1023 : unary ? 0x180+((op>>9)&255) :
                          compare ? (op>>17)&255 : 0x100+tag;
        if (kind==0x180) {
            if (extended) {
                size_t at = (pc-1)*4;
                if (!native_shader::SkipVectorNop(code,at)) return false;
                pc = at/4+1;
            }
            return true;
        }
        const UINT dst = extended ? op&255 : compare ? 106 : (op>>17)&255;
        const UINT arg = extended ? Next() : op;
        const UINT a = arg&511, b = (arg>>9)&511, c = (arg>>18)&511;
        const UINT absMask = extended ? (op>>8)&7 : 0, neg = extended ? arg>>29 : 0;
        const bool clamp = extended && (op&0x8000);
        if (!extended && kind==0x125 && (a==233 || a==234 || a==250))
            return AddPermuted(op,dst,a);
        if (kind==0x377 || kind==0x378) {
            if ((op&0xb700) || (arg>>27) || a<256 || b==255 || c==255 ||
                !program.resources || threads%32) return false;
            // Select an element from this row of 16 or its sibling.
            const auto source=Read(a,0), lo=Read(b,0), hi=Read(c,0);
            const bool fetchInactive=op&0x800, bound=op&0x4000;
            body+="{uint l=WaveGetLaneIndex(),sel=(l&8u)?"+hi+":"+lo+";"
                  "uint k=((l&16u)^"+Bits(kind==0x378 ? 16 : 0)+")|((sel>>((l&7u)*4u))&15u);"
                  "uint value=WaveReadLaneAt("+source+",k);";
            if (!fetchInactive) {
                if (bound) body+="if(!WaveReadLaneAt(active,k))value=0u;";
                else body+="if(WaveReadLaneAt(active,k))";
            }
            Put(dst,"value",true);
            body+="}\n";
            return valid;
        }
        if (kind==0x360) {
            UINT lane=0;
            if ((op&0xff00) || dst>=106 || a<256 || (arg>>18) ||
                !native_shader::InlineBits(b,lane) || lane>=waveSize) return false;
            std::string word;
            if (!masked && !guarded && threads==waveSize && loops.empty())
                word=Lanes(a-256)+"["+Bits(lane)+"]";
            else {
                if (threads%waveSize) return false;
                EndBlock();
                exchange=true;
                word="picked"+to_string(temp++);
                // READLANE ignores EXEC. Publish all lanes of each guest
                // wave and rendezvous again before scratch can be reused.
                body+="uint "+word+"=pickWord("+Read(a,0)+",lane,"+Bits(lane)+");\n";
                BeginBlock(pc-2);
            }
            state.s[dst]=Data;
            body += S(dst)+"="+word+";\n";
            return valid;
        }
        if (kind==0x365 || kind==0x366) {
            const UINT high=kind-0x365;
            if (!(op&0xff00) && !(arg>>18) && a==193 && b!=255 && waveSize==64) {
                // MBCNT of all ones counts preceding lanes, independent of EXEC.
                Put(dst,Read(b,0)+(high ? "+((lane&63u)>32u?(lane&31u):0u)" : "+min(lane&63u,32u)"),true);
                return valid;
            }
            if ((op&0xff00) || (arg>>18) || a>=108 || a%2!=high || b==255) return false;
            const auto counts=CountMask(a-high);
            const auto pos=high ? "(lane&63u)>32u?(lane&31u):0u" : "min(lane&63u,32u)";
            // Avoid a shift of 32. Lane 32 includes all of the low half.
            const auto prefix="prefix"+to_string(temp++);
            body+="uint "+prefix+"="+pos+";\n";
            Put(dst,Read(b,0)+"+countbits("+counts+(high ? ".y" : ".x")+
                "&("+prefix+"==32u?~0u:(1u<<("+prefix+"&31u))-1u))",true);
            return valid;
        }
        const UINT scale = extended ? (arg>>27)&3 : 0;
        if (extended && (op&0x7800)) return false;
        const bool single = unary || (kind>=0x180 && kind<0x200);
        if (unary && a==249 && (kind==0x187 || kind==0x188)) {
            // SDWA, DWORD source with DST_UNUSED_PAD. The selected byte
            // or halfword receives the low result bits, other bits clear.
            const UINT extra=Next(), select=(extra>>8)&7;
            if ((extra&~0x7ffu)!=0x60000 || select>=6) return false;
            const bool byte=select<4;
            const auto input="asfloat("+Read(256+(extra&255),0)+")";
            const auto cast=kind==0x187 ? "uint("+input+")" : "asuint(int("+input+"))";
            Put(dst,"("+cast+"&"+Bits(byte ? 255 : 65535)+")<<"+
                Bits(byte ? select*8 : (select-4)*16),true);
            return valid;
        }
        if (extended && single && (b || c || (absMask&6) || (neg&6))) return false;
        const UINT literal = (a==255 || (extended && (b==255 || c==255)) || kind==0x12d) ? Next() : 0;
        auto value = [&](UINT src, UINT bit) {
            std::string word = Read(src,literal);
            if (absMask&bit) word = "("+word+"&0x7fffffffu)";
            if (neg&bit) word = "("+word+"^0x80000000u)";
            return word;
        };
        if (kind==0x1c3) {
            // V_MOVRELS indexes the source register with M0. Only use a
            // proven constant index and check the actual register read.
            if (a<256 || !state.m0 || absMask || neg || clamp || scale) return false;
            // As in LARP indexed_read, a proven out-of-range index
            // produces zero. Unknown indices and uninitialized VGPRs fail.
            if (*state.m0>=512-a) {
                Put(dst,"0u",true);
                return true;
            }
            const UINT source=a-256+*state.m0;
            if (!state.v[source]) return false;
            Put(dst,V(source),state.packed[source]);
            return valid;
        }
        const auto first = value(a,1);
        if (kind==0x1c2) {
            // V_MOVRELD only redirects the destination. An unknown M0
            // cannot justify marking any particular register as written.
            if (a<256 || !state.m0 || *state.m0>=256-dst || absMask || neg || clamp || scale) return false;
            Put(dst+*state.m0,first,state.packed[a-256]);
            return valid;
        }
        if (kind==0x1e5) {
            if (a<256 || !state.v[a-256] || !state.v[dst] || absMask || neg || clamp || scale) return false;
            const auto saved="swap"+to_string(temp++);
            const bool packed=state.packed[dst];
            body+="uint "+saved+"="+V(dst)+";\n";
            Put(dst,first,state.packed[a-256]);
            Put(a-256,saved,packed);
            return valid;
        }
        const auto uniform = [&](UINT reg) { return reg<256 || state.uniform[reg-256]; };
        const bool uniformInputs = !masked && uniform(a) &&
            (single || uniform(extended ? b : 256+((op>>9)&255))) &&
            (kind!=0x140 && kind!=0x141 && kind!=0x14b && kind!=0x151 && kind!=0x154 && kind!=0x157 || uniform(c)) &&
            (kind!=0x11f && kind!=0x12b || state.uniform[dst]);
        if (kind==0x181) {
            if (clamp || scale || absMask || neg) return false;
            // A zero-filled word may be the other arm of a packed store.
            const bool zero=a==128 || (a>=256 && state.zero[a-256]);
            Put(dst,first,zero || (a>=256 && state.packed[a-256]));
            state.zero.set(dst,zero);
            if (uniformInputs) state.uniform.set(dst);
            return valid;
        }
        if (kind==0x182) {
            // An unmasked guest wave64 can span two host waves. Host
            // WaveReadLaneFirst would select guest lane 32 for the second half.
            if (a<256 || dst>=106 || neg || absMask || clamp || scale) return false;
            std::string word=first;
            if (!state.uniform[a-256]) {
                if (!masked && !guarded && threads==waveSize) word=Lanes(a-256)+"[0]";
                else {
                    EndBlock();
                    firstActive=true;
                    word="broadcast"+to_string(temp++);
                    body+="uint "+word+"=firstActiveWord("+first+",active&&jump<="+
                          to_string(pc-1)+"u,lane);\n";
                    BeginBlock(pc-1);
                }
            }
            state.s[dst]=Data;
            body += S(dst)+"="+word+";\n";
            return valid;
        }
        const std::string x = "asfloat("+first+")";
        const auto second = single ? std::string{} : value(extended ? b : 256+((op>>9)&255),2);
        const std::string y = "asfloat("+second+")";
        std::string expr;
        if (kind<0x100) {
            // On gfx10 a CMPX writes EXEC directly. A regular comparison
            // only writes a predicate, clearing bits for inactive lanes.
            const bool update = (kind&16)!=0, signedInt = (kind&0xe0)==0x80;
            const bool integer = signedInt || (kind&0xe0)==0xc0;
            if ((kind>=32 && !integer) || clamp || scale || (extended && (c || (neg&4) || (absMask&4))) ||
                (integer && (absMask || neg)) ||
                (update ? (extended && dst!=126) : (dst>106 || (dst&1)))) return false;
            // Float predicates 8..15 are the complements of 7..0,
            // including unordered NaN cases. Negate the ordered test.
            const UINT codeBits=kind&15;
            const bool invert=!integer && codeBits>=8;
            const UINT relation=invert ? 15-codeBits : codeBits;
            const char* test = relation==1 ? "<" : relation==2 ? "==" : relation==3 ? "<=" :
                               relation==4 ? ">" : relation==5 ? "!=" : relation==6 ? ">=" : nullptr;
            if (integer && !test) return false;
            if (!relation) expr="false";
            else if (relation==7) expr="(!isnan("+x+")&&!isnan("+y+"))";
            else if (signedInt) expr = "asint("+first+")"+test+"asint("+second+")";
            else expr = (integer ? first : x)+test+(integer ? second : y);
            if (!integer && relation==5)
                expr = "("+x+"<"+y+"||"+x+">"+y+")"; // ordered not equal
            if (invert) expr = "!("+expr+")";
            if (update) {
                masked = true;
                body += "active=active&&("+expr+");\n";
            } else {
                state.s[dst] = state.s[dst+1] = Predicate;
                body += Mask(dst)+"=active&&("+expr+");\n";
            }
            return valid;
        }
        if (kind==0x344 || kind==0x346 || kind==0x347 || kind==0x36d || kind==0x36f ||
            kind==0x371 || kind==0x372 || kind==0x148 || kind==0x153) {
            if (clamp || absMask || neg || scale) return false;
            const auto third=Read(c,literal);
            switch (kind) {
            case 0x148: expr="("+first+">>("+second+"&31u))&((1u<<("+third+"&31u))-1u)"; break;
            case 0x153: expr="min(min("+first+","+second+"),"+third+")"; break;
            case 0x344: expr="permute("+first+","+second+","+third+")"; break;
            case 0x346: expr="("+first+"<<("+second+"&31u))+"+third; break;
            case 0x347: expr="("+first+"+"+second+")<<("+third+"&31u)"; break;
            case 0x36d: expr=first+"+"+second+"+"+third; break;
            case 0x36f: expr="("+first+"<<("+second+"&31u))|"+third; break;
            case 0x371: expr="("+first+"&"+second+")|"+third; break;
            case 0x372: expr=first+"|"+second+"|"+third; break;
            }
            Put(dst,expr,true);
            return valid;
        }
        switch (kind) {
        case 0x101: {
            const UINT mask = extended ? c : 106;
            if (mask>106 || (mask&1) || state.s[mask]!=Predicate || state.s[mask+1]!=Predicate ||
                clamp || (absMask&4) || (neg&4) || scale) return false;
            const auto packed = [&](UINT reg) {
                return reg>=256 ? state.packed[reg-256] : reg==255 || (reg>=128 && reg<=208);
            };
            Put(dst,Mask(mask)+"?"+second+":"+first,!absMask && !neg &&
                packed(a) && packed(extended ? b : 256+((op>>9)&255)));
            return valid;
        }
        case 0x103: expr=x+"+"+y; break;
        case 0x104: expr=x+"-"+y; break;
        case 0x105: expr=y+"-"+x; break;
        case 0x107: expr="legacyMul("+x+","+y+")"; break;
        case 0x108: expr=x+"*"+y; break;
        case 0x10f: expr="min("+x+","+y+")"; break;
        case 0x110: expr="max("+x+","+y+")"; break;
        case 0x111: case 0x112: case 0x16a:
            if (absMask || neg || clamp || scale || (extended && c)) return false;
            if (kind==0x16a) expr="highProduct("+first+","+second+")";
            else expr="asuint("+std::string(kind==0x111 ? "min" : "max")+
                      "(asint("+first+"),asint("+second+")))";
            Put(dst,expr,true);
            return valid;
        case 0x1b7:
            if (absMask || neg || clamp || scale) return false;
            Put(dst,"~"+first,true);
            return valid;
        case 0x118:
            if (absMask || neg || clamp || scale || (extended && c)) return false;
            Put(dst,"asuint(asint("+second+")>>("+first+"&31u))",true);
            return valid;
        case 0x113: case 0x114: case 0x116: case 0x11a: case 0x11b: case 0x11c:
        case 0x11d: case 0x125: case 0x126: case 0x127: case 0x169:
            if (absMask || neg || clamp || scale || (extended && c)) return false;
            if (kind==0x113 || kind==0x114)
                expr=(kind==0x113 ? "min(" : "max(")+first+","+second+")";
            else if (kind==0x116 || kind==0x11a)
                expr=second+(kind==0x116 ? ">>(" : "<<(")+first+"&31u)";
            else if (kind==0x126) expr=first+"-"+second;
            else expr=second+(kind==0x11b ? "&" : kind==0x11c ? "|" : kind==0x11d ? "^" :
                              kind==0x125 ? "+" : kind==0x169 ? "*" : "-")+first;
            Put(dst,expr,true);
            return valid;
        case 0x128: {
            // V_ADD_CO_CI_U32 consumes VCC before writing it. Save both
            // results before overwriting an aliased operand or carry bit.
            if (extended || state.s[106]!=Predicate || state.s[107]!=Predicate) return false;
            const auto sum="add"+to_string(temp++);
            body += "uint "+sum+"="+first+"+"+second+"+uint(mask[106]);\n";
            body += "mask[106]=active&&("+sum+"<"+first+"||("+sum+"=="+first+"&&mask[106]));\n";
            Put(dst,sum,true);
            return valid;
        }
        case 0x11f:
        case 0x12b:
            if (!state.v[dst]) return false;
            expr="mad("+x+","+y+",asfloat("+V(dst)+"))";
            break;
        case 0x12d:
            if (extended || a==255) return false;
            expr="mad("+x+","+y+",asfloat("+Bits(literal)+"))";
            break;
        case 0x140: case 0x141: {
            // V_MAD rounds the product separately from the sum. Do not
            // let DXC fuse the two steps into a single V_FMA.
            const auto product="product"+to_string(temp++);
            body+="precise float "+product+"="+(kind==0x140 ? "legacyMul("+x+","+y+")" : x+"*"+y)+";\n";
            expr=product+"+asfloat("+value(c,4)+")";
            break;
        }
        case 0x14b: expr="mad("+x+","+y+",asfloat("+value(c,4)+"))"; break;
        case 0x151: expr="min(min("+x+","+y+"),asfloat("+value(c,4)+"))"; break;
        case 0x154: expr="max(max("+x+","+y+"),asfloat("+value(c,4)+"))"; break;
        case 0x157: expr="median3("+x+","+y+",asfloat("+value(c,4)+"))"; break;
        case 0x185: expr="float(asint("+first+"))"; break;
        case 0x186: expr="float("+first+")"; break;
        case 0x187: case 0x188:
            if (clamp || scale) return false;
            Put(dst,kind==0x187 ? "uint("+x+")" : "asuint(int("+x+"))",true);
            if (uniformInputs) state.uniform.set(dst);
            return valid;
        case 0x191: expr="float("+first+"&255u)"; break;
        case 0x1a0: expr="frac("+x+")"; break;
        case 0x1a1: expr="trunc("+x+")"; break;
        case 0x1a2: expr="ceil("+x+")"; break;
        case 0x1a3: expr="round("+x+")"; break;
        case 0x1a5: expr="exp2("+x+")"; break;
        case 0x1a7: expr="log2("+x+")"; break;
        case 0x1aa: case 0x1ab: expr="rcp("+x+")"; break;
        case 0x1ae: expr="rsqrt("+x+")"; break;
        case 0x1b3: expr="sqrt("+x+")"; break;
        case 0x1b6: expr="cos(6.283185307179586f*"+x+")"; break;
        default: return false;
        }
        if (scale) expr="("+expr+")*"+(scale==1 ? "2.0" : scale==2 ? "4.0" : "0.5");
        if (clamp) expr="saturate("+expr+")";
        Put(dst,"asuint("+expr+")");
        if (uniformInputs) state.uniform.set(dst);
        return valid;
    }

    void EndBlock()
    {
        if (guarded) body += "}\n";
        guarded = false;
    }

    void BeginBlock(size_t start)
    {
        if (guarded || (targets.empty() && loops.empty() && !earlyExit)) return;
        body+="if(jump<="+to_string(start)+"u){\n";
        guarded=true;
    }

    std::string CountMask(UINT src)
    {
        if (waveSize!=64 || threads%64) { valid=false; return {}; }
        ballots=true;
        EndBlock();
        const auto name="ballot"+to_string(temp++);
        body+="uint2 "+name+"=guestMask("+PredicateSource(src)+",lane);\n";
        BeginBlock(pc-1);
        return name;
    }

    bool CloseLoop(size_t target, UINT kind)
    {
        const bool vcc=kind==6 || kind==7;
        if (schedule.Active()) {
            if (kind!=2 || loops.empty() || loops.back().header!=target ||
                headers.at(target)!=pc-1) return false;
            EndBlock();
            const auto& loop=loops.back();
            for (UINT i=0;i<106;++i)
                if (loop.required[i] && state.s[i]!=loop.initial[i]) return false;
            const auto id=to_string(target);
            body+="repeat"+id+"=jump<="+to_string(pc-1)+"u;"
                  "if(repeat"+id+")jump="+id+"u;}while(groupAny(repeat"+id+",lane));\n";
            loops.pop_back();
            reachable=false;
            return true;
        }
        if (loops.empty() || target!=loops.back().updatePc ||
            (vcc ? state.s[106]!=Predicate || state.s[107]!=Predicate : !state.scc)) return false;
        const Loop edge=loops.back();
        const bool predicate=(edge.update>>16)==0x87fe;
        // The loop either removes completed lanes from a saved EXEC or
        // compares a scalar countdown with zero. Reject other back edges.
        UINT prev=0, prior=0;
        if (pc<3 || !ReadPod(code,(pc-2)*4,prev) ||
            !ReadPod(code,(pc-3)*4,prior)) return false;
        if (!edge.update) {
            if (headers.at(target)!=pc-1 || (!vcc && kind!=4)) return false;
        } else if (predicate) {
            const UINT mask=(edge.update>>8)&255;
            if (kind!=5 || prev!=(0x8a807e00u|(mask<<16)|mask)) return false;
        } else {
            const UINT counter=prev&255;
            if (kind!=4 || (prev>>8)!=0xbf0680 || counter>=106 ||
                prior!=(0x8100c100u|(counter<<16)|counter)) return false;
        }
        EndBlock();
        // Every host wave participates in the vote. A finished guest wave
        // parks at the exit PC while its peers continue their own work.
        const auto id=to_string(edge.header);
        body+="bool take"+id+"=anyLane("+(vcc ? "mask[106]" : "scc")+",lane);\n";
        body+="repeat"+id+"=jump<="+to_string(pc-1)+"u&&"+(kind&1 ? "" : "!")+"take"+id+";\n";
        body+="if(repeat"+id+"){\n";
        State exit=state;
        if (edge.update && !ScalarBinary(edge.update)) return false;
        for (UINT i=0;i<106;++i) if (edge.required[i] && state.s[i]!=edge.initial[i]) return false;
        state=exit;
        state.knownScc=-1;
        body+="jump="+id+"u;}else{jump=max(jump,"+to_string(pc)+"u);}\n";
        body+="}while(groupAny(repeat"+id+",lane));\n";
        loops.pop_back();
        blockStart=pc;
        return true;
    }

    bool Preheader(size_t target)
    {
        const size_t start=pc;
        size_t update=0;
        UINT instruction=0;
        while (pc<target) {
            boundaries[pc]=true;
            const UINT word=Next();
            if ((word>>16)==0xbf80) continue;
            if (instruction) return false;
            update=pc-1;
            instruction=word;
        }
        if (!instruction) return true;
        const UINT reg=instruction&255;
        const UINT step=(instruction>>8)&255;
        const bool add=(instruction>>23)==0x102 && reg<106 && ((instruction>>16)&127)==reg;
        // Constant updates such as -4 select a different group of VGPRs
        // through M0 on each pass. Keep the proven unroll path for them.
        UINT value=0;
        if (add && step!=129 && state.Constant(reg,0,value) && state.Constant(step,0,value) && step!=255) {
            blockStart=start;
            return true;
        }
        const bool induction=add && step==129;
        const bool predicate=(instruction>>16)==0x87fe;
        if (!predicate && !induction) return false;
        if (induction && state.s[reg]!=Data && state.s[reg]!=Immediate && state.s[reg]!=Zero)
            return false;
        return OpenLoop(update,target,instruction,induction);
    }

    bool OpenLoop(size_t update, size_t target, UINT instruction, bool induction)
    {
        if (loops.size()>=8 || waveSize!=64) return false;
        EndBlock();
        // The update is physically before the header but runs only on
        // subsequent visits. Guard effects even if the first visit is full.
        if ((instruction>>16)==0x87fe) masked=true;
        runtimeLoop=reduces=true;
        loops.push_back({update,target,instruction,state.s,{}});
        body+="bool repeat"+to_string(target)+";[loop] do{\n";
        // A register carried around the loop can change after its first
        // iteration. Refrain from folding its initial numeric value.
        for (size_t i=0;i<state.s.size();++i) {
            // Zero is also the upper word of a table address. Preserve
            // that identity, but never fold a zero-initialized counter.
            const bool tableHigh=i && (state.s[i-1]<=Table || state.s[i-1]==ResourceHeap);
            if (state.s[i]==Immediate || (state.s[i]==Zero && !tableHigh)) state.s[i]=Data;
        }
        if (induction) state.s[instruction&255]=Data;
        state.knownScc=-1;
        state.m0.reset();
        blockStart=target;
        return valid;
    }

    bool Branch(UINT op)
    {
        if (targets.empty() && loops.empty() && headers.empty() && threads<=waveSize)
            epilogue.Arrange(code,pc,op);
        if (!epilogue.Rebase(pc,op)) return false;
        const UINT kind = (op>>16)&127;
        if (op&0x8000) {
            // Expand loops with a constant SCC and resolved joins. Each
            // pass re-evaluates the induction SGPR and any M0-relative reads.
            // Other back edges must match a checked structured loop.
            const size_t delta=65536-(op&65535);
            if (delta<=pc && !loops.empty() && pc-delta==loops.back().updatePc)
                return CloseLoop(pc-delta,kind);
            if ((kind!=4 && kind!=5) || state.knownScc<0 ||
                delta>pc || !boundaries[pc-delta]) return false;
            if (pc-delta<blockStart && (!loops.empty() || !targets.empty() || earlyExit)) return false;
            if (state.knownScc==int(kind&1)) {
                if (++repeats>64) return false;
                if (pc-delta<blockStart) {
                    EndBlock();
                    // A forward jump taken in the previous iteration
                    // must not suppress the next iteration's first block.
                    body+="jump="+to_string(pc-delta)+"u;\n";
                }
                pc-=delta;
            }
            return true;
        }
        const size_t target = pc+(op&65535);
        if (target>=code.size()/4) return false;
        if (!schedule.Active() && kind==2 && (targets.empty() || targets.begin()->first>target)) {
            return Preheader(target);
        }
        std::string test;
        if (kind>=4 && kind<=9) {
            if (kind<6 && !state.scc) return false;
            if ((kind==6 || kind==7) && (state.s[106]!=Predicate || state.s[107]!=Predicate)) return false;
            // Votes must run outside skipped blocks. A group contains
            // independently branching guest waves, but all host lanes must
            // still encounter the same sequence of group barriers.
            EndBlock();
            reduces = true;
            const auto vote = "vote"+to_string(temp++);
            const auto predicate = kind<6 ? "scc" : kind<8 ? "mask[106]" : "active";
            body += "bool "+vote+"=anyLane("+predicate+",lane);\n";
            if (!targets.empty() || !loops.empty() || earlyExit) body += "if(jump<="+to_string(pc-1)+"u) ";
            test = kind&1 ? vote : "!"+vote;
        } else if (kind!=2) return false;
        blockStart=pc;
        auto [pending, fresh] = targets.emplace(target,state);
        if (!fresh) pending->second.Merge(state);
        if (!test.empty()) body += "if ("+test+") ";
        body += "jump="+to_string(target)+"u;\n";
        EndBlock();
        reachable = kind!=2;
        return true;
    }

    std::string PredicateSource(UINT src)
    {
        if (src==126) return "active";
        if (src==128) return "false";
        if (src==193) return "true";
        if (src<=106 && !(src&1) && state.s[src]==Predicate && state.s[src+1]==Predicate)
            return Mask(src);
        valid=false;
        return {};
    }

    bool ScalarBinary(UINT op)
    {
        const UINT kind=(op>>23)&127, dst=(op>>16)&127, a=op&255, b=(op>>8)&255;
        if (kind==11 || kind==15 || kind==17 || kind==19 || kind==21) {
            if ((dst>106 && dst!=126) || (dst&1)) return false;
            const auto left=PredicateSource(a), right=PredicateSource(b);
            std::string result;
            if (kind==11) {
                if (!state.scc || !state.uniformScc) return false;
                result="scc?"+left+":"+right;
            } else {
                result=left+(kind==15 ? "&&" : kind==17 ? "||" : kind==19 ? "!=" : "&&!")+right;
            }
            const auto target=dst==126 ? std::string("active") : Mask(dst);
            if (dst==126) masked=true;
            else state.s[dst]=state.s[dst+1]=Predicate;
            body += target+"="+result+";\n";
            if (kind!=11) {
                body += "scc="+target+";\n";
                state.scc=true;
                state.uniformScc=false;
                state.knownScc=-1;
            }
            return valid;
        }
        if (dst>=106 && dst!=124) return false;
        const UINT literal = a==255 || b==255 ? Next() : 0;
        const auto left=Read(a,literal), right=Read(b,literal);
        if (kind==10) {
            if (dst>=106 || !state.scc || !state.uniformScc) return false;
            body+=S(dst)+"=scc?"+left+":"+right+";\n";
            state.s[dst]=Data;
            return valid;
        }
        if (kind==39 || kind==40) {
            UINT field=0;
            if (dst==124 || !state.Constant(b,literal,field)) return false;
            const UINT shift=field&31, width=(std::min)(32-shift,(field>>16)&127u);
            std::string extract="0u";
            if (width) {
                const auto aligned="("+left+"<<"+Bits(32-shift-width)+")";
                extract=kind==40 ? "asuint(asint("+aligned+")>>"+Bits(32-width)+")" :
                                   "("+aligned+">>"+Bits(32-width)+")";
            }
            body+=S(dst)+"="+extract+";scc="+S(dst)+"!=0;\n";
            state.s[dst]=Data;
            state.scc=state.uniformScc=true;
            state.knownScc=-1;
            return valid;
        }
        if (kind==38 || kind==53) {
            if (dst==124) return false;
            // S_MUL_I32 and S_MUL_HI_U32 leave SCC unchanged.
            body+=S(dst)+"="+(kind==38 ? left+"*"+right : "highProduct("+left+","+right+")")+";\n";
            state.s[dst]=Data;
            return valid;
        }
        if (kind!=2 && kind!=3 && kind!=14 && kind!=16 && kind!=18 && kind!=30 && kind!=32) return false;
        state.knownScc=-1;
        UINT x=0,y=0;
        if (kind==2 && state.Constant(a,literal,x) && state.Constant(b,literal,y)) {
            const UINT result=x+y;
            state.scc=state.uniformScc=true;
            state.knownScc=int(((x^result)&(y^result))>>31);
            body += state.knownScc ? "scc=true;" : "scc=false;";
            if (dst==124) state.m0=result;
            else {
                state.SetConstant(dst,result);
                body += S(dst)+"="+Bits(result)+";\n";
            }
            return valid;
        }
        if (dst==124) return false;
        if (kind==2 || kind==3) {
            // Overflow is evaluated before an aliased input is overwritten.
            const std::string sum="sum"+to_string(temp++);
            body += "uint "+sum+"="+left+(kind==2 ? "+" : "-")+right+";scc=((("+left+"^"+sum+")&("+
                    right+"^"+(kind==2 ? sum : left)+"))>>31)!=0;"+S(dst)+"="+sum+";\n";
        } else {
            body += S(dst)+"="+left+(kind==14 ? "&"+right : kind==16 ? "|"+right : kind==18 ? "^"+right :
                    (kind==30 ? "<<(" : ">>(")+right+"&31u)")+";";
            body += "scc="+S(dst)+"!=0;\n";
        }
        state.s[dst]=Data;
        state.scc=state.uniformScc=true;
        return valid;
    }

    bool Instruction(UINT op)
    {
        // Keep the no-reflection path restricted to the original direct
        // offset-store contract. It cannot validate a general resource ABI.
        if (out.directRegister!=UINT_MAX && (op&0xff80ff00)!=0xbe800300 &&
            (op&0xfe01fe00)!=0x7e000200 && (op&0xffffe000)!=0xf4080000 &&
            (op&0xfff0f000)!=0xe0700000 && op!=0xbf8cc07f && op>>16!=0xd580 &&
            op>>16!=0xbf80 && op>>16!=0xbfa0) return false;
        if ((op>>16)==0xbf8c) {
            if (!(op&0x3f00)) state.pendingScalar.reset();
            const UINT remaining=(op&15)|((op>>10)&48);
            if (remaining<63) for (auto& age:state.pendingBuffer) if (age>remaining) age=0;
            return true;
        }
        if (op==0xbf8a0000) {
            // A shader barrier belongs to the entire group, even after
            // a guest wave has taken an EXEC-zero edge around its work.
            // A skipped body has no memory operations. It must still
            // rendezvous here, just like a wave parked at a loop exit.
            if (!localWords) return false;
            EndBlock();
            body+="AllMemoryBarrierWithGroupSync();\n";
            return true;
        }
        if (op==0xbbfd0000) {
            body+="DeviceMemoryBarrier();\n";
            return true;
        }
        if ((op>>16)==0xbf80 || (op>>16)==0xbfa0) return true;
        if ((op>>23)==0x17f) return Branch(op);
        if ((op&0xff80ff00)==0xbe801000) {
            const UINT dst=(op>>16)&127;
            if (dst>=106) return false;
            const auto bits=CountMask(op&255);
            body+=S(dst)+"=countbits("+bits+".x)+countbits("+bits+".y);scc="+S(dst)+"!=0u;\n";
            state.s[dst]=Data;
            state.scc=state.uniformScc=true;
            state.knownScc=-1;
            return valid;
        }
        if ((op&0xff80ff00)==0xbe800400) {
            const UINT dst = (op>>16)&127, src = op&255;
            if (src==126 && dst<106 && !(dst&1)) {
                state.s[dst]=state.s[dst+1]=Predicate;
                body += Mask(dst)+"=active;\n";
            } else if (dst==126 && src<106 && !(src&1) &&
                       state.s[src]==Predicate && state.s[src+1]==Predicate) {
                masked = true;
                body += "active="+Mask(src)+";\n";
            } else return false;
            return true;
        }
        if ((op&0xff80ff00)==0xbe801b00 || (op&0xff80ff00)==0xbe801d00) {
            // S_BITSET{0,1}_B32 reads its original destination, masks the
            // bit index to five bits and preserves the prior SCC.
            const UINT dst=(op>>16)&127, src=op&255;
            if (dst>=106) return false;
            const auto before=Read(dst,0), bit=Read(src,src==255 ? Next() : 0);
            body+=S(dst)+"="+before+((op&0x400) ? "|" : "&~")+"(1u<<("+bit+"&31u));\n";
            state.s[dst]=Data;
            return valid;
        }
        if ((op&0xff80ff00)==0xbe801400) {
            const UINT dst=(op>>16)&127;
            if (dst>=106) return false;
            const auto words=CountMask(op&255);
            body+=S(dst)+"="+words+".x?uint(firstbitlow("+words+".x)):"+words+
                  ".y?32u+uint(firstbitlow("+words+".y)):~0u;\n";
            state.s[dst]=Data;
            return valid;
        }
        if ((op&0xff80ff00)==0xbe802400 || (op&0xff80ff00)==0xbe802500) {
            const UINT dst=(op>>16)&127;
            if (dst>=106 || (dst&1)) return false;
            const auto next="next"+to_string(temp++);
            // The saved EXEC destination may alias the mask source.
            body += "bool "+next+"=active"+((op&256) ? "||" : "&&")+PredicateSource(op&255)+";"+Mask(dst)+
                    "=active;active="+next+";scc=active;\n";
            state.s[dst]=state.s[dst+1]=Predicate;
            masked = state.scc = true;
            state.uniformScc=false;
            state.knownScc=-1;
            return valid;
        }
        if ((op>>23)==0x160) {
            const UINT dst=(op>>16)&127;
            if (dst>=106) return false;
            const auto bits=static_cast<UINT>(static_cast<int16_t>(op&65535));
            state.SetConstant(dst,bits);
            body += S(dst)+"="+Bits(bits)+";\n";
            return true;
        }
        if ((op>>23)==0x16f) {
            const UINT reg=(op>>16)&127;
            if (reg>=106) return false;
            const auto operand=Read(reg,0), value=Bits(static_cast<UINT>(static_cast<int16_t>(op)));
            body+="{uint sum="+operand+"+"+value+";scc=((("+operand+"^sum)&("+value+
                "^sum))>>31)!=0;"+S(reg)+"=sum;}\n";
            state.scc=state.uniformScc=true;
            state.knownScc=-1;
            state.s[reg]=Data;
            return valid;
        }
        if ((op>>23)==0x170) {
            const UINT reg=(op>>16)&127;
            if (reg>=106) return false;
            const UINT multiplier=static_cast<UINT>(static_cast<int16_t>(op));
            body+=S(reg)+"="+Read(reg,0)+"*"+Bits(multiplier)+";\n";
            state.s[reg]=Data;
            return valid;
        }
        if ((op>>23)==0x16b || (op>>23)==0x16d) {
            const UINT reg=(op>>16)&127, limit=op&65535;
            const bool greater=(op>>23)==0x16b;
            if (reg>=106) return false;
            UINT word=0;
            state.knownScc=state.Constant(reg,0,word) ? int(greater ? word>limit : word<limit) : -1;
            state.scc=state.uniformScc=true;
            body+="scc="+Read(reg,0)+(greater ? ">" : "<")+Bits(limit)+";\n";
            return valid;
        }
        if ((op&0xff80ff00)==0xbe801300) {
            const UINT dst=(op>>16)&127, src=op&255;
            if (dst>=106) return false;
            body+=S(dst)+"=asuint(firstbitlow("+Read(src,src==255 ? Next() : 0)+"));\n";
            state.s[dst]=Data;
            return valid;
        }
        if ((op&0xff80ff00)==0xbe800b00) {
            const UINT dst=(op>>16)&127, src=op&255;
            UINT word=0, reversed=0;
            if (dst>=106 || !state.Constant(src,src==255 ? Next() : 0,word)) return false;
            for (UINT bit=0;bit<32;++bit) reversed|=((word>>bit)&1u)<<(31-bit);
            state.SetConstant(dst,reversed);
            body+=S(dst)+"="+Bits(reversed)+";\n";
            return valid;
        }
        if ((op&0xff80ff00)==0xbe800300) {
            const UINT dst = (op>>16)&127, src = op&255;
            if (dst==124) {
                UINT bits=0;
                if (!state.Constant(src,src==255 ? Next() : 0,bits)) return false;
                state.m0=bits;
                return valid;
            }
            if (dst==126 || dst==127) {
                // Scalar MOV to one half of EXEC leaves the other half intact.
                if (waveSize!=64) return false;
                const auto bits=Read(src,src==255 ? Next() : 0);
                body+="if((lane&32u)=="+Bits((dst-126)*32)+")active=(("+bits+">>(lane&31u))&1u)!=0;\n";
                masked=true;
                return valid;
            }
            if (dst==125) {
                // The gfx10 null destination discards the value, including
                // any trailing literal. It is distinct from M0 (124).
                Read(src,src==255 ? Next() : 0);
                return valid;
            }
            if (dst>=106) return false;
            if (src<106 && state.s[src]<=ResourceHeap) state.s[dst]=state.s[src];
            else {
                UINT bits = src==255 ? Next() : 0;
                const auto word = Read(src,bits);
                if (state.Constant(src,bits,bits)) state.SetConstant(dst,bits);
                else state.s[dst]=Data;
                body += S(dst)+"="+word+";\n";
            }
            return valid;
        }
        if ((op>>16)>=0xbf00 && (op>>16)<=0xbf0b) {
            // SOPC integer predicates use the same six relations twice.
            // Bias the sign bit for constant folding of signed comparisons.
            const UINT a=op&255,b=(op>>8)&255, kind=(op>>16)-0xbf00;
            const UINT literal=a==255 || b==255 ? Next() : 0;
            const bool signedCompare=kind<6;
            const auto operand=[&](UINT src) {
                const auto word=Read(src,literal);
                return signedCompare ? "asint("+word+")" : word;
            };
            constexpr const char* tests[]{"==","!=",">",">=","<","<="};
            body+="scc="+operand(a)+tests[kind%6]+operand(b)+";\n";
            state.scc=state.uniformScc=true;
            state.knownScc=-1;
            UINT x=0,y=0;
            if (state.Constant(a,literal,x) && state.Constant(b,literal,y)) {
                if (signedCompare) { x^=0x80000000u; y^=0x80000000u; }
                const bool results[]{x==y,x!=y,x>y,x>=y,x<y,x<=y};
                state.knownScc=results[kind%6];
            }
            return valid;
        }
        if (op>>30==2 && op>>28!=11) return ScalarBinary(op);
        if (op>>26==0x3d) return ScalarLoad(op);
        if (op>>26==0x38) return Buffer(op);
        if (op>>16==0xd8d4) return Swizzle(op);
        if (op>>26==0x36) return LocalMemory(op);
        if (op>>26==0x3c) return Image(op);
        if (op>>26==0x35 || op>>16==0xcc20 || !(op>>31)) return Vector(op);
        return false;
    }

    bool Run(UINT config, UINT wave)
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
        if (!schedule.Arrange(code)) return false;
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
                    UINT count=Next(), end=0;
                    if (!valid || !count || count>boundaries.size()-pc ||
                        !ReadPod(code,(pc+count)*4,end) || end!=0xbf810000) return false;
                    pc+=count+1;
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
            if (!Instruction(op) || !valid || !schedule.Consumed(start,pc) || body.size()>440000) return false;
        }
        if (!ended || (program.resources && !hasStore) || accessed.count()!=out.views.size() ||
            sampled!=!out.samplers.empty()) return false;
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
        if (sampled) out.source += "SamplerState samp:register(s0);\n";
        if (snapshots) out.source += "groupshared uint lanes["+to_string(snapshots)+"]["+
                                     to_string(threads)+"];\n";
        const bool direct=out.directRegister!=UINT_MAX;
        if (direct) {
            out.source+="RWByteAddressBuffer r0:register(u"+to_string(out.directRegister)+");\n";
        } else if (!out.inputs.empty()) {
            out.source+="cbuffer User:register(b0){";
            for (const auto& input : out.inputs) out.source+="uint ud"+to_string(input.index)+";";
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
        if (out.directTextureRead) out.source+=
            "bool isTexture(uint o){if((o&31u)||(o>>5)>=directCount())return false;"
            "return heapStrides.Load((o>>5)*4u)=="+Bits(stride_layout::texture2D)+";}\n"
            "uint4 measure2D(uint o,uint lod){[branch]if(!isTexture(o))return 0u;"
            "Texture2D<float4> t=ResourceDescriptorHeap[NonUniformResourceIndex(o>>5)];"
            "uint w,h,n;t.GetDimensions(lod,w,h,n);return uint4(w,h,1u,n);}\n"
            "uint4 fetch2D(uint o,int3 p){[branch]if(!isTexture(o))return 0u;"
            "Texture2D<float4> t=ResourceDescriptorHeap[NonUniformResourceIndex(o>>5)];"
            "return asuint(t.Load(p));}\n";
        if (!direct && program.resources) out.source+="[WaveSize(32)]";
        out.source +=
            "[numthreads("+to_string(x)+","+to_string(y)+","+to_string(z)+")]"
            "void main(uint3 group:SV_GroupID,uint3 local:SV_GroupThreadID,uint lane:SV_GroupIndex){\n"
            "uint s[106],v[256]=(uint[256])0,jump=0;bool mask[108],scc=false,active=true;mask[106]=false;\n";
        if (heapRead) out.source+="uint heapOffset[26];\n";
        for (size_t i=0; !direct && i<out.views.size(); ++i) {
            const auto type=out.views[i].kind;
            const auto input=std::find_if(out.inputs.begin(),out.inputs.end(),
                [&](const auto& arg){return arg.slot==out.views[i].table;});
            if (input==out.inputs.end() || type==Kind::None) return false;
            out.source += type==Kind::Constants ? "ConstantBuffer<Constants> " :
                          type==Kind::Structured ? "ByteAddressBuffer " :
                          type==Kind::BufferUav ? "RWByteAddressBuffer " :
                          type==Kind::UintUav ? "RWBuffer<uint> " :
                          type==Kind::Line ? "RWTexture1D<float4> " :
                          type==Kind::Surface ? (out.views[i].uint4 ? "RWTexture2D<uint4> " : "RWTexture2D<float4> ") :
                          type==Kind::Volume ? "RWTexture3D<float4> " : "Texture2D<float4> ";
            out.source += "r"+to_string(i)+"=ResourceDescriptorHeap[(ud"+to_string(input->index)+
                          ">>5)+"+to_string(out.views[i].ordinal)+"];\n";
        }
        out.source += body+"}";
        return true;
    }
};
} // namespace

bool LowerImageProgram(const native_shader::Program& program, Bytes psv, Bytes root, ImageProgram& out)
{
    UINT config=0, flags=0;
    if (!ReadPod(program.io,36,config) || !ReadPod(program.io,40,out.group) ||
        !ReadPod(program.payload,program.record+20,flags)) return false;
    const auto [x,y,z]=out.group;
    if (!x || !y || !z || x>1024 || y>1024 || z>64 || x*y*z>1024 ||
        !ReadImageBindings(program,psv,root,out)) return false;
    Emitter emitter{program,out};
    return emitter.Run(config,(flags&32) ? 32 : 64);
}
} // namespace pc_compat::compute_detail
