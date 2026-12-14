#pragma once
#include "native_graphics_fixture.h"
#include <cstdint>
#include <cstring>
#include <vector>

namespace pc_compat::test_fixtures {

// A uniform counter must run three iterations or the final triangle shifts.
// A vertex-dependent compare cannot represent the whole guest wave vote.
enum class GraphicsFlowGapCase { VccLoopNz, VccLoopZ, VccLoopNested, VccLoopVarying, VccLoopClobbered,
                                 ParkedMask, MixedMask, LostLane, RecoveredVector, StaleVector,
                                 SharedTailFirst, SharedTailSecond, SharedTailMissing, StaleWord };

inline std::vector<uint8_t> NativeGraphicsFlowGapShader(GraphicsFlowGapCase mode)
{
    using Word = uint32_t;
    // Same V_MOV_B32 form as native_graphics_fixture.h's mov helper.
    constexpr auto mov = [](unsigned dest, unsigned src) { return 0x7e000200u | (dest << 17) | src; };
    // VOP2: opcode in bits 30:25, vdst in 24:17, src1 in 16:9, src0 in 8:0.
    constexpr auto vop2 = [](unsigned opcode, unsigned dst, unsigned src1, unsigned src0) {
        return (opcode << 25) | (dst << 17) | (src1 << 9) | src0;
    };
    // V_CMP (non-X): 62 in bits 31:25, kind in 24:17, src1 in 15:9,
    // src0 in 8:0. Kind 0xc2 is EQ_U32 and 0xc5 is NE_U32 against
    // inline zero (128); the X forms (0xd2/0xd5) would narrow EXEC
    // instead of writing VCC and cannot feed the backward branch.
    constexpr auto vcmp = [](unsigned kind, unsigned src1, unsigned src0) {
        return (62u << 25) | (kind << 17) | (src1 << 9) | src0;
    };
    // S_MOV_B32 sd, src8, as in 0xbe850380 (s5 = 0). Source 255 is a
    // literal word that follows the instruction.
    constexpr auto smov = [](unsigned dst, unsigned src) { return 0xbe800300u | (dst << 16) | src; };
    // S_ADD_I32 sd, s0, s1 with opcode 2 in bits 30:23.
    constexpr auto sadd = [](unsigned dst, unsigned src1, unsigned src0) {
        return 0x80000000u | (2u << 23) | (dst << 16) | (src1 << 8) | src0;
    };
    const bool clobber = mode == GraphicsFlowGapCase::VccLoopClobbered;
    const bool nested = mode == GraphicsFlowGapCase::VccLoopNested || clobber;
    const bool varying = mode == GraphicsFlowGapCase::VccLoopVarying;
    const unsigned compareKind = mode == GraphicsFlowGapCase::VccLoopZ ? 0xc2u : 0xc5u;
    const Word compare = vcmp(compareKind, varying ? 1 : 12, 128);
    std::vector<Word> vs{
        smov(4, 131),              // s4 = 3
        mov(13, 128),              // v13 = 0.0f
        mov(14, 255), 0x40400000u  // v14 = 3.0f
    };
    size_t sccBranch = 0;
    if (nested) {
        vs.push_back(0xbf068080u);    // S_CMP_EQ_U32 0, 0: SCC = 1.
        sccBranch = vs.size();
        vs.push_back(0xbf840000u);    // SCC0 skips the loop only on false.
    }
    const size_t header = vs.size();
    vs.push_back(sadd(4, 193, 4));                    // s4 -= 1 (193 is inline -1).
    vs.push_back(vop2(3, 13, 13, 242));               // v13 += 1.0f (inline src0).
    vs.push_back(mov(12, 4));                         // v12 = s4.
    vs.push_back(compare);                            // VCC = counter condition.
    const size_t latch = vs.size();
    const Word latchHead = mode == GraphicsFlowGapCase::VccLoopZ ? 0xbf860000u : 0xbf870000u;
    vs.push_back(latchHead | (static_cast<Word>(static_cast<int>(header) - static_cast<int>(latch) - 1) & 0xffffu));
    if (nested) {
        const size_t join = vs.size();
        vs[sccBranch] |= static_cast<Word>(static_cast<int>(join) - static_cast<int>(sccBranch) - 1);
        // Each scalar path narrows EXEC. Both EXECZ edges and the
        // first arm's branch share the same parent restore. Executing
        // the wrong sibling would shift every emitted vertex.
        vs.insert(vs.end(), {
            0xbf068080u, 0xbf840005u,
            0xbe94047eu, vcmp(0xd2, 13, 269), 0xbf880006u, mov(15, 129), 0xbf820004u,
            0xbe94047eu, vcmp(0xd2, 13, 269), 0xbf880001u, mov(13, 128), 0xbefe0414u
        });
        // v15 is uniform only inside the outer EXEC. A nested subset
        // writes zero to a scratch VGPR, or to v15 in the rejected case.
        // The parent vote must skip the write which shifts the triangle.
        vs.insert(vs.end(), {
            0xbe94047eu, vcmp(0xd2, 13, 269), 0xbf880009u,
            mov(15, 129), 0xbe96047eu, vcmp(0xd2, 1, 128), 0xbf880001u,
            mov(clobber ? 15 : 16, 128), 0xbefe0416u,
            vcmp(0xc2, 15, 129), 0xbf870001u, mov(13, 128), 0xbefe0414u
        });
    }
    if (mode==GraphicsFlowGapCase::ParkedMask || mode==GraphicsFlowGapCase::MixedMask ||
        mode==GraphicsFlowGapCase::LostLane) {
        // s[18:19] is true when the loop terminates. Park its two
        // halves in v32, overwrite the pair, and recover it before
        // reconvergence. A lost predicate shifts the output triangle.
        const bool mixed=mode==GraphicsFlowGapCase::MixedMask;
        const bool lost=mode==GraphicsFlowGapCase::LostLane;
        vs.insert(vs.end(), {
            0xd4c20012u,128u|(268u<<9),0xbe94047eu,vcmp(0xd2,12,128),0xbf88000fu,
            0xd7610020u,0x00010012u,
            mixed ? 0xd4c20012u : mov(15,128),mixed ? 129u|(268u<<9) : mov(15,129),
            0xd7610020u,0x00010213u,
            smov(18,128),smov(19,128),mov(lost ? 32 : 15,128),
            0xd7600012u,0x00010120u,mov(15,128),0xd7600013u,0x00010320u,0xbf800000u,
            0xbefe0414u,
            0xd501000du,128u|(269u<<9)|(18u<<18)
        });
    }
    if (mode==GraphicsFlowGapCase::RecoveredVector || mode==GraphicsFlowGapCase::StaleVector) {
        // v25 is defined only on the edge that changes v24 from zero.
        // Inverting the VCC test against EXEC swaps the two implications.
        // An independent write to the flag must break the correlation.
        vs.insert(vs.end(), {
            mov(24,128),0xbf068080u,0xbf840002u,mov(24,193),mov(25,269),
            mov(13,128),mov(mode==GraphicsFlowGapCase::StaleVector ? 24 : 23,193),
            vcmp(0xc2,24,193),0x8aea6a7eu,0xbf870001u,mov(13,281)
        });
    }
    if (mode==GraphicsFlowGapCase::SharedTailFirst || mode==GraphicsFlowGapCase::SharedTailSecond ||
        mode==GraphicsFlowGapCase::SharedTailMissing) {
        // Both EXECZ edges skip the shared computation. The active
        // edges must each define v25 before the common tail reads it.
        const bool first=mode==GraphicsFlowGapCase::SharedTailFirst;
        const bool missing=mode==GraphicsFlowGapCase::SharedTailMissing;
        vs.insert(vs.end(), {
            mov(13,128),first ? 0xbf068080u : 0xbf068180u,0xbf840005u,
            0xbe94047eu,vcmp(0xd2,12,128),0xbf880008u,mov(25,first ? 270 : 128),0xbf820004u,
            0xbe94047eu,vcmp(0xd2,12,128),0xbf880003u,mov(missing ? 26 : 25,first ? 128 : 270),
            mov(13,281),0xbf800000u,0xbefe0414u
        });
    }
    if (mode==GraphicsFlowGapCase::ParkedMask || mode==GraphicsFlowGapCase::StaleWord) {
        // A temporary numeric save may survive local SGPR reuse. Once
        // that temporary changes it cannot prove a matching bypass.
        const bool stale=mode==GraphicsFlowGapCase::StaleWord;
        vs.insert(vs.end(), {
            smov(24,255),0x40400000u,0xbe94047eu,vcmp(0xd2,12,128),0xbf880005u,
            smov(25,24),smov(24,128),smov(26,25),smov(stale ? 26 : 25,128),smov(24,26),
            0xbefe0414u,mov(15,24),
            // Keep the preceding parked predicate observable too.
            vop2(4,13,15,256+13),vop2(3,13,14,256+13)
        });
    }
    vs.push_back(vop2(4, 13, 14, 256 + 13));          // v13 -= 3.0f.
    vs.push_back(vop2(3, 8, 13, 256 + 8));            // position.x += v13.
    return NativeGraphicsShader(true, false, false, 0, NativeLinkCase::Single, 0, vs);
}

} // namespace pc_compat::test_fixtures
