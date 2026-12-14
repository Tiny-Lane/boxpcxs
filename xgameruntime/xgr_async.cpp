#include "xgr_internal.h"

#include <utility>
#include <atomic>
#include <new>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <XAsyncProvider.h>
#include <wrl/client.h>

namespace xgr {

namespace {

// Slot signatures on x64 all take the object in RCX; the remaining argument
// registers are untouched, so a variadic no-op preserves them for tracing.
std::uint64_t WINAPI StubNoop(StubObject*, std::uint64_t, std::uint64_t, std::uint64_t)
{
    return static_cast<std::uint64_t>(static_cast<std::uint32_t>(E_NOTIMPL));
}

template <std::size_t Slot>
std::uint64_t WINAPI StubTracedNoop(StubObject* self, std::uint64_t a1, std::uint64_t a2,
                                    std::uint64_t a3)
{
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("stub call tag=%s slot=0x%zX a1=%llX a2=%llX a3=%llX",
                  self && self->tag ? self->tag : "?", Slot * sizeof(void*),
                  static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
                  static_cast<unsigned long long>(a3));
        }
    }
    return static_cast<std::uint64_t>(static_cast<std::uint32_t>(E_NOTIMPL));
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

// Native IAsyncImpl1 ABI verified against the 261000 xgameruntime.lib
// XAsyncBegin/XAsyncSchedule/XAsyncComplete/XAsyncGetResult wrappers.
using BeginFn = HRESULT(WINAPI*)(IUnknown*, XAsyncBlock*, void*, const void*,
                                  const char*, XAsyncProvider*);
using ScheduleFn = HRESULT(WINAPI*)(IUnknown*, XAsyncBlock*, std::uint32_t);
using CompleteFn = void(WINAPI*)(IUnknown*, XAsyncBlock*, HRESULT, std::size_t);
using StatusFn = HRESULT(WINAPI*)(IUnknown*, XAsyncBlock*, bool);
using GetResultFn = HRESULT(WINAPI*)(IUnknown*, XAsyncBlock*, const void*,
                                      std::size_t, void*, std::size_t*);

template <typename Fn>
Fn AsyncSlot(IUnknown* api, std::size_t offset) noexcept
{
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(api))[offset / sizeof(void*)]);
}

// Native GetResult on an uninitialized or already-cleaned zero-payload
// block can return S_OK. Keep bounded authorization metadata (no payload or
// handle) for exactly one operation generation per block. Native Cleanup
// owns all payload lifetimes. Status-only tokens survive Cleanup solely for
// the optional typed Result call and are replaced on successful block reuse.
constexpr std::size_t kMaxLocalAsyncContexts = 4096;
std::atomic<unsigned> g_liveLocalAsyncContexts{0};

struct LocalRegistration
{
    const void* identity{};
    std::uint64_t generation{};
    HRESULT status{E_PENDING};
    std::size_t bytes{};
    bool trackResult{};
    bool consuming{};
};

struct LocalRegistrations
{
    std::mutex mutex;
    std::unordered_map<XAsyncBlock*, LocalRegistration> records;
    std::uint64_t nextGeneration{1};
};

LocalRegistrations& Registrations()
{
    static auto* value = new LocalRegistrations();
    return *value;
}

HRESULT ReserveRegistration(XAsyncBlock* block, const void* identity, bool trackResult,
                            std::uint64_t& generation,
                            std::optional<LocalRegistration>& previous) noexcept
{
    try {
        auto& state = Registrations();
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = state.records.find(block);
        if (it != state.records.end()) {
            // Do not overwrite live work, a payload, or an active Result.
            if (it->second.status == E_PENDING || it->second.bytes || it->second.consuming)
                return E_INVALIDARG;
            previous = it->second;
        } else if (state.records.size() >= kMaxLocalAsyncContexts) {
            return E_OUTOFMEMORY;
        }
        generation = state.nextGeneration++;
        state.records.insert_or_assign(block, LocalRegistration{
            identity, generation, E_PENDING, 0, trackResult, false});
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

void RollbackRegistration(XAsyncBlock* block, std::uint64_t generation,
                          const std::optional<LocalRegistration>& previous) noexcept
{
    auto& state = Registrations();
    std::lock_guard<std::mutex> lock(state.mutex);
    auto it = state.records.find(block);
    if (it != state.records.end() && it->second.generation != generation) return;
    if (previous) {
        if (it != state.records.end()) it->second = *previous;
        else {
            // A failed native Begin may have called Cleanup. Restoring an
            // old zero-payload token is best-effort only under allocation failure.
            try { state.records.emplace(block, *previous); } catch (...) {}
        }
    } else if (it != state.records.end()) {
        state.records.erase(it);
    }
}

void RecordCompletion(XAsyncBlock* block, std::uint64_t generation,
                      HRESULT hr, std::size_t bytes) noexcept
{
    auto& state = Registrations();
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.records.find(block);
    if (it != state.records.end() && it->second.generation == generation) {
        it->second.status = hr;
        it->second.bytes = SUCCEEDED(hr) ? bytes : 0;
    }
}

void RecordCleanup(XAsyncBlock* block, std::uint64_t generation) noexcept
{
    auto& state = Registrations();
    std::lock_guard<std::mutex> lock(state.mutex);
    const auto it = state.records.find(block);
    if (it == state.records.end() || it->second.generation != generation) return;
    // Status-only callers need not retrieve a result to free native work.
    // Keep only a small authorization token until Result/reuse.
    if (!it->second.trackResult || it->second.bytes || it->second.status == E_PENDING)
        state.records.erase(it);
}

enum class LocalAsyncPhase : unsigned { Pending, Running, Finished };

struct NativeLocalAsyncContext
{
    Microsoft::WRL::ComPtr<IUnknown> api;
    std::unique_ptr<LocalAsyncOperation> operation;
    XAsyncBlock* block;
    std::uint64_t generation;
    // Caller reference + native provider reference. Keep the caller alive
    // through Begin/Schedule, even if Cleanup is invoked synchronously.
    std::atomic<unsigned> refs{2};
    std::atomic<bool> providerReleased{false};
    std::atomic<LocalAsyncPhase> phase{LocalAsyncPhase::Pending};

    NativeLocalAsyncContext(Microsoft::WRL::ComPtr<IUnknown>&& nativeApi,
                            std::unique_ptr<LocalAsyncOperation>&& work,
                            XAsyncBlock* asyncBlock, std::uint64_t operationGeneration) noexcept
        : api(std::move(nativeApi)), operation(std::move(work)),
          block(asyncBlock), generation(operationGeneration) {}
    ~NativeLocalAsyncContext() { g_liveLocalAsyncContexts.fetch_sub(1); }

    void AddRef() noexcept { refs.fetch_add(1, std::memory_order_relaxed); }
    void Release() noexcept
    {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
    }
    void ReleaseProvider() noexcept
    {
        if (!providerReleased.exchange(true, std::memory_order_acq_rel)) Release();
    }
    void Complete(HRESULT hr, std::size_t bytes) noexcept
    {
        if (hr == E_PENDING) hr = E_UNEXPECTED;
        if (FAILED(hr)) bytes = 0;
        if (!bytes) operation.reset();
        RecordCompletion(block, generation, hr, bytes);
        AsyncSlot<CompleteFn>(api.Get(), 0x50)(api.Get(), block, hr, bytes);
    }
    void FailPending(HRESULT hr) noexcept
    {
        auto expected = LocalAsyncPhase::Pending;
        if (phase.compare_exchange_strong(expected, LocalAsyncPhase::Finished))
            Complete(hr, 0);
    }
    void Run() noexcept
    {
        auto expected = LocalAsyncPhase::Pending;
        if (!phase.compare_exchange_strong(expected, LocalAsyncPhase::Running)) return;
        std::size_t bytes = 0;
        HRESULT hr = E_FAIL;
        try {
            hr = operation->Run(bytes);
        } catch (const std::bad_alloc&) {
            hr = E_OUTOFMEMORY;
        } catch (...) {
            hr = E_FAIL;
        }
        // Cancellation before this work starts is guaranteed to be side-effect
        // free. Once a filesystem transaction starts it is not interruptible.
        phase.store(LocalAsyncPhase::Finished, std::memory_order_release);
        Complete(hr, bytes);
    }
};

HRESULT CALLBACK TypedLocalProvider(XAsyncOp op, const XAsyncProviderData* data) noexcept
{
    auto* ctx = static_cast<NativeLocalAsyncContext*>(data->context);
    ctx->AddRef();
    struct RefGuard {
        NativeLocalAsyncContext* context;
        ~RefGuard() { context->Release(); }
    } guard{ctx};
    switch (op) {
    case XAsyncOp::Begin:
        return S_OK;
    case XAsyncOp::DoWork:
        ctx->Run();
        return E_PENDING; // Completion was explicitly published above.
    case XAsyncOp::Cancel:
        ctx->FailPending(E_ABORT);
        return S_OK;
    case XAsyncOp::GetResult:
        try {
            return ctx->operation ?
                ctx->operation->GetResult(data->buffer, data->bufferSize) : E_INVALIDARG;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    case XAsyncOp::Cleanup:
        RecordCleanup(ctx->block, ctx->generation);
        ctx->ReleaseProvider();
        return S_OK;
    }
    return E_INVALIDARG;
}

HRESULT StartLocalAsyncOperationImpl(XAsyncBlockLayout* async, const void* identity,
                                     const char* identityName,
                                     std::unique_ptr<LocalAsyncOperation> operation,
                                     bool scheduleWork, bool trackResult) noexcept
{
    if (!async || !identity || !operation) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IUnknown> api;
    const HRESULT queryHr = GetRealAsyncApi(api);
    if (FAILED(queryHr)) return queryHr;
    unsigned live = g_liveLocalAsyncContexts.load(std::memory_order_relaxed);
    do {
        if (live >= kMaxLocalAsyncContexts) return E_OUTOFMEMORY;
    } while (!g_liveLocalAsyncContexts.compare_exchange_weak(live, live + 1));
    auto* block = reinterpret_cast<XAsyncBlock*>(async);
    std::optional<LocalRegistration> previous;
    std::uint64_t generation = 0;
    const HRESULT reserveHr = ReserveRegistration(block, identity, trackResult, generation, previous);
    if (FAILED(reserveHr)) {
        g_liveLocalAsyncContexts.fetch_sub(1);
        return reserveHr;
    }
    auto* context = new (std::nothrow) NativeLocalAsyncContext(
        std::move(api), std::move(operation), block, generation);
    if (!context) {
        RollbackRegistration(block, generation, previous);
        g_liveLocalAsyncContexts.fetch_sub(1);
        return E_OUTOFMEMORY;
    }
    auto* native = context->api.Get();
    const HRESULT hr = AsyncSlot<BeginFn>(native, 0x38)(native, block, context,
        identity, identityName, &TypedLocalProvider);
    if (FAILED(hr)) {
        RollbackRegistration(block, generation, previous);
        // A native Begin failure may already have delivered Cleanup.
        context->ReleaseProvider();
        context->Release();
        return hr;
    }
    if (scheduleWork) {
        if (context->phase.load() == LocalAsyncPhase::Pending) {
            const HRESULT scheduleHr = AsyncSlot<ScheduleFn>(native, 0x48)(native, block, 0);
            if (FAILED(scheduleHr)) context->FailPending(scheduleHr);
        }
    } else {
        context->Run();
    }
    context->Release();
    return S_OK;
}

struct StatusOnlyOperation final : LocalAsyncOperation
{
    HRESULT status;
    std::size_t bytes;
    StatusOnlyOperation(HRESULT hr, std::size_t size) noexcept : status(hr), bytes(size) {}
    HRESULT Run(std::size_t& resultSize) override {
        resultSize = bytes;
        return status;
    }
    HRESULT GetResult(void*, std::size_t) override { return E_NOTIMPL; }
};

} // namespace

HRESULT StartLocalAsyncOperation(XAsyncBlockLayout* async, const void* identity,
                                 const char* identityName,
                                 std::unique_ptr<LocalAsyncOperation> operation,
                                 bool scheduleWork) noexcept
{
    return StartLocalAsyncOperationImpl(async, identity, identityName, std::move(operation),
        scheduleWork, true);
}

HRESULT GetLocalAsyncResult(XAsyncBlockLayout* async, const void* identity,
                            std::size_t bufferSize, void* buffer,
                            std::size_t* bufferUsed) noexcept
{
    if (bufferUsed) *bufferUsed = 0;
    if (!async || !identity || (bufferSize != 0 && !buffer)) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IUnknown> api;
    const HRESULT queryHr = GetRealAsyncApi(api);
    if (FAILED(queryHr)) return queryHr;
    auto* block = reinterpret_cast<XAsyncBlock*>(async);
    auto& state = Registrations();
    LocalRegistration record;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = state.records.find(block);
        if (it == state.records.end() || !it->second.trackResult ||
            it->second.identity != identity || it->second.consuming)
            return E_INVALIDARG;
        if (it->second.status == E_PENDING) return E_PENDING;
        if (it->second.bytes > bufferSize)
            return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        it->second.consuming = true;
        record = it->second;
    }

    std::size_t used = 0;
    HRESULT hr = AsyncSlot<StatusFn>(api.Get(), 0x18)(api.Get(), block, false);
    bool consume = false;
    if (hr == record.status) {
        if (record.bytes) {
            hr = AsyncSlot<GetResultFn>(api.Get(), 0x58)(api.Get(), block, identity,
                bufferSize, buffer, &used);
            if (SUCCEEDED(hr)) {
                if (used != record.bytes) hr = E_UNEXPECTED;
                consume = true;
            }
        } else {
            // SDK zero-payload operations use native status and have no
            // GetResult provider callback. Enforce one typed consumption.
            consume = true;
        }
    } else if (hr != E_PENDING) {
        hr = E_INVALIDARG; // External reuse or mismatched native generation.
        consume = true;
    }
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = state.records.find(block);
        if (it != state.records.end() && it->second.generation == record.generation) {
            if (consume) state.records.erase(it);
            else it->second.consuming = false;
        }
    }
    if (SUCCEEDED(hr) && bufferUsed) *bufferUsed = used;
    return hr;
}

HRESULT GetLocalAsyncResultSize(XAsyncBlockLayout* async, const void* identity,
                                std::size_t* resultSize) noexcept
{
    if (!resultSize) return E_POINTER;
    *resultSize = 0;
    if (!async || !identity) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IUnknown> api;
    const HRESULT queryHr = GetRealAsyncApi(api);
    if (FAILED(queryHr)) return queryHr;
    auto* block = reinterpret_cast<XAsyncBlock*>(async);
    auto& state = Registrations();
    LocalRegistration record;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = state.records.find(block);
        if (it == state.records.end() || !it->second.trackResult ||
            it->second.identity != identity || it->second.consuming)
            return E_INVALIDARG;
        record = it->second;
    }
    const HRESULT hr = AsyncSlot<StatusFn>(api.Get(), 0x18)(api.Get(), block, false);
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = state.records.find(block);
        if (it == state.records.end() || it->second.generation != record.generation ||
            it->second.consuming)
            return E_INVALIDARG;
        if (hr == E_PENDING || it->second.status == E_PENDING) return E_PENDING;
        if (hr != it->second.status) return E_INVALIDARG;
        if (SUCCEEDED(hr)) *resultSize = it->second.bytes;
    }
    return hr;
}

HRESULT GetLocalAsyncStatusOnly(XAsyncBlockLayout* async) noexcept
{
    if (!async) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IUnknown> api;
    const HRESULT queryHr = GetRealAsyncApi(api);
    if (FAILED(queryHr)) return queryHr;
    auto* block = reinterpret_cast<XAsyncBlock*>(async);
    // Do not mistake a typed local result for a legacy status-only operation.
    {
        auto& state = Registrations();
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto it = state.records.find(block);
        if (it != state.records.end() && it->second.trackResult)
            return E_INVALIDARG;
    }
    const HRESULT status = AsyncSlot<StatusFn>(api.Get(), 0x18)(api.Get(), block, false);
    if (FAILED(status)) return status;
    using SizeFn = HRESULT(WINAPI*)(IUnknown*, XAsyncBlock*, std::size_t*);
    std::size_t size = 0;
    if (SUCCEEDED(AsyncSlot<SizeFn>(api.Get(), 0x20)(api.Get(), block, &size)) && size)
        return E_INVALIDARG;
    return status;
}

HRESULT StartLocalStatusOperation(XAsyncBlockLayout* async, const char* identity) noexcept
{
    auto op = std::unique_ptr<StatusOnlyOperation>(new (std::nothrow) StatusOnlyOperation(S_OK, 0));
    if (!op) return E_OUTOFMEMORY;
    return StartLocalAsyncOperation(async, identity, identity, std::move(op), false);
}

HRESULT ScheduleAsyncCompletion(XAsyncBlockLayout* async, HRESULT resultHr,
                                std::size_t resultSize) noexcept
{
    // Existing status-only user/service mocks preserve their immediate
    // native completion semantics while sharing registration/generation rules.
    static constexpr char identity[] = "pc_compat_async";
    auto op = std::unique_ptr<LocalAsyncOperation>(
        new (std::nothrow) StatusOnlyOperation(resultHr, resultSize));
    if (!op) return E_OUTOFMEMORY;
    return StartLocalAsyncOperationImpl(async, identity, identity, std::move(op), false, false);
}

// SDK 261000 XTaskQueueDuplicateHandle / CloseHandle wrappers.
HRESULT DuplicateTaskQueue(void* queue, void** copy) noexcept
{
    Microsoft::WRL::ComPtr<IUnknown> api;
    const HRESULT hr = GetRealAsyncApi(api);
    if (FAILED(hr)) return hr;
    using Duplicate = HRESULT(WINAPI*)(IUnknown*, void*, void**);
    return AsyncSlot<Duplicate>(api.Get(), 0x78)(api.Get(), queue, copy);
}

void CloseTaskQueue(void* queue) noexcept
{
    Microsoft::WRL::ComPtr<IUnknown> api;
    if (queue && SUCCEEDED(GetRealAsyncApi(api))) {
        using Close = void(WINAPI*)(IUnknown*, void*);
        AsyncSlot<Close>(api.Get(), 0x88)(api.Get(), queue);
    }
}

HRESULT SubmitTaskQueueCallback(void* queue, void* context,
                                void(CALLBACK* callback)(void*, bool)) noexcept
{
    if (!queue || !callback) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IUnknown> api;
    const HRESULT queryHr = GetRealAsyncApi(api);
    if (FAILED(queryHr)) return queryHr;
    // SDK 261000 XTaskQueueSubmitCallback wrapper dispatches IAsyncApi slot
    // 0x90 with (queue, port, context, callback). XTaskQueuePort::Completion
    // is 1 (Work is 0); event callbacks are completions of platform work.
    using SubmitFn = HRESULT(WINAPI*)(IUnknown*, void*, std::uint32_t, void*, void*);
    return AsyncSlot<SubmitFn>(api.Get(), 0x90)(
        api.Get(), queue, 1, context, reinterpret_cast<void*>(callback));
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
