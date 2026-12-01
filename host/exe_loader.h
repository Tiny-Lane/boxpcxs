#pragma once
#include <windows.h>
#include <filesystem>
#include <string>
#include <atomic>

namespace boxpcxs::host {

// The process has one title image; keep its registered path and module
// valid until termination (including TLS callbacks during process detach).
struct TitleMapping {
    std::wstring mappedPath;
    std::wstring originalPath;
    std::atomic<HMODULE> module{nullptr};
    HMODULE Load(const std::filesystem::path& source,
                 const std::filesystem::path& original = {});
    HMODULE Query() const noexcept;
    DWORD QueryPath(wchar_t* buffer, DWORD capacity) const noexcept;
};

int InspectImage(const std::filesystem::path& path);
int PrepareExecutableFile(const std::filesystem::path& source, const std::filesystem::path& destination);
int LaunchExecutable(const std::filesystem::path& path);
int RunPreparedExecutable(TitleMapping& mapping, const std::filesystem::path& original,
                          const std::filesystem::path& prepared);
}
