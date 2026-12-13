#include "native_image.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <map>

namespace pc_compat::compute_detail {
namespace {

using native_shader::Bytes;
using std::to_string;
using View = translated_shader_cache::NativeImageView;
using Kind = View::Kind;
using Words = std::array<UINT, 5>;

// The shader's user SGPR can move before s_load. Cross-check the physical
// address, declaration and reflection independently of the registered root.
bool ReadBindings(const native_shader::Program& program, Bytes psv, Bytes root,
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
    out.views.resize(count);
    std::array<NativeTableRange,32> required{};
    std::bitset<32> matched;
    out.flags = kShaderTableAccessClassified;
    for (UINT i=0; i<count; ++i) {
        Words b{};
        if (!ReadPod(p, used+i*20ull, b) || b[1]%8 || b[1]/8 >= count || b[4]>>24) return false;
        if (!i) {
            user = (b[4]>>8)&255;
            out.table = b[4]>>16;
        }
        if ((b[4]>>8) != user + (out.table<<8)) return false;
        bool found = false;
        for (UINT j=0; j<ranges; ++j) {
            Words range{};
            if (!ReadPod(p, layout+j*20ull, range)) return false;
            if (range != Words{3, b[1], 1, b[2], b[4]>>8}) continue;
            if (found) return false;
            found = true;
        }
        auto& view = out.views[b[1]/8];
        if (!found || view.kind != Kind::None) return false;
        for (UINT j=0; j<count; ++j) {
            std::array<UINT,6> reflection{};
            if (!ReadPod(psv, 12ull+size+j*24ull, reflection)) return false;
            const auto [type, space, lo, hi, shape, flags] = reflection;
            if (lo != b[2] || hi != lo || flags || matched.test(j)) continue;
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
            } else if (b[0]==0x303 && b[3]==4 && (b[4]&255)==8 && type==6 && (shape==1 || shape==4)) {
                view.kind = shape==1 ? Kind::Line : Kind::Volume;
                rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                out.flags |= kShaderTableAccessTextureUav;
            } else continue;
            required[i] = {rangeType, space};
            matched.set(j);
            break;
        }
        if (view.kind == Kind::None) return false;
    }
    return (out.flags & kShaderTableAccessTextureUav) != 0 &&
           HasComputeTableRanges(root, out.table, {required.data(),count});
}

// Only forward control flow is admitted. SGPRs
// can hold a scalar word, a lane predicate, or part of a descriptor. Keep
// these distinct and intersect definite assignments at each join.
enum Value : int { Unknown = -1, Data = -2, Table = -3, Zero = -4, Predicate = -5 };
struct State {
    std::array<int, 108> s;
    std::bitset<256> v;
    bool scc = false;
    State() { s.fill(Unknown); }

    void Merge(const State& other)
    {
        for (size_t i=0; i<s.size(); ++i) {
            if (s[i] == other.s[i]) continue;
            const auto word = [](int x) { return x == Data || x == Zero; };
            s[i] = word(s[i]) && word(other.s[i]) ? Data : Unknown;
        }
        v &= other.v;
        scc &= other.scc;
    }
};

struct Emitter {
    const native_shader::Program& program;
    ImageProgram& out;
    State state;
    std::map<size_t, State> targets;
    std::bitset<32> accessed;
    std::string body;
    size_t pc = 0;
    bool valid = true, reachable = true, guarded = false, hasStore = false, reduces = false;
    bool masked = false;
    UINT temp = 0;

    UINT Next()
    {
        UINT word = 0;
        if (!ReadPod(program.code, pc*4, word)) valid = false;
        ++pc;
        return word;
    }
    static std::string V(UINT i) { return "v[" + to_string(i) + "]"; }
    static std::string S(UINT i) { return "s[" + to_string(i) + "]"; }
    static std::string Mask(UINT i) { return "mask[" + to_string(i) + "]"; }
    static std::string Bits(UINT value) { return to_string(value)+"u"; }
    std::string Read(UINT src, UINT literal)
    {
        if (src < 106 && (state.s[src]==Data || state.s[src]==Zero)) return S(src);
        if (src >= 256 && src < 512 && state.v[src-256]) return V(src-256);
        if (src == 255) return Bits(literal);
        UINT value = 0;
        if (native_shader::InlineBits(src,value)) return Bits(value);
        valid = false;
        return {};
    }
    void Put(UINT dst, std::string rhs)
    {
        state.v.set(dst);
        if (masked) body += "if(active) ";
        body += V(dst)+"="+rhs+";\n";
    }

    bool Descriptor(UINT first, UINT count, Kind expected, UINT& index)
    {
        if (first+count>106 || state.s[first]<0 || state.s[first]%8) return false;
        index = static_cast<UINT>(state.s[first])/8;
        for (UINT i=1; i<count; ++i)
            if (state.s[first+i] != state.s[first]+static_cast<int>(i)) return false;
        if (out.views[index].kind != expected) return false;
        accessed.set(index);
        return true;
    }

    bool ScalarLoad(UINT op)
    {
        const UINT arg = Next(), kind = (op>>18)&255, dst = (op>>6)&127, base = (op&63)*2;
        if ((op&0x3e000) || (arg&0xffe00003)!=0xfa000000 || base+1>=106) return false;
        const UINT offset = arg & 0x1fffff;
        if (kind == 2 || kind == 3) {
            if (state.s[base]!=Table || state.s[base+1]!=Zero || offset%32) return false;
            const UINT index = offset/32, width = 1u<<kind;
            if (index>=out.views.size() || dst+width>106) return false;
            const auto type = out.views[index].kind;
            if (width != (type==Kind::Constants || type==Kind::Structured ? 4u : 8u)) return false;
            for (UINT i=0; i<width; ++i) state.s[dst+i] = static_cast<int>(8*index+i);
            return true;
        }
        UINT index = 0;
        if (kind<8 || kind>12) return false;
        const bool structured = Descriptor(base,4,Kind::Structured,index);
        if (!structured && !Descriptor(base,4,Kind::Constants,index)) return false;
        const UINT width = 1u<<(kind-8);
        if (dst+width>106 || offset+width*4>65536) return false;
        auto& end = out.views[index].bytes;
        end = (std::max)(end, offset+width*4);
        for (UINT i=0; i<width; ++i) {
            state.s[dst+i] = Data;
            const UINT address = offset/4+i;
            // S_BUFFER_LOAD uses a byte offset even on a structured SRV.
            body += S(dst+i)+"=r"+to_string(index);
            if (structured) body += ".Load("+to_string(address*4)+");\n";
            else body += ".words["+to_string(address/4)+"]["+to_string(address%4)+"];\n";
        }
        return true;
    }

    bool Image(UINT op)
    {
        const UINT arg = Next(), data = (arg>>8)&255, addr = arg&255, base = ((arg>>16)&31)*4;
        UINT index = 0;
        if ((op&0xfffff0ff)==0xf0001008 && !(arg&0xbfe00000)) {
            const UINT mask = (op>>8)&15;
            if (!mask || !Descriptor(base,8,Kind::Texture2D,index)) return false;
            const std::string x = Read(256+addr,0);
            const std::string xy = arg>>30 ? "uint2("+x+"&65535u,"+x+">>16)" :
                                             "uint2("+x+","+Read(257+addr,0)+")";
            const auto name = "texel"+to_string(temp++);
            body += "uint4 "+name+"=asuint(r"+to_string(index)+".Load(int3("+xy+",0)));\n";
            UINT dst = data;
            for (UINT i=0; i<4; ++i) if (mask & (1u<<i)) {
                if (dst>=256) return false;
                Put(dst++,name+"["+to_string(i)+"]");
            }
            return valid;
        }
        const bool line = op==0xf0201f00;
        if ((!line && op!=0xf0201f10 && op!=0xf0201f12) || (arg&0xffe00000) || data>252 ||
            !Descriptor(base,8,line ? Kind::Line : Kind::Volume,index)) return false;
        const UINT nsa = op&2 ? Next() : 0;
        if (nsa>>16 || (!line && !(op&2) && addr>253)) return false;
        const UINT y = op&2 ? nsa&255 : addr+1, z = op&2 ? nsa>>8 : addr+2;
        const std::string coords = line ? Read(256+addr,0) :
            "uint3("+Read(256+addr,0)+","+Read(256+y,0)+","+Read(256+z,0)+")";
        if (masked) body += "if(active) ";
        body += "r"+to_string(index)+"["+coords+"]=asfloat(uint4(";
        for (UINT i=0; i<4; ++i) body += (i ? "," : "")+Read(256+data+i,0);
        body += "));\n";
        hasStore = true;
        return valid;
    }
    bool Vector(UINT op)
    {
        const bool extended = (op>>26)==0x35;
        const UINT tag = op>>25;
        const bool unary = tag==63, compare = tag==62;
        const UINT kind = extended ? (op>>16)&1023 : unary ? 0x180+((op>>9)&255) :
                          compare ? (op>>17)&255 : 0x100+tag;
        if (kind==0x180) {
            if (extended) {
                size_t at = (pc-1)*4;
                if (!native_shader::SkipVectorNop(program.code,at)) return false;
                pc = at/4+1;
            }
            return true;
        }
        const UINT dst = extended ? op&255 : compare ? 106 : (op>>17)&255;
        const UINT arg = extended ? Next() : op;
        const UINT a = arg&511, b = (arg>>9)&511, c = (arg>>18)&511;
        const UINT absMask = extended ? (op>>8)&7 : 0, neg = extended ? arg>>29 : 0;
        const bool clamp = extended && (op&0x8000);
        const UINT scale = extended ? (arg>>27)&3 : 0;
        if (extended && (op&0x7800)) return false;
        const bool single = unary || (kind>=0x180 && kind<0x200);
        if (extended && single && (b || c || (absMask&6) || (neg&6))) return false;
        const UINT literal = (a==255 || (extended && (b==255 || c==255)) || kind==0x12d) ? Next() : 0;
        auto value = [&](UINT src, UINT bit) {
            std::string word = Read(src,literal);
            if (absMask&bit) word = "("+word+"&0x7fffffffu)";
            if (neg&bit) word = "("+word+"^0x80000000u)";
            return word;
        };
        const auto first = value(a,1);
        if (kind==0x181) {
            if (clamp || scale || absMask || neg) return false;
            Put(dst,first);
            return valid;
        }
        const std::string x = "asfloat("+first+")";
        const auto second = single ? std::string{} : value(extended ? b : 256+((op>>9)&255),2);
        const std::string y = "asfloat("+second+")";
        std::string expr;
        if (kind<0x100) {
            // On gfx10 a CMPX writes EXEC directly. A regular comparison
            // only writes a predicate, clearing bits for inactive lanes.
            const bool update = (kind&16)!=0, integer = (kind&0xe0)==0xc0;
            if ((kind>=32 && !integer) || clamp || scale || (extended && (c || (neg&4) || (absMask&4))) ||
                (integer && (absMask || neg)) ||
                (update ? (extended && dst!=126) : (dst>106 || (dst&1)))) return false;
            const UINT relation = kind&15;
            const char* test = relation==1 ? "<" : relation==2 ? "==" : relation==3 ? "<=" :
                               relation==4 ? ">" : relation==5 ? "!=" : relation==6 ? ">=" :
                               relation==12 ? "<=" : relation==13 ? "==" : nullptr;
            if (!test || (integer && relation>6)) return false;
            expr = (integer ? first : x)+test+(integer ? second : y);
            if (!integer && relation==5)
                expr = "("+x+"<"+y+"||"+x+">"+y+")"; // ordered not equal
            if (relation>=12) expr = "!("+expr+")";
            if (update) {
                masked = true;
                body += "active=active&&("+expr+");\n";
            } else {
                state.s[dst] = state.s[dst+1] = Predicate;
                body += Mask(dst)+"=active&&("+expr+");\n";
            }
            return valid;
        }
        if (kind==0x346) {
            if (clamp || absMask || neg || scale) return false;
            Put(dst,"("+first+"<<("+second+"&31u))+"+Read(c,literal));
            return valid;
        }
        switch (kind) {
        case 0x101: {
            const UINT mask = extended ? c : 106;
            if (mask>106 || (mask&1) || state.s[mask]!=Predicate || state.s[mask+1]!=Predicate ||
                clamp || absMask || neg || scale) return false;
            Put(dst,Mask(mask)+"?"+second+":"+first);
            return valid;
        }
        case 0x103: expr=x+"+"+y; break;
        case 0x104: expr=x+"-"+y; break;
        case 0x105: expr=y+"-"+x; break;
        case 0x107: expr="legacyMul("+x+","+y+")"; break;
        case 0x108: expr=x+"*"+y; break;
        case 0x10f: expr="min("+x+","+y+")"; break;
        case 0x110: expr="max("+x+","+y+")"; break;
        case 0x11f:
        case 0x12b:
            if (!state.v[dst]) return false;
            expr="mad("+x+","+y+",asfloat("+V(dst)+"))";
            break;
        case 0x12d:
            if (extended || a==255) return false;
            expr="mad("+x+","+y+",asfloat("+Bits(literal)+"))";
            break;
        case 0x14b: expr="mad("+x+","+y+",asfloat("+value(c,4)+"))"; break;
        case 0x157: expr="median3("+x+","+y+",asfloat("+value(c,4)+"))"; break;
        case 0x186: expr="float("+first+")"; break;
        case 0x1a1: expr="trunc("+x+")"; break;
        case 0x1a5: expr="exp2("+x+")"; break;
        case 0x1a7: expr="log2("+x+")"; break;
        case 0x1aa: expr="rcp("+x+")"; break;
        case 0x1ae: expr="rsqrt("+x+")"; break;
        case 0x1b3: expr="sqrt("+x+")"; break;
        case 0x1b6: expr="cos(6.283185307179586f*"+x+")"; break;
        default: return false;
        }
        if (scale) expr="("+expr+")*"+(scale==1 ? "2.0" : scale==2 ? "4.0" : "0.5");
        if (clamp) expr="saturate("+expr+")";
        Put(dst,"asuint("+expr+")");
        return valid;
    }

    void EndBlock()
    {
        if (guarded) body += "}\n";
        guarded = false;
    }

    bool Branch(UINT op)
    {
        const UINT kind = (op>>16)&127;
        const size_t target = pc+(op&65535);
        if (target>=program.code.size()/4 || (op&0x8000)) return false;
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
            if (!targets.empty()) body += "if(jump<="+to_string(pc-1)+"u) ";
            test = kind&1 ? vote : "!"+vote;
        } else if (kind!=2) return false;
        auto [pending, fresh] = targets.emplace(target,state);
        if (!fresh) pending->second.Merge(state);
        if (!test.empty()) body += "if ("+test+") ";
        body += "jump="+to_string(target)+"u;\n";
        EndBlock();
        reachable = kind!=2;
        return true;
    }

    bool Instruction(UINT op)
    {
        if ((op>>16)==0xbf8c || (op>>16)==0xbf80 || (op>>16)==0xbfa0) return true;
        if ((op>>23)==0x17f) return Branch(op);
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
        if ((op&0xffffff00)==0x8afe7e00) {
            // S_ANDN2_B64 EXEC, saved, EXEC selects the other arm.
            const UINT src = op&255;
            if (src>106 || (src&1) || state.s[src]!=Predicate || state.s[src+1]!=Predicate) return false;
            masked = state.scc = true;
            body += "active="+Mask(src)+"&&!active;scc=active;\n";
            return true;
        }
        if ((op&0xff80ff00)==0xbe800300) {
            const UINT dst = (op>>16)&127, src = op&255;
            if (dst>=106) return false;
            if (src<106 && state.s[src]==Table) state.s[dst]=Table;
            else {
                const auto word = Read(src,src==255 ? Next() : 0);
                state.s[dst] = src==128 ? Zero : Data;
                body += S(dst)+"="+word+";\n";
            }
            return valid;
        }
        if ((op>>16)==0xbf06) {
            const auto left = Read(op&255,0), right = Read((op>>8)&255,0);
            if ((op&255)==255 || ((op>>8)&255)==255) return false;
            body += "scc="+left+"=="+right+";\n";
            state.scc = true;
            return valid;
        }
        if ((op&0xffff00ff)==0x87ea007e) {
            // Retain one boolean per lane and reduce only at a branch.
            const UINT src = (op>>8)&255;
            if (src>106 || (src&1) || state.s[src]!=Predicate || state.s[src+1]!=Predicate) return false;
            body += "mask[106]=active&&"+Mask(src)+";scc=mask[106];\n";
            state.s[106]=state.s[107]=Predicate;
            state.scc=true;
            return true;
        }
        if (op>>26==0x3d) return ScalarLoad(op);
        if (op>>26==0x3c) return Image(op);
        if (op>>26==0x35 || !(op>>31)) return Vector(op);
        return false;
    }

    bool Run(UINT user, UINT config, UINT wave)
    {
        UINT sys = (config>>1)&31;
        if (user>=sys || ((config>>11)&3)==3 || (config&0xff8001)) return false;
        state.s[user]=Table;
        for (UINT i=0; i<3; ++i) {
            if (config&(128u<<i)) {
                body += S(sys)+"=group["+to_string(i)+"];\n";
                state.s[sys++]=Data;
            }
            if (i<=((config>>11)&3)) Put(i,"local["+to_string(i)+"]");
        }
        bool ended = false;
        while (pc<program.code.size()/4) {
            const auto start = pc;
            if (!targets.empty() && targets.begin()->first<pc) return false;
            const auto next = targets.find(pc);
            if (next!=targets.end()) {
                EndBlock();
                if (reachable) state.Merge(next->second);
                else state=next->second;
                targets.erase(next);
                reachable=true;
            }
            const UINT op = Next();
            if (ended) {
                if (op!=0xbf9f0000) return false;
                continue;
            }
            if (!reachable) return false;
            if (op==0xbf810000) {
                EndBlock();
                if (!targets.empty()) return false;
                ended=true;
                continue;
            }
            // Forward jumps skip complete basic blocks. The branch condition
            // is uniform across a wave, including VCCZ and VCCNZ.
            if (!guarded && !targets.empty()) {
                body += "if (jump<="+to_string(start)+"u) {\n";
                guarded=true;
            }
            if (!Instruction(op) || !valid || body.size()>440000) return false;
        }
        if (!ended || !hasStore || accessed.count()!=out.views.size()) return false;
        const auto [x,y,z]=out.group;
        // Each group-index range of 64 lanes has a separate vote. The
        // third barrier protects readers from resets by the next vote.
        const bool groupVote = reduces && wave==64 && x*y*z>32;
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
        out.source +=
            "cbuffer User:register(b0){uint tableBytes;};\n"
            "float legacyMul(float a,float b){return a==0||b==0?0.0:a*b;}\n"
            "float median3(float a,float b,float c){return max(min(a,b),min(max(a,b),c));}\n"
            "struct Constants{uint4 words[4096];};\n"
            "[WaveSize(32)][numthreads("+to_string(x)+","+to_string(y)+","+to_string(z)+")]"
            "void main(uint3 group:SV_GroupID,uint3 local:SV_GroupThreadID,uint lane:SV_GroupIndex){\n"
            "uint s[106],v[256],jump=0;bool mask[108],scc=false,active=true;mask[106]=false;\n";
        for (size_t i=0; i<out.views.size(); ++i) {
            const auto type=out.views[i].kind;
            out.source += type==Kind::Constants ? "ConstantBuffer<Constants> " :
                          type==Kind::Structured ? "ByteAddressBuffer " :
                          type==Kind::Line ? "RWTexture1D<float4> " :
                          type==Kind::Volume ? "RWTexture3D<float4> " : "Texture2D<float4> ";
            out.source += "r"+to_string(i)+"=ResourceDescriptorHeap[(tableBytes>>5)+"+to_string(i)+"];\n";
        }
        out.source += body+"}";
        return true;
    }
};
} // namespace

bool LowerImageProgram(const native_shader::Program& program, Bytes psv, Bytes root, ImageProgram& out)
{
    UINT config=0, flags=0, user=0;
    if (!ReadPod(program.io,36,config) || !ReadPod(program.io,40,out.group) ||
        !ReadPod(program.payload,program.record+20,flags)) return false;
    const auto [x,y,z]=out.group;
    if (!x || !y || !z || x>1024 || y>1024 || z>64 || x*y*z>1024 ||
        !ReadBindings(program,psv,root,out,user)) return false;
    Emitter emitter{program,out};
    return emitter.Run(user,config,(flags&32) ? 32 : 64);
}
} // namespace pc_compat::compute_detail
