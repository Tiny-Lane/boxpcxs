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

// Compute shader families intentionally dropped when BVH ray-tracing traversal
// is disabled (matching Victory pipeline/make.rs left_out families):
//   - CS_RaytracingResolve: ~1,000 per-material ray hit shaders
//   - CS_ScreenProbes_ActivateRays: probe ray activation (runs against empty BVH)
enum class LeftOutComputeFamily : uint8_t {
    None = 0u,
    RaytracingResolve = 1u,
    ScreenProbesActivateRays = 2u,
};

[[nodiscard]] inline LeftOutComputeFamily DetectLeftOutComputeFamilyFromName(
    std::string_view text) noexcept
{
    if (text.empty()) {
        return LeftOutComputeFamily::None;
    }
    if (text.find("CS_RaytracingResolve") != std::string_view::npos) {
        return LeftOutComputeFamily::RaytracingResolve;
    }
    if (text.find("CS_ScreenProbes_ActivateRays") != std::string_view::npos) {
        return LeftOutComputeFamily::ScreenProbesActivateRays;
    }
    return LeftOutComputeFamily::None;
}

[[nodiscard]] inline LeftOutComputeFamily DetectLeftOutComputeFamilyFromBytes(
    const void* data, size_t byteLength) noexcept
{
    if (!data || byteLength < 20u) {
        return LeftOutComputeFamily::None;
    }
    constexpr size_t kMaxScanBytes = 4u * 1024u * 1024u;
    const size_t clampedLen = (byteLength > kMaxScanBytes) ? kMaxScanBytes : byteLength;
    return DetectLeftOutComputeFamilyFromName(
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
inline constexpr uint32_t kFeatBvhEmptyBranch    = 1u << 10u;
inline constexpr uint32_t kKnownPcshFeatures = kFeatSlotStrides | kFeatSlotTableStrides |
    kFeatSlotMemory | kFeatSpecialUserData | kFeatRootIndexedViews | kFeatDirectHeap |
    kFeatStaticSamplers | kFeatRootDescriptors | kFeatWaveOps | kFeatHalfViews | kFeatBvhEmptyBranch;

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
// (default OFF: demand waits for the configured budget; strict mode uses its
// own deadline). Disk cache hits can resolve inline.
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

// Demanded compute can be a one-time producer. Default to strict demand;
// explicit =0 or asynchronous diagnostic mode restores the bounded skip policy.
[[nodiscard]] inline bool StrictComputePsoDemand() noexcept
{
    static const bool strict = []() noexcept {
        wchar_t value[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_COMPUTE_PSO_STRICT", value, static_cast<DWORD>(std::size(value)));
        return !(len == 1u && value[0] == L'0');
    }();
    return strict && !LazyComputePsoAsyncOnMiss();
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
    [[nodiscard]] bool HasKnownTarget() const noexcept
    {
        // PCSHPK01 v1: RDNA, validation, half views, BVH branch, max wave.
        constexpr uint32_t knownFlags = 0xFF0Fu;
        return (targetFlags & ~knownFlags) == 0u &&
            (MaxWave() == 32u || MaxWave() == 64u);
    }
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

[[nodiscard]] std::wstring ResolveDefaultPackPath() noexcept;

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
    // A title table slot has one resolved heap offset for this stage packing.
    // Never carry this memo across draws or dispatches: descriptor contents can change.
    std::array<uint32_t, 256> tableOffsets;
    std::array<uint64_t, 4> resolvedTableSlots{};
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
            const uint64_t bit = uint64_t{1} << (u.slot % 64u);
            auto& resolved = resolvedTableSlots[u.slot / 64u];
            if ((resolved & bit) == 0u) {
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
                tableOffsets[u.slot] = heapIndex * (isSampler ? 16u : 32u);
                resolved |= bit;
            }
            outDwords[u.index] = tableOffsets[u.slot];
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
    PackCache() noexcept;
    ~PackCache();
    PackCache(const PackCache&) = delete;
    PackCache& operator=(const PackCache&) = delete;

    static PackCache& DefaultInstance() noexcept;

    // Note: move ctor only for static init helper above.
    PackCache(PackCache&& other) noexcept;

    bool Open(const wchar_t* packPath) noexcept;
    void Close() noexcept;

    [[nodiscard]] bool IsLoaded() const noexcept { return file_ != INVALID_HANDLE_VALUE && !index_.empty(); }
    [[nodiscard]] const PackHeader& Header() const noexcept { return header_; }
    [[nodiscard]] size_t EntryCount() const noexcept { return index_.size(); }
    [[nodiscard]] const PackIndexEntry& EntryAt(size_t i) const noexcept { return index_[i]; }

    // O(log N) index-only lookup by (stage, sourceSha256). Lock-free after Open().
    [[nodiscard]] const PackIndexEntry* FindIndexEntry(
        Stage stage, const std::array<uint8_t, 32>& sha256) const noexcept;

    [[nodiscard]] const PackIndexEntry* TryLookupByDxbcHash(
        Stage stage, const std::array<uint8_t, 16>& hash) const noexcept;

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
        const LinkedMeshLookup* linkedMesh = nullptr) const noexcept;

    // Linked stages share a domain-separated key and have no standalone DXBC alias.
    [[nodiscard]] bool FindLinkedMeshPair(
        const D3D12_SHADER_BYTECODE& mesh, const D3D12_SHADER_BYTECODE& pixel,
        uint32_t rejectMask, bool collectMiss,
        const PackIndexEntry*& meshEntry, const PackIndexEntry*& pixelEntry) const noexcept;

    [[nodiscard]] std::vector<MeshShaderPair> SnapshotMissingMeshPairs() const noexcept;

    bool LoadRecordFromEntry(const PackIndexEntry& entry, TranslatedShaderRecord& out) const noexcept;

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
        bool isMesh) noexcept;

    HRESULT PrepareGraphicsTemplateFromEntries(
        ID3D12Device* device,
        const PackIndexEntry& primaryEntry,
        const PackIndexEntry* psEntry,
        bool isMesh,
        PreparedGraphicsTemplate& outTemplate) const noexcept;

    HRESULT PrepareComputeFromEntry(
        ID3D12Device* device,
        const PackIndexEntry& entry,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedComputePlan>& outPlan,
        std::vector<uint8_t>& outDxil) const noexcept;

    HRESULT PrepareGraphicsOrMeshFromEntries(
        ID3D12Device* device,
        const PackIndexEntry& primaryEntry,
        const PackIndexEntry* psEntry,
        bool isMesh,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& fixedDesc,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
        std::vector<uint8_t>& outPrimaryDxil,
        std::vector<uint8_t>& outPsDxil) const noexcept;

    void NoteExternalComputePsoResult(bool ok, bool fromLib) const noexcept;
    void NoteExternalGraphicsPsoResult(bool isMesh, bool ok, bool fromLib) const noexcept;
    void NoteMsSchedAttempt() const noexcept;
    void NoteGfxSchedRejectAs() const noexcept;
    void NoteGfxSchedRejectStage() const noexcept;
    void NoteGfxSchedRejectDepthBounds() const noexcept;
    void NoteGfxSchedRejectParse() const noexcept;
    void NoteGfxSchedRejectPackMiss() const noexcept;
    void NoteGfxSchedRejectPrep() const noexcept;
    void NoteEagerRegistered() const noexcept;
    void NoteLazyRegistered() const noexcept;
    void NoteLazyMaterialized(bool fromCache, bool fromDedup = false) const noexcept;

    bool TryLoad(Stage stage, const D3D12_SHADER_BYTECODE& originalSource,
                 TranslatedShaderRecord& out,
                 uint32_t rejectFeatureMask = kDefaultRejectFeatureMask) const noexcept;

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
        const PipelineLibraryHooks* libraryHooks = nullptr) const noexcept;

    // On-demand Graphics (VS + optional PS) PSO creation from pack cache.
    HRESULT TryCreateGraphicsPipeline(
        ID3D12Device* device,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& baseDesc,
        REFIID iid,
        void** outPso,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
        uint32_t rejectFeatureMask = kDefaultRejectFeatureMask,
        const PipelineLibraryHooks* libraryHooks = nullptr) const noexcept;

    // baseDesc.VS carries the title stream's MS bytecode when its stage tag is MS.
    HRESULT TryCreateMeshGraphicsPipeline(
        ID3D12Device* device,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& baseDesc,
        REFIID iid,
        void** outPso,
        Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRootSig,
        std::shared_ptr<const TranslatedGraphicsPlan>& outPlan,
        uint32_t rejectFeatureMask = kDefaultRejectFeatureMask,
        const PipelineLibraryHooks* libraryHooks = nullptr) const noexcept;

    [[nodiscard]] std::vector<ShaderAuditEntry> SnapshotAuditEntries() const noexcept;
    [[nodiscard]] std::array<char, 640u> FormatTelemetryLine() const noexcept;
    [[nodiscard]] CacheTelemetrySnapshot Telemetry() const noexcept;

private:
    struct AuditState;

    void RecordShaderAudit_(
        const std::array<uint8_t, 32>& sha256,
        Stage stage,
        uint32_t featureMask,
        uint32_t rejectedBits,
        bool foundInPack,
        ShaderAuditEntry* outSnapshot) const noexcept;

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
