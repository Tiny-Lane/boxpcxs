#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <GameInput.h>
#include <algorithm>
#include <array>
#include <new>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../debug_trace.h"

namespace pc_compat_gameinput {

using PFN_GameInputCreate = HRESULT(WINAPI*)(IGameInput**);
using PFN_DllCanUnloadNow = HRESULT(WINAPI*)();
using PFN_DllGetClassObject = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
// Dynamic XInput ABI (zero static xinput.lib dependency)
struct XInputGamepadCompat {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct XInputStateCompat {
    DWORD dwPacketNumber;
    XInputGamepadCompat Gamepad;
};

using PFN_XInputGetState = DWORD(WINAPI*)(DWORD, XInputStateCompat*);

constexpr WORD kXInputDpadUp        = 0x0001;
constexpr WORD kXInputDpadDown      = 0x0002;
constexpr WORD kXInputDpadLeft      = 0x0004;
constexpr WORD kXInputDpadRight     = 0x0008;
constexpr WORD kXInputStart         = 0x0010;
constexpr WORD kXInputBack          = 0x0020;
constexpr WORD kXInputLeftThumb     = 0x0040;
constexpr WORD kXInputRightThumb    = 0x0080;
constexpr WORD kXInputLeftShoulder  = 0x0100;
constexpr WORD kXInputRightShoulder = 0x0200;
constexpr WORD kXInputA             = 0x1000;
constexpr WORD kXInputB             = 0x2000;
constexpr WORD kXInputX             = 0x4000;
constexpr WORD kXInputY             = 0x8000;

std::mutex g_sysMutex;
bool g_triedSystemModule = false;
HMODULE g_sysMod = nullptr;
PFN_GameInputCreate g_realCreate = nullptr;
PFN_DllCanUnloadNow g_realCanUnload = nullptr;
PFN_DllGetClassObject g_realGetClass = nullptr;
std::atomic<size_t> g_liveComObjects{0};

// The GPU module is optional, and it may load after GameInput. Pin only a
// verified provider. Subsequent reads then need no loader lock or DLL calls
// other than the exported query itself.
using StartupInputQuery = BOOL(WINAPI*)(ULONGLONG*) noexcept;
std::atomic<StartupInputQuery> g_startupQuery{nullptr};

struct StartupInput {
    bool held = false;
    ULONGLONG pausedMs = 0;

    ULONGLONG ScriptTick(ULONGLONG now) const noexcept {
        return now >= pausedMs ? now - pausedMs : 0;
    }
};

StartupInput ReadStartupInput() noexcept {
    auto query = g_startupQuery.load(std::memory_order_acquire);
    if (!query) {
        const DWORD saved = GetLastError();
        HMODULE module = nullptr;
        if (GetModuleHandleExW(0, L"d3d12_xs.dll", &module)) {
            const auto proc = GetProcAddress(module, "BoxPcXsStartupInputHoldV1");
            HMODULE pinned = nullptr;
            if (proc && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                          reinterpret_cast<LPCWSTR>(proc), &pinned)) {
                query = reinterpret_cast<StartupInputQuery>(proc);
                g_startupQuery.store(query, std::memory_order_release);
            }
            FreeLibrary(module);
        }
        SetLastError(saved);
    }
    StartupInput state{};
    if (query) state.held = query(&state.pausedMs) != FALSE;
    return state;
}

std::once_flag g_xinputOnce;
PFN_XInputGetState g_xinputGetState = nullptr;

PFN_XInputGetState EnsureXInputLoaded() noexcept {
    std::call_once(g_xinputOnce, []() noexcept {
        static const wchar_t* const kCandidates[] = {
            L"xinput1_4.dll",
            L"xinput1_3.dll",
            L"xinput9_1_0.dll",
        };
        for (const wchar_t* name : kCandidates) {
            HMODULE mod = LoadLibraryW(name);
            if (!mod) continue;
            auto fn = reinterpret_cast<PFN_XInputGetState>(GetProcAddress(mod, "XInputGetState"));
            if (fn) {
                g_xinputGetState = fn;
                pc_compat::Trace("[pc_compat][gameinput] XInput loaded: %ls", name);
                break;
            }
            FreeLibrary(mod);
        }
    });
    return g_xinputGetState;
}

bool EnsureRealLoaded() noexcept {
    std::lock_guard<std::mutex> lock(g_sysMutex);
    if (g_triedSystemModule) return g_realCreate != nullptr;
    g_triedSystemModule = true;
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    constexpr wchar_t suffix[] = L"\\GameInput.dll";
    if (!n || n > MAX_PATH - _countof(suffix)) return false;
    std::memcpy(sysDir + n, suffix, sizeof(suffix));
    g_sysMod = LoadLibraryW(sysDir);
    if (!g_sysMod) return false;
    g_realCreate = reinterpret_cast<PFN_GameInputCreate>(GetProcAddress(g_sysMod, "GameInputCreate"));
    g_realCanUnload = reinterpret_cast<PFN_DllCanUnloadNow>(GetProcAddress(g_sysMod, "DllCanUnloadNow"));
    g_realGetClass = reinterpret_cast<PFN_DllGetClassObject>(GetProcAddress(g_sysMod, "DllGetClassObject"));
    return g_realCreate != nullptr;
}

struct ScriptEvent {
    DWORD atMs = 0;
    DWORD holdMs = 150;
    DWORD repeatEveryMs = 0;
    DWORD repeatCount = 0; // 0 = repeat indefinitely when repeatEveryMs > 0
    GameInputGamepadButtons buttons = GameInputGamepadNone;
    float leftTrigger = 0.0f;
    float rightTrigger = 0.0f;
    float leftX = 0.0f, leftY = 0.0f;
    float rightX = 0.0f, rightY = 0.0f;
};

struct GamepadTokenSpec {
    GameInputGamepadButtons buttons = GameInputGamepadNone;
    float leftTrigger = 0.0f;
    float rightTrigger = 0.0f;
    float leftX = 0.0f;
    float leftY = 0.0f;
    float rightX = 0.0f;
    float rightY = 0.0f;
};

enum class LiveCommandKind {
    Invalid = 0,
    Clear,
    Hold,
};

struct LiveCommand {
    LiveCommandKind kind = LiveCommandKind::Invalid;
    bool hasSeq = false;
    uint64_t seq = 0;
    DWORD durationMs = 0;
    GamepadTokenSpec spec{};
};

inline bool IsSpaceW(wchar_t ch) noexcept {
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n';
}

std::wstring TrimWhitespace(std::wstring s) {
    size_t start = 0;
    while (start < s.size() && IsSpaceW(s[start])) ++start;
    size_t end = s.size();
    while (end > start && IsSpaceW(s[end - 1])) --end;
    return s.substr(start, end - start);
}

std::wstring ToUpperAscii(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - 32);
        }
    }
    return s;
}

std::wstring ReadEnvWString(const wchar_t* name) {
    if (!name || !*name) return {};
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring value(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0 || written >= needed) return {};
    value.resize(written);
    return value;
}

bool Utf8ToWide(const std::string& utf8, std::wstring& outWide) {
    outWide.clear();
    size_t offset = 0;
    if (utf8.size() >= 3 &&
        static_cast<unsigned char>(utf8[0]) == 0xEF &&
        static_cast<unsigned char>(utf8[1]) == 0xBB &&
        static_cast<unsigned char>(utf8[2]) == 0xBF) {
        offset = 3;
    }
    const size_t rem = utf8.size() - offset;
    if (rem == 0) return true;
    if (rem > static_cast<size_t>(INT_MAX)) return false;
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data() + offset, static_cast<int>(rem), nullptr, 0);
    if (needed <= 0) return false;
    outWide.resize(static_cast<size_t>(needed));
    const int converted = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data() + offset, static_cast<int>(rem), outWide.data(), needed);
    if (converted != needed) {
        outWide.clear();
        return false;
    }
    return true;
}

bool ReadUtf8Bytes(HANDLE file, size_t totalBytes, std::wstring& outText) {
    outText.clear();
    std::string raw(totalBytes, '\0');
    size_t offset = 0;
    while (offset < totalBytes) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(totalBytes - offset, 65536u));
        DWORD got = 0;
        if (!ReadFile(file, raw.data() + offset, chunk, &got, nullptr) || got == 0) {
            return false;
        }
        offset += got;
    }
    return Utf8ToWide(raw, outText);
}

bool ReadUtf8File(const std::wstring& path, size_t maxBytes, std::wstring& outText) {
    if (path.empty()) return false;
    HANDLE hFile = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    const std::unique_ptr<void, decltype(&CloseHandle)> file(hFile, CloseHandle);

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < 0 ||
        static_cast<uint64_t>(fileSize.QuadPart) > maxBytes) {
        return false;
    }
    return ReadUtf8Bytes(file.get(), static_cast<size_t>(fileSize.QuadPart), outText);
}

DWORD ParseNonNegativeDword(const std::wstring& s, DWORD fallback) noexcept {
    if (s.empty()) return fallback;
    wchar_t* endPtr = nullptr;
    errno = 0;
    const unsigned long val = std::wcstoul(s.c_str(), &endPtr, 10);
    if (endPtr == s.c_str() || errno == ERANGE) return fallback;
    return static_cast<DWORD>(val);
}

bool ParseUint64Strict(const std::wstring& s, uint64_t& outVal) noexcept {
    if (s.empty() || s[0] == L'-' || s[0] == L'+') return false;
    wchar_t* endPtr = nullptr;
    errno = 0;
    const unsigned long long val = std::wcstoull(s.c_str(), &endPtr, 10);
    if (endPtr == s.c_str() || *endPtr != L'\0' || errno == ERANGE) return false;
    outVal = static_cast<uint64_t>(val);
    return true;
}

bool ParseFloatStrict(const std::wstring& s, float& outVal) noexcept {
    if (s.empty()) return false;
    wchar_t* endPtr = nullptr;
    errno = 0;
    const float val = std::wcstof(s.c_str(), &endPtr);
    if (endPtr == s.c_str() || *endPtr != L'\0' || errno == ERANGE || !std::isfinite(val)) {
        return false;
    }
    outVal = val;
    return true;
}

float PickLargerAxis(float a, float b) noexcept {
    return (std::fabs(a) >= std::fabs(b)) ? a : b;
}

bool ApplySingleGamepadToken(const std::wstring& rawToken, GamepadTokenSpec& spec) noexcept {
    const std::wstring tok = ToUpperAscii(TrimWhitespace(rawToken));
    if (tok.empty()) return false;

    const size_t eq = tok.find(L'=');
    if (eq != std::wstring::npos) {
        const std::wstring key = TrimWhitespace(tok.substr(0, eq));
        float v = 0.0f;
        if (!ParseFloatStrict(TrimWhitespace(tok.substr(eq + 1)), v)) return false;
        struct AxisField { const wchar_t* name; float GamepadTokenSpec::* field; float minVal; };
        static constexpr AxisField kAxes[] = {
            {L"LX", &GamepadTokenSpec::leftX, -1.0f},  {L"LY", &GamepadTokenSpec::leftY, -1.0f},
            {L"RX", &GamepadTokenSpec::rightX, -1.0f}, {L"RY", &GamepadTokenSpec::rightY, -1.0f},
            {L"LT", &GamepadTokenSpec::leftTrigger, 0.0f}, {L"RT", &GamepadTokenSpec::rightTrigger, 0.0f},
        };
        for (const auto& a : kAxes) {
            if (key == a.name) { spec.*(a.field) = std::clamp(v, a.minVal, 1.0f); return true; }
        }
        return false;
    }

    struct ButtonTok { const wchar_t* name; GameInputGamepadButtons bit; };
    static constexpr ButtonTok kButtons[] = {
        {L"A", GameInputGamepadA}, {L"B", GameInputGamepadB},
        {L"X", GameInputGamepadX}, {L"Y", GameInputGamepadY},
        {L"MENU", GameInputGamepadMenu}, {L"START", GameInputGamepadMenu},
        {L"VIEW", GameInputGamepadView}, {L"BACK", GameInputGamepadView},
        {L"UP", GameInputGamepadDPadUp}, {L"DPADUP", GameInputGamepadDPadUp},
        {L"DOWN", GameInputGamepadDPadDown}, {L"DPADDOWN", GameInputGamepadDPadDown},
        {L"LEFT", GameInputGamepadDPadLeft}, {L"DPADLEFT", GameInputGamepadDPadLeft},
        {L"RIGHT", GameInputGamepadDPadRight}, {L"DPADRIGHT", GameInputGamepadDPadRight},
        {L"LB", GameInputGamepadLeftShoulder}, {L"RB", GameInputGamepadRightShoulder},
        {L"L3", GameInputGamepadLeftThumbstick}, {L"R3", GameInputGamepadRightThumbstick},
    };
    for (const auto& b : kButtons) {
        if (tok == b.name) {
            spec.buttons = static_cast<GameInputGamepadButtons>(static_cast<uint32_t>(spec.buttons) | b.bit);
            return true;
        }
    }
    struct AxisPreset { const wchar_t* name; float GamepadTokenSpec::* field; float val; };
    static constexpr AxisPreset kPresets[] = {
        {L"LT", &GamepadTokenSpec::leftTrigger, 1.0f}, {L"RT", &GamepadTokenSpec::rightTrigger, 1.0f},
        {L"RDOWN", &GamepadTokenSpec::rightY, -1.0f},  {L"RUP", &GamepadTokenSpec::rightY, 1.0f},
        {L"RLEFT", &GamepadTokenSpec::rightX, -1.0f},  {L"RRIGHT", &GamepadTokenSpec::rightX, 1.0f},
        {L"LDOWN", &GamepadTokenSpec::leftY, -1.0f},   {L"LUP", &GamepadTokenSpec::leftY, 1.0f},
        {L"LLEFT", &GamepadTokenSpec::leftX, -1.0f},   {L"LRIGHT", &GamepadTokenSpec::leftX, 1.0f},
    };
    for (const auto& p : kPresets) {
        if (tok == p.name) { spec.*(p.field) = p.val; return true; }
    }
    return false;
}

bool ParseGamepadTokens(const std::wstring& tokenExpr, GamepadTokenSpec& outSpec) noexcept {
    outSpec = {};
    const std::wstring trimmed = TrimWhitespace(tokenExpr);
    if (trimmed.empty()) return false;
    size_t pos = 0;
    size_t parsedCount = 0;
    while (pos <= trimmed.size()) {
        const size_t plus = trimmed.find(L'+', pos);
        const std::wstring part = TrimWhitespace(
            trimmed.substr(pos, plus == std::wstring::npos ? std::wstring::npos : plus - pos));
        if (part.empty()) return false;
        if (!ApplySingleGamepadToken(part, outSpec)) return false;
        ++parsedCount;
        if (plus == std::wstring::npos) break;
        pos = plus + 1;
    }
    return parsedCount > 0;
}

GameInputGamepadState TokenSpecToGamepadState(const GamepadTokenSpec& spec) noexcept {
    GameInputGamepadState st{};
    st.buttons = spec.buttons;
    st.leftTrigger = spec.leftTrigger;
    st.rightTrigger = spec.rightTrigger;
    st.leftThumbstickX = spec.leftX;
    st.leftThumbstickY = spec.leftY;
    st.rightThumbstickX = spec.rightX;
    st.rightThumbstickY = spec.rightY;
    return st;
}

bool ParseScriptEventItem(const std::wstring& item, ScriptEvent& outEv) noexcept {
    const std::wstring tok = TrimWhitespace(item);
    if (tok.empty()) return false;
    const size_t c1 = tok.find(L':');
    if (c1 == std::wstring::npos) return false;
    const size_t c2 = tok.find(L':', c1 + 1);
    const size_t c3 = (c2 != std::wstring::npos) ? tok.find(L':', c2 + 1) : std::wstring::npos;
    const size_t c4 = (c3 != std::wstring::npos) ? tok.find(L':', c3 + 1) : std::wstring::npos;

    ScriptEvent ev{};
    ev.atMs = ParseNonNegativeDword(TrimWhitespace(tok.substr(0, c1)), 0);
    const std::wstring tokenExpr = TrimWhitespace(
        tok.substr(c1 + 1, c2 == std::wstring::npos ? std::wstring::npos : c2 - c1 - 1));
    if (c2 != std::wstring::npos) {
        ev.holdMs = ParseNonNegativeDword(
            TrimWhitespace(tok.substr(c2 + 1, c3 == std::wstring::npos ? std::wstring::npos : c3 - c2 - 1)), 150);
    }
    if (c3 != std::wstring::npos) {
        ev.repeatEveryMs = ParseNonNegativeDword(
            TrimWhitespace(tok.substr(c3 + 1, c4 == std::wstring::npos ? std::wstring::npos : c4 - c3 - 1)), 0);
    }
    if (c4 != std::wstring::npos) {
        ev.repeatCount = ParseNonNegativeDword(TrimWhitespace(tok.substr(c4 + 1)), 0);
    }

    GamepadTokenSpec spec{};
    if (!ParseGamepadTokens(tokenExpr, spec)) return false;
    ev.buttons = spec.buttons;
    ev.leftTrigger = spec.leftTrigger;
    ev.rightTrigger = spec.rightTrigger;
    ev.leftX = spec.leftX;
    ev.leftY = spec.leftY;
    ev.rightX = spec.rightX;
    ev.rightY = spec.rightY;
    outEv = ev;
    return true;
}

void ParseScriptText(const std::wstring& text, std::vector<ScriptEvent>& outEvents) {
    size_t lineStart = 0;
    while (lineStart < text.size()) {
        size_t lineEnd = text.find(L'\n', lineStart);
        if (lineEnd == std::wstring::npos) lineEnd = text.size();
        std::wstring line = text.substr(lineStart, lineEnd - lineStart);
        lineStart = (lineEnd < text.size()) ? (lineEnd + 1) : text.size();

        const size_t hash = line.find(L'#');
        if (hash != std::wstring::npos) {
            line.resize(hash);
        }
        line = TrimWhitespace(line);
        if (line.empty()) continue;

        size_t pos = 0;
        while (pos < line.size()) {
            const size_t comma = line.find(L',', pos);
            const std::wstring item = TrimWhitespace(
                line.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos));
            pos = (comma == std::wstring::npos) ? line.size() : comma + 1;
            if (item.empty()) continue;
            ScriptEvent ev{};
            if (ParseScriptEventItem(item, ev)) {
                outEvents.push_back(ev);
            }
        }
    }
}

std::vector<std::wstring> SplitWhitespaceTokens(const std::wstring& line) {
    std::vector<std::wstring> parts;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && IsSpaceW(line[i])) ++i;
        if (i >= line.size()) break;
        size_t j = i;
        while (j < line.size() && !IsSpaceW(line[j])) ++j;
        parts.push_back(line.substr(i, j - i));
        i = j;
    }
    return parts;
}

bool ParseLiveCommandText(const std::wstring& text, LiveCommand& outCmd) {
    outCmd = {};
    size_t lineStart = 0;
    while (lineStart < text.size()) {
        size_t lineEnd = text.find(L'\n', lineStart);
        if (lineEnd == std::wstring::npos) lineEnd = text.size();
        std::wstring line = text.substr(lineStart, lineEnd - lineStart);
        lineStart = (lineEnd < text.size()) ? (lineEnd + 1) : text.size();

        const size_t hash = line.find(L'#');
        if (hash != std::wstring::npos) {
            line.resize(hash);
        }
        line = TrimWhitespace(line);
        if (line.empty()) continue;

        std::vector<std::wstring> words = SplitWhitespaceTokens(line);
        if (words.empty()) continue;

        size_t idx = 0;
        const std::wstring firstUpper = ToUpperAscii(words[idx]);
        if (firstUpper == L"SEQ") {
            if (idx + 1 >= words.size()) return false;
            uint64_t seqVal = 0;
            if (!ParseUint64Strict(words[idx + 1], seqVal)) return false;
            outCmd.hasSeq = true;
            outCmd.seq = seqVal;
            idx += 2;
            if (idx >= words.size()) continue;
        } else if (firstUpper.rfind(L"SEQ=", 0) == 0) {
            uint64_t seqVal = 0;
            if (!ParseUint64Strict(words[idx].substr(4), seqVal)) return false;
            outCmd.hasSeq = true;
            outCmd.seq = seqVal;
            idx += 1;
            if (idx >= words.size()) continue;
        }

        const std::wstring verb = ToUpperAscii(words[idx]);
        if (verb == L"CLEAR") {
            outCmd.kind = LiveCommandKind::Clear;
            outCmd.durationMs = 0;
            outCmd.spec = {};
            return true;
        }
        if (verb == L"HOLD") {
            if (idx + 2 >= words.size()) return false;
            uint64_t durVal = 0;
            if (!ParseUint64Strict(words[idx + 1], durVal)) return false;
            const DWORD durMs = (durVal > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<DWORD>(durVal);
            std::wstring combined;
            for (size_t k = idx + 2; k < words.size(); ++k) {
                if (!combined.empty()) {
                    if (combined.back() != L'+' && words[k].front() != L'+') {
                        combined.push_back(L'+');
                    }
                }
                combined += words[k];
            }
            GamepadTokenSpec spec{};
            if (!ParseGamepadTokens(combined, spec)) return false;
            outCmd.kind = LiveCommandKind::Hold;
            outCmd.durationMs = durMs;
            outCmd.spec = spec;
            return true;
        }
        return false;
    }
    return false;
}

class LiveInputController {
public:
    // Configuration is immutable once GetVirtualConfig finishes initialization.
    void Configure(std::wstring path) { filePath_ = std::move(path); }
    bool IsConfigured() const noexcept { return !filePath_.empty(); }

    bool Start() noexcept {
        if (!IsConfigured()) return false;
        std::lock_guard guard(timerMutex_);
        if (timerUsers_ == 0) {
            timer_ = CreateThreadpoolTimer(&TimerCallback, this, nullptr);
            if (!timer_) {
                pc_compat::Trace("[pc_compat][gameinput] cannot start live-input polling: %lu", GetLastError());
                return false;
            }
            // A negative FILETIME is a relative delay, in 100ns units.
            FILETIME now{0xffffffffu, 0xffffffffu};
            SetThreadpoolTimer(timer_, &now, 40, 0);
        }
        ++timerUsers_;
        return true;
    }

    void Stop() noexcept {
        std::lock_guard guard(timerMutex_);
        if (--timerUsers_ != 0) return;
        // Only COM Release performs shutdown. Never wait for callbacks in DllMain.
        SetThreadpoolTimer(timer_, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(timer_, TRUE);
        CloseThreadpoolTimer(timer_);
        timer_ = nullptr;
    }

    void Sample(ULONGLONG nowTickMs, GameInputGamepadState& outState, uint64_t& outSeq, bool& outActive,
                StartupInput startup = {}) noexcept {
        outState = {};
        outSeq = 0;
        outActive = false;
        if (!IsConfigured()) return;

        AcquireSRWLockExclusive(&stateLock_);
        // Live commands are wall-clock actions, unlike the timed script.
        // Consume input received before/during a pause without replaying it.
        if (startup.held || commandPause_ != startup.pausedMs) pending_ = active_ = false;
        if (pending_) {
            // Start the pulse on its first eligible read.
            active_ = pendingCommand_.kind == LiveCommandKind::Hold && pendingCommand_.durationMs != 0;
            state_ = active_ ? TokenSpecToGamepadState(pendingCommand_.spec) : GameInputGamepadState{};
            expireTickMs_ = nowTickMs + pendingCommand_.durationMs;
            pending_ = false;
        }
        outSeq = lastSeq_;
        outActive = active_ && nowTickMs < expireTickMs_;
        if (outActive) outState = state_;
        ReleaseSRWLockExclusive(&stateLock_);
    }

#ifdef PC_COMPAT_GAMEINPUT_UNIT_TEST
    void PollForTest() { Poll(); }
#endif

private:
    static void CALLBACK TimerCallback(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) noexcept {
        auto& controller = *static_cast<LiveInputController*>(context);
        // Slow storage can outlast the poll interval. Do not pile up file readers.
        if (!TryAcquireSRWLockExclusive(&controller.pollLock_)) return;
        try {
            controller.Poll();
        } catch (const std::bad_alloc&) {
            // Leave metadata unpublished and let the next tick retry.
        }
        ReleaseSRWLockExclusive(&controller.pollLock_);
    }

    void Poll() {
        // The handle pins the file selected by the atomic rename. Denying
        // concurrent writers also protects readers of hand-edited live files.
        HANDLE handle = CreateFileW(filePath_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return;
        const std::unique_ptr<void, decltype(&CloseHandle)> file(handle, CloseHandle);
        BY_HANDLE_FILE_INFORMATION meta{};
        if (!GetFileInformationByHandle(file.get(), &meta)) return;
        if (hasFileMeta_ &&
            meta.dwVolumeSerialNumber == lastMeta_.dwVolumeSerialNumber &&
            meta.nFileIndexHigh == lastMeta_.nFileIndexHigh && meta.nFileIndexLow == lastMeta_.nFileIndexLow &&
            meta.nFileSizeHigh == lastMeta_.nFileSizeHigh && meta.nFileSizeLow == lastMeta_.nFileSizeLow &&
            CompareFileTime(&meta.ftLastWriteTime, &lastMeta_.ftLastWriteTime) == 0) return;

        constexpr DWORD kMaxLiveFileBytes = 64u * 1024u;
        std::wstring text;
        LiveCommand command{};
        if (meta.nFileSizeHigh != 0 || meta.nFileSizeLow > kMaxLiveFileBytes ||
            !ReadUtf8Bytes(file.get(), meta.nFileSizeLow, text) ||
            !ParseLiveCommandText(text, command)) return;

        // An unreadable or partial command must remain eligible for a retry,
        // even when the next attempt has the same timestamp and byte length.
        hasFileMeta_ = true;
        lastMeta_ = meta;
        const auto startup = ReadStartupInput();
        AcquireSRWLockExclusive(&stateLock_);
        if (!command.hasSeq || !hasSeq_ || command.seq > lastSeq_) {
            if (command.hasSeq) {
                hasSeq_ = true;
                lastSeq_ = command.seq;
            }
            pendingCommand_ = command;
            commandPause_ = startup.pausedMs;
            pending_ = !startup.held;
            if (startup.held) active_ = false;
        }
        ReleaseSRWLockExclusive(&stateLock_);
    }

    std::wstring filePath_;
    std::mutex timerMutex_;
    PTP_TIMER timer_ = nullptr;
    size_t timerUsers_ = 0;
    SRWLOCK pollLock_ = SRWLOCK_INIT;
    bool hasFileMeta_ = false;
    BY_HANDLE_FILE_INFORMATION lastMeta_{};

    SRWLOCK stateLock_ = SRWLOCK_INIT;
    bool hasSeq_ = false;
    uint64_t lastSeq_ = 0;
    bool pending_ = false;
    ULONGLONG commandPause_ = 0;
    LiveCommand pendingCommand_{};
    bool active_ = false;
    ULONGLONG expireTickMs_ = 0;
    GameInputGamepadState state_{};
};

bool IsScriptEventActive(const ScriptEvent& ev, ULONGLONG elapsed) noexcept {
    if (elapsed < ev.atMs || ev.holdMs == 0) return false;
    const ULONGLONG rel = elapsed - ev.atMs;
    if (ev.repeatEveryMs == 0) {
        return rel < ev.holdMs;
    }
    const ULONGLONG period = static_cast<ULONGLONG>(ev.repeatEveryMs);
    const ULONGLONG iter = rel / period;
    if (ev.repeatCount != 0 && iter >= ev.repeatCount) return false;
    return (rel % period) < ev.holdMs;
}

struct VirtualInputConfig {
    bool enabled = false;
    bool kbEnabled = false;
    bool mouseEnabled = false;
    bool mouseTrap = false;
    bool xinputEnabled = true;
    ULONGLONG startTick = 0;
    std::vector<ScriptEvent> script;
    LiveInputController liveController;
};

bool EnvCharEquals(const wchar_t* name, wchar_t ch) noexcept {
    wchar_t buf[8]{};
    return GetEnvironmentVariableW(name, buf, 8) == 1 && buf[0] == ch;
}

void LoadVirtualConfigInto(VirtualInputConfig& cfg) {
    // Both endpoints use the same adjusted clock, including when the
    // first proxy is created partway through a startup hold.
    cfg.startTick = ReadStartupInput().ScriptTick(GetTickCount64());

    if (EnvCharEquals(L"PC_COMPAT_GAMEINPUT_DISABLE", L'1')) {
        cfg.xinputEnabled = false;
        return;
    }
    cfg.xinputEnabled = !EnvCharEquals(L"PC_COMPAT_GAMEINPUT_XINPUT", L'0');
    cfg.kbEnabled = !EnvCharEquals(L"PC_COMPAT_GAMEINPUT_KB", L'0');
    cfg.enabled = cfg.kbEnabled;
    cfg.mouseEnabled = cfg.kbEnabled && EnvCharEquals(L"PC_COMPAT_GAMEINPUT_MOUSE", L'1');
    cfg.mouseTrap = EnvCharEquals(L"PC_COMPAT_GAMEINPUT_MOUSE_TRAP", L'1');

    // Script syntax (comma- or newline-separated, '#' comments supported):
    //   atMs:KEY[:holdMs[:repeatEveryMs[:repeatCount]]]
    // KEY may be a single button/axis, '+'-joined combo (e.g. LUP+A, RT+LLEFT),
    // or explicit analog values (LX=<float>, LY=<float>, RX=<float>, RY=<float>, LT=<float>, RT=<float>).
    const std::wstring scriptEnv = ReadEnvWString(L"PC_COMPAT_GAMEINPUT_SCRIPT");
    if (!scriptEnv.empty()) {
        cfg.enabled = true;
        ParseScriptText(scriptEnv, cfg.script);
    }

    const std::wstring scriptFileEnv = TrimWhitespace(ReadEnvWString(L"PC_COMPAT_GAMEINPUT_SCRIPT_FILE"));
    if (!scriptFileEnv.empty()) {
        cfg.enabled = true;
        std::wstring fileText;
        constexpr size_t kMaxScriptFileBytes = 4u * 1024u * 1024u;
        if (ReadUtf8File(scriptFileEnv, kMaxScriptFileBytes, fileText)) {
            ParseScriptText(fileText, cfg.script);
        } else {
            pc_compat::Trace("[pc_compat][gameinput] failed to read script file: %ls", scriptFileEnv.c_str());
        }
    }

    const std::wstring liveFileEnv = TrimWhitespace(ReadEnvWString(L"PC_COMPAT_GAMEINPUT_LIVE_FILE"));
    if (!liveFileEnv.empty()) {
        cfg.enabled = true;
        cfg.liveController.Configure(liveFileEnv);
    }

    if (cfg.xinputEnabled && EnsureXInputLoaded() != nullptr) {
        cfg.enabled = true;
    }
}

VirtualInputConfig& GetVirtualConfig() {
    static VirtualInputConfig cfg;
    static std::once_flag initOnce;
    std::call_once(initOnce, []() {
        LoadVirtualConfigInto(cfg);
    });
    return cfg;
}

void NormalizeStickWithDeadzone(SHORT rawX, SHORT rawY, float deadzone, float& outX, float& outY) noexcept {
    const float nx = std::clamp((rawX >= 0) ? (static_cast<float>(rawX) / 32767.0f) : (static_cast<float>(rawX) / 32768.0f), -1.0f, 1.0f);
    const float ny = std::clamp((rawY >= 0) ? (static_cast<float>(rawY) / 32767.0f) : (static_cast<float>(rawY) / 32768.0f), -1.0f, 1.0f);
    const float mag = std::sqrt(nx * nx + ny * ny);
    if (mag <= deadzone || mag <= 1e-6f) {
        outX = 0.0f;
        outY = 0.0f;
        return;
    }
    const float scaled = std::min(1.0f, (mag - deadzone) / (1.0f - deadzone));
    const float k = scaled / mag;
    outX = std::clamp(nx * k, -1.0f, 1.0f);
    outY = std::clamp(ny * k, -1.0f, 1.0f);
}

class XInputSlotProbe {
public:
    bool Read(PFN_XInputGetState getState, uint64_t nowUs, XInputStateCompat& state) noexcept {
        if (nowUs < retryUs_.load(std::memory_order_relaxed)) return false;
        // Several GameInput proxies may share slot zero. Probe it once per
        // disconnected interval even when their first samples race.
        std::lock_guard lock(mutex_);
        if (nowUs < retryUs_.load(std::memory_order_relaxed)) return false;
        const DWORD result = getState(0, &state);
        if (result == ERROR_DEVICE_NOT_CONNECTED) {
            constexpr uint64_t kDisconnectRetryUs = 750'000;
            retryUs_.store(nowUs + kDisconnectRetryUs, std::memory_order_relaxed);
        }
        return result == ERROR_SUCCESS;
    }

private:
    std::mutex mutex_;
    std::atomic<uint64_t> retryUs_{0};
};

bool SampleXInput(GameInputGamepadState& out, uint64_t nowUs) noexcept {
    out = {};
    const auto& cfg = GetVirtualConfig();
    if (!cfg.xinputEnabled) return false;
    PFN_XInputGetState fn = EnsureXInputLoaded();
    if (!fn) return false;

    static XInputSlotProbe slot;
    XInputStateCompat xs{};
    if (!slot.Read(fn, nowUs, xs)) {
        return false;
    }

    static constexpr struct { WORD xi; GameInputGamepadButtons gi; } kButtonMap[] = {
        {kXInputDpadUp, GameInputGamepadDPadUp}, {kXInputDpadDown, GameInputGamepadDPadDown},
        {kXInputDpadLeft, GameInputGamepadDPadLeft}, {kXInputDpadRight, GameInputGamepadDPadRight},
        {kXInputStart, GameInputGamepadMenu}, {kXInputBack, GameInputGamepadView},
        {kXInputLeftThumb, GameInputGamepadLeftThumbstick}, {kXInputRightThumb, GameInputGamepadRightThumbstick},
        {kXInputLeftShoulder, GameInputGamepadLeftShoulder}, {kXInputRightShoulder, GameInputGamepadRightShoulder},
        {kXInputA, GameInputGamepadA}, {kXInputB, GameInputGamepadB},
        {kXInputX, GameInputGamepadX}, {kXInputY, GameInputGamepadY},
    };
    uint32_t btns = 0;
    const WORD w = xs.Gamepad.wButtons;
    for (const auto& m : kButtonMap) {
        if (w & m.xi) btns |= m.gi;
    }

    out.buttons = static_cast<GameInputGamepadButtons>(btns);
    out.leftTrigger = std::clamp(static_cast<float>(xs.Gamepad.bLeftTrigger) / 255.0f, 0.0f, 1.0f);
    out.rightTrigger = std::clamp(static_cast<float>(xs.Gamepad.bRightTrigger) / 255.0f, 0.0f, 1.0f);

    constexpr float kStickDeadzone = 0.12f;
    NormalizeStickWithDeadzone(xs.Gamepad.sThumbLX, xs.Gamepad.sThumbLY, kStickDeadzone, out.leftThumbstickX, out.leftThumbstickY);
    NormalizeStickWithDeadzone(xs.Gamepad.sThumbRX, xs.Gamepad.sThumbRY, kStickDeadzone, out.rightThumbstickX, out.rightThumbstickY);
    return true;
}

struct MouseLookTracker {
    bool wasActive = false;
    POINT lastPos{};
    uint64_t lastSampleUs = 0;
    float lookX = 0.0f;
    float lookY = 0.0f;

    void Update(bool active, bool trapCursor, HWND fg, uint64_t nowUs) noexcept {
        if (!active || !fg) {
            wasActive = false;
            lookX = 0.0f;
            lookY = 0.0f;
            return;
        }
        POINT cur{};
        if (!GetCursorPos(&cur)) {
            wasActive = false;
            lookX = 0.0f;
            lookY = 0.0f;
            return;
        }
        if (!wasActive) {
            wasActive = true;
            lastPos = cur;
            lastSampleUs = nowUs;
            lookX = 0.0f;
            lookY = 0.0f;
            return;
        }
        // Sample cursor delta on an ~8ms cadence so multiple polls in one frame see consistent look values.
        if (nowUs >= lastSampleUs && (nowUs - lastSampleUs) < 8000ull) {
            return;
        }
        lastSampleUs = nowUs;
        const float dx = static_cast<float>(cur.x - lastPos.x);
        const float dy = static_cast<float>(cur.y - lastPos.y);
        lastPos = cur;

        constexpr float kMouseSensitivityPx = 22.0f;
        const float rawX = std::clamp(dx / kMouseSensitivityPx, -1.0f, 1.0f);
        const float rawY = std::clamp(-dy / kMouseSensitivityPx, -1.0f, 1.0f);
        lookX = std::clamp(lookX * 0.30f + rawX * 0.70f, -1.0f, 1.0f);
        lookY = std::clamp(lookY * 0.30f + rawY * 0.70f, -1.0f, 1.0f);
        if (std::fabs(lookX) < 0.01f) lookX = 0.0f;
        if (std::fabs(lookY) < 0.01f) lookY = 0.0f;

        if (trapCursor) {
            RECT rc{};
            if (GetClientRect(fg, &rc)) {
                POINT center{ (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
                if (ClientToScreen(fg, &center)) {
                    SetCursorPos(center.x, center.y);
                    lastPos = center;
                }
            }
        }
    }
};

bool IsCursorInClientRect(HWND hwnd) noexcept {
    if (!hwnd) return false;
    POINT pt{};
    if (!GetCursorPos(&pt)) return false;
    if (!ScreenToClient(hwnd, &pt)) return false;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return false;
    return PtInRect(&rc, pt) != FALSE;
}

#ifdef PC_COMPAT_GAMEINPUT_UNIT_TEST
// Drive the real timed-script release edge in callback tests without
// waiting for a minute or changing the production sampling interval.
std::atomic<bool> g_testScriptReleased{false};
#endif

GameInputGamepadState SampleVirtualState(
    MouseLookTracker& mouseTracker,
    StartupInput startup,
    uint64_t nowUs,
    bool& outXinputConnected,
    GameInputGamepadState& outScriptState,
    GameInputGamepadState& outLiveState,
    uint64_t& outLiveSeq,
    ULONGLONG& outElapsedMs) noexcept {
    GameInputGamepadState scriptSt{};
    auto& cfg = GetVirtualConfig();
    const ULONGLONG now = GetTickCount64();
    const auto scriptTick = startup.ScriptTick(now);
    ULONGLONG elapsed = scriptTick >= cfg.startTick ? scriptTick - cfg.startTick : 0ull;
#ifdef PC_COMPAT_GAMEINPUT_UNIT_TEST
    if (g_testScriptReleased.load()) elapsed = 60000ull;
#endif
    outElapsedMs = elapsed;
    uint32_t scriptBtns = 0;
    for (const auto& ev : cfg.script) {
        if (IsScriptEventActive(ev, elapsed)) {
            scriptBtns |= static_cast<uint32_t>(ev.buttons);
            scriptSt.leftTrigger = std::max(scriptSt.leftTrigger, ev.leftTrigger);
            scriptSt.rightTrigger = std::max(scriptSt.rightTrigger, ev.rightTrigger);
            scriptSt.leftThumbstickX = PickLargerAxis(scriptSt.leftThumbstickX, ev.leftX);
            scriptSt.leftThumbstickY = PickLargerAxis(scriptSt.leftThumbstickY, ev.leftY);
            scriptSt.rightThumbstickX = PickLargerAxis(scriptSt.rightThumbstickX, ev.rightX);
            scriptSt.rightThumbstickY = PickLargerAxis(scriptSt.rightThumbstickY, ev.rightY);
        }
    }
    scriptSt.buttons = static_cast<GameInputGamepadButtons>(scriptBtns);
    outScriptState = scriptSt;

    GameInputGamepadState liveSt{};
    uint64_t liveSeq = 0;
    bool liveActive = false;
    cfg.liveController.Sample(now, liveSt, liveSeq, liveActive, startup);
    outLiveState = liveSt;
    outLiveSeq = liveSeq;

    GameInputGamepadState xinputSt{};
    outXinputConnected = SampleXInput(xinputSt, nowUs);

    GameInputGamepadState kbSt{};
    bool mouseUpdated = false;
    if (cfg.kbEnabled) {
        HWND fg = GetForegroundWindow();
        DWORD fgPid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
        if (fg && fgPid == GetCurrentProcessId()) {
            auto down = [](int vk) noexcept { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
            uint32_t kbBtns = 0;
            const bool inClient = IsCursorInClientRect(fg);

            // Buttons
            if (down(VK_RETURN) || down(VK_SPACE))           kbBtns |= GameInputGamepadA;
            if (down(VK_ESCAPE) || down(VK_BACK))            kbBtns |= GameInputGamepadB;
            if (down('R') || down('X'))                      kbBtns |= GameInputGamepadX;
            if (down('E') || down('F') || down('Y'))         kbBtns |= GameInputGamepadY;
            if (down('P') || down(VK_TAB))                   kbBtns |= GameInputGamepadMenu;
            if (down('M'))                                   kbBtns |= GameInputGamepadView;
            if (down('Q'))                                   kbBtns |= GameInputGamepadLeftShoulder;
            if (down('C'))                                   kbBtns |= GameInputGamepadRightShoulder;
            if (down(VK_LSHIFT))                             kbBtns |= GameInputGamepadLeftThumbstick;
            if (down(VK_LCONTROL))                           kbBtns |= GameInputGamepadRightThumbstick;

            // D-Pad (menus/weapon/phone)
            if (down(VK_UP))                                 kbBtns |= GameInputGamepadDPadUp;
            if (down(VK_DOWN))                               kbBtns |= GameInputGamepadDPadDown;
            if (down(VK_LEFT))                               kbBtns |= GameInputGamepadDPadLeft;
            if (down(VK_RIGHT))                              kbBtns |= GameInputGamepadDPadRight;
            kbSt.buttons = static_cast<GameInputGamepadButtons>(kbBtns);

            // Triggers
            if ((inClient && down(VK_LBUTTON)) || down('V')) kbSt.rightTrigger = 1.0f;
            if ((inClient && down(VK_RBUTTON)) || down('Z')) kbSt.leftTrigger = 1.0f;

            // Left Thumbstick (WASD, diagonally normalized)
            float lx = 0.0f, ly = 0.0f;
            if (down('W')) ly += 1.0f;
            if (down('S')) ly -= 1.0f;
            if (down('A')) lx -= 1.0f;
            if (down('D')) lx += 1.0f;
            const float lLen = std::sqrt(lx * lx + ly * ly);
            if (lLen > 1.0f) {
                lx /= lLen;
                ly /= lLen;
            }
            kbSt.leftThumbstickX = lx;
            kbSt.leftThumbstickY = ly;

            // Right Thumbstick (I/J/K/L, PgUp/PgDn, plus optional relative mouse look)
            float rx = 0.0f, ry = 0.0f;
            if (down('I') || down(VK_PRIOR)) ry += 1.0f;
            if (down('K') || down(VK_NEXT))  ry -= 1.0f;
            if (down('J'))                   rx -= 1.0f;
            if (down('L'))                   rx += 1.0f;
            const float rLen = std::sqrt(rx * rx + ry * ry);
            if (rLen > 1.0f) {
                rx /= rLen;
                ry /= rLen;
            }

            const bool mouseLookActive = cfg.mouseEnabled || (inClient && down(VK_RBUTTON));
            mouseTracker.Update(mouseLookActive, cfg.mouseEnabled && cfg.mouseTrap, fg, nowUs);
            mouseUpdated = true;
            rx = PickLargerAxis(rx, mouseTracker.lookX);
            ry = PickLargerAxis(ry, mouseTracker.lookY);

            kbSt.rightThumbstickX = rx;
            kbSt.rightThumbstickY = ry;
        }
    }
    if (!mouseUpdated) {
        mouseTracker.Update(false, false, nullptr, nowUs);
    }

    GameInputGamepadState merged{};
    merged.buttons = static_cast<GameInputGamepadButtons>(
        static_cast<uint32_t>(xinputSt.buttons) |
        static_cast<uint32_t>(kbSt.buttons) |
        static_cast<uint32_t>(scriptSt.buttons) |
        static_cast<uint32_t>(liveSt.buttons));
    merged.leftTrigger = std::max({ xinputSt.leftTrigger, kbSt.leftTrigger, scriptSt.leftTrigger, liveSt.leftTrigger });
    merged.rightTrigger = std::max({ xinputSt.rightTrigger, kbSt.rightTrigger, scriptSt.rightTrigger, liveSt.rightTrigger });
    merged.leftThumbstickX = PickLargerAxis(
        PickLargerAxis(xinputSt.leftThumbstickX, kbSt.leftThumbstickX),
        PickLargerAxis(scriptSt.leftThumbstickX, liveSt.leftThumbstickX));
    merged.leftThumbstickY = PickLargerAxis(
        PickLargerAxis(xinputSt.leftThumbstickY, kbSt.leftThumbstickY),
        PickLargerAxis(scriptSt.leftThumbstickY, liveSt.leftThumbstickY));
    merged.rightThumbstickX = PickLargerAxis(
        PickLargerAxis(xinputSt.rightThumbstickX, kbSt.rightThumbstickX),
        PickLargerAxis(scriptSt.rightThumbstickX, liveSt.rightThumbstickX));
    merged.rightThumbstickY = PickLargerAxis(
        PickLargerAxis(xinputSt.rightThumbstickY, kbSt.rightThumbstickY),
        PickLargerAxis(scriptSt.rightThumbstickY, liveSt.rightThumbstickY));
    return merged;
}

bool IsStateActive(const GameInputGamepadState& st) noexcept {
    return st.buttons != GameInputGamepadNone ||
           st.leftTrigger != 0.0f || st.rightTrigger != 0.0f ||
           st.leftThumbstickX != 0.0f || st.leftThumbstickY != 0.0f ||
           st.rightThumbstickX != 0.0f || st.rightThumbstickY != 0.0f;
}

bool AreStatesEqual(const GameInputGamepadState& a, const GameInputGamepadState& b) noexcept {
    return a.buttons == b.buttons &&
           a.leftTrigger == b.leftTrigger &&
           a.rightTrigger == b.rightTrigger &&
           a.leftThumbstickX == b.leftThumbstickX &&
           a.leftThumbstickY == b.leftThumbstickY &&
           a.rightThumbstickX == b.rightThumbstickX &&
           a.rightThumbstickY == b.rightThumbstickY;
}

class VirtualGamepadDevice final : public IGameInputDevice {
public:
    VirtualGamepadDevice() {
        std::memset(&info_, 0, sizeof(info_));
        info_.infoSize = sizeof(info_);
        info_.vendorId = 0x045E;
        info_.productId = 0x0B12;
        info_.deviceFamily = GameInputFamilyXboxOne;
        info_.capabilities = GameInputDeviceCapabilityNone;
        info_.supportedInput = GameInputKindGamepad;
        info_.supportedRumbleMotors = GameInputRumbleNone;
        for (int i = 0; i < 32; ++i) {
            info_.deviceId.value[i] = static_cast<uint8_t>(0xA0 + i);
            info_.deviceRootId.value[i] = static_cast<uint8_t>(0xB0 + i);
        }
        static const char kName[] = "Xbox Wireless Controller (PC Compat)";
        displayName_.sizeInBytes = sizeof(kName) - 1;
        displayName_.codePointCount = sizeof(kName) - 1;
        displayName_.data = kName;
        info_.displayName = &displayName_;
        info_.gamepadInfo = &gpInfo_;
        g_liveComObjects.fetch_add(1);
    }
    ~VirtualGamepadDevice() { g_liveComObjects.fetch_sub(1); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInputDevice)) {
            *ppv = static_cast<IGameInputDevice*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }

    GameInputDeviceInfo const* STDMETHODCALLTYPE GetDeviceInfo() override { return &info_; }
    GameInputDeviceStatus STDMETHODCALLTYPE GetDeviceStatus() override {
        return static_cast<GameInputDeviceStatus>(GameInputDeviceConnected | GameInputDeviceInputEnabled);
    }
    void STDMETHODCALLTYPE GetBatteryState(GameInputBatteryState* st) override {
        if (st) {
            std::memset(st, 0, sizeof(*st));
            st->status = GameInputBatteryNotPresent;
            st->remainingCapacity = 1.0f;
            st->fullChargeCapacity = 1.0f;
        }
    }
    HRESULT STDMETHODCALLTYPE CreateForceFeedbackEffect(uint32_t, GameInputForceFeedbackParams const*, IGameInputForceFeedbackEffect** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    bool STDMETHODCALLTYPE IsForceFeedbackMotorPoweredOn(uint32_t) override { return false; }
    void STDMETHODCALLTYPE SetForceFeedbackMotorGain(uint32_t, float) override {}
    HRESULT STDMETHODCALLTYPE SetHapticMotorState(uint32_t, GameInputHapticFeedbackParams const*) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE SetRumbleState(GameInputRumbleParams const*) override {}
    void STDMETHODCALLTYPE SetInputSynchronizationState(bool) override {}
    void STDMETHODCALLTYPE SendInputSynchronizationHint() override {}
    void STDMETHODCALLTYPE PowerOff() override {}
    HRESULT STDMETHODCALLTYPE CreateRawDeviceReport(uint32_t, GameInputRawDeviceReportKind, IGameInputRawDeviceReport** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetRawDeviceFeature(uint32_t, IGameInputRawDeviceReport** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetRawDeviceFeature(IGameInputRawDeviceReport*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendRawDeviceOutput(IGameInputRawDeviceReport*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendRawDeviceOutputWithResponse(IGameInputRawDeviceReport*, IGameInputRawDeviceReport** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE ExecuteRawDeviceIoControl(uint32_t, size_t, void const*, size_t, void*, size_t* outSz) override {
        if (outSz) *outSz = 0;
        return E_NOTIMPL;
    }
    bool STDMETHODCALLTYPE AcquireExclusiveRawDeviceAccess(uint64_t) override { return false; }
    void STDMETHODCALLTYPE ReleaseExclusiveRawDeviceAccess() override {}

private:
    std::atomic<ULONG> ref_{1};
    GameInputDeviceInfo info_{};
    GameInputString displayName_{};
    GameInputGamepadInfo gpInfo_{};
};

class VirtualGamepadReading final : public IGameInputReading {
public:
    VirtualGamepadReading(VirtualGamepadDevice* dev, uint64_t seq, uint64_t ts, GameInputGamepadState st)
        : dev_(dev), seq_(seq), ts_(ts), state_(st) {
        if (dev_) dev_->AddRef();
        g_liveComObjects.fetch_add(1);
    }
    ~VirtualGamepadReading() {
        if (dev_) dev_->Release();
        g_liveComObjects.fetch_sub(1);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInputReading)) {
            *ppv = static_cast<IGameInputReading*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }

    GameInputKind STDMETHODCALLTYPE GetInputKind() override { return GameInputKindGamepad; }
    uint64_t STDMETHODCALLTYPE GetSequenceNumber(GameInputKind) override { return seq_; }
    uint64_t STDMETHODCALLTYPE GetTimestamp() override { return ts_; }
    void STDMETHODCALLTYPE GetDevice(IGameInputDevice** device) override {
        if (!device) return;
        *device = dev_;
        if (dev_) dev_->AddRef();
    }
    bool STDMETHODCALLTYPE GetRawReport(IGameInputRawDeviceReport** report) override {
        if (report) *report = nullptr;
        return false;
    }
    uint32_t STDMETHODCALLTYPE GetControllerAxisCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerAxisState(uint32_t, float*) override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerButtonCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerButtonState(uint32_t, bool*) override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerSwitchCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetControllerSwitchState(uint32_t, GameInputSwitchPosition*) override { return 0; }
    uint32_t STDMETHODCALLTYPE GetKeyCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetKeyState(uint32_t, GameInputKeyState*) override { return 0; }
    bool STDMETHODCALLTYPE GetMouseState(GameInputMouseState*) override { return false; }
    uint32_t STDMETHODCALLTYPE GetTouchCount() override { return 0; }
    uint32_t STDMETHODCALLTYPE GetTouchState(uint32_t, GameInputTouchState*) override { return 0; }
    bool STDMETHODCALLTYPE GetMotionState(GameInputMotionState*) override { return false; }
    bool STDMETHODCALLTYPE GetArcadeStickState(GameInputArcadeStickState*) override { return false; }
    bool STDMETHODCALLTYPE GetFlightStickState(GameInputFlightStickState*) override { return false; }
    bool STDMETHODCALLTYPE GetGamepadState(GameInputGamepadState* state) override {
        if (!state) return false;
        *state = state_;
        return true;
    }
    bool STDMETHODCALLTYPE GetRacingWheelState(GameInputRacingWheelState*) override { return false; }
    bool STDMETHODCALLTYPE GetUiNavigationState(GameInputUiNavigationState*) override { return false; }

private:
    std::atomic<ULONG> ref_{1};
    VirtualGamepadDevice* dev_ = nullptr;
    uint64_t seq_ = 0;
    uint64_t ts_ = 0;
    GameInputGamepadState state_{};
};

class GameInputProxy final : public IGameInput {
public:
    explicit GameInputProxy(IGameInput* real) : real_(real) {
        auto& config = GetVirtualConfig();
        if (config.enabled) {
            virtualDev_ = new VirtualGamepadDevice();
            liveController_ = &config.liveController;
            if (!liveController_->Start()) liveController_ = nullptr;
            pc_compat::Trace("[pc_compat][gameinput] virtual gamepad armed script=%zu live=%u kb=%u mouse=%u xinput=%u",
                config.script.size(),
                liveController_ ? 1u : 0u,
                config.kbEnabled ? 1u : 0u,
                config.mouseEnabled ? 1u : 0u,
                (config.xinputEnabled && EnsureXInputLoaded() != nullptr) ? 1u : 0u);
        }
        g_liveComObjects.fetch_add(1);
    }
    ~GameInputProxy() {
        if (readingTimer_) {
            SetThreadpoolTimer(readingTimer_, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(readingTimer_, TRUE);
            CloseThreadpoolTimer(readingTimer_);
        }
        for (const auto& callback : callbacks_) {
            {
                std::lock_guard lock(callback->ownerMutex);
                callback->owner = nullptr;
            }
            if (callback->nativeToken != GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE) {
                real_->StopCallback(callback->nativeToken);
                if (!real_->UnregisterCallback(callback->nativeToken, UINT64_MAX)) {
                    // Keep an inert context readable if a provider cannot drain its callback.
                    callback->pending.clear();
                    callback->undrained = callback;
                }
            }
        }
        callbacks_.clear();
        if (releaseWork_) CloseThreadpoolWork(releaseWork_);
        if (liveController_) liveController_->Stop();
        if (currentReading_) currentReading_->Release();
        if (virtualDev_) virtualDev_->Release();
        if (real_) real_->Release();
        g_liveComObjects.fetch_sub(1);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInput)) {
            *ppv = static_cast<IGameInput*>(this);
            AddRef();
            return S_OK;
        }
        // The host and title share an IID but differ at the Guide/SystemButton
        // slot. Never return an unaudited raw host interface from this proxy.
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }

    uint64_t STDMETHODCALLTYPE GetCurrentTimestamp() override {
        return real_ ? real_->GetCurrentTimestamp() : NextTimestamp();
    }

    HRESULT STDMETHODCALLTYPE GetCurrentReading(GameInputKind kind, IGameInputDevice* dev, IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        const bool virtualDeviceRequested = virtualDev_ && dev == virtualDev_;
        const bool allowVirtual = virtualDev_ && (!dev || virtualDeviceRequested) &&
            (kind & GameInputKindGamepad) != 0;
        auto* native = real_;
        if (allowVirtual) {
            std::lock_guard lock(sampleMutex_);
            const auto& current = SampleAndAdvanceLocked();
            if (virtualDeviceRequested || startup_.held) return MakeReadingLocked(current, reading);
            const bool active = IsStateActive(current.state);
            const bool wasActive = wasVirtualActive_;
            wasVirtualActive_ = active;
            if (active || current.xinputConnected || wasActive || !native) {
                return MakeReadingLocked(current, reading);
            }
        } else if (virtualDeviceRequested) {
            return GAMEINPUT_E_READING_NOT_FOUND;
        }
        const HRESULT hr = native ? FilterNative(native->GetCurrentReading(kind, dev, reading), reading)
                                  : GAMEINPUT_E_READING_NOT_FOUND;
        if (allowVirtual && IsReadingUnavailable(hr)) {
            std::lock_guard lock(sampleMutex_);
            return MakeReadingLocked(SampleAndAdvanceLocked(), reading);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetNextReading(IGameInputReading* refReading, GameInputKind kind, IGameInputDevice* dev, IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        if (!refReading) return E_INVALIDARG;
        const bool virtualReference = IsVirtualReading(refReading);
        if (virtualDev_ && (dev == virtualDev_ || virtualReference)) {
            if ((kind & GameInputKindGamepad) == 0 || !virtualReference || (dev && dev != virtualDev_))
                return GAMEINPUT_E_READING_NOT_FOUND;
            const uint64_t seq = refReading->GetSequenceNumber(GameInputKindGamepad);
            std::lock_guard<std::mutex> lock(sampleMutex_);
            SampleAndAdvanceLocked();
            if (startup_.held) return GAMEINPUT_E_READING_NOT_FOUND;
            if (seq < HistoryAt(0).seq) return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
            if (seq >= HistoryAt(historyCount_ - 1).seq) return GAMEINPUT_E_READING_NOT_FOUND;
            const auto& next = HistoryAt(static_cast<size_t>(seq - HistoryAt(0).seq + 1));
            wasVirtualActive_ = IsStateActive(next.state);
            return MakeReadingLocked(next, reading);
        }
        auto* native = real_;
        if (!native) return GAMEINPUT_E_READING_NOT_FOUND;
        if (!AcceptReading(refReading)) return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
        if (!virtualDev_ || dev || !(kind & GameInputKindGamepad)) {
            return FilterNative(native->GetNextReading(refReading, kind, dev, reading), reading);
        }

        // A native reference cannot be used to fabricate a virtual successor.
        // Compare timestamps with the real stream and return the earlier candidate.
        Snapshot candidate{};
        const uint64_t ts = refReading->GetTimestamp();
        {
            std::lock_guard<std::mutex> lock(sampleMutex_);
            SampleAndAdvanceLocked();
            for (size_t i = 0; i < historyCount_; ++i) {
                const auto& entry = HistoryAt(i);
                if (entry.ts > ts && (entry.xinputConnected || IsStateActive(entry.state) ||
                    (i && IsStateActive(HistoryAt(i - 1).state)))) {
                    candidate = entry;
                    break;
                }
            }
        }
        const HRESULT hr = FilterNative(native->GetNextReading(refReading, kind, dev, reading), reading);
        if (!candidate.seq || (FAILED(hr) && !IsReadingUnavailable(hr))) return hr;
        if (SUCCEEDED(hr) && *reading && (*reading)->GetTimestamp() <= candidate.ts) return hr;
        if (*reading) { (*reading)->Release(); *reading = nullptr; }
        std::lock_guard lock(sampleMutex_);
        if (RefreshStartupLocked() || candidate.seq < firstVisibleSequence_)
            return GAMEINPUT_E_READING_NOT_FOUND;
        return MakeReadingLocked(candidate, reading);
    }

    HRESULT STDMETHODCALLTYPE GetPreviousReading(IGameInputReading* refReading, GameInputKind kind, IGameInputDevice* dev, IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        if (!refReading) return E_INVALIDARG;
        const bool virtualReference = IsVirtualReading(refReading);
        if (virtualDev_ && (dev == virtualDev_ || virtualReference)) {
            if ((kind & GameInputKindGamepad) == 0 || !virtualReference || (dev && dev != virtualDev_))
                return GAMEINPUT_E_READING_NOT_FOUND;
            const uint64_t seq = refReading->GetSequenceNumber(GameInputKindGamepad);
            std::lock_guard<std::mutex> lock(sampleMutex_);
            if (RefreshStartupLocked() || !historyCount_) return GAMEINPUT_E_READING_NOT_FOUND;
            const auto oldest = HistoryAt(0).seq;
            if (seq < oldest) return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
            if (seq == oldest || seq > HistoryAt(historyCount_ - 1).seq)
                return GAMEINPUT_E_READING_NOT_FOUND;
            return MakeReadingLocked(HistoryAt(static_cast<size_t>(seq - oldest - 1)), reading);
        }
        auto* native = real_;
        if (!native) return GAMEINPUT_E_READING_NOT_FOUND;
        if (!AcceptReading(refReading)) return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
        return FilterNative(native->GetPreviousReading(refReading, kind, dev, reading), reading);
    }

    HRESULT STDMETHODCALLTYPE GetTemporalReading(uint64_t ts, IGameInputDevice* dev, IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        if (virtualDev_ && dev == virtualDev_) {
            std::lock_guard<std::mutex> lock(sampleMutex_);
            if (RefreshStartupLocked()) return GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE;
            for (size_t i = 0; i < historyCount_; ++i) {
                const auto& entry = HistoryAt(i);
                if (entry.ts == ts) return MakeReadingLocked(entry, reading);
                if (entry.ts > ts) break;
            }
            return GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE;
        }
        auto* native = real_;
        if (!native) return GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE;
        return FilterNative(native->GetTemporalReading(ts, dev, reading), reading, GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE);
    }

    HRESULT STDMETHODCALLTYPE RegisterReadingCallback(IGameInputDevice* dev, GameInputKind kind, float thresh, void* ctx, GameInputReadingCallback cb, GameInputCallbackToken* tok) override {
        auto* native = real_;
        // Keep one token namespace even for native-only input. Raw reading
        // callbacks would bypass a hold beginning after registration.
        if (tok) *tok = GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE;
        if (!cb || !std::isfinite(thresh) || thresh < 0.0f) return E_INVALIDARG;
        const bool useNative = native && (!dev || dev != virtualDev_);
        if (!useNative && (!virtualDev_ || (dev && dev != virtualDev_))) return GAMEINPUT_E_DEVICE_NOT_FOUND;
        const bool useVirtual = virtualDev_ && (!dev || dev == virtualDev_) && (kind & GameInputKindGamepad) != 0;
        std::shared_ptr<CallbackRegistration> registration;
        HRESULT hr = NewCallback(useNative, useVirtual, registration);
        if (FAILED(hr)) return hr;
        registration->reading = cb;
        registration->context = ctx;
        registration->threshold = thresh;
        return CompleteRegistration(registration, tok, useNative, [&](GameInputCallbackToken* token) {
            return native->RegisterReadingCallback(dev, kind, thresh, registration.get(), &OnNativeReading, token);
        });
    }

    HRESULT STDMETHODCALLTYPE RegisterDeviceCallback(
        IGameInputDevice* dev, GameInputKind kind, GameInputDeviceStatus filter,
        GameInputEnumerationKind enumKind, void* ctx, GameInputDeviceCallback cb,
        GameInputCallbackToken* tok) override {
        auto* native = real_;
        if (tok) *tok = GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE;
        if (!cb || enumKind < GameInputNoEnumeration || enumKind > GameInputBlockingEnumeration) return E_INVALIDARG;
        const bool useNative = native && (!dev || dev != virtualDev_);
        const bool useVirtual = virtualDev_ && (!dev || dev == virtualDev_);
        if (!useNative && !useVirtual) return GAMEINPUT_E_DEVICE_NOT_FOUND;
        std::shared_ptr<CallbackRegistration> registration;
        HRESULT hr = NewCallback(useNative, false, registration);
        if (FAILED(hr)) return hr;
        registration->device = cb;
        registration->context = ctx;
        const ProxyCallbackReference keepAlive(this);
        hr = CompleteRegistration(registration, tok, useNative, [&](GameInputCallbackToken* token) {
            return native->RegisterDeviceCallback(dev, kind, filter, enumKind, registration.get(), &OnNativeDevice, token);
        });
        if (FAILED(hr) || !useVirtual || enumKind == GameInputNoEnumeration || (kind & GameInputKindGamepad) == 0) return hr;
        const auto status = virtualDev_->GetDeviceStatus();
        if ((status & filter) == 0) return hr;
        {
            std::lock_guard lock(callbacksMutex_);
            if (registration->stopped) return hr;
            registration->invokingThread = GetCurrentThreadId();
        }
        {
            LocalCallbackScope call(this, registration->token);
            cb(registration->token, ctx, virtualDev_, NextTimestamp(), status, GameInputDeviceNoStatus);
        }
        FinishLocalInvocation(*registration);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE RegisterGuideButtonCallback(IGameInputDevice*, void*, GameInputGuideButtonCallback cb, GameInputCallbackToken* tok) override {
        if (tok) *tok = 0;
        if (!cb) return E_INVALIDARG;
        // Windows SDK 28000 uses a different five-argument SystemButton slot
        // with the same IID. Reject until a host-version-aware bridge exists.
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE RegisterKeyboardLayoutCallback(IGameInputDevice* dev, void* ctx, GameInputKeyboardLayoutCallback cb, GameInputCallbackToken* tok) override {
        auto* native = real_;
        if (!native || (virtualDev_ && dev == virtualDev_)) {
            if (tok) *tok = 0;
            return E_NOTIMPL;
        }
        if (tok) *tok = GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE;
        if (!cb) return E_INVALIDARG;
        std::shared_ptr<CallbackRegistration> registration;
        const HRESULT hr = NewCallback(true, false, registration);
        if (FAILED(hr)) return hr;
        registration->keyboard = cb;
        registration->context = ctx;
        return CompleteRegistration(registration, tok, true, [&](GameInputCallbackToken* token) {
            return native->RegisterKeyboardLayoutCallback(dev, registration.get(), &OnNativeKeyboard, token);
        });
    }

    void STDMETHODCALLTYPE StopCallback(GameInputCallbackToken tok) override {
        std::vector<PendingNativeReading> discarded;
        std::unique_lock lock(callbacksMutex_);
        const auto it = FindCallbackLocked(ResolveLocalCallbackToken(tok));
        if (it == callbacks_.end()) return;
        const auto registration = *it;
        registration->stopped = true;
        registration->pending.swap(discarded);
        StopNativeLocked(lock, *registration);
    }
    bool STDMETHODCALLTYPE UnregisterCallback(GameInputCallbackToken tok, uint64_t timeoutUs) override {
        auto* native = real_;
        const auto token = ResolveLocalCallbackToken(tok);
        if (LocalCallbackScope::Invoking(this, token)) return false;
        using namespace std::chrono;
        const auto now = steady_clock::now();
        const auto maxUs = duration_cast<microseconds>(steady_clock::time_point::max() - now);
        const auto deadline = now + microseconds((std::min)(timeoutUs, static_cast<uint64_t>(maxUs.count())));
        std::unique_lock lock(callbacksMutex_);
        const auto it = FindCallbackLocked(token);
        if (it == callbacks_.end() || (*it)->opening || (*it)->unregistering) return false;
        const auto registration = *it;
        registration->stopped = true;
        registration->unregistering = true;
        if (!callbacksCv_.wait_until(lock, deadline, [&] { return !registration->stopInProgress; })) {
            registration->unregistering = false;
            return false;
        }
        const auto nativeToken = registration->nativeToken;
        if (nativeToken != GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE) {
            const auto remaining = duration_cast<microseconds>(deadline - steady_clock::now()).count();
            lock.unlock();
            const bool drained = native->UnregisterCallback(nativeToken,
                remaining > 0 ? static_cast<uint64_t>(remaining) : 0u);
            lock.lock();
            if (!drained) {
                registration->unregistering = false;
                return false;
            }
            registration->nativeToken = GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE;
        }
        if (!callbacksCv_.wait_until(lock, deadline, [&] { return registration->invokingThread == 0; })) {
            registration->unregistering = false;
            return false;
        }
        callbacks_.erase(FindCallbackLocked(token));
        lock.unlock();
        return true;
    }
    HRESULT STDMETHODCALLTYPE CreateDispatcher(IGameInputDispatcher** d) override {
        if (real_) return real_->CreateDispatcher(d);
        if (!d) return E_POINTER;
        *d = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateAggregateDevice(GameInputKind k, IGameInputDevice** d) override {
        auto* native = real_;
        return native ? native->CreateAggregateDevice(k, d) : UnknownDevice(d);
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromId(APP_LOCAL_DEVICE_ID const* id, IGameInputDevice** d) override {
        if (!d) return E_POINTER;
        if (virtualDev_ && id && std::memcmp(id, &virtualDev_->GetDeviceInfo()->deviceId, sizeof(*id)) == 0) {
            *d = virtualDev_;
            virtualDev_->AddRef();
            return S_OK;
        }
        auto* native = real_;
        return native ? native->FindDeviceFromId(id, d) : UnknownDevice(d);
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromObject(IUnknown* obj, IGameInputDevice** d) override {
        auto* native = real_;
        return native ? native->FindDeviceFromObject(obj, d) : UnknownDevice(d);
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformHandle(HANDLE h, IGameInputDevice** d) override {
        auto* native = real_;
        return native ? native->FindDeviceFromPlatformHandle(h, d) : UnknownDevice(d);
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformString(LPCWSTR s, IGameInputDevice** d) override {
        auto* native = real_;
        return native ? native->FindDeviceFromPlatformString(s, d) : UnknownDevice(d);
    }
    HRESULT STDMETHODCALLTYPE EnableOemDeviceSupport(uint16_t v, uint16_t p, uint8_t i, uint8_t c) override {
        auto* native = real_;
        return native ? native->EnableOemDeviceSupport(v, p, i, c) : E_NOTIMPL;
    }
    void STDMETHODCALLTYPE SetFocusPolicy(GameInputFocusPolicy policy) override {
        if (real_) real_->SetFocusPolicy(policy);
    }

private:
    struct ReadingRelease {
        void operator()(IGameInputReading* reading) const noexcept { reading->Release(); }
    };
    using ReadingRef = std::unique_ptr<IGameInputReading, ReadingRelease>;

    struct PendingNativeReading {
        ReadingRef reading;
        uint64_t timestamp;
        bool overrun;
    };

    struct CallbackRegistration {
        // The provider uses the stable record as callback context. The owner
        // lock lets teardown detach it before draining a native registration.
        std::mutex ownerMutex;
        GameInputProxy* owner = nullptr;
        std::shared_ptr<CallbackRegistration> undrained;
        GameInputCallbackToken token = GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE;
        GameInputCallbackToken nativeToken = GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE;
        DWORD invokingThread = 0;
        void* context = nullptr;
        GameInputReadingCallback reading = nullptr;
        GameInputDeviceCallback device = nullptr;
        GameInputKeyboardLayoutCallback keyboard = nullptr;
        float threshold = 0.0f;
        bool opening = true;
        bool unregistering = false;
        bool nativeStopIssued = false;
        bool stopInProgress = false;
        bool sampleVirtual = false;
        bool stopped = false;
        bool overrun = false;
        uint64_t lastTimestamp = 0;
        uint64_t seenSequence = 0;
        GameInputGamepadState reported{};
        std::vector<PendingNativeReading> pending;
    };

    // Blocking device enumeration can nest in another callback. CURRENT
    // follows the innermost call, while an explicit unregister must reject
    // any active outer callback on this thread as well.
    struct LocalCallbackScope {
        LocalCallbackScope(const GameInputProxy* owner, GameInputCallbackToken callbackToken) noexcept
            : input(owner), token(callbackToken), previous(current) {
            current = this;
        }
        ~LocalCallbackScope() { current = previous; }
        static bool Invoking(const GameInputProxy* input, GameInputCallbackToken token) noexcept {
            for (auto* call = current; call; call = call->previous) {
                if (call->input == input && call->token == token) return true;
            }
            return false;
        }
        const GameInputProxy* input;
        GameInputCallbackToken token;
        const LocalCallbackScope* previous;
        inline static thread_local const LocalCallbackScope* current = nullptr;
    };

    struct ProxyCallbackReference {
        explicit ProxyCallbackReference(GameInputProxy* owner) noexcept : input(owner) { input->AddRef(); }
        ~ProxyCallbackReference() { input->Release(); }
        GameInputProxy* input;
    };

    GameInputCallbackToken ResolveLocalCallbackToken(GameInputCallbackToken token) const noexcept {
        if (token != GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE) return token;
        const auto* invocation = LocalCallbackScope::current;
        return invocation && invocation->input == this ?
            invocation->token : GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE;
    }

    using CallbackRegistrations = std::vector<std::shared_ptr<CallbackRegistration>>;
    CallbackRegistrations::iterator FindCallbackLocked(GameInputCallbackToken token) noexcept {
        return std::find_if(callbacks_.begin(), callbacks_.end(),
            [token](const auto& callback) { return callback->token == token; });
    }

    static HRESULT CallbackSystemError() noexcept {
        const DWORD error = GetLastError();
        return error ? HRESULT_FROM_WIN32(error) : E_OUTOFMEMORY;
    }

    HRESULT NewCallback(bool useNative, bool useVirtual, std::shared_ptr<CallbackRegistration>& registration) {
        try {
            registration = std::make_shared<CallbackRegistration>();
            std::lock_guard lock(callbacksMutex_);
            if (nextCallbackToken_ == GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE) return E_OUTOFMEMORY;
            if (useVirtual && !readingTimer_) {
                readingTimer_ = CreateThreadpoolTimer(&ReadingTimerCallback, this, nullptr);
                if (!readingTimer_) return CallbackSystemError();
            }
            if (useNative && !releaseWork_) {
                releaseWork_ = CreateThreadpoolWork(&ReleaseAfterNativeCallback, this, nullptr);
                if (!releaseWork_) return CallbackSystemError();
            }
            registration->owner = this;
            registration->token = nextCallbackToken_++;
            registration->sampleVirtual = useVirtual;
            callbacks_.push_back(registration);
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

    template<class RegisterNative>
    HRESULT CompleteRegistration(const std::shared_ptr<CallbackRegistration>& registration,
        GameInputCallbackToken* output, bool useNative, RegisterNative registerNative) {
        const ProxyCallbackReference keepAlive(this);
        GameInputCallbackToken nativeToken = GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE;
        HRESULT hr = useNative ? registerNative(&nativeToken) : S_OK;
        if (useNative && SUCCEEDED(hr) && nativeToken == GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE) hr = E_UNEXPECTED;
        std::unique_lock lock(callbacksMutex_);
        if (nativeToken != GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE) registration->nativeToken = nativeToken;
        if (FAILED(hr)) registration->stopped = true;
        if (registration->stopped) StopNativeLocked(lock, *registration);
        registration->opening = false;
        if (FAILED(hr)) {
            lock.unlock();
            // Normally SDK failure yields no token. Retain the stopped record
            // until a provider that returned a token has drained it.
            UnregisterCallback(registration->token, UINT64_MAX);
            return hr;
        }
        if (registration->sampleVirtual && !registration->stopped) {
            std::lock_guard sampleLock(sampleMutex_);
            const auto& snapshot = SampleAndAdvanceLocked();
            registration->seenSequence = snapshot.seq;
            registration->reported = snapshot.state;
            if (!readingTimerPending_) ScheduleReadingTimerLocked();
        }
        if (output) *output = registration->token;
        return hr;
    }

    void StopNativeLocked(std::unique_lock<std::mutex>& lock, CallbackRegistration& registration) noexcept {
        const auto nativeToken = registration.nativeToken;
        if (nativeToken == GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE || registration.nativeStopIssued ||
            registration.unregistering) return;
        registration.nativeStopIssued = true;
        registration.stopInProgress = true;
        lock.unlock();
        real_->StopCallback(nativeToken);
        lock.lock();
        registration.stopInProgress = false;
        callbacksCv_.notify_all();
    }

    bool TryRetainForCallback() noexcept {
        ULONG refs = ref_.load(std::memory_order_acquire);
        while (refs != 0) {
            if (ref_.compare_exchange_weak(refs, refs + 1,
                    std::memory_order_acq_rel, std::memory_order_acquire)) return true;
        }
        return false;
    }

    static void CALLBACK ReleaseAfterNativeCallback(PTP_CALLBACK_INSTANCE instance, void* context, PTP_WORK) noexcept {
        HoldModuleThroughCallback(instance);
        delete static_cast<GameInputProxy*>(context);
    }

    static void HoldModuleThroughCallback(PTP_CALLBACK_INSTANCE instance) noexcept {
        HMODULE module = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(&g_liveComObjects), &module)) {
            FreeLibraryWhenCallbackReturns(instance, module);
        }
    }

    template<class Invoke>
    static void DispatchNative(GameInputCallbackToken token, void* context, Invoke invoke) noexcept {
        auto& registration = *static_cast<CallbackRegistration*>(context);
        GameInputProxy* input;
        {
            std::lock_guard lock(registration.ownerMutex);
            input = registration.owner;
            if (!input || !input->TryRetainForCallback()) return;
        }
        bool stopped;
        {
            std::lock_guard lock(input->callbacksMutex_);
            // Blocking enumeration can invoke the callback before the SDK has
            // returned the registration token to the caller.
            if (registration.opening) registration.nativeToken = token;
            stopped = registration.stopped;
        }
        if (!stopped) {
            LocalCallbackScope call(input, registration.token);
            invoke(*input, registration);
        }
        if (--input->ref_ == 0) {
            // Draining the SDK synchronously here would wait on this callback.
            SubmitThreadpoolWork(input->releaseWork_);
        }
    }

    static void CALLBACK OnNativeReading(GameInputCallbackToken token, void* context,
        IGameInputReading* reading, bool overrun) {
        if (!reading) return;
        DispatchNative(token, context, [&](GameInputProxy& input, CallbackRegistration& registration) {
            if (!input.AcceptReading(reading)) return;
            if (!registration.sampleVirtual) {
                registration.reading(registration.token, registration.context, reading, overrun);
                return;
            }
            input.QueueNativeReading(registration, reading, overrun);
        });
    }

    static void CALLBACK OnNativeDevice(GameInputCallbackToken token, void* context, IGameInputDevice* device,
        uint64_t timestamp, GameInputDeviceStatus current, GameInputDeviceStatus previous) {
        DispatchNative(token, context, [&](GameInputProxy&, CallbackRegistration& registration) {
            registration.device(registration.token, registration.context, device, timestamp, current, previous);
        });
    }

    static void CALLBACK OnNativeKeyboard(GameInputCallbackToken token, void* context, IGameInputDevice* device,
        uint64_t timestamp, uint32_t current, uint32_t previous) {
        DispatchNative(token, context, [&](GameInputProxy&, CallbackRegistration& registration) {
            registration.keyboard(registration.token, registration.context, device, timestamp, current, previous);
        });
    }

    void QueueNativeReading(CallbackRegistration& registration, IGameInputReading* reading, bool overrun) noexcept {
        constexpr size_t kMaxPendingNativeReadings = 64;
        reading->AddRef();
        PendingNativeReading pending{ReadingRef(reading), reading->GetTimestamp(), overrun};
        ReadingRef discarded;
        std::lock_guard lock(callbacksMutex_);
        if (registration.stopped) return;
        auto& queue = registration.pending;
        if (pending.timestamp < registration.lastTimestamp ||
            (queue.size() == kMaxPendingNativeReadings && pending.timestamp < queue.front().timestamp)) {
            registration.overrun = true;
            return;
        }
        if (queue.size() == kMaxPendingNativeReadings) {
            discarded = std::move(queue.front().reading);
            queue.erase(queue.begin());
            registration.overrun = true;
        }
        try {
            const auto insertion = std::upper_bound(queue.begin(), queue.end(), pending.timestamp,
                [](uint64_t timestamp, const PendingNativeReading& value) { return timestamp < value.timestamp; });
            queue.insert(insertion, std::move(pending));
        } catch (const std::bad_alloc&) {
            registration.overrun = true;
        }
    }

    void FinishLocalInvocation(CallbackRegistration& registration) noexcept {
        {
            std::lock_guard lock(callbacksMutex_);
            registration.invokingThread = 0;
        }
        callbacksCv_.notify_all();
    }
    static HRESULT UnknownDevice(IGameInputDevice** d) noexcept {
        if (!d) return E_POINTER;
        *d = nullptr;
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }
    struct Snapshot {
        GameInputGamepadState state{};
        uint64_t seq = 0;
        uint64_t ts = 0;
        bool xinputConnected = false;
    };

    static void CALLBACK ReadingTimerCallback(PTP_CALLBACK_INSTANCE instance, void* context, PTP_TIMER) noexcept {
        auto* self = static_cast<GameInputProxy*>(context);
        if (!self->TryRetainForCallback()) return;
        self->DispatchVirtualReadings();
        if (--self->ref_ == 0) {
            // A client may release its final reference in its callback. Finish
            // this invocation before draining other callbacks in the destructor.
            HoldModuleThroughCallback(instance);
            DisassociateCurrentThreadFromCallback(instance);
            delete self;
        }
    }
    bool HasReadingCallbacksLocked() const noexcept {
        return std::any_of(callbacks_.begin(), callbacks_.end(), [](const auto& registration) {
            return registration->sampleVirtual && !registration->opening && !registration->stopped;
        });
    }

    void ScheduleReadingTimerLocked() noexcept {
        constexpr uint64_t delay = static_cast<uint64_t>(-static_cast<int64_t>(kRefreshIntervalUs * 10));
        FILETIME due{static_cast<DWORD>(delay), static_cast<DWORD>(delay >> 32)};
        // The one-shot timer is scheduled after dispatch, so slow callbacks
        // cannot build up parallel invocations or extra sampling work.
        readingTimerPending_ = true;
        SetThreadpoolTimer(readingTimer_, &due, 0, 0);
    }

    static bool ReadingChanged(const GameInputGamepadState& current,
        const GameInputGamepadState& reported, float threshold) noexcept {
        return current.buttons != reported.buttons ||
            std::fabs(current.leftTrigger - reported.leftTrigger) > threshold ||
            std::fabs(current.rightTrigger - reported.rightTrigger) > threshold ||
            std::fabs(current.leftThumbstickX - reported.leftThumbstickX) > threshold ||
            std::fabs(current.leftThumbstickY - reported.leftThumbstickY) > threshold ||
            std::fabs(current.rightThumbstickX - reported.rightThumbstickX) > threshold ||
            std::fabs(current.rightThumbstickY - reported.rightThumbstickY) > threshold;
    }

    void DispatchVirtualReadings() noexcept {
        uint64_t throughSequence;
        {
            std::lock_guard callbackLock(callbacksMutex_);
            if (!HasReadingCallbacksLocked()) {
                readingTimerPending_ = false;
                return;
            }
            std::lock_guard sampleLock(sampleMutex_);
            throughSequence = SampleAndAdvanceLocked().seq;
        }
        for (size_t delivered = 0; delivered < kHistoryCapacity; ++delivered) {
            std::shared_ptr<CallbackRegistration> selected;
            ReadingRef reading;
            bool overrun = false;
            {
                std::lock_guard callbackLock(callbacksMutex_);
                std::lock_guard sampleLock(sampleMutex_);
                // A callback can re-enter GameInput or outlive an entire
                // pause. Never walk a stale range or replay queued host input.
                if (RefreshStartupLocked() || throughSequence < firstVisibleSequence_) break;
                const uint64_t oldest = HistoryAt(0).seq;
                const Snapshot* chosen = nullptr;
                uint64_t timestamp = UINT64_MAX;
                for (const auto& registration : callbacks_) {
                    if (!registration->sampleVirtual || registration->opening || registration->stopped) continue;
                    if (registration->seenSequence < firstVisibleSequence_) {
                        registration->seenSequence = firstVisibleSequence_ - 1;
                        registration->reported = {};
                        registration->overrun = false;
                    }
                    // Drain stale entries through the normal pop below, so
                    // releasing a provider reading never runs under either lock.
                    if (!registration->pending.empty() &&
                        (!selected || registration->pending.front().timestamp < timestamp)) {
                        selected = registration;
                        timestamp = registration->pending.front().timestamp;
                        chosen = nullptr;
                    }
                    if (registration->seenSequence >= throughSequence) continue;
                    if (registration->seenSequence + 1 < oldest) {
                        registration->seenSequence = oldest - 1;
                        registration->overrun = true;
                    }
                    for (auto sequence = registration->seenSequence + 1; sequence <= throughSequence; ++sequence) {
                        const auto& sample = HistoryAt(static_cast<size_t>(sequence - oldest));
                        if (registration->overrun || ReadingChanged(
                                sample.state, registration->reported, registration->threshold)) {
                            // A provider can publish a late event from before a
                            // reading already delivered by the other provider.
                            if (sample.ts >= registration->lastTimestamp) {
                                if (!selected || sample.ts < timestamp) {
                                    selected = registration;
                                    timestamp = sample.ts;
                                    chosen = &sample;
                                }
                                break;
                            }
                            registration->overrun = true;
                        }
                        registration->seenSequence = sequence;
                    }
                }
                if (!selected) break;
                if (chosen) {
                    IGameInputReading* value = nullptr;
                    if (FAILED(MakeReadingLocked(*chosen, &value))) break;
                    reading.reset(value);
                    selected->seenSequence = chosen->seq;
                    selected->reported = chosen->state;
                } else {
                    reading = std::move(selected->pending.front().reading);
                    overrun = selected->pending.front().overrun;
                    selected->pending.erase(selected->pending.begin());
                }
                if (timestamp >= nativeFloor_) selected->lastTimestamp = timestamp;
                selected->invokingThread = GetCurrentThreadId();
                overrun = overrun || selected->overrun;
                selected->overrun = false;
            }
            if (AcceptReading(reading.get())) {
                LocalCallbackScope call(this, selected->token);
                selected->reading(selected->token, selected->context, reading.get(), overrun);
            }
            FinishLocalInvocation(*selected);
        }
        std::lock_guard lock(callbacksMutex_);
        if (HasReadingCallbacksLocked()) ScheduleReadingTimerLocked();
        else readingTimerPending_ = false;
    }

    static constexpr uint64_t kRefreshIntervalUs = 8000; // ~125 Hz
    static constexpr size_t kHistoryCapacity = 256;
    const Snapshot& HistoryAt(size_t index) const noexcept {
        return history_[(historyStart_ + index) % kHistoryCapacity];
    }
    void PushSnapshot(const Snapshot& snap) noexcept {
        if (historyCount_ == kHistoryCapacity) {
            history_[historyStart_] = snap;
            historyStart_ = (historyStart_ + 1) % kHistoryCapacity;
        } else {
            history_[(historyStart_ + historyCount_) % kHistoryCapacity] = snap;
            ++historyCount_;
        }
    }
    HRESULT MakeReadingLocked(const Snapshot& snap, IGameInputReading** reading) noexcept {
        if (currentReading_ && currentReading_->GetSequenceNumber(GameInputKindGamepad) == snap.seq) {
            currentReading_->AddRef();
            *reading = currentReading_;
            return S_OK;
        }
        auto* result = new (std::nothrow) VirtualGamepadReading(virtualDev_, snap.seq, snap.ts, snap.state);
        if (!result) return E_OUTOFMEMORY;
        if (snap.seq == HistoryAt(historyCount_ - 1).seq) {
            // Keep only the newest immutable reading. A retained COM reference
            // remains valid after the next sample replaces this cache entry.
            if (currentReading_) currentReading_->Release();
            result->AddRef();
            currentReading_ = result;
        }
        *reading = result;
        return S_OK;
    }
    static bool IsReadingUnavailable(HRESULT hr) noexcept {
        return hr == GAMEINPUT_E_READING_NOT_FOUND || hr == GAMEINPUT_E_DEVICE_NOT_FOUND;
    }

    static uint64_t SteadyMicroseconds() noexcept {
        static const double microsecondsPerTick = [] {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            return 1000000.0 / static_cast<double>(freq.QuadPart);
        }();
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        return static_cast<uint64_t>(static_cast<double>(qpc.QuadPart) * microsecondsPerTick);
    }

    uint64_t NextTimestamp() noexcept {
        const uint64_t realTimestamp = real_ ? real_->GetCurrentTimestamp() : 0;
        const uint64_t now = realTimestamp ? realTimestamp : SteadyMicroseconds();
        uint64_t prev = lastTs_.load(std::memory_order_relaxed);
        while (true) {
            const uint64_t next = (now > prev) ? now : (prev + 1ull);
            if (lastTs_.compare_exchange_weak(prev, next, std::memory_order_relaxed)) {
                return next;
            }
        }
    }

    // Only script time freezes. Public timestamps stay in the provider's
    // clock domain, so delayed host callbacks and historical reads can be
    // rejected even if no input polling took place during the hold.
    bool RefreshStartupLocked() noexcept {
        const auto next = ReadStartupInput();
        if (next.held != startup_.held || (!next.held && next.pausedMs != startup_.pausedMs)) {
            if (!next.held) nativeFloor_ = GetCurrentTimestamp();
            if (!startup_.held) {
                firstVisibleSequence_ = sequence_ + 1;
                historyStart_ = historyCount_ = 0;
            }
            lastSampleUs_ = 0;
            wasVirtualActive_ = false;
            mouseTracker_ = {};
        }
        startup_ = next;
        return next.held;
    }

    bool AcceptReading(IGameInputReading* reading) noexcept {
        const auto timestamp = reading->GetTimestamp();
        std::lock_guard lock(sampleMutex_);
        return !RefreshStartupLocked() && timestamp >= nativeFloor_;
    }

    HRESULT FilterNative(HRESULT hr, IGameInputReading** reading,
                         HRESULT unavailable = GAMEINPUT_E_READING_NOT_FOUND) noexcept {
        if (SUCCEEDED(hr) && *reading && !AcceptReading(*reading)) {
            (*reading)->Release();
            *reading = nullptr;
            return unavailable;
        }
        return hr;
    }

    const Snapshot& SampleAndAdvanceLocked() noexcept {
        // Check before the refresh cache. The very first held read must
        // already be neutral, without querying the keyboard or moving the cursor.
        if (RefreshStartupLocked()) {
            if (!historyCount_) PushSnapshot(Snapshot{{}, ++sequence_, NextTimestamp(), false});
            return HistoryAt(historyCount_ - 1);
        }
        const uint64_t sampleUs = SteadyMicroseconds();
        const bool refreshDue = !historyCount_ || sampleUs - lastSampleUs_ >= kRefreshIntervalUs;
        if (!refreshDue) return HistoryAt(historyCount_ - 1);
        lastSampleUs_ = sampleUs;
        bool xinputConnected = false;
        GameInputGamepadState scriptSt{};
        GameInputGamepadState liveSt{};
        uint64_t liveSeq = 0;
        ULONGLONG elapsedMs = 0;
        const GameInputGamepadState st = SampleVirtualState(
            mouseTracker_, startup_, sampleUs, xinputConnected, scriptSt, liveSt, liveSeq, elapsedMs);
        auto traceState = [&](const char* kind, const GameInputGamepadState& cur,
                              const GameInputGamepadState& prev, bool hasSeq, uint64_t seq) noexcept {
            if (IsStateActive(cur)) {
                if (hasSeq) {
                    pc_compat::Trace(
                        "[pc_compat][gameinput] %s active seq=%llu buttons=0x%X lt=%.2f rt=%.2f ls=(%.2f,%.2f) rs=(%.2f,%.2f) at=%llums",
                        kind, static_cast<unsigned long long>(seq), static_cast<unsigned>(cur.buttons),
                        cur.leftTrigger, cur.rightTrigger, cur.leftThumbstickX, cur.leftThumbstickY,
                        cur.rightThumbstickX, cur.rightThumbstickY, static_cast<unsigned long long>(elapsedMs));
                } else {
                    pc_compat::Trace(
                        "[pc_compat][gameinput] %s active buttons=0x%X lt=%.2f rt=%.2f ls=(%.2f,%.2f) rs=(%.2f,%.2f) at=%llums",
                        kind, static_cast<unsigned>(cur.buttons),
                        cur.leftTrigger, cur.rightTrigger, cur.leftThumbstickX, cur.leftThumbstickY,
                        cur.rightThumbstickX, cur.rightThumbstickY, static_cast<unsigned long long>(elapsedMs));
                }
            } else if (hasSeq) {
                pc_compat::Trace("[pc_compat][gameinput] %s released seq=%llu prevButtons=0x%X at=%llums",
                    kind, static_cast<unsigned long long>(seq), static_cast<unsigned>(prev.buttons),
                    static_cast<unsigned long long>(elapsedMs));
            } else {
                pc_compat::Trace("[pc_compat][gameinput] %s released prevButtons=0x%X at=%llums",
                    kind, static_cast<unsigned>(prev.buttons), static_cast<unsigned long long>(elapsedMs));
            }
        };
        if (!GetVirtualConfig().script.empty() && !AreStatesEqual(scriptSt, lastScriptState_)) {
            traceState("script", scriptSt, lastScriptState_, false, 0);
            lastScriptState_ = scriptSt;
        }
        if (GetVirtualConfig().liveController.IsConfigured() &&
            (!AreStatesEqual(liveSt, lastLiveState_) || (IsStateActive(liveSt) && liveSeq != lastLiveSeq_))) {
            traceState("live", liveSt, lastLiveState_, true, liveSeq);
            lastLiveState_ = liveSt;
            lastLiveSeq_ = liveSeq;
        }
        PushSnapshot(Snapshot{st, ++sequence_, NextTimestamp(), xinputConnected});
        return HistoryAt(historyCount_ - 1);
    }

    bool IsVirtualReading(IGameInputReading* r) const noexcept {
        if (!r || !virtualDev_) return false;
        IGameInputDevice* d = nullptr;
        r->GetDevice(&d);
        const bool match = (d == virtualDev_);
        if (d) d->Release();
        return match;
    }

    std::atomic<ULONG> ref_{1};
    IGameInput* real_ = nullptr;
    VirtualGamepadDevice* virtualDev_ = nullptr;
    LiveInputController* liveController_ = nullptr;
    std::mutex callbacksMutex_;
    std::condition_variable callbacksCv_;
    CallbackRegistrations callbacks_;
    GameInputCallbackToken nextCallbackToken_ = 1;
    PTP_TIMER readingTimer_ = nullptr;
    PTP_WORK releaseWork_ = nullptr;
    bool readingTimerPending_ = false;
    std::atomic<uint64_t> lastTs_{0};
    std::mutex sampleMutex_;
    StartupInput startup_{};
    uint64_t nativeFloor_ = 0;
    uint64_t sequence_ = 0;
    uint64_t firstVisibleSequence_ = 0;
    bool wasVirtualActive_ = false;
    uint64_t lastSampleUs_ = 0;
    VirtualGamepadReading* currentReading_ = nullptr;
    MouseLookTracker mouseTracker_{};
    // Fixed storage: bounded memory, no allocation or shifting on sampling.
    std::array<Snapshot, kHistoryCapacity> history_{};
    size_t historyStart_ = 0;
    size_t historyCount_ = 0;
    GameInputGamepadState lastScriptState_{};
    GameInputGamepadState lastLiveState_{};
    uint64_t lastLiveSeq_ = 0;
};

} // namespace pc_compat_gameinput

#ifndef PC_COMPAT_GAMEINPUT_UNIT_TEST
extern "C" {

HRESULT WINAPI GameInputCreate(IGameInput** gameInput) {
    using namespace pc_compat_gameinput;
    if (!gameInput) return E_POINTER;
    *gameInput = nullptr;
    IGameInput* real = nullptr;
    try {
        const auto& config = GetVirtualConfig();
        HRESULT hr = E_FAIL;
        if (EnsureRealLoaded()) {
            hr = g_realCreate(&real);
            if (FAILED(hr) && real) {
                real->Release();
                real = nullptr;
            }
            if (SUCCEEDED(hr) && !real) hr = E_UNEXPECTED;
        }
        if (!real && !config.enabled) return hr;
        // Always expose the GDKX ABI, including when virtual input is disabled.
        *gameInput = new GameInputProxy(real);
        return S_OK;
    } catch (const std::bad_alloc&) {
        if (real) real->Release();
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI DllCanUnloadNow() {
    using namespace pc_compat_gameinput;
    if (g_liveComObjects.load() != 0) return S_FALSE;
    PFN_DllCanUnloadNow realCanUnload = nullptr;
    {
        std::lock_guard lock(g_sysMutex);
        realCanUnload = g_realCanUnload;
    }
    return realCanUnload ? realCanUnload() : S_OK;
}

HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    using namespace pc_compat_gameinput;
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    return (EnsureRealLoaded() && g_realGetClass)
        ? g_realGetClass(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}

} // extern "C"
#endif

