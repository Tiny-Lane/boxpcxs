#include "xgr_internal.h"

#include <utility>

namespace xgr {

namespace {

// ---------------------------------------------------------------------------
// Async block completion (uses real XTaskQueueSubmitDelayedCallback when
// available so manual/threadpool queues execute callbacks on their expected
// port, with a Win32 threadpool fallback).
// ---------------------------------------------------------------------------

void WINAPI TaskQueueAsyncTrampoline(void* context, bool canceled)
{
    if (canceled || !context) {
        return;
    }
    auto* async = static_cast<XAsyncBlockLayout*>(context);
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
        Trace("TaskQueueAsyncTrampoline fire async=%p cb=%p", static_cast<void*>(async),
              reinterpret_cast<void*>(async->callback));
    }
    if (async->callback) {
        async->callback(async);
    }
}

DWORD WINAPI WorkItemAsyncTrampoline(void* context)
{
    auto* async = static_cast<XAsyncBlockLayout*>(context);
    if (async && async->callback) {
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            Trace("WorkItemAsyncTrampoline fire async=%p cb=%p", static_cast<void*>(async),
                  reinterpret_cast<void*>(async->callback));
        }
        async->callback(async);
    }
    return 0;
}

HRESULT CALLBACK NoopAsyncProvider(std::uint32_t /*op*/, const void* /*data*/) noexcept
{
    return S_OK;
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

// ---------------------------------------------------------------------------
// GameUI / GameSave: complete instead of aborting.
//
// The title awaits every XGameUiShow* / XGameSave* call through an XAsyncBlock
// and treats E_ABORT as "no console UI", which drops it straight back onto the
// sign-in path. Answer S_OK and, when the block is real, deliver the completion
// callback so the await converges on its own.
//
// The block is recognised structurally (committed memory, callback inside the
// title image) and skipped when it is the fake user handle, so synchronous
// slots that take the user first are not mistaken for async calls.
// PC_COMPAT_XGR_UI_ABORT=1 restores the blanket E_ABORT behaviour.
// ---------------------------------------------------------------------------

bool UiAbortEnabled() noexcept
{
    return Enabled(L"PC_COMPAT_XGR_UI_ABORT");
}

// Image range of the title, so a completion pointer can be told apart from
// stray data handed over in the argument registers.
void* MainImageRange(std::size_t* size) noexcept
{
    static void* s_base = nullptr;
    static std::size_t s_size = 0;
    if (!s_base) {
        auto* image = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
        if (image) {
            const auto lfanew = *reinterpret_cast<const std::uint32_t*>(image + 0x3C);
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + lfanew);
            s_base = image;
            s_size = nt->OptionalHeader.SizeOfImage;
        }
    }
    if (size) {
        *size = s_size;
    }
    return s_base;
}

bool LooksLikeAsyncBlock(const void* candidate) noexcept
{
    if (!candidate || candidate == &g_fakeUser || IsGameSaveHandle(candidate)) {
        return false;
    }
    std::size_t imageSize = 0;
    const auto* imageBase = static_cast<const std::uint8_t*>(MainImageRange(&imageSize));
    if (!imageBase || imageSize == 0) {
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
    const auto base = reinterpret_cast<std::uintptr_t>(imageBase);
    return callback >= base && callback < base + imageSize;
}

// The completed block is still handed to the matching ...Result call; remember
// recent ones so a callback is not delivered twice for a single call.
bool AlreadyCompleted(const void* block) noexcept
{
    constexpr std::size_t kSlots = 8;
    constexpr std::uint64_t kWindowMs = 500;
    static void* s_blocks[kSlots]{};
    static std::uint64_t s_stamps[kSlots]{};
    static std::size_t s_next = 0;
    const std::uint64_t now = GetTickCount64();
    for (std::size_t i = 0; i < kSlots; ++i) {
        if (s_blocks[i] == block && now - s_stamps[i] < kWindowMs) {
            return true;
        }
    }
    s_blocks[s_next] = const_cast<void*>(block);
    s_stamps[s_next] = now;
    s_next = (s_next + 1) % kSlots;
    return false;
}

std::uint64_t CompleteUiCall(const char* tag, std::size_t slot, std::uint64_t a1,
                             std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
                             bool verbose) noexcept
{
    if (UiAbortEnabled()) {
        if (verbose) {
            Trace("blocked UI/Save stub tag=%s slot=0x%zX -> E_ABORT", tag, slot);
        }
        return static_cast<std::uint64_t>(E_ABORT);
    }
    // Check the first four arguments structurally (callback inside main image)
    // so async calls whose XAsyncBlock sits in arg 3 or arg 4 are not missed.
    void* async = nullptr;
    const std::uint64_t args[4]{a1, a2, a3, a4};
    for (std::uint64_t arg : args) {
        if (LooksLikeAsyncBlock(reinterpret_cast<const void*>(arg))) {
            async = reinterpret_cast<void*>(arg);
            break;
        }
    }
    if (verbose) {
        Trace("UI/Save stub tag=%s slot=0x%zX async=%p%s -> S_OK", tag, slot, async,
              async ? "" : " (sync)");
    }
    if (async && !AlreadyCompleted(async)) {
        const HRESULT hr = ScheduleAsyncCompletion(static_cast<XAsyncBlockLayout*>(async));
        if (FAILED(hr) && verbose) {
            Trace("UI/Save completion failed tag=%s slot=0x%zX -> 0x%08lX", tag, slot,
                  static_cast<unsigned long>(hr));
        }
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

std::uint64_t WINAPI StubQueryInterface(StubObject* self, const GUID* /*riid*/, void** out)
{
    if (out) {
        *out = self;
    }
    self->refs++;
    return S_OK;
}

std::uint64_t WINAPI StubAddRef(StubObject* self)
{
    return static_cast<std::uint64_t>(++self->refs);
}

std::uint64_t WINAPI StubRelease(StubObject* self)
{
    return static_cast<std::uint64_t>(--self->refs);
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

} // namespace

void* GetRealAsyncApi() noexcept
{
    static void* s_asyncApi = []() noexcept -> void* {
        if (!EnsureReal()) {
            return nullptr;
        }
        FARPROC realQuery = GetRealQueryApi();
        if (!realQuery) {
            return nullptr;
        }
        void* obj = nullptr;
        const auto fn = reinterpret_cast<Fn4>(realQuery);
        const std::uint64_t hr = fn(
            reinterpret_cast<std::uint64_t>(&kIidAsyncApi),
            reinterpret_cast<std::uint64_t>(&kIidAsyncApi),
            reinterpret_cast<std::uint64_t>(&obj),
            0);
        if (static_cast<HRESULT>(hr) >= 0 && obj) {
            return obj;
        }
        return nullptr;
    }();
    return s_asyncApi;
}

HRESULT ScheduleAsyncCompletion(XAsyncBlockLayout* async, HRESULT resultHr,
                                std::size_t resultSize) noexcept
{
    if (!async) {
        return E_INVALIDARG;
    }
    void* api = GetRealAsyncApi();
    if (api) {
        using AsyncProviderFn = HRESULT(CALLBACK*)(std::uint32_t op, const void* data);
        using AsyncBeginFn = HRESULT(WINAPI*)(void* self, XAsyncBlockLayout* async, void* context,
                                              const void* identity, const char* identityName,
                                              AsyncProviderFn provider);
        using AsyncCompleteFn = void(WINAPI*)(void* self, XAsyncBlockLayout* async, HRESULT result,
                                              std::size_t requiredBufferSize);
        auto** vt = *reinterpret_cast<void***>(api);
        const auto beginFn = reinterpret_cast<AsyncBeginFn>(vt[0x38 / sizeof(void*)]);
        const auto completeFn = reinterpret_cast<AsyncCompleteFn>(vt[0x50 / sizeof(void*)]);
        const HRESULT beginHr =
            beginFn(api, async, async->context, reinterpret_cast<const void*>(&NoopAsyncProvider),
                    "pc_compat_async", &NoopAsyncProvider);
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32 || FAILED(beginHr)) {
                Trace("ScheduleAsyncCompletion XAsyncBegin/Complete async=%p queue=%p "
                      "hr=0x%08lX size=%zu -> 0x%08lX",
                      static_cast<void*>(async), async->queue,
                      static_cast<unsigned long>(resultHr), resultSize,
                      static_cast<unsigned long>(beginHr));
            }
        }
        if (SUCCEEDED(beginHr)) {
            completeFn(api, async, resultHr, resultSize);
            return S_OK;
        }
    }
    if (!async->callback) {
        return S_OK;
    }
    if (api && async->queue) {
        using SubmitFn = HRESULT(WINAPI*)(void* self, void* queue, std::uint32_t port,
                                          std::uint32_t delayMs, void* ctx,
                                          void(WINAPI* cb)(void*, bool));
        auto** vt = *reinterpret_cast<void***>(api);
        const auto submit = reinterpret_cast<SubmitFn>(vt[0x98 / sizeof(void*)]);
        const HRESULT hr = submit(api, async->queue, 1u, 0u, async, &TaskQueueAsyncTrampoline);
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            static volatile LONG s_hits = 0;
            if (InterlockedIncrement(&s_hits) <= 32 || FAILED(hr)) {
                Trace("ScheduleAsyncCompletion submit(0x98) queue=%p -> 0x%08lX", async->queue,
                      static_cast<unsigned long>(hr));
            }
        }
        if (SUCCEEDED(hr)) {
            return S_OK;
        }
    }
    if (QueueUserWorkItem(&WorkItemAsyncTrampoline, async, WT_EXECUTEDEFAULT)) {
        return S_OK;
    }
    return HRESULT_FROM_WIN32(GetLastError());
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
    auto* slots = static_cast<void**>(
        VirtualAlloc(nullptr, kStubSlots * sizeof(void*), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!slots) {
        return nullptr;
    }
    FillUiSlots(slots, std::make_index_sequence<kTracedSlots>{});
    for (std::size_t i = kTracedSlots; i < kStubSlots; ++i) {
        slots[i] = reinterpret_cast<void*>(&UiTracedStub<kTracedSlots>);
    }
    slots[0] = reinterpret_cast<void*>(&StubQueryInterface);
    slots[1] = reinterpret_cast<void*>(&StubAddRef);
    slots[2] = reinterpret_cast<void*>(&StubRelease);
    return slots;
}

void FinalizeReadOnlyVtable(void** slots) noexcept
{
    DWORD previous = 0;
    VirtualProtect(slots, kStubSlots * sizeof(void*), PAGE_READONLY, &previous);
}

void** StubVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

void** UiVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateUiVtable();
        if (!slots) {
            return nullptr;
        }
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

} // namespace xgr
