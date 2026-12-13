#include "compute_internal.h"
#include "../../common/sha256.h"
#include "../translated/compute_shader_compiler.h"
#include "../../third_party/libdeflate/include/libdeflate.h"

#include <functional>
#include <mutex>
#include <unordered_map>

namespace pc_compat::compute_detail {
namespace {

using Bytes = std::span<const uint8_t>;
using HostCode = std::shared_ptr<const std::vector<uint8_t>>;

struct ComputeProgram {
    std::array<UINT, 3> group{};
    UINT slot = 0, reg = 0, offset = 0, width = 0;
    std::array<UINT, 4> values{};
    UINT bindingStride = 0;
    bool indexed = false;
};

// FSSM offsets are relative to the payload, never the compressed stream.
// This frontend accepts one compute record, with no other hardware stages.
bool Decode(Bytes stream, ComputeProgram& ir)
{
    uint32_t version = 0;
    uint64_t length = 0, slots = 0, record = 0;
    if (stream.size() < 16 || std::memcmp(stream.data(), "FSSM", 4) ||
        !ReadPod(stream, 4, version) || version != 0x101 ||
        !ReadPod(stream, 8, length) || length != stream.size() - 16) return false;
    const Bytes p = stream.subspan(16);
    if (!ReadPod(p, 0, slots) || slots != 6 || !ReadPod(p, 96, record) ||
        record < 104 || !ContainsRange(p.size(), record, 136)) return false;
    for (size_t i : {8, 16, 24, 32, 40, 48, 72}) {
        uint64_t other = 0;
        if (!ReadPod(p, i, other) || other != 0xdeadbeefdeadbeefull) return false;
    }
    uint64_t start = 0, size = 0, layout = 0, used = 0;
    UINT ranges = 0, resources = 0, lds = 0;
    ReadPod(p, record, start);
    ReadPod(p, record + 8, size);
    ReadPod(p, record + 40, layout);
    ReadPod(p, record + 48, used);
    ReadPod(p, record + 56, ranges);
    ReadPod(p, record + 60, resources);
    ReadPod(p, record + 76, lds);
    ReadPod(p, record + 124, ir.group);
    const auto [x, y, z] = ir.group;
    if (!x || !y || !z || x > 1024 || y > 1024 || z > 64 || x*y*z > 1024 || lds ||
        !size || size % 4 || start < record + 136 || !ContainsRange(p.size(), start, size) ||
        (ranges && !ContainsRange(p.size(), layout, ranges * 20ull)) ||
        (resources && !ContainsRange(p.size(), used, resources * 20ull))) return false;

    const Bytes code = p.subspan(start, size);
    std::array<UINT, 256> vgpr{};
    std::array<bool, 256> initialized{};
    bool highZero = false, loading = false, ready = false, ended = false;
    for (size_t at = 0; at < size; at += 4) {
        UINT op = 0, operand = 0;
        if (!ReadPod(code, at, op)) return false;
        if (ended) {
            if (op != 0xbf9f0000) return false; // s_code_end padding
        } else if (op == 0xbf810000) {
            ended = true;
        } else if ((op & 0xffff0000) == 0xd5800000) {
            // Extended v_nop can carry a literal in the ignored operands.
            if (!ReadPod(code, at + 4, operand)) return false;
            at += 4;
            if ((operand & 511) == 255 || ((operand >> 9) & 511) == 255 ||
                ((operand >> 18) & 511) == 255) at += 4;
        } else if ((op & 0xffff0000) == 0xbfa00000 || (op & 0xffff0000) == 0xbf800000) {
            continue; // s_inst_prefetch / s_nop have no value result
        } else if (op == 0xbe850380) {
            highZero = true; // s_mov_b32 s5, 0
        } else if ((op & 0xfe01fe00) == 0x7e000200) {
            const UINT src = op & 511, dst = (op >> 17) & 255;
            if (src >= 128 && src <= 192) vgpr[dst] = src - 128;
            else if (src >= 193 && src <= 208) vgpr[dst] = 192u - src;
            else if (src == 255 && ReadPod(code, at + 4, vgpr[dst])) at += 4;
            else return false;
            initialized[dst] = true;
        } else if (op == 0xf4080002) {
            // s_load_dwordx4 s[0:3], s[4:5], 0. Require a matching table
            // range and used-resource declaration before treating it as a UAV.
            if (!highZero || loading || !ReadPod(code, at + 4, operand) || operand != 0xfa000000 ||
                resources != 1 || ranges != 1 || x*y*z != 1) return false;
            std::array<UINT, 5> range{}, binding{};
            ReadPod(p, layout, range);
            ReadPod(p, used, binding);
            if (layout < record + 136 || used < record + 136 ||
                (layout + 20 > start && layout < start + size) ||
                (used + 20 > start && used < start + size) ||
                range[0] != 3 || range[1] || range[2] != 1 || (range[4] & 0xffff00ff) != 4 ||
                binding[0] != 0x303 || binding[1] || binding[2] != range[3] ||
                binding[4] != ((range[4] << 8) | 4)) return false;
            ir.bindingStride = binding[3];
            ir.reg = range[3];
            ir.slot = range[4] >> 8;
            loading = true;
            at += 4;
        } else if (op == 0xbf8cc07f && loading) {
            ready = true; // s_waitcnt lgkmcnt(0)
        } else if ((op & 0xfff0f000) == 0xe0700000) {
            // Offset-only BUFFER_STORE_DWORD{,X2,X4,X3}. No address VGPR,
            // format conversion, coherency override or dynamic scalar offset.
            if (!ready || ir.width || !ReadPod(code, at + 4, operand) ||
                (operand & 0xffff00ff) != 0x80000000 || (op & 3)) return false;
            constexpr UINT widths[] = {1, 2, 4, 3};
            ir.width = widths[(op >> 18) & 3];
            ir.offset = op & 4095;
            const UINT base = (operand >> 8) & 255;
            if (base + ir.width > 256) return false;
            for (UINT i = 0; i < ir.width; ++i) {
                if (!initialized[base + i]) return false;
                ir.values[i] = vgpr[base + i];
            }
            at += 4;
        } else {
            return false; // no partial compilation or substitute shader
        }
    }
    return ended && (ir.width ? resources == 1 : !resources && !loading);
}

// Guest PSV0 carries the logical resource type. FSSM specifies the
// physical table, offset and user SGPR actually used by the instruction.
// Structured stores must fit within the first element. The bridge converts
// the view to bytes and retains the original stride for dispatch validation.
bool ResolveStore(Bytes psv, Bytes root, ComputeProgram& ir)
{
    if (!ir.width) return true;
    if (psv.empty()) {
        // Without reflection, only the exact direct register ABI is known.
        return ir.bindingStride == 1 && HasComputeUavTable(root, ir.slot, 0, ir.reg, true);
    }

    UINT infoSize = 0, count = 0, size = 0;
    if (!ReadPod(psv, 0, infoSize) || infoSize < 48 || infoSize > psv.size() - 4 ||
        psv[28] != 5 || ir.group != ParseGuestComputePsv0ThreadGroupDimensions(psv)) return false;
    const size_t at = 4ull + infoSize;
    std::array<UINT, 6> binding{};
    if (!ReadPod(psv, at, count) || count != 1 ||
        !ReadPod(psv, at + 4, size) || size != sizeof(binding) ||
        !ReadPod(psv, at + 8, binding) || binding[2] != ir.reg || binding[3] != ir.reg ||
        binding[5] || !HasComputeUavTable(root, ir.slot, binding[1], ir.reg, false)) return false;
    if (binding[0] == 7 && binding[4] == 11) {
        if (ir.bindingStride != 1) return false;
    } else if (binding[0] == 8 && binding[4] == 12) {
        if (!ir.bindingStride || ir.bindingStride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
            ir.bindingStride % 4 || ir.offset + ir.width * 4 > ir.bindingStride) return false;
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
    } else if (ir.width) {
        text = "RWByteAddressBuffer dst:register(u" + to_string(ir.reg) + ");\n";
    }
    text += "[numthreads(" + to_string(ir.group[0]) + "," + to_string(ir.group[1]) +
        "," + to_string(ir.group[2]) + ")]void main(){";
    if (ir.indexed) {
        // The recording layer packs the resolved heap slot in guest bytes.
        text += "RWByteAddressBuffer dst=ResourceDescriptorHeap[tableBytes >> 5];";
    }
    if (ir.width) {
        const auto suffix = ir.width > 1 ? to_string(ir.width) : "";
        text += "dst.Store" + suffix + "(" + to_string(ir.offset) + ",uint" + suffix + "(";
        for (UINT i = 0; i < ir.width; ++i)
            text += (i ? "," : "") + to_string(ir.values[i]) + "u";
        text += "));";
    }
    return text + "}";
}

// Key by the entire normalized input to DXC. This cache contains signed
// bytes only. Root compatibility is checked for every PSO, even on a hit.
HRESULT Compile(const std::string& source, bool indexed, HostCode& out)
{
    // Serialize identical misses, without blocking unrelated hits behind
    // a single DXC call. No background workers are needed.
    struct Shard {
        std::mutex mutex;
        std::unordered_map<std::string, HostCode> entries;
    };
    static std::array<Shard, 4> shards;
    auto& shard = shards[std::hash<std::string>{}(source) % shards.size()];
    std::lock_guard lock(shard.mutex);
    auto& cache = shard.entries;
    if (const auto it = cache.find(source); it != cache.end()) {
        out = it->second;
        return S_OK;
    }
    auto code = std::make_shared<std::vector<uint8_t>>();
    const auto hr = translated_shader_cache::owned_cpp_compute::CompileComputeSource(source, indexed, *code);
    if (FAILED(hr)) return hr;
    if (cache.size() >= 32) cache.erase(cache.begin());
    cache.emplace(source, code);
    out = std::move(code);
    return S_OK;
}
} // namespace

HRESULT TranslateNativeCompute(ID3D12Device* device, const ParsedDxbcChunks& chunks, Bytes root,
    ComputeShaderInspection& inspection, NativeComputeOutput& out)
{
    namespace cache = translated_shader_cache;
    const Bytes part = chunks.dxilChunk;
    NativePayload blob{};
    UINT program = 0, magic = 0, directoryStart = 0;
    if (root.empty() || !ReadPod(part, 0, program) || (program >> 16) != 5 ||
        !ReadPod(part, 8, magic) || magic != 0x4c495844 ||
        !ReadPod(part, 32, directoryStart) || directoryStart != 36 ||
        InspectNativeDirectory(part, &blob) != ComputeBytecodeFormat::ScarlettNativeProgram)
        return DXGI_ERROR_UNSUPPORTED;
    std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>
        decoder(libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
    if (!decoder) return E_OUTOFMEMORY;
    std::vector<uint8_t> bytes(blob.unpacked);
    size_t consumed = 0;
    ComputeProgram ir{};
    if (libdeflate_zlib_decompress_ex(decoder.get(), part.data() + blob.offset, blob.packed,
            bytes.data(), bytes.size(), &consumed, nullptr) != LIBDEFLATE_SUCCESS ||
        consumed != blob.packed || !Decode(bytes, ir) ||
        (inspection.guestThreadGroupDimensions != std::array<UINT, 3>{} &&
         inspection.guestThreadGroupDimensions != ir.group) ||
        !ResolveStore(chunks.psv0Chunk, root, ir)) return DXGI_ERROR_UNSUPPORTED;

    HostCode host;
    const auto hr = Compile(Emit(ir), ir.indexed, host);
    if (FAILED(hr)) return hr;
    out.code = {host, *host};
    if (ir.indexed) {
        auto plan = std::make_shared<cache::TranslatedComputePlan>();
        const auto slot = static_cast<uint8_t>(ir.slot);
        plan->nativeStore = {ir.bindingStride, ir.offset + ir.width * 4, slot};
        plan->threadGroupDimensions = ir.group;
        plan->sourceSha256 = ComputeSha256Array(part.data(), part.size());
        cache::TranslatedShaderRecord stage{};
        stage.dxil = out.code;
        stage.userDataDwords = 1;
        stage.userData.push_back({0, slot, cache::kRootKindTable});
        stage.tableSpans.push_back({slot, false, 1, kShaderTableAccessClassified | kShaderTableAccessBufferUav});
        // Access is confined to the leased table, never an arbitrary heap index.
        stage.featureMask = cache::kFeatPreciseDirectHeapClass | cache::kFeatUavWriteKinds |
                            cache::kFeatBufferUavWrite;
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
