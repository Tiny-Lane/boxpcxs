#pragma once

#include "native_graphics_fixture.h"

namespace pc_compat::test_fixtures {

inline bool CheckNativeDualSource(void* device, auto create, ID3D12RootSignature* root,
                                  std::array<unsigned char, 0x2b0> bytes)
{
    const auto vs=NativeGraphicsShader(true,false);
    const auto dual=NativeGraphicsShader(false,false,false,0,NativeLinkCase::DualSource);
    const auto single=NativeGraphicsShader(false,false);
    const auto put=[&](size_t offset,const auto& value) {
        std::memcpy(bytes.data()+offset,&value,sizeof(value));
    };
    put(0x08,root);
    put(0x18,D3D12_SHADER_BYTECODE{vs.data(),vs.size()});
    D3D12_BLEND_DESC blend{};
    std::memcpy(&blend,bytes.data()+0x8c,sizeof(blend));
    auto& rt=blend.RenderTarget[0];
    rt.BlendEnable=TRUE;
    rt.SrcBlendAlpha=D3D12_BLEND_ZERO;
    const auto attempt=[&](const auto& ps,DXGI_FORMAT format,UINT count,UINT expected,
                           bool requireHostPso=false) {
        put(0x30,D3D12_SHADER_BYTECODE{ps.data(),ps.size()});
        put(0x8c,blend);
        put(0x284,format);
        put(0x288,count==2 ? format : DXGI_FORMAT_UNKNOWN);
        put(0x2a4,count);
        const auto original=bytes;
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(),bytes.data()};
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const auto hr=create(device,&stream,IID_PPV_ARGS(&pipeline));
        if (bytes!=original) return false;
        if (requireHostPso) {
            // A pending title PSO alone does not prove that creation succeeded.
            ID3D12Pageable* native=nullptr;
            return SUCCEEDED(hr) && pipeline &&
                   scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(pipeline.Get(),native) && native;
        }
        if (expected) return SUCCEEDED(hr) && pipeline && CheckNativeColor(pipeline.Get(),root,expected);
        return hr==DXGI_ERROR_UNSUPPORTED && !pipeline;
    };
    // Add source 0 (red) to the blue clear times source 1 (blue,
    // alpha zero). Inverting both factors must also invert output alpha.
    constexpr auto rgba=DXGI_FORMAT_R8G8B8A8_UNORM;
    blend.IndependentBlendEnable=TRUE;
    for (UINT i=1;i<8;++i) blend.RenderTarget[i].RenderTargetWriteMask=0;
    rt.DestBlend=D3D12_BLEND_SRC1_COLOR;
    rt.DestBlendAlpha=D3D12_BLEND_SRC1_ALPHA;
    if (!attempt(dual,rgba,1,0x00ff00ffu) || !attempt(single,rgba,1,0) ||
        !attempt(dual,rgba,2,0) || !attempt(dual,DXGI_FORMAT_R8G8B8A8_UINT,1,0)) return false;
    blend.IndependentBlendEnable=FALSE;
    rt.DestBlend=D3D12_BLEND_INV_SRC1_COLOR;
    rt.DestBlendAlpha=D3D12_BLEND_INV_SRC1_ALPHA;
    if (!attempt(dual,rgba,1,0xff0000ffu)) return false;
    rt.BlendEnable=FALSE;
    if (!attempt(dual,rgba,1,0)) return false;
    std::puts("PASS: single-RTV dual-source color and alpha, missing source, integer and MRT rejection");

    // No blending here: render-target support and blend capability differ.
    rt.DestBlend=rt.DestBlendAlpha=D3D12_BLEND_ZERO;
    for (auto fmt : {DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
                     DXGI_FORMAT_B5G6R5_UNORM, DXGI_FORMAT_B5G5R5A1_UNORM, DXGI_FORMAT_B4G4R4A4_UNORM}) {
        if (!attempt(single,fmt,1,0,true)) {
            std::fprintf(stderr,"FAIL: float-output packed RTV format=%u did not create a host PSO\n",unsigned(fmt));
            return false;
        }
    }
    if (!attempt(single,DXGI_FORMAT_R8G8B8A8_UINT,1,0) ||
        !attempt(single,DXGI_FORMAT_BC1_UNORM,1,0)) return false;
    std::puts("PASS: packed UNORM RTV host PSOs and integer/BC rejection");
    return true;
}

} // namespace pc_compat::test_fixtures
