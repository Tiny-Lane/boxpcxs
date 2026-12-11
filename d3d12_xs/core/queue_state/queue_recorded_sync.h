#pragma once

#include <windows.h>
#include <cstdint>
#include <span>
#include <vector>

struct IUnknown;
struct ID3D12CommandQueue;
struct ID3D12Fence;

namespace pc_compat::d3d12_internal {

struct ScarlettCommandList;
struct ActivePassSharedState;

// Shared recording/submission contract. Returned spans borrow the recording;
// the scheduler retains it and prevents Reset until submission is complete.
struct ScarlettRecordedValueWait {
    std::uint64_t resolvedAddress = 0;
    std::uint64_t referenceValue = 0;
    std::uint64_t maskValue = ~std::uint64_t{0};
    unsigned comparison = 7;
    unsigned engineFlags = 0;
    bool is64Bit = true;
};

namespace queue_sync_detail {

constexpr bool ValueWaitSatisfiedByValue(
    const ScarlettRecordedValueWait& wait, std::uint64_t value) noexcept
{
    // Scarlett's 32-bit wait masks the observed memory word, not the
    // reference. A nonzero reference bit outside the mask still compares.
    const std::uint64_t lhs = wait.is64Bit
        ? value & wait.maskValue
        : static_cast<std::uint32_t>(value & wait.maskValue);
    const std::uint64_t rhs = wait.is64Bit
        ? wait.referenceValue & wait.maskValue
        : static_cast<std::uint32_t>(wait.referenceValue);
    switch (wait.comparison) {
    case 1u: return false;      // NEVER
    case 2u: return lhs < rhs;  // LESS
    case 3u: return lhs == rhs; // EQUAL
    case 4u: return lhs <= rhs; // LESS_EQUAL
    case 5u: return lhs > rhs;  // GREATER
    case 6u: return lhs != rhs; // NOT_EQUAL
    case 7u: return lhs >= rhs; // GREATER_EQUAL
    case 8u: return true;       // ALWAYS
    default: return false;      // Invalid comparison
    }
}

} // namespace queue_sync_detail

// Why a frame-value write was deferred to CPU publication instead of a
// native GPU write. Recorded at the single decision point so held-queue
// waits can be attributed without re-deriving the address classification.
enum class DeferredValueReason : std::uint8_t {
    None = 0,
    XmemOrProtected = 1,
    ResourceOverlap = 2,
    ArenaOverlap = 3,
    PageTypeOrProtection = 4,
    PageOpenFailed = 5,
    SameListDeferredOverlap = 6,
    UnsupportedList = 7,
};

struct ScarlettRecordedValueWrite {
    std::uint64_t resolvedAddress = 0;
    std::uint64_t value = 0;
    bool is64Bit = true;
    bool needsDeferredPublish = false;
    DeferredValueReason deferredReason = DeferredValueReason::None;
};

std::span<const ScarlettRecordedValueWait> RecordedCmdListValueWaits(
    const ScarlettCommandList* list) noexcept;
std::span<const ScarlettRecordedValueWrite> RecordedCmdListValueWrites(
    const ScarlettCommandList* list) noexcept;

// Side-state references must survive both Reset and wrapper destruction.
void AppendRecordedSideSubmissionObjects(const ScarlettCommandList* list,
                                         std::vector<IUnknown*>& keepAlive);
void TrackRecordedSideSubmission(const ScarlettCommandList* list,
                                 ID3D12Fence* fence, std::uint64_t value,
                                 ID3D12CommandQueue* queue, std::uint64_t frameToken) noexcept;
// Returns false only when a closed guest command list provably emitted no
// GPU accesses that rely on ExecuteCommandLists state decay to COMMON.
bool RecordedCmdListNeedsDecayAfter(const ScarlettCommandList* list) noexcept;
// Purges pooled idle native command lists owned by a tearing-down session.
void PurgeNativeCommandListPoolForSession(const ActivePassSharedState* session) noexcept;

HRESULT FlushHeldSubmissionsForCommandList(const ScarlettCommandList* list) noexcept;
void NoteHeldQueueProgress() noexcept;

} // namespace pc_compat::d3d12_internal
