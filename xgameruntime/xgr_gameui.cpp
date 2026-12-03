#include "xgr_internal.h"

#include <XGameUI.h>
#include <XAsyncProvider.h>
#include <wrl/client.h>

namespace xgr {
namespace {

// UI payloads belong to native XAsync, never to a block-address registry.
// This small adapter uses the same IAsyncImpl1 query as xgr_async.cpp.
// Agent 01 owns the common async implementation; no change to its contract.
class UiAsyncApi
{
    Microsoft::WRL::ComPtr<IUnknown> api_;
public:
    HRESULT Open() noexcept
    {
        if (!EnsureReal()) return E_NOTIMPL;
        const auto query = GetRealQueryApi();
        if (!query) return E_NOTIMPL;
        void* obj = nullptr;
        const HRESULT hr = query(kIidAsyncApi, kIidAsyncApi, &obj);
        if (FAILED(hr)) return hr;
        if (!obj) return E_UNEXPECTED;
        api_.Attach(static_cast<IUnknown*>(obj));
        return S_OK;
    }

    template<class R, class... Args>
    R Call(std::size_t offset, Args... args) const noexcept
    {
        using Fn = R(WINAPI*)(IUnknown*, Args...);
        const auto vt = *reinterpret_cast<void***>(api_.Get());
        return reinterpret_cast<Fn>(vt[offset / sizeof(void*)])(api_.Get(), args...);
    }
};

bool AbortUi() noexcept { return Enabled(L"PC_COMPAT_XGR_UI_ABORT"); }

HRESULT CompleteStatus(XAsyncBlock* block, HRESULT status = S_OK) noexcept
{
    if (!block) return E_INVALIDARG;
    if (AbortUi()) return E_ABORT; // Begin rejected; no callback is owed.
    return ScheduleAsyncCompletion(reinterpret_cast<XAsyncBlockLayout*>(block), status);
}

HRESULT StatusResult(StubObject*, XAsyncBlock* block) noexcept
{
    if (!block) return E_INVALIDARG;
    UiAsyncApi api;
    const HRESULT hr = api.Open();
    if (FAILED(hr)) return hr;
    const HRESULT status = api.Call<HRESULT>(0x18, block, false);
    if (FAILED(status)) return status;
    // A data-producing operation cannot be mistaken for a no-output UI call.
    // Native status-only completions release their state immediately, so a
    // size query may itself be unavailable after successful completion.
    std::size_t size = 0;
    if (SUCCEEDED(api.Call<HRESULT>(0x20, block, &size)) && size != 0)
        return E_INVALIDARG;
    return status;
}

// Constant, immutable payloads require no allocation or special failure cleanup.
// Native XAsync copies them only for the matching operation's GetResult.
template<class T>
HRESULT CALLBACK PayloadProvider(XAsyncOp op, const XAsyncProviderData* data) noexcept
{
    switch (op) {
    case XAsyncOp::Begin:
    case XAsyncOp::Cleanup:
    case XAsyncOp::Cancel:
        return S_OK;
    case XAsyncOp::GetResult:
        if (data->bufferSize < sizeof(T)) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        std::memcpy(data->buffer, data->context, sizeof(T));
        return S_OK;
    default:
        return E_NOTIMPL;
    }
}

template<class T>
HRESULT CompletePayload(XAsyncBlock* block, const T& payload, const char* name) noexcept
{
    if (!block) return E_INVALIDARG;
    if (AbortUi()) return E_ABORT;
    UiAsyncApi api;
    const HRESULT queryHr = api.Open();
    if (FAILED(queryHr)) return queryHr;
    auto* provider = static_cast<XAsyncProvider*>(&PayloadProvider<T>);
    const auto identity = reinterpret_cast<const void*>(provider);
    // Only static payloads are supplied by the callers below.
    const HRESULT hr = api.Call<HRESULT>(0x38, block,
        static_cast<void*>(const_cast<T*>(&payload)), identity, name, provider);
    if (FAILED(hr)) return hr;
    api.Call<void>(0x50, block, HRESULT{S_OK}, sizeof(T));
    return S_OK;
}

template<class T>
HRESULT GetPayload(XAsyncBlock* block, T* payload) noexcept
{
    if (!block) return E_INVALIDARG;
    UiAsyncApi api;
    const HRESULT hr = api.Open();
    if (FAILED(hr)) return hr;
    // The three headless payload types have distinct sizes. Reject a wrong
    // Result entry before invoking the native, consuming GetResult operation.
    std::size_t size = 0;
    const HRESULT sizeHr = api.Call<HRESULT>(0x20, block, &size);
    if (FAILED(sizeHr)) return sizeHr;
    if (size != sizeof(T)) return E_INVALIDARG;
    return api.Call<HRESULT>(0x58, block,
        reinterpret_cast<const void*>(&PayloadProvider<T>), sizeof(T),
        static_cast<void*>(payload), static_cast<std::size_t*>(nullptr));
}

template<class T>
HRESULT CheckPayloadSize(XAsyncBlock* block) noexcept
{
    if (!block) return E_INVALIDARG;
    UiAsyncApi api;
    const HRESULT hr = api.Open();
    if (FAILED(hr)) return hr;
    std::size_t size = 0;
    const HRESULT result = api.Call<HRESULT>(0x20, block, &size);
    if (FAILED(result)) return result;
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
    if (min) return CompleteStatus(block, E_ABORT);
    return CompletePayload(block, kEmptyPicker, "GameUiPlayerPicker");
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
