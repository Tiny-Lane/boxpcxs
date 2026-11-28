#pragma once

#include "dxbc_scarlett_container.h"

namespace scarlett {

enum class Flow { Next, End, Jump, Conditional, Indirect };
enum class RegisterKind { Scalar, Vector, Scc, Vcc, Exec, Special };
struct Register {
    RegisterKind kind;
    uint16_t index;
    bool operator==(const Register&) const = default;
};
struct Operand {
    std::string_view field, type;
    uint32_t raw;
    uint16_t bits;
    bool read, write;
    std::optional<Register> reg;
    std::optional<uint32_t> immediate;
};
struct Instruction {
    uint32_t offset = 0;
    std::array<uint32_t, 5> words{};
    uint8_t wordCount = 0;
    uint16_t opcode = 0;
    std::string_view encoding, mnemonic;
    Flow flow = Flow::Next;
    std::optional<int64_t> target;
    std::vector<Operand> operands;
    bool execMasked = false;
    bool HasField(std::string_view field) const;
    const Operand* Find(std::string_view field) const;
};

std::vector<Instruction> DecodeRdna2(Bytes code);
std::string Disassemble(const Instruction& instruction);

}
