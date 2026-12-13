#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

std::string Emitter::PredicateSource(UINT src)
{
    if (src==126) return "active";
    if (src==128) return "false";
    if (src==193) return "true";
    if (src<=106 && !(src&1) && state.s[src]==Predicate && state.s[src+1]==Predicate)
        return Mask(src);
    valid=false;
    return {};
}

bool Emitter::ScalarBinary(UINT op)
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

bool Emitter::Instruction(UINT op)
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

} // namespace pc_compat::compute_detail::rdna
