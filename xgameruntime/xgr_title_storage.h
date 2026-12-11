#pragma once

#include "../common/pc_compat_config.h"
#include "../common/runtime_context.h"
#include "../common/win32_file_path.h"

namespace xgr {

inline constexpr std::size_t kMaxLocalPackageIdLength = 32;
using LocalPackageIdBuffer = wchar_t[kMaxLocalPackageIdLength + 1];

inline bool IsLocalPackageId(std::wstring_view id) noexcept
{
    if (id.empty() || id.size() > kMaxLocalPackageIdLength) return false;
    for (const wchar_t ch : id) {
        if (!((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
              (ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'-')) {
            return false;
        }
    }
    // DOS device names are special even beneath an ordinary directory.
    const auto startsWith = [id](std::wstring_view prefix) {
        return pc_compat::detail::EqualsIgnoreCaseWide(id.substr(0, prefix.size()), prefix);
    };
    if (id.size() == 3 && (startsWith(L"CON") || startsWith(L"PRN") ||
                           startsWith(L"AUX") || startsWith(L"NUL"))) return false;
    return !(id.size() == 4 && (startsWith(L"COM") || startsWith(L"LPT")) &&
             id[3] >= L'0' && id[3] <= L'9');
}

inline std::wstring_view ReadLocalPackageId(LocalPackageIdBuffer& buffer) noexcept
{
    const DWORD length = GetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ID", buffer, _countof(buffer));
    // On overflow Win32 returns the required size including NUL and leaves the buffer undefined.
    if (!length || length >= _countof(buffer)) return {};
    const std::wstring_view id(buffer, length);
    return IsLocalPackageId(id) ? id : std::wstring_view{};
}

// Validated local package IDs are ASCII. The caller reserves room for the terminator.
inline void CopyLocalPackageId(std::wstring_view id, char* output) noexcept
{
    for (const wchar_t ch : id) *output++ = static_cast<char>(ch);
    *output = '\0';
}

inline HRESULT ResolveTitleStorage(const wchar_t* overrideName, const wchar_t* leaf,
                                   const wchar_t* legacyLeaf, std::filesystem::path& path) noexcept
{
    try {
        std::wstring configured;
        if (pc_compat::detail::ReadEnvWide(overrideName, configured)) {
            path = configured;
            return S_OK;
        }
        std::wstring local;
        if (!pc_compat::detail::ReadEnvWide(L"LOCALAPPDATA", local)) {
            return HRESULT_FROM_WIN32(ERROR_ENVVAR_NOT_FOUND);
        }
        LocalPackageIdBuffer idBuffer;
        auto id = ReadLocalPackageId(idBuffer);
        const bool packaged = !id.empty();
        std::wstring fallbackId;
        if (!packaged) {
            // Keep direct launches isolated by executable name when there is no manifest ID.
            wchar_t title[32768];
            const DWORD len = pc_compat::runtime_context::TitlePath(title, _countof(title));
            if (!len || len >= _countof(title)) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
            fallbackId = L"_" + std::filesystem::path(std::wstring_view(title, len)).stem().wstring();
            id = fallbackId;
        }
        path = std::filesystem::path(local) / L"BoxPCXS" / id / leaf;
        std::wstring legacyRoot;
        // Only a manifest-owned work directory can be associated with this package.
        if (!packaged ||
            !pc_compat::detail::ReadEnvWide(L"PC_COMPAT_LEGACY_STORAGE_ROOT", legacyRoot)) {
            return S_OK;
        }
        std::error_code ec;
        const bool destinationExists = std::filesystem::exists(path, ec);
        if (ec) return HRESULT_FROM_WIN32(ec.value());
        if (destinationExists) return S_OK;
        const auto legacy = std::filesystem::path(legacyRoot) / legacyLeaf;
        const bool legacyExists = std::filesystem::is_directory(legacy, ec);
        if (!legacyExists && (!ec || ec == std::errc::no_such_file_or_directory)) return S_OK;
        if (ec) return HRESULT_FROM_WIN32(ec.value());

        // The source belongs to the old runner layout. Publish a complete copy only if
        // another launch has not already initialized the destination. Keep the source
        // for rollback, and never import a junction or symbolic link.
        const auto extendedLegacy = pc_compat::ExtendedWin32FilePath(legacy, ec);
        if (ec) return HRESULT_FROM_WIN32(ec.value());
        const auto target = pc_compat::ExtendedWin32FilePath(path, ec);
        if (ec) return HRESULT_FROM_WIN32(ec.value());
        const DWORD legacyAttributes = GetFileAttributesW(extendedLegacy.c_str());
        if (legacyAttributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
        if (legacyAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
        }
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) return HRESULT_FROM_WIN32(ec.value());
        const auto stage = target.parent_path() / (std::wstring(leaf) + L".migrate." +
            std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) +
            L"." + std::to_wstring(GetTickCount64()));
        if (!CreateDirectoryW(stage.c_str(), nullptr)) return HRESULT_FROM_WIN32(GetLastError());
        struct Cleanup {
            const std::filesystem::path& stage;
            ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(stage, ignored); }
        } cleanup{stage};
        for (auto it = std::filesystem::recursive_directory_iterator(extendedLegacy, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            const DWORD attributes = GetFileAttributesW(it->path().c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
            if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                if (attributes & FILE_ATTRIBUTE_DIRECTORY) it.disable_recursion_pending();
                continue;
            }
            const auto dest = stage / it->path().lexically_relative(extendedLegacy);
            if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
                std::filesystem::create_directory(dest, ec);
                if (ec) return HRESULT_FROM_WIN32(ec.value());
            } else if (it->path().filename() != L"__gs_lock" &&
                       !CopyFileW(it->path().c_str(), dest.c_str(), TRUE)) {
                return HRESULT_FROM_WIN32(GetLastError());
            }
        }
        if (ec) return HRESULT_FROM_WIN32(ec.value());
        if (MoveFileExW(stage.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) return S_OK;
        const DWORD error = GetLastError();
        return std::filesystem::is_directory(target, ec) ? S_OK : HRESULT_FROM_WIN32(error);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

} // namespace xgr
