#pragma once

#include "../debug_trace.h"

#include <d3d12.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <span>

namespace pc_compat::scarlett_sampler {

inline constexpr size_t kDescriptorBytes = 0x54;

// Expanded input at the device call at RVA 0x12B9818 in this title build.
// The producer at 0x12B96B0 zeroes the record and writes through byte 0x53.
// The point/linear, address and border presets at 0xCC6161 and 0x12B91AE
// corroborate the expanded fields. Anisotropic presets appear at 0x5783D07.
inline HRESULT Decode(std::span<const std::byte> bytes, D3D12_SAMPLER_DESC& out)
{
    out = {};
    if (bytes.size() < kDescriptorBytes) {
        return E_INVALIDARG;
    }
    auto read = [&]<typename T>(size_t offset) {
        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    };
    auto word = [&](size_t offset) { return read.template operator()<UINT>(offset); };
    auto real = [&](size_t offset) { return read.template operator()<float>(offset); };

    // Extension / padding words (0x00, 0x2c, 0x38, 0x3c) are tolerated safely.
    const UINT reductionWord = word(0x14);
    const UINT compWord = word(0x40);
    const UINT xy0 = word(0x04);
    const UINT xy1 = word(0x08);
    const UINT mip = word(0x0c);
    const UINT anisotropy = word(0x34);

    D3D12_SAMPLER_DESC native{};

    D3D12_FILTER_REDUCTION_TYPE reduction = D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    if (reductionWord == 1u) {
        reduction = D3D12_FILTER_REDUCTION_TYPE_MINIMUM;
    } else if (reductionWord == 2u) {
        reduction = D3D12_FILTER_REDUCTION_TYPE_MAXIMUM;
    }

    if (compWord >= static_cast<UINT>(D3D12_COMPARISON_FUNC_NEVER) &&
        compWord <= static_cast<UINT>(D3D12_COMPARISON_FUNC_ALWAYS)) {
        native.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(compWord);
    } else {
        native.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    }
    if (reductionWord == 0u && compWord >= 2u && compWord <= 7u) {
        reduction = D3D12_FILTER_REDUCTION_TYPE_COMPARISON;
    }

    // mip == 0 disables mipmapping: use point mip filter and clamp MaxLOD = MinLOD.
    const bool noMip = (mip == 0u);
    const D3D12_FILTER_TYPE mipFilter =
        (mip >= 2u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;

    // XY filter values: 1 = linear, 2 (or 0) = point, 3 = anisotropic.
    if (xy0 == 3u || xy1 == 3u) {
        native.Filter = static_cast<D3D12_FILTER>(
            static_cast<UINT>(D3D12_ANISOTROPIC_FILTERING_BIT) |
            static_cast<UINT>(D3D12_ENCODE_BASIC_FILTER(
                D3D12_FILTER_TYPE_LINEAR,
                D3D12_FILTER_TYPE_LINEAR,
                mipFilter,
                reduction)));
    } else {
        const D3D12_FILTER_TYPE minFilter =
            (xy0 == 1u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const D3D12_FILTER_TYPE magFilter =
            (xy1 == 1u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        native.Filter = static_cast<D3D12_FILTER>(
            D3D12_ENCODE_BASIC_FILTER(minFilter, magFilter, mipFilter, reduction));
    }

    native.MaxAnisotropy = std::clamp<UINT>(
        anisotropy, 1u, static_cast<UINT>(D3D12_DEFAULT_MAX_ANISOTROPY));

    auto decodeAddress = [](UINT mode) noexcept -> D3D12_TEXTURE_ADDRESS_MODE {
        if (mode >= static_cast<UINT>(D3D12_TEXTURE_ADDRESS_MODE_WRAP) &&
            mode <= static_cast<UINT>(D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)) {
            return static_cast<D3D12_TEXTURE_ADDRESS_MODE>(mode);
        }
        return (mode == 0u) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP
                            : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    };
    native.AddressU = decodeAddress(word(0x18));
    native.AddressV = decodeAddress(word(0x1c));
    native.AddressW = decodeAddress(word(0x20));

    float minLod = real(0x24);
    float maxLod = real(0x28);
    float mipBias = real(0x30);
    if (!std::isfinite(minLod)) {
        minLod = 0.0f;
    }
    if (!std::isfinite(maxLod)) {
        maxLod = D3D12_FLOAT32_MAX;
    }
    if (noMip || maxLod < minLod) {
        maxLod = minLod;
    }
    if (!std::isfinite(mipBias)) {
        mipBias = 0.0f;
    } else {
        mipBias = std::clamp<float>(
            mipBias,
            static_cast<float>(D3D12_MIP_LOD_BIAS_MIN),
            static_cast<float>(D3D12_MIP_LOD_BIAS_MAX));
    }
    native.MinLOD = minLod;
    native.MaxLOD = maxLod;
    native.MipLODBias = mipBias;

    for (size_t i = 0; i < 4; ++i) {
        const float ch = real(0x44 + i * sizeof(float));
        native.BorderColor[i] = std::isfinite(ch) ? ch : 0.0f;
    }
    out = native;
    return S_OK;
}

// ScarlettDescriptorBridge::DecodeSampler callback. Use synchronously on the
// title call while its 0x54-byte expanded input is still readable and stable.
// ReadProcessMemory bounds the copy and handles unreadable or split pages.
inline HRESULT DecodeArgument(void*, const void* input, D3D12_SAMPLER_DESC& out)
{
    out = {};
    if (!input) {
        return E_POINTER;
    }
    std::array<DWORD, kDescriptorBytes / sizeof(DWORD)> words{};
    auto snapshot = std::as_writable_bytes(std::span(words));
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), input, snapshot.data(), snapshot.size(), &read) ||
        read != snapshot.size()) {
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }
    const HRESULT hr = Decode(snapshot, out);
    if (hr == E_NOTIMPL) {
        // Preserve every input bit, including float encodings and extension
        // words, using the exact same snapshot consumed by Decode.
        pc_compat::Trace("[pc_compat] Scarlett sampler 0x1E8 unsupported input=%p words[00..50]="
                         "%08lX %08lX %08lX %08lX %08lX %08lX %08lX "
                         "%08lX %08lX %08lX %08lX %08lX %08lX %08lX "
                         "%08lX %08lX %08lX %08lX %08lX %08lX %08lX",
                         input, words[0], words[1], words[2], words[3], words[4], words[5], words[6],
                         words[7], words[8], words[9], words[10], words[11], words[12], words[13],
                         words[14], words[15], words[16], words[17], words[18], words[19], words[20]);
    }
    return hr;
}

} // namespace pc_compat::scarlett_sampler
