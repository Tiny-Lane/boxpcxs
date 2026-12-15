#pragma once

#include "native_program.h"
#include "../compute/native_emitter.h"

#include <array>
#include <bit>
#include <string>

namespace pc_compat::native_shader {

// EXP's parameter and VINTRP's attribute are local to their own stage.
// Only the original signature row identifies the same data in both stages.
struct GraphicsLinkage {
    static constexpr UINT rowCount = 32;
    UINT rows = 0, flat = 0, address = 0, fetchCount = 0;
    std::array<UINT, rowCount> rowBySlot{};
    std::array<UINT, rowCount> maskBySlot{};

    using Emitter=compute_detail::rdna::Emitter;
    UINT slots=0, halfSlots=0, packedSlots=0, halfRows=0, clipMask=0, clipRows=0;
    // POS1 can carry either one clip plane vector or one cull plane
    // vector. Their PARAM copies must retain the same row identity.
    UINT cullRows=0;
    bool barycentrics=false;
    enum class HalfMode { NearestEven, TowardZero, Ambiguous };
    HalfMode halfMode=HalfMode::NearestEven;
    UINT compactClip=0, outputFlat=0;
    std::array<uint8_t,rowCount> channels{};
    // One-based signature component per physical halfword. A zero is
    // padding, never a source of data. A signature element always begins
    // on a dword boundary, even if its predecessor had an odd width.
    std::array<std::array<uint8_t,8>,rowCount> halves{};

    bool Read(Bytes io, Stage stage, Bytes container)
    {
        using compute_detail::ReadPod;
        UINT count=0, control=0;
        const bool outputs=stage!=Stage::Pixel;
        if (outputs) {
            if (!ReadPod(io,0x188,count)) return false;
            if (stage==Stage::Vertex && (!ReadPod(io,0xc4,fetchCount) || fetchCount>rowCount))
                return false;
            // PA_CL_VS_OUT_CNTL follows a shorter prologue on NGG.
            if (!ReadPod(io,stage==Stage::Mesh ? 0x194 : 0x1a0,control)) return false;
        } else {
            // SPI_PS_INPUT_ADDR allocates VGPRs in bit order. The only
            // barycentric pair used here is perspective center, in v0:v1.
            if (!ReadPod(io,0x124,count) || !ReadPod(io,0x134,address) ||
                (address&~0x1f02u)) return false;
        }
        if (count>=rowCount) return false;
        std::array<UINT,rowCount> byRow{}, partner{};
        UINT splitRows=0;
        partner.fill(rowCount);
        for (UINT i=0;i<count;++i) {
            const auto e=io.subspan(outputs ? 0xc8+6*i : 0x24+8*i,outputs ? 6 : 8);
            const UINT row=e[1], slot=e[outputs ? 2 : 3], mask=outputs ? 15 : e[2];
            const UINT flags=e[outputs ? 5 : 7];
            const bool half=(flags&(outputs ? 1u : 8u))!=0;
            const bool packed=(flags&(outputs ? 2u : 16u))!=0;
            if ((e[0]!=6 && e[0]!=7 && e[0]!=8) || row>=rowCount || slot>=rowCount || !mask || mask>15 ||
                (outputs ? flags>3 : (flags&~27u) || (flags&3)==3) ||
                (packed && !half) || (half && e[0]!=6) ||
                (slots&(1u<<slot))) return false;
            const UINT bit=1u<<row;
            if (rows&bit) {
                // A float element and a flat integer element can share
                // one signature register but use separate PARAM slots.
                // Only the signature below can prove which columns each
                // slot owns. Do not allow a second copy of an element.
                if (stage==Stage::Mesh || e[0]!=6 || half || ((splitRows|clipRows|cullRows)&bit) ||
                    (halfSlots&(1u<<byRow[row])) ||
                    (!outputs && (!(flat&bit) || !(flags&1) || (mask&maskBySlot[byRow[row]]))))
                    return false;
                splitRows|=bit;
            } else byRow[row]=slot;
            if (e[0]==7) clipRows|=1u<<row;
            if (e[0]==8) cullRows|=1u<<row;
            if (half) halfSlots|=1u<<slot;
            if (packed) {
                packedSlots|=1u<<slot;
                if (!outputs && e[5]!=row) {
                    if (e[5]>=rowCount) return false;
                    partner[slot]=e[5];
                }
            }
            if (!outputs) {
                if (flags&1) flat|=1u<<row;
                else if (!(address&2)) return false;
                else if (half) barycentrics=true;
            }
            rows|=1u<<row;
            slots|=1u<<slot;
            rowBySlot[slot]=row;
            maskBySlot[slot]=mask;
            channels[row]=15;
        }

        Bytes table;
        if (!translated_shader_cache::detail::FindDxbcChunk(container,outputs ? "OSG1" : "ISG1",table))
            return !halfSlots && !clipRows && !cullRows && !splitRows && !control;
        UINT n=0, first=0, declared=0, distances=0, integer=0;
        if (!ReadPod(table,0,n) || !ReadPod(table,4,first) || first!=8 || n>4*rowCount ||
            !compute_detail::ContainsRange(table.size(),first,n*32ull)) return false;
        channels.fill(0);
        std::array<UINT,rowCount> starts{}, occupied{};
        std::array<uint8_t,rowCount> integerChannels{};
        bool position=false, front=false, cull=false;
        for (UINT i=0;i<n;++i) {
            std::array<UINT,8> entry{};
            if (!ReadPod(table,first+i*32,entry)) return false;
            const auto [stream,name,index,system,type,row,masks,precision]=entry;
            const UINT mask=masks&255;
            if (stream || precision || name<first+n*32 || name>=table.size() ||
                row>=rowCount || !mask || mask>15) return false;
            if (occupied[row]&mask) return false;
            occupied[row]|=mask;
            if (system==1) {
                if (position || index || type!=3 || (outputs ? mask!=15 : (((address>>8)&15)&~mask)!=0))
                    return false;
                position=true;
                continue;
            }
            if (!outputs && system==9) {
                if (front || index || type!=1 || !std::has_single_bit(mask)) return false;
                front=true;
                continue;
            }
            if ((system && system!=2 && system!=3) || (type!=6 && (type<1 || type>3)) ||
                (channels[row] && bool(halfRows&(1u<<row))!=(type==6)))
                return false;
            const UINT low=std::countr_zero(mask);
            if ((mask>>low)!=(1u<<std::popcount(mask))-1) return false;
            if (system==2 || system==3) {
                if (distances || index || type!=3 || low) return false;
                distances=1u<<row;
                cull=system==3;
                clipMask=mask;
            }
            if (type==6) halfRows|=1u<<row;
            if (type==1 || type==2) {
                integer|=1u<<row;
                integerChannels[row]|=static_cast<uint8_t>(mask);
            }
            channels[row]|=static_cast<uint8_t>(mask);
            starts[row]|=1u<<low;
            declared|=1u<<row;
        }
        // POS1 drives clipping or primitive culling. PARAM carries the
        // independently exported interpolator for PS. Its FSSM kind must
        // agree with the system value even when both have equal widths.
        if ((rows&~declared) || (clipRows|cullRows)!=(distances&rows) ||
            (cull ? clipRows : cullRows) || (outputs && (clipRows|cullRows)!=distances) ||
            (distances && channels[std::countr_zero(distances)]!=clipMask)) return false;
        // Unread PS declarations still participate in the stage link.
        if (cull) cullRows=distances;
        else clipRows=distances;
        if (outputs) {
            const UINT planes=cull ? clipMask<<8 : clipMask;
            if (!position || control!=(planes ? 0x400000u|planes : 0u)) return false;
        } else {
            if (((address&0xf00) && !position) || ((address&0x1000) && !front)) return false;
            if ((integer&rows)&~flat) return false;
            flat|=integer&~rows;
        }
        // A declared but unread pixel input still occupies space in the
        // original signature. Keep the same row order at both ends.
        if (std::popcount(declared)+int(clipMask!=0)>=int(rowCount)) return false;
        for (UINT set=declared;set;set&=set-1) {
            const UINT row=std::countr_zero(set), mask=channels[row];
            if (mask&(mask+1)) return false;
        }
        UINT available=halfRows&~rows, named=rows;
        for (UINT set=slots;set;set&=set-1) {
            const UINT slot=std::countr_zero(set), row=rowBySlot[slot];
            if (bool(halfRows&(1u<<row))!=bool(halfSlots&(1u<<slot))) return false;
            if (!(packedSlots&(1u<<slot))) {
                if (splitRows&(1u<<row)) {
                    // FSSM lists the ordinary float parameter first and
                    // the integer tail separately. The PS has explicit
                    // masks for both slots. EXP may enable all four
                    // channels, including padding belonging to neither
                    // element in this slot.
                    const UINT upper=integerChannels[row], lower=channels[row]&~upper;
                    if (!lower || !upper || (lower&(lower+1)) ||
                        starts[row]!=(1u|(lower+1))) return false;
                    const UINT part=slot==byRow[row] ? lower : upper;
                    if (!outputs && maskBySlot[slot]!=part) return false;
                    maskBySlot[slot]=part;
                }
                else if (outputs) maskBySlot[slot]=channels[row];
                else if (maskBySlot[slot]&~channels[row]) return false;
            }
            if (partner[slot]==rowCount) continue;
            const UINT bit=1u<<partner[slot];
            if (!(available&bit)) return false;
            available&=~bit;
        }
        // Reserve explicit pixel partners before assigning the omitted
        // ones. FSSM implicitly pairs each leading row with the next
        // unclaimed half row, independent of the local slot numbers.
        for (UINT set=rows&halfRows;set;set&=set-1) {
            const UINT row=std::countr_zero(set), slot=byRow[row];
            if (!(packedSlots&(1u<<slot))) {
                for (UINT col=0;col<4;++col) if (channels[row]&(1u<<col))
                    halves[slot][2*col]=static_cast<uint8_t>(4*row+col+1);
                continue;
            }
            const UINT next=available&~((1u<<row)-1);
            if (partner[slot]==rowCount && next) {
                partner[slot]=std::countr_zero(next);
                available&=~(1u<<partner[slot]);
            }
            if (partner[slot]!=rowCount) {
                named|=1u<<partner[slot];
                if (flat&(1u<<row)) flat|=1u<<partner[slot];
            }
        }
        if (outputs && named!=declared) return false;
        std::array<UINT,rowCount> used{};
        const auto place=[&](UINT slot,UINT row,UINT col) {
            const UINT end=std::countr_zero((starts[row]&~((2u<<col)-1))|UINT(channels[row]+1));
            const UINT width=end-col, words=(width+1)/2;
            if (used[slot]+words>4) return false;
            for (UINT j=0;j<width;++j)
                halves[slot][2*used[slot]+j]=static_cast<uint8_t>(4*row+col+j+1);
            used[slot]+=words;
            return true;
        };
        // Lead elements reserve dwords first. Multiple elements sharing
        // one register use the remaining space in signature row order.
        UINT packedRows=0;
        for (UINT set=rows&halfRows;set;set&=set-1) {
            const UINT row=std::countr_zero(set), slot=byRow[row];
            if (!(packedSlots&(1u<<slot))) continue;
            packedRows|=1u<<row;
            if (!place(slot,row,0)) return false;
            // The PS entry's mask covers the lead element. Additional
            // dwords come from the partner row and trailing elements.
            if (!outputs && (((1u<<used[slot])-1)&~maskBySlot[slot])) return false;
            if (partner[slot]!=rowCount && !place(slot,partner[slot],0)) return false;
        }
        for (UINT set=packedRows|(named&~rows);set;set&=set-1) {
            const UINT row=std::countr_zero(set);
            for (UINT more=starts[row]&~1u;more;more&=more-1) {
                bool placed=false;
                for (UINT free=packedRows;free;free&=free-1) {
                    const UINT firstRow=std::countr_zero(free);
                    if (bool(flat&(1u<<row))!=bool(flat&(1u<<firstRow))) continue;
                    if (place(byRow[firstRow],row,std::countr_zero(more))) { placed=true; break; }
                }
                if (!placed) return false;
            }
        }
        for (UINT set=packedSlots;set;set&=set-1) {
            const UINT slot=std::countr_zero(set);
            // FSSM's four-bit mask alone cannot name the two rows of
            // a packed attribute. Its actual dwords follow the elements.
            maskBySlot[slot]=(1u<<used[slot])-1;
        }
        rows=declared;
        // A full 128-lane mesh may exhaust the host output allocation
        // when POS1 and a user interpolator both carry SV_ClipDistance.
        // Use one semantic for a dense signature only. The producer
        // must separately prove that the two guest exports are equal.
        if (stage!=Stage::Vertex && clipRows && !(flat&clipRows) && MeshBytes(128,128)>32768) {
            compactClip=clipMask;
            // A trailing +0 plane cannot clip. Never infer this from
            // unused signature bits: MeshExports must prove the value on
            // the emitting lanes. The PS still validates the original
            // guest signature and cannot interpolate an omitted channel.
            while (compactClip>1 && MeshBytes(128,128)>32768) compactClip>>=1;
        }
        return true;
    }

    UINT MeshBytes(UINT vertices,UINT primitives) const
    {
        // DXIL counts DWORD components, rounding each output array up
        // to a multiple of 32. SV_CullPrimitive costs one DWORD.
        UINT width=4+(compactClip ? 0u : UINT(std::popcount(clipMask)));
        for (UINT set=rows;set;set&=set-1) {
            const UINT row=std::countr_zero(set);
            const UINT n=(compactClip && (clipRows&(1u<<row))) ?
                std::popcount(compactClip) : std::popcount(channels[row]);
            width+=(halfRows&(1u<<row)) ? (n+1)/2 : n;
        }
        return 4u*(width*((vertices+31u)&~31u)+((primitives+31u)&~31u));
    }

    // Snapshot each actual dword at EXP. In particular an odd half
    // element never borrows its padding from the next element.
    bool ExportParameters(Emitter& e,UINT slot,UINT mask,UINT extra,UINT& written,
                          bool& distance,bool mesh) const
    {
        const bool clip=slot==13;
        if (clip) {
            if (distance || !clipMask) return false;
            distance=true;
        } else {
            if (slot<32 || slot>=64) return false;
            slot-=32;
            if (!maskBySlot[slot] || (written&(1u<<slot))) return false;
            written|=1u<<slot;
        }
        const UINT required=clip ? clipMask : maskBySlot[slot];
        // A VS can send all four channels for a shorter element. Only
        // components present in OSG1 are connected to the next stage.
        if (mask!=required && (mesh || mask!=15)) return false;
        const std::string prefix=mesh ? "if(active)meshVertex." : "";
        for (UINT ch=0;ch<4;++ch) {
            if (!(mask&(1u<<ch))) continue;
            const auto word=e.Read(256+((extra>>(8*ch))&255),0);
            if (!e.valid) return false;
            if (!(required&(1u<<ch))) continue;
            if (compactClip && !(compactClip&(1u<<ch)) &&
                (clip || (clipRows&(1u<<rowBySlot[slot])))) {
                if (!mesh || !e.state.zero[(extra>>(8*ch))&255]) return false;
                continue;
            }
            if (!clip && (halfSlots&(1u<<slot))) {
                for (UINT high=0;high<2;++high) {
                    const auto component=halves[slot][2*ch+high];
                    if (!component) continue;
                    // Preserve the guest bits, including NaN payloads. A
                    // logical pair can arrive in different PARAM exports.
                    if (mesh) e.body+="if(active)";
                    e.body+="halfBits["+std::to_string(component-1)+"]="+word+
                            (high ? ">>16;\n" : "&65535u;\n");
                }
            } else {
                const auto field=clip ? (compactClip ? Attribute(4*std::countr_zero(clipRows)+ch) :
                    std::string("clipValue.")+"xyzw"[ch]) : Attribute(4*rowBySlot[slot]+ch);
                e.body+=prefix+field+"=asfloat("+word+");\n";
            }
        }
        return true;
    }

    static std::string Attribute(UINT component)
    {
        return "attr"+std::to_string(component/4)+"."+"xyzw"[component%4];
    }

    std::string Declaration(UINT row) const
    {
        const auto n=std::to_string(row);
        const auto width=std::popcount(channels[row]);
        const bool half=(halfRows&(1u<<row))!=0;
        if (compactClip && (clipRows&(1u<<row)))
            return "float"+std::to_string(std::popcount(compactClip))+" attr"+n+":SV_ClipDistance0";
        // Two short outputs may share a register only when the PS
        // interpolation qualifiers agree. Integer half pairs are already flat.
        const std::string qualifier=(outputFlat&(1u<<row)) ? "nointerpolation " : "";
        return qualifier+(half ? "uint" : "float")+std::to_string(half ? (width+1)/2 : width)+
               " attr"+n+":TEXCOORD"+n;
    }

    // Keep the D3D12 mesh output within the 32 KiB allocation limit by
    // carrying two half components per DWORD. Pack in logical row order
    // after every export, independent of each stage's physical layout.
    void PackOutputs(std::string& body,bool mesh) const
    {
        if (!halfRows) return;
        body.insert(0,"uint halfBits[128];\n");
        for (UINT set=halfRows;set;set&=set-1) {
            const UINT row=std::countr_zero(set);
            for (UINT i=0;i<4;i+=2) {
                if (!(channels[row]&(1u<<i))) continue;
                if (mesh) body+="meshVertex.";
                body+=Attribute(4*row+i/2)+"=halfBits["+std::to_string(4*row+i)+"]";
                if (channels[row]&(2u<<i))
                    body+="|(halfBits["+std::to_string(4*row+i+1)+"]<<16)";
                body+=";\n";
            }
        }
    }

    static std::string HalfBits(UINT component,int vertex=-1)
    {
        auto value=Attribute(4*(component/4)+(component%4)/2);
        if (vertex>=0) value="GetAttributeAtVertex("+value+","+std::to_string(vertex)+")";
        return "("+value+((component&1) ? ">>16)" : "&65535u)");
    }

    std::string ClipDeclaration() const
    {
        return "float"+std::to_string(std::popcount(clipMask))+
               (cullRows ? " clipValue:SV_CullDistance0" : " clipValue:SV_ClipDistance0");
    }

    // The override is local to pixel interpolation. An f32 operation
    // can read half inputs under either mode, but a different operation
    // that produces a rounded half still needs its own MODE lowering.
    bool AllowsRounding(UINT op) const
    {
        if (halfMode==HalfMode::NearestEven) return true;
        const UINT family=op>>26, tag=op>>25;
        if (family==0x33) return (op>>16)==0xcc20; // MIX_F32
        if ((op>>31) && family!=0x35) return true;
        const UINT kind=family==0x35 ? (op>>16)&1023 : tag==63 ? 384+((op>>9)&255) :
                        tag==62 ? (op>>17)&255 : 256+tag;
        return kind!=0x18a && kind!=0x34b && (kind<0x1d4 || kind>0x1d8) &&
               (kind<0x1db || kind>0x1e1) &&
               kind!=0x351 && kind!=0x354 && kind!=0x357 &&
               (kind<0x132 || kind>0x136) && kind!=0x139 && kind!=0x13a;
    }

    // P1LL yields a full f32 accumulator. P2 may write a different VGPR,
    // or replace just one half of that accumulator. GetAttributeAtVertex
    // and perspective barycentrics keep both intermediate values visible.
    bool InterpolateHalf(Emitter& e,UINT op) const
    {
        const UINT arg=e.Next(), slot=arg&63, ch=(arg>>6)&3, high=(arg>>8)&1;
        const UINT dst=op&255, src=(arg>>9)&511, acc=(arg>>18)&511;
        const bool second=(op>>16)==0xd75a;
        if (!e.valid || slot>=rowCount || !(halfSlots&(1u<<slot)) ||
            !(maskBySlot[slot]&(1u<<ch)) || (flat&(1u<<rowBySlot[slot])) ||
            e.state.pendingBuffer[dst] || e.state.HasSpill(dst) ||
            src!=256+UINT(second) || e.state.v[src-256] || e.state.pendingBuffer[src-256] ||
            (op&0x3f00) || (arg>>29) || (!second && ((op&0xc000) || (arg>>18)))) return false;
        const UINT component=halves[slot][2*ch+high];
        if (!component) return false;
        const auto first="f16tof32("+HalfBits(component-1,0)+")";
        const auto other="f16tof32("+HalfBits(component-1,second ? 2 : 1)+")";
        if (!second) {
            e.Put(dst,"asuint(mad(bary.y,"+other+"-"+first+","+first+"))");
            return true;
        }
        auto result="mad(bary.z,"+other+"-"+first+",asfloat("+e.Read(acc,0)+"))";
        if (!e.valid || acc<256) return false;
        constexpr const char* scale[]{"","*2.0","*4.0","*0.5"};
        result+=scale[(arg>>27)&3];
        if (op&0x8000) result="saturate("+result+")";
        if (halfMode==HalfMode::Ambiguous) return false;
        result=(halfMode==HalfMode::TowardZero ? "halfTowardZero(asuint(" : "halfNearestEven(asuint(")+
               result+"))";
        const bool upper=(op&0x4000)!=0;
        if (upper) result="("+result+"<<16)";
        // Preserve the other half, including the entry barycentric VGPRs
        // which are represented by the host semantic until overwritten.
        const auto old=dst<2 && !e.state.v[dst] ?
            std::string(dst ? "asuint(bary.z)" : "asuint(bary.y)") : e.V(dst);
        result+="|("+old+(upper ? "&65535u)" : "&0xffff0000u)");
        e.Put(dst,result,true);
        return e.valid;
    }

    // A normal P1 only participates in a full pair. Its intermediate
    // remains unavailable until P2 consumes the same attribute channel.
    bool Interpolate(Emitter& e,UINT op,std::array<UINT,256>& partial) const
    {
        if ((op>>26)!=0x32) {
            const UINT bary=(op>>16)==0xd75a ? 1u : 0u;
            if (partial[op&255] || partial[bary]) return false;
            return InterpolateHalf(e,op);
        }
        const UINT dst=(op>>18)&255, src=op&255, step=(op>>16)&3;
        const UINT slot=(op>>10)&63, chan=(op>>8)&3, pair=slot*4+chan+1;
        if (slot>=rowCount || !(maskBySlot[slot]&(1u<<chan)) || e.state.pendingBuffer[dst])
            return false;
        const UINT row=rowBySlot[slot];
        if (compactClip && (clipRows&(1u<<row)) && !(compactClip&(1u<<chan))) return false;
        if (partial[dst]!=(step==1 ? pair : 0)) return false;
        if (flat&(1u<<row)) {
            if (step!=2 || src!=2) return false; // P0, the provoking vertex
            if (halfSlots&(1u<<slot)) {
                const auto lo=halves[slot][2*chan], hi=halves[slot][2*chan+1];
                if (!lo) return false;
                auto value=HalfBits(lo-1);
                if (hi) value+="|("+HalfBits(hi-1)+"<<16)";
                e.Put(dst,value,true);
                return true;
            }
        } else {
            if ((halfSlots&(1u<<slot)) || step>1 || src!=step || e.state.v[src] || partial[src])
                return false;
            if (!step) {
                partial[dst]=pair;
                e.state.v.reset(dst);
                return true;
            }
            partial[dst]=0;
        }
        e.Put(dst,"asuint("+Attribute(4*row+chan)+")");
        return true;
    }

    UINT Key() const { return rows ? rows : UINT_MAX; }

    // DXC assigns consecutive host registers in declaration order. Sort
    // by guest row independently of table order and instruction order.
    std::string Parameters(bool vertex) const
    {
        std::string result;
        for (UINT pending = rows; pending; pending &= pending-1) {
            const UINT row=std::countr_zero(pending);
            if (!result.empty()) result += ",";
            if (vertex) result += "out ";
            else if ((flat|halfRows)&(1u<<row)) result += "nointerpolation ";
            result+=Declaration(row);
        }
        return result;
    }

    std::string PixelInputs(compute_detail::rdna::Emitter& e,bool conservativeDepth) const
    {
        // Reserve register zero on both sides of the rasterizer. A PS
        // reading only position can then share a VS/MS that also writes
        // user parameters. Only SPI-enabled components enter guest VGPRs.
        std::string parameters;
        if (rows || (address&0xf00)) {
            // DXIL requires screen-linear centroid position for a pixel-
            // frequency conservative depth export. Do not force per-sample
            // invocation or change interpolation of any user parameters.
            if (conservativeDepth) parameters="noperspective centroid ";
            parameters+="float4 pos:SV_Position";
        }
        if (rows) parameters+=","+Parameters(false);
        UINT next = (address & 2) ? 2 : 0;
        if (address & 0xf00) {
            for (UINT i=0; i<4; ++i) if (address & (0x100u << i))
                e.Put(next++, std::string("asuint(pos.") + "xyzw"[i] + ")");
        }
        if (address & 0x1000) {
            if (!parameters.empty()) parameters += ",";
            parameters += "bool front:SV_IsFrontFace";
            e.Put(next, "uint(front)");
        }
        if (barycentrics) {
            if (!parameters.empty()) parameters+=",";
            parameters+="float3 bary:SV_Barycentrics";
        }
        return parameters;
    }

    // The host IA performs the conversion specified by its input layout.
    // Match signature rows to the fetch program's actual VGPR assignments.
    // A semantic name comes from the container and must be an identifier.
    bool Fetch(Bytes io, Bytes container, compute_detail::rdna::Emitter& e,
               std::string& inputs, GraphicsSignature& signature) const
    {
        using compute_detail::ReadPod;
        Bytes table;
        UINT count = 0, start = 0, seen = 0;
        if (!fetchCount || !translated_shader_cache::detail::FindDxbcChunk(container,"ISG1",table) ||
            !ReadPod(table,0,count) || !ReadPod(table,4,start) || start != 8 || count > rowCount ||
            !compute_detail::ContainsRange(table.size(),start,count*32ull)) return false;
        for (UINT i=0; i<fetchCount; ++i) {
            const auto f = io.subspan(0x24 + i*5,5);
            if (f[0]!=6 || f[1]>=rowCount || !f[2] || f[2]>15 || f[3]<4 ||
                f[4]!=std::bit_width(UINT(f[2]))-1 || f[3]+f[4]>=256 || (seen & (1u<<f[1])))
                return false;
            seen |= 1u<<f[1];
            UINT covered=0;
            for (UINT j=0; j<count; ++j) {
                std::array<UINT,8> entry{};
                if (!ReadPod(table,start+j*32,entry)) return false;
                const auto [stream,name,index,system,type,row,masks,precision]=entry;
                const UINT mask=masks&255;
                if (row!=f[1] || !(mask&f[2])) continue;
                if (stream || system || type<1 || type>3 || mask>15 || precision ||
                    (mask&covered) || name<start+count*32 || name>=table.size()) return false;
                const UINT width=std::popcount(mask), low=std::countr_zero(mask);
                if ((mask>>low)!=(1u<<width)-1) return false;
                std::string semantic;
                for (size_t k=name; k<table.size() && table[k]; ++k) {
                    const auto ch=table[k];
                    if (semantic.size()>=255 || !((ch>='A' && ch<='Z') || (ch>='a' && ch<='z') ||
                        ch=='_' || (!semantic.empty() && ch>='0' && ch<='9'))) return false;
                    semantic += static_cast<char>(ch);
                }
                if (semantic.empty() || name+semantic.size()>=table.size()) return false;
                const auto id="a"+std::to_string(j);
                inputs += ",";
                inputs += type==1 ? "uint" : type==2 ? "int" : "float";
                inputs += std::to_string(width)+" "+id+":"+semantic+std::to_string(index);
                ++signature.inputElements;
                for (UINT k=0; k<width; ++k) {
                    if (!(f[2] & (1u<<(low+k)))) continue;
                    const UINT reg=f[3]+low+k;
                    if (e.state.v[reg]) return false;
                    e.Put(reg,"asuint("+id+"."+ "xyzw"[k]+")");
                    // S_SWAPPC's fetch shader issues VMEM reads. The
                    // caller still needs to wait before using the results.
                    e.state.pendingBuffer[reg]=1;
                }
                covered |= mask;
            }
            if ((f[2]&covered)!=f[2]) return false;
        }
        return true;
    }
};

} // namespace pc_compat::native_shader
