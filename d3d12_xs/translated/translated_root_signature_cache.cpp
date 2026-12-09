#include "translated_root_signature_cache.h"
#include "../scarlett_translated_shader_cache.h"
#include "translated_runtime_helpers.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::translated_shader_cache {

uint64_t QuerySelfModuleContentHash() noexcept
{
    static const uint64_t hash = []() noexcept -> uint64_t {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&QuerySelfModuleContentHash), &module) ||
            !module) {
            return 0ull;
        }
        wchar_t pathBuf[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(module, pathBuf, static_cast<DWORD>(std::size(pathBuf)));
        if (len == 0u || len >= std::size(pathBuf)) {
            return 0ull;
        }
        HANDLE file = CreateFileW(pathBuf, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return 0ull;
        }
        uint64_t fnvHash = pc_compat::hash::kFnv1a64OffsetBasis;
        std::array<uint8_t, 64u * 1024u> chunk{};
        bool complete = false;
        for (;;) {
            DWORD read = 0u;
            if (!ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &read, nullptr)) {
                break;
            }
            if (read == 0u) {
                complete = true;
                break;
            }
            fnvHash = pc_compat::hash::Fnv1a64Update(fnvHash, chunk.data(), read);
        }
        CloseHandle(file);
        return complete ? fnvHash : 0ull;
    }();
    return hash;
}

namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kRootSigShardCount = 32u;
constexpr size_t kMaxRootSigsPerShard = 256u; // 8,192 total interned root signatures
constexpr size_t kPlanShardCount = 32u;
constexpr size_t kMaxPlansPerShard = 256u;    // 8,192 total cached compute plans

bool RootSigCacheEnabled() noexcept
{
    const auto readEnv = []() noexcept -> bool {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_ROOT_SIG_CACHE", buf, static_cast<DWORD>(std::size(buf)));
        return !(len == 1u && buf[0] == L'0');
    };
    if (pc_compat::translated_detail::ShouldBypassTranslatedEnvCache()) {
        return readEnv();
    }
    static const bool enabled = readEnv();
    return enabled;
}

// ---------------------------------------------------------------------------
// Per-device cached feature flags (SM 6.6, OPTIONS19 AnisoFilterWithPointMip)
// ---------------------------------------------------------------------------

struct DeviceFeatureEntry {
    LUID adapterLuid{};
    bool sm66Known = false;
    bool sm66 = false;
    bool anisoPointMipKnown = false;
    bool anisoPointMip = false;
    bool raytracingTier11Known = false;
    bool raytracingTier11 = false;
};

struct DeviceFeatureCache {
    std::shared_mutex mutex;
    std::unordered_map<ID3D12Device*, DeviceFeatureEntry> byDevice;
};

DeviceFeatureCache& GlobalDeviceFeatureCache() noexcept
{
    static DeviceFeatureCache cache;
    return cache;
}

bool EqualLuid(const LUID& a, const LUID& b) noexcept
{
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

// ---------------------------------------------------------------------------
// Per-device deterministic primed static sampler order registry
// ---------------------------------------------------------------------------

struct PrimedSamplerTable {
    LUID adapterLuid{};
    std::map<StaticSamplerWords, uint32_t> placeByWords;
};

struct StaticSamplerOrderRegistry {
    std::shared_mutex mutex;
    std::unordered_map<ID3D12Device*, PrimedSamplerTable> byDevice;
};

StaticSamplerOrderRegistry& GlobalStaticSamplerRegistry() noexcept
{
    static StaticSamplerOrderRegistry registry;
    return registry;
}

// ---------------------------------------------------------------------------
// Content-addressed Root Signature Intern Cache (32-way sharded)
// ---------------------------------------------------------------------------

struct RootSigKey {
    ID3D12Device* device = nullptr;
    LUID adapterLuid{};
    std::vector<uint8_t> canonicalBytes;
    uint64_t hash = 0ull;

    bool operator==(const RootSigKey& o) const noexcept
    {
        return device == o.device &&
               EqualLuid(adapterLuid, o.adapterLuid) &&
               hash == o.hash &&
               canonicalBytes == o.canonicalBytes;
    }
};

struct RootSigKeyHash {
    size_t operator()(const RootSigKey& k) const noexcept
    {
        return static_cast<size_t>(k.hash);
    }
};

struct InternedRootEntry {
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> serializedBlob;
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
struct alignas(64) RootSigShard {
    std::shared_mutex mutex;
    std::unordered_map<RootSigKey, InternedRootEntry, RootSigKeyHash> entries;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

struct RootSigInternPool {
    std::array<RootSigShard, kRootSigShardCount> shards;
    std::atomic<uint64_t> hits{0ull};
    std::atomic<uint64_t> misses{0ull};
    std::atomic<uint64_t> activeEntries{0ull};
};

RootSigInternPool& GlobalRootSigInternPool() noexcept
{
    static RootSigInternPool pool;
    return pool;
}

template <typename T>
void AppendPod(std::vector<uint8_t>& out, const T& value)
{
    static_assert(std::is_trivially_copyable_v<T>);
    const auto* p = reinterpret_cast<const uint8_t*>(&value);
    out.insert(out.end(), p, p + sizeof(T));
}

template <bool IsV11, typename RootDesc>
bool EncodeVersionedRootDescBody(std::vector<uint8_t>& buf, const RootDesc& d)
{
    AppendPod(buf, static_cast<uint32_t>(d.Flags));
    AppendPod(buf, d.NumParameters);
    for (UINT i = 0u; i < d.NumParameters; ++i) {
        if (!d.pParameters) {
            return false;
        }
        const auto& p = d.pParameters[i];
        AppendPod(buf, static_cast<uint32_t>(p.ParameterType));
        AppendPod(buf, static_cast<uint32_t>(p.ShaderVisibility));
        switch (p.ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            AppendPod(buf, p.Constants.ShaderRegister);
            AppendPod(buf, p.Constants.RegisterSpace);
            AppendPod(buf, p.Constants.Num32BitValues);
            break;
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV:
            AppendPod(buf, p.Descriptor.ShaderRegister);
            AppendPod(buf, p.Descriptor.RegisterSpace);
            if constexpr (IsV11) {
                AppendPod(buf, static_cast<uint32_t>(p.Descriptor.Flags));
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
            AppendPod(buf, p.DescriptorTable.NumDescriptorRanges);
            for (UINT r = 0u; r < p.DescriptorTable.NumDescriptorRanges; ++r) {
                if (!p.DescriptorTable.pDescriptorRanges) {
                    return false;
                }
                const auto& rng = p.DescriptorTable.pDescriptorRanges[r];
                AppendPod(buf, static_cast<uint32_t>(rng.RangeType));
                AppendPod(buf, rng.NumDescriptors);
                AppendPod(buf, rng.BaseShaderRegister);
                AppendPod(buf, rng.RegisterSpace);
                if constexpr (IsV11) {
                    AppendPod(buf, static_cast<uint32_t>(rng.Flags));
                }
                AppendPod(buf, rng.OffsetInDescriptorsFromTableStart);
            }
            break;
        default:
            return false;
        }
    }
    AppendPod(buf, d.NumStaticSamplers);
    for (UINT s = 0u; s < d.NumStaticSamplers; ++s) {
        if (!d.pStaticSamplers) {
            return false;
        }
        const auto& sd = d.pStaticSamplers[s];
        const StaticSamplerWords words = EncodeStaticSamplerWords(sd);
        AppendPod(buf, words);
        AppendPod(buf, sd.ShaderRegister);
        AppendPod(buf, sd.RegisterSpace);
        AppendPod(buf, static_cast<uint32_t>(sd.ShaderVisibility));
    }
    return true;
}

bool EncodeRootSignatureContentKey(
    ID3D12Device* device,
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& desc,
    RootSigKey& outKey)
{
    outKey = {};
    if (!device) {
        return false;
    }
    outKey.device = device;
    outKey.adapterLuid = device->GetAdapterLuid();
    auto& buf = outKey.canonicalBytes;
    buf.reserve(128u);

    const uint32_t version = static_cast<uint32_t>(desc.Version);
    AppendPod(buf, version);

    if (desc.Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
        if (!EncodeVersionedRootDescBody<true>(buf, desc.Desc_1_1)) {
            return false;
        }
    } else if (desc.Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
        if (!EncodeVersionedRootDescBody<false>(buf, desc.Desc_1_0)) {
            return false;
        }
    } else {
        return false;
    }

    uint64_t h = detail::kFnv1a64OffsetBasis;
    const uintptr_t devPtr = reinterpret_cast<uintptr_t>(device);
    h = detail::Fnv1a64Update(h, &devPtr, sizeof(devPtr));
    h = detail::Fnv1a64Update(h, &outKey.adapterLuid, sizeof(outKey.adapterLuid));
    h = detail::Fnv1a64Update(h, buf.data(), buf.size());
    outKey.hash = h;
    return true;
}

// ---------------------------------------------------------------------------
// Immutable Compute Binding Plan Reuse Cache (32-way sharded)
// ---------------------------------------------------------------------------

struct ComputePlanKey {
    ID3D12Device* device = nullptr;
    const PackCache* pack = nullptr;
    const PackIndexEntry* entry = nullptr;
    uint64_t recordOffset = 0ull;
    uint32_t recordSize = 0u;

    bool operator==(const ComputePlanKey& o) const noexcept = default;
};

struct ComputePlanKeyHash {
    size_t operator()(const ComputePlanKey& k) const noexcept
    {
        uint64_t h = detail::kFnv1a64OffsetBasis;
        const uintptr_t d = reinterpret_cast<uintptr_t>(k.device);
        const uintptr_t p = reinterpret_cast<uintptr_t>(k.pack);
        const uintptr_t e = reinterpret_cast<uintptr_t>(k.entry);
        h = detail::Fnv1a64Update(h, &d, sizeof(d));
        h = detail::Fnv1a64Update(h, &p, sizeof(p));
        h = detail::Fnv1a64Update(h, &e, sizeof(e));
        h = detail::Fnv1a64Update(h, &k.recordOffset, sizeof(k.recordOffset));
        h = detail::Fnv1a64Update(h, &k.recordSize, sizeof(k.recordSize));
        return static_cast<size_t>(h);
    }
};

struct CachedComputePlanEntry {
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const TranslatedComputePlan> plan;
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
struct alignas(64) ComputePlanShard {
    std::shared_mutex mutex;
    std::unordered_map<ComputePlanKey, CachedComputePlanEntry, ComputePlanKeyHash> entries;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

struct ComputePlanPool {
    std::array<ComputePlanShard, kPlanShardCount> shards;
    std::atomic<uint64_t> hits{0ull};
    std::atomic<uint64_t> misses{0ull};
    std::atomic<uint64_t> activeEntries{0ull};
};

ComputePlanPool& GlobalComputePlanPool() noexcept
{
    static ComputePlanPool pool;
    return pool;
}

bool IsLowerHexDigit(wchar_t ch) noexcept
{
    return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f');
}

} // namespace

TranslationCacheTelemetry SnapshotTranslationCacheTelemetry() noexcept
{
    const auto& rootPool = GlobalRootSigInternPool();
    const auto& planPool = GlobalComputePlanPool();
    return {
        rootPool.hits.load(std::memory_order_relaxed),
        rootPool.misses.load(std::memory_order_relaxed),
        rootPool.activeEntries.load(std::memory_order_relaxed),
        planPool.hits.load(std::memory_order_relaxed),
        planPool.misses.load(std::memory_order_relaxed),
        planPool.activeEntries.load(std::memory_order_relaxed)
    };
}

bool DeviceSupportsSm66Cached(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    const LUID luid = device->GetAdapterLuid();
    auto& cache = GlobalDeviceFeatureCache();
    {
        const std::shared_lock lock(cache.mutex);
        const auto it = cache.byDevice.find(device);
        if (it != cache.byDevice.end() && EqualLuid(it->second.adapterLuid, luid) && it->second.sm66Known) {
            return it->second.sm66;
        }
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
    const bool supported =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
        static_cast<UINT>(sm.HighestShaderModel) >= static_cast<UINT>(D3D_SHADER_MODEL_6_6);
    {
        const std::unique_lock lock(cache.mutex);
        auto& entry = cache.byDevice[device];
        if (!EqualLuid(entry.adapterLuid, luid)) {
            entry = DeviceFeatureEntry{luid, false, false, false, false, false, false};
        }
        entry.sm66Known = true;
        entry.sm66 = supported;
    }
    return supported;
}

bool DeviceSupportsAnisoPointMipCached(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    const LUID luid = device->GetAdapterLuid();
    auto& cache = GlobalDeviceFeatureCache();
    {
        const std::shared_lock lock(cache.mutex);
        const auto it = cache.byDevice.find(device);
        if (it != cache.byDevice.end() && EqualLuid(it->second.adapterLuid, luid) &&
            it->second.anisoPointMipKnown) {
            return it->second.anisoPointMip;
        }
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 opts{};
    const bool supported =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &opts, sizeof(opts))) &&
        opts.AnisoFilterWithPointMipSupported != FALSE;
    {
        const std::unique_lock lock(cache.mutex);
        auto& entry = cache.byDevice[device];
        if (!EqualLuid(entry.adapterLuid, luid)) {
            entry = DeviceFeatureEntry{luid, false, false, false, false, false, false};
        }
        entry.anisoPointMipKnown = true;
        entry.anisoPointMip = supported;
    }
    return supported;
}

bool DeviceSupportsRaytracingTier11Cached(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    const LUID luid = device->GetAdapterLuid();
    auto& cache = GlobalDeviceFeatureCache();
    {
        const std::shared_lock lock(cache.mutex);
        const auto it = cache.byDevice.find(device);
        if (it != cache.byDevice.end() && EqualLuid(it->second.adapterLuid, luid) &&
            it->second.raytracingTier11Known) {
            return it->second.raytracingTier11;
        }
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    const bool supported =
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5))) &&
        opts5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
    {
        const std::unique_lock lock(cache.mutex);
        auto& entry = cache.byDevice[device];
        if (!EqualLuid(entry.adapterLuid, luid)) {
            entry = DeviceFeatureEntry{luid, false, false, false, false, false, false};
        }
        entry.raytracingTier11Known = true;
        entry.raytracingTier11 = supported;
    }
    return supported;
}

void RecordPrimedStaticSamplersForDevice(
    ID3D12Device* device,
    std::span<const StaticSamplerWords> orderedWords) noexcept
try
{
    if (!device) {
        return;
    }
    PrimedSamplerTable table{};
    table.adapterLuid = device->GetAdapterLuid();
    for (size_t i = 0u; i < orderedWords.size(); ++i) {
        table.placeByWords.emplace(orderedWords[i], static_cast<uint32_t>(i));
    }
    auto& reg = GlobalStaticSamplerRegistry();
    const std::unique_lock lock(reg.mutex);
    reg.byDevice.insert_or_assign(device, std::move(table));
}
catch (...) {
}

bool QueryPrimedStaticSamplerPlaces(
    ID3D12Device* device,
    std::span<const D3D12_STATIC_SAMPLER_DESC> samplers,
    std::vector<uint32_t>* outPlaces) noexcept
try
{
    if (outPlaces) {
        outPlaces->clear();
    }
    if (samplers.empty()) {
        return true;
    }
    if (!device) {
        return false;
    }
    const LUID luid = device->GetAdapterLuid();
    auto& reg = GlobalStaticSamplerRegistry();
    const std::shared_lock lock(reg.mutex);
    const auto devIt = reg.byDevice.find(device);
    if (devIt == reg.byDevice.end() || !EqualLuid(devIt->second.adapterLuid, luid)) {
        return false;
    }
    if (outPlaces) {
        outPlaces->reserve(samplers.size());
    }
    for (const auto& sd : samplers) {
        const StaticSamplerWords words = EncodeStaticSamplerWords(sd);
        const auto it = devIt->second.placeByWords.find(words);
        if (it == devIt->second.placeByWords.end()) {
            if (outPlaces) {
                outPlaces->clear();
            }
            return false;
        }
        if (outPlaces) {
            outPlaces->push_back(it->second);
        }
    }
    return true;
}
catch (...) {
    if (outPlaces) {
        outPlaces->clear();
    }
    return false;
}

bool AreDeviceStaticSamplersPrimed(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    const LUID luid = device->GetAdapterLuid();
    auto& reg = GlobalStaticSamplerRegistry();
    const std::shared_lock lock(reg.mutex);
    const auto it = reg.byDevice.find(device);
    return it != reg.byDevice.end() && EqualLuid(it->second.adapterLuid, luid);
}

HRESULT InternTranslatedRootSignature(
    ID3D12Device* device,
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& desc,
    ComPtr<ID3D12RootSignature>& outRoot,
    std::shared_ptr<const std::vector<uint8_t>>& outSerializedBlob,
    bool* outCacheHit) noexcept
try
{
    outRoot.Reset();
    outSerializedBlob.reset();
    if (outCacheHit) {
        *outCacheHit = false;
    }
    if (!device) {
        return E_INVALIDARG;
    }

    const bool useCache = RootSigCacheEnabled();
    RootSigKey key{};
    const bool keyValid = useCache && EncodeRootSignatureContentKey(device, desc, key);
    auto& pool = GlobalRootSigInternPool();

    if (keyValid) {
        auto& shard = pool.shards[static_cast<size_t>(key.hash) % kRootSigShardCount];
        const std::shared_lock lock(shard.mutex);
        const auto it = shard.entries.find(key);
        // Key equality already pins device identity, and the entry's root keeps
        // its owning device alive; Scarlett teardown clears per-device entries
        // before releasing the device (ReleaseDeviceTranslationCaches).
        if (it != shard.entries.end() && it->second.root && it->second.serializedBlob) {
            outRoot = it->second.root;
            outSerializedBlob = it->second.serializedBlob;
            pool.hits.fetch_add(1ull, std::memory_order_relaxed);
            if (outCacheHit) {
                *outCacheHit = true;
            }
            return S_OK;
        }
    }

    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> errBlob;
    HRESULT hr = pc_compat::translated_detail::SerializeVersionedRootSignatureSystem32(
        &desc, blob.GetAddressOf(), errBlob.GetAddressOf());
    if (FAILED(hr) || !blob) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    const auto* rawBytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
    const size_t rawSize = blob->GetBufferSize();
    auto serialized = std::make_shared<std::vector<uint8_t>>(rawBytes, rawBytes + rawSize);

    ComPtr<ID3D12RootSignature> created;
    hr = device->CreateRootSignature(0u, serialized->data(), serialized->size(),
                                     IID_PPV_ARGS(created.GetAddressOf()));
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    pool.misses.fetch_add(1ull, std::memory_order_relaxed);
    if (keyValid) {
        auto& shard = pool.shards[static_cast<size_t>(key.hash) % kRootSigShardCount];
        const std::unique_lock lock(shard.mutex);
        const auto existing = shard.entries.find(key);
        if (existing != shard.entries.end() && existing->second.root &&
            existing->second.serializedBlob) {
            outRoot = existing->second.root;
            outSerializedBlob = existing->second.serializedBlob;
            return S_OK;
        }
        if (shard.entries.size() >= kMaxRootSigsPerShard) {
            const size_t removed = shard.entries.size();
            shard.entries.clear();
            pool.activeEntries.fetch_sub(removed, std::memory_order_relaxed);
        }
        auto [it, inserted] = shard.entries.insert_or_assign(
            std::move(key), InternedRootEntry{created, serialized});
        if (inserted) {
            pool.activeEntries.fetch_add(1ull, std::memory_order_relaxed);
        }
        outRoot = it->second.root;
        outSerializedBlob = it->second.serializedBlob;
        return S_OK;
    }

    outRoot = std::move(created);
    outSerializedBlob = std::move(serialized);
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

bool LookupCachedComputePlan(
    ID3D12Device* device,
    const PackCache* pack,
    const PackIndexEntry* entry,
    ComPtr<ID3D12RootSignature>& outRoot,
    std::shared_ptr<const TranslatedComputePlan>& outPlan) noexcept
{
    outRoot.Reset();
    outPlan.reset();
    if (!device || !pack || !entry || !RootSigCacheEnabled()) {
        return false;
    }
    const ComputePlanKey key{device, pack, entry, entry->recordOffset, entry->recordSize};
    auto& pool = GlobalComputePlanPool();
    auto& shard = pool.shards[ComputePlanKeyHash{}(key) % kPlanShardCount];
    const std::shared_lock lock(shard.mutex);
    const auto it = shard.entries.find(key);
    if (it != shard.entries.end() && it->second.root && it->second.plan) {
        outRoot = it->second.root;
        outPlan = it->second.plan;
        pool.hits.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    pool.misses.fetch_add(1ull, std::memory_order_relaxed);
    return false;
}

void StoreCachedComputePlan(
    ID3D12Device* device,
    const PackCache* pack,
    const PackIndexEntry* entry,
    const ComPtr<ID3D12RootSignature>& root,
    const std::shared_ptr<const TranslatedComputePlan>& plan) noexcept
try
{
    if (!device || !pack || !entry || !root || !plan || !RootSigCacheEnabled()) {
        return;
    }
    const ComputePlanKey key{device, pack, entry, entry->recordOffset, entry->recordSize};
    auto& pool = GlobalComputePlanPool();
    auto& shard = pool.shards[ComputePlanKeyHash{}(key) % kPlanShardCount];
    const std::unique_lock lock(shard.mutex);
    if (shard.entries.size() >= kMaxPlansPerShard) {
        const size_t removed = shard.entries.size();
        shard.entries.clear();
        pool.activeEntries.fetch_sub(removed, std::memory_order_relaxed);
    }
    const auto [it, inserted] = shard.entries.try_emplace(key, CachedComputePlanEntry{root, plan});
    (void)it;
    if (inserted) {
        pool.activeEntries.fetch_add(1ull, std::memory_order_relaxed);
    }
}
catch (...) {
}

void ReleaseDeviceTranslationCaches(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    {
        auto& feat = GlobalDeviceFeatureCache();
        const std::unique_lock lock(feat.mutex);
        feat.byDevice.erase(device);
    }
    {
        auto& reg = GlobalStaticSamplerRegistry();
        const std::unique_lock lock(reg.mutex);
        reg.byDevice.erase(device);
    }
    {
        auto& rootPool = GlobalRootSigInternPool();
        size_t removedTotal = 0u;
        for (auto& shard : rootPool.shards) {
            const std::unique_lock lock(shard.mutex);
            for (auto it = shard.entries.begin(); it != shard.entries.end();) {
                if (it->first.device == device) {
                    it = shard.entries.erase(it);
                    ++removedTotal;
                } else {
                    ++it;
                }
            }
        }
        if (removedTotal > 0u) {
            rootPool.activeEntries.fetch_sub(removedTotal, std::memory_order_relaxed);
        }
    }
    {
        auto& planPool = GlobalComputePlanPool();
        size_t removedTotal = 0u;
        for (auto& shard : planPool.shards) {
            const std::unique_lock lock(shard.mutex);
            for (auto it = shard.entries.begin(); it != shard.entries.end();) {
                if (it->first.device == device) {
                    it = shard.entries.erase(it);
                    ++removedTotal;
                } else {
                    ++it;
                }
            }
        }
        if (removedTotal > 0u) {
            planPool.activeEntries.fetch_sub(removedTotal, std::memory_order_relaxed);
        }
    }
}

namespace {
// Length of the trailing static-sampler suffix: the legacy "_ss" (3) or the
// current "_ss" plus 16 lowercase hex digest digits (19). Zero when absent.
size_t StaticSamplerPsoKeySuffixLength(std::wstring_view key) noexcept
{
    constexpr size_t kDigestSuffixLength = 3u + 16u;
    if (key.size() > kDigestSuffixLength &&
        key.substr(key.size() - kDigestSuffixLength, 3u) == kStaticSamplerPsoKeySuffix) {
        const size_t digestStart = key.size() - 16u;
        bool allHex = true;
        for (size_t i = 0u; i < 16u; ++i) {
            if (!IsLowerHexDigit(key[digestStart + i])) {
                allHex = false;
                break;
            }
        }
        if (allHex) {
            return kDigestSuffixLength;
        }
    }
    if (key.size() > kStaticSamplerPsoKeySuffix.size() &&
        key.ends_with(kStaticSamplerPsoKeySuffix)) {
        return kStaticSamplerPsoKeySuffix.size();
    }
    return 0u;
}
} // namespace

bool IsStaticSamplerPsoCacheKey(std::wstring_view key) noexcept
{
    return StaticSamplerPsoKeySuffixLength(key) != 0u;
}

bool HasProcessScopedRootPsoCacheTag(std::wstring_view key) noexcept
{
    if (const size_t suffixLength = StaticSamplerPsoKeySuffixLength(key); suffixLength != 0u) {
        key.remove_suffix(suffixLength);
    }
    if (key.size() < 18u) {
        return false;
    }
    const size_t start = key.size() - 18u;
    if (key[start] != L'_' || key[start + 1u] != L'r') {
        return false;
    }
    for (size_t i = 0u; i < 16u; ++i) {
        if (!IsLowerHexDigit(key[start + 2u + i])) {
            return false;
        }
    }
    return true;
}

bool CanUseDiskLibraryForPsoCacheKey(
    std::wstring_view key, bool allowStaticSamplerDiskCache) noexcept
{
    if (key.starts_with(kLazyComputeJobKeyPrefix) ||
        key.starts_with(kGraphicsPrewarmJobKeyPrefix) ||
        key.starts_with(kHostGraphicsPrewarmJobKeyPrefix) ||
        HasProcessScopedRootPsoCacheTag(key)) {
        return false;
    }
    if (IsStaticSamplerPsoCacheKey(key) && !allowStaticSamplerDiskCache) {
        return false;
    }
    return true;
}

void AppendStaticSamplerPsoCacheSuffix(
    std::wstring& key,
    const ID3D12RootSignature* root,
    bool allowDeterministicStaticSamplerKey,
    uint64_t staticSamplerOrderDigest)
{
    if (root && !allowDeterministicStaticSamplerKey) {
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        const uintptr_t addr = reinterpret_cast<uintptr_t>(root);
        wchar_t tag[18]{L'_', L'r'};
        for (int i = 0; i < 16; ++i) {
            tag[2 + i] = kHex[(addr >> ((15 - i) * 4)) & 0xFu];
        }
        key.append(tag, 18u);
    }
    key.append(kStaticSamplerPsoKeySuffix);
    if (staticSamplerOrderDigest != 0ull) {
        // The digest covers each sampler's words and primed place in root
        // order, so a persistent key cannot collide across different static
        // sampler orderings or priming assignments (legacy "_ss" keys become
        // safe misses).
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        wchar_t digestTag[16]{};
        for (int i = 0; i < 16; ++i) {
            digestTag[i] = kHex[(staticSamplerOrderDigest >> ((15 - i) * 4)) & 0xFu];
        }
        key.append(digestTag, 16u);
    }
}

std::wstring BuildUnifiedComputePsoCacheKey(
    const std::array<uint8_t, 32>& hostPipelineIdentity,
    bool hasStaticSamplers,
    const ID3D12RootSignature* root,
    bool allowDeterministicStaticSamplerKey,
    uint64_t staticSamplerOrderDigest)
{
    wchar_t keyBuf[96]{};
    FormatHostPsoCacheKey(keyBuf, L'C', hostPipelineIdentity, 0ull, false);
    std::wstring cacheKey(keyBuf);
    if (hasStaticSamplers) {
        AppendStaticSamplerPsoCacheSuffix(cacheKey, root, allowDeterministicStaticSamplerKey, staticSamplerOrderDigest);
    }
    return cacheKey;
}

std::wstring BuildUnifiedGraphicsPsoCacheKey(
    wchar_t tag,
    const std::array<uint8_t, 32>& hostPipelineIdentity,
    uint64_t stateHash,
    bool isRectListVariant,
    uint64_t rectListGsSignatureHash,
    bool hasStaticSamplers,
    const ID3D12RootSignature* root,
    bool allowDeterministicStaticSamplerKey,
    uint64_t staticSamplerOrderDigest)
{
    wchar_t keyBuf[96]{};
    FormatHostPsoCacheKey(keyBuf, tag, hostPipelineIdentity, stateHash, false);
    std::wstring cacheKey(keyBuf);
    if (isRectListVariant) {
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        wchar_t suffix[20]{L'_', L'r', L'l'};
        for (int i = 0; i < 16; ++i) {
            suffix[3 + i] = kHex[(rectListGsSignatureHash >> ((15 - i) * 4)) & 0xFu];
        }
        cacheKey.append(suffix, 19u);
    }
    if (hasStaticSamplers) {
        AppendStaticSamplerPsoCacheSuffix(cacheKey, root, allowDeterministicStaticSamplerKey, staticSamplerOrderDigest);
    }
    return cacheKey;
}

} // namespace pc_compat::translated_shader_cache
