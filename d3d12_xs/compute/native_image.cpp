#include "native_emitter.h"
#include "native_bvh.h"

namespace pc_compat::compute_detail::rdna {

// GETPC addresses stay relative to the original guest program. Emit the
// immutable tail once per shader, outside all invocation-local scopes.
bool Emitter::AppendCodeTable(std::string& source) const
{
    if (!readsCode) return true;
    const size_t first=schedule.tableStart;
    if (!first || first>=program.code.size()/4) return false;
    source+="static const uint codeWords["+to_string(program.code.size()/4-first)+"]={";
    for (size_t i=first;i<program.code.size()/4;++i) {
        UINT word=0;
        if (!ReadPod(program.code,i*4,word)) return false;
        if (i!=first) source+=",";
        source+=Bits(word);
    }
    source+="};\n";
    return true;
}

// CS and PS validate the same packed sampler classes. Their root
// signatures reserve different spaces for these host-only descriptors.
void AppendValidationHelpers(const ImageProgram& out, std::string& source, UINT space)
{
    const auto Bits=Emitter::Bits;
    if (out.registerFaults)
        source+="RWByteAddressBuffer registerFaults:register(u"+
            to_string(translated_shader_cache::kRegisterFaultUav)+",space"+to_string(space)+");\n";
    if (out.dynamicSampler)
        source+="ByteAddressBuffer samplerClasses:register(t"+
            to_string(translated_shader_cache::kSamplerClassesSrv)+",space"+to_string(space)+");\n"
            "bool validSampler(uint o,uint need){uint i=o>>4;"
            "if((o&15u)||i>="+Bits(D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE)+")return false;"
            "uint bits=samplerClasses.Load((i>>3)*4u)>>((i&7u)*4u);"
            "return (bits&need)==need;}\n";
}

// Direct graphics and compute accesses share the same descriptor metadata.
void AppendHeapHelpers(const ImageProgram& out, std::string& source, UINT space)
{
    const auto Bits=Emitter::Bits;
    const bool heapRead=out.directBufferRead || out.directTextureRead;
    if (heapRead) source+="ByteAddressBuffer heapStrides:register(t255,space"+to_string(space)+");\n"
        "uint directCount(){return heapStrides.Load("+Bits(stride_layout::directCountOffset)+");}\n";
    if (out.directBufferRead) source+=
        "bool isRawBuffer(uint o){if((o&31u)||(o>>5)>=directCount())return false;"
        "uint stride=heapStrides.Load((o>>5)*4u);"
        "return stride==1u||(stride>=4u&&stride<=2048u&&(stride&3u)==0u);}\n";
    if (out.directBufferAddress) {
        // t251 carries the title VA including FirstElement. Both sidecars
        // describe the same visible prefix. Never index the reserved tail.
        source+="ByteAddressBuffer heapAddresses:register(t"+
            to_string(translated_shader_cache::kSlotViewAddressesRegister)+",space"+to_string(space)+");\n"
            "uint bufferAddressWord(uint o,uint component,inout uint jump){uint slot=o>>5;"
            "[branch]if(slot<"+Bits(stride_layout::viewAddressEntries)+
            "&&heapAddresses.Load("+Bits(stride_layout::viewAddressDirectCountOffset)+")==directCount()"
            "&&isRawBuffer(o)){uint2 va=heapAddresses.Load2(slot*8u);"
            "if((va.x|va.y)!=0u&&va.y<=65535u)return va[component];}"
            "uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"
            "0xfa000000u|(slot&0xffffffu),prev);jump=~0u;return jump;}\n";
    }
    if (out.directBufferCount) {
        // Match the live SRV's extent. RAW uses byte records, structured
        // views are projected as RAW with the original stride, and typed
        // views already report an element count. Reject stale heap tags
        // before creating a handle of the wrong class.
        source+="uint measureBuffer(uint o){uint slot=o>>5,n;"
            "[branch]if(!(o&31u)&&slot<directCount()){uint tag=heapStrides.Load(slot*4u);"
            "[branch]if(isRawBuffer(o)){ByteAddressBuffer raw=ResourceDescriptorHeap["
            "NonUniformResourceIndex(slot)];raw.GetDimensions(n);if(n%tag==0u)return n/tag;}"
            "[branch]if((tag&"+Bits(stride_layout::typedSrv|stride_layout::typedUav)+
            ")=="+Bits(stride_layout::typedSrv)+"){";
        for (const auto& [numeric,type] : {std::pair{0u,"float"}, {2u,"uint"}, {3u,"int"}})
            source+="[branch]if((tag>>30)=="+Bits(numeric)+"){Buffer<"+type+
                "4> t=ResourceDescriptorHeap[NonUniformResourceIndex(slot)];"
                "t.GetDimensions(n);return n;}";
        source+="}}uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"
                "0xf4000000u|(slot&0xffffffu),prev);return 0u;}\n";
    }
    if (out.directTypedRead) {
        // Do not create a handle for another view class, even transiently.
        // Preserve the actual SRV component mapping and reinterpret each
        // returned channel as bits. DXIL supplies format conversion.
        source+="uint4 readTyped(uint o,uint element){"
            "if((o&31u)||(o>>5)>=directCount())return 0u;"
            "uint slot=o>>5,tag=heapStrides.Load(slot*4u);"
            "if(!(tag&"+Bits(stride_layout::typedSrv)+"))return 0u;uint n;";
        for (const auto& [numeric,type] : {std::pair{0u,"float"}, {2u,"uint"}, {3u,"int"}})
            source+="[branch]if((tag>>30)=="+Bits(numeric)+"){Buffer<"+type+
                "4> t=ResourceDescriptorHeap[NonUniformResourceIndex(slot)];"
                "t.GetDimensions(n);if(element<n)return asuint(t[element]);}";
        source+="return 0u;}\n";
    }
    if (out.directTypedStore) {
        // Only form the UAV handle after checking the dispatch's live
        // metadata. A typed store past NumElements is discarded by GFX10;
        // an incompatible or missing descriptor is a translation fault.
        source+="void storeTyped4(uint o,uint element,uint4 data){"
            "uint slot=o>>5;[branch]if(!(o&31u)&&slot<directCount()){"
            "uint tag=heapStrides.Load(slot*4u);"
            "[branch]if((tag&"+Bits(stride_layout::typedUav|stride_layout::typedSrv)+
            ")=="+Bits(stride_layout::typedUav)+"){uint n;";
        for (const auto& [numeric,type] : {std::pair{0u,"float"}, {2u,"uint"}, {3u,"int"}})
            source+="[branch]if((tag>>30)=="+Bits(numeric)+"){RWBuffer<"+type+
                "4> t=ResourceDescriptorHeap[NonUniformResourceIndex(slot)];"
                "t.GetDimensions(n);if(element<n)t[element]=as"+type+"(data);return;}";
        source+="}}uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"
                "0xf2000000u|(slot&0xffffffu),prev);}\n";
    }
    if (out.directTextureRead) {
        constexpr std::pair<UINT,const char*> formats[]{
            {0u,"float"}, {stride_layout::textureUint,"uint"}, {stride_layout::textureSint,"int"}
        };
        // SMEM does not encode a dimension. An explicit GET_RESINFO
        // must instead agree with the current SRV's published class.
        source+="uint textureTag(uint o){if((o&31u)||(o>>5)>=directCount())return 0u;"
            "return heapStrides.Load((o>>5)*4u);}\n";
        constexpr UINT numericBits=stride_layout::textureUint|stride_layout::textureSint;
        if (out.directTextureLoadMask) {
            // The existing null-read contract covers missing, non-image
            // and wrong-dimension slots. A malformed image or a matching
            // integer SRV used by a floating-point operation is a fault.
            source+="bool invalidImage(uint tag,uint expected,bool fp){if((tag&"+
                    Bits(stride_layout::kindBitsMask)+")!="+Bits(stride_layout::texture2D)+
                    ")return false;uint fmt=tag&"+Bits(numericBits)+",dim=tag&~"+Bits(numericBits)+
                    ";if(fmt=="+Bits(numericBits)+")return true;if(dim==expected)return fp&&fmt!=0u;";
            for (const auto& shape:imageShapes) source+="if(dim=="+Bits(shape.heapTag)+")return false;";
            source+="return true;}\n";
            // Emit the diagnostic once. The caller keeps the lane parked
            // across subsequent basic blocks and still reaches barriers.
            if (out.registerFaults)
                source+="bool checkImage(uint o,uint dim,bool fp,out uint tag,inout uint jump){"
                    "tag=textureTag(o);if(!invalidImage(tag,dim,fp))return true;"
                    "uint prev;registerFaults.InterlockedCompareExchange(0u,0u,"
                    "0xf6000000u|((o>>5)&0xffffffu),prev);jump=~0u;return false;}\n";
            for (const auto& shape:imageShapes) {
                if (!(out.directTextureLoadMask&(1u<<shape.dim)) || shape.srv==Kind::TextureCube) continue;
                // Select a typed SRV only after validating the complete
                // live tag. D16 here packs floating-point components.
                source+="uint4 loadImage"+to_string(shape.dim)+"(uint o,uint tag,int"+to_string(shape.coords+1)+" p){";
                for (const auto& [numeric,type]:formats)
                    source+="[branch]if(tag=="+Bits(shape.heapTag|numeric)+"){"+shape.texture+"<"+type+
                        "4> t=ResourceDescriptorHeap[NonUniformResourceIndex(o>>5)];"
                        "return asuint(t.Load(p));}";
                source+="return 0u;}\n";
            }
        }
        // SMEM needs the same mip extent as the eventual store. Only an
        // exact live tag may create a UAV handle. R32 views are scalar.
        const auto appendUav=[&](bool store) {
            for (const auto& [numeric,type]:formats) for (bool scalar:{false,true}) {
                const UINT tag=stride_layout::texture2D|stride_layout::textureUav|numeric|
                    (scalar ? stride_layout::textureR32 : 0u);
                source+="[branch]if(tag=="+Bits(tag)+"){RWTexture2D<"+type+(scalar ? "" : "4")+
                    "> t=ResourceDescriptorHeap[NonUniformResourceIndex(o>>5)];"
                    "uint w,h;t.GetDimensions(w,h);";
                if (store)
                    source+="if(p.x<w&&p.y<h)t[p]=as"+std::string(type)+
                        (scalar ? "(data.x);" : "(data);")+"return true;}";
                else source+="return uint4(w,h,1u,1u);}";
            }
        };
        if (out.directTextureStore) {
            source+="bool storeImage2D(uint o,uint2 p,uint4 data,bool d16){uint tag=textureTag(o);"
                "if(d16&&(tag&"+Bits(numericBits)+"))return false;";
            appendUav(true);
            source+="return false;}\n";
        }
        source+="uint4 measureImage(uint o,uint lod,uint expected){uint tag=textureTag(o);";
        if (out.directTextureStore) {
            source+="[branch]if(expected==0u&&lod==0u){";
            appendUav(false);
            source+="}";
        }
        source+=out.directTextureLoadMask ? "if(expected!=0u&&(tag&~"+Bits(numericBits)+")!=expected)return 0u;" :
                                            "if(expected!=0u&&tag!=expected)return 0u;";
        for (const auto& shape:imageShapes) {
            // Cube faces are selected by a direction, not an array index.
            // As in DXIL GetDimensions, missing axes contribute one.
            for (const auto& [numeric,type]:formats) {
                if (numeric && !(out.directTextureLoadMask&(1u<<shape.dim))) continue;
                source+="[branch]if(tag=="+Bits(shape.heapTag|numeric)+"){"+shape.texture+
                    "<"+type+"4> t=ResourceDescriptorHeap[NonUniformResourceIndex(o>>5)];"
                    "uint w,h=1u,d=1u,n;t.GetDimensions(lod,w";
                if (shape.coords>=2) source+=",h";
                if (shape.coords==3 && shape.srv!=Kind::TextureCube) source+=",d";
                source+=",n);return uint4(w,h,d,n);}";
            }
        }
        source+="return 0u;}\n";
    }
}

// The live descriptor selects a typed or raw buffer at dispatch time.
static std::string BufferStoreHelper(const View& view, size_t index, const std::string& handle)
{
    std::string code="void writeView"+to_string(index)+"(uint x){";
    if (view.alternateUav) {
        code+="[branch]if((viewMask"+to_string(index/32)+"&"+to_string(1u<<(index%32))+"u)!=0u){"
              "RWByteAddressBuffer raw="+handle+";uint n;raw.GetDimensions(n);if(n>=4u)raw.Store(0u,x);"
              "}else{";
    }
    code+="RWBuffer<uint> typed="+handle+";uint n;typed.GetDimensions(n);if(n!=0u)typed[0u]=x;";
    return code+(view.alternateUav ? "}}\n" : "}\n");
}

// Very large straight-line regions can contain thousands of repeated
// branch arms. Intern only complete lowered scopes, including any delayed
// typed-view edits. Every occurrence goes through normal ISA validation,
// register-state merging, resource tracking and the wait-counter model.
struct ForwardBlocks {
    using Key=std::pair<std::string,std::vector<Emitter::TypedUse>>;
    std::map<Key,UINT> cases;
    std::vector<ComputeSchedule::ForwardRun> runs;
    std::vector<UINT> order, offsets, data, registers;
    std::string tables;
    size_t current=0, offset=0, uses=0, bytes=0;

    void Find(const Emitter& e)
    {
        if (e.sharedLoops) {
            runs.push_back({0,e.code.size()/4-1,0});
            return;
        }
        // A packed entry is a 20-bit scheduled PC and a 12-bit case.
        // Avoid changing compiler input for ordinary register programs.
        if (e.code.size()>=256*1024 && e.code.size()/4<=(1u<<20) &&
            e.program.resources && e.out.directRegister==UINT_MAX && e.threads<=e.waveSize)
            runs=e.schedule.ForwardRuns();
    }

    void Table(const std::string& name, const std::vector<UINT>& values)
    {
        tables+="static const uint "+name+"["+to_string(values.size())+"]={";
        for (const auto value:values) tables+=Emitter::Bits(value)+",";
        tables.back()='}';
        tables+=";\n";
    }

    bool Boundary(Emitter& e)
    {
        if (current==runs.size()) return true;
        const auto [first,end,depth]=runs[current];
        const bool cyclic=e.sharedLoops;
        if (e.pc<first || (e.pc>first && e.pc<end && e.guarded &&
            !(cyclic && e.schedule.loops.contains(e.pc)))) return true;
        if (e.pc>end || (!cyclic && e.loops.size()!=depth) || e.bitTemps.any() ||
            (e.pc==first)!=(e.sharedPc==SIZE_MAX)) return false;
        const auto suffix=current ? to_string(current) : std::string{};
        if ((depth || cyclic) && e.pc==first) e.blockData="blockData"+suffix;
        e.EndBlock();
        if (e.sharedPc!=SIZE_MAX) {
            // Register banks are part of the lowered text. Pack only
            // their byte-sized indices, in first-use order per scope.
            std::string prefix;
            const auto firstRegister=registers.size();
            for (size_t i=0;i<e.blockRegisters.size();i+=4) {
                UINT packed=0;
                for (size_t j=0;j<4 && i+j<e.blockRegisters.size();++j)
                    packed|=(e.blockRegisters[i+j]&255u)<<(8*j);
                registers.push_back(packed);
                const auto index=to_string(i/4);
                prefix+="uint4 q"+index+"=unpackRegs(regBase+"+index+"u);";
            }
            e.blockRegisters.clear();
            Key key{prefix+e.body.substr(offset),std::vector<Emitter::TypedUse>(
                e.typedUses.begin()+uses,e.typedUses.end())};
            for (auto& use:key.second) {
                if (use.begin<offset || use.begin>use.end || use.end>e.body.size()) return false;
                use.begin=use.begin-offset+prefix.size();
                use.end=use.end-offset+prefix.size();
            }
            const auto [it,added]=cases.try_emplace(std::move(key),UINT(cases.size()));
            if (added) bytes+=it->first.first.size();
            if (cases.size()>4096 || order.size()>=16384 ||
                bytes+offset>kMaxNativeSourceBytes) return false;
            order.push_back((UINT(e.sharedPc)<<12)|it->second);
            if (depth || cyclic) {
                if (data.size()+e.blockArgs.size()>16384 || registers.size()>16384) return false;
                offsets.push_back(UINT(data.size())|(UINT(firstRegister)<<16));
                data.insert(data.end(),e.blockArgs.begin(),e.blockArgs.end());
                e.blockArgs.clear();
            }
            e.body.resize(offset);
            e.typedUses.resize(uses);
            e.sharedPc=SIZE_MAX;
        }
        if (e.pc!=end) {
            offset=e.body.size();
            uses=e.typedUses.size();
            e.sharedTemp=e.temp;
            e.sharedPc=e.pc;
            e.sharedStep=UINT(order.size());
            return true;
        }
        if (order.empty()) return false;
        Table("blockOrder"+suffix,order);
        if (!data.empty()) {
            Table(e.blockData,data);
            Table("blockOffsets"+suffix,offsets);
        }
        if (cyclic) {
            if (data.empty() || registers.empty()) return false;
            Table("blockRegisters",registers);
            tables+="uint4 unpackRegs(uint i){return (blockRegisters[i]>>uint4(0u,8u,16u,24u))&255u;}\n";
        }
        // All invocations follow the same immutable schedule, even those
        // parked at a later jump. Each case retains its own jump guard,
        // so both halves of Wave64 still rendezvous at every vote.
        e.body+="[loop]for(uint stepId=0u;stepId<"+to_string(order.size())+
                "u;++stepId){uint entry=blockOrder"+suffix+"[stepId],blockPc=entry>>12;";
        if (cyclic) e.body+="uint bases=blockOffsets[stepId],blockBase=bases&65535u,regBase=bases>>16;";
        else if (!data.empty()) e.body+="uint blockBase=blockOffsets"+suffix+"[stepId];";
        e.body+="switch(entry&4095u){\n";
        for (const auto& [key,id]:cases) {
            e.body+="case "+to_string(id)+"u:{\n";
            for (auto use:key.second) {
                use.begin+=e.body.size();
                use.end+=e.body.size();
                e.typedUses.push_back(use);
            }
            e.body+=key.first;
            e.body+="break;}\n";
        }
        e.body+="}}\n";
        e.blockData.clear();
        cases.clear();
        order.clear();
        offsets.clear();
        data.clear();
        registers.clear();
        ++current;
        bytes=0;
        return tables.size()+e.body.size()<=kMaxNativeSourceBytes;
    }
};

bool Emitter::Run(UINT config, UINT wave)
{
    const auto [x,y,z]=out.group;
    waveSize=wave;
    selectWrites=true;
    threads=x*y*z;
    UINT sys = (config>>1)&31;
    localWords=((config>>15)&511)*128;
    if (((config>>11)&3)==3 || (config&1) || localWords>8192) return false;
    for (UINT i=0;i<out.heapRegisters.size();++i) {
        const UINT reg=out.heapRegisters[i];
        if (reg==UINT_MAX) continue;
        if (reg>=sys) return false;
        state.s[reg]=i ? SamplerHeap : ResourceHeap;
    }
    for (const auto& input : out.inputs) {
        const UINT user=out.userRegisters[input.index];
        if (user>=sys) return false;
        if (input.rootKind==translated_shader_cache::kRootKindTable)
            state.s[user]=Table-input.slot;
        else if (input.rootKind==translated_shader_cache::kRootKindOther &&
                 input.otherCode==translated_shader_cache::kUserViewBias) {
            const auto root=std::find_if(out.views.begin(),out.views.end(),
                [&](const auto& v){return v.table==input.slot && v.kind==Kind::RootSrv;});
            if (root==out.views.end() || user+1>=sys) return false;
            // SGPR tags carry provenance only. The guest VA never becomes
            // a host scalar that can escape through a numeric operation.
            const auto tag=static_cast<int>((root-out.views.begin())*8);
            state.s[user]=tag;
            state.s[user+1]=tag+1;
        } else {
            state.s[user]=Data;
            body+=S(user)+"=ud"+to_string(input.index)+";\n";
        }
    }
    for (UINT i=0; out.directRegister==UINT_MAX && i<3; ++i) {
        if (config&(128u<<i)) {
            body += S(sys)+"=group["+to_string(i)+"];\n";
            state.s[sys++]=Data;
        }
        if (i<=((config>>11)&3)) Put(i,"local["+to_string(i)+"]");
    }
    bool ended = false;
    out.rejection={"schedule"};
    const bool waveLds=localWords && threads<=waveSize;
    if (!schedule.Arrange(code,waveLds)) return false;
    out.hostGroup=out.group;
    if (threads%waveSize && program.resources && out.directRegister==UINT_MAX &&
        schedule.NeedsWaveStorage()) {
        // The guest group count and IDs do not change. Additional host
        // invocations own the dormant VGPRs of the final guest wave.
        // They start outside EXEC, but still take part in rendezvous.
        threads=(threads+waveSize-1)&~(waveSize-1);
        out.hostGroup={threads,1,1};
        masked=true;
    }
    // The compiler can compute a bounded lane offset before GETPC.
    // Allocate the proof state only for programs with a counted trailer.
    if (schedule.tableStart) state.codeFacts=std::make_shared<CodeFacts>();
    ForwardBlocks shared;
    // Static replay can consume a different number of guest instructions
    // per pass. Only fold a complete runtime schedule with a final END.
    if (sharedLoops) {
        UINT last=0;
        if (!schedule.Active() || schedule.loops.empty() || !schedule.scalarEdges.empty() ||
            code.size()/4>(1u<<20) || !program.resources || out.directRegister!=UINT_MAX ||
            threads>waveSize || !ReadPod(code,code.size()-4,last) || last!=0xbf810000u)
            return false;
    }
    shared.Find(*this);
    out.rejection={"control-flow"};
    while (pc<code.size()/4) {
        const auto start = pc;
        // A transient bitwise result has no validity information for
        // other paths. It must be fully overwritten before a join,
        // EXEC change or nonlocal use. Permit straight-line VOP3 ALU.
        if (bitTemps.any()) {
            UINT nextOp=0;
            if (targets.contains(pc) || schedule.loops.contains(pc) ||
                !ReadPod(code,pc*4,nextOp) || nextOp>>26!=0x35) return false;
            const UINT kind=(nextOp>>16)&1023u;
            if (kind<0x100 || (kind>=0x180 && kind<0x300) || (kind>=0x360 && kind<=0x361))
                return false;
        }
        if (!targets.empty() && targets.begin()->first<pc) return false;
        const auto next = targets.find(pc);
        if (next!=targets.end()) {
            const bool join=!next->second.barrierOnly;
            if (!join && !reachable) return false;
            if (reachable && join) AlignMasks(next->second);
            EndBlock();
            // A single guest wave can span two host waves. At a join,
            // complete the LDS writes of either predecessor before a
            // peer in the other half of the wave consumes those words.
            if (NeedsLdsJoin())
                body+="GroupMemoryBarrierWithGroupSync();\n";
            if (!reachable) state=next->second;
            else if (join) state.Merge(next->second);
            targets.erase(next);
            reachable=true;
            blockStart=pc;
        }
        // AlignMasks may append a conversion to the predecessor. Intern
        // its scope only after this edge has been reconciled and closed.
        if (!shared.Boundary(*this)) {
            out.rejection={"shared-block",start};
            return false;
        }
        if (schedule.loops.contains(pc)) {
            const auto edge=schedule.scalarEdges.find(pc);
            if (edge!=schedule.scalarEdges.end()) {
                if (!FoldScalarLoop(edge->second)) return false;
                if (pc!=start) continue;
            }
            if (!OpenLoop(pc)) return false;
        }
        const UINT op = Next();
        if (ended) {
            // A counted data block may follow a second S_ENDPGM.
            // Validate the terminator and its extent before skipping
            // any data, and never permit a branch into the trailer.
            if (op==0xbf810000) {
                if (!CountedTrailer(code,pc,pc)) return false;
                continue;
            }
            if (op!=0xbf9f0000) return false;
            continue;
        }
        if (!reachable && op==0xbf800000) continue;
        if (!reachable) return false;
        if (op==0xbf810000) {
            EndBlock();
            if (!loops.empty()) return false;
            if (targets.empty()) ended=true;
            else {
                // S_ENDPGM may terminate one wave before a final store
                // performed by another. Park it without skipping barriers.
                body+="if(jump<="+to_string(start)+"u) jump=~0u;\n";
                reachable=false;
                earlyExit=true;
            }
            continue;
        }
        // Forward jumps skip complete basic blocks. The branch condition
        // is uniform across a wave, including VCCZ and VCCNZ.
        BeginBlock(start);
        if (!Instruction(op) || !valid || !schedule.Consumed(start,pc)) {
            out.rejection={schedule.Active() ? "scheduled-instruction" : "instruction",start,op};
            return false;
        }
        // Report source expansion independently of the last valid opcode.
        if (body.size()>kMaxNativeSourceBytes) {
            out.rejection={"source-size",start,op};
            return false;
        }
    }
    // A complete instruction stream can still disagree with reflection.
    // Keep these failures distinct from exhausted group memory and from
    // a later failure to declare an otherwise valid host view.
    out.rejection={"missing-end"};
    if (!ended) return false;
    out.rejection={"missing-store"};
    // Keep the guest's write classification separate from the host fault
    // UAV. A read-only heap kernel still executes descriptor checks. Only
    // a fully lowered image access can establish that contract, never a
    // fetched descriptor, a declared heap or an unrelated fault helper.
    const bool writable=(out.flags & (kShaderTableAccessTextureUav|kShaderTableAccessBufferUav)) ||
        out.directTypedStore || out.directTextureStore;
    if (program.resources && (writable!=hasStore || (!writable && !checkedImageRead))) return false;
    out.rejection={"view-coverage"};
    if (out.requireTypedStores) {
        // A table fetch, a typed UAV read or a raw twin cannot witness
        // the store. Do not nominate a missing ordinal for a reduced pass.
        if (accessed.count()!=out.views.size() || accessed!=out.tableLoads ||
            joinedTyped.any() || out.guestMemory || out.directTypedRead || out.directTypedStore)
            return false;
        for (size_t i=0;i<out.views.size();++i) {
            const auto& view=out.views[i];
            if (view.kind==Kind::UintSrv) continue;
            if (view.kind!=Kind::UintUav || !typedWrites[i] || view.alternateUav) return false;
        }
    }
    if (accessed.count()!=out.views.size()) {
        // A load without a consumer still has to fail coverage. Only
        // declarations absent from every path can be reconsidered.
        if ((out.tableLoads & ~accessed).none())
            for (size_t i=0;i<out.views.size();++i)
                if (!accessed[i]) out.unusedViews.set(i);
        return false;
    }
    out.rejection={"sampler-coverage"};
    if (sampled!=!out.samplerBindings.empty() ||
        std::any_of(out.samplerBindings.begin(),out.samplerBindings.end(),
                    [](const auto& binding){return !binding.referenced;})) return false;
    out.rejection={"group-memory"};
    if (!AppendGroupHelpers()) return false;
    if (sharedPc!=SIZE_MAX || shared.current!=shared.runs.size()) return false;
    out.source+=shared.tables;
    return AppendComputeSource(x,y,z);
}

// A full guest LDS allocation leaves no separate space for wave collectives.
// These operations already rendezvous outside guest control flow. Temporarily
// hold one guest word per thread in a register, publish the collective, then
// finish every read before restoring the exact bits and resuming guest code.
// Permanent lane snapshots cannot use this short-lived storage.
static void AppendBorrowedLds(std::string& source, UINT localWords)
{
    source="groupshared uint lds["+to_string(localWords)+"];\n";
    source+=R"(
uint saveLds(uint i) {
    GroupMemoryBarrierWithGroupSync();
    uint saved=lds[i];
    GroupMemoryBarrierWithGroupSync();
    return saved;
}
void restoreLds(uint i,uint saved) {
    GroupMemoryBarrierWithGroupSync();
    lds[i]=saved;
    GroupMemoryBarrierWithGroupSync();
}
uint pickWord(uint v,uint i,uint k) {
    uint saved=saveLds(i);
    lds[i]=v;
    GroupMemoryBarrierWithGroupSync();
    uint value=lds[(i&~63u)+k];
    restoreLds(i,saved);
    return value;
}
uint2 guestMask(bool p,uint i) {
    uint word=WaveActiveBallot(p).x;
    uint peer=pickWord(word,i,(i&63u)^32u);
    return (i&32u) ? uint2(peer,word) : uint2(word,peer);
}
bool anyLane(bool p,uint i) {
    return any(guestMask(p,i)!=0u);
}
bool groupAny(bool p,uint i) {
    uint saved=saveLds(i);
    if(i==0) lds[0]=0;
    GroupMemoryBarrierWithGroupSync();
    if(p) InterlockedOr(lds[0],1u);
    GroupMemoryBarrierWithGroupSync();
    bool result=lds[0]!=0u;
    restoreLds(i,saved);
    return result;
}
uint firstActiveWord(uint v,bool a,uint i) {
    uint2 m=guestMask(a,i);
    uint k=m.x ? firstbitlow(m.x) : (m.y ? 32u+firstbitlow(m.y) : 0u);
    // Parked waves must still rendezvous. Their result has no consumer.
    return pickWord(v,i,k);
}
)";
}

bool Emitter::AppendGroupHelpers()
{
    const UINT wave=waveSize;
    // A reflected program requests [WaveSize(32)]. With two physical
    // halves, publish one ballot per host wave. The second barrier keeps
    // a later vote from reusing the slots while a peer is reading.
    const bool pinned=program.resources && out.directRegister==UINT_MAX;
    const bool groupVote=reduces && (!pinned || (wave==64 && threads>32));
    const bool groupLoop=runtimeLoop && threads>wave;
    const UINT waves=(threads+wave-1)/wave;
    const UINT hostWaves=(threads+31)/32;
    const UINT voteWords=groupVote ? (pinned ? hostWaves : waves) : 0;
    const UINT ballotWords=ballots ? (pinned ? hostWaves : 2*waves) : 0;
    // A single physical wave can read its first active lane directly.
    // Only a split Wave64 needs one (ballot, value) pair per half.
    const bool split=pinned && wave==64 && threads>32;
    const UINT firstWords=!firstActive ? 0 : !pinned ? waves+threads : split ? 2*hostWaves : 0;
    const UINT scratch=localWords+snapshots*threads+voteWords+ballotWords+
                       (exchange ? threads : 0)+firstWords;
    // anyLane finishes every read before returning. Reuse its slots at
    // the group latch. Bound the fixed OR and keep the one-word latch
    // when the allocation would otherwise displace guest LDS.
    const bool compactLoop=groupLoop && pinned && hostWaves<=4 &&
                           (groupVote || scratch+hostWaves<=8192);
    const UINT loopWords=compactLoop ? (groupVote ? 0 : hostWaves) : UINT(groupLoop);
    constexpr auto firstInWave=
        "uint firstActiveWord(uint v,bool a,uint i){uint m=WaveActiveBallot(a).x;"
        "return WaveReadLaneAt(v,select(m!=0u,uint(firstbitlow(m)),0u));}\n";
    if (scratch+loopWords>8192) {
        // For pinned wave32 the loop latch alone can exceed a full LDS.
        // Only thread zero borrows a word. Every host wave, including
        // an incomplete last wave, contributes its live-lane vote once.
        // All readers finish before the original word is restored.
        if (pinned && wave==32 && groupLoop && localWords && !snapshots &&
            !ballots && !exchange) {
            out.source="groupshared uint lds["+to_string(localWords)+"];\n";
            out.source+=R"(
bool anyLane(bool p,uint i){return WaveActiveAnyTrue(p);}
bool groupAny(bool p,uint i) {
    bool vote=WaveActiveAnyTrue(p);
    GroupMemoryBarrierWithGroupSync();
    uint saved=0u;
    if(i==0u) { saved=lds[0]; lds[0]=0u; }
    GroupMemoryBarrierWithGroupSync();
    if(vote && WaveIsFirstLane()) InterlockedOr(lds[0],1u);
    GroupMemoryBarrierWithGroupSync();
    bool result=lds[0]!=0u;
    GroupMemoryBarrierWithGroupSync();
    if(i==0u) lds[0]=saved;
    GroupMemoryBarrierWithGroupSync();
    return result;
}
)";
            if (firstActive) out.source+=firstInWave;
            return true;
        }
        if (!pinned || wave!=64 || threads%64 || localWords<threads || snapshots) return false;
        AppendBorrowedLds(out.source,localWords);
        return true;
    }
    if (groupVote && pinned) {
        out.source =
            "groupshared uint votes["+to_string(voteWords)+"];\n"
            "bool anyLane(bool p,uint i){uint w=(i>>6)*2u;bool a=WaveActiveAnyTrue(p);"
            "if(WaveIsFirstLane())votes[i>>5]=uint(a);GroupMemoryBarrierWithGroupSync();"
            "bool b=(votes[w]|votes[min(w+1u,"+Bits(hostWaves-1)+")])!=0u;"
            "GroupMemoryBarrierWithGroupSync();return b;}\n";
    } else if (groupVote) {
        out.source =
            "groupshared uint votes["+to_string(waves)+"];\n"
            "bool anyLane(bool p,uint i){uint w=i/"+Bits(wave)+";if((i&"+Bits(wave-1)+")==0)votes[w]=0;"
            "GroupMemoryBarrierWithGroupSync();if(p)InterlockedOr(votes[w],1u);"
            "GroupMemoryBarrierWithGroupSync();bool result=votes[w]!=0;"
            "GroupMemoryBarrierWithGroupSync();return result;}\n";
    } else if (reduces) {
        out.source = "bool anyLane(bool p,uint i){return WaveActiveAnyTrue(p);}\n";
    }
    if (exchange) out.source+="groupshared uint exchangeWords["+to_string(threads)+"];"
        "uint pickWord(uint v,uint i,uint k){exchangeWords[i]=v;GroupMemoryBarrierWithGroupSync();"
        "uint x=exchangeWords[(i&~"+Bits(wave-1)+")+k];GroupMemoryBarrierWithGroupSync();return x;}\n";
    if (ballots && pinned) out.source+="groupshared uint maskWords["+to_string(ballotWords)+"];"
        "uint2 guestMask(bool p,uint i){uint w=(i>>6)*2u;uint word=WaveActiveBallot(p).x;"
        "if(WaveIsFirstLane())maskWords[i>>5]=word;GroupMemoryBarrierWithGroupSync();"
        "uint2 m=uint2(maskWords[w],w+1u<"+Bits(hostWaves)+"?maskWords[min(w+1u,"+
        Bits(hostWaves-1)+")]:0u);GroupMemoryBarrierWithGroupSync();return m;}\n";
    else if (ballots) out.source+="groupshared uint maskWords["+to_string(ballotWords)+"];"
        "uint2 guestMask(bool p,uint i){uint w=(i/"+Bits(wave)+")*2u,l=i&"+Bits(wave-1)+";"
        "if(!l){maskWords[w]=0;maskWords[w+1]=0;}"
        "GroupMemoryBarrierWithGroupSync();if(p)InterlockedOr(maskWords[w+(l>>5)],1u<<(l&31u));"
        "GroupMemoryBarrierWithGroupSync();uint2 m=uint2(maskWords[w],maskWords[w+1]);"
        "GroupMemoryBarrierWithGroupSync();return m;}\n";
    if (compactLoop) {
        if (!groupVote) out.source+="groupshared uint votes["+to_string(hostWaves)+"];\n";
        out.source+="bool groupAny(bool a,uint i){bool b=WaveActiveAnyTrue(a);"
            "if(WaveIsFirstLane())votes[i>>5]=uint(b);GroupMemoryBarrierWithGroupSync();"
            "uint bits=votes[0]";
        for (UINT j=1;j<hostWaves;++j) out.source+="|votes["+to_string(j)+"]";
        out.source+=";GroupMemoryBarrierWithGroupSync();return bits!=0u;}\n";
    } else if (groupLoop) out.source+=
        "groupshared uint running;bool groupAny(bool a,uint i){if(i==0)running=0;"
        "GroupMemoryBarrierWithGroupSync();if(a)InterlockedOr(running,1u);"
        "GroupMemoryBarrierWithGroupSync();bool b=running!=0;GroupMemoryBarrierWithGroupSync();return b;}\n";
    else if (runtimeLoop) out.source+="bool groupAny(bool a,uint i){return anyLane(a,i);}\n";
    // A READFIRSTLANE on an empty EXEC reads guest lane zero. Keep both
    // wave intrinsics converged and select a real lane even for an empty
    // half. The last low half may have no partner in a short group.
    if (firstActive && split) out.source+="groupshared uint2 firstPairs["+to_string(hostWaves)+"];"
        "uint firstActiveWord(uint v,bool a,uint i){uint m=WaveActiveBallot(a).x;"
        "uint val=WaveReadLaneAt(v,select(m!=0u,uint(firstbitlow(m)),0u));"
        "if(WaveIsFirstLane())firstPairs[i>>5]=uint2(m,val);GroupMemoryBarrierWithGroupSync();"
        "uint w=(i>>6)*2u;uint2 lo=firstPairs[w],hi=firstPairs[min(w+1u,"+Bits(hostWaves-1)+")];"
        "GroupMemoryBarrierWithGroupSync();return select((lo.x==0u)&(hi.x!=0u),hi.y,lo.y);}\n";
    else if (firstActive && pinned) out.source+=firstInWave;
    else if (firstActive) out.source+="groupshared uint firstIndex["+to_string(waves)+"],"
        "firstWords["+to_string(threads)+"];uint firstActiveWord(uint v,bool a,uint i){"
        "uint w=i/"+Bits(wave)+";if(i%"+Bits(wave)+"==0)firstIndex[w]=0xffffffffu;"
        "firstWords[i]=v;GroupMemoryBarrierWithGroupSync();if(a)InterlockedMin(firstIndex[w],i);"
        "GroupMemoryBarrierWithGroupSync();uint k=firstIndex[w];"
        "uint x=firstWords[k<"+Bits(threads)+"?k:w*"+Bits(wave)+"];"
        "GroupMemoryBarrierWithGroupSync();return x;}\n";
    if (localWords) out.source+="groupshared uint lds["+to_string(localWords)+"];\n";
    return true;
}

// The directory maps 64 KiB pages to independent backing UAVs. Never
// assume neighbouring pages share a resource, even for a single node.
static void AppendGuestPages(std::string& source, UINT base)
{
    namespace cache=translated_shader_cache;
    static_assert(cache::kMemoryPageBytes==65536 && cache::kMemoryPageDirectoryPages==(1u<<21) &&
                  cache::kMemoryMaxCopies==4095 && cache::kMemoryFaultBufferDwords==4096);
    source+="ByteAddressBuffer guestDirectory:register(t"+to_string(cache::kSlotMemoryRegister)+
        ",space1);\nRWByteAddressBuffer guestFaults:register(u"+to_string(cache::kSlotFaultsRegister)+
        ",space1);\n#define guestBase ud"+to_string(base)+R"(
bool guestPage(uint2 va,uint bytes,out uint slot,out uint offset) {
    slot=offset=0u;
    uint page=(va.y<<16u)|(va.x>>16u), within=va.x&65535u;
    // The title arena starts at 4 GiB. A code-relative byte offset
    // can never name a title page, even if its low word is aligned.
    [branch] if (!va.y || va.y>=32u || page>=0x1fffffu ||
                 (within&3u) || bytes>65536u-within) return false;
    uint2 entry=guestDirectory.Load2(page*8u);
    uint copy=entry.x&0x7fffffffu;
    [branch] if (!copy || copy>4095u) {
        guestFaults.Store(4u*(1u+page%4095u),page);
        return false;
    }
    slot=guestBase+copy;
    offset=entry.y+within;
    [branch] if(slot<guestBase || offset<entry.y || (offset&3u)) return false;
    RWByteAddressBuffer backing=ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
    uint size;
    backing.GetDimensions(size);
    return offset<=size && bytes<=size-offset;
}
// Add unsigned SOFFSET first, then the sign-extended instruction
// displacement. The page lookup checks both words of the resulting VA.
uint2 guestAdd(uint2 va,uint extra,int displacement) {
    uint lo=va.x+extra;
    uint sum=lo+asuint(displacement);
    return uint2(sum,va.y+uint(lo<va.x)+uint(sum<lo)-uint(displacement<0));
}
bool guestLoad(uint2 va,uint count,out uint4 value) {
    uint slot,at;
    value=0u;
    uint first=min(count,(65536u-(va.x&65535u))>>2u);
    [branch] if (!guestPage(va,first*4u,slot,at)) return false;
    RWByteAddressBuffer head=ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
    [unroll] for(uint i=0;i<4;++i) if (i<first) value[i]=head.Load(at+4u*i);
    [branch] if(first<count) {
        va=guestAdd(va,first*4u,0);
        [branch] if (!guestPage(va,(count-first)*4u,slot,at)) return false;
        RWByteAddressBuffer tail=ResourceDescriptorHeap[NonUniformResourceIndex(slot)];
        [unroll] for(uint j=1;j<4;++j) if(j>=first && j<count) value[j]=tail.Load(at+4u*(j-first));
    }
    return true;
}
)";
}

bool Emitter::AppendComputeSource(UINT x, UINT y, UINT z)
{
    if (readsCode) {
        out.rejection={"code-table"};
        if (!AppendCodeTable(out.source)) return false;
    }
    // Root synthesis consumes this exact first-use order in register space 0.
    for (size_t i=0;i<out.samplers.size();++i) {
        const bool comparison=(out.samplers[i].filter&0x180)==0x80;
        out.source+=comparison ? "SamplerComparisonState " : "SamplerState ";
        out.source+="samp"+to_string(i)+":register(s"+to_string(i)+");\n";
    }
    AppendCubeHelper(out,out.source);
    if (snapshots) out.source += "groupshared uint lanes["+to_string(snapshots)+"]["+
                                 to_string(threads)+"];\n";
    const bool direct=out.directRegister!=UINT_MAX;
    namespace cache=translated_shader_cache;
    // Append after the guest SGPRs. These words have no SGPR index and
    // must not displace the original descriptor table or the UAV mask.
    const UINT memoryBase=UINT(out.inputs.size());
    if (out.guestMemory) {
        out.inputs.push_back({memoryBase,0,cache::kRootKindOther,cache::kUserMemoryBase,0});
        for (const auto& v:out.views) if (v.guestAddress) {
            if (v.kind!=Kind::Bvh || v.variableAddress) return false;
            for (UINT field:{cache::kUserViewAddressLo,cache::kUserViewAddressHi})
                out.inputs.push_back({UINT(out.inputs.size()),v.table,cache::kRootKindOther,field,v.ordinal*8u});
        }
        if (out.inputs.size()+cache::NativeUavMaskDwords(out.views)>cache::kMaxUserDataDwords) return false;
    }
    AppendValidationHelpers(out,out.source,translated_shader_cache::kRootDescriptorSpace);
    if (direct) {
        out.source+="RWByteAddressBuffer r0:register(u"+to_string(out.directRegister)+");\n";
    } else if (!out.inputs.empty()) {
        out.source+="cbuffer User:register(b0){";
        for (const auto& input : out.inputs) out.source+="uint ud"+to_string(input.index)+";";
        const UINT maskWords=translated_shader_cache::NativeUavMaskDwords(out.views);
        for (UINT i=0;i<maskWords;++i) out.source+="uint viewMask"+to_string(i)+";";
        out.source+="};\n";
    }
    out.source += native_shader::registerHelpers;
    if (out.guestMemory) AppendGuestPages(out.source,memoryBase);
    if (out.guestMemory || std::any_of(out.views.begin(),out.views.end(),[](const auto& view){ return view.kind==Kind::Bvh; }))
        out.source+=kBvhSource;
    if (out.guestMemory) out.source+=kBvhMemorySource;
    if (usesTruncation) out.source += native_shader::truncateHelper;
    const bool heapRead=out.directBufferRead || out.directTextureRead;
    AppendHeapHelpers(out,out.source,1);
    out.rejection={"view-declaration"};
    std::string declarations;
    UINT addressWord=memoryBase+1;
    for (size_t i=0; !direct && i<out.views.size(); ++i) {
        const auto& view=out.views[i];
        const auto type=view.kind;
        const auto input=std::find_if(out.inputs.begin(),out.inputs.end(),
            [&](const auto& arg){return arg.slot==view.table;});
        if (input==out.inputs.end() || type==Kind::None || type==Kind::DwordSrv) return false;
        if (view.guestAddress) {
            if (!out.guestMemory || input->rootKind!=cache::kRootKindTable) return false;
            declarations+="uint2 bvhAddress"+to_string(i)+"=uint2(ud"+to_string(addressWord)+
                ",ud"+to_string(addressWord+1)+");\n";
            addressWord+=2;
            continue;
        }
        if (type==Kind::RootSrv) {
            if (input->rootKind!=translated_shader_cache::kRootKindOther ||
                input->otherCode!=translated_shader_cache::kUserViewBias) return false;
            const auto slot=to_string(view.table), name="r"+to_string(i);
            out.source+="ByteAddressBuffer "+name+":register(t"+slot+",space"+
                to_string(translated_shader_cache::kRootDescriptorSpace)+");\n";
            declarations+="uint rootBias"+slot+"=ud"+to_string(input->index)+";\n";
            if (view.variableAddress) {
                // GetDimensions includes the padded prefix. Bounds in the
                // emitter are relative to the logical address, after bias.
                const auto size="rootBytes"+slot, bias="rootBias"+slot;
                declarations+="uint "+size+";"+name+".GetDimensions("+size+");"+
                    size+"-=min("+size+","+bias+");\n";
            }
            continue;
        }
        // A DwordSrv slot consumed both ways has one Structured and one
        // UintSrv entry. The typed entry stays in the primary bank; the
        // RAW entry uses the same bank offset as the live descriptor bridge.
        const bool twin=type==Kind::Structured && translated_shader_cache::HasNativeRawTwin(out.views,view);
        const UINT offset=view.ordinal+(twin ? stride_layout::rawTwinBase : 0u);
        const auto handle="ResourceDescriptorHeap[(ud"+to_string(input->index)+
                          ">>5)+"+to_string(offset)+"]";
        if (view.floatChannels) {
            const auto suffix=view.floatChannels==1 ? std::string{} : to_string(view.floatChannels);
            declarations+=(type==Kind::UintUav ? "RWBuffer<float" : "Buffer<float")+
                           suffix+"> r"+to_string(i)+"="+handle+";\n";
            continue;
        }
        if (type==Kind::UintUav) {
            out.source+=BufferStoreHelper(view,i,handle);
            if (view.alternateUav) continue;
        }
        if (type==Kind::Constants) declarations+="ConstantBuffer<Constants> ";
        else if (type==Kind::Structured || type==Kind::Bvh) declarations+="ByteAddressBuffer ";
        else if (type==Kind::UintSrv) declarations+="Buffer<uint> ";
        else if (type==Kind::BufferUav) declarations+="RWByteAddressBuffer ";
        else if (type==Kind::UintUav) declarations+="RWBuffer<uint> ";
        else {
            if (!DeclareImage(UINT(i),handle,declarations)) return false;
            continue;
        }
        declarations+="r"+to_string(i)+"="+handle+";\n";
        if (type==Kind::Structured || type==Kind::BufferUav) DeclareRecordCount(UINT(i),declarations);
    }
    if (!direct && program.resources) out.source+="[WaveSize(32)]";
    const auto [hx,hy,hz]=out.hostGroup;
    out.source +=
        "[numthreads("+to_string(hx)+","+to_string(hy)+","+to_string(hz)+")]"
        "void main(uint3 group:SV_GroupID,uint3 local:SV_GroupThreadID,uint lane:SV_GroupIndex){\n"
        "uint s[106],v[256]=(uint[256])0,jump=0,m0;bool mask[108],scc=false,active=true;mask[106]=false;\n";
    if (heapRead) out.source+="uint heapOffset[26];\n";
    for (UINT i=1;i<=imageSnapshots;++i)
        out.source+="uint4 savedImage"+to_string(i)+";bool savedExec"+to_string(i)+"=false;\n";
    if (relativeDestinations.any()) out.source+="uint relativeWritten[8]=(uint[8])0;\n";
    if (bitMasks.any())
        for (UINT reg=0;reg<256;++reg)
            if (bitMasks[reg]) out.source+="uint "+DefinedBits(reg)+"=0u;\n";
    if (tracksLaneWrites) out.source+="uint laneWritten[8]=(uint[8])0;\n";
    if (quadLanes || out.hostGroup!=out.group) {
        // As in LARP thread_id, assign guest coordinates in physical
        // lane order. A 2D host quad need not contain four consecutive
        // SV_GroupIndex values. Keep the original PSV group dimensions.
        out.source+="lane=(WaveReadLaneFirst(lane)&~31u)+WaveGetLaneIndex();"
            "local=uint3(lane%"+Bits(x)+",(lane/"+Bits(x)+")%"+Bits(y)+",lane/"+Bits(x*y)+");\n";
    }
    if (out.hostGroup!=out.group)
        out.source+="active=lane<"+Bits(x*y*z)+";\n";
    // A later wider load on this same view requires a component
    // selector. An initially untyped X also needs a bit-preserving
    // conversion. Other views retain their original compiler input.
    constexpr std::string_view cast="asuint(";
    const auto needed=[&](const TypedUse& use) {
        return use.selector!=UINT_MAX ? joinedTyped.test(use.view) :
               out.views[use.view].floatChannels>use.width;
    };
    const auto selector=[&](const TypedUse& use) {
        return S(use.selector)+"="+Bits(use.view)+";\n";
    };
    auto bytes=out.source.size()+declarations.size()+body.size()+1;
    for (const auto& use:typedUses) if (needed(use))
        bytes+=use.selector!=UINT_MAX ? selector(use).size() : use.width ? use.width+1 : cast.size()+3;
    if (bytes>kMaxNativeSourceBytes) {
        out.rejection={"source-size"};
        return false;
    }
    out.source.reserve(bytes);
    out.source += declarations;
    size_t cursor=0;
    for (const auto& use:typedUses) {
        if (!needed(use)) continue;
        out.source.append(body,cursor,use.begin-cursor);
        if (use.selector!=UINT_MAX) out.source+=selector(use);
        else if (use.width) out.source.append(".xyzw",use.width+1);
        else {
            out.source+=cast;
            out.source.append(body,use.begin,use.end-use.begin);
            out.source+=".x)";
        }
        cursor=use.end;
    }
    out.source.append(body,cursor);
    out.source += '}';
    out.rejection={};
    return true;
}

} // namespace pc_compat::compute_detail::rdna

namespace pc_compat::compute_detail {

using native_shader::Bytes;

bool LowerImageProgram(const native_shader::Program& program, Bytes psv, Bytes root, ImageProgram& out, Bytes container)
{
    out.rejection={"group"};
    UINT config=0, flags=0;
    if (!ReadPod(program.io,36,config) || !ReadPod(program.io,40,out.group) ||
        !ReadPod(program.payload,program.record+20,flags)) return false;
    const auto [x,y,z]=out.group;
    if (!x || !y || !z || x>1024 || y>1024 || z>64 || x*y*z>1024) return false;
    out.rejection={"bindings"};
    if (!ReadImageBindings(program,psv,root,out,container)) return false;
    const auto emit=[&](ImageProgram& image,const ImageProgram* previous=nullptr) {
        image.rejection={"user-data"};
        const UINT wave=(flags&32) ? 32 : 64;
        {
            rdna::Emitter emitter{program,image};
            if (emitter.Run(config,wave)) return true;
            if (std::string_view(image.rejection.stage)!="source-size" ||
                emitter.schedule.loops.empty() || !emitter.schedule.scalarEdges.empty() ||
                !program.resources || image.directRegister!=UINT_MAX || emitter.threads>wave)
                return false;
        }
        // Never change existing compiler inputs. Retry an oversized
        // schedule from original binding metadata, before any first-pass
        // declarations, waits or descriptor identities were published.
        ImageProgram compact{};
        compact.group=image.group;
        if (!ReadImageBindings(program,psv,root,compact,container,previous)) return false;
        rdna::Emitter emitter{program,compact};
        emitter.sharedLoops=true;
        const bool ok=emitter.Run(config,wave);
        image=std::move(compact);
        return ok;
    };
    if (emit(out)) return true;
    if (out.unusedViews.none()) return false;
    // Regenerate compact selectors and user words from the original input.
    // The retry has the same coverage gates and cannot request another pass.
    ImageProgram live{};
    live.group=out.group;
    if (!ReadImageBindings(program,psv,root,live,container,&out)) return false;
    if (!emit(live,&out)) {
        out.rejection=live.rejection;
        return false;
    }
    if (!SameImageSamplers(out,live)) {
        out.rejection={"sampler-coverage"};
        return false;
    }
    out=std::move(live);
    return true;
}
} // namespace pc_compat::compute_detail
