#include "dxbc_scarlett_container.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <libdeflate.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>

namespace scarlett {
namespace {

template<size_t Size>
std::array<uint8_t, Size> Hash(Bytes bytes, const wchar_t* algorithm) {
    std::array<uint8_t, Size> result{};
    BCRYPT_ALG_HANDLE provider = nullptr;
    if (bytes.size() > std::numeric_limits<ULONG>::max() ||
        BCryptOpenAlgorithmProvider(&provider, algorithm, nullptr, 0) < 0) {
        throw std::runtime_error("Cannot initialize digest");
    }
    const NTSTATUS status = BCryptHash(provider, nullptr, 0, const_cast<uint8_t*>(bytes.data()),
        static_cast<ULONG>(bytes.size()), result.data(), static_cast<ULONG>(Size));
    BCryptCloseAlgorithmProvider(provider, 0);
    if (status < 0) {
        throw std::runtime_error("Cannot compute digest");
    }
    return result;
}

Stage ReadStage(uint32_t value) {
    const auto stage = static_cast<Stage>(value);
    return StageName(stage) == "unknown" ? Stage::Unknown : stage;
}

void SetStage(Container& container, Stage stage) {
    if (stage == Stage::Unknown) {
        return;
    }
    if (container.stage != Stage::Unknown && container.stage != stage) {
        throw std::runtime_error("Shader stages disagree");
    }
    container.stage = stage;
}

void ReadPsv(Container& container, Bytes payload) {
    constexpr size_t kRuntimeStage = 24;
    constexpr size_t kRuntimeSigCounts = 28;
    constexpr size_t kRuntimeThreads = 36;
    const size_t runtimeSize = U32(payload, 0);
    if (payload.size() < 8 || runtimeSize < 24 || runtimeSize > payload.size() - 8) {
        throw std::runtime_error("Invalid PSV0 runtime info");
    }
    const auto runtime = payload.subspan(4, runtimeSize);
    container.metadata.hasPsvRuntimeInfo = true;
    container.metadata.minWaveLaneCount = U32(runtime, 16);
    container.metadata.maxWaveLaneCount = U32(runtime, 20);
    Stage psvStage = Stage::Unknown;
    if (runtimeSize >= kRuntimeThreads) {
        psvStage = ReadStage(runtime[kRuntimeStage]);
        SetStage(container, psvStage);
        container.metadata.usesViewId = runtime[25];
        if (psvStage == Stage::Vertex) {
            container.metadata.outputPositionPresent = (U32(runtime, 0) != 0);
        } else if (psvStage == Stage::Pixel) {
            container.metadata.depthOutput = (U32(runtime, 0) != 0);
            container.metadata.sampleFrequency = (U32(runtime, 4) != 0);
        } else if (psvStage == Stage::Mesh) {
            container.metadata.groupSharedBytesUsed = U32(runtime, 0);
            container.metadata.groupSharedBytesViewId = U32(runtime, 4);
            container.metadata.payloadSizeInBytes = U32(runtime, 8);
            const uint32_t outputLimits = U32(runtime, 12);
            container.metadata.maxOutputVertices = static_cast<uint16_t>(outputLimits & 0xffffu);
            container.metadata.maxOutputPrimitives = static_cast<uint16_t>(outputLimits >> 16);
            container.metadata.sigPrimVectors = runtime[26];
            const uint8_t topology = runtime[27];
            container.metadata.meshOutputTopology = topology <= 2
                ? static_cast<MeshOutputTopology>(topology)
                : MeshOutputTopology::Undefined;
        }
        container.metadata.sigInputElements = runtime[kRuntimeSigCounts];
        container.metadata.sigOutputElements = runtime[kRuntimeSigCounts + 1];
        container.metadata.sigPatchOrPrimElements = runtime[kRuntimeSigCounts + 2];
        container.metadata.sigInputVectors = runtime[kRuntimeSigCounts + 3];
        for (size_t i = 0; i < 4; ++i) {
            container.metadata.sigOutputVectors[i] = runtime[32 + i];
        }
    }
    if (runtimeSize >= kRuntimeThreads + 12) {
        const std::array dimensions{
            U32(runtime, kRuntimeThreads), U32(runtime, kRuntimeThreads + 4),
            U32(runtime, kRuntimeThreads + 8)};
        if (std::ranges::all_of(dimensions, [](uint32_t n) { return n != 0; })) {
            container.threads = dimensions;
        }
    }
    const size_t count = U32(payload, runtimeSize + 4);
    if (count == 0) {
        return;
    }
    const size_t stride = U32(payload, runtimeSize + 8);
    const size_t offset = runtimeSize + 12;
    if (stride < 16 || count > (payload.size() - offset) / stride) {
        throw std::runtime_error("Invalid PSV0 binding table");
    }
    for (size_t i = 0; i < count; ++i) {
        const auto row = payload.subspan(offset + i * stride, stride);
        ResourceBinding binding{U32(row, 0), U32(row, 4), U32(row, 8), U32(row, 12), {}, {}};
        if (binding.first > binding.last) {
            throw std::runtime_error("Inverted PSV0 register range");
        }
        if (stride >= 24) {
            binding.kind = U32(row, 16);
            binding.flags = U32(row, 20);
        }
        container.resources.push_back(binding);
    }
}

std::vector<SignatureElement> ReadSignature(Bytes payload, bool hasStreamAndPrecision) {
    if (payload.size() < 8) {
        throw std::runtime_error("Truncated DXBC signature chunk");
    }
    const size_t count = U32(payload, 0);
    const size_t tableOffset = U32(payload, 4);
    const size_t stride = hasStreamAndPrecision ? 32 : 24;
    if (tableOffset < 8 || tableOffset > payload.size() || count > (payload.size() - tableOffset) / stride) {
        throw std::runtime_error("Invalid DXBC signature table bounds");
    }
    std::vector<SignatureElement> elements;
    elements.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const auto row = payload.subspan(tableOffset + i * stride, stride);
        SignatureElement el;
        size_t fieldOffset = 0;
        if (hasStreamAndPrecision) {
            el.stream = U32(row, 0);
            fieldOffset = 4;
        }
        const size_t nameOffset = U32(row, fieldOffset);
        el.semanticIndex = U32(row, fieldOffset + 4);
        el.systemValue = U32(row, fieldOffset + 8);
        el.componentType = U32(row, fieldOffset + 12);
        el.reg = U32(row, fieldOffset + 16);
        const uint32_t masks = U32(row, fieldOffset + 20);
        el.mask = static_cast<uint8_t>(masks & 0xffu);
        el.rwMask = static_cast<uint8_t>((masks >> 8) & 0xffu);
        if (hasStreamAndPrecision) {
            el.minPrecision = U32(row, 28);
        }
        if (nameOffset < tableOffset + count * stride || nameOffset >= payload.size()) {
            throw std::runtime_error("Invalid DXBC signature semantic name offset");
        }
        const auto nameArea = payload.subspan(nameOffset);
        const auto nul = std::ranges::find(nameArea, uint8_t{0});
        if (nul == nameArea.end() || nul == nameArea.begin()) {
            throw std::runtime_error("Empty or unterminated DXBC signature semantic name");
        }
        el.semanticName.assign(reinterpret_cast<const char*>(nameArea.data()),
            static_cast<size_t>(nul - nameArea.begin()));
        elements.push_back(std::move(el));
    }
    return elements;
}

void ReadDxil(Container& container, Bytes payload) {
    if (payload.size() < 24 || U32(payload, 8) != Tag("DXIL")) {
        return;
    }
    SetStage(container, ReadStage(U32(payload, 0) >> 16));
    const size_t programWords = U32(payload, 4);
    const size_t offset = U32(payload, 16);
    const size_t size = U32(payload, 20);
    if (programWords < 6 || programWords > payload.size() / 4) {
        throw std::runtime_error("Invalid DXIL program size");
    }
    const auto program = payload.first(programWords * 4).subspan(8);
    if (offset < 16 || offset > program.size() || size > program.size() - offset) {
        throw std::runtime_error("Invalid DXIL bitcode boundaries");
    }
    const auto code = program.subspan(offset, size);
    if (size >= 4 && U32(code, 0) == 0xdec04342u) {
        container.desktopBitcode = code;
    } else if (size >= 4 && (U32(code, 0) == Tag("XDAT") || U32(code, 0) == Tag("NOBC"))) {
        container.nativeMarker = true;
        if (U32(code, 0) == Tag("NOBC") && offset >= 20 && U32(program, 16) == Tag("XDAT")) {
            container.nativeEnvelope = program.subspan(16, offset - 16);
        } else if (U32(code, 0) == Tag("XDAT")) {
            container.nativeEnvelope = code;
        }
    }
}

void ReadTokenized(Container& container, Bytes payload) {
    if (payload.size() < 8 || (U32(payload, 0) & 0xff00u) != 0 ||
        U32(payload, 4) != payload.size() / 4 || payload.size() % 4 != 0) {
        return;
    }
    SetStage(container, ReadStage(U32(payload, 0) >> 16));
    if (container.stage != Stage::Compute) {
        return;
    }
    for (size_t offset = 8; offset < payload.size();) {
        const uint32_t token = U32(payload, offset);
        const uint32_t op = token & 0x7ffu;
        const size_t length = op == 53 ? U32(payload, offset + 4) : (token >> 24) & 0x7fu;
        if (length == 0 || length > (payload.size() - offset) / 4) {
            throw std::runtime_error("Invalid tokenized shader instruction");
        }
        if (op == 155 && length == 4) {
            container.threads = std::array{
                U32(payload, offset + 4), U32(payload, offset + 8), U32(payload, offset + 12)};
        }
        offset += length * 4;
    }
}

void Md5Block(std::array<uint32_t, 4>& state, Bytes block) {
    // RFC 1321 sine table and the schedule of the four MD5 rounds.
    constexpr uint32_t kConstants[] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    constexpr int kShift[] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    auto [a, b, c, d] = state;
    for (size_t i = 0; i < 64; ++i) {
        uint32_t f = 0;
        size_t word = 0;
        switch (i / 16) {
        case 0: f = (b & c) | (~b & d); word = i; break;
        case 1: f = (b & d) | (c & ~d); word = (5 * i + 1) % 16; break;
        case 2: f = b ^ c ^ d; word = (3 * i + 5) % 16; break;
        default: f = c ^ (b | ~d); word = (7 * i) % 16; break;
        }
        const uint32_t next = b + std::rotl(a + f + kConstants[i] + U32(block, word * 4),
            kShift[(i / 16) * 4 + i % 4]);
        a = d;
        d = c;
        c = b;
        b = next;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

}

std::string_view StageName(Stage stage) {
    switch (stage) {
    case Stage::Pixel: return "ps";
    case Stage::Vertex: return "vs";
    case Stage::Geometry: return "gs";
    case Stage::Hull: return "hs";
    case Stage::Domain: return "ds";
    case Stage::Compute: return "cs";
    case Stage::Mesh: return "ms";
    case Stage::Amplification: return "as";
    default: return "unknown";
    }
}

uint32_t U32(Bytes bytes, size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4) {
        throw std::runtime_error("Truncated uint32 field");
    }
    uint32_t value;
    static_assert(std::endian::native == std::endian::little);
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

uint64_t U64(Bytes bytes, size_t offset) {
    return uint64_t{U32(bytes, offset)} | (uint64_t{U32(bytes, offset + 4)} << 32);
}

void Put32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<uint8_t>(value >> shift));
    }
}

void Put64(std::vector<uint8_t>& bytes, uint64_t value) {
    Put32(bytes, static_cast<uint32_t>(value));
    Put32(bytes, static_cast<uint32_t>(value >> 32));
}

uint32_t Tag(std::string_view name) {
    if (name.size() != 4) {
        throw std::runtime_error("Expected a FourCC");
    }
    uint32_t value;
    std::memcpy(&value, name.data(), sizeof(value));
    return value;
}

std::string TagName(uint32_t tag) {
    std::string name(4, '?');
    for (size_t i = 0; i < 4; ++i) {
        const auto c = static_cast<uint8_t>(tag >> (i * 8));
        if (c >= 32 && c <= 126) {
            name[i] = static_cast<char>(c);
        }
    }
    return name;
}

std::string Hex(Bytes bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (const uint8_t byte : bytes) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}

Hash32 Sha256(Bytes bytes) {
    return Hash<32>(bytes, BCRYPT_SHA256_ALGORITHM);
}

Hash16 RetailDigest(Bytes bytes) {
    const auto size = static_cast<uint32_t>(bytes.size());
    std::array<uint32_t, 4> state{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    while (bytes.size() >= 64) {
        Md5Block(state, bytes.first(64));
        bytes = bytes.subspan(64);
    }
    std::array<uint8_t, 64> tail{};
    if (bytes.size() >= 56) {
        std::ranges::copy(bytes, tail.begin());
        tail[bytes.size()] = 0x80;
        Md5Block(state, tail);
        tail.fill(0);
    } else {
        std::ranges::copy(bytes, tail.begin() + 4);
        tail[4 + bytes.size()] = 0x80;
    }
    const uint32_t low = size << 3;
    const uint32_t high = (size << 1) | 1u;
    std::memcpy(tail.data(), &low, sizeof(low));
    std::memcpy(tail.data() + 60, &high, sizeof(high));
    Md5Block(state, tail);
    Hash16 digest{};
    std::memcpy(digest.data(), state.data(), digest.size());
    return digest;
}

const Chunk* Container::Find(uint32_t tag) const {
    const auto found = std::ranges::find(chunks, tag, &Chunk::tag);
    return found == chunks.end() ? nullptr : &*found;
}

Container ParseContainer(Bytes bytes) {
    return ParseContainer(bytes, ParseOptions{});
}

Container ParseContainer(Bytes bytes, ParseOptions options) {
    if (bytes.size() < 32 || U32(bytes, 0) != Tag("DXBC") ||
        U32(bytes, 20) != 1 || U32(bytes, 24) != bytes.size()) {
        throw std::runtime_error("Invalid DXBC header or declared size");
    }
    const size_t count = U32(bytes, 28);
    if (count > (bytes.size() - 32) / 4) {
        throw std::runtime_error("Invalid DXBC chunk count");
    }
    Container container;
    std::ranges::copy(bytes.subspan(4, 16), container.dxbcHash.begin());
    if (options.verifyDigests) {
        container.sha256 = Sha256(bytes);
        if (container.dxbcHash != Hash16{}) {
            const auto body = bytes.subspan(20);
            if (container.dxbcHash == RetailDigest(body)) {
                container.digest = DigestStatus::Retail;
            } else if (container.dxbcHash == Hash<16>(body, BCRYPT_MD5_ALGORITHM)) {
                container.digest = DigestStatus::Md5;
            } else {
                container.digest = DigestStatus::Unrecognized;
            }
        }
    }
    for (size_t i = 0; i < count; ++i) {
        const uint32_t offset = U32(bytes, 32 + i * 4);
        if (offset < 32 + count * 4 || offset > bytes.size() - 8) {
            throw std::runtime_error("DXBC chunk offset outside payload area");
        }
        const size_t size = U32(bytes, size_t{offset} + 4);
        const size_t start = size_t{offset} + 8;
        if (size > bytes.size() - start) {
            throw std::runtime_error("Truncated DXBC chunk");
        }
        container.chunks.push_back({U32(bytes, offset), offset, bytes.subspan(start, size)});
    }
    auto sorted = container.chunks;
    std::ranges::sort(sorted, {}, &Chunk::offset);
    size_t end = 32 + count * 4;
    for (const auto& chunk : sorted) {
        if (chunk.offset < end) {
            throw std::runtime_error("Overlapping DXBC chunks");
        }
        end = size_t{chunk.offset} + 8 + chunk.payload.size();
    }
    for (const auto& chunk : container.chunks) {
        if (chunk.tag == Tag("PSV0")) {
            ReadPsv(container, chunk.payload);
        } else if (chunk.tag == Tag("SFI0")) {
            if (chunk.payload.size() < 8) {
                throw std::runtime_error("Truncated SFI0 chunk");
            }
            container.metadata.shaderFeatureFlags = U64(chunk.payload, 0);
        } else if (chunk.tag == Tag("ISG1")) {
            container.metadata.inputSignature = ReadSignature(chunk.payload, true);
        } else if (chunk.tag == Tag("ISGN") && container.metadata.inputSignature.empty()) {
            container.metadata.inputSignature = ReadSignature(chunk.payload, false);
        } else if (chunk.tag == Tag("OSG1")) {
            container.metadata.outputSignature = ReadSignature(chunk.payload, true);
        } else if (chunk.tag == Tag("OSGN") && container.metadata.outputSignature.empty()) {
            container.metadata.outputSignature = ReadSignature(chunk.payload, false);
        } else if (chunk.tag == Tag("PSG1")) {
            container.metadata.primitiveSignature = ReadSignature(chunk.payload, true);
        } else if (chunk.tag == Tag("PCSG") && container.metadata.primitiveSignature.empty()) {
            container.metadata.primitiveSignature = ReadSignature(chunk.payload, false);
        } else if (chunk.tag == Tag("DXIL")) {
            ReadDxil(container, chunk.payload);
        } else if (chunk.tag == Tag("SHEX") || chunk.tag == Tag("SHDR")) {
            ReadTokenized(container, chunk.payload);
        } else if (chunk.tag == Tag("XBOX") || chunk.tag == Tag("XDAT") || chunk.tag == Tag("NOBC")) {
            container.nativeMarker = true;
            if (chunk.tag == Tag("XDAT") && container.nativeEnvelope.empty()) {
                container.nativeEnvelope = chunk.payload;
            }
        }
    }
    return container;
}

std::string_view MeshTopologyName(MeshOutputTopology topology) {
    switch (topology) {
    case MeshOutputTopology::Line: return "line";
    case MeshOutputTopology::Triangle: return "triangle";
    default: return "undefined";
    }
}

std::string_view ComponentTypeName(uint32_t componentType) {
    switch (componentType) {
    case 1: return "uint";
    case 2: return "int";
    case 3: return "float";
    default: return "unknown";
    }
}

std::string FormatStageMetadata(const Container& container) {
    std::ostringstream out;
    const auto& m = container.metadata;
    if (m.shaderFeatureFlags) {
        out << "SFI0 flags=0x" << std::hex << *m.shaderFeatureFlags << std::dec << '\n';
    }
    if (m.hasPsvRuntimeInfo) {
        out << "PSV0 stage=" << StageName(container.stage)
            << " wave=(" << m.minWaveLaneCount << ".." << m.maxWaveLaneCount << ")"
            << " viewId=" << unsigned(m.usesViewId)
            << " sigElems=(" << unsigned(m.sigInputElements) << "," << unsigned(m.sigOutputElements)
            << "," << unsigned(m.sigPatchOrPrimElements) << ")";
        if (container.stage == Stage::Vertex) {
            out << " outputPosition=" << (m.outputPositionPresent ? 1 : 0);
        } else if (container.stage == Stage::Pixel) {
            out << " depthOutput=" << (m.depthOutput ? 1 : 0)
                << " sampleFreq=" << (m.sampleFrequency ? 1 : 0);
        } else if (container.stage == Stage::Mesh) {
            out << " topology=" << MeshTopologyName(m.meshOutputTopology)
                << " maxVerts=" << m.maxOutputVertices
                << " maxPrims=" << m.maxOutputPrimitives
                << " gsBytes=" << m.groupSharedBytesUsed
                << " payloadBytes=" << m.payloadSizeInBytes;
        }
        out << '\n';
    }
    const auto dumpSig = [&](std::string_view label, const std::vector<SignatureElement>& sig) {
        if (sig.empty()) {
            return;
        }
        out << label << " (" << sig.size() << "):\n";
        for (const auto& el : sig) {
            out << "  " << el.semanticName << el.semanticIndex
                << " v" << el.reg << " type=" << ComponentTypeName(el.componentType)
                << " mask=0x" << std::hex << unsigned(el.mask)
                << " rw=0x" << unsigned(el.rwMask) << std::dec
                << " sv=" << el.systemValue << '\n';
        }
    };
    dumpSig("ISG", m.inputSignature);
    dumpSig("OSG", m.outputSignature);
    dumpSig("PSG", m.primitiveSignature);
    return out.str();
}

Bytes SelectNative(const Container& container, uint32_t tag, size_t offset, size_t length) {
    const auto* chunk = container.Find(tag);
    if (chunk == nullptr || offset > chunk->payload.size() || length == 0 ||
        length > chunk->payload.size() - offset || (offset | length) % 4 != 0) {
        throw std::runtime_error("Native code range must be a nonempty DWORD-aligned chunk slice");
    }
    return chunk->payload.subspan(offset, length);
}

std::vector<uint8_t> ExtractNative(const Container& container) {
    const Bytes xdat = container.nativeEnvelope;
    if (xdat.size() < 88 || U32(xdat, 0) != Tag("XDAT") || U32(xdat, 4) != 3 ||
        U32(xdat, 64) != Tag("XBCH") || U32(xdat, 68) != 3) {
        return {};
    }
    const size_t compressedOffset = U32(xdat, 28);
    const size_t blockSize = U32(xdat, 32);
    const size_t inflatedSize = U32(xdat, 80);
    constexpr size_t kXbchHeader = 24;
    constexpr size_t kMaxInflated = 64 * 1024 * 1024;
    if (compressedOffset < 88 || compressedOffset > xdat.size() ||
        blockSize <= kXbchHeader || blockSize - kXbchHeader > xdat.size() - compressedOffset ||
        inflatedSize < 0xb0 ||
        inflatedSize > kMaxInflated) {
        throw std::runtime_error("Invalid XDAT zlib region");
    }
    const size_t compressedSize = blockSize - kXbchHeader;
    std::vector<uint8_t> storage(inflatedSize);
    size_t consumed = 0;
    const std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)> decoder(
        libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
    if (!decoder || libdeflate_zlib_decompress_ex(decoder.get(), xdat.data() + compressedOffset,
        compressedSize, storage.data(), storage.size(), &consumed, nullptr) != LIBDEFLATE_SUCCESS ||
        consumed != compressedSize) {
        throw std::runtime_error("XDAT zlib integrity or size check failed");
    }
    const uint64_t declaredSize = U64(storage, 8);
    if (U32(storage, 0) != Tag("FSSM") || U32(storage, 4) != 0x101 ||
        declaredSize < 0xb0 || declaredSize > storage.size() || storage.size() - declaredSize != 16) {
        return {};
    }
    const auto fssm = Bytes(storage).first(static_cast<size_t>(declaredSize));
    if (container.stage != Stage::Vertex && container.stage != Stage::Pixel) {
        return {};
    }
    const uint64_t description = U64(fssm, container.stage == Stage::Vertex ? 0x38 : 0x40);
    if (description != 0xb0 || description + 0x20 > fssm.size()) {
        return {};
    }
    const size_t codeInfo = static_cast<size_t>(description) + 0x10;
    const uint64_t regionOffset = U64(fssm, codeInfo);
    const uint64_t regionSize = U64(fssm, codeInfo + 8);
    constexpr size_t kSectionPrefix = 16;
    if (regionOffset < codeInfo + 16 || regionOffset > fssm.size() || regionSize <= kSectionPrefix ||
        regionSize > fssm.size() - regionOffset || ((regionOffset | regionSize) & 3) != 0) {
        throw std::runtime_error("FSSM native region is outside the payload");
    }
    const auto region = fssm.subspan(static_cast<size_t>(regionOffset), static_cast<size_t>(regionSize));
    if (!std::ranges::all_of(region.first(kSectionPrefix), [](uint8_t byte) { return byte == 0; })) {
        return {};
    }
    auto code = region.subspan(kSectionPrefix);
    while (code.size() > 4 && U32(code, code.size() - 4) == 0xbf9f0000) {
        code = code.first(code.size() - 4);
    }
    if (code.size() < 4 || U32(code, code.size() - 4) != 0xbf810000) {
        return {};
    }
    return {code.begin(), code.end()};
}

}
