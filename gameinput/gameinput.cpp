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
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

#include "../debug_trace.h"

namespace pc_compat_gameinput {

using PFN_GameInputCreate = HRESULT(WINAPI*)(IGameInput**);
using PFN_DllCanUnloadNow = HRESULT(WINAPI*)();
using PFN_DllGetClassObject = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
using PFN_BoxPcXsIsMenuPrewarmHoldingInputV1 = BOOL(WINAPI*)() noexcept;

std::atomic<PFN_BoxPcXsIsMenuPrewarmHoldingInputV1> g_menuPrewarmHoldOverride{nullptr};

void SetMenuPrewarmHoldHookForTest(PFN_BoxPcXsIsMenuPrewarmHoldingInputV1 fn) noexcept {
    g_menuPrewarmHoldOverride.store(fn, std::memory_order_release);
}

bool IsMenuPrewarmHoldingInput() noexcept {
    if (const auto overrideFn = g_menuPrewarmHoldOverride.load(std::memory_order_acquire)) {
        return overrideFn() != FALSE;
    }
    static std::atomic<PFN_BoxPcXsIsMenuPrewarmHoldingInputV1> s_d3d12QueryFn{nullptr};
    auto fn = s_d3d12QueryFn.load(std::memory_order_acquire);
    if (!fn) {
        HMODULE d3d12Mod = GetModuleHandleW(L"d3d12_xs.dll");
        if (!d3d12Mod) {
            return false;
        }
        fn = reinterpret_cast<PFN_BoxPcXsIsMenuPrewarmHoldingInputV1>(
            GetProcAddress(d3d12Mod, "BoxPcXsIsMenuPrewarmHoldingInputV1"));
        if (!fn) {
            return false;
        }
        s_d3d12QueryFn.store(fn, std::memory_order_release);
    }
    return fn() != FALSE;
}

struct ScriptHoldClock {
    bool wasHeld = false;
    ULONGLONG holdStartTick = 0;
    ULONGLONG totalPausedMs = 0;

    ULONGLONG AdvanceAndComputeElapsed(ULONGLONG now, ULONGLONG startTick, bool held) noexcept {
        if (held) {
            if (!wasHeld) {
                wasHeld = true;
                holdStartTick = now;
            }
            const ULONGLONG pausedNow = totalPausedMs + ((now >= holdStartTick) ? (now - holdStartTick) : 0ull);
            const ULONGLONG rawElapsed = (now >= startTick) ? (now - startTick) : 0ull;
            return (rawElapsed >= pausedNow) ? (rawElapsed - pausedNow) : 0ull;
        }
        if (wasHeld) {
            wasHeld = false;
            if (now >= holdStartTick) {
                totalPausedMs += (now - holdStartTick);
            }
            holdStartTick = 0;
        }
        const ULONGLONG rawElapsed = (now >= startTick) ? (now - startTick) : 0ull;
        return (rawElapsed >= totalPausedMs) ? (rawElapsed - totalPausedMs) : 0ull;
    }
};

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
HMODULE g_sysMod = nullptr;
PFN_GameInputCreate g_realCreate = nullptr;
PFN_DllCanUnloadNow g_realCanUnload = nullptr;
PFN_DllGetClassObject g_realGetClass = nullptr;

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
    if (g_sysMod) return g_realCreate != nullptr;
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (!n || n >= MAX_PATH - 16) return false;
    std::wstring path(sysDir, n);
    path += L"\\GameInput.dll";
    g_sysMod = LoadLibraryW(path.c_str());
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

bool ReadUtf8File(const std::wstring& path, size_t maxBytes, std::wstring& outText) {
    outText.clear();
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

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < 0 ||
        static_cast<uint64_t>(fileSize.QuadPart) > maxBytes) {
        CloseHandle(hFile);
        return false;
    }

    const size_t totalBytes = static_cast<size_t>(fileSize.QuadPart);
    std::string raw(totalBytes, '\0');
    size_t offset = 0;
    bool readOk = true;
    while (offset < totalBytes) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(totalBytes - offset, 65536u));
        DWORD got = 0;
        if (!ReadFile(hFile, raw.data() + offset, chunk, &got, nullptr)) {
            readOk = false;
            break;
        }
        if (got == 0) break;
        offset += got;
    }
    CloseHandle(hFile);
    if (!readOk) return false;
    raw.resize(offset);
    return Utf8ToWide(raw, outText);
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
    LiveInputController() = default;

    void Configure(std::wstring path, ULONGLONG pollIntervalMs = 40ull) {
        AcquireSRWLockExclusive(&lock_);
        filePath_ = std::move(path);
        pollIntervalMs_ = pollIntervalMs;
        lastPollTickMs_ = 0;
        hasPolledOnce_ = false;
        hasFileMeta_ = false;
        lastWriteTime_ = {};
        lastFileSize_ = 0;
        hasSeq_ = false;
        lastSeq_ = 0;
        active_ = false;
        expireTickMs_ = 0;
        state_ = {};
        ReleaseSRWLockExclusive(&lock_);
    }

    bool IsConfigured() const noexcept {
        AcquireSRWLockShared(&lock_);
        const bool configured = !filePath_.empty();
        ReleaseSRWLockShared(&lock_);
        return configured;
    }

    void Sample(ULONGLONG nowTickMs, GameInputGamepadState& outState, uint64_t& outSeq, bool& outActive) noexcept {
        outState = {};
        outSeq = 0;
        outActive = false;

        bool needPoll = false;
        AcquireSRWLockShared(&lock_);
        if (filePath_.empty()) {
            ReleaseSRWLockShared(&lock_);
            return;
        }
        if (!hasPolledOnce_ || nowTickMs < lastPollTickMs_ || (nowTickMs - lastPollTickMs_) >= pollIntervalMs_) {
            needPoll = true;
        } else {
            FillSnapshotLocked(nowTickMs, outState, outSeq, outActive);
            ReleaseSRWLockShared(&lock_);
            return;
        }
        ReleaseSRWLockShared(&lock_);

        if (needPoll) {
            AcquireSRWLockExclusive(&lock_);
            if (!filePath_.empty() &&
                (!hasPolledOnce_ || nowTickMs < lastPollTickMs_ || (nowTickMs - lastPollTickMs_) >= pollIntervalMs_)) {
                PollLocked(nowTickMs);
            }
            FillSnapshotLocked(nowTickMs, outState, outSeq, outActive);
            ReleaseSRWLockExclusive(&lock_);
        }
    }

private:
    void FillSnapshotLocked(ULONGLONG nowTickMs, GameInputGamepadState& outState, uint64_t& outSeq, bool& outActive) const noexcept {
        outSeq = lastSeq_;
        if (active_ && nowTickMs < expireTickMs_) {
            outState = state_;
            outActive = true;
        } else {
            outState = {};
            outActive = false;
        }
    }

    void PollLocked(ULONGLONG nowTickMs) noexcept {
        hasPolledOnce_ = true;
        lastPollTickMs_ = nowTickMs;

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(filePath_.c_str(), GetFileExInfoStandard, &fad)) {
            return;
        }
        const ULONGLONG fileSize =
            (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | static_cast<ULONGLONG>(fad.nFileSizeLow);
        const bool metaChanged =
            !hasFileMeta_ ||
            fad.ftLastWriteTime.dwLowDateTime != lastWriteTime_.dwLowDateTime ||
            fad.ftLastWriteTime.dwHighDateTime != lastWriteTime_.dwHighDateTime ||
            fileSize != lastFileSize_;
        if (!metaChanged) {
            return;
        }

        std::wstring text;
        constexpr size_t kMaxLiveFileBytes = 64u * 1024u;
        if (!ReadUtf8File(filePath_, kMaxLiveFileBytes, text)) {
            return;
        }

        hasFileMeta_ = true;
        lastWriteTime_ = fad.ftLastWriteTime;
        lastFileSize_ = fileSize;

        LiveCommand cmd{};
        if (!ParseLiveCommandText(text, cmd)) {
            return;
        }
        if (cmd.hasSeq) {
            if (hasSeq_ && cmd.seq <= lastSeq_) {
                return;
            }
            hasSeq_ = true;
            lastSeq_ = cmd.seq;
        }

        if (cmd.kind == LiveCommandKind::Clear) {
            active_ = false;
            expireTickMs_ = 0;
            state_ = {};
        } else if (cmd.kind == LiveCommandKind::Hold) {
            if (cmd.durationMs == 0) {
                active_ = false;
                expireTickMs_ = 0;
                state_ = {};
            } else {
                state_ = TokenSpecToGamepadState(cmd.spec);
                expireTickMs_ = nowTickMs + static_cast<ULONGLONG>(cmd.durationMs);
                active_ = true;
            }
        }
    }

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::wstring filePath_;
    ULONGLONG pollIntervalMs_ = 40ull;
    ULONGLONG lastPollTickMs_ = 0;
    bool hasPolledOnce_ = false;
    bool hasFileMeta_ = false;
    FILETIME lastWriteTime_{};
    ULONGLONG lastFileSize_ = 0;
    bool hasSeq_ = false;
    uint64_t lastSeq_ = 0;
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
    cfg.startTick = GetTickCount64();

    if (EnvCharEquals(L"PC_COMPAT_GAMEINPUT_DISABLE", L'1')) {
        cfg.xinputEnabled = false;
        return;
    }
    if (EnvCharEquals(L"PC_COMPAT_GAMEINPUT_XINPUT", L'0')) {
        cfg.xinputEnabled = false;
    }

    cfg.kbEnabled = !EnvCharEquals(L"PC_COMPAT_GAMEINPUT_KB", L'0');
    cfg.enabled = cfg.kbEnabled;
    cfg.mouseEnabled = EnvCharEquals(L"PC_COMPAT_GAMEINPUT_MOUSE", L'1');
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
        cfg.liveController.Configure(liveFileEnv, 40ull);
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

bool SampleXInput(GameInputGamepadState& out) noexcept {
    out = {};
    const auto& cfg = GetVirtualConfig();
    if (!cfg.xinputEnabled) return false;
    PFN_XInputGetState fn = EnsureXInputLoaded();
    if (!fn) return false;

    XInputStateCompat xs{};
    if (fn(0, &xs) != ERROR_SUCCESS) {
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

GameInputGamepadState SampleVirtualState(
    MouseLookTracker& mouseTracker,
    ScriptHoldClock& holdClock,
    uint64_t nowUs,
    bool& outXinputConnected,
    GameInputGamepadState& outScriptState,
    GameInputGamepadState& outLiveState,
    uint64_t& outLiveSeq,
    ULONGLONG& outElapsedMs) noexcept {
    GameInputGamepadState scriptSt{};
    auto& cfg = GetVirtualConfig();
    const ULONGLONG now = GetTickCount64();
    const bool menuPrewarmHeld = IsMenuPrewarmHoldingInput();
    const ULONGLONG elapsed = holdClock.AdvanceAndComputeElapsed(now, cfg.startTick, menuPrewarmHeld);
    outElapsedMs = elapsed;
    if (menuPrewarmHeld) {
        // Hold title input delivery while startup/menu PSO prewarming runs:
        // keep virtual controller connected with neutral zeroed state, pause
        // timed script progression, and leave queued live commands unconsumed.
        mouseTracker.Update(false, false, nullptr, nowUs);
        outXinputConnected = false;
        outScriptState = {};
        outLiveState = {};
        outLiveSeq = 0;
        return {};
    }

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
    cfg.liveController.Sample(now, liveSt, liveSeq, liveActive);
    outLiveState = liveSt;
    outLiveSeq = liveSeq;

    GameInputGamepadState xinputSt{};
    outXinputConnected = SampleXInput(xinputSt);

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
    }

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
    }
    ~VirtualGamepadReading() {
        if (dev_) dev_->Release();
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
        if (GetVirtualConfig().enabled) {
            virtualDev_ = new VirtualGamepadDevice();
            pc_compat::Trace("[pc_compat][gameinput] virtual gamepad armed script=%zu live=%u kb=%u mouse=%u xinput=%u",
                GetVirtualConfig().script.size(),
                GetVirtualConfig().liveController.IsConfigured() ? 1u : 0u,
                GetVirtualConfig().kbEnabled ? 1u : 0u,
                GetVirtualConfig().mouseEnabled ? 1u : 0u,
                (GetVirtualConfig().xinputEnabled && EnsureXInputLoaded() != nullptr) ? 1u : 0u);
        }
    }
    ~GameInputProxy() {
        if (virtualDev_) virtualDev_->Release();
        if (real_) real_->Release();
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
        return real_->GetCurrentTimestamp();
    }

    HRESULT STDMETHODCALLTYPE GetCurrentReading(GameInputKind kind, IGameInputDevice* dev, IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        const bool menuHeld = IsMenuPrewarmHoldingInput();
        if (virtualDev_ && dev == virtualDev_) {
            if ((kind & GameInputKindGamepad) == 0) return GAMEINPUT_E_READING_NOT_FOUND;
            return MakeReading(SampleAndAdvance(), reading);
        }
        const bool allowVirtual = virtualDev_ && !dev && (kind & GameInputKindGamepad) != 0;
        if (menuHeld) {
            if (allowVirtual) {
                return MakeReading(SampleAndAdvance(), reading);
            }
            return GAMEINPUT_E_READING_NOT_FOUND;
        }
        Snapshot snap{};
        if (allowVirtual) {
            snap = SampleAndAdvance();
            const bool active = IsStateActive(snap.state);
            const bool wasActive = wasVirtualActive_.exchange(active, std::memory_order_relaxed);
            if (active || snap.xinputConnected || wasActive) {
                return MakeReading(snap, reading);
            }
        }
        const HRESULT hr = real_->GetCurrentReading(kind, dev, reading);
        if (allowVirtual && IsReadingUnavailable(hr)) {
            return MakeReading(snap, reading);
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
            if (seq < HistoryAt(0).seq) return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
            if (seq >= HistoryAt(historyCount_ - 1).seq) return GAMEINPUT_E_READING_NOT_FOUND;
            const auto& next = HistoryAt(static_cast<size_t>(seq - HistoryAt(0).seq + 1));
            wasVirtualActive_.store(IsStateActive(next.state), std::memory_order_relaxed);
            return MakeReading(next, reading);
        }
        if (IsMenuPrewarmHoldingInput()) {
            return GAMEINPUT_E_READING_NOT_FOUND;
        }
        if (!virtualDev_ || dev || !(kind & GameInputKindGamepad))
            return real_->GetNextReading(refReading, kind, dev, reading);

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
        const HRESULT hr = real_->GetNextReading(refReading, kind, dev, reading);
        if (!candidate.seq || (FAILED(hr) && !IsReadingUnavailable(hr))) return hr;
        if (SUCCEEDED(hr) && *reading && (*reading)->GetTimestamp() <= candidate.ts) return hr;
        if (*reading) { (*reading)->Release(); *reading = nullptr; }
        return MakeReading(candidate, reading);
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
            if (!historyCount_) return GAMEINPUT_E_READING_NOT_FOUND;
            const auto oldest = HistoryAt(0).seq;
            if (seq < oldest) return GAMEINPUT_E_REFERENCE_READING_TOO_OLD;
            if (seq == oldest || seq > HistoryAt(historyCount_ - 1).seq)
                return GAMEINPUT_E_READING_NOT_FOUND;
            return MakeReading(HistoryAt(static_cast<size_t>(seq - oldest - 1)), reading);
        }
        return real_->GetPreviousReading(refReading, kind, dev, reading);
    }

    HRESULT STDMETHODCALLTYPE GetTemporalReading(uint64_t ts, IGameInputDevice* dev, IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        if (virtualDev_ && dev == virtualDev_) {
            std::lock_guard<std::mutex> lock(sampleMutex_);
            for (size_t i = 0; i < historyCount_; ++i) {
                const auto& entry = HistoryAt(i);
                if (entry.ts == ts) return MakeReading(entry, reading);
                if (entry.ts > ts) break;
            }
            return GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE;
        }
        if (IsMenuPrewarmHoldingInput()) {
            return GAMEINPUT_E_READING_NOT_FOUND;
        }
        return real_->GetTemporalReading(ts, dev, reading);
    }

    HRESULT STDMETHODCALLTYPE RegisterReadingCallback(IGameInputDevice* dev, GameInputKind kind, float thresh, void* ctx, GameInputReadingCallback cb, GameInputCallbackToken* tok) override {
        if (virtualDev_ && dev == virtualDev_) {
            if (tok) *tok = 0;
            return E_NOTIMPL;
        }
        return real_->RegisterReadingCallback(dev, kind, thresh, ctx, cb, tok);
    }

    HRESULT STDMETHODCALLTYPE RegisterDeviceCallback(
        IGameInputDevice* dev, GameInputKind kind, GameInputDeviceStatus filter,
        GameInputEnumerationKind enumKind, void* ctx, GameInputDeviceCallback cb,
        GameInputCallbackToken* tok) override {
        // A virtual device is not a valid host GameInput device pointer.
        if (virtualDev_ && dev == virtualDev_) {
            if (tok) *tok = 0;
            return E_NOTIMPL;
        }
        const HRESULT hr = real_->RegisterDeviceCallback(dev, kind, filter, enumKind, ctx, cb, tok);
        if (FAILED(hr)) return hr;
        if (virtualDev_ && cb &&
            (dev == nullptr || dev == virtualDev_) &&
            (kind & GameInputKindGamepad) != 0 &&
            (filter & GameInputDeviceConnected) != 0 &&
            enumKind != GameInputNoEnumeration) {
            const GameInputCallbackToken t = tok ? *tok : 0;
            cb(t, ctx, virtualDev_, NextTimestamp(),
               static_cast<GameInputDeviceStatus>(GameInputDeviceConnected | GameInputDeviceInputEnabled),
               GameInputDeviceNoStatus);
            pc_compat::Trace("[pc_compat][gameinput] notified virtual gamepad connected");
        }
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
        if (virtualDev_ && dev == virtualDev_) {
            if (tok) *tok = 0;
            return E_NOTIMPL;
        }
        return real_->RegisterKeyboardLayoutCallback(dev, ctx, cb, tok);
    }

    void STDMETHODCALLTYPE StopCallback(GameInputCallbackToken tok) override {
        real_->StopCallback(tok);
    }
    bool STDMETHODCALLTYPE UnregisterCallback(GameInputCallbackToken tok, uint64_t timeoutUs) override {
        return real_->UnregisterCallback(tok, timeoutUs);
    }
    HRESULT STDMETHODCALLTYPE CreateDispatcher(IGameInputDispatcher** d) override { return real_->CreateDispatcher(d); }
    HRESULT STDMETHODCALLTYPE CreateAggregateDevice(GameInputKind k, IGameInputDevice** d) override { return real_->CreateAggregateDevice(k, d); }
    HRESULT STDMETHODCALLTYPE FindDeviceFromId(APP_LOCAL_DEVICE_ID const* id, IGameInputDevice** d) override {
        if (!d) return E_POINTER;
        if (virtualDev_ && id && std::memcmp(id, &virtualDev_->GetDeviceInfo()->deviceId, sizeof(*id)) == 0) {
            *d = virtualDev_;
            virtualDev_->AddRef();
            return S_OK;
        }
        return real_->FindDeviceFromId(id, d);
    }
    HRESULT STDMETHODCALLTYPE FindDeviceFromObject(IUnknown* obj, IGameInputDevice** d) override { return real_->FindDeviceFromObject(obj, d); }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformHandle(HANDLE h, IGameInputDevice** d) override { return real_->FindDeviceFromPlatformHandle(h, d); }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformString(LPCWSTR s, IGameInputDevice** d) override { return real_->FindDeviceFromPlatformString(s, d); }
    HRESULT STDMETHODCALLTYPE EnableOemDeviceSupport(uint16_t v, uint16_t p, uint8_t i, uint8_t c) override { return real_->EnableOemDeviceSupport(v, p, i, c); }
    void STDMETHODCALLTYPE SetFocusPolicy(GameInputFocusPolicy policy) override { real_->SetFocusPolicy(policy); }

private:
    struct Snapshot {
        GameInputGamepadState state{};
        uint64_t seq = 0;
        uint64_t ts = 0;
        bool xinputConnected = false;
    };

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
    HRESULT MakeReading(const Snapshot& snap, IGameInputReading** reading) noexcept {
        *reading = new (std::nothrow) VirtualGamepadReading(virtualDev_, snap.seq, snap.ts, snap.state);
        return *reading ? S_OK : E_OUTOFMEMORY;
    }
    static bool IsReadingUnavailable(HRESULT hr) noexcept {
        return hr == GAMEINPUT_E_READING_NOT_FOUND || hr == GAMEINPUT_E_DEVICE_NOT_FOUND;
    }

    uint64_t NextTimestamp() noexcept {
        uint64_t now = real_ ? real_->GetCurrentTimestamp() : 0;
        if (now == 0) {
            LARGE_INTEGER qpc{}, freq{};
            QueryPerformanceCounter(&qpc);
            QueryPerformanceFrequency(&freq);
            if (freq.QuadPart > 0) {
                now = static_cast<uint64_t>((static_cast<double>(qpc.QuadPart) * 1000000.0) / static_cast<double>(freq.QuadPart));
            }
        }
        uint64_t prev = lastTs_.load(std::memory_order_relaxed);
        while (true) {
            const uint64_t next = (now > prev) ? now : (prev + 1ull);
            if (lastTs_.compare_exchange_weak(prev, next, std::memory_order_relaxed)) {
                return next;
            }
        }
    }

    Snapshot SampleAndAdvanceLocked() noexcept {
        const uint64_t nowTs = NextTimestamp();
        bool xinputConnected = false;
        GameInputGamepadState scriptSt{};
        GameInputGamepadState liveSt{};
        uint64_t liveSeq = 0;
        ULONGLONG elapsedMs = 0;
        const GameInputGamepadState st = SampleVirtualState(
            mouseTracker_, holdClock_, nowTs, xinputConnected, scriptSt, liveSt, liveSeq, elapsedMs);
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
        constexpr uint64_t kRefreshIntervalUs = 8000ull; // ~125 Hz baseline refresh
        const Snapshot last = historyCount_ ? HistoryAt(historyCount_ - 1) : Snapshot{};
        if (!last.seq || !AreStatesEqual(st, last.state) || xinputConnected != last.xinputConnected ||
            (nowTs >= last.ts && (nowTs - last.ts) >= kRefreshIntervalUs)) {
            PushSnapshot(Snapshot{st, last.seq + 1, nowTs, xinputConnected});
        }
        return HistoryAt(historyCount_ - 1);
    }

    Snapshot SampleAndAdvance() noexcept {
        std::lock_guard<std::mutex> lock(sampleMutex_);
        return SampleAndAdvanceLocked();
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
    std::atomic<uint64_t> lastTs_{0};
    std::atomic<bool> wasVirtualActive_{false};
    std::mutex sampleMutex_;
    MouseLookTracker mouseTracker_{};
    ScriptHoldClock holdClock_{};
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
    if (!gameInput) return E_POINTER;
    *gameInput = nullptr;
    if (!pc_compat_gameinput::EnsureRealLoaded()) return E_FAIL;
    IGameInput* real = nullptr;
    const HRESULT hr = pc_compat_gameinput::g_realCreate(&real);
    if (FAILED(hr)) return hr;
    if (!real) return E_UNEXPECTED;
    // Always expose the GDKX ABI, including when virtual input is disabled.
    try {
        *gameInput = new pc_compat_gameinput::GameInputProxy(real);
        return S_OK;
    } catch (const std::bad_alloc&) {
        real->Release();
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI DllCanUnloadNow() {
    return (pc_compat_gameinput::EnsureRealLoaded() && pc_compat_gameinput::g_realCanUnload)
        ? pc_compat_gameinput::g_realCanUnload()
        : S_FALSE;
}

HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    return (pc_compat_gameinput::EnsureRealLoaded() && pc_compat_gameinput::g_realGetClass)
        ? pc_compat_gameinput::g_realGetClass(rclsid, riid, ppv)
        : CLASS_E_CLASSNOTAVAILABLE;
}

} // extern "C"
#endif

