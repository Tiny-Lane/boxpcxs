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
#include <bitset>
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
#include <type_traits>
#include <utility>
#include <vector>

#include "../common/pc_compat_hash.h"
#include "../common/runtime_context.h"
#include "srv_backing/srv_backing_formats.h"
#include "translated/translated_runtime_helpers.h"
#include "translated/translated_root_signature_cache.h"
#include "view_reconcile/half_views_types.h"

namespace pc_compat {

struct ComputePsv0Counts {
    bool parsed = false;
    uint32_t cbvCount = 0u;
    uint32_t srvCount = 0u;
    uint32_t uavCount = 0u;
    uint32_t samplerCount = 0u;
    uint32_t totalResources = 0u;
    std::array<uint32_t, 3> threadGroupDimensions{};
    bool dxilOpsParsed = false;
    bool hasBufferUavWriteOp = false;
    bool hasTextureUavWriteOp = false;
    bool hasAtomicUavOp = false; // Legacy scan found an atomic with no target-kind proof.
    bool hasDirectHeapOp = false;
    bool hasUnknownUavOp = false;
    bool dxilOpsInvalid = false; // An included DXIL part failed inspection.
};

} // namespace pc_compat

namespace pc_compat::translated_shader_cache {

// PSV0 resource declarations are shared across DXIL shader stages.
bool ParseShaderPsv0Counts(std::span<const uint8_t> dxil, ComputePsv0Counts& outCounts,
                          uint32_t shaderFeatures = 0u) noexcept;

enum class Stage : uint32_t {
    Pixel = 0u,
    Vertex = 1u,
    Geometry = 2u,
    Compute = 5u,
    Mesh = 13u,
};

inline constexpr uint32_t kMaxUserDataDwords = 64u;
inline constexpr uint32_t kUserDataSpace = 0u;
inline constexpr uint32_t kSamplerSpace = 0u;
inline constexpr uint32_t kRootDescriptorSpace = 1u;
inline constexpr uint8_t kMinSyntheticRootSlot = 251u;
inline constexpr uint8_t kFirstHwRtTlasRegister = 230u;
inline constexpr uint8_t kLastHwRtTlasRegister = 241u;
inline constexpr uint8_t kHwRtTriangleRegisterDelta = 12u;
inline constexpr size_t kHwRtStaticTlasSlots = kLastHwRtTlasRegister - kFirstHwRtTlasRegister + 1u;
inline constexpr uint8_t kSlotStridesRegister = 255u;
inline constexpr uint8_t kSlotTableStridesRegister = 252u;
inline constexpr uint8_t kSlotViewAddressesRegister = 251u;
inline constexpr uint8_t kSlotDynamicTlasRegister = 217u;
inline constexpr uint8_t kSlotMemoryRegister = 254u;
inline constexpr uint8_t kSlotFaultsRegister = 253u;
// Separate from the optional slot-memory fault ABI. u255 and t255
// are distinct D3D12 namespaces in the synthesized compute signature.
inline constexpr uint8_t kRegisterFaultUav = 255u;
inline constexpr uint8_t kSamplerClassesSrv = 250u;

[[nodiscard]] inline constexpr bool IsHwRtTlasRootSlot(uint8_t slot) noexcept
{
    return slot >= kFirstHwRtTlasRegister && slot <= kLastHwRtTlasRegister;
}

[[nodiscard]] inline constexpr bool IsHwRtTriangleInstanceSlot(uint8_t slot) noexcept
{
    return slot >= kFirstHwRtTlasRegister - kHwRtTriangleRegisterDelta &&
        slot <= kLastHwRtTlasRegister - kHwRtTriangleRegisterDelta;
}
inline constexpr uint32_t kViewAddressTableEntries = 1u << 21u;
inline constexpr uint32_t kViewAddressEntryBytes = 8u;
inline constexpr uint64_t kViewAddressTableBytes =
    uint64_t{kViewAddressTableEntries} * kViewAddressEntryBytes;

// Verified flat GPU address-space directory ABI (kFeatSlotMemory).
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

// Shader plan feature bits.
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
inline constexpr uint32_t kFeatPreciseDirectHeapClass = 1u << 11u;
inline constexpr uint32_t kFeatDirectResourceHeapRead = 1u << 12u;
inline constexpr uint32_t kFeatDirectResourceHeapUav  = 1u << 13u;
inline constexpr uint32_t kFeatDirectSamplerHeap      = 1u << 14u;
inline constexpr uint32_t kFeatDirectResourceHeapBufferRead  = 1u << 15u;
inline constexpr uint32_t kFeatDirectResourceHeapTextureRead = 1u << 16u;
inline constexpr uint32_t kFeatDirectResourceHeapBufferUav   = 1u << 17u;
inline constexpr uint32_t kFeatDirectResourceHeapTextureUav  = 1u << 18u;
inline constexpr uint32_t kFeatSlotViewAddresses             = 1u << 19u;
inline constexpr uint32_t kFeatHwRtRayQuery                  = 1u << 20u;
// Compute lowering proved that SlotMemory is only used to read title pages.
inline constexpr uint32_t kFeatSlotMemoryReadOnly            = 1u << 21u;
inline constexpr uint32_t kFeatHwRtTrianglePositions         = 1u << 22u;
inline constexpr uint32_t kFeatHwRtDynamicTlas                = 1u << 23u;
// Write classification comes from actual optimized DXIL instructions.
// The per-kind write bits include atomics to that kind of annotated resource.
inline constexpr uint32_t kFeatUavWriteKinds                  = 1u << 24u;
inline constexpr uint32_t kFeatBufferUavWrite                 = 1u << 25u;
inline constexpr uint32_t kFeatTextureUavWrite                = 1u << 26u;
inline constexpr uint32_t kUavWriteKindBits = kFeatBufferUavWrite | kFeatTextureUavWrite;
inline constexpr uint32_t kHwRtQueryFeatures = kFeatHwRtRayQuery | kFeatHwRtDynamicTlas;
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

// Only graphics recording implements the indexed-table binding transaction.
// Keep the R137 GPU validation path opt-in while its coverage is incomplete.
[[nodiscard]] inline bool GraphicsRootIndexedViewsEnabled() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_GRAPHICS_ROOT_INDEXED_VIEWS", value, 2u) == 1u &&
               value[0] == L'1';
    }();
    return enabled;
}

// USER_BVH_EMPTY is a dispatch-wide opt-out, not proof about any specific
// node address. The existing shader traversal handles absent pages with
// address-level misses and fault publication. Never suppress those faults
// merely because a CPU-side completion marker has not been observed yet:
// a producer may be recorded earlier in the same list or another queue.
[[nodiscard]] inline constexpr bool BvhEmptyUserData(bool traversalEnabled) noexcept
{
    return !traversalEnabled;
}

// Unknown producers keep conservative access until all stages are classified.
[[nodiscard]] inline bool HasPreciseDirectHeapClass(uint32_t features) noexcept
{
    return (features & kFeatPreciseDirectHeapClass) != 0u;
}

[[nodiscard]] inline bool UsesDirectResourceHeap(uint32_t features) noexcept
{
    if (HasPreciseDirectHeapClass(features)) {
        return (features & (kFeatDirectResourceHeapRead | kFeatDirectResourceHeapUav)) != 0u;
    }
    return (features & kFeatDirectHeap) != 0u;
}

[[nodiscard]] inline bool UsesDirectResourceHeapUav(uint32_t features) noexcept
{
    if (HasPreciseDirectHeapClass(features)) {
        return (features & kFeatDirectResourceHeapUav) != 0u;
    }
    return (features & kFeatDirectHeap) != 0u;
}

[[nodiscard]] inline bool UsesDirectResourceHeapBufferRead(uint32_t features) noexcept
{
    if (!HasPreciseDirectHeapClass(features)) {
        return (features & kFeatDirectHeap) != 0u;
    }
    if ((features & kFeatDirectResourceHeapRead) == 0u) {
        return false;
    }
    if ((features & (kFeatDirectResourceHeapBufferRead | kFeatDirectResourceHeapTextureRead)) != 0u) {
        return (features & kFeatDirectResourceHeapBufferRead) != 0u;
    }
    // An unclassified read can touch either texture or buffer storage.
    return true;
}

[[nodiscard]] inline bool UsesDirectResourceHeapTextureRead(uint32_t features) noexcept
{
    if (!HasPreciseDirectHeapClass(features)) {
        return (features & kFeatDirectHeap) != 0u;
    }
    if ((features & kFeatDirectResourceHeapRead) == 0u) {
        return false;
    }
    if ((features & (kFeatDirectResourceHeapBufferRead | kFeatDirectResourceHeapTextureRead)) != 0u) {
        return (features & kFeatDirectResourceHeapTextureRead) != 0u;
    }
    return true;
}

[[nodiscard]] inline bool UsesDirectResourceHeapBufferUav(uint32_t features) noexcept
{
    if (!HasPreciseDirectHeapClass(features)) {
        return (features & kFeatDirectHeap) != 0u;
    }
    if ((features & kFeatDirectResourceHeapUav) == 0u) {
        return false;
    }
    if ((features & (kFeatDirectResourceHeapBufferUav | kFeatDirectResourceHeapTextureUav)) != 0u) {
        return (features & kFeatDirectResourceHeapBufferUav) != 0u;
    }
    return true;
}

[[nodiscard]] inline bool UsesDirectResourceHeapTextureUav(uint32_t features) noexcept
{
    if (!HasPreciseDirectHeapClass(features)) {
        return (features & kFeatDirectHeap) != 0u;
    }
    if ((features & kFeatDirectResourceHeapUav) == 0u) {
        return false;
    }
    if ((features & (kFeatDirectResourceHeapBufferUav | kFeatDirectResourceHeapTextureUav)) != 0u) {
        return (features & kFeatDirectResourceHeapTextureUav) != 0u;
    }
    return true;
}

[[nodiscard]] inline bool UsesDirectSamplerHeap(uint32_t features) noexcept
{
    if (HasPreciseDirectHeapClass(features)) {
        return (features & kFeatDirectSamplerHeap) != 0u;
    }
    return (features & kFeatDirectHeap) != 0u;
}

[[nodiscard]] inline bool NeedsBindlessHeapUmaRefresh(uint32_t features) noexcept
{
    if (HasPreciseDirectHeapClass(features)) {
        return UsesDirectResourceHeapBufferRead(features) ||
               UsesDirectResourceHeapBufferUav(features);
    }
    return (features & kFeatSlotStrides) != 0u;
}

[[nodiscard]] inline constexpr uint32_t MergeStageFeatureMasks(uint32_t a, uint32_t b) noexcept
{
    uint32_t merged = a | b;
    if (((a & kFeatPreciseDirectHeapClass) != 0u) && ((b & kFeatPreciseDirectHeapClass) != 0u)) {
        constexpr uint32_t kReadKinds =
            kFeatDirectResourceHeapBufferRead | kFeatDirectResourceHeapTextureRead;
        constexpr uint32_t kUavKinds =
            kFeatDirectResourceHeapBufferUav | kFeatDirectResourceHeapTextureUav;
        const bool aReadUncat =
            (a & kFeatDirectResourceHeapRead) != 0u && (a & kReadKinds) == 0u;
        const bool bReadUncat =
            (b & kFeatDirectResourceHeapRead) != 0u && (b & kReadKinds) == 0u;
        if (aReadUncat || bReadUncat) {
            merged |= kReadKinds;
        }
        const bool aUavUncat =
            (a & kFeatDirectResourceHeapUav) != 0u && (a & kUavKinds) == 0u;
        const bool bUavUncat =
            (b & kFeatDirectResourceHeapUav) != 0u && (b & kUavKinds) == 0u;
        if (aUavUncat || bUavUncat) {
            merged |= kUavKinds;
        }
        return merged;
    }
    return merged & ~kFeatPreciseDirectHeapClass;
}

// Root parameter kind values used in shader UserData entries.
inline constexpr uint8_t kRootKindConstants = 0u;
inline constexpr uint8_t kRootKindDescriptor = 1u;
inline constexpr uint8_t kRootKindTable = 3u;
inline constexpr uint8_t kRootKindOther = 255u;

// Special kRootKindOther user-data codes (kFeatSpecialUserData).
inline constexpr uint32_t kUserMemoryBase       = 0x100u;
inline constexpr uint32_t kUserViewAddressLo    = 0x101u;
inline constexpr uint32_t kUserViewAddressHi    = 0x102u;
inline constexpr uint32_t kUserViewBias         = 0x103u;
inline constexpr uint32_t kUserRootAddressLo    = 0x104u;
inline constexpr uint32_t kUserRootAddressHi    = 0x105u;
inline constexpr uint32_t kUserDispatchThreadsX = 0x106u;
inline constexpr uint32_t kUserNanSlot          = 0x107u;
inline constexpr uint32_t kUserBvhEmpty         = 0x108u;
inline constexpr uint32_t kUserDispatchGroupOffsetX = 0x109u;
inline constexpr uint32_t kUserRtGeometryHeapBase = 0x10au;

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
    uint8_t accessFlags = 0u;
    uint8_t rawUavDwordMask = 0u;

    [[nodiscard]] bool HasExactAccessFlags() const noexcept
    {
        return (accessFlags & pc_compat::kShaderTableAccessClassified) != 0u;
    }
    [[nodiscard]] bool MayAccessCbv() const noexcept
    {
        return HasExactAccessFlags()
            ? ((accessFlags & pc_compat::kShaderTableAccessCbv) != 0u)
            : true;
    }
    [[nodiscard]] bool MayAccessBufferSrv() const noexcept
    {
        return HasExactAccessFlags()
            ? ((accessFlags & pc_compat::kShaderTableAccessBufferSrv) != 0u)
            : true;
    }
    [[nodiscard]] bool MayAccessTextureSrv() const noexcept
    {
        return HasExactAccessFlags()
            ? ((accessFlags & pc_compat::kShaderTableAccessTextureSrv) != 0u)
            : true;
    }
    [[nodiscard]] bool MayAccessBufferUav() const noexcept
    {
        return HasExactAccessFlags()
            ? ((accessFlags & pc_compat::kShaderTableAccessBufferUav) != 0u)
            : true;
    }
    [[nodiscard]] bool MayAccessTextureUav() const noexcept
    {
        return HasExactAccessFlags()
            ? ((accessFlags & pc_compat::kShaderTableAccessTextureUav) != 0u)
            : true;
    }
    [[nodiscard]] bool MayAccessAnyUav() const noexcept
    {
        return MayAccessBufferUav() || MayAccessTextureUav();
    }
    [[nodiscard]] bool IsDynamicSpan() const noexcept
    {
        return (accessFlags & pc_compat::kShaderTableAccessDynamicSpan) != 0u;
    }
};

struct HwRtTlasBinding {
    uint8_t tlasSlot = 0u;   // Synthetic root SRV register in [230..241], space 1
    uint8_t tableSlot = 0u;  // Console root descriptor table parameter index
    uint32_t tableDword = 0u; // Dword offset within the table holding the TLAS descriptor
    uint32_t triangleGeometryUserIndex = UINT_MAX; // Derived from the validated user-data entry
};

// An immutable DXIL range pins its backing mapping or owned file read. Keep
// the range with the prepared PSO so native descriptors remain valid through
// cache eviction, asynchronous compilation and producer teardown.
class DxilBytecode {
public:
    DxilBytecode() noexcept = default;

    template<class Owner>
    DxilBytecode(const std::shared_ptr<Owner>& storage, std::span<const uint8_t> bytes) noexcept
        : data_(storage, bytes.data()), size_(bytes.size()) {}

    [[nodiscard]] const uint8_t* data() const noexcept { return data_.get(); }
    [[nodiscard]] size_t size() const noexcept { return data_ ? size_ : 0u; }
    [[nodiscard]] bool empty() const noexcept { return size() == 0u; }
    [[nodiscard]] std::span<const uint8_t> Bytes() const noexcept { return {data(), size()}; }

private:
    std::shared_ptr<const uint8_t> data_;
    size_t size_ = 0u;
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
    DxilBytecode dxil;
    std::vector<TranslatedTableSpan> tableSpans;
    std::vector<pc_compat::HalfViewPlace> halfViews;
    std::vector<HwRtTlasBinding> tlasBindings;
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
    std::vector<HwRtTlasBinding> tlasBindings;

    ComputePsv0Counts psv0{};

    [[nodiscard]] const HwRtTlasBinding* FindTlasBinding(uint8_t tlasSlot) const noexcept
    {
        for (const auto& b : tlasBindings) {
            if (b.tlasSlot == tlasSlot) {
                return &b;
            }
        }
        return nullptr;
    }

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

    [[nodiscard]] bool HasBoundViewTable() const noexcept
    {
        if (!tableSpans.empty()) {
            return true;
        }
        for (const auto& u : userData) {
            if (u.rootKind == kRootKindTable) {
                return true;
            }
        }
        return false;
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

    // The descriptor expression uses a wrapping i32 byte address and a logical right shift by
    // five. Match that calculation before the caller checks the table span.
    [[nodiscard]] static constexpr uint32_t EvaluateRootIndexedDescriptorIndex(
        const RootIndexedViewSpec& spec, uint32_t constantValue) noexcept
    {
        if (static_cast<uint32_t>(spec.shift) > 31u) {
            return (std::numeric_limits<uint32_t>::max)();
        }
        const uint32_t byteAddr = spec.byteOffset + (constantValue << spec.shift);
        return byteAddr >> 5u;
    }
};

inline TranslatedStagePlan MakeTranslatedStagePlan(TranslatedShaderRecord& record, uint32_t param) noexcept
{
    TranslatedStagePlan plan{record.stage, param, record.userDataDwords, record.featureMask,
            std::move(record.userData), std::move(record.tableSpans),
            std::move(record.rootIndexedViews), std::move(record.halfViews),
            std::move(record.tlasBindings)};
    // Native compute can synthesize and validate the binding layout before
    // assigning DXC work. Its worker fills PSV0 only from validated host code.
    if (!record.dxil.empty())
        ParseShaderPsv0Counts(record.dxil.Bytes(), plan.psv0, record.featureMask);
    return plan;
}

struct TranslatedStrideBindings {
    uint32_t slotStridesParamIndex = UINT_MAX;
    uint32_t slotTableStridesParamIndex = UINT_MAX;
    uint32_t slotViewAddressesParamIndex = UINT_MAX;

    [[nodiscard]] bool Required() const noexcept
    {
        return slotStridesParamIndex != UINT_MAX || slotTableStridesParamIndex != UINT_MAX;
    }

    [[nodiscard]] bool HasViewAddresses() const noexcept
    {
        return slotViewAddressesParamIndex != UINT_MAX;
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

// A native table lookup names a physical slot, not the logical register
// of the guest root. Keep enough type information to check the staged view.
struct NativeView {
    enum class Kind : uint8_t {
        None, Constants, Structured, Texture2D, Line, Surface, Volume, BufferUav, UintUav,
        DwordSrv, // Reflected buffer, specialized to RAW or UINT on first use.
        UintSrv, Texture3D, Texture2DArray, SurfaceArray, Texture1D, TextureCube, RootSrv,
        Bvh // Guest nodes in a bounded RAW table view, distinct from a host TLAS.
    };
    Kind kind = Kind::None;
    uint8_t table = 0;
    uint16_t ordinal = 0;
    uint32_t bytes = 0; // Exclusive end of static accesses, in view-relative bytes.
    uint32_t stride = 0; // Guest structure size before normalization to RAW.
    bool uint4 = false; // Packed four-word stores require a lossless UINT view.
    bool variableAddress = false; // Any dynamic buffer operand requires the original view contract.
    // FSSM records a typed binding as a DWORD. The consuming FORMAT
    // instruction determines the number of channels required at Close.
    uint8_t floatChannels = 0;
    // Pure stores and packed images with only X reads can use a second handle.
    // One dispatch-local root bit chooses it from the immutable leased view.
    bool alternateUav = false;
    // A DWORD IMAGE_ATOMIC requires an exact R32_UINT surface. It cannot use the
    // packed-vector or dispatch-selected scalar fallback of ordinary stores.
    bool scalarUintUav = false;
    // PSV UsedByAtomic64 plus a matching wide MIMG instruction require a
    // single 64-bit atomic texel, bound as R32G32_UINT under SM 6.6.
    bool atomic64 = false;
    // BVH table entries can supply a title VA to the page directory.
    // This path never binds the same entry as a host TLAS or RAW SRV.
    bool guestAddress = false;
};

// Typed and RAW aliases share a physical descriptor ordinal. Keep the
// decision identical in the HLSL emitter, root plan and live view checks.
inline bool HasNativeRawTwin(std::span<const NativeView> views, const NativeView& view) noexcept
{
    using Kind=NativeView::Kind;
    if (view.kind!=Kind::Structured && view.kind!=Kind::UintSrv) return false;
    const Kind peer=view.kind==Kind::Structured ? Kind::UintSrv : Kind::Structured;
    return std::any_of(views.begin(),views.end(),[&](const auto& v) {
        return v.kind==peer && v.table==view.table && v.ordinal==view.ordinal;
    });
}

// Bits are indexed by compact view index, never by the guest's potentially
// sparse table ordinal. Avoid any root cost when no alternative is legal.
inline uint32_t NativeUavMaskDwords(std::span<const NativeView> views) noexcept
{
    for (size_t n=views.size();n>0;--n)
        if (views[n-1].alternateUav) return static_cast<uint32_t>((n+31)/32);
    return 0;
}

// Direct samplers can be rewritten between dispatches. Keep the
// instruction requirements with the slot, never a cached live token.
struct NativeSamplerUse {
    UINT slot;
    bool comparison;
    bool gather;
    // For a root-derived index, slot is the additional slot bias.
    UINT root=UINT_MAX, dword=0;
};

struct NativeConstantBlock {
    UINT slot, count, reg, space;
};

inline constexpr UINT kNativeRootBoundSpace=2147483646u;
struct NativeRootSrv {
    UINT slot, reg, space, bytes;
    bool variableAddress;
    UINT boundParameter=UINT_MAX;
};

// Keep the guest expansion with the binding. Both use TRIANGLE on the host
// but only rectangles have a generated geometry shader.
enum class PrimitiveExpansion : uint8_t { None, Rectangle, Quad };

// Physical requirements retained for command recording on the original root.
struct NativeGraphicsLayout {
    PrimitiveExpansion expansion = PrimitiveExpansion::None;
    std::vector<NativeView> views;
    std::vector<NativeRootSrv> rootSrvs;
    std::vector<NativeConstantBlock> constants;
    std::vector<NativeSamplerUse> samplers;
};

struct TranslatedComputePlan {
    uint32_t registerFaultParam = UINT_MAX;
    uint32_t samplerClassesParam = UINT_MAX;
    std::vector<NativeView> nativeViews;
    // Compact list of sampler descriptors read from the bound heap.
    // These have separate lifetime and addressing from static samplers.
    std::vector<NativeSamplerUse> nativeSamplerSlots;
    bool RequiresNativeViews() const noexcept { return !nativeViews.empty(); }
    TranslatedStagePlan cs{};
    std::vector<DesktopRootDescriptorBind> rootDescriptors;
    uint32_t featureMask = 0u;
    uint32_t viewHeapLimit = 0u;
    uint32_t rawViewsBase = 0u;
    std::array<uint32_t, 3> threadGroupDimensions{};
    std::array<uint8_t, 32> sourceSha256{};
    TranslatedStrideBindings strides{};
    TranslatedMemoryBindings memory{};
    std::array<uint8_t, 32> hostPipelineIdentity{};
    bool allStaticSamplersPrimed = false;
    // FNV-1a over each static sampler's words and primed placement, in root
    // order. Distinguishes persistent PSO keys when the same sampler set is
    // primed at different places or ordered differently in the root.
    uint64_t staticSamplerOrderDigest = 0ull;
};

struct TranslatedGraphicsPlan {
    // Host-only resources appended after the guest root. A checked MS
    // and a dynamically indexed PS can report to the same fault word.
    UINT shaderFaultParam = UINT_MAX;
    UINT samplerClassesParam = UINT_MAX;
    // Absent for stages that use a synthesized user-data root.
    std::shared_ptr<const NativeGraphicsLayout> nativeLayout;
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
    UINT sampleMask = UINT_MAX;
    std::vector<InputElement> inputElements;
    std::array<uint8_t, 32> hostPipelineIdentity{};
    bool allStaticSamplersPrimed = false;
    uint64_t staticSamplerOrderDigest = 0ull;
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
        uint64_t resolvedOffset64 = e.AlignedByteOffset;
        if (resolvedOffset64 == D3D12_APPEND_ALIGNED_ELEMENT) {
            const uint64_t baseOffset = (e.InputSlot < runningOffset.size())
                ? runningOffset[e.InputSlot]
                : 0u;
            // D3D12 aligns APPEND_ALIGNED_ELEMENT up to min(4, max(1, elemBytes)).
            const uint64_t align = (elemBytes >= 4u) ? 4u : ((elemBytes >= 2u) ? 2u : 1u);
            const uint64_t rem = baseOffset % align;
            resolvedOffset64 = (rem == 0u) ? baseOffset : (baseOffset + (align - rem));
        }
        const UINT resolvedOffset = static_cast<UINT>(
            (std::min)(resolvedOffset64, static_cast<uint64_t>((std::numeric_limits<UINT>::max)())));
        out.push_back(TranslatedGraphicsPlan::InputElement{
            e.InputSlot,
            resolvedOffset,
            e.Format,
            e.InputSlotClass});
        if (e.InputSlot < runningOffset.size()) {
            runningOffset[e.InputSlot] = static_cast<UINT>(
                (std::min)(resolvedOffset64 + elemBytes,
                    static_cast<uint64_t>((std::numeric_limits<UINT>::max)())));
        }
    }
}

// Console hardware ignores blend state on integer render targets, while Desktop D3D12
// rejects pipelines that leave BlendEnable=TRUE on integer RTV formats.
inline bool SanitizeIntegerRtBlend(D3D12_BLEND_DESC& blend,
    const DXGI_FORMAT* formats, UINT targetCount) noexcept
{
    const UINT count = (std::min)(targetCount, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    if (!blend.IndependentBlendEnable && !blend.RenderTarget[0].BlendEnable) return false;
    bool changed = false;
    for (UINT i = 0; i < count; ++i) {
        if (!pc_compat::srv_backing::IsIntegerUmaSrvFormat(formats[i])) continue;
        // Expand shared state once, before changing even RT0. A later float
        // attachment must keep the original blend factors and write mask.
        if (!blend.IndependentBlendEnable) {
            for (UINT other = 1; other < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++other)
                blend.RenderTarget[other] = blend.RenderTarget[0];
            blend.IndependentBlendEnable = TRUE;
        }
        if (blend.RenderTarget[i].BlendEnable) {
            blend.RenderTarget[i].BlendEnable = FALSE;
            changed = true;
        }
    }
    return changed;
}

// Single implementation lives in common/pc_compat_hash.h. These names are
// compatibility aliases for existing detail:: callers outside this file.
inline constexpr uint64_t kFnv1a64OffsetBasis = pc_compat::hash::kFnv1a64OffsetBasis;
inline constexpr uint64_t kFnv1a64Prime = pc_compat::hash::kFnv1a64Prime;
using pc_compat::hash::Fnv1a64Update;

inline uint64_t HashInputLayout64(uint64_t h, const D3D12_INPUT_LAYOUT_DESC& layout) noexcept
{
    h = pc_compat::hash::Fnv1a64Update(h, &layout.NumElements, sizeof(layout.NumElements));
    for (UINT i = 0u; i < layout.NumElements && layout.pInputElementDescs; ++i) {
        const auto& e = layout.pInputElementDescs[i];
        if (e.SemanticName) {
            h = pc_compat::hash::Fnv1a64Update(h, e.SemanticName, std::strlen(e.SemanticName));
        }
        h = pc_compat::hash::Fnv1a64Update(h, &e.SemanticIndex, sizeof(e.SemanticIndex));
        h = pc_compat::hash::Fnv1a64Update(h, &e.Format, sizeof(e.Format));
        h = pc_compat::hash::Fnv1a64Update(h, &e.InputSlot, sizeof(e.InputSlot));
        h = pc_compat::hash::Fnv1a64Update(h, &e.AlignedByteOffset, sizeof(e.AlignedByteOffset));
        h = pc_compat::hash::Fnv1a64Update(h, &e.InputSlotClass, sizeof(e.InputSlotClass));
        h = pc_compat::hash::Fnv1a64Update(h, &e.InstanceDataStepRate, sizeof(e.InstanceDataStepRate));
    }
    return h;
}

// Preserve the byte layout used by existing cache keys and replay records, but
// discard the SDK padding between or after fields. Descriptor copies need not
// initialize that padding, and the driver does not consume it as state.
template<class T>
inline std::array<uint8_t, sizeof(T)> CanonicalGraphicsFixedStateBytes(const T& value) noexcept
{
    static_assert(std::is_trivially_copyable_v<T>);
    std::array<uint8_t, sizeof(T)> bytes;
    std::memcpy(bytes.data(), &value, bytes.size());
    if constexpr (std::is_same_v<T, D3D12_BLEND_DESC>) {
        using Target = D3D12_RENDER_TARGET_BLEND_DESC;
        constexpr size_t kMaskEnd = offsetof(Target, RenderTargetWriteMask) + sizeof(UINT8);
        for (size_t i = 0u; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            const size_t start = offsetof(T, RenderTarget) + i * sizeof(Target);
            std::fill_n(bytes.data() + start + kMaskEnd, sizeof(Target) - kMaskEnd, uint8_t{0});
        }
    } else if constexpr (std::is_same_v<T, D3D12_DEPTH_STENCIL_DESC> ||
                         std::is_same_v<T, D3D12_DEPTH_STENCIL_DESC1>) {
        constexpr size_t kMaskEnd = offsetof(T, StencilWriteMask) + sizeof(UINT8);
        constexpr size_t kFrontFace = offsetof(T, FrontFace);
        std::fill_n(bytes.data() + kMaskEnd, kFrontFace - kMaskEnd, uint8_t{0});
    }
    return bytes;
}

inline uint64_t HashGraphicsFixedState(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    bool depthBoundsTestEnable = false) noexcept
{
    uint64_t h = pc_compat::hash::kFnv1a64OffsetBasis;
    const auto blend = CanonicalGraphicsFixedStateBytes(desc.BlendState);
    h = pc_compat::hash::Fnv1a64Update(h, blend.data(), blend.size());
    h = pc_compat::hash::Fnv1a64Update(h, &desc.SampleMask, sizeof(desc.SampleMask));
    h = pc_compat::hash::Fnv1a64Update(h, &desc.RasterizerState, sizeof(desc.RasterizerState));
    const auto depthStencil = CanonicalGraphicsFixedStateBytes(desc.DepthStencilState);
    h = pc_compat::hash::Fnv1a64Update(h, depthStencil.data(), depthStencil.size());
    h = pc_compat::hash::Fnv1a64Update(h, &desc.IBStripCutValue, sizeof(desc.IBStripCutValue));
    // Hash the supplied state exactly. Only the PSO builder can lower an
    // Xbox topology after proving its shader and recording requirements.
    h = pc_compat::hash::Fnv1a64Update(h, &desc.PrimitiveTopologyType, sizeof(desc.PrimitiveTopologyType));
    h = pc_compat::hash::Fnv1a64Update(h, &desc.NumRenderTargets, sizeof(desc.NumRenderTargets));
    h = pc_compat::hash::Fnv1a64Update(h, desc.RTVFormats, sizeof(desc.RTVFormats));
    h = pc_compat::hash::Fnv1a64Update(h, &desc.DSVFormat, sizeof(desc.DSVFormat));
    h = pc_compat::hash::Fnv1a64Update(h, &desc.SampleDesc, sizeof(desc.SampleDesc));
    h = pc_compat::hash::Fnv1a64Update(h, &desc.NodeMask, sizeof(desc.NodeMask));
    h = pc_compat::hash::Fnv1a64Update(h, &desc.Flags, sizeof(desc.Flags));
    h = HashInputLayout64(h, desc.InputLayout);
    if (depthBoundsTestEnable) {
        const uint8_t dbt = 1u;
        h = pc_compat::hash::Fnv1a64Update(h, &dbt, sizeof(dbt));
    }
    return h;
}

inline uint32_t ReadU32(const uint8_t* p) noexcept
{
    uint32_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

// Returns the declared DXBC container length when valid, or fallbackLen otherwise.
[[nodiscard]] inline size_t ResolveDxbcContainerLength(
    const uint8_t* bytes, size_t bufferLength, bool* outValidDxbc = nullptr) noexcept
{
    if (outValidDxbc) {
        *outValidDxbc = false;
    }
    if (!bytes || bufferLength < 32u) {
        return bufferLength;
    }
    if (std::memcmp(bytes, "DXBC", 4u) == 0 && ReadU32(bytes + 20u) == 1u) {
        const uint32_t containerSize = ReadU32(bytes + 24u);
        if (containerSize >= 32u && containerSize <= bufferLength) {
            if (outValidDxbc) {
                *outValidDxbc = true;
            }
            return containerSize;
        }
    }
    return bufferLength;
}

// Validates a DXBC/DXIL container part table and locates the payload of the first
// chunk matching fourcc. Set requireExactTotalSize=true to reject trailing bytes.
[[nodiscard]] inline bool FindDxbcChunk(
    std::span<const uint8_t> container,
    const char (&fourcc)[5],
    std::span<const uint8_t>& outPayload,
    bool requireExactTotalSize = false) noexcept
{
    outPayload = {};
    if (container.size() < 32u || std::memcmp(container.data(), "DXBC", 4u) != 0) {
        return false;
    }
    if (requireExactTotalSize) {
        if (ReadU32(container.data() + 20u) != 1u ||
            ReadU32(container.data() + 24u) != container.size()) {
            return false;
        }
    }
    const uint32_t partCount = ReadU32(container.data() + 28u);
    if (partCount == 0u || partCount > 64u ||
        static_cast<size_t>(partCount) > (container.size() - 32u) / 4u) {
        return false;
    }
    const size_t tableEnd = 32u + 4u * static_cast<size_t>(partCount);
    for (uint32_t i = 0u; i < partCount; ++i) {
        const size_t off = ReadU32(container.data() + 32u + 4u * i);
        if (off < tableEnd || off > container.size() - 8u) {
            if (requireExactTotalSize) {
                return false;
            }
            continue;
        }
        const uint32_t size = ReadU32(container.data() + off + 4u);
        const size_t payload = off + 8u;
        if (size > container.size() - payload) {
            if (requireExactTotalSize) {
                return false;
            }
            continue;
        }
        if (std::memcmp(container.data() + off, fourcc, 4u) == 0) {
            outPayload = container.subspan(payload, size);
            return true;
        }
    }
    return false;
}

// Extracts compute shader [numthreads(x,y,z)] from a PSV0 PSVRuntimeInfo2 payload.
inline std::array<uint32_t, 3> ParseComputePsv0ThreadGroupDimensions(
    std::span<const uint8_t> psv0) noexcept
{
    if (psv0.size() >= 52u) {
        const uint32_t infoSize = ReadU32(psv0.data());
        if (infoSize >= 48u && static_cast<size_t>(infoSize) <= psv0.size() - 4u) {
            const uint8_t* info = psv0.data() + 4u;
            if (info[24] == static_cast<uint8_t>(Stage::Compute)) {
                const uint32_t tx = ReadU32(info + 36u);
                const uint32_t ty = ReadU32(info + 40u);
                const uint32_t tz = ReadU32(info + 44u);
                if (tx > 0u && ty > 0u && tz > 0u) {
                    return {tx, ty, tz};
                }
            }
        }
    }
    return {};
}

inline std::array<uint32_t, 3> ParseComputeDxilPsv0ThreadGroupDimensions(
    std::span<const uint8_t> dxil) noexcept
{
    std::span<const uint8_t> psv0;
    if (!FindDxbcChunk(dxil, "PSV0", psv0)) return {};
    return ParseComputePsv0ThreadGroupDimensions(psv0);
}

// Resolves the exact D3D12 primitive topology type declared by a DXIL Mesh Shader
// (from its PSV0 PSVRuntimeInfo1.MeshOutputTopology byte) so CreatePipelineState
// and ID3D12PipelineLibrary1::LoadPipeline always agree on topology.
inline D3D12_PRIMITIVE_TOPOLOGY_TYPE ResolveMeshOutputTopologyType(
    std::span<const uint8_t> dxil,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE fallback) noexcept
{
    std::span<const uint8_t> psv0;
    if (FindDxbcChunk(dxil, "PSV0", psv0) && psv0.size() >= 32u) {
        const uint32_t infoSize = ReadU32(psv0.data());
        if (infoSize >= 28u && static_cast<size_t>(infoSize) <= psv0.size() - 4u) {
            const uint8_t* info = psv0.data() + 4u;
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
    }
    if (fallback == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ||
        fallback == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) {
        return fallback;
    }
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
}

// Normalize the static sampler exactly once for both root synthesis and
// deterministic driver-table priming. Register/visibility are use-site fields.
inline D3D12_STATIC_SAMPLER_DESC MakeNativeStaticSampler(
    const StaticSamplerSpec& d, bool anisoPointMip) noexcept
{
    uint32_t filter = d.filter;
    if (!anisoPointMip && (filter & ~0x180u) == 0x54u) filter |= 1u;
    D3D12_STATIC_SAMPLER_DESC sd{};
    sd.Filter = static_cast<D3D12_FILTER>(filter);
    sd.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[0]);
    sd.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[1]);
    sd.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(d.address[2]);
    sd.MipLODBias = NormalizeStaticSamplerMipLodBias(d.mipLodBias);
    sd.MaxAnisotropy = d.maxAnisotropy;
    sd.ComparisonFunc = static_cast<D3D12_COMPARISON_FUNC>(d.comparison);
    sd.BorderColor = static_cast<D3D12_STATIC_BORDER_COLOR>(d.border);
    sd.MinLOD = NormalizeStaticSamplerFloat(d.minLod);
    sd.MaxLOD = NormalizeStaticSamplerFloat(d.maxLod);
    sd.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return sd;
}

} // namespace detail

struct StageSynthesisInput {
    const TranslatedShaderRecord* record = nullptr;
    D3D12_SHADER_VISIBILITY visibility = D3D12_SHADER_VISIBILITY_ALL;
};

// Hash the exact host root blob and ordered translated shader bytes, not
// the guest container identity. Both runtime and offline compilation use it.
std::array<uint8_t, 32> HostPipelineIdentity(
    const void* rootBytes, size_t rootSize, std::span<const StageSynthesisInput> stages);

inline void FormatHostPsoCacheKey(wchar_t (&out)[96], wchar_t tag,
    const std::array<uint8_t, 32>& identity, uint64_t stateHash, bool staticSamplers = false) noexcept
{
    constexpr wchar_t hex[] = L"0123456789abcdef";
    size_t pos = 0;
    out[pos++] = L'H';
    out[pos++] = tag;
    out[pos++] = L'_';
    for (auto b : identity) {
        out[pos++] = hex[b >> 4u];
        out[pos++] = hex[b & 15u];
    }
    out[pos++] = L'_';
    for (int shift = 60; shift >= 0; shift -= 4) out[pos++] = hex[(stateHash >> shift) & 15u];
    if (staticSamplers) {
        out[pos++] = L'_'; out[pos++] = L's'; out[pos++] = L's';
    }
    out[pos] = 0;
}

// Synthesizes the SM 6.6 bindless Desktop root signature matching one or more
// translated shader stages (CS alone, or VS + optional PS).
// Bumped when a release must pass over persisted sampler-order digests without
// touching serialized root-signature bytes; old _ss keys simply miss once.
inline constexpr uint32_t kStaticSamplerOrderGeneration = 1u;

inline uint64_t ComputeStaticSamplerOrderDigest(
    std::span<const D3D12_STATIC_SAMPLER_DESC> samplers,
    std::span<const uint32_t> places) noexcept
{
    uint64_t digest = pc_compat::hash::kFnv1a64OffsetBasis;
    static constexpr char kDomain[] = "PCPL-PRIMED-SAMPLER-ORDER-V1";
    digest = pc_compat::hash::Fnv1a64Update(digest, kDomain, sizeof(kDomain) - 1u);
    digest = pc_compat::hash::Fnv1a64Update(
        digest, &kStaticSamplerOrderGeneration, sizeof(kStaticSamplerOrderGeneration));
    for (size_t i = 0u; i < samplers.size(); ++i) {
        const auto words = EncodeStaticSamplerWords(samplers[i]);
        digest = pc_compat::hash::Fnv1a64Update(digest, words.data(), sizeof(words));
        const uint32_t place = i < places.size() ? places[i] : 0u;
        digest = pc_compat::hash::Fnv1a64Update(digest, &place, sizeof(place));
    }
    return digest;
}

inline HRESULT SynthesizeTranslatedRootSignatureWithStrides(
    ID3D12Device* device,
    std::span<const StageSynthesisInput> stages,
    bool allowInputAssembler,
    std::vector<DesktopRootDescriptorBind>& outRootDescriptors,
    ID3D12RootSignature** outRootSig,
    TranslatedStrideBindings* strides,
    TranslatedMemoryBindings* memory = nullptr,
    std::array<uint8_t, 32>* outHostIdentity = nullptr,
    bool* outAllStaticSamplersPrimed = nullptr,
    uint64_t* outStaticSamplerOrderDigest = nullptr,
    std::shared_ptr<const std::vector<uint8_t>>* outRootBytes = nullptr,
    uint32_t* registerFaultParam = nullptr,
    uint32_t* samplerClassesParam = nullptr) noexcept
try
{
    outRootDescriptors.clear();
    if (outRootBytes) outRootBytes->reset();
    if (strides) {
        *strides = {};
    }
    if (memory) {
        *memory = {};
    }
    if (outAllStaticSamplersPrimed) {
        *outAllStaticSamplersPrimed = false;
    }
    if (outStaticSamplerOrderDigest) {
        *outStaticSamplerOrderDigest = 0ull;
    }
    if (!outRootSig) {
        return E_POINTER;
    }
    *outRootSig = nullptr;
    if (!device || stages.empty()) {
        return E_INVALIDARG;
    }
    if (!DeviceSupportsSm66Cached(device)) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    TranslatedMemoryBindings detectedMemory{};
    std::bitset<kMinSyntheticRootSlot> computeViewBiasSlots;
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
            } else if (u.otherCode == kUserViewBias && u.slot < kMinSyntheticRootSlot &&
                       stages.size() == 1u && s.record->stage == Stage::Compute) {
                computeViewBiasSlots.set(u.slot);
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
        if (strides && (s.record->featureMask & kFeatSlotViewAddresses) != 0u) {
            views.push_back({kSlotViewAddressesRegister, 1u});
        }
        for (uint8_t r : s.record->rootUavs) {
            views.push_back({r, 2u});
        }
    }
    std::sort(views.begin(), views.end());
    views.erase(std::unique(views.begin(), views.end()), views.end());

    const bool anyStageHasViewAddressesFeature = std::any_of(stages.begin(), stages.end(),
        [](const StageSynthesisInput& stage) noexcept {
            return (stage.record->featureMask & kFeatSlotViewAddresses) != 0u;
        });
    const bool anyViewAddressesView = std::any_of(views.begin(), views.end(),
        [](const RootViewKey& v) noexcept {
            return v.kind == 1u && v.slot == kSlotViewAddressesRegister;
        });
    if ((anyStageHasViewAddressesFeature || anyViewAddressesView) && !strides) {
        return DXGI_ERROR_UNSUPPORTED;
    }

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

    const bool anyStageHasHwRt = std::any_of(stages.begin(), stages.end(),
        [](const StageSynthesisInput& stage) noexcept {
            return ((stage.record->featureMask & kHwRtQueryFeatures) != 0u) ||
                   !stage.record->tlasBindings.empty();
        });
    const bool anyHwRtTlasView = std::any_of(views.begin(), views.end(),
        [](const RootViewKey& v) noexcept {
            return v.kind == 1u && (IsHwRtTlasRootSlot(v.slot) || v.slot == kSlotDynamicTlasRegister);
        });
    if ((anyStageHasHwRt || anyHwRtTlasView) &&
        (!DeviceSupportsRaytracingTier11Cached(device))) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    // Graphics keeps its existing bounded layout. Compute opts in per title
    // slot when the shader requests the byte bias for an aligned raw view.
    const bool graphicsPipeline = std::any_of(stages.begin(), stages.end(),
        [](const StageSynthesisInput& stage) {
            return stage.record->stage == Stage::Mesh || stage.record->stage == Stage::Vertex;
        });
    std::vector<D3D12_DESCRIPTOR_RANGE1> boundedRanges;
    // Parameters hold pointers into this vector until root serialization.
    boundedRanges.reserve((graphicsPipeline || computeViewBiasSlots.any()) ? views.size() : 0u);
    for (const auto& v : views) {
        const uint32_t desktopParamIndex = static_cast<uint32_t>(params.size());
        const D3D12_ROOT_PARAMETER_TYPE ptype =
            v.kind == 1u ? D3D12_ROOT_PARAMETER_TYPE_SRV
                         : (v.kind == 2u ? D3D12_ROOT_PARAMETER_TYPE_UAV : D3D12_ROOT_PARAMETER_TYPE_CBV);
        D3D12_ROOT_PARAMETER1 rp{};
        const bool isHwRtTlas = (v.kind == 1u && IsHwRtTlasRootSlot(v.slot));
        const bool isHwRtTriangles = v.kind == 1u && IsHwRtTriangleInstanceSlot(v.slot);
        const bool isHwRtDynamic = v.kind == 1u && v.slot == kSlotDynamicTlasRegister;
        const bool bounded = v.slot < kMinSyntheticRootSlot && !isHwRtTlas &&
            !isHwRtTriangles && !isHwRtDynamic &&
            (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV || ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) &&
            (graphicsPipeline || computeViewBiasSlots[v.slot]);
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
        } else if (strides && v.kind == 1u && v.slot == kSlotViewAddressesRegister) {
            strides->slotViewAddressesParamIndex = desktopParamIndex;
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

    if (samplerClassesParam) {
        if (graphicsPipeline || !registerFaultParam) return DXGI_ERROR_UNSUPPORTED;
        D3D12_ROOT_PARAMETER1 rp{};
        rp.ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
        rp.Descriptor={kSamplerClassesSrv,kRootDescriptorSpace,D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        rp.ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
        *samplerClassesParam=static_cast<UINT>(params.size());
        params.push_back(rp);
    }
    if (registerFaultParam) {
        if (graphicsPipeline) return DXGI_ERROR_UNSUPPORTED;
        D3D12_ROOT_PARAMETER1 rp{};
        rp.ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp.Descriptor={kRegisterFaultUav,kRootDescriptorSpace,D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        rp.ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
        *registerFaultParam=static_cast<UINT>(params.size());
        params.push_back(rp);
    }
    const bool anisoPointMip = DeviceSupportsAnisoPointMipCached(device);
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    for (const auto& s : stages) {
        for (size_t n = 0u; n < s.record->staticSamplers.size(); ++n) {
            const auto& d = s.record->staticSamplers[n];
            auto sd = detail::MakeNativeStaticSampler(d, anisoPointMip);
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

    {
        std::vector<uint32_t> places;
        const bool primed = QueryPrimedStaticSamplerPlaces(device, samplers, &places);
        if (outAllStaticSamplersPrimed) {
            *outAllStaticSamplersPrimed = primed;
        }
        if (primed && outStaticSamplerOrderDigest) {
            *outStaticSamplerOrderDigest = ComputeStaticSamplerOrderDigest(samplers, places);
        }
    }

    Microsoft::WRL::ComPtr<ID3D12RootSignature> internedRoot;
    std::shared_ptr<const std::vector<uint8_t>> serializedBlob;
    const HRESULT hr = InternTranslatedRootSignature(
        device, desc, internedRoot, serializedBlob);
    if (FAILED(hr) || !internedRoot || !serializedBlob) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (outHostIdentity) {
        *outHostIdentity = HostPipelineIdentity(serializedBlob->data(), serializedBlob->size(), stages);
    }
    if (outRootBytes) *outRootBytes = std::move(serializedBlob);
    *outRootSig = internedRoot.Detach();
    return S_OK;
}
catch (const std::bad_alloc&) {
    outRootDescriptors.clear();
    return E_OUTOFMEMORY;
}
catch (...) {
    outRootDescriptors.clear();
    return E_FAIL;
}

// Packs b0/space0 user-data dwords for a translated stage from staged title root constants
// and descriptor-table heap slot offsets (slotIndex * 32 for CBV/SRV/UAV, * 16 for Sampler).
// Resolver contracts for FillTranslatedUserDataDwords:
// - resolveViewAddress is nullable: false or a zero result packs 0 for an
//   optional/null table view, which generated null guards handle.
// - resolveViewBias is optional: nullptr packs the 0 placeholder overwritten
//   after packing by the bounded-root bind; a set resolver must succeed.
// - resolveRootAddress is required: false or a zero result fails packing via
//   outFailReason instead of packing a zero address.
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
    uint32_t dispatchGroupOffsetX = 0u;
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
                if (specialCtx && specialCtx->resolveViewBias) {
                    if (!specialCtx->resolveViewBias(specialCtx->context, u.slot, biasBytes)) {
                        if (outFailedTitleSlot) {
                            *outFailedTitleSlot = u.slot;
                        }
                        if (outFailReason) {
                            *outFailReason = "translated-unresolved-view-bias";
                        }
                        return false;
                    }
                    outDwords[u.index] = biasBytes;
                } else {
                    // No resolver: pack the aligned placeholder. The bounded-root
                    // bind overwrites it after packing and rejects unbound roots.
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
                    // Required address: a failed resolve or a zero result is a
                    // missing/unbacked binding, never a packable null address.
                    if (!specialCtx || !specialCtx->resolveRootAddress ||
                        !specialCtx->resolveRootAddress(specialCtx->context, u.slot, titleVa) ||
                        titleVa == 0ull) {
                        if (outFailedTitleSlot) {
                            *outFailedTitleSlot = u.slot;
                        }
                        if (outFailReason) {
                            *outFailReason = "translated-unresolved-root-address";
                        }
                        return false;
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
            case kUserDispatchGroupOffsetX:
                outDwords[u.index] = specialCtx ? specialCtx->dispatchGroupOffsetX : 0u;
                break;
            case kUserNanSlot:
                outDwords[u.index] = 0u;
                break;
            case kUserBvhEmpty:
                outDwords[u.index] = (specialCtx && !specialCtx->bvhEmpty) ? 0u : 1u;
                break;
            case kUserRtGeometryHeapBase:
                // Patched alongside the matching TLAS and instance SRVs.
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

[[nodiscard]] std::shared_ptr<const TranslatedGraphicsPlan> CloneGraphicsPlanWithFixedState(
    const TranslatedGraphicsPlan& basePlan,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& fixedDesc,
    bool isMesh) noexcept;

// Process-wide cold PSO compile activity queries used by queue sync waits so
// legitimate multi-second cold shader compiles do not trigger premature idle
// timeouts while still preserving strict deadlock detection when idle.
[[nodiscard]] uint32_t ActiveColdPsoCompileCount() noexcept;
[[nodiscard]] uint64_t ColdPsoCompileActivityEpoch() noexcept;

} // namespace pc_compat::translated_shader_cache
