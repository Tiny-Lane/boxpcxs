#include "xgr_gamesave_internal.h"

#include <algorithm>
#include <utility>

namespace xgr {

std::uint64_t WINAPI GameSaveEnumerateBlobInfoByName(StubObject*, void* container,
                                                     const char* prefix, void* context,
                                                     GameSaveBlobInfoCallback callback)
{
    if (!callback) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    std::vector<BlobDiskEntry> items;
    std::string containerName;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.containers.count(container) == 0) {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        const auto* cont = static_cast<const GameSaveContainerHandleObj*>(container);
        containerName = cont->containerName;
        const std::filesystem::path& containerDir = cont->containerDir;
        std::error_code ec;
        if (std::filesystem::is_directory(containerDir, ec)) {
            const std::string_view prefixView = prefix ? std::string_view(prefix)
                                                       : std::string_view{};
            for (const auto& entry : std::filesystem::directory_iterator(containerDir, ec)) {
                if (ec || !entry.is_regular_file(ec)) {
                    continue;
                }
                const std::wstring fname = entry.path().filename().wstring();
                if (IsInternalGameSaveEntry(fname)) {
                    continue;
                }
                const std::string logicalName = DecodeFsName(fname);
                if (!prefixView.empty() && logicalName.rfind(prefixView, 0) != 0) {
                    continue;
                }
                const std::uint64_t sz = entry.file_size(ec);
                if (ec) {
                    continue;
                }
                items.push_back(BlobDiskEntry{logicalName, static_cast<std::uint32_t>(sz)});
            }
        }
    }
    std::sort(items.begin(), items.end(), [](const BlobDiskEntry& a, const BlobDiskEntry& b) {
        return a.name < b.name;
    });
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::EnumerateBlobInfo container=%s prefix=%s count=%zu -> S_OK",
                  containerName.c_str(), prefix ? prefix : "(all)", items.size());
        }
    }
    for (const auto& item : items) {
        GameSaveBlobInfoLayout info{};
        info.name = item.name.c_str();
        info.size = item.size;
        if (!callback(&info, context)) {
            break;
        }
    }
    return S_OK;
}

std::uint64_t WINAPI GameSaveEnumerateBlobInfo(StubObject* self, void* container, void* context,
                                               GameSaveBlobInfoCallback callback)
{
    return GameSaveEnumerateBlobInfoByName(self, container, nullptr, context, callback);
}

std::uint64_t WINAPI GameSaveReadBlobDataSync(StubObject*, void* container, const char** blobNames,
                                              std::uint32_t* countOfBlobs, std::size_t blobsSize,
                                              void* blobData)
{
    if (!countOfBlobs || !blobNames || *countOfBlobs == 0) {
        if (countOfBlobs) {
            *countOfBlobs = 0;
        }
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    const std::uint32_t requestedCount = *countOfBlobs;
    std::vector<GameSaveBlobPayload> blobs;
    std::string containerName;
    HRESULT hr = S_OK;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.containers.count(container) == 0) {
            *countOfBlobs = 0;
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        const auto* cont = static_cast<const GameSaveContainerHandleObj*>(container);
        containerName = cont->containerName;
        const std::filesystem::path& containerDir = cont->containerDir;
        hr = ReadBlobsFromContainerDir(containerDir, blobNames, *countOfBlobs, blobs);
    }
    if (FAILED(hr)) {
        *countOfBlobs = 0;
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32) {
                Trace("GameSave::ReadBlobDataSync container=%s req=%u -> 0x%08lX",
                      containerName.c_str(), requestedCount, static_cast<unsigned long>(hr));
            }
        }
        return static_cast<std::uint64_t>(hr);
    }
    const HRESULT packHr = PackBlobsIntoCallerBuffer(blobs, blobsSize, blobData, countOfBlobs);
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::ReadBlobDataSync container=%s req=%u buf=%zu out=%u -> 0x%08lX",
                  containerName.c_str(), requestedCount, blobsSize, *countOfBlobs,
                  static_cast<unsigned long>(packHr));
        }
    }
    return static_cast<std::uint64_t>(packHr);
}

std::uint64_t WINAPI GameSaveReadBlobDataAsync(StubObject*, void* container, const char** blobNames,
                                               std::uint32_t countOfBlobs, XAsyncBlockLayout* async)
{
    if (!async || !blobNames || countOfBlobs == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    for (std::uint32_t i = 0; i < countOfBlobs; ++i) {
        if (!blobNames[i] || blobNames[i][0] == '\0') {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
    }
    GameSaveAsyncResult res;
    std::string containerName;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.containers.count(container) == 0) {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        const auto* cont = static_cast<const GameSaveContainerHandleObj*>(container);
        containerName = cont->containerName;
        const std::filesystem::path& containerDir = cont->containerDir;
        res.hr = ReadBlobsFromContainerDir(containerDir, blobNames, countOfBlobs, res.blobs);
    }
    const HRESULT readHr = res.hr;
    const std::size_t resultSize = SUCCEEDED(readHr) ? ComputePackedBlobsSize(res.blobs) : 0;
    StoreAsyncResult(async, std::move(res));
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::ReadBlobDataAsync container=%s req=%u hr=0x%08lX bytes=%zu async=%p",
                  containerName.c_str(), countOfBlobs, static_cast<unsigned long>(readHr),
                  resultSize, static_cast<void*>(async));
        }
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async, readHr, resultSize));
}

std::uint64_t WINAPI GameSaveReadBlobDataResult(StubObject*, XAsyncBlockLayout* async,
                                                std::size_t blobsSize, void* blobData,
                                                std::uint32_t* countOfBlobs)
{
    if (!async) {
        if (countOfBlobs) {
            *countOfBlobs = 0;
        }
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    if (!countOfBlobs) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *countOfBlobs = 0;
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.asyncResults.find(async);
    if (it == state.asyncResults.end()) {
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32) {
                Trace("GameSave::ReadBlobDataResult async=%p -> missing result (0x%08lX)",
                      static_cast<void*>(async),
                      static_cast<unsigned long>(kHrGameSaveBlobNotFound));
            }
        }
        return static_cast<std::uint64_t>(kHrGameSaveBlobNotFound);
    }
    if (FAILED(it->second.hr)) {
        const HRESULT hr = it->second.hr;
        state.asyncResults.erase(it);
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32) {
                Trace("GameSave::ReadBlobDataResult async=%p -> failed 0x%08lX",
                      static_cast<void*>(async), static_cast<unsigned long>(hr));
            }
        }
        return static_cast<std::uint64_t>(hr);
    }
    const HRESULT packHr =
        PackBlobsIntoCallerBuffer(it->second.blobs, blobsSize, blobData, countOfBlobs);
    if (packHr != kHrGameSaveBufferTooSmall) {
        state.asyncResults.erase(it);
    }
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::ReadBlobDataResult async=%p buf=%zu out=%u -> 0x%08lX",
                  static_cast<void*>(async), blobsSize, *countOfBlobs,
                  static_cast<unsigned long>(packHr));
        }
    }
    return static_cast<std::uint64_t>(packHr);
}

std::uint64_t WINAPI GameSaveCreateUpdate(StubObject*, void* container, const char* displayName,
                                          void** outUpdate)
{
    if (!outUpdate) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outUpdate = nullptr;
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.containers.count(container) == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    const auto* cont = static_cast<const GameSaveContainerHandleObj*>(container);
    auto* upd = new GameSaveUpdateHandleObj();
    upd->containerDir = cont->containerDir;
    upd->containerName = cont->containerName;
    if (displayName) {
        upd->hasDisplayName = true;
        upd->displayName = displayName;
    }
    state.updates.insert(upd);
    *outUpdate = upd;
    return S_OK;
}

std::uint64_t WINAPI GameSaveCloseUpdate(StubObject*, void* update)
{
    if (!update) {
        return S_OK;
    }
    GameSaveUpdateHandleObj* victim = nullptr;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.updates.erase(update) != 0) {
            victim = static_cast<GameSaveUpdateHandleObj*>(update);
        }
    }
    delete victim;
    return S_OK;
}

std::uint64_t WINAPI GameSaveSubmitBlobWrite(StubObject*, void* update, const char* blobName,
                                             const std::uint8_t* data, std::size_t byteCount)
{
    if (!blobName || blobName[0] == '\0' || (byteCount > 0 && !data)) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.updates.count(update) == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    auto* upd = static_cast<GameSaveUpdateHandleObj*>(update);
    if (upd->submitted) {
        return static_cast<std::uint64_t>(kHrGameSaveHandleExpired);
    }
    const std::string key(blobName);
    if (upd->pendingOps.find(key) == upd->pendingOps.end()) {
        upd->opOrder.push_back(key);
    }
    GameSavePendingBlobOp op;
    op.isDelete = false;
    if (byteCount > 0) {
        op.data.assign(data, data + byteCount);
    }
    upd->pendingOps.insert_or_assign(key, std::move(op));
    return S_OK;
}

std::uint64_t WINAPI GameSaveSubmitBlobDelete(StubObject*, void* update, const char* blobName)
{
    if (!blobName || blobName[0] == '\0') {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.updates.count(update) == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    auto* upd = static_cast<GameSaveUpdateHandleObj*>(update);
    if (upd->submitted) {
        return static_cast<std::uint64_t>(kHrGameSaveHandleExpired);
    }
    const std::string key(blobName);
    if (upd->pendingOps.find(key) == upd->pendingOps.end()) {
        upd->opOrder.push_back(key);
    }
    GameSavePendingBlobOp op;
    op.isDelete = true;
    upd->pendingOps.insert_or_assign(key, std::move(op));
    return S_OK;
}

std::uint64_t WINAPI GameSaveSubmitUpdate(StubObject*, void* update)
{
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.updates.count(update) == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    auto* upd = static_cast<GameSaveUpdateHandleObj*>(update);
    const std::string containerName = upd->containerName;
    const std::size_t opCount = upd->opOrder.size();
    const HRESULT hr = CommitUpdateToDisk(upd);
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::SubmitUpdate container=%s ops=%zu -> 0x%08lX",
                  containerName.c_str(), opCount, static_cast<unsigned long>(hr));
        }
    }
    return static_cast<std::uint64_t>(hr);
}

std::uint64_t WINAPI GameSaveSubmitUpdateAsync(StubObject*, void* update, XAsyncBlockLayout* async)
{
    if (!async) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    HRESULT commitHr = S_OK;
    std::string containerName;
    std::size_t opCount = 0;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.updates.count(update) == 0) {
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        auto* upd = static_cast<GameSaveUpdateHandleObj*>(update);
        containerName = upd->containerName;
        opCount = upd->opOrder.size();
        commitHr = CommitUpdateToDisk(upd);
    }
    GameSaveAsyncResult res;
    res.hr = commitHr;
    StoreAsyncResult(async, std::move(res));
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::SubmitUpdateAsync container=%s ops=%zu async=%p -> 0x%08lX",
                  containerName.c_str(), opCount, static_cast<void*>(async),
                  static_cast<unsigned long>(commitHr));
        }
    }
    return static_cast<std::uint64_t>(ScheduleAsyncCompletion(async, commitHr, 0));
}

std::uint64_t WINAPI GameSaveSubmitUpdateResult(StubObject*, XAsyncBlockLayout* async)
{
    GameSaveAsyncResult res;
    if (async && TakeAsyncResult(async, res)) {
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32) {
                Trace("GameSave::SubmitUpdateResult async=%p -> 0x%08lX",
                      static_cast<void*>(async), static_cast<unsigned long>(res.hr));
            }
        }
        return static_cast<std::uint64_t>(res.hr);
    }
    return static_cast<std::uint64_t>(E_INVALIDARG);
}

} // namespace xgr
