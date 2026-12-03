// Independent GDKX 261000 consumer of the headless GameUI COM ABI.
#include <windows.h>
#include <XGameUI.h>
#include <XAsyncProvider.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {
constexpr GUID kClass{0xdfcd4649,0x4ff8,0x4043,{0xba,0x07,0x35,0xd6,0x07,0xdf,0x98,0xb0}};
constexpr GUID kUi{0xeaf669df,0x5542,0x4590,{0x99,0xa3,0x8d,0xc0,0x61,0xf8,0x37,0xcc}};
constexpr GUID kAsync{0x073b7dcb,0x1fcf,0x4030,{0x94,0xbe,0xe3,0xc9,0xeb,0x62,0x34,0x28}};
template<class> struct SlotType;
template<class R, class... A>
struct SlotType<R(WINAPI*)(A...) noexcept> { using Fn = R(WINAPI*)(void*, A...) noexcept; };

template<class Sdk>
auto Slot(void* object, std::size_t offset)
{
    return reinterpret_cast<typename SlotType<Sdk>::Fn>(
        (*reinterpret_cast<void***>(object))[offset / sizeof(void*)]);
}
#define CALL(object, offset, sdk, ...) Slot<decltype(&sdk)>(object, offset)(object, __VA_ARGS__)
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "GameUI line %d: %s\n", __LINE__, #expr); return false; } } while (0)
using Button = XGameUiMessageDialogButton;

void CALLBACK Count(XAsyncBlock* block)
{
    static_cast<std::atomic<unsigned>*>(block->context)->fetch_add(1);
}

bool Run(HMODULE dll)
{
    using Query = HRESULT(WINAPI*)(const GUID&, const GUID&, void**);
    auto query = reinterpret_cast<Query>(GetProcAddress(dll, "QueryApiImpl"));
    CHECK(query);
    void* ui = nullptr;
    void* api = nullptr;
    CHECK(query(kClass, kUi, &ui) == S_OK && ui);
    CHECK(query(kAsync, kAsync, &api) == S_OK && api);
    void* classView = nullptr;
    CHECK(query(kClass, kClass, &classView) == S_OK && classView);
    CHECK(CALL(classView, 0x80, XGameUiSetNotificationPositionHint, XGameUiNotificationPositionHint::TopRight) == S_OK);

    XTaskQueueHandle queue{};
    CHECK(CALL(api, 0x60, XTaskQueueCreate, XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue) == S_OK);
    auto status = [&](XAsyncBlock& b) { return CALL(api, 0x18, XAsyncGetStatus, &b, false); };
    auto dispatch = [&] { return CALL(api, 0x80, XTaskQueueDispatch, queue, XTaskQueuePort::Completion, 1000); };
    std::atomic<unsigned> calls{0};
    XAsyncBlock message{};
    message.queue = queue; message.context = &calls; message.callback = &Count;
    CHECK(CALL(ui, 0x18, XGameUiShowMessageDialogAsync, &message, "title", "body", "A", "B", "C",
        Button::Third, Button::Second) == S_OK);
    CHECK(status(message) == S_OK && calls == 0);
    CHECK(dispatch() && calls == 1);
    CHECK(!CALL(api, 0x80, XTaskQueueDispatch, queue, XTaskQueuePort::Completion, 0));
    Button chosen = Button::First;
    CHECK(CALL(ui, 0x20, XGameUiShowMessageDialogResult, &message, nullptr) == E_POINTER);
    CHECK(CALL(ui, 0x20, XGameUiShowMessageDialogResult, &message, &chosen) == S_OK && chosen == Button::Third);
    CHECK(FAILED(CALL(ui, 0x20, XGameUiShowMessageDialogResult, &message, &chosen)));

    // A callback-free block must still be natively registered and completed.
    XAsyncBlock poll{}; poll.queue = queue;
    CHECK(CALL(ui, 0x70, XGameUiShowErrorDialogAsync, &poll, E_FAIL, nullptr) == S_OK);
    CHECK(status(poll) == S_OK && CALL(ui, 0x78, XGameUiShowErrorDialogResult, &poll) == S_OK);
    CHECK(!CALL(api, 0x80, XTaskQueueDispatch, queue, XTaskQueuePort::Completion, 0));

    // A normal thread-pool completion needs neither a manual dispatch nor
    // a title-image range. No UI state survives the status-only operation.
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(event);
    XAsyncBlock threaded{};
    threaded.context = event;
    threaded.callback = +[](XAsyncBlock* b) { SetEvent(static_cast<HANDLE>(b->context)); };
    CHECK(CALL(ui, 0x70, XGameUiShowErrorDialogAsync, &threaded, E_FAIL, nullptr) == S_OK);
    CHECK(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0);
    CHECK(CALL(ui, 0x78, XGameUiShowErrorDialogResult, &threaded) == S_OK);
    CloseHandle(event);

    // Typed text result uses the native buffer contract and can retry short reads.
    XAsyncBlock text{}; text.queue = queue;
    CHECK(CALL(ui, 0x88, XGameUiShowTextEntryAsync, &text, "title", nullptr, nullptr,
        XGameUiTextEntryInputScope::Default, 128) == S_OK);
    CHECK(status(text) == S_OK);
    // A wrong typed result must not consume the original native payload.
    chosen = Button::Second;
    CHECK(CALL(ui, 0x20, XGameUiShowMessageDialogResult, &text, &chosen) == E_INVALIDARG);
    CHECK(chosen == Button::Second);
    CHECK(CALL(ui, 0x78, XGameUiShowErrorDialogResult, &text) == E_INVALIDARG);
    std::uint32_t size = 0;
    CHECK(CALL(ui, 0x90, XGameUiShowTextEntryResultSize, &text, &size) == S_OK && size == 1);
    CHECK(FAILED(CALL(ui, 0x18, XGameUiShowMessageDialogAsync, &text, "title", "body", "A", nullptr, nullptr,
        Button::First, Button::First)));
    char output[2]{'X','Y'};
    std::uint32_t used = 99;
    CHECK(CALL(ui, 0x98, XGameUiShowTextEntryResult, &text, 0, output, &used) ==
        HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    CHECK(used == 0 && output[0] == 'X');
    CHECK(CALL(ui, 0x98, XGameUiShowTextEntryResult, &text, 1, output, &used) == S_OK);
    CHECK(used == 1 && output[0] == '\0' && output[1] == 'Y');
    // Native block reuse after consuming the previous payload.
    CHECK(CALL(ui, 0x18, XGameUiShowMessageDialogAsync, &text, "title", "body", "A", "B", nullptr,
        Button::Second, Button::First) == S_OK);
    CHECK(CALL(ui, 0x20, XGameUiShowMessageDialogResult, &text, &chosen) == S_OK && chosen == Button::Second);

    // Picker validates the actual stack arguments (including min/max).
    std::uint64_t candidates[]{123,456};
    XAsyncBlock picker{}; picker.queue = queue;
    CHECK(CALL(ui, 0x58, XGameUiShowPlayerPickerAsync, &picker, nullptr, "select", 2, candidates,
        0, nullptr, 0, 2) == S_OK);
    std::uint32_t count = 9;
    CHECK(CALL(ui, 0x60, XGameUiShowPlayerPickerResultCount, &picker, &count) == S_OK && count == 0);
    CHECK(CALL(ui, 0x68, XGameUiShowPlayerPickerResult, &picker, 0, nullptr, &used) == S_OK && used == 0);
    XAsyncBlock required{}; required.queue = queue;
    CHECK(CALL(ui, 0x58, XGameUiShowPlayerPickerAsync, &required, nullptr, "select", 2, candidates,
        0, nullptr, 1, 2) == S_OK);
    CHECK(status(required) == E_ABORT);
    CHECK(CALL(ui, 0x60, XGameUiShowPlayerPickerResultCount, &required, &count) == E_ABORT && count == 0);

    // Explicit headless no-output operations do not retain result allocations.
    XAsyncBlock invite{}, profile{}, achievements{}, multiplayer{}, share{};
    for (auto* b : {&invite, &profile, &achievements, &multiplayer, &share}) b->queue = queue;
    CHECK(CALL(ui, 0x28, XGameUiShowSendGameInviteAsync, &invite, nullptr, "scid", "template", "session", nullptr, nullptr) == S_OK);
    CHECK(CALL(ui, 0x30, XGameUiShowSendGameInviteResult, &invite) == S_OK);
    CHECK(CALL(ui, 0x38, XGameUiShowPlayerProfileCardAsync, &profile, nullptr, 123) == S_OK);
    CHECK(CALL(ui, 0x40, XGameUiShowPlayerProfileCardResult, &profile) == S_OK);
    CHECK(CALL(ui, 0x48, XGameUiShowAchievementsAsync, &achievements, nullptr, 42) == S_OK);
    CHECK(CALL(ui, 0x50, XGameUiShowAchievementsResult, &achievements) == S_OK);
    CHECK(CALL(ui, 0xF0, XGameUiShowMultiplayerActivityGameInviteAsync, &multiplayer, nullptr) == S_OK);
    CHECK(CALL(ui, 0xF8, XGameUiShowMultiplayerActivityGameInviteResult, &multiplayer) == S_OK);
    CHECK(CALL(ui, 0x140, XGameUiShowStateShareAsync, &share, nullptr, "token") == S_OK);
    CHECK(CALL(ui, 0x148, XGameUiShowStateShareResult, &share) == S_OK);

    // A cancelled authentication must never produce a successful URI.
    XAsyncBlock web{}, webOptions{};
    web.queue = queue; webOptions.queue = queue;
    CHECK(CALL(ui, 0xC0, XGameUiShowWebAuthenticationAsync, &web, nullptr, "https://example.com", "https://example.com/end") == S_OK);
    CHECK(CALL(ui, 0xD8, XGameUiShowWebAuthenticationWithOptionsAsync, &webOptions, nullptr,
        "https://example.com", "https://example.com/end", XGameUiWebAuthenticationOptions::None) == S_OK);
    for (auto* b : {&web, &webOptions}) {
        CHECK(status(*b) == E_ABORT);
        std::size_t bytes = 99;
        CHECK(CALL(ui, 0xC8, XGameUiShowWebAuthenticationResultSize, b, &bytes) == E_ABORT && bytes == 0);
        XGameUiWebAuthenticationResultData* result = nullptr;
        CHECK(CALL(ui, 0xD0, XGameUiShowWebAuthenticationResult, b, 0, nullptr, &result, &bytes) == E_ABORT);
        CHECK(result == nullptr && bytes == 0);
    }

    // Abort is a Begin rejection: no native completion is queued.
    XAsyncBlock aborted{}; aborted.queue = queue; aborted.context = &calls; aborted.callback = &Count;
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_UI_ABORT", L"1");
    CHECK(CALL(ui, 0x70, XGameUiShowErrorDialogAsync, &aborted, E_FAIL, nullptr) == E_ABORT);
    CHECK(!CALL(api, 0x80, XTaskQueueDispatch, queue, XTaskQueuePort::Completion, 0) && calls == 1);
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_UI_ABORT", nullptr);

    XGameUiTextEntryOptions options{};
    XGameUiTextEntryHandle handle{};
    CHECK(CALL(ui, 0x110, XGameUiTextEntryOpen, &options, 32, nullptr, 0, &handle) == E_NOTIMPL && !handle);
    CALL(ui, 0x118, XGameUiTextEntryClose, handle);
    XGameUiTextEntryExtents extents{};
    CHECK(CALL(ui, 0x128, XGameUiTextEntryGetExtents, handle, &extents) == E_HANDLE);
    XGameUiTextEntryChangeTypeFlags change{};
    CHECK(CALL(ui, 0x120, XGameUiTextEntryGetState, handle, &change, nullptr, nullptr, nullptr, 0, nullptr) == E_HANDLE);
    CHECK(CALL(ui, 0x130, XGameUiTextEntryUpdatePositionHint, handle, XGameUiTextEntryPositionHint::Top) == E_HANDLE);
    CHECK(CALL(ui, 0x138, XGameUiTextEntryUpdateVisibility, handle, XGameUiTextEntryVisibilityFlags::Default) == E_HANDLE);
    XGameUiUiCallbacks callbacks{};
    CHECK(CALL(ui, 0x150, XGameUiSetUiCallbacks, &callbacks, true) == S_OK);
    CHECK(CALL(ui, 0x158, XGameUiSetMessageDialogUiResponse, nullptr, Button::First) == E_HANDLE);
    CHECK(CALL(ui, 0x160, XGameUiSetPlayerPickerUiResponse, nullptr, 0, nullptr) == E_HANDLE);
    CHECK(CALL(ui, 0x168, XGameUiSetTextEntryUiResponse, nullptr, "") == E_HANDLE);
    CHECK(CALL(ui, 0x170, XGameUiSetPlayerProfileCardUiResponse, nullptr) == E_HANDLE);
    CHECK(CALL(ui, 0x178, XGameUiSetSendGameInviteUiResponse, nullptr) == E_HANDLE);
    CHECK(CALL(ui, 0x180, XGameUiSetAchievementsUiResponse, nullptr) == E_HANDLE);
    CHECK(CALL(ui, 0x188, XGameUiSetMultiplayerActivityGameInviteUiResponse, nullptr) == E_HANDLE);
    CHECK(CALL(ui, 0x190, XGameUiSetErrorDialogUiResponse, nullptr) == E_HANDLE);
    CALL(api, 0x88, XTaskQueueCloseHandle, queue);
    auto release = [](void* obj) {
        return reinterpret_cast<ULONG(WINAPI*)(void*)>((*reinterpret_cast<void***>(obj))[2])(obj);
    };
    CHECK(release(classView) == 0 && release(ui) == 0);
    release(api);
    return true;
}
} // namespace

int main()
{
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_MOCK", L"1");
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_UI_ABORT", nullptr);
    wchar_t path[MAX_PATH]{};
    if (!GetFullPathNameW(L"xgameruntime.dll", MAX_PATH, path, nullptr)) return 1;
    HMODULE dll = LoadLibraryW(path);
    if (!dll) return 2;
    if (!Run(dll)) return 3;
    FreeLibrary(dll);
    std::puts("[PASS] GameUI typed headless native XAsync ABI, payloads, queue and abort");
    return 0;
}
