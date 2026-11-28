#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scarlett {

using Bytes = std::span<const uint8_t>;
using Hash16 = std::array<uint8_t, 16>;
using Hash32 = std::array<uint8_t, 32>;

enum class Stage : uint32_t {
    Pixel = 0, Vertex = 1, Geometry = 2, Hull = 3, Domain = 4, Compute = 5,
    Mesh = 13, Amplification = 14, Unknown = 0xffffffffu
};
std::string_view StageName(Stage stage);

uint32_t U32(Bytes bytes, size_t offset);
uint64_t U64(Bytes bytes, size_t offset);
void Put32(std::vector<uint8_t>& bytes, uint32_t value);
void Put64(std::vector<uint8_t>& bytes, uint64_t value);
uint32_t Tag(std::string_view name);
std::string TagName(uint32_t tag);
std::string Hex(Bytes bytes);
Hash32 Sha256(Bytes bytes);
Hash16 RetailDigest(Bytes bytesAfterDigest);

struct Chunk {
    uint32_t tag;
    uint32_t offset;
    Bytes payload;
};
struct ResourceBinding {
    uint32_t type, space, first, last;
    std::optional<uint32_t> kind, flags;
};
enum class DigestStatus { Missing, Retail, Md5, Unrecognized };
enum class MeshOutputTopology : uint8_t { Undefined = 0, Line = 1, Triangle = 2 };

struct SignatureElement {
    uint32_t stream = 0;
    std::string semanticName;
    uint32_t semanticIndex = 0;
    uint32_t systemValue = 0;
    uint32_t componentType = 0;
    uint32_t reg = 0;
    uint8_t mask = 0;
    uint8_t rwMask = 0;
    uint32_t minPrecision = 0;
};

struct StageMetadata {
    std::optional<uint64_t> shaderFeatureFlags;
    uint32_t minWaveLaneCount = 0;
    uint32_t maxWaveLaneCount = 0;
    uint8_t usesViewId = 0;
    uint8_t sigInputElements = 0;
    uint8_t sigOutputElements = 0;
    uint8_t sigPatchOrPrimElements = 0;
    uint8_t sigInputVectors = 0;
    std::array<uint8_t, 4> sigOutputVectors{};
    bool outputPositionPresent = false;
    bool depthOutput = false;
    bool sampleFrequency = false;
    uint32_t groupSharedBytesUsed = 0;
    uint32_t groupSharedBytesViewId = 0;
    uint32_t payloadSizeInBytes = 0;
    uint16_t maxOutputVertices = 0;
    uint16_t maxOutputPrimitives = 0;
    uint8_t sigPrimVectors = 0;
    MeshOutputTopology meshOutputTopology = MeshOutputTopology::Undefined;
    bool hasPsvRuntimeInfo = false;
    std::vector<SignatureElement> inputSignature;
    std::vector<SignatureElement> outputSignature;
    std::vector<SignatureElement> primitiveSignature;
};

struct ParseOptions {
    bool verifyDigests = true;
};

struct Container {
    Stage stage = Stage::Unknown;
    std::optional<std::array<uint32_t, 3>> threads;
    std::vector<Chunk> chunks;
    std::vector<ResourceBinding> resources;
    StageMetadata metadata;
    Hash16 dxbcHash{};
    Hash32 sha256{};
    DigestStatus digest = DigestStatus::Missing;
    Bytes desktopBitcode;
    Bytes nativeEnvelope;
    bool nativeMarker = false;
    const Chunk* Find(uint32_t tag) const;
};

// Views refer to the original input. Structural errors throw std::runtime_error.
Container ParseContainer(Bytes bytes);
Container ParseContainer(Bytes bytes, ParseOptions options);
std::string_view MeshTopologyName(MeshOutputTopology topology);
std::string_view ComponentTypeName(uint32_t componentType);
std::string FormatStageMetadata(const Container& container);
// Native offsets are relative to the chosen chunk payload, including any wrapper.
Bytes SelectNative(const Container& container, uint32_t tag, size_t offset, size_t length);
// Extract the occupied instruction range of the observed XDAT v3/FSSM 1.1 layout.
// Other envelopes return an empty vector. Invalid recognized envelopes throw.
std::vector<uint8_t> ExtractNative(const Container& container);

}
