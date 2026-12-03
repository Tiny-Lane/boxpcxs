#include "xgr_gamesave_internal.h"

#include <algorithm>
#include <cstdio>
#include <wrl/client.h>
#include <cstring>
#include <utility>
#include <memory>
#include <limits>

namespace xgr {

namespace {

std::wstring Utf8ToWide(std::string_view utf8)
{
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                           nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(),
                        needed);
    return out;
}

bool IsWindowsReservedStem(std::string_view stem)
{
    std::string upper;
    upper.reserve(stem.size());
    for (char ch : stem) {
        const unsigned char u = static_cast<unsigned char>(ch);
        upper.push_back((u >= 'a' && u <= 'z') ? static_cast<char>(u - ('a' - 'A')) : ch);
    }
    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL") {
        return true;
    }
    if (upper.size() == 4 &&
        (upper.rfind("COM", 0) == 0 || upper.rfind("LPT", 0) == 0) &&
        upper[3] >= '1' && upper[3] <= '9') {
        return true;
    }
    return false;
}

void AppendHexByte(std::string& out, unsigned char byte)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    out.push_back('%');
    out.push_back(kHex[(byte >> 4) & 0xFu]);
    out.push_back(kHex[byte & 0xFu]);
}

int HexNibble(char ch) noexcept
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    return -1;
}

std::filesystem::path ResolveGameSaveRootDir()
{
    const DWORD needed = GetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR", nullptr, 0);
    if (needed > 1) {
        std::wstring buf(static_cast<std::size_t>(needed), L'\0');
        const DWORD got = GetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_DIR", buf.data(), needed);
        if (got > 0 && got < needed) {
            buf.resize(static_cast<std::size_t>(got));
            return std::filesystem::path(buf);
        }
    }
    wchar_t tmp[MAX_PATH]{};
    const DWORD len = GetTempPathW(static_cast<DWORD>(sizeof(tmp) / sizeof(tmp[0])), tmp);
    if (len > 0 && len < (sizeof(tmp) / sizeof(tmp[0])) - 24) {
        return std::filesystem::path(tmp) / L"pc_compat_gamesave";
    }
    return std::filesystem::path(L"C:\\Temp\\pc_compat_gamesave");
}

std::int64_t FileTimeToUnixSeconds(FILETIME ft) noexcept
{
    const std::uint64_t ticks =
        (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr std::uint64_t kEpochDiff = 116444736000000000ULL;
    if (ticks <= kEpochDiff) {
        return 0;
    }
    return static_cast<std::int64_t>((ticks - kEpochDiff) / 10000000ULL);
}

std::int64_t NowUnixSeconds() noexcept
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return FileTimeToUnixSeconds(ft);
}

std::int64_t QueryPathModifiedUnix(const std::filesystem::path& path) noexcept
{
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return 0;
    }
    return FileTimeToUnixSeconds(fad.ftLastWriteTime);
}

#ifdef XGR_GAMESAVE_STORAGE_TEST
// Compile-time-only fault seam. Production DLL has no injection switch.
enum class StorageTestPoint { Write, Flush, Rename, Delete, Published };
using StorageTestHook = DWORD(*)(StorageTestPoint, const std::filesystem::path&);
StorageTestHook storageTestHook = nullptr;
DWORD StorageTestFault(StorageTestPoint point, const std::filesystem::path& path)
{
    return storageTestHook ? storageTestHook(point, path) : ERROR_SUCCESS;
}
#endif

// Preserve the first failing Win32 error across cleanup. The manifest rename
// uses the same durable single-file primitive as the staged blob writes.
HRESULT WriteFileAtomically(const std::filesystem::path& targetPath, const void* data,
                            std::size_t byteCount)
{
    auto& state = GetGameSaveState();
    const auto seq = state.tempSeq.fetch_add(1, std::memory_order_relaxed);
    const auto tmpPath = targetPath.parent_path() /
        (L"__gs_tmp_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
         std::to_wstring(seq) + L".tmp");
    HANDLE file = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());

    HRESULT hr = S_OK;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::size_t offset = 0;
    while (offset < byteCount) {
        const DWORD chunk = static_cast<DWORD>((std::min)(byteCount - offset, std::size_t{0x40000000}));
        DWORD written = 0;
#ifdef XGR_GAMESAVE_STORAGE_TEST
        const DWORD writeFault = StorageTestFault(StorageTestPoint::Write, targetPath);
        if (writeFault != ERROR_SUCCESS && writeFault != ERROR_MORE_DATA) {
            hr = HRESULT_FROM_WIN32(writeFault);
            break;
        }
        // ERROR_MORE_DATA requests a successful short write.
        const DWORD writeSize = writeFault == ERROR_MORE_DATA ? chunk - 1 : chunk;
#else
        const DWORD writeSize = chunk;
#endif
        if (!WriteFile(file, bytes + offset, writeSize, &written, nullptr)) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
        if (written != chunk) {
            hr = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
            break;
        }
        offset += written;
    }
#ifdef XGR_GAMESAVE_STORAGE_TEST
    if (SUCCEEDED(hr)) hr = HRESULT_FROM_WIN32(StorageTestFault(StorageTestPoint::Flush, targetPath));
#endif
    if (SUCCEEDED(hr) && !FlushFileBuffers(file)) hr = HRESULT_FROM_WIN32(GetLastError());
    if (!CloseHandle(file) && SUCCEEDED(hr)) hr = HRESULT_FROM_WIN32(GetLastError());
#ifdef XGR_GAMESAVE_STORAGE_TEST
    if (SUCCEEDED(hr)) hr = HRESULT_FROM_WIN32(StorageTestFault(StorageTestPoint::Rename, targetPath));
#endif
    if (SUCCEEDED(hr) && !MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (FAILED(hr)) DeleteFileW(tmpPath.c_str());
#ifdef XGR_GAMESAVE_STORAGE_TEST
    else (void)StorageTestFault(StorageTestPoint::Published, targetPath);
#endif
    return hr;
}

HRESULT ReadWholeFile(const std::filesystem::path& filePath, std::vector<std::uint8_t>& outData)
{
    HANDLE file = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());

    LARGE_INTEGER fileSize{};
    HRESULT hr = S_OK;
    if (!GetFileSizeEx(file, &fileSize)) hr = HRESULT_FROM_WIN32(GetLastError());
    else if (fileSize.QuadPart < 0 || fileSize.QuadPart > 0x40000000LL)
        hr = HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    if (SUCCEEDED(hr)) {
        try {
            outData.resize(static_cast<std::size_t>(fileSize.QuadPart));
        } catch (const std::bad_alloc&) {
            hr = E_OUTOFMEMORY;
        }
    }
    std::size_t offset = 0;
    while (SUCCEEDED(hr) && offset < outData.size()) {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(outData.size() - offset);
        if (!ReadFile(file, outData.data() + offset, want, &got, nullptr))
            hr = HRESULT_FROM_WIN32(GetLastError());
        else if (got == 0) hr = HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        else offset += got;
    }
    if (!CloseHandle(file) && SUCCEEDED(hr)) hr = HRESULT_FROM_WIN32(GetLastError());
    if (FAILED(hr)) outData.clear();
    return hr;
}

bool IsMissing(HRESULT hr) noexcept
{
    return hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
           hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
}

constexpr wchar_t kCurrentGeneration[] = L"__gs_current";
constexpr wchar_t kGenerationPrefix[] = L"__gs_gen_";

HRESULT FsError(const std::error_code& ec) noexcept
{
    return ec ? HRESULT_FROM_WIN32(static_cast<DWORD>(ec.value())) : S_OK;
}

std::wstring NewInternalName(const wchar_t* prefix)
{
    return std::wstring(prefix) + std::to_wstring(GetCurrentProcessId()) + L"_" +
           std::to_wstring(GetGameSaveState().tempSeq.fetch_add(1, std::memory_order_relaxed));
}

HRESULT ReadContainerMeta(const std::filesystem::path& containerDir, std::string& displayName,
                          std::int64_t& lastModifiedTime)
{
    std::vector<std::uint8_t> raw;
    const HRESULT hr = ReadWholeFile(containerDir / kGameSaveMetaFileName, raw);
    if (FAILED(hr)) return hr;
    if (raw.size() < 16 || std::memcmp(raw.data(), kGameSaveMetaMagic, 4) != 0)
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    std::int64_t ts = 0;
    std::uint32_t len = 0;
    std::memcpy(&ts, raw.data() + 4, sizeof(ts));
    std::memcpy(&len, raw.data() + 12, sizeof(len));
    if (raw.size() != 16 + static_cast<std::size_t>(len))
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    displayName.assign(reinterpret_cast<const char*>(raw.data() + 16), len);
    lastModifiedTime = ts;
    return S_OK;
}

HRESULT WriteContainerMeta(const std::filesystem::path& containerDir, std::string_view displayName,
                        std::int64_t lastModifiedTime)
{
    const std::uint32_t len = static_cast<std::uint32_t>(displayName.size());
    std::vector<std::uint8_t> raw(16 + len);
    std::memcpy(raw.data(), kGameSaveMetaMagic, 4);
    std::memcpy(raw.data() + 4, &lastModifiedTime, sizeof(lastModifiedTime));
    std::memcpy(raw.data() + 12, &len, sizeof(len));
    if (len > 0) {
        std::memcpy(raw.data() + 16, displayName.data(), len);
    }
    return WriteFileAtomically(containerDir / kGameSaveMetaFileName, raw.data(), raw.size());
}

// Only published bytes count towards provider quota. Ignore abandoned staging
// directories and internal metadata, but never silently ignore I/O failures.
HRESULT ComputeContainerSize(const std::filesystem::path& committedDir, std::uint64_t& total)
{
    total = 0;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(committedDir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (IsInternalGameSaveEntry(it->path().filename().wstring())) continue;
        if (!it->is_regular_file(ec)) {
            if (ec) break;
            continue;
        }
        const auto bytes = it->file_size(ec);
        if (ec) break;
        if (bytes > (std::numeric_limits<std::uint64_t>::max)() - total)
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        total += bytes;
    }
    return FsError(ec);
}

HRESULT ComputeDirectorySize(const std::filesystem::path& rootDir, std::uint64_t& total)
{
    total = 0;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(rootDir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (IsInternalGameSaveEntry(it->path().filename().wstring())) continue;
        if (!it->is_directory(ec)) {
            if (ec) break;
            continue;
        }
        std::filesystem::path committedDir;
        HRESULT hr = ResolveCommittedContainer(it->path(), committedDir);
        if (FAILED(hr)) return hr;
        std::uint64_t bytes = 0;
        hr = ComputeContainerSize(committedDir, bytes);
        if (FAILED(hr)) return hr;
        if (bytes > (std::numeric_limits<std::uint64_t>::max)() - total)
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        total += bytes;
    }
    return FsError(ec);
}

// Discard only unreachable generations. A failed cleanup never rolls back a
// published transaction. The next provider open/commit can retry cleanup.
void ReclaimGenerations(const std::filesystem::path& logicalDir,
                        const std::filesystem::path& committedDir)
{
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(logicalDir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (it->path() == committedDir) continue;
        const bool orphan = name.rfind(kGenerationPrefix, 0) == 0 ||
                            name.rfind(L"__gs_tmp_", 0) == 0;
        // Legacy flat files are no longer reachable once a manifest exists.
        const bool legacy = committedDir != logicalDir &&
            (name == kGameSaveMetaFileName || !IsInternalGameSaveEntry(name)) &&
            it->is_regular_file(ec);
        if (ec) break;
        if (orphan || legacy) {
            std::error_code ignored;
            std::filesystem::remove_all(it->path(), ignored);
        }
    }
}

} // namespace

GameSaveDiskLock::GameSaveDiskLock(const std::filesystem::path& providerRoot)
{
    file_ = CreateFileW((providerRoot / L"__gs_lock").c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) {
        hr_ = HRESULT_FROM_WIN32(GetLastError());
        return;
    }
    OVERLAPPED offset{};
    if (!LockFileEx(file_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &offset)) {
        hr_ = HRESULT_FROM_WIN32(GetLastError());
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
        return;
    }
    hr_ = S_OK;
}

GameSaveDiskLock::~GameSaveDiskLock()
{
    if (file_ == INVALID_HANDLE_VALUE) return;
    OVERLAPPED offset{};
    UnlockFileEx(file_, 0, 1, 0, &offset);
    CloseHandle(file_);
}

GameSaveState& GetGameSaveState() noexcept
{
    static auto* s_state = new GameSaveState();
    return *s_state;
}

bool IsGameSaveHandle(const void* candidate) noexcept
{
    if (!candidate) return false;
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    void* key = const_cast<void*>(candidate);
    return state.providers.count(key) != 0 || state.containers.count(key) != 0 ||
           state.updates.count(key) != 0;
}

std::string WideToUtf8(std::wstring_view wide)
{
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed,
                        nullptr, nullptr);
    return out;
}

std::wstring EncodeFsName(std::string_view name)
{
    std::string encoded;
    encoded.reserve(name.size() + 8);
    for (unsigned char ch : name) {
        const bool safe = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                          (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
        if (safe) {
            encoded.push_back(static_cast<char>(ch));
        } else {
            AppendHexByte(encoded, ch);
        }
    }
    if (encoded.empty()) {
        encoded = "%00";
    }
    if (encoded == "." || encoded == "..") {
        encoded.replace(0, 1, "%2E");
    } else {
        if (encoded.back() == '.') {
            encoded.pop_back();
            AppendHexByte(encoded, '.');
        }
        if (encoded.size() >= 5 && encoded[0] == '_' && encoded[1] == '_' &&
            (encoded[2] == 'g' || encoded[2] == 'G') &&
            (encoded[3] == 's' || encoded[3] == 'S') && encoded[4] == '_') {
            encoded.replace(0, 1, "%5F");
        } else {
            const std::size_t dot = encoded.find('.');
            const std::string_view stem(encoded.data(),
                                        dot == std::string::npos ? encoded.size() : dot);
            if (IsWindowsReservedStem(stem)) {
                const unsigned char first = static_cast<unsigned char>(encoded[0]);
                std::string prefix;
                AppendHexByte(prefix, first);
                encoded.replace(0, 1, prefix);
            }
        }
    }
    return Utf8ToWide(encoded);
}

std::string DecodeFsName(std::wstring_view wideName)
{
    const std::string encoded = WideToUtf8(wideName);
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '%' && i + 2 < encoded.size()) {
            const int hi = HexNibble(encoded[i + 1]);
            const int lo = HexNibble(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(encoded[i]);
    }
    return out;
}

bool IsInternalGameSaveEntry(std::wstring_view fileName) noexcept
{
    return fileName.size() >= 5 && fileName[0] == L'_' && fileName[1] == L'_' &&
           (fileName[2] == L'g' || fileName[2] == L'G') &&
           (fileName[3] == L's' || fileName[3] == L'S') && fileName[4] == L'_';
}

HRESULT ResolveCommittedContainer(const std::filesystem::path& containerDir,
                                  std::filesystem::path& committedDir)
{
    committedDir.clear();
    std::vector<std::uint8_t> raw;
    const HRESULT hr = ReadWholeFile(containerDir / kCurrentGeneration, raw);
    if (IsMissing(hr)) {
        std::error_code ec;
        if (!std::filesystem::is_directory(containerDir, ec))
            return ec ? FsError(ec) : HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
        committedDir = containerDir; // Original flat-container layout.
        return S_OK;
    }
    if (FAILED(hr)) return hr;
    const std::string name(raw.begin(), raw.end());
    if (name.rfind("__gs_gen_", 0) != 0 || name.size() > 80 ||
        name.find_first_not_of("0123456789_gens") != std::string::npos)
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    committedDir = containerDir / Utf8ToWide(name);
    std::error_code ec;
    if (!std::filesystem::is_directory(committedDir, ec))
        return ec ? FsError(ec) : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    return S_OK;
}

HRESULT BuildContainerSnapshot(const std::filesystem::path& logicalDir,
                               std::string_view containerName, ContainerDiskSnapshot& out)
{
    std::filesystem::path containerDir;
    HRESULT hr = ResolveCommittedContainer(logicalDir, containerDir);
    if (FAILED(hr)) return IsMissing(hr) ? kHrGameSaveBlobNotFound : hr;
    out.name.assign(containerName.data(), containerName.size());
    out.displayName = out.name;
    out.blobCount = 0;
    out.totalSize = 0;
    out.lastModifiedTime = QueryPathModifiedUnix(containerDir);

    std::string metaDisplay;
    std::int64_t metaTime = 0;
    hr = ReadContainerMeta(containerDir, metaDisplay, metaTime);
    if (SUCCEEDED(hr)) {
        out.displayName = std::move(metaDisplay);
        out.lastModifiedTime = (std::max)(out.lastModifiedTime, metaTime);
    } else if (!IsMissing(hr)) return hr;

    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(containerDir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (IsInternalGameSaveEntry(it->path().filename().wstring())) continue;
        if (!it->is_regular_file(ec)) {
            if (ec) break;
            continue;
        }
        const auto bytes = it->file_size(ec);
        if (ec) break;
        if (bytes > (std::numeric_limits<std::uint64_t>::max)() - out.totalSize)
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        out.totalSize += bytes;
        ++out.blobCount;
        out.lastModifiedTime = (std::max)(out.lastModifiedTime, QueryPathModifiedUnix(it->path()));
    }
    return FsError(ec);
}

bool ValidContainerName(const char* name) noexcept
{
    if (!name || name[0] == '\0') {
        return false;
    }
    return std::strlen(name) < 256;
}

bool ValidBlobName(const char* name) noexcept
{
    return name && *name && std::strlen(name) < kGameSaveMaxBlobName;
}

HRESULT ComputeRemainingQuotaForProvider(const std::filesystem::path& rootDir,
                                        std::int64_t& remaining)
{
    remaining = 0;
    GameSaveDiskLock lock(rootDir);
    if (FAILED(lock.Status())) return lock.Status();
    std::uint64_t used = 0;
    const HRESULT hr = ComputeDirectorySize(rootDir, used);
    if (FAILED(hr)) return hr;
    if (used < static_cast<std::uint64_t>(kFakeGameSaveQuotaBytes))
        remaining = kFakeGameSaveQuotaBytes - static_cast<std::int64_t>(used);
    return S_OK;
}

namespace {
constexpr char kGameSaveAsyncNames[][32] = {
    "GameSave.InitializeProvider", "GameSave.GetRemainingQuota",
    "GameSave.DeleteContainer", "GameSave.ReadBlobData", "GameSave.SubmitUpdate"
};
} // namespace

const void* GameSaveOperationIdentity(GameSaveOperationKind kind) noexcept
{
    return kGameSaveAsyncNames[static_cast<std::size_t>(kind)];
}

const char* GameSaveOperationName(GameSaveOperationKind kind) noexcept
{
    return kGameSaveAsyncNames[static_cast<std::size_t>(kind)];
}

void CloseGameSaveProviderHandle(void* provider) noexcept
{
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.providers.erase(provider);
}

GameSaveAsyncOperation::~GameSaveAsyncOperation()
{
    if (handle) CloseGameSaveProviderHandle(handle);
}

HRESULT GameSaveAsyncOperation::Run(std::size_t& resultSize)
{
    // Destroy work captures (including any update reservation) before
    // publishing completion, not when the caller eventually claims a payload.
    auto run = std::move(work);
    const HRESULT hr = run(*this);
    if (FAILED(hr)) return hr;
    switch (kind) {
    case GameSaveOperationKind::Initialize: resultSize = sizeof(handle); break;
    case GameSaveOperationKind::Quota: resultSize = sizeof(remainingQuota); break;
    case GameSaveOperationKind::Read: resultSize = ComputePackedBlobsSize(blobs); break;
    case GameSaveOperationKind::Delete:
    case GameSaveOperationKind::Submit: resultSize = 0; break;
    }
    return S_OK;
}

HRESULT GameSaveAsyncOperation::GetResult(void* buffer, std::size_t bufferSize)
{
    switch (kind) {
    case GameSaveOperationKind::Initialize:
        if (!buffer || bufferSize < sizeof(handle)) return kHrGameSaveBufferTooSmall;
        std::memcpy(buffer, &handle, sizeof(handle));
        handle = nullptr; // Transfer provider ownership only after native GetResult.
        return S_OK;
    case GameSaveOperationKind::Quota:
        if (!buffer || bufferSize < sizeof(remainingQuota)) return kHrGameSaveBufferTooSmall;
        std::memcpy(buffer, &remainingQuota, sizeof(remainingQuota));
        return S_OK;
    case GameSaveOperationKind::Read: {
        std::uint32_t count = 0;
        return PackBlobsIntoCallerBuffer(blobs, bufferSize, buffer, &count);
    }
    case GameSaveOperationKind::Delete:
    case GameSaveOperationKind::Submit:
        return S_OK;
    }
    return E_INVALIDARG;
}

HRESULT GetGameSaveAsyncResult(GameSaveOperationKind kind, XAsyncBlockLayout* async,
                               std::size_t bufferSize, void* buffer, std::size_t* bufferUsed) noexcept
{
    const HRESULT hr = GetLocalAsyncResult(async, GameSaveOperationIdentity(kind),
                                            bufferSize, buffer, bufferUsed);
    if (hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER))
        return kHrGameSaveBufferTooSmall;
    return hr;
}

std::size_t ComputePackedBlobsSize(const std::vector<GameSaveBlobPayload>& blobs) noexcept
{
    std::size_t required = blobs.size() * sizeof(GameSaveBlobLayout);
    for (const auto& b : blobs) {
        required += b.name.size() + 1;
        required += b.data.size();
    }
    return required;
}

HRESULT PackBlobsIntoCallerBuffer(const std::vector<GameSaveBlobPayload>& blobs,
                                  std::size_t blobsSize, void* blobData,
                                  std::uint32_t* countOfBlobs) noexcept
{
    if (!countOfBlobs) {
        return E_POINTER;
    }
    const std::size_t required = ComputePackedBlobsSize(blobs);
    if (blobsSize < required) {
        *countOfBlobs = 0;
        return kHrGameSaveBufferTooSmall;
    }
    if (!blobData) {
        *countOfBlobs = 0;
        return E_POINTER;
    }
    auto* headers = static_cast<GameSaveBlobLayout*>(blobData);
    auto* cursor = reinterpret_cast<std::uint8_t*>(headers + blobs.size());
    for (std::size_t i = 0; i < blobs.size(); ++i) {
        const auto& src = blobs[i];
        const std::size_t nameLenWithNul = src.name.size() + 1;
        std::memcpy(cursor, src.name.data(), src.name.size());
        cursor[src.name.size()] = '\0';
        headers[i].info.name = reinterpret_cast<const char*>(cursor);
        cursor += nameLenWithNul;

        headers[i].info.size = static_cast<std::uint32_t>(src.data.size());
        if (!src.data.empty()) {
            std::memcpy(cursor, src.data.data(), src.data.size());
        }
        headers[i].data = cursor;
        cursor += src.data.size();
    }
    *countOfBlobs = static_cast<std::uint32_t>(blobs.size());
    return S_OK;
}

HRESULT ReadBlobsFromContainerDir(const std::filesystem::path& containerDir,
                                  const char** blobNames, std::uint32_t countOfBlobs,
                                  std::vector<GameSaveBlobPayload>& outBlobs)
{
    if (!blobNames || countOfBlobs == 0) {
        return E_INVALIDARG;
    }
    outBlobs.clear();
    GameSaveDiskLock diskLock(containerDir.parent_path());
    if (FAILED(diskLock.Status())) return diskLock.Status();
    std::filesystem::path committedDir;
    HRESULT resolveHr = ResolveCommittedContainer(containerDir, committedDir);
    if (FAILED(resolveHr)) return IsMissing(resolveHr) ? kHrGameSaveBlobNotFound : resolveHr;
    outBlobs.reserve(countOfBlobs);
    for (std::uint32_t i = 0; i < countOfBlobs; ++i) {
        const char* blobName = blobNames[i];
        if (!ValidBlobName(blobName)) {
            outBlobs.clear();
            return E_INVALIDARG;
        }
        const std::filesystem::path filePath = committedDir / EncodeFsName(blobName);
        GameSaveBlobPayload payload;
        payload.name = blobName;
        const HRESULT hr = ReadWholeFile(filePath, payload.data);
        if (FAILED(hr)) {
            outBlobs.clear();
            return IsMissing(hr) ? kHrGameSaveBlobNotFound : hr;
        }
        outBlobs.push_back(std::move(payload));
    }
    return S_OK;
}

HRESULT CommitUpdateToDisk(GameSaveUpdateHandleObj* upd)
{
    if (upd->submitted) return kHrGameSaveHandleExpired;
    // The caller holds GameSaveState::mutex; the provider lock additionally
    // serializes quota accounting, publication and reclamation across processes.
    GameSaveDiskLock diskLock(upd->containerDir.parent_path());
    if (FAILED(diskLock.Status())) return diskLock.Status();
    std::filesystem::path oldDir;
    HRESULT hr = ResolveCommittedContainer(upd->containerDir, oldDir);
    if (FAILED(hr)) return hr;

    std::uint64_t providerUsed = 0;
    hr = ComputeDirectorySize(upd->containerDir.parent_path(), providerUsed);
    if (FAILED(hr)) return hr;
    std::uint64_t containerUsed = 0;
    hr = ComputeContainerSize(oldDir, containerUsed);
    if (FAILED(hr)) return hr;

    // Compute the final logical size using replacement/delete semantics,
    // including the case-insensitive physical filenames on Windows.
    std::unordered_map<std::wstring, std::uint64_t> sizes;
    std::error_code ec;
    auto physicalKey = [](std::wstring name) {
        for (auto& ch : name) if (ch >= L'A' && ch <= L'Z') ch += L'a' - L'A';
        return name;
    };
    for (auto it = std::filesystem::directory_iterator(oldDir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (IsInternalGameSaveEntry(name)) continue;
        if (!it->is_regular_file(ec)) {
            if (ec) break;
            continue;
        }
        const auto bytes = it->file_size(ec);
        if (ec) break;
        sizes.insert_or_assign(physicalKey(name), bytes);
    }
    if (ec) return FsError(ec);
    for (const auto& blobName : upd->opOrder) {
        const auto& op = upd->pendingOps.at(blobName);
        const auto key = physicalKey(EncodeFsName(blobName));
        if (op.isDelete) sizes.erase(key);
        else {
            if (op.data.size() > kGameSaveMaxBlobBytes) return kHrGameSaveUpdateTooBig;
            sizes.insert_or_assign(key, op.data.size());
        }
    }
    std::uint64_t finalSize = 0;
    for (const auto& entry : sizes) {
        if (entry.second > static_cast<std::uint64_t>(kFakeGameSaveQuotaBytes) - finalSize)
            return kHrGameSaveQuotaExceeded;
        finalSize += entry.second;
    }
    if (providerUsed < containerUsed) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (providerUsed - containerUsed > static_cast<std::uint64_t>(kFakeGameSaveQuotaBytes) - finalSize)
        return kHrGameSaveQuotaExceeded;

    // Create a private immutable generation. Only publishing __gs_current
    // commits it. A crash before that point leaves the old generation readable.
    const auto generationName = NewInternalName(kGenerationPrefix);
    const auto stage = upd->containerDir / generationName;
    if (!CreateDirectoryW(stage.c_str(), nullptr)) return HRESULT_FROM_WIN32(GetLastError());
    struct StageGuard {
        std::filesystem::path path;
        bool published{false};
        ~StageGuard() {
            if (!published) {
                std::error_code ignored;
                std::filesystem::remove_all(path, ignored);
            }
        }
    } guard{stage};

    // Clone existing blobs, then apply the entire write/delete set in staging.
    // Copy via checked writes so all data is flushed before the manifest moves.
    for (auto it = std::filesystem::directory_iterator(oldDir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (IsInternalGameSaveEntry(name)) continue;
        if (!it->is_regular_file(ec)) {
            if (ec) break;
            continue;
        }
        std::vector<std::uint8_t> bytes;
        hr = ReadWholeFile(it->path(), bytes);
        if (FAILED(hr)) return hr;
        hr = WriteFileAtomically(stage / name, bytes.data(), bytes.size());
        if (FAILED(hr)) return hr;
    }
    if (ec) return FsError(ec);
    for (const auto& blobName : upd->opOrder) {
        const auto& op = upd->pendingOps.at(blobName);
        const auto target = stage / EncodeFsName(blobName);
        if (op.isDelete) {
#ifdef XGR_GAMESAVE_STORAGE_TEST
            const DWORD deleteFault = StorageTestFault(StorageTestPoint::Delete, target);
            if (deleteFault != ERROR_SUCCESS) return HRESULT_FROM_WIN32(deleteFault);
#endif
            if (!DeleteFileW(target.c_str())) {
                hr = HRESULT_FROM_WIN32(GetLastError());
                if (!IsMissing(hr)) return hr;
            }
        } else {
            hr = WriteFileAtomically(target, op.data.data(), op.data.size());
            if (FAILED(hr)) return hr;
        }
    }

    std::string display = upd->containerName;
    std::int64_t unusedTime = 0;
    hr = ReadContainerMeta(oldDir, display, unusedTime);
    if (FAILED(hr) && !IsMissing(hr)) return hr;
    if (upd->hasDisplayName) display = upd->displayName;
    hr = WriteContainerMeta(stage, display, NowUnixSeconds());
    if (FAILED(hr)) return hr;
    const auto manifest = WideToUtf8(generationName);
    hr = WriteFileAtomically(upd->containerDir / kCurrentGeneration,
                             manifest.data(), manifest.size());
    if (FAILED(hr)) return hr;

    guard.published = true;
    upd->submitted = true;
    upd->pendingOps.clear();
    upd->opOrder.clear();
    upd->pendingBytes = 0;
    ReclaimGenerations(upd->containerDir, stage);
    return S_OK;
}

HRESULT ResolveGameSaveUserId(void* user, std::uint64_t& userId) noexcept
{
    // Preserve the existing offline/default user behavior. Any other
    // handle must resolve to an actual XUID, not an address-based namespace.
    userId = 0;
    if (!user || user == &g_fakeUser) {
        userId = g_fakeUser.xuid;
        return S_OK;
    }
    if (!EnsureReal() || !GetRealQueryApi()) return E_INVALIDARG;
    void* obj = nullptr;
    const HRESULT hr = GetRealQueryApi()(kIidUsers, kIidUsers, &obj);
    if (FAILED(hr)) return hr;
    if (!obj) return E_UNEXPECTED;
    Microsoft::WRL::ComPtr<IUnknown> api;
    api.Attach(static_cast<IUnknown*>(obj));
    // SDK 261000 XUserGetId wrapper dispatches IUsers slot 0x58.
    using GetIdFn = HRESULT(WINAPI*)(IUnknown*, void*, std::uint64_t*);
    const auto getId = reinterpret_cast<GetIdFn>((*reinterpret_cast<void***>(obj))[0x58 / sizeof(void*)]);
    return getId(api.Get(), user, &userId);
}

HRESULT CreateProviderHandle(std::uint64_t userId, const char* scid, std::filesystem::path& outRoot,
                             void** outProvider)
{
    *outProvider = nullptr;
    if (scid && std::strlen(scid) >= kGameSaveMaxScid) return E_INVALIDARG;
    HRESULT hr = S_OK;

    // Case-independent SCID (GUID) identity, with no path traversal or
    // collision with the original unscoped save directory.
    std::string configuration = scid ? scid : "";
    for (auto& ch : configuration) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    const auto base = ResolveGameSaveRootDir();
    outRoot = base / L"__gs_namespaces" / std::to_wstring(userId) /
        EncodeFsName(configuration);
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    std::error_code ec;
    std::filesystem::create_directories(outRoot, ec);
    if (ec) return FsError(ec);
    GameSaveDiskLock diskLock(outRoot);
    if (FAILED(diskLock.Status())) return diskLock.Status();
    // Verify write permission rather than returning a provider for an
    // inaccessible directory.
    const auto probe = outRoot / NewInternalName(L"__gs_probe_");
    hr = WriteFileAtomically(probe, nullptr, 0);
    if (FAILED(hr)) return hr;
    if (!DeleteFileW(probe.c_str())) return HRESULT_FROM_WIN32(GetLastError());

    // Explicit opt-in, exact target only; never silently import another
    // user's/title's legacy saves. Copy (do not delete) the old directory.
    // Migration can be retried after partial copy; an existing container wins.
    const auto marker = outRoot / L"__gs_legacy_imported";
    const auto migrationTarget = std::to_wstring(userId) + L"/" + Utf8ToWide(configuration);
    std::wstring migrationValue(migrationTarget.size() + 1, L'\0');
    const DWORD migrationLength = GetEnvironmentVariableW(L"PC_COMPAT_GAMESAVE_IMPORT_LEGACY",
        migrationValue.data(), static_cast<DWORD>(migrationValue.size()));
    migrationValue.resize(migrationLength < migrationValue.size() ? migrationLength : 0);
    const bool migrated = std::filesystem::exists(marker, ec);
    if (ec) return FsError(ec);
    if (!migrated && migrationValue == migrationTarget) {
        for (auto it = std::filesystem::directory_iterator(base, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            const auto name = it->path().filename().wstring();
            if (IsInternalGameSaveEntry(name) || !it->is_directory(ec)) continue;
            const auto target = outRoot / name;
            if (std::filesystem::exists(target, ec)) continue;
            if (ec) break;
            const auto stage = outRoot / NewInternalName(L"__gs_import_");
            std::filesystem::copy(it->path(), stage, std::filesystem::copy_options::recursive, ec);
            if (!ec && !MoveFileExW(stage.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH))
                hr = HRESULT_FROM_WIN32(GetLastError());
            else if (ec) hr = FsError(ec);
            if (FAILED(hr)) {
                std::error_code ignored;
                std::filesystem::remove_all(stage, ignored);
                return hr;
            }
        }
        if (ec) return FsError(ec);
        hr = WriteFileAtomically(marker, nullptr, 0);
        if (FAILED(hr)) return hr;
    }
    // Recover interrupted transactions by removing only unreachable data.
    for (auto it = std::filesystem::directory_iterator(outRoot, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (name.rfind(L"__gs_deleted_", 0) == 0 || name.rfind(L"__gs_import_", 0) == 0) {
            std::error_code ignored;
            std::filesystem::remove_all(it->path(), ignored);
        } else if (!IsInternalGameSaveEntry(name) && it->is_directory(ec)) {
            std::filesystem::path active;
            hr = ResolveCommittedContainer(it->path(), active);
            if (FAILED(hr)) return hr;
            ReclaimGenerations(it->path(), active);
        }
    }
    if (ec) return FsError(ec);
    auto obj = std::make_shared<GameSaveProviderHandleObj>();
    obj->rootDir = outRoot;
    obj->scid = std::move(configuration);
    const auto handle = state.AllocateHandle();
    state.providers.emplace(handle, std::move(obj));
    *outProvider = handle;
    return S_OK;
}

HRESULT ResolveProviderRoot(void* provider, std::filesystem::path& rootDir)
{
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.providers.find(provider);
    if (it == state.providers.end()) return E_INVALIDARG;
    rootDir = it->second->rootDir;
    return S_OK;
}

HRESULT DeleteContainerOnDisk(const std::filesystem::path& rootDir, const char* name)
{
    if (!ValidContainerName(name)) return kHrGameSaveInvalidContainerName;
    GameSaveDiskLock diskLock(rootDir);
    if (FAILED(diskLock.Status())) return diskLock.Status();
    const auto containerDir = rootDir / EncodeFsName(name);
    const auto tombstone = rootDir / NewInternalName(L"__gs_deleted_");
    if (!MoveFileExW(containerDir.c_str(), tombstone.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        return IsMissing(hr) ? S_OK : hr;
    }
    // The rename is the delete commit point; garbage collection is retryable.
    std::error_code ignored;
    std::filesystem::remove_all(tombstone, ignored);
    return S_OK;
}

} // namespace xgr
