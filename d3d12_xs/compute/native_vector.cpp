#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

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

// DPP8 and DPP16 operate within an aligned host half-wave. EXEC is
// guest state: every host lane participates before a masked write.
bool Emitter::AddPermuted(UINT op, UINT dst, UINT src)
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
        const UINT width=select<4 ? 8 : 16, bit=width*(select<4 ? select : select-4);
        const auto bits="("+Read(256+(extra&255),0)+"<<"+Bits(32-bit-width)+")";
        const auto word=(extra&0x80000 ? "asuint(asint("+bits+")>>" : "("+bits+">>")+Bits(32-width)+")";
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
            (update ? (extended && dst!=126) : (dst>106 || (waveSize==64 && (dst&1))))) return false;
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
            DefinePredicate(dst);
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
