#include "ssa_wave32_ir.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace scarlett {
namespace {

constexpr size_t kEntryValue = 0;
constexpr size_t kSyntheticPredecessor = std::numeric_limits<size_t>::max();

size_t RegisterKey(Register reg) {
    return size_t{reg.index} + static_cast<size_t>(reg.kind) * 256;
}

struct RegOrder {
    bool operator()(Register a, Register b) const { return RegisterKey(a) < RegisterKey(b); }
};

using RegisterSet = std::set<Register, RegOrder>;

void AddRegisters(RegisterSet& set, Register reg, uint16_t bits) {
    size_t count = std::max(size_t{1}, (size_t{bits} + 31) / 32);
    if (reg.kind == RegisterKind::Exec || reg.kind == RegisterKind::Vcc ||
        reg.kind == RegisterKind::Scc || reg.kind == RegisterKind::Special) {
        count = 1;
    }
    for (size_t i = 0; i < count && reg.index + i < 256; ++i) {
        set.insert({reg.kind, static_cast<uint16_t>(reg.index + i)});
    }
}

std::pair<RegisterSet, RegisterSet> Accesses(const Instruction& ins) {
    RegisterSet uses, defs;
    for (const auto& operand : ins.operands) {
        if (operand.reg && operand.read) {
            AddRegisters(uses, *operand.reg, operand.bits);
        }
        if (operand.reg && operand.write) {
            AddRegisters(defs, *operand.reg, operand.bits);
            if (ins.execMasked && operand.reg->kind == RegisterKind::Vector) {
                AddRegisters(uses, *operand.reg, operand.bits);
            }
        }
    }
    if (ins.execMasked) {
        uses.insert({RegisterKind::Exec, 0});
    }
    const auto name = ins.mnemonic;
    if (name == "S_CBRANCH_SCC0" || name == "S_CBRANCH_SCC1") {
        uses.insert({RegisterKind::Scc, 0});
    } else if (name == "S_CBRANCH_EXECZ" || name == "S_CBRANCH_EXECNZ") {
        uses.insert({RegisterKind::Exec, 0});
    } else if (name == "S_CBRANCH_VCCZ" || name == "S_CBRANCH_VCCNZ") {
        uses.insert({RegisterKind::Vcc, 0});
    }
    return {std::move(uses), std::move(defs)};
}

std::string Number(uint32_t value) {
    return std::to_string(value) + 'u';
}

[[noreturn]] void Reject(const Instruction& ins, const char* reason) {
    throw std::runtime_error(Disassemble(ins) + ": " + reason);
}

std::string RegisterName(Register reg, const Instruction& ins) {
    switch (reg.kind) {
    case RegisterKind::Scalar: return "s" + std::to_string(reg.index);
    case RegisterKind::Vector: return "v" + std::to_string(reg.index);
    case RegisterKind::Scc: return "scc";
    case RegisterKind::Vcc:
        if (reg.index == 0) {
            return "vcc";
        }
        break;
    case RegisterKind::Exec:
        if (reg.index == 0) {
            return "exec";
        }
        break;
    case RegisterKind::Special:
        if (reg.index == 251 || reg.index == 252) {
            return reg.index == 251 ? "uint(vcc == 0u)" : "uint(exec == 0u)";
        }
        break;
    }
    Reject(ins, "register has no Wave32 lowering");
}

std::string Value(const Operand& operand, const Instruction& ins) {
    if (operand.reg) {
        return RegisterName(*operand.reg, ins);
    }
    if (operand.immediate) {
        return Number(*operand.immediate);
    }
    Reject(ins, "unresolved operand");
}

const Operand& Field(const Instruction& ins, std::string_view field) {
    if (const auto* operand = ins.Find(field)) {
        return *operand;
    }
    Reject(ins, "required native operand absent");
}

std::string BranchTest(const Instruction& ins) {
    const std::map<std::string_view, std::string> tests{
        {"S_CBRANCH_SCC0", "scc == 0u"}, {"S_CBRANCH_SCC1", "scc != 0u"},
        {"S_CBRANCH_EXECZ", "exec == 0u"}, {"S_CBRANCH_EXECNZ", "exec != 0u"},
        {"S_CBRANCH_VCCZ", "vcc == 0u"}, {"S_CBRANCH_VCCNZ", "vcc != 0u"}};
    const auto it = tests.find(ins.mnemonic);
    if (it == tests.end()) {
        Reject(ins, "conditional branch has no HLSL lowering");
    }
    return it->second;
}

struct State {
    std::ostringstream out;
    const WaveOptions& options;
    PackRecord record;
    bool usesBarrier = false;
};

const RootSource& FindRoot(const State& state, uint16_t sgpr, RootKind kind, const Instruction& ins) {
    const auto root = std::ranges::find_if(state.options.roots, [&](const RootSource& entry) {
        return entry.firstSgpr == sgpr && entry.kind == kind;
    });
    if (root == state.options.roots.end()) {
        Reject(ins, "memory operation needs an explicitly mapped root descriptor");
    }
    return *root;
}

void MarkSlot(std::vector<uint8_t>& slots, uint8_t slot) {
    if (std::ranges::find(slots, slot) == slots.end()) {
        slots.push_back(slot);
    }
}

void EmitMemory(State& state, const Instruction& ins) {
    auto& out = state.out;
    const auto op = ins.mnemonic;
    if (ins.encoding == "ENC_FLAT_GLBL" &&
        (op == "GLOBAL_STORE_DWORD" || op == "GLOBAL_LOAD_DWORD")) {
        const bool store = op == "GLOBAL_STORE_DWORD";
        const auto& base = Field(ins, "SADDR");
        if (!base.reg || base.reg->kind != RegisterKind::Scalar ||
            (ins.words[0] & 0x00031800u) != 0) {
            Reject(ins, "unsupported GLOBAL addressing or modifiers");
        }
        const auto& root = FindRoot(state, base.reg->index, RootKind::Uav, ins);
        MarkSlot(state.record.uavs, root.slot);
        const uint32_t imm = ins.words[0] & 4095u;
        const std::string address = Value(Field(ins, "ADDR"), ins) + " + " + Number(imm);
        const auto view = "rootU" + std::to_string(root.slot);
        out << "      if (laneActive) ";
        if (store) {
            out << view << ".Store(" << address << ", " << Value(Field(ins, "DATA"), ins) << ");\n";
        } else {
            out << Value(Field(ins, "VDST"), ins) << " = " << view << ".Load(" << address << ");\n";
        }
        return;
    }
    if (ins.encoding == "ENC_SMEM" && op.starts_with("S_LOAD_DWORD")) {
        const auto& base = Field(ins, "SBASE");
        const auto& dst = Field(ins, "SDATA");
        if (!base.reg || base.reg->kind != RegisterKind::Scalar ||
            !dst.reg || dst.reg->kind != RegisterKind::Scalar || dst.reg->index + dst.bits / 32 > 106 ||
            (ins.words[0] & 0x14000u) != 0 || (ins.words[1] & 0x100000u) != 0) {
            Reject(ins, "unsupported SMEM register or modifiers");
        }
        const auto& root = FindRoot(state, base.reg->index, RootKind::Srv, ins);
        MarkSlot(state.record.srvs, root.slot);
        const uint32_t imm = ins.words[1] & 0x1fffffu;
        const auto& offset = Field(ins, "SOFFSET");
        const auto extra = offset.raw == 125 ? "0u" : Value(offset, ins);
        for (uint16_t word = 0; word < dst.bits / 32; ++word) {
            out << "      s" << dst.reg->index + word << " = rootT" << unsigned(root.slot)
                << ".Load(" << extra << " + " << Number(imm + uint32_t{word} * 4) << ");\n";
        }
        return;
    }
    Reject(ins, "memory instruction has no verified HLSL lowering");
}

std::string Binary(std::string_view token, std::string_view a, std::string_view b) {
    return "(" + std::string(a) + " " + std::string(token) + " " + std::string(b) + ")";
}

std::string Compare(std::string_view op, std::string a, std::string b, const Instruction& ins) {
    const auto at = op.find('_');
    if (at == std::string_view::npos) {
        Reject(ins, "unsupported compare");
    }
    const auto type = op.substr(at + 1);
    if (type == "I32" || type == "F32") {
        const std::string cast = type == "I32" ? "asint(" : "asfloat(";
        a = cast + a + ")";
        b = cast + b + ")";
    } else if (type != "U32") {
        Reject(ins, "unsupported compare width");
    }
    const std::map<std::string_view, std::string_view> relation{
        {"EQ", "=="}, {"LG", "!="}, {"NE", "!="}, {"LT", "<"}, {"LE", "<="}, {"GT", ">"}, {"GE", ">="}};
    const auto entry = relation.find(op.substr(0, at));
    if (entry == relation.end() || (type == "F32" && (op.starts_with("LG") || op.starts_with("NE")))) {
        Reject(ins, "unsupported compare predicate");
    }
    return Binary(entry->second, a, b);
}

void EmitInstruction(State& state, const Instruction& ins) {
    auto& out = state.out;
    const auto name = ins.mnemonic;
    if (name == "S_NOP" || name == "V_NOP" || name == "S_WAITCNT" || name == "S_INST_PREFETCH") {
        return;
    }
    if (name == "S_BARRIER") {
        state.usesBarrier = true;
        out << "      GroupMemoryBarrierWithGroupSync();\n";
        return;
    }
    if (ins.encoding == "ENC_FLAT_GLBL" || ins.encoding == "ENC_SMEM") {
        EmitMemory(state, ins);
        return;
    }
    const auto encoding = ins.encoding;
    const bool vop3 = encoding == "ENC_VOP3" || encoding == "VOP3_INST_LITERAL";
    if (encoding.find("DPP") != std::string_view::npos || encoding.find("SDWA") != std::string_view::npos ||
        (encoding.find("VOP3") != std::string_view::npos && !vop3) ||
        (vop3 && ((ins.words[0] & 0xff00u) != 0 || (ins.words[1] & 0xf8000000u) != 0))) {
        Reject(ins, "vector modifiers or VOP3 operation lack a verified HLSL lowering");
    }
    std::vector<std::string> inputs;
    const Operand* dest = nullptr;
    for (const auto& operand : ins.operands) {
        if (!operand.field.empty()) {
            if (operand.write) {
                if (dest != nullptr) {
                    Reject(ins, "multiple explicit destinations");
                }
                dest = &operand;
            }
            if (operand.read) {
                inputs.push_back(Value(operand, ins));
            }
        }
    }
    const auto arg = [&](size_t pos) -> const std::string& {
        if (pos >= inputs.size()) {
            Reject(ins, "missing operand");
        }
        return inputs[pos];
    };
    if (name.starts_with("S_CMP_")) {
        out << "      scc = uint(" << Compare(name.substr(6), arg(0), arg(1), ins) << ");\n";
        return;
    }
    if (name.starts_with("V_CMP_") || name.starts_with("V_CMPX_")) {
        const bool cmpx = name.starts_with("V_CMPX_");
        const std::string condition = Compare(name.substr(cmpx ? 7 : 6), arg(0), arg(1), ins);
        const std::string target = cmpx ? "exec" : (dest ? Value(*dest, ins) : "vcc");
        out << "      " << target << " = WaveActiveBallot(laneActive && "
            << condition << ").x;\n";
        return;
    }
    if (dest == nullptr || !dest->reg || dest->bits > 32) {
        Reject(ins, "no supported 32-bit destination");
    }
    const auto target = Value(*dest, ins);
    const std::map<std::string_view, std::string_view> bitOps{
        {"S_AND_B32", "&"}, {"S_OR_B32", "|"}, {"S_XOR_B32", "^"},
        {"V_AND_B32", "&"}, {"V_OR_B32", "|"}, {"V_XOR_B32", "^"},
        {"S_ADD_U32", "+"}, {"S_SUB_U32", "-"}, {"S_MUL_I32", "*"},
        {"V_ADD_NC_U32", "+"}, {"V_SUB_NC_U32", "-"}, {"V_SUBREV_NC_U32", "-"}};
    const auto binary = bitOps.find(name);
    std::string expression;
    if (binary != bitOps.end()) {
        const bool reversed = name == "V_SUBREV_NC_U32";
        expression = Binary(binary->second, arg(reversed ? 1 : 0), arg(reversed ? 0 : 1));
    } else if (name == "S_MOV_B32" || name == "V_MOV_B32") {
        expression = arg(0);
    } else if (name == "S_MOVK_I32") {
        const uint32_t value = Field(ins, "SIMM16").raw;
        expression = Number((value ^ 32768u) - 32768u);
    } else if (name == "S_NOT_B32" || name == "V_NOT_B32") {
        expression = "~" + arg(0);
    } else if (name == "S_LSHL_B32" || name == "S_LSHR_B32" || name == "S_ASHR_I32" ||
        name == "V_LSHLREV_B32" || name == "V_LSHRREV_B32" || name == "V_ASHRREV_I32") {
        const bool reverse = name.starts_with("V_");
        const bool signedShift = name.find("ASHR") != std::string_view::npos;
        const std::string source = arg(reverse ? 1 : 0);
        expression = Binary(name.find("LSHL") != std::string_view::npos ? "<<" : ">>",
            signedShift ? "asint(" + source + ")" : source, "(" + arg(reverse ? 0 : 1) + " & 31u)");
        if (signedShift) {
            expression = "asuint(" + expression + ")";
        }
    } else if (name == "V_CNDMASK_B32") {
        expression = "((vcc & laneBit) != 0u ? " + arg(1) + " : " + arg(0) + ")";
    } else if (name == "V_ADD_F32" || name == "V_SUB_F32" || name == "V_MUL_F32") {
        const auto symbol = name == "V_ADD_F32" ? "+" : (name == "V_SUB_F32" ? "-" : "*");
        expression = "asuint(" + Binary(symbol, "asfloat(" + arg(0) + ")", "asfloat(" + arg(1) + ")") + ")";
    } else if (name == "S_AND_SAVEEXEC_B32" || name == "S_OR_SAVEEXEC_B32" || name == "S_XOR_SAVEEXEC_B32") {
        const auto symbol = name == "S_AND_SAVEEXEC_B32" ? "&" : (name == "S_OR_SAVEEXEC_B32" ? "|" : "^");
        out << "      { uint nextExec = " << Binary(symbol, "exec", arg(0)) << " & waveMask; "
            << target << " = exec; exec = nextExec; scc = uint(exec != 0u); }\n";
        return;
    } else {
        Reject(ins, "instruction has no verified HLSL lowering");
    }
    if (name == "S_ADD_U32" || name == "S_SUB_U32") {
        out << "      scc = uint(" << (name == "S_ADD_U32"
            ? Binary("<", expression, arg(0)) : Binary("<", arg(0), arg(1))) << ");\n";
    }
    out << "      ";
    if (ins.execMasked) {
        out << "if (laneActive) ";
    }
    if (target == "exec" || target == "vcc") {
        expression = "(" + expression + ") & waveMask";
    }
    out << target << " = " << expression << ";\n";
    if (name != "S_ADD_U32" && name != "S_SUB_U32" &&
        std::ranges::any_of(ins.operands, [](const Operand& operand) {
            return operand.write && operand.reg && operand.reg->kind == RegisterKind::Scc;
        })) {
        out << "      scc = uint(" << target << " != 0u);\n";
    }
}

}

WaveIr BuildWaveIr(std::span<const Instruction> code) {
    if (code.empty()) {
        throw std::runtime_error("Cannot build an empty CFG");
    }
    std::map<uint32_t, size_t> offsets;
    for (size_t i = 0; i < code.size(); ++i) {
        if (!offsets.emplace(code[i].offset, i).second || (i != 0 && code[i - 1].offset >= code[i].offset)) {
            throw std::runtime_error("Instruction offsets must be strictly increasing");
        }
    }
    std::set<size_t> leaders{0, code.size()};
    const auto resolve = [&](const Instruction& ins) -> size_t {
        if (!ins.target || *ins.target < 0 || *ins.target > UINT32_MAX) {
            Reject(ins, "branch target outside code");
        }
        const auto it = offsets.find(static_cast<uint32_t>(*ins.target));
        if (it == offsets.end()) {
            Reject(ins, "branch target is not an instruction boundary");
        }
        return it->second;
    };
    for (size_t i = 0; i < code.size(); ++i) {
        const auto& ins = code[i];
        if (ins.flow != Flow::Next) {
            leaders.insert(i + 1);
        }
        if (ins.target && (ins.flow == Flow::Jump || ins.flow == Flow::Conditional)) {
            leaders.insert(resolve(ins));
        }
    }
    WaveIr ir;
    std::map<size_t, size_t> blockAt;
    for (auto left = leaders.begin(), right = std::next(left); right != leaders.end(); ++left, ++right) {
        blockAt.emplace(*left, ir.blocks.size());
        ir.blocks.push_back({*left, *right, {}, {}, {}, false});
    }
    for (size_t i = 0; i < ir.blocks.size(); ++i) {
        auto& block = ir.blocks[i];
        const auto& last = code[block.end - 1];
        if ((last.flow == Flow::Jump || last.flow == Flow::Conditional) && last.target) {
            block.successors.push_back(blockAt.at(resolve(last)));
        }
        if ((last.flow == Flow::Next || last.flow == Flow::Conditional) && i + 1 < ir.blocks.size()) {
            block.successors.push_back(i + 1);
        }
        for (const size_t next : block.successors) {
            ir.blocks[next].predecessors.push_back(i);
        }
    }
    std::vector<size_t> work{0};
    ir.blocks[0].reachable = true;
    for (size_t i = 0; i < work.size(); ++i) {
        for (const size_t next : ir.blocks[work[i]].successors) {
            if (!ir.blocks[next].reachable) {
                work.push_back(next);
                ir.blocks[next].reachable = true;
            }
        }
    }
    ir.blocks[0].predecessors.insert(ir.blocks[0].predecessors.begin(), kSyntheticPredecessor);
    ir.values.resize(code.size());
    RegisterSet registers;
    size_t nextValue = 1;
    for (size_t i = 0; i < code.size(); ++i) {
        auto [uses, defs] = Accesses(code[i]);
        registers.insert(uses.begin(), uses.end());
        registers.insert(defs.begin(), defs.end());
        for (const Register reg : uses) {
            ir.values[i].uses.push_back({reg, kEntryValue});
        }
        for (const Register reg : defs) {
            ir.values[i].definitions.push_back({reg, nextValue++});
        }
    }
    std::map<Register, size_t, RegOrder> indices;
    for (const Register reg : registers) {
        indices.emplace(reg, indices.size());
    }
    std::vector<std::vector<size_t>> ends(ir.blocks.size(), std::vector<size_t>(indices.size()));
    for (const size_t i : work) {
        auto& block = ir.blocks[i];
        std::erase_if(block.predecessors, [&](size_t prev) {
            return prev != kSyntheticPredecessor && !ir.blocks[prev].reachable;
        });
        if (block.predecessors.size() > 1) {
            for (const Register reg : registers) {
                block.phis.push_back({{reg, nextValue++}, {}});
            }
        }
    }
    // Phi result IDs are fixed before propagation, including loop headers.
    for (const size_t i : work) {
        const auto& block = ir.blocks[i];
        auto& current = ends[i];
        if (block.predecessors.size() == 1 && block.predecessors[0] != kSyntheticPredecessor) {
            current = ends[block.predecessors[0]];
        }
        for (const auto& phi : block.phis) {
            current[indices.at(phi.result.reg)] = phi.result.value;
        }
        for (size_t j = block.first; j < block.end; ++j) {
            for (auto& use : ir.values[j].uses) {
                use.value = current[indices.at(use.reg)];
            }
            for (const auto def : ir.values[j].definitions) {
                current[indices.at(def.reg)] = def.value;
            }
        }
    }
    for (const size_t i : work) {
        auto& block = ir.blocks[i];
        for (auto& phi : block.phis) {
            for (const size_t prev : block.predecessors) {
                phi.incoming.push_back(prev == kSyntheticPredecessor ? kEntryValue : ends[prev][indices.at(phi.result.reg)]);
            }
        }
    }
    return ir;
}

WaveTranslation EmitWave32(const Container& source, std::span<const Instruction> code,
    const WaveIr& ir, const WaveOptions& options) {
    const auto [x, y, z] = options.threads;
    if (code.empty() || ir.blocks.empty() || ir.values.size() != code.size() ||
        source.stage != Stage::Compute || x == 0 || x > 1024 || y == 0 || y > 1024 ||
        z == 0 || z > 64 || uint64_t{x} * y * z > 1024) {
        throw std::runtime_error("HLSL lowering requires a compute shader with valid numthreads");
    }
    State state{{}, options, {}, false};
    state.record.stage = source.stage;
    state.record.sha = source.sha256;
    state.record.dxbc = source.dxbcHash;
    state.record.features = 1u << 8;
    RegisterSet initialized{{RegisterKind::Exec, 0}};
    RegisterSet descriptorRegs;
    std::ostringstream declarations, init;
    declarations << "// GFX10.3 Wave32 compute translation\n";
    for (const auto& root : options.roots) {
        const Register reg{RegisterKind::Scalar, root.firstSgpr};
        if (root.firstSgpr >= 106 || !initialized.insert(reg).second) {
            throw std::runtime_error("Duplicate or invalid root-source SGPR");
        }
        if (root.kind == RootKind::Srv || root.kind == RootKind::Uav) {
            const Register high{RegisterKind::Scalar, static_cast<uint16_t>(reg.index + 1)};
            if (high.index >= 106 || !initialized.insert(high).second) {
                throw std::runtime_error("Overlapping root descriptor SGPR pair");
            }
            descriptorRegs.insert(reg);
            descriptorRegs.insert(high);
        } else {
            if (root.firstSgpr >= 64) {
                throw std::runtime_error("Root user-data SGPR exceeds the PCSH limit");
            }
            const uint32_t index = root.firstSgpr;
            state.record.userDataDwords = std::max(state.record.userDataDwords, index + 1);
            const uint8_t kind = root.kind == RootKind::Constant ? uint8_t{0} : uint8_t{3};
            state.record.userData.push_back({index, root.slot, kind, 0, root.dword});
            init << "  s" << index << " = userData[" << index / 4 << "][" << index % 4 << "];\n";
        }
    }
    for (size_t i = 0; i < options.localIdVgprs.size(); ++i) {
        if (const auto reg = options.localIdVgprs[i]) {
            if (!initialized.insert({RegisterKind::Vector, *reg}).second) {
                throw std::runtime_error("Duplicate local-ID VGPR");
            }
            init << "  v" << unsigned(*reg) << " = localId[" << i << "];\n";
        }
    }
    if (state.record.userDataDwords != 0) {
        // Native user data registers retain their slot. The runtime exposes this at b0 space0.
        state.record.userDataDwords = (state.record.userDataDwords + 3) & ~3u;
        declarations << "cbuffer ScarlettUserData : register(b0, space0) { uint4 userData["
            << state.record.userDataDwords / 4 << "]; };\n";
    }
    // Propagate an undefined entry value through loop and join phis.
    std::set<size_t> undefined;
    bool changed;
    do {
        changed = false;
        for (const auto& block : ir.blocks) {
            for (const auto& phi : block.phis) {
                if (std::ranges::any_of(phi.incoming, [&](size_t value) {
                    return value == kEntryValue ? !initialized.contains(phi.result.reg) : undefined.contains(value);
                })) {
                    changed |= undefined.insert(phi.result.value).second;
                }
            }
        }
    } while (changed);
    state.out << "  uint nextBlock = 0u;\n  [loop] while (true) {\n"
              << "    bool laneActive = (exec & laneBit) != 0u;\n    switch (nextBlock) {\n";
    RegisterSet used = initialized;
    bool canReturn = false;
    for (size_t id = 0; id < ir.blocks.size(); ++id) {
        const auto& block = ir.blocks[id];
        if (!block.reachable) {
            continue;
        }
        state.out << "    case " << id << "u: {\n";
        for (size_t i = block.first; i < block.end; ++i) {
            const auto& ins = code[i];
            for (const auto& operand : ins.operands) {
                if (operand.read && operand.reg && descriptorRegs.contains(*operand.reg) &&
                    operand.field != "SADDR" && operand.field != "SBASE") {
                    Reject(ins, "mapped descriptor address is used as ordinary register data");
                }
            }
            for (const auto use : ir.values[i].uses) {
                used.insert(use.reg);
                const bool preservedDest = ins.execMasked && use.reg.kind == RegisterKind::Vector &&
                    std::ranges::none_of(ins.operands, [&](const Operand& operand) {
                        return operand.read && operand.reg == use.reg;
                    });
                const bool uninitialized = use.value == kEntryValue
                    ? !initialized.contains(use.reg) : undefined.contains(use.value);
                if (uninitialized && !preservedDest) {
                    Reject(ins, "register read at entry has no explicit ABI mapping");
                }
            }
            for (const auto def : ir.values[i].definitions) {
                used.insert(def.reg);
                if (descriptorRegs.contains(def.reg)) {
                    Reject(ins, "instruction overwrites a mapped root descriptor address");
                }
            }
            state.out << "      // " << Disassemble(ins) << "\n";
            if (ins.flow == Flow::Next) {
                state.out << "      laneActive = (exec & laneBit) != 0u;\n";
                EmitInstruction(state, ins);
            } else if (ins.flow == Flow::End && ins.mnemonic == "S_ENDPGM") {
                state.out << "      return;\n";
                canReturn = true;
            } else if (ins.flow == Flow::Jump && ins.mnemonic == "S_BRANCH" && block.successors.size() == 1) {
                state.out << "      nextBlock = " << block.successors[0] << "u;\n";
            } else if (ins.flow == Flow::Conditional && block.successors.size() == 2) {
                state.out << "      nextBlock = " << BranchTest(ins) << " ? " << block.successors[0]
                    << "u : " << block.successors[1] << "u;\n";
            } else {
                Reject(ins, "unsupported native control flow");
            }
        }
        if (code[block.end - 1].flow == Flow::Next) {
            if (block.successors.size() != 1) {
                Reject(code[block.end - 1], "reachable fall-through beyond code");
            }
            state.out << "      nextBlock = " << block.successors[0] << "u;\n";
        }
        if (code[block.end - 1].flow != Flow::End) {
            state.out << "      break;\n";
        }
        state.out << "    }\n";
    }
    if (!canReturn || (state.usesBarrier && ir.blocks.size() != 1)) {
        throw std::runtime_error("Shader lacks a reachable exit or uses a barrier outside straight-line code");
    }
    state.out << "    default: return;\n    }\n  }\n}\n";
    for (const uint8_t slot : state.record.srvs) {
        declarations << "ByteAddressBuffer rootT" << unsigned(slot) << " : register(t" << unsigned(slot) << ", space1);\n";
    }
    for (const uint8_t slot : state.record.uavs) {
        declarations << "RWByteAddressBuffer rootU" << unsigned(slot) << " : register(u" << unsigned(slot) << ", space1);\n";
    }
    if (!state.record.srvs.empty() || !state.record.uavs.empty()) {
        state.record.features |= 1u << 7;
    }
    declarations << "[WaveSize(32)] [numthreads(" << x << ", " << y << ", " << z << ")]\n"
        << "void main(uint3 localId : SV_GroupThreadID) {\n"
        << "  uint waveMask = WaveActiveBallot(true).x;\n"
        << "  uint exec = waveMask;\n  uint laneBit = 1u << WaveGetLaneIndex();\n";
    for (const Register reg : used) {
        if (reg.kind == RegisterKind::Exec || reg.kind == RegisterKind::Special ||
            descriptorRegs.contains(reg)) {
            continue;
        }
        declarations << "  uint " << RegisterName(reg, code.front()) << " = 0u;\n";
    }
    return {declarations.str() + init.str() + state.out.str(), std::move(state.record)};
}

namespace {

std::string HlslElementType(const SignatureElement& el) {
    std::string base = "uint";
    if (el.componentType == 2) {
        base = "int";
    } else if (el.componentType == 3) {
        base = "float";
    }
    const unsigned masked = static_cast<unsigned>(el.mask & 0xfu);
    const unsigned width = std::clamp(static_cast<unsigned>(std::bit_width(masked)), 1u, 4u);
    return width == 1u ? base : (base + std::to_string(width));
}

std::string HlslSemantic(const SignatureElement& el) {
    if (el.semanticName.starts_with("SV_") && el.semanticIndex == 0) {
        return el.semanticName;
    }
    return el.semanticName + std::to_string(el.semanticIndex);
}

void EmitStructFromSignature(std::ostringstream& out, std::string_view structName,
    std::span<const SignatureElement> sig, std::string_view fallbackField) {
    out << "struct " << structName << " {\n";
    if (sig.empty()) {
        out << "  " << fallbackField << "\n";
    } else {
        for (size_t i = 0; i < sig.size(); ++i) {
            out << "  " << HlslElementType(sig[i]) << " attr" << i << " : " << HlslSemantic(sig[i]) << ";\n";
        }
    }
    out << "};\n";
}

void PopulateStageHeaderRoots(const WaveOptions& options, PackRecord& record, std::ostringstream& declarations) {
    RegisterSet initialized;
    std::vector<uint8_t> srvs;
    std::vector<uint8_t> uavs;
    for (const auto& root : options.roots) {
        const Register reg{RegisterKind::Scalar, root.firstSgpr};
        if (root.firstSgpr >= 106 || !initialized.insert(reg).second) {
            throw std::runtime_error("Duplicate or invalid root-source SGPR");
        }
        if (root.kind == RootKind::Srv || root.kind == RootKind::Uav) {
            const Register high{RegisterKind::Scalar, static_cast<uint16_t>(reg.index + 1)};
            if (high.index >= 106 || !initialized.insert(high).second) {
                throw std::runtime_error("Overlapping root descriptor SGPR pair");
            }
            auto& slots = root.kind == RootKind::Srv ? srvs : uavs;
            if (std::ranges::find(slots, root.slot) == slots.end()) {
                slots.push_back(root.slot);
            }
        } else {
            if (root.firstSgpr >= 64) {
                throw std::runtime_error("Root user-data SGPR exceeds the PCSH limit");
            }
            const uint32_t index = root.firstSgpr;
            record.userDataDwords = std::max(record.userDataDwords, index + 1);
            const uint8_t kind = root.kind == RootKind::Constant ? uint8_t{0} : uint8_t{3};
            record.userData.push_back({index, root.slot, kind, 0, root.dword});
        }
    }
    if (record.userDataDwords != 0) {
        record.userDataDwords = (record.userDataDwords + 3) & ~3u;
        declarations << "cbuffer ScarlettUserData : register(b0, space0) { uint4 userData["
            << record.userDataDwords / 4 << "]; };\n";
    }
    for (const uint8_t slot : srvs) {
        record.srvs.push_back(slot);
        declarations << "ByteAddressBuffer rootT" << unsigned(slot)
            << " : register(t" << unsigned(slot) << ", space1);\n";
    }
    for (const uint8_t slot : uavs) {
        record.uavs.push_back(slot);
        declarations << "RWByteAddressBuffer rootU" << unsigned(slot)
            << " : register(u" << unsigned(slot) << ", space1);\n";
    }
    if (!record.srvs.empty() || !record.uavs.empty()) {
        record.features |= 1u << 7;
    }
}

}

StageHeaderTranslation EmitStageHeader(const Container& source, const WaveOptions& options) {
    if (source.stage != Stage::Vertex && source.stage != Stage::Mesh) {
        throw std::runtime_error("Stage header emission supports Vertex and Mesh stages only");
    }
    StageHeaderTranslation result;
    result.record.stage = source.stage;
    result.record.sha = source.sha256;
    result.record.dxbc = source.dxbcHash;
    result.record.features = 1u << 8;

    std::ostringstream out;
    out << "// Clean-room Scarlett " << StageName(source.stage) << " stage metadata header\n"
        << "// Source SHA-256: " << Hex(source.sha256) << "\n";
    if (source.metadata.shaderFeatureFlags) {
        out << "// SFI0 flags: 0x" << std::hex << *source.metadata.shaderFeatureFlags << std::dec << "\n";
    }
    for (const auto& row : source.resources) {
        out << "// PSV0 binding: type=" << row.type << " space=" << row.space
            << " reg=" << row.first << ".." << row.last << "\n";
    }
    PopulateStageHeaderRoots(options, result.record, out);

    if (source.stage == Stage::Vertex) {
        out << "// Vertex outputPositionPresent=" << (source.metadata.outputPositionPresent ? 1 : 0) << "\n";
        EmitStructFromSignature(out, "VSInput", source.metadata.inputSignature,
            "uint vertexId : SV_VertexID;");
        EmitStructFromSignature(out, "VSOutput", source.metadata.outputSignature,
            "float4 position : SV_Position;");
        out << "VSOutput main(VSInput input) {\n"
            << "  VSOutput output = (VSOutput)0;\n"
            << "  (void)input;\n"
            << "  return output;\n"
            << "}\n";
    } else {
        const bool optionsHasThreads = std::ranges::any_of(options.threads, [](uint32_t n) { return n != 0; });
        std::array<uint32_t, 3> threads{};
        if (source.threads) {
            threads = *source.threads;
            if (optionsHasThreads && options.threads != threads) {
                throw std::runtime_error("--threads disagrees with Mesh PSV0 numthreads");
            }
        } else if (optionsHasThreads) {
            threads = options.threads;
        }
        const auto [x, y, z] = threads;
        if (x == 0 || x > 1024 || y == 0 || y > 1024 || z == 0 || z > 64 || uint64_t{x} * y * z > 1024) {
            throw std::runtime_error("Mesh shader requires valid numthreads");
        }
        if (source.metadata.meshOutputTopology == MeshOutputTopology::Undefined) {
            throw std::runtime_error("Mesh shader lacks output topology metadata");
        }
        const uint16_t maxVerts = source.metadata.maxOutputVertices;
        const uint16_t maxPrims = source.metadata.maxOutputPrimitives;
        if (maxVerts == 0 || maxVerts > 256 || maxPrims == 0 || maxPrims > 256) {
            throw std::runtime_error("Mesh shader output vertex/primitive bounds must be 1..256");
        }
        const auto topoName = MeshTopologyName(source.metadata.meshOutputTopology);
        const char* indexType = source.metadata.meshOutputTopology == MeshOutputTopology::Line
            ? "uint2" : "uint3";
        out << "// Mesh topology=" << topoName << " maxVerts=" << maxVerts
            << " maxPrims=" << maxPrims << " gsBytes=" << source.metadata.groupSharedBytesUsed
            << " payloadBytes=" << source.metadata.payloadSizeInBytes << "\n";
        EmitStructFromSignature(out, "MSVertex", source.metadata.outputSignature,
            "float4 position : SV_Position;");
        const bool hasPrims = !source.metadata.primitiveSignature.empty();
        if (hasPrims) {
            EmitStructFromSignature(out, "MSPrimitive", source.metadata.primitiveSignature,
                "uint primitiveId : SV_PrimitiveID;");
        }
        out << "[outputtopology(\"" << topoName << "\")]\n"
            << "[numthreads(" << x << ", " << y << ", " << z << ")]\n"
            << "void main(\n"
            << "  uint3 localId : SV_GroupThreadID,\n"
            << "  uint3 groupId : SV_GroupID,\n"
            << "  out vertices MSVertex verts[" << maxVerts << "],\n"
            << "  out indices " << indexType << " primIndices[" << maxPrims << "]";
        if (hasPrims) {
            out << ",\n  out primitives MSPrimitive prims[" << maxPrims << "]";
        }
        out << ") {\n"
            << "  (void)localId;\n"
            << "  (void)groupId;\n"
            << "  SetMeshOutputCounts(0u, 0u);\n"
            << "  if (localId.x == 0u && localId.y == 0u && localId.z == 0u && groupId.x == 0xffffffffu) {\n"
            << "    verts[0] = (MSVertex)0;\n"
            << "    primIndices[0] = (" << indexType << ")0;\n";
        if (hasPrims) {
            out << "    prims[0] = (MSPrimitive)0;\n";
        }
        out << "  }\n"
            << "}\n";
    }
    result.hlsl = out.str();
    return result;
}

}
