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

struct ScarlettRecordedValueWrite {
    std::uint64_t resolvedAddress = 0;
    std::uint64_t value = 0;
    bool is64Bit = true;
    bool needsDeferredPublish = false;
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
