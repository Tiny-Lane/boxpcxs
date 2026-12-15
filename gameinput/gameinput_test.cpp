#define PC_COMPAT_GAMEINPUT_UNIT_TEST
#include "gameinput.cpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

std::atomic<bool> g_startupHeld{false};
std::atomic<ULONGLONG> g_pausedMs{0};

BOOL WINAPI MockStartupHold(ULONGLONG* paused) noexcept {
    const bool held = g_startupHeld.load();
    *paused = g_pausedMs.load();
    return held;
}

void Check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
        ++g_failures;
    }
}

bool ApproxEq(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

#define EXPECT_TRUE(x) Check((x), #x, __LINE__)
#define EXPECT_EQ(a, b) Check(((a) == (b)), #a " == " #b, __LINE__)
#define EXPECT_NEAR(a, b) Check(ApproxEq((a), (b)), #a " ~= " #b, __LINE__)

bool WriteBytesFile(const std::wstring& path, const std::string& bytes, ULONGLONG* bumpFt100ns = nullptr) {
    HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    if (ok && bumpFt100ns) {
        *bumpFt100ns += 10000000ull; // +1s synthetic LastWriteTime to avoid coarse filesystem quantum flakiness
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(*bumpFt100ns & 0xFFFFFFFFull);
        ft.dwHighDateTime = static_cast<DWORD>((*bumpFt100ns >> 32) & 0xFFFFFFFFull);
        SetFileTime(h, nullptr, nullptr, &ft);
    }
    CloseHandle(h);
    return ok && written == bytes.size();
}

void TestBackwardCompatScript() {
    using namespace pc_compat_gameinput;
    std::vector<ScriptEvent> events;
    ParseScriptText(L"1000:A, 2000:B:300, 5000:MENU:200:1000:3, 8000:LT:400, 9000:RRIGHT:500", events);
    EXPECT_EQ(events.size(), 5u);

    EXPECT_EQ(events[0].atMs, 1000u);
    EXPECT_EQ(events[0].holdMs, 150u);
    EXPECT_EQ(events[0].repeatEveryMs, 0u);
    EXPECT_EQ(events[0].repeatCount, 0u);
    EXPECT_EQ(events[0].buttons, GameInputGamepadA);

    EXPECT_EQ(events[1].atMs, 2000u);
    EXPECT_EQ(events[1].holdMs, 300u);
    EXPECT_EQ(events[1].buttons, GameInputGamepadB);

    EXPECT_EQ(events[2].atMs, 5000u);
    EXPECT_EQ(events[2].holdMs, 200u);
    EXPECT_EQ(events[2].repeatEveryMs, 1000u);
    EXPECT_EQ(events[2].repeatCount, 3u);
    EXPECT_EQ(events[2].buttons, GameInputGamepadMenu);

    EXPECT_TRUE(!IsScriptEventActive(events[2], 4999));
    EXPECT_TRUE(IsScriptEventActive(events[2], 5000));
    EXPECT_TRUE(IsScriptEventActive(events[2], 5199));
    EXPECT_TRUE(!IsScriptEventActive(events[2], 5200));
    EXPECT_TRUE(IsScriptEventActive(events[2], 6050));
    EXPECT_TRUE(IsScriptEventActive(events[2], 7100));
    EXPECT_TRUE(!IsScriptEventActive(events[2], 8050)); // repeatCount=3 exhausted

    EXPECT_NEAR(events[3].leftTrigger, 1.0f);
    EXPECT_NEAR(events[4].rightX, 1.0f);
}

void TestCombosAndAnalogTokens() {
    using namespace pc_compat_gameinput;
    GamepadTokenSpec spec{};

    EXPECT_TRUE(ParseGamepadTokens(L"LUP+A", spec));
    EXPECT_EQ(spec.buttons, GameInputGamepadA);
    EXPECT_NEAR(spec.leftY, 1.0f);
    EXPECT_NEAR(spec.leftX, 0.0f);

    EXPECT_TRUE(ParseGamepadTokens(L"RT+LLEFT", spec));
    EXPECT_NEAR(spec.rightTrigger, 1.0f);
    EXPECT_NEAR(spec.leftX, -1.0f);

    EXPECT_TRUE(ParseGamepadTokens(L"LT+RT", spec));
    EXPECT_NEAR(spec.leftTrigger, 1.0f);
    EXPECT_NEAR(spec.rightTrigger, 1.0f);

    EXPECT_TRUE(ParseGamepadTokens(L"a + x + rb", spec));
    EXPECT_EQ(
        static_cast<uint32_t>(spec.buttons),
        static_cast<uint32_t>(GameInputGamepadA | GameInputGamepadX | GameInputGamepadRightShoulder));

    EXPECT_TRUE(ParseGamepadTokens(L"LX=-0.65+LY=0.8+RX=0.5+RY=-0.25+LT=0.35+RT=0.9", spec));
    EXPECT_NEAR(spec.leftX, -0.65f);
    EXPECT_NEAR(spec.leftY, 0.8f);
    EXPECT_NEAR(spec.rightX, 0.5f);
    EXPECT_NEAR(spec.rightY, -0.25f);
    EXPECT_NEAR(spec.leftTrigger, 0.35f);
    EXPECT_NEAR(spec.rightTrigger, 0.9f);

    // Clamping verification
    EXPECT_TRUE(ParseGamepadTokens(L"LX=3.5+LY=-9.2+RX=1.25+RY=-1.5+LT=-0.4+RT=2.7", spec));
    EXPECT_NEAR(spec.leftX, 1.0f);
    EXPECT_NEAR(spec.leftY, -1.0f);
    EXPECT_NEAR(spec.rightX, 1.0f);
    EXPECT_NEAR(spec.rightY, -1.0f);
    EXPECT_NEAR(spec.leftTrigger, 0.0f);
    EXPECT_NEAR(spec.rightTrigger, 1.0f);

    // Invalid expressions rejected
    EXPECT_TRUE(!ParseGamepadTokens(L"", spec));
    EXPECT_TRUE(!ParseGamepadTokens(L"A+", spec));
    EXPECT_TRUE(!ParseGamepadTokens(L"+A", spec));
    EXPECT_TRUE(!ParseGamepadTokens(L"A+UNKNOWN_KEY", spec));
    EXPECT_TRUE(!ParseGamepadTokens(L"LX=abc", spec));
    EXPECT_TRUE(!ParseGamepadTokens(L"LX=nan", spec));
    EXPECT_TRUE(!ParseGamepadTokens(L"LZ=0.5", spec));
}

void TestLongUtf8ScriptFile(const std::wstring& tempDir) {
    using namespace pc_compat_gameinput;
    const std::wstring scriptPath = tempDir + L"\\long_script_" + std::to_wstring(GetCurrentProcessId()) + L".txt";

    // UTF-8 BOM + comments + >4 KB content (>2048 char old env buffer)
    std::string content("\xEF\xBB\xBF", 3);
    content += "# Multi-stage automated playtest script\r\n";
    content += "1000:A:200, 2000:LUP+A:1500 # inline comment\r\n";
    content += "\n";
    for (int i = 0; i < 160; ++i) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "%d:LX=0.5+LY=0.75+RT=0.8:250\n", 10000 + i * 500);
        content += buf;
    }
    EXPECT_TRUE(content.size() > 4096u);
    EXPECT_TRUE(WriteBytesFile(scriptPath, content));

    std::wstring loaded;
    EXPECT_TRUE(ReadUtf8File(scriptPath, 4u * 1024u * 1024u, loaded));
    std::vector<ScriptEvent> events;
    ParseScriptText(loaded, events);
    EXPECT_EQ(events.size(), 162u);
    EXPECT_EQ(events[0].buttons, GameInputGamepadA);
    EXPECT_EQ(events[1].buttons, GameInputGamepadA);
    EXPECT_NEAR(events[1].leftY, 1.0f);
    EXPECT_NEAR(events[161].leftX, 0.5f);
    EXPECT_NEAR(events[161].leftY, 0.75f);
    EXPECT_NEAR(events[161].rightTrigger, 0.8f);

    DeleteFileW(scriptPath.c_str());
}

void TestLiveCommandParsing() {
    using namespace pc_compat_gameinput;
    LiveCommand cmd{};

    EXPECT_TRUE(ParseLiveCommandText(L"HOLD 2500 LUP+A", cmd));
    EXPECT_EQ(cmd.kind, LiveCommandKind::Hold);
    EXPECT_TRUE(!cmd.hasSeq);
    EXPECT_EQ(cmd.durationMs, 2500u);
    EXPECT_EQ(cmd.spec.buttons, GameInputGamepadA);
    EXPECT_NEAR(cmd.spec.leftY, 1.0f);

    EXPECT_TRUE(ParseLiveCommandText(L"# header\nSEQ 42\nHOLD 1500 RRIGHT+LUP # pan+walk\n", cmd));
    EXPECT_EQ(cmd.kind, LiveCommandKind::Hold);
    EXPECT_TRUE(cmd.hasSeq);
    EXPECT_EQ(cmd.seq, 42ull);
    EXPECT_EQ(cmd.durationMs, 1500u);
    EXPECT_NEAR(cmd.spec.rightX, 1.0f);
    EXPECT_NEAR(cmd.spec.leftY, 1.0f);

    EXPECT_TRUE(ParseLiveCommandText(L"SEQ 99 HOLD 300 LX=-0.5+RT=0.7+A", cmd));
    EXPECT_EQ(cmd.kind, LiveCommandKind::Hold);
    EXPECT_TRUE(cmd.hasSeq);
    EXPECT_EQ(cmd.seq, 99ull);
    EXPECT_EQ(cmd.durationMs, 300u);
    EXPECT_EQ(cmd.spec.buttons, GameInputGamepadA);
    EXPECT_NEAR(cmd.spec.leftX, -0.5f);
    EXPECT_NEAR(cmd.spec.rightTrigger, 0.7f);

    EXPECT_TRUE(ParseLiveCommandText(L"SEQ=100\nCLEAR\n", cmd));
    EXPECT_EQ(cmd.kind, LiveCommandKind::Clear);
    EXPECT_TRUE(cmd.hasSeq);
    EXPECT_EQ(cmd.seq, 100ull);

    EXPECT_TRUE(!ParseLiveCommandText(L"HOLD notanumber A", cmd));
    EXPECT_TRUE(!ParseLiveCommandText(L"HOLD 300 BAD_BTN", cmd));
    EXPECT_TRUE(!ParseLiveCommandText(L"SEQ -5\nHOLD 300 A", cmd));
}

void TestLiveInputController(const std::wstring& tempDir) {
    using namespace pc_compat_gameinput;
    const std::wstring livePath = tempDir + L"\\live_input_test_" + std::to_wstring(GetCurrentProcessId()) + L".txt";
    DeleteFileW(livePath.c_str());

    LiveInputController ctrl;
    ctrl.Configure(livePath);
    EXPECT_TRUE(ctrl.IsConfigured());

    GameInputGamepadState st{};
    uint64_t seq = 0;
    bool active = false;

    // Missing file -> inactive
    ctrl.Sample(1000, st, seq, active);
    EXPECT_TRUE(!active);
    EXPECT_EQ(st.buttons, GameInputGamepadNone);

    // Base synthetic FILETIME (well in the past, bumped by +1s per write)
    ULONGLONG syntheticFt = 133000000000000000ull;

    // Write SEQ 1 HOLD 300 A
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 1\nHOLD 300 A\n", &syntheticFt));

    // Sampling never polls the file, even when a pending command is on disk.
    ctrl.Sample(1020, st, seq, active);
    EXPECT_TRUE(!active);

    ctrl.PollForTest();
    ctrl.Sample(1050, st, seq, active);
    EXPECT_TRUE(active);
    EXPECT_EQ(seq, 1ull);
    EXPECT_EQ(st.buttons, GameInputGamepadA);

    // Still active at t=1349, expires at t=1350
    ctrl.Sample(1349, st, seq, active);
    EXPECT_TRUE(active);
    ctrl.Sample(1350, st, seq, active);
    EXPECT_TRUE(!active);
    EXPECT_EQ(st.buttons, GameInputGamepadNone);

    // Re-poll unchanged file -> must NOT re-trigger
    ctrl.PollForTest();
    ctrl.Sample(1450, st, seq, active);
    EXPECT_TRUE(!active);

    // Identical button A with monotonic SEQ 2 -> MUST re-trigger cleanly!
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 2\nHOLD 250 A\n", &syntheticFt));
    ctrl.PollForTest();
    ctrl.Sample(1500, st, seq, active);
    EXPECT_TRUE(active);
    EXPECT_EQ(seq, 2ull);
    EXPECT_EQ(st.buttons, GameInputGamepadA);

    // Expire SEQ 2
    ctrl.Sample(1800, st, seq, active);
    EXPECT_TRUE(!active);

    // Stale SEQ 2 rewritten with new timestamp -> MUST be ignored!
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 2\nHOLD 250 A\n", &syntheticFt));
    ctrl.PollForTest();
    ctrl.Sample(1900, st, seq, active);
    EXPECT_TRUE(!active);

    // Combo command SEQ 3
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 3\nHOLD 5000 LUP+A+RX=0.6\n", &syntheticFt));
    ctrl.PollForTest();
    ctrl.Sample(2000, st, seq, active);
    EXPECT_TRUE(active);
    EXPECT_EQ(seq, 3ull);
    EXPECT_EQ(st.buttons, GameInputGamepadA);
    EXPECT_NEAR(st.leftThumbstickY, 1.0f);
    EXPECT_NEAR(st.rightThumbstickX, 0.6f);

    // CLEAR immediately releases live override
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 4\nCLEAR\n", &syntheticFt));
    ctrl.PollForTest();
    ctrl.Sample(2050, st, seq, active);
    EXPECT_TRUE(!active);
    EXPECT_EQ(seq, 4ull);
    EXPECT_EQ(st.buttons, GameInputGamepadNone);
    EXPECT_NEAR(st.leftThumbstickY, 0.0f);
    EXPECT_NEAR(st.rightThumbstickX, 0.0f);

    // Repair a malformed pulse in place with the same file size and write time.
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 5\nHOLD 1000 ?\n", &syntheticFt));
    ctrl.PollForTest();
    ctrl.Sample(2100, st, seq, active);
    EXPECT_TRUE(!active);
    EXPECT_EQ(seq, 4ull);
    syntheticFt -= 10000000ull;
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 5\nHOLD 1000 B\n", &syntheticFt));
    ctrl.PollForTest();
    ctrl.Sample(2150, st, seq, active);
    EXPECT_TRUE(active);
    EXPECT_EQ(seq, 5ull);
    EXPECT_EQ(st.buttons, GameInputGamepadB);

    // Concurrent reader stress test with SRWLOCK
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&, i]() {
            ULONGLONG tick = 3000ull + static_cast<ULONGLONG>(i * 7);
            while (!stop.load(std::memory_order_relaxed)) {
                GameInputGamepadState rSt{};
                uint64_t rSeq = 0;
                bool rAct = false;
                ctrl.Sample(tick, rSt, rSeq, rAct);
                tick += 10ull;
            }
        });
    }
    for (uint64_t s = 6; s <= 15; ++s) {
        char buf[64]{};
        if ((s & 1u) == 1u) {
            std::snprintf(buf, sizeof(buf), "SEQ %llu\nHOLD 1000 RT+LLEFT\n", static_cast<unsigned long long>(s));
        } else {
            std::snprintf(buf, sizeof(buf), "SEQ %llu\nCLEAR\n", static_cast<unsigned long long>(s));
        }
        WriteBytesFile(livePath, buf, &syntheticFt);
        ctrl.PollForTest();
        Sleep(2);
    }
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : readers) t.join();

    // A real worker should pick up input that arrives after it starts. Wait for
    // the sequence rather than making assumptions about thread scheduling.
    if (ctrl.Start()) {
        EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 16\nHOLD 100 B\n", &syntheticFt));
        const ULONGLONG deadline = GetTickCount64() + 2000;
        do {
            Sleep(5);
            ctrl.Sample(6000, st, seq, active);
        } while (seq != 16 && GetTickCount64() < deadline);
        EXPECT_EQ(seq, 16ull);
        EXPECT_TRUE(active);
        EXPECT_EQ(st.buttons, GameInputGamepadB);
        ctrl.Stop();
    } else {
        EXPECT_TRUE(false);
    }

    // An old active pulse and commands observed during the hold never replay.
    g_startupHeld = true;
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 17\nHOLD 100 A\n", &syntheticFt));
    ctrl.PollForTest();
    g_pausedMs = 200;
    g_startupHeld = false;
    ctrl.Sample(6020, st, seq, active, ReadStartupInput());
    EXPECT_TRUE(!active && seq == 17ull);
    EXPECT_TRUE(WriteBytesFile(livePath, "SEQ 18\nHOLD 100 B\n", &syntheticFt));
    ctrl.PollForTest();
    ctrl.Sample(6030, st, seq, active, ReadStartupInput());
    EXPECT_TRUE(active && st.buttons == GameInputGamepadB);
    g_pausedMs = 0;
    DeleteFileW(livePath.c_str());
}

std::atomic<unsigned> g_xinputCalls{0};
std::atomic<DWORD> g_xinputResult{ERROR_DEVICE_NOT_CONNECTED};

DWORD WINAPI MockXInputGetState(DWORD slot, pc_compat_gameinput::XInputStateCompat* state) {
    if (slot != 0) return ERROR_BAD_ARGUMENTS;
    g_xinputCalls.fetch_add(1, std::memory_order_relaxed);
    state->Gamepad.wButtons = pc_compat_gameinput::kXInputA;
    return g_xinputResult.load(std::memory_order_relaxed);
}

void TestXInputDisconnectBackoff() {
    using namespace pc_compat_gameinput;
    XInputSlotProbe probe;
    std::atomic<unsigned> successfulReads{0};
    std::array<std::thread, 4> readers;
    for (auto& reader : readers) {
        reader = std::thread([&] {
            XInputStateCompat state{};
            for (unsigned i = 0; i < 2500; ++i) {
                if (probe.Read(&MockXInputGetState, 1000 + i, state)) {
                    successfulReads.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& reader : readers) reader.join();
    EXPECT_EQ(g_xinputCalls.load(), 1u);
    EXPECT_EQ(successfulReads.load(), 0u);

    XInputStateCompat state{};
    g_xinputResult.store(ERROR_SUCCESS);
    EXPECT_TRUE(!probe.Read(&MockXInputGetState, 750'999, state));
    EXPECT_EQ(g_xinputCalls.load(), 1u);
    EXPECT_TRUE(probe.Read(&MockXInputGetState, 751'000, state));
    EXPECT_EQ(state.Gamepad.wButtons, kXInputA);
    EXPECT_TRUE(probe.Read(&MockXInputGetState, 759'000, state));
    EXPECT_EQ(g_xinputCalls.load(), 3u);

    g_xinputResult.store(ERROR_DEVICE_NOT_CONNECTED);
    EXPECT_TRUE(!probe.Read(&MockXInputGetState, 767'000, state));
    EXPECT_TRUE(!probe.Read(&MockXInputGetState, 775'000, state));
    EXPECT_EQ(g_xinputCalls.load(), 4u);
}

void TestCurrentReadingCacheAndRelease() {
    using namespace pc_compat_gameinput;
    GameInputProxy input(nullptr);
    IGameInputReading* first = nullptr;
    EXPECT_EQ(input.GetCurrentReading(GameInputKindGamepad, nullptr, &first), S_OK);
    if (!first) return;
    bool reused = false;
    for (unsigned i = 0; i < 256 && !reused; ++i) {
        IGameInputReading* repeated = nullptr;
        EXPECT_EQ(input.GetCurrentReading(GameInputKindGamepad, nullptr, &repeated), S_OK);
        reused = repeated == first;
        first->Release();
        first = repeated;
        if (!first) return;
    }
    EXPECT_TRUE(reused);

    g_testScriptReleased.store(true);
    Sleep(16); // Cross the 8 ms polling interval before observing release.
    IGameInputReading* held = nullptr;
    EXPECT_EQ(input.GetCurrentReading(GameInputKindGamepad, nullptr, &held), S_OK);
    GameInputGamepadState state{};
    EXPECT_TRUE(first->GetGamepadState(&state));
    EXPECT_EQ(state.buttons, GameInputGamepadA);
    if (held) {
        EXPECT_TRUE(held != first);
        EXPECT_TRUE(held->GetSequenceNumber(GameInputKindGamepad) > first->GetSequenceNumber(GameInputKindGamepad));
        EXPECT_TRUE(held->GetGamepadState(&state));
        EXPECT_EQ(state.buttons, GameInputGamepadNone);
        held->Release();
    }
    first->Release();
    g_testScriptReleased.store(false);
}

struct ReadingNotification {
    IGameInput* input = nullptr;
    HANDLE arrived = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE allowReturn = nullptr;
    std::atomic<unsigned> calls{0};
    IGameInputReading* retained = nullptr;
    bool stopFromCallback = false;
    bool unregisteredFromCallback = false;
    bool overrun = false;

    ~ReadingNotification() {
        if (retained) retained->Release();
        if (arrived) CloseHandle(arrived);
        if (allowReturn) CloseHandle(allowReturn);
    }
};

void CALLBACK OnVirtualReading(GameInputCallbackToken, void* context, IGameInputReading* reading, bool overrun) {
    auto& notice = *static_cast<ReadingNotification*>(context);
    if (notice.calls.fetch_add(1) == 0) {
        reading->AddRef();
        notice.retained = reading;
        notice.overrun = overrun;
        if (notice.stopFromCallback) {
            notice.input->StopCallback(GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE);
            notice.unregisteredFromCallback =
                notice.input->UnregisterCallback(GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE, 0);
        }
        SetEvent(notice.arrived);
        if (notice.allowReturn) WaitForSingleObject(notice.allowReturn, 2000);
    } else {
        SetEvent(notice.arrived);
    }
}

void TestVirtualReadingCallbacks() {
    using namespace pc_compat_gameinput;
    ReadingNotification specific;
    ReadingNotification global;
    ReadingNotification keyboard;
    global.allowReturn = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!specific.arrived || !global.arrived || !global.allowReturn || !keyboard.arrived) {
        EXPECT_TRUE(false);
        return;
    }

    // Exercise COM shutdown before destroying any callback context.
    const auto release = [](IGameInput* input) { input->Release(); };
    const std::unique_ptr<IGameInput, decltype(release)> input(new GameInputProxy(nullptr), release);
    specific.input = input.get();
    specific.stopFromCallback = true;
    IGameInputReading* initial = nullptr;
    EXPECT_EQ(input->GetCurrentReading(GameInputKindGamepad, nullptr, &initial), S_OK);
    if (!initial) {
        return;
    }
    IGameInputDevice* device = nullptr;
    initial->GetDevice(&device);
    const uint64_t initialSequence = initial->GetSequenceNumber(GameInputKindGamepad);
    initial->Release();

    GameInputCallbackToken specificToken = 0;
    GameInputCallbackToken globalToken = 0;
    GameInputCallbackToken keyboardToken = 0;
    EXPECT_EQ(input->RegisterReadingCallback(device, GameInputKindGamepad, 1.0f,
        &specific, OnVirtualReading, &specificToken), S_OK);
    EXPECT_EQ(input->RegisterReadingCallback(nullptr, GameInputKindGamepad, 0.0f,
        &global, OnVirtualReading, &globalToken), S_OK);
    EXPECT_EQ(input->RegisterReadingCallback(nullptr, GameInputKindKeyboard, 0.0f,
        &keyboard, OnVirtualReading, &keyboardToken), S_OK);
    EXPECT_TRUE(specificToken != 0 && globalToken != 0 && keyboardToken != 0 &&
        specificToken != globalToken && globalToken != keyboardToken && keyboardToken != specificToken);
    EXPECT_EQ(WaitForSingleObject(global.arrived, 32), WAIT_TIMEOUT);

    // The sampler must deliver this event without a title polling call.
    g_testScriptReleased.store(true);
    EXPECT_EQ(WaitForSingleObject(specific.arrived, 2000), WAIT_OBJECT_0);
    EXPECT_EQ(WaitForSingleObject(global.arrived, 2000), WAIT_OBJECT_0);
    EXPECT_TRUE(!input->UnregisterCallback(globalToken, 0));
    SetEvent(global.allowReturn);
    ResetEvent(specific.arrived);
    ResetEvent(global.arrived);
    g_testScriptReleased.store(false);
    IGameInputReading* resumed = nullptr;
    EXPECT_EQ(input->GetCurrentReading(GameInputKindGamepad, device, &resumed), S_OK);
    if (resumed) resumed->Release();
    EXPECT_EQ(WaitForSingleObject(specific.arrived, 32), WAIT_TIMEOUT);
    EXPECT_EQ(WaitForSingleObject(global.arrived, 0), WAIT_TIMEOUT);
    EXPECT_TRUE(input->UnregisterCallback(globalToken, UINT64_MAX));
    EXPECT_TRUE(input->UnregisterCallback(specificToken, UINT64_MAX));
    EXPECT_TRUE(input->UnregisterCallback(keyboardToken, UINT64_MAX));
    EXPECT_TRUE(!input->UnregisterCallback(globalToken, 0));
    EXPECT_EQ(specific.calls.load(), 1u);
    EXPECT_EQ(global.calls.load(), 1u);
    EXPECT_EQ(keyboard.calls.load(), 0u);
    EXPECT_TRUE(!specific.unregisteredFromCallback && !specific.overrun && !global.overrun);
    if (specific.retained) {
        GameInputGamepadState releaseState{};
        EXPECT_TRUE(specific.retained->GetGamepadState(&releaseState));
        EXPECT_EQ(releaseState.buttons, GameInputGamepadNone);
        EXPECT_TRUE(specific.retained->GetSequenceNumber(GameInputKindGamepad) > initialSequence);
    }
    if (device) device->Release();
}

class MockNativeInput final : public IGameInput {
public:
    static constexpr GameInputCallbackToken kReadingToken = 1u;
    static constexpr GameInputCallbackToken kDeviceToken = 2u;
    bool failRegistration = false;
    std::atomic<bool> failUnregister{false};
    std::atomic<bool> readingStopped{false};
    std::atomic<unsigned> readingUnregisters{0};
    std::atomic<GameInputCallbackToken> lastStopped{0};
    GameInputReadingCallback readingCallback = nullptr;
    void* readingContext = nullptr;
    IGameInputDevice* physicalDevice = nullptr;
    IGameInputReading* supplied = nullptr;
    HANDLE callbackReturned = nullptr;
    HANDLE providerReleased = nullptr;
    std::atomic<DWORD> emitterThread{0};
    std::atomic<bool> selfDrained{false};

    void EmitReading(IGameInputReading* reading) {
        if (readingCallback && !readingStopped.load()) {
            emitterThread.store(GetCurrentThreadId());
            readingCallback(kReadingToken, readingContext, reading, false);
            emitterThread.store(0);
            if (callbackReturned) SetEvent(callbackReturned);
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2u; }
    ULONG STDMETHODCALLTYPE Release() override {
        if (providerReleased) SetEvent(providerReleased);
        return 1u;
    }
    uint64_t STDMETHODCALLTYPE GetCurrentTimestamp() override { return clock_.fetch_add(100u); }
    HRESULT STDMETHODCALLTYPE GetCurrentReading(GameInputKind, IGameInputDevice*, IGameInputReading** out) override {
        if (!supplied) return GAMEINPUT_E_READING_NOT_FOUND;
        supplied->AddRef();
        *out = supplied;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNextReading(IGameInputReading*, GameInputKind, IGameInputDevice*, IGameInputReading**) override {
        return GAMEINPUT_E_READING_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE GetPreviousReading(IGameInputReading*, GameInputKind, IGameInputDevice*, IGameInputReading**) override {
        return GAMEINPUT_E_READING_NOT_FOUND;
    }
    HRESULT STDMETHODCALLTYPE GetTemporalReading(uint64_t, IGameInputDevice*, IGameInputReading** out) override {
        return GetCurrentReading(GameInputKindGamepad, nullptr, out);
    }
    HRESULT STDMETHODCALLTYPE RegisterReadingCallback(IGameInputDevice* device, GameInputKind, float, void* context,
        GameInputReadingCallback callback, GameInputCallbackToken* token) override {
        EXPECT_TRUE(device == nullptr || device == physicalDevice);
        if (failRegistration) return E_FAIL;
        readingCallback = callback;
        readingContext = context;
        *token = kReadingToken;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RegisterDeviceCallback(IGameInputDevice*, GameInputKind, GameInputDeviceStatus,
        GameInputEnumerationKind enumeration, void* context, GameInputDeviceCallback callback,
        GameInputCallbackToken* token) override {
        if (enumeration == GameInputBlockingEnumeration) {
            // Deliberately write the token after the synchronous notification.
            callback(kDeviceToken, context, physicalDevice, GetCurrentTimestamp(),
                GameInputDeviceConnected, GameInputDeviceStatus{});
        }
        *token = kDeviceToken;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RegisterGuideButtonCallback(IGameInputDevice*, void*, GameInputGuideButtonCallback, GameInputCallbackToken*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE RegisterKeyboardLayoutCallback(IGameInputDevice*, void*, GameInputKeyboardLayoutCallback,
        GameInputCallbackToken*) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE StopCallback(GameInputCallbackToken token) override {
        lastStopped.store(token);
        if (token == kReadingToken) readingStopped.store(true);
    }
    bool STDMETHODCALLTYPE UnregisterCallback(GameInputCallbackToken token, uint64_t) override {
        if (token == kDeviceToken) return true;
        if (token != kReadingToken) return false;
        ++readingUnregisters;
        if (failUnregister.exchange(false)) return false;
        if (callbackReturned) {
            if (emitterThread.load() == GetCurrentThreadId()) {
                selfDrained.store(true);
                return false;
            }
            if (WaitForSingleObject(callbackReturned, 2000) != WAIT_OBJECT_0) return false;
        }
        readingCallback = nullptr;
        readingContext = nullptr;
        return true;
    }
    HRESULT STDMETHODCALLTYPE CreateDispatcher(IGameInputDispatcher**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateAggregateDevice(GameInputKind, IGameInputDevice**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE FindDeviceFromId(APP_LOCAL_DEVICE_ID const*, IGameInputDevice**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE FindDeviceFromObject(IUnknown*, IGameInputDevice**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformHandle(HANDLE, IGameInputDevice**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformString(LPCWSTR, IGameInputDevice**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnableOemDeviceSupport(uint16_t, uint16_t, uint8_t, uint8_t) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE SetFocusPolicy(GameInputFocusPolicy) override {}

private:
    std::atomic<uint64_t> clock_{1000u};
};

struct MergedReadingNotifications {
    IGameInput* input = nullptr;
    HANDLE nativeArrived = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE virtualArrived = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE allowVirtualReturn = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    unsigned calls = 0;
    std::array<IGameInputDevice*, 2> devices{};
    std::array<GameInputCallbackToken, 2> tokens{};
    std::array<uint64_t, 2> timestamps{};
    bool selfUnregistered = true;

    ~MergedReadingNotifications() {
        for (auto* device : devices) if (device) device->Release();
        for (auto event : {nativeArrived, virtualArrived, allowVirtualReturn}) if (event) CloseHandle(event);
    }
};

void CALLBACK OnMergedReading(GameInputCallbackToken token, void* context, IGameInputReading* reading, bool) {
    auto& notice = *static_cast<MergedReadingNotifications*>(context);
    const unsigned index = notice.calls++;
    if (index >= notice.devices.size()) return;
    reading->GetDevice(&notice.devices[index]);
    notice.tokens[index] = token;
    notice.timestamps[index] = reading->GetTimestamp();
    if (index == 0u) {
        SetEvent(notice.nativeArrived);
    } else {
        notice.input->StopCallback(GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE);
        notice.selfUnregistered = notice.input->UnregisterCallback(GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE, 0u);
        SetEvent(notice.virtualArrived);
        WaitForSingleObject(notice.allowVirtualReturn, 3000);
    }
}

void TestMixedReadingCallbacks() {
    using namespace pc_compat_gameinput;
    MockNativeInput native;
    MergedReadingNotifications merged;
    ReadingNotification explicitVirtual;
    ReadingNotification failed;
    if (!merged.nativeArrived || !merged.virtualArrived || !merged.allowVirtualReturn ||
        !explicitVirtual.arrived || !failed.arrived) {
        EXPECT_TRUE(false);
        return;
    }
    const auto release = [](auto* value) { value->Release(); };
    // A timer can still own the proxy after UnregisterCallback has drained
    // the user callback. Keep the stack provider alive through its Release.
    const std::unique_ptr<void, decltype(&CloseHandle)> providerReleased(
        CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    if (!providerReleased) {
        EXPECT_TRUE(false);
        return;
    }
    native.providerReleased = providerReleased.get();
    const auto drain = [&](IGameInput* proxy) {
        proxy->Release();
        EXPECT_EQ(WaitForSingleObject(providerReleased.get(), 3000), WAIT_OBJECT_0);
    };
    const std::unique_ptr<IGameInput, decltype(drain)> input(new GameInputProxy(&native), drain);
    merged.input = input.get();
    IGameInputReading* seed = nullptr;
    EXPECT_EQ(input->GetCurrentReading(GameInputKindGamepad, nullptr, &seed), S_OK);
    if (!seed) return;
    IGameInputDevice* virtualDevice = nullptr;
    seed->GetDevice(&virtualDevice);
    seed->Release();
    const std::unique_ptr<IGameInputDevice, decltype(release)> ownedVirtual(virtualDevice, release);
    const std::unique_ptr<VirtualGamepadDevice, decltype(release)> physical(new VirtualGamepadDevice(), release);
    native.physicalDevice = physical.get();

    GameInputCallbackToken explicitToken = 0u;
    EXPECT_EQ(input->RegisterReadingCallback(virtualDevice, GameInputKindGamepad, 0.0f,
        &explicitVirtual, OnVirtualReading, &explicitToken), S_OK);
    EXPECT_EQ(explicitToken, MockNativeInput::kReadingToken);
    native.failRegistration = true;
    GameInputCallbackToken rejectedToken = 99u;
    EXPECT_EQ(input->RegisterReadingCallback(nullptr, GameInputKindGamepad, 0.0f,
        &failed, OnVirtualReading, &rejectedToken), E_FAIL);
    EXPECT_EQ(rejectedToken, GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE);
    native.failRegistration = false;
    GameInputCallbackToken mergedToken = 0u;
    EXPECT_EQ(input->RegisterReadingCallback(nullptr, GameInputKindGamepad, 0.0f,
        &merged, OnMergedReading, &mergedToken), S_OK);
    EXPECT_TRUE(mergedToken != explicitToken && mergedToken != GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE);

    struct DeviceNotification {
        IGameInput* input;
        GameInputCallbackToken token = 0;
        unsigned called = 0;
        bool selfUnregistered = true;
    } deviceNotice{input.get()};
    const auto deviceCallback = +[](GameInputCallbackToken token, void* context, IGameInputDevice*, uint64_t,
        GameInputDeviceStatus, GameInputDeviceStatus) {
        auto& notice = *static_cast<DeviceNotification*>(context);
        notice.token = token;
        ++notice.called;
        notice.input->StopCallback(GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE);
        notice.selfUnregistered = notice.input->UnregisterCallback(GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE, 0u);
    };
    GameInputCallbackToken deviceToken = 0u;
    EXPECT_EQ(input->RegisterDeviceCallback(nullptr, GameInputKindGamepad, GameInputDeviceConnected,
        GameInputBlockingEnumeration, &deviceNotice, deviceCallback, &deviceToken), S_OK);
    EXPECT_TRUE(deviceToken != MockNativeInput::kDeviceToken && deviceToken == deviceNotice.token);
    EXPECT_EQ(deviceNotice.called, 1u);
    EXPECT_TRUE(!deviceNotice.selfUnregistered);
    EXPECT_EQ(native.lastStopped.load(), MockNativeInput::kDeviceToken);
    EXPECT_TRUE(input->UnregisterCallback(deviceToken, 0u));

    auto* reading = new VirtualGamepadReading(physical.get(), 1u, native.GetCurrentTimestamp(), {});
    native.EmitReading(reading);
    reading->Release();
    EXPECT_EQ(WaitForSingleObject(merged.nativeArrived, 2000), WAIT_OBJECT_0);
    g_testScriptReleased.store(true);
    EXPECT_EQ(WaitForSingleObject(explicitVirtual.arrived, 2000), WAIT_OBJECT_0);
    EXPECT_EQ(WaitForSingleObject(merged.virtualArrived, 2000), WAIT_OBJECT_0);
    EXPECT_EQ(native.lastStopped.load(), MockNativeInput::kReadingToken);
    EXPECT_TRUE(!merged.selfUnregistered);

    native.failUnregister.store(true);
    EXPECT_TRUE(!input->UnregisterCallback(mergedToken, 0u));
    EXPECT_TRUE(!input->UnregisterCallback(mergedToken, 0u));
    SetEvent(merged.allowVirtualReturn);
    EXPECT_TRUE(input->UnregisterCallback(mergedToken, 2000000u));
    EXPECT_EQ(native.readingUnregisters.load(), 2u);
    EXPECT_TRUE(input->UnregisterCallback(explicitToken, UINT64_MAX));
    EXPECT_EQ(merged.calls, 2u);
    EXPECT_EQ(failed.calls.load(), 0u);
    EXPECT_EQ(merged.tokens[0], mergedToken);
    EXPECT_EQ(merged.tokens[1], mergedToken);
    EXPECT_EQ(merged.devices[0], physical.get());
    EXPECT_EQ(merged.devices[1], virtualDevice);
    EXPECT_TRUE(merged.timestamps[0] <= merged.timestamps[1]);
    g_testScriptReleased.store(false);
}

void TestStartupHold() {
    using namespace pc_compat_gameinput;
    const auto release = [](auto* value) { value->Release(); };
    const std::unique_ptr<VirtualGamepadDevice, decltype(release)> physical(new VirtualGamepadDevice(), release);
    MockNativeInput native;
    native.physicalDevice = physical.get();
    ReadingNotification notice;
    GameInputProxy input(&native);
    IGameInputReading* initial = nullptr;
    EXPECT_EQ(input.GetCurrentReading(GameInputKindGamepad, nullptr, &initial), S_OK);
    if (!initial) return;
    const std::unique_ptr<IGameInputReading, decltype(release)> before(initial, release);
    IGameInputDevice* pad = nullptr;
    before->GetDevice(&pad);
    const std::unique_ptr<IGameInputDevice, decltype(release)> ownedPad(pad, release);

    // Enter during the sampling cache interval with a script button down.
    g_startupHeld = true;
    IGameInputReading* held = nullptr;
    EXPECT_EQ(input.GetCurrentReading(GameInputKindGamepad, nullptr, &held), S_OK);
    GameInputGamepadState state{};
    EXPECT_TRUE(held && held != initial && held->GetGamepadState(&state) && !IsStateActive(state));
    const std::unique_ptr<IGameInputReading, decltype(release)> neutral(held, release);
    IGameInputReading* out = nullptr;
    EXPECT_EQ(input.GetNextReading(initial, GameInputKindGamepad, pad, &out), GAMEINPUT_E_READING_NOT_FOUND);
    EXPECT_EQ(input.GetPreviousReading(initial, GameInputKindGamepad, pad, &out), GAMEINPUT_E_READING_NOT_FOUND);
    EXPECT_EQ(input.GetTemporalReading(initial->GetTimestamp(), pad, &out), GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE);

    GameInputCallbackToken token{};
    EXPECT_EQ(input.RegisterReadingCallback(nullptr, GameInputKindGamepad, 0, &notice, OnVirtualReading, &token), S_OK);
    const std::unique_ptr<IGameInputReading, decltype(release)> stale(
        new VirtualGamepadReading(physical.get(), 1u, native.GetCurrentTimestamp(), {}), release);
    native.supplied = stale.get();
    native.EmitReading(stale.get());
    EXPECT_EQ(input.GetCurrentReading(GameInputKindGamepad, physical.get(), &out), GAMEINPUT_E_READING_NOT_FOUND);
    EXPECT_EQ(input.GetTemporalReading(stale->GetTimestamp(), physical.get(), &out), GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE);
    EXPECT_TRUE(!out);
    EXPECT_EQ(WaitForSingleObject(notice.arrived, 30), WAIT_TIMEOUT);
    g_pausedMs = 30;
    EXPECT_EQ(ReadStartupInput().ScriptTick(130), 100ull);
    g_startupHeld = false;
    EXPECT_EQ(WaitForSingleObject(notice.arrived, 2000), WAIT_OBJECT_0);
    EXPECT_TRUE(notice.retained && notice.retained->GetGamepadState(&state) && state.buttons == GameInputGamepadA);
    EXPECT_TRUE(!notice.overrun);
    EXPECT_EQ(input.GetNextReading(initial, GameInputKindGamepad, pad, &out), GAMEINPUT_E_REFERENCE_READING_TOO_OLD);
    EXPECT_EQ(input.GetTemporalReading(initial->GetTimestamp(), pad, &out), GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE);
    EXPECT_EQ(input.GetCurrentReading(GameInputKindGamepad, physical.get(), &out), GAMEINPUT_E_READING_NOT_FOUND);
    EXPECT_TRUE(input.UnregisterCallback(token, UINT64_MAX));
    EXPECT_EQ(notice.calls.load(), 1u);
    g_pausedMs = 0;
}

void TestNativeOnlyHold() {
    using namespace pc_compat_gameinput;
    MockNativeInput native;
    ReadingNotification notice;
    auto& config = GetVirtualConfig();
    config.enabled = false;
    GameInputProxy input(&native);
    config.enabled = true;
    GameInputCallbackToken token{};
    EXPECT_EQ(input.RegisterReadingCallback(nullptr, GameInputKindGamepad, 0, &notice, OnVirtualReading, &token), S_OK);
    g_startupHeld = true;
    auto* stale = new VirtualGamepadReading(nullptr, 1, native.GetCurrentTimestamp(), {});
    native.EmitReading(stale);
    g_pausedMs = 10;
    g_startupHeld = false;
    native.EmitReading(stale);
    stale->Release();
    EXPECT_EQ(notice.calls.load(), 0u);
    auto* fresh = new VirtualGamepadReading(nullptr, 2, native.GetCurrentTimestamp(), {});
    native.EmitReading(fresh);
    fresh->Release();
    EXPECT_EQ(notice.calls.load(), 1u);
    EXPECT_TRUE(input.UnregisterCallback(token, UINT64_MAX));
    EXPECT_EQ(native.readingUnregisters.load(), 1u);
    g_pausedMs = 0;
}

void CALLBACK ReleaseInputFromNativeReading(GameInputCallbackToken, void* context, IGameInputReading*, bool) {
    static_cast<IGameInput*>(context)->Release();
}

void TestFinalReleaseFromNativeReading() {
    using namespace pc_compat_gameinput;
    MockNativeInput native;
    const auto close = [](void* value) { CloseHandle(value); };
    const std::unique_ptr<void, decltype(close)> returned(CreateEventW(nullptr, TRUE, FALSE, nullptr), close);
    const std::unique_ptr<void, decltype(close)> released(CreateEventW(nullptr, TRUE, FALSE, nullptr), close);
    if (!returned || !released) {
        EXPECT_TRUE(false);
        return;
    }
    native.callbackReturned = returned.get();
    native.providerReleased = released.get();
    const auto release = [](auto* value) { value->Release(); };
    const std::unique_ptr<VirtualGamepadDevice, decltype(release)> physical(new VirtualGamepadDevice(), release);
    native.physicalDevice = physical.get();
    const std::unique_ptr<IGameInputReading, decltype(release)> reading(
        new VirtualGamepadReading(physical.get(), 1u, native.GetCurrentTimestamp(), {}), release);
    const auto liveBefore = g_liveComObjects.load();
    auto* input = new GameInputProxy(&native);
    const HRESULT hr = input->RegisterReadingCallback(physical.get(), GameInputKindGamepad, 0.0f,
        input, ReleaseInputFromNativeReading, nullptr);
    EXPECT_EQ(hr, S_OK);
    if (FAILED(hr)) {
        SetEvent(returned.get());
        input->Release();
        return;
    }
    native.EmitReading(reading.get());
    EXPECT_EQ(WaitForSingleObject(released.get(), 3000), WAIT_OBJECT_0);
    EXPECT_TRUE(!native.selfDrained.load());
    EXPECT_EQ(native.readingUnregisters.load(), 1u);
    const auto deadline = GetTickCount64() + 3000u;
    while (g_liveComObjects.load() > liveBefore && GetTickCount64() < deadline) Sleep(1);
    EXPECT_TRUE(g_liveComObjects.load() <= liveBefore);
}

} // namespace

int main() {
    wchar_t tempRoot[MAX_PATH]{};
    const DWORD n = GetTempPathW(MAX_PATH, tempRoot);
    if (n == 0 || n >= MAX_PATH) {
        std::fprintf(stderr, "GetTempPathW failed\n");
        return 1;
    }
    std::wstring tempDir(tempRoot, n);
    if (!tempDir.empty() && tempDir.back() == L'\\') tempDir.pop_back();

    TestBackwardCompatScript();
    pc_compat_gameinput::g_startupQuery.store(&MockStartupHold);
    TestCombosAndAnalogTokens();
    TestLongUtf8ScriptFile(tempDir);
    TestLiveCommandParsing();
    TestLiveInputController(tempDir);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_DISABLE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_SCRIPT", L"0:A:60000");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_XINPUT", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_KB", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_MOUSE", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_SCRIPT_FILE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_LIVE_FILE", nullptr);
    TestXInputDisconnectBackoff();
    TestCurrentReadingCacheAndRelease();
    TestVirtualReadingCallbacks();
    TestMixedReadingCallbacks();
    TestFinalReleaseFromNativeReading();
    TestStartupHold();
    TestNativeOnlyHold();

    if (g_failures == 0) {
        std::printf("[PASS] gameinput_test: all assertions passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] gameinput_test: %d assertion(s) failed.\n", g_failures);
    return 1;
}
