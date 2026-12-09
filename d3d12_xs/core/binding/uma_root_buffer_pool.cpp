#include "../../scarlett_compute_binding.h"
#include "../../scarlett_fence_wait.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_page_epochs.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::scarlett_compute {
namespace {

std::atomic<int> g_dispatchThreadDimsOverride{-1};

bool DispatchThreadDimensionsEnabledUncached() noexcept
{
    wchar_t value[2]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_DISPATCH_THREAD_DIMENSIONS", value, 2);
    return !(len == 1u && value[0] == L'0');
}

namespace uma_root_detail {

constexpr bool IsReadableUmaProtect(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) return false;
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

constexpr bool IsWritableUmaProtect(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) return false;
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READWRITE || base == PAGE_EXECUTE_READWRITE;
}

bool IsGpuWrittenBackingFreed(
    bool isDemandReserve, UINT64 cpuBase, UINT64 sizeBytes, UINT64 gpuWrittenMinOffset) noexcept
{
    if (isDemandReserve || cpuBase < 0x10000ull) {
        return false;
    }
    const UINT64 offset = (gpuWrittenMinOffset < sizeBytes) ? gpuWrittenMinOffset : 0ull;
    const UINT64 probeVa = cpuBase + offset;
    pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(probeVa);
    const UINT64 aliasVa = pc_compat::TranslateScarlettUmaAlias(probeVa);
    if (aliasVa >= 0x10000ull && aliasVa != probeVa) {
        pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(aliasVa);
    }
    const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(probeVa, 1u);
    return !probe.readable && probe.state == MEM_FREE;
}

__declspec(noinline) bool ScanNonZeroUmaSpanGuarded(
    const unsigned char* src, SIZE_T byteCount,
    SIZE_T& outFirstNonZero, SIZE_T& outLastNonZeroEnd) noexcept
{
    outFirstNonZero = 0u;
    outLastNonZeroEnd = 0u;
    if (!src || byteCount == 0u) return true;
    __try {
        SIZE_T first = 0u, lastEnd = 0u;
        pc_compat::uma_upload_detail::StreamFindNonZeroSpanUmaUnchecked(
            reinterpret_cast<const std::byte*>(src), byteCount, first, lastEnd);
        if (lastEnd == 0u) return true;
        outFirstNonZero = first & ~static_cast<SIZE_T>(255u);
        const SIZE_T alignedEnd = (lastEnd + 255u) & ~static_cast<SIZE_T>(255u);
        outLastNonZeroEnd = (alignedEnd < byteCount) ? alignedEnd : byteCount;
        return true;
    } __except (pc_compat::uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        outFirstNonZero = 0u;
        outLastNonZeroEnd = 0u;
        return false;
    }
}

inline void MixUmaRootWord(UINT64& h, UINT64 word) noexcept
{
    h ^= word + 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u);
    h *= 0x94D049BB133111EBull;
}

__declspec(noinline) bool HashUmaBytesGuarded(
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
        const auto* bytes = static_cast<const std::byte*>(src);
        UINT64 h = 0x9E3779B97F4A7C15ull ^ (static_cast<UINT64>(byteCount) * 0xBF58476D1CE4E5B9ull);
        pc_compat::uma_upload_detail::ForEachWcStreamBlock(
            bytes,
            byteCount,
            [&](SIZE_T, auto v0, auto v1, auto v2, auto v3) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
                MixUmaRootWord(h, static_cast<UINT64>(_mm_cvtsi128_si64(v0)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_extract_epi64(v0, 1)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_cvtsi128_si64(v1)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_extract_epi64(v1, 1)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_cvtsi128_si64(v2)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_extract_epi64(v2, 1)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_cvtsi128_si64(v3)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_extract_epi64(v3, 1)));
#else
                (void)v0;
                (void)v1;
                (void)v2;
                (void)v3;
#endif
            },
            [&](SIZE_T, auto v0, auto v1) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
                MixUmaRootWord(h, static_cast<UINT64>(_mm_cvtsi128_si64(v0)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_extract_epi64(v0, 1)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_cvtsi128_si64(v1)));
                MixUmaRootWord(h, static_cast<UINT64>(_mm_extract_epi64(v1, 1)));
#else
                (void)v0;
                (void)v1;
#endif
            },
            [&](const std::byte* tailBytes, SIZE_T, SIZE_T rem) noexcept {
                SIZE_T t = 0u;
                for (; t + sizeof(UINT64) <= rem; t += sizeof(UINT64)) {
                    UINT64 word = 0ull;
                    std::memcpy(&word, tailBytes + t, sizeof(word));
                    MixUmaRootWord(h, word);
                }
                if (t < rem) {
                    UINT64 tail = 0ull;
                    SIZE_T shift = 0u;
                    for (; t < rem; ++t) {
                        tail |= static_cast<UINT64>(std::to_integer<unsigned char>(tailBytes[t])) << shift;
                        shift += 8u;
                    }
                    MixUmaRootWord(h, tail);
                }
            });
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        outHash = h;
        return true;
    } __except (pc_compat::uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        outHash = 0ull;
        return false;
    }
}

} // namespace uma_root_detail

UINT64 ResolveConfiguredMaxPoolBytes() noexcept
{
    wchar_t buf[32]{};
    const DWORD n = ::GetEnvironmentVariableW(L"PC_COMPAT_D3D12_COMPUTE_UMA_POOL_MB", buf, 32u);
    if (n > 0u && n < 32u) {
        const unsigned long mb = std::wcstoul(buf, nullptr, 10);
        if (mb >= 64ul && mb <= 1024ul) {
            return static_cast<UINT64>(mb) * 1024ull * 1024ull;
        }
    }
    return 96ull * 1024ull * 1024ull;
}

// Authoritative aggregate of registered pools. Sweeps use this to reject clearly
// idle frames without taking the registry lock; diagnostics only observe it.
struct RuntimePoolOccupancy {
    std::atomic<UINT64> activeEntries{0ull};
    std::atomic<UINT64> activeBytes{0ull};
    std::atomic<UINT64> retiredEntries{0ull};
    std::atomic<UINT64> retiredBytes{0ull};
} g_runtimeOccupancy;

struct UmaRootPoolGlobalDiagAtomics {
    std::atomic<UINT64> misses{0ull};
    std::atomic<UINT64> evictions{0ull};
    std::atomic<UINT64> inFlightEvictions{0ull};
    std::atomic<UINT64> createdCount{0ull};
    std::atomic<UINT64> createdBytes{0ull};
};
UmaRootPoolGlobalDiagAtomics g_umaRootDiag{};

UINT64 ComputeZeroSpanHash(SIZE_T byteCount) noexcept
{
    if (byteCount == 0u) return 0xCBF29CE484222325ull;
    UINT64 h = 0x9E3779B97F4A7C15ull ^ (static_cast<UINT64>(byteCount) * 0xBF58476D1CE4E5B9ull);
    const SIZE_T fullWords = byteCount / sizeof(UINT64);
    const SIZE_T totalMixes = fullWords + ((byteCount % sizeof(UINT64)) != 0u ? 1u : 0u);
    for (SIZE_T i = 0u; i < totalMixes; ++i) uma_root_detail::MixUmaRootWord(h, 0ull);
    h ^= h >> 33u;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33u;
    return h;
}

bool CreateCommittedRootBuffer(
    ID3D12Device* device,
    D3D12_HEAP_TYPE heapType,
    UINT64 widthBytes,
    D3D12_RESOURCE_FLAGS flags,
    D3D12_RESOURCE_STATES initialState,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outBuf) noexcept
{
    outBuf.Reset();
    const D3D12_HEAP_PROPERTIES heap{
        heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, widthBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    if (FAILED(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, initialState, nullptr,
            IID_PPV_ARGS(outBuf.GetAddressOf()))) || !outBuf) {
        return false;
    }
    if (heapType == D3D12_HEAP_TYPE_DEFAULT) {
        pc_compat::pool_core::AttachVramBudgetTag(
            outBuf.Get(), widthBytes, pc_compat::pool_core::PoolBudgetKind::Internal);
    }
    return true;
}

template <typename EntryMapT, typename EntryPtrT>
EntryPtrT FindLivePoolEntryLocked(
    const EntryMapT& entries,
    UINT64 queryCpuVa,
    bool needWritable,
    UINT64 minRequiredBytes,
    UINT64 alignMask,
    UINT64 currentEpoch,
    UINT64 srvMinLookahead = 0ull,
    UINT64 maxSpecMerge = 0ull,
    UINT64 tileBytes = 0ull) noexcept
{
    if ((queryCpuVa & alignMask) != 0ull || entries.empty()) return nullptr;
    auto nextIt = entries.upper_bound(queryCpuVa);
    if (nextIt == entries.begin()) return nullptr;
    const auto& cand = std::prev(nextIt)->second;
    if (!cand || cand->evicted.load(std::memory_order_acquire) || cand->epoch != currentEpoch) return nullptr;
    if (queryCpuVa < cand->cpuBase || queryCpuVa > cand->cpuBase + cand->sizeBytes) return nullptr;
    const UINT64 remaining = cand->cpuBase + cand->sizeBytes - queryCpuVa;
    if (remaining < minRequiredBytes) return nullptr;
    if (needWritable && !cand->writable) return nullptr;
    if (needWritable &&
        cand->gpuWrittenMinOffset.load(std::memory_order_acquire) == UINT64_MAX) {
        return nullptr;
    }
    if (srvMinLookahead > 0ull &&
        remaining < srvMinLookahead &&
        cand->truncatedAtTileEnd.load(std::memory_order_acquire) &&
        !cand->isDemandReserve &&
        cand->gpuWrittenMinOffset.load(std::memory_order_acquire) == UINT64_MAX &&
        cand->sizeBytes + tileBytes <= maxSpecMerge) {
        // In 1 MiB runtime tile mode, do not speculatively retire an in-flight
        // keepAlive buffer just to extend lookahead while >= 256 KiB remain.
        const bool skipInFlightSpec =
            (tileBytes == (1ull * 1024ull * 1024ull)) &&
            (remaining >= (256ull * 1024ull)) &&
            cand->resource &&
            !pc_compat::pool_core::IsComExclusivelyOwned(cand->resource.Get());
        if (!skipInFlightSpec) {
            return nullptr;
        }
    }
    return cand;
}

UINT64 HashZeroBytes(SIZE_T byteCount) noexcept
{
    if (byteCount == UmaRootBufferPool::kCoherencyPageBytes) {
        static const UINT64 s_zeroPageHash = ComputeZeroSpanHash(UmaRootBufferPool::kCoherencyPageBytes);
        return s_zeroPageHash;
    }
    return ComputeZeroSpanHash(byteCount);
}

UINT64 NormalizeTileBytes(UINT64 requested) noexcept
{
    UINT64 size = UmaRootBufferPool::kMinTileBytes;
    while (size < requested && size <= (1ull << 30u)) {
        size <<= 1u;
    }
    return size;
}

} // namespace

bool DispatchThreadDimensionsEnabled() noexcept
{
    const int forced = g_dispatchThreadDimsOverride.load(std::memory_order_acquire);
    if (forced >= 0) {
        return forced != 0;
    }
    static const bool cached = DispatchThreadDimensionsEnabledUncached();
    return cached;
}

std::array<UINT, 3> ParseComputeDxilPsv0ThreadGroupDimensions(
    std::span<const uint8_t> dxil) noexcept
{
    const auto dims = translated_shader_cache::detail::ParseComputeDxilPsv0ThreadGroupDimensions(dxil);
    return {static_cast<UINT>(dims[0]), static_cast<UINT>(dims[1]), static_cast<UINT>(dims[2])};
}

namespace detail {

std::array<UINT, 3> ResolveTranslatedComputeThreadGroupDimensionsBySha256(
    const std::array<uint8_t, 32>& sourceSha256) noexcept
{
    if (sourceSha256 == std::array<uint8_t, 32>{}) {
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
        const auto it = cache.dimsBySha.find(sourceSha256);
        if (it != cache.dimsBySha.end()) {
            return it->second;
        }
    }
    auto& pack = translated_shader_cache::PackCache::DefaultInstance();
    if (!pack.IsLoaded()) {
        return {};
    }
    std::array<UINT, 3> dims{};
    if (const auto* entry = pack.FindIndexEntry(translated_shader_cache::Stage::Compute, sourceSha256)) {
        translated_shader_cache::TranslatedShaderRecord rec{};
        if (pack.LoadRecordFromEntry(*entry, rec)) {
            dims = ParseComputeDxilPsv0ThreadGroupDimensions(rec.dxil);
        }
    }
    try {
        std::unique_lock<std::shared_mutex> writeLock(cache.mutex);
        if (cache.dimsBySha.size() < 16384u) {
            cache.dimsBySha.try_emplace(sourceSha256, dims);
        }
    } catch (...) {
    }
    return dims;
}

} // namespace detail

bool RootSignatureCatalog::Entry::Accepts32BitConstants(UINT paramIndex, UINT num32BitValues, UINT destOffset) const noexcept
{
    if (paramIndex >= params.size()) return false;
    const auto& p = params[paramIndex];
    return p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
           destOffset <= p.num32BitValues && num32BitValues <= p.num32BitValues - destOffset;
}

bool RootSignatureCatalog::Entry::TableHasCbvRange(UINT paramIndex) const noexcept
{
    if (paramIndex >= params.size() || params[paramIndex].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        return false;
    }
    return std::any_of(params[paramIndex].ranges.begin(), params[paramIndex].ranges.end(),
        [](const DescriptorRangeInfo& r) noexcept { return r.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV; });
}

UINT RootSignatureCatalog::Entry::EstimateTableDescriptorCount(
    UINT paramIndex, UINT fallbackCount, UINT maxCount) const noexcept
{
    const UINT safeMax = (maxCount > 0u) ? maxCount : 1u;
    const UINT safeFallback = (std::min)((std::max)(fallbackCount, 1u), safeMax);
    if (paramIndex >= params.size() || params[paramIndex].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        return safeFallback;
    }
    const auto& p = params[paramIndex];
    if (p.tableHasUnboundedRange) return (std::min)((std::max)((std::max)(p.tableDescriptorCount, safeFallback), 1u), safeMax);
    return (p.tableDescriptorCount == 0u) ? safeFallback : (std::min)(p.tableDescriptorCount, safeMax);
}

bool RootSignatureCatalog::Entry::AllParamsSupportedForCompute() const noexcept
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

HRESULT RootSignatureCatalog::Register(
    ID3D12RootSignature* root,
    const void* blob,
    SIZE_T blobBytes,
    PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createVersionedDeserializer,
    PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER createDeserializer) noexcept
{
    if (!root || !blob || blobBytes == 0u || (!createVersionedDeserializer && !createDeserializer)) {
        return E_INVALIDARG;
    }
    try {
        auto entry = std::make_shared<Entry>();
        entry->root = root;
        auto appendParams = [&](UINT count, const auto* parameters) {
            entry->params.reserve(count);
            for (UINT i = 0u; i < count; ++i) {
                const auto& src = parameters[i];
                ParamInfo info{};
                info.type = src.ParameterType;
                if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
                    info.num32BitValues = src.Constants.Num32BitValues;
                    info.registerSpace = src.Constants.RegisterSpace;
                } else if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ||
                           src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                           src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                    info.registerSpace = src.Descriptor.RegisterSpace;
                } else if (src.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                    info.numRanges = src.DescriptorTable.NumDescriptorRanges;
                    if (src.DescriptorTable.pDescriptorRanges && src.DescriptorTable.NumDescriptorRanges > 0u) {
                        info.ranges.reserve(src.DescriptorTable.NumDescriptorRanges);
                        UINT64 cursor = 0ull, maxEnd = 0ull;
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
                            const UINT64 step = (dr.NumDescriptors == UINT_MAX) ? 1ull : static_cast<UINT64>(dr.NumDescriptors);
                            if (dr.NumDescriptors == UINT_MAX) unbounded = true;
                            cursor = rangeStart + step;
                            if (cursor > maxEnd) maxEnd = cursor;
                        }
                        info.tableHasUnboundedRange = unbounded;
                        info.tableDescriptorCount = (maxEnd > UINT_MAX) ? UINT_MAX : static_cast<UINT>(maxEnd);
                    }
                }
                entry->params.push_back(std::move(info));
            }
        };
        if (createVersionedDeserializer) {
            Microsoft::WRL::ComPtr<ID3D12VersionedRootSignatureDeserializer> deserializer;
            HRESULT hr = createVersionedDeserializer(blob, blobBytes, IID_PPV_ARGS(deserializer.GetAddressOf()));
            if (FAILED(hr) || !deserializer) return FAILED(hr) ? hr : E_FAIL;
            const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc = nullptr;
            hr = deserializer->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &desc);
            if (FAILED(hr) || !desc) return FAILED(hr) ? hr : E_FAIL;
            appendParams(desc->Desc_1_1.NumParameters, desc->Desc_1_1.pParameters);
        } else {
            Microsoft::WRL::ComPtr<ID3D12RootSignatureDeserializer> deserializer;
            const HRESULT hr = createDeserializer(blob, blobBytes, IID_PPV_ARGS(deserializer.GetAddressOf()));
            if (FAILED(hr) || !deserializer) return FAILED(hr) ? hr : E_FAIL;
            const D3D12_ROOT_SIGNATURE_DESC* desc = deserializer->GetRootSignatureDesc();
            if (!desc) return E_FAIL;
            appendParams(desc->NumParameters, desc->pParameters);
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

std::shared_ptr<const RootSignatureCatalog::Entry> RootSignatureCatalog::Find(const void* root) const noexcept
{
    if (!root) return nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(root);
    return it == entries_.end() ? nullptr : it->second;
}

void RootSignatureCatalog::Clear() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

struct UmaRootBufferPool::PoolEntryData {
    static constexpr UINT64 kRoBlockBytes = 65536ull;
    static constexpr UINT kRoBlockShift = 16u;

    struct RoBlockState {
        enum class Kind : uint8_t { Unarmed = 0u, Private = 1u, Xmem = 2u };
        Kind kind = Kind::Unarmed;
        uint8_t cleanStreak = 0u;
        uint8_t faultBackoff = 0u;
        uint8_t unarmable = 0u;
        uint32_t pfnSlot = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
        uint32_t aliasCount = 0u;
        uint64_t armedEpoch = 0ull;
        uint64_t allocBaseOrPhysicalId = 0ull;
        uint64_t sectionMapEpoch = 0ull;
        uint64_t aliasSetHash = 0ull;
        uint64_t observedGlobalMapGen = 0ull;
        uint64_t radixEpoch = 0ull;
    };

    UINT64 cpuBase = 0ull;
    UINT64 sizeBytes = 0ull;
    UINT64 backingBytes = 0ull;
    UINT64 firstSrvCpuVa = 0ull;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
    D3D12_RESOURCE_DESC desc{};
    // Immutable after publication: in-flight shared_ptr readers may outlive eviction.
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    bool writable = false;
    bool isDemandReserve = false;
    std::atomic<bool> truncatedAtTileEnd{false};
    UINT64 epoch = 0ull;
    std::atomic<UINT64> lastUsedSeq{0ull};
    std::atomic<bool> evicted{false};
    std::atomic<UINT64> gpuWrittenMinOffset{UINT64_MAX};
    UINT committedSpanCount = 0u;
    std::array<CommittedSubSpan, kMaxCoalesceSubRegions + 1u> committedSpans{};
    std::mutex coherencyMutex;
    std::vector<UINT64> pageHashes;
    std::vector<uint8_t> pageHashValid;
    std::vector<RoBlockState> roBlocks;
};

struct UmaRootBufferPool::TlsSet {
    struct Slot {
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

    static constexpr size_t kSetCount = 128u;
    Slot ways[2]{};
    uint8_t nextVictim = 0u;

    static TlsSet* TryForAddress(
        const UmaRootBufferPool* pool, UINT64 va, bool createIfMissing = true) noexcept;
    static void RegisterRuntimePool(UmaRootBufferPool* pool) noexcept;
    static void UnregisterRuntimePool(UmaRootBufferPool* pool) noexcept;
    static UINT64 SweepIdleRuntimePoolsToBudget(
        bool trimActiveToBudget, UINT64 pressureTargetBytes) noexcept;
};

namespace {

std::mutex g_runtimeUmaRootPoolsMutex;
std::vector<UmaRootBufferPool*> g_runtimeUmaRootPools;
std::atomic<UINT64> g_runtimeUmaRootMinBudgetBytes{UINT64_MAX};
using SweepRuntimePoolsFn = UINT64 (*)(bool, UINT64) noexcept;
std::atomic<SweepRuntimePoolsFn> g_sweepRuntimePoolsFn{nullptr};

bool IsRuntime1mPoolConfig(UINT64 tileBytes, UINT64 maxPoolBytes) noexcept
{
    return tileBytes == (1ull * 1024ull * 1024ull) &&
           maxPoolBytes >= (64ull * 1024ull * 1024ull);
}

} // namespace

// Update by this pool's delta; a clear, replacement or failed insertion in one
// pool must never overwrite entries of another. Unsigned deltas cancel modulo
// UINT64, and each previous contribution is owned by this pool under its mutex.
void UmaRootBufferPool::PublishRuntimeOccupancyLocked() noexcept
{
    if (!runtimePoolRegistered_) return;
    const auto update = [](std::atomic<UINT64>& total, UINT64& previous, UINT64 current) {
        if (current != previous) {
            total.fetch_add(current - previous, std::memory_order_relaxed);
            previous = current;
        }
    };
    update(g_runtimeOccupancy.retiredEntries, published_.retiredEntries, retiredEntries_.size());
    update(g_runtimeOccupancy.retiredBytes, published_.retiredBytes, retiredBytes_);
    update(g_runtimeOccupancy.activeEntries, published_.activeEntries, entries_.size());
    update(g_runtimeOccupancy.activeBytes, published_.activeBytes, totalBytes_);
}

// The cold insertion block can trim or split before either failing or
// unlocking early. Publish while the exclusive lock is still owned on every exit.
class UmaRootBufferPool::OccupancyWriteLock {
public:
    explicit OccupancyWriteLock(UmaRootBufferPool& pool) : pool_(pool), lock_(pool.mutex_) {}
    ~OccupancyWriteLock() noexcept { if (lock_.owns_lock()) pool_.PublishRuntimeOccupancyLocked(); }
    void unlock()
    {
        pool_.PublishRuntimeOccupancyLocked();
        lock_.unlock();
    }
private:
    UmaRootBufferPool& pool_;
    std::unique_lock<std::shared_mutex> lock_;
};

void UmaRootBufferPool::TlsSet::RegisterRuntimePool(UmaRootBufferPool* pool) noexcept
{
    if (!pool || !IsRuntime1mPoolConfig(pool->tileBytes_, pool->maxPoolBytes_)) {
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(g_runtimeUmaRootPoolsMutex);
        g_runtimeUmaRootPools.push_back(pool);
        pool->runtimePoolRegistered_ = true;
        UINT64 minBudget = UINT64_MAX;
        for (const UmaRootBufferPool* p : g_runtimeUmaRootPools) {
            if (p && p->maxPoolBytes_ < minBudget) {
                minBudget = p->maxPoolBytes_;
            }
        }
        g_runtimeUmaRootMinBudgetBytes.store(minBudget, std::memory_order_relaxed);
        g_sweepRuntimePoolsFn.store(&UmaRootBufferPool::TlsSet::SweepIdleRuntimePoolsToBudget, std::memory_order_release);
    } catch (...) {
    }
}

void UmaRootBufferPool::TlsSet::UnregisterRuntimePool(UmaRootBufferPool* pool) noexcept
{
    if (!pool || !IsRuntime1mPoolConfig(pool->tileBytes_, pool->maxPoolBytes_)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_runtimeUmaRootPoolsMutex);
    auto it = std::find(g_runtimeUmaRootPools.begin(), g_runtimeUmaRootPools.end(), pool);
    if (it != g_runtimeUmaRootPools.end()) {
        g_runtimeUmaRootPools.erase(it);
    }
    UINT64 minBudget = UINT64_MAX;
    for (const UmaRootBufferPool* p : g_runtimeUmaRootPools) {
        if (p && p->maxPoolBytes_ < minBudget) {
            minBudget = p->maxPoolBytes_;
        }
    }
    g_runtimeUmaRootMinBudgetBytes.store(minBudget, std::memory_order_relaxed);
}

UINT64 UmaRootBufferPool::TlsSet::SweepIdleRuntimePoolsToBudget(
    bool trimActiveToBudget, UINT64 pressureTargetBytes) noexcept
{
    constexpr UINT64 kBurstSoftSweepTriggerBytes = 96ull * 1024ull * 1024ull;
    constexpr UINT64 kBurstSoftSweepTargetBytes = 64ull * 1024ull * 1024ull;
    const UINT64 curRetired = g_runtimeOccupancy.retiredEntries.load(std::memory_order_relaxed);
    const UINT64 curActive = g_runtimeOccupancy.activeBytes.load(std::memory_order_relaxed);
    const UINT64 minBudget = g_runtimeUmaRootMinBudgetBytes.load(std::memory_order_relaxed);
    const UINT64 effectiveMinTarget = (pressureTargetBytes != 0ull && minBudget != UINT64_MAX)
        ? (std::min)(minBudget, pressureTargetBytes)
        : minBudget;
    if (curRetired == 0ull &&
        (!trimActiveToBudget || curActive <= effectiveMinTarget) &&
        curActive <= kBurstSoftSweepTriggerBytes) {
        return 0ull;
    }
    UINT64 freedBytes = 0ull;
    std::lock_guard<std::mutex> regLock(g_runtimeUmaRootPoolsMutex);
    for (UmaRootBufferPool* pool : g_runtimeUmaRootPools) {
        if (!pool) {
            continue;
        }
        std::unique_lock<std::shared_mutex> lock(pool->mutex_, std::try_to_lock);
        if (!lock.owns_lock()) {
            continue;
        }
        bool changed = false;
        if (!pool->retiredEntries_.empty()) {
            size_t writePos = 0u;
            for (size_t i = 0u; i < pool->retiredEntries_.size(); ++i) {
                auto& e = pool->retiredEntries_[i];
                if (!e.resource || pc_compat::pool_core::IsComExclusivelyOwned(e.resource.Get())) {
                    pool->retiredBytes_ = (pool->retiredBytes_ >= e.sizeBytes)
                        ? (pool->retiredBytes_ - e.sizeBytes) : 0ull;
                    freedBytes += e.sizeBytes;
                    changed = true;
                    continue;
                }
                if (writePos != i) {
                    pool->retiredEntries_[writePos] = std::move(e);
                }
                ++writePos;
            }
            pool->retiredEntries_.resize(writePos);
        }
        const bool shouldTrimPool =
            trimActiveToBudget || (pool->totalBytes_ > kBurstSoftSweepTriggerBytes);
        if (shouldTrimPool) {
            const UINT64 pressureTarget = (pressureTargetBytes != 0ull)
                ? (std::min)(pool->maxPoolBytes_, pressureTargetBytes)
                : pool->maxPoolBytes_;
            const UINT64 targetBytes = trimActiveToBudget
                ? pressureTarget
                : (std::min)(pool->maxPoolBytes_, kBurstSoftSweepTargetBytes);
            // Keep a dedicated warm pure-SRV floor (capped at targetBytes so tight
            // pressure/test sweeps still trim cleanly) so non-evictable gpuWritten
            // entries above 64 MiB never collapse warm pure-SRVs to 0 MiB and cause
            // ~186/frame CreateCommittedResource miss thrash.
            const UINT64 minWarmPureSrvBytes =
                (std::min)(targetBytes, 48ull * 1024ull * 1024ull);
            while (pool->totalBytes_ > targetBytes && !pool->entries_.empty()) {
                auto victimIt = pool->entries_.end();
                UINT64 victimSeq = UINT64_MAX;
                UINT64 pureSrvTotalBytes = 0ull;
                bool victimIsDeadGpuWritten = false;
                for (auto it = pool->entries_.begin(); it != pool->entries_.end(); ++it) {
                    const UINT64 gpuMinOff =
                        it->second->gpuWrittenMinOffset.load(std::memory_order_acquire);
                    const UINT64 entryBytes = (it->second->backingBytes != 0ull)
                        ? it->second->backingBytes : it->second->sizeBytes;
                    if (gpuMinOff == UINT64_MAX) {
                        pureSrvTotalBytes += entryBytes;
                    }
                    const bool isExcl = !it->second->resource ||
                        pc_compat::pool_core::IsComExclusivelyOwned(it->second->resource.Get());
                    if (!isExcl) {
                        continue;
                    }
                    const UINT64 seq = it->second->lastUsedSeq.load(std::memory_order_relaxed);
                    if (gpuMinOff != UINT64_MAX) {
                        if (uma_root_detail::IsGpuWrittenBackingFreed(
                                it->second->isDemandReserve, it->second->cpuBase,
                                it->second->sizeBytes, gpuMinOff)) {
                            // Dead MEM_FREE GPU-written scratch: evict immediately (never evict
                            // live mapped or MEM_RESERVE/demand GPU-written entries without readback).
                            victimIt = it;
                            victimSeq = 0ull;
                            victimIsDeadGpuWritten = true;
                            break;
                        }
                        continue;
                    }
                    if (seq < victimSeq) {
                        victimIt = it;
                        victimSeq = seq;
                    }
                }
                if (victimIt == pool->entries_.end()) {
                    break;
                }
                if (!victimIsDeadGpuWritten && pureSrvTotalBytes <= minWarmPureSrvBytes) {
                    break;
                }
                const UINT64 victimBytes = (victimIt->second->backingBytes != 0ull)
                    ? victimIt->second->backingBytes : victimIt->second->sizeBytes;
                auto victim = std::move(victimIt->second);
                pool->entries_.erase(victimIt);
                const UINT64 retiredBefore = pool->retiredBytes_;
                pool->RetireEntryLocked(std::move(victim));
                if (pool->retiredBytes_ <= retiredBefore) {
                    freedBytes += victimBytes;
                }
                ++pool->evictions_;
                g_umaRootDiag.evictions.fetch_add(1ull, std::memory_order_relaxed);
                changed = true;
            }
        }
        if (changed) {
            pool->PublishRuntimeOccupancyLocked();
        }
    }
    return freedBytes;
}

UmaRootBufferPool::TlsSet* UmaRootBufferPool::TlsSet::TryForAddress(
    const UmaRootBufferPool* pool, UINT64 va, bool createIfMissing) noexcept
{
    using TlsCacheArray = std::array<TlsSet, kSetCount>;
    static thread_local std::unique_ptr<TlsCacheArray> s_cache;
    if (!s_cache) [[unlikely]] {
        if (!createIfMissing) {
            return nullptr;
        }
        s_cache.reset(new (std::nothrow) TlsCacheArray{});
        if (!s_cache) {
            return nullptr;
        }
    }
    const UINT64 h = (va >> 18u) ^ (static_cast<UINT64>(reinterpret_cast<uintptr_t>(pool)) >> 4u);
    const size_t idx = static_cast<size_t>((h * 0x9E3779B97F4A7C15ull) >> 57u) & (kSetCount - 1u);
    return &(*s_cache)[idx];
}

UmaRootBufferPool::UmaRootBufferPool(
    UINT64 tileBytes,
    UINT64 maxPoolBytes) noexcept
    : tileBytes_(NormalizeTileBytes(
          (maxPoolBytes == 0ull && tileBytes == kDefaultTileBytes)
              ? (1ull * 1024ull * 1024ull)
              : tileBytes)),
      maxPoolBytes_(maxPoolBytes == 0ull
          ? ResolveConfiguredMaxPoolBytes()
          : (maxPoolBytes >= kMinTileBytes ? maxPoolBytes : kMinTileBytes))
{
    if (tileBytes_ > maxPoolBytes_) {
        tileBytes_ = NormalizeTileBytes(maxPoolBytes_);
    }
    TlsSet::RegisterRuntimePool(this);
}

UmaRootBufferPool::~UmaRootBufferPool() noexcept
{
    TlsSet::UnregisterRuntimePool(this);
    Clear();
}

UINT64 UmaRootBufferPool::ComputeSrvTileExtraTailBytes() const noexcept
{
    const UINT64 availTail = (maxPoolBytes_ > tileBytes_) ? (maxPoolBytes_ - tileBytes_) : 0ull;
    // In 1 MiB runtime tile mode, keep initial SRV tiles at 1 MiB (0 extra tail) while
    // centering the 1 MiB window with >= 192 KiB backward slack and >= 768 KiB forward
    // lookahead (> 0.58 MiB mesh streams), cutting scene-load SRV L1 spikes in half.
    if (tileBytes_ == (1ull * 1024ull * 1024ull) && maxPoolBytes_ >= (64ull * 1024ull * 1024ull)) {
        return 0ull;
    }
    constexpr UINT64 kDesiredExtraTail = 4ull * 1024ull * 1024ull;
    return (std::min)({tileBytes_, availTail, kDesiredExtraTail});
}

UINT64 UmaRootBufferPool::ComputeSrvMinLookaheadBytes() const noexcept
{
    const UINT64 span = tileBytes_ + ComputeSrvTileExtraTailBytes();
    // Keep 768 KiB lookahead in 1 MiB runtime tile mode so multi-hundred-KiB mesh vertex
    // streams (> 0.58 MiB) expand cleanly without allocating 2 MiB initial tiles.
    if (tileBytes_ == (1ull * 1024ull * 1024ull) && maxPoolBytes_ >= (64ull * 1024ull * 1024ull)) {
        return 768ull * 1024ull;
    }
    constexpr UINT64 kDesiredLookahead = 3ull * 1024ull * 1024ull;
    return (std::max)(kMinTileBytes, (std::min)({tileBytes_, span / 2ull, kDesiredLookahead}));
}

UINT64 UmaRootBufferPool::ComputeMaxSpeculativeSrvMergeBytes() const noexcept
{
    // Cap speculative SRV merge ceiling to 4 MiB in 1 MiB runtime mode (preserving 32 MiB
    // for 4 MiB explicit-tile callers/tests) so speculative coalescing never bloats keepAlive L1.
    const UINT64 tileScaledCap =
        (tileBytes_ == (1ull * 1024ull * 1024ull) && maxPoolBytes_ >= (64ull * 1024ull * 1024ull))
            ? (4ull * 1024ull * 1024ull)
            : ((tileBytes_ <= (4ull * 1024ull * 1024ull)) ? (tileBytes_ * 8ull) : (32ull * 1024ull * 1024ull));
    const UINT64 capBytes = (std::min)(tileScaledCap, 32ull * 1024ull * 1024ull);
    const UINT64 halfPool = maxPoolBytes_ / 2ull;
    return (std::max)(tileBytes_, (std::min)(halfPool, capBytes));
}

bool UmaRootBufferPool::NeedsSpeculativeSrvExpand(
    const PoolEntryData& entry,
    UINT64 remainingBytes,
    UINT64 srvMinLookahead) const noexcept
{
    if (srvMinLookahead == 0ull ||
        remainingBytes >= srvMinLookahead ||
        !entry.truncatedAtTileEnd.load(std::memory_order_acquire) ||
        entry.isDemandReserve ||
        entry.gpuWrittenMinOffset.load(std::memory_order_acquire) != UINT64_MAX) {
        return false;
    }
    if (tileBytes_ == (1ull * 1024ull * 1024ull) &&
        maxPoolBytes_ >= (64ull * 1024ull * 1024ull) &&
        remainingBytes >= (768ull * 1024ull) &&
        entry.resource &&
        !pc_compat::pool_core::IsComExclusivelyOwned(entry.resource.Get())) {
        return false;
    }
    return (entry.sizeBytes + tileBytes_) <= ComputeMaxSpeculativeSrvMergeBytes();
}

bool UmaRootBufferPool::TryFastLookupTls(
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
    const UINT64 srvMinLookahead =
        (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV && minRequiredBytes <= 4ull)
            ? ComputeSrvMinLookaheadBytes()
            : 0ull;
    auto* const setPtr = TlsSet::TryForAddress(this, titleVa, /*createIfMissing=*/false);
    if (!setPtr) {
        return false;
    }
    auto& set = *setPtr;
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
            cpuVa < sp->cpuBase || cpuVa > sp->cpuBase + sp->sizeBytes) {
            continue;
        }
        const UINT64 remaining = sp->cpuBase + sp->sizeBytes - cpuVa;
        if (remaining < needBytes) {
            continue;
        }
        if (srvMinLookahead > 0ull && NeedsSpeculativeSrvExpand(*sp, remaining, srvMinLookahead)) {
            return false;
        }
        const UINT64 offset = cpuVa - sp->cpuBase;
        const UINT64 gpuWrittenMin = sp->gpuWrittenMinOffset.load(std::memory_order_acquire);
        // Coherency fast-path gate:
        // - GPU-written ranges (>= gpuWrittenMin) must NEVER be overwritten from CPU -> immediate fast hit.
        // - Read-only or demand-reserve entries cannot be CPU-mutated -> immediate fast hit.
        // - Writable non-GPU-written ranges must fall through to ResolveWithBounds to check CPU updates.
        const bool safeLockFreeHit =
            (offset >= gpuWrittenMin) ||
            (!needWritable && (sp->isDemandReserve || !sp->writable));
        if (!safeLockFreeHit) {
            return false;
        }
        if (!sp->resource) {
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

bool UmaRootBufferPool::Resolve(
    ID3D12Device* device,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    ResolvedRootGpuVa& out,
    bool* outCreatedNew) noexcept
{
    return ResolveWithBounds(
        nullptr, 0ull, device, titleVa, paramType, 4ull, out, outCreatedNew, nullptr);
}

bool UmaRootBufferPool::ResolveWithBounds(
    const void* registryKey,
    UINT64 registryEpoch,
    ID3D12Device* device,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    UINT64 minRequiredBytes,
    ResolvedRootGpuVa& out,
    bool* outCreatedNew,
    bool* outBoundsRecovered) noexcept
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
    const bool isSpeculativeSrv = (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV && !isBoundsRecovery);
    const UINT64 srvMinLookahead = isSpeculativeSrv ? ComputeSrvMinLookaheadBytes() : 0ull;
    if (TryFastLookupTls(registryKey, registryEpoch, device, titleVa, paramType, effectiveMinBytes, out)) {
        return true;
    }
    {
        std::shared_ptr<PoolEntryData> sharedEntry;
        UINT64 resolvedCpuVa = titleVa;
        if (TryFastLookupSharedEntry(
                device, titleVa, needWritable, effectiveMinBytes, alignMask, currentEpoch,
                sharedEntry, resolvedCpuVa, srvMinLookahead)) {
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
    auto querySpan = [&](UINT64 va, bool demandReserve, MEMORY_BASIC_INFORMATION& info, bool& outWritable) noexcept -> bool {
        outWritable = false;
        if (va < kMinValidVa || va > kMaxPtrVa - 4ull || !doVirtualQuery(va, info) || info.RegionSize < 4u) {
            return false;
        }
        if (demandReserve) {
            if (info.State != MEM_RESERVE || (info.AllocationProtect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
                return false;
            }
            if (info.AllocationProtect == 0u) {
                outWritable = true;
                return true;
            }
            outWritable = uma_root_detail::IsWritableUmaProtect(info.AllocationProtect);
            return (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV)
                ? outWritable
                : uma_root_detail::IsReadableUmaProtect(info.AllocationProtect);
        }
        if (info.State != MEM_COMMIT) return false;
        outWritable = uma_root_detail::IsWritableUmaProtect(info.Protect);
        if (!outWritable &&
            (info.Type == MEM_MAPPED || info.Type == MEM_PRIVATE) &&
            uma_root_detail::IsReadableUmaProtect(info.Protect) &&
            uma_root_detail::IsWritableUmaProtect(info.AllocationProtect) &&
            pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().QueryPageState(va & ~65535ull).armed != 0u) {
            // Page is logically writable and only transiently PAGE_READONLY under RO-guard.
            outWritable = true;
        }
        return (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV)
            ? outWritable
            : uma_root_detail::IsReadableUmaProtect(info.Protect);
    };
    auto tryAcceptXmemConfirmed = [&](UINT64 queryVa) noexcept -> bool {
        UINT64 fastCpuVa = queryVa;
        if (pc_compat::mapped_identity::QueryUmaRange(queryVa, 4u, &fastCpuVa) != MEM_COMMIT) return false;
        const UINT64 candidateVa = fastCpuVa ? fastCpuVa : queryVa;
        if (candidateVa < kMinValidVa || (candidateVa & alignMask) != 0ull || candidateVa > kMaxPtrVa - 4ull) {
            return false;
        }
        if (querySpan(candidateVa, false, mbi, isWritableMapping)) {
            cpuVa = candidateVa;
            isDemandReserve = false;
            return true;
        }
        if (querySpan(candidateVa, true, mbi, isWritableMapping)) {
            cpuVa = candidateVa;
            isDemandReserve = true;
            return true;
        }
        return false;
    };

    if (!querySpan(cpuVa, false, mbi, isWritableMapping) && !tryAcceptXmemConfirmed(titleVa)) {
        const UINT64 aliasedVa = pc_compat::TranslateScarlettUmaAlias(titleVa);
        if (aliasedVa >= kMinValidVa && aliasedVa != titleVa && (aliasedVa & alignMask) == 0ull &&
            aliasedVa <= kMaxPtrVa - 4ull) {
            if (querySpan(aliasedVa, false, mbi, isWritableMapping)) {
                cpuVa = aliasedVa;
                isDemandReserve = false;
            } else if (!tryAcceptXmemConfirmed(aliasedVa)) {
                if (!isBoundsRecovery || !querySpan(aliasedVa, true, mbi, isWritableMapping)) return false;
                cpuVa = aliasedVa;
                isDemandReserve = true;
            }
        } else if (isBoundsRecovery && querySpan(titleVa, true, mbi, isWritableMapping)) {
            cpuVa = titleVa;
            isDemandReserve = true;
        } else {
            return false;
        }
    }

    if (cpuVa != titleVa) {
        std::shared_ptr<PoolEntryData> hitEntry;
        if (TryLookupByCpuVaShared(
                device, cpuVa, needWritable, effectiveMinBytes, currentEpoch, hitEntry, srvMinLookahead) &&
            FinalizeExistingEntryHit(
                registryKey, registryEpoch, device, titleVa, cpuVa,
                paramType, currentEpoch, hitEntry, out, /*publishAlias=*/true)) {
            return true;
        }
    }

    const UINT64 regionBegin = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
    const UINT64 regionSize = static_cast<UINT64>(mbi.RegionSize);
    if (regionSize == 0ull || regionSize > kMaxPtrVa - regionBegin) return false;
    const UINT64 regionEnd = regionBegin + regionSize;
    if (cpuVa < regionBegin || cpuVa + 4ull > regionEnd) return false;

    if (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV && !isDemandReserve && (cpuVa & 255ull) == 0ull) {
        UINT64 cbvRegionEnd = regionEnd;
        if (cbvRegionEnd - cpuVa < kMaxCbvBytes) {
            const UINT64 cbvTargetEnd =
                (cpuVa <= kMaxPtrVa - kMaxCbvBytes) ? (cpuVa + kMaxCbvBytes) : kMaxPtrVa;
            UINT64 probeCpu = 0ull;
            if (mbi.Type == MEM_MAPPED &&
                pc_compat::mapped_identity::QueryUmaRange(
                    cbvRegionEnd, static_cast<SIZE_T>(cbvTargetEnd - cbvRegionEnd), &probeCpu) == MEM_COMMIT &&
                probeCpu == cbvRegionEnd) {
                cbvRegionEnd = cbvTargetEnd;
            } else {
                MEMORY_BASIC_INFORMATION nextMbi{};
                if (doVirtualQuery(cbvRegionEnd, nextMbi) &&
                    nextMbi.State == MEM_COMMIT &&
                    nextMbi.RegionSize > 0u &&
                    nextMbi.RegionSize <= kMaxPtrVa - cbvRegionEnd &&
                    static_cast<UINT64>(reinterpret_cast<uintptr_t>(nextMbi.BaseAddress)) == cbvRegionEnd &&
                    uma_root_detail::IsReadableUmaProtect(nextMbi.Protect)) {
                    const bool compat = (mbi.Type == MEM_MAPPED)
                        ? (nextMbi.Type == MEM_MAPPED)
                        : (mbi.AllocationBase != nullptr &&
                           nextMbi.AllocationBase == mbi.AllocationBase &&
                           nextMbi.Type == mbi.Type);
                    if (compat) {
                        cbvRegionEnd = (std::min)(
                            cbvRegionEnd + static_cast<UINT64>(nextMbi.RegionSize),
                            cbvTargetEnd);
                    }
                }
            }
        }
        const UINT64 titleOffset = cpuVa - regionBegin;
        const UINT64 spanTitleBase = (titleVa >= titleOffset) ? (titleVa - titleOffset) : titleVa;
        const UINT64 spanCpuBase = (titleVa >= titleOffset) ? regionBegin : cpuVa;
        const UINT64 spanSize = (titleVa >= titleOffset) ? (cbvRegionEnd - regionBegin) : (cbvRegionEnd - cpuVa);
        const UINT64 cbvBytes = (std::min)(cbvRegionEnd - cpuVa, kMaxCbvBytes);
        if (ResolveCpuCbvFromUploadRing(device, currentEpoch, cpuVa, cbvBytes, out)) {
            RecordCbvSpanCache(device, currentEpoch, spanTitleBase, spanCpuBase, spanSize);
            return true;
        }
        if (cbvRegionEnd > regionEnd) {
            const UINT64 origSpanSize = (titleVa >= titleOffset) ? regionSize : (regionEnd - cpuVa);
            const UINT64 origCbvBytes = (std::min)(regionEnd - cpuVa, kMaxCbvBytes);
            if (ResolveCpuCbvFromUploadRing(device, currentEpoch, cpuVa, origCbvBytes, out)) {
                RecordCbvSpanCache(device, currentEpoch, spanTitleBase, spanCpuBase, origSpanSize);
                return true;
            }
        }
    }

    std::unique_lock<std::mutex> creationLock(
        creationLocks_[(cpuVa / tileBytes_) % creationLocks_.size()]);
    {
        std::shared_ptr<PoolEntryData> sharedEntry;
        UINT64 resolvedCpuVa = titleVa;
        if (TryFastLookupSharedEntry(
                device, titleVa, needWritable, effectiveMinBytes, alignMask, currentEpoch,
                sharedEntry, resolvedCpuVa, srvMinLookahead)) {
            creationLock.unlock();
            if (FinalizeExistingEntryHit(
                    registryKey, registryEpoch, device, titleVa, resolvedCpuVa,
                    paramType, currentEpoch, sharedEntry, out, /*publishAlias=*/false)) {
                return true;
            }
        } else if (cpuVa != titleVa &&
                   TryLookupByCpuVaShared(
                       device, cpuVa, needWritable, effectiveMinBytes, currentEpoch, sharedEntry, srvMinLookahead)) {
            creationLock.unlock();
            if (FinalizeExistingEntryHit(
                    registryKey, registryEpoch, device, titleVa, cpuVa,
                    paramType, currentEpoch, sharedEntry, out, /*publishAlias=*/true)) {
                return true;
            }
        }
    }

    const UINT64 alignedReq = (effectiveMinBytes + (kMinTileBytes - 1ull)) & ~(kMinTileBytes - 1ull);
    const UINT64 srvExtraTail = (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV)
        ? ComputeSrvTileExtraTailBytes()
        : 0ull;
    const UINT64 desiredAhead = (std::max)(
        (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) ? ComputeSrvMinLookaheadBytes() : kMinTileBytes,
        alignedReq);
    const UINT64 tileMask = tileBytes_ - 1ull;
    UINT64 tileBase = cpuVa & ~tileMask;
    UINT64 tileSpan = (std::max)(tileBytes_ + srvExtraTail, alignedReq);
    // Geometric speculative expansion in 1 MiB runtime mode (2 -> 4 -> 8 MiB instead of
    // 6 linear +1 MiB steps that pin 35 MiB of intermediate keepAlive buffers in VRAM).
    if (isSpeculativeSrv &&
        tileBytes_ == (1ull * 1024ull * 1024ull) &&
        maxPoolBytes_ >= (64ull * 1024ull * 1024ull)) {
        std::shared_lock<std::shared_mutex> peekLock(mutex_);
        auto peekNext = entries_.upper_bound(cpuVa);
        if (peekNext != entries_.begin()) {
            const auto& prev = *std::prev(peekNext)->second;
            if (cpuVa >= prev.cpuBase && cpuVa <= prev.cpuBase + prev.sizeBytes &&
                prev.gpuWrittenMinOffset.load(std::memory_order_acquire) == UINT64_MAX &&
                prev.sizeBytes >= tileSpan) {
                const UINT64 maxSpecMerge = ComputeMaxSpeculativeSrvMergeBytes();
                const UINT64 doubled = (std::min)(maxSpecMerge, prev.sizeBytes * 2ull);
                if (doubled > prev.sizeBytes) {
                    tileBase = prev.cpuBase;
                    tileSpan = (std::max)(doubled, alignedReq);
                }
            }
        }
    }
    UINT64 tileEnd = (tileBase <= kMaxPtrVa - tileSpan) ? (tileBase + tileSpan) : kMaxPtrVa;
    if (tileEnd <= cpuVa || (tileEnd - cpuVa) < desiredAhead) {
        if (isSpeculativeSrv &&
            tileBytes_ == (1ull * 1024ull * 1024ull) &&
            maxPoolBytes_ >= (64ull * 1024ull * 1024ull) &&
            tileSpan >= desiredAhead + (256ull * 1024ull)) {
            constexpr UINT64 kSrvBackwardSlack = 192ull * 1024ull;
            const UINT64 shiftedBase = (cpuVa >= kSrvBackwardSlack)
                ? ((cpuVa - kSrvBackwardSlack) & ~(kMinTileBytes - 1ull))
                : 0ull;
            tileBase = (std::max)(tileBase, shiftedBase);
        } else {
            tileBase = cpuVa & ~(kMinTileBytes - 1ull);
        }
        tileEnd = (tileBase <= kMaxPtrVa - tileSpan) ? (tileBase + tileSpan) : kMaxPtrVa;
    }

    struct CommittedSpan {
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
    };
    std::array<CommittedSpan, kMaxCoalesceSubRegions + 1u> committedSpans{};
    UINT committedSpanCount = 0u;
    auto mergeCommittedSpan = [&](UINT64 addBegin, UINT64 addEnd) noexcept {
        if (addEnd <= addBegin) {
            return;
        }
        // Fast path: extends or touches the tail span (normal monotonic forward walk).
        if (committedSpanCount > 0u) {
            auto& tail = committedSpans[committedSpanCount - 1u];
            if (addBegin >= tail.begin && addBegin <= tail.end) {
                if (addEnd > tail.end) {
                    tail.end = addEnd;
                }
                return;
            }
        }
        UINT insertPos = 0u;
        while (insertPos < committedSpanCount && committedSpans[insertPos].end < addBegin) {
            ++insertPos;
        }
        UINT mergeEnd = insertPos;
        UINT64 mergedBegin = addBegin;
        UINT64 mergedEnd = addEnd;
        while (mergeEnd < committedSpanCount && committedSpans[mergeEnd].begin <= mergedEnd) {
            if (committedSpans[mergeEnd].begin < mergedBegin) {
                mergedBegin = committedSpans[mergeEnd].begin;
            }
            if (committedSpans[mergeEnd].end > mergedEnd) {
                mergedEnd = committedSpans[mergeEnd].end;
            }
            ++mergeEnd;
        }
        if (mergeEnd > insertPos) {
            committedSpans[insertPos] = CommittedSpan{mergedBegin, mergedEnd};
            const UINT removed = mergeEnd - insertPos - 1u;
            if (removed > 0u) {
                for (UINT i = insertPos + 1u; i + removed < committedSpanCount; ++i) {
                    committedSpans[i] = committedSpans[i + removed];
                }
                committedSpanCount -= removed;
            }
            return;
        }
        if (committedSpanCount < committedSpans.size()) {
            for (UINT i = committedSpanCount; i > insertPos; --i) {
                committedSpans[i] = committedSpans[i - 1u];
            }
            committedSpans[insertPos] = CommittedSpan{mergedBegin, mergedEnd};
            ++committedSpanCount;
        }
    };

    UINT64 effectiveRegionBegin = regionBegin;
    UINT64 effectiveRegionEnd = regionEnd;
    if (!isDemandReserve) {
        mergeCommittedSpan(regionBegin, regionEnd);
    }
    const UINT64 requiredEnd = cpuVa + effectiveMinBytes;
    const bool shouldWalkContiguous = isBoundsRecovery ||
        paramType == D3D12_ROOT_PARAMETER_TYPE_SRV;
    // Walk backward across contiguous committed 64 KiB MEM_MAPPED views / RO-guard
    // protection splits up to tileBase so mid-tile or descending root-SRV accesses
    // map one full tile instead of creating fragmented <1 MiB buffers and triggering
    // cascading in-flight coalesceOverlaps retirements.
    if (shouldWalkContiguous && !isDemandReserve && regionBegin > tileBase) {
        const UINT64 walkBackTarget = (std::max)(tileBase, kMinValidVa);
        if (regionBegin > walkBackTarget) {
            bool backXmemHandled = false;
            if (mbi.Type == MEM_MAPPED) {
                const UINT64 prefixBytes = regionBegin - walkBackTarget;
                UINT64 probeCpu = 0ull;
                const DWORD xmemState = pc_compat::mapped_identity::QueryUmaRange(
                    walkBackTarget, static_cast<SIZE_T>(prefixBytes), &probeCpu);
                if (xmemState == MEM_COMMIT && probeCpu == walkBackTarget) {
                    mergeCommittedSpan(walkBackTarget, regionBegin);
                    effectiveRegionBegin = walkBackTarget;
                    backXmemHandled = true;
                } else if (xmemState == MEM_RESERVE) {
                    // Inside an XMem placeholder pool with an unmapped page before regionBegin:
                    // first walk back across any 4 KiB RO-guard protection split down to a
                    // 64 KiB boundary, then binary-search the contiguous mapped 64 KiB suffix.
                    constexpr UINT64 kPage64k = 65536ull;
                    UINT64 searchEnd = regionBegin;
                    bool alignOk = true;
                    if ((searchEnd & (kPage64k - 1ull)) != 0ull) {
                        const UINT64 alignedDown = (std::max)(searchEnd & ~(kPage64k - 1ull), walkBackTarget);
                        UINT64 subCpu = 0ull;
                        if (searchEnd > alignedDown &&
                            pc_compat::mapped_identity::QueryUmaRange(
                                alignedDown, static_cast<SIZE_T>(searchEnd - alignedDown), &subCpu) == MEM_COMMIT &&
                            subCpu == alignedDown) {
                            effectiveRegionBegin = alignedDown;
                            mergeCommittedSpan(alignedDown, searchEnd);
                            searchEnd = alignedDown;
                        } else {
                            alignOk = false;
                        }
                    }
                    if (alignOk && searchEnd > walkBackTarget && (searchEnd & (kPage64k - 1ull)) == 0ull) {
                        const UINT64 alignedPrefix = searchEnd - walkBackTarget;
                        UINT64 loChunks = 0ull;
                        UINT64 hiChunks = (alignedPrefix + (kPage64k - 1ull)) / kPage64k;
                        while (loChunks + 1ull < hiChunks) {
                            const UINT64 midChunks = loChunks + ((hiChunks - loChunks) >> 1u);
                            const UINT64 testLen = (std::min)(midChunks * kPage64k, alignedPrefix);
                            const UINT64 testStart = searchEnd - testLen;
                            UINT64 testCpu = 0ull;
                            if (pc_compat::mapped_identity::QueryUmaRange(
                                    testStart, static_cast<SIZE_T>(testLen), &testCpu) == MEM_COMMIT &&
                                testCpu == testStart) {
                                loChunks = midChunks;
                            } else {
                                hiChunks = midChunks;
                            }
                        }
                        if (loChunks > 0ull) {
                            const UINT64 mappedLen = (std::min)(loChunks * kPage64k, alignedPrefix);
                            effectiveRegionBegin = searchEnd - mappedLen;
                            mergeCommittedSpan(effectiveRegionBegin, searchEnd);
                        }
                    }
                    if (alignOk) {
                        backXmemHandled = true;
                    }
                }
            }
            if (!backXmemHandled && (mbi.Type == MEM_MAPPED || mbi.AllocationBase != nullptr)) {
                UINT64 backAddr = effectiveRegionBegin;
                for (UINT step = 0u; step < 256u && backAddr > walkBackTarget; ++step) {
                    MEMORY_BASIC_INFORMATION prevMbi{};
                    if (!doVirtualQuery(backAddr - 1ull, prevMbi) ||
                        prevMbi.State != MEM_COMMIT ||
                        prevMbi.RegionSize == 0u) {
                        break;
                    }
                    const bool mappingCompatible = (mbi.Type == MEM_MAPPED)
                        ? (prevMbi.Type == MEM_MAPPED)
                        : (mbi.AllocationBase != nullptr &&
                           prevMbi.AllocationBase == mbi.AllocationBase &&
                           prevMbi.Type == mbi.Type);
                    if (!mappingCompatible) {
                        break;
                    }
                    const UINT64 prevBegin = static_cast<UINT64>(reinterpret_cast<uintptr_t>(prevMbi.BaseAddress));
                    if (prevMbi.RegionSize > kMaxPtrVa - prevBegin) {
                        break;
                    }
                    const UINT64 prevEnd = prevBegin + static_cast<UINT64>(prevMbi.RegionSize);
                    // VirtualQuery(backAddr - 1) returns BaseAddress aligned down to the queried
                    // 4 KiB page and RegionSize extending forward to the end of the uniform-attribute
                    // span, so prevEnd is >= backAddr when walking backward across a multi-page span.
                    if (prevEnd < backAddr || prevBegin >= backAddr) {
                        break;
                    }
                    const bool prevProtWritable = uma_root_detail::IsWritableUmaProtect(prevMbi.Protect);
                    bool prevWritable = prevProtWritable;
                    if (!prevWritable &&
                        (prevMbi.Type == MEM_MAPPED || prevMbi.Type == MEM_PRIVATE) &&
                        uma_root_detail::IsReadableUmaProtect(prevMbi.Protect) &&
                        uma_root_detail::IsWritableUmaProtect(prevMbi.AllocationProtect) &&
                        pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().QueryPageState(
                            (backAddr - 1ull) & ~65535ull).armed != 0u) {
                        prevWritable = true;
                    }
                    const bool prevOk = needWritable
                        ? prevWritable
                        : uma_root_detail::IsReadableUmaProtect(prevMbi.Protect);
                    if (!prevOk) {
                        break;
                    }
                    if (prevWritable) {
                        isWritableMapping = true;
                    }
                    UINT64 addBegin = (std::max)(prevBegin, walkBackTarget);
                    // Fast jump to prevMbi.AllocationBase when the entire prefix [jumpAddr, backAddr)
                    // shares identical MEM_COMMIT/Type/Protect attributes (avoids 4 KiB stepping).
                    if (prevMbi.AllocationBase != nullptr && (!needWritable || prevProtWritable)) {
                        const UINT64 allocBegin = static_cast<UINT64>(
                            reinterpret_cast<uintptr_t>(prevMbi.AllocationBase));
                        const UINT64 jumpAddr = (std::max)(allocBegin, walkBackTarget);
                        if (jumpAddr < addBegin) {
                            MEMORY_BASIC_INFORMATION jumpMbi{};
                            if (doVirtualQuery(jumpAddr, jumpMbi) &&
                                jumpMbi.State == MEM_COMMIT &&
                                jumpMbi.Type == prevMbi.Type &&
                                jumpMbi.Protect == prevMbi.Protect &&
                                jumpMbi.AllocationBase == prevMbi.AllocationBase &&
                                jumpMbi.RegionSize > 0u &&
                                jumpMbi.RegionSize <= kMaxPtrVa - jumpAddr &&
                                static_cast<UINT64>(reinterpret_cast<uintptr_t>(jumpMbi.BaseAddress)) == jumpAddr &&
                                jumpAddr + static_cast<UINT64>(jumpMbi.RegionSize) >= backAddr) {
                                addBegin = jumpAddr;
                            }
                        }
                    }
                    mergeCommittedSpan(addBegin, backAddr);
                    effectiveRegionBegin = addBegin;
                    backAddr = addBegin;
                }
            }
        }
    }
    const UINT64 walkTargetEnd = shouldWalkContiguous
        ? (std::max)(requiredEnd, tileEnd)
        : requiredEnd;
    bool walkReachedTarget = (effectiveRegionEnd >= walkTargetEnd);

    // Walk contiguous committed sub-regions (including scatter-mapped 64 KiB
    // MapViewOfFile3/MapViewOfFileEx views with distinct AllocationBases and
    // PAGE_READONLY/PAGE_READWRITE RO-guard protection splits) so unsized root
    // SRVs/UAVs and bounds recoveries never truncate at 64 KiB view boundaries.
    if (shouldWalkContiguous && effectiveRegionEnd < walkTargetEnd) {
        UINT64 walkAddr = effectiveRegionEnd;
        bool xmemHandled = false;
        if (!isDemandReserve && mbi.Type == MEM_MAPPED) {
            const UINT64 remBytes = walkTargetEnd - walkAddr;
            UINT64 probeCpu = 0ull;
            const DWORD xmemState = pc_compat::mapped_identity::QueryUmaRange(
                walkAddr, static_cast<SIZE_T>(remBytes), &probeCpu);
            if (xmemState == MEM_COMMIT && probeCpu == walkAddr) {
                mergeCommittedSpan(walkAddr, walkTargetEnd);
                effectiveRegionEnd = walkTargetEnd;
                walkAddr = walkTargetEnd;
                xmemHandled = true;
            } else if (xmemState == MEM_RESERVE) {
                // Inside an XMem placeholder pool with an unmapped page before walkTargetEnd:
                // first advance across any 4 KiB RO-guard protection split to the next 64 KiB
                // boundary, then binary-search the exact contiguous mapped 64 KiB prefix.
                constexpr UINT64 kPage64k = 65536ull;
                bool alignOk = true;
                if ((walkAddr & (kPage64k - 1ull)) != 0ull) {
                    const UINT64 remToAlign = kPage64k - (walkAddr & (kPage64k - 1ull));
                    const UINT64 alignedUp = ((walkTargetEnd - walkAddr) >= remToAlign)
                        ? (walkAddr + remToAlign)
                        : walkTargetEnd;
                    UINT64 subCpu = 0ull;
                    if (alignedUp > walkAddr &&
                        pc_compat::mapped_identity::QueryUmaRange(
                            walkAddr, static_cast<SIZE_T>(alignedUp - walkAddr), &subCpu) == MEM_COMMIT &&
                        subCpu == walkAddr) {
                        mergeCommittedSpan(walkAddr, alignedUp);
                        effectiveRegionEnd = alignedUp;
                        walkAddr = alignedUp;
                    } else {
                        alignOk = false;
                    }
                }
                if (alignOk && walkAddr < walkTargetEnd) {
                    const UINT64 alignedRem = walkTargetEnd - walkAddr;
                    UINT64 loChunks = 0ull;
                    UINT64 hiChunks = (alignedRem + (kPage64k - 1ull)) / kPage64k;
                    while (loChunks + 1ull < hiChunks) {
                        const UINT64 midChunks = loChunks + ((hiChunks - loChunks) >> 1u);
                        const UINT64 testLen = (std::min)(midChunks * kPage64k, alignedRem);
                        UINT64 testCpu = 0ull;
                        if (pc_compat::mapped_identity::QueryUmaRange(
                                walkAddr, static_cast<SIZE_T>(testLen), &testCpu) == MEM_COMMIT &&
                            testCpu == walkAddr) {
                            loChunks = midChunks;
                        } else {
                            hiChunks = midChunks;
                        }
                    }
                    if (loChunks > 0ull) {
                        const UINT64 mappedLen = (std::min)(loChunks * kPage64k, alignedRem);
                        mergeCommittedSpan(walkAddr, walkAddr + mappedLen);
                        effectiveRegionEnd = walkAddr + mappedLen;
                        walkAddr = effectiveRegionEnd;
                    }
                }
                if (alignOk && !isBoundsRecovery) {
                    xmemHandled = true;
                }
            }
        }
        if (!xmemHandled && walkAddr < walkTargetEnd) {
            const UINT maxWalkSteps = isBoundsRecovery ? 1024u : 256u;
            for (UINT sub = 0u; sub < maxWalkSteps && walkAddr < walkTargetEnd; ++sub) {
                MEMORY_BASIC_INFORMATION nextMbi{};
                if (!doVirtualQuery(walkAddr, nextMbi) ||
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
                    const bool mappingCompatible = (mbi.Type == MEM_MAPPED)
                        ? (nextMbi.Type == MEM_MAPPED)
                        : (mbi.AllocationBase != nullptr &&
                           nextMbi.AllocationBase == mbi.AllocationBase &&
                           nextMbi.Type == mbi.Type);
                    if (!mappingCompatible) {
                        break;
                    }
                    bool nextWritable = uma_root_detail::IsWritableUmaProtect(nextMbi.Protect);
                    if (!nextWritable &&
                        (nextMbi.Type == MEM_MAPPED || nextMbi.Type == MEM_PRIVATE) &&
                        uma_root_detail::IsReadableUmaProtect(nextMbi.Protect) &&
                        uma_root_detail::IsWritableUmaProtect(nextMbi.AllocationProtect) &&
                        pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().QueryPageState(
                            nextBegin & ~65535ull).armed != 0u) {
                        nextWritable = true;
                    }
                    const bool nextOk = needWritable
                        ? nextWritable
                        : uma_root_detail::IsReadableUmaProtect(nextMbi.Protect);
                    if (!nextOk) {
                        break;
                    }
                    if (nextWritable) {
                        isWritableMapping = true;
                    }
                    mergeCommittedSpan(nextBegin, nextEnd);
                    effectiveRegionEnd = nextEnd;
                    walkAddr = nextEnd;
                } else if (isBoundsRecovery && nextMbi.State == MEM_RESERVE) {
                    if (mbi.AllocationBase == nullptr ||
                        nextMbi.AllocationBase != mbi.AllocationBase ||
                        (nextMbi.AllocationProtect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
                        break;
                    }
                    const bool nextProtOk = (nextMbi.AllocationProtect == 0u) ||
                        (needWritable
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
        walkReachedTarget = (walkAddr >= walkTargetEnd);
    }

    UINT64 chunkBegin = (needWritable && !isBoundsRecovery)
        ? (std::max)(effectiveRegionBegin, cpuVa & ~15ull)
        : (std::max)(tileBase, effectiveRegionBegin);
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
    bool blockedByGpuWrittenNeighbor = false;
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        if (ownerDevice_ != nullptr && ownerDevice_ != device) {
            RetireAllEntriesLocked();
            PublishRuntimeOccupancyLocked();
            aliasRanges_.clear();
            epoch_.fetch_add(1ull, std::memory_order_acq_rel);
        }
        ownerDevice_ = device;

        const UINT64 maxSpecMergeBytes = ComputeMaxSpeculativeSrvMergeBytes();
        std::shared_ptr<PoolEntryData> coveringPrevEntry;
        UINT64 coveringPrevEnd = 0ull;

        auto nextIt = entries_.upper_bound(cpuVa);
        if (nextIt != entries_.begin()) {
            auto prevIt = std::prev(nextIt);
            const auto& prevEntry = *prevIt->second;
            const UINT64 prevBegin = prevEntry.cpuBase;
            const UINT64 prevEnd = prevBegin + prevEntry.sizeBytes;
            if (cpuVa >= prevBegin && cpuVa <= prevEnd && (prevEnd - cpuVa) >= effectiveMinBytes) {
                const bool uavNeedsSplitOfSrv = needWritable &&
                    prevEntry.gpuWrittenMinOffset.load(std::memory_order_acquire) == UINT64_MAX;
                if (!uavNeedsSplitOfSrv) {
                    const bool wantSpecExpand = isSpeculativeSrv &&
                        NeedsSpeculativeSrvExpand(prevEntry, prevEnd - cpuVa, srvMinLookahead);
                    if (!wantSpecExpand || chunkEnd <= prevEnd) {
                        if (wantSpecExpand && chunkEnd <= prevEnd) {
                            prevIt->second->truncatedAtTileEnd.store(false, std::memory_order_release);
                        }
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
                    coveringPrevEntry = prevIt->second;
                    coveringPrevEnd = prevEnd;
                    coalesceOverlaps = true;
                } else {
                    // Prevent a UAV splitting a backward-walked pure-SRV entry from swallowing
                    // the known SRV sub-address above cpuVa (prevents translated-root-view-alias).
                    const UINT64 srvSplitVa = prevEntry.firstSrvCpuVa & ~3ull;
                    if (srvSplitVa > cpuVa && srvSplitVa < chunkEnd &&
                        (srvSplitVa - cpuVa) >= effectiveMinBytes) {
                        chunkEnd = srvSplitVa;
                    }
                }
            } else if (!coalesceOverlaps && prevEnd > chunkBegin) {
                if (prevEnd <= cpuVa) {
                    chunkBegin = prevEnd;
                } else {
                    coalesceOverlaps = true;
                }
            }
        }
        if (!coalesceOverlaps && nextIt != entries_.end() && nextIt->second->cpuBase < chunkEnd) {
            const UINT64 clampedAhead = (nextIt->second->cpuBase > cpuVa)
                ? (nextIt->second->cpuBase - cpuVa)
                : 0ull;
            const bool skipInFlightNextMerge =
                (tileBytes_ == (1ull * 1024ull * 1024ull)) &&
                (maxPoolBytes_ >= (64ull * 1024ull * 1024ull)) &&
                (clampedAhead >= (768ull * 1024ull)) &&
                nextIt->second->resource &&
                !pc_compat::pool_core::IsComExclusivelyOwned(nextIt->second->resource.Get());
            if (isSpeculativeSrv &&
                !skipInFlightNextMerge &&
                clampedAhead < srvMinLookahead &&
                nextIt->second->gpuWrittenMinOffset.load(std::memory_order_acquire) == UINT64_MAX) {
                const UINT64 nextEnd = nextIt->second->cpuBase + nextIt->second->sizeBytes;
                const UINT64 candidateEnd = (std::max)(chunkEnd, nextEnd);
                if (candidateEnd > chunkBegin && (candidateEnd - chunkBegin) <= maxSpecMergeBytes) {
                    coalesceOverlaps = true;
                }
            }
            if (!coalesceOverlaps) {
                if (nextIt->second->gpuWrittenMinOffset.load(std::memory_order_acquire) != UINT64_MAX) {
                    blockedByGpuWrittenNeighbor = true;
                }
                chunkEnd = nextIt->second->cpuBase;
            }
        }
        if (coalesceOverlaps) {
            const UINT64 maxMergedBytes = isBoundsRecovery
                ? (std::min)(maxPoolBytes_ / 2ull, kMaxBoundsExpandBytes)
                : maxSpecMergeBytes;
            UINT64 mergedBegin = chunkBegin;
            UINT64 mergedEnd = chunkEnd;
            bool specMergeSafe = true;
            auto scanStartIt = entries_.upper_bound(chunkBegin);
            if (scanStartIt != entries_.begin()) {
                --scanStartIt;
            }
            for (auto it = scanStartIt; it != entries_.end(); ++it) {
                const UINT64 eBegin = it->second->cpuBase;
                const UINT64 eEnd = eBegin + it->second->sizeBytes;
                if (eBegin >= mergedEnd) {
                    break;
                }
                if (eEnd > mergedBegin) {
                    if (!isBoundsRecovery) {
                        if (it->second->gpuWrittenMinOffset.load(std::memory_order_acquire) != UINT64_MAX) {
                            specMergeSafe = false;
                            blockedByGpuWrittenNeighbor = true;
                            break;
                        }
                        const UINT64 nextB = (std::min)(mergedBegin, eBegin);
                        const UINT64 nextE = (std::max)(mergedEnd, eEnd);
                        if (nextE - nextB > maxMergedBytes) {
                            specMergeSafe = false;
                            break;
                        }
                        mergedBegin = nextB;
                        mergedEnd = nextE;
                    } else {
                        if (eBegin < mergedBegin && (mergedEnd - eBegin) <= maxMergedBytes) {
                            mergedBegin = eBegin;
                        }
                        if (eEnd > mergedEnd && (eEnd - mergedBegin) <= maxMergedBytes) {
                            mergedEnd = eEnd;
                        }
                    }
                }
            }
            if (!isBoundsRecovery && !specMergeSafe) {
                coalesceOverlaps = false;
                if (coveringPrevEntry) {
                    coveringPrevEntry->truncatedAtTileEnd.store(false, std::memory_order_release);
                    const UINT64 ep = epoch_.load(std::memory_order_acquire);
                    lock.unlock();
                    creationLock.unlock();
                    return FinalizeExistingEntryHit(
                        registryKey, registryEpoch, device, titleVa, cpuVa,
                        paramType, ep, coveringPrevEntry, out, /*publishAlias=*/true);
                }
                if (nextIt != entries_.begin()) {
                    const UINT64 prevEnd = std::prev(nextIt)->second->cpuBase + std::prev(nextIt)->second->sizeBytes;
                    if (prevEnd > chunkBegin && prevEnd <= cpuVa) {
                        chunkBegin = prevEnd;
                    }
                }
                if (nextIt != entries_.end() && nextIt->second->cpuBase < chunkEnd) {
                    chunkEnd = nextIt->second->cpuBase;
                }
            } else {
                chunkBegin = mergedBegin;
                chunkEnd = mergedEnd;
                auto mergeIt = entries_.upper_bound(chunkBegin);
                if (mergeIt != entries_.begin()) {
                    --mergeIt;
                }
                for (; mergeIt != entries_.end(); ++mergeIt) {
                    const auto& victim = *mergeIt->second;
                    const UINT64 eBegin = victim.cpuBase;
                    const UINT64 eEnd = eBegin + victim.sizeBytes;
                    if (eBegin >= chunkEnd) {
                        break;
                    }
                    if (eEnd > chunkBegin) {
                        if (victim.writable) {
                            isWritableMapping = true;
                        }
                        for (UINT si = 0u; si < victim.committedSpanCount; ++si) {
                            const UINT64 vSubBegin = eBegin + victim.committedSpans[si].offset;
                            const UINT64 vSubEnd = vSubBegin + victim.committedSpans[si].bytes;
                            mergeCommittedSpan(vSubBegin, vSubEnd);
                        }
                    }
                }
                if (coveringPrevEntry && chunkEnd <= coveringPrevEnd) {
                    coveringPrevEntry->truncatedAtTileEnd.store(false, std::memory_order_release);
                    const UINT64 ep = epoch_.load(std::memory_order_acquire);
                    lock.unlock();
                    creationLock.unlock();
                    return FinalizeExistingEntryHit(
                        registryKey, registryEpoch, device, titleVa, cpuVa,
                        paramType, ep, coveringPrevEntry, out, /*publishAlias=*/true);
                }
            }
        }
    }

    bool entryTruncatedAtTileEnd =
        !blockedByGpuWrittenNeighbor &&
        ((walkReachedTarget && chunkEnd >= walkTargetEnd) || (chunkEnd < effectiveRegionEnd));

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

    // Probe and scan readable UMA bytes BEFORE creating the GPU buffer so speculative
    // lookahead across XMem placeholder pools clamps cleanly at uncommitted SEC_RESERVE
    // or PAGE_NOACCESS pages instead of failing resolution.
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = 0ull;
    std::array<UploadSlice, kMaxCoalesceSubRegions + 1u> uploads{};
    size_t uploadCount = 0u;
    std::array<CommittedSubSpan, kMaxCoalesceSubRegions + 1u> entryCommittedSpans{};
    UINT entryCommittedSpanCount = 0u;
    bool uploadedInitial = false;

    for (int uploadAttempt = 0; uploadAttempt < 2; ++uploadAttempt) {
        std::array<CommittedSpan, kMaxCoalesceSubRegions + 1u> validSpans{};
        UINT validSpanCount = 0u;
        struct AbsUploadSlice {
            UINT64 begin = 0ull;
            UINT64 end = 0ull;
        };
        std::array<AbsUploadSlice, kMaxCoalesceSubRegions + 1u> absUploads{};
        size_t absUploadCount = 0u;

        bool clampedAtUnreadableTail = false;
        for (UINT si = 0u; si < committedSpanCount && !clampedAtUnreadableTail; ++si) {
            const UINT64 subBegin = (std::max)(committedSpans[si].begin, chunkBegin);
            const UINT64 subEnd = (std::min)(committedSpans[si].end, chunkEnd);
            if (subEnd <= subBegin) {
                continue;
            }
            SIZE_T firstNonZero = 0u;
            SIZE_T lastNonZeroEnd = 0u;
            if (uma_root_detail::ScanNonZeroUmaSpanGuarded(
                    reinterpret_cast<const unsigned char*>(static_cast<uintptr_t>(subBegin)),
                    static_cast<SIZE_T>(subEnd - subBegin),
                    firstNonZero,
                    lastNonZeroEnd)) {
                if (validSpanCount < validSpans.size()) {
                    validSpans[validSpanCount++] = CommittedSpan{subBegin, subEnd};
                }
                if (lastNonZeroEnd > firstNonZero && absUploadCount < absUploads.size()) {
                    absUploads[absUploadCount++] = AbsUploadSlice{
                        subBegin + static_cast<UINT64>(firstNonZero),
                        subBegin + static_cast<UINT64>(lastNonZeroEnd)};
                }
                continue;
            }

            constexpr UINT64 kStep64k = 65536ull;
            constexpr UINT64 kStep4k = 4096ull;
            UINT64 spanReadBegin = subBegin;
            UINT64 spanReadEnd = subBegin;
            UINT64 spanNzBegin = UINT64_MAX;
            UINT64 spanNzEnd = 0ull;

            auto recordReadableChunk = [&](UINT64 cBegin, UINT64 cEnd,
                                           SIZE_T nzFirst, SIZE_T nzLastEnd) noexcept {
                if (spanReadEnd == spanReadBegin) {
                    spanReadBegin = cBegin;
                    spanReadEnd = cEnd;
                } else if (cBegin == spanReadEnd) {
                    spanReadEnd = cEnd;
                } else {
                    if (validSpanCount < validSpans.size()) {
                        validSpans[validSpanCount++] = CommittedSpan{spanReadBegin, spanReadEnd};
                    }
                    if (spanNzEnd > spanNzBegin && absUploadCount < absUploads.size()) {
                        absUploads[absUploadCount++] = AbsUploadSlice{spanNzBegin, spanNzEnd};
                    }
                    spanReadBegin = cBegin;
                    spanReadEnd = cEnd;
                    spanNzBegin = UINT64_MAX;
                    spanNzEnd = 0ull;
                }
                if (nzLastEnd > nzFirst) {
                    const UINT64 absFirst = cBegin + static_cast<UINT64>(nzFirst);
                    const UINT64 absLast = cBegin + static_cast<UINT64>(nzLastEnd);
                    if (absFirst < spanNzBegin) {
                        spanNzBegin = absFirst;
                    }
                    if (absLast > spanNzEnd) {
                        spanNzEnd = absLast;
                    }
                }
            };

            UINT64 cur = subBegin;
            while (cur < subEnd && !clampedAtUnreadableTail) {
                const UINT64 next64 = (cur & ~(kStep64k - 1ull)) + kStep64k;
                const UINT64 stepEnd = (next64 > cur && next64 < subEnd) ? next64 : subEnd;
                SIZE_T cFirst = 0u;
                SIZE_T cLastEnd = 0u;
                if (uma_root_detail::ScanNonZeroUmaSpanGuarded(
                        reinterpret_cast<const unsigned char*>(static_cast<uintptr_t>(cur)),
                        static_cast<SIZE_T>(stepEnd - cur),
                        cFirst,
                        cLastEnd)) {
                    recordReadableChunk(cur, stepEnd, cFirst, cLastEnd);
                    cur = stepEnd;
                    continue;
                }
                UINT64 qCur = cur;
                while (qCur < stepEnd) {
                    const UINT64 next4 = (qCur & ~(kStep4k - 1ull)) + kStep4k;
                    const UINT64 qEnd = (next4 > qCur && next4 < stepEnd) ? next4 : stepEnd;
                    SIZE_T qFirst = 0u;
                    SIZE_T qLastEnd = 0u;
                    if (uma_root_detail::ScanNonZeroUmaSpanGuarded(
                            reinterpret_cast<const unsigned char*>(static_cast<uintptr_t>(qCur)),
                            static_cast<SIZE_T>(qEnd - qCur),
                            qFirst,
                            qLastEnd)) {
                        recordReadableChunk(qCur, qEnd, qFirst, qLastEnd);
                        qCur = qEnd;
                        continue;
                    }
                    if (qEnd <= cpuVa) {
                        chunkBegin = (std::max)(chunkBegin, qEnd);
                        validSpanCount = 0u;
                        absUploadCount = 0u;
                        spanReadBegin = qEnd;
                        spanReadEnd = qEnd;
                        spanNzBegin = UINT64_MAX;
                        spanNzEnd = 0ull;
                        qCur = qEnd;
                        continue;
                    }
                    if (!isBoundsRecovery || validSpanCount + 1u >= validSpans.size()) {
                        chunkEnd = (qCur > cpuVa) ? qCur : cpuVa;
                        entryTruncatedAtTileEnd = false;
                        clampedAtUnreadableTail = true;
                        break;
                    }
                    qCur = qEnd;
                }
                cur = stepEnd;
            }

            if (spanReadEnd > spanReadBegin) {
                if (validSpanCount < validSpans.size()) {
                    validSpans[validSpanCount++] = CommittedSpan{spanReadBegin, spanReadEnd};
                }
                if (spanNzEnd > spanNzBegin && absUploadCount < absUploads.size()) {
                    absUploads[absUploadCount++] = AbsUploadSlice{spanNzBegin, spanNzEnd};
                }
            }
        }

        if (chunkEnd <= chunkBegin || cpuVa < chunkBegin || (chunkEnd - cpuVa) < effectiveMinBytes) {
            return false;
        }
        chunkSize = chunkEnd - chunkBegin;
        entryCommittedSpanCount = 0u;
        for (UINT vi = 0u; vi < validSpanCount; ++vi) {
            const UINT64 sBegin = (std::max)(validSpans[vi].begin, chunkBegin);
            const UINT64 sEnd = (std::min)(validSpans[vi].end, chunkEnd);
            if (sEnd > sBegin && entryCommittedSpanCount < entryCommittedSpans.size()) {
                entryCommittedSpans[entryCommittedSpanCount++] =
                    CommittedSubSpan{sBegin - chunkBegin, sEnd - sBegin};
            }
        }
        uploadCount = 0u;
        for (size_t ui = 0u; ui < absUploadCount; ++ui) {
            const UINT64 uBegin = (std::max)(absUploads[ui].begin, chunkBegin);
            const UINT64 uEnd = (std::min)(absUploads[ui].end, chunkEnd);
            if (uEnd > uBegin && uploadCount < uploads.size()) {
                uploads[uploadCount++] = UploadSlice{uBegin - chunkBegin, uEnd - uBegin};
            }
        }

        // Round physical backing up to 64 KiB and append a 64 KiB zeroed guard tail so
        // root-descriptor overruns near the logical UMA span boundary hit valid zeroed VRAM.
        constexpr UINT64 kGuardAlignBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        const UINT64 alignedChunkBytes =
            (chunkSize <= kMaxPtrVa - (kGuardAlignBytes - 1ull))
                ? ((chunkSize + (kGuardAlignBytes - 1ull)) & ~(kGuardAlignBytes - 1ull))
                : chunkSize;
        const UINT64 allocWidth =
            (alignedChunkBytes <= kMaxPtrVa - kGuardAlignBytes)
                ? (alignedChunkBytes + kGuardAlignBytes)
                : alignedChunkBytes;

        buffer.Reset();
        if (!CreateCommittedRootBuffer(
                device, D3D12_HEAP_TYPE_DEFAULT, allocWidth,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, buffer)) {
            return false;
        }
        baseGpuVa = buffer->GetGPUVirtualAddress();
        if (baseGpuVa == 0ull || (baseGpuVa & 3ull) != 0ull) {
            return false;
        }
        static_cast<void>(buffer->SetName(L"Scarlett UMA compute root buffer"));

        if (uploadCount == 0u || UploadUmaSlices(
                device, buffer.Get(), chunkBegin, std::span<const UploadSlice>(uploads.data(), uploadCount))) {
            uploadedInitial = (uploadCount != 0u);
            break;
        }
        if (uploadAttempt == 0 && !isBoundsRecovery &&
            (chunkBegin < regionBegin || chunkEnd > regionEnd)) {
            const UINT64 retryBegin = (std::max)(chunkBegin, regionBegin);
            const UINT64 retryEnd = (std::min)(chunkEnd, regionEnd);
            if (retryEnd > retryBegin && cpuVa >= retryBegin &&
                (retryEnd - cpuVa) >= effectiveMinBytes) {
                chunkBegin = retryBegin;
                chunkEnd = retryEnd;
                entryTruncatedAtTileEnd = false;
                continue;
            }
        }
        return false;
    }

    try {
        auto entry = std::make_shared<PoolEntryData>();
        entry->cpuBase = chunkBegin;
        entry->sizeBytes = chunkSize;
        entry->firstSrvCpuVa = (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) ? cpuVa : 0ull;
        entry->gpuVa = baseGpuVa;
        entry->desc = buffer->GetDesc();
        entry->backingBytes = (entry->desc.Width != 0ull) ? entry->desc.Width : chunkSize;
        entry->resource = std::move(buffer);
        entry->writable = isWritableMapping;
        entry->isDemandReserve = isDemandReserve && (entryCommittedSpanCount == 0u);
        entry->truncatedAtTileEnd.store(entryTruncatedAtTileEnd, std::memory_order_relaxed);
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
            const size_t numRoBlocks = static_cast<size_t>(
                (chunkSize + PoolEntryData::kRoBlockBytes - 1ull) >> PoolEntryData::kRoBlockShift);
            entry->pageHashes.assign(numPages, 0ull);
            entry->pageHashValid.assign(numPages, 0u);
            entry->roBlocks.assign(numRoBlocks, PoolEntryData::RoBlockState{});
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
                const size_t firstBlk = static_cast<size_t>(spanOff >> PoolEntryData::kRoBlockShift);
                const size_t lastBlk = static_cast<size_t>((spanEnd - 1ull) >> PoolEntryData::kRoBlockShift);
                for (size_t b = firstBlk; b <= lastBlk && b < numRoBlocks; ++b) {
                    const UINT64 bOff = static_cast<UINT64>(b) << PoolEntryData::kRoBlockShift;
                    const UINT64 bEnd = bOff + PoolEntryData::kRoBlockBytes;
                    if (bOff >= spanOff && bEnd <= spanEnd &&
                        ((chunkBegin + bOff) & (PoolEntryData::kRoBlockBytes - 1ull)) == 0ull) {
                        entry->roBlocks[b].cleanStreak = 1u;
                    }
                }
            }
        }

        OccupancyWriteLock lock(*this);
        if (ownerDevice_ != nullptr && ownerDevice_ != device) {
            RetireAllEntriesLocked();
            aliasRanges_.clear();
            epoch_.fetch_add(1ull, std::memory_order_acq_rel);
        }
        ownerDevice_ = device;
        const UINT64 activeEpoch = epoch_.load(std::memory_order_acquire);

        // Re-check for a concurrent insert that already covers cpuVa.
        std::shared_ptr<PoolEntryData> deferredSuffixEntry;
        auto nextIt = entries_.upper_bound(cpuVa);
        if (nextIt != entries_.begin()) {
            auto prevIt = std::prev(nextIt);
            const auto& prevEntry = *prevIt->second;
            const UINT64 prevBegin = prevEntry.cpuBase;
            const UINT64 prevEnd = prevBegin + prevEntry.sizeBytes;
            const bool uavNeedsSplitOfSrv = needWritable &&
                prevEntry.gpuWrittenMinOffset.load(std::memory_order_acquire) == UINT64_MAX;
            if (!uavNeedsSplitOfSrv &&
                cpuVa >= prevBegin && cpuVa <= prevEnd && (prevEnd - cpuVa) >= effectiveMinBytes &&
                (!needWritable || prevEntry.writable || isWritableMapping) &&
                (!isSpeculativeSrv ||
                 !NeedsSpeculativeSrvExpand(prevEntry, prevEnd - cpuVa, srvMinLookahead) ||
                 chunkEnd <= prevEnd)) {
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
            if (uavNeedsSplitOfSrv && cpuVa >= prevBegin && cpuVa < prevEnd) {
                // Split or replace pure-SRV entry so UAV receives a disjoint ID3D12Resource,
                // preventing translated-root-view-alias when SRV and UAV coexist in one draw.
                // Re-apply firstSrvCpuVa clamp if a concurrent SRV inserted prevEntry after lock 1.
                const UINT64 srvSplitVa = prevEntry.firstSrvCpuVa & ~3ull;
                if (srvSplitVa > cpuVa && srvSplitVa < chunkEnd &&
                    (srvSplitVa - cpuVa) >= effectiveMinBytes) {
                    const UINT64 newSize = srvSplitVa - chunkBegin;
                    entry->sizeBytes = newSize;
                    const size_t newNumPages = static_cast<size_t>(
                        (newSize + kCoherencyPageBytes - 1ull) >> kCoherencyPageShift);
                    const size_t newNumRoBlocks = static_cast<size_t>(
                        (newSize + PoolEntryData::kRoBlockBytes - 1ull) >> PoolEntryData::kRoBlockShift);
                    if (entry->pageHashes.size() > newNumPages) {
                        entry->pageHashes.resize(newNumPages);
                    }
                    if (entry->pageHashValid.size() > newNumPages) {
                        entry->pageHashValid.resize(newNumPages);
                    }
                    if (!entry->pageHashValid.empty() && (newSize & (kCoherencyPageBytes - 1ull)) != 0ull) {
                        entry->pageHashValid.back() = 0u;
                    }
                    if (entry->roBlocks.size() > newNumRoBlocks) {
                        entry->roBlocks.resize(newNumRoBlocks);
                    }
                    if (!entry->roBlocks.empty() && (newSize & (PoolEntryData::kRoBlockBytes - 1ull)) != 0ull) {
                        entry->roBlocks.back() = PoolEntryData::RoBlockState{};
                    }
                    UINT clippedSpanCount = 0u;
                    for (UINT si = 0u; si < entry->committedSpanCount; ++si) {
                        const UINT64 origBegin = entry->committedSpans[si].offset;
                        const UINT64 origEnd = origBegin + entry->committedSpans[si].bytes;
                        const UINT64 clipEnd = (std::min)(origEnd, newSize);
                        if (clipEnd > origBegin) {
                            entry->committedSpans[clippedSpanCount++] =
                                CommittedSubSpan{origBegin, clipEnd - origBegin};
                        }
                    }
                    entry->committedSpanCount = clippedSpanCount;
                    chunkEnd = srvSplitVa;
                    chunkSize = newSize;
                }
                const UINT64 splitVa = (std::max)(prevBegin, chunkBegin);
                const bool keepPrefix = (splitVa > prevBegin);
                const UINT64 suffixBegin = chunkEnd;
                const bool keepSuffix = (suffixBegin > splitVa && suffixBegin < prevEnd &&
                    ((suffixBegin - prevBegin) & 3ull) == 0ull);
                const UINT64 prevBackingBytes =
                    (prevEntry.backingBytes != 0ull) ? prevEntry.backingBytes : prevEntry.sizeBytes;
                UINT64 prefixBackingBytes = 0ull;
                UINT64 suffixBackingBytes = 0ull;
                if (keepPrefix && keepSuffix) {
                    const UINT64 prefixSpan = splitVa - prevBegin;
                    prefixBackingBytes = (prefixSpan < prevBackingBytes)
                        ? prefixSpan : (prevBackingBytes / 2ull);
                    suffixBackingBytes = prevBackingBytes - prefixBackingBytes;
                } else if (keepPrefix) {
                    prefixBackingBytes = prevBackingBytes;
                } else if (keepSuffix) {
                    suffixBackingBytes = prevBackingBytes;
                }
                const auto prevHold = prevIt->second;
                std::unique_lock<std::mutex> prevCohLock(prevHold->coherencyMutex, std::try_to_lock);
                if (keepSuffix) {
                    const UINT64 suffixOffset = suffixBegin - prevBegin;
                    auto suffixEntry = std::make_shared<PoolEntryData>();
                    suffixEntry->cpuBase = suffixBegin;
                    suffixEntry->sizeBytes = prevEnd - suffixBegin;
                    suffixEntry->backingBytes = suffixBackingBytes;
                    suffixEntry->firstSrvCpuVa =
                        (prevEntry.firstSrvCpuVa >= suffixBegin && prevEntry.firstSrvCpuVa < prevEnd)
                            ? prevEntry.firstSrvCpuVa : 0ull;
                    suffixEntry->gpuVa = prevEntry.gpuVa + suffixOffset;
                    suffixEntry->desc = prevEntry.desc;
                    suffixEntry->resource = prevEntry.resource;
                    suffixEntry->writable = prevEntry.writable;
                    suffixEntry->isDemandReserve = prevEntry.isDemandReserve;
                    suffixEntry->truncatedAtTileEnd.store(
                        prevEntry.truncatedAtTileEnd.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
                    suffixEntry->epoch = prevEntry.epoch;
                    suffixEntry->lastUsedSeq.store(
                        prevEntry.lastUsedSeq.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
                    suffixEntry->gpuWrittenMinOffset.store(UINT64_MAX, std::memory_order_relaxed);
                    UINT suffixSpanCount = 0u;
                    for (UINT si = 0u; si < prevEntry.committedSpanCount; ++si) {
                        const UINT64 sOff = prevEntry.committedSpans[si].offset;
                        const UINT64 sEnd = sOff + prevEntry.committedSpans[si].bytes;
                        if (sEnd <= suffixOffset) {
                            continue;
                        }
                        const UINT64 clipBegin = (std::max)(sOff, suffixOffset);
                        const UINT64 clipBytes = sEnd - clipBegin;
                        if (clipBytes > 0ull && suffixSpanCount < suffixEntry->committedSpans.size()) {
                            suffixEntry->committedSpans[suffixSpanCount++] =
                                CommittedSubSpan{clipBegin - suffixOffset, clipBytes};
                        }
                    }
                    suffixEntry->committedSpanCount = suffixSpanCount;
                    if (prevCohLock.owns_lock() &&
                        (suffixOffset & (kCoherencyPageBytes - 1ull)) == 0ull &&
                        !prevEntry.pageHashes.empty() &&
                        prevEntry.pageHashes.size() == prevEntry.pageHashValid.size()) {
                        const size_t startPage = static_cast<size_t>(suffixOffset >> kCoherencyPageShift);
                        const size_t sufPages = static_cast<size_t>(
                            (suffixEntry->sizeBytes + kCoherencyPageBytes - 1ull) >> kCoherencyPageShift);
                        if (startPage < prevEntry.pageHashes.size() && sufPages > 0u) {
                            const size_t copyCount = (std::min)(sufPages, prevEntry.pageHashes.size() - startPage);
                            suffixEntry->pageHashes.assign(sufPages, 0ull);
                            suffixEntry->pageHashValid.assign(sufPages, 0u);
                            std::copy_n(prevEntry.pageHashes.data() + startPage, copyCount, suffixEntry->pageHashes.data());
                            std::copy_n(prevEntry.pageHashValid.data() + startPage, copyCount, suffixEntry->pageHashValid.data());
                        }
                    }
                    deferredSuffixEntry = std::move(suffixEntry);
                }
                if (keepPrefix) {
                    auto prefixEntry = std::make_shared<PoolEntryData>();
                    prefixEntry->cpuBase = prevBegin;
                    prefixEntry->sizeBytes = splitVa - prevBegin;
                    prefixEntry->backingBytes = prefixBackingBytes;
                    prefixEntry->firstSrvCpuVa =
                        (prevEntry.firstSrvCpuVa >= prevBegin && prevEntry.firstSrvCpuVa < splitVa)
                            ? prevEntry.firstSrvCpuVa : 0ull;
                    prefixEntry->gpuVa = prevEntry.gpuVa;
                    prefixEntry->desc = prevEntry.desc;
                    prefixEntry->resource = prevEntry.resource;
                    prefixEntry->writable = prevEntry.writable;
                    prefixEntry->isDemandReserve = prevEntry.isDemandReserve;
                    prefixEntry->truncatedAtTileEnd.store(false, std::memory_order_relaxed);
                    prefixEntry->epoch = prevEntry.epoch;
                    prefixEntry->lastUsedSeq.store(
                        prevEntry.lastUsedSeq.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
                    prefixEntry->gpuWrittenMinOffset.store(UINT64_MAX, std::memory_order_relaxed);
                    UINT prefixSpanCount = 0u;
                    for (UINT si = 0u; si < prevEntry.committedSpanCount; ++si) {
                        const UINT64 sOff = prevEntry.committedSpans[si].offset;
                        if (sOff >= prefixEntry->sizeBytes) {
                            break;
                        }
                        const UINT64 sBytes = (std::min)(
                            prevEntry.committedSpans[si].bytes,
                            prefixEntry->sizeBytes - sOff);
                        if (sBytes > 0ull && prefixSpanCount < prefixEntry->committedSpans.size()) {
                            prefixEntry->committedSpans[prefixSpanCount++] =
                                CommittedSubSpan{sOff, sBytes};
                        }
                    }
                    prefixEntry->committedSpanCount = prefixSpanCount;
                    if (prevCohLock.owns_lock() &&
                        !prevEntry.pageHashes.empty() &&
                        prevEntry.pageHashes.size() == prevEntry.pageHashValid.size()) {
                        const size_t prePages = static_cast<size_t>(
                            (prefixEntry->sizeBytes + kCoherencyPageBytes - 1ull) >> kCoherencyPageShift);
                        if (prePages > 0u) {
                            const size_t copyCount = (std::min)(prePages, prevEntry.pageHashes.size());
                            prefixEntry->pageHashes.assign(prePages, 0ull);
                            prefixEntry->pageHashValid.assign(prePages, 0u);
                            std::copy_n(prevEntry.pageHashes.data(), copyCount, prefixEntry->pageHashes.data());
                            std::copy_n(prevEntry.pageHashValid.data(), copyCount, prefixEntry->pageHashValid.data());
                            if ((prefixEntry->sizeBytes & (kCoherencyPageBytes - 1ull)) != 0ull) {
                                prefixEntry->pageHashValid.back() = 0u;
                            }
                        }
                    }
                    if (prevCohLock.owns_lock()) {
                        prevCohLock.unlock();
                    }
                    prevIt->second->evicted.store(true, std::memory_order_release);
                    totalBytes_ = (totalBytes_ >= prevBackingBytes)
                        ? (totalBytes_ - prevBackingBytes)
                        : 0ull;
                    totalBytes_ += prefixEntry->backingBytes;
                    prevIt->second = std::move(prefixEntry);
                } else if (deferredSuffixEntry) {
                    if (prevCohLock.owns_lock()) {
                        prevCohLock.unlock();
                    }
                    prevIt->second->evicted.store(true, std::memory_order_release);
                    entries_.erase(prevIt);
                    totalBytes_ = (totalBytes_ >= prevBackingBytes)
                        ? (totalBytes_ - prevBackingBytes)
                        : 0ull;
                } else {
                    if (prevCohLock.owns_lock()) {
                        prevCohLock.unlock();
                    }
                    auto victim = std::move(prevIt->second);
                    entries_.erase(prevIt);
                    RetireEntryLocked(std::move(victim));
                }
            }
        }

        bool retiredOverlap = false;
        {
            auto scanIt = entries_.upper_bound(chunkBegin);
            if (scanIt != entries_.begin()) {
                --scanIt;
            }
            UINT64 safeBegin = chunkBegin;
            UINT64 safeEnd = chunkEnd;
            bool blockedByConcurrentGpuNeighbor = false;
            for (auto checkIt = scanIt; checkIt != entries_.end(); ++checkIt) {
                const UINT64 eBegin = checkIt->second->cpuBase;
                const UINT64 eEnd = eBegin + checkIt->second->sizeBytes;
                if (eBegin >= safeEnd) {
                    break;
                }
                if (eEnd <= safeBegin) {
                    continue;
                }
                const bool entryGpuWritten =
                    checkIt->second->gpuWrittenMinOffset.load(std::memory_order_acquire) != UINT64_MAX;
                const bool canRetireOverlap = coalesceOverlaps && (isBoundsRecovery || !entryGpuWritten);
                if (canRetireOverlap) {
                    continue;
                }
                if (eEnd <= cpuVa) {
                    safeBegin = (std::max)(safeBegin, eEnd);
                } else if (eBegin > cpuVa) {
                    safeEnd = (std::min)(safeEnd, eBegin);
                    if (entryGpuWritten) {
                        blockedByConcurrentGpuNeighbor = true;
                    }
                } else {
                    if ((eEnd - cpuVa) >= effectiveMinBytes &&
                        (!needWritable || checkIt->second->writable || isWritableMapping)) {
                        if (isWritableMapping) {
                            checkIt->second->writable = true;
                        }
                        if (blockedByConcurrentGpuNeighbor) {
                            checkIt->second->truncatedAtTileEnd.store(false, std::memory_order_release);
                        }
                        const auto sp = checkIt->second;
                        lock.unlock();
                        creationLock.unlock();
                        return FinalizeExistingEntryHit(
                            registryKey, registryEpoch, device, titleVa, cpuVa,
                            paramType, activeEpoch, sp, out, /*publishAlias=*/true);
                    }
                    return false;
                }
            }
            if (safeBegin > chunkBegin || safeEnd < chunkEnd) {
                if (safeEnd <= safeBegin || cpuVa < safeBegin || (safeEnd - cpuVa) < effectiveMinBytes) {
                    return false;
                }
                const UINT64 trimFront = safeBegin - chunkBegin;
                if ((trimFront & 3ull) != 0ull) {
                    return false;
                }
                const UINT64 newSize = safeEnd - safeBegin;
                if (trimFront > 0ull) {
                    entry->cpuBase = safeBegin;
                    entry->gpuVa += trimFront;
                    entry->sizeBytes = newSize;
                    const UINT64 oldGpuOff = entry->gpuWrittenMinOffset.load(std::memory_order_relaxed);
                    if (oldGpuOff < UINT64_MAX) {
                        entry->gpuWrittenMinOffset.store(
                            (oldGpuOff > trimFront) ? (oldGpuOff - trimFront) : 0ull,
                            std::memory_order_relaxed);
                    }
                    entry->pageHashes.clear();
                    entry->pageHashValid.clear();
                    entry->roBlocks.clear();
                } else {
                    entry->sizeBytes = newSize;
                    const size_t newNumPages = static_cast<size_t>(
                        (newSize + kCoherencyPageBytes - 1ull) >> kCoherencyPageShift);
                    const size_t newNumRoBlocks = static_cast<size_t>(
                        (newSize + PoolEntryData::kRoBlockBytes - 1ull) >> PoolEntryData::kRoBlockShift);
                    if (entry->pageHashes.size() > newNumPages) {
                        entry->pageHashes.resize(newNumPages);
                    }
                    if (entry->pageHashValid.size() > newNumPages) {
                        entry->pageHashValid.resize(newNumPages);
                    }
                    if (!entry->pageHashValid.empty() && (newSize & (kCoherencyPageBytes - 1ull)) != 0ull) {
                        entry->pageHashValid.back() = 0u;
                    }
                    if (entry->roBlocks.size() > newNumRoBlocks) {
                        entry->roBlocks.resize(newNumRoBlocks);
                    }
                    if (!entry->roBlocks.empty() && (newSize & (PoolEntryData::kRoBlockBytes - 1ull)) != 0ull) {
                        entry->roBlocks.back() = PoolEntryData::RoBlockState{};
                    }
                }
                UINT clippedSpanCount = 0u;
                for (UINT si = 0u; si < entry->committedSpanCount; ++si) {
                    const UINT64 origBegin = entry->committedSpans[si].offset;
                    const UINT64 origEnd = origBegin + entry->committedSpans[si].bytes;
                    const UINT64 clipBegin = (std::max)(origBegin, trimFront);
                    const UINT64 clipEnd = (std::min)(origEnd, trimFront + newSize);
                    if (clipEnd > clipBegin) {
                        entry->committedSpans[clippedSpanCount++] =
                            CommittedSubSpan{clipBegin - trimFront, clipEnd - clipBegin};
                    }
                }
                entry->committedSpanCount = clippedSpanCount;
                if (blockedByConcurrentGpuNeighbor) {
                    entry->truncatedAtTileEnd.store(false, std::memory_order_relaxed);
                }
                chunkBegin = safeBegin;
                chunkEnd = safeEnd;
                chunkSize = newSize;
                scanIt = entries_.upper_bound(chunkBegin);
                if (scanIt != entries_.begin()) {
                    --scanIt;
                }
            }
            auto it = scanIt;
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

        const UINT64 entryBackingBytes =
            (entry->backingBytes != 0ull) ? entry->backingBytes : chunkSize;
        // Reap any GPU-idle retired entries immediately on miss so completed buffers
        // return L1 VRAM right away rather than waiting for retiredEntries_.size() >= 4.
        if (!retiredEntries_.empty()) {
            size_t writePos = 0u;
            for (size_t i = 0u; i < retiredEntries_.size(); ++i) {
                auto& e = retiredEntries_[i];
                if (!e.resource || pc_compat::pool_core::IsComExclusivelyOwned(e.resource.Get())) {
                    retiredBytes_ = (retiredBytes_ >= e.sizeBytes) ? (retiredBytes_ - e.sizeBytes) : 0ull;
                    continue;
                }
                if (writePos != i) {
                    retiredEntries_[writePos] = std::move(e);
                }
                ++writePos;
            }
            retiredEntries_.resize(writePos);
        }
        // In 1 MiB runtime mode, keep up to 64 MiB warm for GPU-idle reuse (matching
        // SweepIdleRuntimePoolsToBudget's soft target so steady internalL1 stays <= 300 MiB)
        // and NEVER force-evict in-flight (COM refcount > 1) buffers: evicting an in-flight
        // buffer frees 0 VRAM while its keepAlive holds a ref and triggers a duplicate-buffer
        // re-creation spiral (uR.if -> zombie internalL1 blowup -> WaitForRetained timeout).
        const bool isRuntime1mPool = IsRuntime1mPoolConfig(tileBytes_, maxPoolBytes_);
        constexpr UINT64 kRuntimeWarmIdleTargetBytes = 64ull * 1024ull * 1024ull;
        constexpr UINT64 kRuntimeMinWarmPureSrvBytes = 48ull * 1024ull * 1024ull;
        const UINT64 idleEvictTargetBytes = isRuntime1mPool
            ? (std::min)(maxPoolBytes_, kRuntimeWarmIdleTargetBytes)
            : maxPoolBytes_;
        while (totalBytes_ + entryBackingBytes > idleEvictTargetBytes && !entries_.empty()) {
            // Prefer evicting dead MEM_FREE GPU-written entries or the oldest exclusively-owned
            // (GPU-idle) non-GPU-written entry so eviction releases L1 VRAM cleanly without
            // displacing in-flight keepAlive buffers, live mapped/demand GPU UAV outputs, or
            // collapsing the warm pure-SRV working set below 48 MiB when gpuWritten > 64 MiB.
            auto victimIt = entries_.end();
            UINT64 victimSeq = UINT64_MAX;
            auto fallbackIt = entries_.end();
            UINT64 fallbackSeq = UINT64_MAX;
            UINT64 pureSrvTotalBytes = 0ull;
            bool victimIsDeadGpuWritten = false;
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                const bool isExcl = !it->second->resource ||
                    pc_compat::pool_core::IsComExclusivelyOwned(it->second->resource.Get());
                const UINT64 seq = it->second->lastUsedSeq.load(std::memory_order_relaxed);
                const UINT64 gpuMinOff =
                    it->second->gpuWrittenMinOffset.load(std::memory_order_acquire);
                if (gpuMinOff == UINT64_MAX) {
                    const UINT64 eb = (it->second->backingBytes != 0ull)
                        ? it->second->backingBytes : it->second->sizeBytes;
                    pureSrvTotalBytes += eb;
                }
                if (gpuMinOff != UINT64_MAX) {
                    if (isExcl &&
                        uma_root_detail::IsGpuWrittenBackingFreed(
                            it->second->isDemandReserve, it->second->cpuBase,
                            it->second->sizeBytes, gpuMinOff)) {
                        victimIt = it;
                        victimSeq = 0ull;
                        victimIsDeadGpuWritten = true;
                        break;
                    }
                    continue;
                }
                if (!isRuntime1mPool && seq < fallbackSeq) {
                    fallbackIt = it;
                    fallbackSeq = seq;
                }
                if (seq < victimSeq && isExcl) {
                    victimIt = it;
                    victimSeq = seq;
                }
            }
            bool evictedInFlight = false;
            if (isRuntime1mPool && !victimIsDeadGpuWritten &&
                pureSrvTotalBytes <= kRuntimeMinWarmPureSrvBytes) {
                break;
            }
            if (victimIt == entries_.end()) {
                if (isRuntime1mPool || fallbackIt == entries_.end() ||
                    totalBytes_ + entryBackingBytes <= maxPoolBytes_) {
                    break;
                }
                victimIt = fallbackIt;
                evictedInFlight = true;
            }
            auto victim = std::move(victimIt->second);
            entries_.erase(victimIt);
            RetireEntryLocked(std::move(victim));
            ++evictions_;
            if (isRuntime1mPool) {
                g_umaRootDiag.evictions.fetch_add(1ull, std::memory_order_relaxed);
                if (evictedInFlight) {
                    g_umaRootDiag.inFlightEvictions.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }

        entry->epoch = activeEpoch;
        entry->lastUsedSeq.store(
            useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
            std::memory_order_relaxed);

        auto [insertedIt, inserted] = entries_.emplace(chunkBegin, entry);
        if (!inserted) {
            return false;
        }
        totalBytes_ += entryBackingBytes;
        // Emplace any preserved disjoint pure-SRV suffix AFTER the overlap pass and primary
        // insertion so it never collides with overlap trimming or double-counts totalBytes_.
        if (deferredSuffixEntry && deferredSuffixEntry->cpuBase >= chunkBegin + chunkSize) {
            const UINT64 sBegin = deferredSuffixEntry->cpuBase;
            const UINT64 sEnd = sBegin + deferredSuffixEntry->sizeBytes;
            bool suffixOverlap = false;
            auto sNext = entries_.upper_bound(sBegin);
            if (sNext != entries_.begin()) {
                const auto& prev = *std::prev(sNext)->second;
                if (prev.cpuBase + prev.sizeBytes > sBegin) {
                    suffixOverlap = true;
                }
            }
            if (sNext != entries_.end() && sNext->second->cpuBase < sEnd) {
                suffixOverlap = true;
            }
            if (!suffixOverlap) {
                auto [sufIt, sufInserted] = entries_.emplace(sBegin, deferredSuffixEntry);
                if (sufInserted) {
                    totalBytes_ += (deferredSuffixEntry->backingBytes != 0ull)
                        ? deferredSuffixEntry->backingBytes : deferredSuffixEntry->sizeBytes;
                }
            }
        }
        ++misses_;
        if (isRuntime1mPool) {
            g_umaRootDiag.misses.fetch_add(1ull, std::memory_order_relaxed);
            g_umaRootDiag.createdCount.fetch_add(1ull, std::memory_order_relaxed);
            g_umaRootDiag.createdBytes.fetch_add(entryBackingBytes, std::memory_order_relaxed);
        }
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

void UmaRootBufferPool::Clear() noexcept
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
        PublishRuntimeOccupancyLocked();
    }
    {
        std::lock_guard<std::mutex> cbvLock(cbvMutex_);
        cbvSpanCache_ = {};
        cbvRingCache_ = {};
        pc_compat::pool_core::SafeUnmapIfSoleOwner(cbvRingBuffer_.Get(), cbvRingMapped_);
        cbvRingMapped_ = nullptr;
        pc_compat::pool_core::SafeReleaseComOnTeardown(cbvRingBuffer_);
        pc_compat::pool_core::SafeReleaseComOnTeardown(cbvRingDevice_);
        cbvRingGpuBase_ = 0ull;
        cbvRingCapacity_ = 0ull;
        cbvRingCursor_ = 0ull;
        for (auto& seg : cbvRetiredSegments_) {
            pc_compat::pool_core::SafeReleaseComOnTeardown(seg.resource);
        }
        cbvRetiredSegments_.clear();
        cbvRetiredBytes_ = 0ull;
    }
    {
        std::lock_guard<std::mutex> lock(uploadMutex_);
        pc_compat::pool_core::SafeUnmapIfSoleOwner(uploadStaging_.Get(), uploadStagingMapped_);
        uploadStagingMapped_ = nullptr;
        pc_compat::pool_core::SafeReleaseComOnTeardown(uploadStaging_);
        uploadStagingCapacity_ = 0ull;
        pc_compat::pool_core::SafeReleaseComOnTeardown(uploadList_);
        pc_compat::pool_core::SafeReleaseComOnTeardown(uploadAllocator_);
        pc_compat::pool_core::SafeReleaseComOnTeardown(uploadFence_);
        pc_compat::pool_core::SafeReleaseComOnTeardown(uploadQueue_);
        pc_compat::pool_core::SafeReleaseComOnTeardown(uploadDevice_);
        uploadFenceValue_ = 0ull;
        if (uploadEvent_) {
            ::CloseHandle(uploadEvent_);
            uploadEvent_ = nullptr;
        }
    }
}

UmaRootBufferPool::Stats UmaRootBufferPool::GetStats() const noexcept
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

void UmaRootBufferPool::LowerGpuWrittenOffset(PoolEntryData& entry, UINT64 newOffset) noexcept
{
    UINT64 cur = entry.gpuWrittenMinOffset.load(std::memory_order_acquire);
    while (newOffset < cur &&
           !entry.gpuWrittenMinOffset.compare_exchange_weak(
               cur, newOffset, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
}

UINT64 UmaRootBufferPool::ComputeCommittedBytesFromOffset(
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

void UmaRootBufferPool::RefreshCpuUpdatedSrvRange(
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
    const size_t numRoBlocks = static_cast<size_t>(
        (entry.sizeBytes + PoolEntryData::kRoBlockBytes - 1ull) >> PoolEntryData::kRoBlockShift);
    if (entry.pageHashes.size() < numPages || entry.pageHashValid.size() < numPages ||
        entry.roBlocks.size() < numRoBlocks) {
        try {
            if (entry.pageHashes.size() < numPages) {
                entry.pageHashes.resize(numPages, 0ull);
            }
            if (entry.pageHashValid.size() < numPages) {
                entry.pageHashValid.resize(numPages, 0u);
            }
            if (entry.roBlocks.size() < numRoBlocks) {
                entry.roBlocks.resize(numRoBlocks, PoolEntryData::RoBlockState{});
            }
        } catch (const std::bad_alloc&) {
            return;
        }
    }
    const UINT64 checkBegin = startOffset & ~(kCoherencyPageBytes - 1ull);
    // The root descriptor exposes the whole tail of the backing. An unsized
    // shader read can reach any committed CPU-owned page in that tail.
    const UINT64 checkEnd = (std::min)(entry.sizeBytes, gpuLimit);
    if (checkEnd <= checkBegin) {
        return;
    }

    using RoGuard = pc_compat::ScarlettReadOnlyPageGuard;
    auto& roGuard = RoGuard::SharedInstance();
    const bool roEnabled = RoGuard::IsEnabled();
    auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
    const UINT64 spanRadixMax = radix.RangeMaxEpoch(entry.cpuBase + checkBegin, checkEnd - checkBegin);

    struct PendingPageHash {
        size_t pageIdx = 0u;
        UINT64 hash = 0ull;
    };
    std::array<UploadSlice, 64u> dirtySlices{};
    size_t dirtySliceCount = 0u;
    std::array<PendingPageHash, 64u> pendingHashes{};
    size_t pendingHashCount = 0u;

    const UINT64 resGpuBase = entry.resource->GetGPUVirtualAddress();
    const UINT64 dstBaseOff = (resGpuBase != 0ull && entry.gpuVa > resGpuBase)
        ? (entry.gpuVa - resGpuBase) : 0ull;
    auto flushDirtyBatch = [&]() noexcept {
        if (dirtySliceCount == 0u) {
            return;
        }
        // UploadUmaSlices uses slice.offset for both chunkCpuBase + slice.offset and
        // CopyBufferRegion dstOffset. For split suffixEntry / trimFront > 0 entries where
        // entry.gpuVa > resource->GetGPUVirtualAddress(), shift chunkCpuBase down and
        // slice.offset up by dstBaseOff so GPU writes land at dstBaseOff (never offset 0!).
        if (dstBaseOff != 0ull) {
            if (entry.cpuBase < dstBaseOff) {
                dirtySliceCount = 0u;
                pendingHashCount = 0u;
                return;
            }
            for (size_t i = 0u; i < dirtySliceCount; ++i) {
                dirtySlices[i].offset += dstBaseOff;
            }
        }
        if (UploadUmaSlices(
                device, entry.resource.Get(), entry.cpuBase - dstBaseOff,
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

    using RoKind = PoolEntryData::RoBlockState::Kind;
    constexpr size_t kRoBatchMax = RoGuard::kMaxBatchArmPages;
    std::array<RoGuard::XmemMappedPageGuardProof, kRoBatchMax> batchXmemProofs{};
    size_t batchStartBlk = 0u;
    size_t batchCount = 0u;
    RoKind batchKind = RoKind::Unarmed;
    uint64_t batchArmedEpoch = 0ull;
    uint64_t batchPrivAllocBase = 0ull;

    for (UINT si = 0u; si < entry.committedSpanCount; ++si) {
        const UINT64 spanOff = entry.committedSpans[si].offset;
        const UINT64 spanEnd = spanOff + entry.committedSpans[si].bytes;
        const UINT64 sBegin = (std::max)(spanOff, checkBegin);
        const UINT64 sEnd = (std::min)(spanEnd, checkEnd);
        if (sEnd <= sBegin) {
            continue;
        }
        const size_t firstBlk = static_cast<size_t>(sBegin >> PoolEntryData::kRoBlockShift);
        const size_t lastBlk = static_cast<size_t>((sEnd - 1ull) >> PoolEntryData::kRoBlockShift);
        batchCount = 0u;
        batchKind = RoKind::Unarmed;

        for (size_t b = firstBlk; b <= lastBlk && b < numRoBlocks; ++b) {
            const UINT64 bOffBegin = (std::max)(static_cast<UINT64>(b) << PoolEntryData::kRoBlockShift, sBegin);
            const UINT64 bOffEnd = (std::min)((static_cast<UINT64>(b) + 1ull) << PoolEntryData::kRoBlockShift, sEnd);
            if (bOffEnd <= bOffBegin) {
                continue;
            }
            const UINT64 blkPage64k = entry.cpuBase + bOffBegin;
            const bool fullAligned64k = roEnabled &&
                ((blkPage64k & (PoolEntryData::kRoBlockBytes - 1ull)) == 0ull) &&
                (bOffEnd - bOffBegin) == PoolEntryData::kRoBlockBytes;
            auto& roBlk = entry.roBlocks[b];

            // Fast O(1) clean check for already RO-guarded 64 KiB blocks.
            if (fullAligned64k && roBlk.kind != RoKind::Unarmed) {
                const UINT64 blkRadix = (spanRadixMax <= roBlk.radixEpoch)
                    ? spanRadixMax
                    : radix.RangeMaxEpoch(blkPage64k, PoolEntryData::kRoBlockBytes);
                bool roClean = (blkRadix <= roBlk.radixEpoch);
                if (roClean) {
                    if (roBlk.kind == RoKind::Xmem) {
                        roClean = roGuard.IsXmemMappedPageStillClean(
                            blkPage64k,
                            roBlk.pfnSlot,
                            roBlk.armedEpoch,
                            roBlk.allocBaseOrPhysicalId,
                            roBlk.sectionMapEpoch,
                            roBlk.aliasCount,
                            roBlk.aliasSetHash,
                            roBlk.observedGlobalMapGen);
                    } else {
                        roClean = roGuard.IsPrivatePageStillClean(
                            blkPage64k,
                            roBlk.allocBaseOrPhysicalId,
                            roBlk.armedEpoch);
                    }
                }
                if (roClean) {
                    continue;
                }
                roBlk.kind = RoKind::Unarmed;
                roBlk.cleanStreak = 0u;
                if (roBlk.faultBackoff < 3u) {
                    ++roBlk.faultBackoff;
                }
            }

            // TOCTOU-safe arming protocol: ARM PAGE_READONLY FIRST, sample post-arm
            // radix watermark, THEN hash all 16 4 KiB pages, and commit RO-guard ONLY
            // if all pages matched cached hashes AND stayed clean throughout the hash.
            PoolEntryData::RoBlockState candidateRo{};
            bool armedBeforeHash = false;
            if (fullAligned64k && roBlk.kind == RoKind::Unarmed && roBlk.unarmable == 0u) {
                const uint8_t reqStreak = static_cast<uint8_t>(2u << roBlk.faultBackoff);
                if (roBlk.cleanStreak >= reqStreak) {
                    if (batchKind != RoKind::Unarmed &&
                        b >= batchStartBlk && b < batchStartBlk + batchCount) {
                        const size_t k = b - batchStartBlk;
                        if (batchKind == RoKind::Xmem && batchXmemProofs[k].primaryPage == blkPage64k) {
                            const auto& pr = batchXmemProofs[k];
                            candidateRo.kind = RoKind::Xmem;
                            candidateRo.pfnSlot = pr.pfnSlot;
                            candidateRo.aliasCount = pr.writableAliasCount;
                            candidateRo.armedEpoch = batchArmedEpoch;
                            candidateRo.allocBaseOrPhysicalId = pr.physicalId;
                            candidateRo.sectionMapEpoch = pr.sectionMapEpoch;
                            candidateRo.aliasSetHash = pr.aliasSetHash;
                            candidateRo.observedGlobalMapGen = pr.observedGlobalMapGen;
                            armedBeforeHash = true;
                        } else if (batchKind == RoKind::Private && batchPrivAllocBase != 0ull) {
                            candidateRo.kind = RoKind::Private;
                            candidateRo.pfnSlot = RoGuard::kUnknownPfnSlot;
                            candidateRo.armedEpoch = batchArmedEpoch;
                            candidateRo.allocBaseOrPhysicalId = batchPrivAllocBase;
                            armedBeforeHash = true;
                        }
                    } else {
                        // Try batched contiguous arming when >= 2 consecutive eligible blocks exist.
                        size_t runLen = 1u;
                        while (runLen < kRoBatchMax && (b + runLen) <= lastBlk && (b + runLen) < numRoBlocks) {
                            const size_t nb = b + runLen;
                            const UINT64 nbOff = static_cast<UINT64>(nb) << PoolEntryData::kRoBlockShift;
                            const UINT64 nbEnd = nbOff + PoolEntryData::kRoBlockBytes;
                            if (nbOff < sBegin || nbEnd > sEnd ||
                                ((entry.cpuBase + nbOff) & (PoolEntryData::kRoBlockBytes - 1ull)) != 0ull) {
                                break;
                            }
                            const auto& nextRo = entry.roBlocks[nb];
                            if (nextRo.kind != RoKind::Unarmed || nextRo.unarmable != 0u ||
                                nextRo.cleanStreak < static_cast<uint8_t>(2u << nextRo.faultBackoff)) {
                                break;
                            }
                            ++runLen;
                        }
                        if (runLen >= 2u) {
                            bool sawPrivate = false;
                            uint64_t armedEp = 0ull;
                            const size_t xBatched = roGuard.TryArmContiguousXmemSingleAliasRun(
                                blkPage64k,
                                runLen,
                                std::span<RoGuard::XmemMappedPageGuardProof>(batchXmemProofs.data(), runLen),
                                armedEp,
                                &sawPrivate);
                            if (xBatched >= 2u) {
                                batchStartBlk = b;
                                batchCount = xBatched;
                                batchKind = RoKind::Xmem;
                                batchArmedEpoch = armedEp;
                                if (batchXmemProofs[0].primaryPage == blkPage64k) {
                                    const auto& pr = batchXmemProofs[0];
                                    candidateRo.kind = RoKind::Xmem;
                                    candidateRo.pfnSlot = pr.pfnSlot;
                                    candidateRo.aliasCount = pr.writableAliasCount;
                                    candidateRo.armedEpoch = armedEp;
                                    candidateRo.allocBaseOrPhysicalId = pr.physicalId;
                                    candidateRo.sectionMapEpoch = pr.sectionMapEpoch;
                                    candidateRo.aliasSetHash = pr.aliasSetHash;
                                    candidateRo.observedGlobalMapGen = pr.observedGlobalMapGen;
                                    armedBeforeHash = true;
                                }
                            } else if (sawPrivate) {
                                uint64_t privBase = 0ull;
                                const size_t pBatched = roGuard.TryArmContiguousPrivateRun(
                                    blkPage64k, runLen, privBase, armedEp);
                                if (pBatched >= 2u && privBase != 0ull) {
                                    batchStartBlk = b;
                                    batchCount = pBatched;
                                    batchKind = RoKind::Private;
                                    batchArmedEpoch = armedEp;
                                    batchPrivAllocBase = privBase;
                                    candidateRo.kind = RoKind::Private;
                                    candidateRo.pfnSlot = RoGuard::kUnknownPfnSlot;
                                    candidateRo.armedEpoch = armedEp;
                                    candidateRo.allocBaseOrPhysicalId = privBase;
                                    armedBeforeHash = true;
                                }
                            }
                        }
                        if (!armedBeforeHash) {
                            RoGuard::XmemMappedPageGuardProof xProof{};
                            RoGuard::XmemArmStatus xStatus = RoGuard::XmemArmStatus::Failed;
                            uint64_t armedEp = 0ull;
                            if (roGuard.TryArmXmemMappedPage(blkPage64k, xProof, armedEp, &xStatus)) {
                                candidateRo.kind = RoKind::Xmem;
                                candidateRo.pfnSlot = xProof.pfnSlot;
                                candidateRo.aliasCount = xProof.writableAliasCount;
                                candidateRo.armedEpoch = armedEp;
                                candidateRo.allocBaseOrPhysicalId = xProof.physicalId;
                                candidateRo.sectionMapEpoch = xProof.sectionMapEpoch;
                                candidateRo.aliasSetHash = xProof.aliasSetHash;
                                candidateRo.observedGlobalMapGen = xProof.observedGlobalMapGen;
                                armedBeforeHash = true;
                            } else if (xStatus == RoGuard::XmemArmStatus::NotXmemMapped) {
                                const uint64_t privBase =
                                    RoGuard::QueryPrivateGuardableAllocationBase(blkPage64k);
                                if (privBase == 0ull) {
                                    roBlk.unarmable = 1u;
                                } else if (roGuard.TryArmPage(
                                               blkPage64k, 0ull, RoGuard::kUnknownPfnSlot, armedEp)) {
                                    candidateRo.kind = RoKind::Private;
                                    candidateRo.pfnSlot = RoGuard::kUnknownPfnSlot;
                                    candidateRo.armedEpoch = armedEp;
                                    candidateRo.allocBaseOrPhysicalId = privBase;
                                    armedBeforeHash = true;
                                }
                            }
                            if (!armedBeforeHash && roBlk.unarmable == 0u) {
                                roBlk.cleanStreak = 0u;
                                if (roBlk.faultBackoff < 3u) {
                                    ++roBlk.faultBackoff;
                                }
                            }
                        }
                    }
                }
            }

            if (armedBeforeHash && !radix.EnsureRangeAllocated(blkPage64k, PoolEntryData::kRoBlockBytes)) {
                armedBeforeHash = false;
            }
            const UINT64 postArmRadixEpoch = armedBeforeHash
                ? (std::max)(radix.RangeMaxEpoch(blkPage64k, PoolEntryData::kRoBlockBytes), 1ull)
                : 0ull;

            bool blockDirty = false;
            bool blockReadFailed = false;
            const size_t firstPage = static_cast<size_t>(bOffBegin >> kCoherencyPageShift);
            const size_t lastPage = static_cast<size_t>((bOffEnd - 1ull) >> kCoherencyPageShift);
            for (size_t p = firstPage; p <= lastPage && p < numPages; ++p) {
                const UINT64 pBegin = (std::max)(static_cast<UINT64>(p) << kCoherencyPageShift, bOffBegin);
                const UINT64 pEnd = (std::min)((static_cast<UINT64>(p) + 1ull) << kCoherencyPageShift, bOffEnd);
                if (pEnd <= pBegin) {
                    continue;
                }
                UINT64 curHash = 0ull;
                if (!uma_root_detail::HashUmaBytesGuarded(
                        reinterpret_cast<const void*>(static_cast<uintptr_t>(entry.cpuBase + pBegin)),
                        static_cast<SIZE_T>(pEnd - pBegin), curHash)) {
                    blockReadFailed = true;
                    continue;
                }
                if (entry.pageHashValid[p] != 0u && entry.pageHashes[p] == curHash) {
                    continue;
                }
                blockDirty = true;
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

            if (fullAligned64k) {
                if (blockDirty || blockReadFailed) {
                    roBlk.kind = RoKind::Unarmed;
                    roBlk.cleanStreak = 0u;
                } else if (armedBeforeHash) {
                    const UINT64 afterRadix = radix.RangeMaxEpoch(blkPage64k, PoolEntryData::kRoBlockBytes);
                    bool stillClean = (afterRadix <= postArmRadixEpoch);
                    if (stillClean) {
                        if (candidateRo.kind == RoKind::Xmem) {
                            stillClean = roGuard.IsXmemMappedPageStillClean(
                                blkPage64k,
                                candidateRo.pfnSlot,
                                candidateRo.armedEpoch,
                                candidateRo.allocBaseOrPhysicalId,
                                candidateRo.sectionMapEpoch,
                                candidateRo.aliasCount,
                                candidateRo.aliasSetHash,
                                candidateRo.observedGlobalMapGen);
                        } else {
                            stillClean = roGuard.IsPrivatePageStillClean(
                                blkPage64k,
                                candidateRo.allocBaseOrPhysicalId,
                                candidateRo.armedEpoch);
                        }
                    }
                    if (stillClean) {
                        candidateRo.radixEpoch = postArmRadixEpoch;
                        candidateRo.cleanStreak = (std::max<uint8_t>)(roBlk.cleanStreak, 1u);
                        candidateRo.faultBackoff = roBlk.faultBackoff;
                        roBlk = candidateRo;
                    } else {
                        roBlk.kind = RoKind::Unarmed;
                        roBlk.cleanStreak = 0u;
                    }
                } else if (roBlk.cleanStreak < 255u) {
                    ++roBlk.cleanStreak;
                }
            }
        }
    }
    flushDirtyBatch();
}

bool UmaRootBufferPool::TryLookupCbvSpanCache(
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

void UmaRootBufferPool::RecordCbvSpanCache(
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

bool UmaRootBufferPool::ResolveCpuCbvFromUploadRing(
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

    // Destroy dropped COM segments after cbvMutex_ unlocks.
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedCbvRings;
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
        // Recycle one idle retired segment on the same device and shed any surplus idle segments.
        Microsoft::WRL::ComPtr<ID3D12Resource> recycledRing;
        UINT64 recycledBytes = 0ull;
        size_t writePos = 0u;
        for (size_t i = 0u; i < cbvRetiredSegments_.size(); ++i) {
            auto& seg = cbvRetiredSegments_[i];
            if (!seg.resource) {
                cbvRetiredBytes_ = (cbvRetiredBytes_ >= seg.sizeBytes) ? (cbvRetiredBytes_ - seg.sizeBytes) : 0ull;
                continue;
            }
            if (pc_compat::pool_core::IsComExclusivelyOwned(seg.resource.Get())) {
                if (!recycledRing && seg.sizeBytes >= paddedBytes) {
                    Microsoft::WRL::ComPtr<ID3D12Device> segDev;
                    if (SUCCEEDED(seg.resource->GetDevice(IID_PPV_ARGS(segDev.GetAddressOf()))) &&
                        segDev.Get() == device) {
                        recycledRing = std::move(seg.resource);
                        recycledBytes = seg.sizeBytes;
                        cbvRetiredBytes_ = (cbvRetiredBytes_ >= recycledBytes)
                            ? (cbvRetiredBytes_ - recycledBytes)
                            : 0ull;
                        continue;
                    }
                }
                cbvRetiredBytes_ = (cbvRetiredBytes_ >= seg.sizeBytes) ? (cbvRetiredBytes_ - seg.sizeBytes) : 0ull;
                try {
                    droppedCbvRings.push_back(std::move(seg.resource));
                } catch (...) {
                }
                continue;
            }
            if (writePos != i) {
                cbvRetiredSegments_[writePos] = std::move(seg);
            }
            ++writePos;
        }
        cbvRetiredSegments_.resize(writePos);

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
                constexpr UINT64 kMaxCbvRetireBytes = 16ull * 1024ull * 1024ull;
                while (cbvRetiredSegments_.size() > 4u ||
                       (cbvRetiredSegments_.size() > 1u && cbvRetiredBytes_ > kMaxCbvRetireBytes)) {
                    cbvRetiredBytes_ = (cbvRetiredBytes_ >= cbvRetiredSegments_.front().sizeBytes)
                        ? (cbvRetiredBytes_ - cbvRetiredSegments_.front().sizeBytes)
                        : 0ull;
                    try {
                        droppedCbvRings.push_back(std::move(cbvRetiredSegments_.front().resource));
                    } catch (...) {
                    }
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

        UINT64 segBytes = recycledBytes;
        Microsoft::WRL::ComPtr<ID3D12Resource> newRing = std::move(recycledRing);
        if (!newRing) {
            segBytes = (std::max)(kCbvRingSegmentBytes, paddedBytes);
            if (!CreateCommittedRootBuffer(
                    device, D3D12_HEAP_TYPE_UPLOAD, segBytes,
                    D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, newRing)) {
                return false;
            }
            pc_compat::pool_core::AttachVramBudgetTag(
                newRing.Get(), segBytes, pc_compat::pool_core::PoolBudgetKind::Staging);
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
    if (!pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuVa)),
            dst,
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

bool UmaRootBufferPool::FinalizeExistingEntryHit(
    const void* registryKey, UINT64 registryEpoch, ID3D12Device* device,
    UINT64 titleVa, UINT64 cpuVa, D3D12_ROOT_PARAMETER_TYPE paramType,
    UINT64 currentEpoch, const std::shared_ptr<PoolEntryData>& sp,
    ResolvedRootGpuVa& out, bool publishAlias) noexcept
{
    if (!sp || !sp->resource) return false;
    const UINT64 offset = cpuVa - sp->cpuBase;
    const UINT64 gpuMin = sp->gpuWrittenMinOffset.load(std::memory_order_acquire);
    if (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
        if ((cpuVa & 255ull) != 0ull) return false;
        if (offset < gpuMin && sp->writable && !sp->isDemandReserve) {
            const UINT64 committedBytes = ComputeCommittedBytesFromOffset(*sp, offset, (std::min)(sp->sizeBytes, gpuMin));
            if (committedBytes > 0ull && ResolveCpuCbvFromUploadRing(device, currentEpoch, cpuVa, committedBytes, out)) {
                return true;
            }
        }
    } else if (offset < gpuMin) {
        if (sp->writable && !sp->isDemandReserve) RefreshCpuUpdatedSrvRange(device, *sp, offset, gpuMin);
        if (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            LowerGpuWrittenOffset(*sp, offset & ~(kCoherencyPageBytes - 1ull));
        }
    }
    RecordAliasAndTls(registryKey, registryEpoch, device, titleVa, cpuVa, sp, currentEpoch, publishAlias);
    FillResolved(*sp, cpuVa, out);
    return true;
}

bool UmaRootBufferPool::TryLookupByCpuVaShared(
    ID3D12Device* device, UINT64 cpuVa, bool needWritable,
    UINT64 minRequiredBytes, UINT64 currentEpoch,
    std::shared_ptr<PoolEntryData>& outEntry, UINT64 srvMinLookahead) noexcept
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (ownerDevice_ != device) return false;
    const UINT64 maxSpecMerge = (srvMinLookahead > 0ull) ? ComputeMaxSpeculativeSrvMergeBytes() : 0ull;
    auto sp = FindLivePoolEntryLocked<decltype(entries_), std::shared_ptr<PoolEntryData>>(
        entries_, cpuVa, needWritable, minRequiredBytes, 0ull, currentEpoch,
        srvMinLookahead, maxSpecMerge, tileBytes_);
    if (!sp) return false;
    sp->lastUsedSeq.store(useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull, std::memory_order_relaxed);
    hits_.fetch_add(1ull, std::memory_order_relaxed);
    outEntry = std::move(sp);
    return true;
}

bool UmaRootBufferPool::TryFastLookupSharedEntry(
    ID3D12Device* device, UINT64 titleVa, bool needWritable,
    UINT64 minRequiredBytes, UINT64 alignMask, UINT64 currentEpoch,
    std::shared_ptr<PoolEntryData>& outEntry, UINT64& outCpuVa,
    UINT64 srvMinLookahead) noexcept
{
    outEntry.reset();
    outCpuVa = titleVa;
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (ownerDevice_ != device || entries_.empty()) return false;
    const UINT64 maxSpecMerge = (srvMinLookahead > 0ull) ? ComputeMaxSpeculativeSrvMergeBytes() : 0ull;
    std::shared_ptr<PoolEntryData> sp = FindLivePoolEntryLocked<decltype(entries_), std::shared_ptr<PoolEntryData>>(
        entries_, titleVa, needWritable, minRequiredBytes, alignMask, currentEpoch,
        srvMinLookahead, maxSpecMerge, tileBytes_);
    UINT64 resolvedCpuVa = titleVa;
    if (!sp && !aliasRanges_.empty()) {
        auto aliasNext = aliasRanges_.upper_bound(titleVa);
        if (aliasNext != aliasRanges_.begin()) {
            const auto& ar = std::prev(aliasNext)->second;
            if (titleVa >= ar.titleBase && titleVa <= ar.titleBase + ar.sizeBytes &&
                (ar.titleBase + ar.sizeBytes - titleVa) >= minRequiredBytes) {
                resolvedCpuVa = ar.cpuBase + (titleVa - ar.titleBase);
                sp = FindLivePoolEntryLocked<decltype(entries_), std::shared_ptr<PoolEntryData>>(
                    entries_, resolvedCpuVa, needWritable, minRequiredBytes, alignMask, currentEpoch,
                    srvMinLookahead, maxSpecMerge, tileBytes_);
            }
        }
    }
    if (!sp) return false;
    sp->lastUsedSeq.store(useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull, std::memory_order_relaxed);
    hits_.fetch_add(1ull, std::memory_order_relaxed);
    outEntry = std::move(sp);
    outCpuVa = resolvedCpuVa;
    return true;
}

void UmaRootBufferPool::RecordAliasAndTls(
    const void* registryKey,
    UINT64 registryEpoch,
    ID3D12Device* device,
    UINT64 titleVa,
    UINT64 cpuVa,
    const std::shared_ptr<PoolEntryData>& sp,
    UINT64 currentEpoch,
    bool publishAlias) noexcept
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
    auto* const setPtr = TlsSet::TryForAddress(this, titleVa, /*createIfMissing=*/true);
    if (!setPtr) {
        return;
    }
    auto& set = *setPtr;
    size_t targetWay = set.nextVictim & 1u;
    for (size_t w = 0u; w < 2u; ++w) {
        if (set.ways[w].pool == this && set.ways[w].titleBase == titleBase &&
            set.ways[w].device == device) {
            targetWay = w;
            break;
        }
    }
    set.nextVictim = static_cast<uint8_t>(targetWay ^ 1u);
    set.ways[targetWay] = TlsSet::Slot{
        this, registryKey, registryEpoch, device, currentEpoch,
        titleBase, mappedSize, mappedCpuBase, sp};
}

void UmaRootBufferPool::RetireEntryLocked(std::shared_ptr<PoolEntryData>&& victim) noexcept
{
    if (!victim) {
        return;
    }
    victim->evicted.store(true, std::memory_order_release);
    const UINT64 victimBytes =
        (victim->backingBytes != 0ull) ? victim->backingBytes : victim->sizeBytes;
    totalBytes_ = (totalBytes_ >= victimBytes) ? (totalBytes_ - victimBytes) : 0ull;
    if (victim->resource) {
        // When no concurrent reader holds victim and no command list keepAlive holds
        // the D3D12 resource, release it immediately to return L1 VRAM right away.
        if (victim.use_count() == 1 &&
            pc_compat::pool_core::IsComExclusivelyOwned(victim->resource.Get())) {
            victim.reset();
            return;
        }
        try {
            // The eviction flag prevents new lookups, but existing shared_ptr readers
            // may still be resolving or refreshing this entry. Never move its COM
            // pointer out from under them. The retired queue owns a separate ref.
            retiredEntries_.push_back(RetiredEntry{victim->resource, victimBytes});
            retiredBytes_ += victimBytes;
            if (retiredEntries_.size() >= 4u || retiredBytes_ > 4ull * 1024ull * 1024ull) {
                size_t writePos = 0u;
                for (size_t i = 0u; i < retiredEntries_.size(); ++i) {
                    auto& e = retiredEntries_[i];
                    if (!e.resource || pc_compat::pool_core::IsComExclusivelyOwned(e.resource.Get())) {
                        retiredBytes_ = (retiredBytes_ >= e.sizeBytes) ? (retiredBytes_ - e.sizeBytes) : 0ull;
                        continue;
                    }
                    if (writePos != i) {
                        retiredEntries_[writePos] = std::move(e);
                    }
                    ++writePos;
                }
                retiredEntries_.resize(writePos);
            }
            const UINT64 maxRetireBytes = (std::min)(maxPoolBytes_, 8ull * 1024ull * 1024ull);
            while (!retiredEntries_.empty() &&
                   (retiredEntries_.size() > kMaxRetiredHoldCount || retiredBytes_ > maxRetireBytes)) {
                retiredBytes_ = (retiredBytes_ >= retiredEntries_.front().sizeBytes)
                    ? (retiredBytes_ - retiredEntries_.front().sizeBytes)
                    : 0ull;
                retiredEntries_.erase(retiredEntries_.begin());
            }
        } catch (const std::bad_alloc&) {
        }
    }
}

void UmaRootBufferPool::RetireAllEntriesLocked() noexcept
{
    for (auto& kv : entries_) {
        RetireEntryLocked(std::move(kv.second));
    }
    entries_.clear();
    totalBytes_ = 0ull;
}

void UmaRootBufferPool::FillResolved(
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

bool UmaRootBufferPool::EnsureUploadPipelineLocked(ID3D12Device* device) noexcept
{
    const auto resetPipeline = [&]() noexcept {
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
    };
    if (uploadDevice_.Get() != device) resetPipeline();
    if (uploadQueue_ && uploadAllocator_ && uploadList_ && uploadFence_) return true;

    D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_COPY;
    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = listType;
    if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(uploadQueue_.GetAddressOf()))) || !uploadQueue_) {
        listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qDesc.Type = listType;
        if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(uploadQueue_.GetAddressOf()))) || !uploadQueue_) {
            return false;
        }
    }
    if (FAILED(device->CreateCommandAllocator(listType, IID_PPV_ARGS(uploadAllocator_.GetAddressOf()))) || !uploadAllocator_ ||
        FAILED(device->CreateCommandList(0u, listType, uploadAllocator_.Get(), nullptr, IID_PPV_ARGS(uploadList_.GetAddressOf()))) ||
        !uploadList_ || FAILED(uploadList_->Close()) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(uploadFence_.GetAddressOf()))) || !uploadFence_) {
        resetPipeline();
        return false;
    }
    if (!uploadEvent_) uploadEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uploadDevice_ = device;
    uploadFenceValue_ = 0ull;
    return true;
}

bool UmaRootBufferPool::EnsureStagingLocked(ID3D12Device* device, UINT64 requiredBytes) noexcept
{
    if (uploadStaging_ && uploadStagingMapped_ && uploadStagingCapacity_ >= requiredBytes) return true;
    UINT64 allocBytes = (std::max)(requiredBytes, 256ull * 1024ull);
    if (allocBytes <= kMaxPersistentStagingBytes) allocBytes = std::bit_ceil(allocBytes);
    Microsoft::WRL::ComPtr<ID3D12Resource> newStaging;
    if (!CreateCommittedRootBuffer(
            device, D3D12_HEAP_TYPE_UPLOAD, allocBytes,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, newStaging)) {
        return false;
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0u, 0u};
    if (FAILED(newStaging->Map(0u, &noRead, &mapped)) || !mapped) return false;
    pc_compat::pool_core::AttachVramBudgetTag(
        newStaging.Get(), allocBytes, pc_compat::pool_core::PoolBudgetKind::Staging);
    if (uploadStaging_ && uploadStagingMapped_) {
        const D3D12_RANGE emptyRange{0u, 0u};
        uploadStaging_->Unmap(0u, &emptyRange);
    }
    uploadStaging_ = std::move(newStaging);
    uploadStagingMapped_ = mapped;
    uploadStagingCapacity_ = allocBytes;
    return true;
}

bool UmaRootBufferPool::UploadUmaSlices(
    ID3D12Device* device, ID3D12Resource* destBuffer,
    UINT64 chunkCpuBase, std::span<const UploadSlice> slices) noexcept
{
    if (!device || !destBuffer || slices.empty()) return false;
    UINT64 totalUploadBytes = 0ull;
    for (const auto& s : slices) totalUploadBytes += s.bytes;
    if (totalUploadBytes == 0ull) return false;

    std::lock_guard<std::mutex> lock(uploadMutex_);
    if (!EnsureUploadPipelineLocked(device) || !EnsureStagingLocked(device, totalUploadBytes)) return false;
    auto* mapped = static_cast<unsigned char*>(uploadStagingMapped_);
    UINT64 stagingOffset = 0ull;
    for (const auto& s : slices) {
        if (!pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                reinterpret_cast<const void*>(static_cast<uintptr_t>(chunkCpuBase + s.offset)),
                mapped + stagingOffset, static_cast<SIZE_T>(s.bytes))) {
            return false;
        }
        stagingOffset += s.bytes;
    }
    if (FAILED(uploadAllocator_->Reset()) || FAILED(uploadList_->Reset(uploadAllocator_.Get(), nullptr))) return false;
    stagingOffset = 0ull;
    for (const auto& s : slices) {
        uploadList_->CopyBufferRegion(destBuffer, s.offset, uploadStaging_.Get(), stagingOffset, s.bytes);
        stagingOffset += s.bytes;
    }
    if (FAILED(uploadList_->Close())) return false;
    ID3D12CommandList* lists[1]{uploadList_.Get()};
    uploadQueue_->ExecuteCommandLists(1u, lists);
    const UINT64 target = ++uploadFenceValue_;
    if (FAILED(uploadQueue_->Signal(uploadFence_.Get(), target))) return false;
    const bool waitOk = SUCCEEDED(pc_compat::WaitForFenceWithEvent(uploadFence_.Get(), target, uploadEvent_, INFINITE));
    // Shed oversized (> kMaxPersistentStagingBytes) synchronous staging immediately once the GPU copy finishes.
    if (waitOk && uploadStaging_ && uploadStagingCapacity_ > kMaxPersistentStagingBytes) {
        if (uploadStagingMapped_) {
            const D3D12_RANGE emptyRange{0u, 0u};
            uploadStaging_->Unmap(0u, &emptyRange);
            uploadStagingMapped_ = nullptr;
        }
        uploadStaging_.Reset();
        uploadStagingCapacity_ = 0ull;
    }
    return waitOk;
}

HRESULT ComputePipelineRegistry::Register(
    const void* titlePipeline,
    std::shared_ptr<const Entry> entry,
    ComputePsv0Counts psv0) noexcept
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

std::shared_ptr<const ComputePipelineRegistry::Entry> ComputePipelineRegistry::Find(const void* titlePipeline) const noexcept
{
    if (!titlePipeline) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(titlePipeline);
    return it == entries_.end() ? nullptr : it->second;
}

void ComputePipelineRegistry::Unregister(const void* titlePipeline) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.erase(titlePipeline);
}

HRESULT ComputePipelineRegistry::AttachTranslatedOverlay(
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
        it->second = std::move(updated);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

void ComputePipelineRegistry::Clear() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    umaRootBufferPool_.Clear();
}

void SnapshotUmaRootPoolGlobalDiag(
    UINT64& activeEntries,
    UINT64& activeBytes,
    UINT64& retiredEntries,
    UINT64& retiredBytes,
    UINT64& misses,
    UINT64& evictions,
    UINT64& inFlightEvictions) noexcept
{
    activeEntries = g_runtimeOccupancy.activeEntries.load(std::memory_order_relaxed);
    activeBytes = g_runtimeOccupancy.activeBytes.load(std::memory_order_relaxed);
    retiredEntries = g_runtimeOccupancy.retiredEntries.load(std::memory_order_relaxed);
    retiredBytes = g_runtimeOccupancy.retiredBytes.load(std::memory_order_relaxed);
    misses = g_umaRootDiag.misses.load(std::memory_order_relaxed);
    evictions = g_umaRootDiag.evictions.load(std::memory_order_relaxed);
    inFlightEvictions = g_umaRootDiag.inFlightEvictions.load(std::memory_order_relaxed);
}

UINT64 SweepIdleUmaRootPoolsToBudget(bool trimActiveToBudget, UINT64 pressureTargetBytes) noexcept
{
    const auto fn = g_sweepRuntimePoolsFn.load(std::memory_order_acquire);
    return fn ? fn(trimActiveToBudget, pressureTargetBytes) : 0ull;
}

} // namespace pc_compat::scarlett_compute
