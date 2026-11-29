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

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "view_reconcile/half_views_types.h"

namespace pc_compat::translated_shader_cache {

enum class Stage : uint32_t {
    Pixel = 0u,
    Vertex = 1u,
    Compute = 5u,
    Mesh = 13u,
};

// Compute passes eligible for clean-room indirect lighting and volumetric
// inscattering compensation when BVH ray-tracing writes are not active.
enum class AmbientPassRole : uint8_t {
    None = 0u,
    ScreenSpaceRadiance = 1u,    // CS_CacheScreenSpaceRadiance
    ScreenProbesResolve = 2u,    // CS_ScreenProbes_TemporalResolve
    VolumetricInscattering = 3u, // CS_AccumulateLocalLightInscatteringVolume
};

[[nodiscard]] inline AmbientPassRole DetectAmbientPassRoleFromName(std::string_view text) noexcept
{
    if (text.empty()) {
        return AmbientPassRole::None;
    }
    if (text.find("CS_ScreenProbes_TemporalResolve") != std::string_view::npos) {
        return AmbientPassRole::ScreenProbesResolve;
    }
    if (text.find("CS_CacheScreenSpaceRadiance") != std::string_view::npos) {
        return AmbientPassRole::ScreenSpaceRadiance;
    }
    if (text.find("CS_AccumulateLocalLightInscatteringVolume") != std::string_view::npos) {
        return AmbientPassRole::VolumetricInscattering;
    }
    return AmbientPassRole::None;
}

[[nodiscard]] inline AmbientPassRole DetectAmbientPassRoleFromBytes(
    const void* data, size_t byteLength) noexcept
{
    if (!data || byteLength < 27u) {
        return AmbientPassRole::None;
    }
    constexpr size_t kMaxScanBytes = 4u * 1024u * 1024u;
    const size_t clampedLen = (byteLength > kMaxScanBytes) ? kMaxScanBytes : byteLength;
    return DetectAmbientPassRoleFromName(
        std::string_view(static_cast<const char*>(data), clampedLen));
}

inline constexpr uint32_t kFormatVersion = 1u;
inline constexpr uint32_t kTableSpanRecordVersion = 2u;
inline constexpr uint32_t kHalfViewsRecordVersion = pc_compat::kHalfViewsRecordVersion;
inline constexpr uint32_t kPackHeaderBytes = 48u;
inline constexpr uint32_t kPackIndexEntryBytes = 68u;
inline constexpr uint32_t kRecordHeaderBytes = 108u;
inline constexpr uint32_t kMaxRecordBytes = 8u * 1024u * 1024u;
inline constexpr uint32_t kMaxUserDataDwords = 64u;
inline constexpr uint32_t kUserDataSpace = 0u;
inline constexpr uint32_t kSamplerSpace = 0u;
inline constexpr uint32_t kRootDescriptorSpace = 1u;
inline constexpr uint8_t kMinSyntheticRootSlot = 252u;
inline constexpr uint8_t kSlotStridesRegister = 255u;
inline constexpr uint8_t kSlotTableStridesRegister = 252u;
inline constexpr uint8_t kSlotMemoryRegister = 254u;
inline constexpr uint8_t kSlotFaultsRegister = 253u;
inline constexpr uint32_t kStrideTableDwords = 1u << 21u;

// Verified PCSH v2 flat GPU address-space directory ABI (kFeatSlotMemory).
// t254 (space 1): 2^21 entries x 8 bytes covering 128 GiB in 64 KiB pages.
// Each entry is {copyIndexAndFlags, byteOffsetInCopy} where copyIndex==0 maps
// to slot 0 (null raw UAV) at heap offset kUserMemoryBase, 1..4095 map to
// numbered backing copies at kUserMemoryBase + copyIndex, and bit 31 marks
// read-only pages (stores dropped to null view).
// u253 (space 1): 4096 dwords fault ring (dword 0 sink, dwords 1..4095 missing pages).
inline constexpr uint32_t kMemoryPageBytes = 65536u;
inline constexpr uint32_t kMemoryPageDirectoryPages = 1u << 21u;
inline constexpr uint32_t kMemoryPageDirectoryEntryBytes = 8u;
inline constexpr uint64_t kMemoryPageDirectoryBytes =
    uint64_t{kMemoryPageDirectoryPages} * kMemoryPageDirectoryEntryBytes;
inline constexpr uint32_t kMemoryReadOnlyFlag = 1u << 31u;
inline constexpr uint32_t kMemoryCopyIndexMask = ~kMemoryReadOnlyFlag;
inline constexpr uint32_t kMemoryMaxCopies = (1u << 12u) - 1u;
inline constexpr uint32_t kMemoryFaultBufferDwords = 4096u;
inline constexpr uint64_t kMemoryFaultBufferBytes =
    uint64_t{kMemoryFaultBufferDwords} * sizeof(uint32_t);

// PCSH feature_mask bits.
inline constexpr uint32_t kFeatSlotStrides       = 1u << 0u;
inline constexpr uint32_t kFeatSlotTableStrides  = 1u << 1u;
inline constexpr uint32_t kFeatSlotMemory        = 1u << 2u;
inline constexpr uint32_t kFeatSpecialUserData   = 1u << 3u;
inline constexpr uint32_t kFeatRootIndexedViews  = 1u << 4u;
inline constexpr uint32_t kFeatDirectHeap        = 1u << 5u;
inline constexpr uint32_t kFeatStaticSamplers    = 1u << 6u;
inline constexpr uint32_t kFeatRootDescriptors   = 1u << 7u;
inline constexpr uint32_t kFeatWaveOps           = 1u << 8u;
inline constexpr uint32_t kFeatHalfViews         = pc_compat::kHalfViewsFeatureBit;

// Features requiring auxiliary host buffers not yet wired in the standard fast path.
inline constexpr uint32_t kDefaultRejectFeatureMask =
    kFeatSlotStrides | kFeatSlotTableStrides | kFeatSlotMemory |
    kFeatSpecialUserData | kFeatRootIndexedViews | kFeatHalfViews;

// Permits stride tables (t255/t252) while keeping flat GPU memory/fault slots
// (kFeatSlotMemory: t254/u253) and root-indexed views gated.
// Permits kFeatSpecialUserData (0x101..0x108), unlocking the 28 0x08 Compute
// shaders in shaders_rtx4070.pcshp while keeping the 111 0x0C SlotMemory
// shaders rejected until flat GPU memory support lands.
inline constexpr uint32_t kRejectFeatureMaskWithStrides =
    kDefaultRejectFeatureMask & ~(kFeatSlotStrides | kFeatSlotTableStrides | kFeatSpecialUserData);

// Opt-in masks for callers that establish verified page directory / fault
// bindings (kFeatSlotMemory) and/or bind-time root-indexed descriptor resolution
// (kFeatRootIndexedViews). Never use unconditionally without runtime support.
inline constexpr uint32_t kRejectFeatureMaskWithMemory =
    kRejectFeatureMaskWithStrides & ~kFeatSlotMemory;
inline constexpr uint32_t kRejectFeatureMaskWithRootIndexedViews =
    kRejectFeatureMaskWithStrides & ~kFeatRootIndexedViews;
inline constexpr uint32_t kRejectFeatureMaskWithMemoryAndRootIndexedViews =
    kRejectFeatureMaskWithStrides & ~(kFeatSlotMemory | kFeatRootIndexedViews);

// Explicit opt-in gates for kFeatSlotMemory and kFeatRootIndexedViews.
// kFeatSlotMemory defaults ON (override with PC_COMPAT_D3D12_SLOT_MEMORY=0)
// so translated shaders using the page directory run even while BVH writes are off.
[[nodiscard]] inline bool SlotMemoryOptInEnabledByEnv() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_SLOT_MEMORY", value, static_cast<DWORD>(std::size(value)));
        return !(len == 1u && value[0] == L'0');
    }();
    return enabled;
}

[[nodiscard]] inline bool RootIndexedViewsOptInEnabledByEnv() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_ROOT_INDEXED_VIEWS", value, static_cast<DWORD>(std::size(value)));
        return len == 1u && value[0] == L'1';
    }();
    return enabled;
}

// Default ON: defer native ID3D12PipelineState creation and warm PipelineLibrary
// Load*Pipeline calls until first bind so tens of thousands of unused title PSOs
// do not pin gigabytes of driver state in private commit.
// Override with PC_COMPAT_D3D12_LAZY_TRANSLATED_PSO=0.
[[nodiscard]] inline bool LazyTranslatedPsoEnabled() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_LAZY_TRANSLATED_PSO", value, static_cast<DWORD>(std::size(value)));
        return !(len == 1u && value[0] == L'0');
    }();
    return enabled;
}

// Optional override: compile graphics/mesh cold misses synchronously on first bind
// (default OFF; disk PipelineLibrary cache hits always resolve inline in <1ms).
[[nodiscard]] inline bool LazyTranslatedPsoSyncOnFirstBind() noexcept
{
    static const bool syncOnBind = []() noexcept {
        wchar_t value[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_LAZY_PSO_SYNC_ON_BIND", value, static_cast<DWORD>(std::size(value)));
        return len == 1u && value[0] == L'1';
    }();
    return syncOnBind;
}

// Optional override: compile compute cold misses asynchronously on first bind
// (default OFF so first compute dispatch never skips; disk cache hits always resolve inline).
[[nodiscard]] inline bool LazyComputePsoAsyncOnMiss() noexcept
{
    static const bool asyncOnMiss = []() noexcept {
        wchar_t value[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_LAZY_COMPUTE_ASYNC", value, static_cast<DWORD>(std::size(value)));
        return len == 1u && value[0] == L'1';
    }();
    return asyncOnMiss;
}

// Root parameter kind values serialized in PCSH UserData entries.
inline constexpr uint8_t kRootKindConstants = 0u;
inline constexpr uint8_t kRootKindDescriptor = 1u;
inline constexpr uint8_t kRootKindTable = 3u;
inline constexpr uint8_t kRootKindOther = 255u;

// Special kRootKindOther user-data codes (PCSH kFeatSpecialUserData).
inline constexpr uint32_t kUserMemoryBase       = 0x100u;
inline constexpr uint32_t kUserViewAddressLo    = 0x101u;
inline constexpr uint32_t kUserViewAddressHi    = 0x102u;
inline constexpr uint32_t kUserViewBias         = 0x103u;
inline constexpr uint32_t kUserRootAddressLo    = 0x104u;
inline constexpr uint32_t kUserRootAddressHi    = 0x105u;
inline constexpr uint32_t kUserDispatchThreadsX = 0x106u;
inline constexpr uint32_t kUserNanSlot          = 0x107u;
inline constexpr uint32_t kUserBvhEmpty         = 0x108u;

struct PackHeader {
    uint32_t version = 0u;
    uint32_t entryCount = 0u;
    uint32_t targetFlags = 0u;
    uint32_t viewHeapLimit = 0u;
    uint32_t rawViewsBase = 0u;
    uint64_t indexOffset = 0ull;
    uint64_t payloadOffset = 0ull;

    [[nodiscard]] uint32_t MaxWave() const noexcept { return (targetFlags >> 8u) & 0xFFu; }
    [[nodiscard]] bool IsRdna() const noexcept { return (targetFlags & 1u) != 0u; }
    [[nodiscard]] bool IsValidated() const noexcept { return (targetFlags & 2u) != 0u; }
    [[nodiscard]] bool HasHalfViews() const noexcept
    {
        return (targetFlags & pc_compat::kHalfViewsTargetFlag) != 0u;
    }
};

struct PackIndexEntry {
    std::array<uint8_t, 32> sourceSha256{};
    std::array<uint8_t, 16> sourceDxbcHash{};
    uint32_t stage = 0u;
    uint32_t featureMask = 0u;
    uint64_t recordOffset = 0ull;
    uint32_t recordSize = 0u;
};

struct UserDataEntry {
    uint32_t index = 0u;
    uint8_t slot = 0u;
    uint8_t rootKind = 0u;
    uint32_t otherCode = 0u;
    uint32_t dword = 0u;
};

struct StaticSamplerSpec {
    uint32_t filter = 0u;
    uint32_t address[3]{1u, 1u, 1u};
    float mipLodBias = 0.0f;
    uint32_t maxAnisotropy = 1u;
    uint32_t comparison = 4u;
    uint32_t border = 0u;
    float minLod = 0.0f;
    float maxLod = 0.0f;
};

struct RootIndexedViewSpec {
    uint8_t tableSlot = 0u;
    uint8_t constantSlot = 0u;
    uint8_t shift = 0u;
    uint32_t constantDword = 0u;
    uint32_t byteOffset = 0u;
};

struct TranslatedTableSpan {
    uint8_t slot = 0u;
    bool hasCbv = false;
    uint32_t descriptors = 0u;
};

struct TranslatedShaderRecord {
    Stage stage = Stage::Compute;
    uint32_t targetFlags = 0u;
    uint32_t viewHeapLimit = 0u;
    uint32_t rawViewsBase = 0u;
    uint32_t userDataDwords = 0u;
    uint32_t featureMask = 0u;
    std::array<uint8_t, 32> sourceSha256{};
    std::array<uint8_t, 16> sourceDxbcHash{};
    std::vector<UserDataEntry> userData;
    std::vector<StaticSamplerSpec> staticSamplers;
    std::vector<uint8_t> rootCbvs;
    std::vector<uint8_t> rootSrvs;
    std::vector<uint8_t> rootUavs;
    std::vector<RootIndexedViewSpec> rootIndexedViews;
    std::vector<uint8_t> dxil;
    std::vector<TranslatedTableSpan> tableSpans;
    std::vector<pc_compat::HalfViewPlace> halfViews;
};

struct DesktopRootDescriptorBind {
    uint32_t desktopParamIndex = 0u;
    uint8_t titleSlot = 0u;
    D3D12_ROOT_PARAMETER_TYPE paramType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    bool boundedTable = false;
};

// Compact per-stage binding plan retained on the PSO after DXIL is released.
struct TranslatedStagePlan {
    Stage stage = Stage::Compute;
    uint32_t desktopUserDataParamIndex = 0u;
    uint32_t userDataDwords = 0u;
    uint32_t featureMask = 0u;
    std::vector<UserDataEntry> userData;
    std::vector<TranslatedTableSpan> tableSpans;
    std::vector<RootIndexedViewSpec> rootIndexedViews;
    std::vector<pc_compat::HalfViewPlace> halfViews;

    [[nodiscard]] TranslatedTableSpan TableSpan(uint8_t slot) const noexcept
    {
        for (const auto& span : tableSpans) {
            if (span.slot == slot) {
                return span;
            }
        }
        return {};
    }

    [[nodiscard]] bool HasRootIndexedViews() const noexcept
    {
        return !rootIndexedViews.empty();
    }

    [[nodiscard]] bool HasHalfViews() const noexcept
    {
        return !halfViews.empty();
    }

    [[nodiscard]] bool UsesSpecialUserData(uint32_t code) const noexcept
    {
        for (const auto& u : userData) {
            if (u.rootKind == kRootKindOther && u.otherCode == code) {
                return true;
            }
        }
        return false;
    }

    // Evaluates the view-heap descriptor offset relative to table base for one
    // RootIndexedViewSpec using 32-bit wrapping byte-offset arithmetic (32B/view).
    [[nodiscard]] static constexpr uint32_t EvaluateRootIndexedDescriptorIndex(
        const RootIndexedViewSpec& spec, uint32_t constantValue) noexcept
    {
        const uint32_t shift = static_cast<uint32_t>(spec.shift) & 31u;
        const uint32_t byteAddr = spec.byteOffset + (constantValue << shift);
        return byteAddr / 32u;
    }

    template <typename GetConstFn>
    [[nodiscard]] bool CollectRootIndexedDescriptorIndices(
        uint8_t tableSlot,
        GetConstFn&& getConstDword,
        std::vector<uint32_t>& outIndices,
        uint32_t* outRequiredSpan = nullptr,
        uint8_t* outFailedConstSlot = nullptr) const noexcept
    try
    {
        outIndices.clear();
        uint32_t requiredSpan = TableSpan(tableSlot).descriptors;
        for (const auto& spec : rootIndexedViews) {
            if (spec.tableSlot != tableSlot) {
                continue;
            }
            uint32_t constVal = 0u;
            if (!getConstDword(spec.constantSlot, spec.constantDword, constVal)) {
                if (outFailedConstSlot) {
                    *outFailedConstSlot = spec.constantSlot;
                }
                return false;
            }
            const uint32_t descIndex = EvaluateRootIndexedDescriptorIndex(spec, constVal);
            outIndices.push_back(descIndex);
            if (descIndex < (std::numeric_limits<uint32_t>::max)()) {
                requiredSpan = (std::max)(requiredSpan, descIndex + 1u);
            }
        }
        std::sort(outIndices.begin(), outIndices.end());
        outIndices.erase(std::unique(outIndices.begin(), outIndices.end()), outIndices.end());
        if (outRequiredSpan) {
            *outRequiredSpan = requiredSpan;
        }
        return true;
    }
    catch (...) {
        outIndices.clear();
        return false;
    }
};

inline TranslatedStagePlan MakeTranslatedStagePlan(TranslatedShaderRecord& record, uint32_t param) noexcept
{
    return {record.stage, param, record.userDataDwords, record.featureMask,
            std::move(record.userData), std::move(record.tableSpans),
            std::move(record.rootIndexedViews), std::move(record.halfViews)};
}

struct TranslatedStrideBindings {
    uint32_t slotStridesParamIndex = UINT_MAX;
    uint32_t slotTableStridesParamIndex = UINT_MAX;

    [[nodiscard]] bool Required() const noexcept
    {
        return slotStridesParamIndex != UINT_MAX || slotTableStridesParamIndex != UINT_MAX;
    }
};

struct alignas(8) PageDirectoryEntry {
    uint32_t copyIndexAndFlags = 0u;
    uint32_t byteOffsetInCopy = 0u;
};
static_assert(sizeof(PageDirectoryEntry) == kMemoryPageDirectoryEntryBytes);

[[nodiscard]] inline constexpr PageDirectoryEntry EncodePageDirectoryEntry(
    uint32_t copyIndex1Based, uint32_t byteOffsetInCopy, bool readOnly) noexcept
{
    const uint32_t clampedCopy = copyIndex1Based & kMemoryCopyIndexMask;
    return PageDirectoryEntry{
        clampedCopy | (readOnly ? kMemoryReadOnlyFlag : 0u),
        byteOffsetInCopy};
}

[[nodiscard]] inline constexpr uint32_t DecodePageDirectoryCopyIndex(uint32_t copyIndexAndFlags) noexcept
{
    return copyIndexAndFlags & kMemoryCopyIndexMask;
}

[[nodiscard]] inline constexpr bool IsPageDirectoryEntryReadOnly(uint32_t copyIndexAndFlags) noexcept
{
    return (copyIndexAndFlags & kMemoryReadOnlyFlag) != 0u;
}

struct TranslatedMemoryBindings {
    uint32_t slotMemoryParamIndex = UINT_MAX;
    uint32_t slotFaultsParamIndex = UINT_MAX;
    bool usesMemoryBaseUserData = false;
    bool usesViewAddressUserData = false;
    bool usesRootAddressUserData = false;
    bool usesDispatchThreadsXUserData = false;

    [[nodiscard]] bool HasDirectory() const noexcept { return slotMemoryParamIndex != UINT_MAX; }
    [[nodiscard]] bool HasFaults() const noexcept { return slotFaultsParamIndex != UINT_MAX; }
    [[nodiscard]] bool Required() const noexcept
    {
        return HasDirectory() || HasFaults() || usesMemoryBaseUserData;
    }
    [[nodiscard]] bool IsContractComplete() const noexcept
    {
        return !Required() || (HasDirectory() && usesMemoryBaseUserData);
    }
    [[nodiscard]] bool IsAddressBuilder() const noexcept { return Required() && usesRootAddressUserData; }
    [[nodiscard]] bool IsAddressWalker() const noexcept
    {
        return Required() && usesViewAddressUserData && !usesRootAddressUserData;
    }
};

// Runtime binding payload supplied by draw/dispatch callers for kFeatSlotMemory shaders.
struct TranslatedPageDirectoryBinding {
    D3D12_GPU_VIRTUAL_ADDRESS pageDirectoryVa = 0ull;
    UINT64 pageDirectoryBytes = 0ull;
    D3D12_GPU_VIRTUAL_ADDRESS faultBufferVa = 0ull;
    UINT64 faultBufferBytes = 0ull;
    uint32_t memoryHeapBaseSlot = 0u;
    uint32_t memoryHeapSlotCount = 0u;
    uint32_t populatedCopyCount = 0u;
    uint32_t populatedPageCount = 0u;
    bool ready = false;

    [[nodiscard]] bool Satisfies(const TranslatedMemoryBindings& req, uint32_t viewHeapSize) const noexcept
    {
        if (!req.Required()) {
            return true;
        }
        if (!ready || !req.IsContractComplete()) {
            return false;
        }
        if (req.HasDirectory() &&
            (pageDirectoryVa == 0ull || (pageDirectoryVa & 3ull) != 0ull ||
             pageDirectoryBytes < kMemoryPageDirectoryBytes)) {
            return false;
        }
        if (req.HasFaults() &&
            (faultBufferVa == 0ull || (faultBufferVa & 3ull) != 0ull ||
             faultBufferBytes < kMemoryFaultBufferBytes)) {
            return false;
        }
        if (req.usesMemoryBaseUserData &&
            (memoryHeapSlotCount < 2u ||
             uint64_t{memoryHeapBaseSlot} + uint64_t{memoryHeapSlotCount} > uint64_t{viewHeapSize})) {
            return false;
        }
        return true;
    }
};

// Page-directory and fault-buffer backing resource snapshot.
// Production kFeatSlotMemory execution requires populated copies, populated
// page entries, synced GPU directory state, and a contiguous raw-UAV heap run
// (slot 0 = null raw UAV, slots 1..N = backing copies).
struct TranslatedPageDirectoryResources {
    Microsoft::WRL::ComPtr<ID3D12Resource> directoryBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultReadbackBuffer;
    D3D12_GPU_VIRTUAL_ADDRESS directoryVa = 0ull;
    D3D12_GPU_VIRTUAL_ADDRESS faultVa = 0ull;
    uint32_t populatedCopyCount = 0u;
    uint32_t populatedPageCount = 0u;
    bool gpuDirectorySynced = false;

    [[nodiscard]] bool Valid() const noexcept
    {
        return directoryBuffer != nullptr && faultBuffer != nullptr &&
               directoryVa != 0ull && faultVa != 0ull;
    }

    [[nodiscard]] bool HasPopulatedBacking() const noexcept
    {
        return Valid() && populatedCopyCount > 0u &&
               populatedPageCount > 0u && gpuDirectorySynced;
    }

    [[nodiscard]] TranslatedPageDirectoryBinding BuildBinding(
        uint32_t memoryHeapBaseSlot,
        uint32_t memoryHeapSlotCount,
        bool ready) const noexcept
    {
        TranslatedPageDirectoryBinding b{};
        if (!Valid()) {
            return b;
        }
        b.pageDirectoryVa = directoryVa;
        b.pageDirectoryBytes = kMemoryPageDirectoryBytes;
        b.faultBufferVa = faultVa;
        b.faultBufferBytes = kMemoryFaultBufferBytes;
        b.memoryHeapBaseSlot = memoryHeapBaseSlot;
        b.memoryHeapSlotCount = memoryHeapSlotCount;
        b.populatedCopyCount = populatedCopyCount;
        b.populatedPageCount = populatedPageCount;
        b.ready = ready && HasPopulatedBacking() && memoryHeapSlotCount >= 2u;
        return b;
    }
};

// Diagnostic empty-baseline allocator only. Never use an all-zero page
// directory to activate kFeatSlotMemory in production; use
// pc_compat::ScarlettTranslatedPageDirectory instead.
inline std::shared_ptr<const TranslatedPageDirectoryResources> AcquireEmptyPageDirectoryResources(
    ID3D12Device* device) noexcept
try
{
    if (!device) {
        return {};
    }
    static std::mutex mutex;
    static ID3D12Device* cachedDevice = nullptr;
    static std::weak_ptr<const TranslatedPageDirectoryResources> cachedResources;
    const std::lock_guard guard(mutex);
    if (cachedDevice == device) {
        if (auto existing = cachedResources.lock()) {
            return existing;
        }
    }
    auto res = std::make_shared<TranslatedPageDirectoryResources>();
    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    uploadHeap.CreationNodeMask = 1u;
    uploadHeap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC dirDesc{};
    dirDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    dirDesc.Width = kMemoryPageDirectoryBytes;
    dirDesc.Height = 1u;
    dirDesc.DepthOrArraySize = 1u;
    dirDesc.MipLevels = 1u;
    dirDesc.SampleDesc.Count = 1u;
    dirDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(
            &uploadHeap, D3D12_HEAP_FLAG_NONE, &dirDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(res->directoryBuffer.GetAddressOf()))) ||
        !res->directoryBuffer) {
        return {};
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0u, 0u};
    if (FAILED(res->directoryBuffer->Map(0u, &noRead, &mapped)) || !mapped) {
        return {};
    }
    std::memset(mapped, 0, static_cast<size_t>(dirDesc.Width));
    res->directoryBuffer->Unmap(0u, nullptr);
    res->directoryVa = res->directoryBuffer->GetGPUVirtualAddress();

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    defaultHeap.CreationNodeMask = 1u;
    defaultHeap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC faultDesc{};
    faultDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    faultDesc.Width = kMemoryFaultBufferBytes;
    faultDesc.Height = 1u;
    faultDesc.DepthOrArraySize = 1u;
    faultDesc.MipLevels = 1u;
    faultDesc.SampleDesc.Count = 1u;
    faultDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    faultDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &faultDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(res->faultBuffer.GetAddressOf()))) ||
        !res->faultBuffer) {
        return {};
    }
    res->faultVa = res->faultBuffer->GetGPUVirtualAddress();
    if (!res->Valid()) {
        return {};
    }
    cachedResources = res;
    cachedDevice = device;
    return res;
}
catch (...) {
    return {};
}

using StrideBuffer = Microsoft::WRL::ComPtr<ID3D12Resource>;

inline std::shared_ptr<const StrideBuffer> AcquireZeroStrideBuffer(ID3D12Device* device) noexcept
try
{
    if (!device) {
        return {};
    }
    // Compute plans retain the allocation without extending the life of
    // the device globally. The full ABI table covers shader-clamped indices.
    static std::mutex mutex;
    static ID3D12Device* cachedDevice = nullptr;
    static std::weak_ptr<const StrideBuffer> cachedBuffer;
    const std::lock_guard guard(mutex);
    if (cachedDevice == device) {
        if (auto existing = cachedBuffer.lock()) {
            return existing;
        }
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = UINT64{kStrideTableDwords} * sizeof(uint32_t);
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto buffer = std::make_shared<StrideBuffer>();
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(buffer->GetAddressOf())))) {
        return {};
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0u, 0u};
    if (FAILED((*buffer)->Map(0u, &noRead, &mapped)) || !mapped) {
        return {};
    }
    std::memset(mapped, 0, static_cast<size_t>(desc.Width));
    (*buffer)->Unmap(0u, nullptr);
    cachedBuffer = buffer;
    cachedDevice = device;
    return buffer;
}
catch (...) {
    return {};
}

struct TranslatedComputePlan {
    TranslatedStagePlan cs{};
    std::vector<DesktopRootDescriptorBind> rootDescriptors;
    uint32_t featureMask = 0u;
    uint32_t viewHeapLimit = 0u;
    uint32_t rawViewsBase = 0u;
    std::array<uint32_t, 3> threadGroupDimensions{};
    std::array<uint8_t, 32> sourceSha256{};
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    std::shared_ptr<const StrideBuffer> zeroStrideBuffer;
    AmbientPassRole ambientRole = AmbientPassRole::None;
};

struct TranslatedGraphicsPlan {
    struct InputElement {
        UINT inputSlot = 0u;
        UINT alignedByteOffset = 0u;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        D3D12_INPUT_CLASSIFICATION slotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    };
    TranslatedStagePlan vs{};
    bool hasPs = false;
    TranslatedStagePlan ps{};
    std::vector<DesktopRootDescriptorBind> rootDescriptors;
    [[nodiscard]] wchar_t PipelineCacheTag() const noexcept
    {
        const bool hasBounded = std::any_of(rootDescriptors.begin(), rootDescriptors.end(),
            [](const auto& bind) { return bind.boundedTable; });
        if (!hasMs) {
            return hasBounded ? L'V' : L'G';
        }
        return hasBounded ? L'B' : L'M';
    }
    uint32_t featureMask = 0u;
    uint32_t viewHeapLimit = 0u;
    bool hasMs = false;
    TranslatedStagePlan ms{};
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    std::array<uint8_t, 32> primarySha256{};
    std::array<uint8_t, 32> psSha256{};
    uint32_t rawViewsBase = 0u;
    UINT numRenderTargets = 0u;
    std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvFormats{};
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    UINT sampleCount = 1u;
    std::vector<InputElement> inputElements;
};

struct PipelineLibraryHooks {
    HRESULT (*tryLoadCompute)(void* ctx, const wchar_t* name,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out) noexcept = nullptr;
    HRESULT (*tryLoadGraphics)(void* ctx, const wchar_t* name,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID iid, void** out) noexcept = nullptr;
    HRESULT (*tryLoadStream)(void* ctx, const wchar_t* name,
        const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid, void** out) noexcept = nullptr;
    void (*storePipeline)(void* ctx, const wchar_t* name, ID3D12PipelineState* pso) noexcept = nullptr;
    void* context = nullptr;
};

struct ShaderAuditEntry {
    std::array<uint8_t, 32> sourceSha256{};
    Stage stage = Stage::Compute;
    uint32_t featureMask = 0u;
    uint32_t rejectedFeatureBits = 0u;
    uint32_t hitCount = 0u;
    bool foundInPack = false;
};

struct MeshShaderPair {
    std::array<uint8_t, 32> mesh{};
    std::array<uint8_t, 32> pixel{};
    bool operator==(const MeshShaderPair&) const = default;
};

struct CacheTelemetrySnapshot {
    bool packLoaded = false;
    uint32_t entryCount = 0u;
    uint32_t targetMaxWave = 0u;
    uint32_t viewHeapLimit = 0u;
    uint32_t rawViewsBase = 0u;
    uint64_t lookupHits = 0ull;
    uint64_t lookupMisses = 0ull;
    uint64_t rejectedByFeatureMask = 0ull;
    uint64_t bytesRead = 0ull;
    uint64_t computePsoCreated = 0ull;
    uint64_t computePsoFailed = 0ull;
    uint64_t graphicsPsoCreated = 0ull;
    uint64_t graphicsPsoFailed = 0ull;
    uint64_t meshPsoCreated = 0ull;
    uint64_t meshPsoFailed = 0ull;
    uint64_t libraryCacheHits = 0ull;
    uint64_t msSchedAttempts = 0ull;
    uint64_t gfxSchedRejAs = 0ull;
    uint64_t gfxSchedRejStage = 0ull;
    uint64_t gfxSchedRejDepthBounds = 0ull;
    uint64_t gfxSchedRejParse = 0ull;
    uint64_t gfxSchedRejPackMiss = 0ull;
    uint64_t gfxSchedRejPrep = 0ull;
    uint64_t eagerRegistered = 0ull;
    uint64_t lazyRegistered = 0ull;
    uint64_t lazyMaterialized = 0ull;
    uint64_t lazyCacheHits = 0ull;
    uint64_t lazyDedupHits = 0ull;
    uint64_t findPackMisses = 0ull;
    uint64_t findFeatureRejects = 0ull;
    uint64_t rejectedSlotMemory = 0ull;
    uint64_t rejectedRootIndexedViews = 0ull;
    uint64_t rejectedOtherFeature = 0ull;
    uint64_t distinctRejectedSlotMemory = 0ull;
    uint64_t distinctRejectedRootIndexedViews = 0ull;
    uint64_t distinctPackMisses = 0ull;
};

namespace detail {

inline UINT InputElementFormatByteSize(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16u;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12u;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return 8u;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
        return 4u;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return 2u;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return 1u;
    default:
        return 0u;
    }
}

inline void PopulatePlanInputElements(
    const D3D12_INPUT_LAYOUT_DESC& layout,
    std::vector<TranslatedGraphicsPlan::InputElement>& out)
{
    out.clear();
    if (layout.NumElements == 0u || !layout.pInputElementDescs) {
        return;
    }
    out.reserve(layout.NumElements);
    std::array<UINT, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> runningOffset{};
    for (UINT i = 0u; i < layout.NumElements; ++i) {
        const auto& e = layout.pInputElementDescs[i];
        const UINT elemBytes = InputElementFormatByteSize(e.Format);
        UINT resolvedOffset = e.AlignedByteOffset;
        if (resolvedOffset == D3D12_APPEND_ALIGNED_ELEMENT) {
            const UINT baseOffset = (e.InputSlot < runningOffset.size())
                ? runningOffset[e.InputSlot]
                : 0u;
            // D3D12 aligns APPEND_ALIGNED_ELEMENT up to min(4, max(1, elemBytes)).
            const UINT align = (elemBytes >= 4u) ? 4u : ((elemBytes >= 2u) ? 2u : 1u);
            const UINT rem = baseOffset % align;
            resolvedOffset = (rem == 0u) ? baseOffset : (baseOffset + (align - rem));
        }
        out.push_back(TranslatedGraphicsPlan::InputElement{
            e.InputSlot,
            resolvedOffset,
            e.Format,
            e.InputSlotClass});
        if (e.InputSlot < runningOffset.size()) {
            runningOffset[e.InputSlot] = resolvedOffset + elemBytes;
        }
    }
}

inline bool IsIntegerDxgiFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
}

// Console hardware ignores blend state on integer render targets, while Desktop D3D12
// rejects pipelines that leave BlendEnable=TRUE on integer RTV formats.
inline void SanitizeIntegerRtBlend(D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    const UINT count = (std::min)(desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    if (count == 0u) {
        return;
    }
    const bool indep = (desc.BlendState.IndependentBlendEnable != FALSE);
    bool needsFix = false;
    for (UINT i = 0u; i < count; ++i) {
        const UINT srcIdx = indep ? i : 0u;
        if (IsIntegerDxgiFormat(desc.RTVFormats[i]) &&
            desc.BlendState.RenderTarget[srcIdx].BlendEnable != FALSE) {
            needsFix = true;
            break;
        }
    }
    if (!needsFix) {
        return;
    }
    if (!indep) {
        desc.BlendState.IndependentBlendEnable = TRUE;
        for (UINT i = 1u; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            desc.BlendState.RenderTarget[i] = desc.BlendState.RenderTarget[0];
        }
    }
    for (UINT i = 0u; i < count; ++i) {
        if (IsIntegerDxgiFormat(desc.RTVFormats[i])) {
            desc.BlendState.RenderTarget[i].BlendEnable = FALSE;
        }
    }
}

// Console hardware supports Scarlett-specific PrimitiveTopologyType values
// (e.g. 17=RECT, 19=QUAD) or leaves UNDEFINED (0), which Desktop D3D12 rejects
// with ERROR #673 (E_INVALIDARG). Map any value outside [POINT..PATCH] to TRIANGLE.
inline D3D12_PRIMITIVE_TOPOLOGY_TYPE SanitizeGraphicsPrimitiveTopologyType(
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType) noexcept
{
    const UINT raw = static_cast<UINT>(topologyType);
    if (raw < static_cast<UINT>(D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT) ||
        raw > static_cast<UINT>(D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH)) {
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
    return topologyType;
}

inline uint64_t Fnv1a64Update(uint64_t h, const void* data, size_t len) noexcept
{
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0u; i < len; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}

inline uint64_t HashGraphicsFixedState(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    bool depthBoundsTestEnable = false) noexcept
{
    uint64_t h = 14695981039346656037ull;
    h = Fnv1a64Update(h, &desc.BlendState, sizeof(desc.BlendState));
    h = Fnv1a64Update(h, &desc.SampleMask, sizeof(desc.SampleMask));
    h = Fnv1a64Update(h, &desc.RasterizerState, sizeof(desc.RasterizerState));
    h = Fnv1a64Update(h, &desc.DepthStencilState, sizeof(desc.DepthStencilState));
    h = Fnv1a64Update(h, &desc.IBStripCutValue, sizeof(desc.IBStripCutValue));
    const D3D12_PRIMITIVE_TOPOLOGY_TYPE sanitizedTopology =
        SanitizeGraphicsPrimitiveTopologyType(desc.PrimitiveTopologyType);
    h = Fnv1a64Update(h, &sanitizedTopology, sizeof(sanitizedTopology));
    h = Fnv1a64Update(h, &desc.NumRenderTargets, sizeof(desc.NumRenderTargets));
    h = Fnv1a64Update(h, desc.RTVFormats, sizeof(desc.RTVFormats));
    h = Fnv1a64Update(h, &desc.DSVFormat, sizeof(desc.DSVFormat));
    h = Fnv1a64Update(h, &desc.SampleDesc, sizeof(desc.SampleDesc));
    h = Fnv1a64Update(h, &desc.NodeMask, sizeof(desc.NodeMask));
    h = Fnv1a64Update(h, &desc.Flags, sizeof(desc.Flags));
    h = Fnv1a64Update(h, &desc.InputLayout.NumElements, sizeof(desc.InputLayout.NumElements));
    for (UINT i = 0u; i < desc.InputLayout.NumElements && desc.InputLayout.pInputElementDescs; ++i) {
        const auto& e = desc.InputLayout.pInputElementDescs[i];
        if (e.SemanticName) {
            h = Fnv1a64Update(h, e.SemanticName, std::strlen(e.SemanticName));
        }
        h = Fnv1a64Update(h, &e.SemanticIndex, sizeof(e.SemanticIndex));
        h = Fnv1a64Update(h, &e.Format, sizeof(e.Format));
        h = Fnv1a64Update(h, &e.InputSlot, sizeof(e.InputSlot));
        h = Fnv1a64Update(h, &e.AlignedByteOffset, sizeof(e.AlignedByteOffset));
        h = Fnv1a64Update(h, &e.InputSlotClass, sizeof(e.InputSlotClass));
        h = Fnv1a64Update(h, &e.InstanceDataStepRate, sizeof(e.InstanceDataStepRate));
    }
    if (depthBoundsTestEnable) {
        const uint8_t dbt = 1u;
        h = Fnv1a64Update(h, &dbt, sizeof(dbt));
    }
    return h;
}

inline void FormatPsoCacheKeyName(
    wchar_t (&out)[96],
    wchar_t tag,
    const std::array<uint8_t, 32>& shaA,
    const std::array<uint8_t, 32>* shaB,
    uint64_t stateHash) noexcept
{
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    size_t pos = 0u;
    out[pos++] = tag;
    out[pos++] = L'_';
    for (size_t i = 0u; i < 16u; ++i) {
        out[pos++] = kHex[shaA[i] >> 4u];
        out[pos++] = kHex[shaA[i] & 0xFu];
    }
    if (shaB) {
        out[pos++] = L'_';
        for (size_t i = 0u; i < 16u; ++i) {
            out[pos++] = kHex[(*shaB)[i] >> 4u];
            out[pos++] = kHex[(*shaB)[i] & 0xFu];
        }
    }
    out[pos++] = L'_';
    for (int shift = 60; shift >= 0; shift -= 4) {
        out[pos++] = kHex[(stateHash >> shift) & 0xFu];
    }
    out[pos] = L'\0';
}

inline uint32_t ReadU32(const uint8_t* p) noexcept
{
    uint32_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint64_t ReadU64(const uint8_t* p) noexcept
{
    uint64_t v = 0ull;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline float ReadF32(const uint8_t* p) noexcept
{
    float v = 0.0f;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

// Self-contained FIPS 180-4 SHA-256 (zero external crypto or bridge lib dependency).
inline void ComputeSha256(const void* data, size_t len, std::array<uint8_t, 32>& out) noexcept
{
    static constexpr uint32_t kRound[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    const auto rotr = [](uint32_t x, uint32_t n) noexcept { return (x >> n) | (x << (32u - n)); };
    const auto compress = [&](const uint8_t block[64]) noexcept {
        uint32_t w[64]{};
        for (uint32_t i = 0u; i < 16u; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4u]) << 24u) |
                   (static_cast<uint32_t>(block[i * 4u + 1u]) << 16u) |
                   (static_cast<uint32_t>(block[i * 4u + 2u]) << 8u) |
                   static_cast<uint32_t>(block[i * 4u + 3u]);
        }
        for (uint32_t i = 16u; i < 64u; ++i) {
            const uint32_t s0 = rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
            const uint32_t s1 = rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
            w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (uint32_t i = 0u; i < 64u; ++i) {
            const uint32_t s1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + s1 + ch + kRound[i] + w[i];
            const uint32_t s0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = s0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t pos = 0u;
    while (len - pos >= 64u) {
        compress(bytes + pos);
        pos += 64u;
    }
    uint8_t tail[128]{};
    const size_t rem = len - pos;
    if (rem > 0u) {
        std::memcpy(tail, bytes + pos, rem);
    }
    tail[rem] = 0x80u;
    const size_t padLen = (rem < 56u) ? 64u : 128u;
    const uint64_t bitLen = static_cast<uint64_t>(len) * 8ull;
    for (uint32_t i = 0u; i < 8u; ++i) {
        tail[padLen - 1u - i] = static_cast<uint8_t>((bitLen >> (8u * i)) & 0xFFu);
    }
    compress(tail);
    if (padLen == 128u) {
        compress(tail + 64u);
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        out[i * 4u] = static_cast<uint8_t>(h[i] >> 24u);
        out[i * 4u + 1u] = static_cast<uint8_t>((h[i] >> 16u) & 0xFFu);
        out[i * 4u + 2u] = static_cast<uint8_t>((h[i] >> 8u) & 0xFFu);
        out[i * 4u + 3u] = static_cast<uint8_t>(h[i] & 0xFFu);
    }
}

inline bool ReadExactAtOffset(HANDLE file, uint64_t offset, void* dst, uint32_t byteCount) noexcept
{
    if (file == INVALID_HANDLE_VALUE || (!dst && byteCount != 0u)) {
        return false;
    }
    auto* out = static_cast<uint8_t*>(dst);
    uint32_t remaining = byteCount;
    uint64_t curOffset = offset;
    while (remaining > 0u) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(curOffset & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(curOffset >> 32u);
        DWORD got = 0u;
        if (!ReadFile(file, out, remaining, &got, &ov) || got == 0u) {
            return false;
        }
        out += got;
        curOffset += got;
        remaining -= got;
    }
    return true;
}

inline bool ValidateDxilContainerStage(std::span<const uint8_t> dxil, Stage expected) noexcept
{
    if (dxil.size() < 32u || std::memcmp(dxil.data(), "DXBC", 4u) != 0) {
        return false;
    }
    const uint32_t totalSize = ReadU32(dxil.data() + 24u);
    const uint32_t partCount = ReadU32(dxil.data() + 28u);
    if (ReadU32(dxil.data() + 20u) != 1u || totalSize != dxil.size() ||
        partCount == 0u || partCount > 64u ||
        static_cast<size_t>(partCount) > (dxil.size() - 32u) / 4u) {
        return false;
    }
    const size_t tableEnd = 32u + 4u * static_cast<size_t>(partCount);
    for (uint32_t i = 0u; i < partCount; ++i) {
        const size_t off = ReadU32(dxil.data() + 32u + 4u * i);
        if (off < tableEnd || off > dxil.size() - 8u) {
            return false;
        }
        const uint32_t size = ReadU32(dxil.data() + off + 4u);
        const size_t payload = off + 8u;
        if (size > dxil.size() - payload) {
            return false;
        }
        if (std::memcmp(dxil.data() + off, "DXIL", 4u) == 0) {
            if (size < 24u || std::memcmp(dxil.data() + payload + 8u, "DXIL", 4u) != 0) {
                return false;
            }
            const uint32_t progKind = ReadU32(dxil.data() + payload) >> 16u;
            return progKind == static_cast<uint32_t>(expected);
        }
    }
    return false;
}

// Extracts compute shader [numthreads(x,y,z)] from DXIL PSV0 PSVRuntimeInfo2.
inline std::array<uint32_t, 3> ParseComputeDxilPsv0ThreadGroupDimensions(
    std::span<const uint8_t> dxil) noexcept
{
    if (dxil.size() < 32u || std::memcmp(dxil.data(), "DXBC", 4u) != 0) {
        return {};
    }
    const uint32_t partCount = ReadU32(dxil.data() + 28u);
    if (partCount == 0u || partCount > 64u ||
        static_cast<size_t>(partCount) > (dxil.size() - 32u) / 4u) {
        return {};
    }
    const size_t tableEnd = 32u + 4u * static_cast<size_t>(partCount);
    for (uint32_t i = 0u; i < partCount; ++i) {
        const size_t off = ReadU32(dxil.data() + 32u + 4u * i);
        if (off < tableEnd || off > dxil.size() - 8u) {
            continue;
        }
        const uint32_t size = ReadU32(dxil.data() + off + 4u);
        const size_t payload = off + 8u;
        if (size > dxil.size() - payload) {
            continue;
        }
        if (std::memcmp(dxil.data() + off, "PSV0", 4u) == 0 && size >= 52u) {
            const uint32_t infoSize = ReadU32(dxil.data() + payload);
            if (infoSize >= 48u && static_cast<size_t>(infoSize) <= size - 4u) {
                const uint8_t* info = dxil.data() + payload + 4u;
                if (info[24] == static_cast<uint8_t>(Stage::Compute)) {
                    const uint32_t tx = ReadU32(info + 36u);
                    const uint32_t ty = ReadU32(info + 40u);
                    const uint32_t tz = ReadU32(info + 44u);
                    if (tx > 0u && ty > 0u && tz > 0u) {
                        return {tx, ty, tz};
                    }
                }
            }
            break;
        }
    }
    return {};
}

// Resolves the exact D3D12 primitive topology type declared by a DXIL Mesh Shader
// (from its PSV0 PSVRuntimeInfo1.MeshOutputTopology byte) so CreatePipelineState
// and ID3D12PipelineLibrary1::LoadPipeline always agree on topology.
inline D3D12_PRIMITIVE_TOPOLOGY_TYPE ResolveMeshOutputTopologyType(
    std::span<const uint8_t> dxil,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE fallback) noexcept
{
    if (dxil.size() >= 32u && std::memcmp(dxil.data(), "DXBC", 4u) == 0) {
        const uint32_t partCount = ReadU32(dxil.data() + 28u);
        if (partCount > 0u && partCount <= 64u &&
            static_cast<size_t>(partCount) <= (dxil.size() - 32u) / 4u) {
            const size_t tableEnd = 32u + 4u * static_cast<size_t>(partCount);
            for (uint32_t i = 0u; i < partCount; ++i) {
                const size_t off = ReadU32(dxil.data() + 32u + 4u * i);
                if (off < tableEnd || off > dxil.size() - 8u) {
                    continue;
                }
                const uint32_t size = ReadU32(dxil.data() + off + 4u);
                const size_t payload = off + 8u;
                if (size > dxil.size() - payload) {
                    continue;
                }
                if (std::memcmp(dxil.data() + off, "PSV0", 4u) == 0 && size >= 32u) {
                    const uint32_t infoSize = ReadU32(dxil.data() + payload);
                    if (infoSize >= 28u && static_cast<size_t>(infoSize) <= size - 4u) {
                        const uint8_t* info = dxil.data() + payload + 4u;
                        if (info[24] == static_cast<uint8_t>(Stage::Mesh)) {
                            const uint8_t meshOutTopo = info[27];
                            if (meshOutTopo == 1u) {
                                return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
                            }
                            if (meshOutTopo == 2u) {
                                return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
    if (fallback == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ||
        fallback == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) {
        return fallback;
    }
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
}

inline bool ParsePcshRecord(std::span<const uint8_t> raw, Stage expectedStage,
                            TranslatedShaderRecord& out) noexcept
try
{
    out = {};
    if (raw.size() < kRecordHeaderBytes || std::memcmp(raw.data(), "PCSH", 4u) != 0) {
        return false;
    }
    const uint8_t* p = raw.data();
    const uint32_t version = ReadU32(p + 4u);
    const uint32_t stageVal = ReadU32(p + 8u);
    if ((version != kFormatVersion &&
         version != kTableSpanRecordVersion &&
         version != kHalfViewsRecordVersion) ||
        stageVal != static_cast<uint32_t>(expectedStage)) {
        return false;
    }
    out.stage = expectedStage;
    out.targetFlags = ReadU32(p + 12u);
    out.viewHeapLimit = ReadU32(p + 16u);
    out.rawViewsBase = ReadU32(p + 20u);
    out.userDataDwords = ReadU32(p + 24u);
    const uint32_t udCount = ReadU32(p + 28u);
    const uint32_t sampCount = ReadU32(p + 32u);
    const uint32_t cbvCount = ReadU32(p + 36u);
    const uint32_t srvCount = ReadU32(p + 40u);
    const uint32_t uavCount = ReadU32(p + 44u);
    const uint32_t rivCount = ReadU32(p + 48u);
    const uint32_t dxilSize = ReadU32(p + 52u);
    std::memcpy(out.sourceSha256.data(), p + 56u, 32u);
    std::memcpy(out.sourceDxbcHash.data(), p + 88u, 16u);
    out.featureMask = ReadU32(p + 104u);

    if (out.userDataDwords > kMaxUserDataDwords || udCount > 256u || sampCount > 128u ||
        cbvCount > 64u || srvCount > 64u || uavCount > 64u || rivCount > 128u ||
        dxilSize < 32u || dxilSize > kMaxRecordBytes) {
        return false;
    }
    const size_t rootBytes = static_cast<size_t>(cbvCount) + srvCount + uavCount;
    const size_t rootPad = (4u - (rootBytes % 4u)) % 4u;
    const size_t expectedBytes =
        static_cast<size_t>(kRecordHeaderBytes) +
        static_cast<size_t>(udCount) * 16u +
        static_cast<size_t>(sampCount) * 40u +
        rootBytes + rootPad +
        static_cast<size_t>(rivCount) * 12u +
        static_cast<size_t>(dxilSize);
    if (expectedBytes > raw.size()) {
        return false;
    }
    const size_t spanBytes = raw.size() - expectedBytes;
    if (version == kHalfViewsRecordVersion) {
        if ((out.featureMask & kFeatHalfViews) == 0u ||
            spanBytes < 8u || (spanBytes % 8u) != 0u) {
            return false;
        }
    } else if ((out.featureMask & kFeatHalfViews) != 0u ||
               (version == kFormatVersion && spanBytes != 0u) ||
               spanBytes % 8u != 0u || spanBytes / 8u > 256u) {
        return false;
    }

    size_t off = kRecordHeaderBytes;
    out.userData.resize(udCount);
    for (uint32_t i = 0u; i < udCount; ++i) {
        auto& u = out.userData[i];
        u.index = ReadU32(p + off);
        u.slot = p[off + 4u];
        u.rootKind = p[off + 5u];
        u.otherCode = ReadU32(p + off + 8u);
        u.dword = ReadU32(p + off + 12u);
        off += 16u;
        if (u.index >= kMaxUserDataDwords) {
            return false;
        }
    }

    out.staticSamplers.resize(sampCount);
    for (uint32_t i = 0u; i < sampCount; ++i) {
        auto& s = out.staticSamplers[i];
        s.filter = ReadU32(p + off);
        s.address[0] = ReadU32(p + off + 4u);
        s.address[1] = ReadU32(p + off + 8u);
        s.address[2] = ReadU32(p + off + 12u);
        s.mipLodBias = ReadF32(p + off + 16u);
        s.maxAnisotropy = ReadU32(p + off + 20u);
        s.comparison = ReadU32(p + off + 24u);
        s.border = ReadU32(p + off + 28u);
        s.minLod = ReadF32(p + off + 32u);
        s.maxLod = ReadF32(p + off + 36u);
        off += 40u;
    }

    out.rootCbvs.assign(p + off, p + off + cbvCount);
    off += cbvCount;
    out.rootSrvs.assign(p + off, p + off + srvCount);
    off += srvCount;
    out.rootUavs.assign(p + off, p + off + uavCount);
    off += uavCount + rootPad;

    out.rootIndexedViews.resize(rivCount);
    for (uint32_t i = 0u; i < rivCount; ++i) {
        auto& v = out.rootIndexedViews[i];
        v.tableSlot = p[off];
        v.constantSlot = p[off + 1u];
        v.shift = p[off + 2u];
        v.constantDword = ReadU32(p + off + 4u);
        v.byteOffset = ReadU32(p + off + 8u);
        off += 12u;
    }

    out.dxil.assign(p + off, p + off + dxilSize);
    if (version == kHalfViewsRecordVersion) {
        std::vector<pc_compat::HalfViewPcshTableSpan> parsedSpans;
        if (!pc_compat::ParsePcshV3Trailer(raw.subspan(expectedBytes), parsedSpans, out.halfViews)) {
            out = {};
            return false;
        }
        out.tableSpans.reserve(parsedSpans.size());
        for (const auto& s : parsedSpans) {
            out.tableSpans.push_back({s.slot, s.hasCbv, s.descriptors});
        }
    } else {
        for (off = expectedBytes; off < raw.size(); off += 8u) {
            const UINT count = ReadU32(p + off + 4u);
            if (p[off + 1u] > 1u || p[off + 2u] != 0u || p[off + 3u] != 0u || count == 0u ||
                (!out.tableSpans.empty() && out.tableSpans.back().slot >= p[off])) {
                return false;
            }
            out.tableSpans.push_back({p[off], p[off + 1u] != 0u, count});
        }
    }
    if (!ValidateDxilContainerStage(out.dxil, expectedStage)) {
        out = {};
        return false;
    }
    return true;
}
catch (...) {
    out = {};
    return false;
}

// Dynamically calls System32d3d12.dll!D3D12SerializeVersionedRootSignature
// (zero static d3d12.lib import, zero recursion into d3d12_xs.dll).
inline HRESULT SerializeVersionedRootSignatureSystem32(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
    ID3DBlob** blob,
    ID3DBlob** errorBlob) noexcept
{
    if (!blob) {
        return E_POINTER;
    }
    *blob = nullptr;
    if (errorBlob) {
        *errorBlob = nullptr;
    }
    static const PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE s_fn = []() noexcept
        -> PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE {
        constexpr wchar_t kSuffix[] = L"\\d3d12.dll";
        wchar_t path[MAX_PATH]{};
        const UINT dirLen = GetSystemDirectoryW(path, ARRAYSIZE(path));
        if (dirLen == 0u || dirLen > ARRAYSIZE(path) - ARRAYSIZE(kSuffix)) {
            return nullptr;
        }
        std::memcpy(path + dirLen, kSuffix, sizeof(kSuffix));
        // Keep System32d3d12.dll pinned for process lifetime to avoid repeated Load/Free.
        const HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) {
            return nullptr;
        }
        return std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
            GetProcAddress(mod, "D3D12SerializeVersionedRootSignature"));
    }();
    if (!s_fn) {
        return E_FAIL;
    }
    return s_fn(desc, blob, errorBlob);
}

inline bool DeviceSupportsSm66(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
        return false;
    }
    return static_cast<UINT>(sm.HighestShaderModel) >= static_cast<UINT>(D3D_SHADER_MODEL_6_6);
}

inline bool DeviceSupportsAnisoPointMip(ID3D12Device* device) noexcept
{
    if (!device) {
        return false;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 opts{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &opts, sizeof(opts)))) {
        return false;
    }
    return opts.AnisoFilterWithPointMipSupported != FALSE;
}

inline std::wstring ResolveDefaultPackPath() noexcept
try
{
    auto isExistingFile = [](const std::wstring& candidate) noexcept -> bool {
        const DWORD attrs = GetFileAttributesW(candidate.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
    };
    wchar_t buf[32768]{};
    const DWORD packLen = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK", buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (packLen > 0u && packLen < ARRAYSIZE(buf)) {
        std::wstring p(buf, packLen);
        if (isExistingFile(p)) {
            return p;
        }
        return {};
    }
    const DWORD dirLen = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_SHADER_CACHE_DIR", buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (dirLen > 0u && dirLen < ARRAYSIZE(buf)) {
        std::wstring p(buf, dirLen);
        if (!p.empty() && p.back() != L'\\' && p.back() != L'/') {
            p += L'\\';
        }
        p += L"shaders_rtx4070.pcshp";
        if (isExistingFile(p)) {
            return p;
        }
        return {};
    }
    static const int kModuleAnchor = 0;
    HMODULE hMod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&kModuleAnchor),
            &hMod) &&
        hMod != nullptr) {
        const DWORD modLen = GetModuleFileNameW(hMod, buf, static_cast<DWORD>(ARRAYSIZE(buf)));
        if (modLen > 0u && modLen < ARRAYSIZE(buf)) {
            const std::wstring modPath(buf, modLen);
            const size_t slash = modPath.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                const std::wstring dllDir = modPath.substr(0u, slash);
                const size_t parentSlash = dllDir.find_last_of(L"\\/");
                std::wstring candidateA;
                if (parentSlash != std::wstring::npos) {
                    candidateA = dllDir.substr(0u, parentSlash) +
                                 L"\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
                } else {
                    candidateA = dllDir +
                                 L"\\..\\cache\\translated_shaders_rtx4070\\shaders_rtx4070.pcshp";
                }
                if (isExistingFile(candidateA)) {
                    return candidateA;
                }
                const std::wstring candidateB = dllDir + L"\\shaders_rtx4070.pcshp";
                if (isExistingFile(candidateB)) {
                    return candidateB;
                }
            }
        }
    }
    return {};
}
catch (...) {
    return {};
}

} // namespace detail

struct StageSynthesisInput {
    const TranslatedShaderRecord* record = nullptr;
    D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_ALL;
};

// Synthesizes the SM 6.6 bindless Desktop root signature matching one or more
// translated shader stages (CS alone, or VS + optional PS).
inline HRESULT SynthesizeTranslatedRootSignatureWithStrides(
    ID3D12Device* device,
    std::span<const StageSynthesisInput> stages,
    bool allowInputAssembler,
    std::vector<DesktopRootDescriptorBind>& outRootDescriptors,
    ID3D12RootSignature** outRootSig,
    TranslatedStrideBindings* strides,
    TranslatedMemoryBindings* memory = nullptr) noexcept
try
{
    outRootDescriptors.clear();
    if (strides) {
        *strides = {};
    }
    if (memory) {
        *memory = {};
    }
    if (!outRootSig) {
        return E_POINTER;
    }
    *outRootSig = nullptr;
    if (!device || stages.empty()) {
        return E_INVALIDARG;
    }
    if (!detail::DeviceSupportsSm66(device)) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    TranslatedMemoryBindings detectedMemory{};
    std::vector<D3D12_ROOT_PARAMETER1> params;
    params.reserve(stages.size() + 8u);
    for (const auto& s : stages) {
        if (!s.record) {
            return E_INVALIDARG;
        }
        for (const auto& u : s.record->userData) {
            if (u.rootKind != kRootKindOther) {
                continue;
            }
            if (u.otherCode == kUserMemoryBase) {
                detectedMemory.usesMemoryBaseUserData = true;
            } else if (u.otherCode == kUserViewAddressLo || u.otherCode == kUserViewAddressHi) {
                detectedMemory.usesViewAddressUserData = true;
            } else if (u.otherCode == kUserRootAddressLo || u.otherCode == kUserRootAddressHi) {
                detectedMemory.usesRootAddressUserData = true;
            } else if (u.otherCode == kUserDispatchThreadsX) {
                detectedMemory.usesDispatchThreadsXUserData = true;
            }
        }
        D3D12_ROOT_PARAMETER1 rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp.Constants.ShaderRegister = 0u;
        rp.Constants.RegisterSpace = kUserDataSpace;
        rp.Constants.Num32BitValues = (std::max)(s.record->userDataDwords, 1u);
        rp.ShaderVisibility = s.visibility;
        params.push_back(rp);
    }

    struct RootViewKey {
        uint8_t slot = 0u;
        uint8_t kind = 0u; // 0=CBV, 1=SRV, 2=UAV
        bool operator<(const RootViewKey& o) const noexcept
        {
            return slot != o.slot ? slot < o.slot : kind < o.kind;
        }
        bool operator==(const RootViewKey& o) const noexcept = default;
    };
    std::vector<RootViewKey> views;
    for (const auto& s : stages) {
        for (uint8_t r : s.record->rootCbvs) {
            views.push_back({r, 0u});
        }
        for (uint8_t r : s.record->rootSrvs) {
            views.push_back({r, 1u});
        }
        if (strides && (s.record->featureMask & kFeatSlotStrides) != 0u) {
            views.push_back({kSlotStridesRegister, 1u});
        }
        if (strides && (s.record->featureMask & kFeatSlotTableStrides) != 0u) {
            views.push_back({kSlotTableStridesRegister, 1u});
        }
        for (uint8_t r : s.record->rootUavs) {
            views.push_back({r, 2u});
        }
    }
    std::sort(views.begin(), views.end());
    views.erase(std::unique(views.begin(), views.end()), views.end());

    const bool anyStageHasMemoryFeature = std::any_of(stages.begin(), stages.end(),
        [](const StageSynthesisInput& stage) noexcept {
            return (stage.record->featureMask & kFeatSlotMemory) != 0u;
        });
    const bool anyMemoryView = std::any_of(views.begin(), views.end(),
        [](const RootViewKey& v) noexcept {
            return (v.kind == 1u && v.slot == kSlotMemoryRegister) ||
                   (v.kind == 2u && v.slot == kSlotFaultsRegister);
        });
    if ((anyStageHasMemoryFeature || anyMemoryView || detectedMemory.usesMemoryBaseUserData) &&
        !memory) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    // Bound all non-synthetic graphics (VS and MS) root SRVs/UAVs behind 1-view
    // descriptor tables so out-of-bounds buffer fetches return 0 instead of faulting GPU VA.
    const bool graphicsPipeline = std::any_of(stages.begin(), stages.end(),
        [](const StageSynthesisInput& stage) {
            return stage.record->stage == Stage::Mesh || stage.record->stage == Stage::Vertex;
        });
    std::vector<D3D12_DESCRIPTOR_RANGE1> boundedRanges;
    boundedRanges.reserve(graphicsPipeline ? views.size() : 0u);
    for (const auto& v : views) {
        const uint32_t desktopParamIndex = static_cast<uint32_t>(params.size());
        const D3D12_ROOT_PARAMETER_TYPE ptype =
            v.kind == 1u ? D3D12_ROOT_PARAMETER_TYPE_SRV
                         : (v.kind == 2u ? D3D12_ROOT_PARAMETER_TYPE_UAV : D3D12_ROOT_PARAMETER_TYPE_CBV);
        D3D12_ROOT_PARAMETER1 rp{};
        const bool bounded = graphicsPipeline && v.slot < kMinSyntheticRootSlot &&
            (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV || ptype == D3D12_ROOT_PARAMETER_TYPE_UAV);
        if (bounded) {
            // A raw descriptor needs its byte range enforced on the host GPU.
            const auto rangeType = ptype == D3D12_ROOT_PARAMETER_TYPE_UAV
                ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            boundedRanges.push_back({rangeType, 1u, v.slot, kRootDescriptorSpace,
                D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE |
                    D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0u});
            rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp.DescriptorTable = {1u, &boundedRanges.back()};
        } else {
            rp.ParameterType = ptype;
            rp.Descriptor.ShaderRegister = static_cast<UINT>(v.slot);
            rp.Descriptor.RegisterSpace = kRootDescriptorSpace;
            rp.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
        }
        rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(rp);
        if (strides && v.kind == 1u && v.slot == kSlotStridesRegister) {
            strides->slotStridesParamIndex = desktopParamIndex;
        } else if (strides && v.kind == 1u && v.slot == kSlotTableStridesRegister) {
            strides->slotTableStridesParamIndex = desktopParamIndex;
        } else if (memory && v.kind == 1u && v.slot == kSlotMemoryRegister) {
            detectedMemory.slotMemoryParamIndex = desktopParamIndex;
        } else if (memory && v.kind == 2u && v.slot == kSlotFaultsRegister) {
            detectedMemory.slotFaultsParamIndex = desktopParamIndex;
        } else {
            outRootDescriptors.push_back({desktopParamIndex, v.slot, ptype, bounded});
        }
    }
    if (memory) {
        if ((anyStageHasMemoryFeature || anyMemoryView || detectedMemory.usesMemoryBaseUserData) &&
            !detectedMemory.IsContractComplete()) {
            outRootDescriptors.clear();
            return DXGI_ERROR_UNSUPPORTED;
        }
        *memory = detectedMemory;
    }

    const bool anisoPointMip = detail::DeviceSupportsAnisoPointMip(device);
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    for (const auto& s : stages) {
        for (size_t n = 0u; n < s.record->staticSamplers.size(); ++n) {
            const auto& d = s.record->staticSamplers[n];
            uint32_t filter = d.filter;
            if (!anisoPointMip && (filter & ~0x180u) == 0x54u) {
                filter |= 1u;
            }
            D3D12_STATIC_SAMPLER_DESC sd{};
            sd.Filter = static_cast<D3D12_FILTER>(filter);
            sd.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[0]);
            sd.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[1]);
            sd.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[2]);
            sd.MipLODBias = d.mipLodBias;
            sd.MaxAnisotropy = d.maxAnisotropy;
            sd.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(d.comparison);
            sd.BorderColor = static_cast<D3D12_STATIC_BORDER_COLOR>(d.border);
            sd.MinLOD = d.minLod;
            sd.MaxLOD = d.maxLod;
            sd.ShaderRegister = static_cast<UINT>(n);
            sd.RegisterSpace = kSamplerSpace;
            sd.ShaderVisibility = s.visibility;
            samplers.push_back(sd);
        }
    }

    D3D12_ROOT_SIGNATURE_FLAGS flags =
        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    if (allowInputAssembler) {
        flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    }

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
    desc.Desc_1_1.pParameters = params.empty() ? nullptr : params.data();
    desc.Desc_1_1.NumStaticSamplers = static_cast<UINT>(samplers.size());
    desc.Desc_1_1.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
    desc.Desc_1_1.Flags = flags;

    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    HRESULT hr = detail::SerializeVersionedRootSignatureSystem32(
        &desc, blob.GetAddressOf(), errBlob.GetAddressOf());
    if (FAILED(hr) || !blob) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    return device->CreateRootSignature(
        0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(outRootSig));
}
catch (const std::bad_alloc&) {
    outRootDescriptors.clear();
    return E_OUTOFMEMORY;
}
catch (...) {
    outRootDescriptors.clear();
    return E_FAIL;
}

inline HRESULT SynthesizeTranslatedRootSignature(
    ID3D12Device* device,
    std::span<const StageSynthesisInput> stages,
    bool allowInputAssembler,
    std::vector<DesktopRootDescriptorBind>& outRootDescriptors,
    ID3D12RootSignature** outRootSig) noexcept
{
    return SynthesizeTranslatedRootSignatureWithStrides(
        device, stages, allowInputAssembler, outRootDescriptors, outRootSig, nullptr);
}

// Packs b0/space0 user-data dwords for a translated stage from staged title root constants
// and descriptor-table heap slot offsets (slotIndex * 32 for CBV/SRV/UAV, * 16 for Sampler).
struct SpecialUserDataContext {
    using ResolveViewAddressFn = bool (*)(
        void* context, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept;
    using ResolveViewBiasFn = bool (*)(
        void* context, uint8_t rootSlot, uint32_t& outBiasBytes) noexcept;
    using ResolveRootAddressFn = bool (*)(
        void* context, uint8_t rootSlot, uint64_t& outTitleVa) noexcept;

    void* context = nullptr;
    ResolveViewAddressFn resolveViewAddress = nullptr;
    ResolveViewBiasFn resolveViewBias = nullptr;
    ResolveRootAddressFn resolveRootAddress = nullptr;
    uint32_t dispatchThreadsX = 0u;
    bool bvhEmpty = true;
    uint32_t memoryHeapBaseSlot = 0u;
    bool hasMemoryHeapBase = false;
};

template <typename GetConstFn, typename ResolveTableSlotFn>
inline bool FillTranslatedUserDataDwords(
    const TranslatedStagePlan& stagePlan,
    GetConstFn&& getConstDword,
    ResolveTableSlotFn&& resolveTableSlot,
    std::array<uint32_t, kMaxUserDataDwords>& outDwords,
    uint32_t& outCount,
    uint8_t* outFailedTitleSlot = nullptr,
    const char** outFailReason = nullptr,
    const SpecialUserDataContext* specialCtx = nullptr) noexcept
{
    outDwords = {};
    outCount = (std::max)(stagePlan.userDataDwords, 1u);
    if (outCount > kMaxUserDataDwords) {
        if (outFailReason) {
            *outFailReason = "translated-userdata-overflow";
        }
        return false;
    }
    bool hasCachedViewVa = false;
    uint8_t cachedViewSlot = 0u;
    uint32_t cachedViewDword = 0u;
    uint64_t cachedViewVa = 0ull;
    bool hasCachedRootVa = false;
    uint8_t cachedRootSlot = 0u;
    uint64_t cachedRootVa = 0ull;
    for (const auto& u : stagePlan.userData) {
        if (u.index >= outCount) {
            if (outFailReason) {
                *outFailReason = "translated-userdata-index-oob";
            }
            return false;
        }
        if (u.rootKind == kRootKindConstants) {
            uint32_t val = 0u;
            if (!getConstDword(u.slot, u.dword, val)) {
                if (outFailedTitleSlot) {
                    *outFailedTitleSlot = u.slot;
                }
                if (outFailReason) {
                    *outFailReason = "translated-unbound-root-constant";
                }
                return false;
            }
            outDwords[u.index] = val;
        } else if (u.rootKind == kRootKindTable) {
            uint32_t heapIndex = 0u;
            bool isSampler = false;
            if (!resolveTableSlot(u.slot, heapIndex, isSampler)) {
                if (outFailedTitleSlot) {
                    *outFailedTitleSlot = u.slot;
                }
                if (outFailReason) {
                    *outFailReason = "translated-unresolved-descriptor-table";
                }
                return false;
            }
            const uint32_t consoleStride = isSampler ? 16u : 32u;
            outDwords[u.index] = heapIndex * consoleStride;
        } else if (u.rootKind == kRootKindOther) {
            switch (u.otherCode) {
            case kUserMemoryBase:
                if (!specialCtx || !specialCtx->hasMemoryHeapBase) {
                    if (outFailedTitleSlot) {
                        *outFailedTitleSlot = u.slot;
                    }
                    if (outFailReason) {
                        *outFailReason = "translated-special-memory-base-unsupported";
                    }
                    return false;
                }
                outDwords[u.index] = specialCtx->memoryHeapBaseSlot;
                break;
            case kUserViewAddressLo:
            case kUserViewAddressHi: {
                uint64_t titleVa = 0ull;
                if (hasCachedViewVa && cachedViewSlot == u.slot && cachedViewDword == u.dword) {
                    titleVa = cachedViewVa;
                } else {
                    if (!specialCtx || !specialCtx->resolveViewAddress) {
                        if (outFailedTitleSlot) {
                            *outFailedTitleSlot = u.slot;
                        }
                        if (outFailReason) {
                            *outFailReason = "translated-unresolved-view-address";
                        }
                        return false;
                    }
                    if (!specialCtx->resolveViewAddress(specialCtx->context, u.slot, u.dword, titleVa)) {
                        // Optional or null table view: provide 0 so shader null guards run cleanly.
                        titleVa = 0ull;
                    }
                    hasCachedViewVa = true;
                    cachedViewSlot = u.slot;
                    cachedViewDword = u.dword;
                    cachedViewVa = titleVa;
                }
                outDwords[u.index] = (u.otherCode == kUserViewAddressLo)
                    ? static_cast<uint32_t>(titleVa & 0xFFFFFFFFull)
                    : static_cast<uint32_t>(titleVa >> 32u);
                break;
            }
            case kUserViewBias: {
                uint32_t biasBytes = 0u;
                if (specialCtx && specialCtx->resolveViewBias &&
                    specialCtx->resolveViewBias(specialCtx->context, u.slot, biasBytes)) {
                    outDwords[u.index] = biasBytes;
                } else {
                    outDwords[u.index] = 0u;
                }
                break;
            }
            case kUserRootAddressLo:
            case kUserRootAddressHi: {
                uint64_t titleVa = 0ull;
                if (hasCachedRootVa && cachedRootSlot == u.slot) {
                    titleVa = cachedRootVa;
                } else {
                    if (!specialCtx || !specialCtx->resolveRootAddress) {
                        if (outFailedTitleSlot) {
                            *outFailedTitleSlot = u.slot;
                        }
                        if (outFailReason) {
                            *outFailReason = "translated-unresolved-root-address";
                        }
                        return false;
                    }
                    if (!specialCtx->resolveRootAddress(specialCtx->context, u.slot, titleVa)) {
                        titleVa = 0ull;
                    }
                    hasCachedRootVa = true;
                    cachedRootSlot = u.slot;
                    cachedRootVa = titleVa;
                }
                outDwords[u.index] = (u.otherCode == kUserRootAddressLo)
                    ? static_cast<uint32_t>(titleVa & 0xFFFFFFFFull)
                    : static_cast<uint32_t>(titleVa >> 32u);
                break;
            }
            case kUserDispatchThreadsX:
                outDwords[u.index] = specialCtx ? specialCtx->dispatchThreadsX : 0u;
                break;
            case kUserNanSlot:
                outDwords[u.index] = 0u;
                break;
            case kUserBvhEmpty:
                outDwords[u.index] = (specialCtx && !specialCtx->bvhEmpty) ? 0u : 1u;
                break;
            default:
                if (outFailedTitleSlot) {
                    *outFailedTitleSlot = u.slot;
                }
                if (outFailReason) {
                    *outFailReason = "translated-unsupported-special-userdata";
                }
                return false;
            }
        } else {
            if (outFailedTitleSlot) {
                *outFailedTitleSlot = u.slot;
            }
            if (outFailReason) {
                *outFailReason = "translated-unsupported-userdata-kind";
            }
            return false;
        }
    }
    return true;
}

class PackCache {
public:
    PackCache() noexcept : audit_(new (std::nothrow) AuditState()) {}
    ~PackCache() { Close(); }
    PackCache(const PackCache&) = delete;
    PackCache& operator=(const PackCache&) = delete;

    static PackCache& DefaultInstance() noexcept
    {
        static PackCache s_instance = []() noexcept {
            PackCache c;
            const std::wstring path = detail::ResolveDefaultPackPath();
            if (!path.empty()) {
                (void)c.Open(path.c_str());
            }
            return c;
        }();
        return s_instance;
    }

    // Note: move ctor only for static init helper above.
    PackCache(PackCache&& other) noexcept
        : file_(other.file_),
          fileSize_(other.fileSize_),
          header_(other.header_),
          index_(std::move(other.index_)),
          dxbcIndex_(std::move(other.dxbcIndex_)),
          audit_(std::move(other.audit_))
    {
        other.file_ = INVALID_HANDLE_VALUE;
        other.fileSize_ = 0ull;
    }

    bool Open(const wchar_t* packPath) noexcept
    try
    {
        Close();
        if (!packPath || !*packPath) {
            return false;
        }
        const HANDLE h = CreateFileW(
            packPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }
        file_ = h;
        LARGE_INTEGER fsz{};
        if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < static_cast<LONGLONG>(kPackHeaderBytes)) {
            Close();
            return false;
        }
        const uint64_t totalBytes = static_cast<uint64_t>(fsz.QuadPart);
        uint8_t hdrBytes[kPackHeaderBytes]{};
        if (!detail::ReadExactAtOffset(h, 0ull, hdrBytes, kPackHeaderBytes) ||
            std::memcmp(hdrBytes, "PCSHPK01", 8u) != 0) {
            Close();
            return false;
        }
        PackHeader hdr{};
        hdr.version = detail::ReadU32(hdrBytes + 8u);
        hdr.entryCount = detail::ReadU32(hdrBytes + 12u);
        hdr.targetFlags = detail::ReadU32(hdrBytes + 16u);
        hdr.viewHeapLimit = detail::ReadU32(hdrBytes + 20u);
        hdr.rawViewsBase = detail::ReadU32(hdrBytes + 24u);
        hdr.indexOffset = detail::ReadU64(hdrBytes + 32u);
        hdr.payloadOffset = detail::ReadU64(hdrBytes + 40u);
        if (hdr.version != kFormatVersion || hdr.entryCount == 0u || hdr.entryCount > 250000u) {
            Close();
            return false;
        }
        if (hdr.rawViewsBase != 0u) {
            const uint32_t effectiveLimit =
                (hdr.viewHeapLimit != 0u) ? hdr.viewHeapLimit : (hdr.rawViewsBase - 1u);
            if (hdr.rawViewsBase > (1u << 30u) ||
                hdr.rawViewsBase <= effectiveLimit ||
                static_cast<uint64_t>(hdr.rawViewsBase) + static_cast<uint64_t>(effectiveLimit) + 1ull >
                    static_cast<uint64_t>(UINT32_MAX)) {
                Close();
                return false;
            }
        }
        const uint64_t indexBytes = static_cast<uint64_t>(hdr.entryCount) * kPackIndexEntryBytes;
        if (hdr.indexOffset < kPackHeaderBytes || hdr.indexOffset > totalBytes ||
            indexBytes > totalBytes - hdr.indexOffset || hdr.payloadOffset > totalBytes) {
            Close();
            return false;
        }
        std::vector<uint8_t> rawIdx(static_cast<size_t>(indexBytes));
        if (!detail::ReadExactAtOffset(h, hdr.indexOffset, rawIdx.data(), static_cast<uint32_t>(indexBytes))) {
            Close();
            return false;
        }
        std::vector<PackIndexEntry> entries(hdr.entryCount);
        for (uint32_t i = 0u; i < hdr.entryCount; ++i) {
            const uint8_t* p = rawIdx.data() + static_cast<size_t>(i) * kPackIndexEntryBytes;
            auto& e = entries[i];
            std::memcpy(e.sourceSha256.data(), p, 32u);
            std::memcpy(e.sourceDxbcHash.data(), p + 32u, 16u);
            e.stage = detail::ReadU32(p + 48u);
            e.featureMask = detail::ReadU32(p + 52u);
            e.recordOffset = detail::ReadU64(p + 56u);
            e.recordSize = detail::ReadU32(p + 64u);
            if (e.recordSize < kRecordHeaderBytes || e.recordSize > kMaxRecordBytes ||
                e.recordOffset < hdr.payloadOffset || e.recordOffset > totalBytes ||
                e.recordSize > totalBytes - e.recordOffset) {
                Close();
                return false;
            }
        }
        dxbcIndex_.resize(entries.size());
        for (size_t i = 0u; i < entries.size(); ++i) {
            dxbcIndex_[i] = static_cast<uint32_t>(i);
        }
        std::sort(dxbcIndex_.begin(), dxbcIndex_.end(),
            [&entries](uint32_t lhs, uint32_t rhs) noexcept {
                const auto& a = entries[lhs];
                const auto& b = entries[rhs];
                return a.stage != b.stage ? a.stage < b.stage : a.sourceDxbcHash < b.sourceDxbcHash;
            });
        fileSize_ = totalBytes;
        header_ = hdr;
        index_ = std::move(entries);
        return true;
    }
    catch (...) {
        Close();
        return false;
    }

    void Close() noexcept
    {
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
        fileSize_ = 0ull;
        header_ = {};
        index_.clear();
        dxbcIndex_.clear();
        if (audit_) {
            std::lock_guard<std::mutex> lock(audit_->mutex);
            audit_->entries.clear();
        }
    }

    [[nodiscard]] bool IsLoaded() const noexcept { return file_ != INVALID_HANDLE_VALUE && !index_.empty(); }
    [[nodiscard]] const PackHeader& Header() const noexcept { return header_; }
    [[nodiscard]] size_t EntryCount() const noexcept { return index_.size(); }
    [[nodiscard]] const PackIndexEntry& EntryAt(size_t i) const noexcept { return index_[i]; }

    // O(log N) index-only lookup by (stage, sourceSha256). Lock-free after Open().
    [[nodiscard]] const PackIndexEntry* FindIndexEntry(
        Stage stage, const std::array<uint8_t, 32>& sha256) const noexcept
    {
        if (!IsLoaded()) {
            return nullptr;
        }
        const uint32_t stageVal = static_cast<uint32_t>(stage);
        auto it = std::lower_bound(
            index_.begin(), index_.end(), std::pair{stageVal, &sha256},
            [](const PackIndexEntry& e, const std::pair<uint32_t, const std::array<uint8_t, 32>*>& key) noexcept {
                if (e.stage != key.first) {
                    return e.stage < key.first;
                }
                return std::memcmp(e.sourceSha256.data(), key.second->data(), 32u) < 0;
            });
        if (it == index_.end() || it->stage != stageVal || it->sourceSha256 != sha256) {
            return nullptr;
        }
        return &(*it);
    }

    [[nodiscard]] const PackIndexEntry* TryLookupByDxbcHash(
        Stage stage, const std::array<uint8_t, 16>& hash) const noexcept
    {
        if (!IsLoaded() || hash == std::array<uint8_t, 16>{}) {
            return nullptr;
        }
        const auto stageVal = static_cast<uint32_t>(stage);
        const auto it = std::lower_bound(dxbcIndex_.begin(), dxbcIndex_.end(), stageVal,
            [this, &hash](uint32_t i, uint32_t stageKey) noexcept {
                const auto& entry = index_[i];
                return entry.stage != stageKey ? entry.stage < stageKey : entry.sourceDxbcHash < hash;
            });
        if (it == dxbcIndex_.end()) {
            return nullptr;
        }
        const auto& entry = index_[*it];
        if (entry.stage != stageVal || entry.sourceDxbcHash != hash) {
            return nullptr;
        }
        const auto next = it + 1;
        if (next != dxbcIndex_.end() && index_[*next].stage == stageVal &&
            index_[*next].sourceDxbcHash == hash) {
            return nullptr;
        }
        return &entry;
    }

    struct LinkedMeshLookup {
        D3D12_SHADER_BYTECODE pixel;
        const PackIndexEntry*& pixelEntry;
        bool auditMissingPair;
    };

    // Fast index-only check (no payload disk I/O): resolves by SHA-256 or DXBC hash16
    // and filters against rejectFeatureMask.
    [[nodiscard]] const PackIndexEntry* FindMatchingEntry(
        Stage stage,
        const D3D12_SHADER_BYTECODE& original,
        uint32_t rejectFeatureMask = kDefaultRejectFeatureMask,
        ShaderAuditEntry* outRejectOrMissAudit = nullptr,
        const LinkedMeshLookup* linkedMesh = nullptr) const noexcept
    {
        if (outRejectOrMissAudit) {
            *outRejectOrMissAudit = {};
        }
        if (!IsLoaded() || !original.pShaderBytecode || original.BytecodeLength < 32u) {
            return nullptr;
        }
        const auto* bytes = static_cast<const uint8_t*>(original.pShaderBytecode);
        size_t hashLen = original.BytecodeLength;
        const bool isDxbc = (std::memcmp(bytes, "DXBC", 4u) == 0);
        if (isDxbc && detail::ReadU32(bytes + 20u) == 1u) {
            const uint32_t containerSize = detail::ReadU32(bytes + 24u);
            if (containerSize >= 32u && containerSize <= original.BytecodeLength) {
                hashLen = containerSize;
            }
        }
        std::array<uint8_t, 32> sha256{};
        detail::ComputeSha256(bytes, hashLen, sha256);
        const PackIndexEntry* entry = FindIndexEntry(stage, sha256);
        if (!entry && hashLen != original.BytecodeLength) {
            detail::ComputeSha256(bytes, original.BytecodeLength, sha256);
            entry = FindIndexEntry(stage, sha256);
        }
        if (!entry && isDxbc) {
            std::array<uint8_t, 16> dxbcHash{};
            std::memcpy(dxbcHash.data(), bytes + 4u, 16u);
            entry = TryLookupByDxbcHash(stage, dxbcHash);
        }
        if (!entry) {
            if (stage == Stage::Mesh && linkedMesh &&
                FindLinkedMeshPair(original, linkedMesh->pixel, rejectFeatureMask,
                                   linkedMesh->auditMissingPair, entry, linkedMesh->pixelEntry)) {
                return entry;
            }
            findPackMisses_.fetch_add(1ull, std::memory_order_relaxed);
            RecordShaderAudit_(sha256, stage, 0u, 0u, false, outRejectOrMissAudit);
            return nullptr;
        }
        const uint32_t rejectedBits = entry->featureMask & rejectFeatureMask;
        if (rejectedBits != 0u) {
            findFeatureRejects_.fetch_add(1ull, std::memory_order_relaxed);
            RecordShaderAudit_(entry->sourceSha256, stage, entry->featureMask, rejectedBits, true,
                               outRejectOrMissAudit);
            return nullptr;
        }
        return entry;
    }

    // Linked stages share a domain-separated key and have no standalone DXBC alias.
    [[nodiscard]] bool FindLinkedMeshPair(
        const D3D12_SHADER_BYTECODE& mesh, const D3D12_SHADER_BYTECODE& pixel,
        uint32_t rejectMask, bool collectMiss,
        const PackIndexEntry*& meshEntry, const PackIndexEntry*& pixelEntry) const noexcept
    try
    {
        meshEntry = nullptr;
        pixelEntry = nullptr;
        const auto hashStage = [](const D3D12_SHADER_BYTECODE& stage, auto& hash) noexcept {
            if (!stage.pShaderBytecode || stage.BytecodeLength < 32u) {
                return false;
            }
            const auto* bytes = static_cast<const uint8_t*>(stage.pShaderBytecode);
            const uint32_t size = detail::ReadU32(bytes + 24u);
            const bool sizedContainer = std::memcmp(bytes, "DXBC", 4u) == 0 &&
                detail::ReadU32(bytes + 20u) == 1u && size >= 32u && size <= stage.BytecodeLength;
            detail::ComputeSha256(bytes, sizedContainer ? size : stage.BytecodeLength, hash);
            return true;
        };
        MeshShaderPair pair{};
        if (!hashStage(mesh, pair.mesh) ||
            (pixel.BytecodeLength != 0u && !hashStage(pixel, pair.pixel))) {
            return false;
        }
        constexpr char domain[] = "PCSH-MESH-PAIR-1";
        std::array<uint8_t, sizeof(domain) - 1u + 64u> input{};
        std::memcpy(input.data(), domain, sizeof(domain) - 1u);
        std::memcpy(input.data() + sizeof(domain) - 1u, pair.mesh.data(), pair.mesh.size());
        std::memcpy(input.data() + sizeof(domain) - 1u + pair.mesh.size(),
                    pair.pixel.data(), pair.pixel.size());
        std::array<uint8_t, 32> key{};
        detail::ComputeSha256(input.data(), input.size(), key);
        const auto* ms = FindIndexEntry(Stage::Mesh, key);
        const auto* ps = pixel.BytecodeLength != 0u ? FindIndexEntry(Stage::Pixel, key) : nullptr;
        if (ms && (ms->featureMask & rejectMask) == 0u &&
            (pixel.BytecodeLength == 0u || (ps && (ps->featureMask & rejectMask) == 0u))) {
            meshEntry = ms;
            pixelEntry = ps;
            return true;
        }
        if (collectMiss && audit_) {
            std::lock_guard<std::mutex> lock(audit_->mutex);
            auto& pairs = audit_->missingMeshPairs;
            if (pairs.size() < 4096u && std::find(pairs.begin(), pairs.end(), pair) == pairs.end()) {
                pairs.push_back(pair);
            }
        }
        return false;
    }
    catch (...) {
        return false;
    }

    [[nodiscard]] std::vector<MeshShaderPair> SnapshotMissingMeshPairs() const noexcept
    try
    {
        if (audit_) {
            std::lock_guard<std::mutex> lock(audit_->mutex);
            return audit_->missingMeshPairs;
        }
        return {};
    }
    catch (...) {
        return {};
    }

    bool LoadRecordFromEntry(const PackIndexEntry& entry, TranslatedShaderRecord& out) const noexcept
    try
    {
        if (!IsLoaded() || entry.recordSize < kRecordHeaderBytes || entry.recordSize > kMaxRecordBytes) {
            return false;
        }
        std::vector<uint8_t> raw(entry.recordSize);
        if (!detail::ReadExactAtOffset(file_, entry.recordOffset, raw.data(), entry.recordSize)) {
            return false;
        }
        bytesRead_.fetch_add(entry.recordSize, std::memory_order_relaxed);
        if (!detail::ParsePcshRecord(raw, static_cast<Stage>(entry.stage), out) ||
            out.rawViewsBase != header_.rawViewsBase) {
            out = {};
            return false;
        }
        return true;
    }
    catch (...) {
        out = {};
        return false;
    }

    // Lightweight preparation helpers for async/disk-library PSO compilation:
    // loads DXIL + synthesizes root signature + builds plan without calling Create*PipelineState yet.
    struct PreparedGraphicsTemplate {
        Microsoft::WRL::ComPtr<ID3D12RootSignature> translatedRoot;
        std::shared_ptr<const TranslatedGraphicsPlan> basePlanTemplate;
        std::vector<uint8_t> primaryDxil;
        std::vector<uint8_t> psDxil;
    };

    static std::shared_ptr<const TranslatedGraphicsPlan> CloneGraphicsPlanWithFixedState(
        const TranslatedGraphicsPlan& basePlan,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& fixedDesc,
        bool isMesh) noexcept
    try
    {
        auto plan = std::make_shared<TranslatedGraphicsPlan>(basePlan);
        plan->numRenderTargets = (std::min)(
            fixedDesc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        plan->rtvFormats.fill(DXGI_FORMAT_UNKNOWN);
        for (UINT i = 0u; i < plan->numRenderTargets; ++i) {
            plan->rtvFormats[i] = fixedDesc.RTVFormats[i];
        }
        plan->dsvFormat = fixedDesc.DSVFormat;
        plan->sampleCount = fixedDesc.SampleDesc.Count ? fixedDesc.SampleDesc.Count : 1u;
        if (!isMesh && fixedDesc.InputLayout.NumElements > 0u && fixedDesc.InputLayout.pInputElementDescs) {
            detail::PopulatePlanInputElements(fixedDesc.InputLayout, plan->inputElements);
        } else {
            plan->inputElements.clear();
        }
        return plan;
    }
    catch (...) {
        return nullptr;
    }

    HRESULT PrepareGraphicsTemplateFromEntries(
        ID3D12Device* device,
        const PackIndexEntry& primaryEntry,
        const PackIndexEntry* psEntry,
        bool isMesh,
        PreparedGraphicsTemplate& outTemplate) const noexcept
    try
    {
        outTemplate = {};
        if (!device) {
            return E_INVALIDARG;
        }
        TranslatedShaderRecord primaryRec{};
        if (!LoadRecordFromEntry(primaryEntry, primaryRec)) {
            return S_FALSE;
        }
        TranslatedShaderRecord psRec{};
        const bool hasPs = (psEntry != nullptr);
        if (hasPs && !LoadRecordFromEntry(*psEntry, psRec)) {
            return S_FALSE;
        }
        std::vector<StageSynthesisInput> stages;
        stages.push_back({&primaryRec, isMesh ? D3D12_SHADER_VISIBILITY_MESH : D3D12_SHADER_VISIBILITY_VERTEX});
        if (hasPs) {
            stages.push_back({&psRec, D3D12_SHADER_VISIBILITY_PIXEL});
        }
        std::vector<DesktopRootDescriptorBind> rootDescs;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
        TranslatedStrideBindings strides{};
        TranslatedMemoryBindings memory{};
        const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
            device, stages, !isMesh, rootDescs, rs.GetAddressOf(), &strides, &memory);
        if (FAILED(hr) || !rs) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        auto plan = std::make_shared<TranslatedGraphicsPlan>();
        if (isMesh) {
            plan->hasMs = true;
            plan->ms = MakeTranslatedStagePlan(primaryRec, 0u);
        } else {
            plan->vs = MakeTranslatedStagePlan(primaryRec, 0u);
        }
        plan->hasPs = hasPs;
        if (hasPs) {
            plan->ps = MakeTranslatedStagePlan(psRec, 1u);
        }
        plan->rootDescriptors = std::move(rootDescs);
        plan->featureMask = primaryRec.featureMask | (hasPs ? psRec.featureMask : 0u);
        plan->viewHeapLimit = primaryRec.viewHeapLimit;
        plan->strides = strides;
        plan->memory = memory;
        plan->primarySha256 = primaryRec.sourceSha256;
        if (hasPs) {
            plan->psSha256 = psRec.sourceSha256;
        }
        plan->rawViewsBase = primaryRec.rawViewsBase;
        outTemplate.translatedRoot = std::move(rs);
        outTemplate.basePlanTemplate = std::move(plan);
        outTemplate.primaryDxil = std::move(primaryRec.dxil);
        if (hasPs) {
            outTemplate.psDxil = std::move(psRec.dxil);
        }
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        outTemplate = {};
        return E_OUTOFMEMORY;
    }
    catch (...) {
        outTemplate = {};
        return E_FAIL;
    }

    HRESULT PrepareComputeFromEntry(
        ID3D12Device* device,
        const PackIndexEntry& entry,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedComputePlan>& outPlan,
        std::vector<uint8_t>& outDxil) const noexcept
    try
    {
        outRootSig.Reset();
        outPlan.reset();
        outDxil.clear();
        if (!device) {
            return E_INVALIDARG;
        }
        TranslatedShaderRecord rec{};
        if (!LoadRecordFromEntry(entry, rec)) {
            return S_FALSE;
        }
        const StageSynthesisInput stages[1] = {{&rec, D3D12_SHADER_VISIBILITY_ALL}};
        std::vector<DesktopRootDescriptorBind> rootDescs;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
        TranslatedStrideBindings strides{};
        TranslatedMemoryBindings memory{};
        const HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
            device, stages, false, rootDescs, rs.GetAddressOf(), &strides, &memory);
        if (FAILED(hr) || !rs) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        auto plan = std::make_shared<TranslatedComputePlan>();
        plan->cs = MakeTranslatedStagePlan(rec, 0u);
        plan->rootDescriptors = std::move(rootDescs);
        plan->featureMask = rec.featureMask;
        plan->viewHeapLimit = rec.viewHeapLimit;
        plan->rawViewsBase = rec.rawViewsBase;
        plan->threadGroupDimensions = detail::ParseComputeDxilPsv0ThreadGroupDimensions(rec.dxil);
        plan->sourceSha256 = rec.sourceSha256;
        plan->strides = strides;
        plan->memory = memory;
        if (strides.Required()) {
            plan->zeroStrideBuffer = AcquireZeroStrideBuffer(device);
            if (!plan->zeroStrideBuffer) {
                return E_OUTOFMEMORY;
            }
        }
        outRootSig = std::move(rs);
        outPlan = std::move(plan);
        outDxil = std::move(rec.dxil);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    HRESULT PrepareGraphicsOrMeshFromEntries(
        ID3D12Device* device,
        const PackIndexEntry& primaryEntry,
        const PackIndexEntry* psEntry,
        bool isMesh,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& fixedDesc,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
        std::vector<uint8_t>& outPrimaryDxil,
        std::vector<uint8_t>& outPsDxil) const noexcept
    try
    {
        outRootSig.Reset();
        outPlan.reset();
        outPrimaryDxil.clear();
        outPsDxil.clear();
        PreparedGraphicsTemplate tmpl{};
        const HRESULT hr = PrepareGraphicsTemplateFromEntries(
            device, primaryEntry, psEntry, isMesh, tmpl);
        if (hr != S_OK || !tmpl.translatedRoot || !tmpl.basePlanTemplate) {
            return hr;
        }
        auto plan = CloneGraphicsPlanWithFixedState(*tmpl.basePlanTemplate, fixedDesc, isMesh);
        if (!plan) {
            return E_OUTOFMEMORY;
        }
        outRootSig = std::move(tmpl.translatedRoot);
        outPlan = std::move(plan);
        outPrimaryDxil = std::move(tmpl.primaryDxil);
        outPsDxil = std::move(tmpl.psDxil);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    void NoteExternalComputePsoResult(bool ok, bool fromLib) const noexcept
    {
        if (ok) {
            computePsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
            if (fromLib) {
                libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
            }
        } else {
            computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    void NoteExternalGraphicsPsoResult(bool isMesh, bool ok, bool fromLib) const noexcept
    {
        if (ok) {
            (isMesh ? meshPsoCreated_ : graphicsPsoCreated_).fetch_add(1ull, std::memory_order_relaxed);
            if (fromLib) {
                libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
            }
        } else {
            (isMesh ? meshPsoFailed_ : graphicsPsoFailed_).fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    void NoteMsSchedAttempt() const noexcept
    {
        msSchedAttempts_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteGfxSchedRejectAs() const noexcept
    {
        gfxSchedRejAs_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteGfxSchedRejectStage() const noexcept
    {
        gfxSchedRejStage_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteGfxSchedRejectDepthBounds() const noexcept
    {
        gfxSchedRejDepthBounds_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteGfxSchedRejectParse() const noexcept
    {
        gfxSchedRejParse_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteGfxSchedRejectPackMiss() const noexcept
    {
        gfxSchedRejPackMiss_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteGfxSchedRejectPrep() const noexcept
    {
        gfxSchedRejPrep_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteEagerRegistered() const noexcept
    {
        eagerRegistered_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteLazyRegistered() const noexcept
    {
        lazyRegistered_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteLazyMaterialized(bool fromCache, bool fromDedup = false) const noexcept
    {
        lazyMaterialized_.fetch_add(1ull, std::memory_order_relaxed);
        if (fromCache) {
            lazyCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (fromDedup) {
            lazyDedupHits_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    bool TryLoad(Stage stage, const D3D12_SHADER_BYTECODE& originalSource,
                 TranslatedShaderRecord& out,
                 uint32_t rejectFeatureMask = kDefaultRejectFeatureMask) const noexcept
    {
        out = {};
        if (!IsLoaded() || !originalSource.pShaderBytecode ||
            originalSource.BytecodeLength < 32u || originalSource.BytecodeLength > kMaxRecordBytes) {
            return false;
        }
        const auto* source = static_cast<const uint8_t*>(originalSource.pShaderBytecode);
        if (std::memcmp(source, "DXBC", 4u) != 0 || detail::ReadU32(source + 20u) != 1u) {
            return false;
        }
        const uint32_t containerSize = detail::ReadU32(source + 24u);
        if (containerSize < 32u || containerSize > originalSource.BytecodeLength) {
            return false;
        }
        std::array<uint8_t, 32> sha{};
        detail::ComputeSha256(source, containerSize, sha);
        const PackIndexEntry* entry = FindIndexEntry(stage, sha);
        if (!entry) {
            std::array<uint8_t, 16> hash{};
            std::memcpy(hash.data(), source + 4u, hash.size());
            entry = TryLookupByDxbcHash(stage, hash);
        }
        if (!entry) {
            lookupMisses_.fetch_add(1ull, std::memory_order_relaxed);
            RecordShaderAudit_(sha, stage, 0u, 0u, false, nullptr);
            return false;
        }
        const uint32_t rejectedBits = entry->featureMask & rejectFeatureMask;
        if (rejectedBits != 0u) {
            rejectedByFeatureMask_.fetch_add(1ull, std::memory_order_relaxed);
            RecordShaderAudit_(entry->sourceSha256, stage, entry->featureMask, rejectedBits, true, nullptr);
            return false;
        }
        if (!LoadRecordFromEntry(*entry, out) || out.sourceSha256 != entry->sourceSha256 ||
            out.sourceDxbcHash != entry->sourceDxbcHash || out.featureMask != entry->featureMask) {
            out = {};
            return false;
        }
        lookupHits_.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    // On-demand Compute PSO creation: reads DXIL from pack, builds SM 6.6 root signature + PSO,
    // releases DXIL immediately, and returns only the tiny TranslatedComputePlan.
    HRESULT TryCreateComputePipeline(
        ID3D12Device* device,
        const D3D12_SHADER_BYTECODE& originalCs,
        REFIID iid,
        void** outPso,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedComputePlan>& outPlan,
        uint32_t rejectFeatureMask = kDefaultRejectFeatureMask,
        const PipelineLibraryHooks* libraryHooks = nullptr) const noexcept
    try
    {
        outRootSig.Reset();
        outPlan.reset();
        if (!device || !outPso) {
            return E_INVALIDARG;
        }
        *outPso = nullptr;
        TranslatedShaderRecord rec{};
        if (!TryLoad(Stage::Compute, originalCs, rec, rejectFeatureMask)) {
            return S_FALSE;
        }
        const StageSynthesisInput stages[1] = {{&rec, D3D12_SHADER_VISIBILITY_ALL}};
        std::vector<DesktopRootDescriptorBind> rootDescs;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
        TranslatedStrideBindings strides{};
        TranslatedMemoryBindings memory{};
        HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
            device, stages, false, rootDescs, rs.GetAddressOf(), &strides, &memory);
        if (FAILED(hr) || !rs) {
            computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
            return FAILED(hr) ? hr : E_FAIL;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rs.Get();
        desc.CS = {rec.dxil.data(), rec.dxil.size()};
        auto plan = std::make_shared<TranslatedComputePlan>();
        plan->cs = MakeTranslatedStagePlan(rec, 0u);
        plan->rootDescriptors = std::move(rootDescs);
        plan->featureMask = rec.featureMask;
        plan->viewHeapLimit = rec.viewHeapLimit;
        plan->rawViewsBase = rec.rawViewsBase;
        plan->threadGroupDimensions = detail::ParseComputeDxilPsv0ThreadGroupDimensions(rec.dxil);
        plan->sourceSha256 = rec.sourceSha256;
        plan->strides = strides;
        plan->memory = memory;
        if (strides.Required()) {
            plan->zeroStrideBuffer = AcquireZeroStrideBuffer(device);
            if (!plan->zeroStrideBuffer) {
                computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
                return E_OUTOFMEMORY;
            }
        }
        wchar_t cacheKey[96]{};
        bool loadedFromLib = false;
        if (libraryHooks && libraryHooks->tryLoadCompute) {
            detail::FormatPsoCacheKeyName(cacheKey, L'C', plan->sourceSha256, nullptr,
                static_cast<uint64_t>(plan->featureMask));
            hr = libraryHooks->tryLoadCompute(libraryHooks->context, cacheKey, &desc, iid, outPso);
            if (SUCCEEDED(hr) && *outPso) {
                loadedFromLib = true;
                libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (!loadedFromLib) {
            hr = device->CreateComputePipelineState(&desc, iid, outPso);
            if (SUCCEEDED(hr) && *outPso && libraryHooks && libraryHooks->storePipeline && cacheKey[0] != L'\0') {
                libraryHooks->storePipeline(libraryHooks->context, cacheKey,
                    static_cast<ID3D12PipelineState*>(*outPso));
            }
        }
        if (FAILED(hr) || !*outPso) {
            computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
            return FAILED(hr) ? hr : E_FAIL;
        }
        outRootSig = std::move(rs);
        outPlan = std::move(plan);
        computePsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return E_OUTOFMEMORY;
    }
    catch (...) {
        computePsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return E_FAIL;
    }

    // On-demand Graphics (VS + optional PS) PSO creation from pack cache.
    HRESULT TryCreateGraphicsPipeline(
        ID3D12Device* device,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& baseDesc,
        REFIID iid,
        void** outPso,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
        uint32_t rejectFeatureMask = kDefaultRejectFeatureMask,
        const PipelineLibraryHooks* libraryHooks = nullptr) const noexcept
    try
    {
        outRootSig.Reset();
        outPlan.reset();
        if (!device || !outPso || !baseDesc.VS.pShaderBytecode || baseDesc.VS.BytecodeLength == 0u) {
            return E_INVALIDARG;
        }
        *outPso = nullptr;
        TranslatedShaderRecord vsRec{};
        if (!TryLoad(Stage::Vertex, baseDesc.VS, vsRec, rejectFeatureMask)) {
            return S_FALSE;
        }
        const bool hasPs = (baseDesc.PS.pShaderBytecode != nullptr && baseDesc.PS.BytecodeLength != 0u);
        TranslatedShaderRecord psRec{};
        if (hasPs && !TryLoad(Stage::Pixel, baseDesc.PS, psRec, rejectFeatureMask)) {
            return S_FALSE;
        }
        std::vector<StageSynthesisInput> stages;
        stages.push_back({&vsRec, D3D12_SHADER_VISIBILITY_VERTEX});
        if (hasPs) {
            stages.push_back({&psRec, D3D12_SHADER_VISIBILITY_PIXEL});
        }
        std::vector<DesktopRootDescriptorBind> rootDescs;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
        TranslatedStrideBindings strides{};
        TranslatedMemoryBindings memory{};
        HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
            device, stages, true, rootDescs, rs.GetAddressOf(), &strides, &memory);
        if (FAILED(hr) || !rs) {
            graphicsPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
            return FAILED(hr) ? hr : E_FAIL;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = baseDesc;
        detail::SanitizeIntegerRtBlend(desc);
        desc.PrimitiveTopologyType =
            detail::SanitizeGraphicsPrimitiveTopologyType(desc.PrimitiveTopologyType);
        desc.pRootSignature = rs.Get();
        desc.VS = {vsRec.dxil.data(), vsRec.dxil.size()};
        desc.PS = hasPs ? D3D12_SHADER_BYTECODE{psRec.dxil.data(), psRec.dxil.size()}
                        : D3D12_SHADER_BYTECODE{};
        desc.CachedPSO = {};
        auto plan = std::make_shared<TranslatedGraphicsPlan>();
        plan->vs = MakeTranslatedStagePlan(vsRec, 0u);
        plan->hasPs = hasPs;
        if (hasPs) {
            plan->ps = MakeTranslatedStagePlan(psRec, 1u);
        }
        plan->rootDescriptors = std::move(rootDescs);
        plan->featureMask = vsRec.featureMask | (hasPs ? psRec.featureMask : 0u);
        plan->viewHeapLimit = vsRec.viewHeapLimit;
        plan->strides = strides;
        plan->memory = memory;
        plan->primarySha256 = vsRec.sourceSha256;
        if (hasPs) {
            plan->psSha256 = psRec.sourceSha256;
        }
        plan->rawViewsBase = vsRec.rawViewsBase;
        plan->numRenderTargets = (std::min)(desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        for (UINT i = 0u; i < plan->numRenderTargets; ++i) {
            plan->rtvFormats[i] = desc.RTVFormats[i];
        }
        plan->dsvFormat = desc.DSVFormat;
        plan->sampleCount = desc.SampleDesc.Count ? desc.SampleDesc.Count : 1u;
        if (desc.InputLayout.NumElements > 0u && desc.InputLayout.pInputElementDescs) {
            detail::PopulatePlanInputElements(desc.InputLayout, plan->inputElements);
        }
        wchar_t cacheKey[96]{};
        bool loadedFromLib = false;
        if (libraryHooks && libraryHooks->tryLoadGraphics) {
            const uint64_t stateHash = detail::HashGraphicsFixedState(desc);
            detail::FormatPsoCacheKeyName(cacheKey, plan->PipelineCacheTag(), plan->primarySha256,
                hasPs ? &plan->psSha256 : nullptr, stateHash);
            hr = libraryHooks->tryLoadGraphics(libraryHooks->context, cacheKey, &desc, iid, outPso);
            if (SUCCEEDED(hr) && *outPso) {
                loadedFromLib = true;
                libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (!loadedFromLib) {
            hr = device->CreateGraphicsPipelineState(&desc, iid, outPso);
            if (SUCCEEDED(hr) && *outPso && libraryHooks && libraryHooks->storePipeline && cacheKey[0] != L'\0') {
                libraryHooks->storePipeline(libraryHooks->context, cacheKey,
                    static_cast<ID3D12PipelineState*>(*outPso));
            }
        }
        if (FAILED(hr) || !*outPso) {
            graphicsPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
            return FAILED(hr) ? hr : E_FAIL;
        }
        outRootSig = std::move(rs);
        outPlan = std::move(plan);
        graphicsPsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        graphicsPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return E_OUTOFMEMORY;
    }
    catch (...) {
        graphicsPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return E_FAIL;
    }

    // baseDesc.VS carries the title stream's MS bytecode when its stage tag is MS.
    HRESULT TryCreateMeshGraphicsPipeline(
        ID3D12Device* device,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& baseDesc,
        REFIID iid,
        void** outPso,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
        uint32_t rejectFeatureMask = kDefaultRejectFeatureMask,
        const PipelineLibraryHooks* libraryHooks = nullptr) const noexcept
    try
    {
        outRootSig.Reset();
        outPlan.reset();
        if (!outPso) {
            return E_POINTER;
        }
        *outPso = nullptr;
        if (!device || !baseDesc.VS.pShaderBytecode || !baseDesc.VS.BytecodeLength ||
            baseDesc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
            baseDesc.GS.BytecodeLength || baseDesc.HS.BytecodeLength || baseDesc.DS.BytecodeLength ||
            baseDesc.StreamOutput.NumEntries) {
            return E_INVALIDARG;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};
        Microsoft::WRL::ComPtr<ID3D12Device2> device2;
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) ||
            options.MeshShaderTier < D3D12_MESH_SHADER_TIER_1 ||
            FAILED(device->QueryInterface(IID_PPV_ARGS(device2.GetAddressOf())))) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        TranslatedShaderRecord msRec{};
        TranslatedShaderRecord psRec{};
        const bool hasPs = baseDesc.PS.BytecodeLength != 0u;
        if (!TryLoad(Stage::Mesh, baseDesc.VS, msRec, rejectFeatureMask) ||
            (hasPs && !TryLoad(Stage::Pixel, baseDesc.PS, psRec, rejectFeatureMask))) {
            return S_FALSE;
        }
        const StageSynthesisInput stages[] = {
            {&msRec, D3D12_SHADER_VISIBILITY_MESH},
            {&psRec, D3D12_SHADER_VISIBILITY_PIXEL},
        };
        auto plan = std::make_shared<TranslatedGraphicsPlan>();
        Microsoft::WRL::ComPtr<ID3D12RootSignature> rs;
        HRESULT hr = SynthesizeTranslatedRootSignatureWithStrides(
            device, std::span(stages, hasPs ? 2u : 1u), false,
            plan->rootDescriptors, rs.GetAddressOf(), &plan->strides, &plan->memory);
        if (FAILED(hr)) {
            meshPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
            return hr;
        }
        D3D12_RT_FORMAT_ARRAY formats{};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC sanitizedDesc = baseDesc;
        for (UINT i = sanitizedDesc.NumRenderTargets; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            sanitizedDesc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
        }
        if (sanitizedDesc.SampleDesc.Count == 0u) {
            sanitizedDesc.SampleDesc = {1u, 0u};
        }
        detail::SanitizeIntegerRtBlend(sanitizedDesc);
        sanitizedDesc.PrimitiveTopologyType =
            detail::ResolveMeshOutputTopologyType(msRec.dxil, sanitizedDesc.PrimitiveTopologyType);
        std::copy_n(sanitizedDesc.RTVFormats, sanitizedDesc.NumRenderTargets, formats.RTFormats);
        formats.NumRenderTargets = sanitizedDesc.NumRenderTargets;
        alignas(void*) std::array<std::byte, 1024u> bytes{};
        size_t length = 0u;
        const auto append = [&]<typename T>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T& value) {
            static_assert(alignof(T) <= alignof(void*));
            constexpr size_t payload = (sizeof(type) + alignof(T) - 1u) & ~(alignof(T) - 1u);
            std::memcpy(bytes.data() + length, &type, sizeof(type));
            std::memcpy(bytes.data() + length + payload, &value, sizeof(value));
            length += (payload + sizeof(value) + alignof(void*) - 1u) & ~(alignof(void*) - 1u);
        };
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, rs.Get());
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE{msRec.dxil.data(), msRec.dxil.size()});
        if (hasPs) {
            append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE{psRec.dxil.data(), psRec.dxil.size()});
        }
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, sanitizedDesc.BlendState);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, sanitizedDesc.SampleMask);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, sanitizedDesc.RasterizerState);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, sanitizedDesc.DepthStencilState);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, sanitizedDesc.PrimitiveTopologyType);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, formats);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, sanitizedDesc.DSVFormat);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sanitizedDesc.SampleDesc);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, sanitizedDesc.NodeMask);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, sanitizedDesc.Flags);
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{length, bytes.data()};
        plan->hasMs = true;
        wchar_t cacheKey[96]{};
        bool loadedFromLib = false;
        if (libraryHooks && libraryHooks->tryLoadStream) {
            const uint64_t stateHash = detail::HashGraphicsFixedState(sanitizedDesc);
            detail::FormatPsoCacheKeyName(cacheKey, plan->PipelineCacheTag(), msRec.sourceSha256,
                hasPs ? &psRec.sourceSha256 : nullptr, stateHash);
            hr = libraryHooks->tryLoadStream(libraryHooks->context, cacheKey, &stream, iid, outPso);
            if (SUCCEEDED(hr) && *outPso) {
                loadedFromLib = true;
                libraryCacheHits_.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (!loadedFromLib) {
            hr = device2->CreatePipelineState(&stream, iid, outPso);
            if (SUCCEEDED(hr) && *outPso && libraryHooks && libraryHooks->storePipeline && cacheKey[0] != L'\0') {
                libraryHooks->storePipeline(libraryHooks->context, cacheKey,
                    static_cast<ID3D12PipelineState*>(*outPso));
            }
        }
        if (FAILED(hr) || !*outPso) {
            meshPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
            return FAILED(hr) ? hr : E_FAIL;
        }
        plan->ms = MakeTranslatedStagePlan(msRec, 0u);
        plan->hasPs = hasPs;
        if (hasPs) {
            plan->ps = MakeTranslatedStagePlan(psRec, 1u);
        }
        plan->featureMask = msRec.featureMask | psRec.featureMask;
        plan->viewHeapLimit = msRec.viewHeapLimit;
        plan->primarySha256 = msRec.sourceSha256;
        if (hasPs) {
            plan->psSha256 = psRec.sourceSha256;
        }
        plan->rawViewsBase = msRec.rawViewsBase;
        plan->numRenderTargets = formats.NumRenderTargets;
        for (UINT i = 0u; i < plan->numRenderTargets; ++i) {
            plan->rtvFormats[i] = formats.RTFormats[i];
        }
        plan->dsvFormat = sanitizedDesc.DSVFormat;
        plan->sampleCount = sanitizedDesc.SampleDesc.Count ? sanitizedDesc.SampleDesc.Count : 1u;
        outRootSig = std::move(rs);
        outPlan = std::move(plan);
        meshPsoCreated_.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        meshPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return E_OUTOFMEMORY;
    }
    catch (...) {
        meshPsoFailed_.fetch_add(1ull, std::memory_order_relaxed);
        return E_FAIL;
    }

    [[nodiscard]] std::vector<ShaderAuditEntry> SnapshotAuditEntries() const noexcept
    try
    {
        if (!audit_) {
            return {};
        }
        std::lock_guard<std::mutex> lock(audit_->mutex);
        return audit_->entries;
    }
    catch (...) {
        return {};
    }

    [[nodiscard]] std::array<char, 640u> FormatTelemetryLine() const noexcept
    {
        const auto t = Telemetry();
        std::array<char, 640u> line{};
        std::snprintf(line.data(), line.size(),
            "loaded=%u entries=%u rawBase=%u csCreated=%llu csFailed=%llu vsPsCreated=%llu msPsCreated=%llu "
            "rejFeat=%llu misses=%llu vsPsFailed=%llu msPsFailed=%llu libHits=%llu "
            "msAtt=%llu gfxRej(as=%llu stg=%llu dbt=%llu parse=%llu miss=%llu prep=%llu) "
            "find(miss=%llu featRej=%llu) rejBits(mem=%llu riv=%llu oth=%llu uniqMem=%llu uniqRiv=%llu uniqMiss=%llu) "
            "lazy(on=%u reg=%llu mat=%llu hit=%llu dedup=%llu eagerReg=%llu)",
            t.packLoaded ? 1u : 0u, t.entryCount, t.rawViewsBase, static_cast<unsigned long long>(t.computePsoCreated),
            static_cast<unsigned long long>(t.computePsoFailed), static_cast<unsigned long long>(t.graphicsPsoCreated),
            static_cast<unsigned long long>(t.meshPsoCreated), static_cast<unsigned long long>(t.rejectedByFeatureMask),
            static_cast<unsigned long long>(t.lookupMisses), static_cast<unsigned long long>(t.graphicsPsoFailed),
            static_cast<unsigned long long>(t.meshPsoFailed), static_cast<unsigned long long>(t.libraryCacheHits),
            static_cast<unsigned long long>(t.msSchedAttempts),
            static_cast<unsigned long long>(t.gfxSchedRejAs),
            static_cast<unsigned long long>(t.gfxSchedRejStage),
            static_cast<unsigned long long>(t.gfxSchedRejDepthBounds),
            static_cast<unsigned long long>(t.gfxSchedRejParse),
            static_cast<unsigned long long>(t.gfxSchedRejPackMiss),
            static_cast<unsigned long long>(t.gfxSchedRejPrep),
            static_cast<unsigned long long>(t.findPackMisses),
            static_cast<unsigned long long>(t.findFeatureRejects),
            static_cast<unsigned long long>(t.rejectedSlotMemory),
            static_cast<unsigned long long>(t.rejectedRootIndexedViews),
            static_cast<unsigned long long>(t.rejectedOtherFeature),
            static_cast<unsigned long long>(t.distinctRejectedSlotMemory),
            static_cast<unsigned long long>(t.distinctRejectedRootIndexedViews),
            static_cast<unsigned long long>(t.distinctPackMisses),
            LazyTranslatedPsoEnabled() ? 1u : 0u,
            static_cast<unsigned long long>(t.lazyRegistered),
            static_cast<unsigned long long>(t.lazyMaterialized),
            static_cast<unsigned long long>(t.lazyCacheHits),
            static_cast<unsigned long long>(t.lazyDedupHits),
            static_cast<unsigned long long>(t.eagerRegistered));
        return line;
    }

    [[nodiscard]] CacheTelemetrySnapshot Telemetry() const noexcept
    {
        return CacheTelemetrySnapshot{
            IsLoaded(),
            header_.entryCount,
            header_.MaxWave(),
            header_.viewHeapLimit,
            header_.rawViewsBase,
            lookupHits_.load(std::memory_order_relaxed),
            lookupMisses_.load(std::memory_order_relaxed),
            rejectedByFeatureMask_.load(std::memory_order_relaxed),
            bytesRead_.load(std::memory_order_relaxed),
            computePsoCreated_.load(std::memory_order_relaxed),
            computePsoFailed_.load(std::memory_order_relaxed),
            graphicsPsoCreated_.load(std::memory_order_relaxed),
            graphicsPsoFailed_.load(std::memory_order_relaxed),
            meshPsoCreated_.load(std::memory_order_relaxed),
            meshPsoFailed_.load(std::memory_order_relaxed),
            libraryCacheHits_.load(std::memory_order_relaxed),
            msSchedAttempts_.load(std::memory_order_relaxed),
            gfxSchedRejAs_.load(std::memory_order_relaxed),
            gfxSchedRejStage_.load(std::memory_order_relaxed),
            gfxSchedRejDepthBounds_.load(std::memory_order_relaxed),
            gfxSchedRejParse_.load(std::memory_order_relaxed),
            gfxSchedRejPackMiss_.load(std::memory_order_relaxed),
            gfxSchedRejPrep_.load(std::memory_order_relaxed),
            eagerRegistered_.load(std::memory_order_relaxed),
            lazyRegistered_.load(std::memory_order_relaxed),
            lazyMaterialized_.load(std::memory_order_relaxed),
            lazyCacheHits_.load(std::memory_order_relaxed),
            lazyDedupHits_.load(std::memory_order_relaxed),
            findPackMisses_.load(std::memory_order_relaxed),
            findFeatureRejects_.load(std::memory_order_relaxed),
            rejectedSlotMemory_.load(std::memory_order_relaxed),
            rejectedRootIndexedViews_.load(std::memory_order_relaxed),
            rejectedOtherFeature_.load(std::memory_order_relaxed),
            distinctRejectedSlotMemory_.load(std::memory_order_relaxed),
            distinctRejectedRootIndexedViews_.load(std::memory_order_relaxed),
            distinctPackMisses_.load(std::memory_order_relaxed),
        };
    }

private:
    struct AuditState {
        static constexpr size_t kMaxEntries = 256u;
        mutable std::mutex mutex;
        std::vector<ShaderAuditEntry> entries;
        std::vector<MeshShaderPair> missingMeshPairs;
    };

    void RecordShaderAudit_(
        const std::array<uint8_t, 32>& sha256,
        Stage stage,
        uint32_t featureMask,
        uint32_t rejectedBits,
        bool foundInPack,
        ShaderAuditEntry* outSnapshot) const noexcept
    try
    {
        if (foundInPack) {
            if ((rejectedBits & kFeatSlotMemory) != 0u) {
                rejectedSlotMemory_.fetch_add(1ull, std::memory_order_relaxed);
            }
            if ((rejectedBits & kFeatRootIndexedViews) != 0u) {
                rejectedRootIndexedViews_.fetch_add(1ull, std::memory_order_relaxed);
            }
            if ((rejectedBits & ~(kFeatSlotMemory | kFeatRootIndexedViews)) != 0u) {
                rejectedOtherFeature_.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        ShaderAuditEntry snapshot{sha256, stage, featureMask, rejectedBits, 1u, foundInPack};
        if (audit_) {
            std::lock_guard<std::mutex> lock(audit_->mutex);
            for (auto& e : audit_->entries) {
                if (e.stage == stage && e.foundInPack == foundInPack &&
                    e.rejectedFeatureBits == rejectedBits && e.sourceSha256 == sha256) {
                    if (e.hitCount < (std::numeric_limits<uint32_t>::max)()) {
                        ++e.hitCount;
                    }
                    snapshot = e;
                    if (outSnapshot) {
                        *outSnapshot = snapshot;
                    }
                    return;
                }
            }
            if (!foundInPack) {
                distinctPackMisses_.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                if ((rejectedBits & kFeatSlotMemory) != 0u) {
                    distinctRejectedSlotMemory_.fetch_add(1ull, std::memory_order_relaxed);
                }
                if ((rejectedBits & kFeatRootIndexedViews) != 0u) {
                    distinctRejectedRootIndexedViews_.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
            if (audit_->entries.size() < AuditState::kMaxEntries) {
                audit_->entries.push_back(snapshot);
            }
        }
        if (outSnapshot) {
            *outSnapshot = snapshot;
        }
    }
    catch (...) {
    }

    HANDLE file_ = INVALID_HANDLE_VALUE;
    uint64_t fileSize_ = 0ull;
    PackHeader header_{};
    std::vector<PackIndexEntry> index_;
    std::vector<uint32_t> dxbcIndex_;
    mutable std::unique_ptr<AuditState> audit_;
    mutable std::atomic<uint64_t> lookupHits_{0ull};
    mutable std::atomic<uint64_t> lookupMisses_{0ull};
    mutable std::atomic<uint64_t> rejectedByFeatureMask_{0ull};
    mutable std::atomic<uint64_t> bytesRead_{0ull};
    mutable std::atomic<uint64_t> computePsoCreated_{0ull};
    mutable std::atomic<uint64_t> computePsoFailed_{0ull};
    mutable std::atomic<uint64_t> graphicsPsoCreated_{0ull};
    mutable std::atomic<uint64_t> graphicsPsoFailed_{0ull};
    mutable std::atomic<uint64_t> meshPsoCreated_{0ull};
    mutable std::atomic<uint64_t> meshPsoFailed_{0ull};
    mutable std::atomic<uint64_t> libraryCacheHits_{0ull};
    mutable std::atomic<uint64_t> msSchedAttempts_{0ull};
    mutable std::atomic<uint64_t> gfxSchedRejAs_{0ull};
    mutable std::atomic<uint64_t> gfxSchedRejStage_{0ull};
    mutable std::atomic<uint64_t> gfxSchedRejDepthBounds_{0ull};
    mutable std::atomic<uint64_t> gfxSchedRejParse_{0ull};
    mutable std::atomic<uint64_t> gfxSchedRejPackMiss_{0ull};
    mutable std::atomic<uint64_t> gfxSchedRejPrep_{0ull};
    mutable std::atomic<uint64_t> eagerRegistered_{0ull};
    mutable std::atomic<uint64_t> lazyRegistered_{0ull};
    mutable std::atomic<uint64_t> lazyMaterialized_{0ull};
    mutable std::atomic<uint64_t> lazyCacheHits_{0ull};
    mutable std::atomic<uint64_t> lazyDedupHits_{0ull};
    mutable std::atomic<uint64_t> findPackMisses_{0ull};
    mutable std::atomic<uint64_t> findFeatureRejects_{0ull};
    mutable std::atomic<uint64_t> rejectedSlotMemory_{0ull};
    mutable std::atomic<uint64_t> rejectedRootIndexedViews_{0ull};
    mutable std::atomic<uint64_t> rejectedOtherFeature_{0ull};
    mutable std::atomic<uint64_t> distinctRejectedSlotMemory_{0ull};
    mutable std::atomic<uint64_t> distinctRejectedRootIndexedViews_{0ull};
    mutable std::atomic<uint64_t> distinctPackMisses_{0ull};
};

} // namespace pc_compat::translated_shader_cache
