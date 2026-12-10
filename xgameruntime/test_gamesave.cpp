#include <windows.h>

#include <barrier>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr GUID kIidGameSave{0x1BFFF3AF, 0xF14A, 0x40A3,
                            {0x8E, 0x35, 0x9A, 0xDA, 0x90, 0x65, 0x93, 0xF9}};
constexpr GUID kIidGameSaveProvider{0xBBFBDCC7, 0xBFE7, 0x409B,
                                    {0xA5, 0xCA, 0xED, 0xF0, 0x54, 0x96, 0x0B, 0x4D}};
constexpr GUID kIidAsyncApi{0x073B7DCB, 0x1FCF, 0x4030,
                            {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28}};

constexpr HRESULT kEGsBufferTooSmall = static_cast<HRESULT>(0x80830007u);
constexpr HRESULT kEGsBlobNotFound = static_cast<HRESULT>(0x80830008u);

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
using BlobCallback = bool(CALLBACK*)(const XGameSaveBlobInfo*, void*);

template <typename Fn>
Fn Slot(void* obj, std::size_t byteOffset)
{
    auto** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[byteOffset / sizeof(void*)]);
}

void WINAPI SignalEventCallback(XAsyncBlock* async)
{
    HANDLE ev = static_cast<HANDLE>(async->context);
    SetEvent(ev);
}

std::filesystem::path ActiveContainerDir(const std::filesystem::path& logicalDir)
{
    std::ifstream manifest(logicalDir / L"__gs_current", std::ios::binary);
    const std::string generation((std::istreambuf_iterator<char>(manifest)),
                                  std::istreambuf_iterator<char>());
    return generation.empty() ? logicalDir : logicalDir / generation;
}

bool WaitAsync(XAsyncBlock& async, HANDLE ev)
{
    const DWORD w = WaitForSingleObject(ev, 5000);
    ResetEvent(ev);
    (void)async;
    return w == WAIT_OBJECT_0;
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
        (L"pc_compat_gs_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(testDir, ec);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR", testDir.c_str()));
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_QUIET", L"1");
    constexpr char scid[] = "00000000-0000-0000-0000-000000000001";
    const auto providerRoot = testDir / L"__gs_namespaces" /
        std::to_wstring(0x000901F012345678ULL) / scid;

    HMODULE mod = LoadLibraryW(L"xgameruntime.dll");
    CHECK(mod != nullptr);
    auto queryApi = reinterpret_cast<QueryApiImplFn>(GetProcAddress(mod, "QueryApiImpl"));
    CHECK(queryApi != nullptr);

    void* gs = nullptr;
    constexpr GUID apiGameSave{0x704c3f58,0xe629,0x4cc2,{0xb1,0x97,0x30,0x51,0x1b,0x99,0x6f,0xe2}};
    CHECK(queryApi(apiGameSave, kIidGameSave, &gs) == S_OK);
    CHECK(gs != nullptr);

    void* gs2 = nullptr;
    CHECK(queryApi(apiGameSave, kIidGameSaveProvider, &gs2) == S_OK);
    CHECK(gs2 != nullptr);

    void* asyncApi = nullptr;
    CHECK(queryApi(kIidAsyncApi, kIidAsyncApi, &asyncApi) == S_OK);
    CHECK(asyncApi != nullptr);

    using FnAsyncGetStatus = HRESULT(WINAPI*)(void*, XAsyncBlock*, bool);
    using FnAsyncGetResultSize = HRESULT(WINAPI*)(void*, XAsyncBlock*, std::size_t*);

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(ev != nullptr);

    // Function types per vtable slot
    using FnInitSync = HRESULT(WINAPI*)(void*, void*, const char*, std::uint8_t, void**);
    using FnInitAsync = HRESULT(WINAPI*)(void*, void*, const char*, std::uint8_t, XAsyncBlock*);
    using FnInitResult = HRESULT(WINAPI*)(void*, XAsyncBlock*, void**);
    using FnCloseProvider = HRESULT(WINAPI*)(void*, void*);
    using FnQuotaSync = HRESULT(WINAPI*)(void*, void*, std::int64_t*);
    using FnQuotaAsync = HRESULT(WINAPI*)(void*, void*, XAsyncBlock*);
    using FnQuotaResult = HRESULT(WINAPI*)(void*, XAsyncBlock*, std::int64_t*);
    using FnDeleteSync = HRESULT(WINAPI*)(void*, void*, const char*);
    using FnDeleteAsync = HRESULT(WINAPI*)(void*, void*, const char*, XAsyncBlock*);
    using FnDeleteResult = HRESULT(WINAPI*)(void*, XAsyncBlock*);
    using FnGetContainerInfo = HRESULT(WINAPI*)(void*, void*, const char*, void*, ContainerCallback);
    using FnEnumContainers = HRESULT(WINAPI*)(void*, void*, void*, ContainerCallback);
    using FnEnumContainersByName =
        HRESULT(WINAPI*)(void*, void*, const char*, void*, ContainerCallback);
    using FnCreateContainer = HRESULT(WINAPI*)(void*, void*, const char*, void**);
    using FnCloseContainer = HRESULT(WINAPI*)(void*, void*);
    using FnEnumBlobs = HRESULT(WINAPI*)(void*, void*, void*, BlobCallback);
    using FnEnumBlobsByName = HRESULT(WINAPI*)(void*, void*, const char*, void*, BlobCallback);
    using FnReadBlobsSync =
        HRESULT(WINAPI*)(void*, void*, const char**, std::uint32_t*, std::size_t, void*);
    using FnReadBlobsAsync =
        HRESULT(WINAPI*)(void*, void*, const char**, std::uint32_t, XAsyncBlock*);
    using FnReadBlobsResult =
        HRESULT(WINAPI*)(void*, XAsyncBlock*, std::size_t, void*, std::uint32_t*);
    using FnCreateUpdate = HRESULT(WINAPI*)(void*, void*, const char*, void**);
    using FnCloseUpdate = HRESULT(WINAPI*)(void*, void*);
    using FnSubmitWrite =
        HRESULT(WINAPI*)(void*, void*, const char*, const std::uint8_t*, std::size_t);
    using FnSubmitDelete = HRESULT(WINAPI*)(void*, void*, const char*);
    using FnSubmitUpdateSync = HRESULT(WINAPI*)(void*, void*);
    using FnSubmitUpdateAsync = HRESULT(WINAPI*)(void*, void*, XAsyncBlock*);
    using FnSubmitUpdateResult = HRESULT(WINAPI*)(void*, XAsyncBlock*);
    // Result methods must not synthesize state for an unstarted operation.
    {
        XAsyncBlock unstarted{};
        void* missingProvider = gs;
        std::int64_t missingQuota = 123;
        CHECK(Slot<FnInitResult>(gs, 0x28)(gs, &unstarted, &missingProvider) == E_INVALIDARG);
        CHECK(missingProvider == nullptr);
        CHECK(Slot<FnQuotaResult>(gs, 0x48)(gs, &unstarted, &missingQuota) == E_INVALIDARG);
        CHECK(missingQuota == 0);
        CHECK(Slot<FnDeleteResult>(gs, 0x60)(gs, &unstarted) == E_INVALIDARG);
        CHECK(Slot<FnSubmitUpdateResult>(gs, 0xE8)(gs, &unstarted) == E_INVALIDARG);
        char folder[8] = "old";
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, const char*, XAsyncBlock*)>(
            gs, 0xF0)(gs, nullptr, "test", &unstarted) == E_NOTIMPL);
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, std::size_t, char*)>(
            gs, 0xF8)(gs, &unstarted, sizeof(folder), folder) == E_NOTIMPL);
        CHECK(folder[0] == '\0');
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, const char*, std::int64_t*)>(
            gs, 0x100)(gs, nullptr, "test", &missingQuota) == E_NOTIMPL);
    }

    // 1. Initialize provider async
    void* provider = nullptr;
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCallback;
        CHECK(Slot<FnInitAsync>(gs, 0x20)(gs, nullptr, scid, 0,
                                          &ab) == S_OK);
        CHECK(WaitAsync(ab, ev));
        CHECK(Slot<FnInitResult>(gs, 0x28)(gs, &ab, &provider) == S_OK);
        CHECK(provider != nullptr);
    }

    std::int64_t initialQuota = 0;
    CHECK(Slot<FnQuotaSync>(gs, 0x38)(gs, provider, &initialQuota) == S_OK);
    CHECK(initialQuota == 256LL * 1024 * 1024);

    // 2. Missing container -> E_GS_BLOB_NOT_FOUND
    {
        int called = 0;
        auto cb = +[](const XGameSaveContainerInfo*, void* ctx) -> bool {
            (*static_cast<int*>(ctx))++;
            return true;
        };
        CHECK(Slot<FnGetContainerInfo>(gs, 0x68)(gs, provider, "Player", &called, cb) ==
              kEGsBlobNotFound);
        CHECK(called == 0);
    }

    // 3. Create "Player", write blobs, delete one in same batch, submit async
    const std::vector<std::uint8_t> eulaData = {'E', 'U', 'L', 'A', 1, 0, 2, 3};
    std::vector<std::uint8_t> settingsData(256);
    for (std::size_t i = 0; i < settingsData.size(); ++i) {
        settingsData[i] = static_cast<std::uint8_t>((i * 7 + 13) & 0xFF);
    }
    {
        void* cont = nullptr;
        CHECK(Slot<FnCreateContainer>(gs, 0x80)(gs, provider, "Player", &cont) == S_OK);
        CHECK(cont != nullptr);

        void* upd = nullptr;
        CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, cont, "Player Profile", &upd) == S_OK);
        CHECK(upd != nullptr);

        const std::uint8_t tempBytes[4] = {9, 8, 7, 6};
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, upd, "temp_blob", tempBytes, sizeof(tempBytes)) ==
              S_OK);
        CHECK(Slot<FnSubmitDelete>(gs, 0xD0)(gs, upd, "temp_blob") == S_OK);
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, upd, "eula", eulaData.data(), eulaData.size()) ==
              S_OK);
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, upd, "settings.bin", settingsData.data(),
                                            settingsData.size()) == S_OK);

        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCallback;
        CHECK(Slot<FnSubmitUpdateAsync>(gs, 0xE0)(gs, upd, &ab) == S_OK);
        CHECK(WaitAsync(ab, ev));
        CHECK(Slot<FnSubmitUpdateResult>(gs, 0xE8)(gs, &ab) == S_OK);
        CHECK(Slot<FnSubmitUpdateResult>(gs, 0xE8)(gs, &ab) == E_INVALIDARG);

        CHECK(Slot<FnCloseUpdate>(gs, 0xC0)(gs, upd) == S_OK);
        CHECK(Slot<FnCloseContainer>(gs, 0x88)(gs, cont) == S_OK);
    }

    // 4. Create "PlayerCrossSlot" and unsafe name "slot:0/CON" sync
    const std::vector<std::uint8_t> crossData = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    {
        void* cont = nullptr;
        CHECK(Slot<FnCreateContainer>(gs, 0x80)(gs, provider, "PlayerCrossSlot", &cont) == S_OK);
        void* upd = nullptr;
        CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, cont, "Cross Slot", &upd) == S_OK);
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, upd, "cross:1/CON", crossData.data(),
                                            crossData.size()) == S_OK);
        CHECK(Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, upd) == S_OK);
        CHECK(Slot<FnCloseUpdate>(gs, 0xC0)(gs, upd) == S_OK);
        CHECK(Slot<FnCloseContainer>(gs, 0x88)(gs, cont) == S_OK);

        void* contUnsafe = nullptr;
        CHECK(Slot<FnCreateContainer>(gs, 0x80)(gs, provider, "slot:0/CON", &contUnsafe) == S_OK);
        void* upd2 = nullptr;
        CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, contUnsafe, nullptr, &upd2) == S_OK);
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, upd2, "empty", nullptr, 0) == S_OK);
        CHECK(Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, upd2) == S_OK);
        CHECK(Slot<FnCloseUpdate>(gs, 0xC0)(gs, upd2) == S_OK);
        CHECK(Slot<FnCloseContainer>(gs, 0x88)(gs, contUnsafe) == S_OK);
    }

    // Close provider ("launch 1" ends)
    CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, provider) == S_OK);
    provider = nullptr;

    // Verify physical files on disk
    CHECK(std::filesystem::is_directory(providerRoot / L"Player"));
    const auto activePlayer = ActiveContainerDir(providerRoot / L"Player");
    CHECK(activePlayer != providerRoot / L"Player");
    CHECK(std::filesystem::is_regular_file(activePlayer / L"eula"));
    CHECK(std::filesystem::is_regular_file(activePlayer / L"settings.bin"));
    CHECK(!std::filesystem::exists(activePlayer / L"temp_blob"));
    CHECK(std::filesystem::is_directory(providerRoot / L"PlayerCrossSlot"));

    // 5. Re-open provider ("launch 2") using gs2
    CHECK(Slot<FnInitSync>(gs2, 0x18)(gs2, nullptr, scid, 0, &provider) == S_OK);
    CHECK(provider != nullptr);

    // Quota should reflect written bytes
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCallback;
        CHECK(Slot<FnQuotaAsync>(gs2, 0x40)(gs2, provider, &ab) == S_OK);
        CHECK(WaitAsync(ab, ev));
        std::int64_t rem = 0;
        CHECK(Slot<FnQuotaResult>(gs2, 0x48)(gs2, &ab, &rem) == S_OK);
        const std::int64_t expectedUsed = static_cast<std::int64_t>(
            eulaData.size() + settingsData.size() + crossData.size());
        CHECK(rem == initialQuota - expectedUsed);
    }

    // GetContainerInfo on "Player"
    {
        struct CapturedInfo
        {
            int count{0};
            std::string name;
            std::string displayName;
            std::uint32_t blobCount{0};
            std::uint64_t totalSize{0};
            std::int64_t mtime{0};
            bool needsSync{true};
        } cap;
        auto cb = +[](const XGameSaveContainerInfo* info, void* ctx) -> bool {
            auto* c = static_cast<CapturedInfo*>(ctx);
            c->count++;
            c->name = info->name ? info->name : "";
            c->displayName = info->displayName ? info->displayName : "";
            c->blobCount = info->blobCount;
            c->totalSize = info->totalSize;
            c->mtime = info->lastModifiedTime;
            c->needsSync = info->needsSync;
            return true;
        };
        CHECK(Slot<FnGetContainerInfo>(gs2, 0x68)(gs2, provider, "Player", &cap, cb) == S_OK);
        CHECK(cap.count == 1);
        CHECK(cap.name == "Player");
        CHECK(cap.displayName == "Player Profile");
        CHECK(cap.blobCount == 2);
        CHECK(cap.totalSize == eulaData.size() + settingsData.size());
        CHECK(cap.mtime > 0);
        CHECK(!cap.needsSync);
    }

    // EnumerateContainerInfo + ByName
    {
        std::vector<std::string> allNames;
        auto cbAll = +[](const XGameSaveContainerInfo* info, void* ctx) -> bool {
            static_cast<std::vector<std::string>*>(ctx)->push_back(info->name);
            return true;
        };
        CHECK(Slot<FnEnumContainers>(gs2, 0x70)(gs2, provider, &allNames, cbAll) == S_OK);
        CHECK(allNames.size() == 3);
        CHECK(allNames[0] == "Player");
        CHECK(allNames[1] == "PlayerCrossSlot");
        CHECK(allNames[2] == "slot:0/CON");

        std::vector<std::string> prefixNames;
        CHECK(Slot<FnEnumContainersByName>(gs2, 0x78)(gs2, provider, "Player", &prefixNames,
                                                      cbAll) == S_OK);
        CHECK(prefixNames.size() == 2);
        CHECK(prefixNames[0] == "Player");
        CHECK(prefixNames[1] == "PlayerCrossSlot");

        // Early-stop enumeration when callback returns false
        std::vector<std::string> earlyStop;
        auto cbStopFirst = +[](const XGameSaveContainerInfo* info, void* ctx) -> bool {
            static_cast<std::vector<std::string>*>(ctx)->push_back(info->name);
            return false;
        };
        CHECK(Slot<FnEnumContainers>(gs2, 0x70)(gs2, provider, &earlyStop, cbStopFirst) == S_OK);
        CHECK(earlyStop.size() == 1);
        CHECK(earlyStop[0] == "Player");
    }

    // Open "Player", EnumerateBlobInfo, ReadBlobDataSync + ReadBlobDataAsync/Result
    {
        void* cont = nullptr;
        CHECK(Slot<FnCreateContainer>(gs2, 0x80)(gs2, provider, "Player", &cont) == S_OK);

        std::vector<std::pair<std::string, std::uint32_t>> blobInfos;
        auto blobCb = +[](const XGameSaveBlobInfo* info, void* ctx) -> bool {
            static_cast<std::vector<std::pair<std::string, std::uint32_t>>*>(ctx)->emplace_back(
                info->name, info->size);
            return true;
        };
        CHECK(Slot<FnEnumBlobs>(gs2, 0x90)(gs2, cont, &blobInfos, blobCb) == S_OK);
        CHECK(blobInfos.size() == 2);
        CHECK(blobInfos[0].first == "eula" && blobInfos[0].second == eulaData.size());
        CHECK(blobInfos[1].first == "settings.bin" && blobInfos[1].second == settingsData.size());

        std::vector<std::pair<std::string, std::uint32_t>> filteredBlobs;
        CHECK(Slot<FnEnumBlobsByName>(gs2, 0x98)(gs2, cont, "set", &filteredBlobs, blobCb) ==
              S_OK);
        CHECK(filteredBlobs.size() == 1);
        CHECK(filteredBlobs[0].first == "settings.bin");

        // Sync read: buffer too small, missing, then full
        const char* names[2] = {"eula", "settings.bin"};
        std::uint32_t cnt = 2;
        std::vector<std::uint8_t> smallBuf(32);
        CHECK(Slot<FnReadBlobsSync>(gs2, 0xA0)(gs2, cont, names, &cnt, smallBuf.size(),
                                               smallBuf.data()) == kEGsBufferTooSmall);
        CHECK(cnt == 0);

        const char* missingName[1] = {"no_such_blob"};
        cnt = 1;
        std::vector<std::uint8_t> bigBuf(4096);
        CHECK(Slot<FnReadBlobsSync>(gs2, 0xA0)(gs2, cont, missingName, &cnt, bigBuf.size(),
                                               bigBuf.data()) == kEGsBlobNotFound);

        cnt = 2;
        CHECK(Slot<FnReadBlobsSync>(gs2, 0xA0)(gs2, cont, names, &cnt, bigBuf.size(),
                                               bigBuf.data()) == S_OK);
        CHECK(cnt == 2);
        auto* outBlobs = reinterpret_cast<XGameSaveBlob*>(bigBuf.data());
        CHECK(std::string(outBlobs[0].info.name) == "eula");
        CHECK(outBlobs[0].info.size == eulaData.size());
        CHECK(std::memcmp(outBlobs[0].data, eulaData.data(), eulaData.size()) == 0);
        CHECK(std::string(outBlobs[1].info.name) == "settings.bin");
        CHECK(outBlobs[1].info.size == settingsData.size());
        CHECK(std::memcmp(outBlobs[1].data, settingsData.data(), settingsData.size()) == 0);

        // Async read: buffer too small -> retry with full buffer
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCallback;
        CHECK(Slot<FnReadBlobsAsync>(gs2, 0xA8)(gs2, cont, names, 2, &ab) == S_OK);
        CHECK(WaitAsync(ab, ev));
        std::uint32_t asyncCnt = 99;
        CHECK(Slot<FnReadBlobsResult>(gs2, 0xB0)(gs2, &ab, 16, smallBuf.data(), &asyncCnt) ==
              kEGsBufferTooSmall);
        CHECK(asyncCnt == 0);
        std::memset(bigBuf.data(), 0, bigBuf.size());
        CHECK(Slot<FnReadBlobsResult>(gs2, 0xB0)(gs2, &ab, bigBuf.size(), bigBuf.data(),
                                                 &asyncCnt) == S_OK);
        CHECK(asyncCnt == 2);
        CHECK(std::string(outBlobs[0].info.name) == "eula");
        CHECK(std::memcmp(outBlobs[0].data, eulaData.data(), eulaData.size()) == 0);
        CHECK(std::string(outBlobs[1].info.name) == "settings.bin");
        CHECK(std::memcmp(outBlobs[1].data, settingsData.data(), settingsData.size()) == 0);

        // Async read missing blob -> E_GS_BLOB_NOT_FOUND
        XAsyncBlock abMiss{};
        abMiss.context = ev;
        abMiss.callback = &SignalEventCallback;
        CHECK(Slot<FnReadBlobsAsync>(gs2, 0xA8)(gs2, cont, missingName, 1, &abMiss) == S_OK);
        CHECK(WaitAsync(abMiss, ev));
        std::size_t missSize = 1234;
        CHECK(Slot<FnAsyncGetStatus>(asyncApi, 0x18)(asyncApi, &abMiss, false) ==
              kEGsBlobNotFound);
        CHECK(Slot<FnAsyncGetResultSize>(asyncApi, 0x20)(asyncApi, &abMiss, &missSize) ==
              kEGsBlobNotFound);
        CHECK(missSize == 0);
        CHECK(Slot<FnReadBlobsResult>(gs2, 0xB0)(gs2, &abMiss, bigBuf.size(), bigBuf.data(),
                                                 &asyncCnt) == kEGsBlobNotFound);
        CHECK(asyncCnt == 0);

        // Delete one blob from "Player" and verify blobCount becomes 1
        void* upd = nullptr;
        CHECK(Slot<FnCreateUpdate>(gs2, 0xB8)(gs2, cont, nullptr, &upd) == S_OK);
        CHECK(Slot<FnSubmitDelete>(gs2, 0xD0)(gs2, upd, "eula") == S_OK);
        CHECK(Slot<FnSubmitUpdateSync>(gs2, 0xD8)(gs2, upd) == S_OK);
        CHECK(Slot<FnCloseUpdate>(gs2, 0xC0)(gs2, upd) == S_OK);
        CHECK(Slot<FnCloseContainer>(gs2, 0x88)(gs2, cont) == S_OK);

        std::uint32_t newBlobCount = 0;
        auto countCb = +[](const XGameSaveContainerInfo* info, void* ctx) -> bool {
            *static_cast<std::uint32_t*>(ctx) = info->blobCount;
            return true;
        };
        CHECK(Slot<FnGetContainerInfo>(gs2, 0x68)(gs2, provider, "Player", &newBlobCount,
                                                  countCb) == S_OK);
        CHECK(newBlobCount == 1);
    }

    // Check sanitized container & empty blob round-trip
    {
        void* cont = nullptr;
        CHECK(Slot<FnCreateContainer>(gs2, 0x80)(gs2, provider, "PlayerCrossSlot", &cont) == S_OK);
        const char* names[1] = {"cross:1/CON"};
        std::uint8_t buf[256]{};
        std::uint32_t cnt = 1;
        CHECK(Slot<FnReadBlobsSync>(gs2, 0xA0)(gs2, cont, names, &cnt, sizeof(buf), buf) == S_OK);
        auto* blob = reinterpret_cast<XGameSaveBlob*>(buf);
        CHECK(cnt == 1);
        CHECK(std::string(blob->info.name) == "cross:1/CON");
        CHECK(blob->info.size == crossData.size());
        CHECK(std::memcmp(blob->data, crossData.data(), crossData.size()) == 0);
        CHECK(Slot<FnCloseContainer>(gs2, 0x88)(gs2, cont) == S_OK);
    }

    // 6. Delete containers (async & sync) and verify removal from disk
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCallback;
        CHECK(Slot<FnDeleteAsync>(gs2, 0x58)(gs2, provider, "PlayerCrossSlot", &ab) == S_OK);
        CHECK(WaitAsync(ab, ev));
        CHECK(Slot<FnDeleteResult>(gs2, 0x60)(gs2, &ab) == S_OK);
        CHECK(!std::filesystem::exists(providerRoot / L"PlayerCrossSlot"));

        CHECK(Slot<FnDeleteSync>(gs2, 0x50)(gs2, provider, "Player") == S_OK);
        CHECK(!std::filesystem::exists(providerRoot / L"Player"));

        int called = 0;
        auto cb = +[](const XGameSaveContainerInfo*, void* ctx) -> bool {
            (*static_cast<int*>(ctx))++;
            return true;
        };
        CHECK(Slot<FnGetContainerInfo>(gs2, 0x68)(gs2, provider, "Player", &called, cb) ==
              kEGsBlobNotFound);
        CHECK(called == 0);
    }

    CHECK(Slot<FnCloseProvider>(gs2, 0x30)(gs2, provider) == S_OK);

    // 7. Reproduce exact game reload sequence: XAsyncGetStatus + XAsyncGetResultSize -> ReadBlobDataResult
    {
        CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR", testDir.c_str()));
        void* relProv1 = nullptr;
        CHECK(Slot<FnInitSync>(gs, 0x18)(gs, nullptr, "00000000-0000-0000-0000-00007952987a", 0,
                                         &relProv1) == S_OK);

        std::vector<std::uint8_t> hdr(296);
        for (std::size_t i = 0; i < hdr.size(); ++i) {
            hdr[i] = static_cast<std::uint8_t>((i * 3 + 1) & 0xFF);
        }
        std::vector<std::uint8_t> playerBody(2012);
        for (std::size_t i = 0; i < playerBody.size(); ++i) {
            playerBody[i] = static_cast<std::uint8_t>((i * 5 + 9) & 0xFF);
        }
        std::vector<std::uint8_t> settingsBody(7344);
        for (std::size_t i = 0; i < settingsBody.size(); ++i) {
            settingsBody[i] = static_cast<std::uint8_t>((i * 11 + 7) & 0xFF);
        }

        auto writeContainer = [&](const char* cname, const std::vector<std::uint8_t>& body) {
            void* c = nullptr;
            CHECK(Slot<FnCreateContainer>(gs, 0x80)(gs, relProv1, cname, &c) == S_OK);
            void* u = nullptr;
            CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, c, cname, &u) == S_OK);
            CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, u, "Save Game Header", hdr.data(),
                                                hdr.size()) == S_OK);
            CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, u, "Save Game Data", body.data(),
                                                body.size()) == S_OK);
            XAsyncBlock uab{};
            uab.context = ev;
            uab.callback = &SignalEventCallback;
            CHECK(Slot<FnSubmitUpdateAsync>(gs, 0xE0)(gs, u, &uab) == S_OK);
            CHECK(WaitAsync(uab, ev));
            CHECK(Slot<FnAsyncGetStatus>(asyncApi, 0x18)(asyncApi, &uab, false) == S_OK);
            CHECK(Slot<FnSubmitUpdateResult>(gs, 0xE8)(gs, &uab) == S_OK);
            CHECK(Slot<FnCloseUpdate>(gs, 0xC0)(gs, u) == S_OK);
            CHECK(Slot<FnCloseContainer>(gs, 0x88)(gs, c) == S_OK);
            return 0;
        };
        CHECK(writeContainer("Player", playerBody) == 0);
        CHECK(writeContainer("SettingsProfileSettings", settingsBody) == 0);
        CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, relProv1) == S_OK);

        // Relaunch provider
        void* relProv2 = nullptr;
        {
            XAsyncBlock iab{};
            iab.context = ev;
            iab.callback = &SignalEventCallback;
            CHECK(Slot<FnInitAsync>(gs2, 0x20)(gs2, nullptr, "00000000-0000-0000-0000-00007952987a",
                                               0, &iab) == S_OK);
            CHECK(WaitAsync(iab, ev));
            CHECK(Slot<FnAsyncGetStatus>(asyncApi, 0x18)(asyncApi, &iab, false) == S_OK);
            CHECK(Slot<FnInitResult>(gs2, 0x28)(gs2, &iab, &relProv2) == S_OK);
        }

        // SettingsProfileSettings: ReadBlobDataAsync("Save Game Header") -> XAsyncGetStatus + XAsyncGetResultSize -> ReadBlobDataResult
        {
            void* sc = nullptr;
            CHECK(Slot<FnCreateContainer>(gs2, 0x80)(gs2, relProv2, "SettingsProfileSettings",
                                                     &sc) == S_OK);
            const char* sNames[1] = {"Save Game Header"};
            XAsyncBlock sab{};
            sab.context = ev;
            sab.callback = &SignalEventCallback;
            CHECK(Slot<FnReadBlobsAsync>(gs2, 0xA8)(gs2, sc, sNames, 1, &sab) == S_OK);
            CHECK(WaitAsync(sab, ev));
            CHECK(Slot<FnAsyncGetStatus>(asyncApi, 0x18)(asyncApi, &sab, false) == S_OK);
            std::size_t resultSize = 0;
            CHECK(Slot<FnAsyncGetResultSize>(asyncApi, 0x20)(asyncApi, &sab, &resultSize) == S_OK);
            const std::size_t expectedSize =
                sizeof(XGameSaveBlob) + std::strlen("Save Game Header") + 1 + hdr.size();
            CHECK(resultSize == expectedSize);
            std::vector<std::uint8_t> exactBuf(resultSize);
            std::uint32_t outCount = 0;
            CHECK(Slot<FnReadBlobsResult>(gs2, 0xB0)(gs2, &sab, exactBuf.size(), exactBuf.data(),
                                                     &outCount) == S_OK);
            CHECK(outCount == 1);
            auto* blob = reinterpret_cast<XGameSaveBlob*>(exactBuf.data());
            CHECK(std::string(blob->info.name) == "Save Game Header");
            CHECK(blob->info.size == hdr.size());
            CHECK(std::memcmp(blob->data, hdr.data(), hdr.size()) == 0);
            CHECK(Slot<FnCloseContainer>(gs2, 0x88)(gs2, sc) == S_OK);
        }

        // Player: ReadBlobDataAsync(["Save Game Header", "Save Game Data"]) with wait via XAsyncGetStatus(true) and null callback
        {
            void* pc = nullptr;
            CHECK(Slot<FnCreateContainer>(gs2, 0x80)(gs2, relProv2, "Player", &pc) == S_OK);
            const char* pNames[2] = {"Save Game Header", "Save Game Data"};
            XAsyncBlock pab{};
            CHECK(Slot<FnReadBlobsAsync>(gs2, 0xA8)(gs2, pc, pNames, 2, &pab) == S_OK);
            CHECK(Slot<FnAsyncGetStatus>(asyncApi, 0x18)(asyncApi, &pab, true) == S_OK);
            std::size_t resultSize = 0;
            CHECK(Slot<FnAsyncGetResultSize>(asyncApi, 0x20)(asyncApi, &pab, &resultSize) == S_OK);
            const std::size_t expectedSize =
                2 * sizeof(XGameSaveBlob) + std::strlen("Save Game Header") + 1 + hdr.size() +
                std::strlen("Save Game Data") + 1 + playerBody.size();
            CHECK(resultSize == expectedSize);
            std::vector<std::uint8_t> exactBuf(resultSize);
            std::uint32_t outCount = 0;
            CHECK(Slot<FnReadBlobsResult>(gs2, 0xB0)(gs2, &pab, exactBuf.size(), exactBuf.data(),
                                                     &outCount) == S_OK);
            CHECK(outCount == 2);
            auto* blobs = reinterpret_cast<XGameSaveBlob*>(exactBuf.data());
            CHECK(std::string(blobs[0].info.name) == "Save Game Header");
            CHECK(blobs[0].info.size == hdr.size());
            CHECK(std::memcmp(blobs[0].data, hdr.data(), hdr.size()) == 0);
            CHECK(std::string(blobs[1].info.name) == "Save Game Data");
            CHECK(blobs[1].info.size == playerBody.size());
            CHECK(std::memcmp(blobs[1].data, playerBody.data(), playerBody.size()) == 0);
            CHECK(Slot<FnCloseContainer>(gs2, 0x88)(gs2, pc) == S_OK);
        }

        CHECK(Slot<FnCloseProvider>(gs2, 0x30)(gs2, relProv2) == S_OK);
    }

    // Keep all regression writes inside the unique temporary save sandbox.
    // A null SCID still has an explicit offline namespace.
    {
        void* defProv = nullptr;
        CHECK(Slot<FnInitSync>(gs2, 0x18)(gs2, nullptr, nullptr, 0, &defProv) == S_OK);
        CHECK(defProv != nullptr);
        std::int64_t remaining = 0;
        CHECK(Slot<FnQuotaSync>(gs2, 0x38)(gs2, defProv, &remaining) == S_OK);
        CHECK(remaining == initialQuota);
        CHECK(Slot<FnCloseProvider>(gs2, 0x30)(gs2, defProv) == S_OK);
    }

    // Native manual work queue: Begin rejection and cancellation cannot mutate disk.
    {
        using QueueCreate = HRESULT(WINAPI*)(void*, std::uint32_t, std::uint32_t, void**);
        using QueueDispatch = bool(WINAPI*)(void*, void*, std::uint32_t, std::uint32_t);
        using QueueClose = void(WINAPI*)(void*, void*);
        using AsyncCancel = void(WINAPI*)(void*, XAsyncBlock*);
        auto dispatch = Slot<QueueDispatch>(asyncApi, 0x80);
        void* queue = nullptr;
        CHECK(Slot<QueueCreate>(asyncApi, 0x60)(asyncApi, 0, 0, &queue) == S_OK);
        void* p = nullptr;
        void* c = nullptr;
        void* u = nullptr;
        CHECK(Slot<FnInitSync>(gs, 0x18)(gs, nullptr, scid, 0, &p) == S_OK);
        CHECK(Slot<FnCreateContainer>(gs, 0x80)(gs, p, "AtomicTest", &c) == S_OK);
        CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, c, "Atomic test", &u) == S_OK);
        const std::uint8_t payload[] = {4, 5, 6};
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, u, "new", payload, sizeof(payload)) == S_OK);

        XAsyncBlock pending{};
        pending.queue = queue;
        CHECK(Slot<FnQuotaAsync>(gs, 0x40)(gs, p, &pending) == S_OK);
        CHECK(Slot<FnAsyncGetStatus>(asyncApi, 0x18)(asyncApi, &pending, false) == E_PENDING);
        CHECK(FAILED(Slot<FnDeleteAsync>(gs, 0x58)(gs, p, "AtomicTest", &pending)));
        CHECK(FAILED(Slot<FnSubmitUpdateAsync>(gs, 0xE0)(gs, u, &pending)));
        CHECK(std::filesystem::is_directory(providerRoot / L"AtomicTest"));
        CHECK(!std::filesystem::exists(providerRoot / L"AtomicTest" / L"__gs_current"));
        CHECK(dispatch(asyncApi, queue, 0, 1000));
        CHECK(Slot<FnDeleteResult>(gs, 0x60)(gs, &pending) == E_INVALIDARG);
        std::int64_t rem = -1;
        CHECK(Slot<FnQuotaResult>(gs, 0x48)(gs, &pending, &rem) == S_OK);
        CHECK(Slot<FnQuotaResult>(gs, 0x48)(gs, &pending, &rem) == E_INVALIDARG);

        XAsyncBlock cancelled{};
        cancelled.queue = queue;
        CHECK(Slot<FnSubmitUpdateAsync>(gs, 0xE0)(gs, u, &cancelled) == S_OK);
        Slot<AsyncCancel>(asyncApi, 0x28)(asyncApi, &cancelled);
        while (dispatch(asyncApi, queue, 0, 0)) {}
        while (dispatch(asyncApi, queue, 1, 0)) {}
        CHECK(Slot<FnAsyncGetStatus>(asyncApi, 0x18)(asyncApi, &cancelled, false) == E_ABORT);
        CHECK(Slot<FnSubmitUpdateResult>(gs, 0xE8)(gs, &cancelled) == E_ABORT);
        CHECK(!std::filesystem::exists(providerRoot / L"AtomicTest" / L"__gs_current"));

        XAsyncBlock pinned{};
        pinned.queue = queue;
        CHECK(Slot<FnSubmitUpdateAsync>(gs, 0xE0)(gs, u, &pinned) == S_OK);
        CHECK(Slot<FnCloseUpdate>(gs, 0xC0)(gs, u) == S_OK);
        CHECK(Slot<FnCloseContainer>(gs, 0x88)(gs, c) == S_OK);
        CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, p) == S_OK);
        CHECK(dispatch(asyncApi, queue, 0, 1000));
        CHECK(Slot<FnSubmitUpdateResult>(gs, 0xE8)(gs, &pinned) == S_OK);
        const auto logical = providerRoot / L"AtomicTest";
        CHECK(std::filesystem::file_size(ActiveContainerDir(logical) / L"new") == sizeof(payload));
        Slot<QueueClose>(asyncApi, 0x88)(asyncApi, queue);

        // An interrupted staging generation is never visible and is reclaimed on reopen.
        const auto active = ActiveContainerDir(logical);
        const auto orphan = logical / L"__gs_gen_999999_999999";
        CHECK(std::filesystem::create_directory(orphan));
        std::ofstream(orphan / L"unpublished", std::ios::binary) << "not committed";
        CHECK(Slot<FnInitSync>(gs, 0x18)(gs, nullptr, scid, 0, &p) == S_OK);
        CHECK(ActiveContainerDir(logical) == active);
        CHECK(!std::filesystem::exists(orphan));

        // Deny replacement of the commit manifest after all staged writes.
        // The original generation and its bytes must remain unchanged.
        CHECK(Slot<FnCreateContainer>(gs, 0x80)(gs, p, "AtomicTest", &c) == S_OK);
        CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, c, "Changed", &u) == S_OK);
        CHECK(Slot<FnSubmitDelete>(gs, 0xD0)(gs, u, "new") == S_OK);
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, u, "first", payload, sizeof(payload)) == S_OK);
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, u, "second", payload, sizeof(payload)) == S_OK);
        HANDLE locked = CreateFileW((logical / L"__gs_current").c_str(), GENERIC_READ,
                                    FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(locked != INVALID_HANDLE_VALUE);
        const HRESULT commitHr = Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, u);
        CHECK(CloseHandle(locked));
        CHECK(commitHr == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) ||
              commitHr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED));
        CHECK(ActiveContainerDir(logical) == active);
        CHECK(std::filesystem::file_size(active / L"new") == sizeof(payload));
        CHECK(!std::filesystem::exists(active / L"first"));
        CHECK(Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, u) == S_OK);
        CHECK(Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, u) == static_cast<HRESULT>(0x8083000Du));
        CHECK(!std::filesystem::exists(ActiveContainerDir(logical) / L"new"));
        CHECK(std::filesystem::file_size(ActiveContainerDir(logical) / L"second") == sizeof(payload));
        CHECK(Slot<FnCloseUpdate>(gs, 0xC0)(gs, u) == S_OK);
        CHECK(Slot<FnCloseContainer>(gs, 0x88)(gs, c) == S_OK);
        // Retain completed quota payloads until the registry rejects a new
        // request. The oldest payload must survive capacity exhaustion.
        void* capacityQueue = nullptr;
        CHECK(Slot<QueueCreate>(asyncApi, 0x60)(asyncApi, 0, 0, &capacityQueue) == S_OK);
        std::vector<XAsyncBlock> outstanding(4097);
        std::size_t accepted = 0;
        for (; accepted < outstanding.size(); ++accepted) {
            auto& block = outstanding[accepted];
            block.queue = capacityQueue;
            const HRESULT hr = Slot<FnQuotaAsync>(gs, 0x40)(gs, p, &block);
            if (hr == E_OUTOFMEMORY) break;
            CHECK(hr == S_OK);
            CHECK(dispatch(asyncApi, capacityQueue, 0, 1000));
        }
        CHECK(accepted > 4000 && accepted <= 4096);
        for (std::size_t i = 0; i < accepted; ++i) {
            std::int64_t remaining = -1;
            CHECK(Slot<FnQuotaResult>(gs, 0x48)(gs, &outstanding[i], &remaining) == S_OK);
            CHECK(remaining >= 0);
        }
        XAsyncBlock recovered{};
        recovered.queue = capacityQueue;
        CHECK(Slot<FnQuotaAsync>(gs, 0x40)(gs, p, &recovered) == S_OK);
        CHECK(dispatch(asyncApi, capacityQueue, 0, 1000));
        CHECK(Slot<FnQuotaResult>(gs, 0x48)(gs, &recovered, &rem) == S_OK);
        Slot<QueueClose>(asyncApi, 0x88)(asyncApi, capacityQueue);
        CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, p) == S_OK);
    }

    // A different SCID gets independent quota and container state; initialization
    // errors propagate even when the save root is a regular file.
    {
        void* p = nullptr;
        void* c = nullptr;
        void* u = nullptr;
        CHECK(Slot<FnInitSync>(gs, 0x18)(gs, nullptr, "agent01-other", 0, &p) == S_OK);
        std::int64_t rem = 0;
        CHECK(Slot<FnQuotaSync>(gs, 0x38)(gs, p, &rem) == S_OK);
        CHECK(rem == initialQuota);
        // Seed 240 MiB in a published generation in a different container.
        // The next transaction can use precisely the remaining 16 MiB.
        const auto otherRoot = testDir / L"__gs_namespaces" /
            std::to_wstring(0x000901F012345678ULL) / L"agent01-other";
        const auto quotaSeed = otherRoot / L"QuotaSeed";
        const auto seedGeneration = quotaSeed / L"__gs_gen_1";
        CHECK(std::filesystem::create_directories(seedGeneration));
        std::ofstream(quotaSeed / L"__gs_current", std::ios::binary) << "__gs_gen_1";
        for (unsigned i = 0; i < 15; ++i) {
            const auto file = seedGeneration / std::to_wstring(i);
            std::ofstream(file, std::ios::binary).close();
            std::filesystem::resize_file(file, 16ULL * 1024 * 1024);
        }
        CHECK(Slot<FnCreateContainer>(gs, 0x80)(gs, p, "AtomicTest", &c) == S_OK);
        CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, c, nullptr, &u) == S_OK);
        std::vector<std::uint8_t> data(16ULL * 1024 * 1024 + 1, 0x35);
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, u, "big", data.data(), data.size()) ==
              static_cast<HRESULT>(0x80830005u));
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, u, "big", data.data(), data.size() - 1) == S_OK);

        // A close racing a large copy retires only its own update. A distinct
        // provider remains usable, and the closed handle cannot publish work.
        void* closing = nullptr;
        void* independent = nullptr;
        CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, c, nullptr, &closing) == S_OK);
        CHECK(Slot<FnInitSync>(gs, 0x18)(gs, nullptr, "concurrent-other", 0, &independent) == S_OK);
        std::barrier start(2);
        HRESULT writeResult = E_UNEXPECTED;
        std::jthread writer([&] {
            start.arrive_and_wait();
            writeResult = Slot<FnSubmitWrite>(gs, 0xC8)(
                gs, closing, "race", data.data(), data.size() - 1);
        });
        start.arrive_and_wait();
        const HRESULT closeResult = Slot<FnCloseUpdate>(gs, 0xC0)(gs, closing);
        const HRESULT quotaResult = Slot<FnQuotaSync>(gs, 0x38)(gs, independent, &rem);
        writer.join();
        CHECK(closeResult == S_OK);
        CHECK(quotaResult == S_OK && rem == initialQuota);
        CHECK(writeResult == S_OK || writeResult == E_INVALIDARG);
        CHECK(Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, closing) == E_INVALIDARG);
        CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, independent) == S_OK);

        CHECK(Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, u) == S_OK);
        CHECK(Slot<FnQuotaSync>(gs, 0x38)(gs, p, &rem) == S_OK);
        CHECK(rem == 0);
        CHECK(Slot<FnCloseUpdate>(gs, 0xC0)(gs, u) == S_OK);
        CHECK(Slot<FnCreateUpdate>(gs, 0xB8)(gs, c, nullptr, &u) == S_OK);
        CHECK(Slot<FnSubmitWrite>(gs, 0xC8)(gs, u, "one", data.data(), 1) == S_OK);
        CHECK(Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, u) == static_cast<HRESULT>(0x80830006u));
        CHECK(Slot<FnSubmitDelete>(gs, 0xD0)(gs, u, "big") == S_OK);
        CHECK(Slot<FnSubmitUpdateSync>(gs, 0xD8)(gs, u) == S_OK);
        CHECK(Slot<FnQuotaSync>(gs, 0x38)(gs, p, &rem) == S_OK);
        CHECK(rem == 16LL * 1024 * 1024 - 1);
        CHECK(Slot<FnCloseUpdate>(gs, 0xC0)(gs, u) == S_OK);
        CHECK(Slot<FnCloseContainer>(gs, 0x88)(gs, c) == S_OK);
        CHECK(Slot<FnCloseProvider>(gs, 0x30)(gs, p) == S_OK);

        const auto invalidRoot = testDir / L"root-is-file";
        std::ofstream(invalidRoot) << "file";
        CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR", invalidRoot.c_str()));
        p = nullptr;
        CHECK(FAILED(Slot<FnInitSync>(gs, 0x18)(gs, nullptr, scid, 0, &p)));
        CHECK(p == nullptr);
        CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR", testDir.c_str()));
    }

    CloseHandle(ev);
    FreeLibrary(mod);
    std::filesystem::remove_all(testDir, ec);

    std::printf("ALL XGameSave persistence tests PASSED.\n");
    return 0;
}
