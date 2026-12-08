#pragma once

#include "device_fixture.h"

#include <cstdint>

namespace pc_compat::test_fixtures {

// Waits on a native ID3D12Fence via event notification, optionally verifying device-removed status.
inline HRESULT WaitForNativeFence(
    ID3D12Fence* fence,
    UINT64 targetValue,
    DWORD timeoutMs = 15000u,
    HANDLE reusableEvent = nullptr,
    ID3D12Device* device = nullptr) noexcept
{
    if (!fence) {
        return E_INVALIDARG;
    }
    const UINT64 initial = fence->GetCompletedValue();
    if (initial == UINT64_MAX) {
        return device ? device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
    }
    if (initial < targetValue) {
        ScopedHandle ownedEvent;
        HANDLE waitEvent = reusableEvent;
        if (!waitEvent) {
            ownedEvent.Reset(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
            waitEvent = ownedEvent.Get();
        }
        if (!waitEvent) {
            return HRESULT_FROM_WIN32(::GetLastError());
        }
        const HRESULT hr = fence->SetEventOnCompletion(targetValue, waitEvent);
        if (FAILED(hr)) {
            return hr;
        }
        const DWORD waitRes = ::WaitForSingleObject(waitEvent, timeoutMs);
        if (waitRes == WAIT_TIMEOUT) {
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        if (waitRes != WAIT_OBJECT_0) {
            return E_FAIL;
        }
    }
    const UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX) {
        return device ? device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
    }
    if (completed < targetValue) {
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    if (device) {
        const HRESULT removed = device->GetDeviceRemovedReason();
        if (FAILED(removed)) {
            return removed;
        }
    }
    return S_OK;
}

// Reusable native queue + command allocator + command list + monotonic fence fixture.
class CommandQueueFixture final {
public:
    CommandQueueFixture() noexcept = default;
    ~CommandQueueFixture() noexcept { Reset(); }

    CommandQueueFixture(const CommandQueueFixture&) = delete;
    CommandQueueFixture& operator=(const CommandQueueFixture&) = delete;

    HRESULT Initialize(
        ID3D12Device* device,
        D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT,
        bool startClosed = true) noexcept
    {
        Reset();
        if (!device) {
            return E_INVALIDARG;
        }
        device_ = device;
        listType_ = listType;

        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = listType;
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        qDesc.NodeMask = 0u;

        HRESULT hr = device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue_.GetAddressOf()));
        if (FAILED(hr)) { Reset(); return hr; }
        hr = device->CreateCommandAllocator(listType, IID_PPV_ARGS(allocator_.GetAddressOf()));
        if (FAILED(hr)) { Reset(); return hr; }
        hr = device->CreateCommandList(0u, listType, allocator_.Get(), nullptr, IID_PPV_ARGS(list_.GetAddressOf()));
        if (FAILED(hr)) { Reset(); return hr; }
        if (startClosed) {
            hr = list_->Close();
            if (FAILED(hr)) { Reset(); return hr; }
            listClosed_ = true;
        } else {
            listClosed_ = false;
        }
        hr = device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf()));
        if (FAILED(hr)) { Reset(); return hr; }
        fenceEvent_.Reset(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!fenceEvent_) {
            const HRESULT err = HRESULT_FROM_WIN32(::GetLastError());
            Reset();
            return err;
        }
        nextFenceValue_ = 1ull;
        return S_OK;
    }

    void Reset() noexcept
    {
        fenceEvent_.Reset();
        fence_.Reset();
        list_.Reset();
        allocator_.Reset();
        queue_.Reset();
        device_ = nullptr;
        nextFenceValue_ = 1ull;
        listClosed_ = true;
    }

    HRESULT BeginRecording(ID3D12PipelineState* initialPso = nullptr) noexcept
    {
        if (!allocator_ || !list_) {
            return E_UNEXPECTED;
        }
        if (!listClosed_) {
            const HRESULT closeHr = list_->Close();
            if (FAILED(closeHr)) {
                return closeHr;
            }
            listClosed_ = true;
        }
        HRESULT hr = allocator_->Reset();
        if (FAILED(hr)) {
            return hr;
        }
        hr = list_->Reset(allocator_.Get(), initialPso);
        if (FAILED(hr)) {
            return hr;
        }
        listClosed_ = false;
        return S_OK;
    }

    HRESULT CloseIfOpen() noexcept
    {
        if (!list_) {
            return E_UNEXPECTED;
        }
        if (listClosed_) {
            return S_OK;
        }
        const HRESULT hr = list_->Close();
        if (SUCCEEDED(hr)) {
            listClosed_ = true;
        }
        return hr;
    }

    HRESULT SubmitAndWait(DWORD timeoutMs = 15000u) noexcept
    {
        if (!queue_ || !list_ || !fence_) {
            return E_UNEXPECTED;
        }
        if (!listClosed_) {
            const HRESULT closeHr = list_->Close();
            if (FAILED(closeHr)) {
                return closeHr;
            }
            listClosed_ = true;
        }
        ID3D12CommandList* const raw = list_.Get();
        return ExecuteBatchAndWait(1u, &raw, timeoutMs);
    }

    HRESULT ExecuteListAndWait(ID3D12CommandList* cmdList, DWORD timeoutMs = 15000u) noexcept
    {
        if (!cmdList) {
            return E_INVALIDARG;
        }
        return ExecuteBatchAndWait(1u, &cmdList, timeoutMs);
    }

    HRESULT ExecuteBatchAndWait(
        UINT count,
        ID3D12CommandList* const* cmdLists,
        DWORD timeoutMs = 15000u) noexcept
    {
        if (!queue_ || !fence_ || count == 0u || !cmdLists) {
            return E_INVALIDARG;
        }
        queue_->ExecuteCommandLists(count, cmdLists);
        const UINT64 target = nextFenceValue_++;
        const HRESULT sigHr = queue_->Signal(fence_.Get(), target);
        if (FAILED(sigHr)) {
            return sigHr;
        }
        return WaitForNativeFence(fence_.Get(), target, timeoutMs, fenceEvent_.Get(), device_);
    }

    [[nodiscard]] ID3D12Device* Device() const noexcept { return device_; }
    [[nodiscard]] D3D12_COMMAND_LIST_TYPE Type() const noexcept { return listType_; }
    [[nodiscard]] ID3D12CommandQueue* Queue() const noexcept { return queue_.Get(); }
    [[nodiscard]] ID3D12CommandAllocator* Allocator() const noexcept { return allocator_.Get(); }
    [[nodiscard]] ID3D12GraphicsCommandList* List() const noexcept { return list_.Get(); }
    [[nodiscard]] ID3D12Fence* Fence() const noexcept { return fence_.Get(); }
    [[nodiscard]] HANDLE FenceEvent() const noexcept { return fenceEvent_.Get(); }
    [[nodiscard]] UINT64 NextFenceValue() const noexcept { return nextFenceValue_; }
    [[nodiscard]] bool IsListClosed() const noexcept { return listClosed_; }
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return device_ != nullptr && queue_ != nullptr && allocator_ != nullptr &&
               list_ != nullptr && fence_ != nullptr;
    }

private:
    ID3D12Device* device_ = nullptr;
    D3D12_COMMAND_LIST_TYPE listType_ = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    ScopedHandle fenceEvent_;
    UINT64 nextFenceValue_ = 1ull;
    bool listClosed_ = true;
};

} // namespace pc_compat::test_fixtures
