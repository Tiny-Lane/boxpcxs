#include "../scarlett_translated_shader_cache.h"
#include "../../common/sha256.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <vector>

namespace pc_compat::translated_shader_cache {

namespace {

constexpr uint32_t kModuleBlock = 8u;
constexpr uint32_t kBlockInfo = 0u;
constexpr uint32_t kConstantsBlock = 11u;
constexpr uint32_t kFunctionBlock = 12u;
constexpr uint32_t kValueSymtab = 14u;
constexpr uint32_t kTopLevel = UINT32_MAX;

// DXIL 1.x uses the LLVM 3.7 bitstream. Only bounded scratch storage is
// needed: operands from unrelated records are consumed without retaining them.
// Valid standalone DXIL accesses UAVs through resource intrinsics. LLVM stores
// and atomics address shader-local or group-shared memory. Require a name for
// every external declaration, including unused declarations.
class DxilWriteScanner {
public:
    explicit DxilWriteScanner(std::span<const uint8_t> bitcode) noexcept : bytes_(bitcode) {}

    bool Scan(ComputePsv0Counts& counts) noexcept
    {
        // ReadDxilBitcode has already checked the envelope and magic.
        if (bytes_.size() > (std::numeric_limits<size_t>::max)() / 8u ||
            !ReadBlock(kTopLevel, 2u, bytes_.size() * 8u, 0u) ||
            !sawModule_ || !sawVersion_ || !sawSymtab_ || functionBodies_ == 0u ||
            pendingExternals_.any() || functionBodies_ != expectedBodies_) {
            return false;
        }
        counts.hasBufferUavWriteOp = bufferWrite_;
        counts.hasTextureUavWriteOp = textureWrite_;
        counts.hasAtomicUavOp = atomic_;
        counts.hasDirectHeapOp = directHeap_;
        counts.hasUnknownUavOp = unknown_;
        return true;
    }

private:
    enum class Encoding : uint8_t { Literal, Fixed, Vbr, Array, Char6, Blob };
    struct Operand {
        Encoding encoding = Encoding::Literal;
        uint64_t arg = 0u;
    };
    struct Abbrev {
        std::array<Operand, 32> operands;
        size_t count = 0u;
    };
    struct BlockInfoAbbrev {
        uint32_t block;
        Abbrev abbrev;
    };
    struct Record {
        std::array<uint64_t, 4> prefix{};
        std::array<char, 256> name;
        size_t count = 0u;
    };

    bool Bits(uint32_t width, size_t end, uint32_t& out) noexcept
    {
        if (width > 32u || pos_ > end || width > end - pos_) return false;
        out = 0u;
        for (uint32_t shift = 0u; shift < width;) {
            const auto offset = static_cast<uint32_t>(pos_ % 8u);
            const uint32_t take = (std::min)(width - shift, 8u - offset);
            const uint32_t part = (static_cast<uint32_t>(bytes_[pos_ / 8u]) >> offset) &
                ((1u << take) - 1u);
            out |= part << shift;
            shift += take;
            pos_ += take;
        }
        return true;
    }

    bool Vbr(uint32_t width, size_t end, uint64_t& out) noexcept
    {
        const uint32_t carry = 1u << (width - 1u);
        out = 0u;
        for (uint32_t shift = 0u; shift < 64u; shift += width - 1u) {
            uint32_t word = 0u;
            if (!Bits(width, end, word)) return false;
            const uint64_t part = word & (carry - 1u);
            if (part > (UINT64_MAX >> shift)) return false;
            out |= part << shift;
            if ((word & carry) == 0u) return true;
        }
        return false;
    }

    bool Align(size_t end) noexcept
    {
        uint32_t padding = 0u;
        return Bits(static_cast<uint32_t>((32u - pos_ % 32u) % 32u), end, padding) &&
            padding == 0u;
    }

    bool ReadAbbrev(size_t end, Abbrev& out) noexcept
    {
        uint64_t count = 0u;
        if (!Vbr(5u, end, count) || count == 0u || count > out.operands.size()) return false;
        out.count = static_cast<size_t>(count);
        for (size_t i = 0u; i < out.count; ++i) {
            auto& op = out.operands[i];
            uint32_t literal = 0u;
            if (!Bits(1u, end, literal)) return false;
            if (literal != 0u) {
                if (!Vbr(8u, end, op.arg)) return false;
                continue;
            }
            uint32_t encoding = 0u;
            if (!Bits(3u, end, encoding) || encoding == 0u || encoding > 5u) return false;
            op.encoding = static_cast<Encoding>(encoding);
            switch (op.encoding) {
            case Encoding::Fixed:
            case Encoding::Vbr:
                if (!Vbr(5u, end, op.arg) || op.arg == 0u || op.arg > 32u ||
                    (op.encoding == Encoding::Vbr && op.arg < 2u)) return false;
                break;
            case Encoding::Array:
                if (i == 0u || i + 2u != out.count) return false;
                break;
            case Encoding::Blob:
                if (i == 0u || i + 1u != out.count) return false;
                break;
            default:
                break;
            }
        }
        if (out.count >= 2u && out.operands[out.count - 2u].encoding == Encoding::Array) {
            const auto elem = out.operands[out.count - 1u].encoding;
            if (elem == Encoding::Literal || elem == Encoding::Blob) return false;
        }
        return true;
    }

    bool Scalar(const Operand& op, size_t end, uint64_t& out) noexcept
    {
        switch (op.encoding) {
        case Encoding::Literal:
            out = op.arg;
            return true;
        case Encoding::Vbr:
            return Vbr(static_cast<uint32_t>(op.arg), end, out);
        case Encoding::Fixed:
        case Encoding::Char6: {
            constexpr std::string_view chars =
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
            uint32_t value = 0u;
            const bool char6 = op.encoding == Encoding::Char6;
            if (!Bits(char6 ? 6u : static_cast<uint32_t>(op.arg), end, value)) return false;
            out = char6 ? static_cast<uint8_t>(chars[value]) : value;
            return true;
        }
        default:
            return false;
        }
    }

    static bool Retain(Record& record, uint64_t value, bool symbol) noexcept
    {
        if (record.count < record.prefix.size()) record.prefix[record.count] = value;
        // Record code and value ID precede the name bytes.
        if (symbol && record.count >= 2u) {
            const size_t i = record.count - 2u;
            if (i >= record.name.size() || value > 0x7Fu || value == 0u) return false;
            record.name[i] = static_cast<char>(value);
        }
        ++record.count;
        return true;
    }

    bool ReadRecord(const Abbrev* abbrev, size_t end, bool symbol, Record& out) noexcept
    {
        uint64_t value = 0u;
        uint64_t count = 0u;
        if (!abbrev) {
            if (!Vbr(6u, end, value) || !Retain(out, value, symbol) ||
                !Vbr(6u, end, count) || count > (end - pos_) / 6u) return false;
            for (uint64_t i = 0u; i < count; ++i) {
                if (!Vbr(6u, end, value) || !Retain(out, value, symbol)) return false;
            }
            return true;
        }
        for (size_t i = 0u; i < abbrev->count; ++i) {
            const auto& op = abbrev->operands[i];
            if (op.encoding == Encoding::Blob) {
                // LLVM 3.7 value symbols encode their names as operand arrays.
                if (symbol || !Vbr(6u, end, count) || !Align(end) ||
                    count > (end - pos_) / 8u) return false;
                pos_ += static_cast<size_t>(count) * 8u;
                return Align(end);
            }
            if (op.encoding == Encoding::Array) {
                if (!Vbr(6u, end, count) || count > end - pos_) return false;
                const auto& element = abbrev->operands[i + 1u];
                for (uint64_t j = 0u; j < count; ++j) {
                    if (!Scalar(element, end, value) || !Retain(out, value, symbol)) return false;
                }
                return true;
            }
            if (!Scalar(op, end, value) || !Retain(out, value, symbol)) return false;
        }
        return true;
    }

    bool EnterBlock(uint32_t parent, size_t end, size_t depth) noexcept
    {
        uint64_t id = 0u;
        uint64_t width = 0u;
        uint32_t words = 0u;
        if (!Vbr(8u, end, id) || !Vbr(4u, end, width) || width < 2u || width > 32u ||
            !Align(end) || !Bits(32u, end, words) || words == 0u ||
            words > (end - pos_) / 32u) return false;
        if (parent == kTopLevel && id == kModuleBlock) {
            if (sawModule_) return false;
            sawModule_ = true;
        } else if (parent == kModuleBlock && id == kValueSymtab) {
            if (sawSymtab_ || !sawVersion_) return false;
            sawSymtab_ = true;
        } else if (parent == kModuleBlock && id == kFunctionBlock) {
            ++functionBodies_;
        } else if (!((parent == kTopLevel || parent == kModuleBlock) && id == kBlockInfo) &&
                   !(parent == kModuleBlock && (id == 9u || id == 10u ||
                     id == kConstantsBlock || id == 15u || id == 17u)) &&
                   !(parent == kFunctionBlock && (id == kConstantsBlock ||
                     id == kValueSymtab || id == 15u || id == 16u))) {
            return false;
        }
        return ReadBlock(static_cast<uint32_t>(id), static_cast<uint32_t>(width),
            pos_ + static_cast<size_t>(words) * 32u, depth + 1u, parent == kModuleBlock);
    }

    bool ReadBlock(uint32_t block, uint32_t width, size_t end, size_t depth,
                   bool moduleChild = false) noexcept
    {
        if (depth > 4u) return false;
        std::array<Abbrev, 16> local;
        size_t localCount = 0u;
        uint32_t infoTarget = kTopLevel;
        const bool moduleSymbols = block == kValueSymtab && moduleChild;
        uint64_t remainingBasicBlocks = 0u;
        bool declaredBasicBlocks = false;
        while (pos_ < end) {
            uint32_t encoding = 0u;
            if (!Bits(width, end, encoding)) return false;
            if (encoding == 0u) {
                return block != kTopLevel && Align(end) && pos_ == end &&
                    (block != kFunctionBlock || (declaredBasicBlocks && remainingBasicBlocks == 0u));
            }
            if (encoding == 1u) {
                if (!EnterBlock(block, end, depth)) return false;
                continue;
            }
            if (block == kTopLevel) return false;
            if (encoding == 2u) {
                if (block == kBlockInfo) {
                    if (infoTarget == kTopLevel || infoCount_ == info_.size()) return false;
                    auto& entry = info_[infoCount_++];
                    entry.block = infoTarget;
                    if (!ReadAbbrev(end, entry.abbrev)) return false;
                } else if (localCount == local.size() || !ReadAbbrev(end, local[localCount++])) {
                    return false;
                }
                continue;
            }
            const Abbrev* abbrev = nullptr;
            if (encoding >= 4u) {
                size_t index = encoding - 4u;
                for (size_t i = 0u; i < infoCount_; ++i) {
                    if (info_[i].block != block) continue;
                    if (index == 0u) {
                        abbrev = &info_[i].abbrev;
                        break;
                    }
                    --index;
                }
                if (!abbrev) {
                    if (index >= localCount) return false;
                    abbrev = &local[index];
                }
            }
            Record record;
            if (!ReadRecord(abbrev, end, moduleSymbols, record) ||
                !InspectRecord(block, moduleSymbols, record, infoTarget)) return false;
            if (block == kFunctionBlock &&
                !InspectFunctionRecord(record, declaredBasicBlocks, remainingBasicBlocks)) return false;
        }
        return block == kTopLevel;
    }

    static bool InspectFunctionRecord(const Record& record, bool& declared,
                                      uint64_t& remaining) noexcept
    {
        const uint64_t code = record.prefix[0];
        if (!declared) {
            if (code != 1u || record.count != 2u || record.prefix[1] == 0u ||
                record.prefix[1] > UINT32_MAX) return false;
            declared = true;
            remaining = record.prefix[1];
            return true;
        }

        // LLVM 3.7 function records have reserved IDs in addition to the
        // instruction codes. Reject records from a different instruction set.
        if (code < 2u || code > 47u || code == 14u || code == 17u ||
            code == 18u || code == 21u || code == 22u || code == 25u || code == 32u) {
            return false;
        }
        // Debug location records can follow the last terminator.
        if (code == 33u || code == 35u) return true;
        if (remaining == 0u) return false;
        if ((code >= 10u && code <= 13u) || code == 15u || code == 31u || code == 39u) {
            --remaining;
        }
        return true;
    }

    bool InspectRecord(uint32_t block, bool moduleSymbols, const Record& record,
                       uint32_t& infoTarget) noexcept
    {
        const uint64_t code = record.prefix[0];
        if (block == kBlockInfo) {
            if (code == 1u) {
                if (record.count != 2u || record.prefix[1] >= kTopLevel) return false;
                infoTarget = static_cast<uint32_t>(record.prefix[1]);
            } else if (code != 2u && code != 3u) {
                return false;
            }
        } else if (block == kModuleBlock) {
            switch (code) {
            case 1u: // MODULE_CODE_VERSION
                if (sawVersion_ || record.count != 2u || record.prefix[1] != 1u) return false;
                sawVersion_ = true;
                break;
            case 7u: // MODULE_CODE_GLOBALVAR occupies a module value ID.
            case 8u: // MODULE_CODE_FUNCTION ([type, calling convention, isproto, ...])
                if (!sawVersion_ || sawSymtab_ || nextValue_ >= pendingExternals_.size()) return false;
                if (code == 8u) {
                    if (record.count < 9u || record.prefix[1] > UINT32_MAX) return false;
                    // isproto is the third operand, following the record code.
                    if (record.prefix[3] > 1u) return false;
                    if (record.prefix[3] != 0u) pendingExternals_.set(nextValue_);
                    else ++expectedBodies_;
                }
                ++nextValue_;
                break;
            case 2u: // triple
            case 3u: // data layout
            case 5u: // section name
            case 11u: // GC name
            case 12u: // comdat
                break;
            default: // Includes aliases, inline assembly, and value ID resets.
                return false;
            }
        } else if (moduleSymbols) {
            if (code != 1u || record.count < 3u) return false;
            const uint64_t id = record.prefix[1];
            const bool external = id < nextValue_ && pendingExternals_.test(static_cast<size_t>(id));
            if (id < nextValue_) {
                if (seenSymbols_.test(static_cast<size_t>(id))) return false;
                seenSymbols_.set(static_cast<size_t>(id));
                pendingExternals_.reset(static_cast<size_t>(id));
            }
            ClassifySymbol(std::string_view{record.name.data(), record.count - 2u}, external);
        } else if (block == kConstantsBlock && (code == 18u || code == 23u)) {
            return false; // LLVM inline asm constants.
        }
        return true;
    }

    void ClassifySymbol(std::string_view name, bool external) noexcept;

    std::span<const uint8_t> bytes_;
    size_t pos_ = 32u;
    std::array<BlockInfoAbbrev, 32> info_;
    size_t infoCount_ = 0u;
    std::bitset<4096> pendingExternals_;
    std::bitset<4096> seenSymbols_;
    size_t nextValue_ = 0u;
    size_t expectedBodies_ = 0u;
    size_t functionBodies_ = 0u;
    bool sawModule_ = false;
    bool sawVersion_ = false;
    bool sawSymtab_ = false;
    bool bufferWrite_ = false;
    bool textureWrite_ = false;
    bool atomic_ = false;
    bool directHeap_ = false;
    bool unknown_ = false;
};

void DxilWriteScanner::ClassifySymbol(std::string_view name, bool external) noexcept
{
    constexpr std::string_view prefix = "dx.op.";
    if (!name.starts_with(prefix)) {
        // A standalone shader cannot prove the effects of another external.
        if (external) unknown_ = bufferWrite_ = textureWrite_ = true;
        return;
    }
    name.remove_prefix(prefix.size());
    const auto op = name.substr(0u, name.find('.'));
    if (op == "bufferStore" || op == "rawBufferStore" ||
        op == "rawBufferVectorStore" || op == "bufferUpdateCounter") {
        bufferWrite_ = true;
    } else if (op == "textureStore" || op == "textureStoreSample" ||
        op == "writeSamplerFeedback" || op == "writeSamplerFeedbackBias" ||
        op == "writeSamplerFeedbackLevel" || op == "writeSamplerFeedbackGrad") {
        textureWrite_ = true;
    } else if (op == "atomicBinOp" || op == "atomicCompareExchange") {
        atomic_ = true;
    } else if (op == "createHandleFromHeap") {
        directHeap_ = true;
    } else if (op == "allocateRayQuery" || op.starts_with("rayQuery_")) {
        // DXR 1.1 inline RayQuery intrinsics read acceleration structures and
        // never write a UAV; keep them out of the unknown-write bucket.
    } else {
        // DXIL opcode classes whose semantics cannot write a UAV. Output stores
        // target shader signatures. Other classes stay opaque, independently
        // of spelling, so new intrinsics cannot silently become read-only.
        constexpr std::string_view nonWriters[] = {
            "annotateHandle", "attributeAtVertex", "barrier", "binary", "binaryWithCarryOrBorrow",
            "binaryWithTwoOuts", "bitcastF16toI16", "bitcastF32toI32", "bitcastF64toI64",
            "bitcastI16toF16", "bitcastI32toF32", "bitcastI64toF64", "bufferLoad",
            "calculateLOD", "cbufferLoad", "cbufferLoadLegacy", "checkAccessFullyMapped",
            "coverage", "createHandle", "createHandleFromBinding", "cycleCounterLegacy",
            "discard", "domainLocation", "dot2", "dot2AddHalf", "dot3", "dot4", "dot4AddPacked",
            "emitIndices", "evaluateAttributeAtVertex", "evalCentroid", "evalSampleIndex",
            "evalSnapped", "flattenedThreadIdInGroup", "getDimensions", "groupId",
            "innerCoverage", "isHelperLane", "isSpecialFloat", "legacyDoubleToFloat",
            "legacyDoubleToSInt32", "legacyDoubleToUInt32", "legacyF16ToF32", "legacyF32ToF16",
            "loadInput", "loadPatchConstant", "loadViewIndex", "makeDouble", "pack4x8",
            "quadOp", "quadReadLaneAt", "rawBufferLoad", "rawBufferVectorLoad",
            "renderTargetGetSampleCount", "renderTargetGetSamplePosition", "sample",
            "sampleBias", "sampleCmp", "sampleCmpBias", "sampleCmpGrad", "sampleCmpLevel",
            "sampleCmpLevelZero", "sampleGrad", "sampleIndex", "sampleLevel",
            "setMeshOutputCounts", "splitDouble", "storeOutput", "storePatchConstant",
            "storePrimitiveOutput", "storeVertexOutput", "tertiary", "textureGather",
            "textureGatherCmp", "textureGatherRaw", "textureLoad", "texture2DMSGetSamplePosition",
            "threadId", "threadIdInGroup", "unary", "unaryBits", "unpack4x8", "viewID",
            "waveActiveAllEqual", "waveActiveBallot", "waveActiveBit", "waveActiveOp",
            "waveAllBitCount", "waveAllTrue", "waveAnyTrue", "waveGetLaneCount", "waveGetLaneIndex",
            "waveIsFirstLane", "waveMatch", "waveMultiPrefixBitCount", "waveMultiPrefixOp",
            "wavePrefixBitCount", "wavePrefixOp", "waveReadLaneAt", "waveReadLaneFirst", "writeOutput",
        };
        if (std::find(std::begin(nonWriters), std::end(nonWriters), op) == std::end(nonWriters)) {
            unknown_ = bufferWrite_ = textureWrite_ = true;
        }
    }
}

// The PSV0 lookup has already validated the container header and part count.
bool FindUniqueDxilProgram(std::span<const uint8_t> container,
                           std::span<const uint8_t>& program) noexcept
{
    const size_t count = detail::ReadU32(container.data() + 28u);
    const size_t tableEnd = 32u + 4u * count;
    std::array<std::pair<size_t, size_t>, 64> regions;
    size_t psvCount = 0u;
    for (size_t i = 0u; i < count; ++i) {
        const size_t offset = detail::ReadU32(container.data() + 32u + 4u * i);
        if (offset < tableEnd || offset > container.size() - 8u) return false;
        const size_t size = detail::ReadU32(container.data() + offset + 4u);
        if (size > container.size() - offset - 8u) return false;
        regions[i] = {offset, offset + 8u + size};
        if (std::memcmp(container.data() + offset, "DXIL", 4u) == 0) {
            if (program.data()) return false;
            program = container.subspan(offset + 8u, size);
        } else if (std::memcmp(container.data() + offset, "PSV0", 4u) == 0) {
            if (++psvCount != 1u) return false;
        }
    }
    std::sort(regions.begin(), regions.begin() + static_cast<std::ptrdiff_t>(count));
    for (size_t i = 1u; i < count; ++i) {
        if (regions[i].first < regions[i - 1u].second) return false;
    }
    return true;
}

std::span<const uint8_t> ReadDxilBitcode(std::span<const uint8_t> part) noexcept
{
    constexpr size_t kBitcodeHeaderOffset = 8u;
    constexpr size_t kBitcodeHeaderSize = 16u;
    if (part.size() < kBitcodeHeaderOffset + kBitcodeHeaderSize ||
        std::memcmp(part.data() + kBitcodeHeaderOffset, "DXIL", 4u) != 0 ||
        part.size() % 4u != 0u || detail::ReadU32(part.data() + 4u) != part.size() / 4u) {
        return {};
    }
    const uint32_t program = detail::ReadU32(part.data());
    const uint32_t stage = program >> 16u;
    const uint32_t version = detail::ReadU32(part.data() + 12u);
    if ((stage != 0u && stage != 1u && stage != 5u && stage != 13u) ||
        (program & 0xFFF0u) != 0x60u || version < 0x100u || version > 0x108u) {
        return {};
    }
    const auto payload = part.subspan(kBitcodeHeaderOffset);
    const size_t offset = detail::ReadU32(payload.data() + 8u);
    const size_t size = detail::ReadU32(payload.data() + 12u);
    if (offset != kBitcodeHeaderSize || size != payload.size() - offset || size < 4u ||
        detail::ReadU32(payload.data() + offset) != 0xDEC04342u) {
        return {};
    }
    return payload.subspan(offset, size);
}

} // namespace

bool ParseShaderPsv0Counts(
    std::span<const uint8_t> dxil,
    ComputePsv0Counts& outCounts,
    uint32_t shaderFeatures) noexcept
{
    outCounts = {};
    if (dxil.size() < 32u || detail::ReadU32(dxil.data() + 20u) != 1u) {
        return false;
    }
    const size_t containerSize = detail::ReadU32(dxil.data() + 24u);
    std::span<const uint8_t> psv0;
    if (containerSize > dxil.size() ||
        !detail::FindDxbcChunk(dxil.first(containerSize), "PSV0", psv0, true)) {
        return false;
    }
    ComputePsv0Counts counts{};
    const auto publish = [&]() noexcept {
        const bool hasWriteProof = (shaderFeatures & kFeatUavWriteKinds) != 0u;
        std::span<const uint8_t> program;
        if (FindUniqueDxilProgram(dxil.first(containerSize), program)) {
            if (program.data()) {
                const auto bitcode = ReadDxilBitcode(program);
                if (!bitcode.empty() && hasWriteProof) {
                    counts.dxilOpsParsed = true;
                    counts.hasBufferUavWriteOp = (shaderFeatures & kFeatBufferUavWrite) != 0u;
                    counts.hasTextureUavWriteOp = (shaderFeatures & kFeatTextureUavWrite) != 0u;
                    counts.hasDirectHeapOp = (shaderFeatures & kFeatDirectHeap) != 0u;
                } else if (!bitcode.empty()) {
                    counts.dxilOpsParsed = DxilWriteScanner(bitcode).Scan(counts);
                }
                counts.dxilOpsInvalid = !counts.dxilOpsParsed;
            } else {
                counts.dxilOpsInvalid = hasWriteProof;
            }
        } else {
            counts.dxilOpsInvalid = true;
        }
        counts.parsed = true;
        outCounts = counts;
        return true;
    };
    const auto read = [&]<typename T>(size_t offset, T& value) noexcept {
        if (offset > psv0.size() || sizeof(T) > psv0.size() - offset) {
            return false;
        }
        std::memcpy(&value, psv0.data() + offset, sizeof(T));
        return true;
    };
    UINT32 rtSize = 0u;
    if (!read(0u, rtSize) ||
        rtSize < 24u || rtSize > psv0.size() - 4u) {
        return false;
    }
    // PSVRuntimeInfo2 (>= 48 bytes) carries compute thread-group dimensions at offsets 36..47.
    if (rtSize >= 48u) {
        uint8_t stage = 0u;
        uint32_t tx = 0u;
        uint32_t ty = 0u;
        uint32_t tz = 0u;
        if (read(4u + 24u, stage) &&
            stage == static_cast<uint8_t>(Stage::Compute) &&
            read(4u + 36u, tx) &&
            read(4u + 40u, ty) &&
            read(4u + 44u, tz) &&
            tx > 0u && ty > 0u && tz > 0u) {
            counts.threadGroupDimensions = {tx, ty, tz};
        }
    }
    size_t pos = 4u + static_cast<size_t>(rtSize);
    UINT32 resCount = 0u;
    if (!read(pos, resCount)) {
        return false;
    }
    pos += 4u;
    if (resCount == 0u) {
        return publish();
    }
    UINT32 bindSize = 0u;
    if (!read(pos, bindSize) || bindSize < 16u) {
        return false;
    }
    pos += 4u;
    if (static_cast<UINT64>(resCount) * bindSize > psv0.size() - pos) {
        return false;
    }
    // DXC PSVResourceType is distinct from PSVResourceKind (in bind info v1).
    // Acceleration structures use SRVRaw and sampler feedback uses UAVTyped.
    enum class ResourceType : uint32_t {
        Sampler = 1u,
        Cbv = 2u,
        SrvTyped = 3u,
        SrvRaw = 4u,
        SrvStructured = 5u,
        UavTyped = 6u,
        UavRaw = 7u,
        UavStructured = 8u,
        UavStructuredWithCounter = 9u,
    };
    const auto add = [](uint32_t& count, uint32_t slots) noexcept {
        count += (std::min)(slots, UINT32_MAX - count);
    };
    for (UINT32 i = 0u; i < resCount; ++i, pos += bindSize) {
        const auto type = static_cast<ResourceType>(detail::ReadU32(psv0.data() + pos));
        const uint32_t lower = detail::ReadU32(psv0.data() + pos + 8u);
        const uint32_t upper = detail::ReadU32(psv0.data() + pos + 12u);
        if (upper < lower) {
            return false;
        }

        const uint32_t slotCount = upper == UINT32_MAX ? 1u : (std::min)(upper - lower + 1u, 64u);

        switch (type) {
        case ResourceType::Sampler:
            add(counts.samplerCount, slotCount);
            break;
        case ResourceType::Cbv:
            add(counts.cbvCount, slotCount);
            break;
        case ResourceType::SrvTyped:
        case ResourceType::SrvRaw:
        case ResourceType::SrvStructured:
            add(counts.srvCount, slotCount);
            break;
        case ResourceType::UavTyped:
        case ResourceType::UavRaw:
        case ResourceType::UavStructured:
        case ResourceType::UavStructuredWithCounter:
            add(counts.uavCount, slotCount);
            break;
        default:
            return false;
        }
        add(counts.totalResources, slotCount);
    }
    return publish();
}

std::array<uint8_t, 32> HostPipelineIdentity(
    const void* rootBytes, size_t rootSize, std::span<const StageSynthesisInput> stages)
{
    // Fixed-sized component digests keep stage boundaries unambiguous.
    std::vector<uint8_t> components;
    components.reserve(32u + stages.size() * 36u);
    auto append = [&](const void* bytes, size_t size) {
        const auto digest = pc_compat::ComputeSha256Array(bytes, size);
        components.insert(components.end(), digest.begin(), digest.end());
    };
    append(rootBytes, rootSize);
    for (const auto& stage : stages) {
        const uint32_t visibility = static_cast<uint32_t>(stage.visibility);
        const auto* tag = reinterpret_cast<const uint8_t*>(&visibility);
        components.insert(components.end(), tag, tag + sizeof(visibility));
        if (stage.record) append(stage.record->dxil.data(), stage.record->dxil.size());
        else append(nullptr, 0u);
    }
    return pc_compat::ComputeSha256Array(components.data(), components.size());
}

std::shared_ptr<const TranslatedGraphicsPlan> CloneGraphicsPlanWithFixedState(
    const TranslatedGraphicsPlan& basePlan,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& fixedDesc,
    bool isMesh) noexcept
try
{
    auto plan = std::make_shared<TranslatedGraphicsPlan>(basePlan);
    plan->numRenderTargets = (std::min)(
        fixedDesc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    plan->rtvFormats.fill(DXGI_FORMAT_UNKNOWN);
    for (UINT i = 0u; i < plan->numRenderTargets; ++i) {
        plan->rtvFormats[i] = fixedDesc.RTVFormats[i];
    }
    plan->dsvFormat = fixedDesc.DSVFormat;
    plan->sampleCount = fixedDesc.SampleDesc.Count ? fixedDesc.SampleDesc.Count : 1u;
    plan->sampleMask = fixedDesc.SampleMask;
    if (!isMesh && fixedDesc.InputLayout.NumElements > 0u && fixedDesc.InputLayout.pInputElementDescs) {
        detail::PopulatePlanInputElements(fixedDesc.InputLayout, plan->inputElements);
    } else {
        plan->inputElements.clear();
    }
    return plan;
}
catch (...) {
    return nullptr;
}

} // namespace pc_compat::translated_shader_cache
