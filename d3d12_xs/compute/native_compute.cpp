#include "compute_internal.h"
#include "native_image.h"
#include "../../common/sha256.h"
#include "../translated/native_program.h"

namespace pc_compat::compute_detail {
namespace {

using Bytes = std::span<const uint8_t>;
using HostCode = std::shared_ptr<const std::vector<uint8_t>>;

struct Store {
    UINT offset = 0, width = 0;
    std::array<UINT, 4> values{};
};

struct ComputeProgram {
    std::array<UINT, 3> group{};
    UINT slot = 0, reg = 0, bindingStride = 0, endByte = 0;
    std::vector<Store> stores;
    bool indexed = false;
};

// A root layout lists *all* table ranges and static samplers. Only the
// used-resource entry describes which descriptor the shader dereferences.
bool DecodeBinding(const native_shader::Program& program, UINT users, UINT& table, ComputeProgram& ir)
{
    const auto p = program.payload;
    const auto r = program.record;
    uint64_t layout = 0, used = 0;
    UINT ranges = 0;
    if (program.resources != 1 || !ReadPod(p, r + 40, layout) || !ReadPod(p, r + 48, used) ||
        !ReadPod(p, r + 56, ranges) || !ranges) return false;
    const auto start = static_cast<size_t>(program.code.data() - p.data());
    const auto overlapsCode = [&](uint64_t offset, uint64_t bytes) {
        return offset < r + 136 || (offset < start + program.code.size() && offset + bytes > start);
    };
    const uint64_t layoutSize = ranges * 20ull;
    if (overlapsCode(layout, layoutSize) || overlapsCode(used, 20) ||
        (layout < used + 20 && used < layout + layoutSize)) return false;

    std::array<UINT, 5> binding{};
    if (!ReadPod(p, used, binding) || binding[0] != 0x303 || binding[1] ||
        (binding[4] & 0xff0000ff) != 4) return false;
    table = (binding[4] >> 8) & 255;
    if (table >= users) return false;
    ir.slot = binding[4] >> 16;
    ir.reg = binding[2];
    ir.bindingStride = binding[3];
    bool found = false;
    for (UINT i = 0; i < ranges; ++i) {
        std::array<UINT, 5> range{};
        if (!ReadPod(p, layout + 20ull * i, range)) return false;
        if (range[0] != 3 || range[1] || range[3] != ir.reg ||
            range[4] != binding[4] >> 8) continue;
        if (found || range[2] != 1) return false;
        found = true;
    }
    return found;
}

enum class Origin { Undefined, Constant, Table, Descriptor };
struct Scalar {
    Origin origin = Origin::Undefined;
    UINT bits = 0;
};

bool Decode(const native_shader::Program& program, ComputeProgram& ir)
{
    const auto code = program.code;
    UINT config = 0;
    if (!ReadPod(program.io, 36, config) || !ReadPod(program.io, 40, ir.group)) return false;
    const auto [x, y, z] = ir.group;
    if (!x || !y || !z || x > 1024 || y > 1024 || z > 64 || x*y*z > 1024) return false;

    // Track the origin through s_mov_b32, including aliases overwritten
    // by the descriptor load itself. Never treat a runtime pointer as data.
    std::array<Scalar, 106> sgpr{};
    if (program.resources) {
        UINT table = 0;
        if (x*y*z != 1 || !DecodeBinding(program, (config >> 1) & 31, table, ir)) return false;
        sgpr[table].origin = Origin::Table;
    }
    std::array<UINT, 256> vgpr{};
    std::array<bool, 256> initialized{};
    bool loading = false, ready = false, ended = false;
    for (size_t at = 0; at < code.size(); at += 4) {
        UINT op = 0, operand = 0;
        if (!ReadPod(code, at, op)) return false;
        if (ended) {
            if (op != 0xbf9f0000) return false; // s_code_end padding
        } else if (op == 0xbf810000) {
            ended = true;
        } else if ((op & 0xffff0000) == 0xd5800000) {
            if (!native_shader::SkipVectorNop(code, at)) return false;
        } else if ((op & 0xffff0000) == 0xbfa00000 || (op & 0xffff0000) == 0xbf800000) {
            continue;
        } else if ((op & 0xff80ff00) == 0xbe800300 || (op & 0xfe01fe00) == 0x7e000200) {
            const bool scalar = (op >> 31) != 0;
            const UINT src = op & (scalar ? 255 : 511);
            const UINT dst = scalar ? (op >> 16) & 127 : (op >> 17) & 255;
            Scalar value{Origin::Constant};
            if (src < sgpr.size()) {
                value = sgpr[src];
                if (value.origin == Origin::Undefined || value.origin == Origin::Descriptor) return false;
            } else if (src == 255) {
                if (!ReadPod(code, at + 4, value.bits)) return false;
                at += 4;
            } else if (src >= 256 && initialized[src - 256]) {
                value.bits = vgpr[src - 256];
            } else if (!native_shader::InlineBits(src, value.bits)) return false;
            if (scalar) {
                if (dst >= sgpr.size() || sgpr[dst].origin == Origin::Descriptor) return false;
                sgpr[dst] = value;
            } else {
                if (value.origin != Origin::Constant) return false;
                vgpr[dst] = value.bits;
                initialized[dst] = true;
            }
        } else if ((op & 0xffffe000) == 0xf4080000) {
            const UINT base = (op & 63) * 2, dst = (op >> 6) & 127;
            if (loading || !ReadPod(code, at + 4, operand) || operand != 0xfa000000 ||
                base + 1 >= sgpr.size() || sgpr[base].origin != Origin::Table ||
                sgpr[base+1].origin != Origin::Constant || sgpr[base+1].bits ||
                (dst & 3) || dst + 4 > sgpr.size()) return false;
            for (UINT i = 0; i < 4; ++i) sgpr[dst+i] = {Origin::Descriptor, i};
            loading = true;
            at += 4;
        } else if (op == 0xbf8cc07f && loading) {
            ready = true; // s_waitcnt lgkmcnt(0)
        } else if ((op & 0xfff0f000) == 0xe0700000) {
            // Offset-only BUFFER_STORE_DWORD{,X2,X4,X3}. Snapshot all
            // components before a later instruction reuses any VGPR.
            if (!ready || !ReadPod(code, at + 4, operand) ||
                (operand & 0xffe000ff) != 0x80000000 || (op & 3)) return false;
            const UINT resource = ((operand >> 16) & 31) * 4;
            if (resource >= sgpr.size() || sgpr[resource].origin != Origin::Descriptor) return false;
            constexpr UINT widths[] = {1, 2, 4, 3};
            Store store{op & 4095, widths[(op >> 18) & 3]};
            const UINT base = (operand >> 8) & 255;
            if (base + store.width > 256) return false;
            for (UINT i = 0; i < store.width; ++i) {
                if (!initialized[base + i]) return false;
                store.values[i] = vgpr[base + i];
            }
            ir.endByte = (std::max)(ir.endByte, store.offset + store.width * 4);
            ir.stores.push_back(store);
            at += 4;
        } else {
            return false;
        }
    }
    return ended && (program.resources ? !ir.stores.empty() : !loading);
}

// Guest PSV0 carries the logical resource type. FSSM specifies the
// physical table, offset and user SGPR actually used by the instruction.
// Structured stores must fit within the first element. The bridge converts
// the view to bytes and retains the original stride for dispatch validation.
bool ResolveStore(Bytes psv, Bytes root, ComputeProgram& ir)
{
    if (!ir.endByte) return true;
    if (psv.empty()) {
        // Without reflection, only the exact direct register ABI is known.
        const NativeTableRange range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0, ir.reg};
        return ir.bindingStride == 1 && ir.reg != UINT_MAX && HasComputeTableRanges(root, ir.slot, {&range,1});
    }

    UINT infoSize = 0, count = 0, size = 0;
    if (!ReadPod(psv, 0, infoSize) || infoSize < 48 || infoSize > psv.size() - 4 ||
        psv[28] != 5 || ir.group != ParseGuestComputePsv0ThreadGroupDimensions(psv)) return false;
    const size_t at = 4ull + infoSize;
    std::array<UINT, 6> binding{};
    if (!ReadPod(psv, at, count) || count != 1 ||
        !ReadPod(psv, at + 4, size) || size != sizeof(binding) ||
        !ReadPod(psv, at + 8, binding) || binding[2] != ir.reg || binding[3] != ir.reg ||
        binding[5]) return false;
    const NativeTableRange range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, binding[1]};
    if (!HasComputeTableRanges(root, ir.slot, {&range,1})) return false;
    if (binding[0] == 7 && binding[4] == 11) {
        if (ir.bindingStride != 1) return false;
    } else if (binding[0] == 8 && binding[4] == 12) {
        if (!ir.bindingStride || ir.bindingStride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
            ir.bindingStride % 4 || ir.endByte > ir.bindingStride) return false;
    } else return false;
    ir.indexed = true;
    return true;
}

std::string Emit(const ComputeProgram& ir)
{
    using std::to_string;
    std::string text;
    if (ir.indexed) {
        text = "cbuffer User:register(b0) { uint tableBytes; };\n";
    } else if (ir.endByte) {
        text = "RWByteAddressBuffer dst:register(u" + to_string(ir.reg) + ");\n";
    }
    text += "[numthreads(" + to_string(ir.group[0]) + "," + to_string(ir.group[1]) +
        "," + to_string(ir.group[2]) + ")]void main(){";
    if (ir.indexed) {
        // The recording layer packs the resolved heap slot in guest bytes.
        text += "RWByteAddressBuffer dst=ResourceDescriptorHeap[tableBytes >> 5];";
    }
    for (const auto& store : ir.stores) {
        const auto suffix = store.width > 1 ? to_string(store.width) : "";
        text += "dst.Store" + suffix + "(" + to_string(store.offset) + ",uint" + suffix + "(";
        for (UINT i = 0; i < store.width; ++i)
            text += (i ? "," : "") + to_string(store.values[i]) + "u";
        text += "));";
    }
    return text + "}";
}

} // namespace

HRESULT TranslateNativeCompute(ID3D12Device* device, const ParsedDxbcChunks& chunks, Bytes root,
    ComputeShaderInspection& inspection, NativeComputeOutput& out)
{
    namespace cache = translated_shader_cache;
    const Bytes part = chunks.dxilChunk;
    if (root.empty()) return DXGI_ERROR_UNSUPPORTED;
    native_shader::Program program{};
    const auto unpacked = native_shader::Unpack(part, native_shader::Stage::Compute, program);
    if (FAILED(unpacked)) return unpacked;
    ComputeProgram ir{};
    ImageProgram image{};
    // Select by the declared resource classes before lowering. A rejected
    // image instruction never falls through to the constant store emitter.
    UINT type = 0;
    uint64_t used = 0;
    const bool texture = program.resources && ReadPod(program.payload, program.record+48, used) &&
        ReadPod(program.payload, used+16, type) && (program.resources>1 || (type&255)==8);
    if (texture) {
        if (!LowerImageProgram(program, chunks.psv0Chunk, root, image)) return DXGI_ERROR_UNSUPPORTED;
        ir.indexed = true;
        ir.slot = image.table;
        ir.group = image.group;
    } else if (!Decode(program, ir) || !ResolveStore(chunks.psv0Chunk, root, ir)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (inspection.guestThreadGroupDimensions != std::array<UINT, 3>{} &&
        inspection.guestThreadGroupDimensions != ir.group) return DXGI_ERROR_UNSUPPORTED;

    HostCode host;
    const auto hr = native_shader::Compile(texture ? std::move(image.source) : Emit(ir),
                                           native_shader::Stage::Compute, ir.indexed, host);
    if (FAILED(hr)) return hr;
    out.code = {host, *host};
    if (ir.indexed) {
        auto plan = std::make_shared<cache::TranslatedComputePlan>();
        const auto slot = static_cast<uint8_t>(ir.slot);
        if (texture) plan->nativeImageViews = std::move(image.views);
        else plan->nativeStore = {ir.bindingStride, ir.endByte, slot};
        plan->threadGroupDimensions = ir.group;
        plan->sourceSha256 = ComputeSha256Array(part.data(), part.size());
        cache::TranslatedShaderRecord stage{};
        stage.dxil = out.code;
        stage.userDataDwords = 1;
        stage.userData.push_back({0, slot, cache::kRootKindTable});
        if (texture) {
            stage.staticSamplers = std::move(image.samplers);
            stage.tableSpans.push_back({slot, (image.flags & kShaderTableAccessCbv) != 0,
                static_cast<UINT>(plan->nativeImageViews.size()), static_cast<uint8_t>(image.flags)});
        } else {
            stage.tableSpans.push_back({slot, false, 1, kShaderTableAccessClassified | kShaderTableAccessBufferUav});
        }
        // Access is confined to the leased table, never an arbitrary heap index.
        stage.featureMask = cache::kFeatPreciseDirectHeapClass | cache::kFeatUavWriteKinds |
                            (texture ? cache::kFeatTextureUavWrite : cache::kFeatBufferUavWrite);
        plan->featureMask = stage.featureMask;
        const cache::StageSynthesisInput stages[]{{&stage, D3D12_SHADER_VISIBILITY_ALL}};
        const auto rootHr = cache::SynthesizeTranslatedRootSignatureWithStrides(
            device, stages, false, plan->rootDescriptors, out.root.GetAddressOf(), &plan->strides,
            &plan->memory, nullptr, nullptr, nullptr, &out.rootBytes);
        if (FAILED(rootHr)) return rootHr;
        plan->cs = cache::MakeTranslatedStagePlan(stage, 0);
        if (!plan->cs.psv0.parsed || plan->cs.psv0.threadGroupDimensions != ir.group)
            return DXGI_ERROR_UNSUPPORTED;
        out.plan = std::move(plan);
    }
    inspection.guestThreadGroupDimensions = ir.group;
    inspection.disposition = ComputeTranslationDisposition::TranslatedNativeCompute;
    return S_OK;
}
} // namespace pc_compat::compute_detail
