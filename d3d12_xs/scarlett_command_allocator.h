#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <charconv>
#include <cstdint>
#include <cwchar>
#include <memory>
#include <new>
#include <vector>

namespace pc_compat {

// Xbox x64 allocator ABI. Slots 0x00 through 0x40 follow the public desktop
// interface. Title RVAs 0x1884FE and 0x2474B5E call 0x48 with a function and
// a context and discard the return register. The title callbacks at 0x555DF10
// and 0x555DEA0 read a byte count in R9, a 32-bit alignment selector in argument
// 5, and the context in argument 7. The other arguments and Xbox invocation
// timing are unresolved, so keep the function pointer opaque.
using ScarlettCommandPageCallback = void (STDMETHODCALLTYPE*)();

struct ScarlettCommandPageRegistration {
    ScarlettCommandPageCallback callback = nullptr;
    void* context = nullptr;
};

// Tracks a newly created native command list intentionally left in the D3D12
// Open state after its initial empty Close(). If the owning allocator resets
// first, or the list is executed/rebound to a different allocator, the token
// closes the native list cleanly before any D3D12 transition.
struct ScarlettDeferredOpenToken {
    SRWLOCK lock = SRWLOCK_INIT;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> nativeList;
    ID3D12CommandAllocator* nativeAllocator = nullptr;
    bool open = false;

    bool CloseIfStillOpen() noexcept
    {
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> toClose;
        AcquireSRWLockExclusive(&lock);
        const bool wasOpen = open;
        toClose = std::move(nativeList);
        // Serialize the native Close with ClaimIfMatchingAllocator. Publishing
        // open=false before Close returns lets a concurrent Reset observe a
        // closed token while its D3D12 command list is still recording.
        if (wasOpen && toClose) {
            static_cast<void>(toClose->Close());
        }
        open = false;
        nativeAllocator = nullptr;
        ReleaseSRWLockExclusive(&lock);
        // The last COM reference may invoke the driver; release outside lock.
        return wasOpen;
    }

    bool ClaimIfMatchingAllocator(ID3D12CommandAllocator* expectedNativeAllocator) noexcept
    {
        if (!expectedNativeAllocator) {
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> claimed;
        AcquireSRWLockExclusive(&lock);
        const bool matched = open && nativeList != nullptr && nativeAllocator == expectedNativeAllocator;
        if (matched) {
            open = false;
            claimed = std::move(nativeList);
            nativeAllocator = nullptr;
        }
        ReleaseSRWLockExclusive(&lock);
        return matched;
    }
};

// Tracks a closed command list that still retains DynamicTableLeases recorded
// against this allocator. When the allocator resets after GPU retirement, D3D12
// forbids re-executing any closed list from that allocator, so releasing those
// leases immediately avoids multi-frame descriptor pool pinning.
struct ScarlettAllocatorReclaimToken {
    using SwapAndReleaseFn = void (*)(
        SRWLOCK* tokenLock,
        bool* active,
        void** listPtr,
        void** sidePtr,
        std::uint64_t generation,
        std::uint64_t* outReclaimedLeases) noexcept;

    SRWLOCK lock = SRWLOCK_INIT;
    void* list = nullptr;
    void* side = nullptr;
    std::uint64_t generation = 0ull;
    std::atomic<SwapAndReleaseFn> swapAndReleaseFn{nullptr};
    bool active = false;

    void Detach() noexcept
    {
        AcquireSRWLockExclusive(&lock);
        active = false;
        list = nullptr;
        side = nullptr;
        swapAndReleaseFn.store(nullptr, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock);
    }

    bool ReclaimIfActive(std::uint64_t& outReclaimedLeases) noexcept
    {
        SwapAndReleaseFn fn = swapAndReleaseFn.load(std::memory_order_acquire);
        if (!fn) {
            return false;
        }
        outReclaimedLeases = 0ull;
        fn(&lock, &active, &list, &side, generation, &outReclaimedLeases);
        return outReclaimedLeases != 0ull;
    }
};

// The native allocator owns its desktop command memory. This view captures
// the Xbox registration for the wrapper or command-stream integration. The
// title owns the callback and context. The snapshot does not extend their
// lifetime. A null callback clears the pair as a host-side convention.
// Assumes the MSVC x64 COM layout. The standalone test checks slot 0x48.
// Idle native allocators are automatically recreated after >512 resets (once
// fence-idle when tracked) to cap NVIDIA driver allocator heap bloat.
class __declspec(uuid("4ba7ceea-9c6b-4aa9-9c10-449ae3e32f33"))
ScarlettCommandAllocator final : public ID3D12CommandAllocator {
public:
    static constexpr std::uint32_t kDefaultRebuildResetThreshold = 512u;

    struct RebuildStats {
        std::uint64_t createdCount = 0u;
        std::uint64_t totalResets = 0u;
        std::uint64_t rebuildCount = 0u;
        std::uint64_t rebuildFailures = 0u;
        std::uint64_t deferredFenceSkips = 0u;
        std::uint64_t deferredOpenClosed = 0u;
        std::uint64_t reclaimedLists = 0u;
        std::uint64_t reclaimedLeases = 0u;
        std::uint32_t maxResetCount = 0u;
        std::uint32_t threshold = kDefaultRebuildResetThreshold;
    };

    using PreResetFlushFn = HRESULT (*)(const ScarlettCommandAllocator* allocator) noexcept;

    static void SetPreResetFlushCallback(PreResetFlushFn fn) noexcept
    {
        PreResetFlushSlot().store(fn, std::memory_order_release);
    }

    void RetainHeldPacket() noexcept
    {
        heldPacketRefs_.fetch_add(1u, std::memory_order_release);
    }

    void ReleaseHeldPacket() noexcept
    {
        heldPacketRefs_.fetch_sub(1u, std::memory_order_release);
    }

    bool HasHeldPackets() const noexcept
    {
        return heldPacketRefs_.load(std::memory_order_acquire) != 0u;
    }

    static std::uint32_t RebuildResetThreshold() noexcept
    {
        static const std::uint32_t s_threshold = []() noexcept -> std::uint32_t {
            char buf[32]{};
            const DWORD len = GetEnvironmentVariableA(
                "PC_COMPAT_ALLOCATOR_REBUILD_RESETS", buf, static_cast<DWORD>(sizeof(buf)));
            if (len == 0u || len >= sizeof(buf)) {
                return kDefaultRebuildResetThreshold;
            }
            std::uint32_t parsed = kDefaultRebuildResetThreshold;
            const auto res = std::from_chars(buf, buf + len, parsed);
            return (res.ec == std::errc{} && res.ptr == buf + len)
                ? parsed
                : kDefaultRebuildResetThreshold;
        }();
        return s_threshold;
    }

    static RebuildStats GetRebuildStats() noexcept
    {
        auto& c = GlobalCounters();
        return {
            c.createdCount.load(std::memory_order_relaxed),
            c.totalResets.load(std::memory_order_relaxed),
            c.rebuildCount.load(std::memory_order_relaxed),
            c.rebuildFailures.load(std::memory_order_relaxed),
            c.deferredFenceSkips.load(std::memory_order_relaxed),
            c.deferredOpenClosed.load(std::memory_order_relaxed),
            c.reclaimedLists.load(std::memory_order_relaxed),
            c.reclaimedLeases.load(std::memory_order_relaxed),
            c.maxResetCount.load(std::memory_order_relaxed),
            RebuildResetThreshold(),
        };
    }

    static HRESULT Wrap(ID3D12CommandAllocator* native, REFIID iid, void** out) noexcept
    {
        return WrapInternal(native, false, D3D12_COMMAND_LIST_TYPE_DIRECT, iid, out, nullptr);
    }

    static HRESULT Wrap(ID3D12CommandAllocator* native, D3D12_COMMAND_LIST_TYPE type,
                        REFIID iid, void** out, IUnknown* guestDevice = nullptr) noexcept
    {
        return WrapInternal(native, true, type, iid, out, guestDevice);
    }

    // Returns a borrowed pointer. Keep the input interface alive across the
    // native call. A desktop input is returned unchanged. Use this at every
    // desktop CreateCommandList/Reset boundary that accepts this allocator.
    static ID3D12CommandAllocator* Unwrap(ID3D12CommandAllocator* allocator) noexcept
    {
        if (!allocator) {
            return nullptr;
        }
        void* view = nullptr;
        if (FAILED(allocator->QueryInterface(__uuidof(ScarlettCommandAllocator), &view))) {
            return allocator;
        }
        auto* wrapper = static_cast<ScarlettCommandAllocator*>(view);
        auto* native = wrapper->CurrentNativeRaw();
        wrapper->Release();
        return native;
    }

    static void NoteCommandListType(ID3D12CommandAllocator* allocator, D3D12_COMMAND_LIST_TYPE type) noexcept
    {
        if (!allocator) {
            return;
        }
        void* view = nullptr;
        if (FAILED(allocator->QueryInterface(__uuidof(ScarlettCommandAllocator), &view)) || !view) {
            return;
        }
        auto* wrapper = static_cast<ScarlettCommandAllocator*>(view);
        wrapper->NoteCommandListType(type);
        wrapper->Release();
    }

    static void TrackSubmissionFence(ID3D12CommandAllocator* allocator,
                                     ID3D12Fence* fence, UINT64 value) noexcept
    {
        if (!allocator || !fence || value == 0u) {
            return;
        }
        void* view = nullptr;
        if (FAILED(allocator->QueryInterface(__uuidof(ScarlettCommandAllocator), &view)) || !view) {
            return;
        }
        auto* wrapper = static_cast<ScarlettCommandAllocator*>(view);
        wrapper->TrackSubmissionFence(fence, value);
        wrapper->Release();
    }

    static bool TryRegisterDeferredOpen(
        ID3D12CommandAllocator* allocator,
        const std::shared_ptr<ScarlettDeferredOpenToken>& token) noexcept
    {
        if (!allocator || !token) {
            return false;
        }
        void* view = nullptr;
        if (FAILED(allocator->QueryInterface(__uuidof(ScarlettCommandAllocator), &view)) || !view) {
            return false;
        }
        auto* wrapper = static_cast<ScarlettCommandAllocator*>(view);
        const bool ok = wrapper->RegisterDeferredOpen(token);
        wrapper->Release();
        return ok;
    }

    static bool TryRegisterLeaseReclaim(
        ID3D12CommandAllocator* allocator,
        const std::shared_ptr<ScarlettAllocatorReclaimToken>& token) noexcept
    {
        if (!allocator || !token) {
            return false;
        }
        void* view = nullptr;
        if (FAILED(allocator->QueryInterface(__uuidof(ScarlettCommandAllocator), &view)) || !view) {
            return false;
        }
        auto* wrapper = static_cast<ScarlettCommandAllocator*>(view);
        const bool ok = wrapper->RegisterLeaseReclaim(token);
        wrapper->Release();
        return ok;
    }

    static void CloseDeferredOpenLists(ID3D12CommandAllocator* allocator) noexcept
    {
        if (!allocator) {
            return;
        }
        void* view = nullptr;
        if (FAILED(allocator->QueryInterface(__uuidof(ScarlettCommandAllocator), &view)) || !view) {
            return;
        }
        auto* wrapper = static_cast<ScarlettCommandAllocator*>(view);
        if (wrapper->hasDeferredOpen_.load(std::memory_order_acquire)) {
            wrapper->CloseDeferredOpenLists();
        }
        wrapper->Release();
    }

    // Combined single-QI helper for command-list Reset: records list type,
    // optionally closes any deferred-open lists bound to this allocator, and
    // returns the borrowed native allocator pointer.
    static ID3D12CommandAllocator* PrepareForCommandListReset(
        ID3D12CommandAllocator* allocator,
        D3D12_COMMAND_LIST_TYPE type,
        bool closeDeferredOpen) noexcept
    {
        if (!allocator) {
            return nullptr;
        }
        void* view = nullptr;
        if (FAILED(allocator->QueryInterface(__uuidof(ScarlettCommandAllocator), &view)) || !view) {
            return allocator;
        }
        auto* wrapper = static_cast<ScarlettCommandAllocator*>(view);
        wrapper->NoteCommandListType(type);
        if (closeDeferredOpen && wrapper->hasDeferredOpen_.load(std::memory_order_acquire)) {
            wrapper->CloseDeferredOpenLists();
        }
        auto* native = wrapper->CurrentNativeRaw();
        wrapper->Release();
        return native;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (!Supports(iid)) {
            return E_NOINTERFACE;
        }
        *out = Interface(iid);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (!remaining) {
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* bytes, void* data) noexcept override
    {
        auto current = CurrentNativeRef();
        return current ? current->GetPrivateData(guid, bytes, data) : E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT bytes, const void* data) noexcept override
    {
        auto current = CurrentNativeRef();
        return current ? current->SetPrivateData(guid, bytes, data) : E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* value) noexcept override
    {
        auto current = CurrentNativeRef();
        return current ? current->SetPrivateDataInterface(guid, value) : E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) noexcept override
    {
        CacheDebugName(name);
        auto current = CurrentNativeRef();
        return current ? current->SetName(name) : E_UNEXPECTED;
    }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** out) noexcept override
    {
        if (guestDevice_) {
            return guestDevice_->QueryInterface(iid, out);
        }
        auto current = CurrentNativeRef();
        return current ? current->GetDevice(iid, out) : E_UNEXPECTED;
    }

    // The pool calls this slot when advancing its retirement generation
    // (RVA 0x4E9B57B). The desktop caller must separately uphold fence and
    // recording synchronization. Reset preserves the captured registration.
    HRESULT STDMETHODCALLTYPE Reset() noexcept override
    {
        if (const PreResetFlushFn preResetFlush = PreResetFlushSlot().load(std::memory_order_acquire)) {
            const HRESULT flushHr = preResetFlush(this);
            if (FAILED(flushHr)) return flushHr;
        }

        if (hasDeferredOpen_.load(std::memory_order_acquire)) {
            CloseDeferredOpenLists();
        }
        // Reset invalidates command memory, so every queue that used this
        // allocator must have finished before touching the native allocator.
        // Normally the title already guarantees this; wait only when it does not.
        const HRESULT idleHr = WaitForTrackedFences();
        if (FAILED(idleHr)) {
            return idleHr;
        }
        if (hasDeferredRelease_.load(std::memory_order_acquire)) {
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> previousRetired;
            AcquireSRWLockExclusive(&nativeLock_);
            previousRetired = std::move(deferredReleaseNative_);
            hasDeferredRelease_.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&nativeLock_);
        }

        auto current = CurrentNativeRef();
        if (!current) {
            return E_UNEXPECTED;
        }
        const HRESULT hr = current->Reset();
        if (FAILED(hr)) {
            return hr;
        }

        if (hasLeaseReclaim_.load(std::memory_order_acquire)) {
            ReclaimClosedListLeases();
        }

        auto& counters = GlobalCounters();
        counters.totalResets.fetch_add(1u, std::memory_order_relaxed);
        const std::uint32_t resets = resetCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        std::uint32_t prevMax = counters.maxResetCount.load(std::memory_order_relaxed);
        while (prevMax < resets &&
               !counters.maxResetCount.compare_exchange_weak(
                   prevMax, resets, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        const std::uint32_t threshold = RebuildResetThreshold();
        if (threshold != 0u && resets >= threshold && hasType_.load(std::memory_order_acquire)) {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (SUCCEEDED(current->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) && device) {
                Microsoft::WRL::ComPtr<ID3D12CommandAllocator> fresh;
                const D3D12_COMMAND_LIST_TYPE listType =
                    static_cast<D3D12_COMMAND_LIST_TYPE>(type_.load(std::memory_order_relaxed));
                if (SUCCEEDED(device->CreateCommandAllocator(listType, IID_PPV_ARGS(fresh.GetAddressOf()))) && fresh) {
                    ApplyCachedDebugName(fresh.Get());
                    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> staleRetired;
                    AcquireSRWLockExclusive(&nativeLock_);
                    if (native_.Get() == current.Get()) {
                        staleRetired = std::move(deferredReleaseNative_);
                        deferredReleaseNative_ = std::move(native_);
                        native_ = std::move(fresh);
                        hasDeferredRelease_.store(deferredReleaseNative_ != nullptr, std::memory_order_release);
                        resetCount_.store(0u, std::memory_order_relaxed);
                        counters.rebuildCount.fetch_add(1u, std::memory_order_relaxed);
                    }
                    ReleaseSRWLockExclusive(&nativeLock_);
                } else {
                    counters.rebuildFailures.fetch_add(1u, std::memory_order_relaxed);
                    resetCount_.store(0u, std::memory_order_relaxed);
                }
            } else {
                counters.rebuildFailures.fetch_add(1u, std::memory_order_relaxed);
                resetCount_.store(0u, std::memory_order_relaxed);
            }
        }
        return S_OK;
    }

    virtual void STDMETHODCALLTYPE SetPageCallback(ScarlettCommandPageCallback callback,
                                                    void* context) noexcept
    {
        AcquireSRWLockExclusive(&registrationLock_);
        registration_ = {callback, callback ? context : nullptr};
        ReleaseSRWLockExclusive(&registrationLock_);
    }

    void NoteCommandListType(D3D12_COMMAND_LIST_TYPE type) noexcept
    {
        if (!hasType_.load(std::memory_order_acquire)) {
            type_.store(static_cast<std::uint32_t>(type), std::memory_order_relaxed);
            hasType_.store(true, std::memory_order_release);
        }
    }

    void TrackSubmissionFence(ID3D12Fence* fence, UINT64 value) noexcept
    {
        if (!fence || value == 0u) {
            return;
        }
        AcquireSRWLockExclusive(&fenceLock_);
        // One point per queue fence. Completed references are extracted by
        // WaitForTrackedFences rather than destroyed under the submission lock.
        for (auto& tracked : trackedFences_) {
            if (tracked.fence.Get() == fence) {
                if (value > tracked.value) tracked.value = value;
                ReleaseSRWLockExclusive(&fenceLock_);
                return;
            }
        }
        try {
            trackedFences_.push_back({Microsoft::WRL::ComPtr<ID3D12Fence>(fence), value});
        } catch (...) {
            // A missing fence must never be mistaken for an idle allocator.
            fenceTrackingFailed_ = true;
        }
        ReleaseSRWLockExclusive(&fenceLock_);
    }

    bool RegisterDeferredOpen(const std::shared_ptr<ScarlettDeferredOpenToken>& token) noexcept
    {
        if (!token) {
            return false;
        }
        bool ok = false;
        AcquireSRWLockExclusive(&deferredOpenLock_);
        try {
            deferredOpenTokens_.push_back(token);
            hasDeferredOpen_.store(true, std::memory_order_release);
            ok = true;
        } catch (...) {
            ok = false;
        }
        ReleaseSRWLockExclusive(&deferredOpenLock_);
        return ok;
    }

    bool RegisterLeaseReclaim(const std::shared_ptr<ScarlettAllocatorReclaimToken>& token) noexcept
    {
        if (!token) {
            return false;
        }
        bool ok = false;
        AcquireSRWLockExclusive(&reclaimLock_);
        try {
            reclaimTokens_.push_back(token);
            hasLeaseReclaim_.store(true, std::memory_order_release);
            ok = true;
        } catch (...) {
            ok = false;
        }
        ReleaseSRWLockExclusive(&reclaimLock_);
        return ok;
    }

private:
    struct Counters {
        std::atomic<std::uint64_t> createdCount{0u};
        std::atomic<std::uint64_t> totalResets{0u};
        std::atomic<std::uint64_t> rebuildCount{0u};
        std::atomic<std::uint64_t> rebuildFailures{0u};
        std::atomic<std::uint64_t> deferredFenceSkips{0u};
        std::atomic<std::uint64_t> deferredOpenClosed{0u};
        std::atomic<std::uint64_t> reclaimedLists{0u};
        std::atomic<std::uint64_t> reclaimedLeases{0u};
        std::atomic<std::uint32_t> maxResetCount{0u};
    };

    static std::atomic<PreResetFlushFn>& PreResetFlushSlot() noexcept
    {
        static std::atomic<PreResetFlushFn> s_fn{nullptr};
        return s_fn;
    }

    static Counters& GlobalCounters() noexcept
    {
        static Counters s_counters{};
        return s_counters;
    }

    static HRESULT WrapInternal(ID3D12CommandAllocator* native, bool hasType,
                                D3D12_COMMAND_LIST_TYPE type, REFIID iid, void** out,
                                IUnknown* guestDevice) noexcept
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (!native) {
            return E_INVALIDARG;
        }
        if (!Supports(iid)) {
            return E_NOINTERFACE;
        }

        auto* wrapper = new (std::nothrow) ScarlettCommandAllocator(native, hasType, type, guestDevice);
        if (!wrapper) {
            return E_OUTOFMEMORY;
        }
        *out = wrapper->Interface(iid);
        return S_OK;
    }

    ScarlettCommandAllocator(ID3D12CommandAllocator* native, bool hasType,
                             D3D12_COMMAND_LIST_TYPE type, IUnknown* guestDevice) noexcept
        : guestDevice_(guestDevice), native_(native), hasType_(hasType), type_(static_cast<std::uint32_t>(type))
    {
        GlobalCounters().createdCount.fetch_add(1u, std::memory_order_relaxed);
    }

    ~ScarlettCommandAllocator()
    {
        if (hasDeferredOpen_.load(std::memory_order_acquire)) {
            CloseDeferredOpenLists();
        }
    }

    ID3D12CommandAllocator* CurrentNativeRaw() const noexcept
    {
        AcquireSRWLockShared(&nativeLock_);
        ID3D12CommandAllocator* ptr = native_.Get();
        ReleaseSRWLockShared(&nativeLock_);
        return ptr;
    }

    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> CurrentNativeRef() const noexcept
    {
        AcquireSRWLockShared(&nativeLock_);
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> ref = native_;
        ReleaseSRWLockShared(&nativeLock_);
        return ref;
    }

    HRESULT WaitForTrackedFences() noexcept
    {
        const ULONGLONG start = GetTickCount64();
        bool countedWait = false;
        for (;;) {
            HRESULT status = S_OK;
            bool pending = false;
            Microsoft::WRL::ComPtr<ID3D12Fence> retired;
            AcquireSRWLockExclusive(&fenceLock_);
            if (fenceTrackingFailed_) {
                status = E_OUTOFMEMORY;
            } else {
                for (auto it = trackedFences_.begin(); it != trackedFences_.end();) {
                    const UINT64 completed = it->fence->GetCompletedValue();
                    if (completed == UINT64_MAX) {
                        status = DXGI_ERROR_DEVICE_REMOVED;
                        break;
                    }
                    if (completed >= it->value) {
                        // Extract one completed reference without allocation.
                        // Release after unlocking so driver destruction cannot
                        // block a concurrent submission tracking this allocator.
                        retired = std::move(it->fence);
                        if (it != trackedFences_.end() - 1) {
                            *it = std::move(trackedFences_.back());
                        }
                        trackedFences_.pop_back();
                        break;
                    }
                    pending = true;
                    ++it;
                }
            }
            ReleaseSRWLockExclusive(&fenceLock_);
            if (FAILED(status)) return status;
            if (retired) continue; // Recheck all remaining queues after release.
            if (!pending) return S_OK;
            if (!countedWait) {
                GlobalCounters().deferredFenceSkips.fetch_add(1u, std::memory_order_relaxed);
                countedWait = true;
            }
            // Bound the exceptional wait; polling avoids leaving a registered
            // event handle behind on a timeout. Never reset on timeout.
            if (GetTickCount64() - start >= 12000ull) {
                return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
            }
            Sleep(1u);
        }
    }

    void CloseDeferredOpenLists() noexcept
    {
        std::vector<std::weak_ptr<ScarlettDeferredOpenToken>> pending;
        AcquireSRWLockExclusive(&deferredOpenLock_);
        pending.swap(deferredOpenTokens_);
        hasDeferredOpen_.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&deferredOpenLock_);

        std::uint64_t closedCount = 0u;
        for (const auto& weakTok : pending) {
            if (auto tok = weakTok.lock()) {
                if (tok->CloseIfStillOpen()) {
                    ++closedCount;
                }
            }
        }
        if (closedCount != 0u) {
            GlobalCounters().deferredOpenClosed.fetch_add(closedCount, std::memory_order_relaxed);
        }
    }

    void ReclaimClosedListLeases() noexcept
    {
        std::vector<std::weak_ptr<ScarlettAllocatorReclaimToken>> pending;
        AcquireSRWLockExclusive(&reclaimLock_);
        pending.swap(reclaimTokens_);
        hasLeaseReclaim_.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&reclaimLock_);

        std::uint64_t listsReclaimed = 0u;
        std::uint64_t leasesReclaimed = 0u;
        for (const auto& weakTok : pending) {
            if (auto tok = weakTok.lock()) {
                std::uint64_t count = 0u;
                if (tok->ReclaimIfActive(count)) {
                    ++listsReclaimed;
                    leasesReclaimed += count;
                }
            }
        }
        if (listsReclaimed != 0u) {
            auto& counters = GlobalCounters();
            counters.reclaimedLists.fetch_add(listsReclaimed, std::memory_order_relaxed);
            counters.reclaimedLeases.fetch_add(leasesReclaimed, std::memory_order_relaxed);
        }
    }

    void CacheDebugName(LPCWSTR name) noexcept
    {
        AcquireSRWLockExclusive(&registrationLock_);
        if (!name || name[0] == L'\0') {
            debugName_[0] = L'\0';
        } else {
            std::size_t i = 0u;
            for (; i + 1u < kMaxDebugNameChars && name[i] != L'\0'; ++i) {
                debugName_[i] = name[i];
            }
            debugName_[i] = L'\0';
        }
        ReleaseSRWLockExclusive(&registrationLock_);
    }

    void ApplyCachedDebugName(ID3D12CommandAllocator* target) const noexcept
    {
        if (!target) {
            return;
        }
        wchar_t copy[kMaxDebugNameChars]{};
        AcquireSRWLockShared(&registrationLock_);
        if (debugName_[0] != L'\0') {
            for (std::size_t i = 0u; i < kMaxDebugNameChars; ++i) {
                copy[i] = debugName_[i];
                if (copy[i] == L'\0') {
                    break;
                }
            }
        }
        ReleaseSRWLockShared(&registrationLock_);
        if (copy[0] != L'\0') {
            static_cast<void>(target->SetName(copy));
        }
    }

    static bool Supports(REFIID iid) noexcept
    {
        return IsEqualIID(iid, __uuidof(ScarlettCommandAllocator)) ||
               IsEqualIID(iid, __uuidof(ID3D12CommandAllocator)) ||
               IsEqualIID(iid, __uuidof(ID3D12Pageable)) ||
               IsEqualIID(iid, __uuidof(ID3D12DeviceChild)) ||
               IsEqualIID(iid, __uuidof(ID3D12Object)) ||
               IsEqualIID(iid, __uuidof(IUnknown));
    }

    void* Interface(REFIID iid) noexcept
    {
        if (IsEqualIID(iid, __uuidof(ScarlettCommandAllocator))) {
            return this;
        }
        return static_cast<ID3D12CommandAllocator*>(this);
    }

    static constexpr std::size_t kMaxDebugNameChars = 96u;

    std::atomic<ULONG> refs_{1};
    std::atomic<uint32_t> heldPacketRefs_{0};
    mutable SRWLOCK nativeLock_ = SRWLOCK_INIT;
    Microsoft::WRL::ComPtr<IUnknown> guestDevice_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> native_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> deferredReleaseNative_;
    std::atomic<bool> hasDeferredRelease_{false};
    std::atomic<bool> hasType_{false};
    std::atomic<std::uint32_t> type_{static_cast<std::uint32_t>(D3D12_COMMAND_LIST_TYPE_DIRECT)};
    std::atomic<std::uint32_t> resetCount_{0u};
    mutable SRWLOCK fenceLock_ = SRWLOCK_INIT;
    struct TrackedFence {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 value;
    };
    std::vector<TrackedFence> trackedFences_;
    bool fenceTrackingFailed_ = false;
    mutable SRWLOCK deferredOpenLock_ = SRWLOCK_INIT;
    std::vector<std::weak_ptr<ScarlettDeferredOpenToken>> deferredOpenTokens_;
    std::atomic<bool> hasDeferredOpen_{false};
    mutable SRWLOCK reclaimLock_ = SRWLOCK_INIT;
    std::vector<std::weak_ptr<ScarlettAllocatorReclaimToken>> reclaimTokens_;
    std::atomic<bool> hasLeaseReclaim_{false};
    mutable SRWLOCK registrationLock_ = SRWLOCK_INIT;
    ScarlettCommandPageRegistration registration_;
    wchar_t debugName_[kMaxDebugNameChars]{};
};

static_assert(sizeof(void*) == 8);

} // namespace pc_compat
