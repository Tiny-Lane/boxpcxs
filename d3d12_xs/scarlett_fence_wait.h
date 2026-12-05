#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstdint>

namespace pc_compat {

// S_FALSE means two valid COM identities differ. A failed identity query
// leaves the dependency unresolved and must be propagated to the submitter.
inline HRESULT CheckFenceDeviceIdentity(IUnknown* consumer, IUnknown* producer) noexcept
{
    if (!consumer || !producer) return E_POINTER;
    if (consumer == producer) return S_OK;
    Microsoft::WRL::ComPtr<IUnknown> consumerIdentity, producerIdentity;
    HRESULT hr = consumer->QueryInterface(IID_PPV_ARGS(consumerIdentity.GetAddressOf()));
    if (FAILED(hr)) return hr;
    hr = producer->QueryInterface(IID_PPV_ARGS(producerIdentity.GetAddressOf()));
    if (FAILED(hr)) return hr;
    if (!consumerIdentity || !producerIdentity) return E_UNEXPECTED;
    return consumerIdentity.Get() == producerIdentity.Get() ? S_OK : S_FALSE;
}

// S_FALSE is a pending point, not successful completion. The removal
// sentinel is never a usable fence value.
inline HRESULT CheckFenceProgress(ID3D12Fence* fence, UINT64 value,
                                  ID3D12Device* device = nullptr,
                                  const std::atomic<HRESULT>* publication = nullptr) noexcept
{
    if (!fence || value == UINT64_MAX) return E_INVALIDARG;
    const UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX) {
        const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
        return FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED;
    }
    if (publication) {
        const HRESULT status = publication->load(std::memory_order_acquire);
        if (FAILED(status)) return status;
    }
    return completed >= value ? S_OK : S_FALSE;
}

// The wait budget only limits this caller; it does not modify the fence,
// queue or device. Always recheck the actual point on a wake, since an
// earlier timed-out registration may wake the same thread's event.
inline HRESULT WaitForFenceProgress(ID3D12Fence* fence, UINT64 value, DWORD timeoutMs,
                                    ID3D12Device* device = nullptr,
                                    const std::atomic<HRESULT>* publication = nullptr) noexcept
{
    HRESULT hr = CheckFenceProgress(fence, value, device, publication);
    if (hr != S_FALSE) return hr;
    if (!timeoutMs) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);

    Microsoft::WRL::ComPtr<ID3D12Device> deviceRef;
    if (!device && SUCCEEDED(fence->GetDevice(IID_PPV_ARGS(deviceRef.GetAddressOf()))))
        device = deviceRef.Get();

    struct ThreadEvent {
        HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ~ThreadEvent() { if (handle) CloseHandle(handle); }
    };
    static thread_local ThreadEvent event;
    if (event.handle) {
        ResetEvent(event.handle);
        hr = fence->SetEventOnCompletion(value, event.handle);
        if (FAILED(hr)) {
            const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
            return FAILED(reason) ? reason : hr;
        }
    }

    const UINT64 started = GetTickCount64();
    const DWORD slice = publication ? 10u : 250u;
    for (;;) {
        hr = CheckFenceProgress(fence, value, device, publication);
        if (hr != S_FALSE) return hr;
        if (device) {
            const HRESULT reason = device->GetDeviceRemovedReason();
            if (FAILED(reason)) return reason;
        }
        DWORD waitMs = slice;
        if (timeoutMs != INFINITE) {
            const UINT64 elapsed = GetTickCount64() - started;
            if (elapsed >= timeoutMs) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            waitMs = (std::min)(waitMs, static_cast<DWORD>(timeoutMs - elapsed));
        }
        if (event.handle) {
            const DWORD result = WaitForSingleObject(event.handle, waitMs);
            if (result == WAIT_FAILED) {
                const DWORD error = GetLastError();
                return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
            }
            if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT) return E_FAIL;
        } else {
            Sleep((std::min)(waitMs, DWORD{1}));
        }
    }
}

// Waits for a fence using a caller-owned event handle (or synchronous null-event fallback).
inline HRESULT WaitForFenceWithEvent(
    ID3D12Fence* fence,
    UINT64 targetValue,
    HANDLE waitEvent,
    DWORD timeoutMs = INFINITE) noexcept
{
    if (!fence || targetValue == 0ull) {
        return S_OK;
    }
    const UINT64 cur = fence->GetCompletedValue();
    if (cur == UINT64_MAX) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (cur >= targetValue) {
        return S_OK;
    }
    HRESULT hr = fence->SetEventOnCompletion(targetValue, waitEvent);
    if (SUCCEEDED(hr) && waitEvent) {
        const DWORD waitRes = ::WaitForSingleObject(waitEvent, timeoutMs);
        if (waitRes == WAIT_TIMEOUT) {
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        if (waitRes != WAIT_OBJECT_0) {
            hr = HRESULT_FROM_WIN32(::GetLastError());
        }
    }
    if (timeoutMs == INFINITE && (FAILED(hr) || fence->GetCompletedValue() < targetValue)) {
        hr = fence->SetEventOnCompletion(targetValue, nullptr);
    }
    if (SUCCEEDED(hr) && fence->GetCompletedValue() == UINT64_MAX) {
        hr = DXGI_ERROR_DEVICE_REMOVED;
    }
    return hr;
}

} // namespace pc_compat
