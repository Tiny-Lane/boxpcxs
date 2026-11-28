#pragma once

#include "scarlett_command_recording.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace pc_compat {

// Slot 0x238 (list, titleAddress, DWORD value, 0, 0) uses the CPU-visible
// page allocated at title RVA 0x24786B9. The Win32 page remains caller-owned.
// D3D12 maps its backing memory through a separate GPU virtual address.
class ScarlettGpuSharedMemory {
public:
    static constexpr SIZE_T kPageBytes = 0x10000;
    static constexpr SIZE_T kMaxNativeSharedHeapBytes = 4u * 1024u * 1024u;
    static constexpr UINT64 kWrite64RingBytes = kPageBytes;

    ~ScarlettGpuSharedMemory() noexcept
    {
        if (write64Ring_ && mappedWrite64Ring_.load(std::memory_order_acquire) != nullptr) {
            const ULONG refsAfterAdd = write64Ring_->AddRef();
            write64Ring_->Release();
            if (refsAfterAdd == 2u) {
                write64Ring_->Unmap(0u, nullptr);
            }
        }
        mappedWrite64Ring_.store(nullptr, std::memory_order_release);
        write64Ring_.Reset();
    }

    // Call once per allocation, with its exact Win32 base. Keep the allocation
    // committed until every submission using it has retired and the last heap
    // and resource references have been released. Serialize setup and teardown.
    HRESULT Open(ID3D12Device* device, void* allocationBase)
    {
        if (!device || !allocationBase) {
            return E_INVALIDARG;
        }
        if (buffer_ || cpuFallback_) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(allocationBase, &region, sizeof(region)) ||
            region.AllocationBase != allocationBase) {
            return E_INVALIDARG;
        }
        if (region.Type != MEM_PRIVATE && region.Type != MEM_MAPPED) {
            return E_INVALIDARG;
        }
        const bool isCommitted = region.State == MEM_COMMIT;
        const bool isReservedBase = region.State == MEM_RESERVE;
        if (!isCommitted && !isReservedBase) {
            return E_INVALIDARG;
        }
        if (isCommitted && (region.BaseAddress != allocationBase ||
                            !IsWritableProtection(region.Protect) ||
                            region.RegionSize < sizeof(UINT64))) {
            return E_INVALIDARG;
        }

        Microsoft::WRL::ComPtr<IUnknown> deviceIdentity;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(deviceIdentity.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }

        const bool canTryNative = isCommitted && region.RegionSize >= kPageBytes &&
                                  region.RegionSize <= kMaxNativeSharedHeapBytes &&
                                  (region.RegionSize % kPageBytes) == 0;
        if (canTryNative) {
            Microsoft::WRL::ComPtr<ID3D12Device3> device3;
            hr = device->QueryInterface(IID_PPV_ARGS(device3.GetAddressOf()));
            if (SUCCEEDED(hr)) {
                Microsoft::WRL::ComPtr<ID3D12Heap> heap;
                hr = device3->OpenExistingHeapFromAddress(allocationBase, IID_PPV_ARGS(heap.GetAddressOf()));
                if (SUCCEEDED(hr)) {
                    const auto heapDesc = heap->GetDesc();
                    if (heapDesc.SizeInBytes == region.RegionSize) {
                        D3D12_RESOURCE_DESC desc{};
                        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                        desc.Width = region.RegionSize;
                        desc.Height = 1;
                        desc.DepthOrArraySize = 1;
                        desc.MipLevels = 1;
                        desc.SampleDesc.Count = 1;
                        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        if (heapDesc.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER) {
                            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
                        }

                        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
                        hr = device->CreatePlacedResource(heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                          nullptr, IID_PPV_ARGS(buffer.GetAddressOf()));
                        if (SUCCEEDED(hr) && buffer->GetGPUVirtualAddress()) {
                            static_cast<void>(buffer->SetName(L"ScarlettGpuSharedMemory"));
                            deviceIdentity_.Swap(deviceIdentity);
                            heap_.Swap(heap);
                            buffer_.Swap(buffer);
                            cpuBase_ = reinterpret_cast<std::uintptr_t>(allocationBase);
                            regionBytes_ = region.RegionSize;
                            cpuFallback_ = false;
                            return S_OK;
                        }
                    }
                }
            }
        }

        deviceIdentity_.Swap(deviceIdentity);
        cpuBase_ = reinterpret_cast<std::uintptr_t>(allocationBase);
        regionBytes_ = isCommitted ? region.RegionSize : 0;
        cpuFallback_ = true;
        return S_OK;
    }

    // Record on the original open list in command order. The buffer enters
    // and leaves this call in COMMON. The caller orders shared-page access
    // across queues and uses the completion fence before CPU consumption or
    // reuse of bytes touched by the GPU.
    HRESULT RecordWrite(ID3D12GraphicsCommandList* list, std::uintptr_t titleAddress, UINT32 value) const
    {
        UINT64 offset;
        std::uintptr_t resolvedCpuAddress = 0;
        const HRESULT validation = ValidateWrite(list, titleAddress, sizeof(value), offset, &resolvedCpuAddress);
        if (FAILED(validation)) {
            return validation;
        }
        if (cpuFallback_) {
            *reinterpret_cast<volatile UINT32*>(resolvedCpuAddress) = value;
            cpuFallbackWriteCount_.fetch_add(1, std::memory_order_relaxed);
            return S_OK;
        }

        Transition(list, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        const HRESULT hr = scarlett_recording::WriteImmediate32(list, buffer_.Get(), offset, value);
        Transition(list, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        return hr;
    }

    // Slot 0x250 writes one aligned QWORD. Store the upload in the current
    // recording's resources before recording the copy. Include each upload
    // in the queue's keepAlive for every submission that executes this list.
    // Drop the recording's references on successful list Reset or destruction.
    HRESULT RecordWrite64(ID3D12GraphicsCommandList* list, std::uintptr_t titleAddress, UINT64 value,
                          std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& recordingUploads) const
    {
        UINT64 offset;
        std::uintptr_t resolvedCpuAddress = 0;
        HRESULT hr = ValidateWrite(list, titleAddress, sizeof(value), offset, &resolvedCpuAddress);
        if (FAILED(hr)) {
            return hr;
        }
        if (cpuFallback_) {
            *reinterpret_cast<volatile UINT64*>(resolvedCpuAddress) = value;
            cpuFallbackWriteCount_.fetch_add(1, std::memory_order_relaxed);
            return S_OK;
        }

        std::byte* ringMapped = nullptr;
        hr = EnsureWrite64Ring(ringMapped);
        if (FAILED(hr)) {
            return hr;
        }
        const UINT64 slotOffset =
            write64RingCursor_.fetch_add(sizeof(UINT64), std::memory_order_relaxed) & (kWrite64RingBytes - 1ull);
        std::memcpy(ringMapped + slotOffset, &value, sizeof(value));
        try {
            recordingUploads.push_back(write64Ring_);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }

        Transition(list, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buffer_.Get(), offset, write64Ring_.Get(), slotOffset, sizeof(value));
        Transition(list, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        return S_OK;
    }

    // Add both references to submission keepAlive alongside the allocator.
    // The bridge must remain alive until the queue retains these references.
    [[nodiscard]] std::array<IUnknown*, 2> SubmissionObjects() const noexcept
    {
        if (cpuFallback_) {
            return {deviceIdentity_.Get(), deviceIdentity_.Get()};
        }
        return {heap_.Get(), buffer_.Get()};
    }

    [[nodiscard]] bool IsCpuFallback() const noexcept { return cpuFallback_; }
    [[nodiscard]] UINT64 CpuFallbackWriteCount() const noexcept
    {
        return cpuFallbackWriteCount_.load(std::memory_order_relaxed);
    }

private:
    static bool IsWritableProtection(DWORD protect) noexcept
    {
        if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }
        const DWORD base = protect & 0xFFu;
        return base == PAGE_READWRITE || base == PAGE_EXECUTE_READWRITE;
    }

    static std::uintptr_t ResolveUmaAlias(std::uintptr_t address) noexcept
    {
        if (!address) {
            return 0;
        }
        using TranslateAliasFn = UINT64(WINAPI*)(UINT64);
        static std::atomic<TranslateAliasFn> s_fn{nullptr};
        TranslateAliasFn fn = s_fn.load(std::memory_order_acquire);
        if (!fn) {
            HMODULE hXmem = GetModuleHandleW(L"xmem.dll");
            if (hXmem) {
                fn = reinterpret_cast<TranslateAliasFn>(
                    GetProcAddress(hXmem, "XMemCompatTranslateAliasAddress"));
                if (fn) {
                    s_fn.store(fn, std::memory_order_release);
                }
            }
        }
        return fn ? static_cast<std::uintptr_t>(fn(static_cast<UINT64>(address))) : address;
    }

    HRESULT ValidateWrite(ID3D12GraphicsCommandList* list, std::uintptr_t address,
                          UINT64 bytes, UINT64& offset, std::uintptr_t* resolvedCpuAddress = nullptr) const
    {
        if (!list || (!buffer_ && !cpuFallback_) || address < cpuBase_) {
            return E_INVALIDARG;
        }
        offset = address - cpuBase_;
        if (offset % bytes != 0 || !scarlett_recording::detail::IsDirectOrCompute(list->GetType())) {
            return E_INVALIDARG;
        }
        if (!cpuFallback_ && offset > regionBytes_ - bytes) {
            return E_INVALIDARG;
        }
        Microsoft::WRL::ComPtr<IUnknown> listDevice;
        const HRESULT ownerHr = list->GetDevice(IID_PPV_ARGS(listDevice.GetAddressOf()));
        if (FAILED(ownerHr)) {
            return ownerHr;
        }
        if (listDevice.Get() != deviceIdentity_.Get()) {
            return E_INVALIDARG;
        }
        if (!cpuFallback_) {
            return S_OK;
        }
        std::uintptr_t effective = address;
        MEMORY_BASIC_INFORMATION targetRegion{};
        bool ok = VirtualQuery(reinterpret_cast<const void*>(effective), &targetRegion, sizeof(targetRegion)) != 0 &&
                  targetRegion.AllocationBase == reinterpret_cast<const void*>(cpuBase_) &&
                  targetRegion.State == MEM_COMMIT && IsWritableProtection(targetRegion.Protect);
        if (!ok) {
            const std::uintptr_t alias = ResolveUmaAlias(address);
            if (alias != address) {
                effective = alias;
                ok = VirtualQuery(reinterpret_cast<const void*>(effective), &targetRegion, sizeof(targetRegion)) != 0 &&
                     targetRegion.State == MEM_COMMIT && IsWritableProtection(targetRegion.Protect);
            }
        }
        if (!ok || targetRegion.RegionSize < bytes) {
            return E_INVALIDARG;
        }
        const auto targetBase = reinterpret_cast<std::uintptr_t>(targetRegion.BaseAddress);
        if (effective < targetBase || effective - targetBase > targetRegion.RegionSize - bytes) {
            return E_INVALIDARG;
        }
        if (resolvedCpuAddress) {
            *resolvedCpuAddress = effective;
        }
        return S_OK;
    }

    void Transition(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES before,
                    D3D12_RESOURCE_STATES after) const
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {buffer_.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &barrier);
    }

    HRESULT EnsureWrite64Ring(std::byte*& outMapped) const noexcept
    {
        outMapped = mappedWrite64Ring_.load(std::memory_order_acquire);
        if (outMapped != nullptr) {
            return S_OK;
        }
        std::lock_guard<std::mutex> lock(write64RingMutex_);
        outMapped = mappedWrite64Ring_.load(std::memory_order_relaxed);
        if (outMapped != nullptr) {
            return S_OK;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        HRESULT hr = deviceIdentity_.As(&device);
        if (FAILED(hr) || !device) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                        D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kWrite64RingBytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Microsoft::WRL::ComPtr<ID3D12Resource> ring;
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ring));
        if (FAILED(hr) || !ring) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0, 0};
        hr = ring->Map(0, &noRead, &mapped);
        if (FAILED(hr) || !mapped) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        write64Ring_.Swap(ring);
        outMapped = static_cast<std::byte*>(mapped);
        mappedWrite64Ring_.store(outMapped, std::memory_order_release);
        return S_OK;
    }

    Microsoft::WRL::ComPtr<IUnknown> deviceIdentity_;
    Microsoft::WRL::ComPtr<ID3D12Heap> heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
    mutable std::mutex write64RingMutex_;
    mutable Microsoft::WRL::ComPtr<ID3D12Resource> write64Ring_;
    mutable std::atomic<std::byte*> mappedWrite64Ring_{nullptr};
    mutable std::atomic<UINT64> write64RingCursor_{0};
    std::uintptr_t cpuBase_ = 0;
    SIZE_T regionBytes_ = 0;
    bool cpuFallback_ = false;
    mutable std::atomic<UINT64> cpuFallbackWriteCount_{0};
};

// ---------------------------------------------------------------------------
// Hardware-probed in-place zero-copy heap support
// (ID3D12Device13::OpenExistingHeapFromAddress1,
//  ID3D12Device3::OpenExistingHeapFromAddress,
//  ID3D12Device3::OpenExistingHeapFromFileMapping).
//
// All D3D12 interfaces are resolved dynamically via COM QueryInterface with
// zero static d3d12.lib imports.
// ---------------------------------------------------------------------------

enum class ScarlettInPlaceHeapMode : uint8_t {
    Auto = 0,
    ForceOn = 1,
    Disabled = 2
};

enum class ScarlettInPlaceHeapSource : uint8_t {
    None = 0,
    Address1 = 1,
    Address = 2,
    FileMapping = 3
};

struct ScarlettInPlaceHeapCapabilities {
    LUID adapterLuid{};
    bool probed = false;
    bool isUma = false;
    bool supportsDevice3 = false;
    bool supportsDevice13 = false;
    bool supportsOpenFromAddress1 = false;
    bool supportsOpenFromAddress = false;
    bool supportsOpenFromFileMapping = false;
    bool supportsPlacedBufferUav = false;
    bool addressHeapIsWriteCombined = false;
    bool fileMappingHeapIsWriteCombined = false;
    HRESULT lastAddress1Hr = E_NOTIMPL;
    HRESULT lastAddress0Hr = E_NOTIMPL;
    HRESULT lastFileMappingHr = E_NOTIMPL;

    [[nodiscard]] bool AnySupported() const noexcept
    {
        return supportsOpenFromAddress1 || supportsOpenFromAddress || supportsOpenFromFileMapping;
    }

    [[nodiscard]] bool SupportsAddressZeroCopy() const noexcept
    {
        return supportsOpenFromAddress1 || supportsOpenFromAddress;
    }
};

struct ScarlettInPlaceHeapTelemetrySnapshot {
    uint64_t inPlaceHeapCreated = 0;
    uint64_t inPlaceHeapBytes = 0;
    uint64_t inPlaceHeapFallback = 0;
    uint64_t inPlaceHeapLiveCount = 0;
    uint64_t inPlaceHeapLiveBytes = 0;
    uint64_t inPlaceHeapPeakBytes = 0;
    uint64_t inPlaceHeapAddress1Count = 0;
    uint64_t inPlaceHeapAddress0Count = 0;
    uint64_t inPlaceHeapFileMappingCount = 0;
    uint64_t inPlaceHeapRetiredPending = 0;
    uint64_t inPlaceHeapFenceWaits = 0;
    uint64_t inPlaceHeapWcReadbackBlocked = 0;
};

class ScarlettInPlaceHeapTelemetry {
public:
    static ScarlettInPlaceHeapTelemetry& Instance() noexcept
    {
        static ScarlettInPlaceHeapTelemetry instance;
        return instance;
    }

    void RecordCreated(uint64_t bytes, ScarlettInPlaceHeapSource source) noexcept
    {
        inPlaceHeapCreated_.fetch_add(1ull, std::memory_order_relaxed);
        inPlaceHeapBytes_.fetch_add(bytes, std::memory_order_relaxed);
        inPlaceHeapLiveCount_.fetch_add(1ull, std::memory_order_relaxed);
        const uint64_t liveAfter =
            inPlaceHeapLiveBytes_.fetch_add(bytes, std::memory_order_acq_rel) + bytes;
        uint64_t peak = inPlaceHeapPeakBytes_.load(std::memory_order_relaxed);
        while (liveAfter > peak &&
               !inPlaceHeapPeakBytes_.compare_exchange_weak(
                   peak, liveAfter, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        }
        switch (source) {
        case ScarlettInPlaceHeapSource::Address1:
            inPlaceHeapAddress1Count_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case ScarlettInPlaceHeapSource::Address:
            inPlaceHeapAddress0Count_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case ScarlettInPlaceHeapSource::FileMapping:
            inPlaceHeapFileMappingCount_.fetch_add(1ull, std::memory_order_relaxed);
            break;
        default:
            break;
        }
    }

    void RecordDestroyed(uint64_t bytes) noexcept
    {
        SatSub(inPlaceHeapLiveCount_, 1ull);
        SatSub(inPlaceHeapLiveBytes_, bytes);
    }

    void RecordFallback() noexcept
    {
        inPlaceHeapFallback_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void RecordRetiredEnqueued() noexcept
    {
        inPlaceHeapRetiredPending_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void RecordRetiredReaped(uint64_t count) noexcept
    {
        SatSub(inPlaceHeapRetiredPending_, count);
    }

    void RecordFenceWait() noexcept
    {
        inPlaceHeapFenceWaits_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void RecordWcReadbackBlocked() noexcept
    {
        inPlaceHeapWcReadbackBlocked_.fetch_add(1ull, std::memory_order_relaxed);
    }

    [[nodiscard]] ScarlettInPlaceHeapTelemetrySnapshot Snapshot() const noexcept
    {
        ScarlettInPlaceHeapTelemetrySnapshot snap{};
        snap.inPlaceHeapCreated = inPlaceHeapCreated_.load(std::memory_order_relaxed);
        snap.inPlaceHeapBytes = inPlaceHeapBytes_.load(std::memory_order_relaxed);
        snap.inPlaceHeapFallback = inPlaceHeapFallback_.load(std::memory_order_relaxed);
        snap.inPlaceHeapLiveCount = inPlaceHeapLiveCount_.load(std::memory_order_relaxed);
        snap.inPlaceHeapLiveBytes = inPlaceHeapLiveBytes_.load(std::memory_order_acquire);
        snap.inPlaceHeapPeakBytes = inPlaceHeapPeakBytes_.load(std::memory_order_acquire);
        snap.inPlaceHeapAddress1Count = inPlaceHeapAddress1Count_.load(std::memory_order_relaxed);
        snap.inPlaceHeapAddress0Count = inPlaceHeapAddress0Count_.load(std::memory_order_relaxed);
        snap.inPlaceHeapFileMappingCount = inPlaceHeapFileMappingCount_.load(std::memory_order_relaxed);
        snap.inPlaceHeapRetiredPending = inPlaceHeapRetiredPending_.load(std::memory_order_relaxed);
        snap.inPlaceHeapFenceWaits = inPlaceHeapFenceWaits_.load(std::memory_order_relaxed);
        snap.inPlaceHeapWcReadbackBlocked = inPlaceHeapWcReadbackBlocked_.load(std::memory_order_relaxed);
        return snap;
    }

    void ResetForTesting() noexcept
    {
        inPlaceHeapCreated_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapBytes_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapFallback_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapLiveCount_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapLiveBytes_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapPeakBytes_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapAddress1Count_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapAddress0Count_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapFileMappingCount_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapRetiredPending_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapFenceWaits_.store(0ull, std::memory_order_relaxed);
        inPlaceHeapWcReadbackBlocked_.store(0ull, std::memory_order_relaxed);
    }

private:
    static void SatSub(std::atomic<uint64_t>& counter, uint64_t delta) noexcept
    {
        uint64_t cur = counter.load(std::memory_order_relaxed);
        for (;;) {
            const uint64_t next = (cur > delta) ? (cur - delta) : 0ull;
            if (counter.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    std::atomic<uint64_t> inPlaceHeapCreated_{0ull};
    std::atomic<uint64_t> inPlaceHeapBytes_{0ull};
    std::atomic<uint64_t> inPlaceHeapFallback_{0ull};
    std::atomic<uint64_t> inPlaceHeapLiveCount_{0ull};
    std::atomic<uint64_t> inPlaceHeapLiveBytes_{0ull};
    std::atomic<uint64_t> inPlaceHeapPeakBytes_{0ull};
    std::atomic<uint64_t> inPlaceHeapAddress1Count_{0ull};
    std::atomic<uint64_t> inPlaceHeapAddress0Count_{0ull};
    std::atomic<uint64_t> inPlaceHeapFileMappingCount_{0ull};
    std::atomic<uint64_t> inPlaceHeapRetiredPending_{0ull};
    std::atomic<uint64_t> inPlaceHeapFenceWaits_{0ull};
    std::atomic<uint64_t> inPlaceHeapWcReadbackBlocked_{0ull};
};

namespace scarlett_inplace_detail {

inline std::atomic<uint8_t>& ModeOverrideSlot() noexcept
{
    // 0xFF = unset (read PC_COMPAT_INPLACE_HEAP env var)
    static std::atomic<uint8_t> overrideMode{0xFFu};
    return overrideMode;
}

inline bool EqualsIgnoreCaseAscii(const wchar_t* a, const wchar_t* b) noexcept
{
    if (!a || !b) {
        return false;
    }
    while (*a != L'\0' && *b != L'\0') {
        if (std::towlower(*a) != std::towlower(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == L'\0' && *b == L'\0';
}

inline ScarlettInPlaceHeapMode ReadModeFromEnvironment() noexcept
{
    wchar_t value[32]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_INPLACE_HEAP", value, 32u);
    if (len == 0u || len >= 32u) {
        return ScarlettInPlaceHeapMode::Auto;
    }
    if (EqualsIgnoreCaseAscii(value, L"0") ||
        EqualsIgnoreCaseAscii(value, L"off") ||
        EqualsIgnoreCaseAscii(value, L"false") ||
        EqualsIgnoreCaseAscii(value, L"disable") ||
        EqualsIgnoreCaseAscii(value, L"disabled")) {
        return ScarlettInPlaceHeapMode::Disabled;
    }
    if (EqualsIgnoreCaseAscii(value, L"1") ||
        EqualsIgnoreCaseAscii(value, L"on") ||
        EqualsIgnoreCaseAscii(value, L"true") ||
        EqualsIgnoreCaseAscii(value, L"force") ||
        EqualsIgnoreCaseAscii(value, L"enable") ||
        EqualsIgnoreCaseAscii(value, L"enabled")) {
        return ScarlettInPlaceHeapMode::ForceOn;
    }
    return ScarlettInPlaceHeapMode::Auto;
}

inline bool IsPageReadable(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READONLY || base == PAGE_READWRITE ||
           base == PAGE_WRITECOPY || base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
}

inline bool IsPageWritable(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READWRITE || base == PAGE_EXECUTE_READWRITE;
}

inline bool IsPageWriteCombinedOrUncached(DWORD protect) noexcept
{
    return (protect & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0u;
}

inline HRESULT TryCreatePlacedBufferOnExistingHeap(
    ID3D12Device* device,
    ID3D12Heap* heap,
    UINT64 widthBytes,
    bool allowUav,
    bool requireUav,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outBuffer,
    bool& outHasUav) noexcept
{
    outBuffer.Reset();
    outHasUav = false;
    if (!device || !heap || widthBytes == 0ull) {
        return E_INVALIDARG;
    }
    const D3D12_HEAP_DESC heapDesc = heap->GetDesc();
    if (heapDesc.SizeInBytes < widthBytes) {
        return E_INVALIDARG;
    }
    if ((heapDesc.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS) != 0) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0ull;
    desc.Width = widthBytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1u;
    desc.SampleDesc.Quality = 0u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if ((heapDesc.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER) != 0) {
        desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(desc.Flags) | static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER));
    }

    if (allowUav || requireUav) {
        D3D12_RESOURCE_DESC uavDesc = desc;
        uavDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(uavDesc.Flags) | static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        Microsoft::WRL::ComPtr<ID3D12Resource> uavBuf;
        const HRESULT hrUav = device->CreatePlacedResource(
            heap, 0ull, &uavDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(uavBuf.GetAddressOf()));
        if (SUCCEEDED(hrUav) && uavBuf && uavBuf->GetGPUVirtualAddress() != 0ull) {
            outBuffer.Swap(uavBuf);
            outHasUav = true;
            return S_OK;
        }
        if (requireUav) {
            return FAILED(hrUav) ? hrUav : DXGI_ERROR_UNSUPPORTED;
        }
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    const HRESULT hr = device->CreatePlacedResource(
        heap, 0ull, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(buf.GetAddressOf()));
    if (FAILED(hr) || !buf) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (buf->GetGPUVirtualAddress() == 0ull) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    outBuffer.Swap(buf);
    outHasUav = false;
    return S_OK;
}

struct CapabilityCache {
    static constexpr size_t kMaxAdapters = 4u;
    std::mutex mutex;
    std::array<ScarlettInPlaceHeapCapabilities, kMaxAdapters> entries{};
    size_t count = 0u;
};

inline CapabilityCache& GetCapabilityCache() noexcept
{
    static CapabilityCache cache;
    return cache;
}

}  // namespace scarlett_inplace_detail

inline ScarlettInPlaceHeapMode QueryScarlettInPlaceHeapMode() noexcept
{
    const uint8_t overrideVal = scarlett_inplace_detail::ModeOverrideSlot().load(std::memory_order_acquire);
    if (overrideVal <= static_cast<uint8_t>(ScarlettInPlaceHeapMode::Disabled)) {
        return static_cast<ScarlettInPlaceHeapMode>(overrideVal);
    }
    static const ScarlettInPlaceHeapMode envMode = scarlett_inplace_detail::ReadModeFromEnvironment();
    return envMode;
}

inline void SetScarlettInPlaceHeapModeOverride(ScarlettInPlaceHeapMode mode) noexcept
{
    scarlett_inplace_detail::ModeOverrideSlot().store(
        static_cast<uint8_t>(mode), std::memory_order_release);
}

inline void ClearScarlettInPlaceHeapModeOverride() noexcept
{
    scarlett_inplace_detail::ModeOverrideSlot().store(0xFFu, std::memory_order_release);
}

// Probes ID3D12Device13::OpenExistingHeapFromAddress1,
// ID3D12Device3::OpenExistingHeapFromAddress, and
// ID3D12Device3::OpenExistingHeapFromFileMapping on the given adapter and
// caches the result per adapter LUID.
inline ScarlettInPlaceHeapCapabilities ProbeScarlettInPlaceHeapCapabilities(
    ID3D12Device* device,
    bool forceReprobe = false) noexcept
{
    ScarlettInPlaceHeapCapabilities caps{};
    if (!device) {
        return caps;
    }

    const LUID luid = device->GetAdapterLuid();
    auto& cache = scarlett_inplace_detail::GetCapabilityCache();
    if (!forceReprobe) {
        std::lock_guard<std::mutex> lock(cache.mutex);
        for (size_t i = 0u; i < cache.count; ++i) {
            if (cache.entries[i].probed &&
                cache.entries[i].adapterLuid.LowPart == luid.LowPart &&
                cache.entries[i].adapterLuid.HighPart == luid.HighPart) {
                return cache.entries[i];
            }
        }
    }

    caps.adapterLuid = luid;
    caps.probed = true;

    D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch)))) {
        caps.isUma = (arch.UMA != FALSE);
    }

    Microsoft::WRL::ComPtr<ID3D12Device3> device3;
    caps.supportsDevice3 = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(device3.GetAddressOf()))) &&
                           device3 != nullptr;

    Microsoft::WRL::ComPtr<ID3D12Device13> device13;
    caps.supportsDevice13 = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(device13.GetAddressOf()))) &&
                            device13 != nullptr;

    constexpr SIZE_T kProbeBytes = ScarlettGpuSharedMemory::kPageBytes;
    void* probePage = VirtualAlloc(nullptr, kProbeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (probePage) {
        if (caps.supportsDevice13) {
            Microsoft::WRL::ComPtr<ID3D12Heap> heap;
            const HRESULT hr = device13->OpenExistingHeapFromAddress1(
                probePage, kProbeBytes, IID_PPV_ARGS(heap.GetAddressOf()));
            caps.lastAddress1Hr = hr;
            if (SUCCEEDED(hr) && heap) {
                const D3D12_HEAP_DESC hd = heap->GetDesc();
                caps.addressHeapIsWriteCombined =
                    (hd.Properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);
                Microsoft::WRL::ComPtr<ID3D12Resource> buf;
                bool hasUav = false;
                const HRESULT bufHr = scarlett_inplace_detail::TryCreatePlacedBufferOnExistingHeap(
                    device, heap.Get(), kProbeBytes, true, false, buf, hasUav);
                if (SUCCEEDED(bufHr)) {
                    caps.supportsOpenFromAddress1 = true;
                    caps.supportsPlacedBufferUav = caps.supportsPlacedBufferUav || hasUav;
                } else {
                    caps.lastAddress1Hr = bufHr;
                }
                buf.Reset();
                heap.Reset();
            }
        }
        if (caps.supportsDevice3) {
            Microsoft::WRL::ComPtr<ID3D12Heap> heap;
            const HRESULT hr = device3->OpenExistingHeapFromAddress(
                probePage, IID_PPV_ARGS(heap.GetAddressOf()));
            caps.lastAddress0Hr = hr;
            if (SUCCEEDED(hr) && heap) {
                const D3D12_HEAP_DESC hd = heap->GetDesc();
                if (!caps.supportsOpenFromAddress1) {
                    caps.addressHeapIsWriteCombined =
                        (hd.Properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);
                }
                Microsoft::WRL::ComPtr<ID3D12Resource> buf;
                bool hasUav = false;
                const HRESULT bufHr = scarlett_inplace_detail::TryCreatePlacedBufferOnExistingHeap(
                    device, heap.Get(), kProbeBytes, true, false, buf, hasUav);
                if (SUCCEEDED(bufHr)) {
                    caps.supportsOpenFromAddress = true;
                    caps.supportsPlacedBufferUav = caps.supportsPlacedBufferUav || hasUav;
                } else {
                    caps.lastAddress0Hr = bufHr;
                }
                buf.Reset();
                heap.Reset();
            }
        }
        VirtualFree(probePage, 0, MEM_RELEASE);
    }

    if (caps.supportsDevice3) {
        HANDLE probeMapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u,
            static_cast<DWORD>(kProbeBytes), nullptr);
        if (probeMapping) {
            Microsoft::WRL::ComPtr<ID3D12Heap> heap;
            const HRESULT hr = device3->OpenExistingHeapFromFileMapping(
                probeMapping, IID_PPV_ARGS(heap.GetAddressOf()));
            caps.lastFileMappingHr = hr;
            if (SUCCEEDED(hr) && heap) {
                const D3D12_HEAP_DESC hd = heap->GetDesc();
                caps.fileMappingHeapIsWriteCombined =
                    (hd.Properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);
                Microsoft::WRL::ComPtr<ID3D12Resource> buf;
                bool hasUav = false;
                const HRESULT bufHr = scarlett_inplace_detail::TryCreatePlacedBufferOnExistingHeap(
                    device, heap.Get(), kProbeBytes, true, false, buf, hasUav);
                if (SUCCEEDED(bufHr)) {
                    caps.supportsOpenFromFileMapping = true;
                    caps.supportsPlacedBufferUav = caps.supportsPlacedBufferUav || hasUav;
                } else {
                    caps.lastFileMappingHr = bufHr;
                }
                buf.Reset();
                heap.Reset();
            }
            CloseHandle(probeMapping);
        }
    }

    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        for (size_t i = 0u; i < cache.count; ++i) {
            if (cache.entries[i].adapterLuid.LowPart == luid.LowPart &&
                cache.entries[i].adapterLuid.HighPart == luid.HighPart) {
                cache.entries[i] = caps;
                return caps;
            }
        }
        if (cache.count < scarlett_inplace_detail::CapabilityCache::kMaxAdapters) {
            cache.entries[cache.count++] = caps;
        }
    }
    return caps;
}

struct ScarlettInPlaceHeapOpenOptions {
    SIZE_T minHeapBytes = ScarlettGpuSharedMemory::kPageBytes;
    SIZE_T maxHeapBytes = 512u * 1024u * 1024u;
    bool allowUav = false;
    bool requireUav = false;
    bool requireWritableCpuPages = false;
    bool requireCpuReadbackSafe = false;
    bool allowSubrangeRounding = true;
    bool retainMappingHandle = true;
    const wchar_t* debugName = nullptr;
};

// Zero-copy GPU heap wrapping existing committed CPU memory or a Win32 file
// mapping handle. Tracks GPU fence retirement so the heap, placed resource,
// and any retained section handle are never destroyed while GPU work is pending,
// and blocks accidental CPU readback if the heap is write-combined.
class ScarlettInPlaceHeap {
public:
    static constexpr SIZE_T kAlignmentBytes = ScarlettGpuSharedMemory::kPageBytes;
    static constexpr DWORD kDefaultDestroyWaitTimeoutMs = 5000u;

    ScarlettInPlaceHeap() noexcept = default;

    ~ScarlettInPlaceHeap() noexcept
    {
        static_cast<void>(ResetAndRelease(kDefaultDestroyWaitTimeoutMs));
    }

    ScarlettInPlaceHeap(const ScarlettInPlaceHeap&) = delete;
    ScarlettInPlaceHeap& operator=(const ScarlettInPlaceHeap&) = delete;

    HRESULT OpenFromAddress(
        ID3D12Device* device,
        const void* cpuAddress,
        SIZE_T requestedBytes,
        const ScarlettInPlaceHeapOpenOptions& options = {}) noexcept
    {
        auto& telemetry = ScarlettInPlaceHeapTelemetry::Instance();
        if (!device || !cpuAddress || requestedBytes == 0u) {
            telemetry.RecordFallback();
            return E_INVALIDARG;
        }
        if (IsOpen()) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }

        const ScarlettInPlaceHeapMode mode = QueryScarlettInPlaceHeapMode();
        if (mode == ScarlettInPlaceHeapMode::Disabled) {
            telemetry.RecordFallback();
            return DXGI_ERROR_UNSUPPORTED;
        }

        const auto rawBegin = reinterpret_cast<std::uintptr_t>(cpuAddress);
        if (requestedBytes > (static_cast<SIZE_T>(-1) - rawBegin)) {
            telemetry.RecordFallback();
            return E_INVALIDARG;
        }
        std::uintptr_t alignedBegin = rawBegin;
        SIZE_T alignedBytes = requestedBytes;
        if ((rawBegin % kAlignmentBytes) != 0u || (requestedBytes % kAlignmentBytes) != 0u) {
            if (!options.allowSubrangeRounding) {
                telemetry.RecordFallback();
                return E_INVALIDARG;
            }
            alignedBegin = rawBegin & ~(static_cast<std::uintptr_t>(kAlignmentBytes - 1u));
            const std::uintptr_t rawEnd = rawBegin + requestedBytes;
            if (alignedBegin < kAlignmentBytes ||
                rawEnd > (static_cast<std::uintptr_t>(-1) - (kAlignmentBytes - 1u))) {
                telemetry.RecordFallback();
                return E_INVALIDARG;
            }
            const std::uintptr_t alignedEnd =
                (rawEnd + (kAlignmentBytes - 1u)) & ~(static_cast<std::uintptr_t>(kAlignmentBytes - 1u));
            if (alignedEnd <= alignedBegin) {
                telemetry.RecordFallback();
                return E_INVALIDARG;
            }
            alignedBytes = static_cast<SIZE_T>(alignedEnd - alignedBegin);
        }
        if (alignedBytes < options.minHeapBytes || alignedBytes > options.maxHeapBytes) {
            telemetry.RecordFallback();
            return DXGI_ERROR_UNSUPPORTED;
        }

        // Walk VirtualQuery over the full aligned span to ensure every page is
        // committed and check write-combined / writability attributes.
        bool singleFullAllocation = false;
        bool anyWriteCombinedPage = false;
        bool allWritablePages = true;
        {
            const std::uintptr_t spanEnd = alignedBegin + alignedBytes;
            bool firstRegion = true;
            void* firstAllocBase = nullptr;
            for (std::uintptr_t cursor = alignedBegin; cursor < spanEnd;) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi)) ||
                    mbi.State != MEM_COMMIT ||
                    (mbi.Type != MEM_PRIVATE && mbi.Type != MEM_MAPPED)) {
                    telemetry.RecordFallback();
                    return E_INVALIDARG;
                }
                if (!scarlett_inplace_detail::IsPageReadable(mbi.Protect)) {
                    telemetry.RecordFallback();
                    return HRESULT_FROM_WIN32(ERROR_NOACCESS);
                }
                const bool writable = scarlett_inplace_detail::IsPageWritable(mbi.Protect);
                if (options.requireWritableCpuPages && !writable) {
                    telemetry.RecordFallback();
                    return HRESULT_FROM_WIN32(ERROR_NOACCESS);
                }
                allWritablePages = allWritablePages && writable;
                if (scarlett_inplace_detail::IsPageWriteCombinedOrUncached(mbi.Protect)) {
                    anyWriteCombinedPage = true;
                }
                const auto regionBegin = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
                if (mbi.RegionSize == 0u ||
                    mbi.RegionSize > (static_cast<SIZE_T>(-1) - regionBegin) ||
                    regionBegin + mbi.RegionSize <= cursor) {
                    telemetry.RecordFallback();
                    return E_INVALIDARG;
                }
                if (firstRegion) {
                    firstRegion = false;
                    firstAllocBase = mbi.AllocationBase;
                    singleFullAllocation =
                        (mbi.AllocationBase == reinterpret_cast<void*>(alignedBegin)) &&
                        (mbi.BaseAddress == reinterpret_cast<void*>(alignedBegin)) &&
                        (mbi.RegionSize == alignedBytes);
                } else if (mbi.AllocationBase != firstAllocBase) {
                    singleFullAllocation = false;
                }
                cursor = regionBegin + mbi.RegionSize;
            }
        }

        if (options.requireCpuReadbackSafe && anyWriteCombinedPage) {
            telemetry.RecordWcReadbackBlocked();
            telemetry.RecordFallback();
            return DXGI_ERROR_UNSUPPORTED;
        }

        ScarlettInPlaceHeapCapabilities caps{};
        if (mode == ScarlettInPlaceHeapMode::Auto) {
            caps = ProbeScarlettInPlaceHeapCapabilities(device);
            if (!caps.SupportsAddressZeroCopy()) {
                telemetry.RecordFallback();
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (options.requireCpuReadbackSafe && caps.addressHeapIsWriteCombined) {
                telemetry.RecordWcReadbackBlocked();
                telemetry.RecordFallback();
                return DXGI_ERROR_UNSUPPORTED;
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        ScarlettInPlaceHeapSource source = ScarlettInPlaceHeapSource::None;
        HRESULT openHr = E_NOTIMPL;

        // Prefer ID3D12Device13::OpenExistingHeapFromAddress1 because it accepts
        // explicit 64 KiB-aligned sub-ranges inside larger pools.
        const bool tryAddress1 =
            (mode == ScarlettInPlaceHeapMode::ForceOn) || caps.supportsOpenFromAddress1;
        if (tryAddress1) {
            Microsoft::WRL::ComPtr<ID3D12Device13> device13;
            if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(device13.GetAddressOf()))) && device13) {
                openHr = device13->OpenExistingHeapFromAddress1(
                    reinterpret_cast<const void*>(alignedBegin), alignedBytes,
                    IID_PPV_ARGS(heap.GetAddressOf()));
                if (SUCCEEDED(openHr) && heap) {
                    source = ScarlettInPlaceHeapSource::Address1;
                } else {
                    heap.Reset();
                }
            }
        }

        // Fallback to ID3D12Device3::OpenExistingHeapFromAddress when the span
        // matches a full single Win32 allocation.
        const bool tryAddress0 =
            !heap && singleFullAllocation &&
            ((mode == ScarlettInPlaceHeapMode::ForceOn) || caps.supportsOpenFromAddress);
        if (tryAddress0) {
            Microsoft::WRL::ComPtr<ID3D12Device3> device3;
            if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(device3.GetAddressOf()))) && device3) {
                openHr = device3->OpenExistingHeapFromAddress(
                    reinterpret_cast<const void*>(alignedBegin),
                    IID_PPV_ARGS(heap.GetAddressOf()));
                if (SUCCEEDED(openHr) && heap) {
                    source = ScarlettInPlaceHeapSource::Address;
                } else {
                    heap.Reset();
                }
            }
        }

        if (!heap) {
            telemetry.RecordFallback();
            return FAILED(openHr) ? openHr : DXGI_ERROR_UNSUPPORTED;
        }

        const D3D12_HEAP_DESC heapDesc = heap->GetDesc();
        const bool heapIsWc =
            anyWriteCombinedPage ||
            (heapDesc.Properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);
        if (options.requireCpuReadbackSafe && heapIsWc) {
            telemetry.RecordWcReadbackBlocked();
            telemetry.RecordFallback();
            return DXGI_ERROR_UNSUPPORTED;
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        bool hasUav = false;
        const HRESULT bufHr = scarlett_inplace_detail::TryCreatePlacedBufferOnExistingHeap(
            device, heap.Get(), alignedBytes, options.allowUav, options.requireUav, buffer, hasUav);
        if (FAILED(bufHr) || !buffer) {
            telemetry.RecordFallback();
            return FAILED(bufHr) ? bufHr : DXGI_ERROR_UNSUPPORTED;
        }
        if (options.debugName) {
            static_cast<void>(buffer->SetName(options.debugName));
        }

        return FinalizeOpen(
            device, std::move(heap), std::move(buffer), heapDesc, source,
            reinterpret_cast<std::uintptr_t>(cpuAddress), allWritablePages, heapIsWc, hasUav,
            alignedBytes, requestedBytes, static_cast<SIZE_T>(rawBegin - alignedBegin), nullptr);
    }

    HRESULT OpenFromFileMapping(
        ID3D12Device* device,
        HANDLE fileMappingHandle,
        SIZE_T requestedBytes = 0u,
        const void* cpuView = nullptr,
        const ScarlettInPlaceHeapOpenOptions& options = {}) noexcept
    {
        auto& telemetry = ScarlettInPlaceHeapTelemetry::Instance();
        if (!device || !fileMappingHandle || fileMappingHandle == INVALID_HANDLE_VALUE) {
            telemetry.RecordFallback();
            return E_INVALIDARG;
        }
        if (IsOpen()) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }

        const ScarlettInPlaceHeapMode mode = QueryScarlettInPlaceHeapMode();
        if (mode == ScarlettInPlaceHeapMode::Disabled) {
            telemetry.RecordFallback();
            return DXGI_ERROR_UNSUPPORTED;
        }

        if (mode == ScarlettInPlaceHeapMode::Auto) {
            const auto caps = ProbeScarlettInPlaceHeapCapabilities(device);
            if (!caps.supportsOpenFromFileMapping) {
                telemetry.RecordFallback();
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (options.requireCpuReadbackSafe && caps.fileMappingHeapIsWriteCombined) {
                telemetry.RecordWcReadbackBlocked();
                telemetry.RecordFallback();
                return DXGI_ERROR_UNSUPPORTED;
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Device3> device3;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(device3.GetAddressOf()));
        if (FAILED(hr) || !device3) {
            telemetry.RecordFallback();
            return FAILED(hr) ? hr : E_NOINTERFACE;
        }

        HANDLE retainedHandle = nullptr;
        if (options.retainMappingHandle) {
            if (!DuplicateHandle(
                    GetCurrentProcess(), fileMappingHandle, GetCurrentProcess(),
                    &retainedHandle, 0u, FALSE, DUPLICATE_SAME_ACCESS)) {
                telemetry.RecordFallback();
                return HRESULT_FROM_WIN32(GetLastError());
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        hr = device3->OpenExistingHeapFromFileMapping(
            retainedHandle ? retainedHandle : fileMappingHandle,
            IID_PPV_ARGS(heap.GetAddressOf()));
        if (FAILED(hr) || !heap) {
            if (retainedHandle) {
                CloseHandle(retainedHandle);
            }
            telemetry.RecordFallback();
            return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
        }

        const D3D12_HEAP_DESC heapDesc = heap->GetDesc();
        const SIZE_T heapSize = static_cast<SIZE_T>(heapDesc.SizeInBytes);
        if (heapSize < options.minHeapBytes || heapSize > options.maxHeapBytes ||
            (requestedBytes > 0u && requestedBytes > heapSize)) {
            heap.Reset();
            if (retainedHandle) {
                CloseHandle(retainedHandle);
            }
            telemetry.RecordFallback();
            return DXGI_ERROR_UNSUPPORTED;
        }

        bool viewWriteCombined = false;
        bool viewWritable = false;
        if (cpuView) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(cpuView, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT) {
                viewWritable = scarlett_inplace_detail::IsPageWritable(mbi.Protect);
                viewWriteCombined = scarlett_inplace_detail::IsPageWriteCombinedOrUncached(mbi.Protect);
            }
        }
        const bool heapIsWc =
            viewWriteCombined ||
            (heapDesc.Properties.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);
        if (options.requireCpuReadbackSafe && heapIsWc) {
            heap.Reset();
            if (retainedHandle) {
                CloseHandle(retainedHandle);
            }
            telemetry.RecordWcReadbackBlocked();
            telemetry.RecordFallback();
            return DXGI_ERROR_UNSUPPORTED;
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        bool hasUav = false;
        const HRESULT bufHr = scarlett_inplace_detail::TryCreatePlacedBufferOnExistingHeap(
            device, heap.Get(), heapSize, options.allowUav, options.requireUav, buffer, hasUav);
        if (FAILED(bufHr) || !buffer) {
            heap.Reset();
            if (retainedHandle) {
                CloseHandle(retainedHandle);
            }
            telemetry.RecordFallback();
            return FAILED(bufHr) ? bufHr : DXGI_ERROR_UNSUPPORTED;
        }
        if (options.debugName) {
            static_cast<void>(buffer->SetName(options.debugName));
        }

        const SIZE_T effectiveRequested = (requestedBytes > 0u) ? requestedBytes : heapSize;
        return FinalizeOpen(
            device, std::move(heap), std::move(buffer), heapDesc,
            ScarlettInPlaceHeapSource::FileMapping,
            reinterpret_cast<std::uintptr_t>(cpuView), viewWritable, heapIsWc, hasUav,
            heapSize, effectiveRequested, 0u, retainedHandle);
    }

    // Records a GPU fence value that must complete before this heap may be
    // unmapped or destroyed. Safe to call across threads.
    void TrackFence(ID3D12Fence* fence, UINT64 fenceValue) noexcept
    {
        if (!fence || fenceValue == 0ull) {
            return;
        }
        Microsoft::WRL::ComPtr<ID3D12Fence> oldFence;
        UINT64 oldValue = 0ull;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            if (pendingFence_.Get() == fence) {
                if (fenceValue > pendingFenceValue_) {
                    pendingFenceValue_ = fenceValue;
                }
                return;
            }
            if (pendingFence_ && pendingFenceValue_ > 0ull) {
                const UINT64 done = pendingFence_->GetCompletedValue();
                if (done != UINT64_MAX && done < pendingFenceValue_) {
                    oldFence = pendingFence_;
                    oldValue = pendingFenceValue_;
                }
            }
            pendingFence_ = fence;
            pendingFenceValue_ = fenceValue;
        }
        if (oldFence && oldValue > 0ull) {
            static_cast<void>(WaitFenceValue(oldFence.Get(), oldValue, kDefaultDestroyWaitTimeoutMs));
        }
    }

    [[nodiscard]] bool IsGpuIdle() const noexcept
    {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 value = 0ull;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            fence = pendingFence_;
            value = pendingFenceValue_;
        }
        if (!fence || value == 0ull) {
            return true;
        }
        const UINT64 completed = fence->GetCompletedValue();
        return completed == UINT64_MAX || completed >= value;
    }

    HRESULT WaitForGpuIdle(DWORD timeoutMs = kDefaultDestroyWaitTimeoutMs) const noexcept
    {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 value = 0ull;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            fence = pendingFence_;
            value = pendingFenceValue_;
        }
        if (!fence || value == 0ull) {
            return S_OK;
        }
        return WaitFenceValue(fence.Get(), value, timeoutMs);
    }

    // Waits for any tracked GPU fence to complete before releasing the placed
    // resource, in-place heap, and retained file-mapping handle.
    HRESULT ResetAndRelease(DWORD waitTimeoutMs = kDefaultDestroyWaitTimeoutMs) noexcept
    {
        HRESULT waitHr = S_OK;
        if (buffer_ || heap_ || ownedMappingHandle_) {
            waitHr = WaitForGpuIdle(waitTimeoutMs);
        }
        const bool wasOpen = (heap_ != nullptr);
        const uint64_t releasedBytes = static_cast<uint64_t>(heapSizeBytes_);

        buffer_.Reset();
        heap_.Reset();
        deviceIdentity_.Reset();
        if (ownedMappingHandle_) {
            CloseHandle(ownedMappingHandle_);
            ownedMappingHandle_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            pendingFence_.Reset();
            pendingFenceValue_ = 0ull;
        }
        heapDesc_ = {};
        source_ = ScarlettInPlaceHeapSource::None;
        baseGpuVa_ = 0ull;
        cpuAddress_ = 0u;
        heapSizeBytes_ = 0u;
        requestedBytes_ = 0u;
        byteOffsetInHeap_ = 0u;
        cpuWritable_ = false;
        isWriteCombined_ = false;
        hasUav_ = false;

        if (wasOpen) {
            ScarlettInPlaceHeapTelemetry::Instance().RecordDestroyed(releasedBytes);
        }
        return waitHr;
    }

    [[nodiscard]] bool IsOpen() const noexcept { return heap_ != nullptr && buffer_ != nullptr; }
    [[nodiscard]] ScarlettInPlaceHeapSource Source() const noexcept { return source_; }
    [[nodiscard]] ID3D12Heap* Heap() const noexcept { return heap_.Get(); }
    [[nodiscard]] ID3D12Resource* Resource() const noexcept { return buffer_.Get(); }
    [[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS BaseGpuVirtualAddress() const noexcept { return baseGpuVa_; }
    [[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS GpuVirtualAddress() const noexcept
    {
        return (baseGpuVa_ != 0ull) ? (baseGpuVa_ + static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(byteOffsetInHeap_)) : 0ull;
    }
    [[nodiscard]] SIZE_T HeapSizeBytes() const noexcept { return heapSizeBytes_; }
    [[nodiscard]] SIZE_T RequestedSizeBytes() const noexcept { return requestedBytes_; }
    [[nodiscard]] SIZE_T ByteOffsetInHeap() const noexcept { return byteOffsetInHeap_; }
    [[nodiscard]] bool HasUav() const noexcept { return hasUav_; }
    [[nodiscard]] D3D12_HEAP_DESC HeapDesc() const noexcept { return heapDesc_; }
    [[nodiscard]] bool IsWriteCombined() const noexcept { return isWriteCombined_; }
    [[nodiscard]] bool IsCpuReadbackSafe() const noexcept
    {
        return IsOpen() && cpuAddress_ != 0u && !isWriteCombined_;
    }

    [[nodiscard]] void* CpuAddressForWrite() const noexcept
    {
        return (IsOpen() && cpuAddress_ != 0u && cpuWritable_)
            ? reinterpret_cast<void*>(cpuAddress_)
            : nullptr;
    }

    // Returns nullptr and increments wc-readback telemetry if the heap is
    // write-combined so callers never accidentally read back WC GPU memory.
    [[nodiscard]] const void* CpuAddressForRead() const noexcept
    {
        if (!IsOpen() || cpuAddress_ == 0u) {
            return nullptr;
        }
        if (isWriteCombined_) {
            ScarlettInPlaceHeapTelemetry::Instance().RecordWcReadbackBlocked();
            return nullptr;
        }
        return reinterpret_cast<const void*>(cpuAddress_);
    }

    [[nodiscard]] std::array<IUnknown*, 2> SubmissionObjects() const noexcept
    {
        return {heap_.Get(), buffer_.Get()};
    }

private:
    static HRESULT WaitFenceValue(ID3D12Fence* fence, UINT64 value, DWORD timeoutMs) noexcept
    {
        if (!fence || value == 0ull) {
            return S_OK;
        }
        const UINT64 completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX || completed >= value) {
            return S_OK;
        }
        ScarlettInPlaceHeapTelemetry::Instance().RecordFenceWait();
        HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!evt) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        const HRESULT setHr = fence->SetEventOnCompletion(value, evt);
        if (FAILED(setHr)) {
            CloseHandle(evt);
            return setHr;
        }
        const DWORD waitRes = WaitForSingleObject(evt, timeoutMs);
        CloseHandle(evt);
        if (waitRes == WAIT_OBJECT_0) {
            return S_OK;
        }
        if (waitRes == WAIT_TIMEOUT) {
            return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        }
        return HRESULT_FROM_WIN32(GetLastError());
    }

    HRESULT FinalizeOpen(
        ID3D12Device* device,
        Microsoft::WRL::ComPtr<ID3D12Heap> heap,
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer,
        const D3D12_HEAP_DESC& heapDesc,
        ScarlettInPlaceHeapSource source,
        std::uintptr_t cpuAddress,
        bool cpuWritable,
        bool isWriteCombined,
        bool hasUav,
        SIZE_T heapSizeBytes,
        SIZE_T requestedBytes,
        SIZE_T byteOffsetInHeap,
        HANDLE ownedMappingHandle) noexcept
    {
        Microsoft::WRL::ComPtr<IUnknown> identity;
        const HRESULT idHr = device->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()));
        if (FAILED(idHr)) {
            if (ownedMappingHandle) {
                CloseHandle(ownedMappingHandle);
            }
            ScarlettInPlaceHeapTelemetry::Instance().RecordFallback();
            return idHr;
        }

        deviceIdentity_.Swap(identity);
        heap_.Swap(heap);
        buffer_.Swap(buffer);
        heapDesc_ = heapDesc;
        source_ = source;
        baseGpuVa_ = buffer_->GetGPUVirtualAddress();
        cpuAddress_ = cpuAddress;
        heapSizeBytes_ = heapSizeBytes;
        requestedBytes_ = requestedBytes;
        byteOffsetInHeap_ = byteOffsetInHeap;
        cpuWritable_ = cpuWritable;
        isWriteCombined_ = isWriteCombined;
        hasUav_ = hasUav;
        ownedMappingHandle_ = ownedMappingHandle;
        ScarlettInPlaceHeapTelemetry::Instance().RecordCreated(
            static_cast<uint64_t>(heapSizeBytes_), source_);
        return S_OK;
    }

    Microsoft::WRL::ComPtr<IUnknown> deviceIdentity_;
    Microsoft::WRL::ComPtr<ID3D12Heap> heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
    HANDLE ownedMappingHandle_ = nullptr;
    D3D12_HEAP_DESC heapDesc_{};
    ScarlettInPlaceHeapSource source_ = ScarlettInPlaceHeapSource::None;
    D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa_ = 0ull;
    std::uintptr_t cpuAddress_ = 0u;
    SIZE_T heapSizeBytes_ = 0u;
    SIZE_T requestedBytes_ = 0u;
    SIZE_T byteOffsetInHeap_ = 0u;
    bool cpuWritable_ = false;
    bool isWriteCombined_ = false;
    bool hasUav_ = false;

    mutable std::mutex fenceMutex_;
    Microsoft::WRL::ComPtr<ID3D12Fence> pendingFence_;
    UINT64 pendingFenceValue_ = 0ull;
};

// Fence-gated deferred retirement queue for ScarlettInPlaceHeap objects.
// Guarantees no in-place heap is unmapped or destroyed while GPU work is active.
class ScarlettInPlaceHeapRetireQueue {
public:
    ~ScarlettInPlaceHeapRetireQueue() noexcept
    {
        static_cast<void>(DrainAndWait(ScarlettInPlaceHeap::kDefaultDestroyWaitTimeoutMs));
    }

    void Enqueue(
        std::shared_ptr<ScarlettInPlaceHeap> heap,
        ID3D12Fence* fence,
        UINT64 fenceValue) noexcept
    {
        if (!heap) {
            return;
        }
        if (fence && fenceValue > 0ull) {
            heap->TrackFence(fence, fenceValue);
        }
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.push_back(std::move(heap));
            ScarlettInPlaceHeapTelemetry::Instance().RecordRetiredEnqueued();
        } catch (...) {
            // OOM fallback: wait synchronously so we never drop an active heap unsafely.
            static_cast<void>(heap->ResetAndRelease(ScarlettInPlaceHeap::kDefaultDestroyWaitTimeoutMs));
        }
    }

    size_t ReapCompleted() noexcept
    {
        std::vector<std::shared_ptr<ScarlettInPlaceHeap>> ready;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < pending_.size(); ++i) {
                if (!pending_[i] || pending_[i]->IsGpuIdle()) {
                    try {
                        ready.push_back(std::move(pending_[i]));
                    } catch (...) {
                        pending_[i].reset();
                    }
                } else {
                    if (writeIdx != i) {
                        pending_[writeIdx] = std::move(pending_[i]);
                    }
                    ++writeIdx;
                }
            }
            pending_.resize(writeIdx);
        }
        const size_t reaped = ready.size();
        ready.clear();
        if (reaped > 0u) {
            ScarlettInPlaceHeapTelemetry::Instance().RecordRetiredReaped(
                static_cast<uint64_t>(reaped));
        }
        return reaped;
    }

    size_t DrainAndWait(DWORD timeoutMs = ScarlettInPlaceHeap::kDefaultDestroyWaitTimeoutMs) noexcept
    {
        std::vector<std::shared_ptr<ScarlettInPlaceHeap>> all;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            all.swap(pending_);
        }
        for (auto& heap : all) {
            if (heap) {
                static_cast<void>(heap->ResetAndRelease(timeoutMs));
            }
        }
        const size_t drained = all.size();
        all.clear();
        if (drained > 0u) {
            ScarlettInPlaceHeapTelemetry::Instance().RecordRetiredReaped(
                static_cast<uint64_t>(drained));
        }
        return drained;
    }

    [[nodiscard]] size_t PendingCount() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return pending_.size();
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<ScarlettInPlaceHeap>> pending_;
};

}  // namespace pc_compat
