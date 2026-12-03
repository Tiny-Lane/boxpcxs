#include "xgr_gamesave_internal.h"

#include <algorithm>
#include <utility>

namespace xgr {

namespace {

std::uint64_t WINAPI GameSaveInitializeProvider(StubObject*, void*, const char* scid,
                                                std::uint8_t, void** outProvider)
{
    if (!outProvider) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    std::filesystem::path rootDir;
    *outProvider = CreateProviderHandle(scid, rootDir);
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("GameSave::InitializeProvider scid=%s dir=%s -> %p",
                  scid ? scid : "(null)", WideToUtf8(rootDir.wstring()).c_str(), *outProvider);
        }
    }
    return S_OK;
}

std::uint64_t WINAPI GameSaveInitializeProviderAsync(StubObject*, void*, const char* scid,
                                                     std::uint8_t syncOnDemand,
                                                     XAsyncBlockLayout* async)
{
    if (!async) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    std::filesystem::path rootDir;
    void* provider = CreateProviderHandle(scid, rootDir);
    GameSaveAsyncResult res;
    res.hr = S_OK;
    res.handle = provider;
    StoreAsyncResult(async, std::move(res));
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("GameSave::InitializeProviderAsync scid=%s sync=%u dir=%s async=%p",
                  scid ? scid : "(null)", static_cast<unsigned>(syncOnDemand),
                  WideToUtf8(rootDir.wstring()).c_str(), static_cast<void*>(async));
        }
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async));
}

std::uint64_t WINAPI GameSaveInitializeProviderResult(StubObject*, XAsyncBlockLayout* async,
                                                      void** outProvider)
{
    if (!outProvider) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    GameSaveAsyncResult res;
    if (async && TakeAsyncResult(async, res)) {
        *outProvider = res.handle;
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 16) {
                Trace("GameSave::InitializeProviderResult async=%p -> hr=0x%08lX provider=%p",
                      static_cast<void*>(async), static_cast<unsigned long>(res.hr), *outProvider);
            }
        }
        return static_cast<std::uint64_t>(res.hr);
    }
    *outProvider = nullptr;
    return static_cast<std::uint64_t>(E_INVALIDARG);
}

std::uint64_t WINAPI GameSaveCloseProvider(StubObject*, void* provider)
{
    if (!provider) {
        return S_OK;
    }
    GameSaveProviderHandleObj* victim = nullptr;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.providers.erase(provider) != 0) {
            victim = static_cast<GameSaveProviderHandleObj*>(provider);
        }
    }
    delete victim;
    return S_OK;
}

std::uint64_t WINAPI GameSaveCloseContainer(StubObject*, void* container)
{
    if (!container) {
        return S_OK;
    }
    GameSaveContainerHandleObj* victim = nullptr;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.containers.erase(container) != 0) {
            victim = static_cast<GameSaveContainerHandleObj*>(container);
        }
    }
    delete victim;
    return S_OK;
}

std::uint64_t WINAPI GameSaveGetRemainingQuota(StubObject*, void* provider, std::int64_t* remaining)
{
    if (!remaining) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    std::filesystem::path rootDir;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.providers.count(provider) == 0) {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        rootDir = static_cast<GameSaveProviderHandleObj*>(provider)->rootDir;
    }
    *remaining = ComputeRemainingQuotaForProvider(rootDir);
    return S_OK;
}

std::uint64_t WINAPI GameSaveGetRemainingQuotaAsync(StubObject*, void* provider,
                                                    XAsyncBlockLayout* async)
{
    if (!async) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    std::filesystem::path rootDir;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.providers.count(provider) == 0) {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        rootDir = static_cast<GameSaveProviderHandleObj*>(provider)->rootDir;
    }
    GameSaveAsyncResult res;
    res.hr = S_OK;
    res.remainingQuota = ComputeRemainingQuotaForProvider(rootDir);
    StoreAsyncResult(async, std::move(res));
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async, S_OK, 0));
}

std::uint64_t WINAPI GameSaveGetRemainingQuotaResult(StubObject*, XAsyncBlockLayout* async,
                                                     std::int64_t* remaining)
{
    if (!remaining) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    GameSaveAsyncResult res;
    if (async && TakeAsyncResult(async, res)) {
        *remaining = res.remainingQuota;
        return static_cast<std::uint64_t>(res.hr);
    }
    *remaining = 0;
    return static_cast<std::uint64_t>(E_INVALIDARG);
}

std::uint64_t WINAPI GameSaveDeleteContainer(StubObject*, void* provider, const char* name)
{
    return static_cast<std::uint64_t>(DeleteContainerOnDisk(provider, name));
}

std::uint64_t WINAPI GameSaveDeleteContainerAsync(StubObject*, void* provider, const char* name,
                                                  XAsyncBlockLayout* async)
{
    if (!async) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    if (!ValidContainerName(name)) {
        return static_cast<std::uint64_t>(kHrGameSaveInvalidContainerName);
    }
    GameSaveAsyncResult res;
    res.hr = DeleteContainerOnDisk(provider, name);
    const HRESULT hr = res.hr;
    StoreAsyncResult(async, std::move(res));
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 16) {
            Trace("GameSave::DeleteContainerAsync name=%s -> hr=0x%08lX", name,
                  static_cast<unsigned long>(hr));
        }
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async, hr, 0));
}

std::uint64_t WINAPI GameSaveDeleteContainerResult(StubObject*, XAsyncBlockLayout* async)
{
    GameSaveAsyncResult res;
    if (async && TakeAsyncResult(async, res)) {
        return static_cast<std::uint64_t>(res.hr);
    }
    return static_cast<std::uint64_t>(E_INVALIDARG);
}

std::uint64_t WINAPI GameSaveGetContainerInfo(StubObject*, void* provider, const char* name,
                                              void* context,
                                              GameSaveContainerInfoCallback callback)
{
    if (!ValidContainerName(name)) {
        return static_cast<std::uint64_t>(kHrGameSaveInvalidContainerName);
    }
    if (!callback) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    std::filesystem::path containerDir;
    ContainerDiskSnapshot snap;
    bool found = false;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.providers.count(provider) == 0) {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        containerDir =
            static_cast<GameSaveProviderHandleObj*>(provider)->rootDir / EncodeFsName(name);
        found = BuildContainerSnapshot(containerDir, name, snap);
    }
    if (!found) {
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32) {
                Trace("GameSave::GetContainerInfo name=%s -> not found (0x%08lX)", name,
                      static_cast<unsigned long>(kHrGameSaveBlobNotFound));
            }
        }
        return static_cast<std::uint64_t>(kHrGameSaveBlobNotFound);
    }
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::GetContainerInfo name=%s blobs=%u size=%llu -> S_OK", name,
                  snap.blobCount, static_cast<unsigned long long>(snap.totalSize));
        }
    }
    GameSaveContainerInfoLayout info{};
    info.name = snap.name.c_str();
    info.displayName = snap.displayName.c_str();
    info.blobCount = snap.blobCount;
    info.totalSize = snap.totalSize;
    info.lastModifiedTime = snap.lastModifiedTime;
    info.needsSync = false;
    callback(&info, context);
    return S_OK;
}

std::uint64_t WINAPI GameSaveEnumerateContainerInfoByName(StubObject*, void* provider,
                                                          const char* prefix, void* context,
                                                          GameSaveContainerInfoCallback callback)
{
    if (!callback) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    std::vector<ContainerDiskSnapshot> items;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.providers.count(provider) == 0) {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        const std::filesystem::path& rootDir =
            static_cast<GameSaveProviderHandleObj*>(provider)->rootDir;
        std::error_code ec;
        if (std::filesystem::is_directory(rootDir, ec)) {
            const std::string_view prefixView = prefix ? std::string_view(prefix)
                                                       : std::string_view{};
            for (const auto& entry : std::filesystem::directory_iterator(rootDir, ec)) {
                if (ec || !entry.is_directory(ec)) {
                    continue;
                }
                const std::wstring dirName = entry.path().filename().wstring();
                if (IsInternalGameSaveEntry(dirName)) {
                    continue;
                }
                const std::string logicalName = DecodeFsName(dirName);
                if (!prefixView.empty() && logicalName.rfind(prefixView, 0) != 0) {
                    continue;
                }
                ContainerDiskSnapshot snap;
                if (BuildContainerSnapshot(entry.path(), logicalName, snap)) {
                    items.push_back(std::move(snap));
                }
            }
        }
    }
    std::sort(items.begin(), items.end(),
              [](const ContainerDiskSnapshot& a, const ContainerDiskSnapshot& b) {
                  return a.name < b.name;
              });
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::EnumerateContainerInfo prefix=%s count=%zu -> S_OK",
                  prefix ? prefix : "(all)", items.size());
        }
    }
    for (const auto& snap : items) {
        GameSaveContainerInfoLayout info{};
        info.name = snap.name.c_str();
        info.displayName = snap.displayName.c_str();
        info.blobCount = snap.blobCount;
        info.totalSize = snap.totalSize;
        info.lastModifiedTime = snap.lastModifiedTime;
        info.needsSync = false;
        if (!callback(&info, context)) {
            break;
        }
    }
    return S_OK;
}

std::uint64_t WINAPI GameSaveEnumerateContainerInfo(StubObject* self, void* provider,
                                                    void* context,
                                                    GameSaveContainerInfoCallback callback)
{
    return GameSaveEnumerateContainerInfoByName(self, provider, nullptr, context, callback);
}

std::uint64_t WINAPI GameSaveCreateContainer(StubObject*, void* provider, const char* name,
                                             void** outContainer)
{
    if (!outContainer) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outContainer = nullptr;
    if (!ValidContainerName(name)) {
        return static_cast<std::uint64_t>(kHrGameSaveInvalidContainerName);
    }
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.providers.count(provider) == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    const std::filesystem::path& rootDir =
        static_cast<GameSaveProviderHandleObj*>(provider)->rootDir;
    const std::filesystem::path containerDir = rootDir / EncodeFsName(name);
    std::error_code ec;
    std::filesystem::create_directories(containerDir, ec);
    if (!std::filesystem::is_directory(containerDir, ec)) {
        return static_cast<std::uint64_t>(E_FAIL);
    }
    auto* obj = new GameSaveContainerHandleObj();
    obj->rootDir = rootDir;
    obj->containerDir = containerDir;
    obj->containerName = name;
    state.containers.insert(obj);
    *outContainer = obj;
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("GameSave::CreateContainer name=%s -> %p", name, *outContainer);
        }
    }
    return S_OK;
}

} // namespace

// File-based cloud saves are distinct from the local container backend.
static HRESULT WINAPI UnsupportedFilesGetFolderAsync(StubObject*, void*, const char*, XAsyncBlockLayout*) noexcept
{
    return E_NOTIMPL;
}

static HRESULT WINAPI UnsupportedFilesGetFolderResult(StubObject*, XAsyncBlockLayout*, std::size_t size, char* folder) noexcept
{
    if (folder && size) folder[0] = '\0';
    return E_NOTIMPL;
}

static HRESULT WINAPI UnsupportedFilesGetQuota(StubObject*, void*, const char*, std::int64_t* remaining) noexcept
{
    if (remaining) *remaining = 0;
    return E_NOTIMPL;
}

void** GameSaveVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        slots[0x18 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveInitializeProvider);
        slots[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveInitializeProviderAsync);
        slots[0x28 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveInitializeProviderResult);
        slots[0x30 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveCloseProvider);
        slots[0x38 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveGetRemainingQuota);
        slots[0x40 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveGetRemainingQuotaAsync);
        slots[0x48 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveGetRemainingQuotaResult);
        slots[0x50 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveDeleteContainer);
        slots[0x58 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveDeleteContainerAsync);
        slots[0x60 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveDeleteContainerResult);
        slots[0x68 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveGetContainerInfo);
        slots[0x70 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveEnumerateContainerInfo);
        slots[0x78 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveEnumerateContainerInfoByName);
        slots[0x80 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveCreateContainer);
        slots[0x88 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveCloseContainer);
        slots[0x90 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveEnumerateBlobInfo);
        slots[0x98 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveEnumerateBlobInfoByName);
        slots[0xA0 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveReadBlobDataSync);
        slots[0xA8 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveReadBlobDataAsync);
        slots[0xB0 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveReadBlobDataResult);
        slots[0xB8 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveCreateUpdate);
        slots[0xC0 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveCloseUpdate);
        slots[0xC8 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveSubmitBlobWrite);
        slots[0xD0 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveSubmitBlobDelete);
        slots[0xD8 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveSubmitUpdate);
        slots[0xE0 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveSubmitUpdateAsync);
        slots[0xE8 / sizeof(void*)] = reinterpret_cast<void*>(&GameSaveSubmitUpdateResult);
        slots[0xF0 / sizeof(void*)] = reinterpret_cast<void*>(&UnsupportedFilesGetFolderAsync);
        slots[0xF8 / sizeof(void*)] = reinterpret_cast<void*>(&UnsupportedFilesGetFolderResult);
        slots[0x100 / sizeof(void*)] = reinterpret_cast<void*>(&UnsupportedFilesGetQuota);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

} // namespace xgr
