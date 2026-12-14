#include "native_graphics_bindings.h"
#include "native_graphics_mesh.h"
#include "native_graphics_wave.h"

#include <algorithm>
#include <array>
#include <bit>
#include <mutex>
#include <string_view>

namespace pc_compat::native_shader {
namespace {

using compute_detail::ReadPod;
using compute_detail::rdna::Emitter;
using std::to_string;

// A patch slot describes an export instruction in code. A logical RTV
// number instead belongs to CB_SHADER_MASK and the output signature.
struct PixelExports {
    UINT slots=0, targets=0, depthKind=0;
    std::array<UINT,8> widths{}, masks{}, types{};
    bool depth=false;

    bool Prepare(Program& program, Bytes container)
    {
        const auto io=program.io;
        UINT mask=0, words=0, db=0;
        if (!ReadPod(io,0x13c,mask) || !ReadPod(io,0x138,db) ||
            !ReadPod(io,0x148,words) || words>10) return false;
        if (db&1) depthKind=65;
        std::array<UINT,8> starts{};
        for (UINT i=0;i<8;++i) {
            masks[i]=(mask>>(4*i))&15;
            types[i]=3; // A raw, untyped export uses the float output ABI.
            if (masks[i]) targets |= 1u<<i;
            const size_t entry=0x14c+404*i;
            auto& start=starts[i];
            if (!ReadPod(io,entry,start)) return false;
            if (start==UINT_MAX) continue;
            const auto bytes=words*4;
            const size_t patch=entry+4+9*40; // 32_ABGR, before render-target conversion
            if (!bytes || !compute_detail::ContainsRange(io.size(),patch,bytes) ||
                !compute_detail::ContainsRange(program.code.size(),start*4ull,bytes)) return false;
            for (UINT j=0;j<i;++j)
                if (starts[j]!=UINT_MAX && start<starts[j]+words && starts[j]<start+words) return false;
            const auto offset=program.code.data()-program.storage.data();
            std::memcpy(program.storage.data()+offset+start*4ull,io.data()+patch,bytes);
        }
        Bytes table;
        if (!translated_shader_cache::detail::FindDxbcChunk(container,"OSG1",table)) return true;
        UINT n=0, first=0, sig=0;
        if (!ReadPod(table,0,n) || !ReadPod(table,4,first) || first!=8 || n>9) return false;
        bool declaredDepth=false;
        for (UINT i=0;i<n;++i) {
            std::array<UINT,8> row{};
            if (!ReadPod(table,first+i*32,row)) return false;
            const UINT kind=row[3], index=row[2], channels=row[6]&255;
            if (row[0] || row[4]<1 || row[4]>3 || !channels || channels>15) return false;
            if (kind==65 || kind==67 || kind==68) {
                if (declaredDepth || !depthKind || row[4]!=3 || channels!=1) return false;
                declaredDepth=true;
                depthKind=kind;
                continue;
            }
            if (kind!=64 || index>=8 || row[5]!=index || (sig & (1u<<index))) return false;
            sig|=1u<<index;
            masks[index]&=channels;
            types[index]=row[4];
        }
        return sig==targets && declaredDepth==bool(depthKind);
    }

    bool Finish(std::string& args, std::string& body, GraphicsSignature& signature) const
    {
        // Some compilers emit dense physical slots even for a sparse
        // logical signature. Decide once over all exports, never per slot.
        if (!slots && !depth) return false;
        if (depth!=bool(depthKind)) return false;
        if (slots!=targets && slots!=(1u<<std::popcount(targets))-1) return false;
        UINT remaining=slots;
        for (UINT pending=targets;pending;pending&=pending-1) {
            const UINT target=std::countr_zero(pending), slot=std::countr_zero(remaining);
            remaining&=remaining-1;
            const UINT width=widths[slot], type=types[target];
            if (!width || (((1u<<width)-1)&~masks[target])) return false;
            const auto n=to_string(target);
            if (type==1) signature.uintTargets|=1u<<target;
            if (type==2) signature.intTargets|=1u<<target;
            if (!args.empty()) args+=",";
            args+="out "+std::string(type==1 ? "uint" : type==2 ? "int" : "float")+
                  to_string(width)+" color"+n+":SV_Target"+n;
            const auto value="exported"+to_string(slot);
            body+="color"+n+"="+(type==1 ? value : (type==2 ? "asint(" : "asfloat(")+value+")")+";\n";
        }
        if (depth) {
            if (!args.empty()) args+=",";
            args+="out float depth:";
            args+=depthKind==67 ? "SV_DepthGreaterEqual" : depthKind==68 ? "SV_DepthLessEqual" : "SV_Depth";
        }
        signature.colorTargets=targets;
        signature.writesDepth=depth;
        return true;
    }
};

// A pending P1 result cannot be consumed as a completed value. Keep it
// undefined until P2 for the same attribute and channel arrives.
bool Interpolate(Emitter& e, const GraphicsLinkage& link, UINT op,
                 std::array<UINT,256>& partial)
{
    const UINT dst=(op>>18)&255, src=op&255, step=(op>>16)&3;
    const UINT slot=(op>>10)&63, chan=(op>>8)&3, pair=slot*4+chan+1;
    if (slot>=link.rowCount || !(link.maskBySlot[slot]&(1u<<chan)) || e.state.pendingBuffer[dst])
        return false;
    const UINT row=link.rowBySlot[slot];
    if (partial[dst]!=(step==1 ? pair : 0)) return false;
    if (link.flat&(1u<<row)) {
        if (step!=2 || src!=2) return false; // P0, the provoking vertex
    } else {
        if (step>1 || src!=step || e.state.v[src] || partial[src]) return false;
        if (!step) {
            partial[dst]=pair;
            e.state.v.reset(dst);
            return true;
        }
        partial[dst]=0;
    }
    e.Put(dst,"asuint(attr"+to_string(row)+"."+ "xyzw"[chan]+")");
    return true;
}

// Graphics can share register ALU, descriptor SMEM and load operations.
// Compute-only lane numbering, group barriers, EXEC control flow and stores
// require different stage contracts and must never enter this straight line.
bool RegisterInstruction(Emitter& e, UINT op, PixelExecution* ps)
{
    const UINT family=op>>26;
    if (ps && ps->survivors!=UINT_MAX) {
        const bool wide=e.waveSize==64;
        if ((op>>16)==0xbf80) return true;
        if ((op>>16)==0xbf84) return ps->BranchNoSurvivors(e,op);
        if ((op>>16)==(wide ? 0x87feu : 0x877eu)) return ps->Intersect(e,op);
        if ((op>>8)==(wide ? 0xbefe04u : 0xbefe03u)) return ps->Move(e,op);
        return false;
    }
    if (!(op>>31) || family==0x35 || op>>16==0xcc20) {
        const UINT tag=op>>25;
        const UINT kind=family==0x35 ? (op>>16)&1023 : tag==63 ? 384+((op>>9)&255) :
                        tag==62 ? (op>>17)&255 : 256+tag;
        if (kind==0x182) {
            // READFIRSTLANE on a proven uniform VGPR is independent of
            // guest wave width and rasterization. Never substitute the
            // first host lane for a varying input or the mesh launch ABI.
            UINT source=op;
            if (family==0x35 && !ReadPod(e.code,e.pc*4,source)) return false;
            source&=511;
            const UINT dest=family==0x35 ? op&255 : (op>>17)&255;
            if (e.masked || (ps && !ps->flow.loops.empty()) || source<256 || !e.state.uniform[source-256] ||
                dest>=106 || e.state.pendingScalar[dest]) return false;
            if (ps) ps->saved[e.waveSize==64 ? dest&~1u : dest]=PixelExecution::Scope::Unknown;
        }
        if ((kind>=0x360 && kind<=0x366) || kind==0x377 || kind==0x378) return false;
        if (family!=0x35 && ((op&511)==233 || (op&511)==234 || (op&511)==250)) return false;
        if (kind<256 && (kind&16)) return ps && ps->Select(e,op);
        // An explicit predicate destination can clobber a saved EXEC.
        const bool predicate=kind<256 || kind==0x30f || kind==0x310 || kind==0x319 ||
                             (kind>=0x128 && kind<=0x12a);
        if (ps && predicate) {
            const bool sdwa=family!=0x35 && (op&511)==249;
            UINT dst=family!=0x35 ? 106 : kind<256 ? op&255 : (op>>8)&127;
            if (sdwa && kind<256) {
                UINT extra=0;
                if (!ReadPod(e.code,e.pc*4,extra)) return false;
                if (extra&0x8000) dst=(extra>>8)&127;
            }
            if (dst>106 || e.state.pendingScalar[dst] ||
                (e.waveSize==64 && e.state.pendingScalar[dst+1])) return false;
            if ((e.masked || !ps->flow.loops.empty()) && (dst!=106 || sdwa)) return false;
            if (e.masked) {
                if (!ps->join || kind>=256) return false;
                ps->selectedVcc=true;
            }
            ps->flow.Compare(e,op,kind,dst);
            ps->saved[dst]=PixelExecution::Scope::Unknown;
        }
        return e.Vector(op) && !e.exchange && !e.firstActive && !e.snapshots;
    }
    if (ps) {
        const bool wide=e.waveSize==64;
        if ((op>>16)==(wide ? 0x87eau : 0x876au) ||
            (!e.masked && (op>>23)==(wide ? 0x115u : 0x114u) && (op&255)==126)) {
            const UINT dst=(op>>16)&127;
            if (dst>=ps->saved.size()) return false;
            ps->saved[dst]=PixelExecution::Scope::Unknown;
            return ps->flow.MaskOperation(e,op);
        }
        if ((op>>8)==(wide ? 0xbeea04u : 0xbeea03u)) {
            ps->saved[106]=PixelExecution::Scope::Unknown;
            return ps->flow.MoveVcc(e,op&255);
        }
        if ((op>>17)==(0xbf86u>>1))
            return !ps->outstanding.any() && ps->flow.Branch(e,op);
        // The latch checks the identity of every incoming SGPR. Keep
        // EXEC and the rasterizer's helper scope stable across this flow.
        if (!ps->flow.loops.empty() && family!=0x38 && family!=0x3c && family!=0x3d &&
            (op>>16)!=0xbf8c && (op>>16)!=0xbf80) return false;
        const bool allowScopeChange=!ps->flow.Open();
        if ((op>>16)==0xd8d4) return allowScopeChange && ps->Swizzle(e,op);
        if ((op>>16)==0xbf88) return allowScopeChange && ps->BranchEmpty(e,op);
        if ((op>>23)==(wide ? 0x115u : 0x114u)) return allowScopeChange && ps->Exclude(e,op);
        if ((op&0xff80ff00)==(wide ? 0xbe800400u : 0xbe800300u) &&
            ((op&255)==126 || ((op>>16)&127)==126)) return allowScopeChange && ps->Move(e,op);
        if (op==(wide ? 0xbefe0a7eu : 0xbefe097eu)) return allowScopeChange && ps->Expand(e);
        if ((op>>16)==(wide ? 0x87feu : 0x877eu)) return allowScopeChange && ps->Intersect(e,op);
        if ((op>>16)==0xbf8c && ps->outstanding.any()) ps->Wait(e,op);
        if (e.masked && (op>>16)!=0xbf8c && (op>>16)!=0xbf80) return ps->SelectedLoad(e,op);
        if (ps->outstanding.any() && family==0x3d) return false;
    }
    if (family==0x3d || family==0x38 || (family==0x3c && ((op&0x1000) || (ps && !e.masked))) ||
        ((op>>30)==2 && (op>>28)!=11 && ((op>>16)&127)<106 &&
         (((op>>23)&127)==2 || ((op>>23)&127)==3 || ((op>>23)&127)==14 ||
          ((op>>23)&127)==16 || ((op>>23)&127)==30 || ((op>>23)&127)==32 ||
          ((op>>23)&127)==38 || ((op>>23)&127)==53)) ||
        (op>>16)==0xbf8c || (op>>16)==0xbfa0 || (op>>16)==0xbf80 ||
        ((op&0xff80ff00)==0xbe800300 && ((op>>16)&127)<106 && (op&255)!=126) ||
        (op>>23)==0x160)
        return e.Instruction(op) && !e.hasStore;
    return false;
}

bool Lower(Program& program, Stage stage, Bytes container, Bytes psv, std::string& source,
           UINT& varyingRows, GraphicsSignature& signature)
{
    const bool mesh=stage==Stage::Mesh, vertex=stage==Stage::Vertex, pixel=stage==Stage::Pixel;
    GraphicsLinkage link;
    PixelExports outputs;
    PixelExecution execution;
    MeshExports geometry;
    if (!link.Read(program.io,stage) ||
        (pixel && (!outputs.Prepare(program,container) || !execution.flow.Prepare(program.code)))) return false;
    compute_detail::ImageProgram resources;
    Emitter e{program,resources};
    e.pixelShader=pixel;
    UINT flags=0;
    source=registerHelpers;
    if (!ReadPod(program.payload,program.record+20,flags) || !GraphicsBindings(e,psv,stage,source,signature))
        return false;
    e.waveSize=(flags&32) ? 32 : 64;
    std::string args;
    if (vertex) {
        args="uint id:SV_VertexID,uint instance:SV_InstanceID";
        e.Put(0,"id");
        e.Put(3,"instance");
    } else if (mesh) {
        if (!geometry.Prepare(e,psv)) return false;
    } else {
        signature.readsPosition=(link.address&0xf00)!=0;
        args=link.PixelInputs(e);
    }
    bool ended=false, m0=false, dummy=false, position=false, fetched=false;
    std::array<UINT,256> partial{};
    UINT written=0;
    while (e.pc<program.code.size()/4) {
        if (pixel && !execution.Begin(e)) return false;
        const UINT op=e.Next();
        if (!e.valid || e.body.size()>compute_detail::rdna::kMaxNativeSourceBytes) return false;
        if (execution.flow.Open() && (op==0xbf810000 || (op>>26)==0x3e ||
            (op>>26)==0x32 || (op>>8)==0xbefc03)) return false;
        if (pixel && (op>>17)==(0xbf86u>>1) &&
            std::any_of(partial.begin(),partial.end(),[](UINT i){return i!=0;})) return false;
        if (ended) {
            if (op!=0xbf9f0000) return false;
            continue;
        }
        if (op==0xbf810000) {
            if (!execution.End(e,ended)) return false;
            continue;
        }
        if ((op&0xffffe000)==0xf8000000) {
            const UINT extra=e.Next(), slot=(op>>4)&63, mask=op&15;
            const UINT width=std::popcount(mask);
            if (!e.valid || (op&0x400) || !execution.Export(e,op)) return false;
            if (execution.nullPath) continue;
            if (!width || mask!=(1u<<width)-1) return false;
            std::string value="uint"+to_string(width)+"(";
            for (UINT i=0;i<width;++i) {
                if (i) value+=",";
                value+=e.Read(256+((extra>>(8*i))&255),0);
            }
            if (!e.valid) return false;
            value+=")";
            // Snapshot at EXP, before subsequent register writes.
            if (mesh && !geometry.vertices) return false;
            const auto output=mesh ? "if(lane<"+e.Bits(geometry.vertices)+")result[lane]." : std::string{};
            if (!pixel && slot>=32 && width==4) {
                if (slot==32 && !link.rows && !dummy) { dummy=true; continue; }
                if (!link.maskBySlot[slot-32]) return false;
                const auto row=link.rowBySlot[slot-32];
                if (written&(1u<<row)) return false;
                written|=1u<<row;
                e.body+=output+"attr"+to_string(row)+"=asfloat("+value+");\n";
            } else if (!pixel && slot==12 && width==4 && !position) {
                position=true;
                e.body+=output+"pos=asfloat("+value+");\n";
            } else if (mesh && slot==20 && width==1) {
                if (!geometry.ExportIndices(e,value)) return false;
            } else if (pixel && slot<8 && !outputs.widths[slot]) {
                outputs.slots|=1u<<slot;
                outputs.widths[slot]=width;
                e.body+="uint"+to_string(width)+" exported"+to_string(slot)+"="+value+";\n";
            } else if (pixel && slot==8 && width==1 && !outputs.depth) {
                outputs.depth=true;
                e.body+="depth=asfloat("+value+");\n";
            } else return false;
            continue;
        }
        if (vertex && op==0xbe842104) {
            // S_SWAPPC_B64 s[4:5],s[4:5] calls the input fetch program.
            if (fetched || !link.Fetch(program.io,container,e,args,signature)) return false;
            fetched=true;
            continue;
        }
        if (pixel && link.rows && (op&0xffffff00)==0xbefc0300 && (op&255)<106) {
            if (e.masked) return false;
            m0=true;
            continue;
        }
        if (pixel && (op>>26)==0x32) {
            if (e.masked || !m0 || !Interpolate(e,link,op,partial)) return false;
            continue;
        }
        if (!RegisterInstruction(e,op,pixel ? &execution : nullptr) &&
            !(mesh && geometry.Instruction(e,op))) return false;
        if (!e.valid) return false;
        // P1 values are deliberately absent from the definite-assignment
        // set. A write to any such register breaks the pair.
        for (UINT i=0;i<partial.size();++i) if (partial[i] && e.state.v[i]) return false;
    }
    if (!ended || execution.flow.Open() || e.accessed.count()!=resources.views.size() ||
        std::any_of(partial.begin(),partial.end(),[](UINT i){return i!=0;})) return false;
    if (!resources.directSamplerSlots.empty()) {
        Bytes sfi;
        UINT features=0;
        if (!pixel || !translated_shader_cache::detail::FindDxbcChunk(container,"SFI0",sfi) ||
            !ReadPod(sfi,0,features) || !(features&0x04000000u)) return false;
    }
    signature.layout.views=std::move(resources.views);
    signature.layout.samplers=std::move(resources.directSamplerSlots);
    if (vertex) {
        if (!position || written!=link.rows || fetched!=bool(link.fetchCount)) return false;
        if (link.rows) args+=","+link.Parameters(true);
        args+=",out float4 pos:SV_Position";
    } else if (mesh) {
        if (!geometry.indices || !position || written!=link.rows) return false;
    } else if (!outputs.Finish(args,e.body,signature)) return false;
    varyingRows=link.Key();
    source+=mesh ? geometry.Entry(link) : "void main("+args+")";
    constexpr std::string_view opening="{uint s[106],v[256],m0;bool mask[108],active=true,scc;\n";
    const auto bytes=source.size()+opening.size()+e.body.size()+1;
    if (bytes>compute_detail::rdna::kMaxNativeSourceBytes) return false;
    source.reserve(bytes);
    source+=opening;
    source+=e.body;
    source+='}';
    return true;
}

} // namespace

bool TranslateGraphics(const D3D12_SHADER_BYTECODE& bc, Stage stage, HostCode& out, UINT& varyingRows,
                       GraphicsSignature* signature) noexcept
try {
    out.reset();
    varyingRows=UINT_MAX;
    if (signature) *signature={};
    if (!bc.pShaderBytecode || (stage!=Stage::Vertex && stage!=Stage::Pixel && stage!=Stage::Mesh))
        return false;
    // Different streams routinely share a stage. A hash chooses a bucket,
    // but reuse requires equal stage and every byte of the guest container.
    // No caller pointer, root, PSO or device is retained by this cache.
    struct Entry {
        Stage stage{};
        std::string bytes;
        HostCode code;
        UINT rows = UINT_MAX;
        GraphicsSignature signature;
    };
    struct Bucket {
        std::mutex mutex;
        std::array<Entry, 4> entries;
        UINT next = 0;
    };
    static std::array<Bucket, 1024> buckets;
    const std::string_view bytes(static_cast<const char*>(bc.pShaderBytecode), bc.BytecodeLength);
    auto& bucket = buckets[std::hash<std::string_view>{}(bytes) % buckets.size()];
    const auto lookupLocked = [&] {
        for (const auto& entry : bucket.entries) {
            if (!entry.bytes.empty() && entry.stage == stage && bytes == entry.bytes) {
                varyingRows = entry.rows;
                if (signature) *signature=entry.signature;
                out = entry.code;
                return true;
            }
        }
        return false;
    };
    {
        const std::lock_guard lock(bucket.mutex);
        if (lookupLocked()) return out != nullptr;
    }
    // Collisions must not serialize decompression or DXC. Compile shares
    // identical sources and the second lookup prevents duplicate entries.
    const Bytes container{static_cast<const uint8_t*>(bc.pShaderBytecode), bc.BytecodeLength};
    const auto chunks = compute_detail::ParseDxbcContainer(container);
    Program program{};
    if (!chunks.valid) return false;
    const HRESULT hr = Unpack(chunks.dxilChunk, stage, program);
    if (FAILED(hr) && hr != DXGI_ERROR_UNSUPPORTED) return false;
    std::string source;
    UINT rows = UINT_MAX;
    HostCode code;
    GraphicsSignature io{};
    const bool supported = SUCCEEDED(hr) && Lower(program,stage,container,chunks.psv0Chunk,source,rows,io);
    // Cache deterministic rejections, never compiler or allocation failures.
    if (supported && FAILED(Compile(std::move(source), stage, !io.layout.samplers.empty(), code))) return false;
    if (bytes.size() + (code ? code->size() : 0) <= 8192) {
        Entry candidate{stage, std::string(bytes), code, rows, io};
        const std::lock_guard lock(bucket.mutex);
        if (lookupLocked()) return out != nullptr;
        bucket.entries[bucket.next++ % bucket.entries.size()] = std::move(candidate);
    }
    varyingRows = rows;
    if (signature) *signature=io;
    out = std::move(code);
    return supported;
} catch (...) {
    return false;
}

} // namespace pc_compat::native_shader
