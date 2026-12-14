#pragma once

#include "native_graphics_fixture.h"

namespace pc_compat::test_fixtures {

// Every SOPP fallthrough form accepted by Emitter::Branch must link
// and draw the unchanged solid green baseline in both stages:
// s_wakeup (3), s_icache_inv (19) and s_round_mode (36) at a zero
// immediate, plus dropped hints s_sleep (14, bit 15 of the immediate
// set, so it cannot be read as a backward branch), s_setprio (15),
// s_incperflevel (20), s_decperflevel (21), s_ttracedata (22),
// s_clause (33), s_wait_idle (34), s_waitcnt_depctr (35) and
// s_ttracedata_imm (40) at arbitrary immediates. The zero-only forms
// at a nonzero immediate must stay rejected in the PS.
inline bool CheckNativeGraphicsSopp(void* device, auto create, ID3D12RootSignature* root,
                                    std::array<unsigned char, 0x2b0> bytes)
{
    using Microsoft::WRL::ComPtr;
    if (!root) return false;
    const std::vector<UINT> accepted{
        0xbf830000, 0xbf930000, 0xbfa40000,
        0xbf8effff, 0xbf8f0003, 0xbf940001, 0xbf950001, 0xbf960001,
        0xbfa10002, 0xbfa20000, 0xbfa30010, 0xbfa81234
    };
    const auto attempt = [&](bool vertex, const std::vector<UINT>& inserted, bool valid) {
        auto caseBytes = bytes;
        const std::vector<UINT> empty;
        const auto vs = NativeGraphicsShader(true, true, false, 0, NativeLinkCase::Single, 0, vertex ? inserted : empty);
        const auto ps = NativeGraphicsShader(false, true, false, 0, NativeLinkCase::Single, 0, vertex ? empty : inserted);
        if (vs.empty() || ps.empty()) return false;
        std::memcpy(caseBytes.data() + 8, &root, sizeof(root));
        const D3D12_SHADER_BYTECODE vertexBytecode{vs.data(), vs.size()};
        const D3D12_SHADER_BYTECODE pixelBytecode{ps.data(), ps.size()};
        std::memcpy(caseBytes.data() + 0x18, &vertexBytecode, sizeof(vertexBytecode));
        std::memcpy(caseBytes.data() + 0x30, &pixelBytecode, sizeof(pixelBytecode));
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{caseBytes.size(), caseBytes.data()};
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr = create(device, &stream, IID_PPV_ARGS(&pipeline));
        if (valid)
            return SUCCEEDED(hr) && pipeline &&
                   CheckNativeColor(pipeline.Get(), root, 0xff00ff00u);
        if (hr != DXGI_ERROR_UNSUPPORTED || pipeline) {
            std::fprintf(stderr, "FAIL: graphics SOPP case vertex=%d hr=0x%08lX\n",
                         int(vertex), hr);
            return false;
        }
        return true;
    };
    if (!attempt(false, accepted, true) || !attempt(true, accepted, true)) return false;
    for (const UINT word : {0xbf830001u, 0xbf930001u, 0xbfa4000cu})
        if (!attempt(false, {word}, false) || !attempt(true, {word}, false)) return false;
    std::puts("PASS: SOPP fallthrough forms in VS and PS link and draw, nonzero wakeup/icache_inv/round_mode rejected");
    return true;
}

} // namespace pc_compat::test_fixtures
