// Multi-user GameSave isolation regression test. It follows the dynamic
// slot-call facilities of test_gamesave.cpp (QueryApiImpl, vtable slot
// offsets, XAsyncBlock event signalling) and test_xuser_multiuser.cpp
// (XUserAddAsync/AddResult, XUserSignOut slots), and loads
// xgameruntime.dll from the build directory without linking the GDK import
// library.
//
// Covered behaviour:
//   1. A second-slot user obtained through XUserAddAsync resolves through
//      the process-local user table, so its provider is created under
//      __gs_namespaces/<uid2>/ and its containers are invisible to the
//      first user (filesystem absence and E_GS_BLOB_NOT_FOUND).
//   2. A null user handle keeps the legacy default mapping to the
//      first-slot namespace, compatible with test_gamesave.cpp.
//   3. An unknown (never registered) pointer is rejected with E_INVALIDARG
//      by both the sync and async provider entry points.
//   4. A signed-out but still-referenced user and a released user are both
//      rejected with HRESULT_FROM_WIN32(ERROR_NOT_FOUND), the existing
//      user-table precedent for require-signed-in operations; neither is
//      silently redirected to the default namespace.

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

constexpr GUID kIidUsers{0x01ACD177, 0x91F9, 0x4763,
                         {0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0}};
constexpr GUID kIidGameSave{0x1BFFF3AF, 0xF14A, 0x40A3,
                            {0x8E, 0x35, 0x9A, 0xDA, 0x90, 0x65, 0x93, 0xF9}};
constexpr GUID kApiGameSave{0x704C3F58, 0xE629, 0x4CC2,
                            {0xB1, 0x97, 0x30, 0x51, 0x1B, 0x99, 0x6F, 0xE2}};

constexpr HRESULT kEGsBlobNotFound = static_cast<HRESULT>(0x80830008u);
// HRESULT_FROM_WIN32(ERROR_NOT_FOUND), the user-table not-found code.
const HRESULT kHrNotFound = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

constexpr std::uint64_t kFirstXuid = 0x000901F012345678ULL;
constexpr char kScid[] = "00000000-0000-0000-0000-0000000000aa";

struct XAsyncBlock
{
    void* queue{nullptr};
    void* context{nullptr};
    void(WINAPI* callback)(XAsyncBlock*){nullptr};
    unsigned char internal[32]{};
};

struct XGameSaveContainerInfo
{
    const char* name;
    const char* displayName;
    std::uint32_t blobCount;
    std::uint32_t reserved;
    std::uint64_t totalSize;
    std::int64_t lastModifiedTime;
    bool needsSync;
};
static_assert(sizeof(XGameSaveContainerInfo) == 48);

struct XGameSaveBlobInfo
{
    const char* name;
    std::uint32_t size;
};
static_assert(sizeof(XGameSaveBlobInfo) == 16);

struct XGameSaveBlob
{
    XGameSaveBlobInfo info;
    std::uint8_t* data;
};
static_assert(sizeof(XGameSaveBlob) == 24);

using QueryApiImplFn = HRESULT(WINAPI*)(const GUID&, const GUID&, void**);
using ContainerCallback = bool(CALLBACK*)(const XGameSaveContainerInfo*, void*);

template <typename Fn>
Fn Slot(void* obj, std::size_t byteOffset)
{
    auto** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[byteOffset / sizeof(void*)]);
}

void WINAPI SignalEventCallback(XAsyncBlock* async)
{
    SetEvent(static_cast<HANDLE>(async->context));
}

bool WaitAsync(HANDLE ev)
{
    const DWORD w = WaitForSingleObject(ev, 5000);
    ResetEvent(ev);
    return w == WAIT_OBJECT_0;
}

std::filesystem::path ActiveContainerDir(const std::filesystem::path& logicalDir)
{
    std::ifstream manifest(logicalDir / L"__gs_current", std::ios::binary);
    const std::string generation((std::istreambuf_iterator<char>(manifest)),
                                  std::istreambuf_iterator<char>());
    return generation.empty() ? logicalDir : logicalDir / generation;
}

// Container/blob operations on the IGameSave slots used by test_gamesave.cpp.
using FnInitSync = HRESULT(WINAPI*)(void*, void*, const char*, std::uint8_t, void**);
using FnInitAsync = HRESULT(WINAPI*)(void*, void*, const char*, std::uint8_t, XAsyncBlock*);
using FnCloseProvider = HRESULT(WINAPI*)(void*, void*);
using FnGetContainerInfo = HRESULT(WINAPI*)(void*, void*, const char*, void*, ContainerCallback);
using FnCreateContainer = HRESULT(WINAPI*)(void*, void*, const char*, void**);
using FnCloseContainer = HRESULT(WINAPI*)(void*, void*);
using FnReadBlobsSync =
    HRESULT(WINAPI*)(void*, void*, const char**, std::uint32_t*, std::size_t, void*);
using FnCreateUpdate = HRESULT(WINAPI*)(void*, void*, const char*, void**);
using FnCloseUpdate = HRESULT(WINAPI*)(void*, void*);
using FnSubmitWrite =
    HRESULT(WINAPI*)(void*, void*, const char*, const std::uint8_t*, std::size_t);
using FnSubmitUpdateSync = HRESULT(WINAPI*)(void*, void*);

HRESULT WriteOnlyBlob(void* gs, void* provider, const char* containerName, const char* blobName,
                      const std::vector<std::uint8_t>& data)
{
    void* cont = nullptr;
    HRESULT hr = Slot<FnCreateContainer>(gs, 0x80)(gs, provider, containerName, &cont);
    if (FAILED(hr)) return hr;
    void* upd = nullptr;
    hr = Slot<FnCreateUpdate>(gs, 0xB8)(gs, cont, nullptr, &upd);
    if (FAILED(hr)) {
        Slot<FnCloseContainer>(gs, 0x88)(gs, cont);
        return hr;
    }
    hr = Slot<FnSubmitWrite>(gs, 0xC8)(gs, upd, blobName, data.data(), data.size());
    if (SUCCEEDED(hr)) hr = Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, upd);
    Slot<FnCloseUpdate>(gs, 0xC0)(gs, upd);
    Slot<FnCloseContainer>(gs, 0x88)(gs, cont);
    return hr;
}

struct CapturedInfo
{
    int count{0};
    std::uint32_t blobCount{0};
};

bool CALLBACK CaptureContainerInfo(const XGameSaveContainerInfo* info, void* ctx) noexcept
{
    auto* captured = static_cast<CapturedInfo*>(ctx);
    ++captured->count;
    captured->blobCount = info->blobCount;
    return true;
}

#define CHECK(expr)                                                                            \
    do {                                                                                       \
        if (!(expr)) {                                                                         \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr);                       \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

} // namespace

int main()
{
    wchar_t tmpBase[MAX_PATH]{};
    CHECK(GetTempPathW(MAX_PATH, tmpBase) > 0);
    const std::filesystem::path testDir =
        std::filesystem::path(tmpBase) /
        (L"pc_compat_gs_multiuser_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(testDir, ec);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR", testDir.c_str()));
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_QUIET", L"1");
    // Mock track: unregistered handles must fail locally with E_INVALIDARG
    // and must never be forwarded to the real IUsers implementation.
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_MOCK", L"1");
    // Deterministic slot identities; slot 1 is the second user below.
    for (const wchar_t* name : {L"PC_COMPAT_XUSER_SLOT0_XUID", L"PC_COMPAT_XUSER_SLOT0_LOCAL_ID",
                                L"PC_COMPAT_XUSER_SLOT0_GAMERTAG", L"PC_COMPAT_XUSER_SLOT1_XUID",
                                L"PC_COMPAT_XUSER_SLOT1_LOCAL_ID",
                                L"PC_COMPAT_XUSER_SLOT1_GAMERTAG"}) {
        SetEnvironmentVariableW(name, nullptr);
    }

    const std::filesystem::path rootUid1 = testDir / L"__gs_namespaces" /
        std::to_wstring(kFirstXuid) / L"00000000-0000-0000-0000-0000000000aa";
    const std::filesystem::path rootUid2 = testDir / L"__gs_namespaces" /
        std::to_wstring(kFirstXuid + 1) / L"00000000-0000-0000-0000-0000000000aa";

    HMODULE mod = LoadLibraryW(L"xgameruntime.dll");
    CHECK(mod != nullptr);
    auto queryApi = reinterpret_cast<QueryApiImplFn>(GetProcAddress(mod, "QueryApiImpl"));
    CHECK(queryApi != nullptr);

    void* users = nullptr;
    CHECK(queryApi(kIidUsers, kIidUsers, &users) == S_OK);
    CHECK(users != nullptr);
    void* gs = nullptr;
    CHECK(queryApi(kApiGameSave, kIidGameSave, &gs) == S_OK);
    CHECK(gs != nullptr);

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(ev != nullptr);

    using FnAddAsync = HRESULT(WINAPI*)(void*, std::uint32_t, XAsyncBlock*);
    using FnAddResult = HRESULT(WINAPI*)(void*, XAsyncBlock*, void**);
    using FnSignOutAsync = HRESULT(WINAPI*)(void*, void*, XAsyncBlock*);
    using FnSignOutResult = HRESULT(WINAPI*)(void*, XAsyncBlock*);
    using FnGetId = HRESULT(WINAPI*)(void*, void*, std::uint64_t*);
    using FnCloseHandle = std::uint64_t(WINAPI*)(void*, void*);

    auto addUser = [&](void** handle) {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCallback;
        if (Slot<FnAddAsync>(users, 0x38)(users, 0, &ab) != S_OK) return false;
        if (!WaitAsync(ev)) return false;
        if (Slot<FnAddResult>(users, 0x40)(users, &ab, handle) != S_OK) return false;
        return *handle != nullptr;
    };

    void* user1 = nullptr;
    CHECK(addUser(&user1));
    void* user2 = nullptr;
    CHECK(addUser(&user2));
    CHECK(user1 != user2);
    std::uint64_t xuid1 = 0;
    std::uint64_t xuid2 = 0;
    CHECK(Slot<FnGetId>(users, 0x58)(users, user1, &xuid1) == S_OK && xuid1 == kFirstXuid);
    CHECK(Slot<FnGetId>(users, 0x58)(users, user2, &xuid2) == S_OK && xuid2 == kFirstXuid + 1);

    void* provider1 = nullptr;
    void* provider2 = nullptr;
    void* providerNull = nullptr;
    CHECK(Slot<FnInitSync>(gs, 0x18)(gs, user1, kScid, 0, &provider1) == S_OK && provider1);
    CHECK(Slot<FnInitSync>(gs, 0x18)(gs, user2, kScid, 0, &provider2) == S_OK && provider2);
    // Legacy compatibility: a null handle still opens the default namespace.
    CHECK(Slot<FnInitSync>(gs, 0x18)(gs, nullptr, kScid, 0, &providerNull) == S_OK && providerNull);

    const std::vector<std::uint8_t> user2Data = {0x55, 0x32, 0x01, 0x02, 0x03, 0x04};
    const std::vector<std::uint8_t> defaultData = {0x4E, 0x31, 0x05, 0x06};
    CHECK(WriteOnlyBlob(gs, provider2, "User2Only", "data", user2Data) == S_OK);
    // Physical placement and cross-user absence, checked before any
    // first-user container operation can create directories there.
    CHECK(std::filesystem::is_regular_file(ActiveContainerDir(rootUid2 / L"User2Only") / L"data"));
    CHECK(!std::filesystem::exists(rootUid1 / L"User2Only"));
    CHECK(WriteOnlyBlob(gs, providerNull, "DefaultOnly", "data", defaultData) == S_OK);
    CHECK(std::filesystem::is_regular_file(
        ActiveContainerDir(rootUid1 / L"DefaultOnly") / L"data"));
    CHECK(!std::filesystem::exists(rootUid2 / L"DefaultOnly"));

    // API visibility: each user's containers are invisible to the other,
    // while the null-handle writes are visible through the first user.
    {
        CapturedInfo cap;
        CHECK(Slot<FnGetContainerInfo>(gs, 0x68)(gs, provider1, "User2Only", &cap,
                                                 &CaptureContainerInfo) == kEGsBlobNotFound);
        CHECK(cap.count == 0);
        cap = CapturedInfo{};
        CHECK(Slot<FnGetContainerInfo>(gs, 0x68)(gs, provider2, "User2Only", &cap,
                                                 &CaptureContainerInfo) == S_OK);
        CHECK(cap.count == 1 && cap.blobCount == 1);
        cap = CapturedInfo{};
        CHECK(Slot<FnGetContainerInfo>(gs, 0x68)(gs, provider1, "DefaultOnly", &cap,
                                                 &CaptureContainerInfo) == S_OK);
        CHECK(cap.count == 1 && cap.blobCount == 1);
        cap = CapturedInfo{};
        CHECK(Slot<FnGetContainerInfo>(gs, 0x68)(gs, provider2, "DefaultOnly", &cap,
                                                 &CaptureContainerInfo) == kEGsBlobNotFound);
        CHECK(cap.count == 0);
    }

    // Byte-exact readback through the second user's provider.
    {
        void* cont = nullptr;
        CHECK(Slot<FnCreateContainer>(gs, 0x80)(gs, provider2, "User2Only", &cont) == S_OK);
        const char* names[1] = {"data"};
        std::uint32_t cnt = 1;
        std::vector<std::uint8_t> buf(256);
        CHECK(Slot<FnReadBlobsSync>(gs, 0xA0)(gs, cont, names, &cnt, buf.size(), buf.data()) ==
              S_OK);
        CHECK(cnt == 1);
        auto* blob = reinterpret_cast<XGameSaveBlob*>(buf.data());
        CHECK(std::string(blob->info.name) == "data");
        CHECK(blob->info.size == user2Data.size());
        CHECK(std::memcmp(blob->data, user2Data.data(), user2Data.size()) == 0);
        CHECK(Slot<FnCloseContainer>(gs, 0x88)(gs, cont) == S_OK);
    }

    // Unknown handle: rejected before any namespace is derived.
    {
        void* unknown = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1234));
        void* out = unknown;
        CHECK(Slot<FnInitSync>(gs, 0x18)(gs, unknown, kScid, 0, &out) == E_INVALIDARG);
        CHECK(out == nullptr);
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCallback;
        CHECK(Slot<FnInitAsync>(gs, 0x20)(gs, unknown, kScid, 0, &ab) == E_INVALIDARG);
    }

    // Signed-out but still referenced: XUserGetId still succeeds, while
    // GameSave provider creation is rejected and no default-namespace
    // container appears for the second user.
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCallback;
        CHECK(Slot<FnSignOutAsync>(users, 0x180)(users, user2, &ab) == S_OK);
        CHECK(WaitAsync(ev));
        CHECK(Slot<FnSignOutResult>(users, 0x188)(users, &ab) == S_OK);
        std::uint64_t stillXuid = 0;
        CHECK(Slot<FnGetId>(users, 0x58)(users, user2, &stillXuid) == S_OK &&
              stillXuid == kFirstXuid + 1);
        void* out = user2;
        CHECK(Slot<FnInitSync>(gs, 0x18)(gs, user2, kScid, 0, &out) == kHrNotFound);
        CHECK(out == nullptr);
        XAsyncBlock ab2{};
        ab2.context = ev;
        ab2.callback = &SignalEventCallback;
        CHECK(Slot<FnInitAsync>(gs, 0x20)(gs, user2, kScid, 0, &ab2) == kHrNotFound);
    }

    // Released: closing the sole Add reference makes later queries and
    // GameSave provider creation fail with the same not-found precedent.
    Slot<FnCloseHandle>(users, 0x20)(users, user2);
    {
        std::uint64_t releasedXuid = 77;
        CHECK(Slot<FnGetId>(users, 0x58)(users, user2, &releasedXuid) == kHrNotFound &&
              releasedXuid == 0);
        void* out = user2;
        CHECK(Slot<FnInitSync>(gs, 0x18)(gs, user2, kScid, 0, &out) == kHrNotFound);
        CHECK(out == nullptr);
    }

    CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, provider2) == S_OK);
    CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, providerNull) == S_OK);
    CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, provider1) == S_OK);
    Slot<FnCloseHandle>(users, 0x20)(users, user1);

    CloseHandle(ev);
    FreeLibrary(mod);
    std::filesystem::remove_all(testDir, ec);

    std::printf("ALL XGameSave multi-user isolation tests PASSED.\n");
    return 0;
}
