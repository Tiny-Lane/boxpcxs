#include "graphics_mask_pair_artifacts.h"

#include "common/sha256.h"
#include "common/win32_file_path.h"

#include <algorithm>
#include <array>
#include <new>
#include <string_view>
#include <utility>

namespace pc_compat::test_fixtures::graphics_mask_pair {
namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;
using Digest = std::array<char, 65>;
constexpr std::wstring_view kCasePrefix = L"graphics-mask-pair-case-";
constexpr std::wstring_view kPcplPrefix = L"pipeline_library_";
constexpr std::array kInputs{L"vs.dxil", L"ps.dxil", L"root.bin"};
constexpr std::array<DWORD, 3> kInputCaps{1u << 20, 1u << 20, 4096u};
constexpr DWORD kPcplCap = 64u << 20;

class File {
public:
    explicit File(HANDLE h = INVALID_HANDLE_VALUE) noexcept : h_(h) {}
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() noexcept { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }
    HANDLE Get() const noexcept { return h_; }
    HANDLE Take() noexcept { const auto h = h_; h_ = INVALID_HANDLE_VALUE; return h; }
private:
    HANDLE h_;
};

HRESULT LastError() noexcept
{
    const DWORD value = GetLastError();
    return value ? HRESULT_FROM_WIN32(value) : E_FAIL;
}

bool Digit(wchar_t c) noexcept { return c >= L'0' && c <= L'9'; }
bool Hex(wchar_t c) noexcept
{
    return Digit(c) || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
}

bool IsCaseName(std::wstring_view name) noexcept
{
    if (!name.starts_with(kCasePrefix)) return false;
    name.remove_prefix(kCasePrefix.size());
    if (name.size() != 24u || name[8] != L'-' || name[15] != L'-') return false;
    return std::all_of(name.begin(), name.begin() + 8, Digit) &&
           std::all_of(name.begin() + 9, name.begin() + 15, Digit) &&
           std::all_of(name.begin() + 16, name.end(), Hex);
}

bool OrdinaryDirectory(const fs::path& path) noexcept
{
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES &&
           (a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
               FILE_ATTRIBUTE_DIRECTORY;
}

bool DirectoryChain(fs::path path)
{
    while (!path.empty()) {
        if (!OrdinaryDirectory(path)) return false;
        auto parent = path.parent_path();
        if (parent == path) break;
        path = std::move(parent);
    }
    return true;
}

bool ScopedLeaf(const wchar_t* raw, fs::path& result)
{
    if (!raw || !*raw) return false;
    // Use the run directory chosen by the fixture launcher, never a checkout path.
    std::error_code ec;
    const auto evidence = fs::current_path(ec);
    if (ec || evidence == evidence.root_path()) return false;
    const fs::path path(raw);
    if (!path.is_absolute() || path.native() != path.lexically_normal().make_preferred().native() ||
        path.parent_path().native() != evidence.native() || !IsCaseName(path.filename().native()) ||
        !DirectoryChain(path.parent_path())) {
        return false;
    }
    result = path;
    return true;
}

fs::path Win32Path(const fs::path& ordinary)
{
    std::error_code ec;
    return ExtendedWin32FilePath(ordinary, ec);
}

bool SameWin32Path(const fs::path& actual, const fs::path& expected)
{
    // PipelineLibrary::Path() is already extended; directory iteration is not.
    const auto expectedNative = Win32Path(expected);
    return !expectedNative.empty() && Win32Path(actual).native() == expectedNative.native();
}

HANDLE OpenInput(const fs::path& path)
{
    const auto native = Win32Path(path);
    if (native.empty()) {
        SetLastError(ERROR_BAD_PATHNAME);
        return INVALID_HANDLE_VALUE;
    }
    // Refuse in-progress writers; keep the actual file address stable while owned.
    return CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                       FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}

bool PcplName(std::wstring_view name) noexcept
{
    if (!name.starts_with(kPcplPrefix) || !name.ends_with(L".psolib")) return false;
    name.remove_prefix(kPcplPrefix.size());
    name.remove_suffix(7u);
    return name.size() == 16u && std::all_of(name.begin(), name.end(), Hex);
}

bool ExactLayout(const DiskEvidence& e, fs::path& snapshot)
{
    if (!OrdinaryDirectory(e.leaf) || !OrdinaryDirectory(e.cacheDirectory)) return false;
    const fs::directory_iterator end;
    std::error_code ec;
    std::array<bool, 4> seen{};
    for (auto p = fs::directory_iterator(e.leaf, ec); !ec && p != end; p.increment(ec)) {
        const auto name = p->path().filename().native();
        std::size_t ix = 0;
        while (ix < kInputs.size() && name != kInputs[ix]) ++ix;
        if (ix == kInputs.size() && name != L"pcpl") return false;
        if (seen[ix]) return false;
        seen[ix] = true;
    }
    if (ec || !std::all_of(seen.begin(), seen.end(), [](bool x) { return x; })) return false;
    std::size_t count = 0;
    for (auto p = fs::directory_iterator(e.cacheDirectory, ec); !ec && p != end; p.increment(ec)) {
        if (++count != 1u || !PcplName(p->path().filename().native())) return false;
        snapshot = p->path();
    }
    return !ec && count == 1u;
}

Digest Hash(std::span<const std::uint8_t> bytes) noexcept
{
    Digest text{};
    FormatHexLower(ComputeSha256Array(bytes.data(), bytes.size()), text.data());
    return text;
}

bool ReadHex(const wchar_t* argument, Digest& out) noexcept
{
    if (!argument) return false;
    const std::wstring_view s(argument);
    if (s.size() != 64u || !std::all_of(s.begin(), s.end(), Hex)) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const auto c = s[i];
        out[i] = static_cast<char>((c >= L'A' && c <= L'F') ? c - L'A' + L'a' : c);
    }
    out[64] = '\0';
    return true;
}

HRESULT ReadExact(HANDLE file, DWORD cap, Bytes& out, FILETIME* lastWrite = nullptr)
{
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{}, origin{};
    if (!GetFileInformationByHandle(file, &info) || !GetFileSizeEx(file, &size)) return LastError();
    if (GetFileType(file) != FILE_TYPE_DISK ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
        size.QuadPart <= 0 || size.QuadPart > static_cast<LONGLONG>(cap)) {
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    if (!SetFilePointerEx(file, origin, nullptr, FILE_BEGIN)) return LastError();
    const auto count = static_cast<DWORD>(size.QuadPart);
    Bytes bytes(static_cast<std::size_t>(count));
    DWORD got = 0, tail = 0;
    std::uint8_t extra = 0;
    if (!ReadFile(file, bytes.data(), count, &got, nullptr)) return LastError();
    if (got != count) return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
    if (!ReadFile(file, &extra, sizeof(extra), &tail, nullptr)) return LastError();
    if (tail != 0u) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (lastWrite) *lastWrite = info.ftLastWriteTime;
    out.swap(bytes);
    return S_OK;
}

HRESULT LoadStage(const fs::path& path, DWORD cap, const Digest& expected, Bytes& bytes)
{
    File f(OpenInput(path));
    if (f.Get() == INVALID_HANDLE_VALUE) return LastError();
    const auto hr = ReadExact(f.Get(), cap, bytes);
    if (hr != S_OK) return hr;
    return Hash(bytes) == expected ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

HRESULT WriteStage(const fs::path& path, DWORD cap, const Bytes& bytes, Digest& digest)
{
    if (bytes.empty() || bytes.size() > cap) return E_INVALIDARG;
    const auto native = Win32Path(path);
    if (native.empty()) return E_INVALIDARG;
    File f(CreateFileW(native.c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (f.Get() == INVALID_HANDLE_VALUE) return LastError();
    const auto count = static_cast<DWORD>(bytes.size());
    DWORD wrote = 0;
    if (!WriteFile(f.Get(), bytes.data(), count, &wrote, nullptr)) return LastError();
    if (wrote != count) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    if (!FlushFileBuffers(f.Get())) return LastError();
    digest = Hash(bytes);
    return S_OK;
}

} // namespace

DiskEvidence::~DiskEvidence() noexcept
{
    if (snapshot != INVALID_HANDLE_VALUE) CloseHandle(snapshot);
}

HRESULT PrepareColdDisk(const wchar_t* absoluteLeaf, DiskEvidence& out) noexcept
try {
    if (!out.leaf.empty() || !ScopedLeaf(absoluteLeaf, out.leaf)) return E_INVALIDARG;
    if (!CreateDirectoryW(out.leaf.c_str(), nullptr)) return LastError();
    out.cacheDirectory = out.leaf / L"pcpl";
    if (!CreateDirectoryW(out.cacheDirectory.c_str(), nullptr)) return LastError();
    return OrdinaryDirectory(out.leaf) && OrdinaryDirectory(out.cacheDirectory) ? S_OK : E_ACCESSDENIED;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (...) { return E_FAIL; }

HRESULT PrepareWarmDisk(const wchar_t* absoluteLeaf, std::span<wchar_t* const, 4> hex,
                        DiskEvidence& out) noexcept
try {
    if (!out.leaf.empty() || !ScopedLeaf(absoluteLeaf, out.leaf)) return E_INVALIDARG;
    for (std::size_t i = 0; i < hex.size(); ++i) {
        if (!ReadHex(hex[i], out.sha256[i])) return E_INVALIDARG;
    }
    out.cacheDirectory = out.leaf / L"pcpl";
    if (!ExactLayout(out, out.pcplPath)) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    File lease(OpenInput(out.pcplPath));
    if (lease.Get() == INVALID_HANDLE_VALUE) return LastError();
    Bytes pcpl;
    auto hr = ReadExact(lease.Get(), kPcplCap, pcpl, &out.snapshotLastWrite);
    if (hr != S_OK || Hash(pcpl) != out.sha256[3]) return FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    const std::array data{&out.vertex, &out.pixel, &out.root};
    for (std::size_t i = 0; i < data.size(); ++i) {
        hr = LoadStage(out.leaf / kInputs[i], kInputCaps[i], out.sha256[i], *data[i]);
        if (hr != S_OK) return hr;
    }
    out.snapshot = lease.Take();
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (...) { return E_FAIL; }

bool SamePcplPath(const DiskEvidence& evidence, const fs::path& path) noexcept
try {
    if (evidence.pcplPath.empty() || !path.is_absolute() || !PcplName(path.filename().native())) return false;
    return SameWin32Path(path, evidence.pcplPath);
} catch (...) { return false; }

HRESULT SealColdDisk(DiskEvidence& e, const fs::path& libraryPath) noexcept
try {
    if (e.leaf.empty() || e.snapshot != INVALID_HANDLE_VALUE ||
        !OrdinaryDirectory(e.leaf) || !OrdinaryDirectory(e.cacheDirectory) ||
        !libraryPath.is_absolute() || !PcplName(libraryPath.filename().native())) {
        return E_INVALIDARG;
    }
    const auto expected = e.cacheDirectory / libraryPath.filename();
    if (!SameWin32Path(libraryPath, expected)) return E_INVALIDARG;
    e.pcplPath = expected;
    File f(OpenInput(e.pcplPath));
    if (f.Get() == INVALID_HANDLE_VALUE) return LastError();
    Bytes pcpl;
    auto hr = ReadExact(f.Get(), kPcplCap, pcpl, &e.snapshotLastWrite);
    if (hr != S_OK) return hr;
    e.sha256[3] = Hash(pcpl);
    const std::array data{&e.vertex, &e.pixel, &e.root};
    for (std::size_t i = 0; i < data.size(); ++i) {
        hr = WriteStage(e.leaf / kInputs[i], kInputCaps[i], *data[i], e.sha256[i]);
        if (hr != S_OK) return hr;
    }
    fs::path found;
    return ExactLayout(e, found) && SamePcplPath(e, found) ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (...) { return E_FAIL; }

HRESULT VerifyWarmDisk(DiskEvidence& e) noexcept
try {
    fs::path found;
    if (e.snapshot == INVALID_HANDLE_VALUE || !ExactLayout(e, found) || !SamePcplPath(e, found)) {
        return E_INVALIDARG;
    }
    Bytes bytes;
    FILETIME lastWrite{};
    auto hr = ReadExact(e.snapshot, kPcplCap, bytes, &lastWrite);
    if (hr != S_OK || CompareFileTime(&lastWrite, &e.snapshotLastWrite) != 0 || Hash(bytes) != e.sha256[3]) {
        return FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    for (std::size_t i = 0; i < kInputs.size(); ++i) {
        hr = LoadStage(e.leaf / kInputs[i], kInputCaps[i], e.sha256[i], bytes);
        if (hr != S_OK) return hr;
    }
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (...) { return E_FAIL; }

} // namespace pc_compat::test_fixtures::graphics_mask_pair
