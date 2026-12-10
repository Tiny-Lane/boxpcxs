// Independent consumer: only the GDKX 261000 public API, not the shim source.
#include <windows.h>
#include <GameInput.h>
#include <cstdio>
#include <cstring>
#include <type_traits>

static_assert(std::is_invocable_r_v<HRESULT, decltype(&IGameInput::RegisterGuideButtonCallback),
    IGameInput*, IGameInputDevice*, void*, GameInputGuideButtonCallback, GameInputCallbackToken*>);
static_assert(std::is_same_v<decltype(&GameInputCreate), HRESULT (WINAPI*)(IGameInput**)>);
static_assert(GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE == static_cast<HRESULT>(0x838A0005));
static_assert(sizeof(GameInputGamepadState) == 28);

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static void CALLBACK Guide(GameInputCallbackToken, void*, IGameInputDevice*, uint64_t, bool) {}
static void CALLBACK Reading(GameInputCallbackToken, void*, IGameInputReading*, bool) {}

struct DeviceNotification {
    IGameInputDevice* device = nullptr;
    GameInputCallbackToken token = 0;
    GameInputDeviceStatus status = GameInputDeviceNoStatus;
    unsigned calls = 0;
};

static void CALLBACK Connected(GameInputCallbackToken token, void* context, IGameInputDevice* device,
                               uint64_t, GameInputDeviceStatus status, GameInputDeviceStatus) {
    auto& result = *static_cast<DeviceNotification*>(context);
    result.device = device;
    result.token = token;
    result.status = status;
    ++result.calls;
}

static int TestGameInputSdkAbi(bool virtualOnly)
{
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_DISABLE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_XINPUT", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_KB", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_VIRTUAL_ONLY", virtualOnly ? L"1" : nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_SCRIPT", virtualOnly ? nullptr : L"0:A:60000");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_LIVE_FILE", nullptr);
    struct LiveFile {
        wchar_t path[MAX_PATH]{};
        ~LiveFile() { if (*path) DeleteFileW(path); }
    } live;
    if (virtualOnly) {
        wchar_t directory[MAX_PATH]{};
        const DWORD directoryLen = GetTempPathW(MAX_PATH, directory);
        CHECK(directoryLen > 0 && directoryLen < MAX_PATH);
        CHECK(GetTempFileNameW(directory, L"bpx", 0, live.path));
        const HANDLE file = CreateFileW(live.path, GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(file != INVALID_HANDLE_VALUE);
        constexpr char command[] = "SEQ 1\nHOLD 60000 A\n";
        DWORD bytes = 0;
        const BOOL written = WriteFile(file, command, sizeof(command) - 1, &bytes, nullptr);
        CloseHandle(file);
        CHECK(written && bytes == sizeof(command) - 1);
        CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_LIVE_FILE", live.path));
    }
    wchar_t dllPath[MAX_PATH]{};
    CHECK(GetFullPathNameW(L"GameInput.dll", MAX_PATH, dllPath, nullptr) > 0);
    HMODULE dll = LoadLibraryW(dllPath);
    CHECK(dll);
    wchar_t loadedPath[MAX_PATH]{};
    CHECK(GetModuleFileNameW(dll, loadedPath, MAX_PATH) > 0);
    std::fprintf(stderr, "Loaded DLL: %ls\n", loadedPath);
    CHECK(_wcsicmp(dllPath, loadedPath) == 0);
    auto create = reinterpret_cast<decltype(&GameInputCreate)>(GetProcAddress(dll, "GameInputCreate"));
    CHECK(create);
    using DllCanUnloadNowFn = HRESULT (WINAPI*)();
    auto canUnload = reinterpret_cast<DllCanUnloadNowFn>(GetProcAddress(dll, "DllCanUnloadNow"));
    CHECK(canUnload);
    if (virtualOnly) CHECK(canUnload() == S_OK);
    CHECK(GetProcAddress(dll, MAKEINTRESOURCEA(1)) == GetProcAddress(dll, "GameInputCreate"));
    IGameInput* input = nullptr;
    std::fprintf(stderr, "GameInput SDK: create\n");
    CHECK(SUCCEEDED(create(&input)) && input);
    CHECK(canUnload() == S_FALSE);
    std::fprintf(stderr, "GameInput SDK: timestamp\n");
    CHECK(input->GetCurrentTimestamp() > 0);
    std::fprintf(stderr, "GameInput SDK: find device\n");
    APP_LOCAL_DEVICE_ID id{};
    for (unsigned i = 0; i < sizeof(id.value); ++i) id.value[i] = static_cast<uint8_t>(0xA0 + i);
    IGameInputDevice* device = nullptr;
    std::fprintf(stderr, "GameInput SDK: null output\n");
    CHECK(input->FindDeviceFromId(&id, nullptr) == E_POINTER);
    std::fprintf(stderr, "GameInput SDK: valid output\n");
    CHECK(SUCCEEDED(input->FindDeviceFromId(&id, &device)) && device);
    std::fprintf(stderr, "GameInput SDK: device info\n");
    CHECK(device->GetDeviceInfo()->infoSize == sizeof(GameInputDeviceInfo));
    if (virtualOnly) {
        // An account selector can enumerate the device before its first input poll.
        DeviceNotification connected{};
        CHECK(input->RegisterDeviceCallback(nullptr, GameInputKindGamepad, GameInputDeviceConnected,
            GameInputBlockingEnumeration, &connected, Connected, nullptr) == S_OK);
        CHECK(connected.calls == 1 && connected.device == device && connected.token != 0);
        CHECK((connected.status & GameInputDeviceConnected) != 0);
        CHECK(input->UnregisterCallback(connected.token, 0));
        CHECK(!input->UnregisterCallback(connected.token, 0));
        IGameInputReading* keyboard = nullptr;
        CHECK(input->GetCurrentReading(GameInputKindKeyboard, nullptr, &keyboard) ==
              GAMEINPUT_E_READING_NOT_FOUND && !keyboard);
        IGameInputDispatcher* dispatcher = nullptr;
        const HRESULT dispatcherHr = input->CreateDispatcher(&dispatcher);
        std::fprintf(stderr, "GameInput SDK: isolated virtual device token=%llu dispatcher=0x%08lx\n",
            static_cast<unsigned long long>(connected.token), static_cast<unsigned long>(dispatcherHr));
        if (SUCCEEDED(dispatcherHr)) {
            CHECK(dispatcher);
            dispatcher->Release();
        } else {
            // A system without a desktop GameInput provider can still enumerate the virtual pad.
            CHECK(dispatcherHr == E_NOTIMPL && !dispatcher);
        }
    }
    std::fprintf(stderr, "GameInput SDK: read\n");
    IGameInputReading* reading = nullptr;
    GameInputGamepadState state{};
    const ULONGLONG deadline = GetTickCount64() + 2000;
    do {
        if (reading) {
            reading->Release();
            reading = nullptr;
            Sleep(5);
        }
        CHECK(SUCCEEDED(input->GetCurrentReading(GameInputKindGamepad, device, &reading)) && reading);
        CHECK(reading->GetGamepadState(&state));
    } while (virtualOnly && !(state.buttons & GameInputGamepadA) && GetTickCount64() < deadline);
    CHECK(state.buttons & GameInputGamepadA);
    IGameInputReading* anyGamepad = nullptr;
    CHECK(SUCCEEDED(input->GetCurrentReading(GameInputKindGamepad, nullptr, &anyGamepad)) && anyGamepad);
    anyGamepad->Release();
    std::fprintf(stderr, "GameInput SDK: temporal\n");
    IGameInputReading* historical = nullptr;
    CHECK(SUCCEEDED(input->GetTemporalReading(reading->GetTimestamp(), device, &historical)) && historical);
    CHECK(historical->GetTimestamp() == reading->GetTimestamp());
    historical->Release();
    historical = reading;
    CHECK(input->GetTemporalReading(UINT64_MAX, device, &historical) == GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE);
    CHECK(historical == nullptr);
    std::fprintf(stderr, "GameInput SDK: retained history\n");
    IGameInputReading* latest = nullptr;
    for (int i = 0; i < 8; ++i) {
        Sleep(10);
        if (latest) latest->Release();
        latest = nullptr;
        CHECK(input->GetCurrentReading(GameInputKindGamepad, device, &latest) == S_OK && latest);
    }
    const uint64_t firstSequence = reading->GetSequenceNumber(GameInputKindGamepad);
    CHECK(latest->GetSequenceNumber(GameInputKindGamepad) >= firstSequence + 8);
    IGameInputReading* next = nullptr;
    CHECK(input->GetNextReading(reading, GameInputKindGamepad, device, &next) == S_OK && next);
    CHECK(next->GetSequenceNumber(GameInputKindGamepad) == firstSequence + 1);
    CHECK(next->GetTimestamp() > reading->GetTimestamp());
    IGameInputReading* previous = nullptr;
    CHECK(input->GetPreviousReading(next, GameInputKindGamepad, device, &previous) == S_OK && previous);
    CHECK(previous->GetTimestamp() == reading->GetTimestamp());
    previous->Release();
    next->Release();
    CHECK(input->GetTemporalReading(reading->GetTimestamp(), device, &historical) == S_OK && historical);
    CHECK(historical->GetTimestamp() == reading->GetTimestamp());
    historical->Release();
    latest->Release();

    // Verify eviction and stale-reference status rather than skipping history.
    for (int i = 0; i < 260; ++i) {
        Sleep(9);
        IGameInputReading* current = nullptr;
        CHECK(input->GetCurrentReading(GameInputKindGamepad, device, &current) == S_OK && current);
        current->Release();
    }
    next = nullptr;
    CHECK(input->GetNextReading(reading, GameInputKindGamepad, device, &next) ==
          GAMEINPUT_E_REFERENCE_READING_TOO_OLD);
    CHECK(next == nullptr);
    CHECK(input->GetTemporalReading(reading->GetTimestamp(), device, &next) ==
          GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE);
    CHECK(next == nullptr);
    std::fprintf(stderr, "GameInput SDK: callbacks\n");
    GameInputCallbackToken token = 99;
    CHECK(input->RegisterGuideButtonCallback(device, nullptr, Guide, &token) == E_NOTIMPL);
    CHECK(token == 0);
    if (virtualOnly) {
        token = 99;
        CHECK(input->RegisterReadingCallback(device, GameInputKindGamepad, 0.0f, nullptr, Reading, &token) == S_OK);
        CHECK(token != GAMEINPUT_INVALID_CALLBACK_TOKEN_VALUE && token != GAMEINPUT_CURRENT_CALLBACK_TOKEN_VALUE);
        CHECK(input->UnregisterCallback(token, 0));
        CHECK(!input->UnregisterCallback(token, 0));
    }
    std::fprintf(stderr, "GameInput SDK: release\n");
    input->Release();
    CHECK(canUnload() == S_FALSE);
    reading->Release();
    CHECK(canUnload() == S_FALSE);
    device->Release();
    if (virtualOnly) {
        // Once the shim's count reaches zero it defers to the desktop backend's policy.
        wchar_t systemDir[MAX_PATH]{};
        const UINT systemLen = GetSystemDirectoryW(systemDir, MAX_PATH);
        constexpr wchar_t suffix[] = L"\\GameInput.dll";
        CHECK(systemLen > 0 && systemLen <= MAX_PATH - _countof(suffix));
        std::memcpy(systemDir + systemLen, suffix, sizeof(suffix));
        const HMODULE host = GetModuleHandleW(systemDir);
        const auto hostCanUnload = host
            ? reinterpret_cast<DllCanUnloadNowFn>(GetProcAddress(host, "DllCanUnloadNow")) : nullptr;
        CHECK(canUnload() == (hostCanUnload ? hostCanUnload() : S_OK));
    }
    CHECK(FreeLibrary(dll));
    CHECK(GetModuleHandleW(dllPath) == nullptr);
    return 0;
}

int main()
{
    // Retain the normal desktop-backed ABI check and exercise the fallback in
    // a separately loaded copy of the shim with independent cached settings.
    if (TestGameInputSdkAbi(false) || TestGameInputSdkAbi(true)) return 1;
    std::puts("[PASS] GameInput GDKX 261000 ABI consumer");
    return 0;
}
