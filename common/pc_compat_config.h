#pragma once

// Shared header-only runtime configuration for pc_compat modules
// (xgameruntime, d3d12_xs, xmem, upscaler bridges, HUD overlay).
// Pure C++20 + Win32 (kernel32 only), strict 7-bit ASCII, zero D3D12 imports.

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace pc_compat {

enum class ConsoleProfile : std::uint32_t
{
    XSX = 0, // Xbox Series X (Anaconda, 16 GiB)
    XSS = 1, // Xbox Series S (Lockhart, 10 GiB)
};

// Matches official Microsoft GDK XSystemDeviceType enum values.
enum class XSystemDeviceTypeValue : std::uint32_t
{
    Unknown = 0,
    Pc = 1,
    XboxOne = 2,
    XboxOneS = 3,
    XboxOneX = 4,
    XboxOneXDevkit = 5,
    XboxScarlettLockhart = 6,
    XboxScarlettAnaconda = 7,
    XboxScarlettDevkit = 8,
};

enum class UpscalerMode : std::uint32_t
{
    Off = 0,
    FSR = 1,
};

enum class UpscalerQuality : std::uint32_t
{
    Native = 0,
    Quality = 1,
    Balanced = 2,
    Performance = 3,
    UltraPerformance = 4,
};

enum class MenuPrewarmMode : std::uint32_t
{
    Auto = 0,
    On = 1,
    Off = 2,
    ColdOnly = 3,
};

struct ConsoleHardwareSpecs
{
    ConsoleProfile profile;
    XSystemDeviceTypeValue deviceType;
    std::uint32_t consoleModeRegValue; // HKLM\...\OEM\ConsoleMode DWORD
    std::uint64_t totalMemoryBytes;
    std::uint64_t titleMemoryBytes;
    std::uint32_t gpuComputeUnits;
    std::uint32_t defaultRenderWidth;
    std::uint32_t defaultRenderHeight;
    const char* profileName;
    const char* codename;
    const char* analyticsFamily;
    const char* analyticsForm;
};

struct RuntimeConfig
{
    // Console profile (requires restart to take full effect across memory/device init).
    ConsoleProfile consoleProfile = ConsoleProfile::XSS;

    // Upscaler selection.
    UpscalerMode upscalerMode = UpscalerMode::Off;
    UpscalerQuality upscalerQuality = UpscalerQuality::Quality;

    // Runtime HUD overlay toggles.
    bool overlayEnabled = true;
    bool overlayShowPerfGraph = true;
    bool overlayShowCpuGpu = true;
    bool overlayShowDraws = true;
    bool overlayShowVram = true;
    bool overlayShowProcessMem = true;
    bool overlayShowUmaStats = true;
    bool overlayShowUpscaler = true;
    bool overlayShowConsoleProfile = true;

    // Startup/menu PSO prewarm hold policy (auto | on | off | cold_only).
    MenuPrewarmMode menuPrewarmMode = MenuPrewarmMode::Auto;
};

inline constexpr ConsoleHardwareSpecs GetConsoleHardwareSpecs(ConsoleProfile profile) noexcept
{
    if (profile == ConsoleProfile::XSS) {
        return ConsoleHardwareSpecs{
            ConsoleProfile::XSS,
            XSystemDeviceTypeValue::XboxScarlettLockhart,
            0x60u,
            10ULL * 1024ULL * 1024ULL * 1024ULL,
            8ULL * 1024ULL * 1024ULL * 1024ULL,
            20u,
            1280u,
            720u,
            "XSS",
            "Lockhart",
            "Windows.Xbox",
            "Xbox Series S",
        };
    }
    return ConsoleHardwareSpecs{
        ConsoleProfile::XSX,
        XSystemDeviceTypeValue::XboxScarlettAnaconda,
        0x64u,
        16ULL * 1024ULL * 1024ULL * 1024ULL,
        13824ULL * 1024ULL * 1024ULL,
        52u,
        3840u,
        2160u,
        "XSX",
        "Anaconda",
        "Windows.Xbox",
        "Xbox Series X",
    };
}

inline constexpr const char* ConsoleProfileToString(ConsoleProfile profile) noexcept
{
    return (profile == ConsoleProfile::XSS) ? "XSS" : "XSX";
}

inline constexpr const char* UpscalerModeToString(UpscalerMode mode) noexcept
{
    switch (mode) {
    case UpscalerMode::FSR:
        return "FSR";
    case UpscalerMode::Off:
    default:
        return "Off";
    }
}

inline constexpr const char* UpscalerQualityToString(UpscalerQuality quality) noexcept
{
    switch (quality) {
    case UpscalerQuality::Native:
        return "Native";
    case UpscalerQuality::Quality:
        return "Quality";
    case UpscalerQuality::Balanced:
        return "Balanced";
    case UpscalerQuality::Performance:
        return "Performance";
    case UpscalerQuality::UltraPerformance:
        return "UltraPerformance";
    default:
        return "Quality";
    }
}

inline constexpr const char* MenuPrewarmModeToString(MenuPrewarmMode mode) noexcept
{
    switch (mode) {
    case MenuPrewarmMode::On:
        return "On";
    case MenuPrewarmMode::Off:
        return "Off";
    case MenuPrewarmMode::ColdOnly:
        return "ColdOnly";
    case MenuPrewarmMode::Auto:
    default:
        return "Auto";
    }
}

inline constexpr float GetUpscalerScaleFactor(UpscalerQuality quality) noexcept
{
    switch (quality) {
    case UpscalerQuality::Native:
        return 1.0f;
    case UpscalerQuality::Quality:
        return 1.5f;
    case UpscalerQuality::Balanced:
        return 1.7f;
    case UpscalerQuality::Performance:
        return 2.0f;
    case UpscalerQuality::UltraPerformance:
        return 3.0f;
    default:
        return 1.5f;
    }
}

namespace detail {

inline char AsciiLower(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline wchar_t WideAsciiLower(wchar_t c) noexcept
{
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) {
            return false;
        }
    }
    return true;
}

inline bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (WideAsciiLower(a[i]) != WideAsciiLower(b[i])) {
            return false;
        }
    }
    return true;
}

inline std::string_view TrimAscii(std::string_view s) noexcept
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' ||
                          s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                          s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

template <class OnEntry>
inline void ForEachIniEntry(
    std::string_view content,
    bool stripInlineComments,
    OnEntry&& onEntry)
{
    if (content.starts_with("\xEF\xBB\xBF")) {
        content.remove_prefix(3);
    }
    std::string_view currentSection{};
    std::size_t pos = 0;
    while (pos < content.size()) {
        std::size_t end = content.find('\n', pos);
        if (end == std::string_view::npos) {
            end = content.size();
        }
        const std::string_view line = TrimAscii(content.substr(pos, end - pos));
        pos = (end < content.size()) ? (end + 1) : content.size();

        if (line.empty() || line.front() == '#' || line.front() == ';') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            currentSection = TrimAscii(line.substr(1, line.size() - 2));
            continue;
        }
        if (line.front() == '[') {
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string_view key = TrimAscii(line.substr(0, eq));
        std::string_view val = line.substr(eq + 1);
        if (stripInlineComments) {
            const std::size_t commentPos = val.find_first_of("#;");
            if (commentPos != std::string_view::npos) {
                val = val.substr(0, commentPos);
            }
        }
        val = TrimAscii(val);
        onEntry(currentSection, key, val);
    }
}

} // namespace detail

inline bool ParseConsoleProfile(std::string_view text, ConsoleProfile& outProfile) noexcept
{
    const std::string_view t = detail::TrimAscii(text);
    if (detail::EqualsIgnoreCaseAscii(t, "XSX") ||
        detail::EqualsIgnoreCaseAscii(t, "Anaconda") ||
        detail::EqualsIgnoreCaseAscii(t, "XboxSeriesX") ||
        detail::EqualsIgnoreCaseAscii(t, "XboxScarlettAnaconda") ||
        t == "7") {
        outProfile = ConsoleProfile::XSX;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(t, "XSS") ||
        detail::EqualsIgnoreCaseAscii(t, "Lockhart") ||
        detail::EqualsIgnoreCaseAscii(t, "XboxSeriesS") ||
        detail::EqualsIgnoreCaseAscii(t, "XboxScarlettLockhart") ||
        t == "6") {
        outProfile = ConsoleProfile::XSS;
        return true;
    }
    return false;
}

inline bool ParseUpscalerMode(std::string_view text, UpscalerMode& outMode) noexcept
{
    const std::string_view t = detail::TrimAscii(text);
    if (detail::EqualsIgnoreCaseAscii(t, "Off") ||
        detail::EqualsIgnoreCaseAscii(t, "None") || t == "0") {
        outMode = UpscalerMode::Off;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(t, "FSR") || t == "1") {
        outMode = UpscalerMode::FSR;
        return true;
    }
    outMode = UpscalerMode::Off;
    return false;
}

inline bool ParseUpscalerQuality(std::string_view text, UpscalerQuality& outQuality) noexcept
{
    const std::string_view t = detail::TrimAscii(text);
    if (detail::EqualsIgnoreCaseAscii(t, "Native") || t == "0") {
        outQuality = UpscalerQuality::Native;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(t, "Quality") || t == "1") {
        outQuality = UpscalerQuality::Quality;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(t, "Balanced") || t == "2") {
        outQuality = UpscalerQuality::Balanced;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(t, "Performance") || t == "3") {
        outQuality = UpscalerQuality::Performance;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(t, "UltraPerformance") ||
        detail::EqualsIgnoreCaseAscii(t, "Ultra_Performance") || t == "4") {
        outQuality = UpscalerQuality::UltraPerformance;
        return true;
    }
    return false;
}

inline bool ParseBoolValue(std::string_view text, bool& outValue) noexcept
{
    const std::string_view t = detail::TrimAscii(text);
    if (t == "1" || detail::EqualsIgnoreCaseAscii(t, "true") ||
        detail::EqualsIgnoreCaseAscii(t, "yes") || detail::EqualsIgnoreCaseAscii(t, "on")) {
        outValue = true;
        return true;
    }
    if (t == "0" || detail::EqualsIgnoreCaseAscii(t, "false") ||
        detail::EqualsIgnoreCaseAscii(t, "no") || detail::EqualsIgnoreCaseAscii(t, "off")) {
        outValue = false;
        return true;
    }
    return false;
}

inline bool ParseMenuPrewarmMode(std::string_view raw, MenuPrewarmMode& out) noexcept
{
    const std::string_view trimmed = detail::TrimAscii(raw);
    if (trimmed.empty()) {
        return false;
    }
    if (detail::EqualsIgnoreCaseAscii(trimmed, "auto")) {
        out = MenuPrewarmMode::Auto;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(trimmed, "1") ||
        detail::EqualsIgnoreCaseAscii(trimmed, "on") ||
        detail::EqualsIgnoreCaseAscii(trimmed, "true") ||
        detail::EqualsIgnoreCaseAscii(trimmed, "yes")) {
        out = MenuPrewarmMode::On;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(trimmed, "0") ||
        detail::EqualsIgnoreCaseAscii(trimmed, "off") ||
        detail::EqualsIgnoreCaseAscii(trimmed, "false") ||
        detail::EqualsIgnoreCaseAscii(trimmed, "no")) {
        out = MenuPrewarmMode::Off;
        return true;
    }
    if (detail::EqualsIgnoreCaseAscii(trimmed, "cold_only") ||
        detail::EqualsIgnoreCaseAscii(trimmed, "coldonly") ||
        detail::EqualsIgnoreCaseAscii(trimmed, "cold")) {
        out = MenuPrewarmMode::ColdOnly;
        return true;
    }
    return false;
}

namespace detail {

struct ScopedSrwShared
{
    SRWLOCK* lock = nullptr;
    explicit ScopedSrwShared(SRWLOCK& l) noexcept
        : lock(&l)
    {
        AcquireSRWLockShared(lock);
    }
    ~ScopedSrwShared() noexcept
    {
        if (lock) {
            ReleaseSRWLockShared(lock);
        }
    }
    ScopedSrwShared(const ScopedSrwShared&) = delete;
    ScopedSrwShared& operator=(const ScopedSrwShared&) = delete;
};

struct ScopedSrwExclusive
{
    SRWLOCK* lock = nullptr;
    explicit ScopedSrwExclusive(SRWLOCK& l) noexcept
        : lock(&l)
    {
        AcquireSRWLockExclusive(lock);
    }
    ~ScopedSrwExclusive() noexcept
    {
        if (lock) {
            ReleaseSRWLockExclusive(lock);
        }
    }
    ScopedSrwExclusive(const ScopedSrwExclusive&) = delete;
    ScopedSrwExclusive& operator=(const ScopedSrwExclusive&) = delete;
};

struct ScopedWinHandle
{
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit ScopedWinHandle(HANDLE h) noexcept
        : handle(h)
    {
    }
    ~ScopedWinHandle() noexcept
    {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
            CloseHandle(handle);
        }
    }
    void Reset() noexcept
    {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
};

inline std::string WideToAsciiLossy(std::wstring_view w)
{
    std::string out;
    try {
        out.reserve(w.size());
        for (wchar_t ch : w) {
            out.push_back((ch >= 0 && ch <= 0x7F) ? static_cast<char>(ch) : '?');
        }
    } catch (...) {
        out.clear();
    }
    return out;
}

inline bool ReadEnvWide(const wchar_t* name, std::wstring& outValue)
{
    outValue.clear();
    if (!name || name[0] == L'\0') {
        return false;
    }
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed <= 1) {
        return false;
    }
    try {
        outValue.resize(needed - 1);
        const DWORD written = GetEnvironmentVariableW(name, outValue.data(), needed);
        if (written == 0 || written >= needed) {
            outValue.clear();
            return false;
        }
        outValue.resize(written);
        return true;
    } catch (...) {
        outValue.clear();
        return false;
    }
}

inline bool ReadUpscalerModeEnvOverride(std::string& outValue) noexcept
{
    std::wstring raw;
    if (!ReadEnvWide(L"PC_COMPAT_UPSCALER_MODE", raw)) return false;
    outValue = WideToAsciiLossy(raw);
    // Auto on the launch command line leaves the persisted mode in control.
    return !EqualsIgnoreCaseAscii(TrimAscii(outValue), "Auto");
}

inline bool DirectoryExistsW(const std::wstring& path) noexcept
{
    if (path.empty()) {
        return false;
    }
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

inline std::wstring ParentDirW(const std::wstring& path)
{
    if (path.empty()) {
        return {};
    }
    std::size_t end = path.size();
    while (end > 0 && (path[end - 1] == L'\\' || path[end - 1] == L'/')) {
        --end;
    }
    if (end == 0) {
        return {};
    }
    if (end <= 2 && path.size() >= 2 && path[1] == L':') {
        return {};
    }
    try {
        const std::size_t sep = path.find_last_of(L"\\/", end - 1);
        if (sep == std::wstring::npos) {
            return {};
        }
        if (sep == 2 && path[1] == L':') {
            return path.substr(0, 3);
        }
        return path.substr(0, sep);
    } catch (...) {
        return {};
    }
}

inline bool EnsureDirectoryChainW(const std::wstring& dir)
{
    if (dir.empty()) {
        return false;
    }
    if (DirectoryExistsW(dir)) {
        return true;
    }
    try {
        const std::wstring parent = ParentDirW(dir);
        if (!parent.empty() && parent != dir) {
            if (!EnsureDirectoryChainW(parent)) {
                return false;
            }
        }
        if (CreateDirectoryW(dir.c_str(), nullptr) != 0) {
            return true;
        }
        return GetLastError() == ERROR_ALREADY_EXISTS && DirectoryExistsW(dir);
    } catch (...) {
        return false;
    }
}

} // namespace detail

inline std::wstring ResolveConfigFilePath()
{
    try {
        std::wstring overridePath;
        if (detail::ReadEnvWide(L"PC_COMPAT_CONFIG_PATH", overridePath) && !overridePath.empty()) {
            return overridePath;
        }
        std::wstring rootOverride;
        if (detail::ReadEnvWide(L"PC_COMPAT_ROOT", rootOverride) && !rootOverride.empty()) {
            while (!rootOverride.empty() &&
                   (rootOverride.back() == L'\\' || rootOverride.back() == L'/')) {
                rootOverride.pop_back();
            }
            return rootOverride + L"\\config\\pc_compat_settings.ini";
        }

        // Only the title launcher can select an owner for persisted settings.
        return {};
    } catch (...) {
        return {};
    }
}

inline bool HasConsoleProfileEnvOverride(ConsoleProfile* outProfile = nullptr)
{
    try {
        std::wstring raw;
        if (!detail::ReadEnvWide(L"PC_COMPAT_CONSOLE_PROFILE", raw) || raw.empty()) {
            return false;
        }
        ConsoleProfile parsed = ConsoleProfile::XSX;
        if (!ParseConsoleProfile(detail::WideToAsciiLossy(raw), parsed)) {
            return false;
        }
        if (outProfile) {
            *outProfile = parsed;
        }
        return true;
    } catch (...) {
        return false;
    }
}

inline void ApplyEnvOverrides(RuntimeConfig& cfg)
{
    try {
        ConsoleProfile envProfile = cfg.consoleProfile;
        if (HasConsoleProfileEnvOverride(&envProfile)) {
            cfg.consoleProfile = envProfile;
        }
        std::string modeOverride;
        if (detail::ReadUpscalerModeEnvOverride(modeOverride)) {
            (void)ParseUpscalerMode(modeOverride, cfg.upscalerMode);
        }
        std::wstring raw;
        if (detail::ReadEnvWide(L"PC_COMPAT_UPSCALER_QUALITY", raw)) {
            UpscalerQuality quality = cfg.upscalerQuality;
            if (ParseUpscalerQuality(detail::WideToAsciiLossy(raw), quality)) {
                cfg.upscalerQuality = quality;
            }
        }
        if (detail::ReadEnvWide(L"PC_COMPAT_OVERLAY_ENABLED", raw)) {
            bool enabled = cfg.overlayEnabled;
            if (ParseBoolValue(detail::WideToAsciiLossy(raw), enabled)) {
                cfg.overlayEnabled = enabled;
            }
        }
        if (detail::ReadEnvWide(L"PC_COMPAT_D3D12_MENU_PREWARM", raw)) {
            MenuPrewarmMode mode = cfg.menuPrewarmMode;
            if (ParseMenuPrewarmMode(detail::WideToAsciiLossy(raw), mode)) {
                cfg.menuPrewarmMode = mode;
            }
        }
    } catch (...) {
    }
}

inline std::string SerializeConfigIni(const RuntimeConfig& cfg, bool saveUpscaler = true)
{
    try {
        char upscaler[128]{};
        if (saveUpscaler) {
            std::snprintf(upscaler, sizeof(upscaler),
                "[Upscaler]\r\nupscalerMode=%s\r\nupscalerQuality=%s\r\n\r\n",
                UpscalerModeToString(cfg.upscalerMode), UpscalerQualityToString(cfg.upscalerQuality));
        }
        char buf[1280]{};
        const int n = std::snprintf(
            buf, sizeof(buf),
            "# pc_compat runtime settings (auto-generated)\r\n"
            "[Console]\r\n"
            "consoleProfile=%s\r\n"
            "\r\n"
            "%s"
            "[Overlay]\r\n"
            "overlayEnabled=%d\r\n"
            "overlayShowPerfGraph=%d\r\n"
            "overlayShowCpuGpu=%d\r\n"
            "overlayShowDraws=%d\r\n"
            "overlayShowVram=%d\r\n"
            "overlayShowProcessMem=%d\r\n"
            "overlayShowUmaStats=%d\r\n"
            "overlayShowUpscaler=%d\r\n"
            "overlayShowConsoleProfile=%d\r\n"
            "\r\n"
            "[ShaderPrewarm]\r\n"
            "menuPrewarmMode=%s\r\n",
            ConsoleProfileToString(cfg.consoleProfile),
            upscaler,
            cfg.overlayEnabled ? 1 : 0,
            cfg.overlayShowPerfGraph ? 1 : 0,
            cfg.overlayShowCpuGpu ? 1 : 0,
            cfg.overlayShowDraws ? 1 : 0,
            cfg.overlayShowVram ? 1 : 0,
            cfg.overlayShowProcessMem ? 1 : 0,
            cfg.overlayShowUmaStats ? 1 : 0,
            cfg.overlayShowUpscaler ? 1 : 0,
            cfg.overlayShowConsoleProfile ? 1 : 0,
            MenuPrewarmModeToString(cfg.menuPrewarmMode));
        if (n <= 0) {
            return {};
        }
        const std::size_t len =
            (static_cast<std::size_t>(n) < sizeof(buf)) ? static_cast<std::size_t>(n) : (sizeof(buf) - 1);
        return std::string(buf, len);
    } catch (...) {
        return {};
    }
}

inline void ParseConfigIni(std::string_view content, RuntimeConfig& cfg) noexcept
{
    detail::ForEachIniEntry(
        content, true,
        [&](std::string_view, std::string_view key, std::string_view val) noexcept {
            if (detail::EqualsIgnoreCaseAscii(key, "consoleProfile")) {
                ConsoleProfile p = cfg.consoleProfile;
                if (ParseConsoleProfile(val, p)) {
                    cfg.consoleProfile = p;
                }
            } else if (detail::EqualsIgnoreCaseAscii(key, "upscalerMode")) {
                (void)ParseUpscalerMode(val, cfg.upscalerMode);
            } else if (detail::EqualsIgnoreCaseAscii(key, "upscalerQuality")) {
                UpscalerQuality q = cfg.upscalerQuality;
                if (ParseUpscalerQuality(val, q)) {
                    cfg.upscalerQuality = q;
                }
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayEnabled")) {
                (void)ParseBoolValue(val, cfg.overlayEnabled);
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayShowPerfGraph")) {
                (void)ParseBoolValue(val, cfg.overlayShowPerfGraph);
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayShowCpuGpu")) {
                (void)ParseBoolValue(val, cfg.overlayShowCpuGpu);
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayShowDraws")) {
                (void)ParseBoolValue(val, cfg.overlayShowDraws);
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayShowVram")) {
                (void)ParseBoolValue(val, cfg.overlayShowVram);
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayShowProcessMem")) {
                (void)ParseBoolValue(val, cfg.overlayShowProcessMem);
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayShowUmaStats")) {
                (void)ParseBoolValue(val, cfg.overlayShowUmaStats);
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayShowUpscaler")) {
                (void)ParseBoolValue(val, cfg.overlayShowUpscaler);
            } else if (detail::EqualsIgnoreCaseAscii(key, "overlayShowConsoleProfile")) {
                (void)ParseBoolValue(val, cfg.overlayShowConsoleProfile);
            } else if (detail::EqualsIgnoreCaseAscii(key, "menuPrewarmMode")) {
                MenuPrewarmMode mode = cfg.menuPrewarmMode;
                if (ParseMenuPrewarmMode(val, mode)) {
                    cfg.menuPrewarmMode = mode;
                }
            }
        });
}

namespace detail {

// Absence is valid for a first save. An unreadable existing file must never be replaced.
inline bool ReadConfigIniFile(const std::wstring& path, std::string& content, bool& exists)
{
    content.clear();
    exists = false;
    if (path.empty()) return true;
    ScopedWinHandle file(CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    exists = true;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.handle, &size) || size.QuadPart < 0 || size.QuadPart > 1024LL * 1024LL) {
        return false;
    }
    content.resize(static_cast<std::size_t>(size.QuadPart));
    DWORD offset = 0;
    while (offset < content.size()) {
        DWORD count = 0;
        if (!ReadFile(file.handle, content.data() + offset,
                      static_cast<DWORD>(content.size() - offset), &count, nullptr) || count == 0) {
            return false;
        }
        offset += count;
    }
    return true;
}

inline std::string MergeConfigIni(std::string_view existing, std::string_view changes)
{
    if (existing.empty()) return std::string(changes);
    struct Entry {
        std::string_view section, key, value;
        bool written = false;
    };
    std::vector<Entry> entries;
    ForEachIniEntry(changes, false, [&](auto section, auto key, auto value) {
        entries.push_back({section, key, value});
    });
    const std::size_t firstNewline = existing.find('\n');
    const std::string_view eol = firstNewline != std::string_view::npos &&
        firstNewline > 0 && existing[firstNewline - 1] != '\r' ? "\n" : "\r\n";
    std::string result;
    result.reserve(existing.size() + changes.size());
    if (existing.starts_with("\xEF\xBB\xBF")) {
        result.append(existing.substr(0, 3));
        existing.remove_prefix(3);
    }
    const auto endLine = [&] {
        if (!result.empty() && result.back() != '\n') result.append(eol);
    };
    const auto appendMissingKeys = [&](std::string_view section) {
        for (auto& entry : entries) {
            if (!entry.written && EqualsIgnoreCaseAscii(entry.section, section)) {
                endLine();
                result.append(entry.key).append("=").append(entry.value).append(eol);
                entry.written = true;
            }
        }
    };

    std::string_view section;
    while (!existing.empty()) {
        const auto newline = existing.find('\n');
        const auto length = newline == std::string_view::npos ? existing.size() : newline + 1;
        const auto raw = existing.substr(0, length);
        existing.remove_prefix(length);
        const auto line = TrimAscii(raw);
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            appendMissingKeys(section);
            section = TrimAscii(line.substr(1, line.size() - 2));
        } else if (!line.empty() && line.front() != '#' && line.front() != ';') {
            const auto eq = line.find('=');
            if (eq != std::string_view::npos) {
                const auto key = TrimAscii(line.substr(0, eq));
                bool managed = false;
                for (auto& entry : entries) {
                    if (!EqualsIgnoreCaseAscii(section, entry.section) ||
                        !EqualsIgnoreCaseAscii(key, entry.key)) continue;
                    const auto rhs = line.substr(eq + 1);
                    const auto value = TrimAscii(rhs.substr(0, rhs.find_first_of("#;")));
                    const auto offset = static_cast<std::size_t>(value.data() - raw.data());
                    result.append(raw.substr(0, offset)).append(entry.value);
                    result.append(raw.substr(offset + value.size()));
                    entry.written = true;
                    managed = true;
                    break;
                }
                // The replacement above already copied the line, including comments and EOL.
                if (managed) continue;
            }
        }
        result.append(raw);
    }
    appendMissingKeys(section);
    for (const auto& entry : entries) {
        if (entry.written) continue;
        endLine();
        result.append(eol).append("[").append(entry.section).append("]").append(eol);
        appendMissingKeys(entry.section);
    }
    return result;
}

} // namespace detail

inline bool SaveConfigIni(std::string_view changes, const std::wstring* customPath = nullptr)
{
    try {
        const std::wstring targetPath =
            (customPath && !customPath->empty()) ? *customPath : ResolveConfigFilePath();
        if (targetPath.empty()) {
            return false;
        }
        const std::wstring parentDir = detail::ParentDirW(targetPath);
        if (!parentDir.empty() && !detail::EnsureDirectoryChainW(parentDir)) {
            return false;
        }

        if (changes.empty()) {
            return false;
        }
        // All runtime DLLs merge under the same process-scoped mutex. Lock the entire
        // read/modify/replace transaction so simultaneous writes retain both sets of keys.
        const std::wstring mutexName = L"Local\\BoxPcXs.RuntimeConfig." + std::to_wstring(GetCurrentProcessId());
        detail::ScopedWinHandle mutex(CreateMutexW(nullptr, FALSE, mutexName.c_str()));
        if (!mutex.handle) return false;
        const DWORD wait = WaitForSingleObject(mutex.handle, INFINITE);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) return false;
        struct MutexRelease {
            HANDLE handle;
            ~MutexRelease() { ReleaseMutex(handle); }
        } release{mutex.handle};
        std::string existing;
        bool exists = false;
        if (!detail::ReadConfigIniFile(targetPath, existing, exists)) return false;
        const std::string payload = detail::MergeConfigIni(existing, changes);
        if (payload.size() > 1024u * 1024u) return false;

        static volatile LONG s_saveSeq = 0;
        const LONG seq = InterlockedIncrement(&s_saveSeq);
        wchar_t suffix[96]{};
        const int suffixLen = std::swprintf(
            suffix, std::size(suffix), L".tmp.%lu.%lu.%ld",
            static_cast<unsigned long>(GetCurrentProcessId()),
            static_cast<unsigned long>(GetCurrentThreadId()), seq);
        if (suffixLen <= 0 || static_cast<std::size_t>(suffixLen) >= std::size(suffix)) {
            return false;
        }
        const std::wstring tmpPath = targetPath + suffix;

        detail::ScopedWinHandle file(CreateFileW(
            tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr));
        if (file.handle == INVALID_HANDLE_VALUE) {
            return false;
        }

        DWORD totalWritten = 0;
        const DWORD totalBytes = static_cast<DWORD>(payload.size());
        bool writeOk = true;
        while (totalWritten < totalBytes) {
            DWORD chunkWritten = 0;
            if (WriteFile(file.handle, payload.data() + totalWritten, totalBytes - totalWritten,
                          &chunkWritten, nullptr) == 0 ||
                chunkWritten == 0) {
                writeOk = false;
                break;
            }
            totalWritten += chunkWritten;
        }
        if (writeOk) {
            writeOk = FlushFileBuffers(file.handle) != FALSE;
        }
        file.Reset();

        if (!writeOk) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }
        if (MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

inline bool SaveConfig(const RuntimeConfig& cfg, const std::wstring* customPath = nullptr,
                       bool saveUpscaler = true)
{
    return SaveConfigIni(SerializeConfigIni(cfg, saveUpscaler), customPath);
}

inline bool LoadConfig(RuntimeConfig& outConfig, const std::wstring* customPath = nullptr,
                       bool applyEnvOverrides = true)
{
    outConfig = RuntimeConfig{};
    try {
        const std::wstring targetPath =
            (customPath && !customPath->empty()) ? *customPath : ResolveConfigFilePath();

        std::string content;
        bool exists = false;
        const bool loadedFromDisk = detail::ReadConfigIniFile(targetPath, content, exists) && exists;
        if (loadedFromDisk) ParseConfigIni(content, outConfig);

        if (applyEnvOverrides) {
            ApplyEnvOverrides(outConfig);
        }
        return loadedFromDisk;
    } catch (...) {
        if (applyEnvOverrides) {
            ApplyEnvOverrides(outConfig);
        }
        return false;
    }
}

inline RuntimeConfig LoadConfigOrDefault(const std::wstring* customPath = nullptr,
                                         bool applyEnvOverrides = true)
{
    RuntimeConfig cfg{};
    (void)LoadConfig(cfg, customPath, applyEnvOverrides);
    return cfg;
}

namespace detail {

struct ConfigStoreState
{
    SRWLOCK lock = SRWLOCK_INIT;
    bool initialized = false;
    RuntimeConfig cached{};
};

inline ConfigStoreState& GetConfigStore() noexcept
{
    static ConfigStoreState s_store{};
    return s_store;
}

} // namespace detail

inline RuntimeConfig GetRuntimeConfig()
{
    auto& store = detail::GetConfigStore();
    {
        detail::ScopedSrwShared sharedLock(store.lock);
        if (store.initialized) return store.cached;
    }
    detail::ScopedSrwExclusive exclusiveLock(store.lock);
    if (!store.initialized) {
        store.cached = LoadConfigOrDefault();
        store.initialized = true;
    }
    return store.cached;
}

inline bool UpdateRuntimeConfig(const RuntimeConfig& cfg, bool saveToDisk = true,
                                const std::wstring* customPath = nullptr, bool saveUpscaler = true)
{
    try {
        auto& store = detail::GetConfigStore();
        detail::ScopedSrwExclusive exclusiveLock(store.lock);
        store.cached = cfg;
        store.initialized = true;
        if (saveToDisk) {
            return SaveConfig(cfg, customPath, saveUpscaler);
        }
        return true;
    } catch (...) {
        return false;
    }
}

inline ConsoleProfile GetActiveConsoleProfile() noexcept
{
    // Hardware identity is fixed after first use. F1 profile changes take effect on restart.
    static const ConsoleProfile profile = GetRuntimeConfig().consoleProfile;
    return profile;
}

inline ConsoleHardwareSpecs GetActiveConsoleHardwareSpecs()
{
    return GetConsoleHardwareSpecs(GetActiveConsoleProfile());
}

[[nodiscard]] inline bool IsBenchmarkUpscalerLockedOff() noexcept
{
    // Startup diagnostics accept precisely one character and stay fixed in each DLL.
    static const bool locked = [] {
        wchar_t value[2]{};
        return ::GetEnvironmentVariableW(L"PC_COMPAT_BENCHMARK_UPSCALER_OFF", value, 2u) == 1u &&
               value[0] == L'1';
    }();
    return locked;
}

// Shared Win32 environment-variable helpers so modules do not duplicate raw
// GetEnvironmentVariableW boilerplate for common runtime switches.
[[nodiscard]] inline bool ReadEnvBoolFlag(const wchar_t* name, bool defaultValue = false) noexcept
{
    if (!name || !*name) {
        return defaultValue;
    }
    const DWORD savedError = GetLastError();
    wchar_t buf[16]{};
    const DWORD len = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    SetLastError(savedError);
    if (len == 0u || len >= std::size(buf)) {
        return defaultValue;
    }
    if (buf[0] == L'0' && buf[1] == L'\0') {
        return false;
    }
    if (buf[0] == L'1' && buf[1] == L'\0') {
        return true;
    }
    if (_wcsicmp(buf, L"false") == 0 || _wcsicmp(buf, L"off") == 0 || _wcsicmp(buf, L"no") == 0) {
        return false;
    }
    if (_wcsicmp(buf, L"true") == 0 || _wcsicmp(buf, L"on") == 0 || _wcsicmp(buf, L"yes") == 0) {
        return true;
    }
    return defaultValue;
}

[[nodiscard]] inline bool ReadEnvString(const wchar_t* name, std::wstring& outValue) noexcept
{
    outValue.clear();
    if (!name || !*name) {
        return false;
    }
    const DWORD savedError = GetLastError();
    wchar_t buf[2048]{};
    const DWORD len = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    SetLastError(savedError);
    if (len == 0u || len >= std::size(buf)) {
        return false;
    }
    try {
        outValue.assign(buf, len);
        return true;
    } catch (...) {
        outValue.clear();
        return false;
    }
}

// Strict clamped unsigned decimal environment lookup shared by all modules:
// the entire value must parse (trailing characters reject to defaultVal),
// then the result is clamped into [minVal, maxVal].
[[nodiscard]] inline std::uint64_t ReadClampedEnvU64(
    const wchar_t* name, std::uint64_t defaultVal, std::uint64_t minVal, std::uint64_t maxVal) noexcept
{
    if (!name || !*name) {
        return defaultVal;
    }
    wchar_t buf[32]{};
    const DWORD len = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u || len >= std::size(buf)) {
        return defaultVal;
    }
    wchar_t* end = nullptr;
    const unsigned long long parsed = std::wcstoull(buf, &end, 10);
    if (end == buf || (end && *end != L'\0')) {
        return defaultVal;
    }
    const std::uint64_t value = static_cast<std::uint64_t>(parsed);
    return value < minVal ? minVal : (value > maxVal ? maxVal : value);
}

} // namespace pc_compat
