#include "xgr_internal.h"

#include <cstdio>
#include <cstring>

namespace xgr {

namespace {

// ---------------------------------------------------------------------------
// Virtual XNetworking (BF2346B2): reports networkInitialized=true so polling
// threads finish startup cleanly instead of spinning forever on zeroed hints.
// ---------------------------------------------------------------------------

struct FakeNetworkingConnectivityHint
{
    std::uint32_t connectivityLevel;
    std::uint32_t connectivityCost;
    std::uint32_t ianaInterfaceType;
    std::uint8_t networkInitialized;
    std::uint8_t approachedDataLimit;
    std::uint8_t overDataLimit;
    std::uint8_t reserved;
};

std::uint32_t ConfiguredConnectivityLevel() noexcept
{
    wchar_t value[4]{};
    if (GetEnvironmentVariableW(L"PC_COMPAT_NET_LEVEL", value, 4) == 1 &&
        value[0] >= L'0' && value[0] <= L'4') {
        return static_cast<std::uint32_t>(value[0] - L'0');
    }
    return 1u; // None (offline) by default
}

std::uint64_t WINAPI NetworkingRegisterConnectivityHintChanged(StubObject*, void*, void*, void*,
                                                               std::uint64_t* token)
{
    static volatile LONG64 s_netToken = 1;
    if (token) {
        *token = static_cast<std::uint64_t>(InterlockedIncrement64(&s_netToken));
    }
    return S_OK;
}

std::uint64_t WINAPI NetworkingGetConnectivityHint(StubObject*,
                                                   FakeNetworkingConnectivityHint* hint)
{
    if (!hint) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    const std::uint32_t level = ConfiguredConnectivityLevel();
    hint->connectivityLevel = level;
    hint->connectivityCost = 1u; // Unrestricted
    hint->ianaInterfaceType = (level >= 2u) ? 6u : 0u;
    hint->networkInitialized = 1u;
    hint->approachedDataLimit = 0u;
    hint->overDataLimit = 0u;
    hint->reserved = 0u;
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("Networking::GetConnectivityHint level=%u initialized=1", level);
        }
    }
    return S_OK;
}

std::uint64_t WINAPI NetworkingUnregisterConnectivityHintChanged(StubObject*, std::uint64_t,
                                                                 std::uint8_t)
{
    return 1;
}

// ---------------------------------------------------------------------------
// Virtual XPersistentLocalStorage (41A4E10C): hands out a real writable local
// directory and non-zero available space instead of leaving the path empty.
// ---------------------------------------------------------------------------

const char* EnsurePlsDirectory() noexcept
{
    static char s_plsPath[MAX_PATH]{};
    if (s_plsPath[0] != '\0') {
        return s_plsPath;
    }
    char tmp[MAX_PATH]{};
    const DWORD len = GetTempPathA(static_cast<DWORD>(sizeof(tmp)), tmp);
    if (len > 0 && len < sizeof(tmp) - 24) {
        std::snprintf(s_plsPath, sizeof(s_plsPath), "%spc_compat_pls", tmp);
    } else {
        std::snprintf(s_plsPath, sizeof(s_plsPath), "C:\\Temp\\pc_compat_pls");
    }
    CreateDirectoryA(s_plsPath, nullptr);
    return s_plsPath;
}

std::uint64_t WINAPI PlsGetPath(StubObject*, std::size_t pathSize, char* path,
                                std::size_t* pathUsed)
{
    const char* dir = EnsurePlsDirectory();
    const std::size_t needed = std::strlen(dir) + 1;
    if (pathUsed) {
        *pathUsed = needed;
    }
    if (!path || pathSize < needed) {
        return static_cast<std::uint64_t>(HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    }
    std::memcpy(path, dir, needed);
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("PLS::GetPath -> %s (%zu bytes)", dir, needed);
        }
    }
    return S_OK;
}

std::uint64_t WINAPI PlsGetAvailableSpace(StubObject*, std::uint64_t* outBytes)
{
    if (!outBytes) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outBytes = 16ULL * 1024 * 1024 * 1024; // 16 GiB
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            Trace("PLS::GetAvailableSpace -> %llu", static_cast<unsigned long long>(*outBytes));
        }
    }
    return S_OK;
}

// ---------------------------------------------------------------------------
// Virtual XStore (B09D803C / 2D42FEA5): returns valid context/license handles
// and completes async license queries so title entitlement checks do not stall
// indefinitely waiting on uncompleted XAsyncBlocks.
// ---------------------------------------------------------------------------

struct FakeStoreHandle
{
    std::uint32_t magic;
    std::uint32_t kind;
};

FakeStoreHandle g_fakeStoreContext{0x53544358u, 1u}; // 'STCX'
FakeStoreHandle g_fakeStoreLicense{0x53544C43u, 2u}; // 'STLC'
volatile LONG64 g_nextStoreToken = 100;

struct FakeStoreGameLicense
{
    char skuStoreId[18];
    bool isActive;
    bool isTrialOwnedByThisUser;
    bool isDiscLicense;
    bool isTrial;
    std::uint8_t pad0[2];
    std::uint32_t trialTimeRemainingInSeconds;
    char trialUniqueId[64];
    std::int64_t expirationDate;
};

std::uint64_t WINAPI StoreCreateContext(StubObject*, void* /*user*/, void** outContext)
{
    if (!outContext) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outContext = &g_fakeStoreContext;
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("Store::CreateContext -> FakeStoreContext=%p", *outContext);
        }
    }
    return S_OK;
}

std::uint64_t WINAPI StoreCloseHandle(StubObject*, void*)
{
    return S_OK;
}

std::uint64_t WINAPI StoreProductsQueryHasMorePages(StubObject*, void*)
{
    return 0;
}

std::uint64_t WINAPI StoreAcquireLicenseForPackageAsync(StubObject*, void* /*ctx*/,
                                                        const char* packageIdentifier,
                                                        XAsyncBlockLayout* async)
{
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 16) {
            Trace("Store::AcquireLicenseForPackageAsync pkg=%s async=%p cb=%p",
                  packageIdentifier ? packageIdentifier : "(null)",
                  static_cast<void*>(async),
                  async ? reinterpret_cast<void*>(async->callback) : nullptr);
        }
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

std::uint64_t WINAPI StoreAcquireLicenseResult(StubObject*, XAsyncBlockLayout* /*async*/,
                                               void** outLicense)
{
    if (!outLicense) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outLicense = &g_fakeStoreLicense;
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 16) {
            Trace("Store::AcquireLicenseResult -> FakeStoreLicense=%p", *outLicense);
        }
    }
    return S_OK;
}

std::uint64_t WINAPI StoreIsLicenseValid(StubObject*, void* license)
{
    const std::uint64_t valid = license != nullptr ? 1u : 0u;
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 16) {
            Trace("Store::IsLicenseValid license=%p -> %llu", license,
                  static_cast<unsigned long long>(valid));
        }
    }
    return valid;
}

std::uint64_t WINAPI StoreQueryGameLicenseAsync(StubObject*, void* /*ctx*/,
                                                XAsyncBlockLayout* async)
{
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("Store::QueryGameLicenseAsync async=%p cb=%p", static_cast<void*>(async),
                  async ? reinterpret_cast<void*>(async->callback) : nullptr);
        }
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

std::uint64_t WINAPI StoreQueryGameLicenseResult(StubObject*, XAsyncBlockLayout* /*async*/,
                                                 FakeStoreGameLicense* outLicense)
{
    if (!outLicense) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    std::memset(outLicense, 0, sizeof(*outLicense));
    std::memcpy(outLicense->skuStoreId, "0001", 5);
    outLicense->isActive = true;
    outLicense->isTrialOwnedByThisUser = false;
    outLicense->isDiscLicense = false;
    outLicense->isTrial = false;
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("Store::QueryGameLicenseResult -> isActive=1");
        }
    }
    return S_OK;
}

std::uint64_t WINAPI StoreQueryAddOnLicensesAsync(StubObject*, void* /*ctx*/,
                                                  XAsyncBlockLayout* async)
{
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("Store::QueryAddOnLicensesAsync async=%p cb=%p", static_cast<void*>(async),
                  async ? reinterpret_cast<void*>(async->callback) : nullptr);
        }
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

std::uint64_t WINAPI StoreQueryAddOnLicensesResultCount(StubObject*, XAsyncBlockLayout* /*async*/,
                                                        std::uint32_t* outCount)
{
    if (!outCount) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outCount = 0u;
    return S_OK;
}

std::uint64_t WINAPI StoreQueryAddOnLicensesResult(StubObject*, XAsyncBlockLayout* /*async*/,
                                                   std::uint32_t /*count*/, void* /*outLicenses*/)
{
    return S_OK;
}

std::uint64_t WINAPI StorePackageIdHelper(StubObject*, const char* inId, std::size_t bufSize,
                                          char* outBuf)
{
    if (!outBuf || bufSize == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    char envPkg[128]{};
    const char* src = "BOXPCXS_BASE_PKG";
    if (inId && inId[0] != '\0') {
        src = inId;
    } else {
        const DWORD envLen = GetEnvironmentVariableA("PC_COMPAT_PACKAGE_ID", envPkg, sizeof(envPkg));
        if (envLen > 0u && envLen < sizeof(envPkg)) {
            src = envPkg;
        }
    }
    std::size_t n = std::strlen(src);
    if (n >= bufSize) {
        n = bufSize - 1;
    }
    std::memcpy(outBuf, src, n);
    outBuf[n] = '\0';
    return S_OK;
}

std::uint64_t WINAPI StoreRegisterLicenseCallback(StubObject*, void* /*handle*/, void* /*queue*/,
                                                  void* /*ctx*/, void* /*cb*/,
                                                  std::uint64_t* outToken)
{
    const std::uint64_t tok =
        static_cast<std::uint64_t>(InterlockedIncrement64(&g_nextStoreToken));
    if (outToken) {
        *outToken = tok;
    }
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 16) {
            Trace("Store::RegisterLicenseCallback -> token=%llu",
                  static_cast<unsigned long long>(tok));
        }
    }
    return S_OK;
}

std::uint64_t WINAPI StoreUnregisterLicenseCallback(StubObject*, void*, std::uint64_t, bool)
{
    return 1;
}

std::uint64_t WINAPI StoreAcquireLicenseForDurablesAsync(StubObject*, void* /*ctx*/,
                                                         const char* storeId,
                                                         XAsyncBlockLayout* async)
{
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 16) {
            Trace("Store::AcquireLicenseForDurablesAsync storeId=%s async=%p cb=%p",
                  storeId ? storeId : "(null)",
                  static_cast<void*>(async),
                  async ? reinterpret_cast<void*>(async->callback) : nullptr);
        }
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

} // namespace

void** NetworkingVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        slots[0x70 / sizeof(void*)] =
            reinterpret_cast<void*>(&NetworkingRegisterConnectivityHintChanged);
        slots[0x78 / sizeof(void*)] = reinterpret_cast<void*>(&NetworkingGetConnectivityHint);
        slots[0x88 / sizeof(void*)] =
            reinterpret_cast<void*>(&NetworkingUnregisterConnectivityHintChanged);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

void** PlsVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        slots[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&PlsGetPath);
        slots[0x28 / sizeof(void*)] = reinterpret_cast<void*>(&PlsGetAvailableSpace);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

void** StoreVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        slots[0x18 / sizeof(void*)] = reinterpret_cast<void*>(&StoreCreateContext);
        slots[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&StoreCloseHandle);
        slots[0x80 / sizeof(void*)] = reinterpret_cast<void*>(&StoreProductsQueryHasMorePages);
        slots[0xA0 / sizeof(void*)] = reinterpret_cast<void*>(&StoreAcquireLicenseForPackageAsync);
        slots[0xA8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreAcquireLicenseResult);
        slots[0xB0 / sizeof(void*)] = reinterpret_cast<void*>(&StoreIsLicenseValid);
        slots[0xB8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreCloseHandle);
        slots[0xE0 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryGameLicenseAsync);
        slots[0xE8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryGameLicenseResult);
        slots[0x1B8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryAddOnLicensesAsync);
        slots[0x1C0 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryAddOnLicensesResultCount);
        slots[0x1C8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryAddOnLicensesResult);
        slots[0x208 / sizeof(void*)] = reinterpret_cast<void*>(&StorePackageIdHelper);
        slots[0x210 / sizeof(void*)] = reinterpret_cast<void*>(&StoreRegisterLicenseCallback);
        slots[0x218 / sizeof(void*)] = reinterpret_cast<void*>(&StoreUnregisterLicenseCallback);
        slots[0x220 / sizeof(void*)] = reinterpret_cast<void*>(&StoreRegisterLicenseCallback);
        slots[0x228 / sizeof(void*)] = reinterpret_cast<void*>(&StoreUnregisterLicenseCallback);
        slots[0x238 / sizeof(void*)] = reinterpret_cast<void*>(&StoreAcquireLicenseForDurablesAsync);
        slots[0x240 / sizeof(void*)] = reinterpret_cast<void*>(&StoreAcquireLicenseResult);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

} // namespace xgr
