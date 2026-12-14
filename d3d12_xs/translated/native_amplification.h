#pragma once

#include "native_program.h"
#include "compute_shader_compiler.h"

#include <array>
#include <bit>
#include <string>

namespace pc_compat::native_shader {

// On Scarlett an amplification program writes a payload record and a
// four-DWORD indirect launch. Recover their addresses by dataflow, never
// by assuming that the first or last GLOBAL_STORE is a particular output.
// This subset has group-uniform inputs only. There is no guest memory
// access left once every store has been proved to target one of the two.
inline bool LowerAmplification(const Program& program, Bytes psv, std::string& source,
                               GraphicsSignature& signature)
{
    using compute_detail::ReadPod;
    using std::to_string;
    using translated_shader_cache::owned_cpp_compute::kMaxNativeSourceBytes;
    const auto p=program.payload;
    const auto r=program.record;
    UINT info=0, bytes=0, count=0, ranges=0, config=0, version=0, stride=0, args=0;
    uint8_t user=0;
    std::array<UINT,3> group{}, reflected{};
    // PSV names the actual payload, whereas TS pads each group to 16 bytes.
    // No resources, LDS, scratch or extra user SGPRs in this launch ABI.
    if (!ReadPod(psv,0,info) || info<48 || !ReadPod(psv,4ull+info,count) || count ||
        psv[28]!=UINT(Stage::Amplification) || !ReadPod(psv,4,bytes) ||
        !bytes || bytes%4 || bytes>16384 || !ReadPod(psv,40,reflected) ||
        program.resources || !ReadPod(p,r+56,ranges) || ranges || !ReadPod(p,r+22,user) || user!=5 ||
        !ReadPod(p,r+120,config) || config!=((5u<<1)|(1u<<7)) ||
        !ReadPod(p,r+124,group) || group!=reflected || !group[0] || group[0]>128 ||
        group[1]!=1 || group[2]!=1 || !ReadPod(p,r+144,version) || version!=1 ||
        !ReadPod(p,r+148,stride) || stride!=((bytes+15u)&~15u) ||
        !ReadPod(p,r+152,args) || args!=16) return false;

    // Keep system pointers symbolic. They can participate only in the
    // launch protocol, never become host addresses or shader input data.
    enum Tag { Unknown, Constant, Group, Computed, First, Local, Offset,
               ArgsPage, PayloadPage, ArgsBaseLo, ArgsBaseHi, PayloadBaseLo, PayloadBaseHi,
               ArgsLo, ArgsHi, PayloadLo, PayloadHi, TokenLo, TokenHi };
    struct Value {
        Tag tag;
        UINT bits;
        UINT upper;
        Value() noexcept : tag(Unknown), bits(0), upper(UINT_MAX) {}
        Value(Tag kind, UINT value=0) noexcept : tag(kind), bits(value), upper(UINT_MAX) {}
        bool Is(UINT n) const { return tag==Constant && bits==n; }
        UINT Upper() const { return tag==Constant ? bits : tag==Group ? 65534u : upper; }
        bool Data() const { return tag==Constant || tag==Group || tag==Computed; }
        std::string Text() const {
            if (tag==Group) return "group.x";
            if (tag==Computed) return "a"+std::to_string(bits);
            return std::to_string(bits)+"u";
        }
    };
    std::array<Value,106> s{};
    std::array<Value,256> v{};
    s[2]={ArgsPage}; s[3]={PayloadPage}; s[4]={First}; s[5]={Group};
    Tag carry=Unknown;
    std::vector<Value> payload(bytes/4);
    std::array<Value,4> launch{};
    std::string body;
    bool ended=false;
    size_t pc=0;
    const auto next=[&](UINT& word) {
        if (!ReadPod(program.code,pc,word)) return false;
        pc+=4;
        return true;
    };
    while (pc<program.code.size()) {
        UINT op=0, extra=0;
        if (!next(op) || body.size()>kMaxNativeSourceBytes) return false;
        if (ended) {
            if (op!=0xbf9f0000) return false;
            continue;
        }
        if (op==0xbf810000) { ended=true; continue; }
        if ((op>>16)==0xbfa0 || (op>>16)==0xbf80) continue;
        if ((op>>16)==0xd580) {
            size_t at=pc-4;
            if (!SkipVectorNop(program.code,at)) return false;
            pc=at+4;
            continue;
        }
        if ((op&0xfff0f000u)==0xdc708000u) {
            // GLOBAL_STORE_DWORD[X2/X4/X3], null SADDR, nonnegative offset.
            constexpr UINT widths[]={1,2,4,3};
            const UINT width=widths[(op>>18)&3], offset=op&4095;
            if ((op&0x30800) || offset%4 || !next(extra) || (extra>>16)!=0x7d) return false;
            const UINT addr=extra&255, data=(extra>>8)&255;
            if (addr==255 || data+width>256) return false;
            const auto lo=v[addr], hi=v[addr+1];
            // Store width and issue order are independent of record layout.
            // Snapshot each source before its VGPR can be reused. Launch
            // words are covered exactly once; a payload word may repeat
            // only the identical symbolic value (see below).
            std::span<Value> record;
            bool payloadRecord=false;
            if (lo.tag==ArgsLo && hi.tag==ArgsHi) record=launch;
            else if (lo.tag==PayloadLo && hi.tag==PayloadHi) { record=payload; payloadRecord=true; }
            else return false;
            const UINT first=(lo.bits+offset)/4;
            if (first+width>record.size()) return false;
            for (UINT i=0;i<width;++i) {
                auto& slot=record[first+i];
                const auto& stored=v[data+i];
                if (stored.tag==Unknown) return false;
                if (slot.tag!=Unknown) {
                    // A repeated payload word is the same final memory
                    // write only for the identical symbolic value; keep
                    // the tighter proven bound. Launch words remain
                    // covered exactly once.
                    if (!payloadRecord || slot.tag!=stored.tag || slot.bits!=stored.bits) return false;
                    slot.upper=(std::min)(slot.upper,stored.upper);
                    continue;
                }
                slot=stored;
            }
            continue;
        }
        const bool vmov=(op&0xfe01fe00u)==0x7e000200u;
        const bool smov=(op&0xff80ff00u)==0xbe800300u;
        const UINT dst=(op>>16)&127, a=op&(vmov ? 511u : 255u), b=(op>>8)&255;
        if (!vmov && dst>=s.size()) return false;
        if ((a==255 || (!vmov && !smov && b==255)) && !next(extra)) return false;
        const auto read=[&](UINT n)->Value {
            if (n<s.size()) return s[n];
            if (n>=256) return v[n-256];
            if (n==255) return {Constant,extra};
            UINT bits=0;
            return InlineBits(n,bits) ? Value{Constant,bits} : Value{};
        };
        const auto x=read(a);
        if (x.tag==Unknown) return false;
        if (vmov) { v[(op>>17)&255]=x; continue; }
        if (smov) { s[dst]=x; continue; }
        const auto y=read(b);
        const UINT kind=op>>23;
        const auto savedCarry=carry;
        if (kind!=0x126) carry=Unknown; // S_MUL_I32 preserves SCC.
        if (kind==0x11f || kind==0x121) {
            if (a+1>=s.size() || dst+1>=s.size() || ((a|dst)&1)) return false;
            if (kind==0x11f && y.Is(8) && s[a+1].Is(0) &&
                (x.tag==ArgsPage || x.tag==PayloadPage)) {
                s[dst]={x.tag==ArgsPage ? ArgsBaseLo : PayloadBaseLo};
                s[dst+1]={x.tag==ArgsPage ? ArgsBaseHi : PayloadBaseHi};
            } else if (kind==0x121 && y.Is(4) && x.tag==PayloadLo && !x.bits &&
                       s[a+1].tag==PayloadHi) {
                s[dst]={TokenLo}; s[dst+1]={TokenHi};
            } else return false;
        } else if (kind==0x103 && x.tag==Group && y.tag==First) {
            s[dst]={Local};
        } else if (x.tag==Local && y.tag==Constant &&
                   ((kind==0x11e && y.bits<32) || kind==0x126)) {
            s[dst]={Offset,kind==0x126 ? y.bits : 1u<<y.bits};
        } else if (kind==0x100 && y.tag==Offset &&
                   ((x.tag==ArgsBaseLo && y.bits==args) || (x.tag==PayloadBaseLo && y.bits==stride))) {
            s[dst]={x.tag==ArgsBaseLo ? ArgsLo : PayloadLo};
            carry=x.tag==ArgsBaseLo ? ArgsHi : PayloadHi;
        } else if (kind==0x104 && y.Is(0) &&
                   ((savedCarry==ArgsHi && x.tag==ArgsBaseHi) ||
                    (savedCarry==PayloadHi && x.tag==PayloadBaseHi))) {
            s[dst]={savedCarry};
        } else if (kind==0x120 && x.tag==PayloadHi && y.Is(4)) {
            s[dst]={TokenHi};
        } else if (kind==0x110 && (x.tag==PayloadLo || x.tag==ArgsLo) && y.tag==Constant) {
            // Page addresses are 256-byte aligned. A group's record keeps
            // the alignment shared by its stride and the page base. Only
            // those low bits can be set without changing the record index.
            const UINT step=x.tag==PayloadLo ? stride : args;
            if ((y.bits&3) || y.bits>=(1u<<std::countr_zero(step|256u))) return false;
            s[dst]={x.tag,x.bits|y.bits};
        } else {
            if (!x.Data() || !y.Data()) return false;
            const char* symbol=nullptr;
            const uint64_t left=x.Upper(), right=y.Upper();
            uint64_t upper=UINT_MAX;
            switch (kind) {
            case 0x100: case 0x102: symbol="+"; upper=left+right; break;
            case 0x101: case 0x103: symbol="-"; if (y.Is(0)) upper=left; break;
            case 0x126: symbol="*"; upper=left*right; break;
            case 0x10e: symbol="&"; upper=left<right ? left : right; break;
            // x|y and x^y are each at most x+y over the integers.
            case 0x110: symbol="|"; upper=left+right; break;
            case 0x112: symbol="^"; upper=left+right; break;
            default: return false;
            }
            // Immutable temporaries preserve an earlier store across SGPR
            // reuse and bound source size even for chains of repeated adds.
            s[dst]={Computed,static_cast<UINT>(pc/4)};
            if (upper<=UINT_MAX) s[dst].upper=static_cast<UINT>(upper);
            body+="uint "+s[dst].Text()+"="+x.Text()+symbol+y.Text()+";\n";
        }
    }
    // Console dispatch stores X, zero, then the payload VA in 16-byte
    // units, high word first. Validate all four words after the final
    // store. The host X dimension must be legal for every input group.
    const auto& dispatch=launch[0];
    if (!ended || !dispatch.Data() || dispatch.Upper()>65535 || !launch[1].Is(0) ||
        launch[2].tag!=TokenHi || launch[3].tag!=TokenLo) return false;
    // All active lanes wrote identical values. Publish once, synchronize,
    // then execute the single group-uniform DispatchMesh after reconvergence.
    body+="if(lane==0){\n";
    for (size_t i=0;i<payload.size();++i) {
        if (!payload[i].Data()) return false;
        body+="taskOut.words["+to_string(i)+"]="+payload[i].Text()+";\n";
    }
    body+="}\nGroupMemoryBarrierWithGroupSync();\nDispatchMesh("+dispatch.Text()+",1,1,taskOut);\n}";
    source="struct Payload{uint words["+to_string(payload.size())+"];};groupshared Payload taskOut;\n"
           "[numthreads("+to_string(group[0])+",1,1)]void main(uint3 group:SV_GroupID,uint lane:SV_GroupIndex){\n"+body;
    signature.payloadBytes=bytes;
    return source.size()<=kMaxNativeSourceBytes;
}

} // namespace pc_compat::native_shader
