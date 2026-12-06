#pragma once

#include "../../common/srw_lock.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <span>
#include <vector>

struct XMemCompatPhysicalLayoutLease;

namespace pc_compat {

namespace writable_buffer_detail {
inline constexpr GUID TileHeapGuid{0x8e22ea25u, 0xa18bu, 0x4ae3u,
    {0x9fu, 0x27u, 0x56u, 0x64u, 0xa1u, 0x26u, 0xa5u, 0xc2u}};
}

inline Microsoft::WRL::ComPtr<ID3D12Heap> ReferenceWritableBufferTileHeap(ID3D12Resource& buffer) noexcept
{
    Microsoft::WRL::ComPtr<IUnknown> value;
    UINT bytes = sizeof(IUnknown*);
    if (FAILED(buffer.GetPrivateData(writable_buffer_detail::TileHeapGuid, &bytes, value.GetAddressOf())) ||
        bytes != sizeof(IUnknown*) || !value) return {};
    Microsoft::WRL::ComPtr<ID3D12Heap> heap;
    static_cast<void>(value.As(&heap));
    return heap;
}

// Reserved buffers expose no D3D12 resource heap properties. The writable
// family owns a real heap and records that exact heap on its native buffer.
inline HRESULT GetBufferBackingHeapProperties(ID3D12Resource& buffer,
    D3D12_HEAP_PROPERTIES* properties, D3D12_HEAP_FLAGS* flags) noexcept
{
    const HRESULT hr = buffer.GetHeapProperties(properties, flags);
    if (hr != E_INVALIDARG) return hr;
    const auto heap = ReferenceWritableBufferTileHeap(buffer);
    if (!heap) return hr;
    const auto desc = heap->GetDesc();
    if (properties) *properties = desc.Properties;
    if (flags) *flags = desc.Flags;
    return S_OK;
}

struct WritableBufferUseState;
struct WritableBufferTileLayout;
struct PredicatedBufferCopyResult;

struct WritableBufferQueueFence {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::atomic<UINT64> lastSignalEnqueued{0ull};
};

struct WritableBufferFencePoint {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 value;
    std::shared_ptr<const std::atomic<HRESULT>> publicationStatus;
};

struct WritableBufferRange {
    UINT64 begin;
    UINT64 end;
};

enum class WritableBufferOwner : uint8_t {
    Gpu,
    CpuUpload,
    PredicatedGpu,
};

struct WritableBufferOwnershipChange {
    ID3D12Resource* native;
    WritableBufferRange range;
    WritableBufferOwner owner;
    std::shared_ptr<const PredicatedBufferCopyResult> predicate;
};

// A recording can be replayed. Its readback slot is reused, but the result
// retained by migration belongs to one accepted execution.
struct WritableBufferPredicateCompletion {
    WritableBufferFencePoint publication;
    std::atomic<HRESULT> result{E_PENDING};
};

struct WritableBufferPredicateExecution {
    std::shared_ptr<const PredicatedBufferCopyResult> predicate;
    std::shared_ptr<WritableBufferPredicateCompletion> completion;
};

// Attach before publishing the native allocation to any GPU consumer.
// A standalone layout is evidence for migration, not a live admission lease.
HRESULT TrackWritableBufferUses(ID3D12Resource& buffer,
    std::shared_ptr<XMemCompatPhysicalLayoutLease> standaloneLayout = {},
    std::shared_ptr<const WritableBufferTileLayout> tiles = {}) noexcept;
bool HasTrackedWritableBufferUses() noexcept;
bool IsWritableBufferUseTracked(const ID3D12Resource* buffer) noexcept;
std::shared_ptr<XMemCompatPhysicalLayoutLease> GetStandaloneWritableBufferLayout(const ID3D12Resource& buffer) noexcept;
std::shared_ptr<const WritableBufferTileLayout> GetWritableBufferTileLayout(const ID3D12Resource& buffer) noexcept;
std::shared_lock<SrwLock> LockWithoutWritableBufferUses();

// A reservation gates native admission without holding any queue lock. It
// covers only tagged allocations. Callers must also reserve their title
// registrations and account for CPU publication before migrating.
class WritableBufferMigrationReservation final {
public:
    WritableBufferMigrationReservation() = default;
    ~WritableBufferMigrationReservation() noexcept;
    WritableBufferMigrationReservation(const WritableBufferMigrationReservation&) = delete;
    WritableBufferMigrationReservation& operator=(const WritableBufferMigrationReservation&) = delete;

    HRESULT Acquire(std::span<ID3D12Resource* const> buffers) noexcept;
    bool Covers(const ID3D12Resource& buffer) const noexcept
    {
        for (const auto& use : states_) {
            if (use.buffer.Get() == &buffer) return true;
        }
        return false;
    }
    std::span<const WritableBufferFencePoint> LastUses() const noexcept { return lastUses_; }
    // For a tiled buffer, use canonical storage offsets. They are also valid
    // native offsets in the buffer's one-to-one prefix.
    HRESULT GetAdmittedWrites(const ID3D12Resource& buffer, std::vector<WritableBufferRange>& out) const noexcept;

    void Release() noexcept;
    // The caller has already published the successor. Old recorded users
    // now receive a stale-version error rather than waiting on admission.
    void Retire() noexcept;

private:
    struct ReservedUse {
        std::shared_ptr<WritableBufferUseState> state;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    };
    void Finish(bool retire) noexcept;
    std::vector<ReservedUse> states_;
    std::vector<WritableBufferFencePoint> lastUses_;
};

// Called after physical layout validation, immediately before native Execute.
// A return value of S_OK allows the caller to issue the lists exactly once.
HRESULT AdmitWritableBufferUses(std::span<const Microsoft::WRL::ComPtr<IUnknown>> objects,
    std::span<IUnknown* const> extraObjects, std::span<const WritableBufferOwnershipChange> changes,
    ID3D12Fence& fence, UINT64 value,
    std::shared_ptr<WritableBufferQueueFence>& queueFence, const WritableBufferMigrationReservation* owner,
    std::span<const WritableBufferPredicateExecution> predicates = {}) noexcept;

} // namespace pc_compat
