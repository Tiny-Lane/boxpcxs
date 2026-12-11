#include "ffx_xbox_pass_probe.h"

#include "../common/telemetry_file.h"

#include <cstring>
#include <filesystem>
#include <mutex>

namespace pc_compat::ffx_xbox {

bool ResolvePassProbeLogPath(std::wstring& outPath) noexcept try
{
    outPath.clear();
    auto hasNonEmptyEnabled = [](const wchar_t* name) noexcept -> bool {
        wchar_t val[128]{};
        const DWORD n = ::GetEnvironmentVariableW(name, val, static_cast<DWORD>(ARRAYSIZE(val)));
        if (n == 0u || n >= ARRAYSIZE(val)) {
            return false;
        }
        val[n] = L'\0';
        return _wcsicmp(val, L"0") != 0 && _wcsicmp(val, L"false") != 0 && _wcsicmp(val, L"off") != 0;
    };
    // Upstream D3D12 captures must not enable per-dispatch FFX logging.
    if (!hasNonEmptyEnabled(L"PC_COMPAT_FFX_PROBE_LOG")) {
        return false;
    }
    auto tryDirEnv = [](const wchar_t* name, std::wstring& dirOut) -> bool {
        wchar_t buf[512]{};
        const DWORD n = ::GetEnvironmentVariableW(name, buf, static_cast<DWORD>(ARRAYSIZE(buf)));
        if (n == 0u || n >= ARRAYSIZE(buf)) {
            return false;
        }
        DWORD trimmed = n;
        while (trimmed > 0u && (buf[trimmed - 1u] == L'\\' || buf[trimmed - 1u] == L'/')) {
            --trimmed;
        }
        if (trimmed == 0u) {
            return false;
        }
        buf[trimmed] = L'\0';
        if (trimmed < MAX_PATH) {
            static_cast<void>(::CreateDirectoryW(buf, nullptr));
        } else {
            std::error_code error;
            const auto extended = ExtendedWin32FilePath(buf, error);
            if (!error && !extended.empty()) {
                static_cast<void>(::CreateDirectoryW(extended.c_str(), nullptr));
            }
        }
        dirOut.assign(buf, trimmed);
        return true;
    };
    std::wstring dir;
    if (!tryDirEnv(L"PC_COMPAT_D3D12_PASS_PROBE_DIR", dir) &&
        !tryDirEnv(L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_DIR", dir) &&
        !tryDirEnv(L"PC_COMPAT_D3D12_CAPTURE_PRESENT_DIR", dir)) {
        wchar_t telBuf[512]{};
        const DWORD tn = ::GetEnvironmentVariableW(
            L"PC_COMPAT_TELEMETRY_FILE", telBuf, static_cast<DWORD>(ARRAYSIZE(telBuf)));
        if (tn > 0u && tn < ARRAYSIZE(telBuf)) {
            const std::filesystem::path p(std::wstring(telBuf, tn));
            const auto parent = p.parent_path();
            if (!parent.empty()) {
                dir = parent.wstring();
            }
        }
    }
    if (dir.empty()) {
        return false;
    }
    outPath = dir + L"\\ffx_dispatch_probe.log";
    return true;
} catch (...) {
    outPath.clear();
    return false;
}

void AppendPassProbeLogLine(const std::wstring& path, const char* line) noexcept
{
    if (path.empty() || !line || line[0] == '\0') {
        return;
    }
    static std::mutex s_probeLogMutex;
    std::lock_guard<std::mutex> lock(s_probeLogMutex);
    static_cast<void>(AppendTelemetryBytesToPath(path.c_str(), line, std::strlen(line)));
}

uint64_t ReadPassProbeTicks() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart > 0 ? static_cast<uint64_t>(li.QuadPart) : 0ull;
}

double PassProbeElapsedUs(uint64_t startTicks) noexcept
{
    const uint64_t endTicks = ReadPassProbeTicks();
    if (endTicks < startTicks) return 0.0;
    static const double kTicksToUs = []() noexcept -> double {
        LARGE_INTEGER freq{};
        ::QueryPerformanceFrequency(&freq);
        return freq.QuadPart > 0 ? (1000000.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    return static_cast<double>(endTicks - startTicks) * kTicksToUs;
}

} // namespace pc_compat::ffx_xbox
