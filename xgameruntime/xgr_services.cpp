#include "xgr_internal.h"
#include "xgr_title_storage.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <XPersistentLocalStorage.h>
#include <XNetworking.h>
#include <XStore.h>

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
HRESULT ResolvePlsDirectory(std::filesystem::path& path, std::u8string* utf8 = nullptr) noexcept
{
    try {
        std::filesystem::path visiblePath;
        const HRESULT hr = ResolveTitleStorage(L"PC_COMPAT_PLS_DIR", L"pls", L"pc_compat_pls", visiblePath);
        if (FAILED(hr)) return hr;
        std::error_code ec;
        path = pc_compat::ExtendedWin32FilePath(visiblePath, ec);
        if (ec) return HRESULT_FROM_WIN32(ec.value());
        std::filesystem::create_directories(path, ec);
        if (ec) return HRESULT_FROM_WIN32(ec.value());
        if (utf8) *utf8 = visiblePath.u8string();
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT WINAPI PlsGetPathSize(StubObject*, std::size_t* pathSize)
{
    if (!pathSize) return E_POINTER;
    *pathSize = 0;
    std::filesystem::path directory;
    std::u8string utf8;
    const HRESULT hr = ResolvePlsDirectory(directory, &utf8);
    if (SUCCEEDED(hr)) *pathSize = utf8.size() + 1;
    return hr;
}

HRESULT WINAPI PlsGetPath(StubObject*, std::size_t pathSize, char* path, std::size_t* pathUsed)
{
    if (pathUsed) *pathUsed = 0;
    std::filesystem::path directory;
    std::u8string utf8;
    const HRESULT hr = ResolvePlsDirectory(directory, &utf8);
    if (FAILED(hr)) return hr;
    const auto required = utf8.size() + 1;
    if (pathUsed) *pathUsed = required;
    if (!path || pathSize < required)
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(path, utf8.c_str(), required);
    return S_OK;
}

HRESULT WINAPI PlsGetSpaceInfo(StubObject*, XPersistentLocalStorageSpaceInfo* out)
{
    if (!out) return E_POINTER;
    *out = {};
    std::filesystem::path directory;
    const HRESULT hr = ResolvePlsDirectory(directory);
    if (FAILED(hr)) return hr;
    ULARGE_INTEGER available{};
    if (!GetDiskFreeSpaceExW(directory.c_str(), &available, nullptr, nullptr))
        return HRESULT_FROM_WIN32(GetLastError());
    try {
        std::error_code ec;
        std::uint64_t used = 0;
        const std::filesystem::recursive_directory_iterator end;
        // The title writes through the returned path directly. Read the live
        // directory sizes even when filesystem notifications are delayed.
        std::filesystem::recursive_directory_iterator it(directory, ec);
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

constexpr char kAcquirePackageLicenseIdentity[] = "XStoreAcquireLicenseForPackage";
constexpr char kAcquireDurableLicenseIdentity[] = "XStoreAcquireLicenseForDurables";
constexpr char kGameLicenseIdentity[] = "XStoreQueryGameLicense";
constexpr char kAddOnLicensesIdentity[] = "XStoreQueryAddOnLicenses";
constexpr char kPackageUpdatesIdentity[] = "XStoreQueryGameAndDlcPackageUpdates";

std::uint64_t WINAPI StoreCreateContext(StubObject*, void* /*user*/, void** outContext)
{
    if (!outContext) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outContext = &g_fakeStoreContext;
    if (TracingEnabled()) {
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
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 16) {
            Trace("Store::AcquireLicenseForPackageAsync pkg=%s async=%p cb=%p",
                  packageIdentifier ? packageIdentifier : "(null)",
                  static_cast<void*>(async),
                  async ? reinterpret_cast<void*>(async->callback) : nullptr);
        }
    }
    return static_cast<std::uint64_t>(
        StartLocalValueResult(async, kAcquirePackageLicenseIdentity, &g_fakeStoreLicense));
}

template <const char* Identity>
HRESULT WINAPI StoreAcquireLicenseResult(StubObject*, XAsyncBlockLayout* async,
                                        XStoreLicenseHandle* outLicense) noexcept
{
    if (!outLicense) return E_POINTER;
    *outLicense = nullptr;
    return GetLocalAsyncResult(async, Identity, sizeof(*outLicense), outLicense);
}

std::uint64_t WINAPI StoreIsLicenseValid(StubObject*, void* license)
{
    const std::uint64_t valid = license != nullptr ? 1u : 0u;
    if (TracingEnabled()) {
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
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("Store::QueryGameLicenseAsync async=%p cb=%p", static_cast<void*>(async),
                  async ? reinterpret_cast<void*>(async->callback) : nullptr);
        }
    }
    XStoreGameLicense license{};
    std::memcpy(license.skuStoreId, "0001", sizeof("0001"));
    license.isActive = true;
    return static_cast<std::uint64_t>(StartLocalValueResult(async, kGameLicenseIdentity, license));
}

HRESULT WINAPI StoreQueryGameLicenseResult(StubObject*, XAsyncBlockLayout* async,
                                          XStoreGameLicense* outLicense) noexcept
{
    if (!outLicense) return E_POINTER;
    return GetLocalAsyncResult(async, kGameLicenseIdentity, sizeof(*outLicense), outLicense);
}

template <const char* Identity>
HRESULT WINAPI StoreQueryEmptyListAsync(StubObject*, XStoreContextHandle, XAsyncBlockLayout* async) noexcept
{
    return StartLocalStatusOperation(async, Identity);
}

template <const char* Identity>
HRESULT WINAPI StoreQueryEmptyListResultCount(StubObject*, XAsyncBlockLayout* async,
                                             std::uint32_t* outCount) noexcept
{
    if (!outCount) return E_POINTER;
    *outCount = 0;
    std::size_t size = 0;
    return GetLocalAsyncResultSize(async, Identity, &size);
}

template <const char* Identity, typename Entry>
HRESULT WINAPI StoreQueryEmptyListResult(StubObject*, XAsyncBlockLayout* async,
                                        std::uint32_t count, Entry*) noexcept
{
    if (count) return E_INVALIDARG;
    return GetLocalAsyncResult(async, Identity, 0, nullptr);
}

std::uint64_t WINAPI StorePackageIdHelper(StubObject*, const char* inId, std::size_t bufSize,
                                          char* outBuf)
{
    if (!outBuf || bufSize == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    std::string_view id = inId ? inId : "";
    if (id.empty()) {
        // The configured identity follows the same validation as XPackage and title storage.
        LocalPackageIdBuffer idBuffer;
        const auto configured = ReadLocalPackageId(idBuffer);
        if (!configured.empty()) {
            CopyLocalPackageId(configured.substr(0, bufSize - 1), outBuf);
            return S_OK;
        }
        id = "BOXPCXS_BASE_PKG";
    }
    const auto n = (std::min)(id.size(), bufSize - 1);
    std::memcpy(outBuf, id.data(), n);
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
    if (TracingEnabled()) {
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
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 16) {
            Trace("Store::AcquireLicenseForDurablesAsync storeId=%s async=%p cb=%p",
                  storeId ? storeId : "(null)",
                  static_cast<void*>(async),
                  async ? reinterpret_cast<void*>(async->callback) : nullptr);
        }
    }
    return static_cast<std::uint64_t>(
        StartLocalValueResult(async, kAcquireDurableLicenseIdentity, &g_fakeStoreLicense));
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
        slots[0xA8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreAcquireLicenseResult<kAcquirePackageLicenseIdentity>);
        slots[0xB0 / sizeof(void*)] = reinterpret_cast<void*>(&StoreIsLicenseValid);
        slots[0xB8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreCloseHandle);
        slots[0xE0 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryGameLicenseAsync);
        slots[0xE8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryGameLicenseResult);
        slots[0xF0 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryEmptyListAsync<kAddOnLicensesIdentity>);
        slots[0xF8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryEmptyListResultCount<kAddOnLicensesIdentity>);
        slots[0x100 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryEmptyListResult<kAddOnLicensesIdentity, XStoreAddonLicense>);
        // SDK package updates have different slots and an independent result identity.
        slots[0x1B8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryEmptyListAsync<kPackageUpdatesIdentity>);
        slots[0x1C0 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryEmptyListResultCount<kPackageUpdatesIdentity>);
        slots[0x1C8 / sizeof(void*)] = reinterpret_cast<void*>(&StoreQueryEmptyListResult<kPackageUpdatesIdentity, XStorePackageUpdate>);
        slots[0x208 / sizeof(void*)] = reinterpret_cast<void*>(&StorePackageIdHelper);
        slots[0x210 / sizeof(void*)] = reinterpret_cast<void*>(&StoreRegisterLicenseCallback);
        slots[0x218 / sizeof(void*)] = reinterpret_cast<void*>(&StoreUnregisterLicenseCallback);
        slots[0x220 / sizeof(void*)] = reinterpret_cast<void*>(&StoreRegisterLicenseCallback);
        slots[0x228 / sizeof(void*)] = reinterpret_cast<void*>(&StoreUnregisterLicenseCallback);
        slots[0x238 / sizeof(void*)] = reinterpret_cast<void*>(&StoreAcquireLicenseForDurablesAsync);
        slots[0x240 / sizeof(void*)] = reinterpret_cast<void*>(&StoreAcquireLicenseResult<kAcquireDurableLicenseIdentity>);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

} // namespace xgr
