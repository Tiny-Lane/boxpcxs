#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace pc_compat::test_fixtures::graphics_mask_pair {

struct DiskEvidence {
    DiskEvidence() noexcept = default;
    DiskEvidence(const DiskEvidence&) = delete;
    DiskEvidence& operator=(const DiskEvidence&) = delete;
    ~DiskEvidence() noexcept;

    std::filesystem::path leaf, cacheDirectory, pcplPath;
    std::vector<std::uint8_t> vertex, pixel, root;
    std::array<std::array<char, 65>, 4> sha256{};
    FILETIME snapshotLastWrite{};
    HANDLE snapshot = INVALID_HANDLE_VALUE; // Warm file lease; never grants write/delete access.
};

HRESULT PrepareColdDisk(const wchar_t* absoluteLeaf, DiskEvidence& out) noexcept;
HRESULT PrepareWarmDisk(const wchar_t* absoluteLeaf, std::span<wchar_t* const, 4> hex,
                        DiskEvidence& out) noexcept;
HRESULT SealColdDisk(DiskEvidence& evidence, const std::filesystem::path& libraryPath) noexcept;
HRESULT VerifyWarmDisk(DiskEvidence& evidence) noexcept;
[[nodiscard]] bool SamePcplPath(const DiskEvidence& evidence,
                               const std::filesystem::path& path) noexcept;

} // namespace pc_compat::test_fixtures::graphics_mask_pair
