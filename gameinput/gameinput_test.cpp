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
    const std::wstring scriptPath = tempDir + L"\\long_script.txt";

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
    const std::wstring livePath = tempDir + L"\\live_input_test.txt";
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

    DeleteFileW(livePath.c_str());
}

std::atomic<bool> g_mockMenuHoldActive{false};
BOOL WINAPI MockMenuHoldHook() noexcept {
    return g_mockMenuHoldActive.load(std::memory_order_acquire) ? TRUE : FALSE;
}

void TestMenuPrewarmHoldGateAndScriptClock() {
    using namespace pc_compat_gameinput;
    // 1. ScriptHoldClock freezes elapsed progression across hold windows and resumes cleanly.
    ScriptHoldClock clk{};
    const ULONGLONG startTick = 1000ull;
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(1500ull, startTick, false), 500ull);
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(2000ull, startTick, true), 1000ull);
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(12000ull, startTick, true), 1000ull);
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(12500ull, startTick, false), 1000ull);
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(13000ull, startTick, false), 1500ull);
    // Second hold window accumulates cleanly.
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(13200ull, startTick, true), 1700ull);
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(15200ull, startTick, true), 1700ull);
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(15400ull, startTick, false), 1700ull);
    EXPECT_EQ(clk.AdvanceAndComputeElapsed(15600ull, startTick, false), 1900ull);

    // 2. Dynamic hold hook suppresses SampleVirtualState cleanly while active.
    g_mockMenuHoldActive.store(true, std::memory_order_release);
    SetMenuPrewarmHoldHookForTest(&MockMenuHoldHook);
    EXPECT_TRUE(IsMenuPrewarmHoldingInput());

    MouseLookTracker mouseTracker{};
    ScriptHoldClock sampleClk{};
    bool xinputConn = true;
    GameInputGamepadState scriptSt{};
    scriptSt.buttons = GameInputGamepadA;
    GameInputGamepadState liveSt{};
    liveSt.buttons = GameInputGamepadB;
    uint64_t liveSeq = 99ull;
    ULONGLONG elapsedMs = 0ull;
    const GameInputGamepadState heldSt = SampleVirtualState(
        mouseTracker, sampleClk, 100000ull, IsMenuPrewarmHoldingInput(), xinputConn, scriptSt, liveSt, liveSeq, elapsedMs);
    EXPECT_EQ(heldSt.buttons, GameInputGamepadNone);
    EXPECT_EQ(scriptSt.buttons, GameInputGamepadNone);
    EXPECT_EQ(liveSt.buttons, GameInputGamepadNone);
    EXPECT_EQ(liveSeq, 0ull);
    EXPECT_TRUE(!xinputConn);

    g_mockMenuHoldActive.store(false, std::memory_order_release);
    EXPECT_TRUE(!IsMenuPrewarmHoldingInput());
    SetMenuPrewarmHoldHookForTest(nullptr);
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

void TestCurrentReadingCacheAndHoldTransition() {
    using namespace pc_compat_gameinput;
    GameInputProxy input(nullptr);
    SetMenuPrewarmHoldHookForTest(&MockMenuHoldHook);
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

    g_mockMenuHoldActive.store(true, std::memory_order_release);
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
    g_mockMenuHoldActive.store(false, std::memory_order_release);
    SetMenuPrewarmHoldHookForTest(nullptr);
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
    SetMenuPrewarmHoldHookForTest(&MockMenuHoldHook);
    IGameInputReading* initial = nullptr;
    EXPECT_EQ(input->GetCurrentReading(GameInputKindGamepad, nullptr, &initial), S_OK);
    if (!initial) {
        SetMenuPrewarmHoldHookForTest(nullptr);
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
    g_mockMenuHoldActive.store(true, std::memory_order_release);
    EXPECT_EQ(WaitForSingleObject(specific.arrived, 2000), WAIT_OBJECT_0);
    EXPECT_EQ(WaitForSingleObject(global.arrived, 2000), WAIT_OBJECT_0);
    EXPECT_TRUE(!input->UnregisterCallback(globalToken, 0));
    SetEvent(global.allowReturn);
    ResetEvent(specific.arrived);
    ResetEvent(global.arrived);
    g_mockMenuHoldActive.store(false, std::memory_order_release);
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
    SetMenuPrewarmHoldHookForTest(nullptr);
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
    TestCombosAndAnalogTokens();
    TestLongUtf8ScriptFile(tempDir);
    TestLiveCommandParsing();
    TestLiveInputController(tempDir);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_DISABLE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_VIRTUAL_ONLY", L"1");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_SCRIPT", L"0:A:60000");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_XINPUT", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_KB", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_MOUSE", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_SCRIPT_FILE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_LIVE_FILE", nullptr);
    TestMenuPrewarmHoldGateAndScriptClock();
    TestXInputDisconnectBackoff();
    TestCurrentReadingCacheAndHoldTransition();
    TestVirtualReadingCallbacks();

    if (g_failures == 0) {
        std::printf("[PASS] gameinput_test: all assertions passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] gameinput_test: %d assertion(s) failed.\n", g_failures);
    return 1;
}
