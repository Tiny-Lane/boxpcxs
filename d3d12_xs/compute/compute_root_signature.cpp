#include "compute_internal.h"
#include "native_image.h"
#include "../translated/translated_runtime_helpers.h"

#include <d3d12sdklayers.h>
#include <d3d12shader.h>

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pc_compat {

namespace {

constexpr UINT kDesktopRootDescriptorFlagsMask =
    static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE) |
    static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE) |
    static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC);

constexpr UINT kDesktopDescriptorRangeFlagsMask =
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE) |
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE) |
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE) |
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC) |
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS);

constexpr UINT64 kSfiResourceHeapIndexing = D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING;
constexpr UINT64 kSfiSamplerHeapIndexing = D3D_SHADER_REQUIRES_SAMPLER_DESCRIPTOR_HEAP_INDEXING;

struct ProvidedRootBinding {
    D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    UINT baseReg = 0u;
    UINT numDescriptors = 1u; // 0xFFFFFFFFu = unbounded
    UINT space = 0u;
    bool isDescriptorTable = false;
    UINT slot = UINT_MAX;
    bool firstInTable = false;
    UINT constantCount = 0;
    UINT64 tableOffset = UINT64_MAX;
};

struct RequiredShaderRange {
    D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    UINT space = 0u;
    UINT lower = 0u;
    UINT upper = 0u; // 0xFFFFFFFFu = unbounded
    bool requiresDescriptorTable = false;
};

template <typename T, size_t InlineCap>
struct SmallBuf {
    std::array<T, InlineCap> inlineItems{};
    std::vector<T> overflow;
    size_t count = 0u;

    bool push_back(const T& item) noexcept
    {
        if (count < InlineCap) {
            inlineItems[count++] = item;
            return true;
        }
        try {
            if (overflow.empty()) {
                overflow.reserve(InlineCap * 2u);
                overflow.insert(overflow.end(), inlineItems.begin(), inlineItems.end());
            }
            overflow.push_back(item);
            ++count;
            return true;
        } catch (...) {
            return false;
        }
    }

    const T* data() const noexcept
    {
        return overflow.empty() ? inlineItems.data() : overflow.data();
    }

    size_t size() const noexcept { return count; }
};

std::span<const unsigned char> UnwrapRts0Payload(std::span<const unsigned char> raw) noexcept
{
    if (raw.size() >= 32u && std::memcmp(raw.data(), "DXBC", 4u) == 0) {
        const compute_detail::ParsedDxbcChunks chunks = compute_detail::ParseDxbcContainer(raw);
        return (chunks.valid && chunks.rts0Chunk.size() >= 24u)
            ? chunks.rts0Chunk
            : std::span<const unsigned char>{};
    }
    return raw;
}

struct Rts0Header {
    UINT version = 0u;
    UINT numParams = 0u;
    UINT paramsOffset = 0u;
    UINT numStaticSamplers = 0u;
    UINT staticSamplersOffset = 0u;
    UINT rawFlags = 0u;
};

struct NativeRootInfo {
    std::span<compute_detail::NativeStaticSampler> samplers;
    std::span<const compute_detail::NativeStaticSampler> compact;
    std::bitset<compute_detail::ImageProgram::maxViews> supported{};
    UINT parameters = 0;
    bool missingSamplers = false;
    bool extendedSamplers = false;
    bool requireCompact = false;
    bool* requireTypedStores = nullptr;
    // In the same order as visible static entries in the provided root.
    SmallBuf<translated_shader_cache::StaticSamplerSpec,16> states;
};

// A renamed static sampler must preserve even inactive fields. Only
// SelectSampler, after seeing the MIMG opcode, can ignore comparison on
// an ordinary sample. No register has been chosen at this point.
bool SameSamplerState(const translated_shader_cache::StaticSamplerSpec& a,
                      const translated_shader_cache::StaticSamplerSpec& b) noexcept
{
    return a.filter==b.filter && a.mipLodBias==b.mipLodBias && a.maxAnisotropy==b.maxAnisotropy &&
        a.comparison==b.comparison && a.border==b.border && a.minLod==b.minLod && a.maxLod==b.maxLod &&
        std::equal(std::begin(a.address),std::end(a.address),b.address);
}

bool ReadRts0Header(std::span<const unsigned char> rts, Rts0Header& out) noexcept
{
    return compute_detail::ReadPod(rts, 0u, out.version) &&
           compute_detail::ReadPod(rts, 4u, out.numParams) &&
           compute_detail::ReadPod(rts, 8u, out.paramsOffset) &&
           compute_detail::ReadPod(rts, 12u, out.numStaticSamplers) &&
           compute_detail::ReadPod(rts, 16u, out.staticSamplersOffset) &&
           compute_detail::ReadPod(rts, 20u, out.rawFlags);
}

bool ParseComputeRootSigProvided(
    std::span<const unsigned char> rawBlob,
    SmallBuf<ProvidedRootBinding, 128>& outProvided,
    UINT& outFlags, NativeRootInfo* native = nullptr) noexcept
{
    outFlags = 0u;
    const std::span<const unsigned char> rts = UnwrapRts0Payload(rawBlob);
    Rts0Header hdr{};
    if (rts.size() < 24u || !ReadRts0Header(rts, hdr)) {
        return false;
    }
    if ((hdr.version < 1u || hdr.version > 3u) || hdr.numParams > 64u || hdr.numStaticSamplers > 128u) {
        return false;
    }
    const UINT version = hdr.version;
    const UINT numParams = hdr.numParams;
    const UINT paramsOffset = hdr.paramsOffset;
    const UINT64 samplerStride = (version >= 3u) ? 56ull : 52ull;
    if (!compute_detail::ContainsRange(rts.size(), paramsOffset, static_cast<UINT64>(numParams) * 12ull) ||
        !compute_detail::ContainsRange(rts.size(), hdr.staticSamplersOffset,
                                       static_cast<UINT64>(hdr.numStaticSamplers) * samplerStride)) {
        return false;
    }
    if ((hdr.rawFlags & static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)) != 0u) {
        return false;
    }
    outFlags = hdr.rawFlags;

    for (UINT i = 0u; i < numParams; ++i) {
        const size_t entryOff = static_cast<size_t>(paramsOffset) + static_cast<size_t>(i) * 12u;
        UINT paramType = 0u;
        UINT visibility = 0u;
        UINT dataOffset = 0u;
        if (!compute_detail::ReadPod(rts, entryOff + 0u, paramType) ||
            !compute_detail::ReadPod(rts, entryOff + 4u, visibility) ||
            !compute_detail::ReadPod(rts, entryOff + 8u, dataOffset)) {
            return false;
        }
        // Compute shaders only access D3D12_SHADER_VISIBILITY_ALL bindings.
        if (visibility != static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)) {
            continue;
        }

        if (paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)) {
            UINT numRanges = 0u;
            UINT rangesOffset = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, numRanges) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, rangesOffset) ||
                numRanges > 1024u) {
                return false;
            }
            const size_t rangeStride = (version >= 2u) ? 24u : 20u;
            if (!compute_detail::ContainsRange(rts.size(), rangesOffset,
                                               static_cast<UINT64>(numRanges) * rangeStride)) {
                return false;
            }
            UINT64 append=0;
            for (UINT r = 0u; r < numRanges; ++r) {
                const size_t ro = static_cast<size_t>(rangesOffset) + static_cast<size_t>(r) * rangeStride;
                UINT rangeType = 0u;
                UINT numDesc = 0u;
                UINT baseReg = 0u;
                UINT regSpace = 0u;
                if (!compute_detail::ReadPod(rts, ro + 0u, rangeType) ||
                    !compute_detail::ReadPod(rts, ro + 4u, numDesc) ||
                    !compute_detail::ReadPod(rts, ro + 8u, baseReg) ||
                    !compute_detail::ReadPod(rts, ro + 12u, regSpace)) {
                    return false;
                }
                if (rangeType > static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) {
                    return false;
                }
                if (numDesc == 0u) {
                    continue;
                }
                UINT offset = 0;
                if (!compute_detail::ReadPod(rts, ro + rangeStride - 4, offset)) return false;
                const UINT64 first=offset==D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? append : offset;
                append=first+numDesc;
                if (!outProvided.push_back(ProvidedRootBinding{
                        static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(rangeType),
                        baseReg,
                        numDesc,
                        regSpace,
                        true, i, first==0, 0, first})) {
                    return false;
                }
            }
        } else if (paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)) {
            UINT reg = 0u;
            UINT space = 0u;
            UINT num32 = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, reg) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, space) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 8u, num32)) {
                return false;
            }
            if (num32 > 0u &&
                !outProvided.push_back(ProvidedRootBinding{
                    D3D12_DESCRIPTOR_RANGE_TYPE_CBV, reg, 1u, space, false, i, false, num32})) {
                return false;
            }
        } else if (paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_CBV) ||
                   paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_SRV) ||
                   paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_UAV)) {
            UINT reg = 0u;
            UINT space = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, reg) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, space)) {
                return false;
            }
            const D3D12_DESCRIPTOR_RANGE_TYPE rt =
                (paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_CBV))
                    ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
                    : ((paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_SRV))
                           ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
                           : D3D12_DESCRIPTOR_RANGE_TYPE_UAV);
            if (!outProvided.push_back(ProvidedRootBinding{rt, reg, 1u, space, false, i})) {
                return false;
            }
        } else {
            return false;
        }
    }

    std::bitset<128> found;
    const auto samplers=native ? native->samplers : std::span<compute_detail::NativeStaticSampler>{};
    if (samplers.size()>found.size()) return false;
    for (UINT s = 0u; s < hdr.numStaticSamplers; ++s) {
        const size_t sOff = static_cast<size_t>(hdr.staticSamplersOffset) +
                            static_cast<size_t>(s) * static_cast<size_t>(samplerStride);
        UINT shaderReg = 0u;
        UINT regSpace = 0u;
        UINT visibility = 0u;
        if (!compute_detail::ReadPod(rts, sOff + 40u, shaderReg) ||
            !compute_detail::ReadPod(rts, sOff + 44u, regSpace) ||
            !compute_detail::ReadPod(rts, sOff + 48u, visibility)) {
            return false;
        }
        if (visibility == static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)) {
            if (!samplers.empty()) {
                D3D12_STATIC_SAMPLER_DESC desc{};
                static_assert(sizeof(desc)==52);
                UINT flags = 0;
                if (!compute_detail::ReadPod(rts,sOff,desc) ||
                    (version==3 && !compute_detail::ReadPod(rts,sOff+52,flags))) return false;
                native->extendedSamplers |= flags!=0;
                const translated_shader_cache::StaticSamplerSpec spec{
                    UINT(desc.Filter), {UINT(desc.AddressU), UINT(desc.AddressV), UINT(desc.AddressW)},
                    desc.MipLODBias, desc.MaxAnisotropy, UINT(desc.ComparisonFunc), UINT(desc.BorderColor),
                    desc.MinLOD, desc.MaxLOD};
                if (!native->compact.empty() && !native->states.push_back(spec)) return false;
                // Preserve ordinary matching by PSV register and space.
                // Independently record which embedded states really exist
                // in that same space, including unreferenced root names.
                for (size_t i=0;i<samplers.size();++i) {
                    auto& sampler=samplers[i];
                    if (sampler.space!=regSpace) continue;
                    if (sampler.reg==shaderReg) {
                        if (flags || found.test(i)) return false;
                        sampler.spec=spec;
                        // Only the exact reflected register and space can
                        // disambiguate a GATHER4_LZ footprint. The compact
                        // array has already passed the full ordinal check.
                        if (!native->compact.empty()) {
                            auto point=spec;
                            point.filter=D3D12_FILTER_MIN_MAG_MIP_POINT;
                            point.maxAnisotropy=1;
                            sampler.compactPoint=SameSamplerState(native->compact[i].spec,point);
                        }
                        found.set(i);
                    }
                    if (!flags && !native->compact.empty() && SameSamplerState(native->compact[i].spec,spec))
                        native->supported.set(i);
                }
            }
            if (!outProvided.push_back(ProvidedRootBinding{
                    D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, shaderReg, 1u, regSpace, false})) {
                return false;
            }
        }
    }
    // A missing sampler name is distinct from corrupt or duplicated state.
    // Only a separately proven physical remap can use inline state instead.
    if (native) {
        native->parameters=hdr.numParams;
        native->missingSamplers=found.count()!=samplers.size();
    }
    return true;
}

bool ParsePsv0RequiredRanges(
    std::span<const unsigned char> psv0,
    SmallBuf<RequiredShaderRange, 64>& outRanges) noexcept
{
    UINT32 rtSize = 0u;
    if (!compute_detail::ReadPod(psv0, 0u, rtSize) || rtSize > psv0.size() - 4u) {
        return false;
    }
    size_t pos = 4u + static_cast<size_t>(rtSize);
    UINT32 resCount = 0u;
    if (!compute_detail::ReadPod(psv0, pos, resCount)) {
        return false;
    }
    pos += 4u;
    if (resCount == 0u) {
        return true;
    }
    UINT32 bindSize = 0u;
    if (!compute_detail::ReadPod(psv0, pos, bindSize) || bindSize < 16u || resCount > 512u) {
        return false;
    }
    pos += 4u;
    if (!compute_detail::ContainsRange(psv0.size(), pos, static_cast<UINT64>(resCount) * bindSize)) {
        return false;
    }
    for (UINT32 i = 0u; i < resCount; ++i) {
        UINT32 resType = 0u;
        UINT32 space = 0u;
        UINT32 lower = 0u;
        UINT32 upper = 0u;
        if (!compute_detail::ReadPod(psv0, pos + 0u, resType) ||
            !compute_detail::ReadPod(psv0, pos + 4u, space) ||
            !compute_detail::ReadPod(psv0, pos + 8u, lower) ||
            !compute_detail::ReadPod(psv0, pos + 12u, upper)) {
            return false;
        }
        pos += bindSize;
        if (upper != 0xFFFFFFFFu && upper < lower) {
            return false;
        }

        D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        bool requiresTable = (upper != lower);
        switch (resType) {
        case 1u: // Sampler
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            break;
        case 2u: // CBV
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
            break;
        case 3u:  // SrvTyped (Texture / Typed Buffer) - cannot bind to Root SRV
        case 10u: // SrvStructuredWithCounter
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            requiresTable = true;
            break;
        case 4u:  // SrvRaw
        case 5u:  // SrvStructured
        case 11u: // RaytracingAccelerationStructure
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            break;
        case 6u: // UavTyped (RWTexture / RWBuffer) - cannot bind to Root UAV
        case 9u: // UavStructuredWithCounter
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            requiresTable = true;
            break;
        case 7u: // UavRaw
        case 8u: // UavStructured
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            break;
        default:
            return false;
        }
        if (!outRanges.push_back(RequiredShaderRange{rangeType, space, lower, upper, requiresTable})) {
            return false;
        }
    }
    return true;
}

bool ParseRdefRequiredRanges(
    std::span<const unsigned char> rdef,
    SmallBuf<RequiredShaderRange, 64>& outRanges) noexcept
{
    UINT32 rbCount = 0u;
    UINT32 rbOffset = 0u;
    UINT16 targetVersion = 0u;
    if (!compute_detail::ReadPod(rdef, 8u, rbCount) ||
        !compute_detail::ReadPod(rdef, 12u, rbOffset) ||
        !compute_detail::ReadPod(rdef, 16u, targetVersion)) {
        return false;
    }
    if (rbCount == 0u) {
        return true;
    }
    if (rbCount > 512u) {
        return false;
    }
    const bool isSm51 = (targetVersion >= 0x0501u);
    const size_t stride = isSm51 ? 40u : 32u;
    if (!compute_detail::ContainsRange(rdef.size(), rbOffset, static_cast<UINT64>(rbCount) * stride)) {
        return false;
    }
    for (UINT32 i = 0u; i < rbCount; ++i) {
        const size_t off = static_cast<size_t>(rbOffset) + static_cast<size_t>(i) * stride;
        UINT32 inputType = 0u;
        UINT32 bindPoint = 0u;
        UINT32 bindCount = 0u;
        if (!compute_detail::ReadPod(rdef, off + 4u, inputType) ||
            !compute_detail::ReadPod(rdef, off + 20u, bindPoint) ||
            !compute_detail::ReadPod(rdef, off + 24u, bindCount)) {
            return false;
        }
        UINT32 regSpace = 0u;
        if (isSm51 && !compute_detail::ReadPod(rdef, off + 32u, regSpace)) {
            return false;
        }

        UINT32 upper = bindPoint;
        if (isSm51 && (bindCount == 0u || bindCount == 0xFFFFFFFFu)) {
            upper = 0xFFFFFFFFu;
        } else if (bindCount > 1u) {
            if (bindPoint > 0xFFFFFFFEu - (bindCount - 1u)) {
                return false;
            }
            upper = bindPoint + bindCount - 1u;
        }

        D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        bool requiresTable = (upper != bindPoint);
        switch (inputType) {
        case 0u: // D3D_SIT_CBUFFER
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
            break;
        case 1u: // D3D_SIT_TBUFFER
        case 2u: // D3D_SIT_TEXTURE
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            requiresTable = true;
            break;
        case 5u:  // D3D_SIT_STRUCTURED
        case 7u:  // D3D_SIT_BYTEADDRESS
        case 12u: // D3D_SIT_RTACCELERATIONSTRUCTURE
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            break;
        case 3u: // D3D_SIT_SAMPLER
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            break;
        case 4u:  // D3D_SIT_UAV_RWTYPED
        case 9u:  // D3D_SIT_UAV_APPEND_STRUCTURED
        case 10u: // D3D_SIT_UAV_CONSUME_STRUCTURED
        case 11u: // D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            requiresTable = true;
            break;
        case 6u: // D3D_SIT_UAV_RWSTRUCTURED
        case 8u: // D3D_SIT_UAV_RWBYTEADDRESS
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            break;
        default:
            return false;
        }
        if (!outRanges.push_back(RequiredShaderRange{rangeType, regSpace, bindPoint, upper, requiresTable})) {
            return false;
        }
    }
    return true;
}

} // namespace

namespace compute_detail {

// MatchEmbeddedTable checked this declaration against PRIV, including
// argument widths and the register even if PSV removed all its reads.
static bool RenamedConstants(const NativeRootLayout& layout, const ProvidedRootBinding& arg) noexcept
{
    if (!arg.constantCount || arg.space || arg.baseReg==UINT_MAX) return false;
    for (size_t at=0;at<layout.declarations.size();at+=20) {
        std::array<UINT,5> entry{};
        if (!ReadPod(layout.declarations,at,entry)) return false;
        if (entry[0]==0 && (entry[4]>>8)==arg.slot)
            return entry[3]!=arg.baseReg && entry[2]==arg.constantCount;
    }
    return false;
}

// A compact creation root may expose only the output of a mixed
// input/output table. Never substitute a similarly typed descriptor:
// the shader still uses the complete table at its original SGPR and
// ordinals. A single write target has a unique projection. Multiple
// writes need a bounded UAV interval or an independent typed-store proof.
// Emitter::Run requires the actual store and use of every view. Close
// validates the full leased span and each physical view at its ordinal.
static bool ProvesOutputProjection(const NativeRootLayout& layout,
    std::span<const ProvidedRootBinding> bindings, std::span<const NativeTableRange> ranges,
    bool hasStaticSamplers, UINT srvCount, bool* requireTypedStores) noexcept
{
    const ProvidedRootBinding* output=nullptr;
    const ProvidedRootBinding* constants=nullptr;
    for (const auto& b:bindings) {
        if (!b.isDescriptorTable) {
            if (b.rangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) continue;
            // The compact PRIV constant format always names space zero.
            if (b.slot>=layout.count || b.space || !b.constantCount ||
                b.constantCount!=layout.params[b.slot].constantCount) return false;
            constants=&b;
            continue;
        }
        if (output || b.rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_UAV ||
            b.numDescriptors!=1 || b.tableOffset || b.slot>=layout.count) return false;
        output=&b;
    }
    if (!output) return false;
    const auto count=layout.params[output->slot].descriptors;
    std::bitset<ImageProgram::maxViews> seen;
    if (count>seen.size()) return false;
    UINT writes=0;
    bool input=false, tail=false, readsConstants=false;
    for (const auto& v:ranges) {
        if (v.rootConstant!=UINT_MAX) {
            readsConstants|=constants && v.slot==constants->slot;
            continue;
        }
        if (v.slot!=output->slot || v.space!=output->space || v.ordinal>=seen.size() ||
            seen[v.ordinal]) return false;
        seen.set(v.ordinal);
        if (v.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
            if (!v.ordinal) return false;
            ++writes;
        } else if (v.type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV) input=true;
        else if (v.type==D3D12_DESCRIPTOR_RANGE_TYPE_CBV) tail|=v.ordinal+1==count;
        else return false;
    }
    if (!writes) return false;
    if (writes==1) return !hasStaticSamplers && seen.count()==count;
    // PRIV runs are ordered SRV, UAV, CBV. With both boundaries actually
    // consumed the entire write interval is inside a proven table span.
    // Do not guess which output the public register might refer to. Keep
    // all physical ordinals and reject a partially reflected interval.
    // The separate constants argument must independently attest a rename
    // even when dead-code elimination removed its PSV record.
    if (!input || layout.count!=2 || !constants || !RenamedConstants(layout,*constants))
        return false;
    if (!tail) {
        // With no CBV boundary, accept only a fully reflected typed
        // SRV prefix and UAV suffix, independently renamed constants and
        // no surviving public output name. Never select a "best" UAV.
        // As in LARP's loaded descriptor path, the scalar load fixes the
        // original slot and offset. Run must prove each FORMAT store.
        if (!requireTypedStores || !readsConstants || hasStaticSamplers ||
            seen.count()!=count || srvCount+writes!=count || output->baseReg==UINT_MAX)
            return false;
        for (const auto& v:ranges)
            if (v.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV && v.reflectedRegister==output->baseReg)
                return false;
        *requireTypedStores=true;
        return true;
    }
    // PSV lists used resources only. A hole is safe solely inside the
    // independently decoded PRIV SRV prefix with a reflected constants
    // block. Keep every UAV and CBV, including the first write, mandatory.
    // The omitted SRV never becomes a view: ScalarLoad still requires an
    // exact used-resource entry for its original slot and byte offset.
    if (seen.count()!=count) {
        if (!readsConstants || hasStaticSamplers || srvCount>=count) return false;
        for (UINT i=srvCount;i<count;++i) if (!seen.test(i)) return false;
    }
    return true;
}

// The public table can retain a prefix in physical order while both
// register namespaces are renamed. This needs two independent arguments:
// a reflected constants block and a table with a UAV at the same offset.
// An extra shader suffix must consist entirely of reflected outputs.
// Conversely, a wider registered UAV table can leave trailing descriptors
// unused. The extra slots must not introduce aliases or another class.
// No sampler, second table or unreflected ordinal can supply the proof.
static bool ProvesRenamedPrefix(const NativeRootLayout& layout,
    std::span<const ProvidedRootBinding> bindings, std::span<const NativeTableRange> ranges) noexcept
{
    if (layout.count!=2) return false;
    const UINT slot=layout.params[0].descriptors ? 0u : 1u;
    const UINT count=layout.params[slot].descriptors;
    if (!count || !layout.params[1-slot].constantCount || ranges.size()!=count+1u) return false;
    // HasPhysicalRemap already checked physical density and range ends.
    // For a wider public table require a single UAV namespace with unique
    // names, including the unused suffix. It cannot anchor a relocation.
    const bool wider=std::any_of(bindings.begin(),bindings.end(),[&](const auto& b) {
        return b.slot==slot && b.tableOffset+b.numDescriptors>count;
    });
    if (wider) {
        for (size_t i=0;i<bindings.size();++i) {
            const auto& b=bindings[i];
            if (b.slot!=slot) continue;
            if (b.rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_UAV) return false;
            for (const auto& prev:bindings.first(i))
                if (prev.slot==slot && b.baseReg<prev.baseReg+prev.numDescriptors &&
                    prev.baseReg<b.baseReg+b.numDescriptors) return false;
        }
    }
    bool constant=false, output=false;
    std::bitset<ImageProgram::maxViews> seen;
    for (const auto& v:ranges) {
        if (v.rootConstant!=UINT_MAX) {
            if (constant || v.slot!=1-slot || v.space) return false;
            const auto arg=std::find_if(bindings.begin(),bindings.end(),
                [&](const auto& b){return b.slot==v.slot;});
            if (arg==bindings.end() || arg->space || arg->constantCount!=v.constantCount ||
                arg->baseReg==UINT_MAX || arg->baseReg==v.rootConstant) return false;
            constant=true;
            continue;
        }
        if (v.slot!=slot || v.ordinal>=count || seen.test(v.ordinal) ||
            (v.type!=D3D12_DESCRIPTOR_RANGE_TYPE_UAV && v.type!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV))
            return false;
        seen.set(v.ordinal);
        bool assigned=false;
        for (const auto& b:bindings) {
            if (b.slot!=slot) continue;
            if (b.space!=v.space) return false;
            if (v.ordinal<b.tableOffset || v.ordinal-b.tableOffset>=b.numDescriptors) continue;
            if (assigned || b.rangeType!=v.type ||
                b.baseReg+(v.ordinal-b.tableOffset)==v.reflectedRegister) return false;
            assigned=true;
            output|=v.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        }
        if (!assigned && v.type!=D3D12_DESCRIPTOR_RANGE_TYPE_UAV) return false;
    }
    // HasPhysicalRemap checked the registered prefix for holes and overlaps.
    return constant && output && seen.count()==count;
}

enum class EmbeddedMatch { Remap, ExactHeap, SamplerShift, ProjectedTables, CollapsedTable, RebasedTable, Dictionary };

// As in LARP user(), a table pointer occupies a specific root slot.
// A public register namespace cannot change a byte offset in that table.
// Only a single table can be rebased here: no second pointer or second
// space can provide another candidate for the same physical argument.
static bool ProvesRebasedTable(const NativeRootLayout& layout, NativeRootInfo& native,
    std::span<const ProvidedRootBinding> bindings, std::span<const NativeTableRange> ranges,
    std::span<const UINT> tableKeys, UINT samplerCount) noexcept
{
    if (layout.count>2 || tableKeys.empty()) return false;
    const UINT slot=layout.params[0].descriptors ? 0u : 1u;
    const UINT space=(tableKeys.front()>>2)&3;
    UINT registeredSpace=UINT_MAX, width=0, classes=0;
    bool constants=false;
    for (size_t i=0;i<bindings.size();++i) {
        const auto& b=bindings[i];
        if (b.rangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
            if (b.isDescriptorTable || samplerCount) return false;
            continue;
        }
        if (b.slot!=slot) {
            if (constants || !RenamedConstants(layout,b)) return false;
            constants=true;
            continue;
        }
        if (registeredSpace==UINT_MAX) registeredSpace=b.space;
        if (b.space!=registeredSpace || b.space==space || b.space>=4 || !b.isDescriptorTable) return false;
        for (const auto& other:bindings.first(i))
            if (other.slot==slot && other.rangeType==b.rangeType &&
                b.baseReg<other.baseReg+other.numDescriptors && other.baseReg<b.baseReg+b.numDescriptors)
                return false;
        width+=b.numDescriptors;
        classes|=1u<<b.rangeType;
    }
    if (!width || constants!=(layout.count==2)) return false;
    // The full PRIV run order and every FSSM register were checked before
    // this point, including all unused declarations. PSV cannot choose a
    // different space or class for any ordinal.
    UINT physical=0, writes=0, shifted=0;
    for (UINT key:tableKeys) physical|=1u<<(key&3);
    std::bitset<NativeRootLayout::maxDescriptors> used;
    for (const auto& v:ranges) {
        if (v.slot!=slot) {
            if (!constants || v.rootConstant==UINT_MAX) return false;
            continue;
        }
        if (v.ordinal>=tableKeys.size() || used[v.ordinal]) return false;
        used.set(v.ordinal);
        if (v.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV) ++writes;
        if (v.type!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV) continue;
        for (const auto& b:bindings)
            if (b.slot==slot && b.rangeType==v.type && v.reflectedRegister>=b.baseReg &&
                v.reflectedRegister-b.baseReg<b.numDescriptors &&
                b.tableOffset+(v.reflectedRegister-b.baseReg)!=v.ordinal) ++shifted;
    }
    if (!writes || used.count()+UINT(constants)!=ranges.size()) return false;
    constexpr UINT srv=1u<<D3D12_DESCRIPTOR_RANGE_TYPE_SRV, uav=1u<<D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    constexpr UINT all=srv|uav|(1u<<D3D12_DESCRIPTOR_RANGE_TYPE_CBV);
    if (!layout.heapFlags) {
        // A sparse physical table can be represented by one public name
        // per run. Require all three run boundaries in both signatures,
        // with no accessed ordinal overlapping the public prefix.
        if (samplerCount || !native.samplers.empty() || physical!=all || writes!=1 ||
            width>=tableKeys.size()) return false;
        for (UINT i=0;i<width;++i) if (used[i]) return false;
        if (constants) {
            // An output-only projection also needs an independently
            // renamed and reflected constant block. The last UAV is
            // pinned by the following CBV run, even when it is unused.
            if (classes!=uav || width!=1 || used.count()!=1) return false;
            for (size_t i=1;i<tableKeys.size();++i)
                if (used[i-1] && (tableKeys[i]&3)==D3D12_DESCRIPTOR_RANGE_TYPE_CBV) return true;
            return false;
        }
        if (width!=3 || classes!=all) return false;
        for (const auto& b:bindings)
            if (b.slot==slot && b.tableOffset!=UINT(b.rangeType)) return false;
        return true;
    }
    // A wider public SRV-only table needs two distinct moved SRV names
    // plus a renamed constants block. All physical views must be used.
    // The host sampler comes from PRIV and still has to match the inline
    // descriptor at its actual MIMG use.
    if (!constants || classes!=srv || physical!=(srv|uav) || shifted<2 ||
        width<=tableKeys.size() || used.count()!=tableKeys.size() ||
        native.compact.empty() || !native.missingSamplers || !samplerCount) return false;
    for (const auto& s:native.compact) if (s.space!=space) return false;
    native.requireCompact=true;
    return true;
}

// A creation root can reserve the entire output table as UAVs even when
// its physical argument starts with SRVs. Never turn the public UAV into
// an SRV. The SMEM offset selects the FSSM entry, and MatchesNativeViews
// checks the live descriptor at that same ordinal before submission.
// This proof requires the entire PRIV/FSSM/PSV dictionary, including
// a renamed constants argument or an independent ordered sampler map.
static bool ProvesMixedOutputSlots(const NativeRootLayout& layout, NativeRootInfo& native,
    std::span<const ProvidedRootBinding> bindings, std::span<const NativeTableRange> ranges,
    std::span<const uint8_t> records, std::span<const UINT> tableKeys) noexcept
{
    if (layout.count>2 || !layout.count) return false;
    const UINT slot=layout.params[0].descriptors ? 0u : 1u;
    if (slot>=layout.count) return false;
    const UINT count=layout.params[slot].descriptors;
    if (count<2 || count!=tableKeys.size()) return false;
    const ProvidedRootBinding* constants=nullptr;
    UINT width=0, sampler=0;
    for (size_t i=0;i<bindings.size();++i) {
        const auto& b=bindings[i];
        if (b.rangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
            if (b.isDescriptorTable || b.baseReg>=64 || b.space>=4 || sampler*9>=records.size() ||
                records[9*sampler+8]!=b.space*64+b.baseReg) return false;
            ++sampler;
        } else if (b.slot==slot) {
            if (!b.isDescriptorTable || b.rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_UAV) return false;
            // HasPhysicalRemap proved a dense set of bounded offsets.
            for (const auto& other:bindings.first(i))
                if (other.slot==slot && (other.space!=b.space ||
                    (other.baseReg<b.baseReg+b.numDescriptors &&
                     b.baseReg<other.baseReg+other.numDescriptors))) return false;
            width+=b.numDescriptors;
        } else {
            if (constants || !RenamedConstants(layout,b)) return false;
            constants=&b;
        }
    }
    if (width!=count) return false;
    bool input=false, output=false, reflectedConstants=false;
    UINT extent=0, accessed=0;
    for (const auto& v:ranges) {
        if (v.slot!=slot) {
            if (!constants || v.slot!=constants->slot || v.rootConstant==UINT_MAX ||
                v.space || reflectedConstants || v.constantCount!=constants->constantCount) return false;
            reflectedConstants=true;
            continue;
        }
        if (v.type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV) input=true;
        else if (v.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV) output=true;
        else return false;
        extent=(std::max)(extent,v.ordinal+1);
        ++accessed;
    }
    // With an independently matched compact sampler, PSV can elide the
    // final unused outputs and the constant block. Validate those names
    // against both roots too. Never substitute a hole or an unseen input.
    if (!input || !output || extent!=accessed) return false;
    for (UINT i=0;i<count;++i) {
        const auto key=tableKeys[i];
        if ((key&3)!=D3D12_DESCRIPTOR_RANGE_TYPE_UAV) {
            if (i>=extent) return false;
            continue;
        }
        const UINT reg=key>>4;
        for (const auto& b:bindings)
            if (b.slot==slot && reg>=b.baseReg && reg-b.baseReg<b.numDescriptors) return false;
    }
    if (native.samplers.empty()) return extent==count && bool(constants)==reflectedConstants &&
        sampler*9==records.size() && (constants || (sampler && layout.heapFlags));
    // No registered state can stand in for a missing sampler. Require
    // exact compact states and let SelectSampler check each MIMG use.
    if (!constants || sampler || native.compact.empty()) return false;
    native.requireCompact=true;
    return true;
}

// PSV omits unused entries. FSSM carries their register and ordinal but
// lacks type and space. Decode PRIV for a full physical comparison.
static bool MatchEmbeddedTable(const NativeRootLayout& layout,
    std::span<const ProvidedRootBinding> bindings, std::span<const NativeTableRange> ranges,
    EmbeddedMatch match, std::span<const uint8_t>* samplerRecords=nullptr,
    NativeRootInfo* native=nullptr, GraphicsRootDictionary* graphics=nullptr) noexcept
{
    std::span<const uint8_t> priv;
    if (!translated_shader_cache::detail::FindDxbcChunk(layout.container,"PRIV",priv,true) ||
        priv.size()<8 || priv.size()%4 || priv[0]!=0xdc || priv[1]!=0xe2 ||
        priv[2]!=layout.count || (priv[3] && (!graphics ||
            priv[3]!=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT)) ||
        (UINT(priv[4])<<8)!=layout.heapFlags) return false;
    // A pixel stage may be linked to a mesh producer. Preserve exactly
    // the root's IA bit and distinguish root descriptors from tables.
    if (graphics) graphics->flags=layout.heapFlags|priv[3];

    // A partial dictionary cannot prove that a name has a unique owner.
    constexpr size_t capacity=NativeRootLayout::maxDescriptors;
    std::array<UINT,capacity> keys{}, regs{};
    std::span<const UINT> tableKeys;
    size_t pos=8, total=0;
    UINT tables=0, constants=0, srvs=0, tableSrvs=0;
    const bool projected=match==EmbeddedMatch::ProjectedTables;
    if (projected && (layout.count<2 || priv[7])) return false;
    std::bitset<4> spaces;
    UINT shifted=0;
    for (UINT slot=0;slot<layout.count;++slot) {
        const auto& param=layout.params[slot];
        if (projected && !param.descriptors) return false;
        const UINT count=param.descriptors ? param.descriptors : 1u;
        if (count>capacity-total) return false;
        // CompleteRootLayout already proved the ordinal set is dense and
        // unique and each declaration occupies the right user SGPRs.
        for (size_t at=0;at<layout.declarations.size();at+=20) {
            std::array<UINT,5> entry{};
            if (!ReadPod(layout.declarations,at,entry)) return false;
            if (entry[0]>3 || (entry[4]>>8)!=slot) continue;
            if (entry[1]/8>=count) return false;
            regs[entry[1]/8]=entry[3];
        }
        UINT ordinal=0;
        bool sharedClass=false;
        const auto accept=[&](UINT type,UINT space,UINT reg) {
            if (ordinal>=count || regs[ordinal]!=reg) return false;
            if (graphics) {
                if (total>=graphics->keys.size() || type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) return false;
                graphics->keys[total]={slot,param.firstUser,space,reg,param.constantCount,
                                       static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(type),param.rootSrv};
            }
            keys[total++]=(reg<<4)|(space<<2)|type;
            for (const auto& view:ranges) {
                if (view.slot!=slot || (param.descriptors && view.ordinal!=ordinal)) continue;
                if (UINT(view.type)!=type || view.space!=space || view.reflectedRegister!=reg) return false;
            }
            if (match==EmbeddedMatch::ExactHeap) {
                // Without a static output anchor, require identical public
                // and physical names, including every unused table slot.
                bool found=false;
                for (const auto& b:bindings) {
                    if (b.slot!=slot || UINT(b.rangeType)!=type || b.space!=space ||
                        reg<b.baseReg || reg-b.baseReg>=b.numDescriptors) continue;
                    if (found || b.isDescriptorTable!=bool(param.descriptors) ||
                        b.constantCount!=param.constantCount ||
                        (b.isDescriptorTable && (b.tableOffset>=count ||
                         b.tableOffset+(reg-b.baseReg)!=ordinal))) return false;
                    found=true;
                }
                if (!found) return false;
            } else if (param.descriptors) {
                bool named=false;
                for (const auto& b:bindings) {
                    if (UINT(b.rangeType)!=type || b.space!=space) continue;
                    sharedClass|=b.slot==slot && b.isDescriptorTable;
                    if (reg<b.baseReg || reg-b.baseReg>=b.numDescriptors) continue;
                    if (named) return false;
                    named=true;
                    if (b.slot==slot && b.isDescriptorTable && b.tableOffset+reg-b.baseReg!=ordinal)
                        ++shifted;
                }
            }
            ++ordinal;
            return true;
        };
        uint16_t header=0;
        if (!ReadPod(priv,pos,header)) return false;
        pos+=2;
        if (param.constantCount) {
            if ((header&3)!=1 || ((header>>2)&31u)!=param.constantCount ||
                !accept(D3D12_DESCRIPTOR_RANGE_TYPE_CBV,0,header>>7)) return false;
            constants+=param.constantCount;
        } else if (param.rootSrv) {
            if ((header&15)!=2 || !accept(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,(header>>4)&3,header>>6))
                return false;
            ++srvs;
        } else {
            if ((header&3)!=0 || (UINT(header)>>4)!=count) return false;
            ++tables;
            const UINT space=(header>>2)&3;
            if (projected) {
                // A slot and a space must identify the same unique table
                // in both signatures. HasPhysicalRemap already verified
                // dense physical offsets and bounded register ranges.
                if (spaces[space]) return false;
                spaces.set(space);
                for (size_t i=0;i<bindings.size();++i) {
                    const auto& b=bindings[i];
                    if (b.slot!=slot) continue;
                    if (b.space!=space) return false;
                    for (const auto& other:bindings.first(i))
                        if (other.slot==slot && other.rangeType==b.rangeType &&
                            b.baseReg<other.baseReg+other.numDescriptors &&
                            other.baseReg<b.baseReg+b.numDescriptors) return false;
                }
            }
            // Each nonempty run carries a count and an MSB-first packed
            // register vector. Empty classes consume a single zero byte.
            for (UINT type=0;type<4;++type) {
                if (pos>=priv.size()) return false;
                if (!priv[pos]) {++pos; continue;}
                uint16_t run=0;
                if (!ReadPod(priv,pos,run)) return false;
                pos+=2;
                const UINT n=run>>4, bits=3+(run&15), bytes=(n*bits+7)/8;
                if (!n || n>count-ordinal || bytes>priv.size()-pos) return false;
                if (type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV) tableSrvs=n;
                UINT cursor=0;
                for (UINT i=0;i<n;++i) {
                    UINT reg=0;
                    for (UINT bit=0;bit<bits;++bit,++cursor)
                        reg=(reg<<1)|((priv[pos+cursor/8]>>(7-cursor%8))&1);
                    if (!accept(type,space,reg)) return false;
                }
                pos+=bytes;
            }
            if (ordinal!=count || (projected && !sharedClass)) return false;
            tableKeys={keys.data()+total-count,count};
        }
    }
    bool mixed=false;
    if (projected) {
        // Without a static output or an accessed class in one table,
        // a lone coincident register cannot prove the permutation. Both
        // shifted keys must be unique in the full physical dictionary.
        if (shifted<2) return false;
    } else if (match==EmbeddedMatch::RebasedTable) {
        if (!native || tables!=1 || srvs ||
            !ProvesRebasedTable(layout,*native,bindings,ranges,tableKeys,priv[7])) return false;
    } else if (match==EmbeddedMatch::CollapsedTable) {
        // A registered table can collapse each physical run to one
        // public name. Require one table, complete reflection and an
        // order-preserving bijection of (space, class) runs. No name
        // can survive at a different offset or belong to another run.
        if (layout.count!=1 || tables!=1 || layout.heapFlags || ranges.size()!=total) return false;
        UINT next=0, previous=UINT_MAX;
        for (UINT key:tableKeys) {
            const UINT type=key&3, space=(key>>2)&3, reg=key>>4;
            if (type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) return false;
            if (type!=previous) ++next;
            previous=type;
            bool found=false;
            for (const auto& b:bindings) {
                if (b.rangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) continue;
                if (!b.isDescriptorTable || b.slot || b.space!=space || b.numDescriptors!=1)
                    return false;
                if (UINT(b.rangeType)!=type) continue;
                if (found || b.baseReg==reg || b.tableOffset!=next-1)
                    return false;
                found=true;
            }
            if (!found) return false;
        }
        if (next<2 || next>=total || std::count_if(bindings.begin(),bindings.end(),
            [](const auto& b){return b.isDescriptorTable;})!=next) return false;
    } else if (match==EmbeddedMatch::ExactHeap) {
        UINT64 declared=0;
        for (const auto& b:bindings)
            if (b.rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) declared+=b.numDescriptors;
        if (declared!=total) return false;
    } else if (match!=EmbeddedMatch::Dictionary && !shifted && !(tables==1 && constants && !srvs &&
        ((!layout.heapFlags && (!priv[7] || match==EmbeddedMatch::Remap) &&
          ProvesOutputProjection(layout,bindings,ranges,priv[7]!=0,tableSrvs,
              native ? native->requireTypedStores : nullptr)) ||
         (match==EmbeddedMatch::Remap && ProvesRenamedPrefix(layout,bindings,ranges))))) {
        if (!native || tables!=1 || srvs) return false;
        mixed=true;
    }
    if (tables!=(priv[5]&7u) || constants!=(UINT(priv[5])>>3) || srvs!=priv[6] ||
        9ull*priv[7]>priv.size()-pos) return false;
    // Static sampler state is separately checked by ResolveCompactSamplers.
    // Here the suffix must agree with all declared ordinals and registers.
    std::bitset<256> seen;
    for (size_t at=0;at<layout.declarations.size();at+=20) {
        std::array<UINT,5> entry{};
        if (!ReadPod(layout.declarations,at,entry)) return false;
        if (entry[0]!=4) continue;
        const UINT ordinal=entry[4]>>8;
        if (ordinal>=priv[7]) return false;
        const auto name=priv[pos+ordinal*9+8];
        if (seen[name] || (name&63u)!=entry[3]) return false;
        seen.set(name);
    }
    const auto records=priv.subspan(pos,9ull*priv[7]);
    pos+=records.size();
    if (seen.count()!=priv[7] || priv.size()-pos>=4) return false;
    for (;pos<priv.size();++pos) if (priv[pos]) return false;
    // Consume the physical key order before sorting for uniqueness.
    if (mixed && !ProvesMixedOutputSlots(layout,*native,bindings,ranges,records,tableKeys)) return false;
    std::sort(keys.begin(),keys.begin()+total);
    if (std::adjacent_find(keys.begin(),keys.begin()+total)!=keys.begin()+total) return false;
    if (samplerRecords) *samplerRecords=records;
    return true;
}

bool HasEmbeddedImageDictionary(const NativeRootLayout& layout, std::span<const NativeTableRange> ranges) noexcept
{
    return layout.count && MatchEmbeddedTable(layout,{},ranges,EmbeddedMatch::Dictionary);
}

bool ReadGraphicsDictionary(const NativeRootLayout& layout, std::span<const NativeTableRange> ranges,
                            GraphicsRootDictionary& dictionary)
{
    if (!layout.count || layout.count>layout.params.size()) return false;
    size_t count=0;
    for (UINT i=0;i<layout.count;++i) count+=(std::max)(1u,layout.params[i].descriptors);
    if (count>NativeRootLayout::maxDescriptors) return false;
    for (const auto& range:ranges) {
        if (range.slot>=layout.count) return false;
        const auto& param=layout.params[range.slot];
        if (range.rootSrv!=param.rootSrv || range.constantCount!=param.constantCount ||
            (param.descriptors ? range.ordinal>=param.descriptors : range.ordinal!=UINT_MAX))
            return false;
    }
    GraphicsRootDictionary result;
    result.keys.resize(count);
    std::span<const uint8_t> samplers;
    if (!MatchEmbeddedTable(layout,{},ranges,EmbeddedMatch::Dictionary,&samplers,nullptr,&result)) return false;
    result.samplerRecords.assign(samplers.begin(),samplers.end());
    dictionary=std::move(result);
    return true;
}

// The original and reduced binding sets must each pass HasComputeTableRanges.
// This additional check proves every physical declaration, including unused
// entries omitted by the second pass. It never establishes a public remap.
bool HasCompleteImageDictionary(std::span<const uint8_t> root, const NativeRootLayout& layout,
                                std::span<const NativeTableRange> ranges,
                                std::span<const NativeStaticSampler> measured,
                                std::span<const NativeStaticSampler> compact) noexcept
{
    if (measured.size()!=compact.size() || measured.size()>ImageProgram::maxViews ||
        !HasEmbeddedImageDictionary(layout,ranges)) return false;
    if (std::all_of(measured.begin(),measured.end(),[](const auto& s){return s.referenced;}))
        return true;

    // An unused sampler cannot prove its state via MIMG. Require the same
    // name and complete state in the creation root and the embedded root.
    // Neither an inline-only declaration nor a renamed state can stand in.
    std::array<NativeStaticSampler,ImageProgram::maxViews> named{};
    std::copy(compact.begin(),compact.end(),named.begin());
    NativeRootInfo native{{named.data(),compact.size()},compact};
    SmallBuf<ProvidedRootBinding,128> provided;
    UINT flags=0;
    if (!ParseComputeRootSigProvided(root,provided,flags,&native) || native.missingSamplers)
        return false;
    for (size_t i=0;i<measured.size();++i) {
        const auto& s=measured[i];
        if (s.referenced) continue;
        if (s.inlineState || s.reg!=named[i].reg || s.space!=named[i].space ||
            !SameSamplerState(s.spec,named[i].spec) || !SameSamplerState(s.spec,compact[i].spec))
            return false;
    }
    return true;
}

// A smaller dictionary must select exactly the same inline descriptors
// and host states in first-use order, even for aliased gather footprints.
bool SameImageSamplers(const ImageProgram& measured, const ImageProgram& live) noexcept
{
    return measured.samplerWords==live.samplerWords &&
        std::equal(measured.samplers.begin(),measured.samplers.end(),
                   live.samplers.begin(),live.samplers.end(),SameSamplerState);
}

static bool HasResourceHeapFeature(const NativeRootLayout& layout) noexcept
{
    std::span<const uint8_t> sfi;
    UINT64 features=0;
    return translated_shader_cache::detail::FindDxbcChunk(layout.container,"SFI0",sfi,true) &&
           sfi.size()==sizeof(features) && ReadPod(sfi,0,features) && (features&kSfiResourceHeapIndexing);
}

static bool ReorderedStaticSamplers(const NativeRootLayout&, const NativeRootInfo&,
    std::span<const ProvidedRootBinding>, std::span<const NativeTableRange>, EmbeddedMatch) noexcept;

// As in LARP user(), the word at each slot is either a table pointer or
// part of a constant block. A shifted (type, space, register) in the same
// table independently demonstrates that the public names have moved.
// A different constant or sampler alone is never evidence for this path.
static bool HasPhysicalRemap(const NativeRootLayout& layout, NativeRootInfo& native, UINT flags,
    std::span<const ProvidedRootBinding> bindings, std::span<const NativeTableRange> ranges,
    bool heapOnly=false) noexcept
{
    constexpr UINT heapFlags=UINT(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) |
                             UINT(D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);
    if (!layout.count || layout.count!=native.parameters || (flags&heapFlags)!=layout.heapFlags) return false;
    // FSSM does not carry the reflection space. Equal register numbers
    // in different spaces cannot establish an independent correspondence.
    for (size_t i=0;i<ranges.size();++i)
        for (const auto& other:ranges.first(i))
            if (other.type==ranges[i].type && other.reflectedRegister==ranges[i].reflectedRegister)
                return false;
    if (native.missingSamplers)
        for (size_t i=0;i<native.samplers.size();++i)
            for (const auto& other:native.samplers.first(i))
                if (other.reg==native.samplers[i].reg) return false;
    bool projected=heapOnly, rebased=false;
    bool shifted=false;
    for (UINT slot=0;slot<layout.count;++slot) {
        const auto& param=layout.params[slot];
        std::bitset<NativeRootLayout::maxDescriptors> offsets;
        UINT extent=0;
        for (const auto& b:bindings) {
            if (b.slot!=slot) continue;
            if (param.rootSrv) {
                if (b.isDescriptorTable || b.rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV || extent)
                    return false;
                extent=1;
                continue;
            }
            if (param.constantCount) {
                if (b.constantCount!=param.constantCount || extent) return false;
                extent=1;
                continue;
            }
            if (!b.isDescriptorTable || b.rangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ||
                b.tableOffset+b.numDescriptors>offsets.size() || b.numDescriptors>UINT_MAX-b.baseReg)
                return false;
            const auto end=static_cast<UINT>(b.tableOffset+b.numDescriptors);
            for (UINT i=static_cast<UINT>(b.tableOffset);i<end;++i) {
                if (offsets.test(i)) return false;
                offsets.set(i);
            }
            extent=(std::max)(extent,end);
        }
        if (!extent) return false;
        if (param.constantCount || param.rootSrv) continue;
        if (offsets.count()!=extent) return false;

        // A compact root can omit an entire view class. Each accessed
        // table must still share a resource class and cover the reflected
        // spaces. The recorder checks the actual leased views by ordinal.
        bool accessed=false, sharedClass=false;
        for (const auto& v:ranges) {
            if (v.slot!=slot) continue;
            if (v.directRegister!=UINT_MAX || v.ordinal>=param.descriptors) return false;
            accessed=true;
            bool space=false, named=false;
            for (const auto& b:bindings) {
                if (b.space!=v.space) continue;
                space|=b.slot==slot;
                if (b.rangeType!=v.type) continue;
                sharedClass|=b.slot==slot;
                if (v.reflectedRegister<b.baseReg || v.reflectedRegister-b.baseReg>=b.numDescriptors) continue;
                if (named) return false;
                named=true;
                if (b.slot==slot) shifted|=v.ordinal!=b.tableOffset+(v.reflectedRegister-b.baseReg);
            }
            if (!space) rebased=true;
        }
        if (accessed && !sharedClass) projected=true;
    }
    if (rebased) {
        if (heapOnly || flags!=layout.heapFlags || (flags &&
            (flags!=D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ||
             !HasResourceHeapFeature(layout)))) return false;
        return MatchEmbeddedTable(layout,bindings,ranges,EmbeddedMatch::RebasedTable,nullptr,&native);
    }
    if (projected) {
        // The registered root may project a class out of the accessed
        // subset. Prove the slot using the complete PRIV/FSSM dictionary,
        // including unused entries. The shader continues to use the
        // physical table and the recorder checks the actual live views.
        if (flags!=D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED ||
            !native.samplers.empty() || (!heapOnly && !HasResourceHeapFeature(layout)) ||
            std::any_of(bindings.begin(),bindings.end(),
                [](const auto& b){return !b.isDescriptorTable;})) return false;
        return MatchEmbeddedTable(layout,bindings,ranges,EmbeddedMatch::ProjectedTables);
    }
    if (shifted || MatchEmbeddedTable(layout,bindings,ranges,
        native.samplers.empty() ? EmbeddedMatch::Remap : EmbeddedMatch::SamplerShift,nullptr,&native))
        return true;
    if (native.compact.empty() || native.missingSamplers || native.supported.count()==native.samplers.size())
        return false;
    native.requireCompact=ReorderedStaticSamplers(layout,native,bindings,ranges,EmbeddedMatch::CollapsedTable);
    return native.requireCompact;
}

// A creation root can re-enumerate static samplers and drop a physical
// state altogether. A changed descriptor alone is never evidence of this.
static bool ReorderedStaticSamplers(const NativeRootLayout& layout, const NativeRootInfo& native,
    std::span<const ProvidedRootBinding> bindings, std::span<const NativeTableRange> ranges,
    EmbeddedMatch match) noexcept
{
    std::span<const uint8_t> records;
    if (native.extendedSamplers ||
        !MatchEmbeddedTable(layout,bindings,ranges,match,&records)) return false;
    // PRIV encodes a 2-bit space and 6-bit register. Use one-based ranks
    // to distinguish absent keys from the first record in either root.
    std::array<UINT,256> original{}, registered{};
    for (size_t i=0;i<records.size();i+=9) original[records[i+8]]=UINT(i/9)+1;
    std::array<UINT,128> keys{};
    UINT rank=0;
    for (const auto& b:bindings) {
        if (b.rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) continue;
        if (b.isDescriptorTable || b.space>=4 || b.baseReg>=64) return false;
        auto& ordinal=registered[b.space*64+b.baseReg];
        if (ordinal || rank>=keys.size()) return false;
        keys[rank]=b.space*64+b.baseReg;
        ordinal=++rank;
    }
    if (rank!=native.states.size()) return false;
    // The compact bindings and the physical tail must describe the
    // same dictionary before any ordinal comparison is meaningful.
    for (const auto& s:native.compact) {
        if (s.space>=4 || s.reg>=64) return false;
        const UINT key=s.space*64+s.reg;
        translated_shader_cache::StaticSamplerSpec spec{};
        if (!original[key] || !registered[key] ||
            !ReadCompactSampler(records.data()+9*(original[key]-1),spec) ||
            !SameSamplerState(spec,s.spec)) return false;
    }
    const auto same=[&](size_t index,UINT dest) {
        const auto* rec=records.data()+index*9;
        translated_shader_cache::StaticSamplerSpec spec{};
        return (UINT(rec[8])>>6)==(keys[dest]>>6) && ReadCompactSampler(rec,spec) &&
            SameSamplerState(spec,native.states.data()[dest]);
    };
    const size_t count=records.size()/9;
    if (match==EmbeddedMatch::CollapsedTable) {
        // Without any shared table names, require every other physical
        // sampler (including unused declarations) to retain its full key,
        // exact state and relative order. The one displaced used name
        // must cross retained names in the same space.
        if (native.supported.count()+1!=native.compact.size() ||
            count<3 || rank<=count || ranges.empty()) return false;
        size_t index=0;
        while (index<native.compact.size() && native.supported[index]) ++index;
        if (index==native.compact.size()) return false;
        const auto& dropped=native.compact[index];
        if (dropped.space!=ranges.front().space) return false;
        const UINT key=dropped.space*64+dropped.reg;
        UINT last=0;
        bool reversed=false;
        for (size_t i=0;i<count;++i) {
            const UINT other=records[i*9+8];
            if (other==key) continue;
            if ((other>>6)!=dropped.space || registered[other]<=last ||
                !same(i,registered[other]-1)) return false;
            last=registered[other];
            reversed|=(original[other]<original[key])!=(last<registered[key]);
        }
        return reversed;
    }
    std::bitset<4> anchored;
    for (size_t i=0;i<native.compact.size();++i) {
        const auto& s=native.compact[i];
        if (SameSamplerState(s.spec,native.samplers[i].spec)) anchored.set(s.space);
    }
    for (size_t i=0;i<native.compact.size();++i) {
        if (native.supported[i]) continue;
        const auto& s=native.compact[i];
        const UINT base=s.space*64, key=base+s.reg;
        if (!anchored[s.space]) return false;
        bool reversed=false;
        for (UINT other=base;other<base+64;++other)
            if (original[other] && registered[other] &&
                (original[other]<original[key])!=(registered[other]<registered[key])) {
                reversed=true;
                break;
            }
        if (reversed) continue;
        // A smaller creation dictionary may reuse the dropped name
        // without reversing it. Its *entire* sequence of states must be
        // a unique subsequence of PRIV. Earliest and latest embeddings
        // coincide iff each registered ordinal has exactly one source.
        if (rank>=count) return false;
        std::array<size_t,128> earliest{};
        size_t cursor=0;
        for (UINT j=0;j<rank;++j) {
            while (cursor<count && !same(cursor,j)) ++cursor;
            if (cursor==count) return false;
            earliest[j]=cursor++;
        }
        cursor=count;
        for (UINT j=rank;j--;) {
            do { if (!cursor) return false; --cursor; } while (!same(cursor,j));
            if (cursor!=earliest[j]) return false;
        }
    }
    return true;
}

bool HasComputeTableRanges(std::span<const uint8_t> root,
    std::span<const NativeTableRange> ranges, std::span<NativeStaticSampler> samplers,
    const NativeRootLayout& layout, std::span<const NativeStaticSampler> compact,
    bool* requireTypedStores) noexcept
{
    SmallBuf<ProvidedRootBinding, 128> provided;
    if (!compact.empty() && compact.size()!=samplers.size()) return false;
    NativeRootInfo native{samplers,compact};
    UINT flags = 0;
    if (ranges.empty() || ranges.size()>ImageProgram::maxViews ||
        !ParseComputeRootSigProvided(root, provided, flags, &native)) return false;
    if (!flags) native.requireTypedStores=requireTypedStores;
    const std::span<const ProvidedRootBinding> bindings{provided.data(),provided.size()};
    std::array<UINT,64> viewCounts{};
    for (size_t i=0; i<ranges.size(); ++i) {
        const auto& v=ranges[i];
        if (v.slot>=viewCounts.size()) return false;
        if (v.directRegister!=UINT_MAX) continue;
        if (v.reflectedRegister==UINT_MAX) return false;
        if (!v.rootSrv && v.rootConstant==UINT_MAX) ++viewCounts[v.slot];
        // Matching distinct PSV records does not imply distinct bindings.
        // A logical register in one namespace may name only one resource,
        // even when the two FSSM descriptors live at different offsets.
        for (const auto& previous : ranges.first(i)) {
            if (previous.type==v.type && previous.space==v.space &&
                previous.reflectedRegister==v.reflectedRegister) return false;
        }
    }

    // With no static UAV both direct writes and checked read-only images
    // require SFI0, PRIV, FSSM and RTS0 to agree before lowering.
    if (std::none_of(ranges.begin(),ranges.end(),[](const auto& v) {
            return v.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        })) {
        return layout.count && layout.count==native.parameters && samplers.empty() &&
            (flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) &&
            flags==layout.heapFlags && HasResourceHeapFeature(layout) &&
            (MatchEmbeddedTable(layout,bindings,ranges,EmbeddedMatch::ExactHeap) ||
             HasPhysicalRemap(layout,native,flags,bindings,ranges,true));
    }

    // LARP user() binds native arguments by physical slot and DWORD.
    // A compact root declares a subset of the reflected table. A root of
    // equal size can permute the entire table. In both cases every declared
    // entry must map to a distinct view and the declared offsets must cover
    // a dense prefix, independent of the order of explicit D3D12 offsets.
    const auto provesShiftedTable=[&](UINT slot,UINT count) {
        std::bitset<ImageProgram::maxViews> matchedViews, matchedOffsets;
        UINT64 declared=0, extent=0;
        bool shifted=false;
        for (const auto& b:bindings) {
            if (b.slot!=slot) continue;
            if (!b.isDescriptorTable || b.rangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ||
                !b.numDescriptors || b.numDescriptors>count-declared ||
                b.tableOffset+b.numDescriptors>count) return false;
            declared+=b.numDescriptors;
            extent=(std::max)(extent,b.tableOffset+b.numDescriptors);
            for (size_t k=0;k<ranges.size();++k) {
                const auto& v=ranges[k];
                if (v.slot!=slot || v.rootConstant!=UINT_MAX || v.directRegister!=UINT_MAX ||
                    v.type!=b.rangeType || v.space!=b.space ||
                    v.reflectedRegister<b.baseReg || v.reflectedRegister-b.baseReg>=b.numDescriptors)
                    continue;
                const auto offset=b.tableOffset+(v.reflectedRegister-b.baseReg);
                if (matchedViews.test(k) || matchedOffsets.test(offset)) return false;
                matchedViews.set(k);
                matchedOffsets.set(offset);
                shifted|=v.ordinal!=offset;
            }
            if (matchedOffsets.count()!=declared) return false;
        }
        return shifted && extent==declared;
    };
    std::bitset<64> shiftedTables;
    for (UINT slot=0;slot<viewCounts.size();++slot) {
        if (viewCounts[slot]>=2 && provesShiftedTable(slot,viewCounts[slot]))
            shiftedTables.set(slot);
    }

    // A mismatched constant register alone never establishes a remap.
    // Tables without a proven shift must each provide a unique, type-correct
    // range at every used physical ordinal. The recorder checks live views
    // against the full FSSM span even for compact roots.
    const auto provesRemap=[&]() {
        // Without a shifted table, require an unchanged register and a
        // renamed register of the same class in one physical table.
        bool anchored=false;
        std::bitset<ImageProgram::maxViews> moved;
        for (size_t index=0;index<ranges.size();++index) {
            const auto& view=ranges[index];
            if (view.rootSrv || view.rootConstant!=UINT_MAX) continue;
            if (view.ordinal==UINT_MAX || view.reflectedRegister==UINT_MAX) return false;
            if (shiftedTables.test(view.slot)) {
                anchored=true;
                continue;
            }
            bool assigned=false;
            for (const auto& table:bindings) {
                if (!table.isDescriptorTable || table.slot!=view.slot || view.ordinal<table.tableOffset ||
                    view.ordinal-table.tableOffset>=table.numDescriptors) continue;
                if (assigned || table.rangeType!=view.type || table.space!=view.space) return false;
                assigned=true;
                const auto reg=table.baseReg+(view.ordinal-table.tableOffset);
                if (reg>=UINT_MAX) return false;
                moved.set(index,reg!=view.reflectedRegister);
                for (size_t k=0;k<index && !anchored;++k) {
                    const auto& other=ranges[k];
                    if (!other.rootSrv && other.rootConstant==UINT_MAX && other.type==view.type &&
                        other.slot==view.slot && other.space==view.space && moved[k]!=moved[index])
                        anchored=true;
                }
            }
            if (!assigned) return false;
        }
        return anchored;
    };
    bool needsRemap=false, missingTableClass=false;
    for (const auto& range : ranges) {
        if (range.rootSrv) {
            // A descriptor table at the same register cannot supply a VA.
            // Keep the original name unless another table independently
            // proves relocation across a complete physical signature.
            const auto arg=std::find_if(bindings.begin(),bindings.end(),
                [&](const auto& b){return b.slot==range.slot;});
            if (arg==bindings.end() || arg->isDescriptorTable || arg->rangeType!=range.type ||
                arg->space!=range.space || arg->baseReg==UINT_MAX) return false;
            if (arg->baseReg!=range.reflectedRegister) {
                for (const auto& other:bindings)
                    if (other.rangeType==range.type && other.space==range.space &&
                        range.reflectedRegister>=other.baseReg &&
                        range.reflectedRegister-other.baseReg<other.numDescriptors) return false;
                if (!layout.count || range.slot>=layout.count || !layout.params[range.slot].rootSrv)
                    return false;
                needsRemap=true;
            }
            continue;
        }
        if (range.rootConstant==UINT_MAX && range.directRegister==UINT_MAX &&
            shiftedTables.test(range.slot)) continue;
        bool found = false;
        for (const auto& b:bindings) {
            // Only 32-bit root constants carry a slot on a non-table CBV.
            // A CBV descriptor in the same register cannot supply a DWORD.
            if (range.rootConstant != UINT_MAX) {
                if (range.constantCount && b.constantCount==range.constantCount &&
                    b.slot==range.slot && b.space==range.space &&
                    b.rangeType==D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
                    if (b.baseReg!=range.rootConstant) {
                        // A CBV already assigned elsewhere cannot be renamed.
                        for (const auto& other:bindings)
                            if (other.rangeType==D3D12_DESCRIPTOR_RANGE_TYPE_CBV && other.space==range.space &&
                                range.rootConstant>=other.baseReg &&
                                range.rootConstant-other.baseReg<other.numDescriptors) return false;
                        needsRemap=true;
                    }
                    found=true;
                    break;
                }
            } else if (b.isDescriptorTable && b.slot == range.slot && b.space == range.space &&
                b.rangeType == range.type && (range.directRegister == UINT_MAX ||
                (b.firstInTable && b.baseReg == range.directRegister))) {
                found = true;
                break;
            }
        }
        if (!found) {
            if (range.rootConstant!=UINT_MAX || range.directRegister!=UINT_MAX) return false;
            missingTableClass=true;
        }
    }
    const bool ordinary=!native.missingSamplers && !missingTableClass && (!needsRemap || provesRemap());
    // A register can survive a table permutation but now describe a
    // different state. Only a separately proven table shift can change
    // the mapping, and all used samplers must validate as a single set.
    const bool changed=!compact.empty() &&
        !std::equal(compact.begin(),compact.end(),samplers.begin(),
                    [](const auto& a,const auto& b){return SameSamplerState(a.spec,b.spec);});
    if (ordinary && !changed) return true;
    if (!HasPhysicalRemap(layout,native,flags,bindings,ranges)) return ordinary;
    const bool renamed=changed && native.supported.count()==samplers.size();
    if (changed && !renamed && !native.missingSamplers && !native.requireCompact &&
        ReorderedStaticSamplers(layout,native,bindings,ranges,EmbeddedMatch::SamplerShift)) {
        // The translated PSO owns independent static bindings. Keep the
        // exact PRIV states so SelectSampler must still match every one
        // against an actual inline SQ descriptor and its MIMG opcode.
        std::copy(compact.begin(),compact.end(),samplers.begin());
        return true;
    }
    if (renamed && !native.missingSamplers) {
        // The matching state may live under a name absent from PSV.
        // Such a name also needs a unique definition in the visible root.
        for (size_t i=0;i<bindings.size();++i) {
            const auto& b=bindings[i];
            if (b.rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) continue;
            if (b.baseReg==UINT_MAX || b.isDescriptorTable) return false;
            for (const auto& prior:bindings.first(i))
                if (prior.rangeType==b.rangeType && prior.space==b.space && prior.baseReg==b.baseReg)
                    return false;
        }
    }
    if (native.requireCompact) {
        // Missing public names leave the corresponding slots unpopulated.
        // Never return them as valid, even when no state was renamed.
        std::copy(compact.begin(),compact.end(),samplers.begin());
        return true;
    }
    if (native.missingSamplers) {
        // Unknown names consume distinct inline descriptors, except when
        // compact records prove two reflected names alias the same state.
        bool aliases=false;
        for (size_t i=0;i<compact.size();++i)
            for (const auto& prior:compact.first(i))
                aliases|=SameSamplerState(prior.spec,compact[i].spec);
        if (!aliases) {
            for (auto& sampler:samplers) sampler.inlineState=true;
            return true;
        }
    } else if (!renamed) return true;
    std::copy(compact.begin(),compact.end(),samplers.begin());
    return true;
}

bool ValidateComputeShaderMatchesSerializedRootSignature(
    std::span<const unsigned char> serializedRootSig,
    const D3D12_SHADER_BYTECODE& desktopComputeBytecode, bool* hasStaticSamplers) noexcept
{
    if (serializedRootSig.size() < 24u ||
        !desktopComputeBytecode.pShaderBytecode ||
        desktopComputeBytecode.BytecodeLength < 32u) {
        return false;
    }

    SmallBuf<ProvidedRootBinding, 128> provided;
    UINT rsFlags = 0u;
    if (!ParseComputeRootSigProvided(serializedRootSig, provided, rsFlags)) {
        return false;
    }

    if (hasStaticSamplers) {
        Rts0Header header{};
        if (!ReadRts0Header(UnwrapRts0Payload(serializedRootSig), header)) return false;
        *hasStaticSamplers = header.numStaticSamplers != 0;
    }

    const std::span<const unsigned char> bc(
        static_cast<const unsigned char*>(desktopComputeBytecode.pShaderBytecode),
        desktopComputeBytecode.BytecodeLength);
    const ParsedDxbcChunks chunks = ParseDxbcContainer(bc);
    if (!chunks.valid || (chunks.dxilChunk.empty() && chunks.shexChunk.empty())) {
        return false;
    }

    if (chunks.sfi0Chunk.size() >= 8u) {
        UINT64 sfi0 = 0ull;
        if (ReadPod(chunks.sfi0Chunk, 0u, sfi0)) {
            if ((sfi0 & kSfiResourceHeapIndexing) != 0ull &&
                (rsFlags & static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)) == 0u) {
                return false;
            }
            if ((sfi0 & kSfiSamplerHeapIndexing) != 0ull &&
                (rsFlags & static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED)) == 0u) {
                return false;
            }
        }
    }

    const auto psv0Chunk = chunks.psv0Chunk;
    const auto rdefChunk = chunks.rdefChunk;

    SmallBuf<RequiredShaderRange, 64> required;
    const bool preferPsv0 = !chunks.dxilChunk.empty();
    const bool parsedRequired = preferPsv0
        ? (!psv0Chunk.empty() ? ParsePsv0RequiredRanges(psv0Chunk, required)
                              : (!rdefChunk.empty() && ParseRdefRequiredRanges(rdefChunk, required)))
        : (!rdefChunk.empty() ? ParseRdefRequiredRanges(rdefChunk, required)
                              : (!psv0Chunk.empty() && ParsePsv0RequiredRanges(psv0Chunk, required)));
    if (!parsedRequired) {
        return false;
    }

    const ProvidedRootBinding* provPtr = provided.data();
    const size_t provCount = provided.size();
    const RequiredShaderRange* reqPtr = required.data();
    const size_t reqCount = required.size();
    for (size_t r = 0u; r < reqCount; ++r) {
        const RequiredShaderRange& req = reqPtr[r];
        bool covered = false;
        for (size_t p = 0u; p < provCount; ++p) {
            const ProvidedRootBinding& prov = provPtr[p];
            if (prov.rangeType != req.rangeType || prov.space != req.space) {
                continue;
            }
            if (req.requiresDescriptorTable && !prov.isDescriptorTable) {
                continue;
            }
            if (prov.baseReg > req.lower) {
                continue;
            }
            if (req.upper == 0xFFFFFFFFu) {
                if (prov.numDescriptors == 0xFFFFFFFFu) {
                    covered = true;
                    break;
                }
            } else {
                if (prov.numDescriptors == 0xFFFFFFFFu ||
                    (static_cast<UINT64>(prov.baseReg) + static_cast<UINT64>(prov.numDescriptors) - 1ull) >=
                        static_cast<UINT64>(req.upper)) {
                    covered = true;
                    break;
                }
            }
        }
        if (!covered) {
            return false;
        }
    }
    return true;
}

} // namespace compute_detail

HRESULT SanitizeEmbeddedRootSignature(
    const D3D12_SHADER_BYTECODE& bytecode,
    ID3D12Device* device,
    REFIID iid,
    void** outRootSignature)
{
    if (!outRootSignature) {
        return E_POINTER;
    }
    *outRootSignature = nullptr;
    if (!device || !bytecode.pShaderBytecode || bytecode.BytecodeLength < 32u) {
        return E_INVALIDARG;
    }

    const auto bytes = std::span<const unsigned char>(
        static_cast<const unsigned char*>(bytecode.pShaderBytecode),
        bytecode.BytecodeLength);
    const compute_detail::ParsedDxbcChunks chunks = compute_detail::ParseDxbcContainer(bytes);
    if (!chunks.valid || chunks.rts0Chunk.size() < 24u) {
        return E_INVALIDARG;
    }

    const auto rts = chunks.rts0Chunk;
    Rts0Header hdr{};
    if (!ReadRts0Header(rts, hdr) ||
        (hdr.version != 1u && hdr.version != 2u) || hdr.numParams > 64u || hdr.numStaticSamplers > 64u ||
        !compute_detail::ContainsRange(rts.size(), hdr.paramsOffset, static_cast<UINT64>(hdr.numParams) * 12u) ||
        !compute_detail::ContainsRange(rts.size(), hdr.staticSamplersOffset,
                                       static_cast<UINT64>(hdr.numStaticSamplers) * sizeof(D3D12_STATIC_SAMPLER_DESC))) {
        return E_INVALIDARG;
    }
    const UINT version = hdr.version;
    const UINT numParams = hdr.numParams;
    const UINT paramsOffset = hdr.paramsOffset;
    const UINT numStaticSamplers = hdr.numStaticSamplers;
    const UINT staticSamplersOffset = hdr.staticSamplersOffset;
    const UINT rawFlags = hdr.rawFlags;

    std::vector<D3D12_ROOT_PARAMETER1> params(numParams);
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> tables(numParams);

    for (UINT i = 0; i < numParams; ++i) {
        const size_t entryOff = static_cast<size_t>(paramsOffset) + static_cast<size_t>(i) * 12u;
        UINT paramType = 0u;
        UINT visibility = 0u;
        UINT dataOffset = 0u;
        if (!compute_detail::ReadPod(rts, entryOff, paramType) ||
            !compute_detail::ReadPod(rts, entryOff + 4u, visibility) ||
            !compute_detail::ReadPod(rts, entryOff + 8u, dataOffset)) {
            return E_INVALIDARG;
        }
        D3D12_ROOT_PARAMETER1& dst = params[i];
        dst.ParameterType = static_cast<D3D12_ROOT_PARAMETER_TYPE>(paramType);
        dst.ShaderVisibility = static_cast<D3D12_SHADER_VISIBILITY>(visibility);

        switch (dst.ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            UINT numRanges = 0u;
            UINT rangesOffset = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, numRanges) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, rangesOffset) ||
                numRanges > 256u) {
                return E_INVALIDARG;
            }
            const size_t rangeStride = (version == 2u) ? 24u : 20u;
            if (!compute_detail::ContainsRange(rts.size(), rangesOffset,
                                               static_cast<UINT64>(numRanges) * rangeStride)) {
                return E_INVALIDARG;
            }
            tables[i].resize(numRanges);
            for (UINT r = 0; r < numRanges; ++r) {
                const size_t ro = static_cast<size_t>(rangesOffset) + static_cast<size_t>(r) * rangeStride;
                UINT rangeType = 0u;
                UINT numDesc = 0u;
                UINT baseReg = 0u;
                UINT regSpace = 0u;
                UINT rangeFlags = 0u;
                UINT offsetInTable = 0u;
                if (!compute_detail::ReadPod(rts, ro + 0u, rangeType) ||
                    !compute_detail::ReadPod(rts, ro + 4u, numDesc) ||
                    !compute_detail::ReadPod(rts, ro + 8u, baseReg) ||
                    !compute_detail::ReadPod(rts, ro + 12u, regSpace)) {
                    return E_INVALIDARG;
                }
                if (rangeType > static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) {
                    return E_INVALIDARG;
                }
                const auto typedRange = static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(rangeType);
                if (version == 2u) {
                    if (!compute_detail::ReadPod(rts, ro + 16u, rangeFlags) ||
                        !compute_detail::ReadPod(rts, ro + 20u, offsetInTable)) {
                        return E_INVALIDARG;
                    }
                    rangeFlags &= kDesktopDescriptorRangeFlagsMask;
                } else {
                    if (!compute_detail::ReadPod(rts, ro + 16u, offsetInTable)) {
                        return E_INVALIDARG;
                    }
                    // Preserve exact D3D12 v1.0 -> v1.1 volatility semantics.
                    rangeFlags = (typedRange == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
                        ? static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)
                        : (static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE) |
                           static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE));
                }
                tables[i][r] = {
                    typedRange,
                    numDesc,
                    baseReg,
                    regSpace,
                    static_cast<D3D12_DESCRIPTOR_RANGE_FLAGS>(rangeFlags),
                    offsetInTable
                };
            }
            dst.DescriptorTable = {numRanges, tables[i].empty() ? nullptr : tables[i].data()};
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
            UINT reg = 0u;
            UINT space = 0u;
            UINT num32 = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, reg) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, space) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 8u, num32)) {
                return E_INVALIDARG;
            }
            dst.Constants = {reg, space, num32};
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV: {
            UINT reg = 0u;
            UINT space = 0u;
            UINT flags = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, reg) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, space)) {
                return E_INVALIDARG;
            }
            if (version == 2u) {
                if (!compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 8u, flags)) {
                    return E_INVALIDARG;
                }
                flags &= kDesktopRootDescriptorFlagsMask;
            } else {
                // Preserve exact D3D12 v1.0 -> v1.1 root descriptor volatility semantics.
                flags = static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE);
            }
            dst.Descriptor = {reg, space, static_cast<D3D12_ROOT_DESCRIPTOR_FLAGS>(flags)};
            break;
        }
        default:
            return E_INVALIDARG;
        }
    }

    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(numStaticSamplers);
    if (numStaticSamplers > 0u) {
        std::memcpy(samplers.data(), rts.data() + staticSamplersOffset,
                    static_cast<size_t>(numStaticSamplers) * sizeof(D3D12_STATIC_SAMPLER_DESC));
    }

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC sanitized{};
    sanitized.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    sanitized.Desc_1_1.NumParameters = numParams;
    sanitized.Desc_1_1.pParameters = params.empty() ? nullptr : params.data();
    sanitized.Desc_1_1.NumStaticSamplers = numStaticSamplers;
    sanitized.Desc_1_1.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
    sanitized.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
        rawFlags & D3D12XBOX_DESKTOP_ROOT_SIGNATURE_FLAGS_MASK);

    ComPtr<ID3DBlob> serialized;
    const HRESULT serHr =
        pc_compat::translated_detail::SerializeVersionedRootSignatureSystem32(&sanitized, &serialized, nullptr);
    if (FAILED(serHr)) {
        return serHr;
    }
    return device->CreateRootSignature(
        0u, serialized->GetBufferPointer(), serialized->GetBufferSize(), iid, outRootSignature);
}

} // namespace pc_compat
