#pragma once
#include <windows.h>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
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
using TitleArguments = std::span<wchar_t* const>;
std::wstring QuoteWindowsArgument(std::wstring_view argument);
void InitializeTitleRuntime() noexcept;
int LaunchExecutable(const std::filesystem::path& path, TitleArguments arguments);
int RunPreparedExecutable(TitleMapping& mapping, const std::filesystem::path& original,
                          const std::filesystem::path& prepared, TitleArguments arguments,
                          bool reuse = false);
}
