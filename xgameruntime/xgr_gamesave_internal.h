#pragma once

#include "xgr_internal.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <utility>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace xgr {

// ---------------------------------------------------------------------------
// Disk-backed XGameSave (1BFFF3AF / BBFBDCC7): persists containers as
// subdirectories and blobs as files under PC_COMPAT_GAMESAVE_DIR or a sibling
// pc_compat_gamesave folder next to pc_compat_pls.
// ---------------------------------------------------------------------------

constexpr std::int64_t kFakeGameSaveQuotaBytes = 256LL * 1024 * 1024;
constexpr HRESULT kHrGameSaveInvalidContainerName = static_cast<HRESULT>(0x80830001u);
constexpr HRESULT kHrGameSaveBufferTooSmall = static_cast<HRESULT>(0x80830007u);
constexpr HRESULT kHrGameSaveBlobNotFound = static_cast<HRESULT>(0x80830008u);
constexpr HRESULT kHrGameSaveHandleExpired = static_cast<HRESULT>(0x8083000Du);
constexpr HRESULT kHrGameSaveUpdateTooBig = static_cast<HRESULT>(0x80830005u);
constexpr HRESULT kHrGameSaveQuotaExceeded = static_cast<HRESULT>(0x80830006u);
constexpr std::size_t kGameSaveMaxBlobBytes = 16ULL * 1024 * 1024;
constexpr std::size_t kGameSaveMaxBlobName = 65;
constexpr std::size_t kGameSaveMaxDisplayName = 128;
constexpr std::size_t kGameSaveMaxScid = 65;
constexpr wchar_t kGameSaveMetaFileName[] = L"__gs_container.meta";
constexpr char kGameSaveMetaMagic[4] = {'G', 'S', 'M', '1'};

struct GameSaveContainerInfoLayout
{
    const char* name;
    const char* displayName;
    std::uint32_t blobCount;
    std::uint32_t reserved;
    std::uint64_t totalSize;
    std::int64_t lastModifiedTime;
    bool needsSync;
};
static_assert(sizeof(GameSaveContainerInfoLayout) == 48);
static_assert(offsetof(GameSaveContainerInfoLayout, displayName) == 8);
static_assert(offsetof(GameSaveContainerInfoLayout, blobCount) == 16);
static_assert(offsetof(GameSaveContainerInfoLayout, totalSize) == 24);
static_assert(offsetof(GameSaveContainerInfoLayout, lastModifiedTime) == 32);
static_assert(offsetof(GameSaveContainerInfoLayout, needsSync) == 40);

struct GameSaveBlobInfoLayout
{
    const char* name;
    std::uint32_t size;
};
static_assert(sizeof(GameSaveBlobInfoLayout) == 16);

struct GameSaveBlobLayout
{
    GameSaveBlobInfoLayout info;
    std::uint8_t* data;
};
static_assert(sizeof(GameSaveBlobLayout) == 24);

using GameSaveContainerInfoCallback = bool(CALLBACK*)(const GameSaveContainerInfoLayout* container,
                                                      void* context);
using GameSaveBlobInfoCallback = bool(CALLBACK*)(const GameSaveBlobInfoLayout* blob, void* context);

struct GameSaveProviderHandleObj
{
    std::filesystem::path rootDir;
    std::string scid;
};

struct GameSaveContainerHandleObj
{
    std::filesystem::path rootDir;
    std::filesystem::path containerDir;
    std::string containerName;
};

struct GameSavePendingBlobOp
{
    bool isDelete{false};
    std::vector<std::uint8_t> data;
};

struct GameSaveUpdateHandleObj
{
    std::filesystem::path containerDir;
    std::string containerName;
    bool hasDisplayName{false};
    std::string displayName;
    std::vector<std::string> opOrder;
    std::unordered_map<std::string, GameSavePendingBlobOp> pendingOps;
    std::size_t pendingBytes{0};
    bool submitted{false};
    bool inFlight{false}; // Pins the immutable inputs while sync/async commit is in flight.
};

struct GameSaveBlobPayload
{
    std::string name;
    std::vector<std::uint8_t> data;
};

enum class GameSaveOperationKind : std::size_t { Initialize, Quota, Delete, Read, Submit };

const void* GameSaveOperationIdentity(GameSaveOperationKind kind) noexcept;
const char* GameSaveOperationName(GameSaveOperationKind kind) noexcept;

struct GameSaveAsyncOperation final : LocalAsyncOperation
{
    using Work = std::function<HRESULT(GameSaveAsyncOperation&)>;
    GameSaveOperationKind kind;
    Work work;
    void* handle{nullptr}; // Owns an unclaimed provider until native GetResult.
    std::int64_t remainingQuota{0};
    std::vector<GameSaveBlobPayload> blobs;

    GameSaveAsyncOperation(GameSaveOperationKind operationKind, Work operationWork)
        : kind(operationKind), work(std::move(operationWork)) {}
    ~GameSaveAsyncOperation() override;
    HRESULT Run(std::size_t& resultSize) override;
    HRESULT GetResult(void* buffer, std::size_t bufferSize) override;
};

template <typename Work>
HRESULT StartGameSaveAsync(GameSaveOperationKind kind, XAsyncBlockLayout* async, Work&& work) noexcept
{
    try {
        auto operation = std::make_unique<GameSaveAsyncOperation>(kind, std::forward<Work>(work));
        return StartLocalAsyncOperation(async, GameSaveOperationIdentity(kind),
            GameSaveOperationName(kind), std::move(operation));
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

struct GameSaveState
{
    std::mutex mutex;
    std::unordered_map<void*, std::shared_ptr<GameSaveProviderHandleObj>> providers;
    std::unordered_map<void*, std::shared_ptr<GameSaveContainerHandleObj>> containers;
    std::unordered_map<void*, std::shared_ptr<GameSaveUpdateHandleObj>> updates;
    std::atomic<std::uint64_t> tempSeq{1};
    // Opaque non-reused identity tokens; handles are never dereferenced.
    // Async work holds the object independently of the public handle.
    std::uintptr_t nextHandle{0x475300000000ULL};
    void* AllocateHandle() noexcept {
        nextHandle += 16;
        return reinterpret_cast<void*>(nextHandle);
    }
};

// Per-provider storage serialization across threads and processes. Never
// acquire this lock while holding the in-process handle-table mutex.
class GameSaveDiskLock
{
    HANDLE file_{INVALID_HANDLE_VALUE};
    HRESULT hr_{E_FAIL};
public:
    explicit GameSaveDiskLock(const std::filesystem::path& providerRoot);
    ~GameSaveDiskLock();
    GameSaveDiskLock(const GameSaveDiskLock&) = delete;
    GameSaveDiskLock& operator=(const GameSaveDiskLock&) = delete;
    HRESULT Status() const noexcept { return hr_; }
};

struct ContainerDiskSnapshot
{
    std::string name;
    std::string displayName;
    std::uint32_t blobCount{0};
    std::uint64_t totalSize{0};
    std::int64_t lastModifiedTime{0};
};

struct BlobDiskEntry
{
    std::string name;
    std::uint32_t size{0};
};

// Storage and encoding helpers (xgr_gamesave_storage.cpp).
GameSaveState& GetGameSaveState() noexcept;
std::string WideToUtf8(std::wstring_view wide);
std::wstring EncodeFsName(std::string_view name);
std::string DecodeFsName(std::wstring_view wideName);
bool IsInternalGameSaveEntry(std::wstring_view fileName) noexcept;
// Resolve the one published generation; never fall back after a corrupt manifest.
HRESULT ResolveCommittedContainer(const std::filesystem::path& containerDir,
                                  std::filesystem::path& committedDir);
HRESULT BuildContainerSnapshot(const std::filesystem::path& containerDir,
                            std::string_view containerName, ContainerDiskSnapshot& out);
bool ValidContainerName(const char* name) noexcept;
HRESULT ComputeRemainingQuotaForProvider(const std::filesystem::path& rootDir,
                                        std::int64_t& remaining);
bool ValidBlobName(const char* name) noexcept;
void CloseGameSaveProviderHandle(void* provider) noexcept;
HRESULT GetGameSaveAsyncResult(GameSaveOperationKind kind, XAsyncBlockLayout* async,
                               std::size_t bufferSize = 0, void* buffer = nullptr,
                               std::size_t* bufferUsed = nullptr) noexcept;
std::size_t ComputePackedBlobsSize(const std::vector<GameSaveBlobPayload>& blobs) noexcept;
HRESULT PackBlobsIntoCallerBuffer(const std::vector<GameSaveBlobPayload>& blobs,
                                  std::size_t blobsSize, void* blobData,
                                  std::uint32_t* countOfBlobs) noexcept;
HRESULT ReadBlobsFromContainerDir(const std::filesystem::path& containerDir,
                                  const char** blobNames, std::uint32_t countOfBlobs,
                                  std::vector<GameSaveBlobPayload>& outBlobs);
HRESULT CommitUpdateToDisk(const GameSaveUpdateHandleObj* upd);
HRESULT CreateProviderHandle(std::uint64_t userId, const char* scid, std::filesystem::path& outRoot,
                             void** outProvider);
HRESULT ResolveGameSaveUserId(void* user, std::uint64_t& userId) noexcept;
HRESULT DeleteContainerOnDisk(const std::filesystem::path& rootDir, const char* name);
HRESULT ResolveProviderRoot(void* provider, std::filesystem::path& rootDir);

// Blob and update COM vtable methods (xgr_gamesave_blobs.cpp).
std::uint64_t WINAPI GameSaveEnumerateBlobInfoByName(StubObject*, void* container,
                                                     const char* prefix, void* context,
                                                     GameSaveBlobInfoCallback callback);
std::uint64_t WINAPI GameSaveEnumerateBlobInfo(StubObject* self, void* container, void* context,
                                               GameSaveBlobInfoCallback callback);
std::uint64_t WINAPI GameSaveReadBlobDataSync(StubObject*, void* container, const char** blobNames,
                                              std::uint32_t* countOfBlobs, std::size_t blobsSize,
                                              void* blobData);
std::uint64_t WINAPI GameSaveReadBlobDataAsync(StubObject*, void* container, const char** blobNames,
                                               std::uint32_t countOfBlobs,
                                               XAsyncBlockLayout* async);
std::uint64_t WINAPI GameSaveReadBlobDataResult(StubObject*, XAsyncBlockLayout* async,
                                                std::size_t blobsSize, void* blobData,
                                                std::uint32_t* countOfBlobs);
std::uint64_t WINAPI GameSaveCreateUpdate(StubObject*, void* container, const char* displayName,
                                          void** outUpdate);
std::uint64_t WINAPI GameSaveCloseUpdate(StubObject*, void* update);
std::uint64_t WINAPI GameSaveSubmitBlobWrite(StubObject*, void* update, const char* blobName,
                                             const std::uint8_t* data, std::size_t byteCount);
std::uint64_t WINAPI GameSaveSubmitBlobDelete(StubObject*, void* update, const char* blobName);
std::uint64_t WINAPI GameSaveSubmitUpdate(StubObject*, void* update);
std::uint64_t WINAPI GameSaveSubmitUpdateAsync(StubObject*, void* update,
                                               XAsyncBlockLayout* async);
std::uint64_t WINAPI GameSaveSubmitUpdateResult(StubObject*, XAsyncBlockLayout* async);

} // namespace xgr
