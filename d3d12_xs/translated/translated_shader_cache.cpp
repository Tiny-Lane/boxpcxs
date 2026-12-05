#include "../scarlett_translated_shader_cache.h"
#include "../scarlett_sha256.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <utility>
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
        if (bytes_.size() < 4u || bytes_.size() > (std::numeric_limits<size_t>::max)() / 8u ||
            bytes_.size() % 4u != 0u ||
            std::memcmp(bytes_.data(), "BC\xC0\xDE", 4u) != 0 ||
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

bool ScanDxilWrites(std::span<const uint8_t> part, ComputePsv0Counts& counts) noexcept
{
    constexpr size_t kBitcodeHeaderOffset = 8u;
    constexpr size_t kBitcodeHeaderSize = 16u;
    if (part.size() < kBitcodeHeaderOffset + kBitcodeHeaderSize ||
        std::memcmp(part.data() + kBitcodeHeaderOffset, "DXIL", 4u) != 0 ||
        part.size() % 4u != 0u || detail::ReadU32(part.data() + 4u) != part.size() / 4u) {
        return false;
    }
    const uint32_t program = detail::ReadU32(part.data());
    const uint32_t stage = program >> 16u;
    const uint32_t version = detail::ReadU32(part.data() + 12u);
    if ((stage != 0u && stage != 1u && stage != 5u && stage != 13u) ||
        (program & 0xFFF0u) != 0x60u || version < 0x100u || version > 0x108u) {
        return false;
    }
    const auto payload = part.subspan(kBitcodeHeaderOffset);
    const size_t offset = detail::ReadU32(payload.data() + 8u);
    const size_t size = detail::ReadU32(payload.data() + 12u);
    return offset == kBitcodeHeaderSize && size == payload.size() - offset &&
        DxilWriteScanner(payload.subspan(offset, size)).Scan(counts);
}

} // namespace

bool ParseShaderPsv0Counts(
    std::span<const uint8_t> dxil,
    ComputePsv0Counts& outCounts) noexcept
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
        std::span<const uint8_t> program;
        if (FindUniqueDxilProgram(dxil.first(containerSize), program)) {
            if (program.data()) {
                counts.dxilOpsParsed = ScanDxilWrites(program, counts);
                counts.dxilOpsInvalid = !counts.dxilOpsParsed;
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

namespace {

uint64_t ReadU64(const uint8_t* p) noexcept
{
    uint64_t v = 0ull;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

float ReadF32(const uint8_t* p) noexcept
{
    float v = 0.0f;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

bool ReadExactAtOffset(HANDLE file, uint64_t offset, void* dst, uint32_t byteCount) noexcept
{
    if (file == INVALID_HANDLE_VALUE || (!dst && byteCount != 0u)) {
        return false;
    }
    auto* out = static_cast<uint8_t*>(dst);
    uint32_t remaining = byteCount;
    uint64_t curOffset = offset;
    while (remaining > 0u) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(curOffset & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(curOffset >> 32u);
        DWORD got = 0u;
        if (!ReadFile(file, out, remaining, &got, &ov) || got == 0u) {
            return false;
        }
        out += got;
        curOffset += got;
        remaining -= got;
    }
    return true;
}

bool ValidateDxilContainerStage(std::span<const uint8_t> dxil, Stage expected) noexcept
{
    std::span<const uint8_t> payload;
    if (!detail::FindDxbcChunk(dxil, "DXIL", payload, /*requireExactTotalSize=*/true) ||
        payload.size() < 24u || std::memcmp(payload.data() + 8u, "DXIL", 4u) != 0) {
        return false;
    }
    const uint32_t progKind = detail::ReadU32(payload.data()) >> 16u;
    return progKind == static_cast<uint32_t>(expected);
}

struct ParsedPcshRecordLayout {
    uint32_t version = 0u;
    uint32_t targetFlags = 0u;
    uint32_t viewHeapLimit = 0u;
    uint32_t rawViewsBase = 0u;
    uint32_t userDataDwords = 0u;
    uint32_t udCount = 0u;
    uint32_t sampCount = 0u;
    uint32_t cbvCount = 0u;
    uint32_t srvCount = 0u;
    uint32_t uavCount = 0u;
    uint32_t rivCount = 0u;
    uint32_t dxilSize = 0u;
    uint32_t featureMask = 0u;
    size_t rootPad = 0u;
    size_t dxilOffset = 0u;
    size_t trailerOffset = 0u;
    size_t trailerBytes = 0u;
};

bool ParsePcshRecordHeaderLayout(
    std::span<const uint8_t> raw,
    Stage expectedStage,
    ParsedPcshRecordLayout& out) noexcept
{
    out = {};
    if (raw.size() < kRecordHeaderBytes || std::memcmp(raw.data(), "PCSH", 4u) != 0) {
        return false;
    }
    const uint8_t* p = raw.data();
    out.version = detail::ReadU32(p + 4u);
    const uint32_t stageVal = detail::ReadU32(p + 8u);
    if ((out.version != kFormatVersion &&
         out.version != kTableSpanRecordVersion &&
         out.version != kHalfViewsRecordVersion &&
         out.version != kHwRtRecordVersion) ||
        stageVal != static_cast<uint32_t>(expectedStage)) {
        return false;
    }
    out.targetFlags = detail::ReadU32(p + 12u);
    out.viewHeapLimit = detail::ReadU32(p + 16u);
    out.rawViewsBase = detail::ReadU32(p + 20u);
    out.userDataDwords = detail::ReadU32(p + 24u);
    out.udCount = detail::ReadU32(p + 28u);
    out.sampCount = detail::ReadU32(p + 32u);
    out.cbvCount = detail::ReadU32(p + 36u);
    out.srvCount = detail::ReadU32(p + 40u);
    out.uavCount = detail::ReadU32(p + 44u);
    out.rivCount = detail::ReadU32(p + 48u);
    out.dxilSize = detail::ReadU32(p + 52u);
    out.featureMask = detail::ReadU32(p + 104u);
    if (out.userDataDwords > kMaxUserDataDwords || out.udCount > 256u || out.sampCount > 128u ||
        out.cbvCount > 64u || out.srvCount > 64u || out.uavCount > 64u || out.rivCount > 128u ||
        out.dxilSize < 32u || out.dxilSize > kMaxRecordBytes) {
        return false;
    }
    const size_t rootBytes = static_cast<size_t>(out.cbvCount) + out.srvCount + out.uavCount;
    out.rootPad = (4u - (rootBytes % 4u)) % 4u;
    out.dxilOffset =
        static_cast<size_t>(kRecordHeaderBytes) +
        static_cast<size_t>(out.udCount) * 16u +
        static_cast<size_t>(out.sampCount) * 40u +
        rootBytes + out.rootPad +
        static_cast<size_t>(out.rivCount) * 12u;
    if (out.dxilOffset > raw.size() || out.dxilSize > raw.size() - out.dxilOffset) {
        return false;
    }
    out.trailerOffset = out.dxilOffset + static_cast<size_t>(out.dxilSize);
    out.trailerBytes = raw.size() - out.trailerOffset;
    if (out.version == kHwRtRecordVersion) {
        if ((out.featureMask & kFeatHwRtRayQuery) == 0u ||
            out.trailerBytes < 16u || (out.trailerBytes % 8u) != 0u) {
            return false;
        }
    } else if (out.version == kHalfViewsRecordVersion) {
        if ((out.featureMask & kFeatHalfViews) == 0u ||
            (out.featureMask & kFeatHwRtRayQuery) != 0u ||
            out.trailerBytes < 8u || (out.trailerBytes % 8u) != 0u) {
            return false;
        }
    } else if ((out.featureMask & (kFeatHalfViews | kFeatHwRtRayQuery)) != 0u ||
               (out.version == kFormatVersion && out.trailerBytes != 0u) ||
               out.trailerBytes % 8u != 0u || out.trailerBytes / 8u > 256u) {
        return false;
    }
    return true;
}

bool AcquirePackRecordSpan(
    HANDLE file,
    const uint8_t* mappedView,
    uint64_t fileSize,
    const PackIndexEntry& entry,
    std::vector<uint8_t>& ownedRaw,
    std::span<const uint8_t>& outSpan)
{
    if (entry.recordSize < kRecordHeaderBytes || entry.recordSize > kMaxRecordBytes) {
        return false;
    }
    if (mappedView && entry.recordOffset <= fileSize &&
        entry.recordSize <= fileSize - entry.recordOffset) {
        outSpan = std::span<const uint8_t>(mappedView + entry.recordOffset, entry.recordSize);
        return true;
    }
    ownedRaw.resize(entry.recordSize);
    if (!ReadExactAtOffset(file, entry.recordOffset, ownedRaw.data(), entry.recordSize)) {
        return false;
    }
    outSpan = ownedRaw;
    return true;
}

bool ParsePcshRecord(std::span<const uint8_t> raw, Stage expectedStage,
                     TranslatedShaderRecord& out) noexcept
try
{
    out = {};
    ParsedPcshRecordLayout layout{};
    if (!ParsePcshRecordHeaderLayout(raw, expectedStage, layout)) {
        return false;
    }
    const uint8_t* p = raw.data();
    out.stage = expectedStage;
    out.targetFlags = layout.targetFlags;
    out.viewHeapLimit = layout.viewHeapLimit;
    out.rawViewsBase = layout.rawViewsBase;
    out.userDataDwords = layout.userDataDwords;
    std::memcpy(out.sourceSha256.data(), p + 56u, 32u);
    std::memcpy(out.sourceDxbcHash.data(), p + 88u, 16u);
    out.featureMask = layout.featureMask;

    size_t off = kRecordHeaderBytes;
    out.userData.resize(layout.udCount);
    for (uint32_t i = 0u; i < layout.udCount; ++i) {
        auto& u = out.userData[i];
        u.index = detail::ReadU32(p + off);
        u.slot = p[off + 4u];
        u.rootKind = p[off + 5u];
        u.otherCode = detail::ReadU32(p + off + 8u);
        u.dword = detail::ReadU32(p + off + 12u);
        off += 16u;
        if (u.index >= out.userDataDwords) {
            return false;
        }
    }

    out.staticSamplers.resize(layout.sampCount);
    for (uint32_t i = 0u; i < layout.sampCount; ++i) {
        auto& s = out.staticSamplers[i];
        s.filter = detail::ReadU32(p + off);
        s.address[0] = detail::ReadU32(p + off + 4u);
        s.address[1] = detail::ReadU32(p + off + 8u);
        s.address[2] = detail::ReadU32(p + off + 12u);
        s.mipLodBias = ReadF32(p + off + 16u);
        s.maxAnisotropy = detail::ReadU32(p + off + 20u);
        s.comparison = detail::ReadU32(p + off + 24u);
        s.border = detail::ReadU32(p + off + 28u);
        s.minLod = ReadF32(p + off + 32u);
        s.maxLod = ReadF32(p + off + 36u);
        off += 40u;
    }

    out.rootCbvs.assign(p + off, p + off + layout.cbvCount);
    off += layout.cbvCount;
    out.rootSrvs.assign(p + off, p + off + layout.srvCount);
    off += layout.srvCount;
    out.rootUavs.assign(p + off, p + off + layout.uavCount);
    off += layout.uavCount + layout.rootPad;

    out.rootIndexedViews.resize(layout.rivCount);
    for (uint32_t i = 0u; i < layout.rivCount; ++i) {
        auto& v = out.rootIndexedViews[i];
        v.tableSlot = p[off];
        v.constantSlot = p[off + 1u];
        v.shift = p[off + 2u];
        v.constantDword = detail::ReadU32(p + off + 4u);
        v.byteOffset = detail::ReadU32(p + off + 8u);
        off += 12u;
    }

    out.dxil.assign(p + layout.dxilOffset, p + layout.trailerOffset);
    const bool allowResourceKindClass = (layout.targetFlags & kResourceKindClassTargetFlag) != 0u;
    const bool allowRawTailProof = expectedStage == Stage::Compute && allowResourceKindClass &&
        layout.rawViewsBase != 0u &&
        (layout.targetFlags & kRawTailProofTargetFlag) != 0u;
    if (layout.version == kHwRtRecordVersion) {
        const std::span<const uint8_t> trailer = raw.subspan(layout.trailerOffset);
        if (trailer.size() < 16u || (trailer.size() % 8u) != 0u) {
            out = {};
            return false;
        }
        const uint8_t* const tp = trailer.data();
        const uint32_t spanCount = detail::ReadU32(tp);
        const uint32_t halfViewCount = detail::ReadU32(tp + 4u);
        const uint32_t tlasCount = detail::ReadU32(tp + 8u);
        const uint32_t reserved0 = detail::ReadU32(tp + 12u);
        const bool expectHalfViews = (layout.featureMask & kFeatHalfViews) != 0u;
        const bool expectHwRt = (layout.featureMask & kFeatHwRtRayQuery) != 0u;
        if (reserved0 != 0u ||
            spanCount > 256u || halfViewCount > 512u || tlasCount == 0u || tlasCount > 12u ||
            (halfViewCount > 0u) != expectHalfViews ||
            (tlasCount > 0u) != expectHwRt) {
            out = {};
            return false;
        }
        const size_t expectedTrailerBytes =
            16u + (static_cast<size_t>(spanCount) + static_cast<size_t>(halfViewCount) +
                   static_cast<size_t>(tlasCount)) * 8u;
        if (trailer.size() != expectedTrailerBytes) {
            out = {};
            return false;
        }
        size_t toff = 16u;
        out.tableSpans.reserve(spanCount);
        for (uint32_t i = 0u; i < spanCount; ++i, toff += 8u) {
            const uint8_t slot = tp[toff];
            const uint8_t hasCbv = tp[toff + 1u];
            const uint8_t accessFlags = tp[toff + 2u];
            const uint8_t rawUavDwordMask = tp[toff + 3u];
            const UINT count = detail::ReadU32(tp + toff + 4u);
            const bool allowZeroDynamic =
                allowResourceKindClass && (accessFlags & pc_compat::kPcshTableAccessDynamicSpan) != 0u;
            if (hasCbv > 1u ||
                !pc_compat::IsValidPcshRawUavDwordMask(rawUavDwordMask, accessFlags, count, allowRawTailProof) ||
                (accessFlags != 0u && !allowResourceKindClass) ||
                (accessFlags & ~pc_compat::kPcshKnownTableAccessFlags) != 0u ||
                (count == 0u && !allowZeroDynamic) ||
                (!out.tableSpans.empty() && out.tableSpans.back().slot >= slot)) {
                out = {};
                return false;
            }
            out.tableSpans.push_back({slot, hasCbv != 0u, count, accessFlags, rawUavDwordMask});
        }
        out.halfViews.reserve(halfViewCount);
        for (uint32_t i = 0u; i < halfViewCount; ++i, toff += 8u) {
            const uint8_t rootSlot = tp[toff];
            if (tp[toff + 1u] != 0u || tp[toff + 2u] != 0u || tp[toff + 3u] != 0u) {
                out = {};
                return false;
            }
            const pc_compat::HalfViewPlace place{rootSlot, detail::ReadU32(tp + toff + 4u)};
            if (!out.halfViews.empty() && !(out.halfViews.back() < place)) {
                out = {};
                return false;
            }
            out.halfViews.push_back(place);
        }
        out.tlasBindings.reserve(tlasCount);
        for (uint32_t i = 0u; i < tlasCount; ++i, toff += 8u) {
            const uint8_t tlasSlot = tp[toff];
            const uint8_t tableSlot = tp[toff + 1u];
            if (!IsHwRtTlasRootSlot(tlasSlot) || tp[toff + 2u] != 0u || tp[toff + 3u] != 0u ||
                (!out.tlasBindings.empty() && out.tlasBindings.back().tlasSlot >= tlasSlot)) {
                out = {};
                return false;
            }
            const uint32_t tableDword = detail::ReadU32(tp + toff + 4u);
            if (std::find(out.rootSrvs.begin(), out.rootSrvs.end(), tlasSlot) == out.rootSrvs.end()) {
                out = {};
                return false;
            }
            out.tlasBindings.push_back(HwRtTlasBinding{tlasSlot, tableSlot, tableDword});
        }
        for (uint8_t srvSlot : out.rootSrvs) {
            if (IsHwRtTlasRootSlot(srvSlot)) {
                const bool found = std::any_of(
                    out.tlasBindings.begin(), out.tlasBindings.end(),
                    [srvSlot](const HwRtTlasBinding& tb) noexcept { return tb.tlasSlot == srvSlot; });
                if (!found) {
                    out = {};
                    return false;
                }
            }
        }
    } else if (layout.version == kHalfViewsRecordVersion) {
        std::vector<pc_compat::HalfViewPcshTableSpan> parsedSpans;
        if (!pc_compat::ParsePcshV3Trailer(
                raw.subspan(layout.trailerOffset), parsedSpans, out.halfViews,
                256u, 512u, allowResourceKindClass, allowRawTailProof)) {
            out = {};
            return false;
        }
        out.tableSpans.reserve(parsedSpans.size());
        for (const auto& s : parsedSpans) {
            out.tableSpans.push_back({s.slot, s.hasCbv, s.descriptors, s.accessFlags, s.rawUavDwordMask});
        }
    } else {
        for (off = layout.trailerOffset; off < raw.size(); off += 8u) {
            const uint8_t accessFlags = p[off + 2u];
            const uint8_t rawUavDwordMask = p[off + 3u];
            const UINT count = detail::ReadU32(p + off + 4u);
            const bool allowZeroDynamic =
                allowResourceKindClass && (accessFlags & pc_compat::kPcshTableAccessDynamicSpan) != 0u;
            if (p[off + 1u] > 1u ||
                !pc_compat::IsValidPcshRawUavDwordMask(rawUavDwordMask, accessFlags, count, allowRawTailProof) ||
                (accessFlags != 0u && !allowResourceKindClass) ||
                (accessFlags & ~pc_compat::kPcshKnownTableAccessFlags) != 0u ||
                (count == 0u && !allowZeroDynamic) ||
                (!out.tableSpans.empty() && out.tableSpans.back().slot >= p[off])) {
                return false;
            }
            out.tableSpans.push_back({p[off], p[off + 1u] != 0u, count, accessFlags, rawUavDwordMask});
        }
    }
    if (layout.version != kHwRtRecordVersion) {
        for (uint8_t srvSlot : out.rootSrvs) {
            if (IsHwRtTlasRootSlot(srvSlot)) {
                out = {};
                return false;
            }
        }
    }
    if (!ValidateDxilContainerStage(out.dxil, expectedStage)) {
        out = {};
        return false;
    }
    return true;
}
catch (...) {
    out = {};
    return false;
}

} // namespace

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

namespace detail {

std::wstring ResolveDefaultPackPath() noexcept
try
{
    auto isExistingFile = [](const std::wstring& candidate) noexcept -> bool {
        const DWORD attrs = GetFileAttributesW(candidate.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
    };
    wchar_t buf[32768]{};
    const DWORD packLen = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK", buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (packLen > 0u && packLen < ARRAYSIZE(buf)) {
        std::wstring p(buf, packLen);
        if (isExistingFile(p)) {
            return p;
        }
        return {};
    }
    const DWORD dirLen = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_SHADER_CACHE_DIR", buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (dirLen > 0u && dirLen < ARRAYSIZE(buf)) {
        std::wstring p(buf, dirLen);
        if (!p.empty() && p.back() != L'\\' && p.back() != L'/') {
            p += L'\\';
        }
        p += L"shaders_rtx4070.pcshp";
        if (isExistingFile(p)) {
            return p;
        }
        return {};
    }
    static const int kModuleAnchor = 0;
    HMODULE hMod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&kModuleAnchor),
            &hMod) &&
        hMod != nullptr) {
        const DWORD modLen = GetModuleFileNameW(hMod, buf, static_cast<DWORD>(ARRAYSIZE(buf)));
        if (modLen > 0u && modLen < ARRAYSIZE(buf)) {
            const std::wstring modPath(buf, modLen);
            const size_t slash = modPath.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                const std::wstring dllDir = modPath.substr(0u, slash);
                const size_t parentSlash = dllDir.find_last_of(L"\\/");
                std::wstring candidateA;
                if (parentSlash != std::wstring::npos) {
                    candidateA = dllDir.substr(0u, parentSlash) +
                                 L"\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
                } else {
                    candidateA = dllDir +
                                 L"\\..\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
                }
                if (isExistingFile(candidateA)) {
                    return candidateA;
                }
                const std::wstring candidateB = dllDir + L"\\shaders_rtx4070.pcshp";
                if (isExistingFile(candidateB)) {
                    return candidateB;
                }
            }
        }
    }
    return {};
}
catch (...) {
    return {};
}

} // namespace detail

struct PackCache::AuditState {
    static constexpr size_t kMaxEntries = 256u;
    mutable std::mutex mutex;
    std::vector<ShaderAuditEntry> entries;
    std::vector<MeshShaderPair> missingMeshPairs;
};

PackCache::PackCache() noexcept : audit_(new (std::nothrow) AuditState()) {}

PackCache::~PackCache()
{
    Close();
}

PackCache& PackCache::DefaultInstance() noexcept
{
    static PackCache s_instance = []() noexcept {
        PackCache c;
        const std::wstring path = detail::ResolveDefaultPackPath();
        if (!path.empty()) {
            (void)c.Open(path.c_str());
        }
        return c;
    }();
    return s_instance;
}

PackCache::PackCache(PackCache&& other) noexcept
    : file_(other.file_),
      fileMapping_(other.fileMapping_),
      mappedView_(other.mappedView_),
      fileSize_(other.fileSize_),
      header_(other.header_),
      packFingerprint_(other.packFingerprint_),
      packFilename_(std::move(other.packFilename_)),
      index_(std::move(other.index_)),
      audit_(std::move(other.audit_))
{
    other.file_ = INVALID_HANDLE_VALUE;
    other.fileMapping_ = nullptr;
    other.mappedView_ = nullptr;
    other.fileSize_ = 0ull;
    other.packFingerprint_ = 0ull;
}

bool PackCache::Open(const wchar_t* packPath) noexcept
try
{
    Close();
    if (!packPath || !*packPath) {
        return false;
    }
    const HANDLE h = CreateFileW(
        packPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    file_ = h;
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < static_cast<LONGLONG>(kPackHeaderBytes)) {
        Close();
        return false;
    }
    const uint64_t totalBytes = static_cast<uint64_t>(fsz.QuadPart);
    uint8_t hdrBytes[kPackHeaderBytes]{};
    if (!ReadExactAtOffset(h, 0ull, hdrBytes, kPackHeaderBytes) ||
        std::memcmp(hdrBytes, "PCSHPK01", 8u) != 0) {
        Close();
        return false;
    }
    PackHeader hdr{};
    hdr.version = detail::ReadU32(hdrBytes + 8u);
    hdr.entryCount = detail::ReadU32(hdrBytes + 12u);
    hdr.targetFlags = detail::ReadU32(hdrBytes + 16u);
    hdr.viewHeapLimit = detail::ReadU32(hdrBytes + 20u);
    hdr.rawViewsBase = detail::ReadU32(hdrBytes + 24u);
    hdr.indexOffset = ReadU64(hdrBytes + 32u);
    hdr.payloadOffset = ReadU64(hdrBytes + 40u);
    if (hdr.version != kFormatVersion || !hdr.HasKnownTarget() ||
        hdr.entryCount == 0u || hdr.entryCount > 250000u) {
        Close();
        return false;
    }
    if (hdr.rawViewsBase != 0u) {
        const uint32_t effectiveLimit =
            (hdr.viewHeapLimit != 0u) ? hdr.viewHeapLimit : (hdr.rawViewsBase - 1u);
        if (hdr.rawViewsBase > (1u << 30u) ||
            hdr.rawViewsBase <= effectiveLimit ||
            static_cast<uint64_t>(hdr.rawViewsBase) + static_cast<uint64_t>(effectiveLimit) + 1ull >
                static_cast<uint64_t>(UINT32_MAX)) {
            Close();
            return false;
        }
    }
    const uint64_t indexBytes = static_cast<uint64_t>(hdr.entryCount) * kPackIndexEntryBytes;
    if (hdr.indexOffset < kPackHeaderBytes || hdr.indexOffset > totalBytes ||
        indexBytes > totalBytes - hdr.indexOffset || hdr.payloadOffset > totalBytes ||
        hdr.payloadOffset < hdr.indexOffset + indexBytes) {
        Close();
        return false;
    }
    std::vector<uint8_t> rawIdx(static_cast<size_t>(indexBytes));
    if (!ReadExactAtOffset(h, hdr.indexOffset, rawIdx.data(), static_cast<uint32_t>(indexBytes))) {
        Close();
        return false;
    }
    std::vector<PackIndexEntry> entries(hdr.entryCount);
    for (uint32_t i = 0u; i < hdr.entryCount; ++i) {
        const uint8_t* p = rawIdx.data() + static_cast<size_t>(i) * kPackIndexEntryBytes;
        auto& e = entries[i];
        std::memcpy(e.sourceSha256.data(), p, 32u);
        std::memcpy(e.sourceDxbcHash.data(), p + 32u, 16u);
        e.stage = detail::ReadU32(p + 48u);
        e.featureMask = detail::ReadU32(p + 52u);
        e.recordOffset = ReadU64(p + 56u);
        e.recordSize = detail::ReadU32(p + 64u);
        // Binary search requires unique keys in the on-disk order.
        if (i != 0u) {
            const auto& prev = entries[i - 1u];
            if (prev.stage > e.stage ||
                (prev.stage == e.stage && !(prev.sourceSha256 < e.sourceSha256))) {
                Close();
                return false;
            }
        }
        if (e.recordSize < kRecordHeaderBytes || e.recordSize > kMaxRecordBytes ||
            e.recordOffset < hdr.payloadOffset || e.recordOffset > totalBytes ||
            e.recordSize > totalBytes - e.recordOffset) {
            Close();
            return false;
        }
    }
    fileSize_ = totalBytes;
    header_ = hdr;
    index_ = std::move(entries);
    uint64_t fp = 14695981039346656037ull;
    fp = detail::Fnv1a64Update(fp, &hdr, sizeof(hdr));
    fp = detail::Fnv1a64Update(fp, &totalBytes, sizeof(totalBytes));
    for (const auto& entry : index_) {
        fp = detail::Fnv1a64Update(fp, entry.sourceSha256.data(), entry.sourceSha256.size());
        fp = detail::Fnv1a64Update(fp, &entry.stage, sizeof(entry.stage));
        fp = detail::Fnv1a64Update(fp, &entry.featureMask, sizeof(entry.featureMask));
        fp = detail::Fnv1a64Update(fp, &entry.recordOffset, sizeof(entry.recordOffset));
        fp = detail::Fnv1a64Update(fp, &entry.recordSize, sizeof(entry.recordSize));
    }
    packFingerprint_ = fp ? fp : 1ull;
    {
        const std::wstring_view pathView(packPath);
        const size_t sep = pathView.find_last_of(L"\\/");
        packFilename_ = std::wstring(
            sep == std::wstring_view::npos ? pathView : pathView.substr(sep + 1u));
    }
    // Map the pack file read-only so concurrent PSO preparation workers avoid
    // kernel FILE_OBJECT serialization on synchronous ReadFile calls.
    if (totalBytes <= (std::numeric_limits<size_t>::max)()) {
        HANDLE mapping = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0u, 0u, nullptr);
        if (mapping) {
            const void* view = MapViewOfFile(
                mapping, FILE_MAP_READ, 0u, 0u, static_cast<size_t>(totalBytes));
            if (view) {
                fileMapping_ = mapping;
                mappedView_ = static_cast<const uint8_t*>(view);
            } else {
                CloseHandle(mapping);
            }
        }
    }
    return true;
}
catch (...) {
    Close();
    return false;
}

void PackCache::Close() noexcept
{
    if (mappedView_) {
        UnmapViewOfFile(mappedView_);
        mappedView_ = nullptr;
    }
    if (fileMapping_) {
        CloseHandle(fileMapping_);
        fileMapping_ = nullptr;
    }
    if (file_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }
    fileSize_ = 0ull;
    header_ = {};
    packFingerprint_ = 0ull;
    packFilename_.clear();
    index_.clear();
    if (audit_) {
        std::lock_guard<std::mutex> lock(audit_->mutex);
        audit_->entries.clear();
        audit_->missingMeshPairs.clear();
    }
}

const PackIndexEntry* PackCache::FindIndexEntry(
    Stage stage, const std::array<uint8_t, 32>& sha256) const noexcept
{
    if (!IsLoaded()) {
        return nullptr;
    }
    const uint32_t stageVal = static_cast<uint32_t>(stage);
    auto it = std::lower_bound(
        index_.begin(), index_.end(), std::pair{stageVal, &sha256},
        [](const PackIndexEntry& e, const std::pair<uint32_t, const std::array<uint8_t, 32>*>& key) noexcept {
            if (e.stage != key.first) {
                return e.stage < key.first;
            }
            return std::memcmp(e.sourceSha256.data(), key.second->data(), 32u) < 0;
        });
    if (it == index_.end() || it->stage != stageVal || it->sourceSha256 != sha256) {
        return nullptr;
    }
    return &(*it);
}

const PackIndexEntry* PackCache::FindMatchingEntry(
    Stage stage,
    const D3D12_SHADER_BYTECODE& original,
    uint32_t rejectFeatureMask,
    ShaderAuditEntry* outRejectOrMissAudit,
    const LinkedMeshLookup* linkedMesh) const noexcept
{
    if (outRejectOrMissAudit) {
        *outRejectOrMissAudit = {};
    }
    if (!IsLoaded() || !original.pShaderBytecode || original.BytecodeLength < 32u) {
        return nullptr;
    }
    const auto* bytes = static_cast<const uint8_t*>(original.pShaderBytecode);
    const size_t hashLen = detail::ResolveDxbcContainerLength(bytes, original.BytecodeLength);
    const auto sha256 = pc_compat::ComputeSha256Array(bytes, hashLen);
    const PackIndexEntry* entry = FindIndexEntry(stage, sha256);
    if (!entry && hashLen != original.BytecodeLength) {
        // Keep the canonical container hash for audit and offline filtering.
        // The full buffer can contain title-side alignment padding.
        const auto fullSha256 = pc_compat::ComputeSha256Array(bytes, original.BytecodeLength);
        entry = FindIndexEntry(stage, fullSha256);
    }
    // Header digests are supplied by the guest container and are not proof
    // that the shader bytes match a translated record. Only exact keys qualify.
    if (!entry && stage == Stage::Mesh && linkedMesh &&
        FindLinkedMeshPair(original, linkedMesh->pixel, rejectFeatureMask,
                           linkedMesh->auditMissingPair,
                           entry, linkedMesh->pixelEntry)) {
        return entry;
    }
    if (!entry) {
        findPackMisses_.fetch_add(1ull, std::memory_order_relaxed);
        RecordShaderAudit_(sha256, stage, 0u, 0u, false, outRejectOrMissAudit);
        return nullptr;
    }
    const uint32_t rejectedBits = entry->featureMask & (rejectFeatureMask | ~kKnownPcshFeatures);
    if (rejectedBits != 0u) {
        findFeatureRejects_.fetch_add(1ull, std::memory_order_relaxed);
        RecordShaderAudit_(entry->sourceSha256, stage, entry->featureMask, rejectedBits, true,
                           outRejectOrMissAudit);
        return nullptr;
    }
    return entry;
}

bool PackCache::FindLinkedMeshPair(
    const D3D12_SHADER_BYTECODE& mesh, const D3D12_SHADER_BYTECODE& pixel,
    uint32_t rejectMask, bool collectMiss,
    const PackIndexEntry*& meshEntry, const PackIndexEntry*& pixelEntry) const noexcept
try
{
    meshEntry = nullptr;
    pixelEntry = nullptr;
    const auto hashStage = [](const D3D12_SHADER_BYTECODE& stage, auto& hash) noexcept {
        if (!stage.pShaderBytecode || stage.BytecodeLength < 32u) {
            return false;
        }
        const auto* bytes = static_cast<const uint8_t*>(stage.pShaderBytecode);
        const size_t hashLen = detail::ResolveDxbcContainerLength(bytes, stage.BytecodeLength);
        hash = pc_compat::ComputeSha256Array(bytes, hashLen);
        return true;
    };
    MeshShaderPair pair{};
    if (!hashStage(mesh, pair.mesh) ||
        (pixel.BytecodeLength != 0u && !hashStage(pixel, pair.pixel))) {
        return false;
    }
    constexpr char domain[] = "PCSH-MESH-PAIR-1";
    std::array<uint8_t, sizeof(domain) - 1u + 64u> input{};
    std::memcpy(input.data(), domain, sizeof(domain) - 1u);
    std::memcpy(input.data() + sizeof(domain) - 1u, pair.mesh.data(), pair.mesh.size());
    std::memcpy(input.data() + sizeof(domain) - 1u + pair.mesh.size(),
                pair.pixel.data(), pair.pixel.size());
    const auto key = pc_compat::ComputeSha256Array(input.data(), input.size());
    const auto* ms = FindIndexEntry(Stage::Mesh, key);
    const auto* ps = pixel.BytecodeLength != 0u ? FindIndexEntry(Stage::Pixel, key) : nullptr;
    const uint32_t effectiveRejectMask = rejectMask | ~kKnownPcshFeatures;
    if (ms && (ms->featureMask & effectiveRejectMask) == 0u &&
        (pixel.BytecodeLength == 0u || (ps && (ps->featureMask & effectiveRejectMask) == 0u))) {
        meshEntry = ms;
        pixelEntry = ps;
        return true;
    }
    if (collectMiss && audit_) {
        std::lock_guard<std::mutex> lock(audit_->mutex);
        auto& pairs = audit_->missingMeshPairs;
        if (pairs.size() < 4096u && std::find(pairs.begin(), pairs.end(), pair) == pairs.end()) {
            pairs.push_back(pair);
        }
    }
    return false;
}
catch (...) {
    return false;
}

std::vector<MeshShaderPair> PackCache::SnapshotMissingMeshPairs() const noexcept
try
{
    if (audit_) {
        std::lock_guard<std::mutex> lock(audit_->mutex);
        return audit_->missingMeshPairs;
    }
    return {};
}
catch (...) {
    return {};
}

bool PackCache::LoadRecordFromEntry(const PackIndexEntry& entry, TranslatedShaderRecord& out) const noexcept
try
{
    if (!IsLoaded()) {
        return false;
    }
    std::vector<uint8_t> ownedRaw;
    std::span<const uint8_t> rawSpan;
    if (!AcquirePackRecordSpan(file_, mappedView_, fileSize_, entry, ownedRaw, rawSpan)) {
        return false;
    }
    bytesRead_.fetch_add(entry.recordSize, std::memory_order_relaxed);
    // Every consumer (including lazy PSO template preparation) must validate
    // the record against the index used for lookup and feature gating.
    if (!ParsePcshRecord(rawSpan, static_cast<Stage>(entry.stage), out) ||
        out.targetFlags != header_.targetFlags ||
        out.viewHeapLimit != header_.viewHeapLimit ||
        out.rawViewsBase != header_.rawViewsBase ||
        (out.featureMask & ~kKnownPcshFeatures) != 0u ||
        ((out.featureMask & kFeatHalfViews) != 0u && !header_.HasHalfViews()) ||
        ((out.featureMask & kFeatHwRtRayQuery) != 0u && !header_.HasHwRtRayQuery()) ||
        ((out.featureMask & kFeatBvhEmptyBranch) != 0u && (header_.targetFlags & 8u) == 0u) ||
        ((out.featureMask & kPreciseDirectHeapFeatureBits) != 0u && !header_.HasPreciseDirectHeap()) ||
        ((out.featureMask & kPreciseDirectHeapSubBits) != 0u &&
         (out.featureMask & kFeatPreciseDirectHeapClass) == 0u) ||
        ((out.featureMask & kResourceKindDirectHeapBits) != 0u && !header_.HasResourceKindClass()) ||
        ((out.featureMask & (kFeatDirectResourceHeapBufferRead | kFeatDirectResourceHeapTextureRead)) != 0u &&
         (out.featureMask & kFeatDirectResourceHeapRead) == 0u) ||
        ((out.featureMask & (kFeatDirectResourceHeapBufferUav | kFeatDirectResourceHeapTextureUav)) != 0u &&
         (out.featureMask & kFeatDirectResourceHeapUav) == 0u) ||
        out.sourceSha256 != entry.sourceSha256 ||
        out.sourceDxbcHash != entry.sourceDxbcHash ||
        out.featureMask != entry.featureMask) {
        out = {};
        return false;
    }
    return true;
}
catch (...) {
    out = {};
    return false;
}

bool PackCache::LoadDxilFromEntry(const PackIndexEntry& entry, std::vector<uint8_t>& outDxil) const noexcept
try
{
    outDxil.clear();
    if (!IsLoaded()) {
        return false;
    }
    std::vector<uint8_t> ownedRaw;
    std::span<const uint8_t> rawSpan;
    if (!AcquirePackRecordSpan(file_, mappedView_, fileSize_, entry, ownedRaw, rawSpan)) {
        return false;
    }
    ParsedPcshRecordLayout layout{};
    if (!ParsePcshRecordHeaderLayout(rawSpan, static_cast<Stage>(entry.stage), layout) ||
        layout.targetFlags != header_.targetFlags ||
        layout.viewHeapLimit != header_.viewHeapLimit ||
        layout.rawViewsBase != header_.rawViewsBase ||
        layout.featureMask != entry.featureMask ||
        (layout.featureMask & ~kKnownPcshFeatures) != 0u ||
        ((layout.featureMask & kFeatHwRtRayQuery) != 0u && !header_.HasHwRtRayQuery()) ||
        ((layout.featureMask & kPreciseDirectHeapFeatureBits) != 0u && !header_.HasPreciseDirectHeap()) ||
        ((layout.featureMask & kPreciseDirectHeapSubBits) != 0u &&
         (layout.featureMask & kFeatPreciseDirectHeapClass) == 0u) ||
        ((layout.featureMask & kResourceKindDirectHeapBits) != 0u && !header_.HasResourceKindClass()) ||
        ((layout.featureMask & (kFeatDirectResourceHeapBufferRead | kFeatDirectResourceHeapTextureRead)) != 0u &&
         (layout.featureMask & kFeatDirectResourceHeapRead) == 0u) ||
        ((layout.featureMask & (kFeatDirectResourceHeapBufferUav | kFeatDirectResourceHeapTextureUav)) != 0u &&
         (layout.featureMask & kFeatDirectResourceHeapUav) == 0u) ||
        std::memcmp(rawSpan.data() + 56u, entry.sourceSha256.data(), 32u) != 0 ||
        std::memcmp(rawSpan.data() + 88u, entry.sourceDxbcHash.data(), 16u) != 0) {
        return false;
    }
    const std::span<const uint8_t> dxilSlice = rawSpan.subspan(layout.dxilOffset, layout.dxilSize);
    if (!ValidateDxilContainerStage(dxilSlice, static_cast<Stage>(entry.stage))) {
        return false;
    }
    outDxil.assign(dxilSlice.begin(), dxilSlice.end());
    bytesRead_.fetch_add(layout.dxilSize, std::memory_order_relaxed);
    return true;
}
catch (...) {
    outDxil.clear();
    return false;
}

HRESULT PackCache::PrimeStaticSamplers(ID3D12Device* device,
    std::vector<Microsoft::WRL::ComPtr<ID3D12RootSignature>>& roots) const noexcept
try
{
    if (!device || !IsLoaded()) return E_INVALIDARG;
    if (!roots.empty()) {
        if (AreDeviceStaticSamplersPrimed(device)) {
            return S_FALSE;
        }
    }
    // Victory primes the driver's process-local sampler table before compiling
    // pipelines. PCSH contains every sampler state, so sorting the normalized
    // states gives both the runtime and offline worker exactly the same order
    // for this pack, independently of worker scheduling or title draw order.
    std::map<StaticSamplerWords, D3D12_STATIC_SAMPLER_DESC> unique;
    const bool anisoPointMip = DeviceSupportsAnisoPointMipCached(device);
    std::vector<uint8_t> ownedRaw;
    for (const auto& entry : index_) {
        if ((entry.featureMask & kFeatStaticSamplers) == 0u) continue;
        std::span<const uint8_t> rawSpan;
        if (!AcquirePackRecordSpan(file_, mappedView_, fileSize_, entry, ownedRaw, rawSpan)) {
            return E_FAIL;
        }
        ParsedPcshRecordLayout layout{};
        if (!ParsePcshRecordHeaderLayout(rawSpan, static_cast<Stage>(entry.stage), layout) ||
            layout.targetFlags != header_.targetFlags ||
            layout.viewHeapLimit != header_.viewHeapLimit ||
            layout.rawViewsBase != header_.rawViewsBase ||
            layout.featureMask != entry.featureMask ||
            (layout.featureMask & ~kKnownPcshFeatures) != 0u ||
            ((layout.featureMask & kFeatHalfViews) != 0u && !header_.HasHalfViews()) ||
            ((layout.featureMask & kFeatHwRtRayQuery) != 0u && !header_.HasHwRtRayQuery()) ||
            ((layout.featureMask & kFeatBvhEmptyBranch) != 0u && (header_.targetFlags & 8u) == 0u) ||
            ((layout.featureMask & kPreciseDirectHeapFeatureBits) != 0u && !header_.HasPreciseDirectHeap()) ||
            ((layout.featureMask & kPreciseDirectHeapSubBits) != 0u &&
             (layout.featureMask & kFeatPreciseDirectHeapClass) == 0u) ||
            ((layout.featureMask & kResourceKindDirectHeapBits) != 0u && !header_.HasResourceKindClass()) ||
            ((layout.featureMask & (kFeatDirectResourceHeapBufferRead | kFeatDirectResourceHeapTextureRead)) != 0u &&
             (layout.featureMask & kFeatDirectResourceHeapRead) == 0u) ||
            ((layout.featureMask & (kFeatDirectResourceHeapBufferUav | kFeatDirectResourceHeapTextureUav)) != 0u &&
             (layout.featureMask & kFeatDirectResourceHeapUav) == 0u) ||
            std::memcmp(rawSpan.data() + 56u, entry.sourceSha256.data(), 32u) != 0 ||
            std::memcmp(rawSpan.data() + 88u, entry.sourceDxbcHash.data(), 16u) != 0) {
            return E_FAIL;
        }
        const size_t sampOff = static_cast<size_t>(kRecordHeaderBytes) +
            static_cast<size_t>(layout.udCount) * 16u;
        const size_t sampBytes = static_cast<size_t>(layout.sampCount) * 40u;
        if (sampOff > layout.dxilOffset || sampBytes > layout.dxilOffset - sampOff) {
            return E_FAIL;
        }
        bytesRead_.fetch_add(mappedView_ ? (sampOff + sampBytes) : entry.recordSize,
                             std::memory_order_relaxed);
        const uint8_t* p = rawSpan.data() + sampOff;
        for (uint32_t i = 0u; i < layout.sampCount; ++i) {
            const uint8_t* sp = p + static_cast<size_t>(i) * 40u;
            StaticSamplerSpec sampler{};
            sampler.filter = detail::ReadU32(sp);
            sampler.address[0] = detail::ReadU32(sp + 4u);
            sampler.address[1] = detail::ReadU32(sp + 8u);
            sampler.address[2] = detail::ReadU32(sp + 12u);
            sampler.mipLodBias = ReadF32(sp + 16u);
            sampler.maxAnisotropy = detail::ReadU32(sp + 20u);
            sampler.comparison = detail::ReadU32(sp + 24u);
            sampler.border = detail::ReadU32(sp + 28u);
            sampler.minLod = ReadF32(sp + 32u);
            sampler.maxLod = ReadF32(sp + 36u);
            const auto sd = detail::MakeNativeStaticSampler(sampler, anisoPointMip);
            const StaticSamplerWords key = EncodeStaticSamplerWords(sd);
            unique.try_emplace(key, sd);
        }
    }
    std::vector<Microsoft::WRL::ComPtr<ID3D12RootSignature>> made;
    made.reserve(unique.size());
    std::vector<StaticSamplerWords> orderedWords;
    orderedWords.reserve(unique.size());
    for (const auto& [key, sampler] : unique) {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
        desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        desc.Desc_1_1.NumStaticSamplers = 1u;
        desc.Desc_1_1.pStaticSamplers = &sampler;
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        HRESULT hr = pc_compat::translated_detail::SerializeVersionedRootSignatureSystem32(
            &desc, blob.GetAddressOf(), nullptr);
        if (FAILED(hr) || !blob) return FAILED(hr) ? hr : E_FAIL;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        hr = device->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(),
                                        IID_PPV_ARGS(root.GetAddressOf()));
        if (FAILED(hr) || !root) return FAILED(hr) ? hr : E_FAIL;
        made.push_back(std::move(root));
        orderedWords.push_back(key);
    }
    roots = std::move(made);
    RecordPrimedStaticSamplersForDevice(device, orderedWords);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

std::shared_ptr<const TranslatedGraphicsPlan> PackCache::CloneGraphicsPlanWithFixedState(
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

HRESULT PackCache::PrepareGraphicsTemplateFromEntries(
    ID3D12Device* device,
    const PackIndexEntry& primaryEntry,
    const PackIndexEntry* psEntry,
    bool isMesh,
    PreparedGraphicsTemplate& outTemplate) const noexcept
try
{
    outTemplate = {};
    if (!device || primaryEntry.stage != static_cast<uint32_t>(isMesh ? Stage::Mesh : Stage::Vertex) ||
        (psEntry && psEntry->stage != static_cast<uint32_t>(Stage::Pixel))) {
        return E_INVALIDARG;
    }
    TranslatedShaderRecord primaryRec{};
    if (!LoadRecordFromEntry(primaryEntry, primaryRec)) {
        return S_FALSE;
    }
    TranslatedShaderRecord psRec{};
    const bool hasPs = (psEntry != nullptr);
    if (hasPs && !LoadRecordFromEntry(*psEntry, psRec)) {
        return S_FALSE;
    }
    std::vector<StageSynthesisInput> stages;
    stages.push_back({&primaryRec, isMesh ? D3D12_SHADER_VISIBILITY_MESH : D3D12_SHADER_VISIBILITY_VERTEX});
    if (hasPs) {
        stages.push_back({&psRec, D3D12_SHADER_VISIBILITY_PIXEL});
    }
    std::vector<DesktopRootDescriptorBind> rootDescs;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    std::array<uint8_t, 32> hostIdentity{};
    bool allStaticSamplersPrimed = false;
    const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, !isMesh, rootDescs, rs.GetAddressOf(), &strides, &memory,
        &hostIdentity, &allStaticSamplersPrimed);
    if (FAILED(hr) || !rs) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto plan = std::make_shared<TranslatedGraphicsPlan>();
    plan->hostPipelineIdentity = hostIdentity;
    plan->allStaticSamplersPrimed = allStaticSamplersPrimed;
    if (isMesh) {
        plan->hasMs = true;
        plan->ms = MakeTranslatedStagePlan(primaryRec, 0u);
    } else {
        plan->vs = MakeTranslatedStagePlan(primaryRec, 0u);
    }
    plan->hasPs = hasPs;
    if (hasPs) {
        plan->ps = MakeTranslatedStagePlan(psRec, 1u);
    }
    plan->rootDescriptors = std::move(rootDescs);
    plan->featureMask = hasPs
        ? MergeStageFeatureMasks(primaryRec.featureMask, psRec.featureMask)
        : primaryRec.featureMask;
    plan->viewHeapLimit = primaryRec.viewHeapLimit;
    plan->strides = strides;
    plan->memory = memory;
    plan->primarySha256 = primaryRec.sourceSha256;
    if (hasPs) {
        plan->psSha256 = psRec.sourceSha256;
    }
    plan->rawViewsBase = primaryRec.rawViewsBase;
    outTemplate.translatedRoot = std::move(rs);
    outTemplate.basePlanTemplate = std::move(plan);
    outTemplate.primaryDxil = std::move(primaryRec.dxil);
    if (hasPs) {
        outTemplate.psDxil = std::move(psRec.dxil);
    }
    return S_OK;
}
catch (const std::bad_alloc&) {
    outTemplate = {};
    return E_OUTOFMEMORY;
}
catch (...) {
    outTemplate = {};
    return E_FAIL;
}

HRESULT PackCache::PrepareComputeFromEntry(
    ID3D12Device* device,
    const PackIndexEntry& entry,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
    std::shared_ptr<const TranslatedComputePlan>& outPlan,
    std::vector<uint8_t>& outDxil) const noexcept
try
{
    outRootSig.Reset();
    outPlan.reset();
    outDxil.clear();
    if (!device || entry.stage != static_cast<uint32_t>(Stage::Compute)) {
        return E_INVALIDARG;
    }
    // Fast reuse path: share immutable binding plan & interned root signature,
    // loading only DXIL bytes from the memory-mapped PCSH record.
    Microsoft::WRL::ComPtr<ID3D12RootSignature> cachedRoot;
    std::shared_ptr<const TranslatedComputePlan> cachedPlan;
    if (LookupCachedComputePlan(device, this, &entry, cachedRoot, cachedPlan)) {
        if (LoadDxilFromEntry(entry, outDxil)) {
            outRootSig = std::move(cachedRoot);
            outPlan = std::move(cachedPlan);
            return S_OK;
        }
        outDxil.clear();
    }
    TranslatedShaderRecord rec{};
    if (!LoadRecordFromEntry(entry, rec)) {
        return S_FALSE;
    }
    const StageSynthesisInput stages[1] = {{&rec, D3D12_SHADER_VISIBILITY_ALL}};
    std::vector<DesktopRootDescriptorBind> rootDescs;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    std::array<uint8_t, 32> hostIdentity{};
    bool allStaticSamplersPrimed = false;
    const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, false, rootDescs, rs.GetAddressOf(), &strides, &memory,
        &hostIdentity, &allStaticSamplersPrimed);
    if (FAILED(hr) || !rs) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto plan = std::make_shared<TranslatedComputePlan>();
    plan->hostPipelineIdentity = hostIdentity;
    plan->allStaticSamplersPrimed = allStaticSamplersPrimed;
    plan->cs = MakeTranslatedStagePlan(rec, 0u);
    plan->rootDescriptors = std::move(rootDescs);
    plan->featureMask = rec.featureMask;
    plan->viewHeapLimit = rec.viewHeapLimit;
    plan->rawViewsBase = rec.rawViewsBase;
    plan->threadGroupDimensions = detail::ParseComputeDxilPsv0ThreadGroupDimensions(rec.dxil);
    plan->sourceSha256 = rec.sourceSha256;
    plan->strides = strides;
    plan->memory = memory;
    if (strides.Required()) {
        plan->zeroStrideBuffer = AcquireZeroStrideBuffer(device);
        if (!plan->zeroStrideBuffer) {
            return E_OUTOFMEMORY;
        }
    }
    std::shared_ptr<const TranslatedComputePlan> constPlan = std::move(plan);
    StoreCachedComputePlan(device, this, &entry, rs, constPlan);
    outRootSig = std::move(rs);
    outPlan = std::move(constPlan);
    outDxil = std::move(rec.dxil);
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

void PackCache::NoteExternalComputePsoResult(bool ok, bool fromLib) const noexcept
{
    if (ok) {
        computePsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
        if (fromLib) {
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void PackCache::NoteExternalGraphicsPsoResult(bool isMesh, bool ok, bool fromLib) const noexcept
{
    if (ok) {
        (isMesh ? meshPsoCreated_ : graphicsPsoCreated_).fetch_add(1ull, std::memory_order_relaxed);
        if (fromLib) {
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        (isMesh ? meshPsoFailed_ : graphicsPsoFailed_).fetch_add(1ull, std::memory_order_relaxed);
    }
}

void PackCache::NoteMsSchedAttempt() const noexcept
{
    msSchedAttempts_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectAs() const noexcept
{
    gfxSchedRejAs_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectStage() const noexcept
{
    gfxSchedRejStage_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectDepthBounds() const noexcept
{
    gfxSchedRejDepthBounds_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectParse() const noexcept
{
    gfxSchedRejParse_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectPackMiss() const noexcept
{
    gfxSchedRejPackMiss_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteGfxSchedRejectPrep() const noexcept
{
    gfxSchedRejPrep_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteLazyRegistered() const noexcept
{
    lazyRegistered_.fetch_add(1ull, std::memory_order_relaxed);
}

void PackCache::NoteLazyMaterialized(bool fromCache, bool fromDedup) const noexcept
{
    lazyMaterialized_.fetch_add(1ull, std::memory_order_relaxed);
    if (fromCache) {
        lazyCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (fromDedup) {
        lazyDedupHits_.fetch_add(1ull, std::memory_order_relaxed);
    }
}

bool PackCache::TryLoad(
    Stage stage,
    const D3D12_SHADER_BYTECODE& originalSource,
    TranslatedShaderRecord& out,
    uint32_t rejectFeatureMask) const noexcept
{
    out = {};
    if (!IsLoaded() || !originalSource.pShaderBytecode ||
        originalSource.BytecodeLength < 32u || originalSource.BytecodeLength > kMaxRecordBytes) {
        return false;
    }
    const auto* source = static_cast<const uint8_t*>(originalSource.pShaderBytecode);
    bool validDxbc = false;
    const size_t containerSize = detail::ResolveDxbcContainerLength(
        source, originalSource.BytecodeLength, &validDxbc);
    if (!validDxbc) {
        return false;
    }
    const auto sha = pc_compat::ComputeSha256Array(source, containerSize);
    const PackIndexEntry* entry = FindIndexEntry(stage, sha);
    if (!entry && containerSize != originalSource.BytecodeLength) {
        const auto fullSha = pc_compat::ComputeSha256Array(source, originalSource.BytecodeLength);
        entry = FindIndexEntry(stage, fullSha);
    }
    if (!entry) {
        lookupMisses_.fetch_add(1ull, std::memory_order_relaxed);
        RecordShaderAudit_(sha, stage, 0u, 0u, false, nullptr);
        return false;
    }
    const uint32_t rejectedBits = entry->featureMask & (rejectFeatureMask | ~kKnownPcshFeatures);
    if (rejectedBits != 0u) {
        rejectedByFeatureMask_.fetch_add(1ull, std::memory_order_relaxed);
        RecordShaderAudit_(entry->sourceSha256, stage, entry->featureMask, rejectedBits, true, nullptr);
        return false;
    }
    if (!LoadRecordFromEntry(*entry, out)) {
        out = {};
        return false;
    }
    lookupHits_.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

HRESULT PackCache::TryCreateComputePipeline(
    ID3D12Device* device,
    const D3D12_SHADER_BYTECODE& originalCs,
    REFIID iid,
    void** outPso,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
    std::shared_ptr<const TranslatedComputePlan>& outPlan,
    uint32_t rejectFeatureMask,
    const PipelineLibraryHooks* libraryHooks) const noexcept
try
{
    outRootSig.Reset();
    outPlan.reset();
    if (!device || !outPso) {
        return E_INVALIDARG;
    }
    *outPso = nullptr;
    const auto* entry = FindMatchingEntry(Stage::Compute, originalCs, rejectFeatureMask);
    if (!entry) return S_FALSE;
    // Canonical 4-phase sync fallback: Prepare -> TryLoad -> CompileAndStore -> Publish.
    // Phase 1: Prepare (immutable root signature, binding plan, DXIL, and cache key).
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
    std::shared_ptr<const TranslatedComputePlan> plan;
    std::vector<uint8_t> dxil;
    HRESULT hr = PrepareComputeFromEntry(device, *entry, rs, plan, dxil);
    if (hr != S_OK || !rs || !plan || dxil.empty()) {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs.Get();
    desc.CS = {dxil.data(), dxil.size()};
    std::wstring cacheKey;
    bool loadedFromLib = false;
    // Phase 2: TryLoad (via optional PipelineLibrary hooks).
    if (libraryHooks && libraryHooks->tryLoadCompute) {
        cacheKey = BuildUnifiedComputePsoCacheKey(
            plan->hostPipelineIdentity,
            (plan->featureMask & kFeatStaticSamplers) != 0u,
            rs.Get(),
            plan->allStaticSamplersPrimed);
        hr = libraryHooks->tryLoadCompute(libraryHooks->context, cacheKey.c_str(), &desc, iid, outPso);
        if (SUCCEEDED(hr) && *outPso) {
            loadedFromLib = true;
            libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    // Phase 3: CompileAndStore (native compute PSO creation + optional library store).
    if (!loadedFromLib) {
        hr = device->CreateComputePipelineState(&desc, iid, outPso);
        if (SUCCEEDED(hr) && *outPso && libraryHooks && libraryHooks->storePipeline && !cacheKey.empty()) {
            libraryHooks->storePipeline(libraryHooks->context, cacheKey.c_str(),
                static_cast<ID3D12PipelineState*>(*outPso));
        }
    }
    // Phase 4: Publish (commit outputs and pack telemetry).
    if (FAILED(hr) || !*outPso) {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return FAILED(hr) ? hr : E_FAIL;
    }
    outRootSig = std::move(rs);
    outPlan = std::move(plan);
    computePsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
    return S_OK;
}
catch (const std::bad_alloc&) {
    computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    return E_OUTOFMEMORY;
}
catch (...) {
    computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
    return E_FAIL;
}

std::vector<ShaderAuditEntry> PackCache::SnapshotAuditEntries() const noexcept
try
{
    if (!audit_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(audit_->mutex);
    return audit_->entries;
}
catch (...) {
    return {};
}

std::array<char, 640u> PackCache::FormatTelemetryLine() const noexcept
{
    const auto t = Telemetry();
    std::array<char, 640u> line{};
    std::snprintf(line.data(), line.size(),
        "loaded=%u entries=%u rawBase=%u csCreated=%llu csFailed=%llu vsPsCreated=%llu msPsCreated=%llu "
        "rejFeat=%llu misses=%llu vsPsFailed=%llu msPsFailed=%llu libHits=%llu "
        "msAtt=%llu gfxRej(as=%llu stg=%llu dbt=%llu parse=%llu miss=%llu prep=%llu) "
        "find(miss=%llu featRej=%llu) rejBits(mem=%llu riv=%llu oth=%llu uniqMem=%llu uniqRiv=%llu uniqMiss=%llu) "
        "lazy(reg=%llu mat=%llu hit=%llu dedup=%llu)",
        t.packLoaded ? 1u : 0u, t.entryCount, t.rawViewsBase, static_cast<unsigned long long>(t.computePsoCreated),
        static_cast<unsigned long long>(t.computePsoFailed), static_cast<unsigned long long>(t.graphicsPsoCreated),
        static_cast<unsigned long long>(t.meshPsoCreated), static_cast<unsigned long long>(t.rejectedByFeatureMask),
        static_cast<unsigned long long>(t.lookupMisses), static_cast<unsigned long long>(t.graphicsPsoFailed),
        static_cast<unsigned long long>(t.meshPsoFailed), static_cast<unsigned long long>(t.libraryCacheHits),
        static_cast<unsigned long long>(t.msSchedAttempts),
        static_cast<unsigned long long>(t.gfxSchedRejAs),
        static_cast<unsigned long long>(t.gfxSchedRejStage),
        static_cast<unsigned long long>(t.gfxSchedRejDepthBounds),
        static_cast<unsigned long long>(t.gfxSchedRejParse),
        static_cast<unsigned long long>(t.gfxSchedRejPackMiss),
        static_cast<unsigned long long>(t.gfxSchedRejPrep),
        static_cast<unsigned long long>(t.findPackMisses),
        static_cast<unsigned long long>(t.findFeatureRejects),
        static_cast<unsigned long long>(t.rejectedSlotMemory),
        static_cast<unsigned long long>(t.rejectedRootIndexedViews),
        static_cast<unsigned long long>(t.rejectedOtherFeature),
        static_cast<unsigned long long>(t.distinctRejectedSlotMemory),
        static_cast<unsigned long long>(t.distinctRejectedRootIndexedViews),
        static_cast<unsigned long long>(t.distinctPackMisses),
        static_cast<unsigned long long>(t.lazyRegistered),
        static_cast<unsigned long long>(t.lazyMaterialized),
        static_cast<unsigned long long>(t.lazyCacheHits),
        static_cast<unsigned long long>(t.lazyDedupHits));
    return line;
}

CacheTelemetrySnapshot PackCache::Telemetry() const noexcept
{
    return CacheTelemetrySnapshot{
        IsLoaded(),
        header_.entryCount,
        header_.MaxWave(),
        header_.viewHeapLimit,
        header_.rawViewsBase,
        lookupHits_.load(std::memory_order_relaxed),
        lookupMisses_.load(std::memory_order_relaxed),
        rejectedByFeatureMask_.load(std::memory_order_relaxed),
        bytesRead_.load(std::memory_order_relaxed),
        computePsoCreated_.load(std::memory_order_relaxed),
        computePsoFailed_.load(std::memory_order_relaxed),
        graphicsPsoCreated_.load(std::memory_order_relaxed),
        graphicsPsoFailed_.load(std::memory_order_relaxed),
        meshPsoCreated_.load(std::memory_order_relaxed),
        meshPsoFailed_.load(std::memory_order_relaxed),
        libraryCacheHits_.load(std::memory_order_relaxed),
        msSchedAttempts_.load(std::memory_order_relaxed),
        gfxSchedRejAs_.load(std::memory_order_relaxed),
        gfxSchedRejStage_.load(std::memory_order_relaxed),
        gfxSchedRejDepthBounds_.load(std::memory_order_relaxed),
        gfxSchedRejParse_.load(std::memory_order_relaxed),
        gfxSchedRejPackMiss_.load(std::memory_order_relaxed),
        gfxSchedRejPrep_.load(std::memory_order_relaxed),
        lazyRegistered_.load(std::memory_order_relaxed),
        lazyMaterialized_.load(std::memory_order_relaxed),
        lazyCacheHits_.load(std::memory_order_relaxed),
        lazyDedupHits_.load(std::memory_order_relaxed),
        findPackMisses_.load(std::memory_order_relaxed),
        findFeatureRejects_.load(std::memory_order_relaxed),
        rejectedSlotMemory_.load(std::memory_order_relaxed),
        rejectedRootIndexedViews_.load(std::memory_order_relaxed),
        rejectedOtherFeature_.load(std::memory_order_relaxed),
        distinctRejectedSlotMemory_.load(std::memory_order_relaxed),
        distinctRejectedRootIndexedViews_.load(std::memory_order_relaxed),
        distinctPackMisses_.load(std::memory_order_relaxed),
    };
}

void PackCache::RecordShaderAudit_(
    const std::array<uint8_t, 32>& sha256,
    Stage stage,
    uint32_t featureMask,
    uint32_t rejectedBits,
    bool foundInPack,
    ShaderAuditEntry* outSnapshot) const noexcept
try
{
    if (foundInPack) {
        if ((rejectedBits & kFeatSlotMemory) != 0u) {
            rejectedSlotMemory_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if ((rejectedBits & kFeatRootIndexedViews) != 0u) {
            rejectedRootIndexedViews_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if ((rejectedBits & ~(kFeatSlotMemory | kFeatRootIndexedViews)) != 0u) {
            rejectedOtherFeature_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    ShaderAuditEntry snapshot{sha256, stage, featureMask, rejectedBits, 1u, foundInPack};
    if (audit_) {
        std::lock_guard<std::mutex> lock(audit_->mutex);
        for (auto& e : audit_->entries) {
            if (e.stage == stage && e.foundInPack == foundInPack &&
                e.rejectedFeatureBits == rejectedBits && e.sourceSha256 == sha256) {
                if (e.hitCount < (std::numeric_limits<uint32_t>::max)()) {
                    ++e.hitCount;
                }
                snapshot = e;
                if (outSnapshot) {
                    *outSnapshot = snapshot;
                }
                return;
            }
        }
        if (!foundInPack) {
            distinctPackMisses_.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            if ((rejectedBits & kFeatSlotMemory) != 0u) {
                distinctRejectedSlotMemory_.fetch_add(1ull, std::memory_order_relaxed);
            }
            if ((rejectedBits & kFeatRootIndexedViews) != 0u) {
                distinctRejectedRootIndexedViews_.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (audit_->entries.size() < AuditState::kMaxEntries) {
            audit_->entries.push_back(snapshot);
        }
    }
    if (outSnapshot) {
        *outSnapshot = snapshot;
    }
}
catch (...) {
}

} // namespace pc_compat::translated_shader_cache
