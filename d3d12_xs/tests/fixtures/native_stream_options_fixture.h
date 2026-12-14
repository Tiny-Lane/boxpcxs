#pragma once

#include "native_graphics_fixture.h"

namespace pc_compat::test_fixtures {

// Guest layout of the Xbox-only 0x1A DEPTH_STENCIL_OPTIONS subobject
// (GDKX 261000 gen9/d3d12_xs.h). Field order must match the parser's
// ScarlettDepthStencilOptionsDesc exactly.
struct NativeStreamDepthStencilOptions {
    BOOL BackFaceDisable = FALSE;
    BOOL DepthBoundsDisable = FALSE;
    BOOL ColorWritesOnDepthFailEnable = FALSE;
    BOOL ColorWritesOnDepthPassDisable = FALSE;
    UINT8 StencilReadMaskBack = 0;
    UINT8 StencilWriteMaskBack = 0;
    UINT8 StencilTestRefValueFront = 0;
    UINT8 StencilTestRefValueBack = 0;
    UINT8 StencilOpRefValueFront = 1;
    UINT8 StencilOpRefValueBack = 1;
};
static_assert(sizeof(NativeStreamDepthStencilOptions) == 24u);

// Stream-option controls built on a desktop-DXBC VS/PS pair:
//   * BackFaceDisable=TRUE in 0x1A has no desktop equivalent and must be
//     rejected with E_NOTIMPL instead of being silently dropped.
//   * An unknown subobject tag is a stream structure error and must be
//     rejected with E_INVALIDARG.
//   * Non-default back-face stencil masks in 0x1A must be mapped into the
//     desktop depth-stencil state. The mapped case draws a back-facing
//     triangle whose stencil test passes only under the back read mask
//     (ref 0x0F vs stored 0xFF: equal under mask 0x0F, unequal under the
//     front mask 0xFF). The no-options control keeps the front masks and
//     must fail the same test, which also validates the winding choice.
inline bool CheckNativeStreamOptions(void* device, auto create, ID3D12RootSignature* root)
{
    using Microsoft::WRL::ComPtr;
    if (!device || !root) return false;

    constexpr char vsSource[] =
        "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
        " float2 p = float2(-1, -1);\n"
        " if (id == 1) p = float2(3, -1);\n"
        " if (id >= 2) p = float2(-1, 3);\n"
        " return float4(p, 0, 1); }";
    constexpr char psSource[] =
        "float4 ps() : SV_Target { return float4(0, 1, 0, 1); }";
    std::vector<uint8_t> vsBytes, psBytes;
    if (!CompileHlslShaderDxbc(vsSource, "vs", "vs_5_0", 0u, vsBytes) ||
        !CompileHlslShaderDxbc(psSource, "ps", "ps_5_0", 0u, psBytes)) {
        std::puts("SKIP: stream-options fixture requires DXBC compilation support");
        return true;
    }

    const auto alignUp = [](size_t value, size_t alignment) noexcept -> size_t {
        return (value + (alignment - 1u)) & ~(alignment - 1u);
    };
    // Mirrors the parser layout: UINT tag, payload aligned to alignof(T)
    // relative to the subobject start, whole record padded to 8 bytes.
    const auto buildStream = [&](const NativeStreamDepthStencilOptions* options,
                                 bool appendUnknownTag,
                                 const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pass = nullptr,
                                 bool omitBlend = false) {
        std::vector<uint8_t> bytes;
        const auto appendSubobject = [&bytes, &alignUp]<typename T>(UINT tag, const T& payload) {
            const size_t base = bytes.size();
            const size_t payloadOffset = alignUp(sizeof(UINT), alignof(T));
            bytes.resize(base + alignUp(payloadOffset + sizeof(T), sizeof(void*)));
            std::memcpy(bytes.data() + base, &tag, sizeof(tag));
            std::memcpy(bytes.data() + base + payloadOffset, &payload, sizeof(payload));
        };

        D3D12_BLEND_DESC blend{};
        for (auto& rt : blend.RenderTarget) {
            rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        D3D12_RASTERIZER_DESC raster{};
        raster.FillMode = D3D12_FILL_MODE_SOLID;
        raster.CullMode = D3D12_CULL_MODE_NONE;
        raster.DepthClipEnable = TRUE;
        D3D12_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = FALSE;
        depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        depth.StencilEnable = TRUE;
        depth.StencilReadMask = 0xFFu;
        depth.StencilWriteMask = 0xFFu;
        depth.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                           D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
        depth.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                          D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_EQUAL};
        D3D12_RT_FORMAT_ARRAY targets{};
        targets.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        targets.NumRenderTargets = 1u;

        D3D12_SHADER_BYTECODE vertexBytecode{vsBytes.data(), vsBytes.size()};
        D3D12_SHADER_BYTECODE pixelBytecode{psBytes.data(), psBytes.size()};
        const UINT sampleMask = UINT_MAX;
        const DXGI_SAMPLE_DESC sampleDesc{1u, 0u};
        const D3D12_INPUT_LAYOUT_DESC emptyLayout{};
        DXGI_FORMAT depthFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        if (pass) {
            vertexBytecode = pass->VS;
            pixelBytecode = pass->PS;
            depthFormat = pass->DSVFormat;
            depth = pass->DepthStencilState;
            blend = pass->BlendState;
            targets.NumRenderTargets = pass->NumRenderTargets;
            std::copy_n(pass->RTVFormats, targets.NumRenderTargets, targets.RTFormats);
        }
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vertexBytecode);
        if (pixelBytecode.BytecodeLength) appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, pixelBytecode);
        if (!omitBlend) appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, blend);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, raster);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, depth);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, sampleMask);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, sampleDesc);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, emptyLayout);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY,
                        D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, targets);
        appendSubobject(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, depthFormat);
        if (options) {
            appendSubobject(0x1Au, *options);
        }
        if (appendUnknownTag) {
            appendSubobject(0x7Fu, UINT64{0});
        }
        return bytes;
    };

    const auto createFrom = [&](const std::vector<uint8_t>& packed,
                                ComPtr<ID3D12PipelineState>& pipeline) {
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{packed.size(), const_cast<uint8_t*>(packed.data())};
        return create(device, &stream, IID_PPV_ARGS(pipeline.GetAddressOf()));
    };

    // 1. Non-default BackFaceDisable must be rejected, not dropped.
    {
        NativeStreamDepthStencilOptions options{};
        options.BackFaceDisable = TRUE;
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr = createFrom(buildStream(&options, false), pipeline);
        if (hr != E_NOTIMPL || pipeline) {
            std::fprintf(stderr, "FAIL: 0x1A BackFaceDisable stream hr=0x%08lX pipeline=%p\n",
                         static_cast<DWORD>(hr), static_cast<void*>(pipeline.Get()));
            return false;
        }
        std::puts("PASS: non-default 0x1A BackFaceDisable rejected with E_NOTIMPL");
    }

    // 2. Unknown tag is a structure error.
    {
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr = createFrom(buildStream(nullptr, true), pipeline);
        if (hr != E_INVALIDARG || pipeline) {
            std::fprintf(stderr, "FAIL: unknown stream tag hr=0x%08lX pipeline=%p\n",
                         static_cast<DWORD>(hr), static_cast<void*>(pipeline.Get()));
            return false;
        }
        std::puts("PASS: unknown stream tag rejected with E_INVALIDARG");
    }

    // Desktop device and independent-stencil-mask support gate the readback
    // half of the mask case (the implementation applies the same gate).
    ComPtr<ID3D12Device> desktop;
    D3D12_FEATURE_DATA_D3D12_OPTIONS14 options14{};
    const bool independentMasks = SUCCEEDED(root->GetDevice(IID_PPV_ARGS(&desktop))) && desktop &&
        SUCCEEDED(desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14, &options14, sizeof(options14))) &&
        options14.IndependentFrontAndBackStencilRefMaskSupported != FALSE;

    const auto drawAndCheck = [&](ID3D12PipelineState* pipeline, UINT expected, const char* caseName,
                                  ID3D12PipelineState* prepass = nullptr, bool discard = false) {
        ID3D12Pageable* unwrapped = nullptr;
        if (!scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(pipeline, unwrapped) || !unwrapped) {
            std::fprintf(stderr, "FAIL: %s pipeline has no native PSO to draw with\n", caseName);
            return false;
        }
        auto* nativePso = static_cast<ID3D12PipelineState*>(unwrapped);
        ComPtr<ID3D12Device> drawDevice;
        if (FAILED(nativePso->GetDevice(IID_PPV_ARGS(&drawDevice))) || !drawDevice) return false;
        CommandQueueFixture queue;
        if (FAILED(queue.Initialize(drawDevice.Get())) || FAILED(queue.BeginRecording(nativePso))) return false;

        constexpr UINT size = 8, pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
        const auto props = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        const auto colorDesc = Texture2DDesc(size, size, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1,
                                             D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        const auto depthDesc = Texture2DDesc(size, size, DXGI_FORMAT_D24_UNORM_S8_UINT, 1, 1,
                                             D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        const D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
        ComPtr<ID3D12DescriptorHeap> heap, dsvHeap;
        ComPtr<ID3D12Resource> color, depth, readback;
        if (FAILED(drawDevice->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) ||
            FAILED(drawDevice->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap))) ||
            FAILED(drawDevice->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &colorDesc,
                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&color))) ||
            FAILED(drawDevice->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &depthDesc,
                     D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&depth))) ||
            FAILED(CreateCommittedBuffer(drawDevice.Get(), D3D12_HEAP_TYPE_READBACK,
                     D3D12_RESOURCE_STATE_COPY_DEST, static_cast<UINT64>(pitch) * size, readback))) {
            return false;
        }
        const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
        const auto dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        drawDevice->CreateRenderTargetView(color.Get(), nullptr, rtv);
        drawDevice->CreateDepthStencilView(depth.Get(), nullptr, dsv);

        auto* list = queue.List();
        list->SetGraphicsRootSignature(root);
        const FLOAT clearColor[4]{0, 0, 0, 1};
        list->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                                    1.0f, 0xFFu, 0, nullptr);
        const D3D12_VIEWPORT viewport{0, 0, static_cast<FLOAT>(size), static_cast<FLOAT>(size), 0, 1};
        const D3D12_RECT rect{0, 0, static_cast<LONG>(size), static_cast<LONG>(size)};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &rect);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->OMSetStencilRef(0x0Fu);
        if (prepass) {
            ID3D12Pageable* native = nullptr;
            if (!scarlett_pipeline::GraphicsPipelineView::TryUnwrapPageable(prepass, native) || !native)
                return false;
            list->SetPipelineState(static_cast<ID3D12PipelineState*>(native));
            list->OMSetRenderTargets(discard ? 0 : 1, discard ? nullptr : &rtv, TRUE, &dsv);
            list->DrawInstanced(3, 1, 0, 0);
            list->SetPipelineState(nativePso);
        }
        list->OMSetRenderTargets(1, &rtv, TRUE, &dsv);
        list->DrawInstanced(3, 1, 0, 0);
        auto barrier = TransitionBarrier(color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                         D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {colorDesc.Format, size, size, 1, pitch};
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = color.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (FAILED(queue.SubmitAndWait())) return false;

        void* mapped = nullptr;
        if (FAILED(readback->Map(0, nullptr, &mapped)) || !mapped) return false;
        bool ok = true;
        for (UINT y = 0; y < size && ok; ++y) {
            for (UINT x = 0; x < size; ++x) {
                const UINT actual = static_cast<const UINT*>(mapped)[y * (pitch / sizeof(UINT)) + x];
                const UINT want = discard && x >= 3 ? 0xff000000u : expected;
                if (actual != want) {
                    std::fprintf(stderr, "FAIL: %s pixel (%u,%u) expected %08X got %08X\n",
                                 caseName, x, y, want, actual);
                    ok = false;
                    break;
                }
            }
        }
        const D3D12_RANGE none{};
        readback->Unmap(0, &none);
        return ok;
    };

    // A desktop green probe passes EQUAL only where the guest prepass
    // actually wrote depth zero (PS kill) or stencil 0x0F (no PS).
    const auto vs = NativeGraphicsShader(true, false);
    const auto killVs = NativeGraphicsShader(true, false, false, 31, NativeLinkCase::Discard64);
    const auto killPs = NativeGraphicsShader(false, false, false, 31, NativeLinkCase::Discard64);
    for (const bool discard : {false, true}) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pass{};
        const auto& vertex = discard ? killVs : vs;
        pass.VS = {vertex.data(), vertex.size()};
        if (discard) pass.PS = {killPs.data(), killPs.size()};
        pass.NumRenderTargets = discard ? 0 : 1;
        pass.RTVFormats[0] = pass.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pass.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        auto& ds = pass.DepthStencilState;
        ds.DepthEnable = discard;
        ds.DepthWriteMask = discard ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        ds.StencilEnable = !discard;
        ds.StencilReadMask = ds.StencilWriteMask = 0xff;
        ds.FrontFace = ds.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
            D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
        auto& blend = pass.BlendState;
        for (auto& rt : blend.RenderTarget) {
            rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
            rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
            rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        }
        const auto rejected = [&](auto change, bool omitBlend = false) {
            auto bad = pass;
            change(bad);
            ComPtr<ID3D12PipelineState> pipeline;
            return createFrom(buildStream(nullptr, false, &bad, omitBlend), pipeline) == DXGI_ERROR_UNSUPPORTED &&
                   !pipeline;
        };
        if (!rejected([](auto& p) { p.DSVFormat = DXGI_FORMAT_UNKNOWN; }) ||
            !rejected([](auto& p) { p.DepthStencilState.DepthEnable = p.DepthStencilState.StencilEnable = FALSE; }) ||
            !rejected([](auto& p) { p.BlendState.RenderTarget[0].RenderTargetWriteMask = 1; }) ||
            !rejected([](auto& p) { p.BlendState.RenderTarget[0].BlendEnable = TRUE; }) ||
            !rejected([](auto& p) { p.BlendState.RenderTarget[0].LogicOpEnable = TRUE; }) ||
            !rejected([](auto& p) { p.BlendState.AlphaToCoverageEnable = TRUE; }) ||
            !rejected([](auto&) {}, true)) return false;
        if (!discard && (!rejected([](auto& p) { p.DSVFormat = DXGI_FORMAT_D16_UNORM; }) ||
            !rejected([](auto& p) {
                p.NumRenderTargets = 2;
                p.BlendState.IndependentBlendEnable = TRUE;
                p.BlendState.RenderTarget[1].RenderTargetWriteMask = 1;
            }))) return false;
        ComPtr<ID3D12PipelineState> prepass, probe;
        if (FAILED(createFrom(buildStream(nullptr, false, &pass), prepass)) || !prepass) return false;
        pass.VS = {vsBytes.data(), vsBytes.size()};
        pass.PS = {psBytes.data(), psBytes.size()};
        pass.NumRenderTargets = 1;
        blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_GREEN;
        ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
        ds.FrontFace = ds.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
            D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL};
        if (FAILED(createFrom(buildStream(nullptr, false, &pass), probe)) || !probe ||
            !drawAndCheck(probe.Get(), 0xff00ff00u, discard ? "discard depth" : "masked RTV stencil",
                          prepass.Get(), discard)) return false;
    }
    std::puts("PASS: zero-RTV PS discard depth, masked RTV stencil without PS, invalid pass rejection");

    // 3. Control without 0x1A: front masks apply to the back face, so the
    // EQUAL test (ref 0x0F vs stored 0xFF) fails and the clear color remains.
    {
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr = createFrom(buildStream(nullptr, false), pipeline);
        if (FAILED(hr) || !pipeline) {
            std::fprintf(stderr, "FAIL: stream-options control creation hr=0x%08lX\n", static_cast<DWORD>(hr));
            return false;
        }
        if (!drawAndCheck(pipeline.Get(), 0xff000000u, "stream-options control")) return false;
        std::puts("PASS: stream-options control fails back-face stencil test under front masks");
    }

    // 4. Back masks 0x0F/0xFF from 0x1A must map into the desktop state: the
    // same test now passes under the back read mask and PS green is written.
    {
        NativeStreamDepthStencilOptions options{};
        options.StencilReadMaskBack = 0x0Fu;
        options.StencilWriteMaskBack = 0xFFu;
        ComPtr<ID3D12PipelineState> pipeline;
        const HRESULT hr = createFrom(buildStream(&options, false), pipeline);
        if (FAILED(hr) || !pipeline) {
            std::fprintf(stderr, "FAIL: 0x1A back-mask stream hr=0x%08lX\n", static_cast<DWORD>(hr));
            return false;
        }
        if (!independentMasks) {
            std::puts("SKIP: 0x1A back-mask creation succeeded; independent-mask readback unsupported");
            return true;
        }
        if (!drawAndCheck(pipeline.Get(), 0xff00ff00u, "0x1A back-mask")) return false;
        std::puts("PASS: 0x1A back-face masks mapped and observed in stencil readback");
    }
    return true;
}

} // namespace pc_compat::test_fixtures
