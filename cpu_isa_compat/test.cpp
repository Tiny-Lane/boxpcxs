#include "cpu_isa_compat.h"

#include <immintrin.h>
#include <intrin.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

using namespace pc_compat::cpu_isa;

int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (err=%lu)\n",                   \
                         __FILE__, __LINE__, (msg), GetLastError());               \
            ++g_failures;                                                          \
            return false;                                                          \
        }                                                                          \
    } while (false)

constexpr uint64_t MakeBitMask64(unsigned width) noexcept {
    return (width >= 64u) ? UINT64_MAX : ((1ULL << width) - 1ULL);
}

uint64_t ReferenceInsertq(uint64_t dstLow, uint64_t srcLow, uint8_t imm0, uint8_t imm1) noexcept {
    unsigned len = imm0 & 0x3Fu;
    if (len == 0u) {
        len = 64u;
    }
    const unsigned idx = imm1 & 0x3Fu;
    const uint64_t mask = MakeBitMask64(len);
    return (dstLow & ~(mask << idx)) | ((srcLow & mask) << idx);
}

uint64_t ReferenceExtrq(uint64_t dstLow, uint8_t imm0, uint8_t imm1) noexcept {
    unsigned len = imm0 & 0x3Fu;
    if (len == 0u) {
        len = 64u;
    }
    const unsigned idx = imm1 & 0x3Fu;
    const uint64_t mask = MakeBitMask64(len);
    return (dstLow >> idx) & mask;
}

struct ExecPage {
    uint8_t* base = nullptr;
    size_t size = 0u;

    explicit ExecPage(size_t bytes = 65536u) noexcept : size(bytes) {
        base = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (base) {
            std::memset(base, 0xCC, size);
        }
    }

    ~ExecPage() noexcept {
        if (base) {
            VirtualFree(base, 0, MEM_RELEASE);
        }
    }

    bool MakeExecutable() noexcept {
        if (!base) {
            return false;
        }
        DWORD oldProt = 0u;
        if (!VirtualProtect(base, size, PAGE_EXECUTE_READ, &oldProt)) {
            return false;
        }
        FlushInstructionCache(GetCurrentProcess(), base, size);
        return true;
    }
};

// Emits a Win64-ABI callable wrapper:
//   void fn(uint64_t* ioBlock)
// Layout of ioBlock (32-byte aligned):
//   [0..3]   : initial/result YMM dst (4 x uint64_t)
//   [4..7]   : initial/result YMM src (4 x uint64_t)
//   [8]      : input RFLAGS low bits (CF/PF/AF/ZF/SF/OF mask 0x8D5)
//   [9]      : output RFLAGS low bits after instruction
//   [10]     : scratch GPR check before/after (RAX)
//   [11]     : scratch GPR check before/after (RCX)
// Returns the byte offset of the next 16-byte-aligned slot inside dstCode.
size_t EmitSse4aHarness(
    uint8_t* dstCode,
    size_t baseOffset,
    size_t targetAlign16Offset,
    bool useAvx,
    uint8_t dstReg,
    uint8_t srcReg,
    const uint8_t* insnBytes,
    size_t insnLen,
    size_t& outInsnOffset) noexcept {
    size_t p = baseOffset;
    auto emit = [&](uint8_t b) { dstCode[p++] = b; };
    auto emitDisp8 = [&](uint8_t b) { dstCode[p++] = b; };

    emit(0x53u); // push rbx
    emit(0x48u); emit(0x83u); emit(0xECu); emit(0x48u); // sub rsp, 0x48
    emit(0x48u); emit(0x89u); emit(0xCBu); // mov rbx, rcx (ioBlock)

    auto emitSaveReg = [&](uint8_t reg, uint8_t rspOff) {
        if (useAvx) {
            if (reg < 8u) {
                emit(0xC5u); emit(0xFEu); emit(0x7Fu);
                emit(static_cast<uint8_t>(0x44u | (reg << 3u)));
                emit(0x24u); emitDisp8(rspOff);
            } else {
                emit(0xC4u); emit(0x61u); emit(0x7Eu); emit(0x7Fu);
                emit(static_cast<uint8_t>(0x44u | ((reg & 7u) << 3u)));
                emit(0x24u); emitDisp8(rspOff);
            }
        } else {
            emit(0xF3u);
            if (reg >= 8u) {
                emit(0x44u);
            }
            emit(0x0Fu); emit(0x7Fu);
            emit(static_cast<uint8_t>(0x44u | ((reg & 7u) << 3u)));
            emit(0x24u); emitDisp8(rspOff);
        }
    };

    auto emitLoadRegFromRsp = [&](uint8_t reg, uint8_t rspOff) {
        if (useAvx) {
            if (reg < 8u) {
                emit(0xC5u); emit(0xFEu); emit(0x6Fu);
                emit(static_cast<uint8_t>(0x44u | (reg << 3u)));
                emit(0x24u); emitDisp8(rspOff);
            } else {
                emit(0xC4u); emit(0x61u); emit(0x7Eu); emit(0x6Fu);
                emit(static_cast<uint8_t>(0x44u | ((reg & 7u) << 3u)));
                emit(0x24u); emitDisp8(rspOff);
            }
        } else {
            emit(0xF3u);
            if (reg >= 8u) {
                emit(0x44u);
            }
            emit(0x0Fu); emit(0x6Fu);
            emit(static_cast<uint8_t>(0x44u | ((reg & 7u) << 3u)));
            emit(0x24u); emitDisp8(rspOff);
        }
    };

    auto emitLoadRegFromRbx = [&](uint8_t reg, uint8_t rbxOff) {
        if (useAvx) {
            if (reg < 8u) {
                emit(0xC5u); emit(0xFEu); emit(0x6Fu);
                emit(static_cast<uint8_t>(0x43u | (reg << 3u)));
                emitDisp8(rbxOff);
            } else {
                emit(0xC4u); emit(0x61u); emit(0x7Eu); emit(0x6Fu);
                emit(static_cast<uint8_t>(0x43u | ((reg & 7u) << 3u)));
                emitDisp8(rbxOff);
            }
        } else {
            emit(0xF3u);
            if (reg >= 8u) {
                emit(0x44u);
            }
            emit(0x0Fu); emit(0x6Fu);
            emit(static_cast<uint8_t>(0x43u | ((reg & 7u) << 3u)));
            emitDisp8(rbxOff);
        }
    };

    auto emitStoreRegToRbx = [&](uint8_t reg, uint8_t rbxOff) {
        if (useAvx) {
            if (reg < 8u) {
                emit(0xC5u); emit(0xFEu); emit(0x7Fu);
                emit(static_cast<uint8_t>(0x43u | (reg << 3u)));
                emitDisp8(rbxOff);
            } else {
                emit(0xC4u); emit(0x61u); emit(0x7Eu); emit(0x7Fu);
                emit(static_cast<uint8_t>(0x43u | ((reg & 7u) << 3u)));
                emitDisp8(rbxOff);
            }
        } else {
            emit(0xF3u);
            if (reg >= 8u) {
                emit(0x44u);
            }
            emit(0x0Fu); emit(0x7Fu);
            emit(static_cast<uint8_t>(0x43u | ((reg & 7u) << 3u)));
            emitDisp8(rbxOff);
        }
    };

    emitSaveReg(dstReg, 0x00u);
    if (srcReg != dstReg) {
        emitSaveReg(srcReg, 0x20u);
    }

    if (srcReg != dstReg) {
        emitLoadRegFromRbx(srcReg, 0x20u);
    }
    emitLoadRegFromRbx(dstReg, 0x00u);

    emit(0x48u); emit(0x8Bu); emit(0x43u); emit(0x40u); // mov rax, [rbx+0x40]
    emit(0x50u);                                        // push rax
    emit(0x9Du);                                        // popfq
    emit(0x48u); emit(0x8Bu); emit(0x43u); emit(0x50u); // mov rax, [rbx+0x50]
    emit(0x48u); emit(0x8Bu); emit(0x4Bu); emit(0x58u); // mov rcx, [rbx+0x58]

    while ((p & 15u) != (targetAlign16Offset & 15u)) {
        emit(0x90u);
    }
    outInsnOffset = p;
    std::memcpy(dstCode + p, insnBytes, insnLen);
    p += insnLen;

    emit(0x48u); emit(0x89u); emit(0x43u); emit(0x50u); // mov [rbx+0x50], rax
    emit(0x48u); emit(0x89u); emit(0x4Bu); emit(0x58u); // mov [rbx+0x58], rcx
    emit(0x9Cu);                                        // pushfq
    emit(0x58u);                                        // pop rax
    emit(0x48u); emit(0x89u); emit(0x43u); emit(0x48u); // mov [rbx+0x48], rax

    emitStoreRegToRbx(dstReg, 0x00u);
    if (srcReg != dstReg) {
        emitStoreRegToRbx(srcReg, 0x20u);
    }

    if (srcReg != dstReg) {
        emitLoadRegFromRsp(srcReg, 0x20u);
    }
    emitLoadRegFromRsp(dstReg, 0x00u);
    if (useAvx) {
        emit(0xC5u); emit(0xF8u); emit(0x77u); // vzeroupper
    }
    emit(0x48u); emit(0x83u); emit(0xC4u); emit(0x48u); // add rsp, 0x48
    emit(0x5Bu);                                        // pop rbx
    emit(0xC3u);                                        // ret
    return (p + 15u) & ~static_cast<size_t>(15u);
}

size_t EncodeInsertqImm(uint8_t (&out)[7], uint8_t dstIdx, uint8_t srcIdx, uint8_t imm0, uint8_t imm1) noexcept {
    size_t n = 0u;
    out[n++] = 0xF2u;
    const uint8_t rex = static_cast<uint8_t>((dstIdx >= 8u ? 0x04u : 0u) | (srcIdx >= 8u ? 0x01u : 0u));
    if (rex != 0u) {
        out[n++] = static_cast<uint8_t>(0x40u | rex);
    }
    out[n++] = 0x0Fu;
    out[n++] = 0x78u;
    out[n++] = static_cast<uint8_t>(0xC0u | ((dstIdx & 7u) << 3u) | (srcIdx & 7u));
    out[n++] = imm0;
    out[n++] = imm1;
    return n;
}

size_t EncodeExtrqImm(uint8_t (&out)[7], uint8_t dstIdx, uint8_t imm0, uint8_t imm1) noexcept {
    size_t n = 0u;
    out[n++] = 0x66u;
    if (dstIdx >= 8u) {
        out[n++] = 0x41u;
    }
    out[n++] = 0x0Fu;
    out[n++] = 0x78u;
    out[n++] = static_cast<uint8_t>(0xC0u | (dstIdx & 7u));
    out[n++] = imm0;
    out[n++] = imm1;
    return n;
}

bool TestSha256AndCpuDetection() {
    const uint8_t abc[3] = {'a', 'b', 'c'};
    constexpr std::array<uint8_t, 32> kAbcSha256 = {
        0xBAu, 0x78u, 0x16u, 0xBFu, 0x8Fu, 0x01u, 0xCFu, 0xEAu,
        0x41u, 0x41u, 0x40u, 0xDEu, 0x5Du, 0xAEu, 0x22u, 0x23u,
        0xB0u, 0x03u, 0x61u, 0xA3u, 0x96u, 0x17u, 0x7Au, 0x9Cu,
        0xB4u, 0x10u, 0xFFu, 0x61u, 0xF2u, 0x00u, 0x15u, 0xADu,
    };
    CHECK(Sha256(abc, sizeof(abc)) == kAbcSha256, "SHA-256('abc') mismatch");

    const CpuFeatures cpu = DetectCpuFeatures();
    if (cpu.bestIsa == IsaKind::Avx2) {
        CHECK(cpu.hasAvx && cpu.osYmmEnabled && cpu.hasAvx2, "AVX2 CPU feature consistency failed");
    } else if (cpu.bestIsa == IsaKind::Avx) {
        CHECK(cpu.hasAvx && cpu.osYmmEnabled && !cpu.hasAvx2, "AVX CPU feature consistency failed");
    }
    std::printf(
        "PASS cpu detection & SHA-256 (isa=%s clzero=%d mwaitx=%d sse4a=%d clwb=%d rdpru=%d rdpid=%d)\n",
        IsaHotPatchLabel(cpu.bestIsa),
        cpu.hasClzero ? 1 : 0,
        cpu.hasMwaitx ? 1 : 0,
        cpu.hasSse4a ? 1 : 0,
        cpu.hasClwb ? 1 : 0,
        cpu.hasRdpru ? 1 : 0,
        cpu.hasRdpid ? 1 : 0);
    return true;
}

bool TestSse4aFastPathsAndDynamicPatching() {
    const CpuFeatures cpu = DetectCpuFeatures();
    if (cpu.hasSse4a) {
        std::puts("SKIP live SSE4a VEH/dynamic-patch test (CPU supports native SSE4a)");
        return true;
    }
    const bool useAvx = cpu.hasAvx && cpu.osYmmEnabled;

    struct InsertqCase {
        const char* name;
        uint8_t dst;
        uint8_t src;
        uint8_t imm0;
        uint8_t imm1;
        size_t align16;
        bool expectDynPatch;
    };
    // Covers 8-bit, 16-bit, 24-bit, 32-bit, and 64-bit INSERTQ patterns plus
    // self-noop, high registers, unaligned bitfield, idx+len>64 clip, and 16B straddler.
    const InsertqCase insertCases[] = {
        {"8bit_hi_reg",      9u,  7u,  8u,  0u,  0u, true},
        {"8bit_self_hi_idx", 1u,  1u,  8u, 24u,  2u, true},
        {"16bit_hi_regs",   14u, 13u, 16u, 16u,  0u, true},
        {"16bit_idx48",      4u,  5u, 16u, 48u,  4u, true},
        {"16bit_self_idx16", 4u,  4u, 16u, 16u,  0u, true},
        {"32bit_idx32",     10u,  2u, 32u, 32u,  0u, true},
        {"32bit_self_idx32", 9u,  9u, 32u, 32u,  0u, true},
        {"64bit_movsd",     11u, 12u,  0u,  0u,  0u, true},
        {"self_noop",        3u,  3u, 16u,  0u,  0u, true},
        {"24bit_idx0",       8u,  7u, 24u,  0u,  0u, true},
        {"unaligned_40_13",  6u, 15u, 40u, 13u,  0u, true},
        {"clip_20_52",       5u,  9u, 20u, 52u,  0u, true},
        {"straddle_16b",     2u,  3u, 16u, 16u, 13u, false},
    };

    struct ExtrqCase {
        const char* name;
        uint8_t dst;
        uint8_t imm0;
        uint8_t imm1;
        size_t align16;
        bool expectDynPatch;
    };
    const ExtrqCase extrCases[] = {
        {"extrq_16_16_hi", 12u, 16u, 16u,  0u, true},
        {"extrq_32_32",     3u, 32u, 32u,  0u, true},
        {"extrq_40_12_hi",  9u, 40u, 12u,  0u, true},
        {"extrq_64_0_nop",  5u,  0u,  0u,  0u, true},
        {"extrq_straddle",  4u, 12u,  7u, 13u, false},
    };

    ExecPage page(65536u);
    CHECK(page.base != nullptr, "ExecPage allocation failed");

    std::vector<size_t> insertEntryOffsets;
    std::vector<size_t> extrEntryOffsets;
    size_t cursor = 0u;

    for (const auto& c : insertCases) {
        uint8_t insn[7]{};
        const size_t insnLen = EncodeInsertqImm(insn, c.dst, c.src, c.imm0, c.imm1);
        insertEntryOffsets.push_back(cursor);
        size_t insnOff = 0u;
        cursor = EmitSse4aHarness(page.base, cursor, c.align16, useAvx, c.dst, c.src, insn, insnLen, insnOff);
    }
    for (const auto& c : extrCases) {
        uint8_t insn[7]{};
        const size_t insnLen = EncodeExtrqImm(insn, c.dst, c.imm0, c.imm1);
        extrEntryOffsets.push_back(cursor);
        size_t insnOff = 0u;
        cursor = EmitSse4aHarness(page.base, cursor, c.align16, useAvx, c.dst, c.dst, insn, insnLen, insnOff);
    }
    CHECK(page.MakeExecutable(), "MakeExecutable failed");

    Initialize();

    using HarnessFn = void (*)(uint64_t* ioBlock);
    alignas(32) uint64_t io[12]{};

    for (size_t i = 0u; i < std::size(insertCases); ++i) {
        const auto& c = insertCases[i];
        auto fn = std::bit_cast<HarnessFn>(page.base + insertEntryOffsets[i]);
        const uint64_t initDst[4] = {
            0xFEDCBA9876543210ULL ^ (i * 0x0101010101010101ULL),
            0x1122334455667788ULL,
            0x99AABBCCDDEEFF00ULL,
            0x0F1E2D3C4B5A6978ULL,
        };
        const uint64_t initSrc[4] = {
            0xA55A1234DEADBEEFULL ^ (i * 0x1020304050607080ULL),
            0xCAFEBABE01234567ULL,
            0x89ABCDEF76543210ULL,
            0x55AA33CC77EE1199ULL,
        };
        const uint64_t expectedLow = ReferenceInsertq(
            initDst[0], (c.dst == c.src) ? initDst[0] : initSrc[0], c.imm0, c.imm1);
        const uint64_t testFlags = 0x00000247ULL; // CF=1, PF=1, ZF=1, IF=1
        constexpr uint64_t kArithFlagsMask = 0x8D5ULL;
        const uint64_t canaryRax = 0x123456789ABCDEF0ULL;
        const uint64_t canaryRcx = 0x0FEDCBA987654321ULL;

        const RuntimeStatus before = GetRuntimeStatus();
        for (int iter = 0; iter < 5; ++iter) {
            std::memcpy(&io[0], initDst, sizeof(initDst));
            std::memcpy(&io[4], initSrc, sizeof(initSrc));
            io[8] = testFlags;
            io[9] = 0ULL;
            io[10] = canaryRax;
            io[11] = canaryRcx;

            fn(io);

            CHECK(io[0] == expectedLow, c.name);
            CHECK(io[1] == initDst[1], "INSERTQ corrupted XMM[127:64]");
            if (useAvx) {
                CHECK(io[2] == initDst[2] && io[3] == initDst[3], "INSERTQ corrupted YMM[255:128]");
            }
            if (c.dst != c.src) {
                CHECK(io[4] == initSrc[0] && io[5] == initSrc[1], "INSERTQ corrupted src XMM");
            }
            CHECK((io[9] & kArithFlagsMask) == (testFlags & kArithFlagsMask), "INSERTQ corrupted RFLAGS");
            CHECK(io[10] == canaryRax && io[11] == canaryRcx, "INSERTQ corrupted RAX/RCX");
        }
        const RuntimeStatus after = GetRuntimeStatus();
        if (c.expectDynPatch) {
            CHECK(after.sse4aDynamicPatchCount == before.sse4aDynamicPatchCount + 1ULL,
                  "Expected INSERTQ_IMM dynamic patch on first fault");
            CHECK(after.sse4aVehHitCount == before.sse4aVehHitCount + 1ULL,
                  "Expected zero subsequent VEH hits after INSERTQ_IMM dynamic patch");
        } else {
            CHECK(after.sse4aDynamicPatchCount == before.sse4aDynamicPatchCount,
                  "16B-straddling INSERTQ_IMM must not be dynamically patched");
            CHECK(after.sse4aVehHitCount == before.sse4aVehHitCount + 5ULL,
                  "Expected VEH emulation on every call for straddling INSERTQ_IMM");
        }
    }

    for (size_t i = 0u; i < std::size(extrCases); ++i) {
        const auto& c = extrCases[i];
        auto fn = std::bit_cast<HarnessFn>(page.base + extrEntryOffsets[i]);
        const uint64_t initDst[4] = {
            0x0123456789ABCDEFULL ^ (i * 0x1111111111111111ULL),
            0xBEEFFACE12345678ULL,
            0xAABBCCDDEEFF0011ULL,
            0x2233445566778899ULL,
        };
        const uint64_t expectedLow = ReferenceExtrq(initDst[0], c.imm0, c.imm1);
        const uint64_t testFlags = 0x00000285ULL; // CF=1, PF=1, SF=1, IF=1
        constexpr uint64_t kArithFlagsMask = 0x8D5ULL;
        const uint64_t canaryRax = 0xDEADBEEFCAFEBABEULL;
        const uint64_t canaryRcx = 0x0123456789ABCDEFULL;

        const RuntimeStatus before = GetRuntimeStatus();
        for (int iter = 0; iter < 5; ++iter) {
            std::memcpy(&io[0], initDst, sizeof(initDst));
            io[8] = testFlags;
            io[9] = 0ULL;
            io[10] = canaryRax;
            io[11] = canaryRcx;

            fn(io);

            CHECK(io[0] == expectedLow, c.name);
            CHECK(io[1] == initDst[1], "EXTRQ corrupted XMM[127:64]");
            if (useAvx) {
                CHECK(io[2] == initDst[2] && io[3] == initDst[3], "EXTRQ corrupted YMM[255:128]");
            }
            CHECK((io[9] & kArithFlagsMask) == (testFlags & kArithFlagsMask), "EXTRQ corrupted RFLAGS");
            CHECK(io[10] == canaryRax && io[11] == canaryRcx, "EXTRQ corrupted RAX/RCX");
        }
        const RuntimeStatus after = GetRuntimeStatus();
        if (c.expectDynPatch) {
            CHECK(after.sse4aDynamicPatchCount == before.sse4aDynamicPatchCount + 1ULL,
                  "Expected EXTRQ_IMM dynamic patch on first fault");
            CHECK(after.sse4aVehHitCount == before.sse4aVehHitCount + 1ULL,
                  "Expected zero subsequent VEH hits after EXTRQ_IMM dynamic patch");
        } else {
            CHECK(after.sse4aDynamicPatchCount == before.sse4aDynamicPatchCount,
                  "16B-straddling EXTRQ_IMM must not be dynamically patched");
            CHECK(after.sse4aVehHitCount == before.sse4aVehHitCount + 5ULL,
                  "Expected VEH emulation on every call for straddling EXTRQ_IMM");
        }
    }

    Shutdown();
    std::puts("PASS SSE4a INSERTQ/EXTRQ fast paths, dynamic hot-patching, YMM/RFLAGS/GPR preservation");
    return true;
}

bool TestSse4aRegAndStreamingStores() {
    const CpuFeatures cpu = DetectCpuFeatures();
    if (cpu.hasSse4a) {
        return true;
    }

    // Test INSERTQ_REG (F2 0F 79 C1: xmm0, xmm1), EXTRQ_REG (66 0F 79 C1: xmm0, xmm1),
    // MOVNTSS (F3 0F 2B 02: [rdx], xmm0), MOVNTSD (F2 0F 2B 02: [rdx], xmm0).
    ExecPage page(4096u);
    CHECK(page.base != nullptr, "ExecPage allocation failed");

    // fn(uint64_t* inoutRegs, void* memDst):
    //   movdqu xmm0, [rcx]
    //   movdqu xmm1, [rcx+16]
    //   <target insn>
    //   movdqu [rcx], xmm0
    //   ret
    auto emitRegTest = [&](size_t off, const uint8_t* insn, size_t insnLen) {
        size_t p = off;
        static constexpr uint8_t kLoad[] = {
            0xF3u, 0x0Fu, 0x6Fu, 0x01u,             // movdqu xmm0, [rcx]
            0xF3u, 0x0Fu, 0x6Fu, 0x49u, 0x10u,      // movdqu xmm1, [rcx+16]
        };
        static constexpr uint8_t kStore[] = {
            0xF3u, 0x0Fu, 0x7Fu, 0x01u,             // movdqu [rcx], xmm0
            0xC3u,                                  // ret
        };
        std::memcpy(page.base + p, kLoad, sizeof(kLoad));
        p += sizeof(kLoad);
        std::memcpy(page.base + p, insn, insnLen);
        p += insnLen;
        std::memcpy(page.base + p, kStore, sizeof(kStore));
    };

    static constexpr uint8_t kInsertqReg[4] = {0xF2u, 0x0Fu, 0x79u, 0xC1u};
    static constexpr uint8_t kExtrqReg[4]   = {0x66u, 0x0Fu, 0x79u, 0xC1u};
    static constexpr uint8_t kMovntss[4]    = {0xF3u, 0x0Fu, 0x2Bu, 0x02u};
    static constexpr uint8_t kMovntsd[4]    = {0xF2u, 0x0Fu, 0x2Bu, 0x02u};
    emitRegTest(0x00u, kInsertqReg, sizeof(kInsertqReg));
    emitRegTest(0x40u, kExtrqReg, sizeof(kExtrqReg));
    emitRegTest(0x80u, kMovntss, sizeof(kMovntss));
    emitRegTest(0xC0u, kMovntsd, sizeof(kMovntsd));
    CHECK(page.MakeExecutable(), "MakeExecutable failed for SSE4a reg/store test");

    Initialize();
    using RegTestFn = void (*)(uint64_t* regs, void* dst);

    alignas(16) uint64_t regs[4]{};
    regs[0] = 0x1122334455667788ULL;
    regs[1] = 0xAABBCCDDEEFF0011ULL;
    regs[2] = 0x000000000000BEEFULL; // srcLow
    regs[3] = (16ULL << 8u) | 16ULL; // idx=16, len=16
    std::bit_cast<RegTestFn>(page.base + 0x00u)(regs, nullptr);
    CHECK(regs[0] == 0x11223344BEEF7788ULL && regs[1] == 0xAABBCCDDEEFF0011ULL,
          "INSERTQ_REG VEH emulation mismatch");

    regs[0] = 0x11223344BEEF7788ULL;
    regs[1] = 0xCAFEBABE12345678ULL;
    regs[2] = (16ULL << 8u) | 16ULL; // idx=16, len=16
    std::bit_cast<RegTestFn>(page.base + 0x40u)(regs, nullptr);
    CHECK(regs[0] == 0x000000000000BEEFULL && regs[1] == 0xCAFEBABE12345678ULL,
          "EXTRQ_REG VEH emulation mismatch");

    uint8_t outBuf[24]{};
    std::memset(outBuf, 0xCC, sizeof(outBuf));
    regs[0] = 0x0123456789ABCDEFULL;
    std::bit_cast<RegTestFn>(page.base + 0x80u)(regs, outBuf + 3u); // unaligned 4B store
    uint32_t got32 = 0u;
    std::memcpy(&got32, outBuf + 3u, 4u);
    CHECK(got32 == 0x89ABCDEFu && outBuf[2] == 0xCCu && outBuf[7] == 0xCCu,
          "MOVNTSS VEH emulation mismatch");

    std::memset(outBuf, 0xCC, sizeof(outBuf));
    std::bit_cast<RegTestFn>(page.base + 0xC0u)(regs, outBuf + 5u); // unaligned 8B store
    uint64_t got64 = 0ULL;
    std::memcpy(&got64, outBuf + 5u, 8u);
    CHECK(got64 == 0x0123456789ABCDEFULL && outBuf[4] == 0xCCu && outBuf[13] == 0xCCu,
          "MOVNTSD VEH emulation mismatch");

    Shutdown();
    std::puts("PASS SSE4a INSERTQ_REG, EXTRQ_REG, MOVNTSS, and MOVNTSD VEH emulation");
    return true;
}

bool TestClzeroDynamicLoopAndConcurrency() {
    const CpuFeatures cpu = DetectCpuFeatures();
    if (cpu.hasClzero) {
        std::puts("SKIP live CLZERO VEH/dynamic-patch test (CPU supports native CLZERO)");
        return true;
    }

    constexpr size_t kSiteCount = 16u;
    constexpr size_t kThreads = 8u;
    constexpr size_t kLinesPerThread = 16u;
    constexpr size_t kStride = 64u;

    ExecPage page(65536u);
    CHECK(page.base != nullptr, "ExecPage allocation failed");

    std::array<size_t, kSiteCount> siteEntries{};
    for (size_t s = 0u; s < kSiteCount; ++s) {
        const size_t base = s * 64u;
        siteEntries[s] = base;
        uint8_t* p = page.base + base;
        p[0] = 0x48u; p[1] = 0x89u; p[2] = 0xC8u; // mov rax, rcx
        std::memset(p + 3u, 0x90u, 13u);          // pad to +16 (align16 == 0)
        static constexpr uint8_t kLoop[] = {
            0x0Fu, 0x01u, 0xFCu,             // clzero
            0x48u, 0x83u, 0xC0u, 0x40u,      // add rax, 0x40
            0x48u, 0x39u, 0xD0u,             // cmp rax, rdx
            0x72u, 0xF4u,                    // jb -12
            0xC3u,                           // ret
        };
        std::memcpy(p + 16u, kLoop, sizeof(kLoop));
    }

    const size_t unpatchableEntry = kSiteCount * 64u;
    {
        uint8_t* p = page.base + unpatchableEntry;
        p[0] = 0x48u; p[1] = 0x89u; p[2] = 0xC8u; // mov rax, rcx
        p[3] = 0x0Fu; p[4] = 0x01u; p[5] = 0xFCu; // clzero
        p[6] = 0xC3u;                             // ret
    }
    CHECK(page.MakeExecutable(), "MakeExecutable failed for CLZERO test");

    Initialize();
    using ClzeroLoopFn = void (*)(void* begin, void* end);
    using ClzeroOneFn = void (*)(void* line);

    // Hold a test thread at the start of the displaced ADD. Windows may
    // suspend a title thread there during a concurrent hot patch. Keep the
    // real context and restore it before the test thread is allowed to run.
    std::atomic<bool> workerDone{false};
    std::thread ripConflictWorker([&] {
        while (!workerDone.load(std::memory_order_acquire)) {
            _mm_pause();
        }
    });
    const HANDLE conflictThread = ripConflictWorker.native_handle();
    const bool suspended = SuspendThread(conflictThread) != static_cast<DWORD>(-1);
    CONTEXT originalContext{};
    originalContext.ContextFlags = CONTEXT_CONTROL;
    bool forcedConflict = false;
    bool retriedCleanly = false;
    if (suspended && GetThreadContext(conflictThread, &originalContext)) {
        const auto firstSite = page.base + siteEntries[0] + 16u;
        CONTEXT conflictContext = originalContext;
        conflictContext.Rip = reinterpret_cast<DWORD64>(firstSite + 3u);
        forcedConflict = SetThreadContext(conflictThread, &conflictContext) != FALSE;
        if (forcedConflict) {
            const RuntimeStatus beforeConflict = GetRuntimeStatus();
            const auto loopFn = std::bit_cast<ClzeroLoopFn>(page.base + siteEntries[0]);
            alignas(64) std::array<uint8_t, kStride * 2u> data{};
            data.fill(0x5Au);
            loopFn(data.data(), data.data() + data.size());
            const RuntimeStatus duringConflict = GetRuntimeStatus();
            MEMORY_BASIC_INFORMATION codeRegion{};
            retriedCleanly = firstSite[0] == 0x0Fu && data == decltype(data){} &&
                duringConflict.clzeroDynamicPatchCount == beforeConflict.clzeroDynamicPatchCount &&
                duringConflict.vehHitCount == beforeConflict.vehHitCount + 2u &&
                VirtualQuery(firstSite, &codeRegion, sizeof(codeRegion)) == sizeof(codeRegion) &&
                codeRegion.Protect == PAGE_EXECUTE_READ;
            if (!SetThreadContext(conflictThread, &originalContext)) {
                std::fputs("FAIL: Could not restore the controlled RIP conflict test thread\n", stderr);
                std::abort();
            }
        }
    }
    workerDone.store(true, std::memory_order_release);
    if (suspended) {
        ResumeThread(conflictThread);
    }
    ripConflictWorker.join();
    CHECK(forcedConflict && retriedCleanly,
        "Conflicting CLZERO must execute the displaced ADD without committing a patch");

    for (size_t s = 0u; s < kSiteCount; ++s) {
        auto loopFn = std::bit_cast<ClzeroLoopFn>(page.base + siteEntries[s]);
        std::atomic<uint32_t> ready{0u};
        std::atomic<bool> go{false};
        std::atomic<bool> anyError{false};
        std::vector<std::thread> workers;
        workers.reserve(kThreads);

        for (size_t t = 0u; t < kThreads; ++t) {
            workers.emplace_back([&]() {
                alignas(64) uint8_t buf[(kLinesPerThread + 2u) * kStride]{};
                std::memset(buf, 0xA5, sizeof(buf));
                ready.fetch_add(1u, std::memory_order_release);
                while (!go.load(std::memory_order_acquire)) {
                    _mm_pause();
                }
                for (int round = 0; round < 4; ++round) {
                    std::memset(buf, 0xA5, sizeof(buf));
                    loopFn(buf + kStride, buf + (kLinesPerThread + 1u) * kStride);
                    for (size_t i = 0u; i < kStride; ++i) {
                        if (buf[i] != 0xA5u || buf[(kLinesPerThread + 1u) * kStride + i] != 0xA5u) {
                            anyError.store(true, std::memory_order_relaxed);
                        }
                    }
                    for (size_t i = kStride; i < (kLinesPerThread + 1u) * kStride; ++i) {
                        if (buf[i] != 0u) {
                            anyError.store(true, std::memory_order_relaxed);
                        }
                    }
                }
            });
        }
        while (ready.load(std::memory_order_acquire) < kThreads) {
            _mm_pause();
        }
        go.store(true, std::memory_order_release);
        for (auto& w : workers) {
            w.join();
        }
        CHECK(!anyError.load(std::memory_order_acquire), "Concurrent CLZERO loop corrupted memory or guard bytes");
    }

    const RuntimeStatus afterLoops = GetRuntimeStatus();
    CHECK(afterLoops.clzeroDynamicPatchCount == kSiteCount,
          "Expected exactly 1 dynamic patch per concurrent CLZERO loop site");
    auto patchedFn = std::bit_cast<ClzeroLoopFn>(page.base + siteEntries[0]);
    alignas(64) std::array<uint8_t, kStride> patchedData{};
    patchedData.fill(0xA5u);
    patchedFn(patchedData.data(), patchedData.data() + patchedData.size());
    CHECK(patchedData == decltype(patchedData){} &&
        GetRuntimeStatus().vehHitCount == afterLoops.vehHitCount,
        "CLZERO at the formerly conflicting site must reach a VEH-free steady state");

    auto oneFn = std::bit_cast<ClzeroOneFn>(page.base + unpatchableEntry);
    alignas(64) uint8_t singleBuf[192]{};
    const uint64_t vqBefore = afterLoops.virtualQueryCount;
    for (int i = 0; i < 16; ++i) {
        std::memset(singleBuf, 0x5Au, sizeof(singleBuf));
        oneFn(singleBuf + 64u + 19u);
        for (size_t b = 0u; b < 64u; ++b) {
            CHECK(singleBuf[b] == 0x5Au && singleBuf[64u + b] == 0u && singleBuf[128u + b] == 0x5Au,
                  "Unpatchable CLZERO fallback failed to zero exact 64B line");
        }
    }
    const RuntimeStatus afterFallback = GetRuntimeStatus();
    CHECK(afterFallback.virtualQueryCount <= vqBefore + 2ULL,
          "Unpatchable CLZERO fallback incurred unexpected VirtualQuery churn");

    Shutdown();
    std::puts("PASS CLZERO RIP conflict retry, 8-thread concurrent race stress, and unpatchable fallback");
    return true;
}

bool TestMwaitxAndRdpruDynamicPatching() {
    const CpuFeatures cpu = DetectCpuFeatures();
    ExecPage page(4096u);
    CHECK(page.base != nullptr, "ExecPage allocation failed");

    static constexpr uint8_t kWaitSeq[] = {
        0x31u, 0xC9u,                   // xor ecx, ecx
        0x31u, 0xD2u,                   // xor edx, edx
        0x0Fu, 0x01u, 0xFAu,            // monitorx
        0x31u, 0xC0u,                   // xor eax, eax
        0x0Fu, 0x01u, 0xFBu,            // mwaitx
        0xC3u,                          // ret
        0x0Fu, 0x01u, 0xFAu,            // another descriptor site never reached by the VEH
    };
    std::memcpy(page.base, kWaitSeq, sizeof(kWaitSeq));

    static constexpr uint8_t kRdpruSeq[] = {
        0x0Fu, 0x01u, 0xFDu,            // rdpru
        0x48u, 0xC1u, 0xE2u, 0x20u,     // shl rdx, 32
        0x48u, 0x09u, 0xD0u,            // or rax, rdx
        0xC3u,                          // ret
    };
    std::memcpy(page.base + 32u, kRdpruSeq, sizeof(kRdpruSeq));
    std::memcpy(page.base + 64u, kRdpruSeq, sizeof(kRdpruSeq));

    CHECK(page.MakeExecutable(), "MakeExecutable failed for MWAITX/RDPRU test");
    Initialize();

    if (!cpu.hasMwaitx) {
        using WaitFn = void (*)();
        auto waitFn = std::bit_cast<WaitFn>(page.base);
        const RuntimeStatus before = GetRuntimeStatus();
        for (int i = 0; i < 8; ++i) {
            waitFn();
        }
        const RuntimeStatus after = GetRuntimeStatus();
        CHECK(after.mwaitxDynamicPatchCount == before.mwaitxDynamicPatchCount + 2ULL,
              "Expected MONITORX and MWAITX to dynamically patch on first fault");
        CHECK(after.mwaitxVehHitCount == before.mwaitxVehHitCount + 2ULL,
              "Expected zero subsequent VEH hits after MONITORX/MWAITX dynamic patch");

        constexpr BytePatchSite sites[] = {
            {4u, 3u, {0x0Fu, 0x01u, 0xFAu}, {0x0Fu, 0x1Fu, 0x00u}},
            {9u, 3u, {0x0Fu, 0x01u, 0xFBu}, {0xF3u, 0x90u, 0x90u}},
            {13u, 3u, {0x0Fu, 0x01u, 0xFAu}, {0x0Fu, 0x1Fu, 0x00u}},
        };
        const auto digest = Sha256(kWaitSeq, sizeof(kWaitSeq));
        size_t patched = 0;
        CHECK(PatchByteSitesInPlace(page.base, sizeof(kWaitSeq), digest.data(), sites,
                                   _countof(sites), 0, &patched) && patched == _countof(sites) &&
              std::memcmp(page.base + 13u, sites[2].replacement, sites[2].length) == 0,
              "Static batch must verify the original SHA-256 after VEH and patch untouched sites");
        CHECK(PatchByteSitesInPlace(page.base, sizeof(kWaitSeq), digest.data(), sites,
                                   _countof(sites), 0, &patched) && patched == _countof(sites),
              "Already-applied static descriptor must be idempotent");
    }

    if (!cpu.hasRdpru) {
        using RdpruFn = uint64_t (*)(uint32_t);
        auto rdpruMperf = std::bit_cast<RdpruFn>(page.base + 32u);
        auto rdpruUnsupported = std::bit_cast<RdpruFn>(page.base + 64u);
        const RuntimeStatus before = GetRuntimeStatus();
        uint64_t t1 = rdpruMperf(0u);
        uint64_t t2 = rdpruMperf(0u);
        CHECK(t1 != 0ULL && t2 >= t1, "RDPRU MPERF did not return monotonic non-zero TSC");
        const RuntimeStatus mid = GetRuntimeStatus();
        CHECK(mid.rdpruDynamicPatchCount == before.rdpruDynamicPatchCount + 1ULL &&
              mid.rdpruVehHitCount == before.rdpruVehHitCount + 1ULL,
              "Expected RDPRU MPERF to dynamically patch to rdtsc; nop on first fault");

        const uint64_t u1 = rdpruUnsupported(2u);
        const uint64_t u2 = rdpruUnsupported(2u);
        CHECK(u1 == 0ULL && u2 == 0ULL, "RDPRU unsupported regId must return 0");
        const RuntimeStatus after = GetRuntimeStatus();
        CHECK(after.rdpruDynamicPatchCount == mid.rdpruDynamicPatchCount,
              "RDPRU unsupported regId must not be dynamically patched");
    }

    Shutdown();
    std::puts("PASS MONITORX/MWAITX and RDPRU VEH emulation & dynamic hot-patching");
    return true;
}

bool TestStaticPatchSha256Guard() {
    ExecPage page(4096u);
    CHECK(page.base != nullptr, "ExecPage allocation failed");

    static constexpr uint8_t kOrig[16] = {
        0x90u, 0x90u, 0x0Fu, 0x01u, 0xFAu, 0x90u, 0x0Fu, 0x01u,
        0xFBu, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0xC3u,
    };
    std::memcpy(page.base, kOrig, sizeof(kOrig));
    CHECK(page.MakeExecutable(), "MakeExecutable failed");

    auto goodDigest = Sha256(kOrig, sizeof(kOrig));
    auto badDigest = goodDigest;
    badDigest[0] ^= 0x01u;

    const BytePatchSite sites[2] = {
        {2u, 3u, {0x0Fu, 0x01u, 0xFAu}, {0x0Fu, 0x1Fu, 0x00u}},
        {6u, 3u, {0x0Fu, 0x01u, 0xFBu}, {0xF3u, 0x90u, 0x90u}},
    };
    size_t patched = 99u;
    CHECK(!PatchByteSitesInPlace(page.base, sizeof(kOrig), badDigest.data(), sites, 2u, 0x1000u, &patched) &&
          patched == 0u && std::memcmp(page.base, kOrig, sizeof(kOrig)) == 0,
          "SHA-256 mismatch must reject PatchByteSitesInPlace without mutation");
    CHECK(PatchByteSitesInPlace(page.base, sizeof(kOrig), goodDigest.data(), sites, 2u, 0x1000u, &patched) &&
          patched == 2u && page.base[2] == 0x0Fu && page.base[3] == 0x1Fu && page.base[6] == 0xF3u,
          "Valid PatchByteSitesInPlace failed");

    std::puts("PASS SHA-256 fail-closed static patch verification");
    return true;
}

} // namespace

int main() {
    bool ok = true;
    ok &= TestSha256AndCpuDetection();
    ok &= TestSse4aFastPathsAndDynamicPatching();
    ok &= TestSse4aRegAndStreamingStores();
    ok &= TestClzeroDynamicLoopAndConcurrency();
    ok &= TestMwaitxAndRdpruDynamicPatching();
    ok &= TestStaticPatchSha256Guard();
    if (!ok || g_failures != 0) {
        std::fprintf(stderr, "cpu_isa_compat_test FAILED (%d failures)\n", g_failures);
        return 1;
    }
    std::puts("ALL cpu_isa_compat_test checks PASSED");
    return 0;
}

