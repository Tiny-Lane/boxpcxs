#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include "win32_module_pinning.h"
#include <cstddef>
#include <cstdint>

// Versioned C ABI separating generic Xbox Scarlett -> Windows compatibility
// modules (boxpcxs) from optional title-specific hot-patch / hook DLLs
// loaded dynamically at runtime via PC_COMPAT_TITLE_HOOKS_DLL.
//
// The native Host installs startup hooks before deferred title TLS and entry.
// Standalone modules load the optional provider at their first applicable
// call outside DllMain. Successful providers stay mapped for process lifetime.

inline constexpr uint32_t kBoxPcXsTitleHooksAbiVersion = 1u;

struct BoxPcXsBytePatchSiteV1 {
    size_t  offset;
    uint8_t length;
    uint8_t expected[8];
    uint8_t replacement[8];
};

struct BoxPcXsLeafReplacementSpecV1 {
    uint64_t       rva;
    size_t         funcSize;
    const uint8_t* expectedSha256; // 32 bytes
    const uint8_t* avxPatch;
    size_t         avxPatchSize;
    const uint8_t* sse2Patch;
    size_t         sse2PatchSize;
};

struct BoxPcXsSse4aInsertqSiteV1 {
    uint64_t rva;
    size_t   insnLen;
    uint8_t  dstIdx;
    uint8_t  srcIdx;
    uint8_t  imm0;
    uint8_t  imm1;
    uint8_t  window[24];
};

struct BoxPcXsCpuIsaHostApiV1 {
    uint32_t structSize;
    int (__cdecl* tryInstallLeafPatch)(
        HMODULE module,
        const BoxPcXsLeafReplacementSpecV1* spec,
        uint8_t isaKind,
        size_t* outPatchSize);
    int (__cdecl* tryInstallByteSitesPatch)(
        HMODULE module,
        uint64_t rva,
        size_t funcSize,
        const uint8_t* expectedSha256,
        const BoxPcXsBytePatchSiteV1* sites,
        size_t siteCount,
        size_t* outPatchedSites);
    int (__cdecl* tryInstallSse4aInsertqSites)(
        HMODULE module,
        const BoxPcXsSse4aInsertqSiteV1* sites,
        size_t siteCount,
        size_t* outPatchedSites,
        void** outTrampolinePage);
    void (__cdecl* recordExternalStatus)(
        int clzeroInstalled,
        size_t clzeroPatchSize,
        int mwaitxInstalled,
        size_t mwaitxSites,
        size_t sse4aSites);
};

struct BoxPcXsXMemHostApiV1 {
    uint32_t structSize;
    uint64_t (__cdecl* getPoolABase)(void);
    void (__cdecl* recordAuditEvent)(
        uint32_t op,
        uint64_t va,
        uint64_t pfn,
        uint64_t extra,
        uint32_t aux1,
        uint32_t aux2);
    void (__cdecl* traceLine)(const char* text);
};

struct BoxPcXsFfxConfigViewV1 {
    uint32_t structSize;
    uint32_t mode;              // FsrControlMode
    uint32_t quality;           // FsrQualityPreset
    uint32_t bootQuality;       // FsrQualityPreset
    uint32_t bootQualityLocked; // 0 or 1
    uint32_t hookGame;          // 0 or 1
    uint32_t rtPoolOverrideMb;  // 0 = auto
    uint32_t activeRtPoolPages; // 64 KiB pages
    uint32_t rtPoolHookInstalled;
};

struct BoxPcXsFfxHostApiV1 {
    uint32_t structSize;
    void (__cdecl* getConfig)(BoxPcXsFfxConfigViewV1* outConfig);
    uint32_t (__cdecl* lockBootQuality)(void); // locks and returns active bootQuality
    void (__cdecl* recordBootBounds)(
        uint32_t maxRenderW,
        uint32_t maxRenderH,
        uint32_t displayW,
        uint32_t displayH);
    void (__cdecl* setActiveRtPoolPages)(uint32_t pages);
    void (__cdecl* setRtPoolHookInstalled)(int installed);
    void (__cdecl* requestHistoryReset)(void);
};

struct BoxPcXsFfxResGlobalsV1 {
    uint32_t structSize;
    uint32_t globalsValid;
    uint32_t renderWidth;
    uint32_t renderHeight;
    uint32_t upscaleWidth;
    uint32_t upscaleHeight;
    uint32_t displayWidth;
    uint32_t displayHeight;
};

struct BoxPcXsFfxTitleHooksV1 {
    uint32_t structSize;
    int (__cdecl* tryInstall)(const BoxPcXsFfxHostApiV1* host);
    void (__cdecl* uninstall)(void);
    int (__cdecl* isSelectionHookInstalled)(void);
    int (__cdecl* isRtPoolHookInstalled)(void);
    int (__cdecl* queryResolutionGlobals)(BoxPcXsFfxResGlobalsV1* outGlobals);
    int (__cdecl* writeInternalRenderResolution)(uint32_t width, uint32_t height);
};

struct BoxPcXsTitleHooksV1 {
    uint32_t abiVersion;
    uint32_t structSize;
    const char* titleName;
    void (__cdecl* installCpuIsaPatches)(
        HMODULE mainExe,
        uint8_t bestIsa,
        uint8_t mode,
        int forceEnable,
        int needClzero,
        int needMwaitx,
        int needSse4a,
        const BoxPcXsCpuIsaHostApiV1* host);
    void (__cdecl* installXMemProbes)(
        HMODULE mainExe,
        const BoxPcXsXMemHostApiV1* host);
    const BoxPcXsFfxTitleHooksV1* ffx;
    int (__cdecl* queryStreamingPageGlobals)(
        const uint64_t** tablePointer, const uint64_t** cpuBase,
        const uint64_t** gpuBase, const uint64_t** regionBytes);
    HRESULT (__cdecl* reserveDisplayMemory)(SIZE_T bytes, void** memory);
};

#define BOXPCXS_TITLE_HOOK_HAS(hooks, field) \
    ((hooks) && (hooks)->structSize >= offsetof(BoxPcXsTitleHooksV1, field) + sizeof((hooks)->field) && \
     (hooks)->field)

using PfnBoxPcXsGetTitleHooksV1 =
    const BoxPcXsTitleHooksV1* (__cdecl*)(uint32_t requestedAbiVersion);
using PfnPcCompatFfxRegisterTitleHooks =
    int (__cdecl*)(const BoxPcXsFfxTitleHooksV1* hooks);

// Title providers submit exact expected/replacement bytes to the same writer as
// the CPU ISA VEH. A provider never mutates live title code directly.
inline constexpr char kBoxPcXsWriteTitleCodeExport[] = "BoxPcXsWriteTitleCodeV1";
struct BoxPcXsTitleCodePatchV1 {
    void* target;
    const void* expected;
    const void* replacement;
    SIZE_T length;
};
using PfnBoxPcXsWriteTitleCode = BOOL (WINAPI*)(const BoxPcXsTitleCodePatchV1*, SIZE_T) noexcept;

inline PfnBoxPcXsWriteTitleCode BoxPcXsFindTitleCodeWriter() noexcept
{
    HMODULE xmem = nullptr;
    if (!::GetModuleHandleExW(0, L"xmem.dll", &xmem)) return nullptr;
    const auto writer = reinterpret_cast<PfnBoxPcXsWriteTitleCode>(
        ::GetProcAddress(xmem, kBoxPcXsWriteTitleCodeExport));
    const bool pinned = writer && pc_compat::PinModuleContainingAddress(xmem);
    ::FreeLibrary(xmem);
    return pinned ? writer : nullptr;
}

// Safe helper to load an optional title-hooks DLL outside DllMain via
// PC_COMPAT_TITLE_HOOKS_DLL. The returned callbacks and title code branches
// can outlive the caller's LoadLibrary reference, so retain them for process lifetime.
inline const BoxPcXsTitleHooksV1* BoxPcXsLoadTitleHooksFromEnv() noexcept
{
    static const BoxPcXsTitleHooksV1* const validated = []() noexcept -> const BoxPcXsTitleHooksV1* {
        wchar_t pathBuf[1024]{};
        constexpr DWORD pathCapacity = sizeof(pathBuf) / sizeof(pathBuf[0]);
        const DWORD len = ::GetEnvironmentVariableW(
            L"PC_COMPAT_TITLE_HOOKS_DLL", pathBuf, pathCapacity);
        if (len == 0u || len >= pathCapacity) return nullptr;

        // Hold an ordinary reference while calling and validating the optional provider.
        const HMODULE module = ::LoadLibraryW(pathBuf);
        if (!module) return nullptr;
        const auto getFn = reinterpret_cast<PfnBoxPcXsGetTitleHooksV1>(
            ::GetProcAddress(module, "BoxPcXsGetTitleHooksV1"));
        const auto* hooks = getFn ? getFn(kBoxPcXsTitleHooksAbiVersion) : nullptr;
        if (!hooks || hooks->abiVersion != kBoxPcXsTitleHooksAbiVersion ||
            hooks->structSize < offsetof(BoxPcXsTitleHooksV1, queryStreamingPageGlobals) ||
            !pc_compat::PinModuleContainingAddress(module)) {
            hooks = nullptr;
        }
        ::FreeLibrary(module);
        return hooks;
    }();
    return validated;
}
