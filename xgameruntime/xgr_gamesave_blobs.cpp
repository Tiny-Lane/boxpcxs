#include "xgr_gamesave_internal.h"

#include <algorithm>
#include <utility>

namespace xgr {

namespace {
// Reservations pin updates through native Begin, queue dispatch and
// cancellation. Closing a public update handle cannot destroy queued work.
struct UpdateReservation
{
    std::shared_ptr<GameSaveUpdateHandleObj> update;
    explicit UpdateReservation(std::shared_ptr<GameSaveUpdateHandleObj> value)
        : update(std::move(value)) {}
    ~UpdateReservation() {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        update->inFlight = false;
    }

    HRESULT Commit() const {
        const HRESULT hr = CommitUpdateToDisk(update.get());
        if (FAILED(hr)) return hr;
        // Only this reservation can access the pending inputs until it clears
        // inFlight. Free the blob storage before taking the handle-table mutex.
        update->pendingOps.clear();
        update->opOrder.clear();
        update->pendingBytes = 0;
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        update->submitted = true;
        return hr;
    }
};

HRESULT ReserveUpdate(void* handle, std::shared_ptr<UpdateReservation>& reservation) noexcept
{
    try {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = state.updates.find(handle);
        if (it == state.updates.end()) return E_INVALIDARG;
        if (it->second->submitted || it->second->inFlight) return kHrGameSaveHandleExpired;
        reservation = std::make_shared<UpdateReservation>(it->second);
        it->second->inFlight = true;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

std::shared_ptr<const GameSaveContainerHandleObj> FindContainer(void* handle)
{
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.containers.find(handle);
    return it != state.containers.end() ? it->second : nullptr;
}

HRESULT SubmitPendingBlobOp(void* handle, const char* name, const std::uint8_t* data,
                            std::size_t byteCount, bool isDelete) noexcept
{
    if (!ValidBlobName(name) || (byteCount && !data)) return E_INVALIDARG;
    if (byteCount > kGameSaveMaxBlobBytes) return kHrGameSaveUpdateTooBig;

    try {
        std::string key(name);
        GameSavePendingBlobOp op{isDelete, {}};
        auto& state = GetGameSaveState();
        std::unique_lock lock(state.mutex);

        GameSaveUpdateHandleObj* update = nullptr;
        decltype(GameSaveUpdateHandleObj::pendingOps)::iterator previous;
        std::size_t pendingBytes = 0;
        const auto validate = [&]() noexcept -> HRESULT {
            const auto it = state.updates.find(handle);
            if (it == state.updates.end()) return E_INVALIDARG;
            update = it->second.get();
            if (update->submitted || update->inFlight) return kHrGameSaveHandleExpired;
            previous = update->pendingOps.find(key);
            const auto previousBytes = previous == update->pendingOps.end() ? 0 : previous->second.data.size();
            pendingBytes = update->pendingBytes - previousBytes + byteCount;
            return pendingBytes <= static_cast<std::size_t>(kFakeGameSaveQuotaBytes)
                ? S_OK : kHrGameSaveUpdateTooBig;
        };

        HRESULT hr = validate();
        if (FAILED(hr)) return hr;
        if (byteCount) {
            // Copy caller-owned bytes without holding the handle table. Close,
            // commit, or another edit may change the result of validation.
            lock.unlock();
            op.data.assign(data, data + byteCount);
            lock.lock();
            hr = validate();
            if (FAILED(hr)) return hr;
        }
        if (previous == update->pendingOps.end()) {
            previous = update->pendingOps.try_emplace(key).first;
            try {
                update->opOrder.push_back(std::move(key));
            } catch (...) {
                update->pendingOps.erase(previous);
                throw;
            }
        }
        // The overwritten bytes leave with op after the table lock is released.
        std::swap(previous->second, op);
        update->pendingBytes = pendingBytes;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}
} // namespace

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
        const auto cont = FindContainer(container);
        if (!cont) return static_cast<std::uint64_t>(E_INVALIDARG);
        containerName = cont->containerName;
        GameSaveDiskLock diskLock(cont->rootDir);
        if (FAILED(diskLock.Status())) return static_cast<std::uint64_t>(diskLock.Status());
        std::filesystem::path committedDir;
        const HRESULT hr = ResolveCommittedContainer(cont->containerDir, committedDir);
        if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
        std::error_code ec;
        const std::string_view prefixView = prefix ? std::string_view(prefix) : std::string_view{};
        for (auto it = std::filesystem::directory_iterator(committedDir, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            const auto fname = it->path().filename().wstring();
            if (IsInternalGameSaveEntry(fname)) continue;
            if (!it->is_regular_file(ec)) {
                if (ec) break;
                continue;
            }
            const auto logicalName = DecodeFsName(fname);
            if (!prefixView.empty() && logicalName.rfind(prefixView, 0) != 0) continue;
            const auto bytes = it->file_size(ec);
            if (ec) break;
            if (bytes > kGameSaveMaxBlobBytes) return static_cast<std::uint64_t>(kHrGameSaveUpdateTooBig);
            items.push_back(BlobDiskEntry{logicalName, static_cast<std::uint32_t>(bytes)});
        }
        if (ec) return static_cast<std::uint64_t>(HRESULT_FROM_WIN32(ec.value()));
    }
    std::sort(items.begin(), items.end(), [](const BlobDiskEntry& a, const BlobDiskEntry& b) {
        return a.name < b.name;
    });
    if (TracingEnabled()) {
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
        const auto cont = FindContainer(container);
        if (!cont) {
            *countOfBlobs = 0;
            return static_cast<std::uint64_t>(E_INVALIDARG);
        }
        containerName = cont->containerName;
        hr = ReadBlobsFromContainerDir(cont->containerDir, blobNames, *countOfBlobs, blobs);
    }
    if (FAILED(hr)) {
        *countOfBlobs = 0;
        if (TracingEnabled()) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32) {
                Trace("GameSave::ReadBlobDataSync container=%s req=%u -> 0x%08lX",
                      containerName.c_str(), requestedCount, static_cast<unsigned long>(hr));
            }
        }
        return static_cast<std::uint64_t>(hr);
    }
    const HRESULT packHr = PackBlobsIntoCallerBuffer(blobs, blobsSize, blobData, countOfBlobs);
    if (TracingEnabled()) {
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
    if (!async || !blobNames || countOfBlobs == 0)
        return static_cast<std::uint64_t>(E_INVALIDARG);
    std::vector<std::string> names;
    names.reserve(countOfBlobs);
    for (std::uint32_t i = 0; i < countOfBlobs; ++i) {
        if (!ValidBlobName(blobNames[i])) return static_cast<std::uint64_t>(E_INVALIDARG);
        names.emplace_back(blobNames[i]);
    }
    auto cont = FindContainer(container);
    if (!cont) return static_cast<std::uint64_t>(E_INVALIDARG);
    return static_cast<std::uint64_t>(StartGameSaveAsync(GameSaveOperationKind::Read, async,
        [cont = std::move(cont), names = std::move(names)](GameSaveAsyncOperation& res) {
            std::vector<const char*> namePointers;
            namePointers.reserve(names.size());
            for (const auto& name : names) namePointers.push_back(name.c_str());
            return ReadBlobsFromContainerDir(cont->containerDir, namePointers.data(),
                static_cast<std::uint32_t>(namePointers.size()), res.blobs);
        }));
}

std::uint64_t WINAPI GameSaveReadBlobDataResult(StubObject*, XAsyncBlockLayout* async,
                                                std::size_t blobsSize, void* blobData,
                                                std::uint32_t* countOfBlobs)
{
    if (!countOfBlobs) return static_cast<std::uint64_t>(E_POINTER);
    *countOfBlobs = 0;
    if (!blobData) return static_cast<std::uint64_t>(E_POINTER);
    std::size_t used = 0;
    const HRESULT hr = GetGameSaveAsyncResult(GameSaveOperationKind::Read, async,
        blobsSize, blobData, &used);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    // The packed ABI places all headers first, then names/data. The first
    // name pointer is the end of the header array, so no private count bytes
    // need to be added to XAsyncGetResultSize's public buffer requirement.
    if (used < sizeof(GameSaveBlobLayout)) return static_cast<std::uint64_t>(E_UNEXPECTED);
    const auto* first = static_cast<const GameSaveBlobLayout*>(blobData);
    const auto begin = reinterpret_cast<std::uintptr_t>(blobData);
    const auto namesBegin = reinterpret_cast<std::uintptr_t>(first->info.name);
    if (namesBegin < begin || namesBegin - begin > used ||
        (namesBegin - begin) % sizeof(GameSaveBlobLayout) != 0)
        return static_cast<std::uint64_t>(E_UNEXPECTED);
    *countOfBlobs = static_cast<std::uint32_t>((namesBegin - begin) / sizeof(GameSaveBlobLayout));
    return S_OK;
}

std::uint64_t WINAPI GameSaveCreateUpdate(StubObject*, void* container, const char* displayName,
                                          void** outUpdate)
{
    if (!outUpdate) {
        return static_cast<std::uint64_t>(E_POINTER);
    }
    *outUpdate = nullptr;
    if (displayName && std::strlen(displayName) >= kGameSaveMaxDisplayName)
        return static_cast<std::uint64_t>(E_INVALIDARG);
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.containers.count(container) == 0) {
        return static_cast<std::uint64_t>(E_INVALIDARG);
    }
    const auto& cont = state.containers.at(container);
    auto upd = std::make_shared<GameSaveUpdateHandleObj>();
    upd->containerDir = cont->containerDir;
    upd->containerName = cont->containerName;
    if (displayName) {
        upd->hasDisplayName = true;
        upd->displayName = displayName;
    }
    const auto handle = state.AllocateHandle();
    state.updates.emplace(handle, std::move(upd));
    *outUpdate = handle;
    return S_OK;
}

std::uint64_t WINAPI GameSaveCloseUpdate(StubObject*, void* update)
{
    std::shared_ptr<GameSaveUpdateHandleObj> retired;
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.updates.find(update);
    if (it != state.updates.end()) {
        // Closing an idle update can release all pending blob memory.
        retired = std::move(it->second);
        state.updates.erase(it);
    }
    return S_OK;
}

std::uint64_t WINAPI GameSaveSubmitBlobWrite(StubObject*, void* update, const char* blobName,
                                             const std::uint8_t* data, std::size_t byteCount)
{
    return static_cast<std::uint64_t>(SubmitPendingBlobOp(update, blobName, data, byteCount, false));
}

std::uint64_t WINAPI GameSaveSubmitBlobDelete(StubObject*, void* update, const char* blobName)
{
    return static_cast<std::uint64_t>(SubmitPendingBlobOp(update, blobName, nullptr, 0, true));
}

std::uint64_t WINAPI GameSaveSubmitUpdate(StubObject*, void* update)
{
    std::shared_ptr<UpdateReservation> reservation;
    const HRESULT reserveHr = ReserveUpdate(update, reservation);
    if (FAILED(reserveHr)) return static_cast<std::uint64_t>(reserveHr);
    const auto& upd = *reservation->update;
    const std::size_t opCount = upd.opOrder.size();
    const HRESULT hr = reservation->Commit();
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 32) {
            Trace("GameSave::SubmitUpdate container=%s ops=%zu -> 0x%08lX",
                  upd.containerName.c_str(), opCount, static_cast<unsigned long>(hr));
        }
    }
    return static_cast<std::uint64_t>(hr);
}

std::uint64_t WINAPI GameSaveSubmitUpdateAsync(StubObject*, void* update, XAsyncBlockLayout* async)
{
    if (!async) return static_cast<std::uint64_t>(E_INVALIDARG);
    std::shared_ptr<UpdateReservation> reservation;
    const HRESULT hr = ReserveUpdate(update, reservation);
    if (FAILED(hr)) return static_cast<std::uint64_t>(hr);
    // Begin failure or cancellation destroys the reservation without I/O.
    // Accepted work owns the update even if the caller closes its handle.
    return static_cast<std::uint64_t>(StartGameSaveAsync(GameSaveOperationKind::Submit, async,
        [reservation = std::move(reservation)](GameSaveAsyncOperation&) {
            return reservation->Commit();
        }));
}

std::uint64_t WINAPI GameSaveSubmitUpdateResult(StubObject*, XAsyncBlockLayout* async)
{
    return static_cast<std::uint64_t>(GetGameSaveAsyncResult(GameSaveOperationKind::Submit, async));
}

} // namespace xgr
