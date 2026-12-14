#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

std::string Emitter::PredicateSource(UINT src)
{
    if (src==126) return "active";
    if (src==128) return "false";
    if (src==193) return "true";
    if (IsPredicate(src)) return Mask(src);
    if (waveSize==32 && src<106)
        return "((("+Read(src,0)+">>(lane&31u))&1u)!=0u)";
    if (src<105 && !(src&1) && waveSize==64) {
        // A mask restored by two READLANEs is two scalar DWORDs again.
        // Select its half by guest lane, independent of the host wave size.
        const auto lo=Read(src,0), hi=Read(src+1,0);
        return "(((((lane&32u)?"+hi+":"+lo+")>>(lane&31u))&1u)!=0u)";
    }
    valid=false;
    return {};
}

bool Emitter::ScalarBinary(UINT op)
{
    const UINT kind=(op>>23)&127, dst=(op>>16)&127, a=op&255, b=(op>>8)&255;
    const bool mask32=waveSize==32 && (kind==14 || kind==16 || kind==18 || kind==20) &&
        (dst==126 || dst==106 || a==126 || b==126 || IsPredicate(a) || IsPredicate(b));
    if (mask32 || kind==11 || kind==15 || kind==17 || kind==19 || kind==21) {
        if ((dst>106 && dst!=126) || (!mask32 && ((dst&1) || waveSize!=64))) return false;
        const auto left=PredicateSource(a), right=PredicateSource(b);
        std::string result;
        if (kind==11) {
            if (!state.scc || !state.uniformScc) return false;
            result="scc?"+left+":"+right;
        } else {
            const UINT op64=kind|1;
            result=left+(op64==15 ? "&&" : op64==17 ? "||" : op64==19 ? "!=" : "&&!")+right;
        }
        const auto target=dst==126 ? std::string("active") : Mask(dst);
        if (dst==126) masked=true;
        else DefinePredicate(dst);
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
    if (kind==0 || kind==4) {
        if (dst>=106 || (kind==4 && (!state.scc || !state.uniformScc))) return false;
        const auto tag=kind==0 ? CodeLow : CodeHigh;
        const bool address=(a<106 && state.s[a]==tag) || (b<106 && state.s[b]==tag);
        // S_ADDC_U32 consumes SCC before publishing the outgoing carry.
        body+="{uint a="+left+",b="+right+",c="+(kind==4 ? "uint(scc)" : "0u")+
              ",sum=a+b; scc=sum<a||sum+c<sum;"+S(dst)+"=sum+c;}\n";
        state.s[dst]=address ? tag : Data;
        state.scc=state.uniformScc=true;
        state.knownScc=-1;
        return valid;
    }
    if (kind==31) {
        if (dst>=105 || a>=105 || ((dst|a)&1)) return false;
        const auto high=Read(a+1,0);
        // Snapshot both source words before an in-place shift.
        body+="{uint lo="+left+",hi="+high+",n="+right+"&63u;"+
            S(dst)+"=n<32u?lo<<(n&31u):0u;"+
            S(dst+1)+"=n>=32u?lo<<(n&31u):((hi<<n)|(n?lo>>((32u-n)&31u):0u));"+
            "scc=("+S(dst)+"|"+S(dst+1)+")!=0;}\n";
        state.s[dst]=state.s[dst+1]=Data;
        state.scc=state.uniformScc=true;
        state.knownScc=-1;
        return valid;
    }
    if (kind==34) {
        if (dst>=106) return false;
        // A reduction halves its active width between group barriers.
        // Preserve a proven immediate through S_ASHR so the bounded SCC
        // loop can re-evaluate its comparison on every iteration.
        UINT input=0, shift=0;
        const bool known=state.Constant(a,literal,input) && state.Constant(b,literal,shift);
        body+=S(dst)+"=asuint(asint("+left+")>>("+right+"&31u));scc="+S(dst)+"!=0;\n";
        if (known) state.SetConstant(dst,static_cast<UINT>(static_cast<int32_t>(input)>>(shift&31u)));
        else state.s[dst]=Data;
        state.scc=state.uniformScc=true;
        state.knownScc=known ? int(state.literals[dst]!=0) : -1;
        return valid;
    }
    if (kind==10) {
        if (dst>=106 || !state.scc || !state.uniformScc) return false;
        body+=S(dst)+"=scc?"+left+":"+right+";\n";
        state.s[dst]=Data;
        return valid;
    }
    if (kind==39 || kind==40) {
        if (dst==124) return false;
        // S_BFE packs offset and width into one SGPR. Snapshot both
        // inputs before writing an aliased destination. Shifts stay in
        // 0..31 even for an empty or full-width field (LARP bfe).
        body+="{uint field="+right+",w=(field>>16)&127u,n=(32u-w)&31u;";
        if (kind==40)
            body+="int x=asint("+left+")>>(field&31u);"+S(dst)+
                  "=w==0u?0u:asuint(w>=32u?x:asint(asuint(x)<<n)>>n);";
        else
            body+="uint x="+left+">>(field&31u);"+S(dst)+
                  "=w>=32u?x:x&((1u<<(w&31u))-1u);";
        body+="scc="+S(dst)+"!=0;}\n";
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
    if ((op>>23)==0x175) { // SOPK S_SETREG_IMM32_B32
        constexpr UINT scratchLo=20, scratchHi=21;
        const UINT reg=op&63, offset=(op>>6)&31, width=1+((op>>11)&31);
        // Full-width writes to HW_REG_SHADER_FLAT_SCRATCH_LO/HI.
        // No accepted instruction reads these registers. Keep rejecting
        // FLAT, scratch memory and GETREG until their backing is modeled.
        if ((op&0x7f0000) || (reg!=scratchLo && reg!=scratchHi) || offset || width!=32) return false;
        Next();
        return valid;
    }
    if ((op>>23)==0x17f) return Branch(op);
    if ((op&0xff80ffffu)==0xbe801f00u) {
        const UINT dst=(op>>16)&127, offset=schedule.CodeAddress(pc-1);
        if (!offset || !schedule.tableStart || dst>=105 || (dst&1)) return false;
        state.s[dst]=CodeLow;
        state.s[dst+1]=CodeHigh;
        body+=S(dst)+"="+Bits(offset)+";"+S(dst+1)+"=0u;\n";
        return true;
    }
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
        // SGPR mask pairs and VCC can move without changing EXEC.
        if (dst&1 || (dst>106 && dst!=126)) return false;
        const auto source=PredicateSource(src);
        if (!valid) return false;
        if (dst==126) {
            masked = true;
            body += "active="+source+";\n";
        } else {
            state.s[dst]=state.s[dst+1]=Predicate;
            body += Mask(dst)+"="+source+";\n";
        }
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
    if ((op&0xff80ff00)==0xbe800900 || (op&0xff80ff00)==0xbe800a00) {
        // WQM expands each set bit to the entire aligned quad. All four
        // bits are in the same host ballot, even for the high EXEC word.
        const UINT dst=(op>>16)&127;
        if (!program.resources || threads%32 || waveSize!=((op&256) ? 32u : 64u) ||
            (dst>106 && dst!=126) || (waveSize==64 && (dst&1))) return false;
        const auto source=PredicateSource(op&255);
        const auto target=dst==126 ? std::string("active") : Mask(dst);
        body+=target+"=(WaveActiveBallot("+source+").x&(15u<<(WaveGetLaneIndex()&28u)))!=0u;\n";
        if (dst==126) masked=true;
        else DefinePredicate(dst);
        body+="scc="+target+";\n";
        state.scc=true;
        state.uniformScc=false;
        state.knownScc=-1;
        return valid;
    }
    if ((op&0xff80fe00)==0xbe802400 || (op&0xff80fe00)==0xbe803c00) {
        const bool single=((op>>8)&0xfe)==0x3c;
        const UINT dst=(op>>16)&127;
        if (single!=(waveSize==32) || dst>=106 || (!single && (dst&1))) return false;
        const auto next="next"+to_string(temp++);
        // Capture the source before saving EXEC. A wave32 save may
        // alias an odd SGPR and must preserve the following word.
        body += "bool "+next+"=active"+((op&256) ? "||" : "&&")+PredicateSource(op&255)+";"+Mask(dst)+
                "=active;active="+next+";scc=active;\n";
        DefinePredicate(dst);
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
        if (waveSize==32 && (src==126 || IsPredicate(src) || dst==106 || dst==126)) {
            if (dst>106 && dst!=126) return false;
            const auto value=PredicateSource(src);
            if (!valid) return false;
            if (dst==126) {
                masked=true;
                body+="active="+value+";\n";
            } else {
                DefinePredicate(dst);
                body+=Mask(dst)+"="+value+";\n";
            }
            return true;
        }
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
