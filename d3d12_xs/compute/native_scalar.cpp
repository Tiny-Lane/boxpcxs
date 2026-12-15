#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

// A scalar instruction reads the bits of a ballot, not this lane's
// Boolean predicate. Only wave64 shares a ballot between adjacent SGPRs.
std::string Emitter::ScalarWord(UINT src, UINT literal)
{
    if (waveSize==32 && (src==107 || src==127)) return "0u";
    const UINT base=waveSize==32 ? src : src&~1u;
    if (base==126 || IsPredicate(base))
        return CountMask(base)+(src==base ? ".x" : ".y");
    // A DWORD write does not retire the other half of a wave64
    // predicate. Ask for that exact SGPR, never its overwritten peer.
    if (!graphicsStage && waveSize==64 && src<106 && state.s[src]==Predicate) {
        if (state.pendingScalar[src]) { valid=false; return {}; }
        return CountMask(src)+(src==base ? ".x" : ".y");
    }
    return Read(src,literal);
}

// SALU, VALU and packed operands all consume the original scalar bits.
// Collect them before predicating the destination, even under narrowed
// EXEC. A tail wave cannot supply the bits of absent invocations.
std::string Emitter::NumericWord(UINT src, UINT literal, UINT needed)
{
    if (!graphicsStage && src<state.s.size() && state.s[src]==Predicate &&
        waveSize && threads && !(threads%waveSize) && !state.pendingScalar[src])
        return ScalarWord(src,literal);
    return Read(src,literal,needed);
}

namespace {
// Only a complete compute wave can carry an all-ones ballot through
// scalar operations without losing the bits of absent lanes. Check the
// live predicate tag too: numeric SGPR writes can reuse a saved mask.
bool FullBallot(const Emitter& e, UINT src)
{
    if (e.graphicsStage || !e.threads || !e.waveSize || e.threads%e.waveSize) return false;
    return src==193 || (src==126 && !e.masked) ||
           (e.IsPredicate(src) && e.state.wholeMask[src]==State::FullMask);
}

void CopyPredicate(Emitter& e, UINT dst, UINT src)
{
    const bool full=FullBallot(e,src);
    e.DefinePredicate(dst,e.NonemptySource(src));
    if (src==126) e.SaveExecIndexBounds(dst);
    else if (full) e.state.wholeMask[dst]=State::FullMask;
}

// The B32/B64 SOP2 pairs share their truth tables. N2 complements
// only SRC1. NAND, NOR and XNOR complement the combined result.
std::string ScalarLogic(UINT kind, const std::string& left, const std::string& right, bool predicate)
{
    const UINT op=kind|1u;
    const bool invert=op>=25;
    const char* combine=op==15 || op==21 || op==25 ? (predicate ? "&&" : "&") :
                        op==17 || op==23 || op==27 ? (predicate ? "||" : "|") :
                        (predicate ? "!=" : "^");
    const char* flip=predicate ? "!" : "~";
    const auto expr=left+combine+(op==21 || op==23 ? flip : "")+right;
    return invert ? std::string(flip)+"("+expr+")" : expr;
}

// VCC_LO is also an ordinary DWORD destination. In wave64 preserve
// the untouched half only when the previous ballot is itself defined.
bool CanWriteVccWord(const Emitter& e, UINT dst)
{
    if (e.graphicsStage || !e.threads || !e.waveSize || e.threads%e.waveSize) return false;
    if (e.waveSize==32) return dst==106;
    return e.waveSize==64 && (dst==106 || dst==107) && e.IsPredicate(106);
}

void WriteVccWord(Emitter& e, UINT dst, const std::string& word)
{
    e.DefinePredicate(106);
    if (e.waveSize==64) e.body+="if((lane&32u)=="+e.Bits((dst-106)*32u)+")";
    e.body+="mask[106]=((("+word+")>>(lane&31u))&1u)!=0u;\n";
}

// B64 always consumes an aligned pair. EXEC and VCC are a single
// ballot with an empty high half in wave32. General SGPRs stay independent.
bool ScalarPairWords(Emitter& e, UINT src, std::string& lo, std::string& hi)
{
    if (src==126 || (src==106 && e.IsPredicate(src)) ||
        (e.waveSize==64 && e.IsPredicate(src))) {
        const auto bits=e.CountMask(src);
        lo=bits+".x";
        hi=bits+".y";
    } else if (src<105 && !(src&1)) {
        lo=e.ScalarWord(src);
        hi=e.ScalarWord(src+1);
    } else if (src==255) {
        lo=e.Bits(e.Next());
        hi="0u";
    } else if (src>=128 && src<=208) {
        lo=e.Read(src,0);
        hi=src>=193 ? "~0u" : "0u";
    } else return false;
    return e.valid;
}
} // namespace

std::string Emitter::PredicateSource(UINT src)
{
    if (src==126) return "active";
    if (src==128) return "false";
    if (src==193) return "true";
    if (IsPredicate(src)) {
        if (state.pendingScalar[src] || (waveSize==64 && state.pendingScalar[src+1])) valid=false;
        return Mask(src);
    }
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
    // SALU can repurpose VCC_LO as a byte offset. Arithmetic and literal
    // bitwise operations need the full DWORD, including the signed overflow
    // test, before we distribute its bits across a complete guest wave.
    const bool preservesScc=kind==36 || kind==38 || kind==53;
    if (dst<106 && state.pendingScalar[dst]) return false;
    const bool logic32=kind>=14 && kind<=28 && !(kind&1);
    const bool logic64=kind>=15 && kind<=29 && (kind&1);
    // A graphics invocation can retain the actual DWORD written by
    // SALU. It cannot reconstruct a previous ballot from its own lane.
    const bool graphicsWord=GraphicsVccBinary(op);
    if (graphicsWord && state.pendingScalar[dst]) return false;
    const bool numericVcc=graphicsWord || (CanWriteVccWord(*this,dst) &&
        (kind==2 || kind==3 || kind==30 || kind==32 || preservesScc ||
         ((waveSize==64 || a==255 || b==255) && logic32)));
    const bool mask32=!numericVcc && waveSize==32 && (kind==10 || logic32) &&
        (dst==126 || dst==106 || a==126 || b==126 || IsPredicate(a) || IsPredicate(b) ||
         // OR with inline -1 has no ordinary mask operand to select the
         // predicate path, but it covers every undefined bit just as EXEC does.
         (kind==16 && (IsMatchedPredicate(a) || IsMatchedPredicate(b))));
    if (logic64 && kind>=23 && dst<105 && !(dst&1) && a!=126 && b!=126 &&
        !IsPredicate(a) && !IsPredicate(b) && !IsMatchedPredicate(a) && !IsMatchedPredicate(b)) {
        // Numeric SGPR pairs retain all 64 bits even in a short workgroup.
        // Snapshot both results before an in-place write and reduce both for SCC.
        const auto split=[&](UINT src) {
            return src<105 && (state.s[src]==Predicate || state.s[src+1]==Predicate);
        };
        if (state.pendingScalar[dst+1] || split(a) || split(b)) return false;
        std::string al,ah,bl,bh;
        if (!ScalarPairWords(*this,a,al,ah)) return false;
        if (a==b) { bl=al; bh=ah; }
        else if (!ScalarPairWords(*this,b,bl,bh)) return false;
        body+="{uint2 r=uint2("+ScalarLogic(kind,al,bl,false)+","+ScalarLogic(kind,ah,bh,false)+
            ");"+S(dst)+"=r.x;"+S(dst+1)+"=r.y;scc=(r.x|r.y)!=0;}\n";
        state.s[dst]=state.s[dst+1]=Data;
        state.scc=state.uniformScc=true;
        state.knownScc=-1;
        return valid;
    }
    if (mask32 || kind==11 || logic64) {
        // The complement operations can make the absent lanes of a
        // tail wave nonzero, which a host vote cannot observe.
        if (kind>=22 && (graphicsStage || !threads || !waveSize || threads%waveSize)) return false;
        if ((dst>106 && dst!=126) || (!mask32 && ((dst&1) || waveSize!=64))) return false;
        // A CSELECT on a conditionally defined SCC cannot publish
        // a complete mask. Both alternatives are clear off EXEC. On
        // the remaining unmatched lanes the value stays unavailable.
        if ((kind|1u)==11 && !state.scc && state.matchedScc) {
            if (dst>=106 || !((a==126 && b==128) || (b==126 && a==128))) return false;
            DefinePredicate(dst);
            if (!valid) return false;
            state.s[dst]=GuardedPredicate;
            if (waveSize==64) state.s[dst+1]=GuardedPredicate;
            state.matchedMasks.set(dst);
            body+="if(mask[106])"+Mask(dst)+"="+(a==126 ? "scc" : "!scc")+";\n";
            return true;
        }
        // OR is independent of the partial operand on every unmatched
        // active lane iff the peer already covers those lanes. Off EXEC
        // the CSELECT contributes nothing. Snapshot before aliasing dst.
        const bool useLeft=IsMatchedPredicate(a), useRight=IsMatchedPredicate(b);
        const bool partial=useLeft || useRight;
        if (partial) {
            const UINT peer=useLeft ? b : a;
            if ((kind|1u)!=17 || (peer!=126 && peer!=193 &&
                !(IsPredicate(peer) && state.coversUnmatched[peer]))) return false;
        }
        const auto left=useLeft ? Mask(a) : PredicateSource(a);
        const auto right=useRight ? Mask(b) : PredicateSource(b);
        std::string result;
        if (kind==10 || kind==11) {
            if (!UniformScc()) return false;
            // SCC after a mask operation is the wave-wide nonzero test.
            // Select the old operands before overwriting EXEC or an SGPR.
            result="scc?"+left+":"+right;
        } else {
            result=ScalarLogic(kind,left,right,true);
        }
        const auto target=dst==126 ? std::string("active") : Mask(dst);
        // AND with all ones preserves the peer, including any loop
        // dependency of its nonempty proof. Snapshot before an aliased
        // destination replaces either mask.
        const bool intersect=(kind|1u)==15;
        const bool fullA=intersect && FullBallot(*this,a);
        const bool fullB=intersect && FullBallot(*this,b);
        // A constant scalar comparison can select EXEC or zero while
        // replaying an induction loop. Snapshot before overwriting dst.
        const UINT chosen=(kind==10 || kind==11) && state.knownScc>=0 && !graphicsStage
            ? (state.knownScc ? a : b) : UINT_MAX;
        const bool selectsAll=chosen!=UINT_MAX && FullBallot(*this,chosen);
        const auto retained=fullA ? NonemptySource(b) : fullB ? NonemptySource(a) : State::Nonempty{};
        if (dst==126) {
            // ANDN2(saved EXEC, EXEC) selects exactly the lanes omitted
            // by AND_SAVEEXEC if nothing else has changed EXEC since.
            CodeIndexRange::Scale restore;
            if ((kind|1u)==21 && b==126 && IsPredicate(a) && state.codeFacts &&
                state.codeFacts->range.savedExec==a)
                restore=state.codeFacts->range.inactive;
            // For an incoming empty EXEC, saved & ~EXEC equals saved.
            // A proven nonzero saved mask excludes that predecessor
            // when a later branch observes an empty complement.
            std::bitset<108> whenEmpty;
            std::bitset<256> integers;
            if (!graphicsStage && (kind|1u)==21 && b==126 && IsPredicate(a))
                for (const auto& edge:state.edges)
                    if (edge.savedWhenEmpty[a]) {
                        whenEmpty|=edge.words;
                        // An empty saved & ~EXEC excludes the empty
                        // bypass. Only numeric provenance survives.
                        integers|=edge.selectedIntegers;
                    }
            State::Nonempty proof=retained;
            if ((kind|1u)==17) proof=NonemptySource(a).Union(NonemptySource(b));
            const UINT child=state.copies.child;
            const UINT parent=a==child ? b : a;
            const bool exact=(kind|1u)==15 && (a==child || b==child) &&
                             IsPredicate(child) && IsPredicate(parent) && state.copies.parents[parent];
            const unsigned headers=exact && !state.copies.direct[parent] ?
                                   state.copies.parentHeaders : 0;
            if (exact) {
                proof=NonemptySource(child);
                // An alias inherited at a loop header is speculative
                // until all backedges retain it. Like the incoming EXEC
                // itself, discharge this only if a consumer needs it.
                if (headers && proof.depth<loops.size()) proof.depth=uint8_t(loops.size());
            }
            if ((kind|1u)==15 || (kind|1u)==21)
                WriteExec(false,proof,a,(kind|1u)==15 ? b : 128u);
            else WriteExec(false,proof);
            state.whenExecEmpty=whenEmpty;
            state.integersWhenExecEmpty=integers;
            if (exact) {
                state.copies.Copy(126,child,headers);
                // Copies freshly established in this iteration never
                // require an unrelated outer header alias to survive.
                for (size_t i=0;i<loops.size();++i)
                    if (headers&(1u<<i)) loops[i].requiresCopies=true;
            }
            if (state.codeFacts) state.codeFacts->range.SetScale(restore);
        } else {
            CodeIndexRange::Bounds bounds;
            if ((kind|1u)==15 && state.codeFacts && IsPredicate(a) && IsPredicate(b))
                bounds=state.codeFacts->range.Intersect(a,b);
            DefineMaskOperation(dst,kind,a,b);
            if (fullA || fullB) state.nonemptyMasks[dst]=retained;
            if ((fullA && fullB) || selectsAll) state.wholeMask[dst]=State::FullMask;
            else if (chosen==128) state.wholeMask[dst]=State::EmptyMask;
            if (state.codeFacts && bounds!=CodeIndexRange::Bounds{})
                state.codeFacts->range.predicates[dst]=bounds;
        }
        if (partial)
            body+="if(mask[106])"+target+"="+result+";else "+target+"="+(useLeft ? right : left)+";\n";
        else body+=target+"="+result+";\n";
        if (kind!=10 && kind!=11) {
            body += "scc="+target+";\n";
            state.scc=true;
            state.uniformScc=false;
            state.knownScc=-1;
        }
        return valid;
    }
    if (dst>=106 && dst!=124 && !numericVcc) return false;
    const UINT literal = a==255 || b==255 ? Next() : 0;
    if (kind==16 && dst<106 && (RootWordAt(a,1) || RootWordAt(b,1))) {
        const UINT high=RootWordAt(a,1) ? a : b, stride=high==a ? b : a;
        UINT bits=0;
        if ((stride<106 && state.pendingScalar[stride]) ||
            !state.Constant(stride,literal,bits) || bits!=(1u<<16)) return false;
        RequireIdentity(high,1);
        if (stride<106) RequireIdentity(stride,1);
        state.s[dst]=state.s[high]+1; // Tagged address high word with stride one.
        state.descriptorDefined[dst]=pc;
        state.scc=state.uniformScc=true;
        state.knownScc=1;
        body+="scc=true;\n";
        return valid;
    }
    // Only admit descriptor data when the other operand proves which
    // bits influence both the result and SCC. Variable shifts require
    // the full word, as do consumers such as addition and comparison.
    UINT neededA=UINT_MAX,neededB=UINT_MAX,control=0;
    if (state.Constant(b,literal,control)) {
        const UINT shift=control&31u;
        if (kind==14) neededA=control;
        if (kind==30) neededA=UINT_MAX>>shift;
        if (kind==32) neededA=UINT_MAX<<shift;
        if (kind==39 || kind==40) {
            const UINT width=(control>>16)&127;
            neededA=(width>=32 ? UINT_MAX : (1u<<width)-1u)<<shift;
        }
    }
    if (kind==14 && state.Constant(a,literal,control)) neededB=control;
    // SCC reduction closes and reopens the jump guard. Complete it
    // before NumericWord declares wave32 ballots local to that guard.
    if ((kind==4 || kind==5 || kind==10) && !UniformScc()) return false;
    // A buffer descriptor carries a 48-bit VA. The high word also
    // contains stride/flags. Validate the live component independently
    // because a preceding in-place AND can have consumed its neighbour.
    const auto addressWord=[&](UINT src,UINT needed) {
        if (src>=106 || graphicsStage || !program.resources || out.directRegister!=UINT_MAX ||
            !out.directBufferRead || state.s[src]!=HeapWord(src&~3u,src%4,false) ||
            !state.descriptorDefined[src] || state.pendingScalar[src] ||
            (src%4 && (src%4!=1 || (needed&0xffff0000u)))) return false;
        RequireIdentity(src,1);
        out.directBufferAddress=out.registerFaults=earlyExit=true;
        body+=S(src)+"=bufferAddressWord(heapOffset["+to_string(src/4)+"],"+Bits(src%4)+",jump);\n";
        // Park invalid waves before even the consuming SALU operation.
        EndBlock();
        BeginBlock(pc-1);
        return true;
    };
    const bool addressA=addressWord(a,neededA),addressB=addressWord(b,neededB);
    const auto left=addressA ? S(a) : NumericWord(a,literal,neededA);
    const auto right=addressB ? S(b) : b==255 ? BlockArgument(literal) : NumericWord(b,literal,neededB);
    if (kind>=6 && kind<=9) {
        if (dst>=106) return false;
        // MIN/MAX publish whether SRC0 strictly won. Ties clear SCC,
        // even for two equal nonzero words. Test before overwriting dst.
        const bool sign=!(kind&1), minimum=kind<=7;
        const auto cast=[&](const std::string& value) {return sign ? "asint("+value+")" : value;};
        body+="scc="+cast(left)+(minimum ? "<" : ">")+cast(right)+";"+
              S(dst)+"=scc?"+left+":"+right+";\n";
        state.scc=state.uniformScc=true;
        state.knownScc=-1;
        UINT x=0,y=0;
        if (state.Constant(a,literal,x) && state.Constant(b,literal,y)) {
            const UINT bias=sign ? 0x80000000u : 0u;
            const bool wins=minimum ? (x^bias)<(y^bias) : (x^bias)>(y^bias);
            state.SetConstant(dst,wins ? x : y);
            state.knownScc=int(wins);
        } else state.s[dst]=Data;
        return valid;
    }
    if (kind==0 || kind==1 || kind==4 || kind==5) {
        // S_SUB_U32/S_SUBB_U32 are the subtract counterparts of
        // S_ADD_U32/S_ADDC_U32: the carry-in forms consume SCC before
        // publishing the outgoing carry or borrow.
        const bool subtract=kind==1 || kind==5;
        if (dst>=106) return false;
        const auto tag=kind<=1 ? CodeLow : CodeHigh;
        const bool fromLeft=a<106 && state.s[a]==tag;
        const bool address=subtract ? fromLeft :
            (fromLeft || (b<106 && state.s[b]==tag));
        int knownCarry=-1;
        bool indexed=false, checked=false;
        if (address) {
            const UINT base=CodeWord(fromLeft ? a : b);
            const UINT index=fromLeft ? b : a;
            // An AND-bounded byte offset can select any aligned element.
            // Prove the low addition cannot carry before accepting ADDC.
            indexed=kind==0 && graphicsStage && index<106 && state.s[index]==BoundedOffset &&
                    !(base&3) && base/4>=schedule.tableStart && state.literals[index]<=UINT_MAX-base;
            UINT delta=0;
            const UINT carryIn=UINT((kind==4 || kind==5) && state.knownScc==1);
            const bool exact=base!=UINT_MAX && state.Constant(fromLeft ? b : a,literal,delta) &&
                (kind<=1 || state.knownScc>=0);
            // Preserve a dynamic VS code address separately from an
            // unknown or malformed constant. Only a numeric displacement
            // added to an aligned counted table can start this pair.
            if (!vertexFaultExit.empty() && schedule.tableStart && !exact && !indexed &&
                index<106 && state.s[index]==Data) {
                UINT words=0;
                if (kind==0 && !(dst&1) && !(base&3) && base/4>=schedule.tableStart &&
                    ReadPod(program.code,(schedule.tableStart-1)*4,words) &&
                    base/4-schedule.tableStart<words) checked=true;
                // ADDC consumes the carry that the preceding ADD set.
                // An unrelated high word or a stale SCC is not a pair.
                if (kind==4 && (dst&1) && !base && state.s[dst-1]==CheckedCodeLow &&
                    state.descriptorDefined[dst-1]+1==pc) checked=true;
            }
            const UINT64 result=subtract ? UINT64{base}-delta-carryIn :
                UINT64{base}+delta+carryIn;
            state.literals[dst]=indexed ? base+state.literals[index] :
                                exact ? static_cast<UINT>(result) : UINT_MAX;
            state.descriptorDefined[dst]=pc;
            if (indexed) knownCarry=0;
            if (exact) knownCarry=int(subtract ? UINT64{delta}+carryIn>base : result>>32);
        }
        if (!subtract) {
            body+="{uint a="+left+",b="+right+",c="+(kind==4 ? "uint(scc)" : "0u")+
                  ",sum=a+b; scc=sum<a||sum+c<sum;"+S(dst)+"=sum+c;}\n";
        } else {
            body+="{uint a="+left+",b="+right+",c="+(kind==5 ? "uint(scc)" : "0u")+
                  ";scc=a<b||(a-b)<c;"+S(dst)+"=a-b-c;}\n";
        }
        state.s[dst]=checked ? (kind==0 ? CheckedCodeLow : CheckedCodeHigh) :
                     indexed ? IndexedCodeLow : address ? tag : Data;
        state.scc=state.uniformScc=true;
        state.knownScc=knownCarry;
        return valid;
    }
    if (kind==31 || kind==33 || kind==35) {
        if (dst>=105 || a>=105 || ((dst|a)&1) || state.pendingScalar[dst+1]) return false;
        const auto high=NumericWord(a+1,0);
        // Snapshot the pair and shift count before either destination
        // word can alias them. SCC tests the entire 64-bit result.
        body+="{uint lo="+left+",hi="+high+",n="+right+"&63u;";
        if (kind==31) {
            body+=S(dst)+"=n<32u?lo<<(n&31u):0u;"+
                S(dst+1)+"=n>=32u?lo<<(n&31u):((hi<<n)|(n?lo>>((32u-n)&31u):0u));";
        } else {
            // Shift the high word arithmetically for ASHR. Its bottom
            // bits enter the low word unchanged for counts below 32.
            const std::string top=kind==35 ? "asuint(asint(hi)>>k)" : "hi>>k";
            const std::string fill=kind==35 ? "asuint(asint(hi)>>31)" : "0u";
            body+="uint k=n&31u,r=(32u-k)&31u;"+
                S(dst)+"=n>=32u?"+top+":(lo>>k)|(k?hi<<r:0u);"+
                S(dst+1)+"=n>=32u?"+fill+":"+top+";";
        }
        body+="scc=("+S(dst)+"|"+S(dst+1)+")!=0;}\n";
        state.scc=state.uniformScc=true;
        // A scaled scalar induction variable can supply both halves of
        // a PC-relative byte address. Capture aliased inputs together.
        UINT lo=0,hi=0,n=0;
        if (state.Constant(a,literal,lo) && state.Constant(a+1,literal,hi) &&
            state.Constant(b,literal,n)) {
            const UINT64 input=(UINT64{hi}<<32)|lo;
            const UINT64 shifted=kind==31 ? input<<(n&63u) : kind==33 ? input>>(n&63u) :
                static_cast<UINT64>(static_cast<int64_t>(input)>>(n&63u));
            state.SetConstant(dst,static_cast<UINT>(shifted));
            state.SetConstant(dst+1,static_cast<UINT>(shifted>>32));
            state.knownScc=int(shifted!=0);
        } else {
            state.s[dst]=state.s[dst+1]=Data;
            state.knownScc=-1;
        }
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
        if (dst>=106) return false;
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
    if (!preservesScc && kind!=2 && kind!=3 && !logic32 && kind!=30 && kind!=32) return false;
    UINT x=0,y=0;
    if (!numericVcc && kind==2 && state.Constant(a,literal,x) && state.Constant(b,literal,y)) {
        const UINT result=x+y;
        state.scc=state.uniformScc=true;
        state.knownScc=int(((x^result)&(y^result))>>31);
        if (pixelRepeat && dst<106) {
            // Retain the constant for the guest latch, but emit the
            // actual induction operation so equal trips can share code.
            state.SetConstant(dst,result);
            body+=(state.knownScc ? "scc=true;" : "scc=false;")+S(dst)+"="+left+"+"+right+";\n";
            return valid;
        }
        body += state.knownScc ? "scc=true;" : "scc=false;";
        if (dst==124) {
            state.hasM0=true;
            state.m0=result;
            body+="m0="+Bits(result)+";\n";
        }
        else {
            state.SetConstant(dst,result);
            body += S(dst)+"="+Bits(result)+";\n";
        }
        return valid;
    }
    const bool ballotWord=numericVcc && !graphicsWord;
    const auto target=ballotWord ? "vccWord"+LocalId() : dst==124 ? std::string("m0") : S(dst);
    if (ballotWord) body+="uint "+target+";\n";
    if (preservesScc) {
        if (dst==124) return false;
        // S_BFM_B32 masks both shift counts. Width 32 therefore makes
        // an empty mask. Like the scalar multiplies, it preserves SCC.
        const auto result=kind==36 ? "((1u<<("+left+"&31u))-1u)<<("+right+"&31u)" :
                          kind==38 ? left+"*"+right : "highProduct("+left+","+right+")";
        body+=target+"="+result+";\n";
    } else if (kind==2 || kind==3) {
        // Overflow is evaluated before an aliased input is overwritten.
        const std::string sum="sum"+LocalId();
        body += "uint "+sum+"="+left+(kind==2 ? "+" : "-")+right+";scc=((("+left+"^"+sum+")&("+
                right+"^"+(kind==2 ? sum : left)+"))>>31)!=0;"+target+"="+sum+";\n";
    } else {
        const auto result=logic32 ? ScalarLogic(kind,left,right,false) :
            left+(kind==30 ? "<<(" : ">>(")+right+"&31u)";
        body += target+"="+result+";";
        body += "scc="+target+"!=0;\n";
    }
    if (graphicsWord) {
        // Keep the peer word, including an opaque predicate half, but
        // invalidate every proof derived from the old complete ballot.
        usesVccWords=true;
        state.s[dst]=Data;
        state.wholeMask[106]=state.wordWhen[dst]=state.vccVote=0;
        state.ResetVote();
        pixelParentPredicates.reset(106);
        if (state.codeFacts) {
            auto& facts=state.EditCodeFacts();
            facts.noCarry.reset(106);
            facts.carries[106]={};
            facts.range.WritePredicate(106);
        }
    } else if (ballotWord) {
        WriteVccWord(*this,dst,target);
    } else if (dst==124) {
        state.hasM0=true;
        state.m0.reset();
    } else if (kind==14 && graphicsStage && schedule.tableStart &&
               ((state.Constant(b,literal,y) && !(y&3)) || (state.Constant(a,literal,y) && !(y&3)))) {
        state.s[dst]=BoundedOffset;
        state.literals[dst]=y;
    } else if (kind==30 && a<106 && state.s[a]>=RootWord && state.s[a]<RootSamplerOffset &&
               state.Constant(b,literal,y) && (y&31u)==4) {
        // Only a proven 16-byte stride preserves a root sampler index.
        state.s[dst]=RootSamplerOffset+(state.s[a]-RootWord);
    } else if (pixelShader && kind==30 && state.Constant(b,literal,y) && (y&31u)>=4) {
        // A scalar index loaded from a CBV has no root-word identity.
        // Preserve proven byte alignment without claiming a fixed slot.
        state.s[dst]=Aligned16;
    } else state.s[dst]=Data;
    if (!preservesScc) {
        state.scc=state.uniformScc=true;
        state.knownScc=-1;
    }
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
        state.WaitCounters(op);
        return true;
    }
    if (op==0xbf8a0000) {
        if (!localWords) {
            if (graphicsStage || !program.resources || out.directRegister!=UINT_MAX) return false;
            // Only waves jumping directly to END may miss a rendezvous.
            // A loop guard also parks waves finished on a previous pass.
            // The common latch proves that every such exit is terminal.
            if (guarded) {
                if (loops.size()>1 || !OnlyTerminalTargets()) return false;
                if (!loops.empty()) loops.back().terminalBarrier=true;
                else if (targets.empty()) return false;
            }
        }
        // All waves, including those parked after an LDS branch, rendezvous.
        EndBlock();
        body+="AllMemoryBarrierWithGroupSync();\n";
        return true;
    }
    if (op==0xbbfd0000) {
        body+="DeviceMemoryBarrier();\n";
        return true;
    }
    if ((op>>16)==0xbf80 || (op>>16)==0xbfa0) return true;
    // Retain the SCC witness through waits, NOPs and branches only.
    // A later ALU can publish a different SCC even if all masks survive.
    if ((op>>23)!=0x17f) state.copies.testsChild=false;
    if ((op>>23)==0x175) { // SOPK S_SETREG_IMM32_B32
        constexpr UINT scratchLo=20, scratchHi=21;
        const UINT reg=op&63, offset=(op>>6)&31, width=1+((op>>11)&31);
        // MODE[3:2] controls half/double rounding. Only the default
        // round-to-nearest-even is implemented. A partial update or an
        // unsupported rounding direction cannot be ignored.
        if (reg==1 && offset==2 && width==2 && !(op&0x7f0000)) return Next()==0 && valid;
        // Full-width writes to HW_REG_SHADER_FLAT_SCRATCH_LO/HI.
        // No accepted instruction reads these registers. Keep rejecting
        // FLAT, scratch memory and GETREG until their backing is modeled.
        if ((op&0x7f0000) || (reg!=scratchLo && reg!=scratchHi) || offset || width!=32) return false;
        Next();
        return valid;
    }
    if ((op>>23)==0x17f) return Branch(op);
    if (!graphicsStage && (op&0xffffff00u)==0xbe802000u) {
        // SETPC has no fallthrough. The scheduler supplies the guest
        // target and its relocated edge, not a substitute for SGPR
        // validation. Reject differing incoming addresses or high bits.
        const UINT src=op&255, target=schedule.CodeAddress(pc-1);
        if (!target || src>=105 || (src&1) || state.pendingScalar[src] ||
            state.pendingScalar[src+1] || state.s[src]!=CodeLow || state.s[src+1]!=CodeHigh ||
            CodeWord(src)!=target || CodeWord(src+1)!=0) return false;
        return Branch(0xbf820000u);
    }
    if ((op&0xff80ffffu)==0xbe801f00u) {
        const UINT dst=(op>>16)&127, offset=schedule.CodeAddress(pc-1);
        if (!offset || dst>=105 || (dst&1) ||
            state.pendingScalar[dst] || state.pendingScalar[dst+1]) return false;
        state.s[dst]=CodeLow;
        state.s[dst+1]=CodeHigh;
        state.literals[dst]=offset;
        state.literals[dst+1]=0;
        state.descriptorDefined[dst]=state.descriptorDefined[dst+1]=pc;
        body+=S(dst)+"="+BlockArgument(offset)+";"+S(dst+1)+"=0u;\n";
        return true;
    }
    const UINT sop1=op&0xff80ff00;
    if (sop1==0xbe801500 || sop1==0xbe801700 || sop1==0xbe801600 || sop1==0xbe801800) {
        const UINT dst=(op>>16)&127, src=op&255;
        if (dst>=106 || state.pendingScalar[dst]) return false;
        // HLSL numbers bits from the LSB. FLBIT numbers from the MSB
        // and leaves SCC unchanged, including the no-bit sentinel.
        // The B64 form applies the same numbering to the word pair,
        // with the high half carrying positions 32 through 63.
        if (sop1==0xbe801600) {
            std::string lo,hi;
            if (!ScalarPairWords(*this,src,lo,hi) || !valid) return false;
            body+=S(dst)+"=("+hi+")!=0u?31u-uint(firstbithigh("+hi+")):("+lo+
                  ")!=0u?32u+(31u-uint(firstbithigh("+lo+"))):~0u;\n";
        } else if (sop1==0xbe801800) {
            // S_FLBIT_I32_I64 is the signed pair form: scan for the
            // first bit differing from the sign bit of the high word.
            // XOR with the sign extension leaves that scan to the
            // unsigned pair numbering above, with ~0u when every bit
            // carries the sign.
            std::string lo,hi;
            if (!ScalarPairWords(*this,src,lo,hi) || !valid) return false;
            body+="{uint srcLo="+lo+",srcHi="+hi+",signMask=(srcHi>>31)!=0u?~0u:0u;"+
                  "uint differLo=srcLo^signMask,differHi=srcHi^signMask;"+S(dst)+
                  "=differHi!=0u?31u-uint(firstbithigh(differHi)):differLo!=0u?"+
                  "32u+(31u-uint(firstbithigh(differLo))):~0u;}\n";
        } else {
            const auto word=ScalarWord(src,src==255 ? Next() : 0);
            const auto value=sop1==0xbe801700 ? "asint("+word+")" : word;
            body+="{int i=firstbithigh("+value+");"+S(dst)+"=i<0?~0u:31u-uint(i);}\n";
        }
        state.s[dst]=Data;
        return valid;
    }
    if (sop1==0xbe800f00 || sop1==0xbe801300 || sop1==0xbe801000 || sop1==0xbe801400 ||
        sop1==0xbe800d00 || sop1==0xbe800e00 || sop1==0xbe801100 || sop1==0xbe801200) {
        const UINT dst=(op>>16)&127, src=op&255;
        const bool wide=sop1==0xbe801000 || sop1==0xbe801400 || sop1==0xbe800e00 ||
            sop1==0xbe801200;
        const bool count=sop1==0xbe800f00 || sop1==0xbe801000;
        const bool firstZero=sop1==0xbe801100 || sop1==0xbe801200;
        // BCNT0 counts the zero bits of the B32/B64 source. Like BCNT1
        // it publishes the nonzero test of its result in SCC.
        const bool countZero=sop1==0xbe800d00 || sop1==0xbe800e00;
        const bool numericVcc=CanWriteVccWord(*this,dst);
        if ((dst>=106 && !numericVcc) || state.pendingScalar[dst]) return false;
        std::string lo,hi;
        if (!wide) {
            lo=ScalarWord(src,src==255 ? Next() : 0);
        } else if (!ScalarPairWords(*this,src,lo,hi)) return false;
        if (!valid) return false;
        // FF1/FF0 preserve SCC. BCNT updates it from the whole result
        // before distributing the word across a possible VCC destination.
        const auto target=numericVcc ? "vccWord"+to_string(temp++) : S(dst);
        if (numericVcc) body+="uint "+target+";\n";
        if (count || countZero) {
            body+=target+"=";
            if (countZero) body+=wide ? "64u-(" : "32u-";
            body+="countbits("+lo+")";
            if (wide) body+="+countbits("+hi+")";
            if (countZero && wide) body+=")";
            body+=";scc="+target+"!=0u;\n";
            state.scc=state.uniformScc=true;
            state.knownScc=-1;
        } else {
            // FF1 on zero yields UINT_MAX and preserves SCC. FF0 is
            // the same search on the complemented words, so an
            // all-ones source yields UINT_MAX.
            body+=target+"=";
            if (wide) {
                const auto scanLo=firstZero ? "~("+lo+")" : lo;
                const auto scanHi=firstZero ? "~("+hi+")" : hi;
                body+="("+scanLo+")!=0u?uint(firstbitlow("+scanLo+")):("+scanHi+
                    ")!=0u?32u+uint(firstbitlow("+scanHi+")):~0u";
            } else body+="asuint(firstbitlow("+(firstZero ? "~("+lo+")" : lo)+"))";
            body+=";\n";
        }
        if (numericVcc) WriteVccWord(*this,dst,target);
        else state.s[dst]=Data;
        return valid;
    }
    if ((op&0xff80ff00)==0xbe800700) {
        // S_NOT_B32 reads the old word even if it aliases the destination.
        const UINT dst=(op>>16)&127, src=op&255;
        if (dst>=106 || state.pendingScalar[dst]) return false;
        const UINT literal=src==255 ? Next() : 0;
        // Complement the original DWORD including lanes outside EXEC.
        // A predicate is a numeric source only for a complete guest wave.
        const auto operand=NumericWord(src,literal);
        UINT bits=0;
        const bool known=state.Constant(src,literal,bits);
        body+=S(dst)+"=~("+operand+");scc="+S(dst)+"!=0u;\n";
        if (known) state.SetConstant(dst,~bits);
        else state.s[dst]=Data;
        state.scc=state.uniformScc=true;
        state.knownScc=known ? int(bits!=UINT_MAX) : -1;
        return valid;
    }
    if (sop1==0xbe800800) {
        // S_NOT_B64 is the pair form of S_NOT_B32 above. Snapshot both
        // halves before either destination word is written, and let
        // SCC report whether either inverted half is nonzero.
        const UINT dst=(op>>16)&127, src=op&255;
        if ((dst&1) || dst>=106 || state.pendingScalar[dst] || state.pendingScalar[dst+1]) return false;
        std::string lo,hi;
        if (!ScalarPairWords(*this,src,lo,hi) || !valid) return false;
        body+="{uint notLo=~("+lo+"),notHi=~("+hi+");"+S(dst)+"=notLo;"+S(dst+1)+"=notHi;"+
              "scc=(notLo|notHi)!=0u;}\n";
        state.s[dst]=state.s[dst+1]=Data;
        state.scc=state.uniformScc=true;
        state.knownScc=-1;
        return true;
    }
    if ((op&0xff80ff00)==0xbe800400) {
        const UINT dst = (op>>16)&127, src = op&255;
        // The low SGPR of a table or direct heap denotes an opaque
        // binding, not an address that can be materialized as a DWORD.
        // A B64 save must retain that binding and its proven zero high
        // word even when both original SGPRs are subsequently reused.
        if (src<105 && ((graphicsStage && state.s[src]<=Table && state.s[src+1]==Zero) ||
            (!graphicsStage && (state.s[src]<=Table ||
             state.s[src]==ResourceHeap || state.s[src]==SamplerHeap)))) {
            if (((src|dst)&1) || dst>=105 || state.s[src+1]!=Zero ||
                state.pendingScalar[src] || state.pendingScalar[src+1] ||
                state.pendingScalar[dst] || state.pendingScalar[dst+1]) return false;
            RequireIdentity(src,2);
            state.s[dst]=state.s[src];
            state.SetConstant(dst+1,0);
            state.descriptorDefined[dst]=state.descriptorDefined[dst+1]=pc;
            body+=S(dst+1)+"="+S(src+1)+";\n";
            return true;
        }
        // An image descriptor may move by overlapping B64 pairs. Keep
        // each pair opaque until the entire destination is assembled
        // from one definition. The old selector and dimension fields
        // are captured at their actual MOV, before a later overwrite.
        if (!graphicsStage && src<105 && (state.s[src]==int(HeapTexture+src) ||
                                         state.s[src]==int(HeapTextureTail+src))) {
            const bool tail=state.s[src]==int(HeapTextureTail+src);
            if ((tail && src<4) || ((src|dst)&1) || dst>=105 || !loops.empty() || expandedWords ||
                state.pendingScalar[src] || state.pendingScalar[src+1] ||
                state.pendingScalar[dst] || state.pendingScalar[dst+1]) return false;
            const UINT from=(src&~3u)-(tail ? 4u : 0u), part=src-from;
            const auto issue=state.descriptorDefined[src];
            if (dst<part || ((dst-part)&3) || dst-part+8>106 || !issue || issue>(UINT_MAX>>7) ||
                state.descriptorDefined[src+1]!=issue || state.s[src+1]!=HeapWord(from,part+1,true))
                return false;
            const UINT base=dst-part, identity=(UINT(issue)<<7)|from;
            RequireIdentity(src,2);
            for (UINT k=0;k<2;++k) {
                if (part+k<4) {
                    const auto value=part+k ? S(src+k) : "heapOffset["+to_string(from/4)+"]";
                    body+=S(dst+k)+"="+value+";\n";
                }
                state.s[dst+k]=PartialImage-int(part+k);
                state.literals[dst+k]=identity;
                state.descriptorDefined[dst+k]=pc;
            }
            // A split, pending load or changed issue cannot complete a
            // partially copied tuple, even when both selectors coincide.
            for (UINT i=0;i<8;++i) {
                if (state.s[base+i]!=PartialImage-int(i) || state.literals[base+i]!=identity ||
                    state.descriptorDefined[base+i]<=blockStart || state.pendingScalar[base+i]) return true;
            }
            body+="heapOffset["+to_string(base/4)+"]="+S(base)+";\n";
            for (UINT i=0;i<8;++i) {
                state.s[base+i]=HeapWord(base,i,true);
                state.descriptorDefined[base+i]=pc;
            }
            return true;
        }
        // A static buffer descriptor can be relocated in two B64 moves.
        // Preserve its view and component identities, never scalarize a
        // guest address. Descriptor() still checks all four words at use.
        if (src<105 && !(src&1) && state.s[src]>=0 &&
            state.s[src]<HeapBuffer && UINT(state.s[src])/8<out.views.size()) {
            const int tag=state.s[src];
            const auto type=out.views[UINT(tag)/8].kind;
            if (IsBufferDescriptor(type)) {
                if (dst>=105 || (dst&1) || (tag%8!=0 && tag%8!=2) || state.s[src+1]!=tag+1 ||
                    state.pendingScalar[src] || state.pendingScalar[src+1] ||
                    state.pendingScalar[dst] || state.pendingScalar[dst+1]) return false;
                RequireIdentity(src,2);
                // A later branch join reads the selector at the relocated base.
                if (!(tag%8)) BufferSelector(dst,UINT(tag)/8);
                state.s[dst]=tag;
                state.s[dst+1]=tag+1;
                state.descriptorDefined[dst]=state.descriptorDefined[dst+1]=pc;
                return true;
            }
        }
        if (RootWordAt(src,0) || RootWordAt(src,2)) {
            if ((dst&1) || dst>=106 || state.pendingScalar[dst] || state.pendingScalar[dst+1] ||
                state.pendingScalar[src+1] || state.s[src+1]!=state.s[src]+1 ||
                state.s[src]/8!=state.s[src+1]/8) return false;
            RequireIdentity(src,2);
            const auto hi=state.s[src+1];
            state.s[dst]=state.s[src];
            state.s[dst+1]=hi;
            state.descriptorDefined[dst]=state.descriptorDefined[dst+1]=pc;
            return true;
        }
        // A root constant pair carries two ordinary host words. Read
        // returns each RootWord..RootSampler tag as its host DWORD, as
        // in the B32 move, so propagate both tags with the values.
        if (src<105 && !(src&1) && dst<106 && !(dst&1) &&
            state.s[src]>=RootWord && state.s[src]<RootSampler &&
            state.s[src+1]==state.s[src]+1 && state.s[src+1]<RootSampler &&
            !state.pendingScalar[dst] && !state.pendingScalar[dst+1]) {
            const auto lo=Read(src,0), hi=Read(src+1,0);
            if (!valid) return false;
            body+=S(dst)+"="+lo+";"+S(dst+1)+"="+hi+";\n";
            state.s[dst]=state.s[src];
            state.s[dst+1]=state.s[src+1];
            state.descriptorDefined[dst]=state.descriptorDefined[dst+1]=pc;
            return true;
        }
        // SGPR mask pairs and VCC can move without changing EXEC.
        if ((dst&1) || (dst>106 && dst!=126)) return false;
        // A wave64 SGPR save/restore can just copy two scalar words.
        // Converting those words to a ballot loses bits on a tail wave
        // and disagrees with a bypass edge retaining the numeric pair.
        // Preserve the separate handling of actual masks and addresses.
        const auto numeric=[](int tag) {
            return tag==Data || tag==Aligned16 || tag==BoundedOffset ||
                   tag==LoopInput || tag==Zero || tag==Immediate;
        };
        const bool numericPair=dst<106 && src<105 && !(src&1) &&
                               numeric(state.s[src]) && numeric(state.s[src+1]);
        if (waveSize==32 || numericPair) {
            if (dst<106 && (state.pendingScalar[dst] || state.pendingScalar[dst+1])) return false;
            std::string lo,hi;
            if (!ScalarPairWords(*this,src,lo,hi)) return false;
            if (dst<106) {
                body+="{uint2 pairWords=uint2("+lo+","+hi+");"+S(dst)+
                      "=pairWords.x;"+S(dst+1)+"=pairWords.y;}\n";
                state.s[dst]=state.s[dst+1]=Data;
            } else {
                const auto target=dst==126 ? std::string("active") : Mask(dst);
                body+=target+"=(("+lo+">>(lane&31u))&1u)!=0u;\n";
                if (dst==126) WriteExec();
                else DefinePredicate(dst);
            }
            return true;
        }
        const auto source=PredicateSource(src);
        if (!valid) return false;
        if (dst==126) {
            WriteExec(false,NonemptySource(src),src);
            body += "active="+source+";\n";
        } else {
            CopyPredicate(*this,dst,src);
            body += Mask(dst)+"="+source+";\n";
        }
        return true;
    }
    if ((op&0xff80ff00)==0xbe801b00 || (op&0xff80ff00)==0xbe801d00) {
        // S_BITSET{0,1}_B32 reads its original destination, masks the
        // bit index to five bits and preserves the prior SCC.
        const UINT dst=(op>>16)&127, src=op&255;
        if (dst>=106) return false;
        if ((op&0x400) && RootWordAt(dst,1)) {
            UINT index=0;
            if ((src<106 && state.pendingScalar[src]) ||
                !state.Constant(src,src==255 ? Next() : 0,index) || (index&31)!=16) return false;
            RequireIdentity(dst,1);
            if (src<106) RequireIdentity(src,1);
            ++state.s[dst];
            state.descriptorDefined[dst]=pc;
            return valid;
        }
        const auto before=Read(dst,0), bit=Read(src,src==255 ? Next() : 0);
        body+=S(dst)+"="+before+((op&0x400) ? "|" : "&~")+"(1u<<("+bit+"&31u));\n";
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
        const auto proof=NonemptySource(op&255);
        if (dst==126) WriteExec(false,proof);
        else DefinePredicate(dst,proof);
        body+="scc="+target+";\n";
        state.scc=true;
        state.uniformScc=false;
        state.knownScc=-1;
        return valid;
    }
    if (sop1==0xbe801c00 || sop1==0xbe801e00) {
        // S_BITSET{0,1}_B64 is the pair form of the B32 branch above:
        // snapshot both destination words and the bit index before
        // writing either word, mask the index to six bits, and
        // preserve the prior SCC. The B32 root-word tag transition
        // has no pair counterpart here, so such a destination fails
        // in Read or loses its tag as Data.
        const UINT dst=(op>>16)&127, src=op&255;
        if ((dst&1) || dst>=106 || state.pendingScalar[dst] || state.pendingScalar[dst+1]) return false;
        const auto beforeLo=Read(dst,0), beforeHi=Read(dst+1,0),
            bit=Read(src,src==255 ? Next() : 0);
        if (!valid) return false;
        // Both sides of HLSL select can execute. Keep the shift in
        // range even in the word which retains its original value.
        body+="{uint oldLo="+beforeLo+",oldHi="+beforeHi+",index=("+bit+")&63u,"
              "bitMask=1u<<(index&31u);";
        const std::string apply=sop1==0xbe801e00 ? "|bitMask" : "&~bitMask";
        body+=S(dst)+"=index<32u?oldLo"+apply+":oldLo;";
        body+=S(dst+1)+"=index>=32u?oldHi"+apply+":oldHi;}\n";
        state.s[dst]=state.s[dst+1]=Data;
        return true;
    }
    if (sop1==0xbe800500 || sop1==0xbe800600) {
        // S_CMOV keeps the old destination when SCC is clear and
        // picks the source when SCC is set, preserving SCC itself.
        // Snapshot the source and the old destination before any
        // word is written, so a source or destination alias reads
        // the pre-instruction value. Predicate destinations at
        // 106/126 stay rejected, as in the S_NOT pair forms.
        const UINT dst=(op>>16)&127, src=op&255;
        const bool wide=sop1==0xbe800600;
        if (wide ? ((dst&1) || dst>=106 || state.pendingScalar[dst] || state.pendingScalar[dst+1]) :
                   (dst>=106 || state.pendingScalar[dst])) return false;
        if (!UniformScc()) return false;
        if (!wide) {
            const auto word=ScalarWord(src,src==255 ? Next() : 0);
            const auto oldWord=ScalarWord(dst,0);
            if (!valid) return false;
            body+="{uint srcWord="+word+",oldWord="+oldWord+";"+S(dst)+"=scc?srcWord:oldWord;}\n";
            state.s[dst]=Data;
        } else {
            std::string srcLo,srcHi,oldLo,oldHi;
            if (!ScalarPairWords(*this,src,srcLo,srcHi) ||
                !ScalarPairWords(*this,dst,oldLo,oldHi) || !valid) return false;
            body+="{uint cmovSrcLo="+srcLo+",cmovSrcHi="+srcHi+",cmovOldLo="+oldLo+
                  ",cmovOldHi="+oldHi+";"+S(dst)+"=scc?cmovSrcLo:cmovOldLo;"+
                  S(dst+1)+"=scc?cmovSrcHi:cmovOldHi;}\n";
            state.s[dst]=state.s[dst+1]=Data;
        }
        return true;
    }
    if (sop1==0xbe802c00 || sop1==0xbe802d00) {
        // S_QUADMASK packs the four-bit groups of its mask source
        // into consecutive result bits and publishes result!=0 in
        // SCC. The B64 form packs both source words into the low
        // destination word and zeroes the high word. Unlike WQM
        // the destination is data, so it keeps the S_NOT_B64 pair
        // range, and the source uses the ballot-word helpers.
        const UINT dst=(op>>16)&127, src=op&255;
        const bool wide=sop1==0xbe802d00;
        if (wide ? ((dst&1) || dst>=106 || state.pendingScalar[dst] || state.pendingScalar[dst+1]) :
                   (dst>=106 || state.pendingScalar[dst])) return false;
        std::string lo,hi;
        if (!wide) {
            lo=ScalarWord(src,src==255 ? Next() : 0);
            if (!valid) return false;
        } else if (!ScalarPairWords(*this,src,lo,hi)) return false;
        std::string packed;
        for (UINT half=0;half<(wide ? 2u : 1u);++half) {
            const auto& word=half ? hi : lo;
            for (UINT bit=0;bit<8;++bit) {
                if (!packed.empty()) packed+="|";
                packed+="((("+word+">>"+Bits(bit*4)+")&15u)!=0u?"+
                    Bits(1u<<(half*8+bit))+":0u)";
            }
        }
        body+=S(dst)+"="+packed+";\n";
        if (wide) body+=S(dst+1)+"=0u;\n";
        body+="scc="+S(dst)+"!=0u;\n";
        state.s[dst]=Data;
        if (wide) state.s[dst+1]=Data;
        state.scc=state.uniformScc=true;
        state.knownScc=-1;
        return valid;
    }
    const UINT execOp=(op>>8)&255;
    if (op>>23==0x17d && ((execOp>=0x24 && execOp<=0x2b) ||
                         (execOp>=0x37 && execOp<=0x3a) ||
                         (execOp>=0x3c && execOp<=0x47))) {
        const bool single=execOp>=0x3c;
        const UINT dst=(op>>16)&127;
        // VCC_LO (wave32) or VCC (wave64) can receive the saved EXEC
        // even when it is also SRC0. A pending load still owns its SGPRs.
        if (single!=(waveSize==32) || dst>106 || (!single && (dst&1)) ||
            state.pendingScalar[dst] || (!single && state.pendingScalar[dst+1])) return false;
        const auto next="next"+LocalId();
        // As in LARP's mask combiner SRC0 is the left operand, old
        // EXEC the right. WREXEC publishes the new mask to both outputs.
        // Capture the result first since SRC0 can alias the destination.
        const auto input=PredicateSource(op&255);
        const UINT fn=single ? execOp-0x3c : execOp>=0x37 ? execOp-0x37+8 : execOp-0x24;
        std::string result;
        switch (fn) {
        case 0: result=input+"&&active"; break;
        case 1: result=input+"||active"; break;
        case 2: result=input+"!=active"; break;
        case 3: case 11: result=input+"&&!active"; break;
        case 4: result=input+"||!active"; break;
        case 5: result="!("+input+"&&active)"; break;
        case 6: result="!("+input+"||active)"; break;
        case 7: result=input+"==active"; break;
        case 8: case 10: result="!"+input+"&&active"; break;
        case 9: result="!"+input+"||active"; break;
        default: return false;
        }
        body+="bool "+next+"="+result+";"+Mask(dst)+"="+(fn>=10 ? next : "active")+
              ";active="+next+";scc=active;\n";
        // SRC0 may alias the saved mask. Preserve its interval before
        // DefinePredicate invalidates the old destination.
        CodeIndexRange::Bounds bounds;
        if (fn==0 && state.codeFacts && IsPredicate(op&255))
            bounds=state.codeFacts->range.Predicate(op&255);
        const auto oldExec=NonemptySource(126);
        State::Nonempty nextExec;
        if (fn==0 && FullBallot(*this,op&255))
            nextExec=oldExec;
        if (fn==1) nextExec=oldExec.Union(NonemptySource(op&255));
        if (fn==9) nextExec=oldExec;
        DefinePredicate(dst,fn<10 ? oldExec : nextExec);
        if (fn==0) SaveExecIndexBounds(dst);
        WriteExec(fn==0,nextExec);
        if (fn==1 && (op&255)==193 && out.hostGroup!=out.group && !graphicsStage) {
            if (state.tailMask==UINT_MAX) {
                state.tailMask=dst;
                state.tailDefined.reset();
            }
            state.tailFull=true;
        }
        if (fn==0 && state.codeFacts) {
            auto& range=state.codeFacts->range;
            range.inactive=range.scale;
            range.savedExec=dst;
            range.selected=bounds;
        }
        state.scc=true;
        state.uniformScc=false;
        state.knownScc=-1;
        return valid;
    }
    if ((op>>23)==0x160) {
        const UINT dst=(op>>16)&127;
        const auto bits=static_cast<UINT>(static_cast<int16_t>(op&65535));
        if (CanWriteVccWord(*this,dst)) {
            WriteVccWord(*this,dst,Bits(bits));
            return valid;
        }
        if (dst>=106 || state.pendingScalar[dst]) return false;
        state.SetConstant(dst,bits);
        body += S(dst)+"="+Bits(bits)+";\n";
        return true;
    }
    if ((op>>23)==0x16f || (op>>23)==0x170) {
        // ADDK and MULK read their destination before updating it. A VCC
        // half can carry an SMEM byte offset: collect the original ballot
        // across the complete guest wave, then replace only that half.
        const UINT reg=(op>>16)&127;
        const bool add=(op>>23)==0x16f;
        if (reg>=106 && (!CanWriteVccWord(*this,reg) || !IsPredicate(106))) return false;
        const auto operand=NumericWord(reg,0), value=Bits(static_cast<UINT>(static_cast<int16_t>(op)));
        if (!valid) return false;
        // Preserve the ordinary SGPR compiler input. Only the ballot
        // write requires a snapshot for multiplication.
        if (!add && reg<106) {
            body+=S(reg)+"="+operand+"*"+value+";\n";
            state.s[reg]=Data;
            return true;
        }
        const std::string result=add ? "sum" : "product";
        body+="{uint "+result+"="+operand+(add ? "+" : "*")+value+";";
        if (add) {
            body+="scc=((("+operand+"^sum)&("+value+"^sum))>>31)!=0;";
            state.scc=state.uniformScc=true;
            state.knownScc=-1;
        }
        if (reg>=106) WriteVccWord(*this,reg,result);
        else {
            body+=S(reg)+"="+result+";";
            state.s[reg]=Data;
        }
        body+="}\n";
        return valid;
    }
    if ((op&0xff80ff00)==0xbe800b00) {
        const UINT dst=(op>>16)&127, src=op&255;
        UINT word=0, reversed=0;
        if (dst>=106 || state.pendingScalar[dst] || (src<106 && state.pendingScalar[src])) return false;
        const UINT literal=src==255 ? Next() : 0;
        if (!state.Constant(src,literal,word)) {
            body+=S(dst)+"=reversebits("+Read(src,literal)+");\n";
            state.s[dst]=Data;
            return valid;
        }
        for (UINT bit=0;bit<32;++bit) reversed|=((word>>bit)&1u)<<(31-bit);
        state.SetConstant(dst,reversed);
        body+=S(dst)+"="+Bits(reversed)+";\n";
        return valid;
    }
    if (sop1==0xbe800c00) {
        // S_BREV_B64 exchanges the halves of the S_BREV_B32 reversal
        // and, like the B32 form, leaves SCC unchanged. Snapshot both
        // source halves before either destination word is written.
        const UINT dst=(op>>16)&127, src=op&255;
        if ((dst&1) || dst>=106 || state.pendingScalar[dst] || state.pendingScalar[dst+1] ||
            (src<106 && state.pendingScalar[src]) || (src<105 && state.pendingScalar[src+1])) return false;
        std::string lo,hi;
        if (!ScalarPairWords(*this,src,lo,hi) || !valid) return false;
        body+="{uint srcLo="+lo+",srcHi="+hi+";"+S(dst)+"=reversebits(srcHi);"+
              S(dst+1)+"=reversebits(srcLo);}\n";
        state.s[dst]=state.s[dst+1]=Data;
        return true;
    }
    if (sop1==0xbe801900 || sop1==0xbe801a00 || sop1==0xbe803400) {
        // S_SEXT_I32_I8/I16 sign-extends the low byte or word and leaves
        // SCC unchanged. S_ABS_I32 negates a negative input in two's
        // complement arithmetic and publishes result!=0 in SCC.
        const UINT dst=(op>>16)&127, src=op&255;
        if (dst>=106) return false;
        const UINT literal=src==255 ? Next() : 0;
        const auto word=ScalarWord(src,literal);
        if (!valid) return false;
        UINT bits=0;
        const bool known=state.Constant(src,literal,bits);
        if (sop1==0xbe803400) {
            body+="{uint v=("+word+");"+S(dst)+"=(v&"+Bits(0x80000000u)+
                  ")!=0u?0u-v:v;scc="+S(dst)+"!=0u;}\n";
            if (known) {
                const UINT result=(bits&0x80000000u) ? 0u-bits : bits;
                state.SetConstant(dst,result);
                state.knownScc=int(result!=0);
            } else {
                state.s[dst]=Data;
                state.knownScc=-1;
            }
            state.scc=state.uniformScc=true;
        } else {
            const UINT width=sop1==0xbe801900 ? 8u : 16u, shift=32-width;
            body+=S(dst)+"=asuint(asint(("+word+")<<"+to_string(shift)+"u)>>"+to_string(shift)+");\n";
            if (known) {
                UINT result=bits&((1u<<width)-1u);
                if (result&(1u<<(width-1))) result|=~0u<<width;
                state.SetConstant(dst,result);
            } else state.s[dst]=Data;
        }
        return valid;
    }
    if ((op&0xff80ff00)==0xbe800300) {
        const UINT dst = (op>>16)&127, src = op&255;
        if (dst<106 && state.pendingScalar[dst]) return false;
        if (waveSize==32 && (src==126 || IsPredicate(src) || dst==106 || dst==126)) {
            if (dst>106 && dst!=126) return false;
            UINT bits=0;
            const bool immediate=src==255 || native_shader::InlineBits(src,bits);
            if (src==255) bits=Next();
            const auto value=immediate ? "(("+Bits(bits)+">>(lane&31u))&1u)!=0u" : PredicateSource(src);
            if (!valid) return false;
            if (dst==126) {
                WriteExec(false,NonemptySource(src),src);
                body+="active="+value+";\n";
            } else {
                CopyPredicate(*this,dst,src);
                body+=Mask(dst)+"="+value+";\n";
            }
            return true;
        }
        if (dst==124) {
            // Snapshot the source now. A later SGPR overwrite must not
            // redirect a relative VGPR read using this M0 definition.
            const UINT literal=src==255 ? Next() : 0;
            const auto value=Read(src,literal);
            UINT bits=0;
            if (state.Constant(src,literal,bits)) state.m0=bits;
            else state.m0.reset();
            state.hasM0=true;
            body+="m0="+value+";\n";
            return valid;
        }
        if (dst==126 || dst==127) {
            // Scalar MOV to one half of EXEC leaves the other half intact.
            if (waveSize!=64) return false;
            const auto bits=Read(src,src==255 ? Next() : 0);
            body+="if((lane&32u)=="+Bits((dst-126)*32)+")active=(("+bits+">>(lane&31u))&1u)!=0;\n";
            WriteExec();
            return valid;
        }
        if (dst==125) {
            // The gfx10 null destination discards the value, including
            // any trailing literal. It is distinct from M0 (124).
            Read(src,src==255 ? Next() : 0);
            return valid;
        }
        if (dst>=106) return false;
        if (RootWordAt(src,0) || RootWordAt(src,1) || RootWordAt(src,2)) {
            RequireIdentity(src,1);
            state.s[dst]=state.s[src];
            state.descriptorDefined[dst]=pc;
        } else if (src<106 && (state.s[src]<=Table || state.s[src]==ResourceHeap ||
                              state.s[src]==SamplerHeap)) {
            // A component of an incomplete image must not transfer as
            // a pointer or retain an unrelated destination's issue tag.
            if (state.pendingScalar[src]) return false;
            RequireIdentity(src,1);
            state.s[dst]=state.s[src];
            state.descriptorDefined[dst]=pc;
        } else if (src<106 && state.s[src]>=PayloadHigh && state.s[src]<=PixelParameter)
            state.s[dst]=state.s[src];
        else {
            UINT bits = src==255 ? Next() : 0;
            // S_MOV_B32 can copy one word of a ballot, including the
            // surviving half after its peer was overwritten.
            const auto word=NumericWord(src,bits);
            if (state.Constant(src,bits,bits)) state.SetConstant(dst,bits);
            else if (src<106 && (state.s[src]==Aligned16 ||
                     (state.s[src]>=RootWord && state.s[src]<RootSampler)))
                state.s[dst]=state.s[src];
            else state.s[dst]=Data;
            body += S(dst)+"="+word+";\n";
        }
        return valid;
    }
    if ((op>>16)==0xbf12 || (op>>16)==0xbf13) {
        // S_CMP_EQ/LG_U64 compare both DWORDs and publish one SCC.
        // A shared SOPC literal occupies one instruction word even when
        // both operands use it. Never request a pixel wave ballot for
        // EXEC or a predicate: the host may group different guest lanes.
        const UINT a=op&255, b=(op>>8)&255;
        const auto pair=[&](UINT src,std::string& lo,std::string& hi) {
            if (graphicsStage && (src==126 || IsPredicate(src) ||
                (src<105 && IsPredicate(src+1)))) return false;
            return ScalarPairWords(*this,src,lo,hi);
        };
        std::string al,ah,bl,bh;
        if (!pair(a,al,ah)) return false;
        if (a==b) { bl=al; bh=ah; }
        else if (!pair(b,bl,bh)) return false;
        const bool unequal=(op>>16)==0xbf13;
        body+=std::string("scc=")+(unequal ? "!" : "")+
              "(("+al+")==("+bl+")&&("+ah+")==("+bh+"));\n";
        state.scc=state.uniformScc=true;
        state.knownScc=a==b ? int(!unequal) : -1;
        return valid;
    }
    const bool cmpk=(op>>23)>=0x163 && (op>>23)<=0x16e;
    if (cmpk || ((op>>16)>=0xbf00 && (op>>16)<=0xbf0b)) {
        // SOPK embeds the second operand, sign extended only for I32.
        // SOPC and SOPK share the same relations and SCC propagation.
        const UINT kind=cmpk ? (op>>23)-0x163 : (op>>16)-0xbf00;
        const bool signedCompare=kind<6;
        const UINT a=cmpk ? (op>>16)&127 : op&255, b=cmpk ? 255 : (op>>8)&255;
        if (cmpk && a>=106) return false;
        const UINT literal=cmpk ? (signedCompare ? static_cast<UINT>(static_cast<int16_t>(op)) : op&65535)
                                : (a==255 || b==255 ? Next() : 0);
        // The zero-edge proof originates in a full-width comparison:
        // all bits of VCC are clear on the edge missing the word.
        // Thus any set lane proves the incoming numeric definition.
        // Do not expose this SCC to a scalar branch or arithmetic.
        const auto guardedWord=[&](UINT src) {
            return !graphicsStage && src<106 && state.s[src]==Unknown && state.vccSubset &&
                   state.whenVccFull[src] && !state.pendingScalar[src];
        };
        const bool matched=guardedWord(a) || guardedWord(b);
        const auto operand=[&](UINT src) {
            const auto word=guardedWord(src) ? S(src) : NumericWord(src,literal);
            return signedCompare ? "asint("+word+")" : word;
        };
        constexpr const char* tests[]{"==","!=",">",">=","<","<="};
        // Ballots may require a group rendezvous. Emit those before
        // guarding the comparison of a conditionally available word.
        const auto left=operand(a), right=operand(b);
        if (matched) body+="if(mask[106])";
        body+="scc="+left+tests[kind%6]+right+";\n";
        state.matchedScc=matched;
        state.scc=state.uniformScc=!matched;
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
    // A wave exchange can use dormant registers, but cannot publish
    // extra writes. Reject memory until every predecessor restored EXEC.
    if (state.tailMask!=UINT_MAX &&
        ((op>>26)==0x36 || (op>>26)==0x37 || (op>>26)==0x38 ||
         (op>>26)==0x3a || (op>>26)==0x3c)) return false;
    if (op>>26==0x38 || op>>26==0x3a) return Buffer(op);
    if (op>>16==0xd8d4 || op>>16==0xdacc) return Swizzle(op);
    if (op>>26==0x36) return LocalMemory(op);
    if (op>>26==0x37) return GlobalCodeLoad(op);
    if (op>>26==0x3c) return Image(op);
    if (op>>26==0x35 || op>>26==0x33 || !(op>>31)) return Vector(op);
    return false;
}

} // namespace pc_compat::compute_detail::rdna
