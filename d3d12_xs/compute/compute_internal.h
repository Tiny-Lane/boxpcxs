#pragma once

#include "../scarlett_compute_translation.h"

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
};

ParsedDxbcChunks ParseDxbcContainer(std::span<const unsigned char> blob) noexcept;

bool ParseLlvm37Bitcode(
    std::span<const unsigned char> bitcode,
    std::string& outTriple,
    std::vector<std::string>& outXboxIntrinsics);

HRESULT SerializeVersionedRootSignatureSystem32(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
    ID3DBlob** blob,
    ID3DBlob** errorBlob) noexcept;

bool ValidateComputeShaderMatchesSerializedRootSignature(
    std::span<const unsigned char> serializedRootSig,
    const D3D12_SHADER_BYTECODE& desktopComputeBytecode) noexcept;

bool DeviceSupportsWave32Sm66(ID3D12Device* device) noexcept;

} // namespace pc_compat::compute_detail