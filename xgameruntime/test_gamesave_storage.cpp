// Standalone storage-only test: injection code is compiled only into this EXE.
#define XGR_GAMESAVE_STORAGE_TEST
#include "xgr_gamesave_storage.cpp"
#include <fstream>
#include <cstdio>

namespace xgr {
FakeUserObject g_fakeUser{};
bool EnsureReal() noexcept { return false; }
QueryApiFn GetRealQueryApi() noexcept { return nullptr; }
HRESULT GetLocalAsyncResult(XAsyncBlockLayout*, const void*, std::size_t, void*, std::size_t*) noexcept
{ return E_NOTIMPL; }
}

using namespace xgr;
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x); return 1; } } while (0)

static StorageTestPoint faultPoint;
static std::wstring faultName;
static DWORD faultCode;
static bool crash;
static DWORD Inject(StorageTestPoint point, const fs::path& path)
{
    if (point != faultPoint || path.filename() != faultName) return ERROR_SUCCESS;
    if (crash) TerminateProcess(GetCurrentProcess(), 77);
    return faultCode;
}

static HRESULT Commit(GameSaveUpdateHandleObj& u)
{
    std::lock_guard<std::mutex> lock(GetGameSaveState().mutex);
    return CommitUpdateToDisk(&u);
}
static GameSaveUpdateHandleObj Update(const fs::path& logical, bool replacement)
{
    GameSaveUpdateHandleObj u{};
    u.containerDir = logical;
    u.containerName = "same";
    u.hasDisplayName = true;
    u.displayName = replacement ? "new" : "old";
    auto write = [&](const char* name, std::uint8_t value) {
        u.opOrder.emplace_back(name);
        u.pendingOps.emplace(name, GameSavePendingBlobOp{false,{value, value}});
    };
    if (replacement) {
        write("first", 3);
        write("second", 4);
        u.opOrder.emplace_back("remove");
        u.pendingOps.emplace("remove", GameSavePendingBlobOp{true,{}});
    } else {
        write("remove", 1);
        write("keep", 2);
    }
    return u;
}
static bool StateMatches(const fs::path& logical, bool replacement)
{
    ContainerDiskSnapshot snapshot;
    if (FAILED(BuildContainerSnapshot(logical,"same",snapshot))) return false;
    if (snapshot.displayName != (replacement ? "new" : "old") ||
        snapshot.blobCount != (replacement ? 3u : 2u)) return false;
    const char* oldNames[] = {"remove","keep"};
    const char* newNames[] = {"first","second","keep"};
    std::vector<GameSaveBlobPayload> blobs;
    if (FAILED(ReadBlobsFromContainerDir(logical, replacement ? newNames : oldNames,
                                        replacement ? 3u : 2u,blobs))) return false;
    return replacement ? blobs[0].data == std::vector<std::uint8_t>{3,3} &&
                         blobs[1].data == std::vector<std::uint8_t>{4,4} &&
                         blobs[2].data == std::vector<std::uint8_t>{2,2}
                       : blobs[0].data == std::vector<std::uint8_t>{1,1} &&
                         blobs[1].data == std::vector<std::uint8_t>{2,2};
}
int wmain(int argc, wchar_t** argv)
{
    if (argc == 2) {
        fs::path root;
        void* handle = nullptr;
        CHECK(CreateProviderHandle(100,"test",root,&handle) == S_OK);
        auto u = Update(root / L"same",true);
        faultName = L"__gs_current";
        faultPoint = std::wstring_view(argv[1]) == L"before" ?
            StorageTestPoint::Rename : StorageTestPoint::Published;
        crash = true;
        storageTestHook = Inject;
        (void)Commit(u);
        return 2;
    }
    wchar_t tmp[MAX_PATH]{};
    CHECK(GetTempPathW(MAX_PATH,tmp) > 0);
    const auto base = fs::path(tmp) / (L"gs_fault_" + std::to_wstring(GetCurrentProcessId()));
    fs::remove_all(base);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR",base.c_str()));
    fs::path root, otherUser, otherScid;
    void* handle = nullptr;
    void* h2 = nullptr;
    void* h3 = nullptr;
    CHECK(CreateProviderHandle(100,"test",root,&handle) == S_OK);
    CHECK(CreateProviderHandle(200,"test",otherUser,&h2) == S_OK);
    CHECK(CreateProviderHandle(100,"other",otherScid,&h3) == S_OK);
    CHECK(root != otherUser && root != otherScid);
    const auto logical = root / L"same";
    CHECK(fs::create_directory(logical));
    CHECK(fs::create_directory(otherUser / L"same"));
    CHECK(fs::create_directory(otherScid / L"same"));
    auto initial = Update(logical,false);
    CHECK(Commit(initial) == S_OK);
    CHECK(StateMatches(logical,false));
    std::int64_t quota = 0;
    CHECK(ComputeRemainingQuotaForProvider(otherUser,quota) == S_OK);
    CHECK(quota == kFakeGameSaveQuotaBytes);
    CHECK(ComputeRemainingQuotaForProvider(otherScid,quota) == S_OK);
    CHECK(quota == kFakeGameSaveQuotaBytes);
    struct Case { StorageTestPoint point; const wchar_t* name; DWORD code; DWORD expected; };
    const Case cases[] = {
        {StorageTestPoint::Write,L"second",ERROR_DISK_FULL,ERROR_DISK_FULL},
        {StorageTestPoint::Write,L"second",ERROR_MORE_DATA,ERROR_WRITE_FAULT},
        {StorageTestPoint::Flush,L"second",ERROR_WRITE_FAULT,ERROR_WRITE_FAULT},
        {StorageTestPoint::Delete,L"remove",ERROR_ACCESS_DENIED,ERROR_ACCESS_DENIED},
        {StorageTestPoint::Write,L"__gs_container.meta",ERROR_DISK_FULL,ERROR_DISK_FULL},
        {StorageTestPoint::Rename,L"__gs_current",ERROR_ACCESS_DENIED,ERROR_ACCESS_DENIED},
    };
    for (const auto& c : cases) {
        auto u = Update(logical,true);
        faultPoint = c.point;
        faultName = c.name;
        faultCode = c.code;
        storageTestHook = Inject;
        const HRESULT hr = Commit(u);
        storageTestHook = nullptr;
        CHECK(hr == HRESULT_FROM_WIN32(c.expected));
        CHECK(!u.submitted);
        CHECK(StateMatches(logical,false));
    }
    // Actual child-process interruption before and after manifest publication.
    wchar_t exe[MAX_PATH]{};
    CHECK(GetModuleFileNameW(nullptr,exe,MAX_PATH) > 0);
    for (const wchar_t* phase : {L"before",L"after"}) {
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" " + phase;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        CHECK(CreateProcessW(exe,cmd.data(),nullptr,nullptr,FALSE,0,nullptr,nullptr,&si,&pi));
        CHECK(WaitForSingleObject(pi.hProcess,15000) == WAIT_OBJECT_0);
        DWORD exitCode = 0;
        CHECK(GetExitCodeProcess(pi.hProcess,&exitCode));
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CHECK(exitCode == 77);
        CloseGameSaveProviderHandle(handle);
        CHECK(CreateProviderHandle(100,"test",root,&handle) == S_OK);
        CHECK(StateMatches(logical,std::wstring_view(phase) == L"after"));
    }
    // Previous unscoped saves are ignored; never import across namespaces.
    const auto legacy = base / L"legacy";
    CHECK(fs::create_directory(legacy));
    std::ofstream(legacy / L"blob",std::ios::binary) << "legacy";
    CloseGameSaveProviderHandle(handle);
    CHECK(CreateProviderHandle(100,"test",root,&handle) == S_OK);
    CHECK(!fs::exists(root / L"legacy"));
    CHECK(!fs::exists(otherUser / L"legacy"));
    CloseGameSaveProviderHandle(handle);
    CloseGameSaveProviderHandle(h2);
    CloseGameSaveProviderHandle(h3);

    // A nested playtest root can open a provider while its immutable
    // generation and blob paths exceed MAX_PATH.
    const auto playtest = base / L"isolated-playtest";
    CHECK(playtest.native().size() < 194u);
    const auto nested = playtest / std::wstring(194u - playtest.native().size(), L'x');
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR", nested.c_str()));
    CHECK(CreateProviderHandle(100, "test", root, &handle) == S_OK);
    auto save = Update(root / L"Player", false);
    CHECK(fs::create_directory(save.containerDir));
    save.containerName = "Player";
    save.opOrder.emplace_back("Save Game Header");
    save.pendingOps.emplace("Save Game Header", GameSavePendingBlobOp{false, {4, 8, 15, 16}});
    const HRESULT nestedCommit = Commit(save);
    if (FAILED(nestedCommit)) std::fprintf(stderr, "Nested GameSave commit: 0x%08lX\n", static_cast<DWORD>(nestedCommit));
    CHECK(nestedCommit == S_OK);
    CloseGameSaveProviderHandle(handle);
    CHECK(CreateProviderHandle(100, "test", root, &handle) == S_OK);
    std::vector<GameSaveBlobPayload> written;
    const char* names[] = {"Save Game Header"};
    CHECK(ReadBlobsFromContainerDir(root / L"Player", names, 1u, written) == S_OK);
    CHECK(written.size() == 1u && written[0].data == (std::vector<std::uint8_t>{4, 8, 15, 16}));
    fs::path generation;
    CHECK(ResolveCommittedContainer(root / L"Player", generation) == S_OK);
    CHECK((generation / EncodeFsName(names[0])).native().size() >= MAX_PATH + 4u);
    CloseGameSaveProviderHandle(handle);
    fs::remove_all(root);
    fs::remove_all(base);
    std::puts("ALL GameSave storage fault and interruption tests PASSED.");
    return 0;
}
