// Independent consumer: only the GDKX 261000 public API, not the shim source.
#include <windows.h>
#include <GameInput.h>
#include <cstdio>
#include <type_traits>

static_assert(std::is_invocable_r_v<HRESULT, decltype(&IGameInput::RegisterGuideButtonCallback),
    IGameInput*, IGameInputDevice*, void*, GameInputGuideButtonCallback, GameInputCallbackToken*>);
static_assert(std::is_same_v<decltype(&GameInputCreate), HRESULT (WINAPI*)(IGameInput**)>);
static_assert(GAMEINPUT_E_TIMESTAMP_OUT_OF_RANGE == static_cast<HRESULT>(0x838A0005));
static_assert(sizeof(GameInputGamepadState) == 28);

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static void CALLBACK Guide(GameInputCallbackToken, void*, IGameInputDevice*, uint64_t, bool) {}
static void CALLBACK Reading(GameInputCallbackToken, void*, IGameInputReading*, bool) {}

int main()
{
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_DISABLE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_XINPUT", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_KB", L"0");
    SetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_SCRIPT", L"0:A:60000");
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
    CHECK(GetProcAddress(dll, MAKEINTRESOURCEA(1)) == GetProcAddress(dll, "GameInputCreate"));
    IGameInput* input = nullptr;
    std::fprintf(stderr, "GameInput SDK: create\n");
    CHECK(SUCCEEDED(create(&input)) && input);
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
    std::fprintf(stderr, "GameInput SDK: read\n");
    IGameInputReading* reading = nullptr;
    CHECK(SUCCEEDED(input->GetCurrentReading(GameInputKindGamepad, device, &reading)) && reading);
    GameInputGamepadState state{};
    CHECK(reading->GetGamepadState(&state));
    CHECK(state.buttons & GameInputGamepadA);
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
    token = 99;
    CHECK(input->RegisterReadingCallback(device, GameInputKindGamepad, 0.0f, nullptr, Reading, &token) == E_NOTIMPL);
    CHECK(token == 0);
    std::fprintf(stderr, "GameInput SDK: release\n");
    reading->Release();
    device->Release();
    input->Release();
    FreeLibrary(dll);
    std::puts("[PASS] GameInput GDKX 261000 ABI consumer");
    return 0;
}
