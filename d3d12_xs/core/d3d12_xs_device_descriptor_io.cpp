#include "d3d12_xs_internal.h"

namespace pc_compat::d3d12_internal {

namespace {

bool SupportsAnisoPointMip(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    struct TlsAnisoPointCache {
        LUID luid;
        bool valid;
        bool supported;
    };
    static_assert(std::is_trivially_destructible_v<TlsAnisoPointCache>);
    static thread_local TlsAnisoPointCache tls{};
    const LUID luid = device->GetAdapterLuid();
    if (tls.valid && tls.luid.LowPart == luid.LowPart && tls.luid.HighPart == luid.HighPart) {
        return tls.supported;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 opts19{};
    const bool supported =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &opts19, sizeof(opts19))) &&
        (opts19.AnisoFilterWithPointMipSupported != FALSE);
    tls.luid = luid;
    tls.valid = true;
    tls.supported = supported;
    return supported;
}

// Clean-room decoder for the 0x54-byte expanded Scarlett sampler record.
// Word layout:
//   [1]=mag, [2]=min, [3]=mip (0=none,1=point,2=linear), [5]=reduction (0=std,1=min,2=max),
//   [6..8]=AddressU/V/W (1..5, else CLAMP), [9]=MinLOD, [10]=MaxLOD, [11]=MipLODBias,
//   [13]=MaxAnisotropy, [16]=ComparisonFunc, [17..20]=BorderColor[0..3].
HRESULT DecodeScarlettSamplerArgument(void* context, const void* input, D3D12_SAMPLER_DESC& out) noexcept
{
    out = {};
    if (!input) {
        return E_POINTER;
    }
    constexpr size_t kSamplerWords = 21u;
    std::array<UINT32, kSamplerWords> words{};
    if (!FastSehCopyCurrentProcessMemory(words.data(), input, sizeof(words))) {
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }
    auto readFloat = [&words](size_t idx) noexcept -> float {
        float v = 0.0f;
        std::memcpy(&v, &words[idx], sizeof(v));
        return v;
    };
    auto sanitizeLod = [](float v, float fallback) noexcept -> float {
        if (std::isnan(v)) {
            return fallback;
        }
        return std::clamp<float>(v, -D3D12_FLOAT32_MAX, D3D12_FLOAT32_MAX);
    };
    auto decodeAddress = [](UINT32 mode) noexcept -> D3D12_TEXTURE_ADDRESS_MODE {
        if (mode >= static_cast<UINT32>(D3D12_TEXTURE_ADDRESS_MODE_WRAP) &&
            mode <= static_cast<UINT32>(D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)) {
            return static_cast<D3D12_TEXTURE_ADDRESS_MODE>(mode);
        }
        return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    };

    const UINT32 magWord = words[1];
    const UINT32 minWord = words[2];
    const UINT32 mipWord = words[3];
    const UINT32 modeWord = words[5];
    const UINT32 anisoMax = words[13];
    const UINT32 compWord = words[16];

    const bool isAniso = (magWord >= 2u || minWord >= 2u);
    const bool hasCompareOp =
        (compWord >= static_cast<UINT32>(D3D12_COMPARISON_FUNC_LESS) &&
         compWord <= static_cast<UINT32>(D3D12_COMPARISON_FUNC_GREATER_EQUAL));
    UINT32 reduction = static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    if (modeWord == 1u) {
        reduction = static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_MINIMUM);
    } else if (modeWord == 2u) {
        reduction = static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_MAXIMUM);
    } else if (hasCompareOp) {
        reduction = static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_COMPARISON);
    }

    D3D12_SAMPLER_DESC native{};
    if (isAniso) {
        const bool anisoPointMip = (mipWord == 1u) &&
            SupportsAnisoPointMip(static_cast<ID3D12Device*>(context));
        const UINT32 anisoBase = anisoPointMip ? 0x54u : 0x55u;
        native.Filter = static_cast<D3D12_FILTER>((reduction << 7u) | anisoBase);
    } else {
        const D3D12_FILTER_TYPE minF =
            (minWord == 1u || minWord == 3u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const D3D12_FILTER_TYPE magF =
            (magWord == 1u || magWord == 3u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const D3D12_FILTER_TYPE mipF =
            (mipWord == 2u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        native.Filter = static_cast<D3D12_FILTER>(
            D3D12_ENCODE_BASIC_FILTER(
                minF, magF, mipF, static_cast<D3D12_FILTER_REDUCTION_TYPE>(reduction)));
    }
    native.AddressU = decodeAddress(words[6]);
    native.AddressV = decodeAddress(words[7]);
    native.AddressW = decodeAddress(words[8]);

    const float rawBias = readFloat(11u);
    native.MipLODBias = std::isnan(rawBias)
        ? 0.0f
        : std::clamp<float>(
              rawBias,
              static_cast<float>(D3D12_MIP_LOD_BIAS_MIN),
              static_cast<float>(D3D12_MIP_LOD_BIAS_MAX));
    native.MaxAnisotropy = isAniso
        ? std::clamp<UINT>(anisoMax, 1u, static_cast<UINT>(D3D12_DEFAULT_MAX_ANISOTROPY))
        : 1u;
    native.ComparisonFunc =
        (reduction == static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_COMPARISON))
            ? static_cast<D3D12_COMPARISON_FUNC>(compWord)
            : D3D12_COMPARISON_FUNC_NEVER;

    const float minLod = sanitizeLod(readFloat(9u), 0.0f);
    const float maxLod = (mipWord == 0u)
        ? minLod
        : (std::max)(minLod, sanitizeLod(readFloat(10u), minLod));
    native.MinLOD = minLod;
    native.MaxLOD = maxLod;

    for (size_t i = 0u; i < 4u; ++i) {
        const float ch = readFloat(17u + i);
        native.BorderColor[i] = std::isfinite(ch) ? ch : 0.0f;
    }
    out = native;
    return S_OK;
}

} // namespace

void STDMETHODCALLTYPE ScarlettDevice::WriteSamplerX(ScarlettDevice* self, const void* sampler, SIZE_T destination)
{
    if (!self->descriptors) {
        return;
    }
    const HRESULT hr = self->descriptors->WriteSamplerX(
        sampler, destination, &DecodeScarlettSamplerArgument, self->desktop.Get());
    static std::atomic<uint64_t> s_samplerTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_samplerTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett sampler destination=0x%llX -> 0x%08lX",
                         static_cast<unsigned long long>(destination), static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE ScarlettDevice::FlushDescriptorWritesX(ScarlettDevice* self, UINT count, SIZE_T destination,
                                                              UINT64 source, UINT type)
{
    if (self->descriptors) {
        // Registered sources use the bridge's native copy for initialized slots.
        // External UMA addresses can supply raw bytes for the title mirror only.
        HRESULT hr = self->descriptors->CopyDescriptorsX(count, destination, source, type, true);
        if (hr == E_INVALIDARG && count > 0u &&
            type < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES && source != 0ull) {
            const auto heapType = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type);
            const UINT inc = self->desktop->GetDescriptorHandleIncrementSize(heapType);
            const UINT64 bytes = UINT64{inc} * count;
            if (bytes > 0ull && bytes <= (std::numeric_limits<UINT64>::max)() - source) {
                bool validExternalSource = false;
                if (self->addressRanges && self->addressRanges->Contains(source, bytes)) {
                    validExternalSource = true;
                } else if (self->resourceRegistry) {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata hit{};
                    if (self->resourceRegistry->TryPeekAnyMetadata(source, hit)) {
                        const UINT64 hitEnd = hit.baseAddress + hit.backingBytes;
                        validExternalSource = (source >= hit.baseAddress && source + bytes <= hitEnd);
                    }
                }
                if (validExternalSource) {
                    hr = self->descriptors->CopyFromExternalRaw(count, destination, source, heapType);
                }
            }
        }
        if (FAILED(hr)) {
            static std::atomic<UINT64> copyFailCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(copyFailCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett descriptor copy 0xC0 count=%u dest=0x%llX src=0x%llX type=%u -> 0x%08lX (sample=%llu)",
                                 count, static_cast<unsigned long long>(destination),
                                 static_cast<unsigned long long>(source), type, static_cast<DWORD>(hr),
                                 static_cast<unsigned long long>(sample));
            }
        } else {
            static std::atomic<UINT64> copyOkCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(copyOkCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett descriptor copy 0xC0 ok count=%u dest=0x%llX src=0x%llX type=%u (sample=%llu)",
                                 count, static_cast<unsigned long long>(destination),
                                 static_cast<unsigned long long>(source), type,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

} // namespace pc_compat::d3d12_internal
