#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <cstddef>
#include <cstdint>

// Versioned C ABI separating generic Xbox Scarlett -> Windows compatibility
// modules (boxpcxs) from optional title-specific hot-patch / hook DLLs
// loaded dynamically at runtime via PC_COMPAT_TITLE_HOOKS_DLL.
//
// Loader-lock rule: never invoke LoadLibraryW inside DllMain. Generic modules
// load PC_COMPAT_TITLE_HOOKS_DLL lazily on their first API call outside DllMain
// (or accept explicit registration via PcCompatFfxRegisterTitleHooks).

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
    // Take the current thread's last verified writeback. The full address and
    // byte length must match. Each request invalidates the pending notification.
    int (__cdecl* takeCpuBufferWriteback)(
        uint64_t titleAddress, size_t bytes, void* destination);
};

using PfnBoxPcXsGetTitleHooksV1 =
    const BoxPcXsTitleHooksV1* (__cdecl*)(uint32_t requestedAbiVersion);
using PfnPcCompatFfxRegisterTitleHooks =
    int (__cdecl*)(const BoxPcXsFfxTitleHooksV1* hooks);

// Safe helper to load an optional title-hooks DLL outside DllMain via
// PC_COMPAT_TITLE_HOOKS_DLL. Returns nullptr when unset or unavailable.
inline const BoxPcXsTitleHooksV1* BoxPcXsLoadTitleHooksFromEnv() noexcept
{
    wchar_t pathBuf[1024]{};
    const DWORD len = ::GetEnvironmentVariableW(
        L"PC_COMPAT_TITLE_HOOKS_DLL",
        pathBuf,
        static_cast<DWORD>(sizeof(pathBuf) / sizeof(pathBuf[0])));
    if (len == 0u || len >= (sizeof(pathBuf) / sizeof(pathBuf[0]))) {
        return nullptr;
    }
    pathBuf[len] = L'\0';
    HMODULE mod = ::GetModuleHandleW(pathBuf);
    if (!mod) {
        mod = ::LoadLibraryW(pathBuf);
    }
    if (!mod) {
        return nullptr;
    }
    auto getFn = reinterpret_cast<PfnBoxPcXsGetTitleHooksV1>(
        ::GetProcAddress(mod, "BoxPcXsGetTitleHooksV1"));
    if (!getFn) {
        return nullptr;
    }
    const BoxPcXsTitleHooksV1* hooks = getFn(kBoxPcXsTitleHooksAbiVersion);
    if (!hooks ||
        hooks->abiVersion != kBoxPcXsTitleHooksAbiVersion ||
        hooks->structSize < offsetof(BoxPcXsTitleHooksV1, queryStreamingPageGlobals)) {
        return nullptr;
    }
    return hooks;
}
