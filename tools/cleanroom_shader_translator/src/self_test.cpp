#include "cli_support.h"
#include "ssa_wave32_ir.h"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <libdeflate.h>
#include <memory>
#include <stdexcept>

namespace scarlett {
namespace {

void Check(bool value, const char* what) {
    if (!value) {
        throw std::runtime_error(std::string("FAIL ") + what);
    }
}

template<class Action>
void ExpectError(Action action, const char* what) {
    try {
        action();
    } catch (const std::runtime_error&) {
        return;
    }
    Check(false, what);
}

std::vector<uint8_t> Words(std::initializer_list<uint32_t> words) {
    std::vector<uint8_t> result;
    for (const uint32_t word : words) {
        Put32(result, word);
    }
    return result;
}

std::vector<uint8_t> MakeDxbc(std::initializer_list<std::pair<std::string_view, Bytes>> chunks) {
    size_t offset = 32 + 4 * chunks.size();
    auto result = Words({Tag("DXBC"), 0, 0, 0, 0, 1, 0, static_cast<uint32_t>(chunks.size())});
    for (const auto& chunk : chunks) {
        Put32(result, static_cast<uint32_t>(offset));
        offset += 8 + chunk.second.size();
    }
    for (const auto& [tag, payload] : chunks) {
        Put32(result, Tag(tag));
        Put32(result, static_cast<uint32_t>(payload.size()));
        result.insert(result.end(), payload.begin(), payload.end());
    }
    const auto size = Words({static_cast<uint32_t>(result.size())});
    std::ranges::copy(size, result.begin() + 24);
    const auto digest = RetailDigest(Bytes(result).subspan(20));
    std::ranges::copy(digest, result.begin() + 4);
    return result;
}

void Set32(std::vector<uint8_t>& data, size_t offset, uint32_t word) {
    for (unsigned i = 0; i < 4; ++i) {
        data.at(offset + i) = static_cast<uint8_t>(word >> (i * 8));
    }
}

void TestFssm() {
    std::vector<uint8_t> fssm(0x140);
    Set32(fssm, 0, Tag("FSSM"));
    Set32(fssm, 4, 0x101);
    Set32(fssm, 8, 0x130);
    Set32(fssm, 0x38, 0xb0);
    Set32(fssm, 0xc0, 0x100);
    Set32(fssm, 0xc8, 0x20);
    const auto program = Words({0xd5800000, 0x03fc0000, 0x12345678, 0xbf810000});
    std::ranges::copy(program, fssm.begin() + 0x110);
    const std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)> compressor(
        libdeflate_alloc_compressor(1), libdeflate_free_compressor);
    Check(compressor != nullptr, "libdeflate fixture compressor");
    constexpr size_t kHeaderBytes = 88;
    std::vector<uint8_t> xdat(kHeaderBytes + libdeflate_zlib_compress_bound(compressor.get(), fssm.size()));
    const size_t size = libdeflate_zlib_compress(compressor.get(), fssm.data(), fssm.size(),
        xdat.data() + kHeaderBytes, xdat.size() - kHeaderBytes);
    Check(size != 0, "FSSM fixture compression");
    xdat.resize(kHeaderBytes + size);
    Set32(xdat, 0, Tag("XDAT"));
    Set32(xdat, 4, 3);
    Set32(xdat, 28, kHeaderBytes);
    Set32(xdat, 32, static_cast<uint32_t>(size) + 24);
    Set32(xdat, 64, Tag("XBCH"));
    Set32(xdat, 68, 3);
    Set32(xdat, 80, static_cast<uint32_t>(fssm.size()));
    const auto psv = Words({36, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0});
    const auto fixture = MakeDxbc({{"PSV0", psv}, {"XDAT", xdat}});
    const auto extracted = ExtractNative(ParseContainer(fixture));
    Check(extracted == program, "bounded XDAT to FSSM to code extraction");
    const auto decoded = DecodeRdna2(extracted);
    Check(decoded.size() == 2 && decoded[0].wordCount == 3 &&
        decoded[0].Find("LITERAL")->immediate == 0x12345678u, "embedded VOP3 NOP literal");
    xdat.back() ^= 1;
    const auto corrupt = MakeDxbc({{"PSV0", psv}, {"XDAT", xdat}});
    ExpectError([&] { ExtractNative(ParseContainer(corrupt)); }, "corrupt XDAT zlib digest");
}

struct SigEntrySpec {
    std::string_view name;
    uint32_t semIdx, sv, compType, reg;
    uint8_t mask, rw;
};

std::vector<uint8_t> MakeSignatureChunk(std::initializer_list<SigEntrySpec> entries) {
    std::vector<uint8_t> out;
    const uint32_t count = static_cast<uint32_t>(entries.size());
    Put32(out, count);
    Put32(out, 8u);
    size_t stringOffset = 8u + size_t{count} * 32u;
    std::vector<uint8_t> names;
    for (const auto& entry : entries) {
        Put32(out, 0u);
        Put32(out, static_cast<uint32_t>(stringOffset + names.size()));
        Put32(out, entry.semIdx);
        Put32(out, entry.sv);
        Put32(out, entry.compType);
        Put32(out, entry.reg);
        Put32(out, uint32_t{entry.mask} | (uint32_t{entry.rw} << 8));
        Put32(out, 0u);
        names.insert(names.end(), entry.name.begin(), entry.name.end());
        names.push_back(0u);
    }
    out.insert(out.end(), names.begin(), names.end());
    while ((out.size() & 3u) != 0u) {
        out.push_back(0u);
    }
    return out;
}

std::pair<StageHeaderTranslation, StageHeaderTranslation> TestVertexAndMeshMetadata() {
    const auto sfi = Words({0x02004000u, 0u});
    const auto vsPsv = Words({48u, 1u, 0u, 0u, 0u, 0u, 0xffffffffu, 0x1u, 0x02000102u, 1u, 0u, 0u, 0u, 0u});
    const auto vsIsg = MakeSignatureChunk({
        {"SV_VertexID", 0u, 6u, 1u, 0u, 0x1u, 0x1u},
        {"TEXCOORD", 0u, 0u, 3u, 1u, 0x3u, 0x3u},
    });
    const auto vsOsg = MakeSignatureChunk({
        {"SV_Position", 0u, 1u, 3u, 0u, 0xfu, 0x0u},
    });
    const auto vsDxbc = MakeDxbc({{"SFI0", sfi}, {"ISG1", vsIsg}, {"OSG1", vsOsg}, {"PSV0", vsPsv}});
    const auto vsParsed = ParseContainer(vsDxbc);
    Check(vsParsed.stage == Stage::Vertex && vsParsed.metadata.outputPositionPresent &&
        vsParsed.metadata.shaderFeatureFlags == 0x02004000ull &&
        vsParsed.metadata.inputSignature.size() == 2 &&
        vsParsed.metadata.inputSignature[1].semanticName == "TEXCOORD" &&
        vsParsed.metadata.outputSignature.size() == 1 &&
        vsParsed.metadata.outputSignature[0].semanticName == "SV_Position",
        "VS stage metadata and signature parsing");

    const auto msPsv = Words({48u, 1024u, 0u, 64u, (128u << 16) | 64u, 0u, 0xffffffffu,
        0x0201000du, 0x00010200u, 2u, 128u, 1u, 1u, 0u});
    const auto msOsg = MakeSignatureChunk({
        {"SV_Position", 0u, 1u, 3u, 0u, 0xfu, 0x0u},
        {"COLOR", 0u, 0u, 3u, 1u, 0xfu, 0x0u},
    });
    const auto msPsg = MakeSignatureChunk({
        {"SV_PrimitiveID", 0u, 7u, 1u, 0u, 0x1u, 0x0u},
    });
    const auto msDxbc = MakeDxbc({{"SFI0", sfi}, {"OSG1", msOsg}, {"PSG1", msPsg}, {"PSV0", msPsv}});
    const auto msParsed = ParseContainer(msDxbc);
    Check(msParsed.stage == Stage::Mesh &&
        msParsed.threads == std::array{128u, 1u, 1u} &&
        msParsed.metadata.meshOutputTopology == MeshOutputTopology::Triangle &&
        msParsed.metadata.maxOutputVertices == 64u &&
        msParsed.metadata.maxOutputPrimitives == 128u &&
        msParsed.metadata.groupSharedBytesUsed == 1024u &&
        msParsed.metadata.payloadSizeInBytes == 64u &&
        msParsed.metadata.outputSignature.size() == 2 &&
        msParsed.metadata.primitiveSignature.size() == 1 &&
        msParsed.metadata.primitiveSignature[0].semanticName == "SV_PrimitiveID",
        "MS stage metadata and primitive signature parsing");

    auto badSig = vsIsg;
    std::fill(badSig.begin() + 8 + 2 * 32, badSig.end(), uint8_t{0x41u});
    const auto badDxbc = MakeDxbc({{"ISG1", badSig}, {"PSV0", vsPsv}});
    ExpectError([&] { ParseContainer(badDxbc); }, "unterminated DXBC signature name");

    WaveOptions vsOpts;
    vsOpts.roots = {{RootKind::Constant, 0, 0, 0}, {RootKind::Srv, 2, 1}};
    auto vsHeader = EmitStageHeader(vsParsed, vsOpts);
    Check(vsHeader.hlsl.find("struct VSInput") != std::string::npos &&
        vsHeader.hlsl.find("SV_Position") != std::string::npos &&
        vsHeader.hlsl.find("TEXCOORD0") != std::string::npos &&
        vsHeader.record.srvs == std::vector<uint8_t>{1} &&
        vsHeader.record.userData.size() == 1,
        "VS stage header HLSL emission");

    WaveOptions msOpts;
    msOpts.roots = {{RootKind::Table, 0, 0}};
    auto msHeader = EmitStageHeader(msParsed, msOpts);
    Check(msHeader.hlsl.find("[outputtopology(\"triangle\")]") != std::string::npos &&
        msHeader.hlsl.find("[numthreads(128, 1, 1)]") != std::string::npos &&
        msHeader.hlsl.find("out vertices MSVertex verts[64]") != std::string::npos &&
        msHeader.hlsl.find("out indices uint3 primIndices[128]") != std::string::npos &&
        msHeader.hlsl.find("out primitives MSPrimitive prims[128]") != std::string::npos &&
        msHeader.hlsl.find("SetMeshOutputCounts(0u, 0u);") != std::string::npos,
        "MS stage header HLSL emission");
    return {std::move(vsHeader), std::move(msHeader)};
}

}

void SelfTest() {
    const auto native = Words({
        0x34020082,                // v_lshlrev_b32 v1, 2, v0
        0x7d840088,                // v_cmp_eq_u32 vcc, 8, v0
        0xbe84037e,                // s_mov_b32 s4, exec_lo
        0xbefe036a,                // s_mov_b32 exec_lo, vcc_lo
        0xbf880003,                // s_cbranch_execz end
        0xdc708000, 0x00000301,    // global_store_dword v1, v3, s[0:1]
        0xbefe0304,                // s_mov_b32 exec_lo, s4
        0xbf810000                 // s_endpgm
    });
    const auto psv = Words({48, 0, 0, 0, 0, 32, 32, 5, 0, 0, 32, 1, 1,
        1, 24, 6, 1, 0, 0, 11, 0});
    const auto source = MakeDxbc({{"PSV0", psv}, {"XDAT", native}});
    const auto parsed = ParseContainer(source);
    Check(parsed.stage == Stage::Compute && parsed.threads == std::array{32u, 1u, 1u} &&
        parsed.resources.size() == 1 && parsed.resources[0].kind == 11u &&
        parsed.digest == DigestStatus::Retail && parsed.nativeMarker, "PSV0 and DXBC round trip");
    const auto abc = std::array<uint8_t, 3>{97, 98, 99};
    Check(Hex(Sha256(abc)) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "SHA-256 vector");
    auto modified = source;
    modified.back() ^= 1;
    Check(ParseContainer(modified).digest == DigestStatus::Unrecognized, "tamper detection");
    modified[36] = modified[32];
    ExpectError([&] { ParseContainer(modified); }, "overlapping DXBC chunks");
    TestFssm();
    std::cout << "PASS DXBC integrity, bounds, PSV0 and XDAT/FSSM native extraction\n";

    const auto decoded = DecodeRdna2(SelectNative(parsed, Tag("XDAT"), 0, native.size()));
    Check(decoded.size() == 8 && decoded[4].target == 32 && decoded[5].wordCount == 2 &&
        decoded[5].mnemonic == "GLOBAL_STORE_DWORD", "mixed-width GFX10.3 stream");
    const auto withLiteral = DecodeRdna2(Words({0xbe8703ff, 0x12345678, 0xbf810000}));
    Check(withLiteral.size() == 2 && withLiteral[0].Find("LITERAL") &&
        withLiteral[0].Find("LITERAL")->immediate == 0x12345678u, "literal extension");
    ExpectError([] { DecodeRdna2(Words({0xbe8703ff})); }, "truncated literal");
    const auto families = DecodeRdna2(Words({
        0x80000080, 0xb000ffff, 0xbf060080, 0xbf8c0f70, 0xbf8a0000,
        0xf4280000, 0xfa000000, 0xd51a0000, 0x00020100, 0xd70f0000, 0x00020100,
        0xcc0f0000, 0x00020100, 0xe0700000, 0, 0xe8000000, 0x00200000,
        0xf0000002, 0, 0, 0xdc300000, 0, 0xdc304000, 0,
        0xd8d80000, 0, 0xf800000f, 0}));
    constexpr std::array<std::string_view, 16> encodings{
        "ENC_SOP2", "ENC_SOPK", "ENC_SOPC", "ENC_SOPP", "ENC_SOPP", "ENC_SMEM",
        "ENC_VOP3", "VOP3_SDST_ENC", "ENC_VOP3P", "ENC_MUBUF", "ENC_MTBUF",
        "MIMG_NSA1", "ENC_FLAT", "ENC_FLAT_SCRATCH", "ENC_DS", "ENC_EXP"};
    Check(std::ranges::equal(families, encodings, {}, &Instruction::encoding) &&
        families[10].opcode == 8 && families[11].wordCount == 3, "ISA encoding families and split opcode");
    ExpectError([] { BuildWaveIr(DecodeRdna2(Words({0xbf820001, 0xbe8703ff, 9, 0xbf810000}))); },
        "jump into literal");
    const auto wave = BuildWaveIr(decoded);
    Check(wave.blocks.size() == 3 && wave.blocks[2].predecessors.size() == 2 &&
        !wave.blocks[2].phis.empty(), "CFG join and SSA phi nodes");
    WaveOptions options;
    options.threads = *parsed.threads;
    options.localIdVgprs[0] = uint8_t{0};
    options.roots = {{RootKind::Uav, 0, 0}, {RootKind::Constant, 3, 1, 2}};
    auto withConstant = native;
    // Insert a VGPR copy of s3 before computing the address.
    const auto copy = Words({0x7e060203});
    withConstant.insert(withConstant.begin(), copy.begin(), copy.end());
    const auto program = MakeDxbc({{"PSV0", psv}, {"XDAT", withConstant}});
    const auto container = ParseContainer(program);
    const auto timeline = DecodeRdna2(SelectNative(container, Tag("XDAT"), 0, withConstant.size()));
    auto translated = EmitWave32(container, timeline, BuildWaveIr(timeline), options);
    Check(translated.hlsl.find("[WaveSize(32)]") != std::string::npos &&
        translated.hlsl.find("WaveActiveBallot(laneActive &&") != std::string::npos &&
        translated.hlsl.find("rootU0.Store(v1") != std::string::npos &&
        translated.record.uavs == std::vector<uint8_t>{0} && translated.record.userData[0].dword == 2,
        "EXEC predication, explicit root mapping and observable HLSL UAV store");
    const auto unresolved = DecodeRdna2(Words({0x7e060204, 0xbf810000}));
    ExpectError([&] { EmitWave32(container, unresolved, BuildWaveIr(unresolved), options); },
        "unmapped live-in");
    std::cout << "PASS RDNA2 literals and branches, CFG, SSA, Wave32 HLSL and provenance\n";

    auto [vsHeader, msHeader] = TestVertexAndMeshMetadata();
    std::cout << "PASS VS and MS stage metadata/signature parsing and header emission\n";

    const auto dxc = FindDxc();
    if (dxc.empty()) {
        std::cout << "SKIP DXIL and PCSH round trip (DXC unavailable)\n";
        return;
    }
    Scratch scratch;
    const auto input = scratch.path / L"wave 32.hlsl";
    NewFile(input, translated.hlsl);
    translated.record.dxil = CompileDxil(dxc, input, scratch.path / L"wave 32.dxil", Stage::Compute);

    const auto vsInput = scratch.path / L"stage_vs.hlsl";
    NewFile(vsInput, vsHeader.hlsl);
    vsHeader.record.dxil = CompileDxil(dxc, vsInput, scratch.path / L"stage_vs.dxil", Stage::Vertex);
    const auto vsDxil = ParseContainer(vsHeader.record.dxil);
    Check(vsDxil.stage == Stage::Vertex && vsDxil.metadata.outputPositionPresent &&
        !vsDxil.metadata.outputSignature.empty(), "VS DXC metadata round trip");

    const auto msInput = scratch.path / L"stage_ms.hlsl";
    NewFile(msInput, msHeader.hlsl);
    msHeader.record.dxil = CompileDxil(dxc, msInput, scratch.path / L"stage_ms.dxil", Stage::Mesh);
    const auto msDxil = ParseContainer(msHeader.record.dxil);
    Check(msDxil.stage == Stage::Mesh && msDxil.threads == std::array{128u, 1u, 1u} &&
        msDxil.metadata.meshOutputTopology == MeshOutputTopology::Triangle &&
        msDxil.metadata.maxOutputVertices == 64u && msDxil.metadata.maxOutputPrimitives == 128u,
        "MS DXC metadata round trip");

    const auto psInput = scratch.path / L"stage_ps.hlsl";
    NewFile(psInput, "float4 main() : SV_Target { return float4(1.0f, 0.0f, 0.0f, 1.0f); }\n");
    PackRecord psRecord;
    psRecord.stage = Stage::Pixel;
    psRecord.sha[0] = 0x11u;
    psRecord.dxbc[0] = 0x22u;
    psRecord.dxil = CompileDxil(dxc, psInput, scratch.path / L"stage_ps.dxil", Stage::Pixel);

    const auto path = scratch.path / L"roundtrip.pcshp";
    const std::array records{psRecord, vsHeader.record, translated.record, msHeader.record};
    WritePack(path, {0x2002u, 999999, 0}, records);
    PackReader reader(path);
    const auto* lookup = reader.Find(Stage::Compute, container.sha256);
    Check(lookup && lookup == reader.Find(Stage::Compute, container.dxbcHash), "dual-index lookup");
    const auto loaded = reader.Read(static_cast<size_t>(lookup - reader.Index().data()));
    Check(loaded.dxil == translated.record.dxil && loaded.userData == translated.record.userData &&
        loaded.uavs == translated.record.uavs && loaded.features == translated.record.features,
        "PCSH record round trip");
    const auto summary = reader.Summarize(true);
    Check(summary.totalRecords == 4 && summary.verifiedSamples == 4 && summary.verifiedFullRecords == 4 &&
        summary.stages[0].recordCount == 1 && summary.stages[1].recordCount == 1 &&
        summary.stages[2].recordCount == 1 && summary.stages[3].recordCount == 1 &&
        reader.FindFirst(Stage::Mesh) != nullptr,
        "multi-stage PS/VS/CS/MS PCSH v1 summary verification");
    auto bad = ReadBlob(path);
    bad[56] ^= 1;
    const auto corrupt = scratch.path / L"corrupt.pcshp";
    NewFile(corrupt, bad);
    ExpectError([&] { PackReader other(corrupt); other.Read(0); }, "bad index digest");
    std::cout << "PASS DXC cs_6_6/vs_6_6/ms_6_6/ps_6_6, signed DXBC and PCSH v1 round trip (4 stages, "
        << loaded.dxil.size() << " CS DXIL bytes)\n";
}

}
