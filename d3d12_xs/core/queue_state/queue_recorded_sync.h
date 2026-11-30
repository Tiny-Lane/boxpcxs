#pragma once

#include <cstdint>
#include <span>

namespace pc_compat::d3d12_internal {

struct ScarlettCommandList;

// Shared recording/submission contract. Returned spans borrow the recording;
// the scheduler retains it and prevents Reset until submission is complete.
struct ScarlettRecordedValueWait {
    std::uint64_t resolvedAddress = 0;
    std::uint64_t referenceValue = 0;
    std::uint64_t maskValue = ~std::uint64_t{0};
    unsigned comparison = 7;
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

void FlushHeldSubmissionsForCommandList(const ScarlettCommandList* list) noexcept;

} // namespace pc_compat::d3d12_internal
