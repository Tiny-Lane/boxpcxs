#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

namespace {
// SDWA selects a subword before the instruction interprets signedness.
// Keep all shifts in range, including the whole-DWORD selection.
std::string SelectedWord(const std::string& input, UINT selector)
{
    const UINT select=selector&7;
    if (select==6) return input;
    const UINT width=select<4 ? 8 : 16, bit=width*(select<4 ? select : select-4);
    const auto bits="("+input+"<<"+Emitter::Bits(32-bit-width)+")";
    return (selector&8 ? "asuint(asint("+bits+")>>" : "("+bits+">>")+Emitter::Bits(32-width)+")";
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

bool Emitter::Swizzle(UINT op)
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

bool Emitter::LocalMemory(UINT op)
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

// DPP permutes source 0 only. BeginBlock guards whole guest waves, so
// within a participating 32-lane host wave the read precedes EXEC and
// row/bank write masks. No permutation here crosses a 16-lane row.
bool Emitter::PermutedBinary(UINT op, UINT dst, UINT src)
{
    if (threads%32 || !program.resources) return false;
    const UINT ext=Next(), ctrl=(ext>>8)&511, n=ctrl&15;
    const auto a=Read(256+(ext&255),0), b=Read(256+((op>>9)&255),0);
    std::string pick, inside;
    const bool row=src==250;
    const UINT rows=row ? ext>>28 : 15, banks=row ? (ext>>24)&15 : 15;
    if (!row) {
        pick="(l&24u)|((" +Bits(ext>>8)+">>((l&7u)*3u))&7u)";
    } else {
        // Integer OR/ADD have no ABS or NEG modifiers. Bit 17 is reserved.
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
    if (partial && (!state.v[dst] || state.pendingBuffer[dst])) return false;
    body+="{uint l=WaveGetLaneIndex(),k="+pick+";uint value=WaveReadLaneAt("+a+",k);";
    if (!fetchInactive && masked) body+="if(!WaveReadLaneAt(active,k))value=0u;";
    if (!inside.empty()) {
        if (zero) body+="if(!("+inside+"))value=0u;";
        else body+="if("+inside+")";
    }
    // SV_GroupIndex identifies rows 2 and 3 in the upper host half
    // of wave64. A second guest wave32 instead restarts at row 0.
    if (maskRows) body+="if(("+Bits(rows)+">>((lane>>4)&"+Bits(waveSize/16-1)+"))&1u)";
    if (banks!=15) body+="if(("+Bits(banks)+">>((l>>2)&3u))&1u)";
    Put(dst,b+((op>>25)==0x1c ? "|value" : "+value"),!partial || state.packed[dst]);
    body+="}\n";
    return valid;
}

bool Emitter::Vector(UINT op)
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
    if (!extended && (kind==0x11c || kind==0x125) && (a==233 || a==234 || a==250))
        return PermutedBinary(op,dst,a);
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
    if (kind==0x361) {
        // V_WRITELANE_B32 is a scalar operation. It can save an SGPR
        // in the inactive half of a guest wave. Like LARP's general lane
        // write, select by guest lane and preserve every other word.
        UINT lane=0;
        if ((op&0xff00) || a>=106 || (arg>>18) || !native_shader::InlineBits(b,lane) ||
            lane>=waveSize || threads%waveSize || state.pendingBuffer[dst]) return false;
        // Masks are represented by one predicate per guest lane. A save
        // of one SGPR needs its actual low or high 32 membership bits.
        const auto value=state.s[a]==Predicate ?
            CountMask(a&~1u)+(a&1 ? ".y" : ".x") : Read(a,0);
        // VGPRs start at zero. A lane write invalidates both the uniform
        // value and any snapshot taken by an earlier READLANE.
        body+="if((lane&"+Bits(waveSize-1)+")=="+Bits(lane)+")"+V(dst)+"="+value+";\n";
        DefineVector(dst,false);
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
    if (unary && a==249 && (kind==0x185 || kind==0x186)) {
        // SDWA selects a byte or halfword before the integer-to-float
        // conversion. Source extension and conversion signedness differ.
        const UINT extra=Next(), select=(extra>>16)&7;
        if ((extra&~0xf00ffu)!=0x600 || select>=6) return false;
        const auto word=SelectedWord(Read(256+(extra&255),0),extra>>16);
        Put(dst,"asuint(float("+(kind==0x185 ? "asint("+word+")" : word)+"))");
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
    if (kind<0x100) {
        // CMPX updates EXEC directly on GFX10. The SDWA VOPC encoding
        // can name an explicit scalar destination and independently
        // select a scalar/inline source for either side.
        const bool update=kind&16, integer=kind>=0x80 && !(kind&8);
        const bool wide=integer && (kind&32), sign=integer && !(kind&64);
        if ((kind>=32 && !integer) || clamp || scale ||
            (extended && (c || (neg&4) || (absMask&4))) || (integer && (absMask || neg))) return false;
        const UINT rhs=extended ? b : 256+((op>>9)&255);
        UINT target=extended ? dst : update ? 126 : 106;
        std::string left,right;
        WordPair lhs64,rhs64;
        if (compare && a==249) {
            const UINT ext=Next(), src0=(ext&255)+((ext>>23&1) ? 0 : 256);
            const UINT src1=(ext>>31) ? rhs-256 : rhs;
            if (!integer || wide || (ext&0x70700000u) || ((ext>>16)&7)==7 ||
                ((ext>>24)&7)==7 || src0==255 || src1==255) return false;
            if (ext&0x8000) target=(ext>>8)&127;
            else if (ext&0x7f00) return false;
            left=SelectedWord(Read(src0,0),ext>>16);
            right=SelectedWord(Read(src1,0),ext>>24);
        } else if (wide) {
            lhs64=ReadPair(*this,a,literal);
            rhs64=ReadPair(*this,rhs,literal);
        } else {
            left=value(a,1);
            right=value(rhs,2);
        }
        if (!valid || (update ? target!=126 : (target>106 || (waveSize==64 && (target&1)))))
            return false;
        const UINT codeBits=kind&15;
        const bool invert=!integer && codeBits>=8;
        const UINT rel=invert ? 15-codeBits : codeBits;
        const char* tests[]{"","<","==","<=",">","!=",">=",""};
        std::string expr;
        if (!rel) expr="false";
        else if (integer && rel==7) expr="true";
        else if (wide) expr=ComparePair(lhs64,rhs64,rel,sign);
        else if (integer) expr=sign ? "asint("+left+")"+tests[rel]+"asint("+right+")" : left+tests[rel]+right;
        else {
            // Ordered not-equal excludes NaNs. Complement the ordered
            // relation for the corresponding unordered predicates.
            const auto x="asfloat("+left+")", y="asfloat("+right+")";
            if (rel==7) expr="(!isnan("+x+")&&!isnan("+y+"))";
            else if (rel==5) expr="("+x+"<"+y+"||"+x+">"+y+")";
            else expr=x+tests[rel]+y;
        }
        if (invert) expr="!("+expr+")";
        if (update) masked=true;
        else DefinePredicate(target);
        body+=(update ? std::string("active") : Mask(target))+"=active&&("+expr+");\n";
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
    if (kind==0x14e || kind==0x14f) {
        if (clamp || absMask || neg || scale) return false;
        // ALIGNBIT and ALIGNBYTE shift the concatenation {src0,src1}.
        // A zero shift takes only src1, even on hosts masking shifts by 31.
        const auto shift="alignShift"+to_string(temp++);
        body+="uint "+shift+"=("+Read(c,literal)+(kind==0x14e ? "&31u);\n" : "&3u)*8u;\n");
        Put(dst,"("+second+">>"+shift+")|("+shift+"==0u?0u:("+first+"<<((32u-"+shift+")&31u)))",true);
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
        return valid;
    }
    if (kind==0x344 || kind==0x346 || kind==0x347 || kind==0x36d || kind==0x36f ||
        kind==0x371 || kind==0x372 || kind==0x148 || kind==0x14a) {
        if (clamp || absMask || neg || scale) return false;
        const auto third=Read(c,literal);
        switch (kind) {
        case 0x148: expr="("+first+">>("+second+"&31u))&((1u<<("+third+"&31u))-1u)"; break;
        case 0x14a: expr="("+first+"&"+second+")|(~"+first+"&"+third+")"; break;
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
        if (!IsPredicate(mask) || clamp || (absMask&4) || (neg&4) || scale) return false;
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
        if (extended || !IsPredicate(106)) return false;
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
    case 0x191: case 0x192: case 0x193: case 0x194:
        expr="float(("+first+">>"+Bits((kind-0x191)*8)+")&255u)";
        break;
    case 0x187: case 0x188:
        if (clamp || scale) return false;
        Put(dst,kind==0x187 ? "uint("+x+")" : "asuint(int("+x+"))",true);
        if (uniformInputs) state.uniform.set(dst);
        return valid;
    case 0x1a0: expr="frac("+x+")"; break;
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
    if (scale) expr="("+expr+")*"+(scale==1 ? "2.0" : scale==2 ? "4.0" : "0.5");
    if (clamp) expr="saturate("+expr+")";
    Put(dst,"asuint("+expr+")");
    if (uniformInputs) state.uniform.set(dst);
    return valid;
}

} // namespace pc_compat::compute_detail::rdna
