#pragma once

#include <filesystem>
#include <system_error>

namespace pc_compat {

// Normalize before adding the prefix because extended Win32 paths bypass
// slash and dot-component normalization. Keep existing device paths intact.
[[nodiscard]] inline std::filesystem::path ExtendedWin32FilePath(
    std::filesystem::path path, std::error_code& error)
{
    error.clear();
    if (path.empty() || path.native().starts_with(L"\\\\?\\") ||
        path.native().starts_with(L"\\\\.\\")) {
        return path;
    }
    if (!path.is_absolute()) {
        path = std::filesystem::absolute(path, error);
        if (error) return {};
    }
    path = path.lexically_normal().make_preferred();
    const auto& name = path.native();
    if (name.starts_with(L"\\\\")) {
        return L"\\\\?\\UNC\\" + name.substr(2);
    }
    return L"\\\\?\\" + name;
}

} // namespace pc_compat
