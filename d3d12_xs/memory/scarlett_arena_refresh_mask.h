#pragma once
#include <cstddef>
#include <cstdint>

namespace pc_compat {

// One bit for each 4 KiB piece of a 64 KiB title page. Ranges are
// relative to the page and may be clipped or overlap.
struct ScarlettArenaRefreshMask {
    static constexpr size_t kPieceBytes = 4096;
    static constexpr size_t kPageBytes = 65536;
    static constexpr uint32_t kAll = 0xffffu;

    uint32_t bits = 0;

    void Add(size_t offset, size_t length) noexcept {
        if (offset >= kPageBytes || length == 0) return;
        const size_t end = offset + (length < kPageBytes - offset ? length : kPageBytes - offset);
        const unsigned first = static_cast<unsigned>(offset / kPieceBytes);
        const unsigned last = static_cast<unsigned>((end - 1) / kPieceBytes);
        bits |= ((uint32_t{1} << (last + 1)) - 1u) & ~((uint32_t{1} << first) - 1u);
    }

    bool Contains(size_t offset) const noexcept {
        return offset < kPageBytes && (bits & (uint32_t{1} << (offset / kPieceBytes))) != 0;
    }
};

} // namespace pc_compat
