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

inline constexpr UINT kScarlettDispatchFlagThreadDimensions = 0x20u;

bool ResolveComputeUavTokenResource(
    const ScarlettDescriptorBridge* descriptors,
    const ScarlettDescriptorBridge::CpuMirrorToken& token,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
    bool& outIsNull) noexcept;

bool IsSameComputeShadowCopy(
    const ScarlettDescriptorBridge::UavShadowEntry& lhs,
    const ScarlettDescriptorBridge::UavShadowEntry& rhs) noexcept;

bool RecordComputeShadowCopy(
    const ScarlettDescriptorBridge& descriptors,
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge::UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceState,
    bool preDispatch,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& keepAlive,
    bool* clobberedGraphics = nullptr) noexcept;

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

    struct ParamInfo {
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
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
        std::vector<ParamInfo> params;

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
                const UINT count = desc->Desc_1_1.NumParameters;
                entry->params.reserve(count);
                for (UINT i = 0u; i < count; ++i) {
                    const auto& src = desc->Desc_1_1.pParameters[i];
                    ParamInfo info{};
                    info.type = src.ParameterType;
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
                const UINT count = desc->NumParameters;
                entry->params.reserve(count);
                for (UINT i = 0u; i < count; ++i) {
                    const auto& src = desc->pParameters[i];
                    ParamInfo info{};
                    info.type = src.ParameterType;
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

inline DWORD QueryUmaRange(UINT64 titleVa, SIZE_T bytes, UINT64* outCpuVa) noexcept
{
    if (outCpuVa) {
        *outCpuVa = titleVa;
    }
    if (titleVa == 0ull || bytes == 0u) {
        return 0u;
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
        bool dropOnly = false;
        bool hasSynthesizedRoot = false;
        bool hasHash = false;
        std::array<unsigned char, 16> shaderHash{};
        ComputeBytecodeFormat format = ComputeBytecodeFormat::Invalid;
        ComputeTranslationDisposition disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
        UINT creationSlot = 0u;
        ComputePsv0Counts psv0{};
        translated_shader_cache::AmbientPassRole ambientRole =
            translated_shader_cache::AmbientPassRole::None;
        translated_shader_cache::LeftOutComputeFamily leftOutFamily =
            translated_shader_cache::LeftOutComputeFamily::None;
    };

    HRESULT Register(
        const void* titlePipeline,
        std::shared_ptr<const Entry> entry,
        ComputePsv0Counts psv0 = {}) noexcept
    {
        if (!titlePipeline || !entry ||
            (!entry->pipeline && !entry->pendingTranslation &&
             !entry->unavailableTranslation && !entry->dropOnly)) {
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
            if (it == entries_.end() || !it->second ||
                it->second->unavailableTranslation || it->second->dropOnly) {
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
        const void* titlePso) noexcept;
    void ClearActivePipeline() noexcept;
    void OnGraphicsPipelineBound() noexcept;
    void InvalidateDesktopPipeline() noexcept;

    // Called by the fast translated compute path after updating desktop state directly:
    // invalidates ComputeCommandRecording's own fallback cache without bumping desktopStateEpoch_
    // so consecutive fast translated dispatches keep their per-list bind filter warm.
    void NotifyFastTranslatedDesktopBind() noexcept;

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

    StagedTableView GetStagedTable(UINT rootParamIndex) const noexcept;
    StagedRootDescView GetStagedRootDescriptor(UINT rootParamIndex) const noexcept;
    bool TryGetStagedConstantsPadded(UINT rootParamIndex, const UINT32*& outPtr, UINT& outCount) const noexcept;
    bool HasAnyStagedRootBinding() const noexcept;

    bool PrepareTranslatedUmaPoolBarriers(
        ID3D12GraphicsCommandList* desktop,
        std::span<const translated_shader_cache::DesktopRootDescriptorBind> rootDescriptors,
        std::span<const ResolvedRootGpuVa> resolvedVas,
        std::array<ID3D12Resource*, kMaxRootTables>& outRestoreResources,
        UINT& outRestoreCount,
        bool& outAliasConflict) noexcept;

    D3D12_RESOURCE_STATES UmaPoolStateBeforeCopy(ID3D12Resource* resource) const noexcept;
    bool PrepareNativeVertexRead(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) noexcept;

    void RestoreTranslatedUmaPoolBarriers(
        ID3D12GraphicsCommandList* desktop,
        const std::array<ID3D12Resource*, kMaxRootTables>& restoreResources,
        UINT restoreCount) noexcept;

    bool RetainExternalObject(IUnknown* obj) noexcept;

    void BindComputeRootSignature(
        const void* titleRoot,
        std::shared_ptr<const RootSignatureCatalog::Entry> entry) noexcept;

    void StageDescriptorTable(UINT rootParamIndex, UINT64 baseDescriptor) noexcept;
    void StageRoot32BitConstant(UINT rootParamIndex, UINT srcData, UINT destOffset) noexcept;
    void StageRoot32BitConstants(UINT rootParamIndex, std::span<const UINT32> src, UINT destOffset) noexcept;
    void StageRootCbv(UINT rootParamIndex, UINT64 titleVa) noexcept;
    void StageRootSrv(UINT rootParamIndex, UINT64 titleVa) noexcept;
    void StageRootUav(UINT rootParamIndex, UINT64 titleVa) noexcept;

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
        void* resolveTableViewTitleVaContext = nullptr) noexcept;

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
        void* resolveTableViewTitleVaContext = nullptr) noexcept;

    void AppendSubmissionObjects(std::vector<IUnknown*>& keepAlive) const;

    // Release list-held dynamic descriptor table leases once ExecuteCommandLists
    // has transferred ownership into the submission fence keep-alive batch.
    void ReleaseSubmittedLeases() noexcept;

    void Reset() noexcept;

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
        void* resolveTableViewTitleVaContext = nullptr) noexcept;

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
    };

    static bool MatchesShaderHash(
        const ComputePipelineRegistry::Entry& pso,
        const std::array<unsigned char, 16>& expected) noexcept;

    ParamUsagePolicy ClassifyParamUsagePolicy(
        UINT paramIndex,
        const RootSignatureCatalog::ParamInfo& param,
        UINT64& outFallbackTitleVa) const noexcept;

    bool ValidateKnownKernelRootBufferBounds(
        UINT paramCount,
        const std::array<ResolvedRootGpuVa, kMaxRootTables>& resolvedRootVas,
        const std::array<ParamUsagePolicy, kMaxRootTables>& paramPolicies,
        const std::array<bool, kMaxRootTables>& useDummyForParam,
        UINT gx,
        UINT& outFailedParam) const noexcept;

    static constexpr UINT64 kDummySlotStrideBytes = 256ull;
    static constexpr UINT64 kDummyScratchBytes = static_cast<UINT64>(kMaxRootTables) * kDummySlotStrideBytes;

    static D3D12_GPU_VIRTUAL_ADDRESS EnsurePrivateDummyBuffer(
        ID3D12GraphicsCommandList* desktop,
        Microsoft::WRL::ComPtr<ID3D12Resource>& slot,
        D3D12_RESOURCE_FLAGS flags) noexcept;

    static Microsoft::WRL::ComPtr<ID3D12Resource> CreateTransientReadShadowBuffer(
        ID3D12GraphicsCommandList* desktop,
        UINT64 widthBytes) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Resource> EnsureReusableReadShadowBuffer(
        ID3D12GraphicsCommandList* desktop,
        UINT64 requiredBytes) noexcept;

    D3D12_GPU_VIRTUAL_ADDRESS EnsureDummyScratchBuffer(ID3D12GraphicsCommandList* desktop) noexcept;
    D3D12_GPU_VIRTUAL_ADDRESS EnsureDummyReadScratchBuffer(ID3D12GraphicsCommandList* desktop) noexcept;
    bool RetainObject(IUnknown* obj) noexcept;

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
    UINT cachedViewHeapNumDescriptors_ = 0u;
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
