#include "native_graphics_io.h"

#include <algorithm>
#include <array>
#include <bit>
#include <mutex>
#include <string_view>

namespace pc_compat::native_shader {
namespace {

using compute_detail::ReadPod;
using std::to_string;

// Use the raw 32-bit export patch recorded for this target. The unpatched
// stream may contain a packing instruction for a different render format.
bool PatchColorExport(Program& program)
{
    constexpr size_t patchTable = 0x14c, stride = 4 + 10 * 40;
    const auto io = program.io;
    UINT patchWords = 0, mask = 0;
    if (!ReadPod(io, 0x13c, mask) ||
        !mask || (mask & ~15u) || !ReadPod(io, 0x148, patchWords) || patchWords > 10)
        return false;
    for (size_t i = 0; i < 8; ++i) {
        const size_t slot = patchTable + i * stride;
        UINT begin = 0;
        if (!ReadPod(io, slot, begin)) return false;
        if (begin == UINT_MAX) continue;
        const auto bytes = patchWords * 4;
        const size_t patch = slot + 4 + 9 * 40;
        if (i || !bytes || !compute_detail::ContainsRange(io.size(), patch, bytes) ||
            !compute_detail::ContainsRange(program.code.size(), begin * 4ull, bytes)) return false;
        const auto start = program.code.data() - program.storage.data();
        std::memcpy(program.storage.data() + start + begin * 4ull, io.data() + patch, bytes);
    }
    return true;
}

// Model each defined VGPR as a uint. Every write receives a fresh name so
// that subsequent assignments cannot change an already exported value.
struct Registers {
    std::array<std::string, 256> names;
    std::string body;
    UINT next = 0;

    std::string Operand(UINT src) const
    {
        if (src >= 256 && src < 512) return names[src-256];
        UINT bits = 0;
        if (InlineBits(src, bits)) return to_string(bits) + "u";
        return {};
    }

    void Write(UINT dst, const std::string& rhs)
    {
        auto& name = names[dst];
        name = "r" + to_string(next++);
        body += "uint " + name + "=" + rhs + ";\n";
    }
};

bool Lower(const Program& program, Stage stage, std::string& source, UINT& varyingRows)
{
    const bool vertex = stage == Stage::Vertex;
    Registers regs{};
    GraphicsLinkage linkage;
    if (!linkage.Read(program.io, vertex)) return false;
    if (vertex) regs.names[0] = "id";
    const auto code = program.code;
    bool ended = false, m0 = false, dummyParam = false;
    std::string result;
    std::array<std::string, GraphicsLinkage::rowCount> parameters;
    std::array<UINT,256> interp{}; // attribute/channel pair pending a matching P2
    UINT channels = 0;
    for (size_t at = 0; at < code.size(); at += 4) {
        UINT op = 0, extra = 0;
        if (!ReadPod(code, at, op)) return false;
        if (ended) {
            if (op != 0xbf9f0000) return false;
            continue;
        }
        if (op == 0xbf810000) { ended = true; continue; }
        if ((op >> 16) == 0xd580) {
            if (!SkipVectorNop(code, at)) return false;
            continue;
        }
        if ((op >> 16) == 0xbf80 || (op >> 16) == 0xbfa0 || (op >> 16) == 0xbf8c)
            continue; // no outstanding memory operations in this subset
        if ((op & 0xffffe000) == 0xf8000000) {
            if (!ReadPod(code, at+4, extra) || (op & 0x400)) return false;
            at += 4;
            const auto target = (op >> 4) & 63;
            const auto mask = op & 15;
            const UINT width = std::popcount(mask);
            if (!width || mask != (1u << width)-1) return false;
            const bool param = vertex && target >= 32;
            if (!param && (!result.empty() || target != (vertex ? 12u : 0u))) return false;
            if (vertex && width != 4) return false;
            std::string value = "float" + to_string(width) + "(";
            for (UINT i = 0; i < width; ++i) {
                const auto& name = regs.names[(extra >> (i*8)) & 255];
                if (name.empty()) return false;
                if (i) value += ",";
                value += "asfloat(" + name + ")";
            }
            if (param) {
                const UINT slot = target - 32;
                // A VS without varyings can emit a dummy PARAM0.
                if (!slot && !linkage.rows) {
                    if (dummyParam) return false;
                    dummyParam = true;
                    continue;
                }
                if (!linkage.maskBySlot[slot]) return false;
                auto& parameter = parameters[linkage.rowBySlot[slot]];
                if (!parameter.empty()) return false;
                parameter = value + ")";
            }
            else { result = value + ")"; channels = width; }
            continue;
        }
        if (!vertex && linkage.rows && (op & 0xffffff00) == 0xbefc0300 && (op & 255) < 106) {
            m0 = true; // interpolation base, supplied by the rasterizer
            continue;
        }
        if (!vertex && (op >> 26) == 0x32) {
            const UINT reg = (op >> 18) & 255, chan = (op >> 8) & 3;
            const UINT step = (op >> 16) & 3;
            const UINT slot = (op >> 10) & 63, pair = slot*4 + chan + 1;
            if (!m0 || slot >= linkage.rowCount || !(linkage.maskBySlot[slot] & (1u << chan)) ||
                step > 1 || (op & 255) != step || !regs.names[step].empty() || interp[step] ||
                interp[reg] != (step ? pair : 0)) return false;
            // Hardware P1/P2 forms one interpolation. No other instruction
            // may consume the partial product or clobber its destination.
            interp[reg] = step ? 0 : pair;
            if (step) regs.Write(reg, "asuint(attr" + to_string(linkage.rowBySlot[slot]) + "." +
                                 "xyzw"[chan] + ")");
            else regs.names[reg].clear();
            continue;
        }
        const UINT dst = (op >> 17) & 255;
        if (interp[(op >> 26) == 0x35 ? op & 255 : dst]) return false;
        if ((op >> 25) == 0x3f) {
            const auto kind = (op >> 9) & 255;
            const auto src = op & 511;
            auto value = regs.Operand(src);
            if (src == 255) {
                if (!ReadPod(code, at+4, extra)) return false;
                at += 4;
                value = to_string(extra) + "u";
            }
            if (value.empty()) return false;
            if (kind == 1) regs.Write(dst, value);
            else if (kind == 32) regs.Write(dst, "asuint(frac(asfloat(" + value + ")))");
            else if (kind == 6 || kind == 17)
                regs.Write(dst, "asuint(float(" + value + (kind==17 ? "&255u" : "") + "))");
            else return false;
        } else if ((op >> 25) == 0x1a || (op >> 25) == 0x1b) {
            const auto left = regs.Operand(op & 511);
            const auto right = regs.names[(op >> 9) & 255];
            if (left.empty() || right.empty()) return false;
            regs.Write(dst, (op >> 25) == 0x1a ? right + "<<(" + left + "&31u)" : right + "&" + left);
        } else if ((op >> 25) == 3 || (op >> 25) == 7 || (op >> 25) == 0x2b ||
                   (op & 0xffffff00) == 0xd5078000) {
            const bool clamp = (op & 0xffffff00) == 0xd5078000;
            const UINT kind = clamp ? 7 : op >> 25;
            const UINT dest = clamp ? op & 255 : dst;
            if (clamp) {
                if (!ReadPod(code, at+4, extra) || (extra >> 18)) return false;
                at += 4;
            }
            const UINT src0 = (clamp ? extra : op) & 511;
            const UINT src1 = clamp ? ((extra >> 9) & 511) : 256 + ((op >> 9) & 255);
            auto a = regs.Operand(src0), b = regs.Operand(src1);
            if (src0 == 255) {
                UINT literal = 0;
                if (!ReadPod(code, at+4, literal)) return false;
                a = to_string(literal) + "u";
                at += 4;
            }
            if (a.empty() || b.empty()) return false;
            a = "asfloat(" + a + ")";
            b = "asfloat(" + b + ")";
            std::string value;
            if (kind == 3) value = a + "+" + b;
            else if (kind == 7) {
                // Legacy multiply returns positive zero even for 0 * infinity.
                value = "((" + a + "==0||" + b + "==0)?0.0:" + a + "*" + b + ")";
            } else {
                if (regs.names[dest].empty()) return false;
                value = "mad(" + a + "," + b + ",asfloat(" + regs.names[dest] + "))";
            }
            if (clamp) value = "saturate(" + value + ")";
            regs.Write(dest, "asuint(" + value + ")");
        } else if ((op & 0xffffff00) == 0xd54b0000) {
            // v_fma_f32, without modifiers. Scaling by +/- one or two is
            // exact for the integer-derived coordinates in this frontend.
            if (!ReadPod(code, at+4, extra) || (extra >> 27)) return false;
            at += 4;
            const auto factor = (extra >> 9) & 511;
            const auto a = regs.Operand(extra & 511), b = regs.Operand(factor);
            const auto c = regs.Operand((extra >> 18) & 511);
            if (a.empty() || factor < 242 || factor > 245 || c.empty()) return false;
            regs.Write(op & 255, "asuint(mad(asfloat(" + a + "),asfloat(" + b + "),asfloat(" + c + ")))");
        } else return false;
        if (regs.body.size() > 15000) return false;
    }
    if (!ended || result.empty() || std::any_of(interp.begin(), interp.end(), [](UINT i){ return i != 0; }))
        return false;
    varyingRows = linkage.Key();
    if (vertex) {
        // DXC places the return value before out parameters. Export the
        // varyings first to match the pixel input registers, then position.
        source = "void main(uint id:SV_VertexID";
        if (linkage.rows) source += "," + linkage.Parameters(true);
        source += ",out float4 pos:SV_Position){";
    } else {
        source = "float" + to_string(channels) + " main(" + linkage.Parameters(false) + "):SV_Target0{";
    }
    source += regs.body;
    if (vertex) for (UINT pending = linkage.rows; pending; pending &= pending-1) {
        const auto row = std::countr_zero(pending);
        if (parameters[row].empty()) return false;
        source += "attr" + to_string(row) + "=" + parameters[row] + ";";
    }
    source += (vertex ? "pos=" : "return ") + result + ";}";
    return true;
}

} // namespace

bool TranslateGraphics(const D3D12_SHADER_BYTECODE& bc, Stage stage, HostCode& out, UINT& varyingRows) noexcept
try {
    if (!bc.pShaderBytecode || (stage != Stage::Vertex && stage != Stage::Pixel)) return false;
    // Different streams routinely share a stage. A hash chooses a bucket,
    // but reuse requires equal stage and every byte of the guest container.
    // No caller pointer, root, PSO or device is retained by this cache.
    struct Entry {
        Stage stage{};
        std::string bytes;
        HostCode code;
        UINT rows = UINT_MAX;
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
    const auto chunks = compute_detail::ParseDxbcContainer({
        static_cast<const uint8_t*>(bc.pShaderBytecode), bc.BytecodeLength});
    Program program{};
    if (!chunks.valid) return false;
    const HRESULT hr = Unpack(chunks.dxilChunk, stage, program);
    if (FAILED(hr) && hr != DXGI_ERROR_UNSUPPORTED) return false;
    std::string source;
    UINT rows = UINT_MAX;
    HostCode code;
    const bool supported = SUCCEEDED(hr) && !program.resources &&
        (stage != Stage::Pixel || PatchColorExport(program)) && Lower(program, stage, source, rows);
    // Cache deterministic rejections, never compiler or allocation failures.
    if (supported && FAILED(Compile(std::move(source), stage, false, code))) return false;
    if (bytes.size() + (code ? code->size() : 0) <= 8192) {
        Entry candidate{stage, std::string(bytes), code, rows};
        const std::lock_guard lock(bucket.mutex);
        if (lookupLocked()) return out != nullptr;
        bucket.entries[bucket.next++ % bucket.entries.size()] = std::move(candidate);
    }
    varyingRows = rows;
    out = std::move(code);
    return supported;
} catch (...) {
    return false;
}

} // namespace pc_compat::native_shader
