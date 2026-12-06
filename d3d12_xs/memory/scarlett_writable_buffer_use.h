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

struct WritableBufferUseState;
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
    std::shared_ptr<XMemCompatPhysicalLayoutLease> standaloneLayout = {}) noexcept;
bool HasTrackedWritableBufferUses() noexcept;
bool IsWritableBufferUseTracked(const ID3D12Resource* buffer) noexcept;
std::shared_ptr<XMemCompatPhysicalLayoutLease> GetStandaloneWritableBufferLayout(const ID3D12Resource& buffer) noexcept;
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
