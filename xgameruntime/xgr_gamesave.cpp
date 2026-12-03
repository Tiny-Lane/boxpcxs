#include "xgr_gamesave_internal.h"

#include <algorithm>
#include <utility>

namespace xgr {

namespace {

std::uint64_t WINAPI GameSaveInitializeProvider(StubObject*, void* user, const char* scid,
                                                std::uint8_t, void** outProvider)
{
    if (!outProvider) return static_cast<std::uint64_t>(E_POINTER);
    *outProvider = nullptr;
    std::uint64_t userId = 0;
    HRESULT hr = ResolveGameSaveUserId(user, userId);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    std::filesystem::path rootDir;
    hr = CreateProviderHandle(userId, scid, rootDir, outProvider);
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8)
            Trace("GameSave::InitializeProvider scid=%s dir=%s -> 0x%08lX %p",
                  scid ? scid : "(null)", WideToUtf8(rootDir.wstring()).c_str(),
                  static_cast<unsigned long>(hr), *outProvider);
    }
    return static_cast<std::uint64_t>(hr);
}

std::uint64_t WINAPI GameSaveInitializeProviderAsync(StubObject*, void* user, const char* scid,
                                                     std::uint8_t, XAsyncBlockLayout* async)
{
    if (!async || (scid && std::strlen(scid) >= kGameSaveMaxScid))
        return static_cast<std::uint64_t>(E_INVALIDARG);
    std::uint64_t userId = 0;
    const HRESULT hr = ResolveGameSaveUserId(user, userId);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    // Capture the resolved user ID and SCID before the caller may close/free
    // its arguments. Directory creation and migration are native async work.
    return static_cast<std::uint64_t>(StartGameSaveAsync(GameSaveOperationKind::Initialize, async,
        [userId, configuration = std::string(scid ? scid : "")](GameSaveAsyncOperation& res) {
            std::filesystem::path rootDir;
            return CreateProviderHandle(userId, configuration.c_str(), rootDir, &res.handle);
        }));
}

std::uint64_t WINAPI GameSaveInitializeProviderResult(StubObject*, XAsyncBlockLayout* async,
                                                      void** outProvider)
{
    if (!outProvider) return static_cast<std::uint64_t>(E_POINTER);
    *outProvider = nullptr;
    return static_cast<std::uint64_t>(GetGameSaveAsyncResult(GameSaveOperationKind::Initialize,
        async, sizeof(*outProvider), outProvider));
}

std::uint64_t WINAPI GameSaveCloseProvider(StubObject*, void* provider)
{
    CloseGameSaveProviderHandle(provider);
    return S_OK;
}

std::uint64_t WINAPI GameSaveCloseContainer(StubObject*, void* container)
{
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.containers.erase(container);
    return S_OK;
}

std::uint64_t WINAPI GameSaveGetRemainingQuota(StubObject*, void* provider, std::int64_t* remaining)
{
    if (!remaining) return static_cast<std::uint64_t>(E_POINTER);
    *remaining = 0;
    std::filesystem::path rootDir;
    const HRESULT hr = ResolveProviderRoot(provider, rootDir);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    return static_cast<std::uint64_t>(ComputeRemainingQuotaForProvider(rootDir, *remaining));
}

std::uint64_t WINAPI GameSaveGetRemainingQuotaAsync(StubObject*, void* provider,
                                                    XAsyncBlockLayout* async)
{
    if (!async) return static_cast<std::uint64_t>(E_INVALIDARG);
    std::filesystem::path rootDir;
    const HRESULT hr = ResolveProviderRoot(provider, rootDir);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    return static_cast<std::uint64_t>(StartGameSaveAsync(GameSaveOperationKind::Quota, async,
        [rootDir = std::move(rootDir)](GameSaveAsyncOperation& res) {
            return ComputeRemainingQuotaForProvider(rootDir, res.remainingQuota);
        }));
}

std::uint64_t WINAPI GameSaveGetRemainingQuotaResult(StubObject*, XAsyncBlockLayout* async,
                                                     std::int64_t* remaining)
{
    if (!remaining) return static_cast<std::uint64_t>(E_POINTER);
    *remaining = 0;
    return static_cast<std::uint64_t>(GetGameSaveAsyncResult(GameSaveOperationKind::Quota,
        async, sizeof(*remaining), remaining));
}

std::uint64_t WINAPI GameSaveDeleteContainer(StubObject*, void* provider, const char* name)
{
    if (!ValidContainerName(name)) return static_cast<std::uint64_t>(kHrGameSaveInvalidContainerName);
    std::filesystem::path rootDir;
    const HRESULT hr = ResolveProviderRoot(provider, rootDir);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    return static_cast<std::uint64_t>(DeleteContainerOnDisk(rootDir, name));
}

std::uint64_t WINAPI GameSaveDeleteContainerAsync(StubObject*, void* provider, const char* name,
                                                  XAsyncBlockLayout* async)
{
    if (!async) return static_cast<std::uint64_t>(E_INVALIDARG);
    if (!ValidContainerName(name)) return static_cast<std::uint64_t>(kHrGameSaveInvalidContainerName);
    std::filesystem::path rootDir;
    const HRESULT hr = ResolveProviderRoot(provider, rootDir);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    return static_cast<std::uint64_t>(StartGameSaveAsync(GameSaveOperationKind::Delete, async,
        [rootDir = std::move(rootDir), containerName = std::string(name)](GameSaveAsyncOperation&) {
            return DeleteContainerOnDisk(rootDir, containerName.c_str());
        }));
}

std::uint64_t WINAPI GameSaveDeleteContainerResult(StubObject*, XAsyncBlockLayout* async)
{
    return static_cast<std::uint64_t>(GetGameSaveAsyncResult(GameSaveOperationKind::Delete, async));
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
    HRESULT snapshotHr = S_OK;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.providers.count(provider) == 0) {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        const auto& rootDir = state.providers.at(provider)->rootDir;
        GameSaveDiskLock diskLock(rootDir);
        if (FAILED(diskLock.Status())) return static_cast<std::uint64_t>(diskLock.Status());
        containerDir = rootDir / EncodeFsName(name);
        snapshotHr = BuildContainerSnapshot(containerDir, name, snap);
    }
    if (FAILED(snapshotHr)) {
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32) {
                Trace("GameSave::GetContainerInfo name=%s -> 0x%08lX", name,
                      static_cast<unsigned long>(snapshotHr));
            }
        }
        return static_cast<std::uint64_t>(snapshotHr);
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
        const auto& rootDir = state.providers.at(provider)->rootDir;
        GameSaveDiskLock diskLock(rootDir);
        if (FAILED(diskLock.Status())) return static_cast<std::uint64_t>(diskLock.Status());
        std::error_code ec;
        const std::string_view prefixView = prefix ? std::string_view(prefix) : std::string_view{};
        for (auto it = std::filesystem::directory_iterator(rootDir, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            const auto dirName = it->path().filename().wstring();
            if (IsInternalGameSaveEntry(dirName)) continue;
            if (!it->is_directory(ec)) {
                if (ec) break;
                continue;
            }
            const auto logicalName = DecodeFsName(dirName);
            if (!prefixView.empty() && logicalName.rfind(prefixView, 0) != 0) continue;
            ContainerDiskSnapshot snap;
            const HRESULT hr = BuildContainerSnapshot(it->path(), logicalName, snap);
            if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
            items.push_back(std::move(snap));
        }
        if (ec) return static_cast<std::uint64_t>(HRESULT_FROM_WIN32(ec.value()));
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
    const auto& rootDir = state.providers.at(provider)->rootDir;
    GameSaveDiskLock diskLock(rootDir);
    if (FAILED(diskLock.Status())) return static_cast<std::uint64_t>(diskLock.Status());
    const auto containerDir = rootDir / EncodeFsName(name);
    std::error_code ec;
    std::filesystem::create_directories(containerDir, ec);
    if (ec) return static_cast<std::uint64_t>(HRESULT_FROM_WIN32(ec.value()));
    auto obj = std::make_shared<GameSaveContainerHandleObj>();
    obj->rootDir = rootDir;
    obj->containerDir = containerDir;
    obj->containerName = name;
    const auto handle = state.AllocateHandle();
    state.containers.emplace(handle, std::move(obj));
    *outContainer = handle;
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
