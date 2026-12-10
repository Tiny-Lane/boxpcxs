#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>

struct BoxPcXsTitleCodePatchV1;

namespace pc_compat::cpu_isa {

inline constexpr size_t kMaxLoggedRvas = 32u;
inline constexpr size_t kSse4aWindowBytes = 24u;
inline constexpr size_t kSse4aWindowPreBytes = 8u;

struct BytePatchSite {
    size_t  offset = 0u;
    uint8_t length = 0u;
    uint8_t expected[8]{};
    uint8_t replacement[8]{};
};

struct LeafReplacementSpec {
    uint64_t       rva = 0ULL;
    size_t         funcSize = 0u;
    const uint8_t* expectedSha256 = nullptr; // 32 bytes
    const uint8_t* avxPatch = nullptr;
    size_t         avxPatchSize = 0u;
    const uint8_t* sse2Patch = nullptr;
    size_t         sse2PatchSize = 0u;
};

struct Sse4aInsertqSiteDescriptor {
    uint64_t rva = 0ULL;
    size_t   insnLen = 0u;
    uint8_t  dstIdx = 0u;
    uint8_t  srcIdx = 0u;
    uint8_t  imm0 = 0u;
    uint8_t  imm1 = 0u;
    uint8_t  window[kSse4aWindowBytes]{};
};

enum class Mode : uint8_t {
    Auto = 0,  // Plan 1 hot-patch + Plan 2 VEH fallback
    Patch = 1, // Plan 1 hot-patch only
    Veh = 2,   // Plan 2 VEH fallback only
    Off = 3,   // Disabled
};

enum class IsaKind : uint8_t {
    Sse2 = 0,
    Avx = 1,
    Avx2 = 2,
};

struct CpuFeatures {
    bool hasClzero = false;
    bool hasMwaitx = false;
    bool hasSse4a = false;
    bool hasOsxsave = false;
    bool osYmmEnabled = false;
    bool hasAvx = false;
    bool hasAvx2 = false;
    IsaKind bestIsa = IsaKind::Sse2;
    bool hasClwb = false;
    bool hasRdpru = false;
    bool hasRdpid = false;
    bool hasRdtscp = false;
};

struct RuntimeStatus {
    Mode mode = Mode::Auto;
    bool forceEnable = false;
    CpuFeatures cpu{};
    bool hotPatchInstalled = false;
    size_t hotPatchSize = 0;
    bool mwaitxHotPatchInstalled = false;
    size_t mwaitxHotPatchSites = 0;
    size_t sse4aHotPatchSites = 0;
    bool vehArmed = false;
    uint64_t vehHitCount = 0;
    uint64_t mwaitxVehHitCount = 0;
    uint64_t sse4aVehHitCount = 0;
    uint64_t virtualQueryCount = 0;
    uint64_t mwaitxDynamicPatchCount = 0;
    uint64_t clzeroDynamicPatchCount = 0;
    uint64_t clwbVehHitCount = 0;
    uint64_t clwbDynamicPatchCount = 0;
    uint64_t rdpruVehHitCount = 0;
    uint64_t rdpruDynamicPatchCount = 0;
    uint64_t rdpidVehHitCount = 0;
    uint64_t sse4aDynamicPatchCount = 0;
    uint64_t rdpidDynamicPatchCount = 0;
};

// Lifecycle hooks invoked during early process startup (e.g. from xmem.dll DllMain).
void Initialize() noexcept;
// Refresh only the title bounds after a hosted image is available; no new VEH.
void RefreshTitleImageRange(HMODULE module) noexcept;
void Shutdown() noexcept;

// Detection, configuration, verification, and patching helpers (also used by unit tests).
CpuFeatures DetectCpuFeatures() noexcept;
const char* IsaHotPatchLabel(IsaKind isa) noexcept;
const char* IsaVehLabel(IsaKind isa) noexcept;
Mode ParseModeEnv() noexcept;
bool ParseForceEnableEnv() noexcept;

std::array<uint8_t, 32> Sha256(const uint8_t* data, size_t len) noexcept;
bool WriteVerifiedCodePatches(const BoxPcXsTitleCodePatchV1* patches, size_t count) noexcept;
bool PatchLeafFunctionInPlace(
    void* targetAddr,
    size_t funcSize,
    const uint8_t expectedSha256[32],
    const uint8_t* patchBytes,
    size_t patchLen,
    IsaKind isa,
    uint64_t logRva,
    size_t* outPatchSize = nullptr) noexcept;
bool TryInstallLeafPatchInModule(
    HMODULE module,
    const LeafReplacementSpec& spec,
    IsaKind isa,
    size_t* outPatchSize = nullptr) noexcept;

bool PatchByteSitesInPlace(
    void* targetAddr,
    size_t funcSize,
    const uint8_t expectedSha256[32],
    const BytePatchSite* sites,
    size_t siteCount,
    uint64_t logRva,
    size_t* outPatchedSites = nullptr) noexcept;
bool TryInstallByteSitesPatchInModule(
    HMODULE module,
    uint64_t rva,
    size_t funcSize,
    const uint8_t expectedSha256[32],
    const BytePatchSite* sites,
    size_t siteCount,
    size_t* outPatchedSites = nullptr) noexcept;

bool TryInstallSse4aInsertqSitesInModule(
    HMODULE module,
    const Sse4aInsertqSiteDescriptor* sites,
    size_t siteCount,
    size_t* outPatchedSites = nullptr,
    void** outTrampolinePage = nullptr) noexcept;

void RecordExternalHotPatchStatus(
    bool clzeroInstalled,
    size_t clzeroPatchSize,
    bool mwaitxInstalled,
    size_t mwaitxSites,
    size_t sse4aSites) noexcept;

RuntimeStatus GetRuntimeStatus() noexcept;

} // namespace pc_compat::cpu_isa

namespace pc_compat {
namespace clzero = cpu_isa;
} // namespace pc_compat
