#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

namespace {
// VOP3 and SDWA encode these fields at different offsets. Both scale
// the floating-point result before clamping it to the unit interval.
std::string FloatOutput(std::string value, UINT scale, bool clamp)
{
    if (scale) value="("+value+")*"+(scale==1 ? "2.0" : scale==2 ? "4.0" : "0.5");
    if (clamp) value="saturate("+value+")";
    return "asuint("+value+")";
}

// The compact and DPP forms use the same half-width arithmetic. Source
// selection precedes it, and the destination is rounded exactly once.
std::string Binary16(UINT kind, const std::string& x, const std::string& y)
{
    switch (kind) {
    case 0x132: case 0x303: return x+"+"+y;
    case 0x133: case 0x304: return x+"-"+y;
    case 0x134: return y+"-"+x;
    case 0x135: case 0x305: return x+"*"+y;
    case 0x139: case 0x309: return "max("+x+","+y+")";
    case 0x13a: case 0x30b: return "min("+x+","+y+")";
    default: return {};
    }
}

// DPP, SDWA and ordinary VOP2 apply the same 24-bit truncation
// after operand selection. For a signed high product subtract one
// copy of the opposite factor for each negative operand.
std::string Product24(UINT kind, const std::string& a, const std::string& b)
{
    const bool sign=kind==0x109 || kind==0x10a || kind==0x142;
    const auto factor=[&](const std::string& v) {
        return sign ? "asuint(asint("+v+"<<8)>>8)" : "("+v+"&0xffffffu)";
    };
    const auto x=factor(a), y=factor(b);
    if (kind==0x10a)
        return "highProduct("+x+","+y+")-("+x+">>31?"+y+":0u)-("+y+">>31?"+x+":0u)";
    if (kind==0x10c) return "highProduct("+x+","+y+")";
    return x+"*"+y;
}

// No clamp or output modifiers. Only callers which implement field
// placement can accept a byte/word destination and its unused-bit mode.
bool DecodeSdwa(UINT extra, bool single, UINT& a, UINT& b, UINT& select0, UINT& select1,
                UINT* placement=nullptr)
{
    const UINT field=(extra>>8)&31;
    if ((extra&0x7070e000u) || ((extra>>16)&7)==7 ||
        ((extra>>24)&7)==7 || (single && (extra>>24))) return false;
    if (field!=6 && (!placement || (field&7)>=6 || (field>>3)==3)) return false;
    if (placement) *placement=field;
    a=(extra&255)+((extra&0x800000) ? 0 : 256);
    if (extra>>31) b-=256;
    select0=(extra>>16)&15;
    select1=(extra>>24)&15;
    return a!=255 && (single || b!=255);
}

// SDWA selects a subword before the instruction interprets signedness.
// Keep all shifts in range, including the whole-DWORD selection.
std::string SelectedWord(std::string input, UINT selector)
{
    const UINT select=selector&7;
    if (select==6) return input;
    const UINT width=select<4 ? 8 : 16, bit=width*(select<4 ? select : select-4);
    const auto bits="("+input+"<<"+Emitter::Bits(32-bit-width)+")";
    return (selector&8 ? "asuint(asint("+bits+")>>" : "("+bits+">>")+Emitter::Bits(32-width)+")";
}

// Mirror SelectedWord on a mask of possible one bits. A selected sign
// bit can fill every higher bit, even if the source mask was narrow.
UINT SelectedBits(UINT input, UINT selector)
{
    const UINT select=selector&7;
    if (select==6) return input;
    const UINT width=select<4 ? 8 : 16, bit=width*(select<4 ? select : select-4);
    const UINT mask=(1u<<width)-1, bits=(input>>bit)&mask;
    return (selector&8) && (bits&(1u<<(width-1))) ? bits|~mask : bits;
}

struct WordPair { std::string lo, hi; };

// An inline integer extends its sign, a 32-bit literal extends with zero,
// and an inline floating constant contributes its binary64 bit pattern.
// Read both halves through the normal VMEM/SMEM dependency checks.
WordPair ReadPair(Emitter& e, UINT src, UINT literal)
{
    if ((src<105 && !(src&1)) || (src>=256 && src<511))
        return {e.Read(src,0),e.Read(src+1,0)};
    if (src==125) return {"0u","0u"}; // NULL
    if (src==255) return {Emitter::Bits(literal),"0u"};
    UINT bits=0;
    if (!native_shader::InlineBits(src,bits)) { e.valid=false; return {}; }
    if (src<240) return {Emitter::Bits(bits),bits>>31 ? "~0u" : "0u"};
    // GFX10's inline reciprocal of 2*pi uses the full binary64 mantissa.
    const auto wide=src==248 ? 0x3fc45f306dc9c882ull :
        std::bit_cast<uint64_t>(static_cast<double>(std::bit_cast<float>(bits)));
    return {Emitter::Bits(UINT(wide)),Emitter::Bits(UINT(wide>>32))};
}

// Floating literals occupy the high DWORD on GFX10. In contrast to
// integer pair operations, ABS and NEG apply only to the sign bit there.
std::string DoubleOperand(Emitter& e,UINT src,UINT literal,bool absolute,bool negate)
{
    const auto pair=src==255 ? WordPair{"0u",Emitter::Bits(literal)} : ReadPair(e,src,literal);
    auto high=pair.hi;
    if (absolute) high="("+high+"&0x7fffffffu)";
    if (negate) high="("+high+"^0x80000000u)";
    return "asdouble("+pair.lo+","+high+")";
}

// Compare register pairs without requiring host Int64ShaderOps. For
// equal high halves the low halves are unsigned even for a signed test.
std::string ComparePair(const WordPair& a, const WordPair& b, UINT rel, bool sign)
{
    const auto eq=a.hi+"=="+b.hi;
    if (rel==2 || rel==5)
        return std::string(rel==5 ? "!(" : "(")+eq+"&&"+a.lo+"=="+b.lo+")";
    const auto high=[&](const WordPair& p) { return sign ? "asint("+p.hi+")" : p.hi; };
    const char* order=rel<4 ? "<" : ">";
    return "("+eq+"?"+a.lo+order+((rel==3 || rel==6) ? "=" : "")+b.lo+
           ":"+high(a)+order+high(b)+")";
}
} // namespace

// SV_GroupIndex is the guest lane number for a single complete wave.
// Cache each immutable source version once, even when a later read
// selects another lane. All barriers must be reached by every thread.
std::string Emitter::Lanes(UINT reg)
{
    if (!state.v[reg] || state.PendingVector(reg) || masked || guarded || !targets.empty() ||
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

bool Emitter::Swizzle(UINT op)
{
    const UINT arg=Next(), dst=arg>>24;
    const bool permute=op>>16==0xdacc;
    if (!valid || (arg&(permute ? 0xff0000 : 0xffff00)) || !program.resources ||
        threads%32 || state.PendingVector(dst)) return false;
    // GFX10 SWIZZLE and BPERMUTE never cross a 32-lane boundary, even in wave64.
    // Read every host lane before applying the destination EXEC mask.
    // A masked source supplies zero and an inactive destination survives.
    const UINT reg=(permute ? arg>>8 : arg)&255;
    // A previous masked write over an image spill supplies every active
    // source lane. Inactive lanes supply ISA zero before the exchange,
    // so neither the data nor BPERMUTE's address can expose a selector.
    const auto operand=[&](UINT r) {
        if (masked && HasLocalImageWord(256+r)) return V(r);
        return Read(256+r,0);
    };
    const auto source=operand(reg);
    std::string location;
    if (permute) {
        auto address=operand(arg&255);
        if (masked && HasLocalImageWord(256+(arg&255))) address="(active?"+address+":0u)";
        location="(("+address+"+"+Bits(op&65535)+")>>2)&31u";
    } else if (op&0x8000) {
        location="(l&~3u)|(("+Bits(op&255)+">>((l&3u)*2u))&3u)";
    } else {
        location="((l&"+Bits(op&31)+")|"+Bits((op>>5)&31)+")^"+Bits((op>>10)&31);
    }
    if (!valid) return false;
    // A direct-register program has no WaveSize(32) attribute.
    if (out.directRegister!=UINT_MAX) location="(l&~31u)|("+location+")";
    body+="{uint l=WaveGetLaneIndex(),k="+location+";uint value=WaveReadLaneAt("+
          (masked ? "active?"+source+":0u" : source)+",k);";
    Put(dst,"value",state.packed[reg]);
    // A DS exchange has an LGKM dependency even though it touches no
    // LDS bytes. An opaque destination gains only a same-EXEC numeric
    // definition. Every consumer still has to wait for this issue.
    if (state.opaque[dst] && state.tailMask==UINT_MAX && !state.HasSpill(dst))
        state.sparseLocal.set(dst);
    state.IssueLocal(dst,1);
    body+="}\n";
    return valid;
}

bool Emitter::LocalMemory(UINT op)
{
    const UINT kind=(op>>18)&255;
    const bool load=kind>=54 && kind<=56;
    const bool narrowStore=kind==30 || kind==31 || kind==0xa0 || kind==0xa1;
    const bool narrowLoad=(kind>=57 && kind<=60) || (kind>=0xa2 && kind<=0xa7);
    // The return variants share the low five opcode bits. WRXCHG
    // exists only in the return form. Opcode 13 is a plain write.
    const UINT operation=kind&31;
    const bool atomic=kind<64 && (operation<=1 || (operation>=5 && operation<=11) ||
                                 operation==16 || kind==45);
    const bool returns=atomic && kind>=32, compare=atomic && operation==16;
    if (!localWords || (op&0x30000) ||
        (!load && !atomic && !narrowStore && !narrowLoad && (kind<13 || kind>15))) return false;
    const auto arg=Next();
    const UINT addr=arg&255, first=(arg>>8)&255, second=(arg>>16)&255, dst=arg>>24;
    if (narrowStore || narrowLoad) {
        const bool halfword=kind==31 || kind==59 || kind==60 || kind==0xa1 || kind>=0xa6;
        const UINT offset=op&65535, bytes=halfword ? 2u : 1u;
        if (second || (narrowStore ? dst : first) || offset+bytes>localWords*4) return false;
        // Test before the 32-bit addition. A naturally aligned halfword
        // cannot straddle two DWORDs. Snapshot VADDR before changing VDST.
        const auto base=Read(256+addr,0);
        const auto ok="base<="+Bits(localWords*4-offset-bytes)+(halfword ? "&&(at&1u)==0u" : "");
        const auto mask=Bits(halfword ? 65535u : 255u);
        body+="{uint base="+base+",at=base+"+Bits(offset)+",shift=(at&3u)*8u;\n";
        if (narrowStore) {
            // Multiple lanes may own disjoint fields in the same DWORD.
            // Retry with the observed value so no update loses a sibling
            // byte, including when a host wave interleaves its accesses.
            const auto data=Read(256+first,0);
            body+="if("+std::string(masked ? "active&&" : "")+ok+"){uint field="+mask+
                  "<<shift,bits=(("+data+(kind>=0xa0 ? ">>16" : "")+")<<shift)&field;"
                  "uint seen=0u,prior;[allow_uav_condition]do{prior=seen;"
                  "InterlockedCompareExchange(lds[at>>2],prior,(prior&~field)|bits,seen);"
                  "}while(prior!=seen);}\n";
        } else {
            const bool sign=kind==57 || kind==59 || kind==0xa4 || kind==0xa5;
            const auto ext=Bits(32-8*bytes);
            std::string value="(lds[at>>2]>>shift)";
            value=sign ? "asuint(asint("+value+"<<"+ext+")>>"+ext+")" : "("+value+"&"+mask+")";
            value="(("+ok+")?("+value+"):0u)";
            if (kind>=0xa2) {
                // D16 reads preserve the other half. Require its reaching
                // definition, even when the load aliases its address.
                const auto original=Read(256+dst,0);
                value=(kind&1) ? "("+original+"&65535u)|("+value+"<<16)" :
                                 "("+original+"&0xffff0000u)|("+value+"&65535u)";
            }
            Put(dst,value,kind>=0xa2,true);
        }
        state.IssueLocal(dst,narrowLoad ? 1u : 0u);
        body+="}\n";
        return valid;
    }
    const bool pair=!atomic && kind!=13 && kind!=54;
    if (atomic ? ((!compare && second) || (!returns && dst)) :
        load ? (first || second || (pair && dst==255)) : (dst || (!pair && second))) return false;
    // DS_READ2 and DS_WRITE2 encode two independent dword offsets.
    // The ST64 variants scale each by 64 dwords, not 64 bytes.
    const UINT scale=(kind==15 || kind==56) ? 256 : 4;
    const UINT offsets[]{pair ? (op&255)*scale : op&65535, ((op>>8)&255)*scale};
    // DS_WRITE and DS_WRITE2 consume each participating lane's own
    // address and data. A preceding full ALU result under this very
    // EXEC covers those words, even if inactive lanes remain sparse.
    const auto storeOperand=[&](UINT reg) {
        return !load && !atomic && state.sparseLocal[reg] && !state.PendingVector(reg)
            ? V(reg) : Read(256+reg,0);
    };
    const auto base="ldsBase"+CycleId();
    body+="uint "+base+"="+storeOperand(addr)+";\n";
    for (UINT i=0;i<(pair ? 2u : 1u);++i) {
        const UINT off=offsets[i];
        if (off%4 || off>=localWords*4) return false;
        const auto ok="("+base+"&3u)==0&&"+base+"<"+Bits(localWords*4-off);
        const auto at="lds[("+base+"+"+Bits(off)+")>>2]";
        if (atomic) {
            // The previous value is written after reading both operands.
            // In particular DATA1 and VDST can be the same VGPR.
            const char* fn;
            switch (operation) {
            case 0: case 1: fn="Add"; break;
            case 5: case 6: fn="CompareExchange"; break;
            case 7: fn="Min"; break;
            case 8: fn="Max"; break;
            case 9: fn="And"; break;
            case 10: fn="Or"; break;
            case 11: fn="Xor"; break;
            case 13: fn="Exchange"; break;
            case 16: fn=returns ? "CompareExchange" : "CompareStore"; break;
            default: return false;
            }
            const auto data=Read(256+first,0);
            body+="{";
            if (returns) body+="uint prev=0u;";
            body+="if("+std::string(masked ? "active&&" : "")+ok+") ";
            if (operation==5 || operation==6) {
                // LDS is uint storage, so native Min/Max would compare unsigned.
                // Retry from the observed bits. Even a no-op must return the
                // word seen by the successful atomic, before VDST aliases DATA.
                const char* pick=operation==5 ? "min" : "max";
                body+="{uint seen=0u,prior;int operand=asint("+data+");"
                      "[allow_uav_condition]do{prior=seen;Interlocked"+fn+"("+at+
                      ",prior,asuint("+pick+"(asint(prior),operand)),seen);"
                      "}while(seen!=prior);";
                if (returns) body+="prev=seen;";
                body+="}";
            } else {
                body+="Interlocked"+std::string(fn)+"("+at+","+(operation==1 ? "0u-"+data : data);
                if (compare) body+=","+Read(256+second,0);
                body+=returns ? ",prev);" : ");";
            }
            if (returns) Put(dst,"prev",true);
            body+="}\n";
        } else if (load) {
            // Capture the complete address before a destination clobbers it.
            Put(dst+i,"("+ok+")?"+at+":0u",false,true);
            // The pending LGKM age still gates every use of this word.
            if (state.codeFacts) state.codeFacts->runtimeIndex.set(dst+i);
        } else {
            body+="if("+std::string(masked ? "active&&" : "")+ok+") "+at+"="+
                  storeOperand(i ? second : first)+";\n";
        }
    }
    state.IssueLocal(dst,load ? (pair ? 2u : 1u) : (returns ? 1u : 0u));
    return valid;
}

// DPP permutes source 0 only. BeginBlock guards whole guest waves, so
// within a participating 32-lane host wave the read precedes EXEC and
// row/bank write masks. No permutation here crosses a 16-lane row.
bool Emitter::PermutedBinary(UINT op, UINT dst, UINT src)
{
    if (threads%32 || !program.resources) return false;
    const UINT ext=Next(), ctrl=(ext>>8)&511, n=ctrl&15;
    const UINT tag=op>>25;
    const bool move=tag==63, floating=tag==3 || tag==4 || tag==5 || tag==6 || tag==7 || tag==8 ||
                                     tag==15 || tag==16 || tag==31 || tag==43;
    const auto a=Read(256+(ext&255),0);
    const auto b=move ? std::string{} : Read(256+((op>>9)&255),0);
    std::string result, product;
    switch (tag) {
    case 3: result="asuint(asfloat(value)+asfloat("+b+"))"; break;
    // Tags 4, 5, 7, 8, 17, 18, 22, 24, 26, 30, 38 and 39 use the same
    // 0x100+tag kinds as the non-DPP cases in Vector below. DPP permutes
    // source 0 only, so value is source 0 and b is source 1 throughout.
    case 4: result="asuint(asfloat(value)-asfloat("+b+"))"; break;
    case 5: result="asuint(asfloat("+b+")-asfloat(value))"; break;
    case 7: result="asuint(legacyMul(asfloat(value),asfloat("+b+")))"; break;
    case 8: result="asuint(asfloat(value)*asfloat("+b+"))"; break;
    case 6: case 31: {
        // The accumulator is the pre-instruction destination on this
        // lane. value is already the permuted source snapshot, and the
        // precise product is formed below before the masked write.
        const auto acc=Read(256+dst,0);
        if (!valid || state.HasSpill(dst)) return false;
        product="product"+CycleId();
        result="asuint("+product+"+asfloat("+acc+"))";
        break;
    }
    case 17: case 18:
        result=std::string("asuint(")+(tag==17 ? "min" : "max")+"(asint(value),asint("+b+")))";
        break;
    case 22: result=b+">>(value&31u)"; break;
    case 24: result="asuint(asint("+b+")>>(value&31u))"; break;
    case 26: result=b+"<<(value&31u)"; break;
    case 30: result="~("+b+"^value)"; break;
    case 38: result="value-"+b; break;
    case 39: result=b+"-value"; break;
    case 9: case 10: case 11: case 12:
        result=Product24(0x100+tag,"value",b);
        break;
    case 43: {
        // Like the non-DPP fmac, the accumulator is the pre-instruction
        // destination on this lane and the product is fused.
        const auto acc=Read(256+dst,0);
        if (!valid || state.HasSpill(dst)) return false;
        result="asuint(mad(asfloat(value),asfloat("+b+"),asfloat("+acc+")))";
        break;
    }
    case 47:
        // CVT_PKRTZ truncates both halves toward zero, as below.
        usesTruncation=true;
        result="halfTowardZero(value)|(halfTowardZero("+b+")<<16)";
        break;
    case 54: {
        // FMAC_F16 keeps the destination high half and rounds the low
        // result once, as in HalfAlu for kind 0x136.
        const auto acc=Read(256+dst,0);
        if (!valid || state.HasSpill(dst)) return false;
        result="halfNearestEven(asuint(mad(f16tof32(value&65535u),"
               "f16tof32("+b+"&65535u),f16tof32("+acc+"&65535u))))|("+acc+"&0xffff0000u)";
        break;
    }
    case 15: case 16:
        result=std::string("asuint(")+(tag==15 ? "min" : "max")+"(asfloat(value),asfloat("+b+")))";
        break;
    case 19: case 20: result=std::string(tag==19 ? "min" : "max")+"(value,"+b+")"; break;
    case 27: result=b+"&value"; break;
    case 28: result=b+"|value"; break;
    case 29: result=b+"^value"; break;
    case 37: result=b+"+value"; break;
    case 50: case 51: case 52: case 53: case 57: case 58: {
        // DPP permutes only SRC0. Keep the local destination high half,
        // even when the destination aliases the shuffled operand.
        const auto expr=Binary16(0x100+tag,"f16tof32(value&65535u)","f16tof32("+b+"&65535u)");
        if (expr.empty() || state.HasSpill(dst)) return false;
        result="halfNearestEven(asuint("+expr+"))|("+Read(256+dst,0)+"&0xffff0000u)";
        break;
    }
    case 63:
        if (((op>>9)&255)!=1) return false;
        result="value";
        break;
    default: return false;
    }
    std::string pick, inside;
    const bool row=src==250;
    const UINT rows=row ? ext>>28 : 15, banks=row ? (ext>>24)&15 : 15;
    if (!row) {
        pick="(l&24u)|((" +Bits(ext>>8)+">>((l&7u)*3u))&7u)";
    } else {
        // No source modifiers on this path. Bit 17 is reserved.
        if (ext&0x00f20000u) return false;
        if (ctrl<=0xff) pick="(l&28u)|(("+Bits(ctrl)+">>((l&3u)*2u))&3u)";
        else if (n && ctrl>=0x101 && ctrl<=0x12f) {
            // ROW_SHL reads a higher lane, ROW_SHR a lower one. Keep
            // even discarded reads in range. ROW_ROR wraps in the row.
            const bool left=ctrl<0x110;
            if (left) inside="(l&15u)<"+Bits(16-n);
            else if (ctrl<0x120) inside="(l&15u)>="+Bits(n);
            pick=std::string("(l&16u)|((l")+(left ? "+" : "-")+Bits(n)+")&15u)";
        } else if (ctrl==0x140 || ctrl==0x141) pick="l^"+Bits(ctrl==0x140 ? 15 : 7);
        else if ((ctrl&0x1f0)==0x150) pick="(l&16u)|"+Bits(n);
        else if ((ctrl&0x1f0)==0x160) pick="l^"+Bits(n);
        else return false;
    }
    const bool fetchInactive=row ? (ext&0x40000)!=0 : src==234;
    const bool zero=row && (ext&0x80000)!=0;
    // A mask of 0x3 covers every row of a guest wave32. Disabled rows
    // outside the group do not require a previous destination value.
    const UINT usedRows=(1u<<((std::min)(waveSize,threads)/16))-1;
    if (!(rows&usedRows) || !banks) return valid;
    const bool maskRows=(rows&usedRows)!=usedRows;
    const bool partial=maskRows || banks!=15 || (!inside.empty() && !zero);
    if (partial && (!state.v[dst] || state.PendingVector(dst) ||
                    (state.tailMask!=UINT_MAX && !state.tailDefined[dst]))) return false;
    body+="{uint l=WaveGetLaneIndex(),k="+pick+";uint value=WaveReadLaneAt("+a+",k);";
    if (!fetchInactive && masked) body+="if(!WaveReadLaneAt(active,k))value=0u;";
    if (!inside.empty() && zero) body+="if(!("+inside+"))value=0u;";
    if (!product.empty())
        body+="precise float "+product+"="+(tag==6 ?
            "legacyMul(asfloat(value),asfloat("+b+"))" : "asfloat(value)*asfloat("+b+")")+";\n";
    if (!inside.empty() && !zero) body+="if("+inside+")";
    // SV_GroupIndex identifies rows 2 and 3 in the upper host half
    // of wave64. A second guest wave32 instead restarts at row 0.
    if (maskRows) body+="if(("+Bits(rows)+">>((lane>>4)&"+Bits(waveSize/16-1)+"))&1u)";
    if (banks!=15) body+="if(("+Bits(banks)+">>((l>>2)&3u))&1u)";
    const bool packed=!floating && (!move || state.packed[ext&255]);
    Put(dst,result,packed && (!partial || state.packed[dst]));
    body+="}\n";
    return valid;
}

namespace {
// An inline floating operand in a half-width operation occupies only
// the low half. A literal is already a raw DWORD, including its high half.
std::string HalfOperand(Emitter& e, UINT source, UINT literal)
{
    const auto word=e.NumericWord(source,literal);
    return source>=240 && source<=248 ? "halfNearestEven("+word+")" : word;
}

// Sort binary16 in unsigned order, including -0 below +0. Put NaNs
// beyond the requested extremum. With any NaN, MED3 returns the least
// numeric input; all-NaN operands leave a quiet NaN. Keeping the raw
// bits here avoids host min/max tie and NaN folding differences.
std::string OrderedHalf3(Emitter& e,UINT kind,const std::array<std::string,3>& values)
{
    const auto result="orderedHalf"+to_string(e.temp++);
    const bool maximum=kind==0x354;
    e.body+="uint "+result+";{uint3 w=uint3("+values[0]+","+values[1]+","+values[2]+");"
            "bool3 n=(w&0x7fffu)>0x7c00u;"
            "uint3 k=w^(0x8000u|((0u-(w>>15u))&0x7fffu));"
            "k=select(n,(uint3)"+std::string(maximum ? "0u" : "65535u")+",k);"
            "uint r="+(maximum ? "max(max(k.x,k.y),k.z);" : "min(min(k.x,k.y),k.z);");
    if (kind==0x357)
        e.body+="if(!any(n))r=max(min(k.x,k.y),min(max(k.x,k.y),k.z));";
    e.body+=result+"=all(n)?(w.x|0x200u):(r^((r&0x8000u)?0x8000u:0xffffu));}\n";
    return result;
}

// GFX10 scalar-width VALU instructions address one half of a VGPR.
// Resolve SDWA and VOP3 to the same word selections before interpreting
// sign bits. In particular SDWA can select an SGPR for either input.
bool HalfAlu(Emitter& e, UINT op, UINT arg, UINT kind, UINT dst, UINT count, bool integer=false)
{
    const bool extended=(op>>26)==0x35, widen=kind==0x18b, narrow=kind==0x18a;
    const bool ordered=kind==0x351 || kind==0x354 || kind==0x357;
    const bool sdwa=!extended && (arg&511)==249;
    UINT src[]{arg&511,extended ? (arg>>9)&511 : 256+((op>>9)&255),(arg>>18)&511};
    UINT high=0, absolute=0, negate=0, scale=0;
    bool clamp=false, upper=false, keep=!widen;
    if (sdwa) {
        const UINT extra=e.Next(), select=(extra>>8)&7, unused=(extra>>11)&3;
        // SEXT and the reserved bits are not float source modifiers.
        if ((extra&0x48480000u) || (count==1 && (extra>>24)) ||
            select<4 || select>6 || (unused && unused!=2) ||
            (select==6 && unused) || (widen && select!=6)) return false;
        upper=select==5;
        keep=unused==2;
        if (keep && !e.state.v[dst]) return false;
        src[0]=(extra&255)+((extra&0x800000) ? 0 : 256);
        if (extra>>31) src[1]-=256;
        for (UINT i=0;i<count;++i) {
            const UINT field=extra>>(16+8*i), word=field&7;
            if (word<4 || word>6 || (narrow && word!=6) || src[i]==255) return false;
            if (word==5) high|=1u<<i;
            if (field&16) negate|=1u<<i;
            if (field&32) absolute|=1u<<i;
        }
        scale=(extra>>14)&3;
        clamp=(extra&0x2000)!=0;
    } else if (extended) {
        high=(op>>11)&7;
        absolute=(op>>8)&7;
        negate=arg>>29;
        scale=(arg>>27)&3;
        clamp=(op&0x8000)!=0;
        upper=(op&0x4000)!=0;
        if (((high|absolute|negate)>>count) || (count<3 && src[2]) || (count==1 && src[1]) ||
            (widen && upper) || (narrow && high) || (integer && (absolute || negate || scale || clamp)))
            return false;
    }
    if (keep && (e.state.PendingVector(dst) || e.state.HasSpill(dst))) return false;
    // A half-width write preserves the opposite word. Do not
    // promote an uninitialized half to a fully readable register.
    if (keep && (ordered || (kind>=0x1db && kind<=0x1e1)) &&
        !e.state.v[dst] && !(e.masked && e.state.conditional[dst])) return false;
    for (UINT i=0;i<count;++i) {
        const UINT field=integer || !(absolute&(1u<<i)) ? 65535u : 32767u;
        e.RequireBits(src[i],narrow ? UINT_MAX : field<<((high&(1u<<i)) ? 16 : 0));
    }
    if (!e.valid) return false;
    // As with full-width VALU, agreement on a stable live pixel
    // domain is sufficient. A retained half must also agree.
    bool uniform=(!e.masked || e.pixelUniformScope) && (!keep || e.state.uniform[dst]);
    std::optional<UINT> literal;
    std::array<std::string,3> values;
    for (UINT i=0;i<count;++i) {
        const UINT reg=src[i], bit=1u<<i;
        if (reg==255 && !literal) literal=e.Next();
        if (reg>=256 && !e.state.uniform[reg-256]) uniform=false;
        // Integer operations take raw f32 inline bits, unlike f16 ALU.
        auto value=e.PartialSource(reg) ? e.V(reg-256) :
                                      integer || narrow ? e.NumericWord(reg,literal.value_or(0)) :
                                      HalfOperand(e,reg,literal.value_or(0));
        if (!narrow) value="("+value+((high&bit) ? ">>16)" : "&65535u)");
        if (ordered) {
            if (absolute&bit) value="("+value+"&32767u)";
            if (negate&bit) value="("+value+"^32768u)";
        } else if (!integer) {
            value=(narrow ? "asfloat(" : "f16tof32(")+value+")";
            if (absolute&bit) value="abs("+value+")";
            if (negate&bit) value="(-"+value+")";
        }
        values[i]=std::move(value);
    }
    const auto& x=values[0];
    const auto& y=values[1];
    std::string result;
    switch (kind) {
    case 0x18a: case 0x18b: result=x; break;
    case 0x136:
        if (sdwa) return false;
        values[2]="f16tof32("+e.Read(256+dst,0)+(upper ? ">>16)" : "&65535u)");
        [[fallthrough]];
    case 0x34b: result="mad("+x+","+y+","+values[2]+")"; break;
    case 0x351: case 0x354: case 0x357:
        result=OrderedHalf3(e,kind,values);
        if (scale || clamp) result="f16tof32("+result+")";
        break;
    case 0x1d4: result="rcp("+x+")"; break;
    case 0x1d5: result="sqrt("+x+")"; break;
    case 0x1d6: result="rsqrt("+x+")"; break;
    case 0x1d7: result="log2("+x+")"; break;
    case 0x1d8: result="exp2("+x+")"; break;
    case 0x1db: result="floor("+x+")"; break;
    case 0x1dc: result="ceil("+x+")"; break;
    case 0x1dd: result="trunc("+x+")"; break;
    case 0x1df: {
        // Binary16 cannot represent a fraction in [1-2^-12, 1).
        // Correct a rounded one before applying output modifiers.
        // The ordered test preserves NaNs, unlike minNum.
        const auto part="halfFraction"+to_string(e.temp++);
        e.body+="precise float "+part+"=("+x+")-floor("+x+");\n";
        result="("+part+">=0.999755859375f?0.99951171875f:"+part+")";
        break;
    }
    case 0x1de: case 0x1e0: case 0x1e1: {
        // HLSL round() can fold a constant tie away from zero. Round
        // the widened magnitude with the retained integer LSB, just
        // like halfNearestEven. Reattach the sign even for -0.5 -> -0.
        const auto whole="halfWhole"+to_string(e.temp++);
        e.body+="float "+whole+";{uint w=asuint("+x+"),a=w&0x7fffffffu;"
                "if(a<0x3f800000u)a=a>0x3f000000u?0x3f800000u:0u;"
                "else if(a<0x4b000000u){uint n=150u-(a>>23);"
                "a=(a+(1u<<(n-1u))-1u+((a>>n)&1u))&~((1u<<n)-1u);}"
                +whole+"=asfloat(a|(w&0x80000000u));}\n";
        if (kind==0x1de) { result=whole; break; }
        // SIN and COS take turns. Reduce while the binary16 argument
        // is exact in binary32 and explicitly restore the hardware's
        // zero at a half turn (sine) or quarter turn (cosine).
        const auto part="halfTurns"+to_string(e.temp++);
        e.body+="precise float "+part+"=("+x+")-"+whole+";\n";
        if (kind==0x1e0)
            result="("+x+"==0.0f?"+x+":abs("+part+")==0.5f?0.0f:sin(6.283185307179586f*"+part+"))";
        else
            result="(abs("+part+")==0.25f?0.0f:cos(6.283185307179586f*"+part+"))";
        break;
    }
    // Shift counts wrap modulo 16. Sign-extend the selected half only.
    case 0x307: result=y+">>("+x+"&15u)"; break;
    case 0x308: result="asuint((asint("+y+"<<16)>>16)>>("+x+"&15u))"; break;
    case 0x314: result=y+"<<("+x+"&15u)"; break;
    case 0x30a: case 0x30c:
        result=std::string(kind==0x30a ? "asuint(max(" : "asuint(min(")+
            "asint("+x+"<<16)>>16,asint("+y+"<<16)>>16))";
        break;
    default:
        result=Binary16(kind,x,y);
        if (result.empty()) return false;
        break;
    }
    if (integer) result="(("+result+")&65535u)";
    else if (!ordered || scale || clamp) {
        result=FloatOutput(std::move(result),scale,clamp);
        if (!widen) result="halfNearestEven("+result+")";
    }
    if (upper) result="("+result+"<<16)";
    if (keep) result+="|("+e.V(dst)+(upper ? "&65535u)" : "&0xffff0000u)");
    e.Put(dst,result,!widen);
    if (uniform) e.state.uniform.set(dst);
    return e.valid;
}

bool PackedAlu(Emitter& e, UINT op)
{
    const UINT kind=op>>16, dst=op&255;
    const bool mixed=kind>=0xcc20 && kind<=0xcc22;
    const bool integer=kind>=0xcc00 && kind<=0xcc0d;
    if (!mixed && !integer && (kind<0xcc0e || kind>0xcc12)) return false;
    const UINT fields=e.Next(), count=mixed || kind==0xcc0e || kind==0xcc00 || kind==0xcc09 ? 3 : 2;
    const UINT low=(op>>11)&7, high=((fields>>27)&3)|((op>>12)&4);
    const UINT negLo=fields>>29, negHi=(op>>8)&7;
    if (count==2 && (((fields>>18)&511) || ((negLo|negHi|low)&4))) return false;
    std::array<std::string,3> words;
    std::optional<UINT> literal;
    for (UINT i=0;i<count;++i) {
        const UINT reg=(fields>>(9*i))&511;
        if (reg==255 && !literal) literal=e.Next();
        // Packed operands are read only from this invocation. Never
        // extend the local definition to lane exchange or READFIRSTLANE.
        if (e.HasLocalImageWord(reg)) {
            words[i]=e.V(reg-256);
            continue;
        }
        words[i]=mixed && !(high&(1u<<i)) ? e.NumericWord(reg,literal.value_or(0)) :
                                             HalfOperand(e,reg,literal.value_or(0));
    }
    if (integer) {
        // Both destinations select each input half independently. Keep
        // modulo arithmetic unsigned, sign-extending only for ASHR and
        // signed comparisons. A packed shift masks each count to 4 bits.
        if (negLo || negHi || (op&0x8000)) return false;
        const auto evaluate=[&](UINT selectors) {
            const auto part=[&](UINT i) {
                return "("+words[i]+((selectors&(1u<<i)) ? ">>16)" : "&65535u)");
            };
            const auto x=part(0), y=part(1);
            const auto sign=[](const std::string& v) { return "(asint("+v+"<<16)>>16)"; };
            switch (kind) {
            case 0xcc00: case 0xcc09: return x+"*"+y+"+"+part(2);
            case 0xcc01: return x+"*"+y;
            case 0xcc02: case 0xcc0a: return x+"+"+y;
            case 0xcc03: case 0xcc0b: return x+"-"+y;
            case 0xcc04: return y+"<<("+x+"&15u)";
            case 0xcc05: return y+">>("+x+"&15u)";
            case 0xcc06: return "asuint("+sign(y)+">>("+x+"&15u))";
            case 0xcc07: return "asuint(max("+sign(x)+","+sign(y)+"))";
            case 0xcc08: return "asuint(min("+sign(x)+","+sign(y)+"))";
            case 0xcc0c: return "max("+x+","+y+")";
            default: return "min("+x+","+y+")";
            }
        };
        e.Put(dst,"(("+evaluate(low)+")&65535u)|(("+evaluate(high)+")<<16)",true);
        return e.valid;
    }
    // Packed operations choose and negate each source separately for
    // each result. MIX uses OP_SEL_HI for widths and NEG_HI for ABS.
    const auto evaluate=[&](bool upper) {
        std::array<std::string,3> values;
        for (UINT i=0;i<count;++i) {
            const UINT bit=1u<<i;
            auto value=mixed && !(high&bit) ? "asfloat("+words[i]+")" :
                "f16tof32("+words[i]+(((upper ? high : low)&bit) ? ">>16)" : "&65535u)");
            if (mixed && (negHi&bit)) value="abs("+value+")";
            if ((upper ? negHi : negLo)&bit) value="-"+value;
            values[i]=std::move(value);
        }
        const auto& x=values[0];
        const auto& y=values[1];
        std::string value;
        switch (kind) {
        case 0xcc0f: value=x+"+"+y; break;
        case 0xcc10: value=x+"*"+y; break;
        case 0xcc11: value="min("+x+","+y+")"; break;
        case 0xcc12: value="max("+x+","+y+")"; break;
        default: value="mad("+x+","+y+","+values[2]+")"; break;
        }
        if (op&0x8000) value="saturate("+value+")";
        value="asuint("+value+")";
        return kind==0xcc20 ? value : "halfNearestEven("+value+")";
    };
    auto result=evaluate(false);
    if (!mixed) result+="|("+evaluate(true)+"<<16)";
    else if (kind!=0xcc20) {
        if (e.state.PendingVector(dst) || e.state.HasSpill(dst)) return false;
        result=kind==0xcc21 ? result+"|("+e.V(dst)+"&0xffff0000u)" :
                              "("+result+"<<16)|("+e.V(dst)+"&65535u)";
    }
    e.Put(dst,result,kind!=0xcc20);
    if (e.state.opaque[dst] && e.state.tailMask==UINT_MAX && !e.state.PendingVector(dst) &&
        (!mixed || kind==0xcc20)) e.state.sparseLocal.set(dst);
    return e.valid;
}
} // namespace

// A dynamic texture has no portable numeric representation. Snapshot
// the selector plus the fields used by DimensionWord, but only after a
// complete same-issue copy under one EXEC. Inactive lanes are excluded.
static bool SaveImageWord(Emitter& e, UINT dst, UINT src)
{
    auto& st=e.state;
    const bool tail=st.s[src]==int(HeapTextureTail+src);
    if (tail && src<4) return false;
    const UINT from=(src&~3u)-(tail ? 4u : 0u), part=src-from;
    if (dst<part || dst-part>248 || !e.HeapImage(from) || e.expandedWords ||
        st.PendingVector(dst) || st.HasSpill(dst) || st.tailMask!=UINT_MAX ||
        e.schedule.indexedLanes[dst] || e.relativeDestinations[dst]) return false;
    const UINT first=dst-part;
    auto move=st.imageMove;
    const auto issue=st.descriptorDefined[src];
    if (!issue) return false;
    for (UINT i=0;i<8;++i)
        if (st.descriptorDefined[from+i]!=issue) return false;
    if (!move.parts || move.parts==255) {
        move={first,from,0,0,issue,e.blockStart};
    } else if (move.first!=first || move.from!=from || move.issue!=issue ||
               move.block!=e.blockStart || (move.parts&(1u<<part))) return false;
    e.DefineVector(dst,false);
    st.v.reset(dst);
    st.opaque.set(dst);
    // A loop can spill a new descriptor over last iteration's numeric
    // result. Revoke the per-lane definition at this MOV, even when a
    // later instruction abandons the rest of the descriptor tuple.
    st.imageNumeric.reset(dst);
    e.body+="if(active)"+e.MarkLane(dst,false)+"\n";
    move.parts|=1u<<part;
    if (move.parts==255) {
        move.snapshot=++e.imageSnapshots;
        const auto id=to_string(move.snapshot);
        // SMEM populated every invocation's scalar copy. A later
        // READFIRSTLANE broadcasts to inactive invocations too, while
        // savedExec still gates which lanes can supply the descriptor.
        e.body+="savedExec"+id+"=active;savedImage"+id+"=uint4(heapOffset["+
            to_string(from/4)+"],"+e.S(from+1)+","+e.S(from+2)+","+e.S(from+3)+");\n";
    }
    st.imageMove=move;
    return e.valid;
}

static bool RestoreImageWord(Emitter& e, UINT dst, UINT reg)
{
    auto& st=e.state;
    auto& move=st.imageMove;
    const UINT part=reg-move.first;
    if (!move.snapshot || part>=8 || dst<part || dst-part>98 || ((dst-part)&3) ||
        st.pendingScalar[dst] || st.PendingVector(reg) || !st.opaque[reg] ||
        st.tailMask!=UINT_MAX || e.pc>=0xf00000u) return false;
    const UINT base=dst-part;
    const auto id=to_string(move.snapshot);
    if (!move.restored || move.restored==255) {
        // Every active lane must carry this wave-uniform SMEM result.
        // If EXEC has widened past its producer, no equality or descriptor
        // use may observe an unknown lane. All parked waves rendezvous.
        e.out.registerFaults=e.earlyExit=e.reduces=true;
        e.EndBlock();
        const auto name="imageLane"+to_string(e.temp++);
        const auto live="jump<="+e.Bits(UINT(e.pc-1));
        e.body+="bool "+name+"=anyLane(active&&"+live+",lane);\n"
            "if(anyLane("+live+"&&(!"+name+"||(active&&!savedExec"+id+")),lane)){"
            "uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"+
            e.Bits((UINT(e.pc)<<8)|reg)+",prev);jump=~0u;}\n";
        e.BeginBlock(e.pc-1);
        move.to=base;
        move.restored=0;
        move.block=e.blockStart;
        move.stamp=e.pc;
    }
    if (move.to!=base || move.block!=e.blockStart || (move.restored&(1u<<part))) return false;
    // Do not expose an individual component as either an SGPR or a
    // descriptor until all eight READFIRSTLANEs have reached the tuple.
    st.s[dst]=PartialImage-int(part);
    st.literals[dst]=UINT_MAX;
    st.descriptorDefined[dst]=move.stamp;
    move.restored|=1u<<part;
    if (move.restored==255) {
        for (UINT i=0;i<8;++i)
            if (st.s[base+i]!=PartialImage-int(i) || st.literals[base+i]!=UINT_MAX ||
                st.pendingScalar[base+i] || st.descriptorDefined[base+i]!=move.stamp) return false;
        e.body+="heapOffset["+to_string(base/4)+"]=savedImage"+id+".x;\n";
        move.stamp=e.pc;
        for (UINT i=0;i<8;++i) {
            if (i && i<4) e.body+=e.S(base+i)+"=savedImage"+id+"["+to_string(i)+"];\n";
            st.s[base+i]=e.HeapWord(base,i,true);
            st.descriptorDefined[base+i]=e.pc;
        }
    }
    return e.valid;
}

bool Emitter::Vector(UINT op, RelativeIndex relative)
{
    // DefineVector and DefinePredicate detach a shared predecessor before
    // publishing a result. Follow the current state's pointer after Put.
    const auto& codeFacts=state.codeFacts;
    if (op>>26==0x33) return PackedAlu(*this,op);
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
    if (!extended && (a==233 || a==234 || a==250))
        return PermutedBinary(op,dst,a);
    if (kind==0x377 || kind==0x378) {
        if ((op&0xb700) || (arg>>27) || a<256 || b==255 || c==255 ||
            !program.resources || threads%32) return false;
        // Select an element from this row of 16 or its sibling.
        const auto source=Read(a,0), lo=Read(b,0), hi=Read(c,0);
        const bool fetchInactive=op&0x800, bound=op&0x4000;
        if (state.tailMask!=UINT_MAX && !state.tailFull && !bound && !fetchInactive &&
            !state.tailDefined[dst] && !state.tailLocal[dst]) return false;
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
    // A descriptor table or heap base is a symbolic address. Its
    // identity survives a lane round-trip, but its low word can never
    // be consumed as an integer. Dynamic descriptors need their offsets.
    const auto tableBase=[](int tag) {
        return tag<=Table || tag==ResourceHeap || tag==SamplerHeap;
    };
    const auto symbolic=[&](int tag) { return (tag>=0 && tag<HeapBuffer) || tableBase(tag); };
    // Incomplete lane restores must remain outside every public SGPR
    // class. The issue position and component identify a single load
    // only when no loop can revisit it.
    constexpr int imageSpill=DynamicSampler+4;
    constexpr int codeSpill=1<<30;
    if (kind==0x361) {
        // V_WRITELANE_B32 is a scalar operation. It can save an SGPR
        // in the inactive half of a guest wave. Like LARP's general lane
        // write, select by guest lane and preserve every other word.
        UINT lane=0;
        const bool dynamic=b<106, tracked=!graphicsStage && schedule.indexedLanes[dst];
        if ((op&0xff00) || a>=256 || (arg>>18) || threads%waveSize || state.PendingVector(dst) ||
            (dynamic ? !tracked || (masked && state.v[dst]) :
                       !native_shader::InlineBits(b,lane) || lane>=waveSize)) return false;
        const auto target=dynamic ? "("+Read(b,0)+"&"+Bits(waveSize-1)+")" : Bits(lane);
        if (!valid) return false;
        const auto selected="if((lane&"+Bits(waveSize-1)+")=="+target+")";
        const UINT key=dst*64+lane;
        if (a<106 && symbolic(state.s[a])) {
            // Save the table component identity, not its SGPR number.
            // A reload of the same SGPR must not change a saved word.
            if (dynamic || state.pendingScalar[a]) return false;
            RequireIdentity(a,1);
            auto& words=state.EditSpills();
            // Splitting a known numeric vector preserves its other words.
            // An uninitialized VGPR has no implicit zero-valued lanes.
            if (state.v[dst] && !masked)
                for (UINT i=0;i<waveSize;++i) words[dst*64+i]=Data;
            words[key]=state.s[a];
            if (tracked) body+=selected+MarkLane(dst,false)+"\n";
            DefineVector(dst,false,true);
            return true;
        }
        // In a straight-line pixel region every invocation can retain
        // its own copy of the scalar. Use a fresh name on each write:
        // neither SGPR reuse nor an adjacent lane may change the saved
        // word. Only a fixed READLANE can consume this sparse VGPR.
        if (pixelShader && a<106 && !state.pendingScalar[a] &&
            (state.s[a]==Data || state.s[a]==Immediate || state.s[a]==Zero || state.s[a]==Aligned16)) {
            const UINT id=temp++;
            body+="uint pixelWord"+to_string(id)+"="+S(a)+";\n";
            state.EditSpills()[key]=imageSpill+int(id);
            DefineVector(dst,false,true);
            return true;
        }
        // Raster stages have no fixed mapping from guest lanes to host
        // invocations for an arbitrary numeric exchange.
        if (graphicsStage) return false;
        std::string value;
        int imageWord=Unknown;
        if (a<106 && (state.s[a]==int(HeapTexture+a) || state.s[a]==int(HeapTextureTail+a))) {
            const bool tail=state.s[a]==int(HeapTextureTail+a);
            if ((tail && a<4) || !loops.empty() || expandedWords) return false;
            const UINT base=(a&~3u)-(tail ? 4u : 0u), component=a-base;
            const size_t issue=state.descriptorDefined[a];
            UINT load=0;
            // Merged descriptors can carry the earlier edge's stamp.
            // Require the original S_LOAD_DWORDX8 in this very block.
            if (issue<blockStart+2 || issue>size_t((codeSpill-imageSpill-8)/8) ||
                !ReadPod(code,(issue-2)*4,load) || (load&0xfffc0000u)!=0xf40c0000u ||
                ((load>>6)&127)!=base || !HeapImage(base)) return false;
            for (UINT i=0;i<8;++i) if (state.descriptorDefined[base+i]!=issue) return false;
            imageWord=imageSpill+int(issue)*8+int(component);
            // Snapshot the selector and the exact dimension projection
            // before the source SGPRs or heapOffset slot can be reused.
            value=component && component<4 ? S(a) : "heapOffset["+to_string(base/4)+"]";
        } else {
            // SRC0 can be an inline scalar or the VOP3 trailing literal.
            // ScalarWord validates reserved encodings. Writing a constant
            // still defines only the selected lane of a sparse register.
            value=ScalarWord(a,a==255 ? Next() : 0);
        }
        if (!valid) return false;
        // Data proves that this particular lane holds a runtime word.
        // Keep the write itself here, before the SGPR can be reused.
        int saved=imageWord;
        if (a<106 && state.codeFacts && loops.empty() && !expandedWords &&
            state.s[a&~1u]==CodeLow && state.s[a|1u]==CodeHigh) {
            // A code address is a real numeric pair. Keep the definition
            // stamp as well as both runtime values so that spills across
            // VGPRs cannot recombine halves of different addresses.
            const auto low=state.descriptorDefined[a&~1u], high=state.descriptorDefined[a|1u];
            const auto issue=(std::max)(low,high);
            if (low>blockStart && high>blockStart && issue<=size_t((INT_MAX-codeSpill-1)/2))
                saved=codeSpill+int(issue)*2+int(a&1);
        }
        if (dynamic) {
            // A runtime target cannot identify a saved descriptor or
            // promote an unwritten lane to a static numeric definition.
            if (saved!=Unknown) return false;
            if (!state.v[dst]) {
                auto& words=state.EditSpills();
                words.try_emplace(dst*64,Unknown);
                for (auto it=words.lower_bound(dst*64);it!=words.end() && it->first/64==dst;++it) {
                    if (it->second==Zero) it->second=Data;
                    if (it->second!=Data && it->second!=Unknown) return false;
                }
            }
        } else if (saved!=Unknown) {
            auto& words=state.EditSpills();
            if (state.v[dst] && !masked)
                for (UINT i=0;i<waveSize;++i) words[dst*64+i]=Data;
            words[key]=saved;
        } else if (!state.v[dst]) {
            // A zero high DWORD of a table address is also a numeric
            // word. Preserve its value through the actual lane transfer.
            const bool tableHigh=a<106 && (a&1) && state.s[a]==Zero && tableBase(state.s[a-1]);
            if (tableHigh) RequireIdentity(a-1,2);
            state.EditSpills()[key]=tableHigh ? Zero : Data;
        }
        const auto write=V(dst)+"="+value+";";
        body+=selected+(tracked ? "{"+write+MarkLane(dst,saved==Unknown)+"}" : write)+"\n";
        DefineVector(dst,false,true);
        return valid;
    }
    if (kind==0x360) {
        UINT lane=0;
        const bool dynamic=b<106;
        if ((op&0xff00) || dst>=106 || state.pendingScalar[dst] || a<256 || (arg>>18) ||
            (!dynamic && (!native_shader::InlineBits(b,lane) || lane>=waveSize))) return false;
        const bool sparse=state.HasSpill(a-256);
        if (sparse && dynamic) {
            const UINT reg=a-256;
            if (graphicsStage || !program.resources || out.directRegister!=UINT_MAX ||
                !schedule.indexedLanes[reg] || threads%waveSize || state.PendingVector(reg) ||
                relativeDestinations[reg]) return false;
            for (auto it=state.spills->lower_bound(reg*64);it!=state.spills->end() && it->first/64==reg;++it)
                if (it->second!=Data && it->second!=Zero && it->second!=Unknown) return false;
            const auto index=Read(b,0);
            if (!valid) return false;
            // READLANE ignores EXEC and may overwrite its own index SGPR.
            // Gather the selected lane's validity with the same wave-wide
            // rendezvous as its value, including both halves of wave64.
            const auto name="laneRead"+to_string(temp++), k=name+"Index";
            const auto start=pc-2;
            EndBlock();
            tracksLaneWrites=exchange=earlyExit=out.registerFaults=true;
            body+="uint "+k+"=lane&"+Bits(waveSize-1)+";if(jump<="+Bits(UINT(start))+")"+
                  k+"="+index+"&"+Bits(waveSize-1)+";\nuint "+name+
                  "Mask=pickWord(laneWritten["+to_string(reg/32)+"],lane,"+k+");\nuint "+
                  name+"=pickWord("+V(reg)+",lane,"+k+");\n";
            BeginBlock(start);
            body+="if(("+name+"Mask&"+Bits(1u<<(reg&31))+")!=0u)"+S(dst)+"="+name+
                  ";else{uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"+
                  Bits(0xfb000000u|(reg<<8))+"|"+k+",prev);jump=~0u;}\n";
            EndBlock();
            state.s[dst]=Data;
            return true;
        }
        bool knownZero=false;
        int imageWord=Unknown;
        int codeWord=Unknown;
        if (sparse) {
            // A dynamic selection could mix views or even data and
            // descriptors. Only restore an unambiguous static word.
            if (state.PendingVector(a-256)) return false;
            const auto it=state.spills->find((a-256)*64+lane);
            if (it==state.spills->end()) return false;
            knownZero=it->second==Zero;
            if (!graphicsStage && it->second>=codeSpill) {
                codeWord=it->second;
            } else if (it->second>=imageSpill) {
                // Pixel and compute use disjoint programs. In pixels
                // this token always names a dominating scalar snapshot.
                if (pixelShader) {
                    state.s[dst]=Data;
                    body+=S(dst)+"=pixelWord"+to_string(it->second-imageSpill)+";\n";
                    return true;
                }
                if (!loops.empty() || expandedWords) return false;
                imageWord=it->second;
            } else if (it->second!=Data && !knownZero) {
                if (!symbolic(it->second)) return false;
                state.s[dst]=it->second;
                state.descriptorDefined[dst]=pc;
                // A static view can be restored on either side of a
                // branch. Recreate the same compact selector as SMEM,
                // even if this SGPR last held another descriptor.
                if (it->second>=0 && !(it->second%8)) {
                    const UINT index=UINT(it->second)/8;
                    if (index>=out.views.size()) return false;
                    const auto type=out.views[index].kind;
                    if (type!=Kind::None && std::any_of(imageShapes.begin(),imageShapes.end(),
                        [type](const auto& image){return type==image.srv || type==image.uav;}))
                        body+=S(dst)+"="+Bits(index)+";\n";
                    else BufferSelector(dst,index);
                }
                return true;
            }
        }
        // Other graphics reads depend on rasterizer occupancy.
        if (graphicsStage) return false;
        // Only the selected lane has been proven numeric for a sparse
        // VGPR. Never expose the whole register through Read or Lanes.
        if (!sparse && out.hostGroup!=out.group && !state.tailDefined[a-256] &&
            (dynamic || lane>=(out.group[0]*out.group[1]*out.group[2])%waveSize)) return false;
        const auto source=sparse ? V(a-256) : Read(a,0);
        // The SGPR may be the result of FF1 and may alias the scalar
        // destination. Address the guest wave, including inactive lanes.
        const auto index=dynamic ? "("+Read(b,0)+"&"+Bits(waveSize-1)+")" : Bits(lane);
        std::string word;
        // An EXEC-masked consumer may cause a host lane read to execute
        // only in the consuming branch. READLANE must still see the old
        // word of a disabled lane. Publish all lanes through pickWord
        // in this case, even on a single wave32.
        if (!masked && waveSize==32 && !(threads%32) && program.resources)
            word="WaveReadLaneAt("+source+","+index+")";
        else if (!sparse && !masked && !guarded && threads==waveSize && loops.empty())
            word=Lanes(a-256)+"["+index+"]";
        else {
            if (threads%waveSize) return false;
            EndBlock();
            exchange=true;
            word="picked"+CycleId();
            // READLANE ignores EXEC. Publish all lanes of each guest
            // wave and rendezvous again before scratch can be reused.
            body+="uint "+word+"=pickWord("+source+",lane,"+index+");\n";
            BeginBlock(pc-2);
        }
        body += S(dst)+"="+word+";\n";
        if (codeWord!=Unknown) {
            // READLANE ignores EXEC. Only promote matching words that
            // were both restored in this block to an aligned SGPR pair.
            // The dynamic offset is not a proven GLOBAL_LOAD bound.
            if ((UINT(codeWord)^dst)&1) return false;
            state.s[dst]=codeWord;
            state.descriptorDefined[dst]=pc;
            const UINT peer=dst^1;
            if (state.s[peer]==(codeWord^1) && state.descriptorDefined[peer]>blockStart &&
                !state.pendingScalar[peer]) {
                state.s[dst&~1u]=CodeLow;
                state.s[dst|1u]=CodeHigh;
                state.literals[dst]=state.literals[peer]=UINT_MAX;
            }
        } else if (imageWord!=Unknown) {
            const UINT component=UINT(imageWord-imageSpill)%8;
            if (dst<component || ((dst-component)&3) || dst-component+8>106) return false;
            const UINT base=dst-component;
            state.s[dst]=imageWord;
            state.descriptorDefined[dst]=pc;
            // A partial restore is opaque. Publish only an entire tuple
            // from the same issue, in order, with no pending overwrites.
            for (UINT i=0;i<8;++i) {
                if (state.s[base+i]!=imageWord-int(component)+int(i) ||
                    state.pendingScalar[base+i] || state.descriptorDefined[base+i]<=blockStart)
                    return valid;
            }
            body+="heapOffset["+to_string(base/4)+"]="+S(base)+";\n";
            for (UINT i=0;i<8;++i) {
                state.s[base+i]=HeapWord(base,i,true);
                state.descriptorDefined[base+i]=pc;
            }
        } else if (knownZero) state.SetConstant(dst,0);
        else state.s[dst]=Data;
        return valid;
    }
    if (kind==0x365 || kind==0x366) {
        if ((op&0xff00) || (arg>>18) || b==255 || (a>=128 && a!=193)) return false;
        const bool high=kind==0x366;
        const auto addend=Read(b,0);
        const auto bits=ScalarWord(a);
        if (!valid) return false;
        // The prefix count is at most 32 for LO in wave64, otherwise
        // 31 (or zero for HI in wave32). Preserve the unsigned range
        // for later comparisons while keeping bit masks separate.
        const UINT limit=waveSize==32 ? (high ? 0u : 31u) : (high ? 31u : 32u);
        const auto upper=codeFacts ? PossibleBits(b,0) : UINT_MAX;
        const auto publishCount=[&](const std::string& result) {
            Put(dst,result,true);
            if (codeFacts && upper<=UINT_MAX-limit) {
                auto& fact=codeFacts->v[dst];
                fact.maximum=upper+limit;
                const auto width=std::bit_width(fact.maximum);
                if (width<32) fact.bits=(1u<<width)-1;
            }
        };
        // MBCNT counts bits strictly below this guest lane. No wave32
        // lane has predecessors in the high half, even in wave #2.
        if (waveSize==32 && high) {
            publishCount(addend);
            return true;
        }
        const auto pos=waveSize==32 ? "(lane&31u)" :
                       high ? "((lane&63u)>32u?(lane&31u):0u)" : "min(lane&63u,32u)";
        if (a==193) {
            publishCount(addend+"+"+pos);
            return valid;
        }
        // Avoid a shift of 32. Lane 32 includes all of the low half.
        const auto prefix="prefix"+to_string(temp++);
        body+="uint "+prefix+"="+pos+";\n";
        publishCount(addend+"+countbits("+bits+
            "&("+prefix+"==32u?~0u:(1u<<("+prefix+"&31u))-1u))");
        return valid;
    }
    if (kind==0x311) {
        // V_PACK_B32_F16 selects the halves independently. ABS clears
        // the half sign bit before NEG toggles it. Do not round the bits.
        if ((op&0xe400) || c || (arg&0x98000000u)) return false;
        const UINT literal=a==255 || b==255 ? Next() : 0;
        const auto field=[&](UINT bit) {
            return (absMask&bit ? 32767u : 65535u)<<((op&(bit<<11)) ? 16 : 0);
        };
        if (a==b) RequireBits(a,field(1)|field(2));
        else { RequireBits(a,field(1)); RequireBits(b,field(2)); }
        if (!valid) return false;
        const auto half=[&](UINT reg, UINT bit) {
            auto word=PartialSource(reg) ? V(reg-256) : HalfOperand(*this,reg,literal);
            if (op&(bit<<11)) word="("+word+">>16)";
            word="("+word+(absMask&bit ? "&32767u)" : "&65535u)");
            return neg&bit ? "("+word+"^32768u)" : word;
        };
        const auto result=half(a,1)+"|("+half(b,2)+"<<16)";
        bitTemps.reset(dst);
        Put(dst,result,true);
        return valid;
    }
    if (kind>=0x2ff && kind<=0x301) {
        if ((op&0xff00) || (arg>>18) || dst==255) return false;
        const UINT literal=a==255 || b==255 ? Next() : 0;
        const auto words=ReadPair(*this,b,literal);
        // Capture the pair before either destination clobbers the
        // source. Keep host shifts in range, including at 0 and 32.
        body+="{uint n="+Read(a,literal)+"&63u,k=n&31u,r=(32u-k)&31u,"
              "lo="+words.lo+",hi="+words.hi+";";
        if (kind==0x2ff) {
            UINT shift=0;
            UINT upper=UINT_MAX;
            UINT64 bits=UINT64_MAX;
            bool runtimeIndex=false;
            if (codeFacts && b>=256 && b<511 && state.Constant(a,literal,shift)) {
                const UINT64 pair=PossibleBits(b,literal)|(UINT64{PossibleBits(b+1,literal)}<<32);
                bits=pair<<(shift&63);
                const auto& input=codeFacts->v[b-256];
                // A sign-extended DWORD is also an integer index. It
                // can be negative, so its shifted address still needs
                // the full GPU high-word and table extent checks.
                runtimeIndex=(codeFacts->runtimeIndex[b-256] ||
                              codeFacts->signExtended[b-256]) && (shift&63)<32;
                const auto limit=input.base==UINT_MAX ? input.Upper() : UINT_MAX;
                if ((shift&63)<32 && limit<=(UINT_MAX>>(shift&31))) upper=limit<<(shift&31);
            }
            Put(dst,"n>=32u?0u:lo<<k",true);
            Put(dst+1,"n>=32u?lo<<k:(hi<<k)|(k?lo>>r:0u)",true);
            if (codeFacts) {
                codeFacts->v[dst].bits=static_cast<UINT>(bits);
                codeFacts->v[dst+1].bits=static_cast<UINT>(bits>>32);
                codeFacts->v[dst].maximum=upper;
                codeFacts->runtimeIndex.set(dst,runtimeIndex);
                const int id=int(++temp);
                codeFacts->v[dst].offset=id;
                codeFacts->v[dst+1].offset=-id;
            }
        } else {
            const bool sign=kind==0x301;
            const std::string high=sign ? "asuint(asint(hi)>>k)" : "hi>>k";
            Put(dst,"n>=32u?"+high+":(lo>>k)|(k?hi<<r:0u)",true);
            Put(dst+1,(sign ? "n>=32u?asuint(asint(hi)>>31):" : "n>=32u?0u:")+high,true);
        }
        body+="}\n";
        return valid;
    }
    const bool carryIn=kind>=0x128 && kind<=0x12a;
    if (carryIn || kind==0x30f || kind==0x310 || kind==0x319) {
        // VOP3B uses bits 14:8 as a scalar carry destination, not
        // ABS/OP_SEL. VOP2 implicitly reads and writes VCC.
        const UINT target=extended ? (op>>8)&127 : 106;
        const UINT mask=extended ? c : 106;
        if (target>106 || (waveSize==64 && (target&1)) ||
            (extended && (clamp || (arg>>27) || (!carryIn && c))) ||
            (carryIn && !IsPredicate(mask))) return false;
        UINT rhs=extended ? b : 256+((op>>9)&255);
        // An SDWA carry form resolves both sources from its extra word,
        // with the same destination and selection rules as the ordinary
        // SDWA binary path, before the carry chain is applied.
        const bool sdwaCarry=!extended && carryIn && a==249;
        UINT carrySrc0=a, carrySelect0=6, carrySelect1=6;
        if (sdwaCarry && !DecodeSdwa(Next(),false,carrySrc0,rhs,carrySelect0,carrySelect1))
            return false;
        const UINT literal=carrySrc0==255 || rhs==255 ? Next() : 0;
        auto left=SelectedWord(Read(carrySrc0,literal),carrySelect0);
        auto right=SelectedWord(Read(rhs,literal),carrySelect1);
        if (kind==0x12a || kind==0x319) std::swap(left,right);
        const bool add=kind==0x128 || kind==0x30f;
        CodeFacts::VectorWord address;
        CodeFacts::Carry outgoing;
        if (codeFacts && add && !sdwaCarry) {
            // A checked low sum proves both its range and its carry.
            // A high sum needs two proven zero words and a clear carry.
            const auto addressTag=carryIn ? CodeHigh : CodeLow;
            const bool fromLeft=a<106 && state.s[a]==addressTag;
            const UINT reg=fromLeft ? a : rhs;
            if (reg<106 && state.s[reg]==addressTag) {
                const UINT offset=fromLeft ? rhs : a;
                const UINT base=CodeWord(reg),bits=PossibleBits(offset,literal);
                const auto term=offset>=256 ? codeFacts->v[offset-256] : CodeFacts::VectorWord{bits};
                if (!carryIn && base!=UINT_MAX && term.base==UINT_MAX && term.Upper()<=UINT_MAX-base)
                    address={bits,base,term.Upper()};
                if (carryIn && !base && !bits && codeFacts->noCarry[mask]) address.bits=0;
                // A dynamic pair can also be consumed by code SMEM.
                // Track its provenance independently of the stronger
                // bounded, no-carry proof required for GLOBAL_LOAD.
                if (!carryIn && !(reg&1) && base!=UINT_MAX && !((base|bits)&3)) {
                    address.address=int(++temp);
                    outgoing={address.address,term.offset,reg};
                    // A DWORD offset uses a zero high addend. A shifted
                    // pair must instead consume its own high word, even
                    // when another register also happens to contain zero.
                    // A bounded overrun remains a compile error.
                    if (offset>=256 && !term.lostPair && term.offset>=0 && term.maximum==UINT_MAX &&
                        address.base==UINT_MAX && codeFacts->runtimeIndex[offset-256])
                        address.checkedBase=base;
                } else if (carryIn && !base) {
                    const auto& prior=codeFacts->carries[mask];
                    if (prior.address && prior.base+1==reg &&
                        (!bits || (prior.offset>0 && term.offset==-prior.offset))) {
                        address.address=-prior.address;
                        if ((prior.offset>0 && term.offset==-prior.offset) ||
                            (!prior.offset && !term.offset && !term.lostPair && !bits))
                            address.checkedBase=base;
                    }
                }
            }
        }
        // Snapshot the incoming mask before replacing either target.
        // When the result equals the left operand, only an incoming
        // carry/borrow can have wrapped the full DWORD.
        body+="{uint a="+left+",b="+right+",cin="+(carryIn ? "uint("+Mask(mask)+")" : "0u")+
              ",r="+(add ? "a+b+cin" : "a-b-cin")+";"+Mask(target)+"=active&&("+
              (add ? "r<a" : "r>a")+"||(r==a&&cin!=0u));";
        DefinePredicate(target);
        Put(dst,"r",true);
        if (codeFacts) {
            codeFacts->v[dst]=address;
            codeFacts->carries[target]=outgoing;
            codeFacts->noCarry.set(target,address.base!=UINT_MAX);
        }
        body+="}\n";
        return valid;
    }
    if (kind==0x18a || kind==0x18b || (kind>=0x1d4 && kind<=0x1d8) ||
        (kind>=0x1db && kind<=0x1e1))
        return HalfAlu(*this,op,arg,kind,dst,1);
    if (kind==0x34b || kind==0x351 || kind==0x354 || kind==0x357)
        return HalfAlu(*this,op,arg,kind,dst,3);
    if ((kind>=0x132 && kind<=0x136) || kind==0x139 || kind==0x13a)
        return HalfAlu(*this,op,arg,kind,dst,2);
    if ((kind>=0x303 && kind<=0x305) || (kind>=0x307 && kind<=0x30c) || kind==0x314)
        return HalfAlu(*this,op,arg,kind,dst,2,true);
    const UINT scale = extended ? (arg>>27)&3 : 0;
    // The high slots of each compare bank contain the 16-bit relations.
    // OP_SEL names the two source halves, never the mask.
    const bool halfCompare=kind<0x100 && (kind&0xc8)==0xc8;
    const bool shortCompare=kind<0x100 && (kind&0xc8)==0x88 && (kind&7)>0 && (kind&7)<7;
    if (extended && (op&((halfCompare || shortCompare) ? 0x6000u : 0x7800u))) return false;
    const bool single = unary || (kind>=0x180 && kind<0x200);
    if (unary && a==249 && (kind==0x185 || kind==0x186 || (kind>=0x191 && kind<=0x194))) {
        // SDWA selects a byte or halfword before the integer-to-float
        // conversion. Source extension and conversion signedness differ.
        const UINT extra=Next(), select=(extra>>16)&7;
        // Require a full destination and a byte or halfword source.
        // Bits 15:14 are OMOD and bit 13 is CLAMP, not DST_UNUSED.
        if ((extra&~0xfe0ffu)!=0x600 || select>=6) return false;
        const auto word=SelectedWord(Read(256+(extra&255),0),extra>>16);
        const auto number=kind>=0x191 ? "(("+word+">>"+Bits((kind-0x191)*8)+")&255u)" :
                          kind==0x185 ? "asint("+word+")" : word;
        Put(dst,FloatOutput("float("+number+")",(extra>>14)&3,(extra&0x2000)!=0));
        return valid;
    }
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
    // SDWA selects each operand before the ALU and places its result
    // afterwards. Keep both decisions independent for aliased VGPRs.
    const bool selected=!extended && !compare && a==249;
    UINT select0=6, select1=6, placement=6, source0=a, source1=extended ? b : 256+((op>>9)&255);
    if (selected) {
        // The unary kinds below reach this path only with a full DWORD
        // destination, as in the dedicated SDWA conversion paths above.
        // Their cases use the selected source word computed from
        // source0, never the unresolved SDWA marker in a.
        if (kind!=0x101 && kind!=0x103 && kind!=0x104 && kind!=0x105 && kind!=0x106 &&
            kind!=0x107 && kind!=0x108 && kind!=0x109 && kind!=0x10a && kind!=0x10b &&
            kind!=0x10c && kind!=0x10f &&
            kind!=0x110 && kind!=0x111 && kind!=0x112 && kind!=0x113 && kind!=0x114 &&
            kind!=0x116 && kind!=0x118 && kind!=0x11a && kind!=0x11b && kind!=0x11c &&
            kind!=0x11d && kind!=0x11e && kind!=0x11f && kind!=0x125 && kind!=0x126 &&
            kind!=0x127 && kind!=0x12b && kind!=0x12f && kind!=0x181 &&
            kind!=0x1a0 && kind!=0x1a1 && kind!=0x1a2 && kind!=0x1a3 && kind!=0x1a4 &&
            kind!=0x1a5 && kind!=0x1a7 && kind!=0x1aa && kind!=0x1ab && kind!=0x1ae &&
            kind!=0x1b3 && kind!=0x1b5 && kind!=0x1b6 && kind!=0x1b7 && kind!=0x1b8 &&
            kind!=0x1b9 && kind!=0x1ba && kind!=0x1bb) return false;
        const bool integerField=!graphicsStage && ((kind>=0x109 && kind<=0x10c) ||
            kind==0x113 || kind==0x114 || kind==0x116 || kind==0x118 ||
            (kind>=0x11a && kind<=0x11e) || (kind>=0x125 && kind<=0x127));
        if (!DecodeSdwa(Next(),single,source0,source1,select0,select1,
                        integerField ? &placement : nullptr)) return false;
    }
    const bool madLiteral=kind==0x120 || kind==0x121 || kind==0x12c || kind==0x12d;
    if (madLiteral && (extended || a==255)) return false;
    const UINT literal = (a==255 || (extended && (b==255 || c==255)) || madLiteral) ? Next() : 0;
    // A later WRITELANE can reserve scratch lanes at a loop header.
    // A full DWORD ALU write still supplies the current invocation's
    // value until EXEC changes. Never extend that proof to a broadcast.
    const auto localSparse=[&](UINT src) {
        return src>=256 && kind!=0x182 && state.sparseLocal[src-256] &&
               !state.PendingVector(src-256);
    };
    auto value = [&](UINT src, UINT bit) {
        // A CNDMASK guarded by the pre-expansion EXEC takes source 1
        // exclusively from real invocations. Source 0 must be available
        // in the dormant lanes, even if it aliases the destination.
        const bool original=kind==0x101 && bit==2 && src>=256 &&
                            (extended ? c : 106u)==state.tailMask && IsPredicate(state.tailMask);
        // An ordinary lane-local ALU use under the same EXEC may also
        // consume a partial result. A shuffle still requires all lanes.
        const bool local=src>=256 && state.tailMask!=UINT_MAX && state.tailLocal[src-256];
        // Check the exact executing lane at consumption, not at a join
        // where EXEC may include lanes that never use the selection.
        // Cross-lane reads and untracked DWORDs still go through Read.
        const bool numeric=src>=256 && !selected &&
            ((kind>=0x103 && kind<=0x108) || kind==0x11f || kind==0x12b);
        const bool checked=numeric && selectedWords[src-256];
        if (checked) RequireBits(src,UINT_MAX);
        const bool restored=numeric && state.opaque[src-256] && state.imageNumeric[src-256] &&
                            !localSparse(src);
        if (restored) {
            // A wider EXEC loses the previous active-lane proof. Only
            // actual numeric writes can authorize these new consumers.
            // Never use an image selector as data or expose a broadcast.
            const UINT reg=src-256;
            if (schedule.indexedLanes[reg] || relativeDestinations[reg]) valid=false;
            for (auto& loop:loops) loop.carriedReads.set(reg);
            RequireDefined(reg,"laneWritten["+to_string(reg/32)+"]",1u<<(reg&31));
        }
        std::string word=checked || restored || localSparse(src) ? V(src-256) :
            original || local ? Read(src,literal,UINT_MAX,true) : NumericWord(src,literal);
        if (absMask&bit) word = "("+word+"&0x7fffffffu)";
        if (neg&bit) word = "("+word+"^0x80000000u)";
        return word;
    };
    if (kind==0x164 || kind==0x165 || kind==0x18f || kind==0x190 ||
        kind==0x184 || kind==0x196) {
        // Native binary64 retains the low half of a wave reduction even
        // when the two input words alias either destination. Graphics
        // flow currently accounts for one written VGPR per conversion.
        if (graphicsStage || selected || (extended && (c || (absMask&4) || (neg&4)))) return false;
        if (kind==0x18f) {
            const auto src=DoubleOperand(*this,a,literal,absMask&1,neg&1);
            Put(dst,FloatOutput("float("+src+")",scale,clamp));
            return valid;
        }
        if (dst>=255 || clamp || scale) return false;
        std::string result;
        if (kind==0x164 || kind==0x165) {
            const auto lhs=DoubleOperand(*this,a,literal,absMask&1,neg&1);
            const auto rhs=DoubleOperand(*this,b,literal,absMask&2,neg&2);
            result=lhs+(kind==0x164 ? "+" : "*")+rhs;
        } else if (kind==0x190) result="double(asfloat("+value(a,1)+"))";
        else {
            if (absMask || neg) return false;
            auto input=Read(a,literal);
            if (kind==0x184) input="asint("+input+")";
            result="double("+input+")";
        }
        if (!valid) return false;
        body+="{precise double result64="+result+";uint lo,hi;asuint(result64,lo,hi);\n";
        Put(dst,"lo");
        Put(dst+1,"hi");
        body+="}\n";
        return valid;
    }
    if (kind>=0x1c2 && kind<=0x1c4) {
        // M0 selects a source, a destination, or both. The FSSM record
        // counts physical VGPRs, not the size of the host scratch array.
        UINT regs=0;
        if (!state.hasM0 || a<256 || absMask || neg || clamp || scale ||
            !ReadPod(program.payload,program.record+0x50,regs)) return false;
        regs&=1023u;
        const UINT base=a-256;
        if (regs>256 || base>=regs || dst>=regs) return false;
        const bool read=kind!=0x1c2, write=kind!=0x1c3;
        std::string input;
        bool packed=true;
        // The known one bits form a lower bound. If even that offset
        // falls outside the file, every runtime index reads VGPR0.
        if (!read || state.m0 || relative.bits>=regs-base) {
            const UINT offset=read ? state.m0.value_or(relative.bits) : 0;
            // RDNA 2 ISA 6.2.6 selects VGPR0 on an out-of-range
            // source. An undefined in-range word still fails Read().
            const UINT sourceIndex=offset<regs-base ? base+offset : 0u;
            input=Read(256+sourceIndex,0);
            packed=state.packed[sourceIndex];
        } else {
            // A runtime M0 can span separate VGPR ranges. Exclude
            // never-defined intervals from the selector itself. Pending
            // loads and opaque spills cannot participate at all.
            const auto missing=[&](UINT reg) {
                return !state.v[reg] && !state.conditional[reg] &&
                       !state.PendingVector(reg) && !state.HasSpill(reg);
            };
            std::array<UINT,256> offsets;
            UINT count=0;
            UINT deferred=0;
            std::string holes;
            const bool checked=!write && !loops.empty() && program.resources &&
                out.directRegister==UINT_MAX && guarded && pc<0xf00000u;
            const bool checkMesh=relative.meshPartition && relative.mask && !write &&
                !relativeDestinations.any() && (~relative.mask|relative.bits)>=regs-base &&
                pc<0xf00000u;
            // Outside EXEC arms only an initialized prefix is admitted.
            // Inside a proven single-class arm a selected invocation
            // can also report an interior gap before its first use.
            // A bounded table still requires all its reachable words.
            const bool checkVertex=!vertexFaultExit.empty() && (!guarded || relative.vertexPartition) && !write &&
                !relativeDestinations.any() && (~relative.mask|relative.bits)>=regs-base &&
                pc<0xf00000u;
            const bool sparseVertex=checkVertex && relative.vertexPartition;
            UINT vertexEnd=UINT_MAX;
            for (UINT i=base;i<regs;) {
                // Only offsets matching every proven bit of M0 can
                // select a register. Keep Read() and all wait checks
                // for the remaining leaves, including VGPR0 on OOB.
                if (((i-base)&relative.mask)!=relative.bits) { ++i; continue; }
                // A checked waterfall selects one leaf per active lane.
                // Keep outstanding VMEM out of the expression entirely.
                // Selecting it faults before publication and the original
                // wait is still required before any subsequent use.
                if ((checkMesh || sparseVertex) && (missing(i) || state.pendingBuffer[i])) {
                    if (state.pendingLocal[i] || state.HasSpill(i) || state.opaque[i]) return false;
                    if (!holes.empty()) holes+="||";
                    holes+="m0=="+Bits(i-base);
                    ++i;
                    continue;
                }
                if (state.HasSpill(i)) {
                    // Numeric WRITELANE words are real VGPR data only at
                    // their individual guest lanes. No symbolic or merged
                    // word may enter this selector, even on another lane.
                    if (!checked || state.PendingVector(i) || relativeDestinations[i]) return false;
                    UINT lanes[2]{};
                    auto it=state.spills->lower_bound(i*64);
                    for (;it!=state.spills->end() && it->first/64==i;++it) {
                        const UINT lane=it->first%64;
                        if (lane>=waveSize || (it->second!=Data && it->second!=Zero)) return false;
                        lanes[lane/32]|=1u<<(lane&31);
                    }
                    auto mask=Bits(lanes[0]);
                    if (waveSize==64) mask="((lane&32u)?"+Bits(lanes[1])+":"+mask+")";
                    if (!holes.empty()) holes+="||";
                    holes+="(m0=="+Bits(i-base)+"&&!("+mask+"&(1u<<(lane&31u))))";
                    for (auto& loop:loops) loop.unavailable.set(i);
                    offsets[count++]=i-base;
                    ++i;
                    continue;
                }
                if (!missing(i)) {
                    if (vertexEnd!=UINT_MAX) return false;
                    offsets[count++]=i-base;
                    ++i;
                    continue;
                }
                if (checkVertex) {
                    vertexEnd=(std::min)(vertexEnd,i-base);
                    ++i;
                    continue;
                }
                if (!checked) return false;
                const UINT first=i;
                do {
                    // A later iteration may select an ordinary word
                    // produced on a previous pass. Keep its leaf only
                    // behind the same lane-specific test as MOVRELD.
                    if (!graphicsStage && ((i-base)&relative.mask)==relative.bits) {
                        for (auto& loop:loops) loop.carriedReads.set(i);
                        if (!relativeDestinations[i]) ++deferred;
                        relativeDestinations.set(i);
                    } else for (auto& loop:loops) loop.unavailable.set(i);
                    if (relativeDestinations[i]) offsets[count++]=i-base;
                    ++i;
                } while (i<regs && missing(i));
                if (!holes.empty()) holes+="||";
                holes+="(m0>="+Bits(first-base)+"&&m0<"+Bits(i-base)+")";
            }
            // A later iteration cannot be the only possible producer
            // at the first selection. Keep the original entry check.
            if (count==deferred) return false;
            // Keep ordinary VGPR accesses statically indexed. A balanced
            // select tree avoids making every VGPR addressable in DXIL.
            const auto select=[&](auto&& self,UINT lo,UINT hi)->std::string {
                if (hi-lo==1) {
                    const UINT reg=base+offsets[lo];
                    packed&=state.packed[reg];
                    // For a dynamic MOVRELD or sparse numeric WRITELANE,
                    // the guard below tests the exact lane and word.
                    if (state.HasSpill(reg) || (missing(reg) && relativeDestinations[reg])) return V(reg);
                    return Read(256+reg,0);
                }
                const UINT mid=lo+(hi-lo)/2;
                auto left=self(self,lo,mid),right=self(self,mid,hi);
                return "(m0<"+Bits(offsets[mid])+"?"+left+":"+right+")";
            };
            // An out-of-file index reads VGPR0. A mesh launch can put
            // the lane index in any VGPR, leaving v0 undefined. Keep
            // that dependency on the overflow edge only. Never invent
            // a value for v0 or expose an opaque word as numeric data.
            if (checkMesh && missing(0) && !state.opaque[0]) {
                if (!holes.empty()) holes+="||";
                holes+="m0>="+Bits(regs-base);
                input=select(select,0,count);
            } else {
                input="(m0<"+Bits(regs-base)+"?"+select(select,0,count)+":"+Read(256,0)+")";
                packed&=state.packed[0];
            }
            if (vertexEnd!=UINT_MAX) {
                if (!valid || state.PendingVector(dst)) return false;
                // Out-of-file indices still read VGPR0. Only an
                // in-file, undefined source terminates this invocation.
                CheckVertexRead("m0>="+Bits(vertexEnd)+"&&m0<"+Bits(regs-base),
                                Bits(UINT(pc)<<8)+"|(m0+"+Bits(base)+")");
            }
            if (!holes.empty()) {
                if (!valid || state.PendingVector(dst)) return false;
                if (sparseVertex) {
                    if (count<2 || offsets[0]!=relative.bits) return false;
                    CheckVertexRead(holes,Bits(UINT(pc)<<8)+"|(m0+"+Bits(base)+")");
                    Put(dst,input,packed);
                    return valid;
                }
                if (checkMesh) {
                    // Only a ready source is in the select tree. If the
                    // guest instead selects a hole, the entire group's
                    // exports are suppressed at its common rendezvous.
                    // Save the first offending PC and physical VGPR.
                    if (count<2 || offsets[0]!=0) return false;
                    meshRelativeFaults=true;
                    body+="if(active&&meshBadWord==0u&&("+holes+"))meshBadWord="+
                          Bits(UINT(pc)<<8)+"|(m0<"+Bits(regs-base)+"?m0+"+Bits(base)+":0u);\n";
                    Put(dst,input,packed);
                    return valid;
                }
                out.registerFaults=earlyExit=true;
                // Vote outside jump guards so parked waves participate in
                // all barriers. An empty EXEC never reads the source. A
                // fault parks the entire guest wave, including both halves.
                EndBlock();
                reduces=true;
                const auto bad="bad"+to_string(temp++);
                auto hole="("+holes+")";
                if (relativeDestinations.any()) {
                    // Clamp the bitset lookup even for out-of-file M0,
                    // where RDNA selects VGPR0 instead of raising a fault.
                    const auto index="(m0+"+Bits(base)+")";
                    hole="("+hole+"&&!(relativeWritten[("+index+">>5)&7u]&(1u<<("+index+"&31u))))";
                }
                body+="bool "+bad+"=anyLane(select(jump<="+Bits(UINT(pc-1))+
                      ",active&&"+hole+",false),lane);\n";
                BeginBlock(pc-1);
                body+="if("+bad+"){uint old;registerFaults.InterlockedCompareExchange(0u,0u,"+
                      Bits(UINT(pc)<<8)+"|(m0+"+Bits(base)+"),old);jump=~0u;}else if(!"+hole+"){\n";
                Put(dst,input,packed);
                body+="}\n";
                EndBlock();
                return valid;
            }
        }
        if (!valid) return false;
        if (!write || state.m0) {
            const UINT offset=write ? *state.m0 : 0;
            // An out-of-range destination suppresses the write. Its
            // source instruction still consumes its operands above.
            if (offset>=regs-dst) return true;
            if (state.PendingVector(dst+offset)) return false;
            Put(dst+offset,input,packed);
            return true;
        }
        // A relative write touches one word. Capture any overlapping
        // source once and retain the old value on every unselected lane.
        // It does not prove a previously undefined register initialized.
        ResetVectorFacts();
        const auto savedWord="relative"+to_string(temp++);
        body+="uint "+savedWord+"="+input+";\n";
        if (!graphicsStage && program.resources && out.directRegister==UINT_MAX) {
            // Mark only actual writes. An inactive lane, an out-of-range
            // offset or a parked wave cannot initialize another lane.
            for (UINT i=dst;i<regs;++i) relativeDestinations.set(i);
            const auto index="(m0+"+Bits(dst)+")";
            body+="if(active&&m0<"+Bits(regs-dst)+")relativeWritten[("+index+
                  ">>5)&7u]|=1u<<("+index+"&31u);\n";
        }
        for (UINT i=dst;i<regs;++i) {
            for (const auto& loop:loops) if (loop.unavailable[i]) return false;
            if (state.PendingVector(i) || state.HasSpill(i) || bitFields[i]) return false;
            snapshot[i]=0;
            state.uniform.reset(i);
            state.quadUniform.reset(i);
            state.aligned16.reset(i);
            state.zero.reset(i);
            state.ForgetZero(i);
            if (!packed) state.packed.reset(i);
            body+="if("+std::string(masked ? "active&&" : "")+"m0=="+Bits(i-dst)+")"+
                  V(i)+"="+savedWord+";\n";
        }
        return true;
    }
    if (kind<0x100) {
        // CMPX updates EXEC directly on GFX10. The SDWA VOPC encoding
        // can name an explicit scalar destination and independently
        // select a scalar/inline source for either side.
        const bool update=kind&16, integer=shortCompare || (kind>=0x80 && !(kind&8));
        const bool class32=(kind&~16u)==0x88;
        const bool wide=integer && !shortCompare && (kind&32);
        const bool sign=integer && !(kind&(shortCompare ? 32u : 64u));
        if ((kind>=32 && !integer && !class32 && !halfCompare) || clamp || scale ||
            (class32 && ((absMask|neg)&2)) ||
            (extended && (c || (neg&4) || (absMask&4))) || (integer && (absMask || neg))) return false;
        const UINT rhs=extended ? b : 256+((op>>9)&255);
        UINT target=extended ? dst : update ? 126 : 106;
        std::string left,right;
        WordPair lhs64,rhs64;
        const auto& image=state.imageMove;
        // A waterfall can compare an already restored pair before
        // reading the remaining words. Only the matching VGPR pair
        // under this EXEC has that identity. MIMG still needs all eight.
        const bool sameImage=wide && !(a&1) && !graphicsStage && image.restored &&
            ((kind&7)==2 || (kind&7)==5) && a>=image.to && a-image.to<=6 &&
            rhs==256+image.first+(a-image.to);
        if (halfCompare) {
            UINT sources[]{a,rhs}, high=extended ? (op>>11)&3 : 0;
            UINT absolute=absMask, negate=neg;
            if (compare && a==249) {
                const UINT extra=Next();
                if (extra&0x48480000u) return false;
                if (extra&0x8000) target=(extra>>8)&127;
                else if (extra&0x7f00) return false;
                sources[0]=(extra&255)+((extra&0x800000) ? 0 : 256);
                if (extra>>31) sources[1]-=256;
                for (UINT i=0;i<2;++i) {
                    const UINT field=extra>>(16+8*i), word=field&7;
                    if (word<4 || word>6 || sources[i]==255) return false;
                    if (word==5) high|=1u<<i;
                    if (field&16) negate|=1u<<i;
                    if (field&32) absolute|=1u<<i;
                }
            }
            // Widen before applying the common ordered/unordered tests.
            // Every finite binary16 value, including subnormals, is
            // exactly representable in binary32.
            const auto operand=[&](UINT i) {
                const UINT bit=1u<<i;
                auto v=HalfOperand(*this,sources[i],literal);
                v="f16tof32("+v+((high&bit) ? ">>16)" : "&65535u)");
                if (absolute&bit) v="abs("+v+")";
                if (negate&bit) v="(-"+v+")";
                return v;
            };
            left=operand(0);
            right=operand(1);
        } else if (compare && a==249) {
            const UINT ext=Next(), src0=(ext&255)+((ext>>23&1) ? 0 : 256);
            const UINT src1=(ext>>31) ? rhs-256 : rhs;
            if (!integer || wide || (ext&0x70700000u) || ((ext>>16)&7)==7 ||
                ((ext>>24)&7)==7 || src0==255 || src1==255) return false;
            if (ext&0x8000) target=(ext>>8)&127;
            else if (ext&0x7f00) return false;
            left=SelectedWord(Read(src0,0),ext>>16);
            right=SelectedWord(Read(src1,0),ext>>24);
        } else if (sameImage) {
            const UINT part=a-image.to;
            if (((image.restored>>part)&3)!=3) return false;
            for (UINT k=0;k<2;++k) {
                if (state.descriptorDefined[a+k]!=image.stamp || state.pendingScalar[a+k] ||
                    state.PendingVector(rhs-256+k) || !state.opaque[rhs-256+k]) return false;
                if (image.restored==255) {
                    if (state.s[a+k]!=HeapWord(image.to,part+k,true)) return false;
                } else if (state.s[a+k]!=PartialImage-int(part+k) ||
                           state.literals[a+k]!=UINT_MAX) return false;
            }
        } else if (wide) {
            lhs64=ReadPair(*this,a,literal);
            rhs64=ReadPair(*this,rhs,literal);
        } else {
            left=value(a,1);
            right=value(rhs,2);
        }
        if (!valid || (update ? target!=126 : (target>106 || (waveSize==64 && (target&1)))))
            return false;
        if (shortCompare) {
            // SDWA has already placed its selected field in the low
            // bits. The comparison's signedness applies after selection.
            const UINT high=extended ? (op>>11)&3 : 0;
            left=SelectedWord(left,4u+(high&1u)+(sign ? 8u : 0u));
            right=SelectedWord(right,4u+(high>>1)+(sign ? 8u : 0u));
        }
        const UINT codeBits=halfCompare ? (kind&7)|((kind&32)>>2) :
                            shortCompare ? kind&7 : kind&15;
        const bool invert=!integer && !class32 && codeBits>=8;
        const UINT rel=invert ? 15-codeBits : codeBits;
        const char* tests[]{"","<","==","<=",">","!=",">=",""};
        std::string expr;
        if (class32) {
            // Inspect the original IEEE bits. Casting through float can
            // quiet an sNaN or flush a denormal to signed zero. Classes
            // 6..9 mirror to 5..2 for negative values. NaNs ignore sign.
            const auto index="fpClass"+to_string(temp++);
            body+="uint "+index+";{uint x="+left+",m=x&0x7fffffu,e=(x>>23)&255u;"
                  "uint k=e==255u?9u:e?8u:m?7u:6u;"+index+
                  "=e==255u&&m?m>>22:(x>>31)?11u-k:k;}\n";
            expr="(("+right+">>"+index+")&1u)!=0u";
        } else if (!rel) expr="false";
        else if (integer && rel==7) expr="true";
        else if (sameImage) expr=std::string(rel==5 ? "!" : "")+"savedExec"+to_string(image.snapshot);
        else if (wide) expr=ComparePair(lhs64,rhs64,rel,sign);
        else if (integer) expr=sign ? "asint("+left+")"+tests[rel]+"asint("+right+")" : left+tests[rel]+right;
        else {
            // Ordered not-equal excludes NaNs. Complement the ordered
            // relation for the corresponding unordered predicates.
            const auto x=halfCompare ? left : "asfloat("+left+")";
            const auto y=halfCompare ? right : "asfloat("+right+")";
            if (rel==7) expr="(!isnan("+x+")&&!isnan("+y+"))";
            else if (rel==5) expr="("+x+"<"+y+"||"+x+">"+y+")";
            else expr=x+tests[rel]+y;
        }
        if (invert) expr="!("+expr+")";
        if (update) {
            WriteExec(true);
            // CMPX narrows EXEC. A signed comparison is an unsigned
            // upper bound only if the index is already nonnegative.
            if (codeFacts && integer && !wide && !shortCompare && a!=249) {
                const bool constantLeft=rel==4 || rel==6;
                const UINT index=constantLeft ? rhs : a, constant=constantLeft ? a : rhs;
                UINT limit=0;
                const UINT strict=(rel==1 || rel==4) ? 1u : 0u;
                if ((constantLeft || rel==1 || rel==3) && index>=256 &&
                    state.Constant(constant,literal,limit) && limit>=strict) {
                    auto& fact=codeFacts->v[index-256];
                    if (fact.base==UINT_MAX && (!sign || !((limit|fact.Upper())>>31))) {
                        fact.maximum=(std::min)(limit-strict,fact.Upper());
                        const auto width=std::bit_width(fact.maximum);
                        if (width<32) fact.bits&=(1u<<width)-1;
                    }
                }
            }
        }
        else {
            DefinePredicate(target);
            if (target==106 && !graphicsStage) {
                state.vccSubset=true;
                // Only an unmodified full-width integer comparison
                // can use the zero proof from the incoming edges.
                UINT bits=0;
                if (integer && !wide && !shortCompare && rhs>=256 && a!=249 && state.Constant(a,literal,bits) &&
                    ((rel==2 && bits!=0) || (rel==5 && bits==0))) {
                    for (const auto& edge:state.edges)
                        if (edge.zeros[rhs-256]) state.whenVccFull|=edge.words;
                }
            }
            if (codeFacts && !integer && !class32 && !halfCompare && !invert && !absMask && !neg) {
                auto& range=codeFacts->range;
                const bool constantLeft=rhs>=256 && rhs-256==range.scale.product;
                UINT limit=0;
                if ((constantLeft || (a>=256 && a-256==range.scale.product)) &&
                    state.Constant(constantLeft ? a : rhs,literal,limit))
                    range.Compare(target,rel,constantLeft,limit);
            }
        }
        body+=(update ? std::string("active") : Mask(target))+"=active&&("+expr+");\n";
        return valid;
    }
    if (kind==0x14e || kind==0x14f) {
        if (clamp || absMask || neg || scale) return false;
        // ALIGNBIT/BYTE extracts a 32-bit window from {src0,src1}.
        // A known shift can expose just the defined dimension fields of
        // two descriptor words. Dynamic shifts still require full words.
        const bool bits=kind==0x14e;
        UINT amount=0;
        if (state.Constant(c,literal,amount)) {
            amount=bits ? amount&31u : (amount&3u)*8u;
            const auto low=Read(source1,literal,UINT_MAX<<amount);
            if (!amount) Put(dst,low,true);
            else {
                const auto high=Read(source0,literal,UINT_MAX>>(32-amount));
                Put(dst,"("+low+">>"+Bits(amount)+")|("+high+"<<"+Bits(32-amount)+")",true);
            }
        } else {
            const auto shift="alignShift"+to_string(temp++);
            body+="uint "+shift+"=("+Read(c,literal)+(bits ? "&31u);\n" : "&3u)*8u;\n");
            Put(dst,"("+Read(source1,literal)+">>"+shift+")|("+shift+"==0u?0u:("+
                Read(source0,literal)+"<<((32u-"+shift+")&31u)))",true);
        }
        return valid;
    }
    // A whole DWORD defined for the current EXEC (image overwrite or
    // sparse scratch) can supply either arm of a lane-local operation.
    // Only genuinely missing words need the partial-write machinery.
    const bool missingOld=!state.v[dst] && !state.conditional[dst] && !localSparse(256+dst);
    if (kind==0x101 && !graphicsStage && !selected && !absMask && !neg &&
        !clamp && !scale && missingOld &&
        (source0==256+dst || source1==256+dst)) {
        // A self-preserving select is a predicated write. In a proven
        // constant iteration the old arm may still be undefined. Keep
        // it unreadable until the first iteration selecting the new arm.
        const UINT mask=extended ? c : 106;
        if (mask>106 || !IsPredicate(mask) || state.PendingVector(dst) || state.HasSpill(dst) ||
            state.opaque[dst] || (PartialSource(256+dst) && !selectedWords[dst]) ||
            state.tailMask!=UINT_MAX ||
            relativeDestinations[dst] || schedule.indexedLanes[dst]) return false;
        const int known=state.wholeMask[mask];
        const bool preserveFalse=source0==256+dst;
        if (source0==source1) return false;
        const auto input=value(preserveFalse ? source1 : source0,preserveFalse ? 2u : 1u);
        const auto condition=PredicateSource(mask);
        if (!valid) return false;
        const auto write=std::string(preserveFalse ? "" : "!")+"("+condition+")";
        if (masked) {
            // A dynamic loop can fill different lanes on different
            // passes. Preserve both the old value and its validity on
            // the other arm. No register-wide proof survives this write.
            if (loops.empty() || !program.resources || out.directRegister!=UINT_MAX) return false;
            if (!selectedWords[dst]) {
                if (vectorWrites[dst] ||
                    known==(preserveFalse ? State::EmptyMask : State::FullMask)) return false;
                DefineVector(dst,false);
                state.v.reset(dst);
                bitFields.set(dst);
                bitMasks.set(dst);
                selectedWords.set(dst);
            }
            body+="if(active&&"+write+"){"+V(dst)+"="+input+";"+DefinedBits(dst)+"=~0u;}\n";
            return valid;
        }
        if (selectedWords[dst] || (known!=State::FullMask && known!=State::EmptyMask)) return false;
        body+="if("+write+")"+V(dst)+"="+input+";\n";
        if ((known==State::FullMask)==preserveFalse) DefineVector(dst,false);
        return valid;
    }
    if (kind==0x14a && c==256+dst && missingOld) {
        // The old destination contributes only the bits outside the
        // mask. Accumulate the mask per invocation, including loop-carried
        // writes under different EXEC values. Never publish it as a
        // complete VGPR to generic reads or cross-lane operations.
        if (graphicsStage || !program.resources || out.directRegister!=UINT_MAX ||
            absMask || neg || scale || clamp || state.PendingVector(dst) ||
            state.HasSpill(dst) || selectedWords[dst] || relativeDestinations[dst] || schedule.indexedLanes[dst] ||
            state.tailMask!=UINT_MAX || (vectorWrites[dst] && !bitFields[dst])) return false;
        const auto mask=value(source0,1), input=value(source1,2);
        if (!valid) return false;
        if (!bitFields[dst]) {
            DefineVector(dst,false);
            state.v.reset(dst);
            bitFields.set(dst);
            bitMasks.set(dst);
        }
        const auto word=V(dst), defined=DefinedBits(dst);
        body+="if(active){uint m="+mask+";"+word+"=(m&"+input+")|(~m&"+word+");"+
              defined+"|=m;}\n";
        return valid;
    }
    if (!selected && kind>=0x11b && kind<=0x11e &&
        (PartialSource(source0) || PartialSource(source1))) {
        // Bitwise operations can pass undefined bits on without
        // consuming them. A known zero for AND or one for OR defines
        // the corresponding result bit independently of the other input.
        if (absMask || neg || scale || clamp || (extended && c) ||
            state.PendingVector(dst) || state.HasSpill(dst) || bitFields[dst] ||
            relativeDestinations[dst] || schedule.indexedLanes[dst] ||
            state.tailMask!=UINT_MAX) return false;
        const auto bits=[&](UINT reg) {
            return PartialSource(reg) ? DefinedBits(reg-256) : std::string("~0u");
        };
        const auto data=[&](UINT reg) {
            return PartialSource(reg) ? V(reg-256) : NumericWord(reg,literal);
        };
        const auto aBits=bits(source0), bBits=bits(source1), lhs=data(source0), rhs=data(source1);
        if (!valid) return false;
        auto known="("+aBits+"&"+bBits+")";
        if (kind==0x11b) known+="|("+aBits+"&~"+lhs+")|("+bBits+"&~"+rhs+")";
        if (kind==0x11c) known+="|("+aBits+"&"+lhs+")|("+bBits+"&"+rhs+")";
        const auto result=lhs+(kind==0x11b ? "&" : kind==0x11c ? "|" : "^")+rhs;
        bitTemps.reset(dst);
        DefineVector(dst,false);
        state.v.reset(dst);
        bitTemps.set(dst);
        bitMasks.set(dst);
        body+="if(active){"+DefinedBits(dst)+"="+known+";"+V(dst)+"="+
              (kind==0x11e ? "~("+result+")" : result)+";}\n";
        return valid;
    }
    if (kind==0x181 && PartialSource(source0)) {
        const auto sel=select0&7;
        const UINT needed=sel<4 ? 255u<<(8*sel) : sel<6 ? 65535u<<(16*(sel-4)) : UINT_MAX;
        if (absMask || neg || scale || clamp) return false;
        RequireBits(source0,needed);
        if (!valid) return false;
        bitTemps.reset(dst);
        Put(dst,SelectedWord(V(source0-256),select0),true);
        return valid;
    }
    if (!graphicsStage && program.resources && out.directRegister==UINT_MAX &&
        !selected && !absMask && !neg && !scale && !clamp) {
        if (kind==0x181 && source0<106 && (state.s[source0]==int(HeapTexture+source0) ||
                                         state.s[source0]==int(HeapTextureTail+source0)))
            return SaveImageWord(*this,dst,source0);
        if (kind==0x182 && source0>=256 && source0-256-state.imageMove.first<8)
            return RestoreImageWord(*this,dst,source0-256);
    }
    if (kind==0x181 && !graphicsStage && !selected && !absMask && !neg && !scale && !clamp &&
        source0<106 && !state.pendingScalar[source0] && state.descriptorDefined[source0] &&
        state.s[source0]>=0 && state.s[source0]<HeapBuffer) {
        const UINT descriptor=UINT(state.s[source0]), index=descriptor/8, part=descriptor%8;
        if (index>=out.views.size()) return false;
        const auto type=out.views[index].kind;
        const bool buffer=IsBufferDescriptor(type);
        // A table descriptor may seed a scratch register later addressed
        // through M0. The selector is not its DWORD. Keep this lane opaque
        // until a real numeric write replaces it. Reads through M0 use
        // the existing per-lane fault check, ordinary reads still fail.
        // NUM_RECORDS and acceleration-structure addresses already have
        // exact numeric projections and must stay on the normal Read path.
        if (type!=Kind::Bvh && (!buffer || part!=2) && !vectorWrites[dst] &&
            !state.v[dst] && !state.conditional[dst] && !state.PendingVector(dst) &&
            !state.HasSpill(dst) && !schedule.indexedLanes[dst] && state.tailMask==UINT_MAX &&
            program.resources && out.directRegister==UINT_MAX && loops.empty() &&
            schedule.Active() && schedule.RelativeAccess(pc,code.size()/4)) {
            const UINT width=buffer ? 4u : 8u;
            if (part>=width || source0<part || state.TableChoices(source0-part,width).none())
                return false;
            for (UINT i=0;i<width;++i) if (state.pendingScalar[source0-part+i]) return false;
            RequireIdentity(source0-part,width);
            DefineVector(dst,false);
            state.v.reset(dst);
            // This move cannot be the first numeric producer in a
            // relative range. Only invalidate an existing write proof.
            if (relativeDestinations[dst])
                body+="if(active)relativeWritten["+to_string(dst/32)+"]&=~"+Bits(1u<<(dst&31))+";\n";
            return valid;
        }
    }
    const auto first = SelectedWord(value(source0,1),select0);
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
    // SDWA's selector word can change both register banks. Prove
    // uniformity on the resolved operands before a destination aliases one.
    const bool uniformInputs = (!masked || pixelUniformScope) && uniform(source0) &&
        (single || uniform(source1)) &&
        ((kind<0x140 || kind>0x147) &&
         kind!=0x14b && kind!=0x151 && kind!=0x154 && kind!=0x157 || uniform(c)) &&
        (kind!=0x106 && kind!=0x11f && kind!=0x12b || state.uniform[dst]);
    // Only ordinary, unconditionally issued per-lane ALU writes reach
    // here. DPP, half-preserving, VMEM and M0 writes use their own paths.
    const auto putAlu=[&](std::string result, bool packed=false) {
        Put(dst,std::move(result),packed);
        if (!graphicsStage && !state.v[dst] && state.tailMask==UINT_MAX &&
            !state.PendingVector(dst)) {
            state.sparseLocal.set(dst);
            if (state.opaque[dst] && !state.HasSpill(dst)) {
                state.imageNumeric.set(dst);
                body+="if(active)"+MarkLane(dst,true)+"\n";
            }
        }
    };
    const auto putInteger=[&](std::string result, UINT bits) {
        const bool preserve=(placement>>3)==2;
        const bool uniformResult=uniformInputs && (!preserve || state.uniform[dst]);
        if (placement!=6) {
            const UINT sel=placement&7, width=sel<4 ? 8 : 16;
            const UINT shift=(sel<4 ? sel : sel-4)*width;
            // SEXT fills only the bits above the field. Shifting after
            // sign extension still zeros every bit below the field.
            const UINT low=(sel<4 ? 0u : 4u) | ((placement>>3)==1 ? 8u : 0u);
            result=SelectedWord("("+result+")",low)+"<<"+Bits(shift);
            bits=SelectedBits(bits,low)<<shift;
            if (preserve) {
                if (!state.v[dst] || state.PendingVector(dst) || state.HasSpill(dst)) return false;
                const UINT keep=~(((1u<<width)-1u)<<shift);
                result="("+V(dst)+"&"+Bits(keep)+")|("+result+")";
                if (codeFacts) bits|=codeFacts->v[dst].bits&keep;
            }
        }
        putAlu(std::move(result),true);
        if (codeFacts) codeFacts->v[dst].bits=bits;
        if (uniformResult) state.uniform.set(dst);
        return valid;
    };
    // Only whole integer operands can feed a checked signed index.
    // Read this fact before Put invalidates an aliased source.
    const auto integerIndex=[&](UINT src) {
        if (src>=256) return bool(codeFacts->origins.integer[src-256] ||
                                  codeFacts->origins.field[src-256]);
        if (src>=128 && src<=208) return true;
        return src<106 && (state.s[src]==Data || state.s[src]==Immediate ||
                           state.s[src]==Zero || state.s[src]==LoopInput);
    };
    const auto plainIndex=[&](UINT src) {
        if (src<256) return integerIndex(src);
        const auto& word=codeFacts->v[src-256];
        return !word.lostPair && !word.offset && !word.address &&
               word.base==UINT_MAX && word.checkedBase==UINT_MAX;
    };
    if (kind==0x181) {
        if (clamp || scale || absMask || neg) return false;
        // A zero-filled word may be the other arm of a packed store.
        // SDWA resolves source0 and its selection before this move.
        const bool zero=source0==128 || (source0>=256 && state.zero[source0-256]);
        CodeFacts::VectorWord copy;
        if (codeFacts) {
            copy.bits=SelectedBits(PossibleBits(source0,literal),select0);
            // Only an unmodified DWORD preserves a code address. Take
            // the source before Put invalidates an aliased destination.
            if ((select0&7)==6) {
                if (source0>=256) copy=codeFacts->v[source0-256];
                else if (source0<106 && state.s[source0]==CodeLow) {
                    const auto base=CodeWord(source0);
                    if (base!=UINT_MAX) copy={0,base,0};
                } else if (source0<106 && state.s[source0]==CodeHigh && !CodeWord(source0))
                    copy.bits=0;
            }
        }
        const bool runtimeIndex=codeFacts && !selected && source0>=256 &&
            codeFacts->runtimeIndex[source0-256];
        const bool rawInteger=codeFacts && (!graphicsStage || !vertexFaultExit.empty()) &&
                              !selected && integerIndex(source0);
        putAlu(first,zero || ((select0&7)==6 && source0>=256 && state.packed[source0-256]));
        if (codeFacts) {
            codeFacts->v[dst]=copy;
            codeFacts->origins.integer.set(dst,rawInteger);
            codeFacts->runtimeIndex.set(dst,runtimeIndex);
        }
        state.zero.set(dst,zero);
        if (!graphicsStage && source0==128) state.activeZero.set(dst);
        if (uniformInputs) state.uniform.set(dst);
        return valid;
    }
    if (kind==0x182) {
        // An unmasked guest wave64 can span two host waves. Host
        // WaveReadLaneFirst would select guest lane 32 for the second half.
        if (a<256 || dst>=106 || state.pendingScalar[dst] || neg || absMask || clamp || scale) return false;
        std::string word=first;
        if (!state.uniform[a-256]) {
            if (!masked && !guarded && threads==waveSize) word=Lanes(a-256)+"[0]";
            else {
                EndBlock();
                firstActive=true;
                // Large kernels repeat this temporary on both sides of
                // each PC guard. Keep the generated identifier compact.
                word="rf"+LocalId();
                body+="uint "+word+"=firstActiveWord("+first+",active&&jump<="+
                      PcValue(pc-1)+",lane);\n";
                BeginBlock(pc-1);
            }
        }
        state.s[dst]=Data;
        // A pair of first-active broadcasts reinstates a code-relative
        // address only when both halves came from the same carry chain.
        // Do not promote its numeric offset into a GLOBAL_LOAD bound.
        if (codeFacts && !selected && state.nonemptyExec.depth<=loops.size()) {
            const int id=codeFacts->v[a-256].address;
            if (id>0 && !(dst&1)) {
                RequireNonempty(state.nonemptyExec);
                state.s[dst]=FirstCodeLow;
                state.literals[dst]=UINT(id);
                state.EditCodeFacts().firstAddress=id;
            } else if (id<0 && (dst&1) && state.s[dst-1]==FirstCodeLow &&
                       !state.pendingScalar[dst-1] && state.literals[dst-1]==UINT(-id) &&
                       codeFacts->firstAddress==-id) {
                RequireNonempty(state.nonemptyExec);
                state.s[dst-1]=CodeLow;
                state.s[dst]=CodeHigh;
                state.literals[dst-1]=state.literals[dst]=UINT_MAX;
                state.descriptorDefined[dst-1]=state.descriptorDefined[dst]=pc;
            }
        }
        body += S(dst)+"="+word+";\n";
        return valid;
    }
    const std::string x = "asfloat("+first+")";
    const auto second = single ? std::string{} : SelectedWord(value(source1,2),select1);
    const std::string y = "asfloat("+second+")";
    std::string expr;
    if (kind==0x12f) {
        // V_CVT_PKRTZ_F16_F32 reads both source words before an aliased
        // destination is overwritten. ABS/NEG were applied to their bits.
        if (clamp || scale || (extended && (c || ((absMask|neg)&4)))) return false;
        usesTruncation=true;
        Put(dst,"halfTowardZero("+first+")|(halfTowardZero("+second+")<<16)",true);
        if (uniformInputs) state.uniform.set(dst);
        return valid;
    }
    if (kind==0x152 || kind==0x153 || kind==0x155 || kind==0x156 || kind==0x158 || kind==0x159) {
        if (clamp || absMask || neg || scale) return false;
        // Use integer min/max throughout. A float conversion loses the
        // low bits of large operands and changes signed comparisons.
        const bool sign=kind==0x152 || kind==0x155 || kind==0x158;
        const auto cast=[&](const std::string& s){return sign ? "asint("+s+")" : s;};
        const auto lo="min("+cast(first)+","+cast(second)+")";
        const auto hi="max("+cast(first)+","+cast(second)+")";
        const auto third=cast(Read(c,literal));
        expr=kind<=0x153 ? "min("+lo+","+third+")" : kind<=0x156 ? "max("+hi+","+third+")" :
            "max("+lo+",min("+hi+","+third+"))";
        Put(dst,sign ? "asuint("+expr+")" : expr,true);
        if (codeFacts && !graphicsStage && (kind==0x158 || kind==0x159)) {
            // MED3 lies between any two of its inputs. For the signed
            // variant both bounds must be nonnegative to carry the
            // result into an unsigned address calculation.
            UINT lower=UINT_MAX, upper=0, known=0;
            for (const UINT reg:{source0,source1,c}) {
                UINT bound=0;
                if (!state.Constant(reg,literal,bound) || (sign && (bound>>31))) continue;
                lower=(std::min)(lower,bound);
                upper=(std::max)(upper,bound);
                ++known;
            }
            if (known>=2) {
                auto& fact=codeFacts->v[dst];
                fact.bits=CodeIndexRange::Cover(upper);
                fact.maximum=upper;
                codeFacts->range.SaveMinimum(dst,lower);
            }
        }
        return valid;
    }
    if (kind==0x109 || kind==0x10a || kind==0x10b || kind==0x10c || kind==0x142 || kind==0x143) {
        if (clamp || absMask || neg || scale || (extended && kind<0x140 && c)) return false;
        // Only the factors are truncated to 24 bits. Keep the full
        // addend and wrap the multiply/add at the DWORD boundary.
        expr=Product24(kind,first,second);
        if (kind>=0x140) expr+="+"+Read(c,literal);
        // SDWA places the selected field after the low/high product,
        // including when the old destination is itself a factor.
        if (placement!=6) return putInteger(expr,UINT_MAX);
        // Bound the unsigned product after truncating both factors,
        // before clobbering either input. A bit cover alone can round a
        // non-power-of-two record stride past the end of a code table.
        UINT maximum=UINT_MAX;
        if (codeFacts && !graphicsStage && kind==0x10b && !selected) {
            const auto upper=[&](UINT src) {
                UINT bound=PossibleBits(src,literal)&0xffffffu;
                if (src>=256 && codeFacts->v[src-256].base==UINT_MAX)
                    bound=(std::min)(bound,codeFacts->v[src-256].Upper());
                return bound;
            };
            const UINT64 product=UINT64{upper(source0)}*upper(source1);
            if (product<=UINT_MAX) maximum=static_cast<UINT>(product);
        }
        Put(dst,expr,true);
        // MAD_I24/U24 also reads a full DWORD addend, possibly the old
        // destination. Use the pre-write proof for all three operands.
        if (uniformInputs && state.v[dst]) state.uniform.set(dst);
        if (maximum!=UINT_MAX) {
            codeFacts->v[dst].bits=CodeIndexRange::Cover(maximum);
            codeFacts->v[dst].maximum=maximum;
        }
        return valid;
    }
    if (kind==0x344 || kind==0x345 || kind==0x346 || kind==0x347 || kind==0x36d || kind==0x36f ||
        kind==0x371 || kind==0x372 || kind==0x148 || kind==0x14a) {
        if (clamp || absMask || neg || scale) return false;
        const auto third=localSparse(c) ? V(c-256) : Read(c,literal);
        switch (kind) {
        case 0x148: expr="("+first+">>("+second+"&31u))&((1u<<("+third+"&31u))-1u)"; break;
        case 0x14a: expr="("+first+"&"+second+")|(~"+first+"&"+third+")"; break;
        case 0x344: expr="permute("+first+","+second+","+third+")"; break;
        case 0x345: expr="("+first+"^"+second+")+"+third; break;
        case 0x346: expr="("+first+"<<("+second+"&31u))+"+third; break;
        case 0x347: expr="("+first+"+"+second+")<<("+third+"&31u)"; break;
        case 0x36d: expr=first+"+"+second+"+"+third; break;
        case 0x36f: expr="("+first+"<<("+second+"&31u))|"+third; break;
        case 0x371: expr="("+first+"&"+second+")|"+third; break;
        case 0x372: expr=first+"|"+second+"|"+third; break;
        }
        auto bits=codeFacts && kind==0x371 ?
            (PossibleBits(a,literal)&PossibleBits(b,literal))|PossibleBits(c,literal) : UINT_MAX;
        CodeIndexRange::Product term;
        UINT shift=0;
        if (codeFacts && !graphicsStage && kind==0x148) {
            // V_BFE_U32 masks offset and width independently. Logical
            // shift fills the extracted field with zeros past bit 31.
            UINT width=0;
            if (state.Constant(c,literal,width)) bits=(1u<<(width&31u))-1u;
            if (state.Constant(b,literal,shift)) bits&=PossibleBits(a,literal)>>(shift&31u);
        }
        if (codeFacts && kind==0x346 && state.Constant(b,literal,shift)) {
            const auto& range=codeFacts->range;
            term=range.Term(a).Shift(shift,false).Add(range.Term(c));
        }
        // BFE and AND_OR extract the same numeric fields as a shift
        // and mask. The inserted word must independently be an integer.
        // Neither operation can turn half of an address into an index.
        bool extracted=false, inserted=false;
        // Vertex records often use (index << n) + index. Both
        // operands must be ordinary DWORDs and the shift constant.
        // This proves integer arithmetic only, never a table bound.
        if (codeFacts && !vertexFaultExit.empty() && kind==0x346 &&
            state.Constant(b,literal,shift) && plainIndex(a) && plainIndex(c))
            inserted=true;
        if (codeFacts && !graphicsStage && !selected) {
            UINT mask=0;
            if (kind==0x148 && plainIndex(a) && state.Constant(c,literal,mask))
                extracted=(mask&31u)!=0;
            if (kind==0x371 && plainIndex(c) && integerIndex(c)) {
                const UINT input=a>=256 ? a : b;
                inserted=input>=256 && plainIndex(input) &&
                         state.Constant(input==a ? b : a,literal,mask) && mask && mask!=UINT_MAX;
            }
        }
        putAlu(expr,true);
        if (codeFacts) {
            codeFacts->v[dst].bits=bits;
            codeFacts->range.SaveProduct(dst,term);
            codeFacts->origins.field.set(dst,extracted);
            codeFacts->origins.integer.set(dst,inserted);
        }
        return valid;
    }
    switch (kind) {
    case 0x149: {
        if (clamp || absMask || neg || scale) return false;
        // Signed BFE first shifts arithmetically. A field extending
        // beyond bit 31 is therefore filled with copies of the sign.
        const auto width=Read(c,literal);
        body+="{uint w="+width+"&31u,n=(32u-w)&31u;"
              "int field=asint("+first+")>>("+second+"&31u);";
        Put(dst,"w?asuint(asint(asuint(field)<<n)>>n):0u",true);
        body+="}\n";
        return valid;
    }
    case 0x15e: {
        if (clamp || scale || ((neg|absMask)&6)) return false;
        // CVT_PK_U8 rounds to nearest even and replaces only the
        // selected byte. Snapshot the addend before an aliased write.
        const auto base=Read(c,literal);
        body+="{uint n=("+second+"&3u)*8u,u=uint(min(255.0,max(0.0,round("+x+"))));";
        Put(dst,"("+base+"&~(255u<<n))|(u<<n)",true);
        body+="}\n";
        return valid;
    }
    case 0x363:
        // V_BFM_B32 wraps both counts independently. Width 32 encodes
        // an empty field, and bits shifted past the DWORD are discarded.
        if (absMask || neg || clamp || scale || c) return false;
        Put(dst,"((1u<<(("+first+")&31u))-1u)<<(("+second+")&31u)",true);
        if (uniformInputs) state.uniform.set(dst);
        return valid;
    case 0x364:
        // BCNT counts the whole DWORD. The optional accumulator is
        // independent of the guest lane, unlike the MBCNT operations.
        if (absMask || neg || clamp || scale || c) return false;
        Put(dst,"countbits("+first+")+"+second,true);
        return valid;
    case 0x16b: case 0x16c:
        if (absMask || neg || clamp || scale || c) return false;
        // Correct the unsigned high product for each negative operand.
        expr=kind==0x16b ? first+"*"+second : "highProduct("+first+","+second+")-("+
            first+">>31?"+second+":0u)-("+second+">>31?"+first+":0u)";
        Put(dst,expr,true);
        return valid;
    case 0x101: {
        const UINT mask = extended ? c : 106;
        if (mask>106 || clamp || (absMask&4) || (neg&4) || scale) return false;
        // READLANE restores numeric SGPR words, not a per-lane Boolean.
        // As in LARP's console-mask CNDMASK path, select this guest
        // lane's bit. PredicateSource validates both halves of a wave64
        // pair and rejects a missing or still-pending scalar operand.
        const auto condition=PredicateSource(mask);
        if (!valid) return false;
        const auto packed = [&](UINT reg) {
            return reg>=256 ? state.packed[reg-256] : reg==255 || (reg>=128 && reg<=208);
        };
        // Each lane may choose either operand, so retain their union.
        const UINT bits=codeFacts && !absMask && !neg ?
            SelectedBits(PossibleBits(source0,literal),select0)|
            SelectedBits(PossibleBits(source1,literal),select1) : UINT_MAX;
        // A select cannot sanitize an unbounded float conversion or
        // restore the identity of a partially overwritten address.
        const bool raw=codeFacts && !graphicsStage && !selected && !absMask && !neg &&
                       integerIndex(source0) && integerIndex(source1);
        // A loop-carried select of the old word or a new integer is
        // inductive. Keep it suspended until every backedge is checked.
        // A different suspended VGPR could change on a later iteration
        // and therefore cannot serve as the independent input here.
        const bool retained=codeFacts && !graphicsStage && !selected && !absMask && !neg &&
            (codeFacts->deferredFields.integer[dst] || codeFacts->deferredFields.field[dst]) &&
            ((source0==256+dst && integerIndex(source1)) ||
             (source1==256+dst && integerIndex(source0)));
        putAlu(condition+"?"+second+":"+first,!absMask && !neg &&
            packed(a) && packed(extended ? b : 256+((op>>9)&255)));
        if (codeFacts) {
            codeFacts->v[dst].bits=bits;
            // Unmodified CNDMASK selects a whole DWORD. Its value
            // has no static range and must still pass the GPU check.
            codeFacts->origins.integer.set(dst,raw);
            codeFacts->deferredFields.integer.set(dst,retained);
        }
        return valid;
    }
    case 0x103: expr=x+"+"+y; break;
    case 0x104: expr=x+"-"+y; break;
    case 0x105: expr=y+"-"+x; break;
    case 0x107: expr="legacyMul("+x+","+y+")"; break;
    case 0x108: expr=x+"*"+y; break;
    case 0x10f: expr="min("+x+","+y+")"; break;
    case 0x110: expr="max("+x+","+y+")"; break;
    case 0x111: case 0x112: case 0x16a: {
        if (absMask || neg || clamp || scale || (extended && c)) return false;
        if (kind==0x16a) expr="highProduct("+first+","+second+")";
        else expr="asuint("+std::string(kind==0x111 ? "min" : "max")+
                  "(asint("+first+"),asint("+second+")))";
        CodeIndexRange::Product term;
        if (codeFacts && kind==0x16a && !selected) {
            const UINT dividend=source0>=256 ? source0 : source1;
            UINT multiplier=0;
            if (dividend>=256 && state.Constant(dividend==source0 ? source1 : source0,literal,multiplier))
                term={dividend-256,multiplier};
        }
        Put(dst,expr,true);
        if (codeFacts) codeFacts->range.SaveProduct(dst,term);
        return valid;
    }
    case 0x1b7: case 0x1b8:
        if (absMask || neg || clamp || scale) return false;
        // V_BFREV reverses all 32 bits, including the sign bit. Keep the
        // operand in integer form when input and destination alias.
        Put(dst,kind==0x1b8 ? "reversebits("+first+")" : "~"+first,true);
        return valid;
    case 0x1b9: case 0x1ba: case 0x1bb:
        if (absMask || neg || clamp || scale) return false;
        // FFBH counts from the MSB. firstbithigh returns a bit index
        // from the LSB and -1 for an empty mask (or all sign bits).
        if (kind==0x1ba) Put(dst,"asuint(firstbitlow("+first+"))",true);
        else {
            const auto index="msb"+to_string(temp++);
            const auto input=kind==0x1bb ? "asint("+first+")" : first;
            body+="int "+index+"=firstbithigh("+input+");\n";
            Put(dst,index+"<0?~0u:31u-uint("+index+")",true);
        }
        return valid;
    case 0x118: {
        if (absMask || neg || clamp || scale || (extended && c)) return false;
        UINT shift=0,bits=UINT_MAX;
        bool signHigh=false;
        if (codeFacts && state.Constant(source0,literal,shift)) {
            const auto mask=SelectedBits(PossibleBits(source1,literal),select1);
            bits=static_cast<UINT>(static_cast<int32_t>(mask)>>(SelectedBits(shift,select0)&31));
            if ((!graphicsStage || !vertexFaultExit.empty()) && !selected &&
                (shift&31)==31 && dst && source1==255+dst) {
                const auto& low=codeFacts->v[dst-1];
                // VS uses the actual sign-extended pair and checks
                // both final address words against the GETPC table.
                signHigh=(codeFacts->origins.integer[dst-1] || codeFacts->origins.field[dst-1]) &&
                         !low.lostPair && !low.address && !low.offset &&
                         low.base==UINT_MAX && low.checkedBase==UINT_MAX;
            }
        }
        if (!putInteger("asuint(asint("+second+")>>("+first+"&31u))",bits)) return false;
        if (signHigh) codeFacts->signExtended.set(dst-1);
        return true;
    }
    case 0x113: case 0x114: case 0x116: case 0x11a: case 0x11b: case 0x11c:
    case 0x11d: case 0x11e: case 0x125: case 0x126: case 0x127: case 0x169: {
        if (absMask || neg || clamp || scale || (extended && c)) return false;
        if (kind==0x113 || kind==0x114)
            expr=(kind==0x113 ? "min(" : "max(")+first+","+second+")";
        else if (kind==0x116 || kind==0x11a)
            expr=second+(kind==0x116 ? ">>(" : "<<(")+first+"&31u)";
        else if (kind==0x11e) expr="~("+first+"^"+second+")";
        else if (kind==0x126) expr=first+"-"+second;
        else expr=second+(kind==0x11b ? "&" : kind==0x11c ? "|" : kind==0x11d ? "^" :
                          kind==0x125 ? "+" : kind==0x169 ? "*" : "-")+first;
        UINT bits=UINT_MAX,shift=0;
        if (codeFacts) {
            const auto xBits=SelectedBits(PossibleBits(source0,literal),select0);
            const auto yBits=SelectedBits(PossibleBits(source1,literal),select1);
            if (kind==0x11b) bits=xBits&yBits;
            if (kind==0x11c || kind==0x11d) bits=xBits|yBits;
            if ((kind==0x116 || kind==0x11a) && state.Constant(source0,literal,shift)) {
                shift=SelectedBits(shift,select0)&31;
                bits=kind==0x116 ? yBits>>shift : yBits<<shift;
            }
        }
        CodeIndexRange::Product term;
        UINT limit=UINT_MAX, lower=0;
        if (codeFacts && !selected) {
            const auto& range=codeFacts->range;
            if ((kind==0x116 || kind==0x11a) && state.Constant(source0,literal,shift)) {
                term=range.Term(source1).Shift(shift,kind==0x116);
                if (source1>=256 && codeFacts->v[source1-256].base==UINT_MAX) {
                    const UINT upper=codeFacts->v[source1-256].Upper(), n=shift&31u;
                    if (kind==0x116) limit=upper>>n;
                    else if (upper<=(UINT_MAX>>n)) limit=upper<<n;
                }
            }
            if (kind==0x125) {
                term=range.Term(source0).Add(range.Term(source1));
                const UINT input=source0>=256 ? source0 : source1;
                UINT addend=0;
                if (!graphicsStage && input>=256 && codeFacts->v[input-256].base==UINT_MAX &&
                    state.Constant(input==source0 ? source1 : source0,literal,addend)) {
                    // ADD_NC is modulo 2^32. The translated interval is
                    // contiguous only when both endpoints have the same
                    // carry, including a negative immediate such as -1.
                    const UINT64 lo=UINT64{range.Minimum(input-256)}+addend;
                    const UINT64 hi=UINT64{codeFacts->v[input-256].Upper()}+addend;
                    if (lo<=hi && (lo>>32)==(hi>>32)) {
                        lower=static_cast<UINT>(lo);
                        limit=static_cast<UINT>(hi);
                    }
                }
            }
            if (kind==0x126) limit=range.Term(source1).RemainderLimit(source0);
            if (kind==0x127) limit=range.Term(source0).RemainderLimit(source1);
            bits&=CodeIndexRange::Cover(limit);
        }
        // A whole-parent shift of at least four bits proves a sampler
        // stride independently of how the source lane chose its slot.
        // Never export this fact from a subword or a selected-lane write.
        const bool aligned=pixelShader && (!masked || pixelUniformScope) && kind==0x11a &&
            !selected && state.Constant(source0,literal,shift) && (shift&31u)>=4;
        const bool runtimeIndex=codeFacts && !selected && kind==0x11a && source1>=256 &&
            state.Constant(source0,literal,shift) &&
            (codeFacts->runtimeIndex[source1-256] || codeFacts->origins.field[source1-256]);
        // A packed pointer shifted to bytes can select a field by ORing
        // the low word with a constant in its known-zero bits. This is
        // carry-free, so the original shifted high word still belongs
        // to this pair. Capture it before an aliased destination write.
        int pairedOffset=0;
        bool lostPair=false;
        bool integerField=false;
        // Shifting a known integer retains its origin, not its old
        // range. A later signed offset still requires paired ASHR.
        const bool shiftedInteger=codeFacts && !graphicsStage && !selected &&
            kind==0x11a && source1>=256 && plainIndex(source1) && integerIndex(source1) &&
            state.Constant(source0,literal,shift);
        // A logical right shift extracts the upper bits just as AND
        // extracts the lower bits. An EXEC change loses the bound, but
        // the field can still feed a range-checked signed table offset.
        if (codeFacts && (!graphicsStage || !vertexFaultExit.empty()) && !selected &&
            kind==0x116 && source1>=256 &&
            state.Constant(source0,literal,shift) && (shift&31u)) {
            const auto& input=codeFacts->v[source1-256];
            integerField=!input.lostPair && !input.address && !input.offset &&
                         input.base==UINT_MAX && input.checkedBase==UINT_MAX;
        }
        if (codeFacts && !selected && kind>=0x11b && kind<=0x11d) {
            const UINT input=source0>=256 ? source0 : source1;
            UINT field=0;
            if (input>=256 && state.Constant(input==source0 ? source1 : source0,literal,field)) {
                const auto& low=codeFacts->v[input-256];
                if (kind==0x11c && low.offset>0 && !(field&low.bits)) pairedOffset=low.offset;
                if (kind==0x11c) lostPair=low.lostPair || (low.offset && !pairedOffset);
                // AND extracts a numeric field. A constant OR/XOR can
                // select a different record without inventing a bound
                // for any lane exposed since the extraction.
                integerField=!graphicsStage && !low.lostPair && !low.address && !low.offset && low.base==UINT_MAX &&
                    ((kind==0x11b && field && field!=UINT_MAX) || codeFacts->origins.field[input-256]);
            }
        }
        // ADD_NC, SUB_NC and SUBREV_NC retain DWORD provenance, never
        // a table limit. The signed pair still needs a checked access.
        const bool vertexArithmetic=codeFacts && !vertexFaultExit.empty() && !selected &&
            kind>=0x125 && kind<=0x127 && plainIndex(source0) && plainIndex(source1) &&
            integerIndex(source0) && integerIndex(source1);
        if (!putInteger(expr,bits)) return false;
        if (codeFacts) {
            codeFacts->range.SaveProduct(dst,term);
            codeFacts->range.SaveMinimum(dst,lower);
            codeFacts->v[dst].maximum=limit;
            codeFacts->v[dst].offset=pairedOffset;
            codeFacts->v[dst].lostPair=lostPair;
            codeFacts->origins.field.set(dst,integerField);
            codeFacts->origins.integer.set(dst,shiftedInteger || vertexArithmetic);
            codeFacts->runtimeIndex.set(dst,runtimeIndex);
        }
        if (aligned) state.aligned16.set(dst);
        return valid;
    }
    case 0x106: case 0x11f: case 0x12b: {
        if (extended && (c || ((neg|absMask)&4))) return false;
        // The implicit accumulator obeys the same EXEC and waitcnt
        // dependencies as an explicit source. Only FMAC may fuse.
        const auto acc="asfloat("+(localSparse(256+dst) ? V(dst) : Read(256+dst,0))+")";
        if (kind==0x12b) expr="mad("+x+","+y+","+acc+")";
        else {
            const auto product="product"+CycleId();
            body+="precise float "+product+"="+(kind==0x106 ? "legacyMul("+x+","+y+")" : x+"*"+y)+";\n";
            expr=product+"+"+acc;
        }
        break;
    }
    case 0x120: case 0x121: case 0x12c: case 0x12d: {
        // MK puts the literal in the product. AK uses it as the addend.
        // MAD retains the intermediate rounding, FMA rounds only once.
        const auto k="asfloat("+Bits(literal)+")";
        const auto& factor=(kind&1) ? y : k;
        const auto& addend=(kind&1) ? k : y;
        if (kind>=0x12c) expr="mad("+x+","+factor+","+addend+")";
        else {
            const auto product="product"+CycleId();
            body+="precise float "+product+"="+x+"*"+factor+";\n";
            expr=product+"+"+addend;
        }
        break;
    }
    case 0x144: case 0x145: case 0x146: case 0x147: {
        // GFX10 breaks ties Z, Y, X. As in LARP the major axis keeps
        // its sign, and the minor axes depend on the selected face.
        // Snapshot all three values before a destination aliases one.
        const auto result="cube"+to_string(temp++);
        body+="float "+result+";{float3 p=float3("+x+","+y+",asfloat("+value(c,4)+"));"
              "bool mz=abs(p.z)>=abs(p.x)&&abs(p.z)>=abs(p.y),my=abs(p.y)>=abs(p.x);"+result+"=";
        constexpr const char* values[] {
            "mz?(p.z<0?5.0:4.0):my?(p.y<0?3.0:2.0):(p.x<0?1.0:0.0)",
            "mz?(p.z<0?-p.x:p.x):my?p.x:(p.x<0?p.z:-p.z)",
            "!mz&&my?(p.y<0?-p.z:p.z):-p.y",
            "(mz?p.z:my?p.y:p.x)*2.0"
        };
        body+=values[kind-0x144];
        body+=";}\n";
        expr=result;
        break;
    }
    case 0x140: case 0x141: {
        // V_MAD rounds the product separately from the sum. Do not
        // let DXC fuse the two steps into a single V_FMA.
        const auto product="product"+CycleId();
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
    case 0x191: case 0x192: case 0x193: case 0x194:
        expr="float(("+first+">>"+Bits((kind-0x191)*8)+")&255u)";
        break;
    case 0x187: case 0x188: {
        if (clamp || scale) return false;
        const UINT maximum=codeFacts && !selected && !absMask && !neg && a>=256 &&
            a-256==codeFacts->range.result ? codeFacts->range.resultMaximum : UINT_MAX;
        const bool runtimeIndex=codeFacts && !selected && !absMask && !neg && a>=256 &&
            codeFacts->runtimeIndex[a-256];
        Put(dst,kind==0x187 ? "uint("+x+")" : "asuint(int("+x+"))",true);
        if (codeFacts) {
            codeFacts->v[dst].bits=CodeIndexRange::Cover(maximum);
            codeFacts->v[dst].maximum=maximum;
            codeFacts->runtimeIndex.set(dst,runtimeIndex);
        }
        if (uniformInputs) state.uniform.set(dst);
        return valid;
    }
    case 0x1a0: {
        // As in LARP fract(), x-floor(x) can round to one for tiny
        // negative inputs. The guest returns the preceding binary32
        // value. An ordered comparison leaves a NaN unchanged.
        const auto part="fraction"+CycleId();
        // A host Frc intrinsic may wrap a rounded 1 back to zero.
        // Keep the subtraction visible to the ordered correction.
        body+="precise float "+part+"=("+x+")-floor("+x+");\n";
        expr="("+part+">=1.0f?asfloat(0x3f7fffffu):"+part+")";
        break;
    }
    case 0x1a1: expr="trunc("+x+")"; break;
    case 0x1a2: expr="ceil("+x+")"; break;
    case 0x1a3: expr="round("+x+")"; break;
    // V_FLOOR_F32 rounds toward negative infinity before OMOD/CLAMP.
    case 0x1a4: expr="floor("+x+")"; break;
    case 0x1a5: expr="exp2("+x+")"; break;
    case 0x1a7: expr="log2("+x+")"; break;
    case 0x1aa: case 0x1ab: expr="rcp("+x+")"; break;
    case 0x1ae: expr="rsqrt("+x+")"; break;
    case 0x1b3: expr="sqrt("+x+")"; break;
    case 0x1b5: expr="sin(6.283185307179586f*"+x+")"; break;
    case 0x1b6: expr="cos(6.283185307179586f*"+x+")"; break;
    default: return false;
    }
    CodeIndexRange::Scale product;
    UINT conversion=UINT_MAX;
    if (codeFacts && !absMask && !neg && !scale && !clamp && (select0&7)==6 && (select1&7)==6 &&
        (kind==0x107 || kind==0x108 || kind==0x14b)) {
        const UINT input=source0>=256 ? source0 : source1;
        UINT multiplier=0,bias=0;
        if (input>=256 && state.Constant(input==source0 ? source1 : source0,literal,multiplier)) {
            const float factor=std::bit_cast<float>(multiplier);
            if (kind==0x14b) {
                if (codeFacts->range.scale.input==input-256 && state.Constant(c,literal,bias))
                    conversion=codeFacts->range.ConvertedMaximum(multiplier,bias);
            } else if (factor>0 && std::isnormal(factor)) {
                if (input-256!=dst) product={input-256,dst,factor};
                // Capture the old definition before an in-place multiply.
                // The product is monotone for finite positive factors.
                // D3D's signed and unsigned float casts convert NaN to
                // zero. Only claim ranges representable by both casts.
                if (!selected && factor<2147483648.0f && codeFacts->range.fractions[input-256]) {
                    constexpr float belowOne=std::bit_cast<float>(0x3f7fffffu);
                    conversion=static_cast<UINT>(belowOne*factor);
                }
            }
        }
    }
    if (conversion!=UINT_MAX) {
        // Preserve the checked affine operation against reassociation.
        const auto result="tableValue"+to_string(temp++);
        body+="precise float "+result+"="+expr+";\n";
        expr=result;
    }
    putAlu(FloatOutput(std::move(expr),scale,clamp));
    if (codeFacts && kind==0x1a0 && !selected && !scale && !clamp)
        codeFacts->range.fractions.set(dst);
    if (product.factor>0) codeFacts->range.SetScale(product);
    if (conversion!=UINT_MAX) {
        codeFacts->range.result=dst;
        codeFacts->range.resultMaximum=conversion;
    }
    if (uniformInputs) state.uniform.set(dst);
    return valid;
}

} // namespace pc_compat::compute_detail::rdna
