#pragma once

#include "pcshp_writer.h"
#include "rdna2_decoder.h"

namespace scarlett {

struct ValueFlow {
    Register reg;
    size_t value;
};
struct Phi {
    ValueFlow result;
    std::vector<size_t> incoming;
};
struct InstructionFlow {
    std::vector<ValueFlow> uses, definitions;
};
struct Block {
    size_t first, end;
    std::vector<size_t> predecessors, successors;
    std::vector<Phi> phis;
    bool reachable = false;
};
struct WaveIr {
    std::vector<Block> blocks;
    std::vector<InstructionFlow> values;
};
WaveIr BuildWaveIr(std::span<const Instruction> code);

enum class RootKind { Constant, Table, Srv, Uav };
struct RootSource {
    RootKind kind;
    uint8_t firstSgpr, slot;
    uint32_t dword = 0;
};
struct WaveOptions {
    std::array<uint32_t, 3> threads{};
    std::vector<RootSource> roots;
    // These inputs must come from an independently established native ABI.
    std::array<std::optional<uint8_t>, 3> localIdVgprs{};
};
struct WaveTranslation {
    std::string hlsl;
    PackRecord record;
};
WaveTranslation EmitWave32(const Container& source, std::span<const Instruction> code,
    const WaveIr& ir, const WaveOptions& options);

struct StageHeaderTranslation {
    std::string hlsl;
    PackRecord record;
};

// Emit clean-room HLSL stage header/metadata skeleton and PCSH binding metadata
// for Vertex (vs_6_6) or Mesh (ms_6_6) containers.
StageHeaderTranslation EmitStageHeader(const Container& source, const WaveOptions& options = {});

}
