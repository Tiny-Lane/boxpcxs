#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <bit>
#include <limits>
#include <new>

namespace pc_compat {

struct ScarlettFenceWaitProfile {
    std::atomic<UINT64> callCount{0ull};
    std::atomic<UINT64> nullEventCount{0ull};
    std::atomic<UINT64> ticks{0ull};
    std::atomic<UINT64> maxNullEventTicks{0ull};
};

inline ScarlettFenceWaitProfile& GetScarlettFenceWaitProfile() noexcept
{
    static ScarlettFenceWaitProfile profile{};
    return profile;
}

// MSVC x64 COM layout. Keep ID3D12Fence1's public slots through 0x58.
// The standalone ABI test calls the appended 0x60 entry directly.
class __declspec(uuid("f2f3d21e-8308-432e-b00f-125ab1d35c84"))
ScarlettFence final : public ID3D12Fence1 {
public:
    static constexpr UINT64 kRemoved = (std::numeric_limits<UINT64>::max)();

    static HRESULT Wrap(ID3D12Fence* native, REFIID iid, void** out, IUnknown* guestDevice = nullptr) noexcept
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

        Microsoft::WRL::ComPtr<ID3D12Fence1> fence;
        HRESULT hr = native->QueryInterface(IID_PPV_ARGS(fence.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        hr = fence->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }

        auto* wrapper = new (std::nothrow) ScarlettFence(fence.Get(), device.Get(), guestDevice);
        if (!wrapper) {
            return E_OUTOFMEMORY;
        }
        wrapper->completionEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!wrapper->completionEvent_) {
            const DWORD error = GetLastError();
            delete wrapper;
            return error ? HRESULT_FROM_WIN32(error) : E_OUTOFMEMORY;
        }
        wrapper->wait_ = CreateThreadpoolWait(PublishCompletionWait, wrapper, nullptr);
        if (!wrapper->wait_) {
            const DWORD error = GetLastError();
            delete wrapper;
            return error ? HRESULT_FROM_WIN32(error) : E_OUTOFMEMORY;
        }

        *out = wrapper->Interface(iid);
        return S_OK;
    }

    // Retain the result across the desktop queue call and through retirement
    // of work that references it. Native inputs keep their original identity.
    static Microsoft::WRL::ComPtr<ScarlettFence> WrapperReference(ID3D12Fence* fence) noexcept
    {
        Microsoft::WRL::ComPtr<ScarlettFence> wrapper;
        if (fence) {
            (void)fence->QueryInterface(IID_PPV_ARGS(wrapper.GetAddressOf()));
        }
        return wrapper;
    }

    static Microsoft::WRL::ComPtr<ID3D12Fence> NativeReference(ID3D12Fence* fence) noexcept
    {
        const auto wrapper = WrapperReference(fence);
        return Microsoft::WRL::ComPtr<ID3D12Fence>(wrapper ? wrapper->NativeFence() : fence);
    }

    ID3D12Fence* NativeFence() const noexcept { return native_.Get(); }

    bool RecordQueueSignal(UINT64 titleValue, ID3D12Fence* marker, UINT64 markerValue) noexcept
    {
        AcquireSRWLockExclusive(&completionLock_);
        // An imported/shared writer, a CPU signal, a rewind, or a second
        // GPU producer can change the title timeline independently of this
        // queue's private marker. Keep those fences on CPU readiness checks.
        const bool proven = trackQueueSignals_ && marker && markerValue &&
            titleValue >= lastQueueSignal_ && (!queueMarker_ || queueMarker_.Get() == marker);
        const bool advanced = proven && (!queueMarker_ || titleValue != lastQueueSignal_);
        if (advanced) {
            lastQueueSignal_ = titleValue;
            if (!queueMarker_) queueMarker_ = marker;
            queueMarkerValue_ = markerValue;
        } else if (!proven) {
            trackQueueSignals_ = false;
            queueMarker_.Reset();
        }
        ReleaseSRWLockExclusive(&completionLock_);
        return advanced;
    }

    void GetSubmittedQueueSignal(UINT64 titleValue, Microsoft::WRL::ComPtr<ID3D12Fence>& marker,
                                 UINT64& markerValue) noexcept
    {
        AcquireSRWLockShared(&completionLock_);
        // The latest marker may be behind work unrelated to an older wait.
        // A repeated Signal retains the first marker for that exact value.
        if (queueMarker_ && lastQueueSignal_ == titleValue) {
            marker = queueMarker_;
            markerValue = queueMarkerValue_;
        }
        ReleaseSRWLockShared(&completionLock_);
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
        return native_->GetPrivateData(guid, bytes, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT bytes, const void* data) noexcept override
    {
        return native_->SetPrivateData(guid, bytes, data);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* value) noexcept override
    {
        return native_->SetPrivateDataInterface(guid, value);
    }

    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) noexcept override
    {
        return native_->SetName(name);
    }

    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** out) noexcept override
    {
        return guestDevice_ ? guestDevice_->QueryInterface(iid, out) : native_->GetDevice(iid, out);
    }

    UINT64 STDMETHODCALLTYPE GetCompletedValue() noexcept override
    {
        return RefreshCompletion();
    }

    HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 value, HANDLE event) noexcept override
    {
        static const bool profileEnabled = []() noexcept {
            wchar_t v[2]{};
            return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_PHASE_PROFILE", v, 2u) == 1u && v[0] == L'1';
        }();
        LARGE_INTEGER startQpc{};
        if (profileEnabled) {
            QueryPerformanceCounter(&startQpc);
        }
        // D3D12 owns the event registration and the blocking NULL-handle
        // case. Other threads can signal or refresh while this call waits.
        const HRESULT hr = native_->SetEventOnCompletion(value, event);
        HRESULT result = hr;
        // Event registration has its own wakeup. The publication watcher
        // feeds the separate Xbox completion address when enabled.
        if ((event ? native_->GetCompletedValue() : RefreshCompletion()) == kRemoved) {
            const HRESULT removed = device_->GetDeviceRemovedReason();
            result = FAILED(removed) ? removed : DXGI_ERROR_DEVICE_REMOVED;
        }
        if (profileEnabled) {
            LARGE_INTEGER endQpc{};
            QueryPerformanceCounter(&endQpc);
            auto& profile = GetScarlettFenceWaitProfile();
            profile.callCount.fetch_add(1ull, std::memory_order_relaxed);
            if (event == nullptr) {
                profile.nullEventCount.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (endQpc.QuadPart > startQpc.QuadPart) {
                const UINT64 elapsed = static_cast<UINT64>(endQpc.QuadPart - startQpc.QuadPart);
                profile.ticks.fetch_add(elapsed, std::memory_order_relaxed);
                if (event == nullptr) {
                    UINT64 previous = profile.maxNullEventTicks.load(std::memory_order_relaxed);
                    while (previous < elapsed && !profile.maxNullEventTicks.compare_exchange_weak(
                               previous, elapsed, std::memory_order_relaxed)) {
                    }
                }
            }
        }
        return result;
    }

    HRESULT STDMETHODCALLTYPE Signal(UINT64 value) noexcept override
    {
        if (value == kRemoved) {
            return E_INVALIDARG;
        }
        // Disable prediction before the CPU can change the native fence.
        // The next wait samples the actual completed value, including rewinds.
        (void)RecordQueueSignal(value, nullptr, 0ull);
        const HRESULT hr = native_->Signal(value);
        if (publishing_.load(std::memory_order_acquire)) {
            static_cast<void>(RefreshCompletion());
        }
        return hr;
    }

    D3D12_FENCE_FLAGS STDMETHODCALLTYPE GetCreationFlags() noexcept override
    {
        return native_->GetCreationFlags();
    }

    // EXE +0x4FB0AEC. The caller preserves the target in RSI, the comparison
    // descriptor in R15 and the flags in EBX. It reads the descriptor's context
    // and callback at +0x00 and +0x08, tests BL and performs its own wait.
    // The descriptor is stack-owned. This slot returns the stable, aligned
    // completion cell without retaining the descriptor or blocking the caller.
    virtual const volatile UINT64* STDMETHODCALLTYPE CompletionAddress(
        UINT64 /*target*/, const void* /*comparison*/, UINT /*flags*/) noexcept
    {
        AcquireSRWLockExclusive(&completionLock_);
        const UINT64 completed = SampleLocked();
        publishing_.store(true, std::memory_order_release);
        ArmWaitLocked(completed);
        ReleaseSRWLockExclusive(&completionLock_);
        return &published_;
    }

private:
    ScarlettFence(ID3D12Fence1* native, ID3D12Device* device, IUnknown* guestDevice) noexcept
        : guestDevice_(guestDevice), native_(native), device_(device)
    {
        lastQueueSignal_ = SampleLocked();
        trackQueueSignals_ = (native_->GetCreationFlags() &
            (D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER)) == 0;
    }

    ~ScarlettFence()
    {
        AcquireSRWLockExclusive(&completionLock_);
        destroying_ = true;
        PTP_WAIT wait = wait_;
        PTP_TIMER timer = timer_;
        wait_ = nullptr;
        timer_ = nullptr;
        waitArmed_ = false;
        timerActive_ = false;
        ReleaseSRWLockExclusive(&completionLock_);

        if (wait) {
            SetThreadpoolWait(wait, nullptr, nullptr);
            WaitForThreadpoolWaitCallbacks(wait, TRUE);
            CloseThreadpoolWait(wait);
        }
        if (timer) {
            SetThreadpoolTimer(timer, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(timer, TRUE);
            CloseThreadpoolTimer(timer);
        }
        if (completionEvent_) {
            CloseHandle(completionEvent_);
            completionEvent_ = nullptr;
        }
    }

    static bool Supports(REFIID iid) noexcept
    {
        return iid == __uuidof(ScarlettFence) || iid == __uuidof(ID3D12Fence1) ||
               iid == __uuidof(ID3D12Fence) || iid == __uuidof(ID3D12Pageable) ||
               iid == __uuidof(ID3D12DeviceChild) || iid == __uuidof(ID3D12Object) ||
               iid == __uuidof(IUnknown);
    }

    void* Interface(REFIID iid) noexcept
    {
        return iid == __uuidof(ScarlettFence) ? static_cast<void*>(this) :
                                               static_cast<void*>(static_cast<ID3D12Fence1*>(this));
    }

    static void CALLBACK PublishCompletionWait(
        PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT, TP_WAIT_RESULT) noexcept
    {
        auto* self = static_cast<ScarlettFence*>(context);
        AcquireSRWLockExclusive(&self->completionLock_);
        self->waitArmed_ = false;
        if (!self->destroying_) {
            const UINT64 completed = self->SampleLocked();
            self->ArmWaitLocked(completed);
        }
        ReleaseSRWLockExclusive(&self->completionLock_);
    }

    static void CALLBACK PublishCompletionTimer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) noexcept
    {
        auto* self = static_cast<ScarlettFence*>(context);
        AcquireSRWLockExclusive(&self->completionLock_);
        if (!self->destroying_) {
            self->timerActive_ = false;
            self->ArmWaitLocked(self->SampleLocked());
        }
        ReleaseSRWLockExclusive(&self->completionLock_);
    }

    void StartFallbackTimerLocked() noexcept
    {
        if (timerActive_ || destroying_ || published_ == kRemoved) {
            return;
        }
        if (!timer_) {
            timer_ = CreateThreadpoolTimer(PublishCompletionTimer, this, nullptr);
            if (!timer_) {
                return;
            }
        }
        const LONGLONG dueTicks = -10000LL * retryDelayMs_;
        const ULARGE_INTEGER ticks{.QuadPart = static_cast<ULONGLONG>(dueTicks)};
        FILETIME due{ticks.LowPart, ticks.HighPart};
        SetThreadpoolTimer(timer_, &due, 0, 0);
        timerActive_ = true;
        if (retryDelayMs_ < 16) {
            retryDelayMs_ *= 2;
        }
    }

    void ArmWaitLocked(UINT64 completed) noexcept
    {
        if (!publishing_.load(std::memory_order_relaxed) || destroying_ ||
            completed == kRemoved || !wait_ || !completionEvent_) {
            return;
        }
        const UINT64 nextTarget = completed + 1u;
        if (waitArmed_ && armedTarget_ <= nextTarget) {
            return;
        }
        if (!waitArmed_) {
            ResetEvent(completionEvent_);
        }
        const HRESULT hr = native_->SetEventOnCompletion(nextTarget, completionEvent_);
        if (FAILED(hr)) {
            if (SampleLocked() != kRemoved) {
                StartFallbackTimerLocked();
            }
            return;
        }
        if (timerActive_ && timer_) {
            SetThreadpoolTimer(timer_, nullptr, 0, 0);
            timerActive_ = false;
        }
        retryDelayMs_ = 1;
        armedTarget_ = nextTarget;
        if (!waitArmed_) {
            waitArmed_ = true;
            SetThreadpoolWait(wait_, completionEvent_, nullptr);
        }
    }

    UINT64 RefreshCompletion() noexcept
    {
        if (!publishing_.load(std::memory_order_acquire)) {
            return native_->GetCompletedValue();
        }
        AcquireSRWLockExclusive(&completionLock_);
        const UINT64 completed = SampleLocked();
        ArmWaitLocked(completed);
        ReleaseSRWLockExclusive(&completionLock_);
        return completed;
    }

    UINT64 SampleLocked() noexcept
    {
        if (published_ == kRemoved) {
            return kRemoved;
        }

        const UINT64 completed = native_->GetCompletedValue();
        if (published_ != completed) {
            // The title uses a plain aligned x64 load and monitors this memory
            // for writes. Only publish actual changes, including rewinds.
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&published_),
                                  std::bit_cast<LONG64>(completed));
        }
        return completed;
    }

    std::atomic<ULONG> refs_{1};
    Microsoft::WRL::ComPtr<IUnknown> guestDevice_;
    Microsoft::WRL::ComPtr<ID3D12Fence1> native_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    SRWLOCK completionLock_ = SRWLOCK_INIT;
    Microsoft::WRL::ComPtr<ID3D12Fence> queueMarker_;
    UINT64 lastQueueSignal_ = 0;
    UINT64 queueMarkerValue_ = 0;
    bool trackQueueSignals_ = false;
    alignas(8) volatile UINT64 published_ = 0;
    HANDLE completionEvent_ = nullptr;
    PTP_WAIT wait_ = nullptr;
    PTP_TIMER timer_ = nullptr;
    UINT64 armedTarget_ = 0;
    LONGLONG retryDelayMs_ = 1;
    std::atomic<bool> publishing_{false};
    bool waitArmed_ = false;
    bool timerActive_ = false;
    bool destroying_ = false;
};

} // namespace pc_compat
