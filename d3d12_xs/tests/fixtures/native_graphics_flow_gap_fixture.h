#pragma once
#include "native_graphics_fixture.h"
#include <cstdint>
#include <cstring>
#include <vector>

namespace pc_compat::test_fixtures {

// A uniform counter must run three iterations or the final triangle shifts.
// A vertex-dependent compare cannot represent the whole guest wave vote.
enum class GraphicsFlowGapCase { VccLoopNz, VccLoopZ, VccLoopNested, VccLoopVarying, VccLoopClobbered };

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
    vs.push_back(vop2(4, 13, 14, 256 + 13));          // v13 -= 3.0f.
    vs.push_back(vop2(3, 8, 13, 256 + 8));            // position.x += v13.
    return NativeGraphicsShader(true, false, false, 0, NativeLinkCase::Single, 0, vs);
}

} // namespace pc_compat::test_fixtures
