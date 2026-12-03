#include "xgr_internal.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <unordered_set>
#include <XPersistentLocalStorage.h>
#include <XNetworking.h>

namespace xgr {

namespace {

// ---------------------------------------------------------------------------
// Virtual XNetworking (BF2346B2): reports networkInitialized=true so polling
// threads finish startup cleanly instead of spinning forever on zeroed hints.
// ---------------------------------------------------------------------------

XNetworkingConnectivityLevelHint ConfiguredConnectivityLevel() noexcept
{
    wchar_t value[4]{};
    if (GetEnvironmentVariableW(L"PC_COMPAT_NET_LEVEL", value, 4) == 1 &&
        value[0] >= L'0' && value[0] <= L'4') {
        return static_cast<XNetworkingConnectivityLevelHint>(value[0] - L'0');
    }
    return XNetworkingConnectivityLevelHint::None;
}

// GDKX 261000: 0x70 is certificate verification, not callback registration.
// A local networking shim cannot authenticate a remote peer.
HRESULT WINAPI NetworkingVerifyServerCertificate(StubObject*, void*,
    const XNetworkingSecurityInformation*) noexcept
{
    return E_NOTIMPL;
}

// Fixed virtual profile: registrations are valid until explicitly removed.
// No connectivity-change callback is synthesized for an unchanged profile.
std::mutex g_networkRegistrationMutex;
std::unordered_set<std::uint64_t> g_networkRegistrations;
std::uint64_t g_nextNetworkToken = 1;

HRESULT WINAPI NetworkingRegisterConnectivityHintChanged(StubObject*, XTaskQueueHandle,
    void*, XNetworkingConnectivityHintChangedCallback* callback,
    XTaskQueueRegistrationToken* token) noexcept
{
    if (!token) return E_POINTER;
    *token = {};
    if (!callback) return E_INVALIDARG;
    try {
        std::lock_guard lock(g_networkRegistrationMutex);
        const auto id = g_nextNetworkToken++;
        g_networkRegistrations.insert(id);
        token->token = id;
        return S_OK;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI NetworkingGetConnectivityHint(StubObject*, XNetworkingConnectivityHint* hint)
{
    if (!hint) return E_POINTER;
    *hint = {};
    hint->connectivityLevel = ConfiguredConnectivityLevel();
    hint->connectivityCost = XNetworkingConnectivityCostHint::Unknown;
    hint->networkInitialized = true;
    // The environment override is a virtual profile, not a detected interface.
    // Leave ianaInterfaceType unknown instead of inventing an Ethernet adapter.
    return S_OK;
}

bool WINAPI NetworkingUnregisterConnectivityHintChanged(StubObject*, XTaskQueueRegistrationToken token,
                                                         bool) noexcept
{
    std::lock_guard lock(g_networkRegistrationMutex);
    return g_networkRegistrations.erase(token.token) != 0;
}

// ---------------------------------------------------------------------------
// Local PLS backing directory. SDK 261000 dispatch uses offsets 0x18,
// 0x20 and 0x28 for PathSize, Path and SpaceInfo respectively.
// There is no artificial console quota: report the real host storage budget.
struct PlsDirectory
{
    wchar_t wide[MAX_PATH]{};
    char utf8[MAX_PATH * 4]{};
    std::size_t size = 0;
};

HRESULT ResolvePlsDirectory(PlsDirectory& dir) noexcept
{
    constexpr wchar_t suffix[] = L"pc_compat_pls";
    const DWORD len = GetTempPathW(MAX_PATH, dir.wide);
    if (!len) return HRESULT_FROM_WIN32(GetLastError());
    if (len >= MAX_PATH || len + _countof(suffix) > MAX_PATH)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(dir.wide + len, suffix, sizeof(suffix));
    if (!CreateDirectoryW(dir.wide, nullptr)) {
        const DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(error);
    }
    const DWORD attributes = GetFileAttributesW(dir.wide);
    if (attributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, dir.wide, -1,
                                         dir.utf8, static_cast<int>(sizeof(dir.utf8)), nullptr, nullptr);
    if (!size) return HRESULT_FROM_WIN32(GetLastError());
    dir.size = static_cast<std::size_t>(size);
    return S_OK;
}

HRESULT WINAPI PlsGetPathSize(StubObject*, std::size_t* pathSize)
{
    if (!pathSize) return E_POINTER;
    *pathSize = 0;
    PlsDirectory dir{};
    const HRESULT hr = ResolvePlsDirectory(dir);
    if (SUCCEEDED(hr)) *pathSize = dir.size;
    return hr;
}

HRESULT WINAPI PlsGetPath(StubObject*, std::size_t pathSize, char* path, std::size_t* pathUsed)
{
    if (pathUsed) *pathUsed = 0;
    PlsDirectory dir{};
    const HRESULT hr = ResolvePlsDirectory(dir);
    if (FAILED(hr)) return hr;
    if (pathUsed) *pathUsed = dir.size;
    if (!path || pathSize < dir.size)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(path, dir.utf8, dir.size);
    return S_OK;
}

HRESULT WINAPI PlsGetSpaceInfo(StubObject*, XPersistentLocalStorageSpaceInfo* out)
{
    if (!out) return E_POINTER;
    *out = {};
    PlsDirectory dir{};
    const HRESULT hr = ResolvePlsDirectory(dir);
    if (FAILED(hr)) return hr;
    ULARGE_INTEGER available{};
    if (!GetDiskFreeSpaceExW(dir.wide, &available, nullptr, nullptr))
        return HRESULT_FROM_WIN32(GetLastError());
    try {
        std::error_code ec;
        std::uint64_t used = 0;
        const std::filesystem::recursive_directory_iterator end;
        std::filesystem::recursive_directory_iterator it(dir.wide, ec);
        while (!ec && it != end) {
            const auto status = it->symlink_status(ec);
            if (ec) break;
            if (std::filesystem::is_regular_file(status)) {
                const auto bytes = it->file_size(ec);
                if (ec) break;
                if (bytes > (std::numeric_limits<std::uint64_t>::max)() - used)
                    return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
                used += bytes;
            }
            it.increment(ec);
        }
        if (ec) return HRESULT_FROM_WIN32(ec.value());
        if (available.QuadPart > (std::numeric_limits<std::uint64_t>::max)() - used)
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        out->availableFreeBytes = available.QuadPart;
        out->totalFreeBytes = available.QuadPart;
        out->usedBytes = used;
        out->totalBytes = available.QuadPart + used;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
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
        slots[0x70 / sizeof(void*)] = reinterpret_cast<void*>(&NetworkingVerifyServerCertificate);
        slots[0x78 / sizeof(void*)] = reinterpret_cast<void*>(&NetworkingGetConnectivityHint);
        slots[0x80 / sizeof(void*)] =
            reinterpret_cast<void*>(&NetworkingRegisterConnectivityHintChanged);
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
        slots[0x18 / sizeof(void*)] = reinterpret_cast<void*>(&PlsGetPathSize);
        slots[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&PlsGetPath);
        slots[0x28 / sizeof(void*)] = reinterpret_cast<void*>(&PlsGetSpaceInfo);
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
