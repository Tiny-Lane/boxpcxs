#include "native_emitter.h"

namespace pc_compat::compute_detail::rdna {

void Emitter::BufferSelector(UINT dst, UINT index)
{
    if (graphicsStage) return;
    const auto type=out.views[index].kind;
    if (type==Kind::BufferUav) body+=S(dst)+"="+Bits(index)+";\n";
    else if (type==Kind::UintUav) typedUses.push_back({body.size(),body.size(),index,0,dst});
}

bool Emitter::Descriptor(UINT first, UINT count, Kind expected, UINT& index, bool fixedScalar)
{
    if (first+count>106 || state.s[first]<0 || state.s[first]%8) return false;
    for (UINT i=0;i<count;++i) if (state.pendingScalar[first+i]) return false;
    index = static_cast<UINT>(state.s[first])/8;
    if (index>=out.views.size()) return false;
    if (expected==Kind::RootSrv) {
        // GFX10 RAW SRV: same VA pair, byte stride, unbounded NUM_RECORDS
        // and RAW format/control bits. Never infer a VA from numeric data.
        UINT records=0, control=0;
        if (count!=4 || state.s[first+1]!=state.s[first]+2 ||
            !state.Constant(first+2,0,records) || records!=UINT_MAX ||
            !state.Constant(first+3,0,control) || control!=0x11014facu) return false;
    } else for (UINT i=1; i<count; ++i)
        if (state.s[first+i] != state.s[first]+static_cast<int>(i)) return false;
    if (!UseView(index,expected)) return false;
    if (graphicsStage && expected==Kind::Structured)
        (fixedScalar ? fixedScalarReads : otherBufferReads).set(index);
    RequireIdentity(first,count);
    return true;
}

bool Emitter::UseView(UINT& index, Kind expected)
{
    // PSV records the element width but not the component type. Choose
    // the host handle from the consuming operation, as in LARP buffer().
    // A descriptor born as DwordSrv specializes on its first access. When
    // the same slot is later consumed the opposite way, append one twin
    // entry with the other kind (Structured is the RAW SRV, UintSrv the
    // typed SRV) sharing table and ordinal; index then names the twin so
    // declarations and bodies route by kind. PSV-definite kinds never
    // gain a twin, and no second twin is created.
    if (index>=out.views.size()) return false;
    if (out.views[index].kind==Kind::DwordSrv &&
        (expected==Kind::Structured || expected==Kind::UintSrv)) {
        out.views[index].kind=expected;
        dwordSrv.set(index);
    }
    if (out.views[index].kind!=expected) {
        const bool twin=dwordSrv[index] &&
            ((out.views[index].kind==Kind::Structured && expected==Kind::UintSrv) ||
             (out.views[index].kind==Kind::UintSrv && expected==Kind::Structured));
        if (!twin) return false;
        const auto table=out.views[index].table;
        const auto ordinal=out.views[index].ordinal;
        UINT found=UINT_MAX;
        for (UINT i=0;i<out.views.size();++i)
            if (out.views[i].kind==expected && out.views[i].table==table &&
                out.views[i].ordinal==ordinal) found=i;
        if (found==UINT_MAX) {
            if (out.views.size()>=ImageProgram::maxViews) return false;
            View view=out.views[index];
            view.kind=expected;
            view.bytes=0;
            view.variableAddress=false;
            view.floatChannels=0;
            view.alternateUav=false;
            out.views.push_back(view);
            found=static_cast<UINT>(out.views.size()-1);
        }
        index=found;
    }
    auto& view=out.views[index];
    // A read, atomic, indexed buffer store or packed image store clears
    // eligibility permanently, including when it follows an earlier store.
    if (!accessed[index] && (view.kind==Kind::UintUav || view.kind==Kind::Surface))
        view.alternateUav=true;
    accessed.set(index);
    return true;
}

// A pair of adjacent four-DWORD loads must not become a synthetic
// eight-DWORD image. Keep a distinct tag on its upper half.
int Emitter::HeapWord(UINT first, UINT component, bool texture)
{
    const int tag=texture ? (component<4 ? HeapTexture : HeapTextureTail) : HeapBuffer;
    return tag+static_cast<int>(first+component);
}

// SMEM ignores EXEC. VMEM snapshots the address pair for participating
// lanes only. Neither operation can publish a partial tuple on a fault.
static bool LoadGuestWords(Emitter& e, bool scalar, UINT dst, UINT width, UINT addr,
                           const std::string& extra, int displacement)
{
    if (e.pc<2 || (displacement&3) || !e.GuestMemory()) return false;
    for (UINT i=0;i<width;++i)
        if (scalar ? e.state.pendingScalar[dst+i] : e.state.PendingVector(dst+i)) return false;
    const auto lo=e.Read(addr,0), hi=e.Read(addr+1,0);
    if (!e.valid) return false;
    e.body+=scalar ? "{\n" : "[branch]if(active){\n";
    e.body+="uint2 va=guestAdd(uint2("+lo+","+hi+"),"+extra+","+to_string(displacement)+");\n";
    std::string check;
    for (UINT i=0;i<width;i+=4) {
        const auto words="words"+to_string(i/4);
        e.body+="uint4 "+words+";\n";
        if (i) check+="&&";
        check+="guestLoad(guestAdd(va,"+e.Bits(4*i)+",0),"+
            e.Bits((std::min)(width-i,4u))+","+words+")";
    }
    e.body+="[branch]if("+check+"){\n";
    if (scalar) {
        for (UINT i=0;i<width;++i) {
            e.body+=e.S(dst+i)+"=words"+to_string(i/4)+"["+to_string(i%4)+"];\n";
            e.state.s[dst+i]=Data;
            e.state.pendingScalar.set(dst+i);
        }
    } else e.PublishLoad(dst,width,width==1 ? "words0.x" : "words0");
    e.body+="}else{uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"
        "0xf6000000u|(va.x&0xffffffu),prev);jump=~0u;}}\n";
    e.earlyExit=true;
    e.EndBlock();
    return e.valid;
}

bool Emitter::ScalarLoad(UINT op)
{
    const UINT arg = Next(), kind = (op>>18)&255, dst = (op>>6)&127, base = (op&63)*2;
    if ((op&0x3e000) || (arg&0x1e00003) || base+1>=106) return false;
    const UINT scalar = arg>>25;
    // SMEM adds a signed 21-bit displacement to the original SGPR.
    // Resolve constant descriptor offsets before matching physical slots.
    UINT offset = ((arg & 0x1fffff)^0x100000u)-0x100000u;
    UINT addend = 0;
    if (scalar<106 && state.pendingScalar[scalar]) return false;
    const bool fixed = scalar==125 || (scalar<106 && state.Constant(scalar,0,addend));
    // A graphics VCC word carries a numeric host SGPR once its ballot
    // is defined and waited, so it may serve as a dynamic SMEM offset
    // exactly like a Data word below 106.
    const bool dynamic = GraphicsVccWord(scalar) || (scalar<106 && (state.s[scalar]==Data || state.s[scalar]==BoundedOffset ||
        state.s[scalar]==Aligned16 ||
        state.s[scalar]==LoopInput ||
        (graphicsStage && state.s[scalar]>=RootWord && state.s[scalar]<RootSamplerOffset)));
    if (fixed) offset+=addend;
    if (offset%4) return false;
    const bool indexedCode=graphicsStage && state.s[base]==IndexedCodeLow;
    const bool checkedCode=!vertexFaultExit.empty() && state.s[base]==CheckedCodeLow &&
                           state.s[base+1]==CheckedCodeHigh;
    if (kind<=4 && (checkedCode || ((state.s[base]==CodeLow || indexedCode) && state.s[base+1]==CodeHigh))) {
        const UINT width=1u<<kind;
        if (!fixed || !schedule.tableStart || dst+width>106 ||
            dst%(std::min)(width,4u) || state.pendingScalar[base] || state.pendingScalar[base+1])
            return false;
        for (UINT i=0;i<width;++i) if (state.pendingScalar[dst+i]) return false;
        const auto first=schedule.tableStart, count=program.code.size()/4-first;
        if (!count || count>4096) return false;
        if (checkedCode) {
            // Only full EXEC can report a scalar fault using the
            // invocation-local exit. Validate the entire byte span
            // before reading anything, including an aliased destination.
            UINT words=0;
            if (masked || offset || pc>=0x1000000u ||
                state.descriptorDefined[base]+1!=state.descriptorDefined[base+1] ||
                !ReadPod(program.code,(first-1)*4,words) || words<width || words>count) return false;
            const auto low=S(base);
            CheckVertexRead(S(base+1)+"!=0u||("+low+"&3u)!=0u||"+low+"<"+Bits(UINT(first*4))+
                            "||"+low+">"+Bits(UINT((first+words-width)*4)),Bits(0xf8000000u|UINT(pc-2)));
        } else if (graphicsStage) {
            // Graphics has no recovery path for a malformed code pointer.
            // Prove the complete read is in the counted data, including
            // its final DWORD. Neither padding nor the terminator is data.
            UINT words=0;
            const UINT low=CodeWord(base), address=low+offset;
            if (CodeWord(base+1)!=0 || low==UINT_MAX || address%4 || (indexedCode && address<low) ||
                !ReadPod(program.code,(first-1)*4,words) || address/4<first ||
                address/4-first+width>words) return false;
        }
        RequireIdentity(base,2);
        // S_LOAD_DWORD[X2/X4/X8/X16] can overwrite its own address.
        // Snapshot the original code-relative byte offset once. As in
        // LARP code_smem/code_dword, each component clamps separately
        // after adding its own displacement in 32-bit byte arithmetic.
        readsCode=true;
        const auto pointer=indexedCode || checkedCode ? S(base) : Read(base,0);
        body+="{uint rel="+pointer+"+"+Bits(offset)+"-"+Bits(UINT(first*4))+";\n";
        for (UINT i=0;i<width;++i) {
            body+=S(dst+i)+"=codeWords[min((rel+"+Bits(4*i)+")>>2,"+Bits(UINT(count-1))+")];\n";
            state.s[dst+i]=Data;
            state.pendingScalar.set(dst+i);
        }
        body+="}\n";
        return valid;
    }
    // Keep descriptor, table and GETPC operands on their own paths.
    // A numeric pair can address registered pages only in a program
    // with a live title VA. Allocate the page directory only on use.
    if (kind<=4 && (out.guestMemory || out.directBufferAddress) &&
        state.s[base]==Data && (state.s[base+1]==Data || state.s[base+1]==Zero ||
                               state.s[base+1]==Immediate)) {
        const UINT width=1u<<kind;
        if (dst+width>106 || dst%(std::min)(width,4u) || (!dynamic && !fixed)) return false;
        const int displacement=int((arg&0x1fffffu)^0x100000u)-0x100000;
        return LoadGuestWords(*this,true,dst,width,base,scalar==125 ? "0u" : Read(scalar,0),displacement);
    }
    if (kind == 2 || kind == 3) {
        if (state.s[base]==SamplerHeap) {
            // Sampler heap slots are 16 bytes. The four SGPR tags identify
            // a live descriptor, never the bit pattern of a static sampler.
            const bool indexed=pixelShader && scalar<106 && !offset &&
                state.s[scalar]>=RootSamplerOffset && state.s[scalar]<RootSampler;
            // Only a proven sampler stride may become a dynamic PS
            // selector. A malformed root-word scale remains unsupported.
            const bool indirect=dynamic && !fixed && (!graphicsStage ||
                (pixelShader && state.s[scalar]==Aligned16));
            if (kind!=2 || (dst&3) || dst+4>106 || (!fixed && !indexed && !indirect) || offset%16 ||
                (!indirect && offset/16>=D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE) ||
                state.s[base+1]!=Zero || state.pendingScalar[base] || state.pendingScalar[base+1])
                return false;
            RequireIdentity(base,2);
            const int first=indirect ? DynamicSampler :
                            indexed ? RootSampler+4*(state.s[scalar]-RootSamplerOffset) :
                                      HeapSampler+int(offset/4);
            // Keep the executed edge's slot for a later sampler join.
            // Descriptor tags prevent this selector from becoming scalar data.
            if (indirect) {
                // Snapshot before writing the destination (which can
                // overlap the source). Keep the low alignment bits.
                body+=S(dst)+"="+Read(scalar,0)+"+"+Bits(offset)+";\n";
                if (!valid) return false;
            } else if (!indexed) body+=S(dst)+"="+Bits(offset/16)+";\n";
            for (UINT i=0;i<4;++i) {
                state.s[dst+i]=first+int(i);
                state.descriptorDefined[dst+i]=pc;
                state.pendingScalar.set(dst+i);
            }
            return true;
        }
        if (state.s[base]==ResourceHeap) {
            const UINT width=1u<<kind;
            if (state.s[base+1]!=Zero || dst+width>106 || (dst&3) ||
                state.pendingScalar[base] || state.pendingScalar[base+1] ||
                !dynamic || offset%32) return false;
            // Snapshot the byte offset at SMEM issue. The offset SGPR
            // may be overwritten by this very descriptor load.
            RequireIdentity(base,2);
            body+="heapOffset["+to_string(dst/4)+"]="+Read(scalar,0)+"+"+Bits(offset)+";\n";
            const bool texture=width==8;
            if (texture) {
                out.directTextureRead=true;
                const auto dims="dims"+CycleId();
                // GFX10 splits width-1 over two DWORDs. The host SRV
                // already starts at its first visible mip (base=0).
                body+="uint4 "+dims+"=measureImage(heapOffset["+to_string(dst/4)+"],0u,0u);\n"+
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
        if (type==Kind::None || type==Kind::RootSrv) return false;
        if (width != (IsBufferDescriptor(type) ? 4u : 8u)) return false;
        // Track the physical load across every branch, including descriptors
        // overwritten before UseView or replaced by a specialized twin.
        out.tableLoads.set(index);
        // Preserve the selected compact view along the executed edge.
        // The descriptor tag still prevents scalar reads of guest VA
        // fields. DXC can discard the selector when there is no join.
        if (width==8) body+=S(dst)+"="+Bits(index)+";\n";
        else BufferSelector(dst,index);
        for (UINT i=0; i<width; ++i) {
            state.s[dst+i]=static_cast<int>(8*index+i);
            state.descriptorDefined[dst+i]=pc;
        }
        for (UINT i=0; i<width; ++i) state.pendingScalar.set(dst+i);
        return true;
    }
    UINT index = 0;
    if (kind<8 || kind>12) return false;
    const UINT width = 1u<<(kind-8);
    // A complete VCC result is a predicate across the guest wave,
    // never s[106] in the 106-word ordinary SGPR file. Partial waves
    // cannot recover the absent lanes' bits on a later scalar read.
    const bool toVcc=dst==106 && !graphicsStage && threads && waveSize &&
                     !(threads%waveSize) && width==waveSize/32;
    if (dst+width>106 && !toVcc) return false;
    // An incomplete final wave cannot reconstruct absent high bits. Take
    // the ballot before marking any overlapping destination pending.
    const bool vccOffset=(scalar==106 || (scalar==107 && waveSize==64)) && !graphicsStage &&
                         threads && waveSize && !(threads%waveSize) && IsPredicate(106);
    // Numeric graphics VCC words already contain a full scalar byte
    // offset. Never let a predicate or pending half enter this path.
    if (!fixed && !dynamic && !vccOffset && !GraphicsVccWord(scalar)) return false;
    const auto scalarAddress=fixed ? std::string{} : vccOffset ? ScalarWord(scalar) : Read(scalar,0);
    if (!valid) return false;
    if (state.s[base]==HeapWord(base,0,false)) {
        if (toVcc || !DirectDescriptor(base)) return false;
        // Like LARP smem(), a heap-selected SRV has a byte address, even
        // when the live resource has a structure stride. The descriptor
        // and SOFFSET may both alias the destination. Capture them first.
        const auto address=fixed ? Bits(offset) : "(("+scalarAddress+"+"+Bits(offset)+")&~3u)";
        body+="{uint o=heapOffset["+to_string(base/4)+"],a="+address+",slot=o>>5;\n";
        for (UINT i=0;i<width;++i) {
            body+=S(dst+i)+"=0u;";
            state.s[dst+i]=Data;
            state.pendingScalar.set(dst+i);
        }
        body+="[branch]if(isRawBuffer(o)){ByteAddressBuffer raw=ResourceDescriptorHeap["
              "NonUniformResourceIndex(slot)];uint n;raw.GetDimensions(n);\n";
        // GFX10 returns zero independently for each out-of-bounds DWORD.
        for (UINT i=0;i<width;++i)
            body+="if(a<n&&n-a>="+Bits(4*(i+1))+")"+S(dst+i)+"=raw.Load(a+"+Bits(4*i)+");\n";
        body+="}}\n";
        return valid;
    }
    const bool root=Descriptor(base,4,Kind::RootSrv,index);
    const bool structured = root || Descriptor(base,4,Kind::Structured,index,fixed);
    if (!structured && !Descriptor(base,4,Kind::Constants,index)) return false;
    if (fixed && offset>(structured ? UINT_MAX : 65536u)-width*4) return false;
    auto& end = out.views[index].bytes;
    std::string ballot;
    if (toVcc) {
        DefinePredicate(106);
        if (!valid) return false;
        ballot="loadedMask"+CycleId();
        body+="uint "+ballot+"["+to_string(width)+"];\n";
    }
    for (UINT i=0; i<width; ++i) state.pendingScalar.set(dst+i);
    std::string address;
    if (fixed) end = (std::max)(end, offset+width*4);
    else {
        // Capture before writing any destination, including a SOFFSET
        // which aliases the low word of this load. SMEM ignores bits 0:1.
        address="base"+CycleId();
        if (root) out.views[index].variableAddress=true;
        body+="uint "+address+"=("+scalarAddress+"+"+Bits(offset)+")&~3u;\n";
    }
    const auto resource="r"+to_string(index);
    for (UINT i=0; i<width; ++i) {
        if (!toVcc) state.s[dst+i]=Data;
        const auto target=toVcc ? ballot+"["+to_string(i)+"]" : S(dst+i);
        auto byte = fixed ? Bits(offset+i*4) : "("+address+"+"+Bits(i*4)+")";
        if (root && !graphicsStage) byte="rootBias"+to_string(out.views[index].table)+"+"+byte;
        if (!fixed && root) {
            const auto n="rootBytes"+to_string(out.views[index].table), size=Bits(4+i*4);
            body+="[branch]if("+n+">="+size+"&&"+address+"<="+n+"-"+size+")"+
                  target+"="+resource+".Load("+byte+");else "+target+"=0u;\n";
            continue;
        }
        body += target+"=";
        if (!fixed) body += address+"<="+Bits((structured ? UINT_MAX-3 : 65532)-i*4)+"?";
        if (structured) body += resource+".Load("+byte+")";
        else if (fixed && body.size() >= kMaxNativeSourceBytes - kMaxNativeSourceBytes / 8) {
            // Near the source ceiling, fold constant byte addressing here
            // instead of repeating both shifts for every loaded DWORD.
            // Keep the compiler inputs of ordinary programs stable. The
            // full width and byte extent were validated before this loop.
            const UINT word = offset / 4 + i;
            body += resource + ".words[" + to_string(word / 4) + "]." + "xyzw"[word % 4];
        }
        else body += resource+".words["+byte+">>4][("+byte+">>2)&3u]";
        body+=fixed ? ";\n" : ":0u;\n";
    }
    if (toVcc) {
        // SMEM ignores EXEC. Publish the bit of each lane, including
        // inactive lanes, before a later scalar ballot reconstructs it.
        body+=Mask(106)+"=(("+ballot+(width==1 ? "[0]" : "[(lane>>5)&1u]")+
              ">>(lane&31u))&1u)!=0u;\n";
    }
    return true;
}

// GLOBAL_LOAD_{U/S}{BYTE/SHORT} and GLOBAL_LOAD_DWORD[X2/X3/X4]
// with a VGPR pair and no scalar base.
// Only an address derived from GETPC can name this array. Do not treat
// guest VA loads, the end marker or alignment padding as table data.
bool Emitter::GlobalCodeLoad(UINT op)
{
    const auto& codeFacts=state.codeFacts;
    const UINT arg=Next(),addr=arg&255,dst=arg>>24;
    constexpr UINT widths[]{1,2,4,3};
    const UINT kind=(op>>18)&7;
    const bool narrow=kind<4;
    const UINT width=narrow ? 1 : widths[kind-4];
    const UINT bytes=narrow ? (kind<2 ? 1u : 2u) : 4*width;
    const UINT alignment=narrow ? bytes : 4u;
    const int displacement=int((op&4095)^2048)-2048;
    if ((op&~0x001c0fffu)!=0xdc208000 ||
        (arg&0x00ffff00)!=0x007d0000 || addr==255 || dst+width>256) return false;
    if (!narrow && (out.guestMemory || out.directBufferAddress)) {
        // Programs may use GETPC literals as well as scene addresses.
        // A shifted numeric pair can be a packed VA. Require the high
        // and low words from the same shift, including through MOV and
        // carry-free field selection. Never send an incomplete pair, a
        // known-zero high word or a failed GETPC proof to guest pages.
        const auto numeric=[](const CodeFacts::VectorWord& v) {
            return !v.lostPair && v.base==UINT_MAX && !v.address && v.checkedBase==UINT_MAX;
        };
        if (!schedule.tableStart)
            return LoadGuestWords(*this,false,dst,width,256+addr,"0u",displacement);
        if (codeFacts) {
            const auto& lo=codeFacts->v[addr];
            const auto& hi=codeFacts->v[addr+1];
            if (numeric(lo) && numeric(hi) && lo.offset>=0 && hi.offset==-lo.offset && hi.Upper())
                return LoadGuestWords(*this,false,dst,width,256+addr,"0u",displacement);
        }
    }
    if (!codeFacts || !schedule.tableStart) return false;
    const auto lo=codeFacts->v[addr],hi=codeFacts->v[addr+1];
    const auto first=schedule.tableStart;
    UINT words=0;
    if (!ReadPod(program.code,(first-1)*4,words) || words>4096 ||
        words<width || first+words>program.code.size()/4) return false;
    const bool dynamic=lo.base==UINT_MAX;
    const auto bias=int64_t{lo.base}+displacement-static_cast<int64_t>(first*4);
    if (dynamic) {
        // A data-dependent offset (e.g. read through LDS) can carry
        // into the high word. Require a complete ADD_CO/ADDC chain
        // rooted inside the counted table, not merely two VGPRs.
        if ((graphicsStage ? vertexFaultExit.empty() : (!program.resources || out.directRegister!=UINT_MAX)) ||
            narrow || displacement || pc>=0x1000000u ||
            lo.address<=0 || hi.address!=-lo.address || hi.checkedBase!=0 ||
            lo.checkedBase==UINT_MAX || (lo.checkedBase&3) ||
            lo.checkedBase<first*4 || lo.checkedBase>(first+words)*4-bytes) return false;
    } else if (hi.base!=UINT_MAX || hi.bits || bias<0 || ((bias|lo.bits)&(alignment-1)) ||
               bias+lo.Upper()+bytes>int64_t{words}*4) return false;
    for (UINT i=0;i<width;++i) if (state.PendingVector(dst+i)) return false;
    const auto low=Read(256+addr,0);
    const auto high=Read(257+addr,0);
    if (!valid) return false;
    // Snapshot both the address and all return words before publishing a
    // destination that may overlap the address pair. One load ages vmcnt once.
    readsCode=true;
    const auto name="codeLoad"+CycleId();
    const auto type=width==1 ? std::string("uint") : "uint"+to_string(width);
    if (dynamic) {
        const auto check="("+high+"!=0u||("+low+"&3u)!=0u||"+low+"<"+
            Bits(UINT(first*4))+"||"+low+">"+Bits(UINT((first+words)*4-bytes))+")";
        if (graphicsStage) {
            // VS has no workgroup rendezvous. Reject the offending
            // invocation before evaluating any codeWords expression.
            CheckVertexRead(check,Bits(0xf8000000u|UINT(pc-2)));
        } else {
            // Vote outside the jump guard so both halves of a Wave64
            // rendezvous. Park the entire faulting wave before any table
            // access or VGPR publication. Other waves still reach barriers.
            EndBlock();
            out.registerFaults=earlyExit=reduces=true;
            const auto bad=name+"Fault";
            body+="bool "+bad+"=anyLane(select(jump<="+Bits(UINT(pc-2))+
                  ",active&&"+check+",false),lane);\n";
            BeginBlock(pc-2);
            body+="[branch]if("+bad+"){uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"+
                  Bits(0xf8000000u|UINT(pc-2))+",prev);jump=~0u;}else{\n";
        }
    }
    // The proof applies to active lanes. Inactive address VGPRs may
    // retain arbitrary older values, so guard the table access itself.
    if (masked) body+="if(active){\n";
    const auto relative="("+low+"-"+Bits(UINT(first*4)-UINT(displacement))+")";
    if (narrow) {
        // The alignment proof keeps the little-endian field inside a
        // single DWORD. Extend after moving its sign bit into bit 31.
        const auto shift=Bits(32-bytes*8);
        body+="uint "+name+"Offset="+relative+";uint "+name+"=codeWords["+
              name+"Offset>>2]>>(("+name+"Offset&3u)*8u);";
        if (kind&1) body+=name+"=asuint(asint("+name+"<<"+shift+")>>"+shift+");\n";
        else body+=name+"&="+Bits((1u<<(bytes*8))-1)+";\n";
    } else {
        body+="uint "+name+"Index="+relative+">>2;"+type+" "+name+"="+type+"(";
        for (UINT i=0;i<width;++i) {
            if (i) body+=",";
            body+="codeWords["+name+"Index+"+Bits(i)+"]";
        }
        body+=");\n";
    }
    PublishLoad(dst,width,name);
    if (!graphicsStage && !narrow && !dynamic) {
        // Only immutable, already range-checked code data can seed
        // another index. Include every feasible displacement even when
        // the address VGPR is overwritten by this very load.
        for (UINT i=0;i<width;++i) {
            UINT lower=UINT_MAX, upper=0, bits=0;
            for (UINT offset=0;offset<=lo.Upper();offset+=4) {
                if (offset&~lo.bits) continue;
                UINT word=0;
                const auto at=first*4+static_cast<size_t>(bias)+offset+4*i;
                if (!ReadPod(program.code,at,word)) return false;
                lower=(std::min)(lower,word);
                upper=(std::max)(upper,word);
                bits|=word;
            }
            codeFacts->v[dst+i].bits=bits;
            codeFacts->v[dst+i].maximum=upper;
            codeFacts->range.SaveMinimum(dst+i,lower);
        }
    }
    if (masked) body+="}\n";
    if (dynamic && !graphicsStage) {
        body+="}\n";
        EndBlock();
    }
    return true;
}

void Emitter::PublishLoad(UINT data, UINT width, const std::string& value, bool packed)
{
    for (auto& age:state.pendingBuffer) if (age && age<64) ++age;
    for (UINT i=0;i<width;++i) {
        Put(data+i,value+(width==1 ? "" : "["+to_string(i)+"]"),packed);
        // A masked VMEM load can reuse the active lanes of an opaque
        // image spill. The ordinary VM wait still gates the consumer.
        if (state.opaque[data+i] && state.tailMask==UINT_MAX && !state.HasSpill(data+i))
            state.sparseLocal.set(data+i);
        state.pendingBuffer[data+i]=1;
    }
}

// MTBUF specifies a GFX10 Ufmt independently of the descriptor. Read
// the packed bytes once, then convert components before publishing any
// VGPR. The address VGPR can be one of those destinations.
void Emitter::PublishBuffer(UINT data, UINT width, const std::string& value, UINT format, UINT channels)
{
    if (!format) return PublishLoad(data,width,value);
    const auto result="converted"+CycleId();
    const std::string type=channels==1 ? "uint" : "uint"+to_string(channels);
    body+=type+" "+result+"="+type+"(";
    for (UINT i=0;i<channels;++i) {
        if (i) body+=",";
        const UINT bits=format==24 || format==69 ? 16 : format==50 ? (i==3 ? 2u : 10u) : 8;
        const UINT shift=format==50 ? i*10 : i*bits;
        const std::string word=width==1 ? value : value+"["+to_string(shift/32)+"]";
        const auto max=Bits((1u<<bits)-1);
        const auto field="(("+word+">>"+Bits(shift%32)+")&"+max+")";
        if (format==24) // R16G16_SNORM includes two encodings for -1.
            body+="asuint(max(-1.0,float(asint("+field+"<<16)>>16)/32767.0))";
        else if (format==50 || format==56)
            body+="asuint(float("+field+")/float("+max+"))";
        else body+=field;
    }
    body+=");\n";
    PublishLoad(data,channels,result);
}

bool Emitter::DirectDescriptor(UINT base)
{
    if (base+4>106 || (base&3)) return false;
    for (UINT i=0;i<4;++i) {
        if (state.pendingScalar[base+i] || state.s[base+i]!=HeapWord(base,i,false))
            return false;
    }
    RequireIdentity(base,4);
    return true;
}

bool Emitter::DirectBufferLoad(UINT base, UINT data, UINT addr, UINT width, UINT offset,
                               bool indexed, bool byteOffset, UINT scalar, UINT format, UINT channels)
{
    if (!DirectDescriptor(base) || (indexed && byteOffset && addr==255)) return false;
    const auto value="direct"+CycleId();
    const auto suffix=width==1 ? std::string{} : to_string(width);
    // The t255 mirror is zero outside the direct-visible prefix. Check
    // the untyped stride and extent before indexing.
    // Snapshot the element before publishing any overlapping VGPRs.
    const auto element=indexed ? Read(256+addr,0) : "0u";
    const auto off=byteOffset ? Read(256+addr+UINT(indexed),0) : "0u";
    const auto bias=scalar==125 ? "0u" : Read(scalar,0);
    body+="uint"+suffix+" "+value+"=0u;{uint o=heapOffset["+to_string(base/4)+
          "],slot=o>>5,element="+element+",off="+off+",bias="+bias+";[branch] if("+
          std::string(masked ? "active&&" : "")+
          "isRawBuffer(o)&&((off|bias)&3u)==0u){uint stride=heapStrides.Load(slot*4u);"
          "ByteAddressBuffer raw=ResourceDescriptorHeap[NonUniformResourceIndex(slot)];"
          "uint bytes;raw.GetDimensions(bytes);";
    const auto end=Bits(offset+4*width);
    // OFFEN alone addresses bytes across the entire view. With IDXEN it
    // is a field within one record and cannot cross that record's end.
    if (indexed)
        body+="if(stride>="+end+"&&off<=stride-"+end+"&&element<bytes/stride"
              "&&bias<=bytes-element*stride-off-"+end+")";
    else body+="if(bytes>="+end+"&&off<=bytes-"+end+"&&bias<=bytes-off-"+end+")";
    body+=value+"=raw.Load"+suffix+"(element*stride+off+bias+"+Bits(offset)+");}}\n";
    PublishBuffer(data,width,value,format,channels);
    return valid;
}

bool Emitter::Buffer(UINT op)
{
    const UINT arg=Next(), base=((arg>>16)&31)*4;
    if (base>=106 || state.s[base]!=JoinedBuffer) return BufferAccess(op,arg,UINT_MAX);
    // Stores don't publish a VGPR result across the join. Validate every
    // arm through the ordinary store path, preserving its own format,
    // extent and stride. Bit 7 selects packed D16 on FORMAT stores.
    const UINT opcode=(op>>18)&255;
    const bool formatStore=(opcode&0x7c)==4;
    if (graphicsStage || op>>26!=0x38 || (!formatStore && (opcode<28 || opcode>31))) return false;
    const auto choices=state.TableChoices(base,4);
    if (choices.none()) return false;
    if (formatStore) joinedTyped|=choices;
    for (UINT i=base;i<base+4;++i) {
        if (state.pendingScalar[i]) return false;
        // A loop-carried selector requires a fixed point over every
        // backedge. Only accept tuples refreshed on all paths here.
        for (const auto& loop:loops) if (state.descriptorDefined[i]<=loop.header) return false;
    }
    for (UINT i=0;i<choices.size();++i) if (choices[i]) {
        body+="[branch]if("+S(base)+"=="+Bits(i)+"){\n";
        if (!BufferAccess(op,arg,i)) return false;
        body+="}\n";
    }
    return valid;
}

bool Emitter::BufferAccess(UINT op, UINT arg, UINT selected)
{
    const UINT data=(arg>>8)&255, base=((arg>>16)&31)*4;
    const bool mtbuf=op>>26==0x3a;
    const UINT addr=arg&255, scalar=arg>>24;
    // MUBUF bit 25 is opcode bit 7 (D16), not a cache modifier.
    const UINT opcode=mtbuf ? ((op>>16)&7) : (op>>18)&255;
    // A selected descriptor can cover several possible destinations,
    // and an atomic also marks typedWrites. Neither proves a distinct
    // FORMAT consumer for each projected table entry.
    if (out.requireTypedStores && (selected!=UINT_MAX || mtbuf || (opcode&127)>=8)) return false;
    const UINT format=mtbuf ? (op>>19)&127 : 0;
    const UINT channels=(opcode&3)+1;
    if (mtbuf && (opcode>=4 || (format==24 ? channels>2 :
                 format!=50 && format!=56 && format!=60 && format!=69))) return false;
    const bool load=mtbuf || (opcode>=12 && opcode<=15);
    const bool compareSwap=opcode==0x31;
    const bool signedExtrema=opcode==53 || opcode==55;
    const bool atomic=(opcode>=48 && opcode<=51) || (opcode>=53 && opcode<=59);
    const bool store=opcode>=28 && opcode<=31;
    const bool indexEnabled=(op&0x2000)!=0, offsetEnabled=(op&0x1000)!=0;
    const bool returns=atomic && (op&0x4000);
    constexpr UINT widths[]{1,2,4,3};
    const UINT width=mtbuf ? (format==69 ? 2u : 1u) : atomic ? 1 : widths[opcode&3];
    const UINT offset=op&4095, end=offset+4*width;
    // For unformatted OFFEN loads the displacement is only one term
    // of the byte address (RDNA 2 ISA 8.1.7). Check the sum below.
    const bool byteOffset=load && !mtbuf && offsetEnabled;
    UINT index=0;
    if ((arg&0xe00000) || (op&(mtbuf ? 0x8000 : 0x38000)) || (!atomic && (op&0x4000)) ||
        ((offset&3) && !byteOffset) || (compareSwap && data==255) || (indexEnabled && offsetEnabled && addr==255) ||
        (!indexEnabled && !offsetEnabled && addr)) return false;
    if (!mtbuf && (opcode&127)<8) {
        const bool d16=(opcode&128)!=0, read=(opcode&4)==0;
        const UINT regs=d16 ? (channels+1)/2 : channels;
        if ((scalar!=128 && scalar!=125) || offset || offsetEnabled || data+regs>256) return false;
        if (base<106 && state.s[base]==HeapWord(base,0,false)) {
            if (d16 || !DirectDescriptor(base)) return false;
            if (!read) {
                // A full FORMAT_XYZW supplies every component of the
                // destination. Partial stores would require the actual
                // channel count to rule out overwriting untouched fields.
                if (graphicsStage || channels!=4 || out.directRegister!=UINT_MAX) return false;
                std::string words;
                for (UINT i=0;i<channels;++i) {
                    if (i) words+=",";
                    words+=Read(256+data+i,0);
                }
                const auto element=indexEnabled ? Read(256+addr,0) : "0u";
                if (!valid) return false;
                out.registerFaults=out.directTypedStore=hasStore=true;
                if (masked) body+="if(active)";
                body+="storeTyped4(heapOffset["+to_string(base/4)+"],"+element+",uint4("+words+"));\n";
                return true;
            }
            out.directTypedRead=true;
            // A scalar-selected SRV and uniform typed index return identical
            // bits on each live lane. Snapshot before VDATA overwrites VADDR.
            const bool uniform=graphicsStage && !masked && (!indexEnabled || state.uniform[addr]);
            const auto element=indexEnabled ? Read(256+addr,0) : "0u";
            const auto value="formatted"+CycleId();
            body+="uint4 "+value+"=readTyped(heapOffset["+to_string(base/4)+"],"+element+");\n";
            PublishLoad(data,channels,value+(channels==1 ? ".x" : ""));
            if (uniform) for (UINT i=0;i<channels;++i) state.uniform.set(data+i);
            return valid;
        }
        if (selected!=UINT_MAX) {
            index=selected;
            if (read || !UseView(index,Kind::UintUav)) return false;
        } else if (!(read && Descriptor(base,4,Kind::UintSrv,index)) &&
                   !Descriptor(base,4,Kind::UintUav,index)) return false;
        auto& view=out.views[index];
        const auto r="r"+to_string(index), id=LocalId();
        const auto element=indexEnabled ? Read(256+addr,0) : "0u";
        view.variableAddress|=indexEnabled;
        const bool typedSrv=read && view.kind==Kind::UintSrv;
        const bool graphicsSrv=graphicsStage && typedSrv;
        // A typed UAV load can select a prefix just like an SRV load.
        // Widening a prior store or changing an atomic's type would alter
        // memory, so freeze this view on its first such use.
        const bool canWiden=typedSrv || (read && !graphicsStage && !typedWrites[index]);
        if (!read) typedWrites.set(index);
        if (graphicsSrv || d16 || (read && (channels>1 || view.floatChannels)) ||
            (!read && view.floatChannels==channels)) {
            // An SRV is declared after all accesses on every stage. FORMAT_X
            // alone still requires R32_UINT, but a later XY/XYZ/XYZW
            // read can prove a wider float view. Compute resolves early
            // scalar reads when the final view declaration is known.
            const bool prefix=graphicsSrv || (read && view.floatChannels>channels);
            // FORMAT_D16_XYZW can supply more components than the bound
            // UAV contains. Keep the established width (checked exactly
            // by FloatBufferFormat at Close) and validate *all* packed
            // input words. Never truncate a store to a wider destination.
            const bool excess=!read && d16 && view.floatChannels && view.floatChannels<channels;
            if ((view.bytes && !(canWiden && view.bytes==4)) ||
                (!canWiden && !prefix && !excess && view.floatChannels && view.floatChannels!=channels)) return false;
            if (!typedSrv && canWiden) view.bytes=0; // Earlier FORMAT_X is now a float prefix.
            if (graphicsSrv && !d16 && channels==1 && !view.floatChannels) view.bytes=4;
            else if (!excess) view.floatChannels=(std::max)(view.floatChannels,static_cast<uint8_t>(channels));
            const UINT count=excess ? view.floatChannels : channels;
            if (excess) {
                for (UINT i=(count+1)/2;i<regs;++i) Read(256+data+i,0);
                if (!valid) return false;
            }
            view.alternateUav=false;
            const auto suffix=count==1 ? std::string{} : to_string(count);
            const auto value="typed"+id;
            const auto guard="if("+std::string(masked ? "active&&" : "")+element+"<count"+id+") ";
            body+="uint count"+id+";"+r+".GetDimensions(count"+id+");\n";
            if (!read) {
                body+=guard+r+"["+element+"]=float"+suffix+"(";
                for (UINT i=0;i<count;++i) {
                    // A preceding FORMAT load fixes the float arity.
                    // Preserve DWORD lane bits for the non-D16 store.
                    if (i) body+=",";
                    const auto laneWord=Read(256+data+(d16 ? i/2 : i),0);
                    body+=d16 ? "f16tof32("+laneWord+(i&1 ? ">>16)" : "&65535u)") :
                                "asfloat("+laneWord+")";
                }
                body+=");\n";
                hasStore=true;
                return valid;
            }
            body+="uint"+suffix+" "+value+"=0u;"+guard+value+"=asuint("+r+"["+element+"]";
            if (prefix && channels<4) body.append(".xyzw",channels+1);
            else if (canWiden && channels<4)
                typedUses.push_back({body.size(),body.size(),index,channels});
            body+=");\n";
            if (d16) {
                const auto packed="halfBits"+id;
                const auto type=regs==1 ? std::string("uint") : "uint"+to_string(regs);
                body+=type+" "+packed+"="+type+"(";
                for (UINT i=0;i<channels;++i) {
                    if (i) body+=i&1 ? "|" : ",";
                    body+="halfNearestEven("+value+(channels==1 ? "" : "["+to_string(i)+"]")+")";
                    if (i&1) body+="<<16";
                }
                body+=");\n";
                PublishLoad(data,regs,packed,true);
            } else PublishLoad(data,regs,value);
            return valid;
        }
        if (view.floatChannels) return false;
        // Format stores use the bound channel count. R32_UINT consumes
        // only X, even for an XYZW instruction. Validate the whole source.
        view.bytes=4;
        std::string storeWord;
        if (!read) {
            // As with the float path, a masked store may consume values
            // defined on the active arm of a join. Read also checks waits
            // and rejects never-defined words, including unused YZW.
            storeWord=Read(256+data,0);
            for (UINT i=1;i<channels;++i) Read(256+data+i,0);
            if (!valid) return false;
            if (!indexEnabled) {
                // Both validated views start at logical DWORD zero. The
                // final helper selects a handle only after all uses are known.
                if (masked) body+="if(active) ";
                body+="writeView"+to_string(index)+"("+storeWord+");\n";
                hasStore=true;
                return valid;
            }
        }
        view.alternateUav=false;
        // Format operations address elements. Snapshot the index before
        // publishing a result that can alias the address VGPR.
        body+="uint count"+id+";"+r+".GetDimensions(count"+id+");\n";
        const auto guard="if("+std::string(masked ? "active&&" : "")+element+"<count"+id+") ";
        if (read) {
            const auto word="typed"+id;
            body+="uint "+word+"=0u;"+guard+word+"=";
            const auto begin=body.size();
            body+=r+"["+element+"]";
            if (canWiden) typedUses.push_back({begin,body.size(),index,0});
            body+=";\n";
            PublishLoad(data,1,word);
            return valid;
        }
        body+=guard+r+"["+element+"]="+storeWord+";\n";
        hasStore=true;
        return valid;
    }
    if ((!store && !load && !atomic) || data+(mtbuf ? channels : width)>256 ||
        (scalar>=106 && scalar!=128 && scalar!=125)) return false;
    if (selected==UINT_MAX && base<106 && state.s[base]>=HeapBuffer)
        return load && !(offset&3) && DirectBufferLoad(base,data,addr,width,offset,indexEnabled,offsetEnabled,
                                        scalar,format,channels);
    // As in LARP buffer_atomic, CMPSWAP consumes replacement then
    // comparison, but DXIL compares first. Only one DWORD is addressed.
    const auto atomicArgs=[&]() {
        const auto operand=Read(256+data,0);
        if (compareSwap) return Read(257+data,0)+","+operand;
        if (opcode==51) return "(0u-"+operand+")";
        if (signedExtrema) return "asint("+operand+")";
        return operand;
    };
    const std::string_view method=opcode==48 ? "InterlockedExchange" : compareSwap ? "InterlockedCompareExchange" :
        opcode==57 ? "InterlockedAnd" : opcode==58 ? "InterlockedOr" : opcode==59 ? "InterlockedXor" :
        (opcode==55 || opcode==56) ? "InterlockedMax" :
        (opcode==53 || opcode==54) ? "InterlockedMin" : "InterlockedAdd";
    const bool needOld=returns || compareSwap || opcode==48;
    const bool noScalar=scalar==125 || scalar==128;
    if (load && !mtbuf && !offsetEnabled && Descriptor(base,4,Kind::Constants,index)) {
        // A CBV uses a 16-byte row per IDXEN element. A constant byte
        // bias can select a field or later row. Keep the source index
        // intact until every component is read (VADDR can alias VDATA).
        UINT bias=0;
        if (!noScalar && (state.pendingScalar[scalar] || !state.Constant(scalar,0,bias))) return false;
        if ((bias&3u) || bias>65536u-end) return false;
        auto& view=out.views[index];
        view.variableAddress|=indexEnabled;
        view.bytes=(std::max)(view.bytes,bias+end);
        const auto row=indexEnabled ? Read(256+addr,0) : "0u";
        const auto value="constantLoad"+CycleId();
        const auto type=width==1 ? std::string("uint") : "uint"+to_string(width);
        body+=type+" "+value+"="+type+"(";
        for (UINT i=0;i<width;++i) {
            const UINT word=(bias+offset)/4+i, advance=word/4;
            if (i) body+=",";
            // Guard before the addition so a large unsigned guest
            // index cannot wrap onto row 0. OOB is per component.
            body+=row+"<"+Bits(4096-advance)+"?r"+to_string(index)+".words["+
                  row+"+"+Bits(advance)+"]["+to_string(word%4)+"]:0u";
        }
        body+=");\n";
        PublishLoad(data,width,value);
        return valid;
    }
    // RWByteAddressBuffer selects signed extrema by operand type.
    // RWBuffer<uint> selects by destination type and would emit UMin/UMax.
    if (atomic && !signedExtrema && !offsetEnabled && !offset && noScalar &&
        Descriptor(base,4,Kind::UintUav,index)) {
        auto& view=out.views[index];
        if (view.floatChannels) return false;
        typedWrites.set(index);
        view.bytes=4;
        view.alternateUav=false;
        view.variableAddress=true;
        const auto r="r"+to_string(index), id=CycleId();
        const auto element=indexEnabled ? Read(256+addr,0) : "0u";
        body+="uint count"+id+";"+r+".GetDimensions(count"+id+");\n";
        if (needOld) body+="uint old"+id+"=0u;\n";
        body+="if("+std::string(masked ? "active&&" : "")+element+"<count"+id+") "+
            std::string(method)+"("+r+"["+element+"],"+atomicArgs()+
            (needOld ? ",old"+id : "")+");\n";
        if (returns) PublishLoad(data,1,"old"+id);
        hasStore=true;
        return valid;
    }
    if (selected!=UINT_MAX) {
        index=selected;
        if (!store || !UseView(index,Kind::BufferUav)) return false;
    } else if (!(load && (Descriptor(base,4,Kind::Structured,index) || Descriptor(base,4,Kind::RootSrv,index))) &&
        !Descriptor(base,4,Kind::BufferUav,index)) return false;
    auto& view=out.views[index];
    const bool structured=view.stride!=1;
    if ((structured && end>view.stride) || (!structured && indexEnabled)) return false;
    const std::string resource="r"+to_string(index);
    const auto id=CycleId();
    std::string address=Bits(offset), condition;
    if (!indexEnabled && !offsetEnabled && noScalar) {
        view.bytes=(std::max)(view.bytes,end);
    } else {
        view.variableAddress=true;
        // Structured buffers are published as raw views. Keep the
        // element check before multiplication so a large guest index
        // cannot wrap to the first element. Snapshot all inputs since
        // the address VGPR can also be the first result register.
        std::string off=offsetEnabled ? Read(256+addr+UINT(indexEnabled),0) : "0u";
        const auto bias=noScalar ? "0u" : Read(scalar,0);
        const auto n="bytes"+id, at="addr"+id, ok="inside"+id;
        // D3D12 root descriptors carry no length. The command list supplies
        // the proven readable prefix of this exact VA, including any offset.
        if (view.kind==Kind::RootSrv) body+="uint "+n+"=rootBytes"+to_string(view.table)+";\n";
        else body+="uint "+n+";"+resource+".GetDimensions("+n+");\n";
        const auto element=indexEnabled ? Read(256+addr,0) : "0u";
        if (structured) {
            condition+=element+"<"+n+"/"+Bits(view.stride)+"&&"+off+"<="+Bits(view.stride-end);
            address=element+"*"+Bits(view.stride)+"+"+address;
        } else condition+=n+">="+Bits(end)+"&&"+off+"<="+n+"-"+Bits(end);
        // SOFFSET biases the view's base, it is not a field offset
        // inside the selected record. Check the final extent before use.
        condition+="&&"+bias+"<="+n+"-("+address+"+"+off+")-"+Bits(4*width);
        // Keep the range checks on separate terms so a wrapped sum cannot
        // pass as an access at the start of a record or the start of a view.
        const auto alignment=byteOffset && ((offset&3) || !noScalar)
            ? address+"+"+off+"+"+bias : off+"|"+bias;
        body+="bool "+ok+"="+condition+"&&(("+alignment+")&3u)==0;uint "+at+"="+address+"+"+off+"+"+bias+";\n";
        condition=ok;
        address=at;
    }
    const auto suffix=width==1 ? std::string{} : to_string(width);
    if (load) {
        const auto value="loaded"+id;
        body+="uint"+suffix+" "+value+"=0u;\n";
        if (masked) condition=condition.empty() ? "active" : "active&&"+condition;
        if (!condition.empty()) body+="if("+condition+") ";
        if (view.kind==Kind::RootSrv && !graphicsStage)
            address="rootBias"+to_string(view.table)+"+"+address;
        body+=value+"="+resource+".Load"+suffix+"("+address+");\n";
        PublishBuffer(data,width,value,format,channels);
        return valid;
    }
    if (needOld) body+=(signedExtrema ? "int old" : "uint old")+id+"=0u;\n";
    if (masked) condition=condition.empty() ? "active" : "active&&"+condition;
    if (!condition.empty()) body+="if("+condition+") ";
    if (atomic) {
        body+=resource+"."+std::string(method)+"("+address+","+atomicArgs();
        if (needOld) body+=",old"+id;
        body+=");\n";
        if (returns) PublishLoad(data,1,signedExtrema ? "asuint(old"+id+")" : "old"+id);
    } else {
        body+=resource+".Store"+suffix+"("+address+",uint"+suffix+"(";
        for (UINT i=0;i<width;++i) body+=(i ? "," : "")+Read(256+data+i,0);
        body+="));\n";
    }
    hasStore=true;
    return valid;
}

} // namespace pc_compat::compute_detail::rdna
