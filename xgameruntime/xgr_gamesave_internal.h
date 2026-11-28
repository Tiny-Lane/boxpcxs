#pragma once

#include "xgr_internal.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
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
constexpr HRESULT kHrGameSaveHandleExpired = static_cast<HRESULT>(0x8083000Au);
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
    std::uint32_t magic{0x47535052u}; // 'GSPR'
    std::filesystem::path rootDir;
    std::string scid;
};

struct GameSaveContainerHandleObj
{
    std::uint32_t magic{0x4753434Eu}; // 'GSCN'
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
    std::uint32_t magic{0x47535550u}; // 'GSUP'
    std::filesystem::path containerDir;
    std::string containerName;
    bool hasDisplayName{false};
    std::string displayName;
    std::vector<std::string> opOrder;
    std::unordered_map<std::string, GameSavePendingBlobOp> pendingOps;
    bool submitted{false};
};

struct GameSaveBlobPayload
{
    std::string name;
    std::vector<std::uint8_t> data;
};

struct GameSaveAsyncResult
{
    HRESULT hr{S_OK};
    void* handle{nullptr};
    std::int64_t remainingQuota{0};
    std::vector<GameSaveBlobPayload> blobs;
};

struct GameSaveState
{
    std::mutex mutex;
    std::unordered_set<void*> providers;
    std::unordered_set<void*> containers;
    std::unordered_set<void*> updates;
    std::unordered_map<const void*, GameSaveAsyncResult> asyncResults;
    std::atomic<std::uint64_t> tempSeq{1};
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
bool BuildContainerSnapshot(const std::filesystem::path& containerDir,
                            std::string_view containerName, ContainerDiskSnapshot& out);
bool ValidContainerName(const char* name) noexcept;
std::int64_t ComputeRemainingQuotaForProvider(const std::filesystem::path& rootDir);
void StoreAsyncResult(const void* async, GameSaveAsyncResult&& res);
bool TakeAsyncResult(const void* async, GameSaveAsyncResult& out);
std::size_t ComputePackedBlobsSize(const std::vector<GameSaveBlobPayload>& blobs) noexcept;
HRESULT PackBlobsIntoCallerBuffer(const std::vector<GameSaveBlobPayload>& blobs,
                                  std::size_t blobsSize, void* blobData,
                                  std::uint32_t* countOfBlobs) noexcept;
HRESULT ReadBlobsFromContainerDir(const std::filesystem::path& containerDir,
                                  const char** blobNames, std::uint32_t countOfBlobs,
                                  std::vector<GameSaveBlobPayload>& outBlobs);
HRESULT CommitUpdateToDisk(GameSaveUpdateHandleObj* upd);
void* CreateProviderHandle(const char* scid, std::filesystem::path& outRoot);
HRESULT DeleteContainerOnDisk(void* provider, const char* name);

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
