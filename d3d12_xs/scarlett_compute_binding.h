#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "scarlett_compute_translation.h"
#include "scarlett_descriptor_bridge.h"
#include "../debug_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace pc_compat::scarlett_compute {

inline bool ComputeExtendedEnabledUncached() noexcept
{
    wchar_t value[2]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_COMPUTE_EXTENDED", value, 2);
    if (len == 1u && value[0] == L'0') {
        return false;
    }
    return true;
}

inline bool ComputeExtendedEnabled() noexcept
{
    static const bool bypassCache = []() noexcept {
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (len < 9u || len >= MAX_PATH) {
            return false;
        }
        return _wcsicmp(path + (len - 9u), L"_test.exe") == 0;
    }();
    if (bypassCache) {
        return ComputeExtendedEnabledUncached();
    }
    static const bool cached = ComputeExtendedEnabledUncached();
    return cached;
}

inline constexpr UINT kScarlettDispatchFlagThreadDimensions = 0x20u;

using BridgeLeaseEvictFn = void (*)(const ScarlettDescriptorBridge* bridge) noexcept;

namespace detail {

inline std::array<std::atomic<BridgeLeaseEvictFn>, 4u>& BridgeLeaseEvictHooks() noexcept
{
    static std::array<std::atomic<BridgeLeaseEvictFn>, 4u> s_hooks{};
    return s_hooks;
}

} // namespace detail

inline void RegisterBridgeLeaseEvictHook(BridgeLeaseEvictFn fn) noexcept
{
    if (!fn) {
        return;
    }
    auto& hooks = detail::BridgeLeaseEvictHooks();
    for (auto& slot : hooks) {
        BridgeLeaseEvictFn cur = slot.load(std::memory_order_acquire);
        if (cur == fn) {
            return;
        }
        if (cur == nullptr && slot.compare_exchange_strong(cur, fn, std::memory_order_acq_rel)) {
            return;
        }
        if (cur == fn) {
            return;
        }
    }
}

inline void NotifyBridgeLeaseOom(const ScarlettDescriptorBridge* bridge) noexcept
{
    if (!bridge) {
        return;
    }
    auto& hooks = detail::BridgeLeaseEvictHooks();
    for (auto& slot : hooks) {
        if (const BridgeLeaseEvictFn fn = slot.load(std::memory_order_acquire)) {
            fn(bridge);
        }
    }
}

// Acquires a shared per-device 2048-slot shader-visible sampler heap filled with
// default point-clamp samplers (weak-cached so it never extends device lifetime).
[[nodiscard]] inline std::shared_ptr<const Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>>
AcquireComputeFallbackSamplerHeap(ID3D12Device* device) noexcept
try
{
    if (!device) {
        return {};
    }
    using HeapPtr = Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>;
    static std::mutex s_mutex;
    static ID3D12Device* s_cachedDevice = nullptr;
    static std::weak_ptr<const HeapPtr> s_cachedHeap;
    const std::lock_guard<std::mutex> guard(s_mutex);
    if (s_cachedDevice == device) {
        if (auto existing = s_cachedHeap.lock()) {
            return existing;
        }
    }
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    desc.NumDescriptors = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    auto heap = std::make_shared<HeapPtr>();
    if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap->GetAddressOf()))) || !(*heap)) {
        return {};
    }
    D3D12_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1u;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    auto handle = (*heap)->GetCPUDescriptorHandleForHeapStart();
    const SIZE_T step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    for (UINT i = 0u; i < desc.NumDescriptors; ++i) {
        device->CreateSampler(&sampler, handle);
        handle.ptr += step;
    }
    s_cachedHeap = heap;
    s_cachedDevice = device;
    return heap;
}
catch (...) {
    return {};
}

inline bool DispatchThreadDimensionsEnabledUncached() noexcept
{
    wchar_t value[2]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_DISPATCH_THREAD_DIMENSIONS", value, 2);
    if (len == 1u && value[0] == L'0') {
        return false;
    }
    return true;
}

inline bool DispatchThreadDimensionsEnabled() noexcept
{
    static const bool bypassCache = []() noexcept {
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (len < 9u || len >= MAX_PATH) {
            return false;
        }
        return _wcsicmp(path + (len - 9u), L"_test.exe") == 0;
    }();
    if (bypassCache) {
        return DispatchThreadDimensionsEnabledUncached();
    }
    static const bool cached = DispatchThreadDimensionsEnabledUncached();
    return cached;
}

inline constexpr UINT DivideRoundUpU32(UINT numerator, UINT denominator) noexcept
{
    if (numerator == 0u || denominator <= 1u) {
        return numerator;
    }
    return ((numerator - 1u) / denominator) + 1u;
}

inline std::array<UINT, 3> ParseComputeDxilPsv0ThreadGroupDimensions(
    std::span<const uint8_t> dxil) noexcept
{
    const auto dims = translated_shader_cache::detail::ParseComputeDxilPsv0ThreadGroupDimensions(dxil);
    return {static_cast<UINT>(dims[0]), static_cast<UINT>(dims[1]), static_cast<UINT>(dims[2])};
}

template <typename PlanT>
inline std::array<UINT, 3> ResolveTranslatedComputeThreadGroupDimensions(const PlanT& plan) noexcept
{
    if constexpr (requires { plan.threadGroupDimensions; }) {
        if (plan.threadGroupDimensions[0] > 0u &&
            plan.threadGroupDimensions[1] > 0u &&
            plan.threadGroupDimensions[2] > 0u) {
            return {
                static_cast<UINT>(plan.threadGroupDimensions[0]),
                static_cast<UINT>(plan.threadGroupDimensions[1]),
                static_cast<UINT>(plan.threadGroupDimensions[2]),
            };
        }
    }
    if (plan.sourceSha256 == std::array<uint8_t, 32>{}) {
        return {};
    }
    struct Sha256KeyHash {
        size_t operator()(const std::array<uint8_t, 32>& key) const noexcept
        {
            size_t h = 0u;
            std::memcpy(&h, key.data(), sizeof(h));
            return h;
        }
    };
    struct CacheState {
        std::shared_mutex mutex;
        std::unordered_map<std::array<uint8_t, 32>, std::array<UINT, 3>, Sha256KeyHash> dimsBySha;
    };
    static CacheState cache;
    {
        std::shared_lock<std::shared_mutex> readLock(cache.mutex);
        const auto it = cache.dimsBySha.find(plan.sourceSha256);
        if (it != cache.dimsBySha.end()) {
            return it->second;
        }
    }
    auto& pack = translated_shader_cache::PackCache::DefaultInstance();
    if (!pack.IsLoaded()) {
        return {};
    }
    std::array<UINT, 3> dims{};
    if (const auto* entry = pack.FindIndexEntry(translated_shader_cache::Stage::Compute, plan.sourceSha256)) {
        translated_shader_cache::TranslatedShaderRecord rec{};
        if (pack.LoadRecordFromEntry(*entry, rec)) {
            dims = ParseComputeDxilPsv0ThreadGroupDimensions(rec.dxil);
        }
    }
    try {
        std::unique_lock<std::shared_mutex> writeLock(cache.mutex);
        if (cache.dimsBySha.size() < 16384u) {
            cache.dimsBySha.try_emplace(plan.sourceSha256, dims);
        }
    } catch (...) {
    }
    return dims;
}

class RootSignatureCatalog {
public:
    struct DescriptorRangeInfo {
        D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        UINT numDescriptors = 0u;
        UINT baseShaderRegister = 0u;
        UINT registerSpace = 0u;
        UINT offsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    };

    struct StaticSamplerInfo {
        UINT shaderRegister = 0u;
        UINT registerSpace = 0u;
        D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_ALL;
    };

    struct ParamInfo {
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_ALL;
        UINT num32BitValues = 0u;
        UINT numRanges = 0u;
        UINT shaderRegister = 0u;
        UINT registerSpace = 0u;
        UINT tableDescriptorCount = 0u;
        bool tableHasUnboundedRange = false;
        std::vector<DescriptorRangeInfo> ranges;
    };

    struct Entry {
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        D3D12_ROOT_SIGNATURE_FLAGS flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        std::vector<ParamInfo> params;
        std::vector<StaticSamplerInfo> staticSamplers;

        bool Accepts32BitConstants(UINT paramIndex, UINT num32BitValues, UINT destOffset) const noexcept
        {
            if (paramIndex >= params.size()) {
                return false;
            }
            const auto& p = params[paramIndex];
            if (p.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                return false;
            }
            return destOffset <= p.num32BitValues && num32BitValues <= p.num32BitValues - destOffset;
        }

        bool AcceptsDescriptorTable(UINT paramIndex) const noexcept
        {
            return paramIndex < params.size() &&
                   params[paramIndex].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        }

        bool TableHasCbvRange(UINT paramIndex) const noexcept
        {
            if (paramIndex >= params.size() ||
                params[paramIndex].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                return false;
            }
            for (const auto& r : params[paramIndex].ranges) {
                if (r.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV) {
                    return true;
                }
            }
            return false;
        }

        UINT EstimateTableDescriptorCount(
            UINT paramIndex, UINT fallbackCount = 64u, UINT maxCount = 8192u) const noexcept
        {
            const UINT safeMax = (maxCount > 0u) ? maxCount : 1u;
            const UINT safeFallback = (std::min)((std::max)(fallbackCount, 1u), safeMax);
            if (paramIndex >= params.size()) {
                return safeFallback;
            }
            const auto& p = params[paramIndex];
            if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                return safeFallback;
            }
            if (p.tableHasUnboundedRange) {
                const UINT bounded = (std::max)(p.tableDescriptorCount, safeFallback);
                return (std::min)((std::max)(bounded, 1u), safeMax);
            }
            if (p.tableDescriptorCount == 0u) {
                return safeFallback;
            }
            return (std::min)(p.tableDescriptorCount, safeMax);
        }

        bool AcceptsRootCbv(UINT paramIndex) const noexcept
        {
            return paramIndex < params.size() &&
                   params[paramIndex].type == D3D12_ROOT_PARAMETER_TYPE_CBV;
        }

        bool AcceptsRootSrv(UINT paramIndex) const noexcept
        {
            return paramIndex < params.size() &&
                   params[paramIndex].type == D3D12_ROOT_PARAMETER_TYPE_SRV;
        }

        bool AcceptsRootUav(UINT paramIndex) const noexcept
        {
            return paramIndex < params.size() &&
                   params[paramIndex].type == D3D12_ROOT_PARAMETER_TYPE_UAV;
        }

        bool AllParamsAreDescriptorTables() const noexcept
        {
            for (const auto& p : params) {
                if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                    return false;
                }
            }
            return true;
        }

        bool AllParamsSupportedForCompute() const noexcept
        {
            for (const auto& p : params) {
                switch (p.type) {
                case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                case D3D12_ROOT_PARAMETER_TYPE_CBV:
                case D3D12_ROOT_PARAMETER_TYPE_SRV:
                case D3D12_ROOT_PARAMETER_TYPE_UAV:
                    break;
                default:
                    return false;
                }
            }
            return true;
        }

        bool CoversShaderBinding(
            D3D12_DESCRIPTOR_RANGE_TYPE rangeType,
            UINT shaderRegister,
            UINT registerSpace,
            UINT minCbvBytes = 0u) const noexcept
        {
            for (const auto& p : params) {
                if (p.visibility != D3D12_SHADER_VISIBILITY_ALL) {
                    continue;
                }
                if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV &&
                    p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                    p.shaderRegister == shaderRegister &&
                    p.registerSpace == registerSpace) {
                    if (minCbvBytes == 0u || static_cast<UINT64>(p.num32BitValues) * 4ull >= minCbvBytes) {
                        return true;
                    }
                } else if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV &&
                           p.type == D3D12_ROOT_PARAMETER_TYPE_CBV &&
                           p.shaderRegister == shaderRegister &&
                           p.registerSpace == registerSpace) {
                    return true;
                } else if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SRV &&
                           p.type == D3D12_ROOT_PARAMETER_TYPE_SRV &&
                           p.shaderRegister == shaderRegister &&
                           p.registerSpace == registerSpace) {
                    return true;
                } else if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_UAV &&
                           p.type == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                           p.shaderRegister == shaderRegister &&
                           p.registerSpace == registerSpace) {
                    return true;
                } else if (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                    for (const auto& r : p.ranges) {
                        if (r.rangeType != rangeType || r.registerSpace != registerSpace) {
                            continue;
                        }
                        if (shaderRegister < r.baseShaderRegister) {
                            continue;
                        }
                        if (r.numDescriptors == UINT_MAX ||
                            (shaderRegister - r.baseShaderRegister) < r.numDescriptors) {
                            return true;
                        }
                    }
                }
            }
            if (rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER) {
                for (const auto& s : staticSamplers) {
                    if (s.visibility == D3D12_SHADER_VISIBILITY_ALL &&
                        s.shaderRegister == shaderRegister &&
                        s.registerSpace == registerSpace) {
                        return true;
                    }
                }
            }
            return false;
        }
    };

    HRESULT Register(
        ID3D12RootSignature* root,
        const void* blob,
        SIZE_T blobBytes,
        PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createVersionedDeserializer,
        PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER createDeserializer = nullptr) noexcept
    {
        if (!root || !blob || blobBytes == 0u || (!createVersionedDeserializer && !createDeserializer)) {
            return E_INVALIDARG;
        }
        try {
            auto entry = std::make_shared<Entry>();
            entry->root = root;
            if (createVersionedDeserializer) {
                Microsoft::WRL::ComPtr<ID3D12VersionedRootSignatureDeserializer> deserializer;
                HRESULT hr = createVersionedDeserializer(blob, blobBytes, IID_PPV_ARGS(deserializer.GetAddressOf()));
                if (FAILED(hr) || !deserializer) {
                    return FAILED(hr) ? hr : E_FAIL;
                }
                const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
                hr = deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc);
                if (FAILED(hr) || !desc) {
                    return FAILED(hr) ? hr : E_FAIL;
                }
                entry->flags = desc->Desc_1_1.Flags;
                const UINT count = desc->Desc_1_1.NumParameters;
                entry->params.reserve(count);
                for (UINT i = 0u; i < count; ++i) {
                    const auto& src = desc->Desc_1_1.pParameters[i];
                    ParamInfo info{};
                    info.type = src.ParameterType;
                    info.visibility = src.ShaderVisibility;
                    if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                        info.num32BitValues = src.Constants.Num32BitValues;
                        info.shaderRegister = src.Constants.ShaderRegister;
                        info.registerSpace = src.Constants.RegisterSpace;
                    } else if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ||
                               src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                               src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                        info.shaderRegister = src.Descriptor.ShaderRegister;
                        info.registerSpace = src.Descriptor.RegisterSpace;
                    } else if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                        info.numRanges = src.DescriptorTable.NumDescriptorRanges;
                        if (src.DescriptorTable.pDescriptorRanges && src.DescriptorTable.NumDescriptorRanges > 0u) {
                            info.ranges.reserve(src.DescriptorTable.NumDescriptorRanges);
                            UINT64 cursor = 0ull;
                            UINT64 maxEnd = 0ull;
                            bool unbounded = false;
                            for (UINT r = 0u; r < src.DescriptorTable.NumDescriptorRanges; ++r) {
                                const auto& dr = src.DescriptorTable.pDescriptorRanges[r];
                                info.ranges.push_back(DescriptorRangeInfo{
                                    dr.RangeType, dr.NumDescriptors, dr.BaseShaderRegister, dr.RegisterSpace,
                                    dr.OffsetInDescriptorsFromTableStart});
                                const UINT64 rangeStart =
                                    (dr.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                                        ? cursor
                                        : static_cast<UINT64>(dr.OffsetInDescriptorsFromTableStart);
                                if (dr.NumDescriptors == UINT_MAX) {
                                    unbounded = true;
                                    if (rangeStart + 1ull > maxEnd) {
                                        maxEnd = rangeStart + 1ull;
                                    }
                                    cursor = rangeStart + 1ull;
                                } else {
                                    const UINT64 rangeEnd = rangeStart + static_cast<UINT64>(dr.NumDescriptors);
                                    if (rangeEnd > maxEnd) {
                                        maxEnd = rangeEnd;
                                    }
                                    cursor = rangeEnd;
                                }
                            }
                            info.tableHasUnboundedRange = unbounded;
                            info.tableDescriptorCount = (maxEnd > static_cast<UINT64>(UINT_MAX))
                                ? UINT_MAX
                                : static_cast<UINT>(maxEnd);
                        }
                    }
                    entry->params.push_back(std::move(info));
                }
                if (desc->Desc_1_1.pStaticSamplers && desc->Desc_1_1.NumStaticSamplers > 0u) {
                    entry->staticSamplers.reserve(desc->Desc_1_1.NumStaticSamplers);
                    for (UINT s = 0u; s < desc->Desc_1_1.NumStaticSamplers; ++s) {
                        const auto& ss = desc->Desc_1_1.pStaticSamplers[s];
                        entry->staticSamplers.push_back(StaticSamplerInfo{
                            ss.ShaderRegister, ss.RegisterSpace, ss.ShaderVisibility});
                    }
                }
            } else {
                Microsoft::WRL::ComPtr<ID3D12RootSignatureDeserializer> deserializer;
                const HRESULT hr = createDeserializer(blob, blobBytes, IID_PPV_ARGS(deserializer.GetAddressOf()));
                if (FAILED(hr) || !deserializer) {
                    return FAILED(hr) ? hr : E_FAIL;
                }
                const D3D12_ROOT_SIGNATURE_DESC* desc = deserializer->GetRootSignatureDesc();
                if (!desc) {
                    return E_FAIL;
                }
                entry->flags = desc->Flags;
                const UINT count = desc->NumParameters;
                entry->params.reserve(count);
                for (UINT i = 0u; i < count; ++i) {
                    const auto& src = desc->pParameters[i];
                    ParamInfo info{};
                    info.type = src.ParameterType;
                    info.visibility = src.ShaderVisibility;
                    if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                        info.num32BitValues = src.Constants.Num32BitValues;
                        info.shaderRegister = src.Constants.ShaderRegister;
                        info.registerSpace = src.Constants.RegisterSpace;
                    } else if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ||
                               src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                               src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                        info.shaderRegister = src.Descriptor.ShaderRegister;
                        info.registerSpace = src.Descriptor.RegisterSpace;
                    } else if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                        info.numRanges = src.DescriptorTable.NumDescriptorRanges;
                        if (src.DescriptorTable.pDescriptorRanges && src.DescriptorTable.NumDescriptorRanges > 0u) {
                            info.ranges.reserve(src.DescriptorTable.NumDescriptorRanges);
                            UINT64 cursor = 0ull;
                            UINT64 maxEnd = 0ull;
                            bool unbounded = false;
                            for (UINT r = 0u; r < src.DescriptorTable.NumDescriptorRanges; ++r) {
                                const auto& dr = src.DescriptorTable.pDescriptorRanges[r];
                                info.ranges.push_back(DescriptorRangeInfo{
                                    dr.RangeType, dr.NumDescriptors, dr.BaseShaderRegister, dr.RegisterSpace,
                                    dr.OffsetInDescriptorsFromTableStart});
                                const UINT64 rangeStart =
                                    (dr.OffsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
                                        ? cursor
                                        : static_cast<UINT64>(dr.OffsetInDescriptorsFromTableStart);
                                if (dr.NumDescriptors == UINT_MAX) {
                                    unbounded = true;
                                    if (rangeStart + 1ull > maxEnd) {
                                        maxEnd = rangeStart + 1ull;
                                    }
                                    cursor = rangeStart + 1ull;
                                } else {
                                    const UINT64 rangeEnd = rangeStart + static_cast<UINT64>(dr.NumDescriptors);
                                    if (rangeEnd > maxEnd) {
                                        maxEnd = rangeEnd;
                                    }
                                    cursor = rangeEnd;
                                }
                            }
                            info.tableHasUnboundedRange = unbounded;
                            info.tableDescriptorCount = (maxEnd > static_cast<UINT64>(UINT_MAX))
                                ? UINT_MAX
                                : static_cast<UINT>(maxEnd);
                        }
                    }
                    entry->params.push_back(std::move(info));
                }
                if (desc->pStaticSamplers && desc->NumStaticSamplers > 0u) {
                    entry->staticSamplers.reserve(desc->NumStaticSamplers);
                    for (UINT s = 0u; s < desc->NumStaticSamplers; ++s) {
                        const auto& ss = desc->pStaticSamplers[s];
                        entry->staticSamplers.push_back(StaticSamplerInfo{
                            ss.ShaderRegister, ss.RegisterSpace, ss.ShaderVisibility});
                    }
                }
            }
            std::lock_guard<std::mutex> lock(mutex_);
            entries_.insert_or_assign(root, std::move(entry));
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
    }

    std::shared_ptr<const Entry> Find(const void* root) const noexcept
    {
        if (!root) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(root);
        return it == entries_.end() ? nullptr : it->second;
    }

    void Clear() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<const void*, std::shared_ptr<const Entry>> entries_;
};

struct ResolvedRootGpuVa {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVirtualAddress = 0ull;
    UINT64 remainingBytes = 0ull;
    D3D12_RESOURCE_DESC desc{};
    bool isUmaPoolBacked = false;
};

namespace uma_root_detail {

inline constexpr bool IsReadableUmaProtect(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    switch (protect & 0xFFu) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

inline constexpr bool IsWritableUmaProtect(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    switch (protect & 0xFFu) {
    case PAGE_READWRITE:
    case PAGE_EXECUTE_READWRITE:
        return true;
    default:
        return false;
    }
}

inline UINT64 TranslateUmaAliasVa(UINT64 titleVa) noexcept
{
    if (titleVa == 0ull) {
        return 0ull;
    }
    using TranslateAliasFn = UINT64(WINAPI*)(UINT64);
    static std::atomic<TranslateAliasFn> s_fn{nullptr};
    static std::atomic<HMODULE> s_checkedModule{nullptr};
    TranslateAliasFn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        HMODULE hXmem = ::GetModuleHandleW(L"xmem.dll");
        if (hXmem && hXmem != s_checkedModule.load(std::memory_order_acquire)) {
            fn = reinterpret_cast<TranslateAliasFn>(
                ::GetProcAddress(hXmem, "XMemCompatTranslateAliasAddress"));
            if (fn) {
                s_fn.store(fn, std::memory_order_release);
            }
            s_checkedModule.store(hXmem, std::memory_order_release);
        }
    }
    return fn ? fn(titleVa) : titleVa;
}

using QueryUmaRangeFn = DWORD(WINAPI*)(UINT64 titleVa, SIZE_T bytes, UINT64* outCpuVa);

inline std::atomic<QueryUmaRangeFn>& QueryUmaRangeOverrideSlot() noexcept
{
    static std::atomic<QueryUmaRangeFn> s_override{nullptr};
    return s_override;
}

inline void SetQueryUmaRangeOverrideForTesting(QueryUmaRangeFn fn) noexcept
{
    QueryUmaRangeOverrideSlot().store(fn, std::memory_order_release);
}

inline DWORD QueryUmaRange(UINT64 titleVa, SIZE_T bytes, UINT64* outCpuVa) noexcept
{
    if (outCpuVa) {
        *outCpuVa = titleVa;
    }
    if (titleVa == 0ull || bytes == 0u) {
        return 0u;
    }
    if (QueryUmaRangeFn overrideFn = QueryUmaRangeOverrideSlot().load(std::memory_order_acquire)) {
        return overrideFn(titleVa, bytes, outCpuVa);
    }
    static std::atomic<QueryUmaRangeFn> s_fn{nullptr};
    static std::atomic<HMODULE> s_checkedModule{nullptr};
    QueryUmaRangeFn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        HMODULE hXmem = ::GetModuleHandleW(L"xmem.dll");
        if (hXmem && hXmem != s_checkedModule.load(std::memory_order_acquire)) {
            fn = reinterpret_cast<QueryUmaRangeFn>(
                ::GetProcAddress(hXmem, "XMemCompatQueryUmaRange"));
            if (fn) {
                s_fn.store(fn, std::memory_order_release);
            }
            s_checkedModule.store(hXmem, std::memory_order_release);
        }
    }
    return fn ? fn(titleVa, bytes, outCpuVa) : 0u;
}

inline LONG FilterUmaException(DWORD code) noexcept
{
    return (code == EXCEPTION_ACCESS_VIOLATION ||
            code == EXCEPTION_IN_PAGE_ERROR ||
            code == EXCEPTION_GUARD_PAGE)
        ? EXCEPTION_EXECUTE_HANDLER
        : EXCEPTION_CONTINUE_SEARCH;
}

inline __declspec(noinline) bool ScanNonZeroUmaSpanGuarded(
    const unsigned char* src,
    SIZE_T byteCount,
    SIZE_T& outFirstNonZero,
    SIZE_T& outLastNonZeroEnd) noexcept
{
    outFirstNonZero = 0u;
    outLastNonZeroEnd = 0u;
    if (!src || byteCount == 0u) {
        return true;
    }
    __try {
        SIZE_T first = byteCount;
        SIZE_T i = 0u;
        for (; i + sizeof(UINT64) <= byteCount; i += sizeof(UINT64)) {
            UINT64 word = 0ull;
            std::memcpy(&word, src + i, sizeof(word));
            if (word != 0ull) {
                first = i;
                break;
            }
        }
        if (first == byteCount) {
            for (; i < byteCount; ++i) {
                if (src[i] != 0u) {
                    first = i;
                    break;
                }
            }
        }
        if (first == byteCount) {
            return true;
        }
        SIZE_T lastEnd = byteCount;
        SIZE_T tail = byteCount;
        while (tail > first && (tail - first) >= sizeof(UINT64)) {
            UINT64 word = 0ull;
            std::memcpy(&word, src + tail - sizeof(UINT64), sizeof(word));
            if (word != 0ull) {
                lastEnd = tail;
                break;
            }
            tail -= sizeof(UINT64);
        }
        if (lastEnd == byteCount && tail > first) {
            while (tail > first) {
                if (src[tail - 1u] != 0u) {
                    lastEnd = tail;
                    break;
                }
                --tail;
            }
        }
        outFirstNonZero = first & ~static_cast<SIZE_T>(255u);
        const SIZE_T alignedEnd = (lastEnd + 255u) & ~static_cast<SIZE_T>(255u);
        outLastNonZeroEnd = (alignedEnd < byteCount) ? alignedEnd : byteCount;
        return true;
    } __except (FilterUmaException(GetExceptionCode())) {
        outFirstNonZero = 0u;
        outLastNonZeroEnd = 0u;
        return false;
    }
}

inline __declspec(noinline) bool CopyUmaBytesGuarded(
    void* dst,
    const void* src,
    SIZE_T byteCount) noexcept
{
    if (!dst || !src) {
        return false;
    }
    if (byteCount == 0u) {
        return true;
    }
    __try {
        std::memcpy(dst, src, byteCount);
        return true;
    } __except (FilterUmaException(GetExceptionCode())) {
        return false;
    }
}

inline __declspec(noinline) bool HashUmaBytesGuarded(
    const void* src,
    SIZE_T byteCount,
    UINT64& outHash) noexcept
{
    outHash = 0ull;
    if (!src) {
        return false;
    }
    if (byteCount == 0u) {
        outHash = 0xCBF29CE484222325ull;
        return true;
    }
    __try {
        const auto* bytes = static_cast<const unsigned char*>(src);
        UINT64 h = 0x9E3779B97F4A7C15ull ^ (static_cast<UINT64>(byteCount) * 0xBF58476D1CE4E5B9ull);
        SIZE_T i = 0u;
        for (; i + sizeof(UINT64) <= byteCount; i += sizeof(UINT64)) {
            UINT64 word = 0ull;
            std::memcpy(&word, bytes + i, sizeof(word));
            h ^= word + 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u);
            h *= 0x94D049BB133111EBull;
        }
        if (i < byteCount) {
            UINT64 tail = 0ull;
            SIZE_T shift = 0u;
            for (; i < byteCount; ++i) {
                tail |= static_cast<UINT64>(bytes[i]) << shift;
                shift += 8u;
            }
            h ^= tail + 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u);
            h *= 0x94D049BB133111EBull;
        }
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        outHash = h;
        return true;
    } __except (FilterUmaException(GetExceptionCode())) {
        outHash = 0ull;
        return false;
    }
}

} // namespace uma_root_detail

class UmaRootBufferPool {
public:
    static constexpr UINT64 kMinTileBytes = 64ull * 1024ull;
    static constexpr UINT64 kDefaultTileBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kDefaultMaxPoolBytes = 256ull * 1024ull * 1024ull;
    static constexpr UINT64 kCoherencyPageBytes = 4096ull;
    static constexpr UINT kCoherencyPageShift = 12u;
    static constexpr UINT64 kMaxCbvBytes = 65536ull;
    static constexpr UINT64 kSrvRefreshWindowBytes = 256ull * 1024ull;
    static constexpr UINT64 kMaxBoundsExpandBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxPersistentStagingBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kCbvRingSegmentBytes = 8ull * 1024ull * 1024ull;
    static constexpr size_t kMinRetiredHoldCount = 64u;
    static constexpr size_t kMaxRetiredHoldCount = 256u;
    static constexpr UINT kMaxCoalesceSubRegions = 8u;

    struct Stats {
        UINT64 activeBuffers = 0ull;
        UINT64 activeBytes = 0ull;
        UINT64 hits = 0ull;
        UINT64 misses = 0ull;
        UINT64 initialUploads = 0ull;
        UINT64 evictions = 0ull;
        UINT64 virtualQueries = 0ull;
        UINT64 retiredBuffers = 0ull;
        UINT64 boundsRecoveries = 0ull;
        UINT64 cpuRefreshes = 0ull;
    };

    explicit UmaRootBufferPool(
        UINT64 tileBytes = kDefaultTileBytes,
        UINT64 maxPoolBytes = 0ull) noexcept
        : tileBytes_(NormalizeTileBytes(tileBytes)),
          maxPoolBytes_(maxPoolBytes == 0ull
              ? ResolveConfiguredMaxPoolBytes()
              : (maxPoolBytes >= kMinTileBytes ? maxPoolBytes : kMinTileBytes))
    {
        if (tileBytes_ > maxPoolBytes_) {
            tileBytes_ = NormalizeTileBytes(maxPoolBytes_);
        }
    }

    ~UmaRootBufferPool() noexcept
    {
        Clear();
    }

    UmaRootBufferPool(const UmaRootBufferPool&) = delete;
    UmaRootBufferPool& operator=(const UmaRootBufferPool&) = delete;

    bool TryFastLookupTls(
        const void* registryKey,
        UINT64 registryEpoch,
        ID3D12Device* device,
        UINT64 titleVa,
        D3D12_ROOT_PARAMETER_TYPE paramType,
        UINT64 minRequiredBytes,
        ResolvedRootGpuVa& out) noexcept
    {
        const UINT64 alignMask = (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) ? 255ull : 3ull;
        if (!device || titleVa < 0x10000ull || (titleVa & alignMask) != 0ull) {
            return false;
        }
        const UINT64 currentEpoch = epoch_.load(std::memory_order_acquire);
        const bool needWritable = (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV);
        const UINT64 needBytes = (std::max)(minRequiredBytes, 4ull);
        auto& set = TlsCache()[TlsSetIndex(titleVa)];
        for (size_t w = 0u; w < 2u; ++w) {
            const auto& slot = set.ways[w];
            if (slot.pool != this ||
                slot.device != device ||
                slot.epoch != currentEpoch ||
                slot.registryKey != registryKey ||
                slot.registryEpoch != registryEpoch ||
                titleVa < slot.titleBase ||
                titleVa > slot.titleBase + slot.sizeBytes ||
                (slot.titleBase + slot.sizeBytes - titleVa) < needBytes) {
                continue;
            }
            auto sp = slot.entry.lock();
            if (!sp || sp->evicted.load(std::memory_order_acquire) || sp->epoch != currentEpoch) {
                continue;
            }
            if (needWritable && !sp->writable) {
                continue;
            }
            const UINT64 cpuVa = slot.cpuBase + (titleVa - slot.titleBase);
            if ((cpuVa & alignMask) != 0ull ||
                cpuVa < sp->cpuBase || cpuVa > sp->cpuBase + sp->sizeBytes ||
                (sp->cpuBase + sp->sizeBytes - cpuVa) < needBytes) {
                continue;
            }
            const UINT64 offset = cpuVa - sp->cpuBase;
            const UINT64 gpuWrittenMin = sp->gpuWrittenMinOffset.load(std::memory_order_acquire);
            // Coherency fast-path gate:
            // - GPU-written ranges (>= gpuWrittenMin) must NEVER be overwritten from CPU -> immediate fast hit.
            // - Read-only or demand-reserve entries cannot be CPU-mutated -> immediate fast hit.
            // - Writable non-GPU-written ranges must fall through to ResolveWithBounds to check CPU updates.
            const bool safeLockFreeHit =
                (offset >= gpuWrittenMin) || sp->isDemandReserve ||
                (!needWritable && !sp->writable);
            if (!safeLockFreeHit) {
                return false;
            }
            set.nextVictim = static_cast<uint8_t>(w ^ 1u);
            sp->lastUsedSeq.store(
                useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
                std::memory_order_relaxed);
            hits_.fetch_add(1ull, std::memory_order_relaxed);
            FillResolved(*sp, cpuVa, out);
            return true;
        }
        return false;
    }

    bool Resolve(
        ID3D12Device* device,
        UINT64 titleVa,
        D3D12_ROOT_PARAMETER_TYPE paramType,
        ResolvedRootGpuVa& out,
        bool* outCreatedNew = nullptr) noexcept
    {
        return ResolveWithBounds(
            nullptr, 0ull, device, titleVa, paramType, 4ull, out, outCreatedNew, nullptr);
    }

    bool ResolveWithBounds(
        const void* registryKey,
        UINT64 registryEpoch,
        ID3D12Device* device,
        UINT64 titleVa,
        D3D12_ROOT_PARAMETER_TYPE paramType,
        UINT64 minRequiredBytes,
        ResolvedRootGpuVa& out,
        bool* outCreatedNew = nullptr,
        bool* outBoundsRecovered = nullptr) noexcept
    {
        out = {};
        if (outCreatedNew) {
            *outCreatedNew = false;
        }
        if (outBoundsRecovered) {
            *outBoundsRecovered = false;
        }
        if (!device ||
            (paramType != D3D12_ROOT_PARAMETER_TYPE_UAV &&
             paramType != D3D12_ROOT_PARAMETER_TYPE_SRV &&
             paramType != D3D12_ROOT_PARAMETER_TYPE_CBV)) {
            return false;
        }
        constexpr UINT64 kMinValidVa = 0x10000ull;
        constexpr UINT64 kMaxPtrVa = static_cast<UINT64>(~static_cast<uintptr_t>(0u));
        const UINT64 alignMask = (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) ? 255ull : 3ull;
        const UINT64 effectiveMinBytes = (std::max)(minRequiredBytes, 4ull);
        if (effectiveMinBytes > kMaxBoundsExpandBytes ||
            titleVa < kMinValidVa || (titleVa & alignMask) != 0ull ||
            titleVa > kMaxPtrVa - effectiveMinBytes) {
            return false;
        }

        // A2 P2-1: Check fast thread-local L1 cache and shared-locked L2 pool map BEFORE
        // invoking kernel ::VirtualQuery or XMemCompatQueryUmaRange.
        const UINT64 currentEpoch = epoch_.load(std::memory_order_acquire);
        const bool needWritable = (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV);
        const bool isBoundsRecovery = (minRequiredBytes > 4ull);
        if (TryFastLookupTls(registryKey, registryEpoch, device, titleVa, paramType, effectiveMinBytes, out)) {
            return true;
        }
        {
            std::shared_ptr<PoolEntryData> sharedEntry;
            UINT64 resolvedCpuVa = titleVa;
            if (TryFastLookupSharedEntry(
                    device, titleVa, needWritable, effectiveMinBytes, alignMask, currentEpoch,
                    sharedEntry, resolvedCpuVa)) {
                if (FinalizeExistingEntryHit(
                        registryKey, registryEpoch, device, titleVa, resolvedCpuVa,
                        paramType, currentEpoch, sharedEntry, out, /*publishAlias=*/false)) {
                    return true;
                }
            }
        }

        // Fast path for CPU-updated Root CBVs not covered by any GPU-written pool entry:
        // check cached committed span first to avoid kernel VirtualQuery on hot per-draw CBVs.
        if (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            UINT64 cachedCpuVa = 0ull;
            UINT64 cachedEnd = 0ull;
            if (TryLookupCbvSpanCache(device, currentEpoch, titleVa, cachedCpuVa, cachedEnd) &&
                (cachedCpuVa & 255ull) == 0ull && cachedEnd > cachedCpuVa) {
                const UINT64 cbvBytes = (std::min)(cachedEnd - cachedCpuVa, kMaxCbvBytes);
                if (ResolveCpuCbvFromUploadRing(device, currentEpoch, cachedCpuVa, cbvBytes, out)) {
                    hits_.fetch_add(1ull, std::memory_order_relaxed);
                    return true;
                }
            }
        }

        UINT64 cpuVa = titleVa;
        MEMORY_BASIC_INFORMATION mbi{};
        bool isDemandReserve = false;
        bool isWritableMapping = false;
        std::array<MEMORY_BASIC_INFORMATION, kMaxCoalesceSubRegions + 4u> queriedSpans{};
        size_t queriedCount = 0u;
        auto doVirtualQuery = [&](UINT64 va, MEMORY_BASIC_INFORMATION& info) noexcept -> bool {
            for (size_t qi = 0u; qi < queriedCount; ++qi) {
                const auto& cached = queriedSpans[qi];
                const UINT64 begin = static_cast<UINT64>(reinterpret_cast<uintptr_t>(cached.BaseAddress));
                if (va >= begin && va - begin < static_cast<UINT64>(cached.RegionSize)) {
                    info = cached;
                    return true;
                }
            }
            virtualQueries_.fetch_add(1ull, std::memory_order_relaxed);
            if (::VirtualQuery(reinterpret_cast<const void*>(static_cast<uintptr_t>(va)), &info, sizeof(info)) == 0u) {
                return false;
            }
            if (queriedCount < queriedSpans.size()) {
                queriedSpans[queriedCount++] = info;
            }
            return true;
        };
        auto queryCommitted = [&](UINT64 va, MEMORY_BASIC_INFORMATION& info, bool& outWritable) noexcept -> bool {
            outWritable = false;
            if (va < kMinValidVa || va > kMaxPtrVa - 4ull) {
                return false;
            }
            if (!doVirtualQuery(va, info)) {
                return false;
            }
            if (info.State != MEM_COMMIT || info.RegionSize < 4u) {
                return false;
            }
            outWritable = uma_root_detail::IsWritableUmaProtect(info.Protect);
            return (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV)
                ? outWritable
                : uma_root_detail::IsReadableUmaProtect(info.Protect);
        };
        auto queryDemandReserve = [&](UINT64 va, MEMORY_BASIC_INFORMATION& info, bool& outWritable) noexcept -> bool {
            outWritable = false;
            if (va < kMinValidVa || va > kMaxPtrVa - 4ull) {
                return false;
            }
            if (!doVirtualQuery(va, info)) {
                return false;
            }
            if (info.State != MEM_RESERVE || info.RegionSize < 4u) {
                return false;
            }
            if ((info.AllocationProtect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
                return false;
            }
            if (info.AllocationProtect != 0u) {
                outWritable = uma_root_detail::IsWritableUmaProtect(info.AllocationProtect);
                return (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV)
                    ? outWritable
                    : uma_root_detail::IsReadableUmaProtect(info.AllocationProtect);
            }
            outWritable = true;
            return true;
        };
        auto tryAcceptXmemConfirmed = [&](UINT64 queryVa) noexcept -> bool {
            UINT64 fastCpuVa = queryVa;
            if (uma_root_detail::QueryUmaRange(queryVa, 4u, &fastCpuVa) != MEM_COMMIT) {
                return false;
            }
            const UINT64 candidateVa = fastCpuVa ? fastCpuVa : queryVa;
            if (candidateVa < kMinValidVa || (candidateVa & alignMask) != 0ull || candidateVa > kMaxPtrVa - 4ull) {
                return false;
            }
            if (queryCommitted(candidateVa, mbi, isWritableMapping)) {
                cpuVa = candidateVa;
                isDemandReserve = false;
                return true;
            }
            if (queryDemandReserve(candidateVa, mbi, isWritableMapping)) {
                cpuVa = candidateVa;
                isDemandReserve = true;
                return true;
            }
            return false;
        };

        if (!queryCommitted(cpuVa, mbi, isWritableMapping)) {
            if (!tryAcceptXmemConfirmed(titleVa)) {
                const UINT64 aliasedVa = uma_root_detail::TranslateUmaAliasVa(titleVa);
                if (aliasedVa >= kMinValidVa && aliasedVa != titleVa && (aliasedVa & alignMask) == 0ull &&
                    aliasedVa <= kMaxPtrVa - 4ull) {
                    if (queryCommitted(aliasedVa, mbi, isWritableMapping)) {
                        cpuVa = aliasedVa;
                        isDemandReserve = false;
                    } else if (!tryAcceptXmemConfirmed(aliasedVa)) {
                        if (!isBoundsRecovery || !queryDemandReserve(aliasedVa, mbi, isWritableMapping)) {
                            return false;
                        }
                        cpuVa = aliasedVa;
                        isDemandReserve = true;
                    }
                } else if (isBoundsRecovery && queryDemandReserve(titleVa, mbi, isWritableMapping)) {
                    cpuVa = titleVa;
                    isDemandReserve = true;
                } else {
                    return false;
                }
            }
        }

        // If titleVa resolved via an alias to a different cpuVa, check the L2 cache for cpuVa
        // before allocating a new GPU backing buffer, and cache the alias range for future hits.
        if (cpuVa != titleVa) {
            std::shared_ptr<PoolEntryData> hitEntry;
            if (TryLookupByCpuVaShared(device, cpuVa, needWritable, effectiveMinBytes, currentEpoch, hitEntry)) {
                if (FinalizeExistingEntryHit(
                        registryKey, registryEpoch, device, titleVa, cpuVa,
                        paramType, currentEpoch, hitEntry, out, /*publishAlias=*/true)) {
                    return true;
                }
            }
        }

        const UINT64 regionBegin = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
        const UINT64 regionSize = static_cast<UINT64>(mbi.RegionSize);
        if (regionSize == 0ull || regionSize > kMaxPtrVa - regionBegin) {
            return false;
        }
        const UINT64 regionEnd = regionBegin + regionSize;
        if (cpuVa < regionBegin || cpuVa + 4ull > regionEnd) {
            return false;
        }

        // For committed CPU-only Root CBVs not covered by any GPU-written entry, serve directly
        // from the persistent UPLOAD ring without allocating a 4 MiB DEFAULT VRAM tile.
        if (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV && !isDemandReserve && (cpuVa & 255ull) == 0ull) {
            const UINT64 titleOffset = cpuVa - regionBegin;
            const UINT64 spanTitleBase = (titleVa >= titleOffset) ? (titleVa - titleOffset) : titleVa;
            const UINT64 spanCpuBase = (titleVa >= titleOffset) ? regionBegin : cpuVa;
            const UINT64 spanSize = (titleVa >= titleOffset) ? regionSize : (regionEnd - cpuVa);
            const UINT64 cbvBytes = (std::min)(regionEnd - cpuVa, kMaxCbvBytes);
            if (ResolveCpuCbvFromUploadRing(device, currentEpoch, cpuVa, cbvBytes, out)) {
                RecordCbvSpanCache(device, currentEpoch, spanTitleBase, spanCpuBase, spanSize);
                return true;
            }
        }

        // Serialize cold creation only within the same CPU tile. Recheck after
        // claiming it so concurrent recording threads never upload duplicate backing.
        std::unique_lock<std::mutex> creationLock(
            creationLocks_[(cpuVa / tileBytes_) % creationLocks_.size()]);
        {
            std::shared_ptr<PoolEntryData> sharedEntry;
            UINT64 resolvedCpuVa = titleVa;
            if (TryFastLookupSharedEntry(
                    device, titleVa, needWritable, effectiveMinBytes, alignMask, currentEpoch,
                    sharedEntry, resolvedCpuVa)) {
                creationLock.unlock();
                if (FinalizeExistingEntryHit(
                        registryKey, registryEpoch, device, titleVa, resolvedCpuVa,
                        paramType, currentEpoch, sharedEntry, out, /*publishAlias=*/false)) {
                    return true;
                }
            } else if (cpuVa != titleVa) {
                std::shared_ptr<PoolEntryData> hitEntry;
                if (TryLookupByCpuVaShared(device, cpuVa, needWritable, effectiveMinBytes, currentEpoch, hitEntry)) {
                    creationLock.unlock();
                    if (FinalizeExistingEntryHit(
                            registryKey, registryEpoch, device, titleVa, cpuVa,
                            paramType, currentEpoch, hitEntry, out, /*publishAlias=*/true)) {
                        return true;
                    }
                }
            }
        }

        const UINT64 alignedReq = (effectiveMinBytes + (kMinTileBytes - 1ull)) & ~(kMinTileBytes - 1ull);
        const UINT64 desiredAhead = (std::max)(kMinTileBytes, alignedReq);
        const UINT64 tileMask = tileBytes_ - 1ull;
        UINT64 tileBase = cpuVa & ~tileMask;
        const UINT64 tileSpan = (std::max)(tileBytes_, alignedReq);
        UINT64 tileEnd = (tileBase <= kMaxPtrVa - tileSpan) ? (tileBase + tileSpan) : kMaxPtrVa;
        if (tileEnd > cpuVa && (tileEnd - cpuVa) < desiredAhead) {
            tileBase = cpuVa & ~(kMinTileBytes - 1ull);
            tileEnd = (tileBase <= kMaxPtrVa - tileSpan) ? (tileBase + tileSpan) : kMaxPtrVa;
        }

        struct CommittedSpan {
            UINT64 begin = 0ull;
            UINT64 end = 0ull;
        };
        std::array<CommittedSpan, kMaxCoalesceSubRegions + 1u> committedSpans{};
        UINT committedSpanCount = 0u;
        UINT64 effectiveRegionEnd = regionEnd;
        if (!isDemandReserve) {
            committedSpans[committedSpanCount++] = CommittedSpan{regionBegin, regionEnd};
        }
        const UINT64 requiredEnd = cpuVa + effectiveMinBytes;
        // A normal cold hit uses its single committed run (at most 1 VirtualQuery).
        // Only bounds recovery walks contiguous sub-regions up to the kernel's required minimum.
        if (isBoundsRecovery && mbi.AllocationBase != nullptr && effectiveRegionEnd < requiredEnd) {
            UINT64 walkAddr = effectiveRegionEnd;
            for (UINT sub = 0u; sub < kMaxCoalesceSubRegions && walkAddr < requiredEnd; ++sub) {
                MEMORY_BASIC_INFORMATION nextMbi{};
                if (!doVirtualQuery(walkAddr, nextMbi) ||
                    nextMbi.AllocationBase != mbi.AllocationBase ||
                    nextMbi.RegionSize == 0u ||
                    nextMbi.RegionSize > kMaxPtrVa - walkAddr) {
                    break;
                }
                const UINT64 nextBegin = static_cast<UINT64>(reinterpret_cast<uintptr_t>(nextMbi.BaseAddress));
                const UINT64 nextEnd = nextBegin + static_cast<UINT64>(nextMbi.RegionSize);
                if (nextBegin != walkAddr || nextEnd <= walkAddr) {
                    break;
                }
                if (nextMbi.State == MEM_COMMIT) {
                    const bool nextOk = isWritableMapping
                        ? uma_root_detail::IsWritableUmaProtect(nextMbi.Protect)
                        : uma_root_detail::IsReadableUmaProtect(nextMbi.Protect);
                    if (!nextOk) {
                        break;
                    }
                    if (committedSpanCount < committedSpans.size()) {
                        committedSpans[committedSpanCount++] = CommittedSpan{nextBegin, nextEnd};
                    }
                    effectiveRegionEnd = nextEnd;
                    walkAddr = nextEnd;
                } else if (nextMbi.State == MEM_RESERVE) {
                    if ((nextMbi.AllocationProtect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
                        break;
                    }
                    const bool nextProtOk = (nextMbi.AllocationProtect == 0u) ||
                        (isWritableMapping
                            ? uma_root_detail::IsWritableUmaProtect(nextMbi.AllocationProtect)
                            : uma_root_detail::IsReadableUmaProtect(nextMbi.AllocationProtect));
                    if (!nextProtOk) {
                        break;
                    }
                    effectiveRegionEnd = nextEnd;
                    walkAddr = nextEnd;
                } else {
                    break;
                }
            }
        }

        UINT64 chunkBegin = (std::max)(tileBase, regionBegin);
        UINT64 chunkEnd = (std::min)(tileEnd, effectiveRegionEnd);
        bool expandedScratchTail = false;
        if (isBoundsRecovery && (chunkEnd <= cpuVa || (chunkEnd - cpuVa) < effectiveMinBytes)) {
            const UINT64 expandedEnd = (cpuVa <= kMaxPtrVa - effectiveMinBytes)
                ? (cpuVa + effectiveMinBytes)
                : kMaxPtrVa;
            if (expandedEnd > chunkBegin && (expandedEnd - chunkBegin) <= kMaxBoundsExpandBytes) {
                chunkEnd = expandedEnd;
                expandedScratchTail = true;
            }
        }
        if (chunkEnd <= chunkBegin || cpuVa < chunkBegin || (chunkEnd - cpuVa) < effectiveMinBytes) {
            return false;
        }

        bool coalesceOverlaps = isBoundsRecovery;
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            if (ownerDevice_ != nullptr && ownerDevice_ != device) {
                RetireAllEntriesLocked();
                aliasRanges_.clear();
                epoch_.fetch_add(1ull, std::memory_order_acq_rel);
            }
            ownerDevice_ = device;

            auto nextIt = entries_.upper_bound(cpuVa);
            if (nextIt != entries_.begin()) {
                auto prevIt = std::prev(nextIt);
                const auto& prevEntry = *prevIt->second;
                const UINT64 prevBegin = prevEntry.cpuBase;
                const UINT64 prevEnd = prevBegin + prevEntry.sizeBytes;
                if (cpuVa >= prevBegin && cpuVa <= prevEnd && (prevEnd - cpuVa) >= effectiveMinBytes) {
                    if (needWritable && !prevEntry.writable) {
                        if (!isWritableMapping) {
                            return false;
                        }
                        prevIt->second->writable = true;
                    }
                    const auto sp = prevIt->second;
                    const UINT64 ep = epoch_.load(std::memory_order_acquire);
                    lock.unlock();
                    creationLock.unlock();
                    if (FinalizeExistingEntryHit(
                            registryKey, registryEpoch, device, titleVa, cpuVa,
                            paramType, ep, sp, out, /*publishAlias=*/true)) {
                        return true;
                    }
                    return false;
                }
                if (!coalesceOverlaps && prevEnd > chunkBegin) {
                    if (prevEnd <= cpuVa) {
                        chunkBegin = prevEnd;
                    } else {
                        coalesceOverlaps = true;
                    }
                }
            }
            if (!coalesceOverlaps && nextIt != entries_.end() && nextIt->second->cpuBase < chunkEnd) {
                chunkEnd = nextIt->second->cpuBase;
            }
            if (coalesceOverlaps) {
                const UINT64 maxMergedBytes = (std::min)(maxPoolBytes_ / 2ull, kMaxBoundsExpandBytes);
                auto it = entries_.upper_bound(chunkBegin);
                if (it != entries_.begin()) {
                    --it;
                }
                while (it != entries_.end()) {
                    const UINT64 eBegin = it->second->cpuBase;
                    const UINT64 eEnd = eBegin + it->second->sizeBytes;
                    if (eBegin >= chunkEnd) {
                        break;
                    }
                    if (eEnd > chunkBegin) {
                        if (eBegin < chunkBegin && (chunkEnd - eBegin) <= maxMergedBytes) {
                            chunkBegin = eBegin;
                        }
                        if (eEnd > chunkEnd && (eEnd - chunkBegin) <= maxMergedBytes) {
                            chunkEnd = eEnd;
                        }
                    }
                    ++it;
                }
            }
        }

        if (chunkEnd <= chunkBegin || cpuVa < chunkBegin || (chunkEnd - cpuVa) < effectiveMinBytes) {
            return false;
        }
        UINT64 chunkSize = chunkEnd - chunkBegin;
        if (chunkSize > maxPoolBytes_) {
            const UINT64 alignedStart = cpuVa & ~4095ull;
            chunkBegin = (std::max)(chunkBegin, alignedStart);
            chunkEnd = (std::min)(chunkEnd, chunkBegin + maxPoolBytes_);
            if (chunkEnd <= chunkBegin || (chunkEnd - cpuVa) < effectiveMinBytes) {
                return false;
            }
            chunkSize = chunkEnd - chunkBegin;
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;

        // Round physical backing up to 64 KiB and append a 64 KiB zeroed guard tail so
        // root-descriptor overruns near the logical UMA span boundary hit valid zeroed VRAM
        // instead of faulting the GPU SM warp MMU.
        constexpr UINT64 kGuardAlignBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        const UINT64 alignedChunkBytes =
            (chunkSize <= kMaxPtrVa - (kGuardAlignBytes - 1ull))
                ? ((chunkSize + (kGuardAlignBytes - 1ull)) & ~(kGuardAlignBytes - 1ull))
                : chunkSize;
        const UINT64 allocWidth =
            (alignedChunkBytes <= kMaxPtrVa - kGuardAlignBytes)
                ? (alignedChunkBytes + kGuardAlignBytes)
                : alignedChunkBytes;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = allocWidth;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        if (FAILED(device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(buffer.GetAddressOf()))) ||
            !buffer) {
            return false;
        }
        const D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = buffer->GetGPUVirtualAddress();
        if (baseGpuVa == 0ull || (baseGpuVa & 3ull) != 0ull) {
            return false;
        }
        static_cast<void>(buffer->SetName(L"Scarlett UMA compute root buffer"));

        std::array<UploadSlice, kMaxCoalesceSubRegions + 1u> uploads{};
        size_t uploadCount = 0u;
        std::array<CommittedSubSpan, kMaxCoalesceSubRegions + 1u> entryCommittedSpans{};
        UINT entryCommittedSpanCount = 0u;
        for (UINT si = 0u; si < committedSpanCount; ++si) {
            const UINT64 subBegin = (std::max)(committedSpans[si].begin, chunkBegin);
            const UINT64 subEnd = (std::min)(committedSpans[si].end, chunkEnd);
            if (subEnd <= subBegin) {
                continue;
            }
            if (entryCommittedSpanCount < entryCommittedSpans.size()) {
                entryCommittedSpans[entryCommittedSpanCount++] =
                    CommittedSubSpan{subBegin - chunkBegin, subEnd - subBegin};
            }
            SIZE_T firstNonZero = 0u;
            SIZE_T lastNonZeroEnd = 0u;
            if (!uma_root_detail::ScanNonZeroUmaSpanGuarded(
                    reinterpret_cast<const unsigned char*>(static_cast<uintptr_t>(subBegin)),
                    static_cast<SIZE_T>(subEnd - subBegin),
                    firstNonZero,
                    lastNonZeroEnd)) {
                return false;
            }
            if (lastNonZeroEnd > firstNonZero) {
                uploads[uploadCount++] = UploadSlice{
                    (subBegin - chunkBegin) + static_cast<UINT64>(firstNonZero),
                    static_cast<UINT64>(lastNonZeroEnd - firstNonZero)};
            }
        }
        if (uploadCount != 0u && !UploadUmaSlices(
                device, buffer.Get(), chunkBegin, std::span<const UploadSlice>(uploads.data(), uploadCount))) {
            return false;
        }
        const bool uploadedInitial = (uploadCount != 0u);

        try {
            auto entry = std::make_shared<PoolEntryData>();
            entry->cpuBase = chunkBegin;
            entry->sizeBytes = chunkSize;
            entry->gpuVa = baseGpuVa;
            entry->desc = buffer->GetDesc();
            entry->resource = std::move(buffer);
            entry->writable = isWritableMapping;
            entry->isDemandReserve = isDemandReserve && (entryCommittedSpanCount == 0u);
            entry->committedSpanCount = entryCommittedSpanCount;
            for (UINT si = 0u; si < entryCommittedSpanCount; ++si) {
                entry->committedSpans[si] = entryCommittedSpans[si];
            }
            if (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                const UINT64 alignedUavOff = (cpuVa - chunkBegin) & ~(kCoherencyPageBytes - 1ull);
                entry->gpuWrittenMinOffset.store(alignedUavOff, std::memory_order_release);
            }
            if (isWritableMapping && entryCommittedSpanCount > 0u) {
                const size_t numPages = static_cast<size_t>((chunkSize + kCoherencyPageBytes - 1ull) >> kCoherencyPageShift);
                entry->pageHashes.assign(numPages, 0ull);
                entry->pageHashValid.assign(numPages, 0u);
                const UINT64 gpuLimit = entry->gpuWrittenMinOffset.load(std::memory_order_relaxed);
                // Populate baseline hashes for committed pages below gpuLimit:
                // pages outside uploaded non-zero runs were proven all-zero by ScanNonZeroUmaSpanGuarded.
                for (UINT si = 0u; si < entryCommittedSpanCount; ++si) {
                    const UINT64 spanOff = entryCommittedSpans[si].offset;
                    const UINT64 spanEnd = (std::min)(spanOff + entryCommittedSpans[si].bytes, gpuLimit);
                    if (spanEnd <= spanOff) {
                        continue;
                    }
                    const size_t firstPage = static_cast<size_t>(spanOff >> kCoherencyPageShift);
                    const size_t lastPage = static_cast<size_t>((spanEnd - 1ull) >> kCoherencyPageShift);
                    for (size_t p = firstPage; p <= lastPage && p < numPages; ++p) {
                        const UINT64 pBegin = (std::max)(static_cast<UINT64>(p) << kCoherencyPageShift, spanOff);
                        const UINT64 pEnd = (std::min)((static_cast<UINT64>(p) + 1ull) << kCoherencyPageShift, spanEnd);
                        if (pEnd <= pBegin) {
                            continue;
                        }
                        bool overlapsUpload = false;
                        for (size_t ui = 0u; ui < uploadCount; ++ui) {
                            const UINT64 uBegin = uploads[ui].offset;
                            const UINT64 uEnd = uBegin + uploads[ui].bytes;
                            if (pBegin < uEnd && pEnd > uBegin) {
                                overlapsUpload = true;
                                break;
                            }
                        }
                        UINT64 h = 0ull;
                        if (!overlapsUpload) {
                            h = HashZeroBytes(static_cast<SIZE_T>(pEnd - pBegin));
                        } else if (!uma_root_detail::HashUmaBytesGuarded(
                                       reinterpret_cast<const void*>(static_cast<uintptr_t>(chunkBegin + pBegin)),
                                       static_cast<SIZE_T>(pEnd - pBegin), h)) {
                            continue;
                        }
                        entry->pageHashes[p] = h;
                        entry->pageHashValid[p] = 1u;
                    }
                }
            }

            std::unique_lock<std::shared_mutex> lock(mutex_);
            if (ownerDevice_ != nullptr && ownerDevice_ != device) {
                RetireAllEntriesLocked();
                aliasRanges_.clear();
                epoch_.fetch_add(1ull, std::memory_order_acq_rel);
            }
            ownerDevice_ = device;
            const UINT64 activeEpoch = epoch_.load(std::memory_order_acquire);

            // Re-check for a concurrent insert that already covers cpuVa.
            auto nextIt = entries_.upper_bound(cpuVa);
            if (nextIt != entries_.begin()) {
                auto prevIt = std::prev(nextIt);
                const UINT64 prevBegin = prevIt->second->cpuBase;
                const UINT64 prevEnd = prevBegin + prevIt->second->sizeBytes;
                if (cpuVa >= prevBegin && cpuVa <= prevEnd && (prevEnd - cpuVa) >= effectiveMinBytes &&
                    (!needWritable || prevIt->second->writable || isWritableMapping)) {
                    if (isWritableMapping) {
                        prevIt->second->writable = true;
                    }
                    const auto sp = prevIt->second;
                    lock.unlock();
                    creationLock.unlock();
                    return FinalizeExistingEntryHit(
                        registryKey, registryEpoch, device, titleVa, cpuVa,
                        paramType, activeEpoch, sp, out, /*publishAlias=*/true);
                }
            }

            bool retiredOverlap = false;
            {
                auto it = entries_.upper_bound(chunkBegin);
                if (it != entries_.begin()) {
                    --it;
                }
                while (it != entries_.end()) {
                    const UINT64 eBegin = it->second->cpuBase;
                    const UINT64 eEnd = eBegin + it->second->sizeBytes;
                    if (eBegin >= chunkEnd) {
                        break;
                    }
                    if (eEnd > chunkBegin) {
                        if (!coalesceOverlaps) {
                            return false;
                        }
                        // Preserve conservative GPU-written lower bound when coalescing overlapped entries.
                        const UINT64 oldGpuOff = it->second->gpuWrittenMinOffset.load(std::memory_order_acquire);
                        if (oldGpuOff < UINT64_MAX && eBegin + oldGpuOff >= chunkBegin) {
                            const UINT64 mappedOff = (eBegin + oldGpuOff - chunkBegin) & ~(kCoherencyPageBytes - 1ull);
                            LowerGpuWrittenOffset(*entry, mappedOff);
                        }
                        auto victim = std::move(it->second);
                        it = entries_.erase(it);
                        RetireEntryLocked(std::move(victim));
                        retiredOverlap = true;
                    } else {
                        ++it;
                    }
                }
            }

            while (totalBytes_ + chunkSize > maxPoolBytes_ && !entries_.empty()) {
                auto victimIt = entries_.begin();
                UINT64 victimSeq = victimIt->second->lastUsedSeq.load(std::memory_order_relaxed);
                for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                    const UINT64 seq = it->second->lastUsedSeq.load(std::memory_order_relaxed);
                    if (seq < victimSeq) {
                        victimIt = it;
                        victimSeq = seq;
                    }
                }
                auto victim = std::move(victimIt->second);
                entries_.erase(victimIt);
                RetireEntryLocked(std::move(victim));
                ++evictions_;
            }

            entry->epoch = activeEpoch;
            entry->lastUsedSeq.store(
                useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
                std::memory_order_relaxed);

            auto [insertedIt, inserted] = entries_.emplace(chunkBegin, entry);
            if (!inserted) {
                return false;
            }
            totalBytes_ += chunkSize;
            ++misses_;
            if (uploadedInitial) {
                ++initialUploads_;
            }
            if (isBoundsRecovery || expandedScratchTail || retiredOverlap) {
                boundsRecoveries_.fetch_add(1ull, std::memory_order_relaxed);
                if (outBoundsRecovered) {
                    *outBoundsRecovered = true;
                }
            }
            if (outCreatedNew) {
                *outCreatedNew = true;
            }
            lock.unlock();
            creationLock.unlock();
            RecordAliasAndTls(registryKey, registryEpoch, device, titleVa, cpuVa, entry, activeEpoch, true);
            FillResolved(*entry, cpuVa, out);
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        } catch (const std::length_error&) {
            return false;
        }
    }

    void InvalidateRange(UINT64 cpuBegin, UINT64 sizeBytes) noexcept
    {
        if (sizeBytes == 0ull) {
            return;
        }
        const UINT64 cpuEnd = (cpuBegin <= (UINT64_MAX - sizeBytes)) ? (cpuBegin + sizeBytes) : UINT64_MAX;
        std::unique_lock<std::shared_mutex> lock(mutex_);
        bool removedAny = false;
        auto it = entries_.upper_bound(cpuBegin);
        if (it != entries_.begin()) {
            --it;
        }
        while (it != entries_.end()) {
            const UINT64 entryBegin = it->second->cpuBase;
            const UINT64 entryEnd = entryBegin + it->second->sizeBytes;
            if (entryBegin >= cpuEnd) {
                break;
            }
            if (entryEnd > cpuBegin) {
                auto victim = std::move(it->second);
                it = entries_.erase(it);
                RetireEntryLocked(std::move(victim));
                removedAny = true;
            } else {
                ++it;
            }
        }
        if (removedAny) {
            aliasRanges_.clear();
            epoch_.fetch_add(1ull, std::memory_order_acq_rel);
        }
        {
            std::lock_guard<std::mutex> cbvLock(cbvMutex_);
            for (auto& span : cbvSpanCache_) {
                if (span.sizeBytes > 0ull &&
                    span.cpuBase < cpuEnd &&
                    span.cpuBase + span.sizeBytes > cpuBegin) {
                    span = {};
                }
            }
            for (auto& entry : cbvRingCache_) {
                if (entry.bytes > 0ull &&
                    entry.cpuVa < cpuEnd &&
                    entry.cpuVa + entry.bytes > cpuBegin) {
                    entry = {};
                }
            }
        }
    }

    void InvalidateAll() noexcept
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        RetireAllEntriesLocked();
        aliasRanges_.clear();
        epoch_.fetch_add(1ull, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> cbvLock(cbvMutex_);
            cbvSpanCache_ = {};
            cbvRingCache_ = {};
        }
    }

    void DrainRetired() noexcept
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        retiredEntries_.clear();
        retiredBytes_ = 0ull;
    }

    UINT64 GetEpoch() const noexcept
    {
        return epoch_.load(std::memory_order_acquire);
    }

    void Clear() noexcept
    {
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            for (auto& kv : entries_) {
                if (kv.second) {
                    kv.second->evicted.store(true, std::memory_order_release);
                }
            }
            entries_.clear();
            aliasRanges_.clear();
            retiredEntries_.clear();
            retiredBytes_ = 0ull;
            totalBytes_ = 0ull;
            ownerDevice_ = nullptr;
            epoch_.fetch_add(1ull, std::memory_order_acq_rel);
        }
        {
            std::lock_guard<std::mutex> cbvLock(cbvMutex_);
            cbvSpanCache_ = {};
            cbvRingCache_ = {};
            if (cbvRingBuffer_ && cbvRingMapped_) {
                const D3D12_RANGE emptyRange{0u, 0u};
                cbvRingBuffer_->Unmap(0u, &emptyRange);
            }
            cbvRingMapped_ = nullptr;
            cbvRingBuffer_.Reset();
            cbvRingDevice_.Reset();
            cbvRingGpuBase_ = 0ull;
            cbvRingCapacity_ = 0ull;
            cbvRingCursor_ = 0ull;
            cbvRetiredSegments_.clear();
            cbvRetiredBytes_ = 0ull;
        }
        {
            std::lock_guard<std::mutex> lock(uploadMutex_);
            if (uploadStaging_ && uploadStagingMapped_) {
                const D3D12_RANGE emptyRange{0u, 0u};
                uploadStaging_->Unmap(0u, &emptyRange);
            }
            uploadStagingMapped_ = nullptr;
            uploadStaging_.Reset();
            uploadStagingCapacity_ = 0ull;
            uploadList_.Reset();
            uploadAllocator_.Reset();
            uploadFence_.Reset();
            uploadQueue_.Reset();
            uploadDevice_.Reset();
            uploadFenceValue_ = 0ull;
            if (uploadEvent_) {
                ::CloseHandle(uploadEvent_);
                uploadEvent_ = nullptr;
            }
        }
    }

    Stats GetStats() const noexcept
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return Stats{
            static_cast<UINT64>(entries_.size()),
            totalBytes_,
            hits_.load(std::memory_order_relaxed),
            misses_,
            initialUploads_,
            evictions_,
            virtualQueries_.load(std::memory_order_relaxed),
            static_cast<UINT64>(retiredEntries_.size()),
            boundsRecoveries_.load(std::memory_order_relaxed),
            cpuRefreshes_.load(std::memory_order_relaxed),
        };
    }

private:
    struct UploadSlice {
        UINT64 offset = 0ull;
        UINT64 bytes = 0ull;
    };

    struct CommittedSubSpan {
        UINT64 offset = 0ull;
        UINT64 bytes = 0ull;
    };

    struct PoolEntryData {
        UINT64 cpuBase = 0ull;
        UINT64 sizeBytes = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        D3D12_RESOURCE_DESC desc{};
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        bool writable = false;
        bool isDemandReserve = false;
        UINT64 epoch = 0ull;
        std::atomic<UINT64> lastUsedSeq{0ull};
        std::atomic<bool> evicted{false};
        std::atomic<UINT64> gpuWrittenMinOffset{UINT64_MAX};
        UINT committedSpanCount = 0u;
        std::array<CommittedSubSpan, kMaxCoalesceSubRegions + 1u> committedSpans{};
        std::mutex coherencyMutex;
        std::vector<UINT64> pageHashes;
        std::vector<uint8_t> pageHashValid;
    };

    struct AliasRange {
        UINT64 titleBase = 0ull;
        UINT64 sizeBytes = 0ull;
        UINT64 cpuBase = 0ull;
    };

    struct RetiredEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        UINT64 sizeBytes = 0ull;
    };

    struct CbvSpanEntry {
        ID3D12Device* device = nullptr;
        UINT64 epoch = 0ull;
        UINT64 titleBase = 0ull;
        UINT64 cpuBase = 0ull;
        UINT64 sizeBytes = 0ull;
    };

    struct CbvRingCacheEntry {
        ID3D12Device* device = nullptr;
        UINT64 epoch = 0ull;
        UINT64 cpuVa = 0ull;
        UINT64 bytes = 0ull;
        UINT64 contentHash = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        UINT64 paddedBytes = 0ull;
        D3D12_RESOURCE_DESC desc{};
    };

    struct TlsSlot {
        const UmaRootBufferPool* pool = nullptr;
        const void* registryKey = nullptr;
        UINT64 registryEpoch = 0ull;
        ID3D12Device* device = nullptr;
        UINT64 epoch = 0ull;
        UINT64 titleBase = 0ull;
        UINT64 sizeBytes = 0ull;
        UINT64 cpuBase = 0ull;
        std::weak_ptr<PoolEntryData> entry;
    };

    struct TlsSet {
        TlsSlot ways[2]{};
        uint8_t nextVictim = 0u;
    };

    static constexpr size_t kTlsSetCount = 128u;
    static constexpr size_t kCbvCacheSize = 64u;

    static std::array<TlsSet, kTlsSetCount>& TlsCache() noexcept
    {
        static thread_local std::array<TlsSet, kTlsSetCount> s_cache{};
        return s_cache;
    }

    size_t TlsSetIndex(UINT64 va) const noexcept
    {
        const UINT64 h = (va >> 18u) ^ (static_cast<UINT64>(reinterpret_cast<uintptr_t>(this)) >> 4u);
        return static_cast<size_t>((h * 0x9E3779B97F4A7C15ull) >> 57u) & (kTlsSetCount - 1u);
    }

    static UINT64 ResolveConfiguredMaxPoolBytes() noexcept
    {
        wchar_t buf[32]{};
        const DWORD n = ::GetEnvironmentVariableW(L"PC_COMPAT_D3D12_COMPUTE_UMA_POOL_MB", buf, 32u);
        if (n > 0u && n < 32u) {
            const unsigned long mb = std::wcstoul(buf, nullptr, 10);
            if (mb >= 64ul && mb <= 1024ul) {
                return static_cast<UINT64>(mb) * 1024ull * 1024ull;
            }
        }
        return 512ull * 1024ull * 1024ull;
    }

    static UINT64 ComputeZeroSpanHash(SIZE_T byteCount) noexcept
    {
        if (byteCount == 0u) {
            return 0xCBF29CE484222325ull;
        }
        UINT64 h = 0x9E3779B97F4A7C15ull ^ (static_cast<UINT64>(byteCount) * 0xBF58476D1CE4E5B9ull);
        SIZE_T i = 0u;
        for (; i + sizeof(UINT64) <= byteCount; i += sizeof(UINT64)) {
            h ^= 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u);
            h *= 0x94D049BB133111EBull;
        }
        if (i < byteCount) {
            h ^= 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u);
            h *= 0x94D049BB133111EBull;
        }
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return h;
    }

    static UINT64 HashZeroBytes(SIZE_T byteCount) noexcept
    {
        if (byteCount == kCoherencyPageBytes) {
            static const UINT64 s_zeroPageHash = ComputeZeroSpanHash(kCoherencyPageBytes);
            return s_zeroPageHash;
        }
        return ComputeZeroSpanHash(byteCount);
    }

    static void LowerGpuWrittenOffset(PoolEntryData& entry, UINT64 newOffset) noexcept
    {
        UINT64 cur = entry.gpuWrittenMinOffset.load(std::memory_order_acquire);
        while (newOffset < cur &&
               !entry.gpuWrittenMinOffset.compare_exchange_weak(
                   cur, newOffset, std::memory_order_acq_rel, std::memory_order_acquire)) {
        }
    }

    static UINT64 ComputeCommittedBytesFromOffset(
        const PoolEntryData& entry,
        UINT64 offset,
        UINT64 maxEndOffset) noexcept
    {
        for (UINT si = 0u; si < entry.committedSpanCount; ++si) {
            const UINT64 sBegin = entry.committedSpans[si].offset;
            const UINT64 sEnd = sBegin + entry.committedSpans[si].bytes;
            if (offset >= sBegin && offset < sEnd) {
                const UINT64 clampedEnd = (std::min)(sEnd, maxEndOffset);
                return (clampedEnd > offset) ? (clampedEnd - offset) : 0ull;
            }
        }
        return 0ull;
    }

    void RefreshCpuUpdatedSrvRange(
        ID3D12Device* device,
        PoolEntryData& entry,
        UINT64 startOffset,
        UINT64 maxExclusiveOffset) noexcept
    {
        if (!device || !entry.resource || !entry.writable || entry.isDemandReserve ||
            entry.committedSpanCount == 0u) {
            return;
        }
        if (startOffset >= entry.sizeBytes ||
            startOffset >= entry.gpuWrittenMinOffset.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> coherencyLock(entry.coherencyMutex);
        const UINT64 gpuLimit = (std::min)(
            maxExclusiveOffset,
            entry.gpuWrittenMinOffset.load(std::memory_order_acquire));
        if (startOffset >= gpuLimit || startOffset >= entry.sizeBytes) {
            return;
        }
        const size_t numPages = static_cast<size_t>(
            (entry.sizeBytes + kCoherencyPageBytes - 1ull) >> kCoherencyPageShift);
        if (entry.pageHashes.size() < numPages || entry.pageHashValid.size() < numPages) {
            try {
                entry.pageHashes.resize(numPages, 0ull);
                entry.pageHashValid.resize(numPages, 0u);
            } catch (const std::bad_alloc&) {
                return;
            }
        }
        const UINT64 checkEnd = (std::min)({entry.sizeBytes, gpuLimit, startOffset + kSrvRefreshWindowBytes});
        if (checkEnd <= startOffset) {
            return;
        }

        struct PendingPageHash {
            size_t pageIdx = 0u;
            UINT64 hash = 0ull;
        };
        std::array<UploadSlice, 64u> dirtySlices{};
        size_t dirtySliceCount = 0u;
        std::array<PendingPageHash, 64u> pendingHashes{};
        size_t pendingHashCount = 0u;

        auto flushDirtyBatch = [&]() noexcept {
            if (dirtySliceCount == 0u) {
                return;
            }
            if (UploadUmaSlices(
                    device, entry.resource.Get(), entry.cpuBase,
                    std::span<const UploadSlice>(dirtySlices.data(), dirtySliceCount))) {
                for (size_t i = 0u; i < pendingHashCount; ++i) {
                    entry.pageHashes[pendingHashes[i].pageIdx] = pendingHashes[i].hash;
                    entry.pageHashValid[pendingHashes[i].pageIdx] = 1u;
                }
                cpuRefreshes_.fetch_add(1ull, std::memory_order_relaxed);
            }
            dirtySliceCount = 0u;
            pendingHashCount = 0u;
        };

        for (UINT si = 0u; si < entry.committedSpanCount; ++si) {
            const UINT64 sBegin = (std::max)(entry.committedSpans[si].offset, startOffset & ~(kCoherencyPageBytes - 1ull));
            const UINT64 sEnd = (std::min)(entry.committedSpans[si].offset + entry.committedSpans[si].bytes, checkEnd);
            if (sEnd <= sBegin) {
                continue;
            }
            const size_t firstPage = static_cast<size_t>(sBegin >> kCoherencyPageShift);
            const size_t lastPage = static_cast<size_t>((sEnd - 1ull) >> kCoherencyPageShift);
            for (size_t p = firstPage; p <= lastPage && p < numPages; ++p) {
                const UINT64 pBegin = (std::max)(static_cast<UINT64>(p) << kCoherencyPageShift, sBegin);
                const UINT64 pEnd = (std::min)((static_cast<UINT64>(p) + 1ull) << kCoherencyPageShift, sEnd);
                if (pEnd <= pBegin) {
                    continue;
                }
                UINT64 curHash = 0ull;
                if (!uma_root_detail::HashUmaBytesGuarded(
                        reinterpret_cast<const void*>(static_cast<uintptr_t>(entry.cpuBase + pBegin)),
                        static_cast<SIZE_T>(pEnd - pBegin), curHash)) {
                    continue;
                }
                if (entry.pageHashValid[p] != 0u && entry.pageHashes[p] == curHash) {
                    continue;
                }
                if (pendingHashCount == pendingHashes.size() ||
                    (dirtySliceCount == dirtySlices.size() &&
                     (dirtySliceCount == 0u ||
                      dirtySlices[dirtySliceCount - 1u].offset + dirtySlices[dirtySliceCount - 1u].bytes != pBegin))) {
                    flushDirtyBatch();
                }
                if (dirtySliceCount > 0u &&
                    dirtySlices[dirtySliceCount - 1u].offset + dirtySlices[dirtySliceCount - 1u].bytes == pBegin) {
                    dirtySlices[dirtySliceCount - 1u].bytes += (pEnd - pBegin);
                } else {
                    dirtySlices[dirtySliceCount++] = UploadSlice{pBegin, pEnd - pBegin};
                }
                pendingHashes[pendingHashCount++] = PendingPageHash{p, curHash};
            }
        }
        flushDirtyBatch();
    }

    bool TryLookupCbvSpanCache(
        ID3D12Device* device,
        UINT64 currentEpoch,
        UINT64 titleVa,
        UINT64& outCpuVa,
        UINT64& outCommittedEnd) noexcept
    {
        std::lock_guard<std::mutex> lock(cbvMutex_);
        for (const auto& s : cbvSpanCache_) {
            if (s.device == device && s.epoch == currentEpoch && s.sizeBytes > 0ull &&
                titleVa >= s.titleBase && titleVa < s.titleBase + s.sizeBytes) {
                const UINT64 off = titleVa - s.titleBase;
                outCpuVa = s.cpuBase + off;
                outCommittedEnd = s.cpuBase + s.sizeBytes;
                return true;
            }
        }
        return false;
    }

    void RecordCbvSpanCache(
        ID3D12Device* device,
        UINT64 currentEpoch,
        UINT64 titleBase,
        UINT64 cpuBase,
        UINT64 sizeBytes) noexcept
    {
        if (!device || sizeBytes == 0ull) {
            return;
        }
        std::lock_guard<std::mutex> lock(cbvMutex_);
        for (auto& s : cbvSpanCache_) {
            if (s.device == device && s.epoch == currentEpoch && s.titleBase == titleBase) {
                s.cpuBase = cpuBase;
                s.sizeBytes = sizeBytes;
                return;
            }
        }
        const size_t idx = cbvSpanCursor_++ % cbvSpanCache_.size();
        cbvSpanCache_[idx] = CbvSpanEntry{device, currentEpoch, titleBase, cpuBase, sizeBytes};
    }

    bool ResolveCpuCbvFromUploadRing(
        ID3D12Device* device,
        UINT64 currentEpoch,
        UINT64 cpuVa,
        UINT64 cbvBytes,
        ResolvedRootGpuVa& out) noexcept
    {
        if (!device || cbvBytes == 0ull || (cpuVa & 255ull) != 0ull) {
            return false;
        }
        const UINT64 clampedBytes = (std::min)(cbvBytes, kMaxCbvBytes);
        UINT64 contentHash = 0ull;
        if (!uma_root_detail::HashUmaBytesGuarded(
                reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuVa)),
                static_cast<SIZE_T>(clampedBytes), contentHash)) {
            return false;
        }
        const UINT64 paddedBytes = (clampedBytes + 255ull) & ~255ull;
        const size_t cacheIdx = static_cast<size_t>(((cpuVa >> 8u) * 0x9E3779B97F4A7C15ull) >> 58u) & (kCbvCacheSize - 1u);

        std::lock_guard<std::mutex> lock(cbvMutex_);
        auto& cached = cbvRingCache_[cacheIdx];
        if (cached.device == device && cached.epoch == currentEpoch &&
            cached.cpuVa == cpuVa && cached.bytes == clampedBytes &&
            cached.contentHash == contentHash && cached.resource && cached.gpuVa != 0ull) {
            out.resource = cached.resource;
            out.gpuVirtualAddress = cached.gpuVa;
            out.remainingBytes = cached.paddedBytes;
            out.desc = cached.desc;
            out.isUmaPoolBacked = false;
            return true;
        }

        if (cbvRingDevice_.Get() != device || !cbvRingBuffer_ || !cbvRingMapped_ ||
            cbvRingCursor_ + paddedBytes > cbvRingCapacity_) {
            if (cbvRingBuffer_) {
                if (cbvRingMapped_) {
                    const D3D12_RANGE emptyRange{0u, 0u};
                    cbvRingBuffer_->Unmap(0u, &emptyRange);
                    cbvRingMapped_ = nullptr;
                }
                // Defer-retire the previous UPLOAD ring segment so in-flight GPU draws keep it alive.
                try {
                    cbvRetiredBytes_ += cbvRingCapacity_;
                    cbvRetiredSegments_.push_back(RetiredEntry{std::move(cbvRingBuffer_), cbvRingCapacity_});
                    const UINT64 maxCbvRetireBytes = 64ull * 1024ull * 1024ull;
                    while (cbvRetiredSegments_.size() > 16u ||
                           (cbvRetiredSegments_.size() > 4u && cbvRetiredBytes_ > maxCbvRetireBytes)) {
                        cbvRetiredBytes_ = (cbvRetiredBytes_ >= cbvRetiredSegments_.front().sizeBytes)
                            ? (cbvRetiredBytes_ - cbvRetiredSegments_.front().sizeBytes)
                            : 0ull;
                        cbvRetiredSegments_.erase(cbvRetiredSegments_.begin());
                    }
                } catch (const std::bad_alloc&) {
                }
            }
            cbvRingBuffer_.Reset();
            cbvRingDevice_.Reset();
            cbvRingGpuBase_ = 0ull;
            cbvRingCapacity_ = 0ull;
            cbvRingCursor_ = 0ull;

            const UINT64 segBytes = (std::max)(kCbvRingSegmentBytes, paddedBytes);
            D3D12_HEAP_PROPERTIES uploadHeap{};
            uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
            uploadHeap.CreationNodeMask = 1u;
            uploadHeap.VisibleNodeMask = 1u;
            D3D12_RESOURCE_DESC ringDesc{};
            ringDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            ringDesc.Width = segBytes;
            ringDesc.Height = 1u;
            ringDesc.DepthOrArraySize = 1u;
            ringDesc.MipLevels = 1u;
            ringDesc.Format = DXGI_FORMAT_UNKNOWN;
            ringDesc.SampleDesc = {1u, 0u};
            ringDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ringDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

            Microsoft::WRL::ComPtr<ID3D12Resource> newRing;
            if (FAILED(device->CreateCommittedResource(
                    &uploadHeap, D3D12_HEAP_FLAG_NONE, &ringDesc,
                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                    IID_PPV_ARGS(newRing.GetAddressOf()))) ||
                !newRing) {
                return false;
            }
            const D3D12_GPU_VIRTUAL_ADDRESS gpuBase = newRing->GetGPUVirtualAddress();
            if (gpuBase == 0ull || (gpuBase & 255ull) != 0ull) {
                return false;
            }
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0u, 0u};
            if (FAILED(newRing->Map(0u, &noRead, &mapped)) || !mapped) {
                return false;
            }
            cbvRingBuffer_ = std::move(newRing);
            cbvRingDevice_ = device;
            cbvRingMapped_ = mapped;
            cbvRingGpuBase_ = gpuBase;
            cbvRingCapacity_ = segBytes;
            cbvRingCursor_ = 0ull;
            cbvRingDesc_ = cbvRingBuffer_->GetDesc();
        }

        const UINT64 sliceOffset = cbvRingCursor_;
        auto* dst = static_cast<unsigned char*>(cbvRingMapped_) + sliceOffset;
        if (!uma_root_detail::CopyUmaBytesGuarded(
                dst,
                reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuVa)),
                static_cast<SIZE_T>(clampedBytes))) {
            return false;
        }
        if (paddedBytes > clampedBytes) {
            std::memset(dst + clampedBytes, 0, static_cast<size_t>(paddedBytes - clampedBytes));
        }
        cbvRingCursor_ += paddedBytes;
        cpuRefreshes_.fetch_add(1ull, std::memory_order_relaxed);

        const D3D12_GPU_VIRTUAL_ADDRESS sliceGpuVa = cbvRingGpuBase_ + sliceOffset;
        cached.device = device;
        cached.epoch = currentEpoch;
        cached.cpuVa = cpuVa;
        cached.bytes = clampedBytes;
        cached.contentHash = contentHash;
        cached.resource = cbvRingBuffer_;
        cached.gpuVa = sliceGpuVa;
        cached.paddedBytes = paddedBytes;
        cached.desc = cbvRingDesc_;

        out.resource = cbvRingBuffer_;
        out.gpuVirtualAddress = sliceGpuVa;
        out.remainingBytes = paddedBytes;
        out.desc = cbvRingDesc_;
        out.isUmaPoolBacked = false;
        return true;
    }

    bool FinalizeExistingEntryHit(
        const void* registryKey,
        UINT64 registryEpoch,
        ID3D12Device* device,
        UINT64 titleVa,
        UINT64 cpuVa,
        D3D12_ROOT_PARAMETER_TYPE paramType,
        UINT64 currentEpoch,
        const std::shared_ptr<PoolEntryData>& sp,
        ResolvedRootGpuVa& out,
        bool publishAlias) noexcept
    {
        if (!sp) {
            return false;
        }
        const UINT64 offset = cpuVa - sp->cpuBase;
        const UINT64 gpuMin = sp->gpuWrittenMinOffset.load(std::memory_order_acquire);
        if (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            if (offset < gpuMin) {
                if (sp->writable && !sp->isDemandReserve) {
                    RefreshCpuUpdatedSrvRange(device, *sp, offset, gpuMin);
                }
                LowerGpuWrittenOffset(*sp, offset & ~(kCoherencyPageBytes - 1ull));
            }
            RecordAliasAndTls(registryKey, registryEpoch, device, titleVa, cpuVa, sp, currentEpoch, publishAlias);
            FillResolved(*sp, cpuVa, out);
            return true;
        }
        if (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            if (offset < gpuMin && sp->writable && !sp->isDemandReserve) {
                RefreshCpuUpdatedSrvRange(device, *sp, offset, gpuMin);
            }
            RecordAliasAndTls(registryKey, registryEpoch, device, titleVa, cpuVa, sp, currentEpoch, publishAlias);
            FillResolved(*sp, cpuVa, out);
            return true;
        }
        // D3D12_ROOT_PARAMETER_TYPE_CBV:
        if ((cpuVa & 255ull) != 0ull) {
            return false;
        }
        // GPU-written, read-only, or demand-reserve ranges must read directly from the pool's GPU buffer.
        if (offset >= gpuMin || !sp->writable || sp->isDemandReserve) {
            RecordAliasAndTls(registryKey, registryEpoch, device, titleVa, cpuVa, sp, currentEpoch, publishAlias);
            FillResolved(*sp, cpuVa, out);
            return true;
        }
        // CPU-writable non-GPU-written CBV inside an existing pool entry: serve fresh bytes from upload ring.
        const UINT64 committedBytes = ComputeCommittedBytesFromOffset(*sp, offset, (std::min)(sp->sizeBytes, gpuMin));
        if (committedBytes > 0ull &&
            ResolveCpuCbvFromUploadRing(device, currentEpoch, cpuVa, committedBytes, out)) {
            return true;
        }
        RecordAliasAndTls(registryKey, registryEpoch, device, titleVa, cpuVa, sp, currentEpoch, publishAlias);
        FillResolved(*sp, cpuVa, out);
        return true;
    }

    bool TryLookupByCpuVaShared(
        ID3D12Device* device,
        UINT64 cpuVa,
        bool needWritable,
        UINT64 minRequiredBytes,
        UINT64 currentEpoch,
        std::shared_ptr<PoolEntryData>& outEntry) noexcept
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        if (ownerDevice_ != device || entries_.empty()) {
            return false;
        }
        auto nextIt = entries_.upper_bound(cpuVa);
        if (nextIt == entries_.begin()) {
            return false;
        }
        auto prevIt = std::prev(nextIt);
        const auto& sp = prevIt->second;
        if (!sp || sp->evicted.load(std::memory_order_acquire) || sp->epoch != currentEpoch) {
            return false;
        }
        if (cpuVa < sp->cpuBase || cpuVa > sp->cpuBase + sp->sizeBytes ||
            (sp->cpuBase + sp->sizeBytes - cpuVa) < minRequiredBytes) {
            return false;
        }
        if (needWritable && !sp->writable) {
            return false;
        }
        sp->lastUsedSeq.store(
            useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
            std::memory_order_relaxed);
        hits_.fetch_add(1ull, std::memory_order_relaxed);
        outEntry = sp;
        return true;
    }

    bool TryFastLookupSharedEntry(
        ID3D12Device* device,
        UINT64 titleVa,
        bool needWritable,
        UINT64 minRequiredBytes,
        UINT64 alignMask,
        UINT64 currentEpoch,
        std::shared_ptr<PoolEntryData>& outEntry,
        UINT64& outCpuVa) noexcept
    {
        outEntry.reset();
        outCpuVa = titleVa;
        std::shared_lock<std::shared_mutex> lock(mutex_);
        if (ownerDevice_ != device || entries_.empty()) {
            return false;
        }
        auto findInEntries = [&](UINT64 queryCpuVa) noexcept -> std::shared_ptr<PoolEntryData> {
            if ((queryCpuVa & alignMask) != 0ull) {
                return nullptr;
            }
            auto nextIt = entries_.upper_bound(queryCpuVa);
            if (nextIt == entries_.begin()) {
                return nullptr;
            }
            auto prevIt = std::prev(nextIt);
            const auto& cand = prevIt->second;
            if (!cand || cand->evicted.load(std::memory_order_acquire) || cand->epoch != currentEpoch) {
                return nullptr;
            }
            if (queryCpuVa < cand->cpuBase || queryCpuVa > cand->cpuBase + cand->sizeBytes ||
                (cand->cpuBase + cand->sizeBytes - queryCpuVa) < minRequiredBytes) {
                return nullptr;
            }
            if (needWritable && !cand->writable) {
                return nullptr;
            }
            return cand;
        };
        std::shared_ptr<PoolEntryData> sp = findInEntries(titleVa);
        UINT64 resolvedCpuVa = titleVa;
        if (!sp && !aliasRanges_.empty()) {
            auto aliasNext = aliasRanges_.upper_bound(titleVa);
            if (aliasNext != aliasRanges_.begin()) {
                auto aliasPrev = std::prev(aliasNext);
                const auto& ar = aliasPrev->second;
                if (titleVa >= ar.titleBase && titleVa <= ar.titleBase + ar.sizeBytes &&
                    (ar.titleBase + ar.sizeBytes - titleVa) >= minRequiredBytes) {
                    resolvedCpuVa = ar.cpuBase + (titleVa - ar.titleBase);
                    sp = findInEntries(resolvedCpuVa);
                }
            }
        }
        if (!sp) {
            return false;
        }
        sp->lastUsedSeq.store(
            useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
            std::memory_order_relaxed);
        hits_.fetch_add(1ull, std::memory_order_relaxed);
        outEntry = std::move(sp);
        outCpuVa = resolvedCpuVa;
        return true;
    }

    void RecordAliasAndTls(
        const void* registryKey,
        UINT64 registryEpoch,
        ID3D12Device* device,
        UINT64 titleVa,
        UINT64 cpuVa,
        const std::shared_ptr<PoolEntryData>& sp,
        UINT64 currentEpoch,
        bool publishAlias = true) noexcept
    {
        if (!sp) {
            return;
        }
        const UINT64 offset = cpuVa - sp->cpuBase;
        const UINT64 titleBase = (titleVa >= offset) ? (titleVa - offset) : titleVa;
        const UINT64 mappedSize = (titleVa >= offset) ? sp->sizeBytes : (sp->sizeBytes - offset);
        const UINT64 mappedCpuBase = (titleVa >= offset) ? sp->cpuBase : cpuVa;
        if (publishAlias && titleVa != cpuVa) {
            try {
                std::unique_lock<std::shared_mutex> lock(mutex_);
                if (ownerDevice_ == device &&
                    epoch_.load(std::memory_order_relaxed) == currentEpoch &&
                    !sp->evicted.load(std::memory_order_relaxed)) {
                    if (aliasRanges_.size() >= 1024u && !aliasRanges_.contains(titleBase)) {
                        aliasRanges_.erase(aliasRanges_.begin());
                    }
                    aliasRanges_.insert_or_assign(titleBase, AliasRange{titleBase, mappedSize, mappedCpuBase});
                }
            } catch (const std::bad_alloc&) {
            }
        }
        auto& set = TlsCache()[TlsSetIndex(titleVa)];
        size_t targetWay = set.nextVictim & 1u;
        for (size_t w = 0u; w < 2u; ++w) {
            if (set.ways[w].pool == this && set.ways[w].titleBase == titleBase &&
                set.ways[w].device == device) {
                targetWay = w;
                break;
            }
        }
        set.nextVictim = static_cast<uint8_t>(targetWay ^ 1u);
        set.ways[targetWay] = TlsSlot{
            this, registryKey, registryEpoch, device, currentEpoch,
            titleBase, mappedSize, mappedCpuBase, sp};
    }

    void RetireEntryLocked(std::shared_ptr<PoolEntryData>&& victim) noexcept
    {
        if (!victim) {
            return;
        }
        victim->evicted.store(true, std::memory_order_release);
        totalBytes_ = (totalBytes_ >= victim->sizeBytes) ? (totalBytes_ - victim->sizeBytes) : 0ull;
        if (victim->resource) {
            try {
                retiredBytes_ += victim->sizeBytes;
                retiredEntries_.push_back(RetiredEntry{std::move(victim->resource), victim->sizeBytes});
                const UINT64 maxRetireBytes = (std::max)(maxPoolBytes_, 64ull * 1024ull * 1024ull);
                while (retiredEntries_.size() > kMaxRetiredHoldCount ||
                       (retiredEntries_.size() > kMinRetiredHoldCount && retiredBytes_ > maxRetireBytes)) {
                    retiredBytes_ = (retiredBytes_ >= retiredEntries_.front().sizeBytes)
                        ? (retiredBytes_ - retiredEntries_.front().sizeBytes)
                        : 0ull;
                    retiredEntries_.erase(retiredEntries_.begin());
                }
            } catch (const std::bad_alloc&) {
            }
        }
    }

    void RetireAllEntriesLocked() noexcept
    {
        for (auto& kv : entries_) {
            RetireEntryLocked(std::move(kv.second));
        }
        entries_.clear();
        totalBytes_ = 0ull;
    }

    static UINT64 NormalizeTileBytes(UINT64 requested) noexcept
    {
        UINT64 size = kMinTileBytes;
        while (size < requested && size <= (1ull << 30u)) {
            size <<= 1u;
        }
        return size;
    }

    static void FillResolved(
        const PoolEntryData& entry,
        UINT64 cpuVa,
        ResolvedRootGpuVa& out) noexcept
    {
        const UINT64 offset = cpuVa - entry.cpuBase;
        out.resource = entry.resource;
        out.gpuVirtualAddress = entry.gpuVa + offset;
        out.remainingBytes = entry.sizeBytes - offset;
        out.desc = entry.desc;
        out.isUmaPoolBacked = true;
    }

    bool EnsureUploadPipelineLocked(ID3D12Device* device) noexcept
    {
        if (uploadDevice_.Get() != device) {
            if (uploadStaging_ && uploadStagingMapped_) {
                const D3D12_RANGE emptyRange{0u, 0u};
                uploadStaging_->Unmap(0u, &emptyRange);
            }
            uploadStagingMapped_ = nullptr;
            uploadStaging_.Reset();
            uploadStagingCapacity_ = 0ull;
            uploadList_.Reset();
            uploadAllocator_.Reset();
            uploadFence_.Reset();
            uploadQueue_.Reset();
            uploadDevice_.Reset();
            uploadFenceValue_ = 0ull;
        }
        if (uploadQueue_ && uploadAllocator_ && uploadList_ && uploadFence_) {
            return true;
        }
        D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_COPY;
        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = listType;
        HRESULT hr = device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(uploadQueue_.GetAddressOf()));
        if (FAILED(hr) || !uploadQueue_) {
            listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
            qDesc.Type = listType;
            hr = device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(uploadQueue_.GetAddressOf()));
            if (FAILED(hr) || !uploadQueue_) {
                return false;
            }
        }
        if (FAILED(device->CreateCommandAllocator(listType, IID_PPV_ARGS(uploadAllocator_.GetAddressOf()))) ||
            !uploadAllocator_) {
            uploadQueue_.Reset();
            return false;
        }
        if (FAILED(device->CreateCommandList(
                0u, listType, uploadAllocator_.Get(), nullptr, IID_PPV_ARGS(uploadList_.GetAddressOf()))) ||
            !uploadList_ || FAILED(uploadList_->Close())) {
            uploadList_.Reset();
            uploadAllocator_.Reset();
            uploadQueue_.Reset();
            return false;
        }
        if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(uploadFence_.GetAddressOf()))) ||
            !uploadFence_) {
            uploadList_.Reset();
            uploadAllocator_.Reset();
            uploadQueue_.Reset();
            return false;
        }
        if (!uploadEvent_) {
            uploadEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        uploadDevice_ = device;
        uploadFenceValue_ = 0ull;
        return true;
    }

    bool EnsureStagingLocked(ID3D12Device* device, UINT64 requiredBytes) noexcept
    {
        if (uploadStaging_ && uploadStagingMapped_ && uploadStagingCapacity_ >= requiredBytes) {
            return true;
        }
        UINT64 allocBytes = (std::max)(requiredBytes, 256ull * 1024ull);
        if (allocBytes <= kMaxPersistentStagingBytes) {
            allocBytes = std::bit_ceil(allocBytes);
        }
        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        uploadHeap.CreationNodeMask = 1u;
        uploadHeap.VisibleNodeMask = 1u;

        D3D12_RESOURCE_DESC stagingDesc{};
        stagingDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        stagingDesc.Width = allocBytes;
        stagingDesc.Height = 1u;
        stagingDesc.DepthOrArraySize = 1u;
        stagingDesc.MipLevels = 1u;
        stagingDesc.Format = DXGI_FORMAT_UNKNOWN;
        stagingDesc.SampleDesc = {1u, 0u};
        stagingDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        stagingDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        Microsoft::WRL::ComPtr<ID3D12Resource> newStaging;
        if (FAILED(device->CreateCommittedResource(
                &uploadHeap, D3D12_HEAP_FLAG_NONE, &stagingDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(newStaging.GetAddressOf()))) ||
            !newStaging) {
            return false;
        }
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(newStaging->Map(0u, &noRead, &mapped)) || !mapped) {
            return false;
        }
        if (uploadStaging_ && uploadStagingMapped_) {
            const D3D12_RANGE emptyRange{0u, 0u};
            uploadStaging_->Unmap(0u, &emptyRange);
        }
        uploadStaging_ = std::move(newStaging);
        uploadStagingMapped_ = mapped;
        uploadStagingCapacity_ = allocBytes;
        return true;
    }

    bool UploadUmaSlices(
        ID3D12Device* device,
        ID3D12Resource* destBuffer,
        UINT64 chunkCpuBase,
        std::span<const UploadSlice> slices) noexcept
    {
        if (!device || !destBuffer || slices.empty()) {
            return false;
        }
        UINT64 totalUploadBytes = 0ull;
        for (const auto& s : slices) {
            totalUploadBytes += s.bytes;
        }
        if (totalUploadBytes == 0ull) {
            return false;
        }

        std::lock_guard<std::mutex> lock(uploadMutex_);
        if (!EnsureUploadPipelineLocked(device) || !EnsureStagingLocked(device, totalUploadBytes)) {
            return false;
        }
        auto* mapped = static_cast<unsigned char*>(uploadStagingMapped_);
        UINT64 stagingOffset = 0ull;
        for (const auto& s : slices) {
            if (!uma_root_detail::CopyUmaBytesGuarded(
                    mapped + stagingOffset,
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(chunkCpuBase + s.offset)),
                    static_cast<SIZE_T>(s.bytes))) {
                return false;
            }
            stagingOffset += s.bytes;
        }
        if (FAILED(uploadAllocator_->Reset()) ||
            FAILED(uploadList_->Reset(uploadAllocator_.Get(), nullptr))) {
            return false;
        }
        // Dest buffer is created in D3D12_RESOURCE_STATE_COMMON; CopyBufferRegion
        // implicitly promotes it to COPY_DEST and decays back to COMMON on completion.
        stagingOffset = 0ull;
        for (const auto& s : slices) {
            uploadList_->CopyBufferRegion(destBuffer, s.offset, uploadStaging_.Get(), stagingOffset, s.bytes);
            stagingOffset += s.bytes;
        }
        if (FAILED(uploadList_->Close())) {
            return false;
        }
        ID3D12CommandList* lists[1]{uploadList_.Get()};
        uploadQueue_->ExecuteCommandLists(1u, lists);
        const UINT64 target = ++uploadFenceValue_;
        if (FAILED(uploadQueue_->Signal(uploadFence_.Get(), target))) {
            return false;
        }
        if (uploadFence_->GetCompletedValue() < target) {
            if (uploadEvent_) {
                if (FAILED(uploadFence_->SetEventOnCompletion(target, uploadEvent_)) ||
                    ::WaitForSingleObject(uploadEvent_, INFINITE) != WAIT_OBJECT_0) {
                    return false;
                }
            } else if (FAILED(uploadFence_->SetEventOnCompletion(target, nullptr))) {
                return false;
            }
        }
        return uploadFence_->GetCompletedValue() != UINT64_MAX;
    }

    UINT64 tileBytes_ = kDefaultTileBytes;
    UINT64 maxPoolBytes_ = kDefaultMaxPoolBytes;
    mutable std::shared_mutex mutex_;
    std::array<std::mutex, 64> creationLocks_;
    ID3D12Device* ownerDevice_ = nullptr;
    std::map<UINT64, std::shared_ptr<PoolEntryData>> entries_;
    std::map<UINT64, AliasRange> aliasRanges_;
    std::vector<RetiredEntry> retiredEntries_;
    UINT64 retiredBytes_ = 0ull;
    UINT64 totalBytes_ = 0ull;
    std::atomic<UINT64> epoch_{1ull};
    std::atomic<UINT64> useSeq_{0ull};
    std::atomic<UINT64> hits_{0ull};
    UINT64 misses_ = 0ull;
    UINT64 initialUploads_ = 0ull;
    UINT64 evictions_ = 0ull;
    std::atomic<UINT64> virtualQueries_{0ull};
    std::atomic<UINT64> boundsRecoveries_{0ull};
    std::atomic<UINT64> cpuRefreshes_{0ull};

    std::mutex cbvMutex_;
    std::array<CbvSpanEntry, kCbvCacheSize> cbvSpanCache_{};
    size_t cbvSpanCursor_ = 0u;
    std::array<CbvRingCacheEntry, kCbvCacheSize> cbvRingCache_{};
    Microsoft::WRL::ComPtr<ID3D12Device> cbvRingDevice_;
    Microsoft::WRL::ComPtr<ID3D12Resource> cbvRingBuffer_;
    void* cbvRingMapped_ = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS cbvRingGpuBase_ = 0ull;
    UINT64 cbvRingCapacity_ = 0ull;
    UINT64 cbvRingCursor_ = 0ull;
    D3D12_RESOURCE_DESC cbvRingDesc_{};
    std::vector<RetiredEntry> cbvRetiredSegments_;
    UINT64 cbvRetiredBytes_ = 0ull;

    std::mutex uploadMutex_;
    Microsoft::WRL::ComPtr<ID3D12Device> uploadDevice_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> uploadQueue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> uploadAllocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> uploadList_;
    Microsoft::WRL::ComPtr<ID3D12Fence> uploadFence_;
    Microsoft::WRL::ComPtr<ID3D12Resource> uploadStaging_;
    void* uploadStagingMapped_ = nullptr;
    UINT64 uploadStagingCapacity_ = 0ull;
    UINT64 uploadFenceValue_ = 0ull;
    HANDLE uploadEvent_ = nullptr;
};

class ComputePipelineRegistry {
public:
    struct Entry {
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> translatedRoot;
        std::shared_ptr<const translated_shader_cache::TranslatedComputePlan> translatedPlan;
        bool pendingTranslation = false;
        bool unavailableTranslation = false;
        bool hasSynthesizedRoot = false;
        bool hasHash = false;
        std::array<unsigned char, 16> shaderHash{};
        ComputeBytecodeFormat format = ComputeBytecodeFormat::Invalid;
        ComputeTranslationDisposition disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
        VerifiedComputeKernel verifiedKernel = VerifiedComputeKernel::None;
        UINT creationSlot = 0u;
        ComputePsv0Counts psv0{};
    };

    HRESULT Register(
        const void* titlePipeline,
        std::shared_ptr<const Entry> entry,
        ComputePsv0Counts psv0 = {}) noexcept
    {
        if (!titlePipeline || !entry ||
            (!entry->pipeline && !entry->pendingTranslation && !entry->unavailableTranslation)) {
            return E_INVALIDARG;
        }
        try {
            ComputePsv0Counts resolvedPsv0 = psv0;
            if (entry->pipeline && !resolvedPsv0.parsed && !entry->psv0.parsed) {
                UINT dataSize = static_cast<UINT>(sizeof(ComputePsv0Counts));
                ComputePsv0Counts attached{};
                if (SUCCEEDED(entry->pipeline->GetPrivateData(
                        kScarlettComputePsv0PrivateDataGuid, &dataSize, &attached)) &&
                    dataSize == sizeof(ComputePsv0Counts) &&
                    attached.parsed) {
                    resolvedPsv0 = attached;
                }
            }
            if (entry->translatedPlan) {
                ApplyTranslatedPlanPsv0Fallback(*entry->translatedPlan, resolvedPsv0, entry->psv0);
            }
            if (resolvedPsv0.parsed) {
                auto copy = std::make_shared<Entry>(*entry);
                copy->psv0 = resolvedPsv0;
                entry = std::move(copy);
            }
            std::lock_guard<std::mutex> lock(mutex_);
            entries_.insert_or_assign(titlePipeline, std::move(entry));
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

    HRESULT RegisterPipeline(
        const void* titlePipeline,
        std::shared_ptr<const Entry> entry,
        ComputePsv0Counts psv0 = {}) noexcept
    {
        return Register(titlePipeline, std::move(entry), psv0);
    }

    std::shared_ptr<const Entry> Find(const void* titlePipeline) const noexcept
    {
        if (!titlePipeline) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(titlePipeline);
        return it == entries_.end() ? nullptr : it->second;
    }

    void Unregister(const void* titlePipeline) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.erase(titlePipeline);
    }

    // Atomically upgrades an existing registered compute pipeline entry with an
    // asynchronously compiled or disk-cached translated DXIL PSO + root + plan.
    HRESULT AttachTranslatedOverlay(
        const void* titlePipeline,
        ID3D12PipelineState* translatedPso,
        ID3D12RootSignature* translatedRoot,
        std::shared_ptr<const translated_shader_cache::TranslatedComputePlan> translatedPlan) noexcept
    {
        if (!titlePipeline || !translatedPso || !translatedRoot || !translatedPlan) {
            return E_INVALIDARG;
        }
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = entries_.find(titlePipeline);
            if (it == entries_.end() || !it->second || it->second->unavailableTranslation) {
                return E_NOINTERFACE;
            }
            auto updated = std::make_shared<Entry>(*it->second);
            updated->pipeline = translatedPso;
            updated->translatedRoot = translatedRoot;
            updated->translatedPlan = std::move(translatedPlan);
            updated->pendingTranslation = false;
            if (updated->translatedPlan) {
                ApplyTranslatedPlanPsv0Fallback(*updated->translatedPlan, updated->psv0, updated->psv0);
            }
            it->second = std::move(updated);
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }

    // SM 6.6 bindless translated compute shaders access descriptor-table UAVs through
    // ResourceDescriptorHeap[], which PSV0 does not enumerate. Populate conservative
    // uavCount metadata so both fast and fallback dispatch paths never drop post-indirect
    // or unscanned-table UAV barriers on Direct/Compute queues.
    static bool TranslatedPlanMayWriteUav(
        const translated_shader_cache::TranslatedComputePlan& plan,
        uint32_t* outRootUavCount = nullptr) noexcept
    {
        uint32_t rootUavs = 0u;
        for (const auto& rd : plan.rootDescriptors) {
            if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                ++rootUavs;
            }
        }
        if (outRootUavCount) {
            *outRootUavCount = rootUavs;
        }
        if (rootUavs > 0u) {
            return true;
        }
        for (const auto& u : plan.cs.userData) {
            if (u.rootKind == translated_shader_cache::kRootKindTable) {
                return true;
            }
        }
        return false;
    }

    static void ApplyTranslatedPlanPsv0Fallback(
        const translated_shader_cache::TranslatedComputePlan& plan,
        ComputePsv0Counts& dst,
        const ComputePsv0Counts& existing) noexcept
    {
        if (!dst.parsed && existing.parsed) {
            dst = existing;
        }
        uint32_t rootUavs = 0u;
        if (TranslatedPlanMayWriteUav(plan, &rootUavs)) {
            dst.parsed = true;
            const uint32_t minUavs = (rootUavs > 0u) ? rootUavs : 1u;
            if (dst.uavCount < minUavs) {
                dst.uavCount = minUavs;
            }
            if (dst.totalResources < dst.uavCount) {
                dst.totalResources = dst.uavCount;
            }
        }
    }

    UmaRootBufferPool& UmaRootBuffers() noexcept { return umaRootBufferPool_; }
    const UmaRootBufferPool& UmaRootBuffers() const noexcept { return umaRootBufferPool_; }

    void Clear() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
        umaRootBufferPool_.Clear();
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<const void*, std::shared_ptr<const Entry>> entries_;
    UmaRootBufferPool umaRootBufferPool_;
};

class StagedRootConstants {
public:
    static constexpr UINT kMaxParams = 32u;
    static constexpr UINT kMaxDwordsPerParam = 64u;

    struct Slot {
        bool bound = false;
        UINT dwordCount = 0u;
        std::array<UINT32, kMaxDwordsPerParam> values{};
    };

    void Stage(UINT paramIndex, std::span<const UINT32> src, UINT destOffset) noexcept
    {
        if (paramIndex >= kMaxParams) {
            return;
        }
        auto& slot = slots_[paramIndex];
        slot.bound = true;
        if (destOffset < kMaxDwordsPerParam && !src.empty()) {
            const UINT copyCount = static_cast<UINT>((std::min)(
                src.size(), static_cast<size_t>(kMaxDwordsPerParam - destOffset)));
            std::memcpy(slot.values.data() + destOffset, src.data(),
                        static_cast<size_t>(copyCount) * sizeof(UINT32));
            slot.dwordCount = (std::max)(slot.dwordCount, destOffset + copyCount);
        }
    }

    bool TryGet(UINT paramIndex, std::span<const UINT32>& out) const noexcept
    {
        if (paramIndex >= kMaxParams || !slots_[paramIndex].bound) {
            out = {};
            return false;
        }
        out = {slots_[paramIndex].values.data(), slots_[paramIndex].dwordCount};
        return true;
    }

    bool TryGetPadded(UINT paramIndex, const UINT32*& outPtr, UINT& outStagedCount) const noexcept
    {
        if (paramIndex >= kMaxParams || !slots_[paramIndex].bound) {
            outPtr = nullptr;
            outStagedCount = 0u;
            return false;
        }
        outPtr = slots_[paramIndex].values.data();
        outStagedCount = slots_[paramIndex].dwordCount;
        return true;
    }

    void Reset() noexcept
    {
        slots_ = {};
    }

private:
    std::array<Slot, kMaxParams> slots_{};
};

using ResolveRootGpuVaFn = bool (*)(
    void* context,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    ResolvedRootGpuVa& out) noexcept;

struct ComputeDispatchCountersSnapshot {
    UINT64 nativeDispatches = 0ull;
    UINT64 skippedMockPso = 0ull;
    UINT64 skippedMissingRootOrMismatch = 0ull;
    UINT64 skippedExtendedDisabled = 0ull;
    UINT64 skippedUnboundParam = 0ull;
    UINT64 skippedUnresolvedTable = 0ull;
    UINT64 skippedUnbackedRootVa = 0ull;
    UINT64 strictRejected = 0ull;
};

struct ComputeDispatchCounters {
    std::atomic<UINT64> nativeDispatches{0ull};
    std::atomic<UINT64> skippedMockPso{0ull};
    std::atomic<UINT64> skippedMissingRootOrMismatch{0ull};
    std::atomic<UINT64> skippedExtendedDisabled{0ull};
    std::atomic<UINT64> skippedUnboundParam{0ull};
    std::atomic<UINT64> skippedUnresolvedTable{0ull};
    std::atomic<UINT64> skippedUnbackedRootVa{0ull};
    std::atomic<UINT64> strictRejected{0ull};

    ComputeDispatchCountersSnapshot Snapshot() const noexcept
    {
        return ComputeDispatchCountersSnapshot{
            nativeDispatches.load(std::memory_order_relaxed),
            skippedMockPso.load(std::memory_order_relaxed),
            skippedMissingRootOrMismatch.load(std::memory_order_relaxed),
            skippedExtendedDisabled.load(std::memory_order_relaxed),
            skippedUnboundParam.load(std::memory_order_relaxed),
            skippedUnresolvedTable.load(std::memory_order_relaxed),
            skippedUnbackedRootVa.load(std::memory_order_relaxed),
            strictRejected.load(std::memory_order_relaxed),
        };
    }

    void Reset() noexcept
    {
        nativeDispatches.store(0ull, std::memory_order_relaxed);
        skippedMockPso.store(0ull, std::memory_order_relaxed);
        skippedMissingRootOrMismatch.store(0ull, std::memory_order_relaxed);
        skippedExtendedDisabled.store(0ull, std::memory_order_relaxed);
        skippedUnboundParam.store(0ull, std::memory_order_relaxed);
        skippedUnresolvedTable.store(0ull, std::memory_order_relaxed);
        skippedUnbackedRootVa.store(0ull, std::memory_order_relaxed);
        strictRejected.store(0ull, std::memory_order_relaxed);
    }
};

inline ComputeDispatchCounters& GetComputeDispatchCounters() noexcept
{
    static ComputeDispatchCounters counters{};
    return counters;
}

struct TranslatedComputeDispatchCounters {
    std::atomic<UINT64> recorded{0ull};
    std::atomic<UINT64> skipped{0ull};
    std::atomic<UINT64> skipHeap{0ull};
    std::atomic<UINT64> skipUserData{0ull};
    std::atomic<UINT64> skipUdConst{0ull};
    std::atomic<UINT64> skipUdTableUnbound{0ull};
    std::atomic<UINT64> skipUdTableResolve{0ull};
    std::atomic<UINT64> skipUdTableHeapBound{0ull};
    std::atomic<UINT64> skipUdTableLimit{0ull};
    std::atomic<UINT64> skipRootDesc{0ull};
    std::atomic<UINT64> skipRootVa{0ull};
    std::atomic<UINT64> skipStride{0ull};
    std::atomic<UINT64> skipAlias{0ull};
    std::atomic<UINT64> skipSlotMemoryDirect{0ull};
    std::atomic<UINT64> skipSlotMemoryIndirect{0ull};
    std::atomic<UINT64> threadDimensionsConverted{0ull};
    std::atomic<UINT64> threadDimensionsMissing{0ull};
};

inline TranslatedComputeDispatchCounters& GetTranslatedComputeDispatchCounters() noexcept
{
    static TranslatedComputeDispatchCounters counters{};
    return counters;
}

class ComputeCommandRecording {
public:
    static constexpr UINT kMaxRootTables = 32u;

    enum class DispatchOutcome {
        RecordedNative,
        DiagnosticMock,
        StrictRejected,
    };

    struct DispatchReport {
        DispatchOutcome outcome = DispatchOutcome::DiagnosticMock;
        HRESULT status = S_OK;
        const char* reason = "uninitialized";
        UINT failedParamIndex = UINT_MAX;
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        UINT64 failedTitleVa = 0ull;
        bool isSkipUnbound = false;
        bool isSkipRootVa = false;
        UINT effectiveGroupsX = 0u;
        UINT effectiveGroupsY = 0u;
        UINT effectiveGroupsZ = 0u;
        bool convertedThreadDimensions = false;
    };

    void BindComputePipeline(
        std::shared_ptr<const ComputePipelineRegistry::Entry> entry,
        const void* titlePso) noexcept
    {
        activePso_ = std::move(entry);
        activeTitlePso_ = titlePso;
    }

    void ClearActivePipeline() noexcept
    {
        activePso_.reset();
        activeTitlePso_ = nullptr;
    }

    void OnGraphicsPipelineBound() noexcept
    {
        ClearActivePipeline();
        lastDesktopPso_ = nullptr;
        ++desktopStateEpoch_;
    }

    void InvalidateDesktopPipeline() noexcept
    {
        lastDesktopPso_ = nullptr;
        lastDesktopRoot_ = nullptr;
        lastDesktopRootGpuVas_ = {};
        ++desktopStateEpoch_;
    }

    // Called by the fast translated compute path after updating desktop state directly:
    // invalidates ComputeCommandRecording's own fallback cache without bumping desktopStateEpoch_
    // so consecutive fast translated dispatches keep their per-list bind filter warm.
    void NotifyFastTranslatedDesktopBind() noexcept
    {
        lastDesktopPso_ = nullptr;
        lastDesktopRoot_ = nullptr;
        lastDesktopRootGpuVas_ = {};
    }

    UINT64 DesktopStateEpoch() const noexcept { return desktopStateEpoch_; }
    UINT64 StageNonConstEpoch() const noexcept { return stageNonConstEpoch_; }
    UINT64 StageConstEpoch() const noexcept { return stageConstEpoch_; }

    struct StagedTableView {
        bool bound = false;
        UINT64 titleHandle = 0ull;
    };

    struct StagedRootDescView {
        bool bound = false;
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_CBV;
        UINT64 titleVa = 0ull;
    };

    StagedTableView GetStagedTable(UINT rootParamIndex) const noexcept
    {
        if (rootParamIndex >= stagedTables_.size()) {
            return {};
        }
        return StagedTableView{stagedTables_[rootParamIndex].bound, stagedTables_[rootParamIndex].titleHandle};
    }

    StagedRootDescView GetStagedRootDescriptor(UINT rootParamIndex) const noexcept
    {
        if (rootParamIndex >= stagedRootDescriptors_.size()) {
            return {};
        }
        const auto& s = stagedRootDescriptors_[rootParamIndex];
        return StagedRootDescView{s.bound, s.type, s.titleVa};
    }

    bool TryGetStagedConstantsPadded(UINT rootParamIndex, const UINT32*& outPtr, UINT& outCount) const noexcept
    {
        return stagedConstants_.TryGetPadded(rootParamIndex, outPtr, outCount);
    }

    bool HasAnyStagedRootBinding() const noexcept
    {
        for (const auto& t : stagedTables_) {
            if (t.bound) {
                return true;
            }
        }
        for (const auto& rd : stagedRootDescriptors_) {
            if (rd.bound) {
                return true;
            }
        }
        for (UINT p = 0u; p < StagedRootConstants::kMaxParams; ++p) {
            const UINT32* ptr = nullptr;
            UINT count = 0u;
            if (stagedConstants_.TryGetPadded(p, ptr, count)) {
                return true;
            }
        }
        return false;
    }

    bool PrepareTranslatedUmaPoolBarriers(
        ID3D12GraphicsCommandList* desktop,
        std::span<const translated_shader_cache::DesktopRootDescriptorBind> rootDescriptors,
        std::span<const ResolvedRootGpuVa> resolvedVas,
        std::array<ID3D12Resource*, kMaxRootTables>& outRestoreResources,
        UINT& outRestoreCount,
        bool& outAliasConflict) noexcept
    {
        outRestoreCount = 0u;
        outAliasConflict = false;
        if (!desktop || rootDescriptors.empty()) {
            return true;
        }
        struct UmaUse {
            ID3D12Resource* resource = nullptr;
            bool wantsUav = false;
            bool wantsSrv = false;
            bool wantsCbv = false;
        };
        std::array<UmaUse, kMaxRootTables> umaUses{};
        UINT umaUseCount = 0u;
        const size_t count = (std::min)(rootDescriptors.size(), resolvedVas.size());
        for (size_t i = 0u; i < count; ++i) {
            const auto ptype = rootDescriptors[i].paramType;
            if (!resolvedVas[i].isUmaPoolBacked || !resolvedVas[i].resource ||
                (ptype != D3D12_ROOT_PARAMETER_TYPE_UAV &&
                 ptype != D3D12_ROOT_PARAMETER_TYPE_SRV &&
                 ptype != D3D12_ROOT_PARAMETER_TYPE_CBV)) {
                continue;
            }
            ID3D12Resource* const res = resolvedVas[i].resource.Get();
            UINT uIdx = umaUseCount;
            for (UINT u = 0u; u < umaUseCount; ++u) {
                if (umaUses[u].resource == res) {
                    uIdx = u;
                    break;
                }
            }
            if (uIdx == umaUseCount) {
                if (umaUseCount >= umaUses.size()) {
                    return false;
                }
                umaUses[umaUseCount++] = UmaUse{res, false, false, false};
            }
            if (ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                umaUses[uIdx].wantsUav = true;
            } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                umaUses[uIdx].wantsSrv = true;
            } else {
                umaUses[uIdx].wantsCbv = true;
            }
        }
        if (umaUseCount == 0u) {
            return true;
        }
        for (UINT u = 0u; u < umaUseCount; ++u) {
            if (umaUses[u].wantsUav && (umaUses[u].wantsSrv || umaUses[u].wantsCbv)) {
                outAliasConflict = true;
                return false;
            }
        }
        std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables> preBarriers{};
        UINT preBarrierCount = 0u;
        for (UINT u = 0u; u < umaUseCount; ++u) {
            ID3D12Resource* const res = umaUses[u].resource;
            const D3D12_RESOURCE_STATES needed = umaUses[u].wantsUav
                ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                : ((umaUses[u].wantsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON) |
                   (umaUses[u].wantsCbv ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON));
            size_t tIdx = SIZE_MAX;
            for (size_t k = 0u; k < trackedUmaPoolStates_.size(); ++k) {
                if (trackedUmaPoolStates_[k].resource == res) {
                    tIdx = k;
                    break;
                }
            }
            if (tIdx == SIZE_MAX) {
                try {
                    trackedUmaPoolStates_.push_back(TrackedUmaPoolState{res, needed, false});
                } catch (const std::bad_alloc&) {
                    return false;
                }
            } else if (trackedUmaPoolStates_[tIdx].state == needed) {
                if (needed == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && preBarrierCount < preBarriers.size()) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    b.UAV.pResource = res;
                    preBarriers[preBarrierCount++] = b;
                }
            } else if (preBarrierCount < preBarriers.size()) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                trackedUmaPoolStates_[tIdx].state, needed};
                preBarriers[preBarrierCount++] = b;
                trackedUmaPoolStates_[tIdx].state = needed;
                trackedUmaPoolStates_[tIdx].explicitlyTransitioned = true;
                if (outRestoreCount < outRestoreResources.size()) {
                    outRestoreResources[outRestoreCount++] = res;
                }
            }
        }
        if (preBarrierCount > 0u) {
            desktop->ResourceBarrier(preBarrierCount, preBarriers.data());
        }
        return true;
    }

    D3D12_RESOURCE_STATES UmaPoolStateBeforeCopy(ID3D12Resource* resource) const noexcept
    {
        for (const auto& tracked : trackedUmaPoolStates_) {
            if (tracked.resource == resource) {
                return tracked.state;
            }
        }
        return D3D12_RESOURCE_STATE_COMMON;
    }

    bool PrepareNativeVertexRead(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) noexcept
    {
        constexpr auto readState = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        auto tracked = std::find_if(trackedUmaPoolStates_.begin(), trackedUmaPoolStates_.end(),
            [resource](const TrackedUmaPoolState& state) { return state.resource == resource; });
        if (tracked == trackedUmaPoolStates_.end()) {
            D3D12_HEAP_PROPERTIES heap{};
            if (FAILED(resource->GetHeapProperties(&heap, nullptr)) || heap.Type != D3D12_HEAP_TYPE_DEFAULT) {
                return true;
            }
            try {
                trackedUmaPoolStates_.push_back({resource, D3D12_RESOURCE_STATE_COMMON, false});
                tracked = std::prev(trackedUmaPoolStates_.end());
            } catch (const std::bad_alloc&) {
                return false;
            }
        }
        if ((tracked->state & readState) == 0) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, tracked->state, readState};
            list->ResourceBarrier(1u, &barrier);
            tracked->state = readState;
            tracked->explicitlyTransitioned = true;
        }
        return true;
    }

    void RestoreTranslatedUmaPoolBarriers(
        ID3D12GraphicsCommandList* desktop,
        const std::array<ID3D12Resource*, kMaxRootTables>& restoreResources,
        UINT restoreCount) noexcept
    {
        if (!desktop || restoreCount == 0u) {
            return;
        }
        std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables> restoreBarriers{};
        UINT rbCount = 0u;
        for (UINT r = 0u; r < restoreCount; ++r) {
            ID3D12Resource* const res = restoreResources[r];
            for (auto& t : trackedUmaPoolStates_) {
                if (t.resource == res && t.state != D3D12_RESOURCE_STATE_COMMON) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    t.state, D3D12_RESOURCE_STATE_COMMON};
                    restoreBarriers[rbCount++] = b;
                    t.state = D3D12_RESOURCE_STATE_COMMON;
                    t.explicitlyTransitioned = true;
                    break;
                }
            }
        }
        if (rbCount > 0u) {
            desktop->ResourceBarrier(rbCount, restoreBarriers.data());
        }
    }

    bool RetainExternalObject(IUnknown* obj) noexcept
    {
        return RetainObject(obj);
    }

    void BindComputeRootSignature(
        const void* titleRoot,
        std::shared_ptr<const RootSignatureCatalog::Entry> entry) noexcept
    {
        if (titleRoot != nullptr &&
            titleRoot == activeTitleRoot_ &&
            activeRootEntry_ && entry &&
            activeRootEntry_.get() == entry.get()) {
            // Per D3D12 spec, re-setting the identical compute root signature is a no-op
            // that preserves all previously staged root arguments.
            return;
        }
        activeTitleRoot_ = titleRoot;
        activeRootEntry_ = std::move(entry);
        stagedTables_ = {};
        stagedConstants_.Reset();
        stagedConstantsDirty_ = {};
        stagedRootDescriptors_ = {};
        desktopSlotBoundDummy_ = {};
        lastDesktopRootGpuVas_ = {};
        rootNeedsRebind_ = true;
        ++stageNonConstEpoch_;
        ++stageConstEpoch_;
    }

    void StageDescriptorTable(UINT rootParamIndex, UINT64 baseDescriptor) noexcept
    {
        if (rootParamIndex < stagedTables_.size()) {
            const auto& prev = stagedTables_[rootParamIndex];
            if (!prev.bound || prev.titleHandle != baseDescriptor) {
                ++stageNonConstEpoch_;
            }
            stagedTables_[rootParamIndex] = {true, true, baseDescriptor};
        }
    }

    void StageRoot32BitConstant(UINT rootParamIndex, UINT srcData, UINT destOffset) noexcept
    {
        const UINT32 value = srcData;
        StageRoot32BitConstants(rootParamIndex, std::span<const UINT32>(&value, 1u), destOffset);
    }

    void StageRoot32BitConstants(UINT rootParamIndex, std::span<const UINT32> src, UINT destOffset) noexcept
    {
        if (rootParamIndex < kMaxRootTables) {
            stagedConstants_.Stage(rootParamIndex, src, destOffset);
            stagedConstantsDirty_[rootParamIndex] = true;
            ++stageConstEpoch_;
        }
    }

    void StageRootCbv(UINT rootParamIndex, UINT64 titleVa) noexcept
    {
        if (rootParamIndex < stagedRootDescriptors_.size()) {
            const auto& prev = stagedRootDescriptors_[rootParamIndex];
            if (!prev.bound || prev.type != D3D12_ROOT_PARAMETER_TYPE_CBV || prev.titleVa != titleVa) {
                ++stageNonConstEpoch_;
            }
            stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_CBV, titleVa};
        }
    }

    void StageRootSrv(UINT rootParamIndex, UINT64 titleVa) noexcept
    {
        if (rootParamIndex < stagedRootDescriptors_.size()) {
            const auto& prev = stagedRootDescriptors_[rootParamIndex];
            if (!prev.bound || prev.type != D3D12_ROOT_PARAMETER_TYPE_SRV || prev.titleVa != titleVa) {
                ++stageNonConstEpoch_;
            }
            stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_SRV, titleVa};
        }
    }

    void StageRootUav(UINT rootParamIndex, UINT64 titleVa) noexcept
    {
        if (rootParamIndex < stagedRootDescriptors_.size()) {
            const auto& prev = stagedRootDescriptors_[rootParamIndex];
            if (!prev.bound || prev.type != D3D12_ROOT_PARAMETER_TYPE_UAV || prev.titleVa != titleVa) {
                ++stageNonConstEpoch_;
            }
            stagedRootDescriptors_[rootParamIndex] = {true, true, D3D12_ROOT_PARAMETER_TYPE_UAV, titleVa};
        }
    }

    const void* ActiveTitlePso() const noexcept { return activeTitlePso_; }
    const void* ActiveTitleRoot() const noexcept { return activeTitleRoot_; }
    const std::shared_ptr<const ComputePipelineRegistry::Entry>& ActivePso() const noexcept { return activePso_; }
    const std::shared_ptr<const RootSignatureCatalog::Entry>& ActiveRoot() const noexcept { return activeRootEntry_; }

    using RefreshTableUmaBuffersFn = void (*)(
        void* context,
        const ScarlettDescriptorBridge* descriptors,
        UINT64 titleHandle,
        UINT tableCount) noexcept;
    using ResolveTableViewTitleVaFn = bool (*)(
        void* context,
        UINT64 titleHandle,
        UINT32 dwordOffset,
        UINT64& outTitleVa) noexcept;

    DispatchReport TryRecordDispatch(
        ID3D12GraphicsCommandList* desktop,
        const ScarlettDescriptorBridge* descriptors,
        std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
        UINT threadGroupCountX,
        UINT threadGroupCountY,
        UINT threadGroupCountZ,
        bool mockEnabled) noexcept
    {
        return TryRecordDispatch(
            desktop, descriptors, activeDesktopHeaps,
            threadGroupCountX, threadGroupCountY, threadGroupCountZ,
            mockEnabled, nullptr, nullptr, nullptr, 0u, nullptr, nullptr);
    }

    DispatchReport TryRecordTranslatedIndirectDispatch(
        ID3D12GraphicsCommandList* desktop,
        const ScarlettDescriptorBridge* descriptors,
        std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
        ID3D12CommandSignature* cmdSig,
        UINT maxCount,
        ID3D12Resource* clampedArgs,
        UINT64 clampedArgOffset,
        ID3D12Resource* countBuf,
        UINT64 countOffset,
        bool mockEnabled,
        ResolveRootGpuVaFn resolveRootVa = nullptr,
        void* resolveRootVaContext = nullptr,
        UmaRootBufferPool* umaFallbackPool = nullptr,
        RefreshTableUmaBuffersFn refreshTableUmaBuffers = nullptr,
        void* refreshTableUmaBuffersContext = nullptr,
        ResolveTableViewTitleVaFn resolveTableViewTitleVa = nullptr,
        void* resolveTableViewTitleVaContext = nullptr) noexcept
    {
        if (!desktop || !cmdSig || !clampedArgs || maxCount == 0u) {
            return {DispatchOutcome::StrictRejected, DXGI_ERROR_INVALID_CALL, "invalid-indirect-compute"};
        }
        auto& counters = GetComputeDispatchCounters();
        auto rejectOrMock = [mockEnabled, &counters](
            const char* reason,
            std::atomic<UINT64>* skipCounter = nullptr) noexcept -> DispatchReport {
            if (mockEnabled) {
                if (skipCounter) {
                    skipCounter->fetch_add(1ull, std::memory_order_relaxed);
                }
                return DispatchReport{DispatchOutcome::DiagnosticMock, S_OK, reason};
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return DispatchReport{DispatchOutcome::StrictRejected, E_NOTIMPL, reason};
        };
        if (!activePso_) {
            return rejectOrMock("missing-compute-pso", &counters.skippedMockPso);
        }
        if (activePso_->pendingTranslation || !activePso_->pipeline) {
            return rejectOrMock("mock-compute-pso", &counters.skippedMockPso);
        }
        if (!activeRootEntry_ || !activeRootEntry_->root) {
            return rejectOrMock("missing-or-unregistered-compute-root", &counters.skippedMissingRootOrMismatch);
        }
        if (!activePso_->root || activePso_->root.Get() != activeRootEntry_->root.Get()) {
            return rejectOrMock("compute-root-mismatch", &counters.skippedMissingRootOrMismatch);
        }
        if (!activePso_->translatedPlan || !activePso_->translatedRoot) {
            return rejectOrMock("non-translated-indirect-compute", &counters.skippedMockPso);
        }
        TranslatedDispatchExec exec{};
        exec.isIndirect = true;
        exec.cmdSig = cmdSig;
        exec.maxCount = maxCount;
        exec.argBuffer = clampedArgs;
        exec.argOffset = clampedArgOffset;
        exec.countBuffer = countBuf;
        exec.countOffset = countOffset;
        return TryRecordTranslatedCacheDispatchImpl(
            desktop, descriptors, activeDesktopHeaps, exec,
            mockEnabled, resolveRootVa, resolveRootVaContext, umaFallbackPool,
            refreshTableUmaBuffers, refreshTableUmaBuffersContext,
            resolveTableViewTitleVa, resolveTableViewTitleVaContext);
    }

    DispatchReport TryRecordDispatch(
        ID3D12GraphicsCommandList* desktop,
        const ScarlettDescriptorBridge* descriptors,
        std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
        UINT threadGroupCountX,
        UINT threadGroupCountY,
        UINT threadGroupCountZ,
        bool mockEnabled,
        ResolveRootGpuVaFn resolveRootVa,
        void* resolveRootVaContext,
        UmaRootBufferPool* umaFallbackPool = nullptr,
        UINT dispatchFlags = 0u,
        RefreshTableUmaBuffersFn refreshTableUmaBuffers = nullptr,
        void* refreshTableUmaBuffersContext = nullptr,
        ResolveTableViewTitleVaFn resolveTableViewTitleVa = nullptr,
        void* resolveTableViewTitleVaContext = nullptr) noexcept
    {
        if (!desktop ||
            (desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT &&
             desktop->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
            return {DispatchOutcome::StrictRejected, DXGI_ERROR_INVALID_CALL, "invalid-list"};
        }
        auto& counters = GetComputeDispatchCounters();
        auto rejectOrMock = [mockEnabled, &counters](
            const char* reason,
            std::atomic<UINT64>* skipCounter = nullptr,
            UINT failedParamIndex = UINT_MAX,
            D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            UINT64 failedTitleVa = 0ull) noexcept -> DispatchReport {
            const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
            const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
            if (mockEnabled) {
                if (skipCounter) {
                    skipCounter->fetch_add(1ull, std::memory_order_relaxed);
                }
                return DispatchReport{
                    DispatchOutcome::DiagnosticMock, S_OK, reason,
                    failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return DispatchReport{
                DispatchOutcome::StrictRejected, E_NOTIMPL, reason,
                failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
        };

        if (!activePso_) {
            return rejectOrMock("missing-compute-pso", &counters.skippedMockPso);
        }
        if (activePso_->pendingTranslation || !activePso_->pipeline) {
            return rejectOrMock("mock-compute-pso", &counters.skippedMockPso);
        }
        if (!activeRootEntry_ || !activeRootEntry_->root) {
            return rejectOrMock("missing-or-unregistered-compute-root", &counters.skippedMissingRootOrMismatch);
        }
        if (!activePso_->root || activePso_->root.Get() != activeRootEntry_->root.Get()) {
            return rejectOrMock("compute-root-mismatch", &counters.skippedMissingRootOrMismatch);
        }
        if (activePso_->translatedPlan && activePso_->translatedRoot) {
            TranslatedDispatchExec exec{};
            exec.isIndirect = false;
            exec.groupsX = threadGroupCountX;
            exec.groupsY = threadGroupCountY;
            exec.groupsZ = threadGroupCountZ;
            if ((dispatchFlags & kScarlettDispatchFlagThreadDimensions) != 0u &&
                DispatchThreadDimensionsEnabled()) {
                const auto threadGroupDims =
                    ResolveTranslatedComputeThreadGroupDimensions(*activePso_->translatedPlan);
                if (threadGroupDims[0] > 0u && threadGroupDims[1] > 0u && threadGroupDims[2] > 0u) {
                    exec.groupsX = DivideRoundUpU32(threadGroupCountX, threadGroupDims[0]);
                    exec.groupsY = DivideRoundUpU32(threadGroupCountY, threadGroupDims[1]);
                    exec.groupsZ = DivideRoundUpU32(threadGroupCountZ, threadGroupDims[2]);
                    exec.rawThreadsX = threadGroupCountX;
                    exec.convertedThreadDimensions = true;
                    GetTranslatedComputeDispatchCounters().threadDimensionsConverted.fetch_add(
                        1ull, std::memory_order_relaxed);
                } else {
                    GetTranslatedComputeDispatchCounters().threadDimensionsMissing.fetch_add(
                        1ull, std::memory_order_relaxed);
                }
            }
            return TryRecordTranslatedCacheDispatchImpl(
                desktop, descriptors, activeDesktopHeaps,
                exec,
                mockEnabled, resolveRootVa, resolveRootVaContext, umaFallbackPool,
                refreshTableUmaBuffers, refreshTableUmaBuffersContext,
                resolveTableViewTitleVa, resolveTableViewTitleVaContext);
        }
        if (activeRootEntry_->params.size() > kMaxRootTables) {
            return rejectOrMock("too-many-root-params", &counters.skippedMissingRootOrMismatch);
        }
        const bool extendedEnabled = ComputeExtendedEnabled();
        if (!activeRootEntry_->AllParamsAreDescriptorTables()) {
            if (!extendedEnabled) {
                return rejectOrMock("unsupported-non-table-root-param", &counters.skippedExtendedDisabled);
            }
            if (!activeRootEntry_->AllParamsSupportedForCompute()) {
                return rejectOrMock("unsupported-root-param-type", &counters.skippedExtendedDisabled);
            }
        }

        std::array<D3D12_GPU_DESCRIPTOR_HANDLE, kMaxRootTables> resolvedHandles{};
        std::array<Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>, kMaxRootTables>
            pendingTableLeases{};
        std::array<bool, kMaxRootTables> tableUsedDynamicLease{};
        std::array<const UINT32*, kMaxRootTables> resolvedConstantPtrs{};
        std::array<ResolvedRootGpuVa, kMaxRootTables> resolvedRootVas{};
        std::array<ParamUsagePolicy, kMaxRootTables> paramPolicies{};
        std::array<bool, kMaxRootTables> useDummyForParam{};
        bool needDummyUavScratch = false;
        bool needDummyReadScratch = false;
        const UINT paramCount = static_cast<UINT>(activeRootEntry_->params.size());
        for (UINT i = 0u; i < paramCount; ++i) {
            const auto& param = activeRootEntry_->params[i];
            UINT64 fallbackTitleVa = 0ull;
            paramPolicies[i] = ClassifyParamUsagePolicy(i, param, fallbackTitleVa);
            switch (param.type) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
                if (!stagedTables_[i].bound) {
                    return rejectOrMock("unbound-descriptor-table", &counters.skippedUnboundParam, i, param.type, 0ull);
                }
                if (!descriptors) {
                    return rejectOrMock("missing-descriptor-bridge", &counters.skippedUnresolvedTable);
                }
                const bool boundedTable =
                    !param.tableHasUnboundedRange && param.tableDescriptorCount != 0u;
                const bool rootHasCbv = activeRootEntry_->TableHasCbvRange(i);
                const UINT tableCount = activeRootEntry_->EstimateTableDescriptorCount(i, 512u, 8192u);
                ID3D12DescriptorHeap* visibleHeap = nullptr;
                UINT heapIdx = 0u;
                D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                const HRESULT resolveHr = descriptors->ResolveGpuTableForTranslated(
                    stagedTables_[i].titleHandle, tableCount, resolvedHandles[i],
                    &visibleHeap, &heapIdx, &heapType, &pendingTableLeases[i],
                    boundedTable, boundedTable && rootHasCbv);
                if (FAILED(resolveHr) || !visibleHeap) {
                    return rejectOrMock("unresolved-descriptor-table", &counters.skippedUnresolvedTable);
                }
                const bool heapBound = std::find(
                    activeDesktopHeaps.begin(), activeDesktopHeaps.end(), visibleHeap) != activeDesktopHeaps.end();
                if (!heapBound) {
                    return rejectOrMock("descriptor-heap-not-bound", &counters.skippedUnresolvedTable);
                }
                if (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && refreshTableUmaBuffers) {
                    refreshTableUmaBuffers(
                        refreshTableUmaBuffersContext, descriptors, stagedTables_[i].titleHandle, tableCount);
                }
                tableUsedDynamicLease[i] = (pendingTableLeases[i] != nullptr);
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
                if (param.num32BitValues == 0u || param.num32BitValues > StagedRootConstants::kMaxDwordsPerParam) {
                    return rejectOrMock("root-constants-size-unsupported", &counters.skippedUnboundParam, i, param.type, 0ull);
                }
                UINT stagedCount = 0u;
                if (!stagedConstants_.TryGetPadded(i, resolvedConstantPtrs[i], stagedCount) || !resolvedConstantPtrs[i]) {
                    return rejectOrMock("unbound-root-constants", &counters.skippedUnboundParam, i, param.type, 0ull);
                }
                break;
            }
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
            case D3D12_ROOT_PARAMETER_TYPE_UAV: {
                if (paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced) {
                    // Shader bytecode does not declare or access this root parameter at all.
                    // Skip validation and binding cleanly even if unbound, null, or stale.
                    break;
                }
                if (paramPolicies[i] == ParamUsagePolicy::OptionalInactive) {
                    // Shader guard guarantees this optional slot is neither read nor written;
                    // bind a per-slot scratch slice directly so stale/lazy title VAs are never
                    // materialized or promoted for an inactive slot.
                    useDummyForParam[i] = true;
                    if (param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                        needDummyUavScratch = true;
                    } else {
                        needDummyReadScratch = true;
                    }
                    break;
                }
                const auto& staged = stagedRootDescriptors_[i];
                const bool hasExplicitBinding = staged.bound && staged.type == param.type;
                UINT64 effectiveTitleVa = 0ull;
                if (hasExplicitBinding) {
                    effectiveTitleVa = staged.titleVa;
                } else if (fallbackTitleVa != 0ull) {
                    effectiveTitleVa = fallbackTitleVa;
                } else {
                    const char* reason = (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                        ? "unbound-root-cbv"
                        : (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "unbound-root-srv" : "unbound-root-uav");
                    return rejectOrMock(reason, &counters.skippedUnboundParam, i, param.type, 0ull);
                }
                if (effectiveTitleVa == 0ull) {
                    const char* reason = (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                        ? "null-root-cbv-va"
                        : (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "null-root-srv-va" : "null-root-uav-va");
                    return rejectOrMock(reason, &counters.skippedUnbackedRootVa, i, param.type, 0ull);
                }
                if (!resolveRootVa && !umaFallbackPool) {
                    return rejectOrMock("missing-root-va-resolver", &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
                }
                ResolvedRootGpuVa resolved{};
                bool resolvedOk = false;
                if (resolveRootVa) {
                    resolvedOk = resolveRootVa(resolveRootVaContext, effectiveTitleVa, param.type, resolved);
                }
                const auto isCompatibleForParam = [](const ResolvedRootGpuVa& r,
                                                     D3D12_ROOT_PARAMETER_TYPE ptype) noexcept -> bool {
                    if (!r.resource ||
                        r.gpuVirtualAddress == 0ull ||
                        r.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                        r.remainingBytes == 0ull) {
                        return false;
                    }
                    if (ptype == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                        return (r.gpuVirtualAddress & 255ull) == 0ull;
                    }
                    if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                        return (r.gpuVirtualAddress & 3ull) == 0ull &&
                               (r.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
                               r.remainingBytes >= 4ull;
                    }
                    return (r.gpuVirtualAddress & 3ull) == 0ull &&
                           (r.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                           r.remainingBytes >= 4ull;
                };
                if ((!resolvedOk || !isCompatibleForParam(resolved, param.type)) &&
                    umaFallbackPool &&
                    (param.type == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                     param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                     param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
                    Microsoft::WRL::ComPtr<ID3D12Device> device;
                    ResolvedRootGpuVa umaResolved{};
                    if (SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) && device &&
                        umaFallbackPool->Resolve(device.Get(), effectiveTitleVa, param.type, umaResolved)) {
                        resolved = std::move(umaResolved);
                        resolvedOk = true;
                    }
                }
                if (!resolvedOk ||
                    !resolved.resource ||
                    resolved.gpuVirtualAddress == 0ull ||
                    resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                    resolved.remainingBytes == 0ull) {
                    const char* reason = (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
                        ? "unbacked-root-cbv-va"
                        : (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV ? "unbacked-root-srv-va" : "unbacked-root-uav-va");
                    return rejectOrMock(reason, &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
                }
                if (param.type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                    if ((resolved.gpuVirtualAddress & 255ull) != 0ull) {
                        return rejectOrMock("unaligned-root-cbv-va", &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
                    }
                } else if (param.type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                    if ((resolved.gpuVirtualAddress & 3ull) != 0ull ||
                        (resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
                        resolved.remainingBytes < 4ull) {
                        return rejectOrMock("incompatible-root-srv-va", &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
                    }
                } else {
                    if ((resolved.gpuVirtualAddress & 3ull) != 0ull ||
                        (resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 ||
                        resolved.remainingBytes < 4ull) {
                        return rejectOrMock("incompatible-root-uav-va", &counters.skippedUnbackedRootVa, i, param.type, effectiveTitleVa);
                    }
                }
                resolvedRootVas[i] = std::move(resolved);
                break;
            }
            default:
                return rejectOrMock("unsupported-root-param-type", &counters.skippedExtendedDisabled);
            }
        }

        // Validate thread-group counts and per-kernel Root UAV/SRV byte bounds BEFORE
        // recording any GPU commands (Root UAV/SRV have zero hardware bounds checking on PC!).
        if (threadGroupCountX == 0u || threadGroupCountY == 0u || threadGroupCountZ == 0u) {
            return rejectOrMock("zero-thread-groups", &counters.skippedUnbackedRootVa);
        }
        const UINT64 totalGroups =
            static_cast<UINT64>(threadGroupCountX) *
            static_cast<UINT64>(threadGroupCountY) *
            static_cast<UINT64>(threadGroupCountZ);
        if (totalGroups > 0x01000000ull) {
            return rejectOrMock("excessive-thread-groups", &counters.skippedUnbackedRootVa);
        }
        {
            UINT boundsFailedParam = UINT_MAX;
            if (!ValidateKnownKernelRootBufferBounds(
                    paramCount,
                    resolvedRootVas,
                    paramPolicies,
                    useDummyForParam,
                    threadGroupCountX,
                    boundsFailedParam)) {
                const D3D12_ROOT_PARAMETER_TYPE failType =
                    (boundsFailedParam < paramCount)
                        ? activeRootEntry_->params[boundsFailedParam].type
                        : D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                const UINT64 failVa =
                    (boundsFailedParam < paramCount)
                        ? stagedRootDescriptors_[boundsFailedParam].titleVa
                        : 0ull;
                return rejectOrMock(
                    "root-va-insufficient-bounds",
                    &counters.skippedUnbackedRootVa,
                    boundsFailedParam,
                    failType,
                    failVa);
            }
        }

        D3D12_GPU_VIRTUAL_ADDRESS dummyScratchGpuVa = 0ull;
        if (needDummyUavScratch) {
            dummyScratchGpuVa = EnsureDummyScratchBuffer(desktop);
            if (dummyScratchGpuVa == 0ull || !dummyScratchBuffer_) {
                return rejectOrMock("dummy-scratch-alloc-failed", &counters.skippedUnbackedRootVa);
            }
            if (!RetainObject(dummyScratchBuffer_.Get())) {
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            }
        }
        D3D12_GPU_VIRTUAL_ADDRESS dummyReadScratchGpuVa = 0ull;
        if (needDummyReadScratch) {
            dummyReadScratchGpuVa = EnsureDummyReadScratchBuffer(desktop);
            if (dummyReadScratchGpuVa == 0ull || !dummyReadScratchBuffer_) {
                return rejectOrMock("dummy-scratch-alloc-failed", &counters.skippedUnbackedRootVa);
            }
            if (!RetainObject(dummyReadScratchBuffer_.Get())) {
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            }
        }
        if (!RetainObject(activePso_->pipeline.Get()) || !RetainObject(activeRootEntry_->root.Get())) {
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
        // Retain EVERY resolved resource BEFORE recording any barriers/copies/dispatch
        // so a mid-path allocation failure or pool eviction can never destroy an in-flight buffer.
        for (UINT i = 0u; i < paramCount; ++i) {
            if (resolvedRootVas[i].resource && !RetainObject(resolvedRootVas[i].resource.Get())) {
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            }
        }

        // Reconcile D3D12 resource states for UMA-pool-backed buffers (each starts and
        // ends every command list in D3D12_RESOURCE_STATE_COMMON, via implicit promotion
        // decay on single-state lists or explicit restore-to-COMMON on mixed-state lists).
        struct UmaResourceUse {
            ID3D12Resource* resource = nullptr;
            bool wantsUav = false;
            bool wantsSrv = false;
            bool wantsCbv = false;
            UINT64 minSrvOffset = UINT64_MAX;
            UINT64 copyBytes = 0ull;
            Microsoft::WRL::ComPtr<ID3D12Resource> shadow;
            D3D12_GPU_VIRTUAL_ADDRESS origBaseGpuVa = 0ull;
            D3D12_GPU_VIRTUAL_ADDRESS shadowBaseGpuVa = 0ull;
        };
        std::array<UmaResourceUse, kMaxRootTables> umaUses{};
        UINT umaUseCount = 0u;
        for (UINT i = 0u; i < paramCount; ++i) {
            if (useDummyForParam[i] || paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced ||
                !resolvedRootVas[i].isUmaPoolBacked || !resolvedRootVas[i].resource) {
                continue;
            }
            const auto ptype = activeRootEntry_->params[i].type;
            if (ptype != D3D12_ROOT_PARAMETER_TYPE_UAV &&
                ptype != D3D12_ROOT_PARAMETER_TYPE_SRV &&
                ptype != D3D12_ROOT_PARAMETER_TYPE_CBV) {
                continue;
            }
            ID3D12Resource* res = resolvedRootVas[i].resource.Get();
            UINT idx = umaUseCount;
            for (UINT u = 0u; u < umaUseCount; ++u) {
                if (umaUses[u].resource == res) {
                    idx = u;
                    break;
                }
            }
            if (idx == umaUseCount) {
                umaUses[umaUseCount++] = UmaResourceUse{res, false, false, false, UINT64_MAX, 0ull, nullptr, 0ull, 0ull};
            }
            if (ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                umaUses[idx].wantsUav = true;
            } else {
                if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                    umaUses[idx].wantsSrv = true;
                } else {
                    umaUses[idx].wantsCbv = true;
                }
                const D3D12_GPU_VIRTUAL_ADDRESS baseVa = res->GetGPUVirtualAddress();
                if (baseVa != 0ull && resolvedRootVas[i].gpuVirtualAddress >= baseVa) {
                    const UINT64 off = resolvedRootVas[i].gpuVirtualAddress - baseVa;
                    if (off < umaUses[idx].minSrvOffset) {
                        umaUses[idx].minSrvOffset = off;
                    }
                }
            }
        }

        // Pre-allocate and retain all shadow buffers needed for simultaneous SRV+UAV aliasing
        // BEFORE recording any commands onto desktop. Reuse the per-recording shadow buffer for
        // the common single-aliased-resource case to avoid per-dispatch 4 MiB VRAM churn.
        bool usedReusableShadow = false;
        for (UINT u = 0u; u < umaUseCount; ++u) {
            auto& use = umaUses[u];
            if (!(use.wantsUav && (use.wantsSrv || use.wantsCbv))) {
                continue;
            }
            const D3D12_RESOURCE_DESC resDesc = use.resource->GetDesc();
            const D3D12_GPU_VIRTUAL_ADDRESS origBaseGpuVa = use.resource->GetGPUVirtualAddress();
            if (origBaseGpuVa == 0ull || resDesc.Width == 0ull) {
                return rejectOrMock("uma-shadow-alloc-failed", &counters.skippedUnbackedRootVa);
            }
            const UINT64 copyStart = (use.minSrvOffset < resDesc.Width) ? (use.minSrvOffset & ~255ull) : 0ull;
            const UINT64 copyBytes = resDesc.Width - copyStart;
            if (copyBytes == 0ull) {
                return rejectOrMock("uma-shadow-alloc-failed", &counters.skippedUnbackedRootVa);
            }
            Microsoft::WRL::ComPtr<ID3D12Resource> shadow;
            if (!usedReusableShadow) {
                shadow = EnsureReusableReadShadowBuffer(desktop, copyBytes);
                usedReusableShadow = true;
            } else {
                shadow = CreateTransientReadShadowBuffer(desktop, copyBytes);
            }
            if (!shadow || !RetainObject(shadow.Get())) {
                return rejectOrMock("uma-shadow-alloc-failed", &counters.skippedUnbackedRootVa);
            }
            const D3D12_GPU_VIRTUAL_ADDRESS shadowBaseGpuVa = shadow->GetGPUVirtualAddress();
            if (shadowBaseGpuVa == 0ull) {
                return rejectOrMock("uma-shadow-alloc-failed", &counters.skippedUnbackedRootVa);
            }
            use.minSrvOffset = copyStart;
            use.copyBytes = copyBytes;
            use.shadow = std::move(shadow);
            use.origBaseGpuVa = origBaseGpuVa;
            use.shadowBaseGpuVa = shadowBaseGpuVa;
        }

        size_t pendingTableLeaseCount = 0u;
        for (UINT i = 0u; i < paramCount; ++i) {
            if (pendingTableLeases[i]) {
                ++pendingTableLeaseCount;
            }
        }
        if (pendingTableLeaseCount > 0u) {
            try {
                dynamicTableLeases_.reserve(dynamicTableLeases_.size() + pendingTableLeaseCount);
            } catch (const std::bad_alloc&) {
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            }
        }

        std::array<ID3D12Resource*, kMaxRootTables * 2u> postDispatchRestoreCommon{};
        UINT postDispatchRestoreCount = 0u;
        if (umaUseCount > 0u) {
            std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables * 2u> preBarriers{};
            UINT preBarrierCount = 0u;
            auto pushTransition = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
                if (before != after && preBarrierCount < preBarriers.size()) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
                    preBarriers[preBarrierCount++] = b;
                }
            };
            auto pushUavBarrier = [&](ID3D12Resource* res) noexcept {
                if (preBarrierCount < preBarriers.size()) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    b.UAV.pResource = res;
                    preBarriers[preBarrierCount++] = b;
                }
            };
            auto flushPreBarriers = [&]() noexcept {
                if (preBarrierCount > 0u) {
                    desktop->ResourceBarrier(preBarrierCount, preBarriers.data());
                    preBarrierCount = 0u;
                }
            };
            auto findOrAddTrackedIdx = [&](ID3D12Resource* res, bool& outFound) noexcept -> size_t {
                for (size_t idx = 0u; idx < trackedUmaPoolStates_.size(); ++idx) {
                    if (trackedUmaPoolStates_[idx].resource == res) {
                        outFound = true;
                        return idx;
                    }
                }
                outFound = false;
                try {
                    trackedUmaPoolStates_.push_back(TrackedUmaPoolState{res, D3D12_RESOURCE_STATE_COMMON, false});
                    return trackedUmaPoolStates_.size() - 1u;
                } catch (const std::bad_alloc&) {
                    return SIZE_MAX;
                }
            };

            for (UINT u = 0u; u < umaUseCount; ++u) {
                auto& use = umaUses[u];
                bool found = false;
                const size_t trackedIdx = findOrAddTrackedIdx(use.resource, found);
                if (trackedIdx == SIZE_MAX) {
                    counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                    return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
                }
                if (use.wantsUav && (use.wantsSrv || use.wantsCbv)) {
                    // Same UMA backing buffer bound as both SRV and UAV in a single dispatch:
                    // snapshot the needed slice into a read-only shadow buffer for the SRV binding so
                    // D3D12 Debug Layer never sees simultaneous SRV+UAV state conflict.
                    bool shadowFound = false;
                    const size_t shadowIdx = findOrAddTrackedIdx(use.shadow.Get(), shadowFound);
                    if (shadowIdx == SIZE_MAX) {
                        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                        return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
                    }
                    const D3D12_RESOURCE_STATES shadowReadState =
                        (use.wantsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON) |
                        (use.wantsCbv ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON);
                    pushTransition(use.shadow.Get(), trackedUmaPoolStates_[shadowIdx].state, D3D12_RESOURCE_STATE_COPY_DEST);
                    pushTransition(use.resource, trackedUmaPoolStates_[trackedIdx].state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    flushPreBarriers();
                    desktop->CopyBufferRegion(use.shadow.Get(), 0ull, use.resource, use.minSrvOffset, use.copyBytes);
                    pushTransition(use.shadow.Get(), D3D12_RESOURCE_STATE_COPY_DEST, shadowReadState);
                    pushTransition(use.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    trackedUmaPoolStates_[trackedIdx].state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    trackedUmaPoolStates_[trackedIdx].explicitlyTransitioned = true;
                    trackedUmaPoolStates_[shadowIdx].state = shadowReadState;
                    trackedUmaPoolStates_[shadowIdx].explicitlyTransitioned = true;
                    if (postDispatchRestoreCount < postDispatchRestoreCommon.size()) {
                        postDispatchRestoreCommon[postDispatchRestoreCount++] = use.resource;
                    }
                    if (postDispatchRestoreCount < postDispatchRestoreCommon.size()) {
                        postDispatchRestoreCommon[postDispatchRestoreCount++] = use.shadow.Get();
                    }
                    for (UINT i = 0u; i < paramCount; ++i) {
                        if (!useDummyForParam[i] &&
                            (activeRootEntry_->params[i].type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                             activeRootEntry_->params[i].type == D3D12_ROOT_PARAMETER_TYPE_CBV) &&
                            resolvedRootVas[i].resource.Get() == use.resource) {
                            const UINT64 offsetFromCopyStart =
                                (resolvedRootVas[i].gpuVirtualAddress - use.origBaseGpuVa) - use.minSrvOffset;
                            resolvedRootVas[i].resource = use.shadow;
                            resolvedRootVas[i].gpuVirtualAddress = use.shadowBaseGpuVa + offsetFromCopyStart;
                            resolvedRootVas[i].desc = use.shadow->GetDesc();
                            resolvedRootVas[i].isUmaPoolBacked = false;
                        }
                    }
                } else {
                    const D3D12_RESOURCE_STATES needed = use.wantsUav
                        ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                        : ((use.wantsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON) |
                           (use.wantsCbv ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON));
                    auto& tracked = trackedUmaPoolStates_[trackedIdx];
                    if (!found) {
                        // First access in this CL: rely on implicit promotion from COMMON so
                        // single-state buffer lists decay back to COMMON at ExecuteCommandLists.
                        tracked.state = needed;
                        tracked.explicitlyTransitioned = false;
                    } else if (tracked.state == needed) {
                        if (needed == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                            pushUavBarrier(use.resource);
                        }
                    } else {
                        pushTransition(use.resource, tracked.state, needed);
                        tracked.state = needed;
                        tracked.explicitlyTransitioned = true;
                        if (postDispatchRestoreCount < postDispatchRestoreCommon.size()) {
                            postDispatchRestoreCommon[postDispatchRestoreCount++] = use.resource;
                        }
                    }
                }
            }
            flushPreBarriers();
        }

        for (UINT i = 0u; i < paramCount; ++i) {
            if (pendingTableLeases[i]) {
                dynamicTableLeases_.push_back(std::move(pendingTableLeases[i]));
            }
        }

        if (lastDesktopPso_ != activePso_->pipeline.Get()) {
            desktop->SetPipelineState(activePso_->pipeline.Get());
            lastDesktopPso_ = activePso_->pipeline.Get();
            ++desktopStateEpoch_;
        }
        const bool rebindRoot = rootNeedsRebind_ || lastDesktopRoot_ != activeRootEntry_->root.Get();
        if (rebindRoot) {
            desktop->SetComputeRootSignature(activeRootEntry_->root.Get());
            lastDesktopRoot_ = activeRootEntry_->root.Get();
            rootNeedsRebind_ = false;
            desktopSlotBoundDummy_ = {};
            lastDesktopRootGpuVas_ = {};
            ++desktopStateEpoch_;
        }
        for (UINT i = 0u; i < paramCount; ++i) {
            const auto& param = activeRootEntry_->params[i];
            switch (param.type) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                if (rebindRoot || stagedTables_[i].dirty || tableUsedDynamicLease[i]) {
                    desktop->SetComputeRootDescriptorTable(i, resolvedHandles[i]);
                    stagedTables_[i].dirty = false;
                }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                if (rebindRoot || stagedConstantsDirty_[i]) {
                    desktop->SetComputeRoot32BitConstants(i, param.num32BitValues, resolvedConstantPtrs[i], 0u);
                    stagedConstantsDirty_[i] = false;
                }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
                if (paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced) {
                    if (rebindRoot) {
                        stagedRootDescriptors_[i].dirty = true;
                    }
                    break;
                }
                if (useDummyForParam[i]) {
                    const D3D12_GPU_VIRTUAL_ADDRESS dummyVa =
                        dummyReadScratchGpuVa + static_cast<UINT64>(i) * kDummySlotStrideBytes;
                    if (rebindRoot || !desktopSlotBoundDummy_[i] || stagedRootDescriptors_[i].dirty ||
                        lastDesktopRootGpuVas_[i] != dummyVa) {
                        desktop->SetComputeRootConstantBufferView(i, dummyVa);
                        desktopSlotBoundDummy_[i] = true;
                        stagedRootDescriptors_[i].dirty = false;
                        lastDesktopRootGpuVas_[i] = dummyVa;
                    }
                } else if (rebindRoot || stagedRootDescriptors_[i].dirty || desktopSlotBoundDummy_[i] ||
                           lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress) {
                    desktop->SetComputeRootConstantBufferView(i, resolvedRootVas[i].gpuVirtualAddress);
                    desktopSlotBoundDummy_[i] = false;
                    stagedRootDescriptors_[i].dirty = false;
                    lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
                }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
                if (paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced) {
                    if (rebindRoot) {
                        stagedRootDescriptors_[i].dirty = true;
                    }
                    break;
                }
                if (useDummyForParam[i]) {
                    const D3D12_GPU_VIRTUAL_ADDRESS dummyVa =
                        dummyReadScratchGpuVa + static_cast<UINT64>(i) * kDummySlotStrideBytes;
                    if (rebindRoot || !desktopSlotBoundDummy_[i] || stagedRootDescriptors_[i].dirty ||
                        lastDesktopRootGpuVas_[i] != dummyVa) {
                        desktop->SetComputeRootShaderResourceView(i, dummyVa);
                        desktopSlotBoundDummy_[i] = true;
                        stagedRootDescriptors_[i].dirty = false;
                        lastDesktopRootGpuVas_[i] = dummyVa;
                    }
                } else if (rebindRoot || stagedRootDescriptors_[i].dirty || desktopSlotBoundDummy_[i] ||
                           lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress) {
                    desktop->SetComputeRootShaderResourceView(i, resolvedRootVas[i].gpuVirtualAddress);
                    desktopSlotBoundDummy_[i] = false;
                    stagedRootDescriptors_[i].dirty = false;
                    lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
                }
                break;
            case D3D12_ROOT_PARAMETER_TYPE_UAV:
                if (paramPolicies[i] == ParamUsagePolicy::UnusedUnreferenced) {
                    if (rebindRoot) {
                        stagedRootDescriptors_[i].dirty = true;
                    }
                    break;
                }
                if (useDummyForParam[i]) {
                    const D3D12_GPU_VIRTUAL_ADDRESS dummyVa =
                        dummyScratchGpuVa + static_cast<UINT64>(i) * kDummySlotStrideBytes;
                    if (rebindRoot || !desktopSlotBoundDummy_[i] || stagedRootDescriptors_[i].dirty ||
                        lastDesktopRootGpuVas_[i] != dummyVa) {
                        desktop->SetComputeRootUnorderedAccessView(i, dummyVa);
                        desktopSlotBoundDummy_[i] = true;
                        stagedRootDescriptors_[i].dirty = false;
                        lastDesktopRootGpuVas_[i] = dummyVa;
                    }
                } else if (rebindRoot || stagedRootDescriptors_[i].dirty || desktopSlotBoundDummy_[i] ||
                           lastDesktopRootGpuVas_[i] != resolvedRootVas[i].gpuVirtualAddress ||
                           (!stagedRootDescriptors_[i].bound && resolvedRootVas[i].gpuVirtualAddress != 0ull)) {
                    desktop->SetComputeRootUnorderedAccessView(i, resolvedRootVas[i].gpuVirtualAddress);
                    desktopSlotBoundDummy_[i] = false;
                    stagedRootDescriptors_[i].dirty = false;
                    lastDesktopRootGpuVas_[i] = resolvedRootVas[i].gpuVirtualAddress;
                }
                break;
            default:
                break;
            }
        }
        desktop->Dispatch(threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        if (postDispatchRestoreCount > 0u) {
            std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables * 2u> restoreBarriers{};
            UINT restoreCount = 0u;
            for (UINT r = 0u; r < postDispatchRestoreCount; ++r) {
                ID3D12Resource* res = postDispatchRestoreCommon[r];
                for (auto& t : trackedUmaPoolStates_) {
                    if (t.resource == res && t.state != D3D12_RESOURCE_STATE_COMMON) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition = {
                            res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            t.state, D3D12_RESOURCE_STATE_COMMON};
                        restoreBarriers[restoreCount++] = b;
                        t.state = D3D12_RESOURCE_STATE_COMMON;
                        t.explicitlyTransitioned = true;
                        break;
                    }
                }
            }
            if (restoreCount > 0u) {
                desktop->ResourceBarrier(restoreCount, restoreBarriers.data());
            }
        }
        counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
        return {DispatchOutcome::RecordedNative, S_OK, "native-dispatch"};
    }

    void AppendSubmissionObjects(std::vector<IUnknown*>& keepAlive) const
    {
        for (const auto& obj : retainedObjects_) {
            if (obj) {
                keepAlive.push_back(obj.Get());
            }
        }
        for (const auto& lease : dynamicTableLeases_) {
            if (lease) {
                keepAlive.push_back(lease.Get());
            }
        }
    }

    // Release list-held dynamic descriptor table leases once ExecuteCommandLists
    // has transferred ownership into the submission fence keep-alive batch.
    void ReleaseSubmittedLeases() noexcept
    {
        dynamicTableLeases_.clear();
    }

    void Reset() noexcept
    {
        activePso_.reset();
        activeTitlePso_ = nullptr;
        activeRootEntry_.reset();
        activeTitleRoot_ = nullptr;
        stagedTables_ = {};
        stagedConstants_.Reset();
        stagedConstantsDirty_ = {};
        stagedRootDescriptors_ = {};
        desktopSlotBoundDummy_ = {};
        lastDesktopRootGpuVas_ = {};
        lastDesktopPso_ = nullptr;
        lastDesktopRoot_ = nullptr;
        rootNeedsRebind_ = false;
        ++desktopStateEpoch_;
        ++stageNonConstEpoch_;
        ++stageConstEpoch_;
        cachedHeapCount_ = 0u;
        cachedHeapKey0_ = nullptr;
        cachedHeapKey1_ = nullptr;
        cachedViewHeap_ = nullptr;
        cachedSamplerHeap_ = nullptr;
        cachedStrideBridge_ = nullptr;
        cachedLiveStride_ = nullptr;
        retainedQuickSet_.fill(nullptr);
        retainedObjects_.clear();
        dynamicTableLeases_.clear();
        trackedUmaPoolStates_.clear();
    }

private:
    struct TranslatedDispatchExec {
        bool isIndirect = false;
        bool convertedThreadDimensions = false;
        UINT groupsX = 0u;
        UINT groupsY = 0u;
        UINT groupsZ = 0u;
        UINT rawThreadsX = 0u;
        ID3D12CommandSignature* cmdSig = nullptr;
        UINT maxCount = 0u;
        ID3D12Resource* argBuffer = nullptr;
        UINT64 argOffset = 0ull;
        ID3D12Resource* countBuffer = nullptr;
        UINT64 countOffset = 0ull;
    };

    DispatchReport TryRecordTranslatedCacheDispatchImpl(
        ID3D12GraphicsCommandList* desktop,
        const ScarlettDescriptorBridge* descriptors,
        std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
        const TranslatedDispatchExec& exec,
        bool mockEnabled,
        ResolveRootGpuVaFn resolveRootVa,
        void* resolveRootVaContext,
        UmaRootBufferPool* umaFallbackPool,
        RefreshTableUmaBuffersFn refreshTableUmaBuffers = nullptr,
        void* refreshTableUmaBuffersContext = nullptr,
        ResolveTableViewTitleVaFn resolveTableViewTitleVa = nullptr,
        void* resolveTableViewTitleVaContext = nullptr) noexcept
    {
        auto& counters = GetComputeDispatchCounters();
        const auto& plan = *activePso_->translatedPlan;
        const auto trace = [&plan](bool recorded, const char* reason) noexcept {
            auto& translated = GetTranslatedComputeDispatchCounters();
            auto& count = recorded ? translated.recorded : translated.skipped;
            const auto n = count.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if ((n <= 16ull || std::has_single_bit(n)) && pc_compat::TraceEnabled()) {
                const auto& hash = plan.sourceSha256;
                pc_compat::Trace(
                    "[pc_compat][translated-compute] %s reason=%s sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                    recorded ? "exec" : "skip", reason,
                    unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                    unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
            }
        };
        auto rejectOrMock = [mockEnabled, &counters, &trace](
            const char* reason,
            std::atomic<UINT64>* skipCounter = nullptr,
            UINT failedParamIndex = UINT_MAX,
            D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            UINT64 failedTitleVa = 0ull) noexcept -> DispatchReport {
            trace(false, reason);
            const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
            const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
            if (mockEnabled) {
                if (skipCounter) {
                    skipCounter->fetch_add(1ull, std::memory_order_relaxed);
                }
                return DispatchReport{
                    DispatchOutcome::DiagnosticMock, S_OK, reason,
                    failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return DispatchReport{
                DispatchOutcome::StrictRejected, E_NOTIMPL, reason,
                failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
        };

        UINT dispatchGroupsX = exec.groupsX;
        const UINT dispatchGroupsY = exec.groupsY;
        const UINT dispatchGroupsZ = exec.groupsZ;
        if (exec.isIndirect) {
            if (!exec.cmdSig || !exec.argBuffer || exec.maxCount == 0u) {
                return rejectOrMock("translated-invalid-indirect-args", &counters.skippedUnbackedRootVa);
            }
        } else {
            if (dispatchGroupsX == 0u || dispatchGroupsY == 0u || dispatchGroupsZ == 0u) {
                return rejectOrMock("translated-zero-thread-groups", &counters.skippedUnbackedRootVa);
            }
            if (dispatchGroupsX > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION &&
                dispatchGroupsY == 1u && dispatchGroupsZ == 1u) {
                static std::atomic<bool> s_loggedOversized1d{false};
                if (!s_loggedOversized1d.exchange(true, std::memory_order_relaxed) &&
                    pc_compat::TraceEnabled()) {
                    const auto& hash = plan.sourceSha256;
                    pc_compat::Trace(
                        "[pc_compat][translated-compute] clamped oversized 1D dispatch groupsX=%u -> %u "
                        "sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                        dispatchGroupsX, D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION,
                        unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                        unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
                }
                dispatchGroupsX = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
            }
            if (dispatchGroupsX > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
                dispatchGroupsY > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
                dispatchGroupsZ > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) {
                return rejectOrMock("translated-group-dimension-limit", &counters.skippedUnbackedRootVa);
            }
            const UINT64 totalGroups =
                static_cast<UINT64>(dispatchGroupsX) *
                static_cast<UINT64>(dispatchGroupsY) *
                static_cast<UINT64>(dispatchGroupsZ);
            if (totalGroups > 0x01000000ull) {
                return rejectOrMock("translated-excessive-thread-groups", &counters.skippedUnbackedRootVa);
            }
        }

        ID3D12DescriptorHeap* boundViewHeap = nullptr;
        ID3D12DescriptorHeap* boundSamplerHeap = nullptr;
        const UINT activeHeapCount = static_cast<UINT>(activeDesktopHeaps.size());
        ID3D12DescriptorHeap* const hk0 = (activeHeapCount > 0u) ? activeDesktopHeaps[0] : nullptr;
        ID3D12DescriptorHeap* const hk1 = (activeHeapCount > 1u) ? activeDesktopHeaps[1] : nullptr;
        if (activeHeapCount <= 2u && activeHeapCount == cachedHeapCount_ &&
            hk0 == cachedHeapKey0_ && hk1 == cachedHeapKey1_) {
            boundViewHeap = cachedViewHeap_;
            boundSamplerHeap = cachedSamplerHeap_;
        } else {
            for (auto* heap : activeDesktopHeaps) {
                if (!heap) {
                    continue;
                }
                const auto desc = heap->GetDesc();
                if ((desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0) {
                    if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                        boundViewHeap = heap;
                    } else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                        boundSamplerHeap = heap;
                    }
                }
            }
            if (activeHeapCount <= 2u) {
                cachedHeapCount_ = activeHeapCount;
                cachedHeapKey0_ = hk0;
                cachedHeapKey1_ = hk1;
                if (cachedViewHeap_ != boundViewHeap) {
                    cachedStrideBridge_ = nullptr;
                    cachedLiveStride_ = nullptr;
                }
                cachedViewHeap_ = boundViewHeap;
                cachedSamplerHeap_ = boundSamplerHeap;
            }
        }
        if (!boundViewHeap) {
            GetTranslatedComputeDispatchCounters().skipHeap.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
        }
        std::shared_ptr<const Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>> fallbackSamplerHold;
        ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
        if (!boundSamplerHeap) {
            Microsoft::WRL::ComPtr<ID3D12Device> dev;
            if (SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
                fallbackSamplerHold = AcquireComputeFallbackSamplerHeap(dev.Get());
                if (fallbackSamplerHold && *fallbackSamplerHold) {
                    fallbackSamplerHeap = fallbackSamplerHold->Get();
                }
            }
            if (!fallbackSamplerHeap) {
                GetTranslatedComputeDispatchCounters().skipHeap.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
            }
        }

        bool anyRootBindingStaged = false;
        for (const auto& t : stagedTables_) {
            if (t.bound) {
                anyRootBindingStaged = true;
                break;
            }
        }
        if (!anyRootBindingStaged) {
            for (const auto& rd : stagedRootDescriptors_) {
                if (rd.bound) {
                    anyRootBindingStaged = true;
                    break;
                }
            }
        }
        if (!anyRootBindingStaged) {
            for (UINT p = 0u; p < StagedRootConstants::kMaxParams; ++p) {
                const UINT32* ptr = nullptr;
                UINT count = 0u;
                if (stagedConstants_.TryGetPadded(p, ptr, count)) {
                    anyRootBindingStaged = true;
                    break;
                }
            }
        }

        enum class UdFailSubcase : UINT8 {
            None = 0u,
            Const,
            TableUnbound,
            TableResolve,
            TableHeapBound,
            TableLimit,
        };
        UdFailSubcase udFailSubcase = UdFailSubcase::None;

        std::array<uint32_t, translated_shader_cache::kMaxUserDataDwords> udDwords{};
        uint32_t udCount = 0u;
        uint8_t failedUdSlot = 0u;
        const char* udFailReason = "translated-userdata-failed";
        HRESULT udTableResolveHr = S_OK;
        struct CachedTranslatedTable {
            UINT64 titleHandle = 0ull;
            UINT tableCount = 0u;
            UINT heapIndex = 0u;
            bool isSampler = false;
            uint64_t halfViewSig = 0ull;
        };
        std::array<CachedTranslatedTable, 16u> cachedTables{};
        UINT cachedTableCount = 0u;
        std::array<Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>, 16u> pendingLeases{};
        UINT pendingLeaseCount = 0u;

        struct SpecialUdHelper {
            ComputeCommandRecording* self = nullptr;
            ID3D12GraphicsCommandList* desktop = nullptr;
            const ScarlettDescriptorBridge* descriptors = nullptr;
            ResolveRootGpuVaFn resolveRootVa = nullptr;
            void* resolveRootVaContext = nullptr;
            UmaRootBufferPool* umaFallbackPool = nullptr;
            ResolveTableViewTitleVaFn resolveTableViewTitleVa = nullptr;
            void* resolveTableViewTitleVaContext = nullptr;

            static bool ResolveViewAddress(
                void* raw, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept
            {
                outTitleVa = 0ull;
                auto* h = static_cast<SpecialUdHelper*>(raw);
                if (!h || !h->self || tableSlot >= h->self->stagedTables_.size() ||
                    !h->self->stagedTables_[tableSlot].bound) {
                    return false;
                }
                const UINT64 titleHandle = h->self->stagedTables_[tableSlot].titleHandle;
                if (titleHandle < 0x10000ull) {
                    return false;
                }
                if (h->resolveTableViewTitleVa) {
                    UINT64 resolvedVa = 0ull;
                    if (h->resolveTableViewTitleVa(
                            h->resolveTableViewTitleVaContext, titleHandle, dwordOffset, resolvedVa)) {
                        outTitleVa = resolvedVa;
                        return true;
                    }
                }
                const UINT64 descIdx = static_cast<UINT64>(dwordOffset / 8u);
                ScarlettDescriptorBridge::CpuMirrorToken tok{};
                if (!uma_root_detail::CopyUmaBytesGuarded(
                        &tok, reinterpret_cast<const void*>(titleHandle + descIdx * sizeof(tok)), sizeof(tok))) {
                    return false;
                }
                uint64_t rawWords[4]{};
                std::memcpy(rawWords, &tok, sizeof(rawWords));
                if ((rawWords[0] | rawWords[1] | rawWords[2] | rawWords[3]) == 0ull) {
                    outTitleVa = 0ull;
                    return true;
                }
                if (tok.magic == ScarlettDescriptorBridge::kCpuMirrorTokenMagic) {
                    const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                    if (kind == ScarlettDescriptorBridge::kCpuMirrorKindCbv) {
                        outTitleVa = tok.cbv.titleAddr;
                        return true;
                    }
                    if (ScarlettDescriptorBridge::IsPendingRawToken(tok) && h->descriptors) {
                        ScarlettDescriptorBridge::CpuMirrorToken resolvedTok{};
                        ScarlettDescriptorBridge::PendingRawMaterializeResult matRes{};
                        if (h->descriptors->ResolvePendingRawTokenForExternal(tok, resolvedTok, &matRes) &&
                            matRes.ok) {
                            if (matRes.isNull) {
                                outTitleVa = 0ull;
                                return true;
                            }
                            if (matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
                                outTitleVa = matRes.deferredUmaTex.titleAddr;
                                return true;
                            }
                        }
                    }
                }
                // Table slot is readable but does not resolve to a backed buffer view
                // (e.g. optional/null slot): return 0 so shader null guards run cleanly.
                outTitleVa = 0ull;
                return true;
            }

            static bool ResolveViewBias(
                void* raw, uint8_t rootSlot, uint32_t& outBiasBytes) noexcept
            {
                // Desktop root SRV/UAV descriptors are bound at the exact unfloored
                // gpuVirtualAddress (not 16-byte floored down), so the byte bias added
                // by translated shaders must be 0 to avoid double-offsetting.
                outBiasBytes = 0u;
                static_cast<void>(raw);
                static_cast<void>(rootSlot);
                return true;
            }

            static bool ResolveRootAddress(
                void* raw, uint8_t rootSlot, uint64_t& outTitleVa) noexcept
            {
                outTitleVa = 0ull;
                auto* h = static_cast<SpecialUdHelper*>(raw);
                if (!h || !h->self || rootSlot >= h->self->stagedRootDescriptors_.size() ||
                    !h->self->stagedRootDescriptors_[rootSlot].bound) {
                    return false;
                }
                outTitleVa = h->self->stagedRootDescriptors_[rootSlot].titleVa;
                return true;
            }
        };
        SpecialUdHelper specialHelper{
            this, desktop, descriptors, resolveRootVa, resolveRootVaContext,
            umaFallbackPool, resolveTableViewTitleVa, resolveTableViewTitleVaContext};
        translated_shader_cache::SpecialUserDataContext specialCtx{};
        specialCtx.context = &specialHelper;
        specialCtx.resolveViewAddress = &SpecialUdHelper::ResolveViewAddress;
        specialCtx.resolveViewBias = &SpecialUdHelper::ResolveViewBias;
        specialCtx.resolveRootAddress = &SpecialUdHelper::ResolveRootAddress;
        specialCtx.dispatchThreadsX =
            (exec.isIndirect || !exec.convertedThreadDimensions) ? 0u : exec.rawThreadsX;
        specialCtx.bvhEmpty = true;

        const bool planHasHalfViews =
            (((plan.featureMask | plan.cs.featureMask) & translated_shader_cache::kFeatHalfViews) != 0u) ||
            plan.cs.HasHalfViews();
        bool halfViewsPreValid = true;
        if (planHasHalfViews) {
            if (!plan.cs.HasHalfViews()) {
                halfViewsPreValid = false;
                udFailSubcase = UdFailSubcase::TableResolve;
                udTableResolveHr = E_INVALIDARG;
                udFailReason = "translated-half-views-missing-metadata";
            } else {
                constexpr UINT kMaxHalfViewSpan = 4096u;
                for (const auto& place : plan.cs.halfViews) {
                    if (!place.IsDescriptorSlotAligned()) {
                        halfViewsPreValid = false;
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_INVALIDARG;
                        udFailReason = "translated-half-views-unaligned-place";
                        failedUdSlot = place.rootSlot;
                        break;
                    }
                    bool inUserDataTable = false;
                    for (const auto& u : plan.cs.userData) {
                        if (u.rootKind == translated_shader_cache::kRootKindTable &&
                            u.slot == place.rootSlot) {
                            inUserDataTable = true;
                            break;
                        }
                    }
                    bool isRootDesc = false;
                    for (const auto& rd : plan.rootDescriptors) {
                        if (rd.titleSlot == place.rootSlot) {
                            isRootDesc = true;
                            break;
                        }
                    }
                    const uint32_t relIdx = place.DescriptorIndex();
                    if (place.rootSlot >= translated_shader_cache::kMinSyntheticRootSlot ||
                        place.rootSlot >= stagedTables_.size() ||
                        !inUserDataTable || isRootDesc ||
                        (activeRootEntry_ && !activeRootEntry_->AcceptsDescriptorTable(place.rootSlot))) {
                        halfViewsPreValid = false;
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_INVALIDARG;
                        udFailReason = "translated-half-views-unsupported-slot";
                        failedUdSlot = place.rootSlot;
                        break;
                    }
                    if (relIdx == UINT32_MAX || relIdx + 1u > kMaxHalfViewSpan ||
                        (plan.viewHeapLimit != 0u && relIdx >= plan.viewHeapLimit)) {
                        halfViewsPreValid = false;
                        udFailSubcase = UdFailSubcase::TableLimit;
                        udFailReason = "translated-half-views-slot-oob";
                        failedUdSlot = place.rootSlot;
                        break;
                    }
                    if (!stagedTables_[place.rootSlot].bound ||
                        stagedTables_[place.rootSlot].titleHandle == 0ull) {
                        halfViewsPreValid = false;
                        udFailSubcase = UdFailSubcase::TableUnbound;
                        udFailReason = "translated-half-views-table-unbound";
                        failedUdSlot = place.rootSlot;
                        break;
                    }
                }
            }
        }

        const bool udOk = halfViewsPreValid && translated_shader_cache::FillTranslatedUserDataDwords(
            plan.cs,
            [&](uint8_t titleSlot, uint32_t dwordIdx, uint32_t& outVal) noexcept -> bool {
                if (dwordIdx >= StagedRootConstants::kMaxDwordsPerParam) {
                    udFailSubcase = UdFailSubcase::Const;
                    return false;
                }
                const UINT32* ptr = nullptr;
                UINT stagedCount = 0u;
                if (stagedConstants_.TryGetPadded(titleSlot, ptr, stagedCount) && ptr) {
                    outVal = (dwordIdx < stagedCount) ? ptr[dwordIdx] : 0u;
                    return true;
                }
                if (anyRootBindingStaged &&
                    activeRootEntry_ &&
                    titleSlot < activeRootEntry_->params.size() &&
                    activeRootEntry_->params[titleSlot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                    dwordIdx < activeRootEntry_->params[titleSlot].num32BitValues) {
                    outVal = 0u;
                    return true;
                }
                udFailSubcase = UdFailSubcase::Const;
                return false;
            },
            [&](uint8_t titleSlot, uint32_t& outHeapIndex, bool& outIsSampler) noexcept -> bool {
                if (titleSlot >= stagedTables_.size() || !stagedTables_[titleSlot].bound || !descriptors) {
                    udFailSubcase = UdFailSubcase::TableUnbound;
                    return false;
                }
                const UINT64 titleHandle = stagedTables_[titleSlot].titleHandle;
                const bool boundedTable = activeRootEntry_ &&
                    activeRootEntry_->AcceptsDescriptorTable(titleSlot) &&
                    !activeRootEntry_->params[titleSlot].tableHasUnboundedRange &&
                    activeRootEntry_->params[titleSlot].tableDescriptorCount != 0u;
                const bool rootHasCbv = activeRootEntry_ &&
                    activeRootEntry_->TableHasCbvRange(titleSlot);
                const auto shaderSpan = plan.cs.TableSpan(titleSlot);
                constexpr UINT kMaxBoundedFullSpan = 4096u;
                const UINT rawBoundedCount = boundedTable
                    ? activeRootEntry_->params[titleSlot].tableDescriptorCount
                    : 0u;
                std::array<uint32_t, 64u> halfViewSlots{};
                uint32_t halfViewCount = 0u;
                uint32_t halfRequiredSpan = 0u;
                uint32_t halfUnalignedCount = 0u;
                if (planHasHalfViews) {
                    if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                            plan.cs.halfViews, titleSlot, 0u,
                            halfViewSlots.data(), static_cast<uint32_t>(halfViewSlots.size()),
                            halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                        halfUnalignedCount != 0u) {
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_INVALIDARG;
                        return false;
                    }
                }
                const std::span<const uint32_t> halfViewRelSlots(halfViewSlots.data(), halfViewCount);
                const bool slotHasHalfViews = !halfViewRelSlots.empty();
                if (slotHasHalfViews && (halfRequiredSpan == 0u || halfRequiredSpan > kMaxBoundedFullSpan)) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    return false;
                }
                const uint64_t halfViewSig = pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots);
                UINT tableCount = 0u;
                if (shaderSpan.descriptors != 0u) {
                    tableCount = (std::min)(shaderSpan.descriptors, kMaxBoundedFullSpan);
                } else if (boundedTable) {
                    tableCount = (std::min)(rawBoundedCount, kMaxBoundedFullSpan);
                } else {
                    tableCount = activeRootEntry_
                        ? activeRootEntry_->EstimateTableDescriptorCount(titleSlot, 64u, kMaxBoundedFullSpan)
                        : 64u;
                }
                if (slotHasHalfViews) {
                    tableCount = (std::max)(tableCount, halfRequiredSpan);
                }
                for (UINT c = 0u; c < cachedTableCount; ++c) {
                    if (cachedTables[c].titleHandle == titleHandle &&
                        cachedTables[c].tableCount == tableCount &&
                        cachedTables[c].halfViewSig == halfViewSig) {
                        outHeapIndex = cachedTables[c].heapIndex;
                        outIsSampler = cachedTables[c].isSampler;
                        return true;
                    }
                }
                D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
                ID3D12DescriptorHeap* visibleHeap = nullptr;
                UINT heapIdx = 0u;
                D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease> lease;
                const bool requireCbvSnapshot = shaderSpan.hasCbv || (boundedTable && rootHasCbv);
                const bool reqFullSpan =
                    slotHasHalfViews ||
                    (shaderSpan.descriptors != 0u && shaderSpan.descriptors <= kMaxBoundedFullSpan) ||
                    (boundedTable && rawBoundedCount <= kMaxBoundedFullSpan);
                UINT resolvedCount = tableCount;
                udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                    titleHandle, resolvedCount, gpuHandle,
                    &visibleHeap, &heapIdx, &heapType, &lease,
                    reqFullSpan, requireCbvSnapshot, halfViewRelSlots);
                if (udTableResolveHr == E_OUTOFMEMORY) {
                    NotifyBridgeLeaseOom(descriptors);
                    udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                        titleHandle, resolvedCount, gpuHandle,
                        &visibleHeap, &heapIdx, &heapType, &lease,
                        reqFullSpan, requireCbvSnapshot, halfViewRelSlots);
                }
                if (udTableResolveHr == E_OUTOFMEMORY && !reqFullSpan) {
                    static constexpr UINT kStepDownCounts[] = {256u, 64u};
                    for (const UINT stepCount : kStepDownCounts) {
                        if (stepCount >= resolvedCount) {
                            continue;
                        }
                        const HRESULT retryHr = descriptors->ResolveGpuTableForTranslated(
                            titleHandle, stepCount, gpuHandle,
                            &visibleHeap, &heapIdx, &heapType, &lease,
                            false, requireCbvSnapshot, halfViewRelSlots);
                        if (SUCCEEDED(retryHr) && visibleHeap) {
                            udTableResolveHr = retryHr;
                            resolvedCount = stepCount;
                            break;
                        }
                        udTableResolveHr = retryHr;
                        if (retryHr != E_OUTOFMEMORY) {
                            break;
                        }
                    }
                }
                if (FAILED(udTableResolveHr) || !visibleHeap) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    return false;
                }
                const bool bound = std::find(
                    activeDesktopHeaps.begin(), activeDesktopHeaps.end(), visibleHeap) != activeDesktopHeaps.end();
                if (!bound) {
                    udFailSubcase = UdFailSubcase::TableHeapBound;
                    return false;
                }
                if ((heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                     heapType != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ||
                    (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                     plan.viewHeapLimit != 0u && heapIdx >= plan.viewHeapLimit)) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
                if (slotHasHalfViews) {
                    if (heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                        udFailSubcase = UdFailSubcase::TableLimit;
                        return false;
                    }
                    if (resolvedCount < halfRequiredSpan || (lease && lease->Count() < halfRequiredSpan)) {
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_OUTOFMEMORY;
                        return false;
                    }
                    if (plan.viewHeapLimit != 0u &&
                        UINT64{heapIdx} + UINT64{halfRequiredSpan} > UINT64{plan.viewHeapLimit}) {
                        udFailSubcase = UdFailSubcase::TableLimit;
                        return false;
                    }
                }
                if (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && refreshTableUmaBuffers) {
                    refreshTableUmaBuffers(
                        refreshTableUmaBuffersContext, descriptors, titleHandle, resolvedCount);
                }
                if (lease) {
                    if (pendingLeaseCount >= pendingLeases.size()) {
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_OUTOFMEMORY;
                        return false;
                    }
                    pendingLeases[pendingLeaseCount++] = std::move(lease);
                }
                outHeapIndex = heapIdx;
                outIsSampler = (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                if (cachedTableCount < cachedTables.size()) {
                    cachedTables[cachedTableCount++] =
                        CachedTranslatedTable{titleHandle, tableCount, heapIdx, outIsSampler, halfViewSig};
                }
                return true;
            },
            udDwords, udCount, &failedUdSlot, &udFailReason, &specialCtx);
        if (!udOk) {
            auto& translated = GetTranslatedComputeDispatchCounters();
            translated.skipUserData.fetch_add(1ull, std::memory_order_relaxed);
            switch (udFailSubcase) {
            case UdFailSubcase::Const:
                translated.skipUdConst.fetch_add(1ull, std::memory_order_relaxed);
                break;
            case UdFailSubcase::TableUnbound:
                translated.skipUdTableUnbound.fetch_add(1ull, std::memory_order_relaxed);
                break;
            case UdFailSubcase::TableResolve: {
                const auto sample = translated.skipUdTableResolve.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if ((sample <= 16ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                    pc_compat::Trace(
                        "[pc_compat][translated-compute] table-resolve sample=%llu slot=%u handle=0x%llX hr=0x%08lX",
                        static_cast<unsigned long long>(sample), static_cast<UINT>(failedUdSlot),
                        static_cast<unsigned long long>(stagedTables_[failedUdSlot].titleHandle),
                        static_cast<DWORD>(udTableResolveHr));
                    for (auto* heap : activeDesktopHeaps) {
                        if (!heap) {
                            continue;
                        }
                        const auto desc = heap->GetDesc();
                        if ((desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0) {
                            continue;
                        }
                        pc_compat::Trace(
                            "[pc_compat][translated-compute] table-heap sample=%llu type=%u count=%u cpu=0x%llX gpu=0x%llX",
                            static_cast<unsigned long long>(sample), static_cast<UINT>(desc.Type), desc.NumDescriptors,
                            static_cast<unsigned long long>(heap->GetCPUDescriptorHandleForHeapStart().ptr),
                            static_cast<unsigned long long>(heap->GetGPUDescriptorHandleForHeapStart().ptr));
                    }
                }
                break;
            }
            case UdFailSubcase::TableHeapBound:
                translated.skipUdTableHeapBound.fetch_add(1ull, std::memory_order_relaxed);
                break;
            case UdFailSubcase::TableLimit:
                translated.skipUdTableLimit.fetch_add(1ull, std::memory_order_relaxed);
                break;
            case UdFailSubcase::None:
                break;
            }
            return rejectOrMock(udFailReason, &counters.skippedUnresolvedTable, failedUdSlot);
        }

        if (plan.rootDescriptors.size() > kMaxRootTables) {
            return rejectOrMock("translated-too-many-root-descs", &counters.skippedMissingRootOrMismatch);
        }
        std::array<ResolvedRootGpuVa, kMaxRootTables> resolvedVas{};
        for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
            const auto& rd = plan.rootDescriptors[i];
            if (rd.titleSlot >= translated_shader_cache::kMinSyntheticRootSlot ||
                rd.titleSlot >= stagedRootDescriptors_.size()) {
                GetTranslatedComputeDispatchCounters().skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-unsupported-root-slot", &counters.skippedExtendedDisabled,
                                    rd.titleSlot, rd.paramType, 0ull);
            }
            const auto& staged = stagedRootDescriptors_[rd.titleSlot];
            if (!staged.bound || staged.type != rd.paramType) {
                GetTranslatedComputeDispatchCounters().skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-unbound-root-desc", &counters.skippedUnboundParam,
                                    rd.titleSlot, rd.paramType, 0ull);
            }
            if (staged.titleVa == 0ull) {
                GetTranslatedComputeDispatchCounters().skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-null-root-va", &counters.skippedUnbackedRootVa,
                                    rd.titleSlot, rd.paramType, 0ull);
            }
            if (!resolveRootVa && !umaFallbackPool) {
                return rejectOrMock("translated-missing-root-resolver", &counters.skippedUnbackedRootVa,
                                    rd.titleSlot, rd.paramType, staged.titleVa);
            }
            ResolvedRootGpuVa resolved{};
            bool resolvedOk = false;
            if (resolveRootVa) {
                resolvedOk = resolveRootVa(resolveRootVaContext, staged.titleVa, rd.paramType, resolved);
            }
            const auto isCompat = [](const ResolvedRootGpuVa& r, D3D12_ROOT_PARAMETER_TYPE ptype) noexcept -> bool {
                if (!r.resource || r.gpuVirtualAddress == 0ull ||
                    r.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || r.remainingBytes == 0ull) {
                    return false;
                }
                if (ptype == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                    return (r.gpuVirtualAddress & 255ull) == 0ull;
                }
                if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                    return (r.gpuVirtualAddress & 3ull) == 0ull &&
                           (r.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
                           r.remainingBytes >= 4ull;
                }
                return (r.gpuVirtualAddress & 3ull) == 0ull &&
                       (r.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                       r.remainingBytes >= 4ull;
            };
            if ((!resolvedOk || !isCompat(resolved, rd.paramType)) &&
                umaFallbackPool &&
                (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                 rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                 rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
                Microsoft::WRL::ComPtr<ID3D12Device> device;
                ResolvedRootGpuVa umaRes{};
                if (SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) && device &&
                    umaFallbackPool->Resolve(device.Get(), staged.titleVa, rd.paramType, umaRes)) {
                    resolved = std::move(umaRes);
                    resolvedOk = true;
                }
            }
            if (!resolvedOk || !isCompat(resolved, rd.paramType)) {
                GetTranslatedComputeDispatchCounters().skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-unbacked-root-va", &counters.skippedUnbackedRootVa,
                                    rd.titleSlot, rd.paramType, staged.titleVa);
            }
            resolvedVas[i] = std::move(resolved);
        }

        if (descriptors && boundViewHeap &&
            (plan.cs.featureMask & translated_shader_cache::kFeatDirectHeap) != 0u) {
            // Only bindless compute shaders (kFeatDirectHeap) dynamically index
            // ResourceDescriptorHeap[computed_idx] outside bound descriptor tables.
            (void)descriptors->MaterializeDirtyForVisibleHeap(boundViewHeap);
        }

        D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0ull;
        if (plan.strides.Required()) {
            ID3D12Resource* liveStride = nullptr;
            if (descriptors && boundViewHeap) {
                if (cachedStrideBridge_ == descriptors && cachedLiveStride_ != nullptr) {
                    liveStride = cachedLiveStride_;
                } else {
                    liveStride = descriptors->AcquireLiveStrideBufferForNativeHeap(boundViewHeap);
                    if (liveStride) {
                        cachedStrideBridge_ = descriptors;
                        cachedLiveStride_ = liveStride;
                    }
                }
            }
            ID3D12Resource* chosenStride = liveStride
                ? liveStride
                : (plan.zeroStrideBuffer ? plan.zeroStrideBuffer->Get() : nullptr);
            if (!chosenStride) {
                GetTranslatedComputeDispatchCounters().skipStride.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
            }
            strideVa = chosenStride->GetGPUVirtualAddress();
            if (!strideVa || !RetainObject(chosenStride)) {
                GetTranslatedComputeDispatchCounters().skipStride.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
            }
        }
        for (auto* heap : activeDesktopHeaps) {
            if (!RetainObject(heap)) {
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain-heap"};
            }
        }
        if (fallbackSamplerHeap && !RetainObject(fallbackSamplerHeap)) {
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain-heap"};
        }
        if (!RetainObject(activePso_->pipeline.Get()) || !RetainObject(activePso_->translatedRoot.Get())) {
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        }
        if (exec.isIndirect) {
            if (!RetainObject(exec.cmdSig) ||
                !RetainObject(exec.argBuffer) ||
                (exec.countBuffer && !RetainObject(exec.countBuffer))) {
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            }
        }
        for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
            if (resolvedVas[i].resource && !RetainObject(resolvedVas[i].resource.Get())) {
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            }
        }

        // Fail closed on simultaneous UMA read(SRV/CBV)+UAV aliasing in the translated path to
        // avoid state hazard; otherwise issue clean UMA transitions and restore to COMMON.
        std::array<ID3D12Resource*, kMaxRootTables> restoreResources{};
        UINT restoreCount = 0u;
        std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables> preBarriers{};
        UINT preBarrierCount = 0u;
        struct TranslatedUmaUse {
            ID3D12Resource* resource = nullptr;
            bool wantsUav = false;
            bool wantsSrv = false;
            bool wantsCbv = false;
        };
        std::array<TranslatedUmaUse, kMaxRootTables> umaUses{};
        UINT umaUseCount = 0u;
        for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
            const auto ptype = plan.rootDescriptors[i].paramType;
            if (!resolvedVas[i].isUmaPoolBacked || !resolvedVas[i].resource ||
                (ptype != D3D12_ROOT_PARAMETER_TYPE_UAV &&
                 ptype != D3D12_ROOT_PARAMETER_TYPE_SRV &&
                 ptype != D3D12_ROOT_PARAMETER_TYPE_CBV)) {
                continue;
            }
            ID3D12Resource* res = resolvedVas[i].resource.Get();
            UINT uIdx = umaUseCount;
            for (UINT u = 0u; u < umaUseCount; ++u) {
                if (umaUses[u].resource == res) {
                    uIdx = u;
                    break;
                }
            }
            if (uIdx == umaUseCount) {
                umaUses[umaUseCount++] = TranslatedUmaUse{res, false, false, false};
            }
            if (ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                umaUses[uIdx].wantsUav = true;
            } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                umaUses[uIdx].wantsSrv = true;
            } else {
                umaUses[uIdx].wantsCbv = true;
            }
        }
        for (UINT u = 0u; u < umaUseCount; ++u) {
            if (umaUses[u].wantsUav && (umaUses[u].wantsSrv || umaUses[u].wantsCbv)) {
                GetTranslatedComputeDispatchCounters().skipAlias.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-uma-srv-uav-alias", &counters.skippedUnbackedRootVa);
            }
        }
        for (UINT u = 0u; u < umaUseCount; ++u) {
            ID3D12Resource* res = umaUses[u].resource;
            const D3D12_RESOURCE_STATES needed = umaUses[u].wantsUav
                ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                : ((umaUses[u].wantsSrv ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON) |
                   (umaUses[u].wantsCbv ? D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER : D3D12_RESOURCE_STATE_COMMON));
            size_t tIdx = SIZE_MAX;
            for (size_t k = 0u; k < trackedUmaPoolStates_.size(); ++k) {
                if (trackedUmaPoolStates_[k].resource == res) {
                    tIdx = k;
                    break;
                }
            }
            if (tIdx == SIZE_MAX) {
                try {
                    trackedUmaPoolStates_.push_back(TrackedUmaPoolState{res, needed, false});
                } catch (const std::bad_alloc&) {
                    counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                    return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
                }
            } else if (trackedUmaPoolStates_[tIdx].state == needed) {
                if (needed == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && preBarrierCount < preBarriers.size()) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    b.UAV.pResource = res;
                    preBarriers[preBarrierCount++] = b;
                }
            } else if (preBarrierCount < preBarriers.size()) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                trackedUmaPoolStates_[tIdx].state, needed};
                preBarriers[preBarrierCount++] = b;
                trackedUmaPoolStates_[tIdx].state = needed;
                trackedUmaPoolStates_[tIdx].explicitlyTransitioned = true;
                if (restoreCount < restoreResources.size()) {
                    restoreResources[restoreCount++] = res;
                }
            }
        }
        const size_t leasesBefore = dynamicTableLeases_.size();
        if (pendingLeaseCount > 0u) {
            try {
                dynamicTableLeases_.reserve(leasesBefore + pendingLeaseCount);
                for (UINT i = 0u; i < pendingLeaseCount; ++i) {
                    dynamicTableLeases_.push_back(std::move(pendingLeases[i]));
                }
            } catch (const std::bad_alloc&) {
                dynamicTableLeases_.resize(leasesBefore);
                counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
                return {DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            }
        }
        if (preBarrierCount > 0u) {
            desktop->ResourceBarrier(preBarrierCount, preBarriers.data());
        }

        struct SyncedLeaseUavShadow {
            ScarlettDescriptorBridge::UavShadowEntry entry{};
            bool transitionedToUav = false;
        };
        std::array<SyncedLeaseUavShadow, 32u> syncedLeaseShadows{};
        UINT syncedLeaseShadowCount = 0u;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> uavShadowKeepAlive;
        if (descriptors && (pendingLeaseCount > 0u || cachedTableCount > 0u)) {
            const bool isComputeQueueList = (desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
            auto preSyncOne = [&](const ScarlettDescriptorBridge::UavShadowEntry& entry) noexcept {
                    ID3D12Resource* const shadowRes = entry.shadowResource.Get();
                    ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
                    if (!shadowRes || !srcRes || shadowRes == srcRes) {
                        return;
                    }
                    if (isComputeQueueList) {
                        if (entry.isDepthStencil) {
                            return;
                        }
                        const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
                        if ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                            srcDesc.SampleDesc.Count > 1u) {
                            return;
                        }
                    }
                    bool dup = false;
                    for (UINT k = 0u; k < syncedLeaseShadowCount; ++k) {
                        const auto& prev = syncedLeaseShadows[k].entry;
                        if (prev.shadowResource.Get() == shadowRes &&
                            prev.sourceNativeResource.Get() == srcRes &&
                            prev.subresource == entry.subresource &&
                            prev.shadowSubresource == entry.shadowSubresource) {
                            dup = true;
                            break;
                        }
                    }
                    if (dup || syncedLeaseShadowCount >= syncedLeaseShadows.size()) {
                        return;
                    }
                    const bool isBufShadow =
                        (shadowRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
                    const bool transitionBufToUav = isBufShadow && !entry.readOnly;
                    const D3D12_RESOURCE_STATES shadowPreState = isBufShadow
                        ? D3D12_RESOURCE_STATE_COMMON
                        : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    if (descriptors->RecordUavShadowPreSync(
                            desktop, entry, D3D12_RESOURCE_STATE_COMMON, shadowPreState,
                            &uavShadowKeepAlive)) {
                        if (transitionBufToUav) {
                            D3D12_RESOURCE_BARRIER b{};
                            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            b.Transition = {
                                shadowRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                            desktop->ResourceBarrier(1u, &b);
                        }
                        syncedLeaseShadows[syncedLeaseShadowCount++] =
                            SyncedLeaseUavShadow{entry, transitionBufToUav};
                    }
            };
            for (UINT li = 0u; li < pendingLeaseCount; ++li) {
                const auto& leaseRef = dynamicTableLeases_[leasesBefore + li];
                if (!leaseRef) {
                    continue;
                }
                for (const auto& entry : leaseRef->UavShadows()) {
                    preSyncOne(entry);
                }
            }
            thread_local std::vector<ScarlettDescriptorBridge::UavShadowEntry> s_compDirectShadows;
            for (UINT ci = 0u; ci < cachedTableCount; ++ci) {
                if (cachedTables[ci].isSampler || cachedTables[ci].titleHandle == 0ull ||
                    cachedTables[ci].tableCount == 0u) {
                    continue;
                }
                if (descriptors->CollectUavShadowsForGpuRange(
                        D3D12_GPU_DESCRIPTOR_HANDLE{cachedTables[ci].titleHandle},
                        cachedTables[ci].tableCount, s_compDirectShadows) > 0u) {
                    for (const auto& entry : s_compDirectShadows) {
                        preSyncOne(entry);
                    }
                }
            }
        }

        if (fallbackSamplerHeap) {
            ID3D12DescriptorHeap* const bindHeaps[2] = {boundViewHeap, fallbackSamplerHeap};
            desktop->SetDescriptorHeaps(2u, bindHeaps);
        }
        desktop->SetComputeRootSignature(activePso_->translatedRoot.Get());
        desktop->SetPipelineState(activePso_->pipeline.Get());
        desktop->SetComputeRoot32BitConstants(plan.cs.desktopUserDataParamIndex, udCount, udDwords.data(), 0u);
        if (plan.strides.slotStridesParamIndex != UINT_MAX) {
            desktop->SetComputeRootShaderResourceView(plan.strides.slotStridesParamIndex, strideVa);
        }
        if (plan.strides.slotTableStridesParamIndex != UINT_MAX) {
            desktop->SetComputeRootShaderResourceView(plan.strides.slotTableStridesParamIndex, strideVa);
        }
        for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
            const auto& rd = plan.rootDescriptors[i];
            if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                desktop->SetComputeRootConstantBufferView(rd.desktopParamIndex, resolvedVas[i].gpuVirtualAddress);
            } else if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                desktop->SetComputeRootShaderResourceView(rd.desktopParamIndex, resolvedVas[i].gpuVirtualAddress);
            } else if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                desktop->SetComputeRootUnorderedAccessView(rd.desktopParamIndex, resolvedVas[i].gpuVirtualAddress);
            }
        }
        if (exec.isIndirect) {
            desktop->ExecuteIndirect(
                exec.cmdSig, exec.maxCount,
                exec.argBuffer, exec.argOffset,
                exec.countBuffer, exec.countOffset);
        } else {
            desktop->Dispatch(dispatchGroupsX, dispatchGroupsY, dispatchGroupsZ);
        }

        const bool psvHasUav =
            (activePso_->psv0.parsed && activePso_->psv0.uavCount > 0u) ||
            ComputePipelineRegistry::TranslatedPlanMayWriteUav(plan);
        bool hasUnscannedViewTable = false;
        for (UINT c = 0u; c < cachedTableCount; ++c) {
            if (!cachedTables[c].isSampler) {
                hasUnscannedViewTable = true;
                break;
            }
        }
        const bool needsGlobalUavBarrier = psvHasUav && (exec.isIndirect || hasUnscannedViewTable);
        if (needsGlobalUavBarrier) {
            D3D12_RESOURCE_BARRIER uavBarrier{};
            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarrier.UAV.pResource = nullptr;
            desktop->ResourceBarrier(1u, &uavBarrier);
        } else {
            std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables> postUavBarriers{};
            UINT postUavCount = 0u;
            for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
                if (plan.rootDescriptors[i].paramType != D3D12_ROOT_PARAMETER_TYPE_UAV) {
                    continue;
                }
                ID3D12Resource* const uavRes = resolvedVas[i].resource.Get();
                if (!uavRes) {
                    continue;
                }
                bool dup = false;
                for (UINT j = 0u; j < postUavCount; ++j) {
                    if (postUavBarriers[j].UAV.pResource == uavRes) {
                        dup = true;
                        break;
                    }
                }
                if (!dup && postUavCount < postUavBarriers.size()) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    b.UAV.pResource = uavRes;
                    postUavBarriers[postUavCount++] = b;
                }
            }
            if (postUavCount > 0u) {
                desktop->ResourceBarrier(postUavCount, postUavBarriers.data());
            }
        }
        if (syncedLeaseShadowCount > 0u && descriptors) {
            for (UINT k = 0u; k < syncedLeaseShadowCount; ++k) {
                const auto& synced = syncedLeaseShadows[k];
                if (!synced.entry.readOnly) {
                    (void)descriptors->RecordUavShadowPostSync(
                        desktop, synced.entry, D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &uavShadowKeepAlive);
                }
                if (synced.transitionedToUav && synced.entry.shadowResource) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition = {
                        synced.entry.shadowResource.Get(),
                        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON};
                    desktop->ResourceBarrier(1u, &b);
                }
            }
        }
        for (const auto& res : uavShadowKeepAlive) {
            (void)RetainObject(res.Get());
        }

        if (restoreCount > 0u) {
            std::array<D3D12_RESOURCE_BARRIER, kMaxRootTables> restoreBarriers{};
            UINT rbCount = 0u;
            for (UINT r = 0u; r < restoreCount; ++r) {
                ID3D12Resource* res = restoreResources[r];
                for (auto& t : trackedUmaPoolStates_) {
                    if (t.resource == res && t.state != D3D12_RESOURCE_STATE_COMMON) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        t.state, D3D12_RESOURCE_STATE_COMMON};
                        restoreBarriers[rbCount++] = b;
                        t.state = D3D12_RESOURCE_STATE_COMMON;
                        t.explicitlyTransitioned = true;
                        break;
                    }
                }
            }
            if (rbCount > 0u) {
                desktop->ResourceBarrier(rbCount, restoreBarriers.data());
            }
        }

        lastDesktopPso_ = activePso_->pipeline.Get();
        lastDesktopRoot_ = activePso_->translatedRoot.Get();
        rootNeedsRebind_ = true;
        ++desktopStateEpoch_;
        desktopSlotBoundDummy_ = {};
        lastDesktopRootGpuVas_ = {};
        counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
        const char* const okReason = exec.isIndirect
            ? "translated-indirect-dispatch"
            : (plan.strides.Required() ? "zero-stride-fallback" : "translated-cache-dispatch");
        trace(true, okReason);
        return {DispatchOutcome::RecordedNative, S_OK, okReason,
                UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
                dispatchGroupsX, dispatchGroupsY, dispatchGroupsZ, exec.convertedThreadDimensions};
    }

    enum class ParamUsagePolicy : UINT8 {
        Required = 0u,
        UnusedUnreferenced = 1u,
        OptionalInactive = 2u,
    };

    struct StagedTable {
        bool bound = false;
        bool dirty = false;
        UINT64 titleHandle = 0ull;
    };

    struct StagedRootDescriptor {
        bool bound = false;
        bool dirty = false;
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_CBV;
        UINT64 titleVa = 0ull;
    };

    struct TrackedUmaPoolState {
        ID3D12Resource* resource = nullptr;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        bool explicitlyTransitioned = false;
    };

    static bool MatchesShaderHash(
        const ComputePipelineRegistry::Entry& pso,
        const std::array<unsigned char, 16>& expected) noexcept
    {
        return pso.hasHash && std::memcmp(pso.shaderHash.data(), expected.data(), 16u) == 0;
    }

    ParamUsagePolicy ClassifyParamUsagePolicy(
        UINT paramIndex,
        const RootSignatureCatalog::ParamInfo& param,
        UINT64& outFallbackTitleVa) const noexcept
    {
        outFallbackTitleVa = 0ull;
        if (!activePso_) {
            return ParamUsagePolicy::Required;
        }
        const auto& pso = *activePso_;

        // 1. BvhDecompressHeader (hash 8d094a0c...): RTS0 is [0]C32 [1]UAV(u0) [2]UAV(u1) [3]SRV(t0).
        //    Shader only reads/writes u0, u1, b0; param[3] (SRV t0) is unused.
        static constexpr std::array<unsigned char, 16> kHashBvhDecompressHeader = {
            0x8D, 0x09, 0x4A, 0x0C, 0x69, 0x88, 0xEB, 0x70, 0x94, 0x4D, 0x24, 0x09, 0x03, 0xA2, 0x01, 0x59};
        if (pso.verifiedKernel == VerifiedComputeKernel::BvhDecompressHeader ||
            MatchesShaderHash(pso, kHashBvhDecompressHeader)) {
            if (paramIndex == 3u && param.type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                return ParamUsagePolicy::UnusedUnreferenced;
            }
            return ParamUsagePolicy::Required;
        }

        // 2. PrefixSum64..4096: RTS0 is [0]UAV(u0) [1]UAV(u1) [2]C32(b0x1).
        //    OutThreadGroupSums (u1) is only written when (ShouldOutputTGSum & 1u) != 0u.
        if (pso.verifiedKernel >= VerifiedComputeKernel::PrefixSum64 &&
            pso.verifiedKernel <= VerifiedComputeKernel::PrefixSum4096) {
            if (paramIndex == 1u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                const UINT32* b0 = nullptr;
                UINT b0Count = 0u;
                if (stagedConstants_.TryGetPadded(2u, b0, b0Count) && b0 && b0Count >= 1u && (b0[0] & 1u) == 0u) {
                    return ParamUsagePolicy::OptionalInactive;
                }
            }
            return ParamUsagePolicy::Required;
        }

        if (!pso.hasHash) {
            return ParamUsagePolicy::Required;
        }

        // 3. 46_ResetCounterValues & 43_ResetToIndexBuffer: RTS0 is [0]SRV(t0) [1]UAV(u0) [2]C32(b0x16).
        //    param[0] (SRV t0) is unused by both kernels.
        static constexpr std::array<unsigned char, 16> kHashResetCounterValues = {
            0x17, 0xC0, 0x2F, 0xF5, 0x78, 0x7F, 0x24, 0x0B, 0xA5, 0x73, 0x2D, 0xA5, 0x59, 0x61, 0x9E, 0x5E};
        static constexpr std::array<unsigned char, 16> kHashResetToIndexBuffer = {
            0x96, 0xB4, 0x67, 0x39, 0xD7, 0x74, 0xB1, 0x74, 0xA2, 0x68, 0xB1, 0xF5, 0x2D, 0x1C, 0xA4, 0x98};
        if (MatchesShaderHash(pso, kHashResetCounterValues) ||
            MatchesShaderHash(pso, kHashResetToIndexBuffer)) {
            if (paramIndex == 0u && param.type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                return ParamUsagePolicy::UnusedUnreferenced;
            }
            return ParamUsagePolicy::Required;
        }

        // 4. 28_RadixReset: RTS0 is [0..5]UAV(u0..u5) [6]C32(b0x3). Only u0 and b0 are used.
        static constexpr std::array<unsigned char, 16> kHashRadixReset = {
            0xCC, 0xAD, 0x53, 0x70, 0x5E, 0x37, 0x2C, 0x25, 0x65, 0x68, 0x15, 0x4E, 0x6F, 0xF1, 0xF2, 0xD9};
        if (MatchesShaderHash(pso, kHashRadixReset)) {
            if (paramIndex >= 1u && paramIndex <= 5u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                return ParamUsagePolicy::UnusedUnreferenced;
            }
            return ParamUsagePolicy::Required;
        }

        // 5. 29_RadixCount: RTS0 is [0..5]UAV(u0..u5) [6]C32(b0x3). Only u0, u1, and b0 are used.
        static constexpr std::array<unsigned char, 16> kHashRadixCount = {
            0xC3, 0x35, 0xC0, 0x6B, 0xA2, 0x88, 0xF4, 0x7D, 0xE7, 0x8E, 0x97, 0xB9, 0x1F, 0x42, 0xFB, 0x50};
        if (MatchesShaderHash(pso, kHashRadixCount)) {
            if (paramIndex >= 2u && paramIndex <= 5u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                return ParamUsagePolicy::UnusedUnreferenced;
            }
            return ParamUsagePolicy::Required;
        }

        // 6. 08_ResetKDOP: RTS0 is [0]UAV(u0) [1]UAV(u1) [2]C32(b0x6). Only u0 and b0 are used.
        static constexpr std::array<unsigned char, 16> kHashResetKdop = {
            0x22, 0x2E, 0x9B, 0xAF, 0xAA, 0xA4, 0xCD, 0x58, 0x99, 0x98, 0xA7, 0xCA, 0x36, 0xA0, 0x25, 0xBD};
        if (MatchesShaderHash(pso, kHashResetKdop)) {
            if (paramIndex == 1u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                return ParamUsagePolicy::UnusedUnreferenced;
            }
            return ParamUsagePolicy::Required;
        }

        // 7. 23_LoadProceduralGeometry: RTS0 is [0..4]UAV(u0..u4) [5..7]SRV(t0..t2) [8]C32(b0x14).
        //    u2..u3 and t1..t2 are unused; u1 (CentroidBox) is written only when vaCentroidBox (b0[4..5]) != 0.
        static constexpr std::array<unsigned char, 16> kHashLoadProceduralGeometry = {
            0x24, 0x97, 0x21, 0xD1, 0xC9, 0xB7, 0x31, 0x1F, 0xAC, 0xE7, 0x12, 0xFD, 0xDD, 0x29, 0x22, 0x22};
        if (MatchesShaderHash(pso, kHashLoadProceduralGeometry)) {
            if (((paramIndex == 2u || paramIndex == 3u) && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) ||
                ((paramIndex == 6u || paramIndex == 7u) && param.type == D3D12_ROOT_PARAMETER_TYPE_SRV)) {
                return ParamUsagePolicy::UnusedUnreferenced;
            }
            if (paramIndex == 1u && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                const UINT32* b0 = nullptr;
                UINT b0Count = 0u;
                if (stagedConstants_.TryGetPadded(8u, b0, b0Count) && b0) {
                    static_cast<void>(b0Count);
                    const UINT64 vaCentroidBox =
                        (static_cast<UINT64>(b0[5]) << 32u) | static_cast<UINT64>(b0[4]);
                    if (vaCentroidBox == 0ull) {
                        return ParamUsagePolicy::OptionalInactive;
                    }
                    outFallbackTitleVa = vaCentroidBox;
                }
            }
            return ParamUsagePolicy::Required;
        }

        return ParamUsagePolicy::Required;
    }

    bool ValidateKnownKernelRootBufferBounds(
        UINT paramCount,
        const std::array<ResolvedRootGpuVa, kMaxRootTables>& resolvedRootVas,
        const std::array<ParamUsagePolicy, kMaxRootTables>& paramPolicies,
        const std::array<bool, kMaxRootTables>& useDummyForParam,
        UINT gx,
        UINT& outFailedParam) const noexcept
    {
        outFailedParam = UINT_MAX;
        if (!activePso_ || !activeRootEntry_) {
            return true;
        }
        const auto& pso = *activePso_;
        auto checkParamBytes = [&](UINT paramIndex, UINT64 minBytes) noexcept -> bool {
            if (minBytes == 0ull || paramIndex >= paramCount) {
                return true;
            }
            if (paramPolicies[paramIndex] != ParamUsagePolicy::Required || useDummyForParam[paramIndex]) {
                return true;
            }
            if (resolvedRootVas[paramIndex].remainingBytes < minBytes) {
                outFailedParam = paramIndex;
                return false;
            }
            return true;
        };

        // 1. PrefixSum64..4096: [0]UAV(u0) [1]UAV(u1) [2]C32(b0x1)
        if (pso.verifiedKernel >= VerifiedComputeKernel::PrefixSum64 &&
            pso.verifiedKernel <= VerifiedComputeKernel::PrefixSum4096) {
            const UINT shift = static_cast<UINT>(pso.verifiedKernel) -
                               static_cast<UINT>(VerifiedComputeKernel::PrefixSum64);
            const UINT64 elemsPerGroup = 64ull << shift;
            const UINT64 u0Bytes = static_cast<UINT64>(gx) * elemsPerGroup * 4ull;
            if (!checkParamBytes(0u, u0Bytes)) {
                return false;
            }
            if (!checkParamBytes(1u, static_cast<UINT64>(gx) * 4ull)) {
                return false;
            }
            return true;
        }

        // 2. BvhDecompressHeader: [0]C32(b0x1) [1]UAV(u0) [2]UAV(u1) [3]SRV(unused)
        static constexpr std::array<unsigned char, 16> kHashBvhDecompressHeader = {
            0x8D, 0x09, 0x4A, 0x0C, 0x69, 0x88, 0xEB, 0x70, 0x94, 0x4D, 0x24, 0x09, 0x03, 0xA2, 0x01, 0x59};
        if (pso.verifiedKernel == VerifiedComputeKernel::BvhDecompressHeader ||
            MatchesShaderHash(pso, kHashBvhDecompressHeader)) {
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            UINT64 minBytes = 64ull;
            if (stagedConstants_.TryGetPadded(0u, b0, b0Count) && b0 && b0Count >= 1u) {
                const UINT64 copyBytes = static_cast<UINT64>(b0[0]) * 16ull;
                if (copyBytes > minBytes) {
                    minBytes = copyBytes;
                }
            }
            return checkParamBytes(1u, minBytes) && checkParamBytes(2u, minBytes);
        }

        if (!pso.hasHash) {
            return true;
        }

        // 3. 46_ResetCounterValues & 43_ResetToIndexBuffer: [0]SRV(unused) [1]UAV(u0) [2]C32(b0x16)
        static constexpr std::array<unsigned char, 16> kHashResetCounterValues = {
            0x17, 0xC0, 0x2F, 0xF5, 0x78, 0x7F, 0x24, 0x0B, 0xA5, 0x73, 0x2D, 0xA5, 0x59, 0x61, 0x9E, 0x5E};
        static constexpr std::array<unsigned char, 16> kHashResetToIndexBuffer = {
            0x96, 0xB4, 0x67, 0x39, 0xD7, 0x74, 0xB1, 0x74, 0xA2, 0x68, 0xB1, 0xF5, 0x2D, 0x1C, 0xA4, 0x98};
        if (MatchesShaderHash(pso, kHashResetCounterValues) ||
            MatchesShaderHash(pso, kHashResetToIndexBuffer)) {
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (stagedConstants_.TryGetPadded(2u, b0, b0Count) && b0 && b0Count >= 2u) {
                const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[1]));
                return checkParamBytes(1u, active * 16ull);
            }
            return true;
        }

        // 4. 42_CopyCounters: [0]SRV(t0) [1]UAV(u0) [2]C32(b0x16)
        static constexpr std::array<unsigned char, 16> kHashCopyCounters = {
            0xB2, 0x34, 0xDF, 0x8A, 0x04, 0x94, 0x52, 0x4A, 0xDF, 0x3D, 0x1B, 0xD0, 0x5E, 0x9D, 0x88, 0x77};
        if (MatchesShaderHash(pso, kHashCopyCounters)) {
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (stagedConstants_.TryGetPadded(2u, b0, b0Count) && b0 && b0Count >= 2u) {
                const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[1]));
                const UINT64 need = active * 16ull;
                return checkParamBytes(0u, need) && checkParamBytes(1u, need);
            }
            return true;
        }

        // 5. 44_CopyForBVHUpdate ([0]SRV [1]UAV [2]C32) & 01_CopyAndCompactBVH ([0]UAV [1]UAV [2]C32)
        static constexpr std::array<unsigned char, 16> kHashCopyForBvhUpdate = {
            0x12, 0x8F, 0x28, 0x02, 0xE5, 0xEF, 0x65, 0x89, 0x46, 0x50, 0x6E, 0x74, 0xF1, 0x21, 0xD2, 0xAA};
        static constexpr std::array<unsigned char, 16> kHashCopyAndCompactBvh = {
            0xE5, 0x08, 0x6C, 0xC4, 0x3E, 0x9E, 0x0C, 0x82, 0x6A, 0xCA, 0xE2, 0xDD, 0xF4, 0x8C, 0x53, 0x16};
        if (MatchesShaderHash(pso, kHashCopyForBvhUpdate) ||
            MatchesShaderHash(pso, kHashCopyAndCompactBvh)) {
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (!stagedConstants_.TryGetPadded(2u, b0, b0Count) || !b0 || b0Count < 1u || b0[0] == 0u) {
                outFailedParam = 2u;
                return false;
            }
            return checkParamBytes(0u, 64ull) && checkParamBytes(1u, 64ull);
        }

        // 6. 28_RadixReset: [0]UAV(u0) [1..5]UAV(unused) [6]C32(b0x3)
        static constexpr std::array<unsigned char, 16> kHashRadixReset = {
            0xCC, 0xAD, 0x53, 0x70, 0x5E, 0x37, 0x2C, 0x25, 0x65, 0x68, 0x15, 0x4E, 0x6F, 0xF1, 0xF2, 0xD9};
        if (MatchesShaderHash(pso, kHashRadixReset)) {
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (stagedConstants_.TryGetPadded(6u, b0, b0Count) && b0 && b0Count >= 1u) {
                const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[0]));
                return checkParamBytes(0u, active * 16ull);
            }
            return true;
        }

        // 7. 29_RadixCount: [0]UAV(InSubKeys) [1]UAV(OutPrefix) [2..5]unused [6]C32(b0x3)
        static constexpr std::array<unsigned char, 16> kHashRadixCount = {
            0xC3, 0x35, 0xC0, 0x6B, 0xA2, 0x88, 0xF4, 0x7D, 0xE7, 0x8E, 0x97, 0xB9, 0x1F, 0x42, 0xFB, 0x50};
        if (MatchesShaderHash(pso, kHashRadixCount)) {
            const UINT64 keysBytes = static_cast<UINT64>(gx) * 2048ull * 4ull;
            if (!checkParamBytes(0u, keysBytes)) {
                return false;
            }
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (stagedConstants_.TryGetPadded(6u, b0, b0Count) && b0 && b0Count >= 1u) {
                const UINT64 outElems = static_cast<UINT64>(b0[0]) * 255ull + static_cast<UINT64>(gx);
                return checkParamBytes(1u, outElems * 4ull);
            }
            return true;
        }

        // 8. 30_RadixAlloc: [0..5]UAV [6]C32(b0x3)
        static constexpr std::array<unsigned char, 16> kHashRadixAlloc = {
            0x39, 0x58, 0x7B, 0xF6, 0xEC, 0x10, 0x9D, 0x3A, 0xCF, 0xDF, 0x21, 0xF7, 0xC5, 0xAB, 0xC9, 0x85};
        if (MatchesShaderHash(pso, kHashRadixAlloc)) {
            const UINT64 keysBytes = static_cast<UINT64>(gx) * 2048ull * 4ull;
            if (!checkParamBytes(0u, keysBytes) || !checkParamBytes(1u, keysBytes) ||
                !checkParamBytes(4u, keysBytes) || !checkParamBytes(5u, keysBytes)) {
                return false;
            }
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (stagedConstants_.TryGetPadded(6u, b0, b0Count) && b0 && b0Count >= 3u) {
                const UINT64 l1Elems = static_cast<UINT64>(b0[0]) * 255ull + static_cast<UINT64>(gx);
                const UINT l2Shift = b0[2] & 31u;
                const UINT64 l2Elems = (l1Elems > 0ull ? ((l1Elems - 1ull) >> l2Shift) + 1ull : 1ull);
                return checkParamBytes(2u, l1Elems * 4ull) && checkParamBytes(3u, l2Elems * 4ull);
            }
            return true;
        }

        // 9. 08_ResetKDOP: [0]UAV(kdopBuffer) [1]unused [2]C32(b0x6)
        static constexpr std::array<unsigned char, 16> kHashResetKdop = {
            0x22, 0x2E, 0x9B, 0xAF, 0xAA, 0xA4, 0xCD, 0x58, 0x99, 0x98, 0xA7, 0xCA, 0x36, 0xA0, 0x25, 0xBD};
        if (MatchesShaderHash(pso, kHashResetKdop)) {
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (stagedConstants_.TryGetPadded(2u, b0, b0Count) && b0 && b0Count >= 4u) {
                const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[3]));
                return checkParamBytes(0u, active * 8ull);
            }
            return true;
        }

        // 10. 07_BuildApexPointMap: [0]UAV(kdop) [1]UAV(apexPointMap) [2]C32(b0x6)
        static constexpr std::array<unsigned char, 16> kHashBuildApexPointMap = {
            0x09, 0x5C, 0x79, 0xBD, 0x1B, 0x46, 0x43, 0xC8, 0x4B, 0xE9, 0xD7, 0x09, 0x46, 0xEC, 0x6D, 0xE3};
        if (MatchesShaderHash(pso, kHashBuildApexPointMap)) {
            const UINT32* b0 = nullptr;
            UINT b0Count = 0u;
            if (!stagedConstants_.TryGetPadded(2u, b0, b0Count) || !b0 || b0Count < 4u ||
                b0[2] == 0u || b0[2] > 1024u) {
                outFailedParam = 2u;
                return false;
            }
            const UINT64 t = static_cast<UINT64>(b0[2]);
            const UINT64 tp1 = t + 1ull;
            const UINT64 kdopBytes = 3ull * tp1 * tp1 * 8ull;
            const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(b0[3]));
            const UINT64 apexElems = (active > 0ull) ? (t * t * 6ull + active * 2ull) : 0ull;
            return checkParamBytes(0u, kdopBytes) && checkParamBytes(1u, apexElems * 12ull);
        }

        // 11. 15_PT_ConstructBVH4 & 17_ConstructBVH4: [0..7]UAV [8]C32(b0x3)
        static constexpr std::array<unsigned char, 16> kHashPtConstructBvh4 = {
            0xA7, 0xC7, 0xC9, 0xF8, 0xFD, 0xD4, 0x7D, 0x2B, 0x05, 0x21, 0x08, 0xF0, 0x8F, 0x19, 0xA9, 0xD0};
        static constexpr std::array<unsigned char, 16> kHashConstructBvh4 = {
            0x91, 0xCC, 0xA6, 0x4E, 0x97, 0x2B, 0xA7, 0xB9, 0xEB, 0x12, 0x6E, 0x12, 0xF3, 0x80, 0x66, 0xDC};
        if (MatchesShaderHash(pso, kHashPtConstructBvh4) ||
            MatchesShaderHash(pso, kHashConstructBvh4)) {
            const UINT64 minHeader = MatchesShaderHash(pso, kHashPtConstructBvh4) ? 128ull : 64ull;
            if (!checkParamBytes(0u, minHeader) || !checkParamBytes(1u, 4ull) ||
                !checkParamBytes(2u, 4ull) || !checkParamBytes(3u, 8ull) ||
                !checkParamBytes(4u, 16ull) || !checkParamBytes(5u, 48ull) ||
                !checkParamBytes(6u, 8ull) || !checkParamBytes(7u, 4ull)) {
                return false;
            }
            return true;
        }

        return true;
    }

    static constexpr UINT64 kDummySlotStrideBytes = 256ull;
    static constexpr UINT64 kDummyScratchBytes = static_cast<UINT64>(kMaxRootTables) * kDummySlotStrideBytes;

    static D3D12_GPU_VIRTUAL_ADDRESS EnsurePrivateDummyBuffer(
        ID3D12GraphicsCommandList* desktop,
        Microsoft::WRL::ComPtr<ID3D12Resource>& slot,
        D3D12_RESOURCE_FLAGS flags) noexcept
    {
        if (slot) {
            return slot->GetGPUVirtualAddress();
        }
        if (!desktop) {
            return 0ull;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (FAILED(desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
            return 0ull;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kDummyScratchBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags;

        Microsoft::WRL::ComPtr<ID3D12Resource> scratch;
        if (FAILED(device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(scratch.GetAddressOf()))) ||
            !scratch) {
            return 0ull;
        }
        const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = scratch->GetGPUVirtualAddress();
        if (gpuVa == 0ull) {
            return 0ull;
        }
        slot = std::move(scratch);
        return gpuVa;
    }

    static Microsoft::WRL::ComPtr<ID3D12Resource> CreateTransientReadShadowBuffer(
        ID3D12GraphicsCommandList* desktop,
        UINT64 widthBytes) noexcept
    {
        if (!desktop || widthBytes == 0ull) {
            return nullptr;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (FAILED(desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device) {
            return nullptr;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = widthBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        Microsoft::WRL::ComPtr<ID3D12Resource> shadow;
        if (FAILED(device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(shadow.GetAddressOf())))) {
            return nullptr;
        }
        return shadow;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> EnsureReusableReadShadowBuffer(
        ID3D12GraphicsCommandList* desktop,
        UINT64 requiredBytes) noexcept
    {
        if (!desktop || requiredBytes == 0ull) {
            return nullptr;
        }
        if (transientReadShadowBuffer_ && transientReadShadowBytes_ >= requiredBytes) {
            return transientReadShadowBuffer_;
        }
        const UINT64 allocBytes = (requiredBytes + 65535ull) & ~65535ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> grown =
            CreateTransientReadShadowBuffer(desktop, allocBytes >= requiredBytes ? allocBytes : requiredBytes);
        if (!grown) {
            return nullptr;
        }
        transientReadShadowBuffer_ = grown;
        transientReadShadowBytes_ = grown->GetDesc().Width;
        return transientReadShadowBuffer_;
    }

    D3D12_GPU_VIRTUAL_ADDRESS EnsureDummyScratchBuffer(ID3D12GraphicsCommandList* desktop) noexcept
    {
        return EnsurePrivateDummyBuffer(
            desktop, dummyScratchBuffer_, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    }

    D3D12_GPU_VIRTUAL_ADDRESS EnsureDummyReadScratchBuffer(ID3D12GraphicsCommandList* desktop) noexcept
    {
        return EnsurePrivateDummyBuffer(
            desktop, dummyReadScratchBuffer_, D3D12_RESOURCE_FLAG_NONE);
    }

    bool RetainObject(IUnknown* obj) noexcept
    {
        if (!obj) {
            return true;
        }
        const size_t quickSlot =
            (static_cast<size_t>(reinterpret_cast<uintptr_t>(obj)) >> 4u) & (retainedQuickSet_.size() - 1u);
        if (retainedQuickSet_[quickSlot] == obj) {
            return true;
        }
        for (const auto& existing : retainedObjects_) {
            if (existing.Get() == obj) {
                retainedQuickSet_[quickSlot] = obj;
                return true;
            }
        }
        try {
            retainedObjects_.emplace_back(obj);
            retainedQuickSet_[quickSlot] = obj;
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        } catch (const std::length_error&) {
            return false;
        }
    }

    std::shared_ptr<const ComputePipelineRegistry::Entry> activePso_;
    const void* activeTitlePso_ = nullptr;
    std::shared_ptr<const RootSignatureCatalog::Entry> activeRootEntry_;
    const void* activeTitleRoot_ = nullptr;
    std::array<StagedTable, kMaxRootTables> stagedTables_{};
    StagedRootConstants stagedConstants_{};
    std::array<bool, kMaxRootTables> stagedConstantsDirty_{};
    std::array<StagedRootDescriptor, kMaxRootTables> stagedRootDescriptors_{};
    std::array<bool, kMaxRootTables> desktopSlotBoundDummy_{};
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, kMaxRootTables> lastDesktopRootGpuVas_{};
    ID3D12PipelineState* lastDesktopPso_ = nullptr;
    ID3D12RootSignature* lastDesktopRoot_ = nullptr;
    bool rootNeedsRebind_ = false;
    UINT64 desktopStateEpoch_ = 0ull;
    UINT64 stageNonConstEpoch_ = 1ull;
    UINT64 stageConstEpoch_ = 1ull;
    UINT cachedHeapCount_ = 0u;
    ID3D12DescriptorHeap* cachedHeapKey0_ = nullptr;
    ID3D12DescriptorHeap* cachedHeapKey1_ = nullptr;
    ID3D12DescriptorHeap* cachedViewHeap_ = nullptr;
    ID3D12DescriptorHeap* cachedSamplerHeap_ = nullptr;
    const ScarlettDescriptorBridge* cachedStrideBridge_ = nullptr;
    ID3D12Resource* cachedLiveStride_ = nullptr;
    std::array<IUnknown*, 64u> retainedQuickSet_{};
    Microsoft::WRL::ComPtr<ID3D12Resource> dummyScratchBuffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> dummyReadScratchBuffer_;
    Microsoft::WRL::ComPtr<ID3D12Resource> transientReadShadowBuffer_;
    UINT64 transientReadShadowBytes_ = 0ull;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> retainedObjects_;
    std::vector<Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>> dynamicTableLeases_;
    std::vector<TrackedUmaPoolState> trackedUmaPoolStates_;
};

static_assert(std::is_standard_layout_v<ComputeCommandRecording>);

} // namespace pc_compat::scarlett_compute
