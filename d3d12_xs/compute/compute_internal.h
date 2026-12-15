#pragma once

#include "../scarlett_compute_translation.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace pc_compat::compute_detail {

template <class T>
inline bool ReadPod(std::span<const unsigned char> data, size_t offset, T& out) noexcept
{
    if (offset > data.size() || sizeof(T) > data.size() - offset) {
        return false;
    }
    std::memcpy(&out, data.data() + offset, sizeof(T));
    return true;
}

inline bool ContainsRange(UINT64 limit, UINT64 offset, UINT64 length) noexcept
{
    return offset <= limit && length <= limit - offset;
}

struct ParsedDxbcChunks {
    bool valid = false;
    std::span<const unsigned char> hashChunk;
    std::span<const unsigned char> sfi0Chunk;
    std::span<const unsigned char> rts0Chunk;
    std::span<const unsigned char> dxilChunk;
    std::span<const unsigned char> shexChunk;
    std::span<const unsigned char> acccChunk;
    std::span<const unsigned char> psv0Chunk;
    std::span<const unsigned char> rdefChunk;
};

ParsedDxbcChunks ParseDxbcContainer(std::span<const unsigned char> blob) noexcept;

// Relative offsets only. Inspection never keeps a pointer into caller storage.
struct NativePayload {
    size_t offset = 0, packed = 0, unpacked = 0;
};
ComputeBytecodeFormat InspectNativeDirectory(std::span<const uint8_t> part,
    NativePayload* single = nullptr) noexcept;

// One diagnostic belongs to one creation request. Reordered blocks have
// different word offsets from the original input, even on the same thread.
struct NativeRejection {
    const char* stage = "none";
    size_t word = SIZE_MAX;
    UINT op = 0;
};

struct NativeComputeOutput {
    NativeRejection rejection;
    // No spans into the guest container or the caller's root survive
    // preparation. Only the worker owns the mutable plan until publication.
    std::string source;
    std::array<UINT, 3> group{};
    ComputePsv0Counts psv0{};
    translated_shader_cache::DxilBytecode code;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> rootBytes;
    std::shared_ptr<translated_shader_cache::TranslatedComputePlan> plan;
};

HRESULT PrepareNativeCompute(ID3D12Device* device, std::span<const uint8_t> container,
    std::span<const uint8_t> root, ComputeShaderInspection& inspection, NativeComputeOutput& out) noexcept;
HRESULT CompileNativeCompute(NativeComputeOutput& out) noexcept;

struct NativeTableRange {
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    UINT space;
    // Reflected shaders use physical FSSM offsets. A shader without
    // reflection must instead match the register at the table base.
    UINT directRegister = UINT_MAX;
    UINT slot = UINT_MAX;
    UINT rootConstant = UINT_MAX;
    // FSSM layout SGPR count. The used-resource descriptor width and
    // PSV0 CBV reflection do not encode a root argument's length.
    UINT constantCount = 0;
    UINT ordinal = UINT_MAX, reflectedRegister = UINT_MAX;
    bool rootSrv = false;
};
struct NativeStaticSampler {
    UINT reg = 0, space = 0;
    translated_shader_cache::StaticSamplerSpec spec{};
    bool referenced = false;
    // A physically equivalent root with a different register layout cannot
    // identify a static sampler by name. Require a complete inline descriptor.
    bool inlineState = false;
    // The complete FSSM/PSV/PRIV dictionary identifies this same key as
    // point-filtered, with every other field matching the registered root.
    bool compactPoint = false;
};
// A complete native user-data layout contains unused arguments too. The
// table lengths belong to the shader, not to the root supplied at creation.
struct NativeRootLayout {
    static constexpr UINT maxDescriptors = 1024;
    struct Parameter {
        UINT firstUser = UINT_MAX;
        UINT constantCount = 0, descriptors = 0;
        bool rootSrv = false;
    };
    std::array<Parameter,32> params{};
    UINT count = 0, heapFlags = 0;
    // Borrowed for the synchronous signature comparison only. The complete
    // FSSM table contains unused declarations omitted from PSV reflection.
    std::span<const uint8_t> declarations, container;
};
// Physical order includes declarations omitted by the per-stage PSV.
// Keep owned values only. The input container is borrowed during lowering.
struct GraphicsRootKey {
    UINT slot, firstUser, space, reg, constants;
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    // A two-SGPR root VA and a one-entry SRV table can have identical
    // logical names. They must never share a projected table identity.
    bool rootSrv=false;
    bool operator==(const GraphicsRootKey&) const = default;
};
struct GraphicsRootDictionary {
    UINT flags{};
    std::vector<GraphicsRootKey> keys;
    std::vector<uint8_t> samplerRecords;
    bool operator==(const GraphicsRootDictionary&) const = default;
};
bool HasComputeTableRanges(std::span<const uint8_t> root,
    std::span<const NativeTableRange> ranges, std::span<NativeStaticSampler> samplers,
    const NativeRootLayout& layout, std::span<const NativeStaticSampler> compact,
    bool* requireTypedStores=nullptr) noexcept;

bool ParseLlvm37Bitcode(
    std::span<const unsigned char> bitcode,
    std::string& outTriple,
    std::vector<std::string>& outXboxIntrinsics);

bool ValidateComputeShaderMatchesSerializedRootSignature(
    std::span<const unsigned char> serializedRootSig,
    const D3D12_SHADER_BYTECODE& desktopComputeBytecode, bool* hasStaticSamplers = nullptr) noexcept;

} // namespace pc_compat::compute_detail
