#include "xgr_internal.h"
#include "../common/runtime_context.h"

#include <utility>
#include <XAsyncProvider.h>
#include <wrl/client.h>

namespace xgr {

namespace {

// The real runtime owns XAsync state, queue dispatch and completion.
// Generic local operations provide status only. Their specialized Result
// methods retrieve their own payloads; do not manufacture a generic buffer.
HRESULT CALLBACK LocalCompletionProvider(XAsyncOp op, const XAsyncProviderData*) noexcept
{
    switch (op) {
    case XAsyncOp::Begin:
    case XAsyncOp::Cleanup:
    case XAsyncOp::Cancel:
        return S_OK;
    case XAsyncOp::GetResult:
    case XAsyncOp::DoWork:
        return E_NOTIMPL;
    }
    return E_INVALIDARG;
}

// Slot signatures on x64 all take the object in RCX; the remaining argument
// registers are untouched, so a variadic no-op preserves them for tracing.
std::uint64_t WINAPI StubNoop(StubObject*, std::uint64_t, std::uint64_t, std::uint64_t)
{
    return S_OK;
}

template <std::size_t Slot>
std::uint64_t WINAPI StubTracedNoop(StubObject* self, std::uint64_t a1, std::uint64_t a2,
                                    std::uint64_t a3)
{
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("stub call tag=%s slot=0x%zX a1=%llX a2=%llX a3=%llX",
                  self && self->tag ? self->tag : "?", Slot * sizeof(void*),
                  static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
                  static_cast<unsigned long long>(a3));
        }
    }
    return S_OK;
}

bool UiAbortEnabled() noexcept
{
    return Enabled(L"PC_COMPAT_XGR_UI_ABORT");
}

// Distinguish title callbacks from unrelated argument data using the actual mapped image.
bool LooksLikeAsyncBlock(const void* candidate) noexcept
{
    if (!candidate || candidate == &g_fakeUser || IsGameSaveHandle(candidate)) {
        return false;
    }
    const auto image = pc_compat::runtime_context::TitleImageRange();
    if (!image) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(candidate, &mbi, sizeof(mbi)) != sizeof(mbi)) {
        return false;
    }
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        return false;
    }
    const auto* async = static_cast<const XAsyncBlockLayout*>(candidate);
    const auto address = reinterpret_cast<std::uintptr_t>(candidate);
    if (address + sizeof(XAsyncBlockLayout) >
        reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
        return false;
    }
    const auto callback = reinterpret_cast<std::uintptr_t>(async->callback);
    return image.Contains(callback);
}

// Mock UI completion uses native XAsync state; no time-based suppression cache.
std::uint64_t CompleteUiCall(const char* tag, std::size_t slot, std::uint64_t a1,
                             std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
                             bool verbose) noexcept
{
    if (UiAbortEnabled()) return static_cast<std::uint64_t>(E_ABORT);
    const std::uint64_t args[]{a1, a2, a3, a4};
    for (const auto arg : args) {
        if (!LooksLikeAsyncBlock(reinterpret_cast<const void*>(arg))) continue;
        const HRESULT hr = ScheduleAsyncCompletion(reinterpret_cast<XAsyncBlockLayout*>(arg));
        if (verbose) Trace("UI mock tag=%s slot=0x%zX completion=0x%08lX",
                           tag, slot, static_cast<unsigned long>(hr));
        return static_cast<std::uint64_t>(hr);
    }
    return S_OK;
}

template <std::size_t Slot>
std::uint64_t WINAPI UiTracedStub(StubObject* self, std::uint64_t a1, std::uint64_t a2,
                                  std::uint64_t a3, std::uint64_t a4)
{
    bool verbose = false;
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        static volatile LONG s_hits = 0;
        verbose = InterlockedIncrement(&s_hits) <= 16;
    }
    return CompleteUiCall(self && self->tag ? self->tag : "?", Slot * sizeof(void*), a1, a2, a3,
                          a4, verbose);
}

HRESULT WINAPI StubQueryInterface(StubObject* self, const GUID* riid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!riid) {
        return E_INVALIDARG;
    }
    if (!SameGuid(*riid, self->iid) && !SameGuid(*riid, __uuidof(IUnknown))) {
        return E_NOINTERFACE;
    }
    InterlockedIncrement(&self->refs);
    *out = self;
    return S_OK;
}

ULONG WINAPI StubAddRef(StubObject* self)
{
    return static_cast<ULONG>(InterlockedIncrement(&self->refs));
}

ULONG WINAPI StubRelease(StubObject* self)
{
    const ULONG remaining = static_cast<ULONG>(InterlockedDecrement(&self->refs));
    if (remaining == 0) {
        HeapFree(GetProcessHeap(), 0, self);
    }
    return remaining;
}

template <std::size_t... Is>
void FillTracedSlots(void** slots, std::index_sequence<Is...>) noexcept
{
    ((slots[Is] = reinterpret_cast<void*>(&StubTracedNoop<Is>)), ...);
}

template <std::size_t... Is>
void FillUiSlots(void** slots, std::index_sequence<Is...>) noexcept
{
    ((slots[Is] = reinterpret_cast<void*>(&UiTracedStub<Is>)), ...);
}

HRESULT GetRealAsyncApi(Microsoft::WRL::ComPtr<IUnknown>& api) noexcept
{
    if (!EnsureReal()) return E_NOTIMPL;
    const auto realQuery = GetRealQueryApi();
    if (!realQuery) return E_NOTIMPL;
    void* obj = nullptr;
    const HRESULT hr = realQuery(kIidAsyncApi, kIidAsyncApi, &obj);
    if (FAILED(hr)) return hr;
    if (!obj) return E_UNEXPECTED;
    api.Attach(static_cast<IUnknown*>(obj));
    return S_OK;
}

} // namespace

HRESULT ScheduleAsyncCompletion(XAsyncBlockLayout* async, HRESULT resultHr,
                                std::size_t resultSize) noexcept
{
    if (!async) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IUnknown> api;
    const HRESULT queryHr = GetRealAsyncApi(api);
    if (FAILED(queryHr)) return queryHr;
    // Confirmed SDK 261000 IAsyncImpl1 vtable slots.
    using BeginFn = HRESULT(WINAPI*)(IUnknown*, XAsyncBlock*, void*, const void*,
                                      const char*, XAsyncProvider*);
    using CompleteFn = void(WINAPI*)(IUnknown*, XAsyncBlock*, HRESULT, std::size_t);
    auto** vt = *reinterpret_cast<void***>(api.Get());
    const auto begin = reinterpret_cast<BeginFn>(vt[0x38 / sizeof(void*)]);
    const auto complete = reinterpret_cast<CompleteFn>(vt[0x50 / sizeof(void*)]);
    auto* block = reinterpret_cast<XAsyncBlock*>(async);
    const HRESULT hr = begin(api.Get(), block, nullptr,
        reinterpret_cast<const void*>(&LocalCompletionProvider),
        "pc_compat_async", &LocalCompletionProvider);
    // A failed Begin must never be converted to an out-of-band callback.
    if (FAILED(hr)) return hr;
    complete(api.Get(), block, resultHr, resultSize);
    return S_OK;
}

void** AllocateTracedVtable() noexcept
{
    auto* slots = static_cast<void**>(
        VirtualAlloc(nullptr, kStubSlots * sizeof(void*), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!slots) {
        return nullptr;
    }
    FillTracedSlots(slots, std::make_index_sequence<kTracedSlots>{});
    for (std::size_t i = kTracedSlots; i < kStubSlots; ++i) {
        slots[i] = reinterpret_cast<void*>(&StubNoop);
    }
    slots[0] = reinterpret_cast<void*>(&StubQueryInterface);
    slots[1] = reinterpret_cast<void*>(&StubAddRef);
    slots[2] = reinterpret_cast<void*>(&StubRelease);
    return slots;
}

void** AllocateUiVtable() noexcept
{
    auto** slots = AllocateTracedVtable();
    if (!slots) return nullptr;
    // Keep the corrected COM slots; only replace the compatibility service slots.
    FillUiSlots(slots, std::make_index_sequence<kTracedSlots>{});
    for (std::size_t i = kTracedSlots; i < kStubSlots; ++i)
        slots[i] = reinterpret_cast<void*>(&UiTracedStub<kTracedSlots>);
    slots[0] = reinterpret_cast<void*>(&StubQueryInterface);
    slots[1] = reinterpret_cast<void*>(&StubAddRef);
    slots[2] = reinterpret_cast<void*>(&StubRelease);
    return slots;
}

void** UiVtable() noexcept
{
    static void** table = []() noexcept {
        auto** slots = AllocateUiVtable();
        if (slots) FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

void** StubVtable() noexcept
{
    static void** table = []() noexcept {
        auto** slots = AllocateTracedVtable();
        if (slots) FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

void FinalizeReadOnlyVtable(void** slots) noexcept
{
    DWORD previous = 0;
    VirtualProtect(slots, kStubSlots * sizeof(void*), PAGE_READONLY, &previous);
}

} // namespace xgr
