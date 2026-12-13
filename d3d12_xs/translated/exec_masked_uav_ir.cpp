#if !defined(PC_COMPAT_ENABLE_EXEC_MASKED_UAV)
#error This is part of the explicit sparse EXEC UAV runtime build option, never default.
#endif

#include "exec_masked_uav_ir.h"

#include <charconv>
#include <limits>
#include <new>
#include <utility>

namespace pc_compat::owned_exec_masked_uav {
namespace {

constexpr std::array<std::uint32_t, 3> kThreads{64, 1, 1};
constexpr std::array<std::uint32_t, 3> kDispatch{1, 1, 1};
constexpr std::uint32_t kWordBytes = 4;
constexpr std::uint32_t kRestoreBase = kWordBytes * kLanes;
constexpr const char* kEntry = "OwnedExecMaskedUavMain";

struct Plan {
    const Block* entry{};
    const Block* issue{};
    const Block* skip{};
    const Block* join{};
};

bool ValidBuffer(const Buffer& b, Access access, std::uint32_t bytes) noexcept {
    return b.access == access && b.reg == 0 && b.space == 0 &&
        b.logicalResource != 0 && b.declaredAllocation != 0 && b.byteCount == bytes &&
        (b.allocationOffset % 16u) == 0 &&
        b.allocationOffset <= std::numeric_limits<std::uint64_t>::max() - bytes;
}

const Block* Find(const Recipe& recipe, Id id) noexcept {
    for (const Block& b : recipe.blocks) {
        if (b.id == id) return &b;
    }
    return nullptr;
}

bool AppendDef(std::uint32_t& defined, Id id) noexcept {
    if (id == 0 || id >= 32) return false;
    const auto bit = std::uint32_t{1} << id;
    if ((defined & bit) != 0) return false;
    defined |= bit;
    return true;
}

Status Check(const Recipe& recipe, Plan& out) noexcept {
    out = {};
    if (recipe.threads != kThreads || recipe.dispatch != kDispatch ||
        recipe.bRegister != 0 || recipe.bSpace != 0 || recipe.bDwords != 2 ||
        !ValidBuffer(recipe.input, Access::RawRead, kWordBytes * kInputWords) ||
        !ValidBuffer(recipe.output, Access::RawWrite, kWordBytes * kOutputWords) ||
        recipe.input.logicalResource == recipe.output.logicalResource ||
        recipe.input.declaredAllocation == recipe.output.declaredAllocation) {
        return Status::BadBinding;
    }
    for (std::size_t i = 0; i < recipe.blocks.size(); ++i) {
        const auto& b = recipe.blocks[i];
        if (b.id == 0 || b.count > b.ops.size()) return Status::BadGraph;
        for (std::size_t j = 0; j < i; ++j) {
            if (recipe.blocks[j].id == b.id) return Status::BadGraph;
        }
        for (std::size_t j = b.count; j < b.ops.size(); ++j) {
            if (b.ops[j] != Op{}) return Status::BadEffect;
        }
    }
    const auto* entry = Find(recipe, recipe.entry);
    if (!entry || entry->count != 3) return Status::BadGraph;
    const auto& branch = entry->exit;
    if (branch.code != ExitCode::ExecZero && branch.code != ExitCode::ExecNonzero) {
        return Status::BadGraph;
    }
    const auto* issue = Find(recipe,
        branch.code == ExitCode::ExecZero ? branch.fallthrough : branch.taken);
    const auto* skip = Find(recipe,
        branch.code == ExitCode::ExecZero ? branch.taken : branch.fallthrough);
    if (!issue || !skip || issue == skip || issue == entry || skip == entry ||
        issue->count != 1 || skip->count != 0) return Status::BadGraph;
    const auto* join = Find(recipe, issue->exit.taken);
    if (!join || join == entry || join == issue || join == skip || join->count != 2 ||
        issue->exit != Exit{ExitCode::Jump, 0, join->id, 0} ||
        skip->exit != Exit{ExitCode::Jump, 0, join->id, 0} ||
        join->exit != Exit{ExitCode::End, 0, 0, 0}) return Status::BadGraph;

    // All four nodes accounted for, and both direct successors converge on the same join.
    // Each result is a distinct SSA ID: EntryExec/Keep are different facts, Saved is exact
    // original EXEC, Narrow is the current issue/branch EXEC, and SCC is non-observable.
    const auto& original = entry->ops[0];
    const auto& keep = entry->ops[1];
    const auto& narrow = entry->ops[2];
    const auto& restore = join->ops[0];
    std::uint32_t defined = 0;
    if (original != Op{OpCode::EntryExec, original.dst} ||
        keep != Op{OpCode::ReadKeep, keep.dst} ||
        narrow != Op{OpCode::SaveAndNarrow, narrow.dst, original.dst, keep.dst,
            narrow.saved, narrow.scc} ||
        !AppendDef(defined, original.dst) || !AppendDef(defined, keep.dst) ||
        !AppendDef(defined, narrow.dst) || !AppendDef(defined, narrow.saved) ||
        !AppendDef(defined, narrow.scc) ||
        branch.condition != narrow.dst ||
        restore != Op{OpCode::RestoreExec, restore.dst, 0, 0, narrow.saved} ||
        !AppendDef(defined, restore.dst)) {
        return Status::BadState;
    }
    // One ordered fixed-layout read+write per enabled lane, with no other memory effects.
    // Effect identity and actual reaching EXEC matter, even if masks coincide on some data.
    if (issue->ops[0] != Op{OpCode::StoreLaneWord, 0, narrow.dst, 0, 0, 0, 0, kIssueTag} ||
        join->ops[1] != Op{OpCode::StoreLaneWord, 0, restore.dst, 0, 0, 0,
            kRestoreBase, kRestoreTag}) return Status::BadEffect;
    out = {entry, issue, skip, join};
    return Status::Success;
}

bool HasLane(const Mask& m, std::uint32_t lane) noexcept {
    return ((m[lane >> 5] >> (lane & 31u)) & 1u) != 0;
}

bool CpuSpansDisjoint(std::span<const std::uint32_t, kInputWords> input,
    std::span<std::uint32_t, kOutputWords> output) noexcept {
    const auto beginIn = reinterpret_cast<std::uintptr_t>(input.data());
    const auto beginOut = reinterpret_cast<std::uintptr_t>(output.data());
    const auto max = std::numeric_limits<std::uintptr_t>::max();
    if (beginIn > max - input.size_bytes() || beginOut > max - output.size_bytes()) {
        return false;
    }
    return beginIn + input.size_bytes() <= beginOut || beginOut + output.size_bytes() <= beginIn;
}

void AppendUint(std::string& hlsl, std::uint32_t value) {
    // At most ten decimal digits for uint32_t.
    char digits[10];
    const auto result = std::to_chars(digits, digits + sizeof(digits), value);
    hlsl.append(digits, static_cast<std::size_t>(result.ptr - digits));
    hlsl += 'u';
}

void EmitStore(std::string& hlsl, const Op& op) {
    hlsl += "    if (LaneEnabled(liveExec, lane)) {\n"
            "        const uint payload = ownedInput.Load(8u + lane * 4u);\n"
            "        ownedOutput.Store(";
    AppendUint(hlsl, op.outputBase);
    hlsl += " + lane * 4u, payload ^ ";
    AppendUint(hlsl, op.tag);
    hlsl += ");\n    }\n";
}
} // namespace

Recipe MakeOwnedRecipe(ExitCode polarity) noexcept {
    Recipe r{};
    r.threads = kThreads;
    r.dispatch = kDispatch;
    r.bDwords = 2;
    r.input = {Access::RawRead, 0, 0, 1, 1, kInputWords * kWordBytes, 0};
    r.output = {Access::RawWrite, 0, 0, 2, 2, kOutputWords * kWordBytes, 0};
    r.entry = 1;
    const bool execZero = polarity == ExitCode::ExecZero;
    r.blocks[0] = {1, {Op{OpCode::EntryExec, 1}, Op{OpCode::ReadKeep, 2},
        Op{OpCode::SaveAndNarrow, 3, 1, 2, 4, 5}}, 3,
        {polarity, 3, static_cast<Id>(execZero ? 3 : 2), static_cast<Id>(execZero ? 2 : 3)}};
    r.blocks[1] = {2, {Op{OpCode::StoreLaneWord, 0, 3, 0, 0, 0, 0, kIssueTag}}, 1,
        {ExitCode::Jump, 0, 4, 0}};
    r.blocks[2] = {3, {}, 0, {ExitCode::Jump, 0, 4, 0}};
    r.blocks[3] = {4, {Op{OpCode::RestoreExec, 6, 0, 0, 4},
        Op{OpCode::StoreLaneWord, 0, 6, 0, 0, 0, kRestoreBase, kRestoreTag}}, 2,
        {ExitCode::End, 0, 0, 0}};
    return r;
}

Status Analyze(const Recipe& recipe) noexcept {
    Plan plan{};
    return Check(recipe, plan);
}

Status Evaluate(const Recipe& recipe, const Mask& original,
    std::span<const std::uint32_t, kInputWords> input,
    std::span<std::uint32_t, kOutputWords> output, Trace& trace) noexcept {
    trace = {};
    Plan plan{};
    if (const Status status = Check(recipe, plan); status != Status::Success) return status;
    if (!CpuSpansDisjoint(input, output)) return Status::AliasedCpuSpans;

    // Copy the original EXEC before any external output write; registers and masks are local.
    const Mask entryExec = original;
    std::array<Mask, 32> masks{};
    const Block* block = plan.entry;
    while (block) { // Check certifies a finite forward path through exactly three distinct blocks.
        for (std::uint8_t i = 0; i < block->count; ++i) {
            const auto& op = block->ops[i];
            switch (op.code) {
            case OpCode::EntryExec: masks[op.dst] = entryExec; break;
            case OpCode::ReadKeep: masks[op.dst] = {input[0], input[1]}; break;
            case OpCode::SaveAndNarrow: {
                const auto& current = masks[op.current];
                const auto& keep = masks[op.keep];
                masks[op.saved] = current;
                masks[op.dst] = {current[0] & keep[0], current[1] & keep[1]};
                trace.saved = masks[op.saved];
                trace.narrowed = masks[op.dst];
                trace.sccAfterNarrow = (trace.narrowed[0] | trace.narrowed[1]) != 0;
                break;
            }
            case OpCode::RestoreExec:
                masks[op.dst] = masks[op.saved];
                trace.restored = masks[op.dst];
                break;
            case OpCode::StoreLaneWord: {
                auto& writes = block == plan.issue ? trace.issueStores : trace.restoredStores;
                for (std::uint32_t lane = 0; lane < kLanes; ++lane) {
                    if (!HasLane(masks[op.current], lane)) continue;
                    output[op.outputBase / kWordBytes + lane] = input[2 + lane] ^ op.tag;
                    ++writes;
                }
                break;
            }
            case OpCode::None: break; // Not reachable in an admitted op prefix.
            }
        }
        const auto& exit = block->exit;
        if (exit.code == ExitCode::End) break;
        if (exit.code == ExitCode::Jump) {
            block = plan.join;
            continue;
        }
        const auto& mask = masks[exit.condition];
        const bool nonzero = (mask[0] | mask[1]) != 0;
        trace.branchTaken = exit.code == ExitCode::ExecZero ? !nonzero : nonzero;
        trace.successor = trace.branchTaken ? exit.taken : exit.fallthrough;
        block = Find(recipe, trace.successor);
        trace.ranIssueBlock = block == plan.issue;
    }
    return Status::Success;
}

Status Lower(const Recipe& recipe, Source& out) noexcept {
    out = {};
    Plan plan{};
    if (const Status status = Check(recipe, plan); status != Status::Success) return status;
    try {
        Source s{};
        s.entry = kEntry;
        s.polarity = plan.entry->exit.code;
        s.threads = recipe.threads;
        s.dispatch = recipe.dispatch;
        s.inputBytes = recipe.input.byteCount;
        s.outputBytes = recipe.output.byteCount;
        s.bDwords = recipe.bDwords;
        s.hlsl =
            "cbuffer OwnedEntryExec : register(b0, space0) { uint execLo; uint execHi; };\n"
            "ByteAddressBuffer ownedInput : register(t0, space0);\n"
            "RWByteAddressBuffer ownedOutput : register(u0, space0);\n"
            "bool LaneEnabled(uint2 mask, uint lane) {\n"
            "    const uint halfMask = (lane < 32u) ? mask.x : mask.y;\n"
            "    return ((halfMask >> (lane & 31u)) & 1u) != 0u;\n"
            "}\n"
            "[numthreads(64, 1, 1)]\n"
            "void OwnedExecMaskedUavMain(uint lane : SV_GroupIndex) {\n"
            "    const uint2 savedExec = uint2(execLo, execHi);\n"
            "    uint2 liveExec = savedExec & ownedInput.Load2(0u);\n";
        if (s.polarity == ExitCode::ExecZero) {
            s.hlsl += "    const bool taken = ((liveExec.x | liveExec.y) == 0u);\n"
                      "    if (!taken) {\n";
        } else {
            s.hlsl += "    const bool taken = ((liveExec.x | liveExec.y) != 0u);\n"
                      "    if (taken) {\n";
        }
        EmitStore(s.hlsl, plan.issue->ops[0]);
        s.hlsl += "    }\n    liveExec = savedExec;\n";
        EmitStore(s.hlsl, plan.join->ops[1]);
        s.hlsl += "}\n";
        out = std::move(s);
        return Status::Success;
    } catch (const std::bad_alloc&) {
        return Status::OutOfMemory;
    }
}

} // namespace pc_compat::owned_exec_masked_uav
