#include "xgr_gamesave_internal.h"

#include <cstdio>
#include <cstring>
#include <utility>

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

bool WriteFileAtomically(const std::filesystem::path& targetPath, const void* data,
                         std::size_t byteCount)
{
    auto& state = GetGameSaveState();
    const std::uint64_t seq = state.tempSeq.fetch_add(1, std::memory_order_relaxed);
    wchar_t tmpName[64]{};
    std::swprintf(tmpName, sizeof(tmpName) / sizeof(tmpName[0]), L"__gs_tmp_%lu_%llu.tmp",
                  GetCurrentThreadId(), static_cast<unsigned long long>(seq));
    const std::filesystem::path tmpPath = targetPath.parent_path() / tmpName;

    HANDLE file = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool ok = true;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::size_t offset = 0;
    while (offset < byteCount) {
        const std::size_t chunk = (byteCount - offset) > 0x40000000ULL ? 0x40000000ULL
                                                                       : (byteCount - offset);
        DWORD written = 0;
        if (!WriteFile(file, bytes + offset, static_cast<DWORD>(chunk), &written, nullptr) ||
            written != static_cast<DWORD>(chunk)) {
            ok = false;
            break;
        }
        offset += chunk;
    }
    if (ok) {
        FlushFileBuffers(file);
    }
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

bool ReadWholeFile(const std::filesystem::path& filePath, std::vector<std::uint8_t>& outData)
{
    HANDLE file = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart < 0 ||
        fileSize.QuadPart > 0x40000000LL) {
        CloseHandle(file);
        return false;
    }
    const std::size_t total = static_cast<std::size_t>(fileSize.QuadPart);
    outData.resize(total);
    std::size_t offset = 0;
    bool ok = true;
    while (offset < total) {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(total - offset);
        if (!ReadFile(file, outData.data() + offset, want, &got, nullptr) || got == 0) {
            ok = false;
            break;
        }
        offset += got;
    }
    CloseHandle(file);
    if (!ok) {
        outData.clear();
    }
    return ok;
}

bool ReadContainerMeta(const std::filesystem::path& containerDir, std::string& displayName,
                       std::int64_t& lastModifiedTime)
{
    std::vector<std::uint8_t> raw;
    if (!ReadWholeFile(containerDir / kGameSaveMetaFileName, raw)) {
        return false;
    }
    if (raw.size() < 16 || std::memcmp(raw.data(), kGameSaveMetaMagic, 4) != 0) {
        return false;
    }
    std::int64_t ts = 0;
    std::uint32_t len = 0;
    std::memcpy(&ts, raw.data() + 4, sizeof(ts));
    std::memcpy(&len, raw.data() + 12, sizeof(len));
    if (raw.size() < 16 + static_cast<std::size_t>(len)) {
        return false;
    }
    displayName.assign(reinterpret_cast<const char*>(raw.data() + 16), len);
    lastModifiedTime = ts;
    return true;
}

bool WriteContainerMeta(const std::filesystem::path& containerDir, std::string_view displayName,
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

std::uint64_t ComputeDirectorySize(const std::filesystem::path& rootDir)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(rootDir, ec)) {
        return 0;
    }
    std::uint64_t total = 0;
    for (const auto& dirEntry : std::filesystem::directory_iterator(rootDir, ec)) {
        if (ec || !dirEntry.is_directory(ec)) {
            continue;
        }
        for (const auto& fileEntry : std::filesystem::directory_iterator(dirEntry.path(), ec)) {
            if (ec || !fileEntry.is_regular_file(ec)) {
                continue;
            }
            if (IsInternalGameSaveEntry(fileEntry.path().filename().wstring())) {
                continue;
            }
            const std::uint64_t sz = fileEntry.file_size(ec);
            if (!ec) {
                total += sz;
            }
        }
    }
    return total;
}

} // namespace

GameSaveState& GetGameSaveState() noexcept
{
    static auto* s_state = new GameSaveState();
    return *s_state;
}

bool IsGameSaveHandle(const void* candidate) noexcept
{
    if (!candidate) {
        return false;
    }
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
        if (encoded.rfind("__gs_", 0) == 0) {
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
    return fileName.rfind(L"__gs_", 0) == 0;
}

bool BuildContainerSnapshot(const std::filesystem::path& containerDir,
                            std::string_view containerName, ContainerDiskSnapshot& out)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(containerDir, ec)) {
        return false;
    }
    out.name.assign(containerName.data(), containerName.size());
    out.displayName = out.name;
    out.blobCount = 0;
    out.totalSize = 0;
    out.lastModifiedTime = QueryPathModifiedUnix(containerDir);

    std::string metaDisplay;
    std::int64_t metaTime = 0;
    if (ReadContainerMeta(containerDir, metaDisplay, metaTime)) {
        if (!metaDisplay.empty()) {
            out.displayName = std::move(metaDisplay);
        }
        if (metaTime > out.lastModifiedTime) {
            out.lastModifiedTime = metaTime;
        }
    }

    for (const auto& entry : std::filesystem::directory_iterator(containerDir, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::wstring fname = entry.path().filename().wstring();
        if (IsInternalGameSaveEntry(fname)) {
            continue;
        }
        const std::uint64_t sz = entry.file_size(ec);
        if (!ec) {
            out.totalSize += sz;
        }
        out.blobCount += 1;
        const std::int64_t ftime = QueryPathModifiedUnix(entry.path());
        if (ftime > out.lastModifiedTime) {
            out.lastModifiedTime = ftime;
        }
    }
    return true;
}

bool ValidContainerName(const char* name) noexcept
{
    if (!name || name[0] == '\0') {
        return false;
    }
    return std::strlen(name) <= 256;
}

std::int64_t ComputeRemainingQuotaForProvider(const std::filesystem::path& rootDir)
{
    const std::uint64_t used = ComputeDirectorySize(rootDir);
    if (used >= static_cast<std::uint64_t>(kFakeGameSaveQuotaBytes)) {
        return 0;
    }
    return kFakeGameSaveQuotaBytes - static_cast<std::int64_t>(used);
}

void StoreAsyncResult(const void* async, GameSaveAsyncResult&& res)
{
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.asyncResults.size() > 4096) {
        state.asyncResults.clear();
    }
    state.asyncResults.insert_or_assign(async, std::move(res));
}

bool TakeAsyncResult(const void* async, GameSaveAsyncResult& out)
{
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.asyncResults.find(async);
    if (it == state.asyncResults.end()) {
        return false;
    }
    out = std::move(it->second);
    state.asyncResults.erase(it);
    return true;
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
    outBlobs.reserve(countOfBlobs);
    for (std::uint32_t i = 0; i < countOfBlobs; ++i) {
        const char* blobName = blobNames[i];
        if (!blobName || blobName[0] == '\0') {
            outBlobs.clear();
            return E_INVALIDARG;
        }
        const std::filesystem::path filePath = containerDir / EncodeFsName(blobName);
        GameSaveBlobPayload payload;
        payload.name = blobName;
        if (!ReadWholeFile(filePath, payload.data)) {
            outBlobs.clear();
            return kHrGameSaveBlobNotFound;
        }
        outBlobs.push_back(std::move(payload));
    }
    return S_OK;
}

HRESULT CommitUpdateToDisk(GameSaveUpdateHandleObj* upd)
{
    if (upd->submitted) {
        return kHrGameSaveHandleExpired;
    }
    std::error_code ec;
    std::filesystem::create_directories(upd->containerDir, ec);
    if (!std::filesystem::is_directory(upd->containerDir, ec)) {
        return E_FAIL;
    }
    for (const std::string& blobName : upd->opOrder) {
        const auto it = upd->pendingOps.find(blobName);
        if (it == upd->pendingOps.end()) {
            continue;
        }
        const std::filesystem::path blobPath = upd->containerDir / EncodeFsName(blobName);
        if (it->second.isDelete) {
            if (!DeleteFileW(blobPath.c_str())) {
                const DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                    return HRESULT_FROM_WIN32(err);
                }
            }
        } else {
            if (!WriteFileAtomically(blobPath, it->second.data.data(), it->second.data.size())) {
                return HRESULT_FROM_WIN32(GetLastError());
            }
        }
    }
    std::string display = upd->containerName;
    std::int64_t unusedTime = 0;
    ReadContainerMeta(upd->containerDir, display, unusedTime);
    if (upd->hasDisplayName) {
        display = upd->displayName;
    }
    WriteContainerMeta(upd->containerDir, display, NowUnixSeconds());
    upd->pendingOps.clear();
    upd->opOrder.clear();
    upd->submitted = true;
    return S_OK;
}

void* CreateProviderHandle(const char* scid, std::filesystem::path& outRoot)
{
    outRoot = ResolveGameSaveRootDir();
    std::error_code ec;
    std::filesystem::create_directories(outRoot, ec);
    auto* obj = new GameSaveProviderHandleObj();
    obj->rootDir = outRoot;
    obj->scid = scid ? scid : "";
    auto& state = GetGameSaveState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.providers.insert(obj);
    return obj;
}

HRESULT DeleteContainerOnDisk(void* provider, const char* name)
{
    if (!ValidContainerName(name)) {
        return kHrGameSaveInvalidContainerName;
    }
    std::filesystem::path rootDir;
    {
        auto& state = GetGameSaveState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.providers.count(provider) == 0) {
            return E_INVALIDARG;
        }
        rootDir = static_cast<GameSaveProviderHandleObj*>(provider)->rootDir;
    }
    const std::filesystem::path containerDir = rootDir / EncodeFsName(name);
    std::error_code ec;
    std::filesystem::remove_all(containerDir, ec);
    return ec ? HRESULT_FROM_WIN32(static_cast<DWORD>(ec.value())) : S_OK;
}

} // namespace xgr
