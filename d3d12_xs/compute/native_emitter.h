#pragma once

#include "native_image.h"
#include "native_control_flow.h"
#include "native_schedule.h"
#include "../descriptors/stride_layout.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <map>
#include <optional>

namespace pc_compat::compute_detail::rdna {

using native_shader::Bytes;
using std::to_string;
using View = translated_shader_cache::NativeView;
using Kind = View::Kind;
// SGPRs can hold a scalar word, a lane predicate, or part of a descriptor. Keep
// these distinct and intersect definite assignments at each join.
enum Value : int {
    Unknown = -1, Data = -2, Zero = -4, Predicate = -5, Immediate = -6,
    ResourceHeap = -7, SamplerHeap = -8, Table = -64, HeapBuffer = ImageProgram::maxViews*8, HeapTexture = HeapBuffer+108,
    HeapTextureTail = HeapTexture+108, CodeLow=HeapTextureTail+108, CodeHigh
};
struct State {
    std::array<int, 108> s;
    std::array<UINT,108> literals{};
    // If every incoming edge reloads a descriptor inside this loop, a
    // prior iteration need not carry that descriptor around the latch.
    std::array<size_t,108> descriptorDefined{};
    std::bitset<256> v, conditional, uniform, packed, zero;
    // One-based age among ordered VM loads. A wait for N outstanding
    // loads retires only results older than the N youngest instructions.
    std::array<uint8_t,256> pendingBuffer{};
    bool scc = false, uniformScc = false;
    int knownScc = -1;
    std::optional<UINT> m0;
    std::bitset<108> pendingScalar;
    State() { s.fill(Unknown); }

    bool Constant(UINT src, UINT literal, UINT& value) const
    {
        if (src<106 && (s[src]==Zero || s[src]==Immediate)) value=literals[src];
        else if (src==255) value=literal;
        else return native_shader::InlineBits(src,value);
        return true;
    }

    void SetConstant(UINT dst, UINT bits)
    {
        s[dst]=bits ? Immediate : Zero;
        literals[dst]=bits;
    }

    void Merge(const State& other)
    {
        for (size_t i=0; i<s.size(); ++i) {
            descriptorDefined[i]=(std::min)(descriptorDefined[i],other.descriptorDefined[i]);
            if (s[i] == other.s[i] && (s[i]!=Immediate || literals[i]==other.literals[i])) continue;
            const auto word = [](int x) { return x==Data || x==Zero || x==Immediate; };
            s[i] = word(s[i]) && word(other.s[i]) ? Data : Unknown;
        }
        // A lane can leave a masked retry loop with a value that the
        // lanes taking the early exit never needed. Keep those definitions
        // separate from unconditional values and from never-written VGPRs.
        conditional |= other.conditional | (v ^ other.v);
        v &= other.v;
        uniform &= other.uniform;
        packed &= other.packed;
        zero &= other.zero;
        for (size_t i=0;i<pendingBuffer.size();++i) {
            auto& age=pendingBuffer[i];
            const auto incoming=other.pendingBuffer[i];
            if (!age || (incoming && incoming<age)) age=incoming;
        }
        if (knownScc!=other.knownScc) knownScc=-1;
        if (m0!=other.m0) m0.reset();
        pendingScalar |= other.pendingScalar;
        scc &= other.scc;
        uniformScc &= other.uniformScc;
    }
};

// One instance owns one lowering. Code is never shared across concurrent
// compilations. All instruction families update this same validation state.
struct Emitter {
    const native_shader::Program& program;
    ImageProgram& out;
    Bytes code=program.code;
    SharedEpilogue epilogue;
    ComputeSchedule schedule;
    State state;
    std::map<size_t, State> targets;
    std::bitset<ImageProgram::maxViews> accessed;
    std::string body;
    size_t pc = 0;
    bool valid = true, reachable = true, guarded = false, hasStore = false, reduces = false;
    bool masked = false;
    UINT temp = 0;
    UINT waveSize = 0, threads = 0, snapshots = 0;
    UINT localWords = 0;
    std::array<UINT,256> snapshot{};
    bool sampled = false, readsCode = false;
    std::bitset<ImageProgram::maxViews> floatAccess;
    size_t blockStart = 0;
    UINT repeats = 0;
    std::vector<bool> boundaries;
    // Some loops branch over their update on entry. A runtime back edge
    // must name that update exactly and close the innermost loop first.
    struct Loop {
        size_t updatePc, header;
        UINT update;
        std::array<int,108> initial;
        std::bitset<108> required;
    };
    std::vector<Loop> loops;
    bool runtimeLoop = false, firstActive = false;
    // A loop whose only entry is its first instruction needs a guard
    // even when no forward branch has been seen yet. Confirm the predicted
    // edge at decode time so a literal cannot be mistaken for a branch.
    std::map<size_t,size_t> headers;
    bool exchange = false, ballots = false, earlyExit = false;

    void RequireIdentity(UINT reg, UINT count)
    {
        for (auto& loop : loops)
            for (UINT i=reg;i<reg+count;++i)
                if (state.descriptorDefined[i]<=loop.header && loop.initial[i]==state.s[i]) loop.required.set(i);
    }

    UINT Next()
    {
        UINT word = 0;
        if (!ReadPod(code, pc*4, word)) valid = false;
        ++pc;
        return word;
    }
    static std::string V(UINT i) { return "v[" + to_string(i) + "]"; }
    static std::string S(UINT i) { return "s[" + to_string(i) + "]"; }
    static std::string Mask(UINT i) { return "mask[" + to_string(i) + "]"; }
    static std::string Bits(UINT value) { return to_string(value)+"u"; }
    std::string Read(UINT src, UINT literal)
    {
        if (src<106 && state.pendingScalar[src]) { valid=false; return {}; }
        if (src < 106 && (state.s[src]==Data || state.s[src]==Zero || state.s[src]==Immediate ||
                          state.s[src]==CodeLow || state.s[src]==CodeHigh)) return S(src);
        if (src<106 && state.s[src]==static_cast<int>(HeapTexture+src)) {
            // The native image descriptor carries view-relative dimensions.
            // Never manufacture its guest base address, format or tile mode.
            const UINT component=src%4;
            if (component && state.s[src-component]==static_cast<int>(HeapTexture+src-component)) {
                RequireIdentity(src-component,4);
                return S(src);
            }
        }
        if (src >= 256 && src < 512 && !state.pendingBuffer[src-256] &&
            (state.v[src-256] || (masked && state.conditional[src-256]))) return V(src-256);
        if (src == 255) return Bits(literal);
        UINT value = 0;
        if (native_shader::InlineBits(src,value)) return Bits(value);
        valid = false;
        return {};
    }
    void DefineVector(UINT dst, bool packed)
    {
        state.v.set(dst);
        state.conditional.reset(dst);
        state.packed.set(dst,packed);
        state.zero.reset(dst);
        snapshot[dst]=0;
        state.uniform.reset(dst);
    }
    void Put(UINT dst, std::string rhs, bool packed=false)
    {
        DefineVector(dst,packed);
        if (masked) body += "if(active) ";
        body += V(dst)+"="+rhs+";\n";
    }

    bool Descriptor(UINT first, UINT count, Kind expected, UINT& index);
    static int HeapWord(UINT first, UINT component, bool texture);
    bool ScalarLoad(UINT op);
    void PublishLoad(UINT data, UINT width, const std::string& value);
    bool DirectDescriptor(UINT base);
    bool DirectBufferLoad(UINT base, UINT data, UINT addr, UINT width, UINT offset,
                          bool indexed, bool byteOffset);
    bool Buffer(UINT op);
    bool Sample2D(UINT op, UINT arg);
    std::string Lanes(UINT reg);
    bool Swizzle(UINT op);
    bool LocalMemory(UINT op);
    bool DirectImage(UINT op, UINT arg, UINT base);
    static std::string SwizzleMask(UINT mask);
    bool Image(UINT op);
    bool PermutedBinary(UINT op, UINT dst, UINT src);
    bool Vector(UINT op);
    void EndBlock();
    void BeginBlock(size_t start);
    std::string CountMask(UINT src);
    bool CloseLoop(size_t target, UINT kind);
    bool Preheader(size_t target);
    bool OpenLoop(size_t update, size_t target, UINT instruction, bool induction);
    bool Branch(UINT op);
    // GFX10 wave32 predicates occupy one SGPR, including odd SGPRs.
    // Never clobber the independent word next to a saved EXEC mask.
    bool IsPredicate(UINT reg) const
    {
        return reg<=106 && state.s[reg]==Predicate &&
               (waveSize==32 || (!(reg&1) && state.s[reg+1]==Predicate));
    }
    void DefinePredicate(UINT reg)
    {
        state.s[reg]=Predicate;
        if (waveSize==64) state.s[reg+1]=Predicate;
    }
    std::string PredicateSource(UINT src);
    bool ScalarBinary(UINT op);
    bool Instruction(UINT op);
    bool Run(UINT config, UINT wave);
};
} // namespace pc_compat::compute_detail::rdna
