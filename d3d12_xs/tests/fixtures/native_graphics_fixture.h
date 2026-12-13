#pragma once
#include "native_compute_fixture.h"
#include "buffer_readback_fixture.h"
#include "../../scarlett_pipeline_binding.h"
#include <algorithm>
#include <array>

namespace pc_compat::test_fixtures {

enum class NativeLinkCase {
    Single, Multiple, MissingExport, DuplicateExport, UnknownParameter, WrongRows,
    DuplicateRow, DuplicateAttribute, MaskedChannel, MismatchedPair, ReplacedBarycentric
};

// Authored register program. Derive an oversized triangle from SV_VertexID
// and replace the PS export slot with a color selected by the caller.
inline std::vector<uint8_t> NativeGraphicsShader(bool vertex, bool green, bool corrupt = false,
                                                 uint8_t row = 0, NativeLinkCase link = NativeLinkCase::Single)
{
    using Case = NativeLinkCase;
    const bool multiple = link != Case::Single;
    constexpr uint32_t record = 112, code = 4096;
    constexpr auto mov = [](unsigned dest, unsigned src) { return 0x7e000200u | (dest<<17) | src; };
    constexpr auto fma = [](unsigned v, unsigned scale, unsigned offset) {
        return (256u+v) | (scale<<9) | (offset<<18);
    };
    std::vector<uint32_t> vs{
        0x34020081, 0x36020282, 0x36000082, // x=(id<<1)&2, y=id&2
        0x7e020d01, 0x7e000d00, // convert to float
        0xd54b0008, fma(1,244,243), 0xd54b0009, fma(0,245,242),
        mov(10,128), mov(11,242), 0xf80008cf, 0x0b0a0908, 0xbf810000
    };
    std::vector<uint32_t> ps{
        mov(4,242), mov(5,128), 0xffffffff, 0xffffffff, 0xbf810000
    };
    if (row) {
        // Interpolate the unscaled XY at the pixel center. Apply a literal
        // offset and a saturating multiply on X, and a fractional part on Y.
        vs.pop_back();
        vs.insert(vs.end(), {0xf800020f,0x0b0a0001,0xbf810000});
        ps = {0xbefc0308,0xc8100000,0xc8140100,0xc8110001,0xc8150101,
              0x060808ff,0xbe800000,0xd5078004,0x208f4,0x7e0a4105,
              mov(6,128),mov(7,242),0xffffffff,0xffffffff,0xbf810000};
        if (multiple) {
            // Two sparse rows carry X and Y in their respective first
            // channels. Neither declaration order nor slot number links them.
            vs.resize(vs.size()-3);
            vs.insert(vs.end(), {0xf800021f,0x0b0a0a01}); // PARAM1.x = X
            if (link != Case::MissingExport) {
                const UINT slot = link == Case::DuplicateExport ? 1 : link == Case::UnknownParameter ? 3 : 4;
                vs.insert(vs.end(), {0xf800020fu | (slot<<4),0x0b0a0a00}); // PARAM4.x = Y
            }
            vs.push_back(0xbf810000);
            ps[1] = 0xc8100000 | (2u<<10); // P1 v4, v0, attr2.x
            ps[2] = 0xc8140000 | (5u<<10); // P1 v5, v0, attr5.x
            ps[3] = 0xc8110001 | ((link == Case::MismatchedPair ? 5u : 2u)<<10);
            ps[4] = 0xc8150001 | (5u<<10);
            if (link == Case::ReplacedBarycentric) ps.insert(ps.begin()+3, mov(1,128));
        }
    }
    const auto& words = vertex ? vs : ps;
    std::vector<uint32_t> raw((16+code)/4 + words.size());
    raw[0]=0x4d535346; raw[1]=0x101; raw[2]=static_cast<uint32_t>(raw.size()*4-16);
    auto* p = raw.data()+4;
    p[0]=6;
    for (int i=2; i<26; ++i) p[i]=0xdeadbeef;
    const size_t slot = vertex ? 10 : 12;
    p[slot]=record; p[slot+1]=0;
    auto* r = p+record/4;
    r[0]=code; r[2]=static_cast<uint32_t>(words.size()*4); r[20]=12;
    auto* io = r+21;
    if (vertex && row) {
        io[0x188/4]=1;
        io[0xc8/4]=6u | (row<<8);
        if (multiple) {
            io[0x188/4] = 2;
            const uint8_t entries[]{6,row,1,row,0,0, 6,0,4,0,0,0};
            std::memcpy(io+0xc8/4, entries, sizeof(entries));
        }
    }
    if (!vertex) {
        if (row) {
            io[0x124/4]=1;
            io[0x24/4]=0x30006u | (row<<8);
            io[0x134/4]=2;
            if (multiple) {
                io[0x124/4] = 2;
                uint8_t entries[]{6,0,1,5,0,0,4,0, 6,row,1,2,0,0,1,0};
                if (link == Case::WrongRows) entries[1] = 1;
                if (link == Case::DuplicateRow) entries[1] = row;
                if (link == Case::DuplicateAttribute) entries[3] = 2;
                if (link == Case::MaskedChannel) entries[2] = 2;
                std::memcpy(io+0x24/4, entries, sizeof(entries));
            }
        }
        io[0x13c/4] = 15;
        io[0x148/4] = 2;
        auto* patches = io+0x14c/4;
        for (int i=1; i<8; ++i) patches[i*101]=UINT_MAX;
        patches[0]=static_cast<UINT>(ps.size())-(corrupt ? 1u : 3u);
        patches[91]=0xf800180f;
        patches[92]=row ? 0x07060504 : green ? 0x04050405 : 0x04050504;
    }
    std::memcpy(p+code/4,words.data(),words.size()*4);
    return PackNativeShader(raw, vertex ? 1 : 0);
}

inline bool CheckNativeColor(ID3D12PipelineState* pipeline, ID3D12RootSignature* root, UINT expected)
{
    using Microsoft::WRL::ComPtr;
    ID3D12Pageable* unwrapped = nullptr;
    if (!scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(pipeline, unwrapped) || !unwrapped)
        return false;
    auto* pso = static_cast<ID3D12PipelineState*>(unwrapped);
    ComPtr<ID3D12Device> device;
    if (FAILED(pso->GetDevice(IID_PPV_ARGS(&device)))) return false;
    CommandQueueFixture queue;
    if (FAILED(queue.Initialize(device.Get())) || FAILED(queue.BeginRecording(pso))) return false;
    constexpr UINT size = 8, pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const auto props = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const auto texture = Texture2DDesc(size,size,DXGI_FORMAT_R8G8B8A8_UNORM,1,1,
                                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1};
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> color, readback;
    const D3D12_CLEAR_VALUE clear{texture.Format, {0,0,1,1}};
    if (FAILED(device->CreateDescriptorHeap(&heapDesc,IID_PPV_ARGS(&heap))) ||
        FAILED(device->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&texture,
            D3D12_RESOURCE_STATE_RENDER_TARGET,&clear,IID_PPV_ARGS(&color))) ||
        FAILED(CreateCommittedBuffer(device.Get(),D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST,pitch*size,readback))) return false;
    const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(),nullptr,rtv);
    auto* list = queue.List();
    list->ClearRenderTargetView(rtv,clear.Color,0,nullptr);
    list->SetGraphicsRootSignature(root);
    list->OMSetRenderTargets(1,&rtv,FALSE,nullptr);
    const D3D12_VIEWPORT viewport{0,0,size,size,0,1};
    const D3D12_RECT rect{0,0,size,size};
    list->RSSetViewports(1,&viewport);
    list->RSSetScissorRects(1,&rect);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3,1,0,0);
    auto barrier = TransitionBarrier(color.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1,&barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint.Footprint = {texture.Format,size,size,1,pitch};
    D3D12_TEXTURE_COPY_LOCATION src{color.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    if (FAILED(queue.SubmitAndWait())) return false;
    void* pixels = nullptr;
    if (FAILED(readback->Map(0,nullptr,&pixels))) return false;
    bool ok = true;
    for (UINT y=0; y<size; ++y) for (UINT x=0; x<size; ++x) {
        // The oversized triangle covers all pixels. Quantize each channel
        // separately, matching the UNORM render target.
        const auto unit = [](int value) { return std::clamp((value*255+8)/16,0,255); };
        const UINT gradient = 0xff000000u | (unit(2*y+1)<<8) | unit(4*x-6);
        const auto actual = static_cast<const UINT*>(pixels)[y*pitch/4+x];
        const auto want = expected ? expected : gradient;
        if (ok && actual != want) std::fprintf(stderr,"pixel (%u,%u) expected %08X got %08X\n",x,y,want,actual);
        ok &= actual==want;
    }
    const D3D12_RANGE none{};
    readback->Unmap(0,&none);
    return ok;
}

// Reuse the caller's stream layout, but never retain or change its bytecode.
inline bool CheckNativeVaryings(void* device, auto create, ID3D12RootSignature* root,
                                std::array<unsigned char,0x2B0> bytes)
{
    using Case = NativeLinkCase;
    const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(),bytes.data()};
    for (Case link : {Case::Multiple, Case::MissingExport, Case::DuplicateExport,
                      Case::UnknownParameter, Case::WrongRows, Case::DuplicateRow,
                      Case::DuplicateAttribute, Case::MaskedChannel, Case::MismatchedPair,
                      Case::ReplacedBarycentric, Case::Multiple}) {
        const auto vs = NativeGraphicsShader(true,false,false,31,link);
        const auto ps = NativeGraphicsShader(false,false,false,31,link);
        const D3D12_SHADER_BYTECODE vertex{vs.data(),vs.size()}, pixel{ps.data(),ps.size()};
        std::memcpy(bytes.data()+0x18,&vertex,sizeof(vertex));
        std::memcpy(bytes.data()+0x30,&pixel,sizeof(pixel));
        const auto original = bytes;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        const auto hr = create(device,&stream,IID_PPV_ARGS(&pipeline));
        const bool valid = link == Case::Multiple;
        if (bytes != original || (valid ?
            FAILED(hr) || !pipeline || !CheckNativeColor(pipeline.Get(),root,0) :
            hr != DXGI_ERROR_UNSUPPORTED || pipeline)) {
            std::fprintf(stderr,"FAIL: multi-row linkage case %u hr=0x%08lX\n",unsigned(link),hr);
            return false;
        }
    }
    std::puts("PASS: sparse VS/PS rows, interleaved interpolation pairs and 8x8 gradient");
    return true;
}

} // namespace pc_compat::test_fixtures
