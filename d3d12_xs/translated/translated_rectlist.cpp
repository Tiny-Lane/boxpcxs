#include "translated_rectlist.h"
#include "../../common/pc_compat_hash.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace pc_compat::translated_gfx {
namespace {

constexpr uint32_t kRectListVertexCount = 6u;

inline uint32_t ReadU32Le(const uint8_t* p) noexcept
{
    uint32_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void AppendU32Le(std::vector<uint8_t>& out, uint32_t v)
{
    const uint8_t b[4] = {
        static_cast<uint8_t>(v & 0xFFu),
        static_cast<uint8_t>((v >> 8u) & 0xFFu),
        static_cast<uint8_t>((v >> 16u) & 0xFFu),
        static_cast<uint8_t>((v >> 24u) & 0xFFu),
    };
    out.insert(out.end(), b, b + 4u);
}

inline void AppendU16Le(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
}

inline void PadTo4(std::vector<uint8_t>& out)
{
    while ((out.size() & 3u) != 0u) {
        out.push_back(0u);
    }
}

// ---------------------------------------------------------------------------
// Public DXBC/DXIL container modified-MD5 checksum (written to header [4..19]).
// Standard MD5 round function with DXBC tail block layout:
//   - Input hashed is container bytes [20 .. totalSize).
//   - If rem < 56: single final block with w0 = n*8, rem + 0x80 + 0s, w15 = (n*2)|1.
//   - If rem >= 56: pad rem + 0x80 + 0s to 64B, then final block with
//     w0 = n*8, zeros, w15 = (n*2)|1.
// ---------------------------------------------------------------------------
void Md5TransformBlock(uint32_t state[4], const uint8_t block[64]) noexcept
{
    static constexpr uint32_t kShift[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
    };
    static constexpr uint32_t kConst[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
        0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
        0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
        0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
        0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
    };

    uint32_t m[16]{};
    for (uint32_t i = 0u; i < 16u; ++i) {
        m[i] = ReadU32Le(block + i * 4u);
    }
    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t f = 0u;
        uint32_t g = 0u;
        if (i < 16u) {
            f = (b & c) | ((~b) & d);
            g = i;
        } else if (i < 32u) {
            f = (d & b) | ((~d) & c);
            g = (5u * i + 1u) & 15u;
        } else if (i < 48u) {
            f = b ^ c ^ d;
            g = (3u * i + 5u) & 15u;
        } else {
            f = c ^ (b | (~d));
            g = (7u * i) & 15u;
        }
        const uint32_t tmp = a + f + kConst[i] + m[g];
        a = d;
        d = c;
        c = b;
        b = b + std::rotl(tmp, static_cast<int>(kShift[i]));
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void ComputeDxbcContainerHash(std::vector<uint8_t>& container) noexcept
{
    if (container.size() < 20u) {
        return;
    }
    const uint8_t* body = container.data() + 20u;
    const size_t bodyLen = container.size() - 20u;
    uint32_t state[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};

    size_t pos = 0u;
    while (bodyLen - pos >= 64u) {
        Md5TransformBlock(state, body + pos);
        pos += 64u;
    }

    const size_t rem = bodyLen - pos;
    const uint32_t bitLenLo = static_cast<uint32_t>(bodyLen * 8u);
    const uint32_t dxbcWord15 = static_cast<uint32_t>((bodyLen * 2u) | 1u);

    if (rem >= 56u) {
        uint8_t blk1[64]{};
        if (rem > 0u) {
            std::memcpy(blk1, body + pos, rem);
        }
        blk1[rem] = 0x80u;
        Md5TransformBlock(state, blk1);

        uint8_t blk2[64]{};
        std::memcpy(blk2, &bitLenLo, 4u);
        std::memcpy(blk2 + 60u, &dxbcWord15, 4u);
        Md5TransformBlock(state, blk2);
    } else {
        uint8_t blk[64]{};
        std::memcpy(blk, &bitLenLo, 4u);
        if (rem > 0u) {
            std::memcpy(blk + 4u, body + pos, rem);
        }
        blk[4u + rem] = 0x80u;
        std::memcpy(blk + 60u, &dxbcWord15, 4u);
        Md5TransformBlock(state, blk);
    }

    for (uint32_t i = 0u; i < 4u; ++i) {
        std::memcpy(container.data() + 4u + i * 4u, &state[i], 4u);
    }
}

bool FindDxbcChunk(
    std::span<const uint8_t> container,
    const char fourcc[4],
    std::span<const uint8_t>& outPayload) noexcept
{
    outPayload = {};
    if (container.size() < 32u || std::memcmp(container.data(), "DXBC", 4u) != 0) {
        return false;
    }
    const uint32_t totalSize = ReadU32Le(container.data() + 24u);
    const uint32_t partCount = ReadU32Le(container.data() + 28u);
    if (totalSize > container.size() || partCount == 0u || partCount > 64u ||
        static_cast<size_t>(partCount) > (container.size() - 32u) / 4u) {
        return false;
    }
    const size_t tableEnd = 32u + 4u * static_cast<size_t>(partCount);
    for (uint32_t i = 0u; i < partCount; ++i) {
        const size_t off = ReadU32Le(container.data() + 32u + 4u * i);
        if (off < tableEnd || off > container.size() - 8u) {
            continue;
        }
        const uint32_t chunkSize = ReadU32Le(container.data() + off + 4u);
        const size_t payloadOff = off + 8u;
        if (chunkSize > container.size() - payloadOff) {
            continue;
        }
        if (std::memcmp(container.data() + off, fourcc, 4u) == 0) {
            outPayload = container.subspan(payloadOff, chunkSize);
            return true;
        }
    }
    return false;
}

// Maps D3D_NAME (OSG1 SystemValueType) to DXIL SemanticKind enum.
uint8_t MapSystemValueToDxilSemanticKind(uint32_t sysVal) noexcept
{
    switch (sysVal) {
    case 0u: return 0u;  // Arbitrary
    case 1u: return 3u;  // SV_Position -> Position
    case 2u: return 6u;  // SV_ClipDistance -> ClipDistance
    case 3u: return 7u;  // SV_CullDistance -> CullDistance
    case 4u: return 4u;  // SV_RenderTargetArrayIndex -> RenderTargetArrayIndex
    case 5u: return 5u;  // SV_ViewportArrayIndex -> ViewportArrayIndex
    case 7u: return 10u; // SV_PrimitiveID -> PrimitiveID
    default: return 0u;
    }
}

// Maps D3D_REGISTER_COMPONENT_TYPE (1=UINT32, 2=SINT32, 3=FLOAT32) to DXIL CompType.
uint8_t MapComponentTypeToDxil(uint32_t compType) noexcept
{
    switch (compType) {
    case 1u: return 5u; // U32
    case 2u: return 4u; // I32
    case 3u: return 9u; // F32
    default: return 9u;
    }
}

// Computes element column span [startCol, startCol + cols).
void DecodeMaskSpan(uint8_t mask, uint8_t& outStartCol, uint8_t& outCols) noexcept
{
    const uint8_t m = static_cast<uint8_t>(mask & 0x0Fu);
    if (m == 0u) {
        outStartCol = 0u;
        outCols = 0u;
        return;
    }
    outStartCol = static_cast<uint8_t>(std::countr_zero(m));
    const uint8_t highBit = static_cast<uint8_t>(7u - std::countl_zero(m));
    outCols = static_cast<uint8_t>(highBit - outStartCol + 1u);
}

uint8_t ElementInterpolationMode(const RectListSignatureElement& elem) noexcept
{
    if (elem.systemValueType == 1u) {
        return 4u; // LinearNoperspective (required for SV_Position)
    }
    if (elem.flatProvoking || elem.componentType != 3u ||
        elem.systemValueType == 4u || elem.systemValueType == 5u) {
        return 1u; // Constant (nointerpolation)
    }
    return 2u; // Linear
}

uint8_t SignatureInterpolationMode(const RectListSignature& sig,
                                   const RectListSignatureElement& element, bool isOutput) noexcept
{
    if (isOutput) {
        const auto pixelMode = sig.psInputModes[element.registerIndex];
        if (pixelMode != 0u) return static_cast<uint8_t>(pixelMode - 1u);
    }
    // A PS can pack a nointerpolation float alongside SV_PrimitiveID. GS output
    // must use one mode for that row even when older PS metadata lacks modes.
    if (isOutput && sig.primitiveIdOutput &&
        element.registerIndex == sig.primitiveIdOutput->registerIndex) return 1u;
    const auto vertexMode = sig.vsOutputModes[element.registerIndex];
    if (vertexMode != 0u) return static_cast<uint8_t>(vertexMode - 1u);
    return ElementInterpolationMode(element);
}

// DXIL's OSG1 and ISG1 chunks carry allocation and semantics but omit
// interpolation. Read the matching side of the PSVRuntimeInfo1 signature.
bool ReadPsvInterpolationRows(std::span<const uint8_t> dxil, bool output,
                              std::array<uint8_t, 32>& modes) noexcept
{
    std::span<const uint8_t> psv;
    if (!FindDxbcChunk(dxil, "PSV0", psv)) return true;
    bool truncated = false;
    const auto consume = [&](size_t count, size_t stride = 1u) {
        if (stride == 0u || count > psv.size() / stride) {
            truncated = true;
            return std::span<const uint8_t>{};
        }
        const auto bytes = psv.first(count * stride);
        psv = psv.subspan(bytes.size());
        return bytes;
    };
    const auto readDword = [&]() {
        const auto bytes = consume(4u);
        return bytes.empty() ? 0u : ReadU32Le(bytes.data());
    };

    const auto info = consume(readDword());
    if (truncated) return false;
    if (info.size() < 36u) return true; // PSVRuntimeInfo0 has no signature.
    const size_t inputCount = info[28u];
    const size_t outputCount = info[29u];
    const size_t count = output ? outputCount : inputCount;
    if (count == 0u) return true;

    const uint32_t resources = readDword();
    if (resources != 0u) consume(resources, readDword());
    consume(readDword()); // PSV string table bytes
    consume(readDword(), sizeof(uint32_t)); // semantic index table
    const uint32_t stride = readDword();
    if (stride < 16u) return false;
    const auto elements = consume(inputCount + outputCount, stride);
    if (truncated) return false;

    const size_t first = output ? inputCount : 0u;
    for (size_t i = first; i < first + count; ++i) {
        const auto record = elements.subspan(i * stride, stride);
        if ((record[10u] & 0x40u) == 0u) continue; // not packed
        const size_t row = record[9u];
        const size_t rows = record[8u];
        const uint8_t mode = record[13u];
        if (row >= modes.size() || rows == 0u || rows > modes.size() - row || mode > 7u) return false;
        const auto encoded = static_cast<uint8_t>(mode + 1u);
        for (auto& packedMode : std::span(modes).subspan(row, rows)) {
            if (packedMode != 0u && packedMode != encoded) return false;
            packedMode = encoded;
        }
    }
    return true;
}

bool ElementUsesIntegerOps(const RectListSignatureElement& elem) noexcept
{
    return elem.componentType == 1u || elem.componentType == 2u;
}

bool ElementIsFlatProvoking(const RectListSignatureElement& elem) noexcept
{
    return elem.flatProvoking || ElementUsesIntegerOps(elem) ||
           elem.systemValueType == 4u || elem.systemValueType == 5u;
}

// Without PSV0, infer one mode per row from the types OSG1 still exposes.
void NormalizeRowInterpolationModes(RectListSignature& sig) noexcept
{
    uint32_t flatRowMask = 0u;
    for (const auto& e : sig.elements) {
        if (e.registerIndex < 32u && ElementIsFlatProvoking(e)) {
            flatRowMask |= (1u << e.registerIndex);
        }
    }
    if (flatRowMask == 0u) {
        return;
    }
    for (auto& e : sig.elements) {
        if (e.registerIndex < 32u && sig.vsOutputModes[e.registerIndex] == 0u && e.systemValueType != 1u &&
            (flatRowMask & (1u << e.registerIndex)) != 0u) {
            e.flatProvoking = true;
        }
    }
}

// Builds an ISG1 or OSG1 chunk payload from a parsed RectListSignature.
std::vector<uint8_t> BuildSignatureChunkPayload(
    const RectListSignature& sig,
    bool isOutput)
{
    const uint32_t inputCount = static_cast<uint32_t>(sig.elements.size());
    const uint32_t count = inputCount + (isOutput && sig.primitiveIdOutput ? 1u : 0u);
    std::vector<uint8_t> out;
    out.reserve(8u + static_cast<size_t>(count) * 32u + 128u);
    AppendU32Le(out, count);
    AppendU32Le(out, 8u); // ParamOffset

    // Reserve table entries; fill name offsets after string table construction.
    const size_t tableStart = out.size();
    out.resize(tableStart + static_cast<size_t>(count) * 32u, 0u);

    std::unordered_map<std::string, uint32_t> nameOffsets;
    for (uint32_t i = 0u; i < count; ++i) {
        const auto& e = i < inputCount ? sig.elements[i] : *sig.primitiveIdOutput;
        uint32_t nameOff = 0u;
        const auto it = nameOffsets.find(e.semanticName);
        if (it != nameOffsets.end()) {
            nameOff = it->second;
        } else {
            nameOff = static_cast<uint32_t>(out.size());
            nameOffsets.emplace(e.semanticName, nameOff);
            out.insert(out.end(), e.semanticName.begin(), e.semanticName.end());
            out.push_back(0u);
        }

        const size_t entryOff = tableStart + static_cast<size_t>(i) * 32u;
        const uint32_t stream = static_cast<uint32_t>(e.stream);
        const uint8_t mask = static_cast<uint8_t>(e.mask & 0x0Fu);
        const uint8_t rwMask = isOutput
            ? static_cast<uint8_t>(0x0Fu & ~mask)
            : mask;
        const uint32_t minPrec = static_cast<uint32_t>(e.minPrecision);

        std::memcpy(out.data() + entryOff + 0u, &stream, 4u);
        std::memcpy(out.data() + entryOff + 4u, &nameOff, 4u);
        std::memcpy(out.data() + entryOff + 8u, &e.semanticIndex, 4u);
        std::memcpy(out.data() + entryOff + 12u, &e.systemValueType, 4u);
        std::memcpy(out.data() + entryOff + 16u, &e.componentType, 4u);
        std::memcpy(out.data() + entryOff + 20u, &e.registerIndex, 4u);
        out[entryOff + 24u] = mask;
        out[entryOff + 25u] = rwMask;
        out[entryOff + 26u] = 0u;
        out[entryOff + 27u] = 0u;
        std::memcpy(out.data() + entryOff + 28u, &minPrec, 4u);
    }

    if (count > inputCount) {
        // Signature metadata indices follow declaration order. DXBC chunks
        // sort the packed records by register and starting component instead.
        const auto& primitive = *sig.primitiveIdOutput;
        const auto beforePrimitive = [&](const RectListSignatureElement& e) {
            return e.registerIndex < primitive.registerIndex ||
                (e.registerIndex == primitive.registerIndex &&
                 std::countr_zero(e.mask) < std::countr_zero(primitive.mask));
        };
        const auto insertion = std::find_if_not(sig.elements.begin(), sig.elements.end(), beforePrimitive);
        const size_t index = static_cast<size_t>(insertion - sig.elements.begin());
        if (index < inputCount) {
            std::array<uint8_t, 32u> record{};
            auto* first = out.data() + tableStart + index * record.size();
            auto* last = out.data() + tableStart + inputCount * record.size();
            std::memcpy(record.data(), last, record.size());
            std::memmove(first + record.size(), first, last - first);
            std::memcpy(first, record.data(), record.size());
        }
    }

    PadTo4(out);
    return out;
}

// Computes exact input-scalar -> output-scalar dependency bitmask table.
// - SV_Position x, y, w drive corner selection. Every interpolant uses the
//   selected vertex order, including integer and flat declared outputs.
// - Every active scalar influences its own corresponding output scalar.
struct DependencyTable {
    uint32_t inputScalars = 0u;   // Highest used input scalar plus one.
    uint32_t outputScalars = 0u;  // Includes an optional GS-generated primitive ID.
    uint32_t outputVectors = 0u;  // Full PSV0 output register rows.
    uint32_t dwordsPerInput = 0u;
    std::vector<uint32_t> maskTable; // (sig.vectorCount * 4) * dwordsPerInput
};

DependencyTable BuildDependencyTable(const RectListSignature& sig)
{
    DependencyTable dt{};
    uint32_t maxScalar = 0u;
    for (const auto& e : sig.elements) {
        uint8_t startCol = 0u;
        uint8_t cols = 0u;
        DecodeMaskSpan(e.mask, startCol, cols);
        const uint32_t endScalar = e.registerIndex * 4u + static_cast<uint32_t>(startCol + cols);
        if (endScalar > maxScalar) {
            maxScalar = endScalar;
        }
    }
    dt.inputScalars = maxScalar;
    dt.outputScalars = maxScalar;
    dt.outputVectors = sig.vectorCount;
    if (sig.primitiveIdOutput) {
        const auto& primitive = *sig.primitiveIdOutput;
        uint8_t startCol = 0u;
        uint8_t cols = 0u;
        DecodeMaskSpan(primitive.mask, startCol, cols);
        dt.outputScalars = std::max(dt.outputScalars, primitive.registerIndex * 4u + startCol + cols);
        dt.outputVectors = std::max(dt.outputVectors, primitive.registerIndex + 1u);
    }
    dt.dwordsPerInput = (dt.outputVectors * 4u + 31u) / 32u;
    const uint32_t paddedInputScalars = sig.vectorCount * 4u;
    dt.maskTable.assign(static_cast<size_t>(paddedInputScalars) * dt.dwordsPerInput, 0u);

    std::vector<uint32_t> interpOutMask(dt.dwordsPerInput, 0u);
    const auto setBit = [](uint32_t* words, uint32_t bitIndex) noexcept {
        words[bitIndex >> 5u] |= (1u << (bitIndex & 31u));
    };

    for (const auto& e : sig.elements) {
        for (uint8_t c = 0u; c < 4u; ++c) {
            if ((e.mask & (1u << c)) == 0u) {
                continue;
            }
            const uint32_t scalarIdx = e.registerIndex * 4u + static_cast<uint32_t>(c);
            if (scalarIdx < paddedInputScalars) {
                setBit(dt.maskTable.data() + static_cast<size_t>(scalarIdx) * dt.dwordsPerInput, scalarIdx);
                setBit(interpOutMask.data(), scalarIdx);
            }
        }
    }

    if (sig.positionElementIndex >= 0 &&
        static_cast<size_t>(sig.positionElementIndex) < sig.elements.size()) {
        const auto& pos = sig.elements[static_cast<size_t>(sig.positionElementIndex)];
        const uint32_t posBase = pos.registerIndex * 4u;
        constexpr uint32_t kCornerDrivers[3] = {0u, 1u, 3u}; // x, y, w
        for (const uint32_t comp : kCornerDrivers) {
            if ((pos.mask & (1u << comp)) == 0u) {
                continue;
            }
            const uint32_t inIdx = posBase + comp;
            if (inIdx < paddedInputScalars) {
                uint32_t* row = dt.maskTable.data() + static_cast<size_t>(inIdx) * dt.dwordsPerInput;
                for (uint32_t w = 0u; w < dt.dwordsPerInput; ++w) {
                    row[w] |= interpOutMask[w];
                }
            }
        }
    }

    return dt;
}

// Builds PSV0 chunk payload (PSVRuntimeInfo3 for gs_6_0).
std::vector<uint8_t> BuildPsv0ChunkPayload(
    const RectListSignature& sig,
    const DependencyTable& deps)
{
    // String table starts with empty string '\0' at offset 0 (used for system values).
    std::vector<uint8_t> strTable;
    strTable.push_back(0u);

    std::vector<uint32_t> semIndexTable;
    std::unordered_map<uint32_t, uint32_t> semIndexOffsets;
    const auto internSemIndex = [&](uint32_t idx) -> uint32_t {
        const auto it = semIndexOffsets.find(idx);
        if (it != semIndexOffsets.end()) {
            return it->second;
        }
        const uint32_t off = static_cast<uint32_t>(semIndexTable.size());
        semIndexTable.push_back(idx);
        semIndexOffsets.emplace(idx, off);
        return off;
    };

    const auto internStr = [&](const std::string& s) -> uint32_t {
        const uint32_t off = static_cast<uint32_t>(strTable.size());
        strTable.insert(strTable.end(), s.begin(), s.end());
        strTable.push_back(0u);
        return off;
    };

    struct PsvSigElem {
        uint32_t semanticName = 0u;
        uint32_t semanticIndexes = 0u;
        uint8_t rows = 1u;
        uint8_t startRow = 0u;
        uint8_t colsAndStart = 0u;
        uint8_t semanticKind = 0u;
        uint8_t componentType = 3u;
        uint8_t interpMode = 2u;
        uint8_t dynIdxAndStream = 0u;
        uint8_t reserved = 0u;
    };
    static_assert(sizeof(PsvSigElem) == 16u);

    const auto makeSigElems = [&](bool isOutput) {
        std::vector<PsvSigElem> list;
        const size_t count = sig.elements.size() + (isOutput && sig.primitiveIdOutput ? 1u : 0u);
        list.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const auto& e = i < sig.elements.size() ? sig.elements[i] : *sig.primitiveIdOutput;
            PsvSigElem pe{};
            const uint8_t semKind = MapSystemValueToDxilSemanticKind(e.systemValueType);
            pe.semanticName = (semKind == 0u) ? internStr(e.semanticName) : 0u;
            pe.semanticIndexes = internSemIndex(e.semanticIndex);
            pe.rows = 1u;
            pe.startRow = static_cast<uint8_t>(e.registerIndex);
            uint8_t startCol = 0u;
            uint8_t cols = 0u;
            DecodeMaskSpan(e.mask, startCol, cols);
            pe.colsAndStart = static_cast<uint8_t>(
                (cols & 0x0Fu) | ((startCol & 0x03u) << 4u) | 0x40u);
            pe.semanticKind = semKind;
            pe.componentType = static_cast<uint8_t>(e.componentType);
            pe.interpMode = SignatureInterpolationMode(sig, e, isOutput);
            pe.dynIdxAndStream = static_cast<uint8_t>((e.stream & 0x03u) << 4u);
            pe.reserved = 0u;
            list.push_back(pe);
        }
        return list;
    };

    const std::vector<PsvSigElem> inElems = makeSigElems(false);
    const std::vector<PsvSigElem> outElems = makeSigElems(true);
    const uint32_t entryNameOff = internStr("main");
    PadTo4(strTable);

    std::vector<uint8_t> out;
    out.reserve(512u);

    // PSVRuntimeInfo3 size = 52 bytes (13 dwords).
    AppendU32Le(out, 52u);
    AppendU32Le(out, 3u);          // GS.InputPrimitive = Triangle
    AppendU32Le(out, 5u);          // GS.OutputTopology = TriangleStrip
    AppendU32Le(out, 1u);          // GS.OutputStreamMask = stream 0
    AppendU32Le(out, 1u);          // GS.OutputPositionPresent = 1
    AppendU32Le(out, 0u);          // MinimumExpectedWaveLaneCount
    AppendU32Le(out, 0xFFFFFFFFu); // MaximumExpectedWaveLaneCount
    // Bytes 24..27: ShaderStage=2 (Geometry), UsesViewID=0, MaxVertexCount.
    out.push_back(2u);
    out.push_back(0u);
    AppendU16Le(out, static_cast<uint16_t>(kRectListVertexCount));
    // Bytes 28..31: SigInputElements, SigOutputElements, SigPatchConstOrPrimElements, SigInputVectors
    out.push_back(static_cast<uint8_t>(inElems.size()));
    out.push_back(static_cast<uint8_t>(outElems.size()));
    out.push_back(0u);
    out.push_back(static_cast<uint8_t>(sig.vectorCount));
    // Bytes 32..35: SigOutputVectors[0..3]
    out.push_back(static_cast<uint8_t>(deps.outputVectors));
    out.push_back(0u);
    out.push_back(0u);
    out.push_back(0u);
    // Bytes 36..47: NumThreadsX/Y/Z = 0
    AppendU32Le(out, 0u);
    AppendU32Le(out, 0u);
    AppendU32Le(out, 0u);
    // Bytes 48..51: EntryFunctionName offset in string table
    AppendU32Le(out, entryNameOff);

    // ResourceCount = 0
    AppendU32Le(out, 0u);

    // String table
    AppendU32Le(out, static_cast<uint32_t>(strTable.size()));
    out.insert(out.end(), strTable.begin(), strTable.end());

    // Semantic index table
    AppendU32Le(out, static_cast<uint32_t>(semIndexTable.size()));
    for (const uint32_t idx : semIndexTable) {
        AppendU32Le(out, idx);
    }

    // Signature elements (inputs followed by outputs)
    AppendU32Le(out, static_cast<uint32_t>(sizeof(PsvSigElem)));
    for (const auto& pe : inElems) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&pe);
        out.insert(out.end(), raw, raw + sizeof(pe));
    }
    for (const auto& pe : outElems) {
        const auto* raw = reinterpret_cast<const uint8_t*>(&pe);
        out.insert(out.end(), raw, raw + sizeof(pe));
    }

    // Input-to-output dependency table for stream 0 (UsesViewID == 0).
    for (const uint32_t word : deps.maskTable) {
        AppendU32Le(out, word);
    }

    return out;
}

// Forward declaration for LLVM 3.7 DXIL bitcode emitter (defined below).
std::vector<uint8_t> EmitRectListGsBitcode(
    const RectListSignature& sig,
    const DependencyTable& deps,
    uint64_t shaderFlags);

} // namespace

namespace {

// ---------------------------------------------------------------------------
// Minimal clean-room LLVM 3.7 Bitstream writer (public LLVM Bitcode format).
// Uses UNABBREV_RECORD (entry id = 3) throughout for maximum simplicity and
// provable bit-level correctness.
// ---------------------------------------------------------------------------
class BitstreamWriter {
public:
    void WriteMagic()
    {
        WriteBits(0x42u, 8u);
        WriteBits(0x43u, 8u);
        WriteBits(0xC0u, 8u);
        WriteBits(0xDEu, 8u);
    }

    void WriteBits(uint32_t value, uint32_t numBits)
    {
        for (uint32_t i = 0u; i < numBits; ++i) {
            const uint32_t bit = (value >> i) & 1u;
            curByte_ |= static_cast<uint8_t>(bit << curBit_);
            ++curBit_;
            if (curBit_ == 8u) {
                bytes_.push_back(curByte_);
                curByte_ = 0u;
                curBit_ = 0u;
            }
        }
    }

    void WriteVbr64(uint64_t value, uint32_t width)
    {
        const uint64_t threshold = 1ull << (width - 1u);
        const uint32_t payloadMask = static_cast<uint32_t>(threshold - 1ull);
        const uint32_t contBit = static_cast<uint32_t>(threshold);
        while (value >= threshold) {
            WriteBits(static_cast<uint32_t>(value & payloadMask) | contBit, width);
            value >>= (width - 1u);
        }
        WriteBits(static_cast<uint32_t>(value), width);
    }

    void Align32()
    {
        if (curBit_ != 0u) {
            bytes_.push_back(curByte_);
            curByte_ = 0u;
            curBit_ = 0u;
        }
        while ((bytes_.size() & 3u) != 0u) {
            bytes_.push_back(0u);
        }
    }

    void EnterSubblock(uint32_t blockId, uint32_t newAbbrevWidth)
    {
        const uint32_t outerAbbrev = abbrevStack_.empty() ? 2u : abbrevStack_.back();
        WriteBits(1u, outerAbbrev); // ENTER_SUBBLOCK
        WriteVbr64(blockId, 8u);
        WriteVbr64(newAbbrevWidth, 4u);
        Align32();
        const size_t sizeFieldByteOffset = bytes_.size();
        WriteBits(0u, 32u); // placeholder word count
        blockSizeOffsets_.push_back(sizeFieldByteOffset);
        abbrevStack_.push_back(newAbbrevWidth);
    }

    void ExitBlock()
    {
        const uint32_t innerAbbrev = abbrevStack_.back();
        WriteBits(0u, innerAbbrev); // END_BLOCK
        Align32();
        const size_t sizeFieldByteOffset = blockSizeOffsets_.back();
        blockSizeOffsets_.pop_back();
        abbrevStack_.pop_back();
        const uint32_t numWords = static_cast<uint32_t>(
            (bytes_.size() - (sizeFieldByteOffset + 4u)) / 4u);
        std::memcpy(bytes_.data() + sizeFieldByteOffset, &numWords, 4u);
    }

    void EmitRecord(uint32_t code, std::span<const uint64_t> vals)
    {
        const uint32_t curAbbrev = abbrevStack_.back();
        WriteBits(3u, curAbbrev); // UNABBREV_RECORD
        WriteVbr64(code, 6u);
        WriteVbr64(vals.size(), 6u);
        for (const uint64_t v : vals) {
            WriteVbr64(v, 6u);
        }
    }

    void EmitRecord(uint32_t code, std::initializer_list<uint64_t> vals)
    {
        const uint32_t curAbbrev = abbrevStack_.back();
        WriteBits(3u, curAbbrev);
        WriteVbr64(code, 6u);
        WriteVbr64(vals.size(), 6u);
        for (const uint64_t v : vals) {
            WriteVbr64(v, 6u);
        }
    }

    void EmitStringRecord(uint32_t code, std::string_view str)
    {
        const uint32_t curAbbrev = abbrevStack_.back();
        WriteBits(3u, curAbbrev);
        WriteVbr64(code, 6u);
        WriteVbr64(str.size(), 6u);
        for (const char ch : str) {
            WriteVbr64(static_cast<uint8_t>(ch), 6u);
        }
    }

    std::vector<uint8_t> TakeBytes()
    {
        Align32();
        return std::move(bytes_);
    }

private:
    std::vector<uint8_t> bytes_;
    uint8_t curByte_ = 0u;
    uint32_t curBit_ = 0u;
    std::vector<uint32_t> abbrevStack_;
    std::vector<size_t> blockSizeOffsets_;
};

inline uint64_t EncodeSignedVbr(int64_t v) noexcept
{
    return (v >= 0)
        ? (static_cast<uint64_t>(v) << 1u)
        : ((static_cast<uint64_t>(-v) << 1u) | 1ull);
}

std::vector<uint8_t> EmitRectListGsBitcode(
    const RectListSignature& sig,
    const DependencyTable& deps,
    uint64_t shaderFlags)
{
    const uint32_t inputCount = static_cast<uint32_t>(sig.elements.size());
    const uint32_t outputCount = inputCount + (sig.primitiveIdOutput ? 1u : 0u);
    const bool hasPrimitiveId = sig.primitiveIdOutput.has_value();
    const bool hasIntInputs = std::ranges::any_of(sig.elements, ElementUsesIntegerOps);
    const bool hasIntOutputs = hasIntInputs || hasPrimitiveId;

    // Build !dx.viewIdState payload:
    //   [numInputs, numOutputs0, depWords..., 0, 0, 0]
    const uint32_t viewIdWordsPerIn = (deps.outputScalars + 31u) / 32u;
    std::vector<uint64_t> viewIdState;
    viewIdState.reserve(2u + static_cast<size_t>(deps.inputScalars) * viewIdWordsPerIn + 3u);
    viewIdState.push_back(deps.inputScalars);
    viewIdState.push_back(deps.outputScalars);
    for (uint32_t inIdx = 0u; inIdx < deps.inputScalars; ++inIdx) {
        const size_t rowOff = static_cast<size_t>(inIdx) * deps.dwordsPerInput;
        for (uint32_t w = 0u; w < viewIdWordsPerIn; ++w) {
            viewIdState.push_back(deps.maskTable[rowOff + w]);
        }
    }
    viewIdState.push_back(0u);
    viewIdState.push_back(0u);
    viewIdState.push_back(0u);

    // Fixed Type IDs in TYPE_BLOCK.
    enum : uint32_t {
        kTyVoid        = 0u,
        kTyFnMain      = 1u,
        kTyPtrMain     = 2u,
        kTyFloat       = 3u,
        kTyI32         = 4u,
        kTyI8          = 5u,
        kTyI1          = 6u,
        kTyMetadata    = 7u,
        kTyFnLoadF32   = 8u,
        kTyPtrLoadF32  = 9u,
        kTyFnStoreF32  = 10u,
        kTyPtrStoreF32 = 11u,
        kTyFnStreamOp  = 12u,
        kTyPtrStreamOp = 13u,
        kTyViewIdArray = 14u,
        kTyFnLoadI32   = 15u,
        kTyPtrLoadI32  = 16u,
        kTyFnStoreI32  = 17u,
        kTyPtrStoreI32 = 18u,
        kTyFnPrimitive = 19u,
        kTyPtrPrimitive = 20u,
    };
    const uint32_t tyI64 = hasPrimitiveId ? 21u : (hasIntInputs ? 19u : 15u);
    const uint32_t numTypes = tyI64 + (shaderFlags != 0ull ? 1u : 0u);

    // Fixed Function Value IDs.
    constexpr uint32_t kValMain          = 0u;
    constexpr uint32_t kValLoadF32       = 1u;
    constexpr uint32_t kValStoreF32      = 2u;
    constexpr uint32_t kValEmitStream    = 3u;
    constexpr uint32_t kValCutStream     = 4u;
    uint32_t nextValId = 5u;
    const uint32_t valLoadI32 = hasIntInputs ? nextValId++ : 0u;
    const uint32_t valStoreI32 = hasIntOutputs ? nextValId++ : 0u;
    const uint32_t valPrimitiveId = hasPrimitiveId ? nextValId++ : 0u;

    // Collect all unique i32 and i8 constants needed by metadata and IR body.
    std::vector<uint32_t> i32Needed = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 8u, 97u, 98u};
    if (hasPrimitiveId) i32Needed.push_back(108u);
    std::vector<uint8_t> i8Needed = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 9u, 11u, 12u};
    for (uint32_t i = 0u; i < outputCount; ++i) {
        const auto& e = i < inputCount ? sig.elements[i] : *sig.primitiveIdOutput;
        uint8_t startCol = 0u;
        uint8_t cols = 0u;
        DecodeMaskSpan(e.mask, startCol, cols);
        const uint32_t localUsageMask = static_cast<uint32_t>((e.mask >> startCol) & 0x0Fu);
        i32Needed.push_back(i);
        i32Needed.push_back(e.semanticIndex);
        i32Needed.push_back(e.registerIndex);
        i32Needed.push_back(localUsageMask);
        i8Needed.push_back(startCol);
        i8Needed.push_back(cols);
        i8Needed.push_back(MapComponentTypeToDxil(e.componentType));
        i8Needed.push_back(MapSystemValueToDxilSemanticKind(e.systemValueType));
    }
    std::sort(i32Needed.begin(), i32Needed.end());
    i32Needed.erase(std::unique(i32Needed.begin(), i32Needed.end()), i32Needed.end());
    std::sort(i8Needed.begin(), i8Needed.end());
    i8Needed.erase(std::unique(i8Needed.begin(), i8Needed.end()), i8Needed.end());

    std::unordered_map<uint32_t, uint32_t> i32ValIds;
    std::unordered_map<uint8_t, uint32_t> i8ValIds;

    BitstreamWriter w;
    w.WriteMagic();
    w.EnterSubblock(8u, 3u); // MODULE_BLOCK

    // MODULE_CODE_VERSION = 1 (relative value IDs)
    w.EmitRecord(1u, {1u});

    // PARAMATTR_GROUP_BLOCK (id=10)
    w.EnterSubblock(10u, 3u);
    w.EmitRecord(3u, {1u, 0xFFFFFFFFu, 0u, 18u, 0u, 20u}); // group 1: nounwind readnone
    w.EmitRecord(3u, {2u, 0xFFFFFFFFu, 0u, 18u});          // group 2: nounwind
    w.ExitBlock();

    // PARAMATTR_BLOCK (id=9)
    w.EnterSubblock(9u, 3u);
    w.EmitRecord(2u, {1u}); // attr list 1 -> group 1
    w.EmitRecord(2u, {2u}); // attr list 2 -> group 2
    w.ExitBlock();

    // TYPE_BLOCK (id=17)
    w.EnterSubblock(17u, 4u);
    w.EmitRecord(1u, {numTypes});                                                  // NUMENTRY
    w.EmitRecord(2u, {});                                                          // 0: void
    w.EmitRecord(21u, {0u, kTyVoid});                                              // 1: void ()
    w.EmitRecord(8u, {kTyFnMain, 0u});                                             // 2: void ()*
    w.EmitRecord(3u, {});                                                          // 3: float
    w.EmitRecord(7u, {32u});                                                       // 4: i32
    w.EmitRecord(7u, {8u});                                                        // 5: i8
    w.EmitRecord(7u, {1u});                                                        // 6: i1
    w.EmitRecord(16u, {});                                                         // 7: metadata
    w.EmitRecord(21u, {0u, kTyFloat, kTyI32, kTyI32, kTyI32, kTyI8, kTyI32});      // 8: loadInput.f32
    w.EmitRecord(8u, {kTyFnLoadF32, 0u});                                          // 9: ptr
    w.EmitRecord(21u, {0u, kTyVoid, kTyI32, kTyI32, kTyI32, kTyI8, kTyFloat});     // 10: storeOutput.f32
    w.EmitRecord(8u, {kTyFnStoreF32, 0u});                                         // 11: ptr
    w.EmitRecord(21u, {0u, kTyVoid, kTyI32, kTyI8});                               // 12: emitStream/cutStream
    w.EmitRecord(8u, {kTyFnStreamOp, 0u});                                         // 13: ptr
    w.EmitRecord(11u, {viewIdState.size(), kTyI32});                               // 14: [N x i32]
    if (hasIntOutputs) {
        w.EmitRecord(21u, {0u, kTyI32, kTyI32, kTyI32, kTyI32, kTyI8, kTyI32});    // 15: loadInput.i32
        w.EmitRecord(8u, {kTyFnLoadI32, 0u});                                      // 16: ptr
        w.EmitRecord(21u, {0u, kTyVoid, kTyI32, kTyI32, kTyI32, kTyI8, kTyI32});   // 17: storeOutput.i32
        w.EmitRecord(8u, {kTyFnStoreI32, 0u});                                     // 18: ptr
    }
    if (hasPrimitiveId) {
        w.EmitRecord(21u, {0u, kTyI32, kTyI32});                                   // 19: primitiveID.i32
        w.EmitRecord(8u, {kTyFnPrimitive, 0u});                                    // 20: ptr
    }
    if (shaderFlags != 0ull) {
        w.EmitRecord(7u, {64u});                                                   // tyI64: i64
    }
    w.ExitBlock();

    // Triple & DataLayout
    w.EmitStringRecord(2u, "dxil-ms-dx");
    w.EmitStringRecord(3u, "e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64");

    // MODULE_CODE_FUNCTION (code=8) declarations
    const auto emitFuncDecl = [&](uint32_t fnTy, uint32_t isProto, uint32_t attrIdx) {
        w.EmitRecord(8u, {fnTy, 0u, isProto, 0u, attrIdx, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
    };
    emitFuncDecl(kTyFnMain, 0u, 0u);
    emitFuncDecl(kTyFnLoadF32, 1u, 1u);
    emitFuncDecl(kTyFnStoreF32, 1u, 2u);
    emitFuncDecl(kTyFnStreamOp, 1u, 2u);
    emitFuncDecl(kTyFnStreamOp, 1u, 2u);
    if (hasIntInputs) emitFuncDecl(kTyFnLoadI32, 1u, 1u);
    if (hasIntOutputs) emitFuncDecl(kTyFnStoreI32, 1u, 2u);
    if (hasPrimitiveId) emitFuncDecl(kTyFnPrimitive, 1u, 1u);

    // CONSTANTS_BLOCK (id=11)
    w.EnterSubblock(11u, 4u);
    w.EmitRecord(1u, {kTyI32});
    for (const uint32_t v : i32Needed) {
        if (v == 0u) {
            w.EmitRecord(2u, {});
        } else {
            w.EmitRecord(4u, {EncodeSignedVbr(static_cast<int64_t>(v))});
        }
        i32ValIds.emplace(v, nextValId++);
    }
    w.EmitRecord(1u, {kTyI8});
    for (const uint8_t v : i8Needed) {
        if (v == 0u) {
            w.EmitRecord(2u, {});
        } else {
            w.EmitRecord(4u, {EncodeSignedVbr(static_cast<int64_t>(v))});
        }
        i8ValIds.emplace(v, nextValId++);
    }
    w.EmitRecord(1u, {kTyFloat});
    w.EmitRecord(2u, {}); // 0.0f
    const uint32_t valFloat0 = nextValId++;
    w.EmitRecord(6u, {std::bit_cast<uint32_t>(0x1p-22f)});
    const uint32_t valEdgeTolerance = nextValId++;
    w.EmitRecord(6u, {std::bit_cast<uint32_t>(std::numeric_limits<float>::infinity())});
    const uint32_t valFloatInf = nextValId++;
    w.EmitRecord(1u, {kTyI1});
    w.EmitRecord(4u, {EncodeSignedVbr(1)});
    const uint32_t valTrue = nextValId++;
    w.EmitRecord(1u, {kTyViewIdArray});
    w.EmitRecord(22u, viewIdState);
    const uint32_t valViewIdArr = nextValId++;
    uint32_t valShaderFlags = 0u;
    if (shaderFlags != 0ull) {
        w.EmitRecord(1u, {tyI64});
        w.EmitRecord(4u, {EncodeSignedVbr(static_cast<int64_t>(shaderFlags))});
        valShaderFlags = nextValId++;
    }
    w.ExitBlock();

    // METADATA_BLOCK (id=15)
    w.EnterSubblock(15u, 3u);
    uint32_t nextMdId = 0u;
    const auto mdStr = [&](std::string_view s) -> uint32_t {
        w.EmitStringRecord(1u, s); // METADATA_STRING
        return nextMdId++;
    };
    const auto mdVal = [&](uint32_t tyId, uint32_t valId) -> uint32_t {
        w.EmitRecord(2u, {tyId, valId}); // METADATA_VALUE
        return nextMdId++;
    };
    const auto mdNode = [&](std::initializer_list<uint32_t> refsPlus1) -> uint32_t {
        std::vector<uint64_t> raw;
        raw.reserve(refsPlus1.size());
        for (const uint32_t r : refsPlus1) {
            raw.push_back(r);
        }
        w.EmitRecord(3u, raw); // METADATA_NODE
        return nextMdId++;
    };
    const auto mdNodeVec = [&](const std::vector<uint32_t>& refsPlus1) -> uint32_t {
        std::vector<uint64_t> raw;
        raw.reserve(refsPlus1.size());
        for (const uint32_t r : refsPlus1) {
            raw.push_back(r);
        }
        w.EmitRecord(3u, raw);
        return nextMdId++;
    };
    const auto mdNamed = [&](std::string_view name, uint32_t targetMd0Based) {
        w.EmitStringRecord(4u, name); // METADATA_NAME
        w.EmitRecord(10u, {targetMd0Based}); // METADATA_NAMED_NODE
    };

    // Cached i32 / i8 metadata values.
    std::unordered_map<uint32_t, uint32_t> mdI32Cache;
    std::unordered_map<uint8_t, uint32_t> mdI8Cache;
    const auto mdI32 = [&](uint32_t v) -> uint32_t {
        const auto it = mdI32Cache.find(v);
        if (it != mdI32Cache.end()) {
            return it->second;
        }
        const uint32_t id = mdVal(kTyI32, i32ValIds.at(v));
        mdI32Cache.emplace(v, id);
        return id;
    };
    const auto mdI8 = [&](uint8_t v) -> uint32_t {
        const auto it = mdI8Cache.find(v);
        if (it != mdI8Cache.end()) {
            return it->second;
        }
        const uint32_t id = mdVal(kTyI8, i8ValIds.at(v));
        mdI8Cache.emplace(v, id);
        return id;
    };

    const uint32_t mdIdentStr = mdStr("boxpcxs rectlist gs");
    const uint32_t mdIdentNode = mdNode({mdIdentStr + 1u});

    const uint32_t mdDxVer = mdNode({mdI32(1u) + 1u, mdI32(0u) + 1u});
    const uint32_t mdValVer = mdNode({mdI32(1u) + 1u, mdI32(8u) + 1u});
    const uint32_t mdGsStr = mdStr("gs");
    const uint32_t mdShaderModel = mdNode({mdGsStr + 1u, mdI32(6u) + 1u, mdI32(0u) + 1u});
    const uint32_t mdViewIdVal = mdVal(kTyViewIdArray, valViewIdArr);
    const uint32_t mdViewIdNode = mdNode({mdViewIdVal + 1u});

    // Existing interpolants retain the VS registers. Primitive ID is output only.
    const auto emitSignature = [&](bool isOutput) {
        const uint32_t count = isOutput ? outputCount : inputCount;
        std::vector<uint32_t> elements;
        elements.reserve(count);
        for (uint32_t i = 0u; i < count; ++i) {
            const auto& e = i < inputCount ? sig.elements[i] : *sig.primitiveIdOutput;
            uint8_t startCol = 0u;
            uint8_t cols = 0u;
            DecodeMaskSpan(e.mask, startCol, cols);
            const uint32_t localUsageMask = static_cast<uint32_t>((e.mask >> startCol) & 0x0Fu);

            const uint32_t mdSemName = mdStr(e.semanticName);
            const uint32_t mdSemIdxList = mdNode({mdI32(e.semanticIndex) + 1u});
            const uint32_t mdExtProps = mdNode({mdI32(3u) + 1u, mdI32(localUsageMask) + 1u});
            const uint32_t mdElem = mdNode({
                mdI32(i) + 1u,
                mdSemName + 1u,
                mdI8(MapComponentTypeToDxil(e.componentType)) + 1u,
                mdI8(MapSystemValueToDxilSemanticKind(e.systemValueType)) + 1u,
                mdSemIdxList + 1u,
                mdI8(SignatureInterpolationMode(sig, e, isOutput)) + 1u,
                mdI32(1u) + 1u,
                mdI8(cols) + 1u,
                mdI32(e.registerIndex) + 1u,
                mdI8(startCol) + 1u,
                mdExtProps + 1u,
            });
            elements.push_back(mdElem + 1u);
        }
        return mdNodeVec(elements);
    };
    const uint32_t mdInputs = emitSignature(false);
    const uint32_t mdOutputs = hasPrimitiveId ? emitSignature(true) : mdInputs;
    const uint32_t mdSigsTuple = mdNode({mdInputs + 1u, mdOutputs + 1u, 0u});

    // GS properties: Triangle input, two cut strips of three vertices, one stream and one instance.
    const uint32_t mdGsState = mdNode({
        mdI32(3u) + 1u, mdI32(kRectListVertexCount) + 1u,
        mdI32(1u) + 1u, mdI32(5u) + 1u, mdI32(1u) + 1u});
    uint32_t mdProps = 0u;
    if (shaderFlags != 0ull) {
        const uint32_t mdFlagsVal = mdVal(tyI64, valShaderFlags);
        mdProps = mdNode({mdI32(0u) + 1u, mdFlagsVal + 1u, mdI32(1u) + 1u, mdGsState + 1u});
    } else {
        mdProps = mdNode({mdI32(1u) + 1u, mdGsState + 1u});
    }

    const uint32_t mdMainFn = mdVal(kTyPtrMain, kValMain);
    const uint32_t mdMainName = mdStr("main");
    const uint32_t mdEntryPoint = mdNode({
        mdMainFn + 1u, mdMainName + 1u, mdSigsTuple + 1u, 0u, mdProps + 1u});

    mdNamed("llvm.ident", mdIdentNode);
    mdNamed("dx.version", mdDxVer);
    mdNamed("dx.valver", mdValVer);
    mdNamed("dx.shaderModel", mdShaderModel);
    mdNamed("dx.viewIdState", mdViewIdNode);
    mdNamed("dx.entryPoints", mdEntryPoint);
    w.ExitBlock();

    // VALUE_SYMTAB_BLOCK (id=14)
    w.EnterSubblock(14u, 4u);
    const auto emitSym = [&](uint32_t valId, std::string_view name) {
        std::vector<uint64_t> rec;
        rec.reserve(1u + name.size());
        rec.push_back(valId);
        for (const char ch : name) {
            rec.push_back(static_cast<uint8_t>(ch));
        }
        w.EmitRecord(1u, rec);
    };
    emitSym(kValMain, "main");
    emitSym(kValLoadF32, "dx.op.loadInput.f32");
    emitSym(kValStoreF32, "dx.op.storeOutput.f32");
    emitSym(kValEmitStream, "dx.op.emitStream");
    emitSym(kValCutStream, "dx.op.cutStream");
    if (hasIntInputs) emitSym(valLoadI32, "dx.op.loadInput.i32");
    if (hasIntOutputs) emitSym(valStoreI32, "dx.op.storeOutput.i32");
    if (hasPrimitiveId) emitSym(valPrimitiveId, "dx.op.primitiveID.i32");
    w.ExitBlock();

    // FUNCTION_BLOCK (id=12) for @main
    w.EnterSubblock(12u, 4u);
    w.EmitRecord(1u, {1u}); // FUNC_CODE_DECLAREBLOCKS = 1

    const auto rel = [&](uint32_t targetValId) -> uint64_t {
        return static_cast<uint64_t>(nextValId - targetValId);
    };
    const auto emitCallVal = [&](uint32_t fnTy, uint32_t calleeValId,
                                 std::initializer_list<uint32_t> argValIds) -> uint32_t {
        std::vector<uint64_t> rec;
        rec.reserve(4u + argValIds.size());
        rec.push_back(0u);      // paramattr
        rec.push_back(32768u);  // CALL_EXPLICIT_TYPE
        rec.push_back(fnTy);
        rec.push_back(rel(calleeValId));
        for (const uint32_t a : argValIds) {
            rec.push_back(rel(a));
        }
        w.EmitRecord(34u, rec); // FUNC_CODE_INST_CALL
        return nextValId++;
    };
    const auto emitCallVoid = [&](uint32_t fnTy, uint32_t calleeValId,
                                  std::initializer_list<uint32_t> argValIds) {
        std::vector<uint64_t> rec;
        rec.reserve(4u + argValIds.size());
        rec.push_back(0u);
        rec.push_back(32768u);
        rec.push_back(fnTy);
        rec.push_back(rel(calleeValId));
        for (const uint32_t a : argValIds) {
            rec.push_back(rel(a));
        }
        w.EmitRecord(34u, rec);
    };
    const auto emitBinOp = [&](uint32_t lhsVal, uint32_t rhsVal, uint32_t op) -> uint32_t {
        w.EmitRecord(2u, {rel(lhsVal), rel(rhsVal), op}); // FUNC_CODE_INST_BINOP
        return nextValId++;
    };
    const auto emitCmp = [&](uint32_t lhsVal, uint32_t rhsVal, uint32_t pred) -> uint32_t {
        w.EmitRecord(28u, {rel(lhsVal), rel(rhsVal), pred}); // FUNC_CODE_INST_CMP2
        return nextValId++;
    };
    const auto emitSelect = [&](uint32_t condVal, uint32_t trueVal, uint32_t falseVal) -> uint32_t {
        w.EmitRecord(29u, {rel(trueVal), rel(falseVal), rel(condVal)}); // FUNC_CODE_INST_VSELECT
        return nextValId++;
    };

    const uint32_t cI32_0 = i32ValIds.at(0u);
    const uint32_t cI32_1 = i32ValIds.at(1u);
    const uint32_t cI32_2 = i32ValIds.at(2u);
    const uint32_t cI32_4 = i32ValIds.at(4u);
    const uint32_t cI32_5 = i32ValIds.at(5u);
    const uint32_t cI32_97 = i32ValIds.at(97u);
    const uint32_t cI32_98 = i32ValIds.at(98u);
    const uint32_t cI8_0 = i8ValIds.at(0u);

    const uint32_t vtxVals[3] = {cI32_0, cI32_1, cI32_2};
    const uint32_t posElemId = static_cast<uint32_t>(sig.positionElementIndex);
    const auto& posElem = sig.elements[posElemId];
    uint8_t posStartCol = 0u;
    uint8_t posCols = 0u;
    DecodeMaskSpan(posElem.mask, posStartCol, posCols);

    // 1. Load SV_Position (x, y, z, w) for vertices 0, 1, 2.
    uint32_t posVals[3][4]{};
    for (uint32_t v = 0u; v < 3u; ++v) {
        for (uint8_t c = 0u; c < 4u; ++c) {
            if ((posElem.mask & (1u << c)) == 0u) {
                continue;
            }
            const uint8_t localCol = static_cast<uint8_t>(c - posStartCol);
            posVals[v][c] = emitCallVal(kTyFnLoadF32, kValLoadF32,
                {cI32_4, i32ValIds.at(posElemId), cI32_0, i8ValIds.at(localCol), vtxVals[v]});
        }
    }

    constexpr uint32_t kFloatAdd = 0u, kFloatSubtract = 1u, kFloatMultiply = 2u;
    constexpr uint32_t kAnd = 10u, kOr = 11u, kXor = 12u;
    const auto cmpEqual = [&](uint32_t lhs, uint32_t rhs) { return emitCmp(lhs, rhs, 1u); };
    const auto both = [&](uint32_t lhs, uint32_t rhs) { return emitBinOp(lhs, rhs, kAnd); };
    const auto invert = [&](uint32_t value) { return emitBinOp(value, valTrue, kXor); };

    // Equal positive w keeps clip-space and screen-space rectangle edges equivalent.
    // Compare edges within a few float rounding steps in NDC. At a 16K viewport
    // this is at most half a raster subpixel, so the comparison tolerates roundoff
    // while still distinguishing visibly oblique edges.
    // Degenerate/non-rectangular input still emits the original triangle.
    const uint32_t w0 = posVals[0][3];
    const auto positiveW = emitCmp(w0, valFloat0, 2u); // FCMP_OGT
    const auto finiteW = emitCmp(w0, valFloatInf, 4u); // FCMP_OLT
    uint32_t rectangle = both(positiveW, finiteW);
    for (uint32_t v = 1u; v < 3u; ++v) {
        rectangle = both(rectangle, cmpEqual(w0, posVals[v][3]));
    }
    const auto tolerance = emitBinOp(w0, valEdgeTolerance, kFloatMultiply);
    const auto negativeTolerance = emitBinOp(valFloat0, tolerance, kFloatSubtract);
    const auto matchEdge = [&](uint32_t a, uint32_t b) {
        const auto delta = emitBinOp(a, b, kFloatSubtract);
        const auto aboveLowerBound = emitCmp(negativeTolerance, delta, 5u); // FCMP_OLE
        const auto belowUpperBound = emitCmp(delta, tolerance, 5u);
        return both(aboveLowerBound, belowUpperBound);
    };
    struct SharedEdge {
        uint32_t x;
        uint32_t y;
    };
    SharedEdge sharedEdges[3][3]{};
    for (uint32_t i = 0u; i < 3u; ++i) {
        for (uint32_t j = i + 1u; j < 3u; ++j) {
            const SharedEdge edge{
                matchEdge(posVals[i][0], posVals[j][0]),
                matchEdge(posVals[i][1], posVals[j][1])};
            sharedEdges[i][j] = sharedEdges[j][i] = edge;
            rectangle = both(rectangle, invert(both(edge.x, edge.y)));
        }
    }
    uint32_t corner[3]{};
    for (uint32_t i = 0u; i < 3u; ++i) {
        const uint32_t a = (i + 1u) % 3u, b = (i + 2u) % 3u;
        const auto matchesA = both(sharedEdges[i][a].x, sharedEdges[i][b].y);
        const auto matchesB = both(sharedEdges[i][b].x, sharedEdges[i][a].y);
        corner[i] = both(rectangle, emitBinOp(matchesA, matchesB, kOr));
        for (uint32_t j = 0u; j < i; ++j) {
            corner[i] = both(corner[i], invert(corner[j]));
        }
    }

    struct OutComponent {
        uint32_t elemId;
        uint8_t localCol;
        bool isInt;
        std::array<uint32_t, kRectListVertexCount> values;
    };
    std::vector<OutComponent> outputs;
    outputs.reserve(static_cast<size_t>(outputCount) * 4u);
    for (uint32_t i = 0u; i < inputCount; ++i) {
        const auto& e = sig.elements[i];
        const auto startCol = static_cast<uint8_t>(std::countr_zero(e.mask));
        const bool isInt = ElementUsesIntegerOps(e);
        for (uint8_t c = 0u; c < 4u; ++c) {
            if ((e.mask & (1u << c)) == 0u) continue;
            const auto localCol = static_cast<uint8_t>(c - startCol);
            std::array<uint32_t, 3> input{};
            for (uint32_t v = 0u; v < input.size(); ++v) {
                input[v] = i == posElemId ? posVals[v][c] :
                    emitCallVal(isInt ? kTyFnLoadI32 : kTyFnLoadF32,
                                isInt ? valLoadI32 : kValLoadF32,
                                {cI32_4, i32ValIds.at(i), cI32_0, i8ValIds.at(localCol), vtxVals[v]});
            }
            uint32_t fourth = input[0];
            if (!isInt) {
                for (uint32_t k = 0u; k < 3u; ++k) {
                    const auto sum = emitBinOp(input[(k + 1u) % 3u], input[(k + 2u) % 3u], kFloatAdd);
                    const auto opposite = emitBinOp(sum, input[k], kFloatSubtract);
                    fourth = emitSelect(corner[k], opposite, fourth);
                }
            }
            // Both triangles use vertex 0 as provoking vertex, including for
            // floating-point nointerpolation inputs declared by the pixel shader.
            const auto third = emitSelect(corner[0], fourth, input[2]);
            const auto fifth = emitSelect(corner[1], input[2], fourth);
            const auto sixthForFirst = emitSelect(corner[0], input[2], input[1]);
            const auto sixth = emitSelect(corner[1], fourth, sixthForFirst);
            outputs.push_back({i, localCol, isInt, {input[0], input[1], third, input[0], fifth, sixth}});
        }
    }
    if (hasPrimitiveId) {
        const auto id = emitCallVal(kTyFnPrimitive, valPrimitiveId, {i32ValIds.at(108u)});
        outputs.push_back({inputCount, 0u, true, {id, id, id, id, id, id}});
    }

    for (uint32_t vertex = 0u; vertex < kRectListVertexCount; ++vertex) {
        for (const auto& component : outputs) {
            emitCallVoid(component.isInt ? kTyFnStoreI32 : kTyFnStoreF32,
                         component.isInt ? valStoreI32 : kValStoreF32,
                         {cI32_5, i32ValIds.at(component.elemId), cI32_0,
                          i8ValIds.at(component.localCol), component.values[vertex]});
        }
        emitCallVoid(kTyFnStreamOp, kValEmitStream, {cI32_97, cI8_0});
        if (vertex == 2u) {
            emitCallVoid(kTyFnStreamOp, kValCutStream, {cI32_98, cI8_0});
        }
    }
    w.EmitRecord(10u, {}); // FUNC_CODE_INST_RET (void)
    w.ExitBlock();

    w.ExitBlock(); // MODULE_BLOCK
    return w.TakeBytes();
}

} // namespace

uint64_t ComputeRectListSignatureHash(const RectListSignature& signature) noexcept
{
    uint64_t h = pc_compat::hash::kFnv1a64OffsetBasis;
    const uint32_t inputCount = static_cast<uint32_t>(signature.elements.size());
    const uint32_t count = inputCount + (signature.primitiveIdOutput ? 1u : 0u);
    h = pc_compat::hash::Fnv1a64Update(h, &count, sizeof(count));
    for (uint32_t i = 0; i < count; ++i) {
        const auto& e = i < inputCount ? signature.elements[i] : *signature.primitiveIdOutput;
        const uint32_t nameLen = static_cast<uint32_t>(e.semanticName.size());
        h = pc_compat::hash::Fnv1a64Update(h, &nameLen, sizeof(nameLen));
        if (nameLen > 0u) {
            h = pc_compat::hash::Fnv1a64Update(h, e.semanticName.data(), nameLen);
        }
        h = pc_compat::hash::Fnv1a64Update(h, &e.semanticIndex, sizeof(e.semanticIndex));
        h = pc_compat::hash::Fnv1a64Update(h, &e.systemValueType, sizeof(e.systemValueType));
        h = pc_compat::hash::Fnv1a64Update(h, &e.componentType, sizeof(e.componentType));
        h = pc_compat::hash::Fnv1a64Update(h, &e.registerIndex, sizeof(e.registerIndex));
        h = pc_compat::hash::Fnv1a64Update(h, &e.mask, sizeof(e.mask));
        h = pc_compat::hash::Fnv1a64Update(h, &e.minPrecision, sizeof(e.minPrecision));
        h = pc_compat::hash::Fnv1a64Update(h, &e.stream, sizeof(e.stream));
        const uint8_t flat = e.flatProvoking ? 1u : 0u;
        h = pc_compat::hash::Fnv1a64Update(h, &flat, sizeof(flat));
    }
    const auto hasMode = [](uint8_t mode) { return mode != 0u; };
    if (std::ranges::any_of(signature.vsOutputModes, hasMode) ||
        std::ranges::any_of(signature.psInputModes, hasMode)) {
        h = pc_compat::hash::Fnv1a64Update(h, signature.vsOutputModes.data(), signature.vsOutputModes.size());
        h = pc_compat::hash::Fnv1a64Update(h, signature.psInputModes.data(), signature.psInputModes.size());
    }
    return h;
}

bool ParseVsOutputSignatureFromDxil(
    std::span<const uint8_t> vsDxil,
    RectListSignature& outSignature) noexcept
try
{
    outSignature = {};
    std::span<const uint8_t> payload;
    bool isOsg1 = FindDxbcChunk(vsDxil, "OSG1", payload);
    if (!isOsg1 && !FindDxbcChunk(vsDxil, "OSGN", payload)) {
        return false;
    }
    if (payload.size() < 8u) {
        return false;
    }
    const uint32_t count = ReadU32Le(payload.data());
    const uint32_t paramOff = ReadU32Le(payload.data() + 4u);
    const size_t stride = isOsg1 ? 32u : 24u;
    if (count == 0u || count > 64u || paramOff > payload.size() ||
        static_cast<size_t>(count) > (payload.size() - paramOff) / stride) {
        return false;
    }

    outSignature.elements.reserve(count);
    uint32_t maxVec = 0u;
    int posIndex = -1;

    for (uint32_t i = 0u; i < count; ++i) {
        const size_t base = static_cast<size_t>(paramOff) + static_cast<size_t>(i) * stride;
        uint32_t stream = 0u;
        uint32_t nameOff = 0u;
        uint32_t semIdx = 0u;
        uint32_t sysVal = 0u;
        uint32_t compType = 0u;
        uint32_t regIdx = 0u;
        uint8_t mask = 0u;
        uint8_t minPrec = 0u;
        if (isOsg1) {
            stream = ReadU32Le(payload.data() + base + 0u);
            nameOff = ReadU32Le(payload.data() + base + 4u);
            semIdx = ReadU32Le(payload.data() + base + 8u);
            sysVal = ReadU32Le(payload.data() + base + 12u);
            compType = ReadU32Le(payload.data() + base + 16u);
            regIdx = ReadU32Le(payload.data() + base + 20u);
            mask = payload[base + 24u];
            minPrec = static_cast<uint8_t>(ReadU32Le(payload.data() + base + 28u) & 0xFFu);
        } else {
            nameOff = ReadU32Le(payload.data() + base + 0u);
            semIdx = ReadU32Le(payload.data() + base + 4u);
            sysVal = ReadU32Le(payload.data() + base + 8u);
            compType = ReadU32Le(payload.data() + base + 12u);
            regIdx = ReadU32Le(payload.data() + base + 16u);
            mask = payload[base + 20u];
        }

        if (stream != 0u || regIdx >= 32u || (mask & 0x0Fu) == 0u ||
            compType < 1u || compType > 3u || nameOff >= payload.size()) {
            return false;
        }
        size_t nameEnd = nameOff;
        while (nameEnd < payload.size() && payload[nameEnd] != 0u) {
            ++nameEnd;
        }
        if (nameEnd == nameOff || nameEnd >= payload.size()) {
            return false;
        }

        RectListSignatureElement elem{};
        elem.semanticName.assign(
            reinterpret_cast<const char*>(payload.data() + nameOff),
            nameEnd - nameOff);
        elem.semanticIndex = semIdx;
        elem.systemValueType = sysVal;
        elem.componentType = compType;
        elem.registerIndex = regIdx;
        elem.mask = static_cast<uint8_t>(mask & 0x0Fu);
        elem.minPrecision = minPrec;
        elem.stream = 0u;
        elem.flatProvoking = (compType == 1u || compType == 2u || sysVal == 4u || sysVal == 5u);

        if (sysVal == 1u && posIndex < 0) {
            posIndex = static_cast<int>(outSignature.elements.size());
        }
        if (regIdx + 1u > maxVec) {
            maxVec = regIdx + 1u;
        }
        outSignature.elements.push_back(std::move(elem));
    }

    if (posIndex < 0 || maxVec == 0u || maxVec > 32u) {
        outSignature = {};
        return false;
    }
    const auto& pos = outSignature.elements[static_cast<size_t>(posIndex)];
    if (pos.componentType != 3u || (pos.mask & 0x0Bu) != 0x0Bu) {
        // SV_Position must provide float x, y, w for clip-space corner detection.
        outSignature = {};
        return false;
    }

    outSignature.positionElementIndex = posIndex;
    outSignature.vectorCount = maxVec;
    if (!ReadPsvInterpolationRows(vsDxil, true, outSignature.vsOutputModes)) {
        outSignature = {};
        return false;
    }
    NormalizeRowInterpolationModes(outSignature);
    outSignature.canonicalHash = ComputeRectListSignatureHash(outSignature);
    return true;
}
catch (...) {
    outSignature = {};
    return false;
}

namespace {

// The rasterizer does not synthesize SV_PrimitiveID for the pixel shader when
// a geometry shader is present. Use the PS register and emit the input
// rectangle's primitive ID for all six vertices.
bool ConfigureRectListPixelOutputs(
    std::span<const uint8_t> psDxil, RectListSignature& sig)
{
    if (psDxil.empty()) return true;
    std::span<const uint8_t> inputs;
    if (!FindDxbcChunk(psDxil, "ISG1", inputs) || inputs.size() < 8u) return false;
    const uint32_t count = ReadU32Le(inputs.data());
    const size_t offset = ReadU32Le(inputs.data() + 4u);
    constexpr size_t kParamBytes = 32u;
    if (offset < 8u || offset > inputs.size() || count > (inputs.size() - offset) / kParamBytes) {
        return false;
    }
    if (!ReadPsvInterpolationRows(psDxil, false, sig.psInputModes)) return false;

    for (uint32_t i = 0; i < count; ++i) {
        const auto* input = inputs.data() + offset + i * kParamBytes;
        if (ReadU32Le(input + 12u) != D3D_NAME_PRIMITIVE_ID) continue;
        const auto row = ReadU32Le(input + 20u);
        if (row == UINT32_MAX) continue; // No packed input to link.
        const auto mask = static_cast<uint8_t>(input[24u] & 0x0Fu);
        if (row >= 32u || !std::has_single_bit(mask) ||
            ReadU32Le(input + 16u) != D3D_REGISTER_COMPONENT_UINT32 ||
            ReadU32Le(input + 8u) != 0u || sig.primitiveIdOutput) return false;
        for (const auto& e : sig.elements) {
            if (e.registerIndex == row && ((e.mask & mask) != 0u || e.systemValueType == D3D_NAME_POSITION)) {
                return false;
            }
        }
        sig.primitiveIdOutput = RectListSignatureElement{
            "SV_PrimitiveID", 0u, D3D_NAME_PRIMITIVE_ID, D3D_REGISTER_COMPONENT_UINT32,
            row, mask, 0u, 0u, true};
    }
    sig.canonicalHash = ComputeRectListSignatureHash(sig);
    return true;
}

} // namespace

bool SynthesizeRectListGsDxil(
    const RectListSignature& signature,
    std::vector<uint8_t>& outDxil) noexcept
try
{
    outDxil.clear();
    if (!signature.Valid()) {
        return false;
    }
    uint32_t outputScalars = signature.primitiveIdOutput ? 1u : 0u;
    for (const auto& element : signature.elements) {
        outputScalars += std::popcount(element.mask);
    }
    if (outputScalars * kRectListVertexCount > 1024u) return false;

    const DependencyTable deps = BuildDependencyTable(signature);
    uint64_t shaderFlags = 0ull;
    uint64_t sfiFlags = 0ull;
    for (const auto& e : signature.elements) {
        if (e.systemValueType == 4u || e.systemValueType == 5u) {
            // DXIL IR ShaderFlags bit 9 (0x200) -> SFI0 FeatureInfo bit 13 (0x2000)
            shaderFlags |= 0x200ull;
            sfiFlags |= 0x2000ull;
        }
    }
    std::vector<uint8_t> sfi0(8u, 0u);
    std::memcpy(sfi0.data(), &sfiFlags, sizeof(sfiFlags));
    const std::vector<uint8_t> isg1 = BuildSignatureChunkPayload(signature, false);
    const std::vector<uint8_t> osg1 = BuildSignatureChunkPayload(signature, true);
    const std::vector<uint8_t> psv0 = BuildPsv0ChunkPayload(signature, deps);
    const std::vector<uint8_t> bitcode = EmitRectListGsBitcode(signature, deps, shaderFlags);
    if (bitcode.empty() || (bitcode.size() & 3u) != 0u) {
        return false;
    }

    // Build DXIL chunk payload: 24-byte DXIL program header + LLVM 3.7 bitcode.
    std::vector<uint8_t> dxilChunk;
    dxilChunk.reserve(24u + bitcode.size());
    const uint32_t totalDxilDwords = static_cast<uint32_t>((24u + bitcode.size()) / 4u);
    AppendU32Le(dxilChunk, 0x00020060u); // Geometry Shader (2), SM 6.0
    AppendU32Le(dxilChunk, totalDxilDwords);
    dxilChunk.push_back('D');
    dxilChunk.push_back('X');
    dxilChunk.push_back('I');
    dxilChunk.push_back('L');
    AppendU32Le(dxilChunk, 0x00000100u); // DXIL 1.0
    AppendU32Le(dxilChunk, 16u);         // BitcodeOffset from DxilMagic
    AppendU32Le(dxilChunk, static_cast<uint32_t>(bitcode.size()));
    dxilChunk.insert(dxilChunk.end(), bitcode.begin(), bitcode.end());

    struct ChunkRef {
        char tag[4];
        const std::vector<uint8_t>* data;
    };
    const ChunkRef chunks[5] = {
        {{'S', 'F', 'I', '0'}, &sfi0},
        {{'I', 'S', 'G', '1'}, &isg1},
        {{'O', 'S', 'G', '1'}, &osg1},
        {{'P', 'S', 'V', '0'}, &psv0},
        {{'D', 'X', 'I', 'L'}, &dxilChunk},
    };

    constexpr uint32_t kPartCount = 5u;
    const uint32_t headerSize = 32u + 4u * kPartCount;
    uint32_t totalSize = headerSize;
    uint32_t offsets[kPartCount]{};
    for (uint32_t i = 0u; i < kPartCount; ++i) {
        offsets[i] = totalSize;
        totalSize += 8u + static_cast<uint32_t>(chunks[i].data->size());
    }

    outDxil.reserve(totalSize);
    outDxil.push_back('D');
    outDxil.push_back('X');
    outDxil.push_back('B');
    outDxil.push_back('C');
    outDxil.insert(outDxil.end(), 16u, 0u); // Hash placeholder [4..19]
    AppendU32Le(outDxil, 1u);               // Version = 1
    AppendU32Le(outDxil, totalSize);
    AppendU32Le(outDxil, kPartCount);
    for (uint32_t i = 0u; i < kPartCount; ++i) {
        AppendU32Le(outDxil, offsets[i]);
    }
    for (uint32_t i = 0u; i < kPartCount; ++i) {
        outDxil.insert(outDxil.end(), chunks[i].tag, chunks[i].tag + 4u);
        AppendU32Le(outDxil, static_cast<uint32_t>(chunks[i].data->size()));
        outDxil.insert(outDxil.end(), chunks[i].data->begin(), chunks[i].data->end());
    }

    ComputeDxbcContainerHash(outDxil);
    return true;
}
catch (...) {
    outDxil.clear();
    return false;
}

struct RectListGsCache::Impl {
    mutable std::shared_mutex mutex;
    std::unordered_map<uint64_t, std::shared_ptr<const RectListGsBlob>> entries;
};

RectListGsCache::RectListGsCache()
    : impl_(std::make_unique<Impl>())
{
}

RectListGsCache::~RectListGsCache() = default;

std::shared_ptr<const RectListGsBlob> RectListGsCache::GetOrSynthesize(
    std::span<const uint8_t> vsDxil,
    std::span<const uint8_t> psDxil) noexcept
try
{
    RectListSignature sig{};
    if (!ParseVsOutputSignatureFromDxil(vsDxil, sig) || !ConfigureRectListPixelOutputs(psDxil, sig)) {
        return {};
    }
    const uint64_t key = sig.canonicalHash;

    {
        std::shared_lock lock(impl_->mutex);
        const auto it = impl_->entries.find(key);
        if (it != impl_->entries.end()) {
            return it->second;
        }
    }

    std::vector<uint8_t> dxil;
    if (!SynthesizeRectListGsDxil(sig, dxil)) {
        return {};
    }

    auto blob = std::make_shared<RectListGsBlob>();
    // The PSO / .gpr cache identity must change when the generated shader body changes.
    blob->signatureHash = pc_compat::hash::Fnv1a64Update(
        pc_compat::hash::kFnv1a64OffsetBasis, dxil.data(), dxil.size());
    blob->dxil = std::move(dxil);

    std::unique_lock lock(impl_->mutex);
    const auto [it, inserted] = impl_->entries.emplace(key, blob);
    (void)inserted;
    return it->second;
}
catch (...) {
    return {};
}

RectListGsCache& AcquireGlobalRectListGsCache() noexcept
{
    static RectListGsCache s_globalCache;
    return s_globalCache;
}

bool BuildRectListGraphicsPipelineStream(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsDepthStencilState& depthStencil,
    std::array<std::byte, 1024u>& outStorage,
    D3D12_PIPELINE_STATE_STREAM_DESC& outStream) noexcept
{
    outStream = {};
    if (!desc.pRootSignature || !desc.VS.pShaderBytecode || desc.VS.BytecodeLength == 0u ||
        !desc.GS.pShaderBytecode || desc.GS.BytecodeLength == 0u) {
        return false;
    }

    D3D12_RT_FORMAT_ARRAY formats{};
    const UINT nRt = (std::min)(
        desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    std::copy_n(desc.RTVFormats, nRt, formats.RTFormats);
    formats.NumRenderTargets = nRt;

    size_t length = 0u;
    bool overflow = false;
    const auto append = [&]<typename T>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T& value) {
        static_assert(alignof(T) <= alignof(void*));
        constexpr size_t payload = (sizeof(type) + alignof(T) - 1u) & ~(alignof(T) - 1u);
        constexpr size_t step = (payload + sizeof(value) + alignof(void*) - 1u) & ~(alignof(void*) - 1u);
        if (length + step > outStorage.size()) {
            overflow = true;
            return;
        }
        std::memcpy(outStorage.data() + length, &type, sizeof(type));
        std::memcpy(outStorage.data() + length + payload, &value, sizeof(value));
        length += step;
    };

    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, desc.pRootSignature);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, desc.VS);
    if (desc.PS.pShaderBytecode && desc.PS.BytecodeLength > 0u) {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, desc.PS);
    }
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, desc.GS);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, desc.BlendState);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, desc.SampleMask);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, desc.RasterizerState);
    depthStencil.AppendSubobject(desc.DepthStencilState, append);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, desc.InputLayout);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, desc.IBStripCutValue);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, desc.PrimitiveTopologyType);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, formats);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, desc.DSVFormat);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, desc.SampleDesc);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, desc.NodeMask);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, desc.Flags);

    if (overflow || length == 0u) {
        return false;
    }
    outStream = {length, outStorage.data()};
    return true;
}

} // namespace pc_compat::translated_gfx

