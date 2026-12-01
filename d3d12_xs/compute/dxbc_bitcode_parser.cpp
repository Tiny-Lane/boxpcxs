#include "compute_internal.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace pc_compat::compute_detail {

namespace {

// ---------------------------------------------------------------------------
// Minimal bounds-checked LLVM 3.7 Bitstream reader for DXIL inspection
// (public LLVM Bitstream Container Format & DXIL Specification).
// ---------------------------------------------------------------------------

struct BitReader {
    std::span<const unsigned char> data;
    size_t bitPos = 0;
    size_t totalBits = 0;

    explicit BitReader(std::span<const unsigned char> bytes) noexcept
        : data(bytes), bitPos(0), totalBits(bytes.size() * 8u)
    {
    }

    bool ReadBits(UINT count, UINT32& out, size_t limitBit) noexcept
    {
        if (count > 32u || bitPos > limitBit || count > limitBit - bitPos) {
            return false;
        }
        if (count == 0u) {
            out = 0u;
            return true;
        }
        UINT32 value = 0u;
        UINT shift = 0u;
        UINT remaining = count;
        while (remaining > 0u) {
            const size_t byteIndex = bitPos >> 3u;
            const UINT bitOffset = static_cast<UINT>(bitPos & 7u);
            const UINT avail = (std::min)(remaining, 8u - bitOffset);
            const UINT mask = (1u << avail) - 1u;
            const UINT32 chunk = (static_cast<UINT32>(data[byteIndex]) >> bitOffset) & mask;
            value |= chunk << shift;
            bitPos += avail;
            shift += avail;
            remaining -= avail;
        }
        out = value;
        return true;
    }

    bool ReadVbr(UINT width, UINT64& out, size_t limitBit) noexcept
    {
        if (width < 2u || width > 32u) {
            return false;
        }
        UINT64 value = 0ull;
        UINT shift = 0u;
        const UINT32 payloadMask = (1u << (width - 1u)) - 1u;
        const UINT32 continueBit = 1u << (width - 1u);
        for (UINT step = 0; step < 64u; ++step) {
            UINT32 piece = 0u;
            if (!ReadBits(width, piece, limitBit)) {
                return false;
            }
            if (shift < 64u) {
                value |= static_cast<UINT64>(piece & payloadMask) << shift;
            }
            if ((piece & continueBit) == 0u) {
                out = value;
                return true;
            }
            shift += width - 1u;
        }
        return false;
    }

    bool Align32(size_t limitBit) noexcept
    {
        const size_t rem = bitPos & 31u;
        if (rem != 0u) {
            const size_t pad = 32u - rem;
            if (bitPos > limitBit || pad > limitBit - bitPos) {
                return false;
            }
            bitPos += pad;
        }
        return true;
    }
};

struct AbbrevOp {
    enum class Kind : unsigned char { Literal, Fixed, Vbr, Array, Char6, Blob };
    Kind kind = Kind::Literal;
    UINT64 arg = 0ull;
};

using AbbrevDef = std::vector<AbbrevOp>;

unsigned char DecodeChar6(UINT32 value) noexcept
{
    static constexpr char kTable[64] = {
        'a','b','c','d','e','f','g','h','i','j','k','l','m','n','o','p',
        'q','r','s','t','u','v','w','x','y','z','A','B','C','D','E','F',
        'G','H','I','J','K','L','M','N','O','P','Q','R','S','T','U','V',
        'W','X','Y','Z','0','1','2','3','4','5','6','7','8','9','.','_'
    };
    return static_cast<unsigned char>(kTable[value & 63u]);
}

bool ParseAbbrevDef(BitReader& reader, size_t limitBit, AbbrevDef& outDef)
{
    UINT64 numOps = 0ull;
    if (!reader.ReadVbr(5u, numOps, limitBit) || numOps > 128ull) {
        return false;
    }
    outDef.clear();
    outDef.reserve(static_cast<size_t>(numOps));
    for (UINT64 i = 0; i < numOps; ++i) {
        UINT32 isLiteral = 0u;
        if (!reader.ReadBits(1u, isLiteral, limitBit)) {
            return false;
        }
        AbbrevOp op{};
        if (isLiteral != 0u) {
            op.kind = AbbrevOp::Kind::Literal;
            if (!reader.ReadVbr(8u, op.arg, limitBit)) {
                return false;
            }
        } else {
            UINT32 encoding = 0u;
            if (!reader.ReadBits(3u, encoding, limitBit)) {
                return false;
            }
            switch (encoding) {
            case 1u:
                op.kind = AbbrevOp::Kind::Fixed;
                if (!reader.ReadVbr(5u, op.arg, limitBit) || op.arg > 32ull) {
                    return false;
                }
                break;
            case 2u:
                op.kind = AbbrevOp::Kind::Vbr;
                if (!reader.ReadVbr(5u, op.arg, limitBit) || op.arg < 2ull || op.arg > 32ull) {
                    return false;
                }
                break;
            case 3u:
                op.kind = AbbrevOp::Kind::Array;
                break;
            case 4u:
                op.kind = AbbrevOp::Kind::Char6;
                break;
            case 5u:
                op.kind = AbbrevOp::Kind::Blob;
                break;
            default:
                return false;
            }
        }
        outDef.push_back(op);
    }
    return true;
}

bool DecodeAbbreviatedRecord(
    BitReader& reader,
    size_t limitBit,
    const AbbrevDef& def,
    std::vector<UINT64>& recordValues)
{
    recordValues.clear();
    for (size_t i = 0; i < def.size(); ++i) {
        const AbbrevOp& op = def[i];
        switch (op.kind) {
        case AbbrevOp::Kind::Literal:
            recordValues.push_back(op.arg);
            break;
        case AbbrevOp::Kind::Fixed: {
            UINT32 v = 0u;
            if (!reader.ReadBits(static_cast<UINT>(op.arg), v, limitBit)) {
                return false;
            }
            recordValues.push_back(v);
            break;
        }
        case AbbrevOp::Kind::Vbr: {
            UINT64 v = 0ull;
            if (!reader.ReadVbr(static_cast<UINT>(op.arg), v, limitBit)) {
                return false;
            }
            recordValues.push_back(v);
            break;
        }
        case AbbrevOp::Kind::Char6: {
            UINT32 v = 0u;
            if (!reader.ReadBits(6u, v, limitBit)) {
                return false;
            }
            recordValues.push_back(DecodeChar6(v));
            break;
        }
        case AbbrevOp::Kind::Array: {
            if (i + 1u >= def.size()) {
                return false;
            }
            UINT64 count = 0ull;
            if (!reader.ReadVbr(6u, count, limitBit) || count > 65536ull) {
                return false;
            }
            const AbbrevOp& elem = def[++i];
            for (UINT64 e = 0; e < count; ++e) {
                if (elem.kind == AbbrevOp::Kind::Literal) {
                    recordValues.push_back(elem.arg);
                } else if (elem.kind == AbbrevOp::Kind::Fixed) {
                    UINT32 v = 0u;
                    if (!reader.ReadBits(static_cast<UINT>(elem.arg), v, limitBit)) {
                        return false;
                    }
                    recordValues.push_back(v);
                } else if (elem.kind == AbbrevOp::Kind::Vbr) {
                    UINT64 v = 0ull;
                    if (!reader.ReadVbr(static_cast<UINT>(elem.arg), v, limitBit)) {
                        return false;
                    }
                    recordValues.push_back(v);
                } else if (elem.kind == AbbrevOp::Kind::Char6) {
                    UINT32 v = 0u;
                    if (!reader.ReadBits(6u, v, limitBit)) {
                        return false;
                    }
                    recordValues.push_back(DecodeChar6(v));
                } else {
                    return false;
                }
            }
            break;
        }
        case AbbrevOp::Kind::Blob: {
            UINT64 blobLen = 0ull;
            if (!reader.ReadVbr(6u, blobLen, limitBit) || !reader.Align32(limitBit)) {
                return false;
            }
            if (blobLen > 1048576ull) {
                return false;
            }
            const size_t blobBits = static_cast<size_t>(blobLen) * 8u;
            if (reader.bitPos > limitBit || blobBits > limitBit - reader.bitPos) {
                return false;
            }
            reader.bitPos += blobBits;
            if (!reader.Align32(limitBit)) {
                return false;
            }
            break;
        }
        }
    }
    return true;
}

} // namespace

ParsedDxbcChunks ParseDxbcContainer(std::span<const unsigned char> blob) noexcept
{
    ParsedDxbcChunks result{};
    constexpr size_t kHeaderSize = 32;
    if (blob.size() < kHeaderSize || std::memcmp(blob.data(), "DXBC", 4) != 0) {
        return result;
    }

    UINT version = 0;
    UINT totalSize = 0;
    UINT chunkCount = 0;
    if (!ReadPod(blob, 20, version) || !ReadPod(blob, 24, totalSize) || !ReadPod(blob, 28, chunkCount)) {
        return result;
    }
    if (version != 1u || totalSize < kHeaderSize || totalSize > blob.size() ||
        chunkCount == 0u || chunkCount > 64u ||
        chunkCount > (totalSize - kHeaderSize) / sizeof(UINT)) {
        return result;
    }

    for (UINT i = 0; i < chunkCount; ++i) {
        UINT chunkOffset = 0;
        if (!ReadPod(blob, kHeaderSize + static_cast<size_t>(i) * sizeof(UINT), chunkOffset) ||
            chunkOffset > totalSize - 8u) {
            return result;
        }
        UINT chunkSize = 0;
        if (!ReadPod(blob, static_cast<size_t>(chunkOffset) + 4u, chunkSize) ||
            chunkSize > totalSize - chunkOffset - 8u) {
            return result;
        }
        const unsigned char* fcc = blob.data() + chunkOffset;
        const auto payload = blob.subspan(static_cast<size_t>(chunkOffset) + 8u, chunkSize);
        if (std::memcmp(fcc, "HASH", 4) == 0) {
            result.hashChunk = payload;
        } else if (std::memcmp(fcc, "SFI0", 4) == 0) {
            result.sfi0Chunk = payload;
        } else if (std::memcmp(fcc, "RTS0", 4) == 0) {
            result.rts0Chunk = payload;
        } else if (std::memcmp(fcc, "DXIL", 4) == 0) {
            result.dxilChunk = payload;
        } else if (std::memcmp(fcc, "SHEX", 4) == 0 || std::memcmp(fcc, "SHDR", 4) == 0) {
            result.shexChunk = payload;
        } else if (std::memcmp(fcc, "ACCC", 4) == 0) {
            result.acccChunk = payload;
        } else if (std::memcmp(fcc, "PSV0", 4) == 0) {
            result.psv0Chunk = payload;
        } else if (std::memcmp(fcc, "RDEF", 4) == 0) {
            result.rdefChunk = payload;
        }
    }

    result.valid = true;
    return result;
}

bool ParseLlvm37Bitcode(
    std::span<const unsigned char> bitcode,
    std::string& outTriple,
    std::vector<std::string>& outXboxIntrinsics)
{
    if (bitcode.size() < 4u ||
        bitcode[0] != 0x42u || bitcode[1] != 0x43u ||
        bitcode[2] != 0xC0u || bitcode[3] != 0xDEu) {
        return false;
    }

    BitReader reader(bitcode);
    reader.bitPos = 32u;

    std::unordered_map<UINT32, std::vector<AbbrevDef>> blockInfoAbbrevs;
    constexpr UINT32 kBlockInfoId = 0u;
    constexpr UINT32 kModuleBlockId = 8u;
    constexpr UINT32 kValueSymtabBlockId = 14u;

    auto handleRecord = [&](UINT32 blockId, UINT32& curBlockInfoTarget, bool& hasCurBiTarget,
                            UINT64 recordCode, std::span<const UINT64> payload) {
        if (blockId == kBlockInfoId && recordCode == 1ull && !payload.empty()) {
            curBlockInfoTarget = static_cast<UINT32>(payload[0]);
            hasCurBiTarget = true;
        } else if (blockId == kModuleBlockId && recordCode == 2ull) {
            outTriple.clear();
            outTriple.reserve(payload.size());
            for (const UINT64 ch : payload) {
                outTriple.push_back(static_cast<char>(ch & 0xFFu));
            }
        } else if (blockId == kValueSymtabBlockId && recordCode == 1ull && payload.size() >= 2u) {
            std::string sym;
            sym.reserve(payload.size() - 1u);
            for (size_t i = 1u; i < payload.size(); ++i) {
                sym.push_back(static_cast<char>(payload[i] & 0xFFu));
            }
            if (sym.starts_with("xbox.")) {
                outXboxIntrinsics.push_back(std::move(sym));
            }
        }
    };

    auto parseBlock = [&](auto&& self, UINT32 blockId, UINT abbrevLen,
                          const std::vector<AbbrevDef>& inherited, UINT depth, size_t limitBit) -> bool {
        if (depth > 16u || abbrevLen < 2u || abbrevLen > 32u) {
            return false;
        }
        std::vector<AbbrevDef> abbrevs = inherited;
        UINT32 curBiTarget = 0u;
        bool hasCurBiTarget = false;
        std::vector<UINT64> recordValues;

        while (reader.bitPos < limitBit) {
            UINT32 code = 0u;
            if (!reader.ReadBits(abbrevLen, code, limitBit)) {
                return false;
            }
            if (code == 0u) { // END_BLOCK
                return reader.Align32(limitBit);
            }
            if (code == 1u) { // ENTER_SUBBLOCK
                UINT64 subId = 0ull;
                UINT64 subAbbrevLen = 0ull;
                UINT32 subWords = 0u;
                if (!reader.ReadVbr(8u, subId, limitBit) || !reader.ReadVbr(4u, subAbbrevLen, limitBit) ||
                    !reader.Align32(limitBit) || !reader.ReadBits(32u, subWords, limitBit)) {
                    return false;
                }
                const size_t subBits = static_cast<size_t>(subWords) * 32u;
                if (reader.bitPos > limitBit || subBits > limitBit - reader.bitPos) {
                    return false;
                }
                const size_t endBit = reader.bitPos + subBits;
                if (subId == kBlockInfoId || subId == kModuleBlockId || subId == kValueSymtabBlockId) {
                    const auto it = blockInfoAbbrevs.find(static_cast<UINT32>(subId));
                    static const std::vector<AbbrevDef> kEmptyAbbrevs;
                    if (!self(self, static_cast<UINT32>(subId), static_cast<UINT>(subAbbrevLen),
                              it != blockInfoAbbrevs.end() ? it->second : kEmptyAbbrevs,
                              depth + 1u, endBit)) {
                        return false;
                    }
                }
                reader.bitPos = endBit;
                continue;
            }
            if (code == 2u) { // DEFINE_ABBREV
                AbbrevDef def;
                if (!ParseAbbrevDef(reader, limitBit, def)) {
                    return false;
                }
                if (blockId == kBlockInfoId && hasCurBiTarget) {
                    blockInfoAbbrevs[curBiTarget].push_back(std::move(def));
                } else {
                    abbrevs.push_back(std::move(def));
                }
                continue;
            }
            if (code == 3u) { // UNABBREV_RECORD
                UINT64 recCode = 0ull;
                UINT64 numOps = 0ull;
                if (!reader.ReadVbr(6u, recCode, limitBit) ||
                    !reader.ReadVbr(6u, numOps, limitBit) || numOps > 65536ull) {
                    return false;
                }
                recordValues.clear();
                recordValues.reserve(static_cast<size_t>(numOps));
                for (UINT64 i = 0; i < numOps; ++i) {
                    UINT64 val = 0ull;
                    if (!reader.ReadVbr(6u, val, limitBit)) {
                        return false;
                    }
                    recordValues.push_back(val);
                }
                handleRecord(blockId, curBiTarget, hasCurBiTarget, recCode, recordValues);
                continue;
            }

            const size_t abbrevIndex = static_cast<size_t>(code - 4u);
            if (abbrevIndex >= abbrevs.size()) {
                return false;
            }
            if (!DecodeAbbreviatedRecord(reader, limitBit, abbrevs[abbrevIndex], recordValues)) {
                return false;
            }
            if (!recordValues.empty()) {
                const UINT64 recCode = recordValues[0];
                const std::span<const UINT64> payload(recordValues.data() + 1u, recordValues.size() - 1u);
                handleRecord(blockId, curBiTarget, hasCurBiTarget, recCode, payload);
            }
        }
        return true;
    };

    static const std::vector<AbbrevDef> kTopLevelAbbrevs;
    if (!parseBlock(parseBlock, UINT32_MAX, 2u, kTopLevelAbbrevs, 0u, reader.totalBits)) {
        return false;
    }

    std::sort(outXboxIntrinsics.begin(), outXboxIntrinsics.end());
    outXboxIntrinsics.erase(std::unique(outXboxIntrinsics.begin(), outXboxIntrinsics.end()),
                            outXboxIntrinsics.end());
    return true;
}

} // namespace pc_compat::compute_detail
