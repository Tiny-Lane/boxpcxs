#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>
#include <type_traits>

namespace pc_compat {

// Layout observed in title RVAs 0x32130, 0x32520, 0x248C2A0 and 0x248C6B0.
// The indexed regions are byte windows. Their native contents and valid indices
// still need to be established for each caller that reads them.
struct ScarlettCommandListPrefix {
    const void* vtable;                                  // +0x000
    std::byte unknown008[0x10];
    std::uint32_t* cursor;                               // +0x018
    std::byte unknown020[0x10];
    const std::uint32_t* fastLimit;                      // +0x030
    std::byte unknown038[0x108];
    std::uint8_t state140;                               // +0x140
    std::uint8_t state141;                               // +0x141
    std::byte unknown142[2];
    std::array<std::byte, 0x200> indexed144;              // +0x144
    std::array<std::byte, 0x200> indexed344;              // +0x344
    std::array<std::byte, 16> cached544;                  // +0x544, includes +0x548
    std::array<std::byte, 16> cached554;                  // +0x554
};

static_assert(sizeof(void*) == 8);
static_assert(sizeof(std::uint32_t) == 4);
static_assert(std::is_standard_layout_v<ScarlettCommandListPrefix>);
static_assert(alignof(ScarlettCommandListPrefix) == 8);
static_assert(sizeof(ScarlettCommandListPrefix) == 0x568);
static_assert(offsetof(ScarlettCommandListPrefix, vtable) == 0x000);
static_assert(offsetof(ScarlettCommandListPrefix, cursor) == 0x018);
static_assert(offsetof(ScarlettCommandListPrefix, fastLimit) == 0x030);
static_assert(offsetof(ScarlettCommandListPrefix, state140) == 0x140);
static_assert(offsetof(ScarlettCommandListPrefix, state141) == 0x141);
static_assert(offsetof(ScarlettCommandListPrefix, indexed144) == 0x144);
static_assert(offsetof(ScarlettCommandListPrefix, indexed344) == 0x344);
static_assert(offsetof(ScarlettCommandListPrefix, cached544) == 0x544);
static_assert(offsetof(ScarlettCommandListPrefix, cached554) == 0x554);

// The caller chooses these seeds after a successful native Reset. A zero seed
// is suitable for a synthetic recorder. Native Xbox reset values are unknown.
struct ScarlettRecordingState {
    std::uint8_t state140;
    std::uint8_t state141;
    std::array<std::byte, 16> cached544;
    std::array<std::byte, 16> cached554;
};

// Embed first in a stable, standard-layout wrapper and assert offset zero.
// Prefix() is the ABI address. Keep the Windows command list separately and
// unwrap it before Desktop COM calls. Use the same recording thread or external
// serialization for every access. A successful Reset invalidates packet views.
class ScarlettCommandStream {
public:
    // Host allocation policy: up to 16 MiB per stream, in DWORDs.
    static constexpr std::size_t kMaxCapacityDwords = 4 * 1024 * 1024;

    ScarlettCommandStream() noexcept = default;
    ~ScarlettCommandStream() { delete[] storage_; }
    ScarlettCommandStream(const ScarlettCommandStream&) = delete;
    ScarlettCommandStream& operator=(const ScarlettCommandStream&) = delete;

    [[nodiscard]] ScarlettCommandListPrefix& Prefix() noexcept { return prefix_; }
    [[nodiscard]] const ScarlettCommandListPrefix& Prefix() const noexcept { return prefix_; }

    [[nodiscard]] bool Initialize(const void* vtable, std::size_t capacityDwords) noexcept
    {
        if (storage_ || !vtable || capacityDwords == 0 || capacityDwords > kMaxCapacityDwords) {
            return false;
        }
        auto* storage = new (std::nothrow) std::uint32_t[capacityDwords]{};
        if (!storage) {
            return false;
        }

        storage_ = storage;
        capacityDwords_ = capacityDwords;
        prefix_.vtable = vtable;
        return Reset({});
    }

    // Call after the native list successfully resets. Seeding the known fields
    // preserves vtable, indexed regions and unknown bytes. Old payload becomes
    // inaccessible to bounded reads and the direct path starts disabled.
    [[nodiscard]] bool Reset(const ScarlettRecordingState& initialState) noexcept
    {
        if (!storage_) {
            return false;
        }

        prefix_.cursor = storage_;
        prefix_.state140 = initialState.state140;
        prefix_.state141 = initialState.state141;
        prefix_.cached544 = initialState.cached544;
        prefix_.cached554 = initialState.cached554;
        SetFastLimit(nullptr);
        return true;
    }

    // Only enable for callers with a verified maximum number of DWORDs written
    // per threshold check. Reserve maxWriteDwords - 1 DWORDs beyond the limit,
    // since the largest legal starting cursor is exactly one DWORD below it.
    // Some title writers emit one header and a byte-sized count of payload
    // DWORDs (0x32484, 0x248C65B). The bound applies to every enabled writer.
    [[nodiscard]] bool EnableDirectWrites(std::size_t maxWriteDwords) noexcept
    {
        std::size_t usedDwords;
        if (maxWriteDwords == 0 || maxWriteDwords > capacityDwords_ || !TrySize(usedDwords)) {
            return false;
        }
        SetFastLimit(storage_ + (capacityDwords_ - maxWriteDwords + 1));
        return true;
    }

    // Use before handing the recorded bytes to a consumer. A zero limit makes
    // the unsigned comparison select the vtable fallback for any cursor. The
    // wrapper supplies that fallback's semantics.
    [[nodiscard]] bool DisableDirectWrites() noexcept
    {
        std::size_t usedDwords;
        const bool valid = TrySize(usedDwords);
        SetFastLimit(nullptr);
        return valid;
    }

    // Checked writer for wrapper code and implemented slow paths. It uses the
    // physical capacity, including headroom left by a smaller direct write.
    [[nodiscard]] bool AppendPacket(std::span<const std::uint32_t> packet) noexcept
    {
        std::size_t usedDwords;
        if (packet.empty() || !TrySize(usedDwords) || packet.size() > capacityDwords_ - usedDwords) {
            return false;
        }
        std::memmove(storage_ + usedDwords, packet.data(), packet.size_bytes());
        prefix_.cursor = storage_ + usedDwords + packet.size();
        return true;
    }

    [[nodiscard]] bool Recorded(std::span<const std::uint32_t>& out) const noexcept
    {
        out = {};
        std::size_t usedDwords;
        if (!TrySize(usedDwords)) {
            return false;
        }
        out = {storage_, usedDwords};
        return true;
    }

    // The caller supplies packet length from an implemented decoder or known
    // call site. Xbox words can contain unaligned 64-bit payloads and private
    // headers. Decode multibyte fields by copying, using this validated view.
    [[nodiscard]] bool ReadPacket(std::size_t offsetDwords, std::size_t countDwords,
                                  std::span<const std::uint32_t>& out) const noexcept
    {
        if (!Recorded(out) || countDwords == 0 || offsetDwords > out.size() ||
            countDwords > out.size() - offsetDwords) {
            out = {};
            return false;
        }
        out = out.subspan(offsetDwords, countDwords);
        return true;
    }

private:
    [[nodiscard]] bool TrySize(std::size_t& usedDwords) const noexcept
    {
        // Compare integer addresses before subtracting. The ABI caller writes
        // the cursor and can leave behind a value unrelated to this allocation.
        const auto begin = reinterpret_cast<std::uintptr_t>(storage_);
        const auto cursor = reinterpret_cast<std::uintptr_t>(prefix_.cursor);
        if (!storage_ || prefix_.fastLimit != expectedFastLimit_ || cursor < begin) {
            return false;
        }
        const auto bytes = cursor - begin;
        if (bytes % sizeof(std::uint32_t) != 0 || bytes / sizeof(std::uint32_t) > capacityDwords_) {
            return false;
        }
        usedDwords = bytes / sizeof(std::uint32_t);
        return true;
    }

    void SetFastLimit(const std::uint32_t* limit) noexcept
    {
        expectedFastLimit_ = limit;
        prefix_.fastLimit = limit;
    }

    ScarlettCommandListPrefix prefix_{};
    std::uint32_t* storage_ = nullptr;
    std::size_t capacityDwords_ = 0;
    const std::uint32_t* expectedFastLimit_ = nullptr;
};

static_assert(std::is_standard_layout_v<ScarlettCommandStream>);

} // namespace pc_compat
