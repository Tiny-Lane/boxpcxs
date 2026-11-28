#include "rdna2_decoder.h"

#include <algorithm>
#include <bit>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace scarlett {
namespace {

struct OperandSpec {
    std::string_view field, type;
    uint16_t width;
    bool read, write;
    uint8_t first, firstWidth, second, secondWidth;
};
struct EncodingSpec {
    uint64_t mask, key;
    std::string_view encoding, name;
    uint16_t opcode;
    uint8_t words;
    std::string_view condition;
    Flow flow;
    uint32_t operandOffset;
    uint8_t operandCount;
};
#include "rdna2_tables.inc"

bool Starts(std::string_view value, std::string_view prefix) {
    return value.starts_with(prefix);
}

uint32_t Get(std::span<const uint32_t> words, uint8_t start, uint8_t width) {
    if (width == 0) {
        return 0;
    }
    const uint32_t mask = width == 32 ? 0xffffffffu : (1u << width) - 1u;
    return (words[start / 32] >> (start % 32)) & mask;
}

uint32_t OperandBits(std::span<const uint32_t> words, const OperandSpec& spec) {
    const uint32_t low = Get(words, spec.first, spec.firstWidth);
    if (spec.secondWidth == 0) {
        return low;
    }
    return low | (Get(words, spec.second, spec.secondWidth) << spec.firstWidth);
}

bool Match(const EncodingSpec& spec, uint32_t first, uint32_t second) {
    if (((uint64_t{second} << 32 | first) & spec.mask) != spec.key) {
        return false;
    }
    const auto encoding = spec.encoding;
    const auto condition = spec.condition;
    const uint32_t vsrc = first & 511;
    uint32_t ext = vsrc;
    if (encoding.find("VOP3") != std::string_view::npos) {
        ext = second & 511;
    }
    if (Starts(condition, "has_nsa_")) {
        return (first >> 1 & 3) == static_cast<uint32_t>(condition.back() - '0');
    }
    if (condition == "has_sdwa") {
        if (vsrc != 249) {
            return false;
        }
        if (encoding.starts_with("VOP2")) {
            return encoding.ends_with("SDST_ENC") == ((second & (1u << 15)) != 0);
        }
        return true;
    }
    if (condition == "has_dpp8") {
        return ext == 233 || ext == 234;
    }
    if (condition == "has_dpp16") {
        return ext == 250;
    }
    if (encoding == "ENC_MIMG") {
        return (first & 6) == 0;
    }
    if (encoding == "ENC_VOP1" || encoding == "ENC_VOPC" || encoding == "ENC_VOP2") {
        if (vsrc == 233 || vsrc == 234 || vsrc == 249 || vsrc == 250) {
            return false;
        }
    }
    if (condition == "has_lit") {
        return vsrc == 255;
    }
    const bool scalar = encoding.find("SOP") != std::string_view::npos;
    const uint32_t literals = scalar
        ? static_cast<uint32_t>((first & 255) == 255) |
            (static_cast<uint32_t>((first >> 8 & 255) == 255) << 1)
        : static_cast<uint32_t>((second & 511) == 255) |
            (static_cast<uint32_t>((second >> 9 & 511) == 255) << 1) |
            (static_cast<uint32_t>((second >> 18 & 511) == 255) << 2);
    if (condition.starts_with("has_lit_")) {
        uint32_t required = 0;
        for (const char c : condition) {
            if (c >= '0' && c <= '2') {
                required |= 1u << (c - '0');
            }
        }
        // SOP1 bits 8..15 are the opcode, not a source.
        return (encoding.starts_with("SOP1") ? literals & 1u : literals) == required;
    }
    if (condition.starts_with("Not")) {
        return ext != 233 && ext != 234 && ext != 250 && literals == 0;
    }
    return condition == "default";
}

const EncodingSpec* Lookup(uint32_t first, uint32_t second) {
    const uint32_t top = first >> 24;
    const EncodingSpec* match = nullptr;
    for (uint32_t i = kBucketOffsets[top]; i < kBucketOffsets[top + 1]; ++i) {
        const auto& candidate = kEncodings[i];
        if (!Match(candidate, first, second)) {
            continue;
        }
        if (match == nullptr ||
            std::popcount(candidate.mask) > std::popcount(match->mask) ||
            (candidate.mask == match->mask && candidate.words > match->words) ||
            (candidate.mask == match->mask && candidate.words == match->words &&
             candidate.condition != "default" && match->condition == "default")) {
            match = &candidate;
        }
    }
    return match;
}

std::optional<Register> Scalar(uint32_t value) {
    const auto index = static_cast<uint16_t>(value);
    if (value <= 105) {
        return Register{RegisterKind::Scalar, index};
    }
    if (value == 106 || value == 107) {
        return Register{RegisterKind::Vcc, static_cast<uint16_t>(value - 106)};
    }
    if (value == 126 || value == 127) {
        return Register{RegisterKind::Exec, static_cast<uint16_t>(value - 126)};
    }
    if (value == 253) {
        return Register{RegisterKind::Scc, 0};
    }
    if (value <= 127 || value == 251 || value == 252) {
        return Register{RegisterKind::Special, index};
    }
    return {};
}

std::optional<uint32_t> InlineConstant(uint32_t value) {
    if (value >= 128 && value <= 192) {
        return value - 128;
    }
    if (value >= 193 && value <= 208) {
        return 192u - value;
    }
    constexpr float kConstants[] = {0.5f, -0.5f, 1.f, -1.f, 2.f, -2.f, 4.f, -4.f,
        0.15915494309189535f};
    if (value >= 240 && value <= 248) {
        return std::bit_cast<uint32_t>(kConstants[value - 240]);
    }
    return {};
}

Operand DecodeOperand(const OperandSpec& spec, std::span<const uint32_t> words) {
    Operand operand{spec.field, spec.type, OperandBits(words, spec), spec.width,
        spec.read, spec.write, {}, {}};
    const uint32_t raw = operand.raw;
    const auto field = operand.field;
    const auto type = operand.type;
    if (field == "LITERAL" || type == "LABEL" || type == "WAITCNT" ||
        type.starts_with("SIMM")) {
        operand.immediate = raw;
    } else if (type == "VGPR" || type == "VGPR_EXT" || type == "SRC_SIMPLE") {
        operand.reg = Register{RegisterKind::Vector, static_cast<uint16_t>(raw)};
    } else if (field == "SRC0" || field == "SRC1" || field == "SRC2" || Starts(field, "SSRC")) {
        if (raw >= 256) {
            operand.reg = Register{RegisterKind::Vector, static_cast<uint16_t>(raw - 256)};
        } else {
            operand.reg = Scalar(raw);
            if (!operand.reg) {
                operand.immediate = InlineConstant(raw);
            }
        }
    } else if (field.empty() && type.find("EXEC") != std::string_view::npos) {
        operand.reg = Register{RegisterKind::Exec, 0};
    } else if (field.empty() && type.find("VCC") != std::string_view::npos) {
        operand.reg = Register{RegisterKind::Vcc, 0};
    } else if (field.empty() && type.find("SCC") != std::string_view::npos) {
        operand.reg = Register{RegisterKind::Scc, 0};
    } else if (field == "SRSRC" || field == "SSAMP") {
        operand.reg = Scalar(raw * 4);
    } else if (field == "SBASE") {
        operand.reg = Scalar(raw * 2);
    } else if (Starts(type, "SREG") || field == "SDST" || field == "SOFFSET") {
        if (field != "SADDR" || raw != 125) {
            operand.reg = Scalar(raw);
            if (!operand.reg) {
                operand.immediate = InlineConstant(raw);
            }
        }
    }
    return operand;
}

}

const Operand* Instruction::Find(std::string_view field) const {
    const auto it = std::ranges::find(operands, field, &Operand::field);
    return it == operands.end() ? nullptr : &*it;
}

bool Instruction::HasField(std::string_view field) const {
    return Find(field) != nullptr;
}

std::vector<Instruction> DecodeRdna2(Bytes code) {
    if (code.empty() || code.size() % 4 != 0 || code.size() > UINT32_MAX) {
        throw std::runtime_error("Native instruction stream must be DWORD aligned");
    }
    std::vector<Instruction> result;
    for (size_t offset = 0; offset < code.size();) {
        const uint32_t first = U32(code, offset);
        const uint32_t second = code.size() - offset >= 8 ? U32(code, offset + 4) : 0;
        const auto* spec = Lookup(first, second);
        if (spec == nullptr || spec->words > (code.size() - offset) / 4) {
            std::ostringstream error;
            error << "Unknown or truncated GFX10.3 instruction at +0x" << std::hex << offset
                  << " (0x" << first << ')';
            throw std::runtime_error(error.str());
        }
        Instruction instruction;
        instruction.offset = static_cast<uint32_t>(offset);
        instruction.wordCount = spec->words;
        // Native streams can encode a VOP3 literal even on the operand-less V_NOP.
        const bool nopLiteral = spec->name == "V_NOP" && spec->encoding == "ENC_VOP3" &&
            ((second >> 18) & 511u) == 255u;
        if (nopLiteral) {
            instruction.wordCount = 3;
            if (code.size() - offset < 12) {
                throw std::runtime_error("Truncated VOP3 V_NOP literal");
            }
        }
        instruction.opcode = spec->opcode;
        instruction.encoding = spec->encoding;
        instruction.mnemonic = spec->name;
        instruction.flow = spec->flow;
        instruction.execMasked = instruction.mnemonic.starts_with("V_") ||
            instruction.encoding.find("VOP") != std::string_view::npos ||
            instruction.encoding.starts_with("ENC_VINTRP") ||
            instruction.encoding.starts_with("ENC_FLAT") ||
            instruction.encoding.starts_with("ENC_DS") ||
            instruction.encoding.starts_with("ENC_MUBUF") ||
            instruction.encoding.starts_with("ENC_MTBUF") ||
            instruction.encoding.find("MIMG") != std::string_view::npos ||
            instruction.encoding.starts_with("ENC_EXP");
        const size_t length = size_t{instruction.wordCount} * 4;
        for (size_t i = 0; i < instruction.wordCount; ++i) {
            instruction.words[i] = U32(code, offset + i * 4);
        }
        if (nopLiteral) {
            instruction.operands.push_back({"LITERAL", "SIMM32", instruction.words[2], 32,
                false, false, {}, instruction.words[2]});
        }
        for (size_t i = 0; i < spec->operandCount; ++i) {
            auto operand = DecodeOperand(kOperands[spec->operandOffset + i],
                std::span(instruction.words).first(spec->words));
            const bool literalSelector = operand.field.starts_with("SRC") || operand.field.starts_with("SSRC");
            if (literalSelector && operand.raw == 255 && !operand.reg && !operand.immediate) {
                throw std::runtime_error("Invalid GFX10.3 literal selector at byte " + std::to_string(offset));
            }
            instruction.operands.push_back(std::move(operand));
        }
        const auto label = std::ranges::find(instruction.operands, "LABEL", &Operand::type);
        if (label != instruction.operands.end()) {
            const auto displacement = std::bit_cast<int16_t>(static_cast<uint16_t>(label->raw));
            instruction.target = static_cast<int64_t>(offset + length) + int64_t{displacement} * 4;
        }
        result.push_back(std::move(instruction));
        offset += length;
    }
    return result;
}

std::string Disassemble(const Instruction& instruction) {
    std::ostringstream out;
    out << std::hex << std::setw(6) << std::setfill('0') << instruction.offset << "  "
        << instruction.mnemonic << " [" << instruction.encoding << ']';
    for (const auto& operand : instruction.operands) {
        out << ' ' << (operand.field.empty() ? operand.type : operand.field) << '=';
        if (operand.reg && operand.reg->kind == RegisterKind::Vector) {
            out << 'v' << std::dec << operand.reg->index << std::hex;
        } else if (operand.reg && operand.reg->kind == RegisterKind::Scalar) {
            out << 's' << std::dec << operand.reg->index << std::hex;
        } else {
            out << "0x" << operand.immediate.value_or(operand.raw);
        }
    }
    if (instruction.target) {
        out << " -> " << std::showbase << *instruction.target;
    }
    return out.str();
}

}
