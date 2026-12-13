#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>

namespace pc_compat::owned_exec_masked_uav {

inline constexpr std::uint32_t kLanes = 64;
inline constexpr std::uint32_t kInputWords = 2 + kLanes;
inline constexpr std::uint32_t kOutputWords = 2 * kLanes;
inline constexpr std::uint32_t kIssueTag = 0x91000000u;
inline constexpr std::uint32_t kRestoreTag = 0x62000000u;

using Mask = std::array<std::uint32_t, 2>;
using Id = std::uint8_t; // Zero is not a block or SSA value.

enum class OpCode : std::uint8_t {
    None, EntryExec, ReadKeep, SaveAndNarrow, StoreLaneWord, RestoreExec
};
struct Op {
    OpCode code{};
    Id dst{}, current{}, keep{}, saved{}, scc{};
    std::uint32_t outputBase{}, tag{};
    bool operator==(const Op&) const = default;
};

enum class ExitCode : std::uint8_t { None, ExecZero, ExecNonzero, Jump, End };
struct Exit {
    ExitCode code{};
    Id condition{}, taken{}, fallthrough{};
    bool operator==(const Exit&) const = default;
};
struct Block {
    Id id{};
    std::array<Op, 3> ops{};
    std::uint8_t count{};
    Exit exit{};
};

// Logical declarations for independently owned bindings, NOT proof of live D3D12 backing.
// A later native owner must bind and confirm actual device, views/ranges, lifetime and disjointness.
enum class Access : std::uint8_t { Unknown, RawRead, RawWrite };
struct Buffer {
    Access access{};
    std::uint8_t reg{}, space{};
    std::uint32_t logicalResource{}, declaredAllocation{}, byteCount{};
    std::uint64_t allocationOffset{};
};
struct Recipe {
    std::array<std::uint32_t, 3> threads{}, dispatch{};
    std::uint8_t bRegister{}, bSpace{}, bDwords{};
    Buffer input{}, output{};
    Id entry{};
    std::array<Block, 4> blocks{};
};

enum class Status : std::uint8_t {
    Success, BadBinding, BadGraph, BadState, BadEffect, AliasedCpuSpans, OutOfMemory
};

struct Source {
    std::string hlsl;
    const char* entry{};
    ExitCode polarity{};
    std::array<std::uint32_t, 3> threads{}, dispatch{};
    std::uint32_t inputBytes{}, outputBytes{}, bDwords{};
};

struct Trace {
    Mask saved{}, narrowed{}, restored{};
    Id successor{};
    bool branchTaken{}, ranIssueBlock{}, sccAfterNarrow{};
    std::uint32_t issueStores{}, restoredStores{};
};

[[nodiscard]] Recipe MakeOwnedRecipe(ExitCode polarity) noexcept;
[[nodiscard]] Status Analyze(const Recipe& recipe) noexcept;
[[nodiscard]] Status Lower(const Recipe& recipe, Source& out) noexcept;
// Untouched output words are not copied or written. The caller owns their initial values.
[[nodiscard]] Status Evaluate(const Recipe& recipe, const Mask& original,
    std::span<const std::uint32_t, kInputWords> input,
    std::span<std::uint32_t, kOutputWords> output, Trace& trace) noexcept;

} // namespace pc_compat::owned_exec_masked_uav
