#include "xgr_internal.h"

#include <XGameUI.h>
#include <new>

namespace xgr {
namespace {

bool AbortUi() noexcept { return Enabled(L"PC_COMPAT_XGR_UI_ABORT"); }

HRESULT CompleteStatus(XAsyncBlock* block, HRESULT status = S_OK) noexcept
{
    if (!block) return E_INVALIDARG;
    if (AbortUi()) return E_ABORT; // Begin rejected; no callback is owed.
    return ScheduleAsyncCompletion(reinterpret_cast<XAsyncBlockLayout*>(block), status);
}

HRESULT StatusResult(StubObject*, XAsyncBlock* block) noexcept
{
    return GetLocalAsyncStatusOnly(reinterpret_cast<XAsyncBlockLayout*>(block));
}

// Use the same native Begin/Complete/Cleanup and operation generation contract
// as GameSave. Identity must match even when two result types have equal size.
template<class T>
const void* PayloadIdentity() noexcept
{
    static char identity;
    return &identity;
}

template<class T>
struct UiPayloadOperation final : LocalAsyncOperation
{
    T payload;
    HRESULT status;
    UiPayloadOperation(const T& value, HRESULT hr) noexcept : payload(value), status(hr) {}
    HRESULT Run(std::size_t& resultSize) override
    {
        resultSize = SUCCEEDED(status) ? sizeof(T) : 0;
        return status;
    }
    HRESULT GetResult(void* buffer, std::size_t bufferSize) override
    {
        if (bufferSize < sizeof(T)) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        if (!buffer) return E_POINTER;
        std::memcpy(buffer, &payload, sizeof(T));
        return S_OK;
    }
};

template<class T>
HRESULT CompletePayload(XAsyncBlock* block, const T& payload, const char* name,
                        HRESULT status = S_OK) noexcept
{
    if (!block) return E_INVALIDARG;
    if (AbortUi()) return E_ABORT;
    auto op = std::unique_ptr<LocalAsyncOperation>(
        new (std::nothrow) UiPayloadOperation<T>(payload, status));
    if (!op) return E_OUTOFMEMORY;
    return StartLocalAsyncOperation(reinterpret_cast<XAsyncBlockLayout*>(block),
        PayloadIdentity<T>(), name, std::move(op), false);
}

template<class T>
HRESULT GetPayload(XAsyncBlock* block, T* payload) noexcept
{
    return GetLocalAsyncResult(reinterpret_cast<XAsyncBlockLayout*>(block),
        PayloadIdentity<T>(), sizeof(T), payload);
}

template<class T>
HRESULT CheckPayloadSize(XAsyncBlock* block) noexcept
{
    std::size_t size = 0;
    const HRESULT hr = GetLocalAsyncResultSize(reinterpret_cast<XAsyncBlockLayout*>(block),
        PayloadIdentity<T>(), &size);
    if (FAILED(hr)) return hr;
    return size == sizeof(T) ? S_OK : E_INVALIDARG;
}

// Public ABI: GDKX 261000 XGameUI.h and static library wrapper disassembly.
// Every async entry takes its XAsyncBlock as the first argument after self.
using Button = XGameUiMessageDialogButton;
constexpr Button kButtons[]{Button::First, Button::Second, Button::Third};

HRESULT WINAPI MessageAsync(StubObject*, XAsyncBlock* block, const char*, const char*,
    const char*, const char*, const char*, Button defaultButton, Button) noexcept
{
    const auto index = static_cast<std::uint32_t>(defaultButton);
    if (index >= _countof(kButtons)) return E_INVALIDARG;
    return CompletePayload(block, kButtons[index], "GameUiMessageDialog");
}

HRESULT WINAPI MessageResult(StubObject*, XAsyncBlock* block, Button* result) noexcept
{
    if (!result) return E_POINTER;
    return GetPayload(block, result);
}

HRESULT WINAPI InviteAsync(StubObject*, XAsyncBlock* block, XUserHandle,
    const char*, const char*, const char*, const char*, const char*) noexcept
{ return CompleteStatus(block); }

HRESULT WINAPI ProfileAsync(StubObject*, XAsyncBlock* block, XUserHandle, std::uint64_t) noexcept
{ return CompleteStatus(block); }

HRESULT WINAPI AchievementsAsync(StubObject*, XAsyncBlock* block, XUserHandle, std::uint32_t) noexcept
{ return CompleteStatus(block); }

// An empty picker selection is valid only when the requested minimum is zero.
// The private marker is consumed through native XAsync even for an empty list.
struct EmptyPickerPayload { std::uint64_t count; };
constexpr EmptyPickerPayload kEmptyPicker{0};

HRESULT WINAPI PickerAsync(StubObject*, XAsyncBlock* block, XUserHandle, const char*,
    std::uint32_t count, const std::uint64_t* players, std::uint32_t selectedCount,
    const std::uint64_t* selected, std::uint32_t min, std::uint32_t max) noexcept
{
    if (min > max || max > count || selectedCount > count ||
        (count && !players) || (selectedCount && !selected)) return E_INVALIDARG;
    return CompletePayload(block, kEmptyPicker, "GameUiPlayerPicker", min ? E_ABORT : S_OK);
}

HRESULT WINAPI PickerCount(StubObject*, XAsyncBlock* block, std::uint32_t* count) noexcept
{
    if (!count) return E_POINTER;
    *count = 0;
    return CheckPayloadSize<EmptyPickerPayload>(block);
}

HRESULT WINAPI PickerResult(StubObject*, XAsyncBlock* block, std::uint32_t count,
    std::uint64_t* players, std::uint32_t* used) noexcept
{
    if (used) *used = 0;
    if (count && !players) return E_POINTER;
    EmptyPickerPayload marker{};
    return GetPayload(block, &marker);
}

HRESULT WINAPI ErrorAsync(StubObject*, XAsyncBlock* block, HRESULT, const char*) noexcept
{ return CompleteStatus(block); }

HRESULT WINAPI NotificationHint(StubObject*, XGameUiNotificationPositionHint hint) noexcept
{
    if (AbortUi()) return E_ABORT;
    return static_cast<std::uint32_t>(hint) <= 5 ? S_OK : E_INVALIDARG;
}

// No keyboard is displayed: return an explicitly empty, terminated string.
constexpr char kEmptyText = '\0';
HRESULT WINAPI TextAsync(StubObject*, XAsyncBlock* block, const char*, const char*,
    const char*, XGameUiTextEntryInputScope, std::uint32_t) noexcept
{ return CompletePayload(block, kEmptyText, "GameUiTextEntry"); }

HRESULT WINAPI TextSize(StubObject*, XAsyncBlock* block, std::uint32_t* size) noexcept
{
    if (!size) return E_POINTER;
    *size = 0;
    const HRESULT hr = CheckPayloadSize<char>(block);
    if (SUCCEEDED(hr)) *size = 1;
    return hr;
}

HRESULT WINAPI TextResult(StubObject*, XAsyncBlock* block, std::uint32_t size,
    char* text, std::uint32_t* used) noexcept
{
    if (used) *used = 0;
    if (!size) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    if (!text) return E_POINTER;
    const HRESULT hr = GetPayload(block, text);
    if (SUCCEEDED(hr) && used) *used = 1;
    return hr;
}

// Authentication cannot be fabricated. The accepted async request completes
// with cancellation rather than a fabricated successful login or URI.
HRESULT WINAPI WebAsync(StubObject*, XAsyncBlock* block, XUserHandle, const char*, const char*) noexcept
{ return CompleteStatus(block, E_ABORT); }

HRESULT WINAPI WebOptionsAsync(StubObject*, XAsyncBlock* block, XUserHandle,
    const char*, const char*, XGameUiWebAuthenticationOptions) noexcept
{ return CompleteStatus(block, E_ABORT); }

HRESULT WINAPI WebSize(StubObject* self, XAsyncBlock* block, std::size_t* size) noexcept
{
    if (!size) return E_POINTER;
    *size = 0;
    const HRESULT hr = StatusResult(self, block);
    return FAILED(hr) ? hr : E_INVALIDARG;
}

HRESULT WINAPI WebResult(StubObject* self, XAsyncBlock* block, std::size_t,
    void*, XGameUiWebAuthenticationResultData** result, std::size_t* used) noexcept
{
    if (!result) return E_POINTER;
    *result = nullptr;
    if (used) *used = 0;
    const HRESULT hr = StatusResult(self, block);
    return FAILED(hr) ? hr : E_INVALIDARG;
}

// Private SDK library wrappers at E0/E8 expose the argument registers but the
// public header does not define the result structure. No storage UI or output
// layout is fabricated; the operation is cancelled on the native async block.
HRESULT WINAPI ManageSpaceAsync(StubObject*, XAsyncBlock* block, std::uint64_t, std::uint64_t) noexcept
{ return CompleteStatus(block, E_ABORT); }

HRESULT WINAPI ManageSpaceResult(StubObject* self, XAsyncBlock* block, void*) noexcept
{
    const HRESULT hr = StatusResult(self, block);
    return FAILED(hr) ? hr : E_INVALIDARG;
}

HRESULT WINAPI MultiplayerAsync(StubObject*, XAsyncBlock* block, XUserHandle) noexcept
{ return CompleteStatus(block); }

HRESULT WINAPI StateShareAsync(StubObject*, XAsyncBlock* block, XUserHandle, const char*) noexcept
{ return CompleteStatus(block); }

// Nonmodal text entry and custom UI require live UI objects. They are not
// part of the headless modal compatibility path. Never fabricate a handle.
HRESULT WINAPI TextOpen(StubObject*, const XGameUiTextEntryOptions*, std::uint32_t,
    const char*, std::uint32_t, XGameUiTextEntryHandle* handle) noexcept
{
    if (!handle) return E_POINTER;
    *handle = nullptr;
    return AbortUi() ? E_ABORT : E_NOTIMPL;
}
void WINAPI TextClose(StubObject*, XGameUiTextEntryHandle) noexcept {}
HRESULT WINAPI TextState(StubObject*, XGameUiTextEntryHandle, XGameUiTextEntryChangeTypeFlags*,
    std::uint32_t*, std::uint32_t*, std::uint32_t*, std::uint32_t, char*) noexcept
{ return E_HANDLE; }
HRESULT WINAPI TextExtents(StubObject*, XGameUiTextEntryHandle, XGameUiTextEntryExtents*) noexcept
{ return E_HANDLE; }
HRESULT WINAPI TextPosition(StubObject*, XGameUiTextEntryHandle, XGameUiTextEntryPositionHint) noexcept
{ return E_HANDLE; }
HRESULT WINAPI TextVisibility(StubObject*, XGameUiTextEntryHandle, XGameUiTextEntryVisibilityFlags) noexcept
{ return E_HANDLE; }

HRESULT WINAPI SetCallbacks(StubObject*, const XGameUiUiCallbacks* callbacks, bool systemUi) noexcept
{
    if (AbortUi()) return E_ABORT;
    if (!callbacks) return E_POINTER;
    if (!systemUi || callbacks->showPlayerProfileCardCallback || callbacks->showPlayerPickerCallback ||
        callbacks->showSendGameInviteCallback || callbacks->showAchievementsCallback ||
        callbacks->showMultiplayerActivityGameInviteCallback || callbacks->showMessageDialogCallback ||
        callbacks->showErrorDialogCallback || callbacks->showTextEntryCallback) return E_NOTIMPL;
    return S_OK;
}
HRESULT WINAPI ButtonResponse(StubObject*, XGameUiCallbackHandle, Button) noexcept { return E_HANDLE; }
HRESULT WINAPI PickerResponse(StubObject*, XGameUiCallbackHandle, std::uint32_t, const std::uint64_t*) noexcept { return E_HANDLE; }
HRESULT WINAPI TextResponse(StubObject*, XGameUiCallbackHandle, const char*) noexcept { return E_HANDLE; }
HRESULT WINAPI StatusResponse(StubObject*, XGameUiCallbackHandle) noexcept { return E_HANDLE; }

HRESULT WINAPI UnknownSlot(StubObject*) noexcept { return E_NOTIMPL; }

// Compare each slot implementation against the independently declared SDK
// function type with the implicit COM self argument added.
template<class> struct UiSignature;
template<class R, class... Args>
struct UiSignature<R(WINAPI*)(Args...) noexcept>
{
    using Type = R(WINAPI*)(StubObject*, Args...) noexcept;
};
template<class Sdk>
void Bind(void** table, std::size_t offset, typename UiSignature<Sdk>::Type fn) noexcept
{
    table[offset / sizeof(void*)] = reinterpret_cast<void*>(fn);
}

} // namespace

void** UiVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        auto** slots = AllocateTracedVtable();
        if (!slots) return nullptr;
        // Preserve IUnknown; no inherited generic success for unclassified UI slots.
        for (std::size_t i = 3; i < kStubSlots; ++i)
            slots[i] = reinterpret_cast<void*>(&UnknownSlot);

#define UI_SLOT(offset, sdk, impl) Bind<decltype(&sdk)>(slots, offset, &impl)
        UI_SLOT(0x18, XGameUiShowMessageDialogAsync, MessageAsync);
        UI_SLOT(0x20, XGameUiShowMessageDialogResult, MessageResult);
        UI_SLOT(0x28, XGameUiShowSendGameInviteAsync, InviteAsync);
        UI_SLOT(0x30, XGameUiShowSendGameInviteResult, StatusResult);
        UI_SLOT(0x38, XGameUiShowPlayerProfileCardAsync, ProfileAsync);
        UI_SLOT(0x40, XGameUiShowPlayerProfileCardResult, StatusResult);
        UI_SLOT(0x48, XGameUiShowAchievementsAsync, AchievementsAsync);
        UI_SLOT(0x50, XGameUiShowAchievementsResult, StatusResult);
        UI_SLOT(0x58, XGameUiShowPlayerPickerAsync, PickerAsync);
        UI_SLOT(0x60, XGameUiShowPlayerPickerResultCount, PickerCount);
        UI_SLOT(0x68, XGameUiShowPlayerPickerResult, PickerResult);
        UI_SLOT(0x70, XGameUiShowErrorDialogAsync, ErrorAsync);
        UI_SLOT(0x78, XGameUiShowErrorDialogResult, StatusResult);
        UI_SLOT(0x80, XGameUiSetNotificationPositionHint, NotificationHint);
        UI_SLOT(0x88, XGameUiShowTextEntryAsync, TextAsync);
        UI_SLOT(0x90, XGameUiShowTextEntryResultSize, TextSize);
        UI_SLOT(0x98, XGameUiShowTextEntryResult, TextResult);
        UI_SLOT(0xC0, XGameUiShowWebAuthenticationAsync, WebAsync);
        UI_SLOT(0xC8, XGameUiShowWebAuthenticationResultSize, WebSize);
        UI_SLOT(0xD0, XGameUiShowWebAuthenticationResult, WebResult);
        UI_SLOT(0xD8, XGameUiShowWebAuthenticationWithOptionsAsync, WebOptionsAsync);
        slots[0xE0 / sizeof(void*)] = reinterpret_cast<void*>(&ManageSpaceAsync);
        slots[0xE8 / sizeof(void*)] = reinterpret_cast<void*>(&ManageSpaceResult);
        UI_SLOT(0xF0, XGameUiShowMultiplayerActivityGameInviteAsync, MultiplayerAsync);
        UI_SLOT(0xF8, XGameUiShowMultiplayerActivityGameInviteResult, StatusResult);
        UI_SLOT(0x110, XGameUiTextEntryOpen, TextOpen);
        UI_SLOT(0x118, XGameUiTextEntryClose, TextClose);
        UI_SLOT(0x120, XGameUiTextEntryGetState, TextState);
        UI_SLOT(0x128, XGameUiTextEntryGetExtents, TextExtents);
        UI_SLOT(0x130, XGameUiTextEntryUpdatePositionHint, TextPosition);
        UI_SLOT(0x138, XGameUiTextEntryUpdateVisibility, TextVisibility);
        UI_SLOT(0x140, XGameUiShowStateShareAsync, StateShareAsync);
        UI_SLOT(0x148, XGameUiShowStateShareResult, StatusResult);
        UI_SLOT(0x150, XGameUiSetUiCallbacks, SetCallbacks);
        UI_SLOT(0x158, XGameUiSetMessageDialogUiResponse, ButtonResponse);
        UI_SLOT(0x160, XGameUiSetPlayerPickerUiResponse, PickerResponse);
        UI_SLOT(0x168, XGameUiSetTextEntryUiResponse, TextResponse);
        UI_SLOT(0x170, XGameUiSetPlayerProfileCardUiResponse, StatusResponse);
        UI_SLOT(0x178, XGameUiSetSendGameInviteUiResponse, StatusResponse);
        UI_SLOT(0x180, XGameUiSetAchievementsUiResponse, StatusResponse);
        UI_SLOT(0x188, XGameUiSetMultiplayerActivityGameInviteUiResponse, StatusResponse);
        UI_SLOT(0x190, XGameUiSetErrorDialogUiResponse, StatusResponse);
#undef UI_SLOT
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

} // namespace xgr
