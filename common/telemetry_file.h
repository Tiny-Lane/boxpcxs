#pragma once

// Shared append-only telemetry file helper backed by PC_COMPAT_TELEMETRY_FILE.
// Pure C++20 + Win32 (kernel32 only), strict 7-bit ASCII, zero D3D12 imports.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <string_view>

namespace pc_compat {

namespace detail {

[[nodiscard]] inline bool WriteAllHandleBytes(
    HANDLE file, const void* data, size_t bytes) noexcept
{
    if (file == INVALID_HANDLE_VALUE || (!data && bytes != 0u)) {
        return false;
    }
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = bytes;
    while (remaining > 0u) {
        constexpr size_t kMaxChunk =
            static_cast<size_t>((std::numeric_limits<DWORD>::max)());
        const DWORD chunk = static_cast<DWORD>(
            (remaining < kMaxChunk) ? remaining : kMaxChunk);
        DWORD written = 0u;
        if (::WriteFile(file, ptr, chunk, &written, nullptr) == FALSE ||
            written == 0u) {
            return false;
        }
        ptr += written;
        remaining -= written;
    }
    return true;
}

} // namespace detail

// Resolves %PC_COMPAT_TELEMETRY_FILE% plus an optional wide suffix (e.g.
// L".descriptors.txt") into outPath (null-terminated). Returns false when the
// env var is unset/empty or the combined path does not fit in outPathChars.
[[nodiscard]] inline bool ResolveTelemetryFilePath(
    const wchar_t* suffix, wchar_t* outPath, size_t outPathChars) noexcept
{
    if (!outPath || outPathChars < 2u) {
        return false;
    }
    outPath[0] = L'\0';
    const size_t suffixLen = suffix ? std::wcslen(suffix) : 0u;
    if (suffixLen >= outPathChars - 1u) {
        return false;
    }
    const size_t envCap = outPathChars - suffixLen;
    constexpr size_t kMaxDword =
        static_cast<size_t>((std::numeric_limits<DWORD>::max)());
    if (envCap > kMaxDword) {
        return false;
    }
    const DWORD len = ::GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", outPath, static_cast<DWORD>(envCap));
    if (len == 0u || static_cast<size_t>(len) >= envCap) {
        outPath[0] = L'\0';
        return false;
    }
    if (suffixLen > 0u) {
        std::memcpy(outPath + len, suffix, (suffixLen + 1u) * sizeof(wchar_t));
    }
    return true;
}

// Appends raw bytes verbatim to %PC_COMPAT_TELEMETRY_FILE% (+ optional suffix).
// Opens with FILE_APPEND_DATA | OPEN_ALWAYS and closes immediately.
// Returns false if PC_COMPAT_TELEMETRY_FILE is unset or the write fails.
inline bool AppendTelemetryBytes(
    const wchar_t* suffix, const void* data, size_t bytes) noexcept
{
    if (bytes > 0u && !data) {
        return false;
    }
    wchar_t path[1024]{};
    if (!ResolveTelemetryFilePath(suffix, path, std::size(path))) {
        return false;
    }
    const HANDLE file = ::CreateFileW(
        path,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool ok = (bytes == 0u) || detail::WriteAllHandleBytes(file, data, bytes);
    ::CloseHandle(file);
    return ok;
}

// Appends text verbatim to %PC_COMPAT_TELEMETRY_FILE% (+ optional suffix).
inline bool AppendTelemetryFile(
    const wchar_t* suffix, std::string_view text) noexcept
{
    if (text.empty()) {
        return false;
    }
    return AppendTelemetryBytes(suffix, text.data(), text.size());
}

// Overload appending directly to %PC_COMPAT_TELEMETRY_FILE% with no suffix.
inline bool AppendTelemetryFile(std::string_view text) noexcept
{
    return AppendTelemetryFile(nullptr, text);
}

// Appends a single line to %PC_COMPAT_TELEMETRY_FILE% (+ optional suffix),
// adding a trailing '\n' if not already present (single CreateFileW call).
inline bool AppendTelemetryLine(
    const wchar_t* suffix, std::string_view line) noexcept
{
    if (line.empty()) {
        return false;
    }
    if (line.back() == '\n') {
        return AppendTelemetryBytes(suffix, line.data(), line.size());
    }
    wchar_t path[1024]{};
    if (!ResolveTelemetryFilePath(suffix, path, std::size(path))) {
        return false;
    }
    const HANDLE file = ::CreateFileW(
        path,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool ok = false;
    if (line.size() <= 1023u) {
        char buf[1024];
        std::memcpy(buf, line.data(), line.size());
        buf[line.size()] = '\n';
        ok = detail::WriteAllHandleBytes(file, buf, line.size() + 1u);
    } else {
        static constexpr char kNewline = '\n';
        ok = detail::WriteAllHandleBytes(file, line.data(), line.size()) &&
             detail::WriteAllHandleBytes(file, &kNewline, 1u);
    }
    ::CloseHandle(file);
    return ok;
}

} // namespace pc_compat
