#include "../integration/uma_coherency_common.h"
#include "../../core/binding/compute_pso_demand.h"
#include "c03_p05_barriers_state_oracles.h"
#include "indirect_compute_root_constants_fixture.h"
#include "mapped_texture_dma_readback_oracle.h"
#include "self_texture_copy_replay_oracle.h"

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
#include <type_traits>
#endif

// Behavioral coverage (S03 / D06 / D08): uniform quad sample mask, compute PSO
// pending fail-closed enforcement (direct & indirect), GPU producer ->
// ExecuteIndirect consumer readback, CPU-authored UMA indirect records, mixed
// XMem CPU/GPU indirect ownership, projected indirect first-touch & logical
// bounds, multi-slice D16 / D32S8 / D24S8 depth twins (with stencil preservation,
// divergent plane states, and compute-queue rejection), dual same-size
// DSV isolation, and cross-queue Compute->Direct GPU readback (formerly BugB and BugD).

namespace pc_compat::uma_coherency_test {
namespace {

// Uniform quad sample mask verification.
int RunUniformQuadSampleMask()
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::translated_gfx_detail;
    namespace cache = pc_compat::translated_shader_cache;
    using Registry = pc_compat::scarlett_pipeline::GraphicsPipelineRegistry;
    using Microsoft::WRL::ComPtr;

    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto createDevice = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    const auto serializeRoot = dll ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(dll, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3D12RootSignature> root;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    std::vector<uint8_t> vs;
    if (!createDevice || !serializeRoot ||
        FAILED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) ||
        FAILED(serializeRoot(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, nullptr)) ||
        FAILED(device->CreateRootSignature(0u, rootBlob->GetBufferPointer(),
                                         rootBlob->GetBufferSize(), IID_PPV_ARGS(&root))) ||
        !CompileTestHlsl("float4 main(uint v : SV_VertexID) : SV_Position {"
                         "return float4(float(v & 1u), float(v >> 1u), 0, 1); }",
                         "sample_mask_vs.hlsl", vs, "vs_5_0")) {
        std::puts("QUAD-MASK BLOCKED: native PSO fixture unavailable");
        return 2;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.Get();
    desc.VS = {vs.data(), vs.size()};
    desc.SampleMask = 0u;
    desc.SampleDesc = {1u, 0u};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    ComPtr<ID3D12PipelineState> baked;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> native;
    if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&baked))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                         nullptr, IID_PPV_ARGS(&native)))) {
        std::puts("QUAD-MASK BLOCKED: baked PSO or command list creation failed");
        return 2;
    }

    const auto registry = std::make_shared<Registry>();
    Registry::Registration registration;
    const void* titlePso = &registration;
    const auto plan = cache::CloneGraphicsPlanWithFixedState({}, desc, false);
    if (!plan || FAILED(registry->RegisterCreatedPipeline(titlePso, nullptr, root.Get(), root.Get(),
                                                          registration)) ||
        FAILED(registry->AttachTranslatedOverlay(titlePso, baked.Get(), root.Get(), plan))) {
        return 2;
    }
    const auto binding = registry->Find(titlePso);
    if (!binding || !binding->translatedOverlay.Slot()) {
        return 2;
    }
    binding->translatedOverlay.Slot()->SetTargetVariantFactory(
        [&](const Registry::TranslatedOverlay& base, const Registry::GraphicsTargetSignature& sig)
            -> std::shared_ptr<const Registry::TranslatedOverlay> {
            if (!sig.sampleMaskOverride || sig.sampleCount != 1u) return {};
            auto variant = std::make_shared<Registry::TranslatedOverlay>();
            auto maskedDesc = desc;
            maskedDesc.SampleMask = *sig.sampleMaskOverride;
            if (FAILED(device->CreateGraphicsPipelineState(&maskedDesc, IID_PPV_ARGS(&variant->pipeline)))) {
                return {};
            }
            variant->root = root;
            variant->plan = cache::CloneGraphicsPlanWithFixedState(*base.plan, maskedDesc, false);
            return variant;
        });

    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(native), allocator.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    const auto* vtable = GetScarlettCommandListVTable(true, true, false);
    if (!list->stream.Initialize(vtable, 64u)) return 2;
    list->pipelineRegistry = registry;
    using BindFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, const void*);
    using MaskFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT64);
    const auto bind = std::bit_cast<BindFn>(vtable[0xC8 / sizeof(FARPROC)]);
    const auto setMask = std::bit_cast<MaskFn>(vtable[0x470 / sizeof(FARPROC)]);
    bind(list.get(), titlePso);
    setMask(list.get(), UINT64_MAX);
    const auto masked = ResolveDemandedGraphicsPipeline(*list, *binding);
    if (list->graphicsRecording.Active() != binding || !masked.pipeline ||
        masked.pipeline == baked.Get() || !masked.plan || masked.plan->sampleMask != 1u ||
        ResolveDemandedGraphicsPipeline(*list, *binding, true).pipeline != masked.pipeline) {
        std::puts("FAIL: QUAD-MASK full dynamic coverage did not replace baked zero");
        return 1;
    }
    setMask(list.get(), 0x000000000000FFFFull);
    if (ResolveDemandedGraphicsPipeline(*list, *binding).pipeline != baked.Get()) {
        std::puts("FAIL: QUAD-MASK nonuniform coverage leaked the previous native override");
        return 1;
    }
    setMask(list.get(), UINT64_MAX);
    if (ResolveDemandedGraphicsPipeline(*list, *binding).pipeline != masked.pipeline) {
        std::puts("FAIL: QUAD-MASK identical effective coverage missed the variant cache");
        return 1;
    }
    bind(list.get(), titlePso);
    if (ResolveDemandedGraphicsPipeline(*list, *binding).pipeline != baked.Get() ||
        FAILED(ScarlettCommandList::Close(list.get()))) {
        std::puts("FAIL: QUAD-MASK title PSO rebind did not restore baked coverage");
        return 1;
    }
    std::puts("PASS: QUAD-MASK title state, full override, variant reuse, and baked rebind");
    return 0;
}

int RunMrtExplicitNullRtvs()
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::translated_gfx_detail;
    using namespace pc_compat::test_fixtures;
    using Microsoft::WRL::ComPtr;
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr auto color = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr auto middleFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    std::vector<uint8_t> vs, ps;
    if (!CreateOracleD3D12Device(device) || !SerializeOracleRootSignature(device.Get(), {}, root) ||
        !CompileTestHlsl("float4 main(uint i:SV_VertexID):SV_Position {"
                         "return float4(float2((i<<1)&2,i&2)*float2(2,-2)+float2(-1,1),0,1); }",
                         "mrt_hole_vs.hlsl", vs, "vs_5_0") ||
        !CompileTestHlsl("float4 main():SV_Target2 { return float4(0,1,0,1); }",
                         "mrt_hole_ps.hlsl", ps, "ps_5_0")) {
        return ReturnTestBlocked("MRT null RTV oracle needs a D3D12 device and small desktop shaders");
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.Get();
    desc.VS = {vs.data(), vs.size()};
    desc.PS = {ps.data(), ps.size()};
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc = {1u, 0u};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.BlendState.IndependentBlendEnable = TRUE;
    for (auto& rt : desc.BlendState.RenderTarget) {
        rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    }
    desc.BlendState.RenderTarget[2].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.NumRenderTargets = 3;
    desc.RTVFormats[0] = desc.RTVFormats[2] = color;
    desc.RTVFormats[1] = middleFormat;

    ComPtr<ID3D12PipelineState> pso;
    CommandQueueFixture queue;
    if (FAILED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso))) ||
        FAILED(queue.Initialize(device.Get())) || FAILED(queue.BeginRecording(pso.Get()))) {
        return ReturnTestBlocked("MRT null RTV oracle could not build the calibrated desktop PSO/list");
    }
    auto bridge = std::make_shared<Bridge>(device.Get());
    std::unique_ptr<Bridge::Heap> rtvHeap;
    constexpr D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 6u};
    if (FAILED(bridge->CreateHeap(heapDesc, {}, rtvHeap))) return kTestRcBlocked;
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const auto handle = [&](UINT slot) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{rtvHeap->CpuStart() + static_cast<SIZE_T>(slot) * step};
    };

    constexpr auto heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    constexpr auto target = Texture2DDesc(4u, 4u, color, 1u, 1u, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    std::array<ComPtr<ID3D12Resource>, 3u> rt;
    for (UINT i = 0; i < rt.size(); ++i) {
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&rt[i]))) ||
            FAILED(bridge->CreateRenderTargetView(rt[i].Get(), nullptr, handle(i)))) return kTestRcBlocked;
    }
    D3D12_RENDER_TARGET_VIEW_DESC nullDesc{middleFormat, D3D12_RTV_DIMENSION_TEXTURE2D};
    if (FAILED(bridge->CreateRenderTargetView(nullptr, &nullDesc, handle(3)))) return kTestRcBlocked;
    nullDesc.Format = color;
    if (FAILED(bridge->CreateRenderTargetView(nullptr, &nullDesc, handle(4)))) return kTestRcBlocked;

    ComPtr<ID3D12GraphicsCommandList> native(queue.List());
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(native), queue.Allocator(), false, nullptr), &ScarlettCommandList::Release);
    if (!list->stream.Initialize(GetScarlettCommandListVTable(true, true, false), 64u)) return kTestRcBlocked;
    list->descriptors = bridge;

    auto typed = pc_compat::translated_shader_cache::CloneGraphicsPlanWithFixedState({}, desc, false);
    desc.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
    auto unknown = pc_compat::translated_shader_cache::CloneGraphicsPlanWithFixedState({}, desc, false);
    if (!typed || !unknown) return kTestRcBlocked;
    const TranslatedGraphicsCommand draw{TranslatedGraphicsOperation::DrawInstanced, 3u, 1u, 0u, 0u, 0u};
    const auto bindMiddle = [&](D3D12_CPU_DESCRIPTOR_HANDLE middle) {
        const D3D12_CPU_DESCRIPTOR_HANDLE handles[]{handle(0), middle, handle(1)};
        ScarlettCommandList::SetRenderTargetsX(list.get(), 3u, handles, FALSE, nullptr);
        return SUCCEEDED(list->recordingStatus) && list->clearAttachments.count == 3u &&
               list->clearAttachments.IsExplicitNullRtv(1u) == (middle.ptr == 0u);
    };
    const auto gate = [&](const auto& plan, bool expected, const char* label) {
        TranslatedGraphicsReadyState ready{};
        const char* reason = nullptr;
        const bool accepted = PrepareTranslatedGraphicsState(*list, draw, plan, nullptr, ready, &reason);
        if (accepted == expected &&
            (expected || (reason && std::strcmp(reason, "skip=provider-rtv-format-mismatch") == 0))) return true;
        std::fprintf(stderr, "FAIL: MRT %s accepted=%d reason=%s\n", label, accepted, reason ? reason : "none");
        return false;
    };
    // Nonzero stale/mismatched slots are not silently replaced with a null.
    const D3D12_CPU_DESCRIPTOR_HANDLE uninitialized[]{handle(0), handle(5), handle(1)};
    if (SUCCEEDED(pc_compat::BindScarlettAttachments(*queue.List(), *bridge, uninitialized, nullptr,
            list->clearResources, &list->clearAttachments, nullptr, &list->attachmentScratch))) {
        std::puts("FAIL: MRT bound an uninitialized nonzero RTV slot");
        return kTestRcFail;
    }
    if (!bindMiddle({}) || !gate(*unknown, true, "UNKNOWN PSO slot") ||
        !gate(*typed, true, "explicit zero handle for typed PSO slot")) return kTestRcFail;
    Bridge::CachedClearMetadata typedNull{};
    if (!bridge->TryGetCachedClearMetadata(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, handle(3).ptr, typedNull) ||
        typedNull.resource || typedNull.format != middleFormat || !typedNull.nativeHandle.ptr) {
        std::puts("FAIL: MRT typed null RTV was not staged with its native format");
        return kTestRcFail;
    }
    if (!bindMiddle(handle(2)) || !gate(*typed, false, "mismatched real RTV") ||
        !bindMiddle(handle(4)) || !gate(*typed, false, "mismatched typed null RTV") ||
        !bindMiddle(handle(3)) || !gate(*typed, true, "matching typed null RTV")) return kTestRcFail;
    BindTranslatedOutputAndRasterState(*list, *typed);
    if (FAILED(list->recordingStatus) ||
        list->desktopGfxCache.boundRtvHandles[1].ptr != list->clearAttachments.color[1].handle.ptr) {
        std::puts("FAIL: MRT replaced a compatible typed null RTV");
        return kTestRcFail;
    }
    if (!bindMiddle({})) return kTestRcFail;
    BindTranslatedOutputAndRasterState(*list, *typed);
    if (FAILED(list->recordingStatus) || list->desktopGfxCache.boundRtvCount != 3u ||
        !list->desktopGfxCache.boundRtvHandles[1].ptr || list->desktopGfxCache.boundRtvResources[1] != nullptr ||
        list->desktopGfxCache.boundRtvResources[2] != rt[1].Get()) {
        std::puts("FAIL: MRT explicit hole shifted or invalidated a later RTV");
        return kTestRcFail;
    }
    auto* nativeList = queue.List();
    const FLOAT clear[4]{0, 0, 0, 1};
    nativeList->ClearRenderTargetView(list->desktopGfxCache.boundRtvHandles[2], clear, 0u, nullptr);
    nativeList->SetGraphicsRootSignature(root.Get());
    nativeList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    nativeList->DrawInstanced(3u, 1u, 0u, 0u);
    list->RestoreTextureStates();
    if (FAILED(queue.SubmitAndWait()) ||
        !VerifyTextureSubresourceU32(queue, rt[1].Get(), 0u, 0xff00ff00u, "MRT RT2 after zero RTV1")) {
        return kTestRcFail;
    }
    std::puts("PASS: MRT explicit/typed/UNKNOWN holes, incompatible bindings, and SV_Target2 readback");
    return kTestRcPass;
}

// Shared fixture for GPU Compute Producer -> ExecuteIndirect -> Consumer oracles.
struct IndirectComputeGpuFixture {
    using ComPtrDevice = Microsoft::WRL::ComPtr<ID3D12Device>;

    ComPtrDevice device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> prodPso;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> consPso;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> dispSig;
    D3D12_INDIRECT_ARGUMENT_DESC dispArg{};
    D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
    D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES rbHeap{
        D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC uavBufDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC rbBufDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    D3D12_COMMAND_QUEUE_DESC qd{
        D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::ComPtr<ID3D12Resource> rbBuf;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> viewHeap;
    std::shared_ptr<pc_compat::scarlett_compute::RootSignatureCatalog::Entry> rootEntry;
    std::shared_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry::Entry> psoEntry;
    UINT64 fenceVal = 0ull;

    bool Init(bool requireViewHeapAndPlan = true)
    {
        if (!CreateOracleD3D12Device(device)) {
            return false;
        }
        static constexpr char kProducerHlsl[] =
            "RWByteAddressBuffer g_args : register(u0);\n"
            "[numthreads(1,1,1)] void main() {\n"
            "  g_args.Store3(0, uint3(4u, 1u, 1u));\n"
            "}\n";
        static constexpr char kConsumerHlsl[] =
            "RWByteAddressBuffer g_out : register(u0);\n"
            "[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
            "  g_out.Store(id.x * 4u, 0xC0DE0000u + id.x * 0x1111u);\n"
            "}\n";
        std::vector<uint8_t> prodBc;
        std::vector<uint8_t> consBc;
        if (!CompileOracleCs50(kProducerHlsl, prodBc) || !CompileOracleCs50(kConsumerHlsl, consBc)) {
            return false;
        }
        D3D12_ROOT_PARAMETER uavParam{};
        uavParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        uavParam.Descriptor = {0u, 0u};
        uavParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc{1u, &uavParam, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        if (!SerializeOracleRootSignature(device.Get(), rsDesc, rootSig)) {
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC prodDesc{};
        prodDesc.pRootSignature = rootSig.Get();
        prodDesc.CS = {prodBc.data(), prodBc.size()};
        D3D12_COMPUTE_PIPELINE_STATE_DESC consDesc{};
        consDesc.pRootSignature = rootSig.Get();
        consDesc.CS = {consBc.data(), consBc.size()};
        dispArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        sigDesc = {static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS)), 1u, &dispArg, 0u};
        if (FAILED(device->CreateComputePipelineState(&prodDesc, IID_PPV_ARGS(&prodPso))) ||
            FAILED(device->CreateComputePipelineState(&consDesc, IID_PPV_ARGS(&consPso))) ||
            FAILED(device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&dispSig))) ||
            FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbBufDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbBuf))) ||
            FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&alloc))) ||
            FAILED(device->CreateCommandList(0u, qd.Type, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return false;
        }
        if (requireViewHeapAndPlan) {
            D3D12_DESCRIPTOR_HEAP_DESC viewHeapDesc{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1u,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            if (FAILED(device->CreateDescriptorHeap(&viewHeapDesc, IID_PPV_ARGS(&viewHeap)))) {
                return false;
            }
            rootEntry = std::make_shared<pc_compat::scarlett_compute::RootSignatureCatalog::Entry>();
            rootEntry->root = rootSig;
            rootEntry->params.resize(1u);
            rootEntry->params[0].type = D3D12_ROOT_PARAMETER_TYPE_UAV;
            auto plan = std::make_shared<pc_compat::translated_shader_cache::TranslatedComputePlan>();
            plan->rootDescriptors.push_back({0u, 0u, D3D12_ROOT_PARAMETER_TYPE_UAV, false});
            psoEntry = std::make_shared<pc_compat::scarlett_compute::ComputePipelineRegistry::Entry>();
            psoEntry->pipeline = consPso;
            psoEntry->root = rootSig;
            psoEntry->translatedRoot = rootSig;
            psoEntry->translatedPlan = std::move(plan);
            pc_compat::d3d12_internal::RegisterCommandSignatureMeta(dispSig.Get(), sigDesc);
        }
        return true;
    }

    bool SignalAndWait() noexcept
    {
        ++fenceVal;
        return SUCCEEDED(queue->Signal(fence.Get(), fenceVal)) &&
            SUCCEEDED(fence->SetEventOnCompletion(fenceVal, nullptr));
    }
};

// Historical ID: BUG-B Part 1 (direct DispatchX and indirect ExecuteIndirectX pending compute PSO fail-closed).
int RunComputePsoPendingFailClosed()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    ComPtr<ID3D12Device> device;
    if (!CreateOracleD3D12Device(device)) {
        return ReturnTestBlocked("BUG-B pending PSO: D3D12 device unavailable");
    }

    // 1. Direct DispatchX and indirect ExecuteIndirectX MUST fail closed (poison list)
    //    when a bound compute PSO is pending/unavailable instead of silently dropping work.
    {
        ComPtr<ID3D12CommandAllocator> allocDirect;
        ComPtr<ID3D12CommandAllocator> allocIndirect;
        ComPtr<ID3D12GraphicsCommandList> nativeDirect;
        ComPtr<ID3D12GraphicsCommandList> nativeIndirect;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocDirect))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocIndirect))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocDirect.Get(),
                nullptr, IID_PPV_ARGS(&nativeDirect))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocIndirect.Get(),
                nullptr, IID_PPV_ARGS(&nativeIndirect)))) {
            std::puts("BUG-B BLOCKED: command list creation failed");
            return 2;
        }
        const auto* const vtable = GetScarlettCommandListVTable(false, true, false);
        auto computeReg = std::make_shared<scarlett_compute::ComputePipelineRegistry>();
        auto pendingEntry = std::make_shared<scarlett_compute::ComputePipelineRegistry::Entry>();
        pendingEntry->pendingTranslation = true;
        int dummyTitlePso = 0;
        (void)computeReg->Register(&dummyTitlePso, pendingEntry);

        // 1a. Direct DispatchX fail-closed
        {
            std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
                new ScarlettCommandList(std::move(nativeDirect), allocDirect.Get(), false, nullptr),
                &ScarlettCommandList::Release);
            if (!list->stream.Initialize(vtable, 64u)) {
                std::puts("BUG-B BLOCKED: direct list stream init failed");
                return 2;
            }
            list->computeRegistry = computeReg;
            // A recycled title address cannot redirect the recorded
            // request. Finish its original job with a real failure on
            // promotion, then exercise the unbacked entry separately.
            auto old = std::make_shared<scarlett_compute::ComputePipelineRegistry::Entry>();
            old->pendingTranslation = true;
            old->pending = std::make_shared<scarlett_compute::ComputePipelineRegistry::Pending>();
            unsigned promotions = 0;
            old->pending->promote = [job = old->pending.get(), &promotions] {
                ++promotions;
                job->status = DXGI_ERROR_UNSUPPORTED;
                job->done.store(true, std::memory_order_release);
                job->done.notify_all();
            };
            list->computeRecording.BindComputePipeline(old, &dummyTitlePso);
            if (ResolveDemandedComputePipeline(*list) != DXGI_ERROR_UNSUPPORTED ||
                ResolveDemandedComputePipeline(*list) != DXGI_ERROR_UNSUPPORTED || promotions != 1u ||
                computeReg->Find(&dummyTitlePso) != pendingEntry) return 1;
            list->computeRecording.BindComputePipeline(pendingEntry, &dummyTitlePso);
            using DispatchFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT, UINT, UINT);
            const auto dispatch = std::bit_cast<DispatchFn>(vtable[0x70u / sizeof(FARPROC)]);
            dispatch(list.get(), 1u, 1u, 1u);
            const HRESULT closeHr = ScarlettCommandList::Close(list.get());
            if (SUCCEEDED(list->recordingStatus) || SUCCEEDED(closeHr)) {
                std::printf("FAIL: BUG-B direct DispatchX with pending compute PSO did not fail closed (status=0x%08lX close=0x%08lX)\n",
                    static_cast<unsigned long>(list->recordingStatus), static_cast<unsigned long>(closeHr));
                return 1;
            }
        }

        // 1b. Indirect ExecuteIndirectX fail-closed
        {
            D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
            argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
            sigDesc.ByteStride = static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS));
            sigDesc.NumArgumentDescs = 1u;
            sigDesc.pArgumentDescs = &argDesc;
            ComPtr<ID3D12CommandSignature> cmdSig;
            if (FAILED(device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&cmdSig))) || !cmdSig) {
                std::puts("BUG-B BLOCKED: dispatch command signature creation failed");
                return 2;
            }
            RegisterCommandSignatureMeta(cmdSig.Get(), sigDesc);

            D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT,
                D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC argBufDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 256ull, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> argBuf;
            if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &argBufDesc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&argBuf))) || !argBuf) {
                std::puts("BUG-B BLOCKED: indirect arg buffer creation failed");
                return 2;
            }

            std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
                new ScarlettCommandList(std::move(nativeIndirect), allocIndirect.Get(), false, nullptr),
                &ScarlettCommandList::Release);
            if (!list->stream.Initialize(vtable, 64u)) {
                std::puts("BUG-B BLOCKED: indirect list stream init failed");
                return 2;
            }
            list->computeRegistry = computeReg;
            list->computeRecording.BindComputePipeline(pendingEntry, &dummyTitlePso);
            const bool recorded = list->TryRecordTranslatedExecuteIndirect(
                cmdSig.Get(), 1u, argBuf.Get(), 0ull, nullptr, 0ull);
            const HRESULT closeHr = ScarlettCommandList::Close(list.get());
            if (recorded || SUCCEEDED(list->recordingStatus) || SUCCEEDED(closeHr)) {
                std::printf("FAIL: BUG-B indirect ExecuteIndirectX with pending compute PSO did not fail closed (rec=%u status=0x%08lX close=0x%08lX)\n",
                    recorded ? 1u : 0u, static_cast<unsigned long>(list->recordingStatus),
                    static_cast<unsigned long>(closeHr));
                return 1;
            }
        }
    }

    std::puts("PASS: compute pending PSO fail-closed (direct DispatchX + indirect ExecuteIndirectX)");
    return kTestRcPass;
}

// Historical ID: BUG-B Part 2a+2b (GPU producer -> ExecuteIndirect consumer and CPU-authored UMA indirect records).
int RunIndirectGpuProducerAndCpuUmaRecords()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    IndirectComputeGpuFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("BUG-B indirect GPU producer/CPU UMA fixture init failed");
    }
    ComPtr<ID3D12Resource> argBuf;
    ComPtr<ID3D12Resource> outBuf;
    if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &fx.uavBufDesc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&argBuf))) ||
        FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &fx.uavBufDesc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&outBuf)))) {
        return ReturnTestBlocked("BUG-B indirect GPU buffer setup failed");
    }

    fx.list->SetComputeRootSignature(fx.rootSig.Get());
    fx.list->SetPipelineState(fx.prodPso.Get());
    fx.list->SetComputeRootUnorderedAccessView(0u, argBuf->GetGPUVirtualAddress());
    fx.list->Dispatch(1u, 1u, 1u);

    D3D12_RESOURCE_BARRIER toIndirect{};
    toIndirect.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toIndirect.Transition = {argBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
    fx.list->ResourceBarrier(1u, &toIndirect);

    fx.list->SetPipelineState(fx.consPso.Get());
    fx.list->SetComputeRootUnorderedAccessView(0u, outBuf->GetGPUVirtualAddress());
    fx.list->ExecuteIndirect(fx.dispSig.Get(), 1u, argBuf.Get(), 0ull, nullptr, 0ull);

    D3D12_RESOURCE_BARRIER toCopy{};
    toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCopy.Transition = {outBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    fx.list->ResourceBarrier(1u, &toCopy);
    fx.list->CopyBufferRegion(fx.rbBuf.Get(), 0ull, outBuf.Get(), 0ull, 16ull);
    if (FAILED(fx.list->Close())) {
        return ReturnTestBlocked("BUG-B GPU command list Close failed");
    }
    ID3D12CommandList* lists[]{fx.list.Get()};
    fx.queue->ExecuteCommandLists(1u, lists);
    if (!fx.SignalAndWait()) {
        return ReturnTestBlocked("BUG-B GPU fence wait failed");
    }
    void* mapped = nullptr;
    const D3D12_RANGE rdRange{0u, 16u};
    const D3D12_RANGE noWrite{0u, 0u};
    if (FAILED(fx.rbBuf->Map(0u, &rdRange, &mapped)) || !mapped) {
        return ReturnTestBlocked("BUG-B GPU readback Map failed");
    }
    const auto* words = static_cast<const uint32_t*>(mapped);
    const bool ok = (words[0] == 0xC0DE0000u && words[1] == 0xC0DE1111u &&
                     words[2] == 0xC0DE2222u && words[3] == 0xC0DE3333u);
    fx.rbBuf->Unmap(0u, &noWrite);
    if (!ok) {
        std::puts("FAIL: BUG-B producer->ExecuteIndirect->consumer GPU readback mismatch");
        return kTestRcFail;
    }

    // The fixed 2x12-byte argument span straddles a UMA page. The two
    // submit-time dispatches write disjoint X and Y arms; the record-time
    // arguments would instead touch additional X and Z slots.
    constexpr UINT64 argBytes = 8ull * 1024ull * 1024ull;
    constexpr UINT64 argOffset = 65536ull - sizeof(D3D12_DISPATCH_ARGUMENTS);
    constexpr D3D12_DISPATCH_ARGUMENTS recordArgs[]{{3u, 1u, 1u}, {1u, 1u, 2u}};
    constexpr D3D12_DISPATCH_ARGUMENTS submitArgs[]{{2u, 1u, 1u}, {1u, 7u, 1u}};
    static_assert(sizeof(recordArgs) == 24u && sizeof(submitArgs) == sizeof(recordArgs));
    constexpr UINT firstSlot = 1u, secondSlot = 24u, oldXSlot = 2u, oldZSlot = 32u;
    constexpr UINT sentinel = 0xC0DE0000u;
    static constexpr char kSnapshotConsumerHlsl[] =
        "RWByteAddressBuffer g_out : register(u0);\n"
        "[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
        "  uint slot = id.x + 4u * id.y + 32u * id.z;\n"
        "  if (slot != 0u) g_out.Store(slot * 4u, 0xC0DE0000u + slot * 0x1111u);\n"
        "}\n";
    std::vector<uint8_t> snapshotBc;
    if (!CompileOracleCs50(kSnapshotConsumerHlsl, snapshotBc)) {
        return ReturnTestBlocked("BUG-B snapshot consumer shader unavailable");
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC snapshotDesc{};
    snapshotDesc.pRootSignature = fx.rootSig.Get();
    snapshotDesc.CS = {snapshotBc.data(), snapshotBc.size()};
    ComPtr<ID3D12PipelineState> snapshotPso;
    if (FAILED(fx.device->CreateComputePipelineState(&snapshotDesc, IID_PPV_ARGS(&snapshotPso)))) {
        return ReturnTestBlocked("BUG-B snapshot consumer pipeline unavailable");
    }
    fx.psoEntry->pipeline = snapshotPso;
    alignas(16) std::array<uint8_t, 256u> outputBacking{};
    ScopedVirtualMem cpuBacking;
    if (!cpuBacking.Allocate(argBytes)) return kTestRcBlocked;
    auto* const cpuArguments = static_cast<uint8_t*>(cpuBacking.ptr) + argOffset;
    std::memcpy(cpuArguments, recordArgs, sizeof(recordArgs));

    auto cpuArgDesc = fx.uavBufDesc;
    cpuArgDesc.Width = argBytes;
    ComPtr<ID3D12Resource> cpuArgs;
    ComPtr<ID3D12Resource> translatedOut;
    ComPtr<ID3D12CommandAllocator> translatedAlloc;
    ComPtr<ID3D12GraphicsCommandList> nativeTranslated;
    if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &cpuArgDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&cpuArgs))) ||
        FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &fx.uavBufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&translatedOut))) ||
        FAILED(fx.device->CreateCommandAllocator(fx.qd.Type, IID_PPV_ARGS(&translatedAlloc))) ||
        FAILED(fx.device->CreateCommandList(0u, fx.qd.Type, translatedAlloc.Get(), nullptr,
            IID_PPV_ARGS(&nativeTranslated)))) {
        return ReturnTestBlocked("BUG-B translated indirect UMA setup failed");
    }
    ScopedUmaResourceHygiene cleanup({cpuArgs.Get(), translatedOut.Get()});
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> translated(
        new ScarlettCommandList(std::move(nativeTranslated), translatedAlloc.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    if (!translated->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return kTestRcBlocked;
    translated->activeDesktopDescriptorHeaps[0] = fx.viewHeap.Get();
    translated->activeDesktopDescriptorHeapCount = 1u;
    translated->resourceRegistry = ScarlettResourceAddressRegistry::Create();
    const auto outputVa = reinterpret_cast<UINT64>(outputBacking.data());
    auto cpuArgsReg = translated->resourceRegistry->Register(
        reinterpret_cast<UINT64>(cpuBacking.ptr), argBytes, cpuArgs.Get());
    auto outputReg = translated->resourceRegistry->Register(outputVa, outputBacking.size(), translatedOut.Get());
    if (!cpuArgsReg.Valid() || !outputReg.Valid()) return kTestRcBlocked;

    ID3D12GraphicsCommandList* const native = translated->desktop.Get();
    ID3D12Resource* const copyOperands[]{outBuf.Get(), translatedOut.Get(), fx.rbBuf.Get()};
    if (FAILED(cmdlist_core_detail::RetainTransferResourcesDedup(*translated, copyOperands))) {
        return ReturnTestBlocked("BUG-B failed to retain snapshot copy operands");
    }
    // The preceding, retired native batch proved outBuf[0] is the sentinel.
    D3D12_RESOURCE_BARRIER seed = toCopy;
    seed.Transition = {translatedOut.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    native->ResourceBarrier(1u, &seed);
    for (const UINT slot : {firstSlot, secondSlot, oldXSlot, oldZSlot}) {
        native->CopyBufferRegion(translatedOut.Get(), slot * sizeof(UINT), outBuf.Get(), 0ull, sizeof(UINT));
    }
    std::swap(seed.Transition.StateBefore, seed.Transition.StateAfter);
    native->ResourceBarrier(1u, &seed);

    const UINT64 generation = translated->recordingGeneration;
    unsigned dispatchesObserved = 0;
    fx.psoEntry->firstDispatch = std::make_shared<pc_compat::scarlett_compute::ComputePipelineRegistry::FirstDispatch>();
    fx.psoEntry->firstDispatch->note = [&dispatchesObserved]() noexcept { ++dispatchesObserved; };
    translated->computeRecording.BindComputeRootSignature(fx.rootSig.Get(), fx.rootEntry);
    translated->computeRecording.BindComputePipeline(fx.psoEntry, snapshotPso.Get());
    if (dispatchesObserved) return kTestRcFail;
    translated->computeRecording.StageRootUav(0u, outputVa);
    if (!translated->TryRecordTranslatedExecuteIndirect(fx.dispSig.Get(), 2u, cpuArgs.Get(), argOffset, nullptr, 0ull) ||
        !translated->indirectClampScratch || FAILED(translated->recordingStatus)) {
        std::puts("FAIL: BUG-B translated indirect UMA recording failed");
        return kTestRcFail;
    }

    if (dispatchesObserved != 1u || ResolveDemandedComputePipeline(*translated) != S_OK ||
        dispatchesObserved != 1u) return kTestRcFail;
    toCopy.Transition.pResource = translatedOut.Get();
    native->ResourceBarrier(1u, &toCopy);
    constexpr UINT64 outputBytes = (oldZSlot + 1u) * sizeof(UINT);
    constexpr UINT64 inputReadbackOffset = 144u;
    static_assert(outputBytes <= inputReadbackOffset && inputReadbackOffset + sizeof(submitArgs) <= 256u);
    native->CopyBufferRegion(fx.rbBuf.Get(), 0ull, translatedOut.Get(), 0ull, outputBytes);
    native->CopyBufferRegion(fx.rbBuf.Get(), inputReadbackOffset, cpuArgs.Get(), argOffset, sizeof(submitArgs));
    cmdlist_core_detail::MarkListDirty(translated.get(), cmdlist_core_detail::kDirtyNativeSegmentWork);
    if (FAILED(ScarlettCommandList::Close(translated.get()))) return kTestRcBlocked;
    if (generation == 0ull || generation != translated->recordingGeneration ||
        !translated->resourceRegistry->IsNativeBindingCurrent(cpuArgs.Get(), cpuArgsReg.Token())) {
        std::puts("FAIL: BUG-B snapshot no longer belongs to the recorded list and argument binding");
        return kTestRcFail;
    }
    std::memcpy(cpuArguments, submitArgs, sizeof(submitArgs));

    std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> queue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u, fx.qd.Type, fx.queue, {}},
        &ScarlettCommandQueue::Release);
    const UINT64 before = queue->submission.LastSignaledValueSnapshot();
    void* const submitted[]{translated.get()};
    ScarlettCommandQueue::ExecuteCommandListsX(queue.get(), 1u, submitted, 0ull, 0u);
    if (auto* lane = queue_sync_detail::OrderedAsyncSubmitLane::Instance();
        lane && FAILED(lane->FlushQueue(queue.get(), /*eraseAfter=*/false))) {
        return ReturnTestBlocked("BUG-B snapshot ordered submission did not drain");
    }
    const UINT64 completion = queue->submission.LastSignaledValueSnapshot();
    if (completion <= before || FAILED(queue->dependencyFailure.load(std::memory_order_acquire))) {
        std::puts("FAIL: BUG-B snapshot batch was not submitted");
        return kTestRcFail;
    }
    if (FAILED(queue->submission.WaitForCompletion(completion))) {
        return ReturnTestBlocked("BUG-B snapshot batch did not retire");
    }
    const D3D12_RANGE translatedReadRange{0u, inputReadbackOffset + sizeof(submitArgs)};
    if (FAILED(fx.rbBuf->Map(0u, &translatedReadRange, &mapped)) || !mapped) return kTestRcBlocked;
    const auto* translatedWords = static_cast<const uint32_t*>(mapped);
    const uint32_t first = translatedWords[firstSlot], second = translatedWords[secondSlot];
    const uint32_t oldX = translatedWords[oldXSlot], oldZ = translatedWords[oldZSlot];
    std::array<D3D12_DISPATCH_ARGUMENTS, 2u> gpuRecords{};
    std::memcpy(gpuRecords.data(), static_cast<const uint8_t*>(mapped) + inputReadbackOffset, sizeof(submitArgs));
    fx.rbBuf->Unmap(0u, &noWrite);
    if (std::memcmp(gpuRecords.data(), submitArgs, sizeof(submitArgs)) != 0 ||
        first != sentinel + firstSlot * 0x1111u || second != sentinel + secondSlot * 0x1111u ||
        oldX != sentinel || oldZ != sentinel) {
        std::printf("FAIL: BUG-B submit-time UMA snapshot outputs %08x/%08x old-X/Z %08x/%08x\n",
                    first, second, oldX, oldZ);
        return kTestRcFail;
    }
    std::puts("PASS: GPU producer and two disjoint ExecuteIndirect dispatches use post-Close CPU UMA bytes");
    return kTestRcPass;
}

// Historical ID: BUG-B Part 2c (mixed CPU/GPU indirect argument and count ownership on split XMem pages).
int RunIndirectMixedXmemOwnership()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    HMODULE xmem = AcquirePinnedXMemModuleForTest();
    if (!xmem) {
        return ReturnTestSkip("mixed indirect CPU/GPU ownership (xmem.dll unavailable)");
    }
    IndirectComputeGpuFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("mixed indirect XMem fixture init failed");
    }

    constexpr D3D12_DISPATCH_ARGUMENTS cpuRecords[]{{2u, 1u, 1u}, {7u, 1u, 1u}};
    constexpr UINT64 outputBytes = 7u * sizeof(uint32_t);
    alignas(16) std::array<uint8_t, 256u> outputBacking{};
    const auto outputVa = reinterpret_cast<UINT64>(outputBacking.data());

    struct MixedXMem {
        uint8_t* base = nullptr;
        bool split = false;
        ~MixedXMem()
        {
            if (split) {
                VirtualFree(base, 65536u, MEM_RELEASE | 2u);
                VirtualFree(base + 65536u, 65536u, MEM_RELEASE | 2u);
                VirtualFree(base, 131072u, MEM_RELEASE | 1u);
            }
            if (base) VirtualFree(base, 0u, MEM_RELEASE);
        }
    } memory{};
    const auto xmemAlloc = reinterpret_cast<XMemVirtualAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    constexpr UINT64 page = 65536u;
    constexpr UINT64 cpuArgOffset = page - sizeof(cpuRecords);
    constexpr UINT64 cpuCountOffset = 128u;
    constexpr UINT64 gpuArgOffset = page + 64u;
    constexpr UINT64 gpuCountOffset = page + 128u;
    if (!xmemAlloc) return kTestRcBlocked;
    memory.base = static_cast<uint8_t*>(xmemAlloc(nullptr, 2u * page, MEM_RESERVE | 0x40000u, 3ull, PAGE_NOACCESS));
    if (!memory.base || !VirtualFree(memory.base, page, MEM_RELEASE | 2u)) return kTestRcBlocked;
    memory.split = true;
    constexpr DWORD replace = MEM_RESERVE | MEM_COMMIT | 0x4000u;
    if (xmemAlloc(memory.base, page, replace, 3ull, PAGE_READWRITE | 0x1000u) != memory.base ||
        xmemAlloc(memory.base + page, page, replace, 3ull, PAGE_READWRITE | 0x2000u) != memory.base + page) {
        return ReturnTestBlocked("BUG-B split XMem indirect backing unavailable");
    }
    constexpr uint32_t cpuCount = 1u;
    constexpr D3D12_DISPATCH_ARGUMENTS staleGpuArgs{32u, 1u, 1u};
    std::memcpy(memory.base + cpuArgOffset, cpuRecords, sizeof(cpuRecords));
    std::memcpy(memory.base + cpuCountOffset, &cpuCount, sizeof(cpuCount));
    std::memcpy(memory.base + gpuArgOffset, &staleGpuArgs, sizeof(staleGpuArgs));

    auto mixedDesc = fx.uavBufDesc;
    mixedDesc.Width = 2u * page;
    ComPtr<ID3D12Resource> mixed;
    ComPtr<ID3D12Resource> mixedOut;
    ComPtr<ID3D12CommandAllocator> translatedAlloc;
    if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &mixedDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&mixed))) ||
        FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &fx.uavBufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&mixedOut))) ||
        FAILED(fx.device->CreateCommandAllocator(fx.qd.Type, IID_PPV_ARGS(&translatedAlloc)))) {
        return kTestRcBlocked;
    }
    ScopedUmaResourceHygiene mixedCleanup({mixed.Get(), mixedOut.Get()});

    // The producer commits the RW records before the translated list is submitted.
    // The tracker knows the first GPU record but only sees an epoch for the count.
    D3D12_RESOURCE_BARRIER mixedBarrier{};
    mixedBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    mixedBarrier.Transition = {mixed.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    fx.list->SetPipelineState(fx.prodPso.Get());
    fx.list->ResourceBarrier(1u, &mixedBarrier);
    fx.list->SetComputeRootSignature(fx.rootSig.Get());
    fx.list->SetComputeRootUnorderedAccessView(0u, mixed->GetGPUVirtualAddress() + gpuArgOffset);
    fx.list->Dispatch(1u, 1u, 1u);
    fx.list->SetComputeRootUnorderedAccessView(0u, mixed->GetGPUVirtualAddress() + gpuCountOffset);
    fx.list->Dispatch(1u, 1u, 1u);
    std::swap(mixedBarrier.Transition.StateBefore, mixedBarrier.Transition.StateAfter);
    fx.list->ResourceBarrier(1u, &mixedBarrier);
    if (FAILED(fx.list->Close())) return kTestRcBlocked;
    ID3D12CommandList* lists[]{fx.list.Get()};
    fx.queue->ExecuteCommandLists(1u, lists);
    if (!fx.SignalAndWait()) return kTestRcBlocked;

    const auto mixedVa = reinterpret_cast<UINT64>(memory.base);
    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.RegisterNativeTitleSpan(mixed.Get(), mixedVa, mixedDesc.Width);
    tracker.MarkWritten(mixed.Get(), gpuArgOffset, gpuArgOffset + sizeof(D3D12_DISPATCH_ARGUMENTS));
    tracker.AdvanceWriteEpoch(mixed.Get());
    ComPtr<ID3D12GraphicsCommandList> nativeMixed;
    if (FAILED(fx.device->CreateCommandList(0u, fx.qd.Type, translatedAlloc.Get(),
            nullptr, IID_PPV_ARGS(&nativeMixed)))) return kTestRcBlocked;
    auto mixedList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>(
        new ScarlettCommandList(std::move(nativeMixed), translatedAlloc.Get(), false, nullptr), &ScarlettCommandList::Release);
    if (!mixedList->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return kTestRcBlocked;
    mixedList->activeDesktopDescriptorHeaps[0] = fx.viewHeap.Get();
    mixedList->activeDesktopDescriptorHeapCount = 1u;
    mixedList->resourceRegistry = ScarlettResourceAddressRegistry::Create();
    auto mixedReg = mixedList->resourceRegistry->Register(mixedVa, mixedDesc.Width, mixed.Get());
    auto mixedOutReg = mixedList->resourceRegistry->Register(outputVa, outputBacking.size(), mixedOut.Get());
    if (!mixedReg.Valid() || !mixedOutReg.Valid()) return kTestRcBlocked;
    mixedList->computeRecording.BindComputeRootSignature(fx.rootSig.Get(), fx.rootEntry);
    mixedList->computeRecording.BindComputePipeline(fx.psoEntry, fx.consPso.Get());
    mixedList->computeRecording.StageRootUav(0u, outputVa);
    if (!mixedList->TryRecordTranslatedExecuteIndirect(fx.dispSig.Get(), 2u, mixed.Get(), cpuArgOffset, mixed.Get(), gpuCountOffset) ||
        !mixedList->TryRecordTranslatedExecuteIndirect(fx.dispSig.Get(), 1u, mixed.Get(), gpuArgOffset, mixed.Get(), cpuCountOffset)) {
        std::puts("FAIL: mixed indirect argument/count recording failed");
        return kTestRcFail;
    }

    auto* const desktopMixed = mixedList->desktop.Get();
    D3D12_RESOURCE_BARRIER toCopy{};
    toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCopy.Transition = {mixedOut.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    desktopMixed->ResourceBarrier(1u, &toCopy);
    desktopMixed->CopyBufferRegion(fx.rbBuf.Get(), 0ull, mixedOut.Get(), 0ull, outputBytes);
    desktopMixed->CopyBufferRegion(fx.rbBuf.Get(), 64u, mixed.Get(), cpuArgOffset, sizeof(cpuRecords));
    desktopMixed->CopyBufferRegion(fx.rbBuf.Get(), 88u, mixed.Get(), cpuCountOffset, sizeof(cpuCount));
    desktopMixed->CopyBufferRegion(fx.rbBuf.Get(), 92u, mixed.Get(), gpuArgOffset, sizeof(D3D12_DISPATCH_ARGUMENTS));
    desktopMixed->CopyBufferRegion(fx.rbBuf.Get(), 104u, mixed.Get(), gpuCountOffset, sizeof(cpuCount));
    if (FAILED(ScarlettCommandList::Close(mixedList.get()))) return kTestRcBlocked;
    UmaBufferPrologueUpload mixedPrologue{};
    const UmaSubmittedListKey mixedKey{mixedList.get(), mixedList->bindingIdentity};
    const HRESULT submitHr = PrepareTestUmaPrologueForLists(fx.device.Get(), fx.qd.Type,
        std::span(&mixedKey, 1u), mixedPrologue);
    if (FAILED(submitHr)) return kTestRcBlocked;
    ID3D12CommandList* const mixedBatch[]{mixedPrologue.list.Get(), desktopMixed};
    const bool hasPrologue = mixedPrologue.list != nullptr;
    fx.queue->ExecuteCommandLists(hasPrologue ? 2u : 1u, mixedBatch + (hasPrologue ? 0u : 1u));
    FinishUmaBufferPrologueUpload(mixedPrologue, /*nativeExecuted=*/true);
    if (!fx.SignalAndWait()) return kTestRcBlocked;
    void* mapped = nullptr;
    const D3D12_RANGE mixedReadRange{0u, 108u};
    const D3D12_RANGE noWrite{0u, 0u};
    if (FAILED(fx.rbBuf->Map(0u, &mixedReadRange, &mapped)) || !mapped) return kTestRcBlocked;
    const auto* mixedWords = static_cast<const uint32_t*>(mapped);
    const bool cpuLanded = std::memcmp(mixedWords + 16u, cpuRecords, sizeof(cpuRecords)) == 0 && mixedWords[22] == cpuCount;
    const bool gpuPreserved = mixedWords[23] == 4u && mixedWords[24] == 1u && mixedWords[25] == 1u && mixedWords[26] == 4u;
    const bool dispatched = mixedWords[6] == 0xC0DE6666u;
    fx.rbBuf->Unmap(0u, &noWrite);
    if (!cpuLanded || !gpuPreserved || !dispatched) {
        std::printf("FAIL: mixed indirect ownership (cpu=%u gpu=%u dispatch=%u prologue=%u)\n",
            cpuLanded ? 1u : 0u, gpuPreserved ? 1u : 0u, dispatched ? 1u : 0u, hasPrologue ? 1u : 0u);
        return kTestRcFail;
    }
    std::puts("PASS: mixed CPU/GPU indirect argument and count ownership");
    return kTestRcPass;
}

// Historical ID: BUG-B Part 2d (projected indirect argument/count first touch, GPU dispatch, and logical bounds).
int RunIndirectProjectedBoundsAndFirstTouch()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;

    IndirectComputeGpuFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("projected indirect bounds fixture init failed");
    }

    constexpr UINT64 outputBytes = 7u * sizeof(uint32_t);
    constexpr UINT64 argOrigin = 64ull;
    constexpr UINT64 countOrigin = 160ull;
    constexpr UINT64 argGuestOffset = 4ull;
    constexpr UINT64 countGuestOffset = 12ull;
    constexpr D3D12_DISPATCH_ARGUMENTS projectedRecords[]{{3u, 1u, 1u}, {7u, 1u, 1u}};
    constexpr UINT32 projectedCount = 1u;
    constexpr UINT64 argWindowBytes = argGuestOffset + sizeof(projectedRecords);
    constexpr UINT64 countWindowBytes = countGuestOffset + sizeof(projectedCount);

    ComPtr<ID3D12Resource> sharedArgs, initialData;
    const D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    std::array<ComPtr<ID3D12Resource>, 2u> projectedOut;
    if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &fx.uavBufDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&sharedArgs))) ||
        FAILED(fx.device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &fx.rbBufDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&initialData)))) {
        return kTestRcBlocked;
    }
    for (auto& output : projectedOut) {
        if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &fx.uavBufDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&output)))) {
            return kTestRcBlocked;
        }
    }
    ScopedUmaResourceHygiene projectedCleanup({sharedArgs.Get(), projectedOut[0].Get(), projectedOut[1].Get()});

    constexpr D3D12_DISPATCH_ARGUMENTS unprojectedRecord{1u, 1u, 2u};
    std::array<std::byte, 256u> initialBytes{};
    std::memcpy(initialBytes.data() + argGuestOffset, &unprojectedRecord, sizeof(unprojectedRecord));
    std::memcpy(initialBytes.data() + argOrigin + argGuestOffset, projectedRecords, sizeof(projectedRecords));
    std::memcpy(initialBytes.data() + countOrigin + countGuestOffset, &projectedCount, sizeof(projectedCount));
    void* mapped = nullptr;
    const D3D12_RANGE noWrite{0u, 0u};
    if (FAILED(initialData->Map(0u, &noWrite, &mapped)) || !mapped) return kTestRcBlocked;
    std::memcpy(mapped, initialBytes.data(), initialBytes.size());
    initialData->Unmap(0u, nullptr);
    fx.list->CopyBufferRegion(sharedArgs.Get(), 0ull, initialData.Get(), 0ull, initialBytes.size());
    for (const auto& output : projectedOut) {
        fx.list->CopyBufferRegion(output.Get(), 0ull, initialData.Get(), 192ull, outputBytes);
    }
    if (FAILED(fx.list->Close())) return kTestRcBlocked;
    ID3D12CommandList* lists[]{fx.list.Get()};
    fx.queue->ExecuteCommandLists(1u, lists);
    if (!fx.SignalAndWait()) return kTestRcBlocked;
    auto& tracker = GpuWrittenResourceTracker::Instance();
    tracker.ForgetResource(sharedArgs.Get());
    tracker.MarkWritten(sharedArgs.Get(), 0ull, initialBytes.size());
    tracker.AdvanceWriteEpoch(sharedArgs.Get());

    ScopedVirtualMem titlePages;
    if (!titlePages.Allocate(65536u, MEM_RESERVE, PAGE_NOACCESS)) return kTestRcBlocked;
    const auto titleBase = reinterpret_cast<UINT64>(titlePages.ptr);
    auto registry = ScarlettResourceAddressRegistry::Create();
    struct LazyWindow { ID3D12Resource* native; UINT64 origin; };
    LazyWindow lazyArgs{sharedArgs.Get(), argOrigin};
    LazyWindow lazyCount{sharedArgs.Get(), countOrigin};
    const auto createLazyWindow = [&](UINT64 title, UINT64 bytes, LazyWindow& window,
                                       ComPtr<ID3D12Resource>& out) {
        ScarlettResourceLazySpec spec{};
        spec.desktopDevice = fx.device.Get();
        spec.nativeDesc = fx.uavBufDesc;
        spec.nativeDesc.Width = bytes;
        spec.plannedHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        spec.mayMaterializeProjectedBuffer = true;
        spec.ctx = &window;
        spec.fn = [](void* ctx, ScarlettResource&, ScarlettResourceMaterialization& result) noexcept {
            const auto& projection = *static_cast<const LazyWindow*>(ctx);
            result.native = projection.native;
            result.nativeBufferOrigin = projection.origin;
            return S_OK;
        };
        return SUCCEEDED(ScarlettResource::CreateLazy(spec, title, 64ull, true,
            IID_PPV_ARGS(&out), registry, &spec.nativeDesc));
    };
    using CompatList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
    const auto makeProjectedList = [&](UINT64 outTitle) -> CompatList {
        CompatList compat(nullptr, &ScarlettCommandList::Release);
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> desktop;
        if (FAILED(fx.device->CreateCommandAllocator(fx.qd.Type, IID_PPV_ARGS(&allocator))) ||
            FAILED(fx.device->CreateCommandList(0u, fx.qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&desktop)))) return compat;
        compat.reset(new ScarlettCommandList(std::move(desktop), allocator.Get(), false, nullptr));
        if (!compat->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) {
            compat.reset();
            return compat;
        }
        compat->activeDesktopDescriptorHeaps[0] = fx.viewHeap.Get();
        compat->activeDesktopDescriptorHeapCount = 1u;
        compat->resourceRegistry = registry;
        compat->computeRecording.BindComputeRootSignature(fx.rootSig.Get(), fx.rootEntry);
        compat->computeRecording.BindComputePipeline(fx.psoEntry, fx.consPso.Get());
        compat->computeRecording.StageRootUav(0u, outTitle);
        return compat;
    };

    D3D12_RESOURCE_BARRIER toCopy{};
    toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCopy.Transition = {nullptr, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};

    for (UINT i = 0u; i < projectedOut.size(); ++i) {
        const UINT64 argsTitle = titleBase + 256ull * i;
        const UINT64 countTitle = argsTitle + 128ull;
        const UINT64 outTitle = titleBase + 1024ull + 256ull * i;
        ComPtr<ID3D12Resource> argsProxy, countProxy;
        if (!createLazyWindow(argsTitle, argWindowBytes, lazyArgs, argsProxy) ||
            !createLazyWindow(countTitle, countWindowBytes, lazyCount, countProxy)) return kTestRcBlocked;
        auto shortBinding = i == 0u
            ? registry->RegisterProjectedBuffer(countTitle, countGuestOffset, sharedArgs.Get(), 0ull)
            : registry->RegisterProjectedBuffer(argsTitle, argGuestOffset + sizeof(D3D12_DISPATCH_ARGUMENTS),
                sharedArgs.Get(), 0ull);
        auto outBinding = registry->Register(outTitle, fx.uavBufDesc.Width, projectedOut[i].Get());
        auto projected = makeProjectedList(outTitle);
        if (!shortBinding.Valid() || !outBinding.Valid() || !projected) return kTestRcBlocked;

        void* const argsInput = i == 0u ? argsProxy.Get() : reinterpret_cast<void*>(argsTitle);
        void* const countInput = i == 0u ? reinterpret_cast<void*>(countTitle) : countProxy.Get();
        if (!projected->TryRecordTranslatedExecuteIndirect(
                fx.dispSig.Get(), 2u, argsInput, argGuestOffset, countInput, countGuestOffset) ||
            !projected->indirectClampScratch || FAILED(projected->recordingStatus) ||
            !ScarlettResource::TryFromResource(argsProxy.Get())->HasBufferProjection() ||
            !ScarlettResource::TryFromResource(countProxy.Get())->HasBufferProjection()) {
            std::printf("FAIL: projected indirect first use (case %u)\n", i);
            return kTestRcFail;
        }
        toCopy.Transition.pResource = projectedOut[i].Get();
        auto* const desktop = projected->desktop.Get();
        desktop->ResourceBarrier(1u, &toCopy);
        desktop->CopyBufferRegion(fx.rbBuf.Get(), 0ull, projectedOut[i].Get(), 0ull, outputBytes);
        if (FAILED(ScarlettCommandList::Close(projected.get()))) return kTestRcBlocked;
        ID3D12CommandList* const batch[]{desktop};
        fx.queue->ExecuteCommandLists(1u, batch);
        if (!fx.SignalAndWait()) return kTestRcBlocked;

        const D3D12_RANGE outputRange{0u, outputBytes};
        if (FAILED(fx.rbBuf->Map(0u, &outputRange, &mapped)) || !mapped) return kTestRcBlocked;
        constexpr UINT32 expected[]{0xC0DE0000u, 0xC0DE1111u, 0xC0DE2222u, 0u, 0u, 0u, 0u};
        const bool dispatchMatches = std::memcmp(mapped, expected, sizeof(expected)) == 0;
        fx.rbBuf->Unmap(0u, &noWrite);
        if (!dispatchMatches) {
            std::printf("FAIL: projected indirect GPU argument/count readback (case %u)\n", i);
            return kTestRcFail;
        }

        auto rejected = makeProjectedList(outTitle);
        auto adjacent = registry->RegisterProjectedBuffer(countTitle + countWindowBytes,
            sizeof(projectedCount), sharedArgs.Get(), countOrigin + countGuestOffset);
        if (!rejected || !adjacent.Valid()) return kTestRcBlocked;
        if (!rejected->TryRecordTranslatedExecuteIndirect(
                fx.dispSig.Get(), 2u, argsInput, argGuestOffset, countInput, countWindowBytes) ||
            rejected->indirectClampScratch) return kTestRcFail;
        if (rejected->TryRecordTranslatedExecuteIndirect(fx.dispSig.Get(), 3u, argsInput, argGuestOffset, nullptr, 0ull) ||
            rejected->recordingStatus != E_INVALIDARG || rejected->indirectClampScratch) return kTestRcFail;
    }
    std::puts("PASS: projected indirect argument/count first touch, GPU dispatch, and logical bounds");
    return kTestRcPass;
}

// Shared fixture for depth-twin and cross-queue GPU readback oracles (D06 / D09).
struct DepthTwinGpuFixture {
    static constexpr UINT kW = 16u;
    static constexpr UINT kH = 16u;
    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> directQueue;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> computeQueue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> directAlloc;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> computeAlloc;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::unique_ptr<pc_compat::ScarlettDescriptorBridge> bridge;
    UINT64 fenceVal = 0ull;

    bool Init()
    {
        return CreateOracleD3D12Device(device) && InitQueues();
    }

    bool InitQueues()
    {
        const D3D12_COMMAND_QUEUE_DESC directQd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        const D3D12_COMMAND_QUEUE_DESC computeQd{D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        if (FAILED(device->CreateCommandQueue(&directQd, IID_PPV_ARGS(&directQueue))) ||
            FAILED(device->CreateCommandQueue(&computeQd, IID_PPV_ARGS(&computeQueue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&directAlloc))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&computeAlloc))) ||
            FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            return false;
        }
        bridge = std::make_unique<pc_compat::ScarlettDescriptorBridge>(device.Get());
        return true;
    }

    ~DepthTwinGpuFixture() noexcept
    {
        bridge.reset();
        if (device) {
            pc_compat::ScarlettDepthPlaneBlitPass::ReleaseForDevice(device.Get());
        }
    }

    bool RunDirectList(ID3D12GraphicsCommandList* cmd) noexcept
    {
        if (!cmd || FAILED(cmd->Close())) {
            return false;
        }
        ID3D12CommandList* lists[]{cmd};
        directQueue->ExecuteCommandLists(1u, lists);
        ++fenceVal;
        return SUCCEEDED(directQueue->Signal(fence.Get(), fenceVal)) &&
            SUCCEEDED(fence->SetEventOnCompletion(fenceVal, nullptr));
    }

    bool CreateBuf(
        D3D12_HEAP_TYPE heap,
        UINT64 bytes,
        D3D12_RESOURCE_STATES state,
        D3D12_RESOURCE_FLAGS flags,
        Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
    {
        const D3D12_HEAP_PROPERTIES hp{
            heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC bd{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        return SUCCEEDED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&out))) && out != nullptr;
    }

    static void EmitBarrier(
        ID3D12GraphicsCommandList* cmd,
        ID3D12Resource* res,
        UINT sub,
        D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after) noexcept
    {
        if (before == after) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {res, sub, before, after};
        cmd->ResourceBarrier(1u, &b);
    }

    static D3D12_TEXTURE_COPY_LOCATION MakeSubresLoc(ID3D12Resource* res, UINT sub) noexcept
    {
        D3D12_TEXTURE_COPY_LOCATION loc{};
        loc.pResource = res;
        loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        loc.SubresourceIndex = sub;
        return loc;
    }

    static D3D12_TEXTURE_COPY_LOCATION MakeFootprintLoc(
        ID3D12Resource* res,
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) noexcept
    {
        D3D12_TEXTURE_COPY_LOCATION loc{};
        loc.pResource = res;
        loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        loc.PlacedFootprint = fp;
        return loc;
    }
};

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
bool InitD24ProofRtx(DepthTwinGpuFixture& fx)
{
    using Microsoft::WRL::ComPtr;

    constexpr LUID expected{0xC8ED7BB5ul, 0l};
    // The native D3D12 device can outlive this adapter selection.
    static const std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> dxgi(
        LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), &FreeLibrary);
    const auto createFactory = dxgi ? std::bit_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(dxgi.get(), "CreateDXGIFactory1")) : nullptr;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    if (!createFactory || FAILED(createFactory(IID_PPV_ARGS(&factory))) || !factory ||
        FAILED(factory->EnumAdapterByLuid(expected, IID_PPV_ARGS(&adapter))) || !adapter ||
        FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u ||
        desc.VendorId != 0x10DEu || desc.DeviceId != 0x2820u ||
        FAILED(pc_compat::test_fixtures::CreateD3D12DeviceOnAdapter(adapter.Get(), fx.device)) ||
        !fx.device || !fx.InitQueues()) {
        return false;
    }
    const LUID actual = fx.device->GetAdapterLuid();
    if (actual.HighPart != expected.HighPart || actual.LowPart != expected.LowPart) {
        return false;
    }
    std::printf("D24 C++ proof adapter=%ls PCI=%04X:%04X LUID=%08lX:%08lX software=0\n",
                desc.Description, desc.VendorId, desc.DeviceId,
                static_cast<unsigned long>(actual.HighPart), static_cast<unsigned long>(actual.LowPart));
    return true;
}
#endif

// Historical ID: BUG-D Oracle D1 (6-slice D16_UNORM multi-slice depth twin GPU readback + OOB plane guard).
int RunDepthTwinD16Multislice()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;

    DepthTwinGpuFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("BUG-D D16 fixture init failed");
    }

    // Oracle D1: 6-slice D16_UNORM (R16_TYPELESS) multi-slice depth twin GPU readback + OOB plane guard.
    {
        constexpr UINT kSlices = 6u;
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = DepthTwinGpuFixture::kW;
        depthDesc.Height = DepthTwinGpuFixture::kH;
        depthDesc.DepthOrArraySize = static_cast<UINT16>(kSlices);
        depthDesc.MipLevels = 1u;
        depthDesc.Format = DXGI_FORMAT_R16_TYPELESS;
        depthDesc.SampleDesc = {1u, 0u};
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_RESOURCE_DESC twinDesc = depthDesc;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> depthArr;
        ComPtr<ID3D12Resource> twinArr;
        if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depthArr))) ||
            FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinArr)))) {
            std::puts("BUG-D BLOCKED: D16 array resource creation failed");
            return 2;
        }
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kSlices> twinFps{};
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kSlices> depthFps{};
        UINT64 twinBytes = 0ull;
        UINT64 depthBytes = 0ull;
        fx.device->GetCopyableFootprints(&twinDesc, 0u, kSlices, 0ull, twinFps.data(), nullptr, nullptr, &twinBytes);
        fx.device->GetCopyableFootprints(&depthDesc, 0u, kSlices, 0ull, depthFps.data(), nullptr, nullptr, &depthBytes);
        ComPtr<ID3D12Resource> uploadBuf;
        ComPtr<ID3D12Resource> rbBuf;
        if (!fx.CreateBuf(D3D12_HEAP_TYPE_UPLOAD, twinBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                D3D12_RESOURCE_FLAG_NONE, uploadBuf) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, depthBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, rbBuf)) {
            std::puts("BUG-D BLOCKED: D16 staging buffer creation failed");
            return 2;
        }
        void* upMapped = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(uploadBuf->Map(0u, &noRead, &upMapped)) || !upMapped) {
            std::puts("BUG-D BLOCKED: D16 upload map failed");
            return 2;
        }
        auto* upBytes = static_cast<uint8_t*>(upMapped);
        for (UINT s = 0u; s < kSlices; ++s) {
            const uint16_t val = static_cast<uint16_t>(0x1001u * (s + 1u));
            for (UINT y = 0u; y < DepthTwinGpuFixture::kH; ++y) {
                auto* row = reinterpret_cast<uint16_t*>(
                    upBytes + twinFps[s].Offset + UINT64{y} * twinFps[s].Footprint.RowPitch);
                for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) {
                    row[x] = val;
                }
            }
        }
        uploadBuf->Unmap(0u, nullptr);

        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(fx.directAlloc->Reset()) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, fx.directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&cmd)))) {
            std::puts("BUG-D BLOCKED: D16 command list creation failed");
            return 2;
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinArr.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT s = 0u; s < kSlices; ++s) {
            const auto dst = DepthTwinGpuFixture::MakeSubresLoc(twinArr.Get(), s);
            const auto src = DepthTwinGpuFixture::MakeFootprintLoc(uploadBuf.Get(), twinFps[s]);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinArr.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        ScarlettDescriptorBridge::UavShadowEntry entry{};
        entry.shadowResource = twinArr;
        entry.sourceNativeResource = depthArr;
        entry.sourceFormat = DXGI_FORMAT_R16_TYPELESS;
        entry.shadowFormat = DXGI_FORMAT_R16_TYPELESS;
        entry.shadowViewFormat = DXGI_FORMAT_R16_UINT;
        entry.subresource = 0u;
        entry.shadowSubresource = 0u;
        entry.arraySliceCount = kSlices;
        entry.plane = 0u;
        entry.isDepthStencil = true;
        std::vector<ComPtr<ID3D12Resource>> keepAlive;
        bool clobbered = false;
        if (!fx.bridge->RecordUavShadowPostSync(cmd.Get(), entry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D D16 6-slice RecordUavShadowPostSync returned false");
            return 1;
        }
        // Out-of-bounds slice span must fail cleanly without partial copies.
        ScarlettDescriptorBridge::UavShadowEntry oobEntry = entry;
        oobEntry.subresource = 4u;
        oobEntry.arraySliceCount = 4u;
        if (fx.bridge->RecordUavShadowPostSync(cmd.Get(), oobEntry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D out-of-bounds multi-slice depth shadow did not fail cleanly");
            return 1;
        }

        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthArr.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (UINT s = 0u; s < kSlices; ++s) {
            const auto src = DepthTwinGpuFixture::MakeSubresLoc(depthArr.Get(), s);
            const auto dst = DepthTwinGpuFixture::MakeFootprintLoc(rbBuf.Get(), depthFps[s]);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        if (!fx.RunDirectList(cmd.Get())) {
            std::puts("BUG-D BLOCKED: D16 GPU execution failed");
            return 2;
        }
        void* rbMapped = nullptr;
        const D3D12_RANGE rbRange{0u, static_cast<SIZE_T>(depthBytes)};
        if (FAILED(rbBuf->Map(0u, &rbRange, &rbMapped)) || !rbMapped) {
            std::puts("BUG-D BLOCKED: D16 readback map failed");
            return 2;
        }
        const auto* rbBytes = static_cast<const uint8_t*>(rbMapped);
        bool d16Ok = true;
        for (UINT s = 0u; s < kSlices && d16Ok; ++s) {
            const uint16_t expected = static_cast<uint16_t>(0x1001u * (s + 1u));
            for (UINT y = 0u; y < DepthTwinGpuFixture::kH && d16Ok; ++y) {
                const auto* row = reinterpret_cast<const uint16_t*>(
                    rbBytes + depthFps[s].Offset + UINT64{y} * depthFps[s].Footprint.RowPitch);
                for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) {
                    if (row[x] != expected) {
                        d16Ok = false;
                        break;
                    }
                }
            }
        }
        rbBuf->Unmap(0u, &noRead);
        if (!d16Ok) {
            std::puts("FAIL: BUG-D 6-slice D16_UNORM depth twin GPU readback mismatch");
            return 1;
        }
    }

    std::puts("PASS: 6-slice D16_UNORM depth twin GPU readback verified");
    return kTestRcPass;
}

// Historical ID: BUG-D Oracle D2 (D32_FLOAT_S8X24_UINT depth pre/post sync + stencil preservation).
int RunDepthTwinD32S8StencilPreserve()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;

    DepthTwinGpuFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("BUG-D D32S8 fixture init failed");
    }

    // Oracle D2: D32_FLOAT_S8X24_UINT (R32G8X24_TYPELESS) depth pre/post sync + stencil preservation.
    {
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = DepthTwinGpuFixture::kW;
        depthDesc.Height = DepthTwinGpuFixture::kH;
        depthDesc.DepthOrArraySize = 1u;
        depthDesc.MipLevels = 1u;
        depthDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        depthDesc.SampleDesc = {1u, 0u};
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clearVal{};
        clearVal.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        clearVal.DepthStencil = {0.25f, 0x5Au};

        D3D12_RESOURCE_DESC twinDesc = depthDesc;
        twinDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> depthTex;
        ComPtr<ID3D12Resource> twinTex;
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u,
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearVal, IID_PPV_ARGS(&depthTex))) ||
            FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinTex))) ||
            FAILED(fx.device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)))) {
            std::puts("BUG-D BLOCKED: D32S8 resource/DSV creation failed");
            return 2;
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        fx.device->CreateDepthStencilView(depthTex.Get(), &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT twinFp{}, depthFp{}, stencilFp{};
        UINT64 twinBytes = 0ull, depthBytes = 0ull, stencilBytes = 0ull;
        fx.device->GetCopyableFootprints(&twinDesc, 0u, 1u, 0ull, &twinFp, nullptr, nullptr, &twinBytes);
        fx.device->GetCopyableFootprints(&depthDesc, 0u, 1u, 0ull, &depthFp, nullptr, nullptr, &depthBytes);
        fx.device->GetCopyableFootprints(&depthDesc, 1u, 1u, 0ull, &stencilFp, nullptr, nullptr, &stencilBytes);

        ComPtr<ID3D12Resource> upload075, preRb, depthRb, stencilRb;
        if (!fx.CreateBuf(D3D12_HEAP_TYPE_UPLOAD, twinBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                D3D12_RESOURCE_FLAG_NONE, upload075) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, twinBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, preRb) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, depthBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, depthRb) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, stencilBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, stencilRb)) {
            std::puts("BUG-D BLOCKED: D32S8 staging buffer creation failed");
            return 2;
        }
        const D3D12_RANGE noRead{0u, 0u};
        void* upPtr = nullptr;
        if (FAILED(upload075->Map(0u, &noRead, &upPtr)) || !upPtr) {
            std::puts("BUG-D BLOCKED: D32S8 upload map failed");
            return 2;
        }
        for (UINT y = 0u; y < DepthTwinGpuFixture::kH; ++y) {
            auto* row = reinterpret_cast<float*>(
                static_cast<uint8_t*>(upPtr) + UINT64{y} * twinFp.Footprint.RowPitch);
            for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) row[x] = 0.75f;
        }
        upload075->Unmap(0u, nullptr);

        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(fx.directAlloc->Reset()) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, fx.directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&cmd)))) {
            std::puts("BUG-D BLOCKED: D32S8 command list creation failed");
            return 2;
        }
        cmd->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(),
            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, 0x5Au, 0u, nullptr);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);

        ScarlettDescriptorBridge::UavShadowEntry entry{};
        entry.shadowResource = twinTex;
        entry.sourceNativeResource = depthTex;
        entry.sourceFormat = DXGI_FORMAT_R32G8X24_TYPELESS;
        entry.shadowFormat = DXGI_FORMAT_R32_TYPELESS;
        entry.shadowViewFormat = DXGI_FORMAT_R32_FLOAT;
        entry.subresource = 0u;
        entry.shadowSubresource = 0u;
        entry.arraySliceCount = 1u;
        entry.plane = 0u;
        entry.isDepthStencil = true;
        std::vector<ComPtr<ID3D12Resource>> keepAlive;
        bool clobbered = false;
        if (!fx.bridge->RecordUavShadowPreSync(cmd.Get(), entry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D D32S8 RecordUavShadowPreSync returned false");
            return 1;
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto src = DepthTwinGpuFixture::MakeSubresLoc(twinTex.Get(), 0u);
            const auto dst = DepthTwinGpuFixture::MakeFootprintLoc(preRb.Get(), twinFp);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        {
            const auto dst = DepthTwinGpuFixture::MakeSubresLoc(twinTex.Get(), 0u);
            const auto src = DepthTwinGpuFixture::MakeFootprintLoc(upload075.Get(), twinFp);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!fx.bridge->RecordUavShadowPostSync(cmd.Get(), entry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D D32S8 RecordUavShadowPostSync returned false");
            return 1;
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto src0 = DepthTwinGpuFixture::MakeSubresLoc(depthTex.Get(), 0u);
            const auto dst0 = DepthTwinGpuFixture::MakeFootprintLoc(depthRb.Get(), depthFp);
            cmd->CopyTextureRegion(&dst0, 0u, 0u, 0u, &src0, nullptr);
            const auto src1 = DepthTwinGpuFixture::MakeSubresLoc(depthTex.Get(), 1u);
            const auto dst1 = DepthTwinGpuFixture::MakeFootprintLoc(stencilRb.Get(), stencilFp);
            cmd->CopyTextureRegion(&dst1, 0u, 0u, 0u, &src1, nullptr);
        }
        if (!fx.RunDirectList(cmd.Get())) {
            std::puts("BUG-D BLOCKED: D32S8 GPU execution failed");
            return 2;
        }
        void *prePtr = nullptr, *dPtr = nullptr, *sPtr = nullptr;
        const D3D12_RANGE preR{0u, static_cast<SIZE_T>(twinBytes)};
        const D3D12_RANGE dR{0u, static_cast<SIZE_T>(depthBytes)};
        const D3D12_RANGE sR{0u, static_cast<SIZE_T>(stencilBytes)};
        if (FAILED(preRb->Map(0u, &preR, &prePtr)) || !prePtr ||
            FAILED(depthRb->Map(0u, &dR, &dPtr)) || !dPtr ||
            FAILED(stencilRb->Map(0u, &sR, &sPtr)) || !sPtr) {
            std::puts("BUG-D BLOCKED: D32S8 readback map failed");
            return 2;
        }
        bool d32Ok = true;
        for (UINT y = 0u; y < DepthTwinGpuFixture::kH && d32Ok; ++y) {
            const auto* preRow = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(prePtr) + UINT64{y} * twinFp.Footprint.RowPitch);
            const auto* dRow = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(dPtr) + UINT64{y} * depthFp.Footprint.RowPitch);
            const auto* sRow = static_cast<const uint8_t*>(sPtr) + UINT64{y} * stencilFp.Footprint.RowPitch;
            for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) {
                if (preRow[x] != 0.25f || dRow[x] != 0.75f || sRow[x] != 0x5Au) {
                    d32Ok = false;
                    break;
                }
            }
        }
        preRb->Unmap(0u, &noRead);
        depthRb->Unmap(0u, &noRead);
        stencilRb->Unmap(0u, &noRead);
        if (!d32Ok) {
            std::puts("FAIL: BUG-D D32_FLOAT_S8X24_UINT depth+stencil preservation GPU readback mismatch");
            return 1;
        }
    }

    std::puts("PASS: D32_FLOAT_S8X24_UINT depth twin pre/post sync and stencil preservation verified");
    return kTestRcPass;
}

// Historical ID: BUG-D Oracle D3 (D24_UNORM_S8_UINT compute-queue rejection + divergent plane-0/1 seed/blit).
int RunDepthTwinD24S8PlanesAndComputeReject()
{
    using namespace pc_compat;
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::cmdlist_core_detail;
    using Microsoft::WRL::ComPtr;

    DepthTwinGpuFixture fx;
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
    const auto ownedBuildsBefore = pc_compat::OwnedDepthBlitIrPsoBuildsForTests();
    if (!InitD24ProofRtx(fx)) {
        return ReturnTestBlocked("D24 C++ proof requires native NVIDIA 10DE:2820 LUID 00000000:C8ED7BB5");
    }
#else
    if (!fx.Init()) {
        return ReturnTestBlocked("BUG-D D24S8 fixture init failed");
    }
#endif

    // Oracle D3: D24_UNORM_S8_UINT (R24G8_TYPELESS) compute-queue rejection,
    //            AND direct-queue RecordD24Seed + RecordBlit with INDEPENDENT plane-0/plane-1 states
    //            verifying both written depth and preserved stencil on GPU readback.
    {
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = DepthTwinGpuFixture::kW;
        depthDesc.Height = DepthTwinGpuFixture::kH;
        depthDesc.DepthOrArraySize = 1u;
        depthDesc.MipLevels = 1u;
        depthDesc.Format = DXGI_FORMAT_R24G8_TYPELESS;
        depthDesc.SampleDesc = {1u, 0u};
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clearVal{};
        clearVal.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        clearVal.DepthStencil = {0.25f, 0xA5u};

        D3D12_RESOURCE_DESC twinDesc = depthDesc;
        twinDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> depthTex;
        ComPtr<ID3D12Resource> twinTex;
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u,
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearVal, IID_PPV_ARGS(&depthTex))) ||
            FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinTex))) ||
            FAILED(fx.device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap)))) {
            std::puts("BUG-D BLOCKED: D24S8 resource/DSV creation failed");
            return 2;
        }
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        fx.device->CreateDepthStencilView(depthTex.Get(), &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());

        auto blitPass = ScarlettDepthPlaneBlitPass::AcquireForDevice(fx.device.Get());
        if (!blitPass) {
            std::puts("BUG-D BLOCKED: ScarlettDepthPlaneBlitPass acquire failed");
            return 2;
        }

        // D3a: Compute-queue D24S8 must fail cleanly.
        {
            ComPtr<ID3D12GraphicsCommandList> compCmd;
            if (FAILED(fx.computeAlloc->Reset()) ||
                FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, fx.computeAlloc.Get(),
                    nullptr, IID_PPV_ARGS(&compCmd)))) {
                std::puts("BUG-D BLOCKED: D24S8 compute list creation failed");
                return 2;
            }
            ScarlettDescriptorBridge::UavShadowEntry d24Entry{};
            d24Entry.shadowResource = twinTex;
            d24Entry.sourceNativeResource = depthTex;
            d24Entry.sourceFormat = DXGI_FORMAT_R24G8_TYPELESS;
            d24Entry.shadowFormat = DXGI_FORMAT_R32_TYPELESS;
            d24Entry.shadowViewFormat = DXGI_FORMAT_R32_FLOAT;
            d24Entry.subresource = 0u;
            d24Entry.shadowSubresource = 0u;
            d24Entry.arraySliceCount = 1u;
            d24Entry.plane = 0u;
            d24Entry.isDepthStencil = true;
            std::vector<ComPtr<ID3D12Resource>> keepAlive;
            bool clobbered = false;
            const bool preOk = fx.bridge->RecordUavShadowPreSync(compCmd.Get(), d24Entry,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered);
            const bool postOk = fx.bridge->RecordUavShadowPostSync(compCmd.Get(), d24Entry,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered);
            const bool directBlitOk = blitPass->RecordBlit(compCmd.Get(), depthTex.Get(), twinTex.Get(),
                0u, 0u, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, D3D12_RESOURCE_STATE_COMMON);
            (void)compCmd->Close();
            if (preOk || postOk || directBlitOk) {
                std::printf("FAIL: BUG-D compute-queue D24S8 did not fail cleanly (pre=%u post=%u blit=%u)\n",
                    preOk ? 1u : 0u, postOk ? 1u : 0u, directBlitOk ? 1u : 0u);
                return 1;
            }
        }

        // D3b: Direct-queue D24S8 seed + RecordBlit with DIVERGENT plane states:
        //      plane 0 = DEPTH_WRITE, plane 1 (stencil) = COMMON -> verifies depth updated & stencil 0xA5 preserved!
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT twinFp{}, depthFp{}, stencilFp{};
        UINT64 twinBytes = 0ull, depthBytes = 0ull, stencilBytes = 0ull;
        fx.device->GetCopyableFootprints(&twinDesc, 0u, 1u, 0ull, &twinFp, nullptr, nullptr, &twinBytes);
        fx.device->GetCopyableFootprints(&depthDesc, 0u, 1u, 0ull, &depthFp, nullptr, nullptr, &depthBytes);
        fx.device->GetCopyableFootprints(&depthDesc, 1u, 1u, 0ull, &stencilFp, nullptr, nullptr, &stencilBytes);
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> drawnFp{};
        UINT64 drawnBytes = 0ull;
        fx.device->GetCopyableFootprints(&depthDesc, 0u, 2u, 0ull, drawnFp.data(), nullptr, nullptr, &drawnBytes);
        constexpr std::array drawInput{0.125f, 0.25f, 0.8125f, 0.875f};
        // Fixed nearest D24 codes for these exact floats. Each value is at
        // least 0.75 code away from the next representable integer, so even
        // the UNORM conversion tolerance cannot make this a tie.
        constexpr std::array<uint32_t, 4> drawExpected{0x200000u, 0x400000u, 0xCFFFFFu, 0xDFFFFFu};
        const auto drawIndex = [](UINT x, UINT y) noexcept { return (x & 1u) | ((y & 1u) << 1u); };

        ComPtr<ID3D12QueryHeap> queries;
        const D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 4u, 0u};
        constexpr UINT64 queryBytes = 4ull * sizeof(UINT64);
        ComPtr<ID3D12Resource> upload075, seedRb, depthRb, stencilRb, predicatedDepthRb, queryRb, predicate;
        ComPtr<ID3D12Resource> drawUpload, drawnRb;
        if (FAILED(fx.device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queries))) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_UPLOAD, twinBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                D3D12_RESOURCE_FLAG_NONE, drawUpload) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, drawnBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, drawnRb) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_DEFAULT, sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, predicate) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, queryBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, queryRb) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, depthBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, predicatedDepthRb) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_UPLOAD, twinBytes, D3D12_RESOURCE_STATE_GENERIC_READ,
                D3D12_RESOURCE_FLAG_NONE, upload075) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, twinBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, seedRb) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, depthBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, depthRb) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, stencilBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, stencilRb)) {
            std::puts("BUG-D BLOCKED: D24S8 staging buffer creation failed");
            return 2;
        }
        const D3D12_RANGE noRead{0u, 0u};
        void* upPtr = nullptr;
        if (FAILED(upload075->Map(0u, &noRead, &upPtr)) || !upPtr) {
            std::puts("BUG-D BLOCKED: D24S8 upload map failed");
            return 2;
        }
        for (UINT y = 0u; y < DepthTwinGpuFixture::kH; ++y) {
            auto* row = reinterpret_cast<float*>(
                static_cast<uint8_t*>(upPtr) + UINT64{y} * twinFp.Footprint.RowPitch);
            for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) row[x] = 0.75f;
        }
        upload075->Unmap(0u, nullptr);
        void* drawSource = nullptr;
        if (FAILED(drawUpload->Map(0u, &noRead, &drawSource)) || !drawSource) {
            return ReturnTestBlocked("D24S8 post-draw source map failed");
        }
        for (UINT y = 0u; y < DepthTwinGpuFixture::kH; ++y) {
            auto* row = reinterpret_cast<float*>(static_cast<uint8_t*>(drawSource) + twinFp.Offset +
                UINT64{y} * twinFp.Footprint.RowPitch);
            for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) row[x] = drawInput[drawIndex(x, y)];
        }
        drawUpload->Unmap(0u, nullptr);

        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(fx.directAlloc->Reset()) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, fx.directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&cmd)))) {
            std::puts("BUG-D BLOCKED: D24S8 direct list creation failed");
            return 2;
        }
        std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
            new ScarlettCommandList(ComPtr<ID3D12GraphicsCommandList>(cmd), fx.directAlloc.Get(), false, nullptr),
            &ScarlettCommandList::Release);
        if (!list->stream.Initialize(GetScarlettCommandListVTable(true, true, false), 64u)) {
            return ReturnTestBlocked("D24S8 query command list initialization failed");
        }
        cmd->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(),
            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.25f, 0xA5u, 0u, nullptr);
        // Move both planes to COMMON so RecordD24Seed reads plane 0 while plane 1 rests in COMMON.
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);

        std::vector<ComPtr<ID3D12Resource>> keepAlive;
        bool seedClobbered = false;
        if (!blitPass->RecordD24Seed(cmd.Get(), depthTex.Get(), twinTex.Get(), 0u, 0u,
                DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &seedClobbered) || !seedClobbered) {
            std::puts("FAIL: BUG-D D24S8 RecordD24Seed failed");
            return 1;
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto src = DepthTwinGpuFixture::MakeSubresLoc(twinTex.Get(), 0u);
            const auto dst = DepthTwinGpuFixture::MakeFootprintLoc(seedRb.Get(), twinFp);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        {
            const auto dst = DepthTwinGpuFixture::MakeSubresLoc(twinTex.Get(), 0u);
            const auto src = DepthTwinGpuFixture::MakeFootprintLoc(upload075.Get(), twinFp);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        // An internal depth pass must contribute zero samples to either query type.
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        ScarlettDescriptorBridge::UavShadowEntry d24Entry{};
        d24Entry.shadowResource = twinTex;
        d24Entry.sourceNativeResource = depthTex;
        d24Entry.sourceFormat = DXGI_FORMAT_R24G8_TYPELESS;
        d24Entry.shadowFormat = DXGI_FORMAT_R32_TYPELESS;
        d24Entry.shadowViewFormat = DXGI_FORMAT_R32_FLOAT;
        d24Entry.arraySliceCount = 1u;
        d24Entry.isDepthStencil = true;
        constexpr std::array planeStates{D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON};
        const auto postSync = [&] {
            bool clobbered = false;
            return fx.bridge->RecordUavShadowPostSync(cmd.Get(), d24Entry, planeStates[0],
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered, planeStates,
                DepthTwinSyncRequiresCopy(*list)) && clobbered;
        };
        const auto beginQueries = [&](UINT first) {
            VTableBeginQueryX(list.get(), queries.Get(), D3D12_QUERY_TYPE_OCCLUSION, first);
            VTableBeginQueryX(list.get(), queries.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, first + 1u);
        };
        const auto endQueries = [&](UINT first) {
            VTableEndQueryX(list.get(), queries.Get(), D3D12_QUERY_TYPE_OCCLUSION, first);
            VTableEndQueryX(list.get(), queries.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, first + 1u);
            VTableResolveQueryDataX(list.get(), queries.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                first, 1u, queryRb.Get(), first * sizeof(UINT64));
            VTableResolveQueryDataX(list.get(), queries.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION,
                first + 1u, 1u, queryRb.Get(), (first + 1u) * sizeof(UINT64));
        };
        beginQueries(0u);
        // The upload contains nonzero floats. NOT_EQUAL_ZERO must suppress both the pack
        // and the plane copy, leaving initial depth at 0.25 while the queries stay open.
        cmd->CopyBufferRegion(predicate.Get(), 0ull, upload075.Get(), 0ull, sizeof(UINT64));
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), predicate.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PREDICATION);
        VTableSetPredicationX(list.get(), predicate.Get(), 0ull, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
        if (!DepthTwinSyncRequiresCopy(*list) || !postSync()) {
            std::puts("FAIL: D24S8 predicated post-sync recording failed");
            return 1;
        }
        VTableSetPredicationX(list.get(), nullptr, 0ull, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), 0u,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const auto depthLoc = DepthTwinGpuFixture::MakeSubresLoc(depthTex.Get(), 0u);
        const auto predicatedDepthLoc = DepthTwinGpuFixture::MakeFootprintLoc(predicatedDepthRb.Get(), depthFp);
        cmd->CopyTextureRegion(&predicatedDepthLoc, 0u, 0u, 0u, &depthLoc, nullptr);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (!postSync()) {
            std::puts("FAIL: D24S8 query-safe post-sync recording failed");
            return 1;
        }
        endQueries(0u);

        // Snapshot the copy before the positive control's draws overwrite depth.
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), 0u,
            planeStates[0], D3D12_RESOURCE_STATE_COPY_SOURCE);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), 1u,
            planeStates[1], D3D12_RESOURCE_STATE_COPY_SOURCE);
        const auto copiedDepthLoc = DepthTwinGpuFixture::MakeFootprintLoc(depthRb.Get(), depthFp);
        cmd->CopyTextureRegion(&copiedDepthLoc, 0u, 0u, 0u, &depthLoc, nullptr);
        const auto stencilLoc = DepthTwinGpuFixture::MakeSubresLoc(depthTex.Get(), 1u);
        const auto copiedStencilLoc = DepthTwinGpuFixture::MakeFootprintLoc(stencilRb.Get(), stencilFp);
        cmd->CopyTextureRegion(&copiedStencilLoc, 0u, 0u, 0u, &stencilLoc, nullptr);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, planeStates[0]);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), 1u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, planeStates[1]);

        // Use two real fullscreen draws as title work. The ordinary query must count
        // both draws around a copy, and the binary query must report visible.
        beginQueries(2u);
        const auto titleDraw = [&] {
            return blitPass->RecordBlit(cmd.Get(), depthTex.Get(), twinTex.Get(), 0u, 0u, DXGI_FORMAT_R32_FLOAT,
                planeStates[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, planeStates[1]);
        };
        if (!titleDraw() || !postSync() || !titleDraw()) {
            std::puts("FAIL: D24S8 positive occlusion control recording failed");
            return 1;
        }
        endQueries(2u);
        if (FAILED(list->recordingStatus) || DepthTwinSyncRequiresCopy(*list)) {
            std::puts("FAIL: D24S8 query recording did not close both native query scopes");
            return 1;
        }

        // Keep the previous flat copy/query controls intact. The non-flat
        // upload is consumed by only this real unpredicated float depth draw.
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        const auto drawInputLoc = DepthTwinGpuFixture::MakeFootprintLoc(drawUpload.Get(), twinFp);
        const auto drawTwinLoc = DepthTwinGpuFixture::MakeSubresLoc(twinTex.Get(), 0u);
        cmd->CopyTextureRegion(&drawTwinLoc, 0u, 0u, 0u, &drawInputLoc, nullptr);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinTex.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const auto depthBlitsBefore = ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry().depthBlits;
        if (!postSync()) {
            std::puts("FAIL: D24S8 patterned float depth post-sync did not record");
            return 1;
        }
        if (ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry().depthBlits - depthBlitsBefore != 1u) {
            std::puts("FAIL: D24S8 patterned float depth post-sync did not record exactly one raster blit");
            return 1;
        }
        for (UINT plane = 0u; plane < 2u; ++plane) {
            DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthTex.Get(), plane, planeStates[plane],
                D3D12_RESOURCE_STATE_COPY_SOURCE);
            const auto src = DepthTwinGpuFixture::MakeSubresLoc(depthTex.Get(), plane);
            const auto dst = DepthTwinGpuFixture::MakeFootprintLoc(drawnRb.Get(), drawnFp[plane]);
            cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        if (!fx.RunDirectList(cmd.Get())) {
            std::puts("BUG-D BLOCKED: D24S8 GPU execution failed");
            return 2;
        }
        void *seedPtr = nullptr, *dPtr = nullptr, *sPtr = nullptr, *predicatedDepthPtr = nullptr, *queryPtr = nullptr;
        const D3D12_RANGE seedR{0u, static_cast<SIZE_T>(twinBytes)};
        const D3D12_RANGE dR{0u, static_cast<SIZE_T>(depthBytes)};
        const D3D12_RANGE sR{0u, static_cast<SIZE_T>(stencilBytes)};
        const D3D12_RANGE qR{0u, static_cast<SIZE_T>(queryBytes)};
        if (FAILED(seedRb->Map(0u, &seedR, &seedPtr)) || !seedPtr ||
            FAILED(depthRb->Map(0u, &dR, &dPtr)) || !dPtr ||
            FAILED(stencilRb->Map(0u, &sR, &sPtr)) || !sPtr ||
            FAILED(predicatedDepthRb->Map(0u, &dR, &predicatedDepthPtr)) || !predicatedDepthPtr ||
            FAILED(queryRb->Map(0u, &qR, &queryPtr)) || !queryPtr) {
            std::puts("BUG-D BLOCKED: D24S8 readback map failed");
            return 2;
        }
        constexpr UINT64 visibleSamples = 2ull * DepthTwinGpuFixture::kW * DepthTwinGpuFixture::kH;
        const std::array<UINT64, 4u> expectedQueries{0ull, 0ull, visibleSamples, 1ull};
        const auto* queryValues = static_cast<const UINT64*>(queryPtr);
        const bool queryOk = std::equal(expectedQueries.begin(), expectedQueries.end(), queryValues);
        if (!queryOk) {
            std::printf("FAIL: D24S8 ordinary/binary samples empty=%llu/%llu, positive=%llu/%llu\n",
                queryValues[0], queryValues[1], queryValues[2], queryValues[3]);
        }
        queryRb->Unmap(0u, &noRead);
        bool d24Ok = true;
        for (UINT y = 0u; y < DepthTwinGpuFixture::kH && d24Ok; ++y) {
            const auto* seedRow = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(seedPtr) + UINT64{y} * twinFp.Footprint.RowPitch);
            const auto* dRow = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(dPtr) + UINT64{y} * depthFp.Footprint.RowPitch);
            const auto* predicatedDRow = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(predicatedDepthPtr) + UINT64{y} * depthFp.Footprint.RowPitch);
            const auto* sRow = static_cast<const uint8_t*>(sPtr) + UINT64{y} * stencilFp.Footprint.RowPitch;
            for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) {
                const float predicatedD24 = static_cast<float>(predicatedDRow[x] & 0x00FFFFFFu) / 16777215.0f;
                if (std::fabs(seedRow[x] - 0.25f) > 1e-4f ||
                    (dRow[x] & 0x00FFFFFFu) != 0x00BFFFFFu ||
                    std::fabs(predicatedD24 - 0.25f) > 1e-4f ||
                    sRow[x] != 0xA5u) {
                    d24Ok = false;
                    break;
                }
            }
        }
        seedRb->Unmap(0u, &noRead);
        depthRb->Unmap(0u, &noRead);
        stencilRb->Unmap(0u, &noRead);
        predicatedDepthRb->Unmap(0u, &noRead);
        if (!d24Ok) {
            std::puts("FAIL: BUG-D D24_UNORM_S8_UINT independent-plane depth+stencil GPU readback mismatch");
            return 1;
        }
        if (!queryOk) return 1;

        void* drawn = nullptr;
        const D3D12_RANGE drawnRange{0u, static_cast<SIZE_T>(drawnBytes)};
        if (FAILED(drawnRb->Map(0u, &drawnRange, &drawn)) || !drawn) {
            return ReturnTestBlocked("D24S8 post-draw readback map failed");
        }
        const auto* bytes = static_cast<const uint8_t*>(drawn);
        for (UINT y = 0u; y < DepthTwinGpuFixture::kH && d24Ok; ++y) {
            const auto* depthRow = reinterpret_cast<const uint32_t*>(bytes + drawnFp[0].Offset +
                UINT64{y} * drawnFp[0].Footprint.RowPitch);
            const auto* stencilRow = bytes + drawnFp[1].Offset + UINT64{y} * drawnFp[1].Footprint.RowPitch;
            for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) {
                const uint32_t depth = depthRow[x] & 0x00FFFFFFu;
                const uint32_t expected = drawExpected[drawIndex(x, y)];
                if (depth == expected && stencilRow[x] == 0xA5u) continue;
                std::printf("FAIL: D24S8 post-draw (%u,%u) depth=%06x expected=%06x stencil=%02x\n",
                    x, y, depth, expected, static_cast<unsigned>(stencilRow[x]));
                d24Ok = false;
                break;
            }
        }
        drawnRb->Unmap(0u, &noRead);
        if (!d24Ok) return 1;
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
        const auto ownedBuilds = pc_compat::OwnedDepthBlitIrPsoBuildsForTests() - ownedBuildsBefore;
        if (ownedBuilds != 1u) {
            std::printf("FAIL: C++ D24 float blit PSO cache insertions=%u (expected 1)\n", ownedBuilds);
            return 1;
        }
        std::printf("PASS: C++ D24 float blit PSO cache insertions=%u\n", ownedBuilds);
#endif
        std::puts("PASS: D24S8 float draw readback matches 256 depth codes and unchanged stencil bytes");
    }

    std::puts("PASS: D24S8 copy-back preserves depth, stencil, predication and ordinary/binary occlusion samples");
    return kTestRcPass;
}

// Explicit oracle for C03. Exercise the real ClearUAV path, with and without
// occlusion forcing the packed-plane copy in place of the internal draw.
int RunDepthTwinPipelineStatisticsIsolation()
{
    using namespace d3d12_internal;
    using namespace cmdlist_core_detail;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;
    using Stats = D3D12_QUERY_DATA_PIPELINE_STATISTICS;
    namespace query_fixture = pc_compat::tests::c03_p05_oracles::detail;
    static_assert(sizeof(Stats) == 11u * sizeof(UINT64));

    query_fixture::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) return ReturnTestBlocked(reason.c_str());
    query_fixture::ResourceCleanupGuard cleanup;
    auto list = gpu.CreateScarlettList();
    if (!list) return ReturnTestBlocked("D24S8 statistics list creation failed");
    auto bridge = std::make_shared<Bridge>(gpu.device.Get());
    list->descriptors = bridge;
    bridge->SetCpuCopyMirrorEnabled(false);

    alignas(32) std::array<Bridge::CpuMirrorToken, 2u> titleStorage{};
    const UINT64 title = reinterpret_cast<UINT64>(titleStorage.data());
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu{static_cast<SIZE_T>(title)};
    Bridge::HeapOptions options{};
    options.xboxCpu = {title, sizeof(Bridge::CpuMirrorToken)};
    options.xboxGpu = {title, sizeof(Bridge::CpuMirrorToken)};
    const D3D12_DESCRIPTOR_HEAP_DESC viewsDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    const D3D12_QUERY_HEAP_DESC statsDesc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 3u, 0u};
    const D3D12_QUERY_HEAP_DESC occlusionDesc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 2u, 0u};
    std::unique_ptr<Bridge::Heap> views;
    ComPtr<ID3D12DescriptorHeap> dsv;
    ComPtr<ID3D12QueryHeap> stats, occlusion;
    ComPtr<ID3D12Resource> depth, queryReadback;
    if (FAILED(bridge->CreateHeap(viewsDesc, options, views)) ||
        FAILED(gpu.device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&dsv))) ||
        FAILED(gpu.device->CreateQueryHeap(&statsDesc, IID_PPV_ARGS(&stats))) ||
        FAILED(gpu.device->CreateQueryHeap(&occlusionDesc, IID_PPV_ARGS(&occlusion))) ||
        FAILED(gpu.CreateTexture2D(8u, 8u, DXGI_FORMAT_R24G8_TYPELESS, D3D12_RESOURCE_STATE_DEPTH_WRITE,
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, nullptr, depth, cleanup, false)) ||
        FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_READBACK, 3u * sizeof(Stats) + 2u * sizeof(UINT64),
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, queryReadback, cleanup))) {
        return ReturnTestBlocked("D24S8 statistics resources unavailable");
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    std::vector<Bridge::UavShadowEntry> shadows;
    if (FAILED(bridge->CreateUnorderedAccessView(depth.Get(), nullptr, &uav, cpu)) ||
        bridge->CollectUavShadowsForGpuRange({title}, 1u, shadows) != 1u || !shadows[0].isDepthStencil) {
        std::puts("FAIL: D24S8 statistics oracle requires a real depth UAV twin");
        return 1;
    }

    auto* const cmd = list->desktop.Get();
    const auto dsvHandle = dsv->GetCPUDescriptorHandleForHeapStart();
    D3D12_DEPTH_STENCIL_VIEW_DESC depthView{};
    depthView.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depthView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    gpu.device->CreateDepthStencilView(depth.Get(), &depthView, dsvHandle);
    cmd->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
        0.5f, 0xA5u, 0u, nullptr);
    DepthTwinGpuFixture::EmitBarrier(cmd, depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFootprint{};
    UINT64 depthBytes = 0u;
    const auto depthDesc = depth->GetDesc();
    gpu.device->GetCopyableFootprints(&depthDesc, 0u, 1u, 0u, &depthFootprint, nullptr, nullptr, &depthBytes);
    std::array<ComPtr<ID3D12Resource>, 2u> depthReadbacks;
    for (auto& output : depthReadbacks) {
        if (FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_READBACK, depthBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, output, cleanup))) {
            return ReturnTestBlocked("D24S8 statistics depth readback unavailable");
        }
    }
    const auto snapshotDepth = [&](ID3D12Resource* output) {
        const auto src = DepthTwinGpuFixture::MakeSubresLoc(depth.Get(), 0u);
        const auto dst = DepthTwinGpuFixture::MakeFootprintLoc(output, depthFootprint);
        DepthTwinGpuFixture::EmitBarrier(cmd, depth.Get(), 0u,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        DepthTwinGpuFixture::EmitBarrier(cmd, depth.Get(), 0u,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    };
    constexpr auto statsType = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    const auto clearThroughTitle = [&](FLOAT depthValue) {
        const FLOAT values[]{depthValue, 0.0f, 0.0f, 0.0f};
        VTableClearUnorderedAccessViewFloatX(list.get(), {title}, cpu, depth.Get(), values, 0u, nullptr);
    };
    VTableBeginQueryX(list.get(), stats.Get(), statsType, 0u);
    clearThroughTitle(0.75f);
    VTableEndQueryX(list.get(), stats.Get(), statsType, 0u);
    snapshotDepth(depthReadbacks[0].Get());

    VTableBeginQueryX(list.get(), stats.Get(), statsType, 1u);
    VTableBeginQueryX(list.get(), occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0u);
    VTableBeginQueryX(list.get(), occlusion.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 1u);
    clearThroughTitle(0.25f);
    VTableEndQueryX(list.get(), occlusion.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 1u);
    VTableEndQueryX(list.get(), occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0u);
    VTableEndQueryX(list.get(), stats.Get(), statsType, 1u);
    snapshotDepth(depthReadbacks[1].Get());

    // Record two actual title-style draws around an internal clear. Both
    // native draw contributions must survive the exclusion.
    const auto blit = ScarlettDepthPlaneBlitPass::AcquireForDevice(gpu.device.Get());
    const auto draw = [&] {
        return blit && blit->RecordBlit(cmd, depth.Get(), shadows[0].shadowResource.Get(), 0u, 0u,
            shadows[0].shadowViewFormat, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &list->transferResources);
    };
    VTableBeginQueryX(list.get(), stats.Get(), statsType, 2u);
    if (!draw()) return ReturnTestBlocked("D24S8 statistics positive draw unavailable");
    clearThroughTitle(0.5f);
    if (!draw()) return ReturnTestBlocked("D24S8 statistics positive draw unavailable");
    VTableEndQueryX(list.get(), stats.Get(), statsType, 2u);
    VTableResolveQueryDataX(list.get(), stats.Get(), statsType, 0u, 3u, queryReadback.Get(), 0u);
    VTableResolveQueryDataX(list.get(), occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0u, 1u,
        queryReadback.Get(), 3u * sizeof(Stats));
    VTableResolveQueryDataX(list.get(), occlusion.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 1u, 1u,
        queryReadback.Get(), 3u * sizeof(Stats) + sizeof(UINT64));
    ID3D12CommandList* batch[]{cmd};
    if (FAILED(ScarlettCommandList::Close(list.get())) || !gpu.SubmitAndWait(batch, 1u, reason) ||
        !gpu.CheckNoDebugErrors(reason)) {
        std::printf("FAIL: valid D24S8 statistics recording: %s\n", reason.c_str());
        return 1;
    }
    std::array<Stats, 3u> counts{};
    std::array<UINT64, 2u> samples{};
    std::array<UINT32, 2u> depthWords{};
    if (!gpu.ReadbackBytes(queryReadback.Get(), 0u, counts.data(), sizeof(counts)) ||
        !gpu.ReadbackBytes(queryReadback.Get(), sizeof(counts), samples.data(), sizeof(samples)) ||
        !gpu.ReadbackBytes(depthReadbacks[0].Get(), 0u, &depthWords[0], sizeof(UINT32)) ||
        !gpu.ReadbackBytes(depthReadbacks[1].Get(), 0u, &depthWords[1], sizeof(UINT32))) {
        return ReturnTestBlocked("D24S8 statistics readback unavailable");
    }
    std::printf("D24S8 stats: debug_errors=0; draw-path IA/CS=%llu/%llu; pack-path IA/CS=%llu/%llu; "
                "title-work IA/CS=%llu/%llu; ordinary/binary samples=%llu/%llu\n",
        counts[0].IAVertices, counts[0].CSInvocations, counts[1].IAVertices, counts[1].CSInvocations,
        counts[2].IAVertices, counts[2].CSInvocations, samples[0], samples[1]);
    // A path that simply omits a seed or write-back is not accepted as a fix.
    if ((depthWords[0] & 0x00FFFFFFu) != 0x00BFFFFFu || (depthWords[1] & 0x00FFFFFFu) != 0x00400000u) {
        std::printf("FAIL: D24S8 statistics depth pixels=%08X/%08X\n", depthWords[0], depthWords[1]);
        return 1;
    }
    const Stats empty{};
    if (std::memcmp(&counts[0], &empty, sizeof(Stats)) || std::memcmp(&counts[1], &empty, sizeof(Stats)) ||
        counts[2].IAVertices != 6u || counts[2].IAPrimitives != 2u || counts[2].CSInvocations != 0u ||
        samples[0] != 0u || samples[1] != 0u) {
        std::puts("FAIL: D24S8 query counts include internal work or omit submitted title work");
        return 1;
    }
    std::puts("PASS: D24S8 internal depth work is invisible to pipeline statistics and occlusion");
    return kTestRcPass;
}

int RunDepthTwinPipelineStatisticsGuard()
{
    using namespace d3d12_internal;
    using namespace cmdlist_core_detail;
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;
    namespace query_fixture = pc_compat::tests::c03_p05_oracles::detail;

    query_fixture::DebugGpuContext gpu;
    std::string reason;
    if (!gpu.Init(reason)) return ReturnTestBlocked(reason.c_str());
    query_fixture::ResourceCleanupGuard cleanup;
    const auto bridge = std::make_shared<Bridge>(gpu.device.Get());
    auto list = gpu.CreateScarlettList();
    if (!list) return ReturnTestBlocked("D24S8 statistics list creation failed");
    auto* const listVtbl = reinterpret_cast<ID3D12GraphicsCommandList*>(list.get());
    list->descriptors = bridge;
    bridge->SetCpuCopyMirrorEnabled(false);

    alignas(32) std::array<Bridge::CpuMirrorToken, 2u> titleStorage{};
    const UINT64 title = reinterpret_cast<UINT64>(titleStorage.data());
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu{static_cast<SIZE_T>(title)};
    Bridge::HeapOptions options{};
    options.xboxCpu = {title, sizeof(Bridge::CpuMirrorToken)};
    options.xboxGpu = {title, sizeof(Bridge::CpuMirrorToken)};
    const D3D12_DESCRIPTOR_HEAP_DESC views{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    const D3D12_HEAP_PROPERTIES props{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC depthDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, 8u, 8u, 1u, 1u,
        DXGI_FORMAT_R24G8_TYPELESS, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    ComPtr<ID3D12Resource> depth, predicate, statsReadback;
    ComPtr<ID3D12QueryHeap> occ;
    const D3D12_QUERY_HEAP_DESC occDesc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 2u, 0u};
    if (FAILED(bridge->CreateHeap(views, options, heap)) ||
        FAILED(gpu.device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &depthDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depth))) ||
        FAILED(gpu.device->CreateQueryHeap(&occDesc, IID_PPV_ARGS(&occ))) ||
        FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_DEFAULT, sizeof(UINT64), D3D12_RESOURCE_STATE_PREDICATION,
            D3D12_RESOURCE_FLAG_NONE, predicate, cleanup)) ||
        FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_READBACK, 2u * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1),
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE, statsReadback, cleanup))) {
        return ReturnTestBlocked("D24S8 statistics fixture resources unavailable");
    }
    cleanup.Track(depth.Get());
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    std::vector<Bridge::UavShadowEntry> shadows;
    if (FAILED(bridge->CreateUnorderedAccessView(depth.Get(), nullptr, &uav, cpu)) ||
        bridge->CollectUavShadowsForGpuRange({title}, 1u, shadows) != 1u ||
        !shadows[0].isDepthStencil || shadows[0].sourceNativeResource.Get() != depth.Get()) {
        std::puts("FAIL: D24S8 did not publish a real depth UAV twin");
        return 1;
    }
    const auto clearThroughTitle = [&] {
        const FLOAT values[]{0.75f, 0.0f, 0.0f, 0.0f};
        VTableClearUnorderedAccessViewFloatX(list.get(), {title}, cpu, depth.Get(), values, 0u, nullptr);
    };

    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
    const bool supportsStats1 = SUCCEEDED(gpu.device->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7))) &&
        options7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    for (const bool useStats1 : {false, true}) {
        if (useStats1 && !supportsStats1) {
            std::puts("Pipeline statistics1 unavailable on this adapter");
            continue;
        }
        const auto type = useStats1 ? D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 : D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
        const D3D12_QUERY_HEAP_DESC queryDesc{
            useStats1 ? D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1 : D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 2u, 0u};
        ComPtr<ID3D12QueryHeap> stats;
        if (FAILED(gpu.device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&stats)))) {
            return ReturnTestBlocked("D24S8 statistics heap creation failed");
        }

        const auto beginStats = [&] {
            // Ending one query must leave the other query active.
            VTableBeginQueryX(list.get(), stats.Get(), type, 0u);
            VTableBeginQueryX(list.get(), stats.Get(), type, 1u);
            VTableEndQueryX(list.get(), stats.Get(), type, 1u);
        };
        for (UINT path = 0u; path < 3u; ++path) {
            if (path == 0u) {
                // ClearUAV reaches the seed. Only the title sets predication.
                VTableSetPredicationX(list.get(), predicate.Get(), 0u, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
                beginStats();
                clearThroughTitle();
                const auto* side = FindSideState(list.get());
                if (!side || side->predicationBuffer != predicate.Get() ||
                    side->predicationOp != D3D12_PREDICATION_OP_NOT_EQUAL_ZERO) {
                    std::puts("FAIL: rejecting the depth seed changed title predication");
                    return 1;
                }
            } else {
                // Seed outside the query to isolate copy-back, through the real fallback dispatch recorder.
                cmdlist_binding_detail::ScopedFallbackComputeUavShadowSync scope(list.get(), bridge.get());
                scope.CollectAndPreSync(bridge.get(), title, 1u);
                if (scope.synced.size() != 1u || FAILED(list->recordingStatus)) return 1;
                beginStats();
                if (path == 2u) {
                    VTableBeginQueryX(list.get(), occ.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0u);
                    VTableBeginQueryX(list.get(), occ.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 1u);
                }
                const size_t retainedBefore = list->transferResources.size();
                scope.Finish(true);
                if (list->transferResources.size() != retainedBefore) {
                    std::puts("FAIL: rejected depth write-back retained internal pass resources");
                    return 1;
                }
                if (path == 2u) {
                    VTableEndQueryX(list.get(), occ.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0u);
                    VTableEndQueryX(list.get(), occ.Get(), D3D12_QUERY_TYPE_BINARY_OCCLUSION, 1u);
                }
            }
            VTableEndQueryX(list.get(), stats.Get(), type, 0u);
            const auto* side = FindSideState(list.get());
            if (!side || !side->depthTwinPipelineStatisticsConflict || side->openNativeQueries != 0u ||
                ScarlettCommandList::Close(list.get()) != DXGI_ERROR_UNSUPPORTED || !list->closed) {
                std::printf("FAIL: D24S8 query conflict did not reject and close the recording, path=%u type=%u\n",
                    path, static_cast<UINT>(type));
                return 1;
            }
            if (FAILED(listVtbl->Reset(gpu.allocator.Get(), nullptr)) ||
                side->depthTwinPipelineStatisticsConflict || side->openNativePipelineStatisticsQueries != 0u ||
                side->predicationBuffer || FAILED(list->recordingStatus)) {
                std::puts("FAIL: D24S8 query conflict persisted after Reset");
                return 1;
            }
        }

        // A title draw and an empty query are both valid. Real D24S8 seed
        // and copy-back before/after the scopes must not affect either query.
        clearThroughTitle();
        const auto blitPass = ScarlettDepthPlaneBlitPass::AcquireForDevice(gpu.device.Get());
        VTableBeginQueryX(list.get(), stats.Get(), type, 0u);
        auto* const cmd = list->desktop.Get();
        const auto& shadow = shadows[0];
        if (!blitPass || !blitPass->RecordBlit(cmd, depth.Get(), shadow.shadowResource.Get(),
                0u, 0u, shadow.shadowViewFormat, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &list->transferResources)) {
            std::puts("FAIL: recording the reference title draw");
            return 1;
        }
        VTableEndQueryX(list.get(), stats.Get(), type, 0u);
        VTableBeginQueryX(list.get(), stats.Get(), type, 1u);
        VTableEndQueryX(list.get(), stats.Get(), type, 1u);
        VTableResolveQueryDataX(list.get(), stats.Get(), type, 0u, 2u, statsReadback.Get(), 0u);
        clearThroughTitle();
        ID3D12CommandList* batch[]{cmd};
        if (FAILED(ScarlettCommandList::Close(list.get())) || !gpu.SubmitAndWait(batch, 1u, reason) ||
            !gpu.CheckNoDebugErrors(reason)) {
            std::printf("FAIL: valid statistics/D24S8 recording failed: %s\n", reason.c_str());
            return 1;
        }
        const SIZE_T resultStride = useStats1 ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) :
            sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        D3D12_QUERY_DATA_PIPELINE_STATISTICS draw{}, empty{};
        if (!gpu.ReadbackBytes(statsReadback.Get(), 0u, &draw, sizeof(draw)) ||
            !gpu.ReadbackBytes(statsReadback.Get(), resultStride, &empty, sizeof(empty)) ||
            draw.IAVertices != 3u || draw.IAPrimitives != 1u || draw.VSInvocations != 3u ||
            draw.CSInvocations != 0u || empty.IAVertices != 0u || empty.CSInvocations != 0u) {
            std::puts("FAIL: native statistics for a title draw or an empty query are wrong");
            return 1;
        }
        if (FAILED(listVtbl->Reset(gpu.allocator.Get(), nullptr))) return 1;
    }
    std::puts("PASS: D24S8 seed and both write-back paths reject open statistics; valid scopes resolve on GPU");
    return kTestRcPass;
}

// Historical ID: BUG-D Oracle D4a (two same-size distinct D32_FLOAT DSVs never conflate).
int RunDepthTwinDualDsvIsolation()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;

    DepthTwinGpuFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("BUG-D dual DSV fixture init failed");
    }

    {
        D3D12_RESOURCE_DESC depthDesc{};
        depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depthDesc.Width = DepthTwinGpuFixture::kW;
        depthDesc.Height = DepthTwinGpuFixture::kH;
        depthDesc.DepthOrArraySize = 1u;
        depthDesc.MipLevels = 1u;
        depthDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        depthDesc.SampleDesc = {1u, 0u};
        depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE clearA{};
        clearA.Format = DXGI_FORMAT_D32_FLOAT;
        clearA.DepthStencil = {0.25f, 0u};
        D3D12_CLEAR_VALUE clearB{};
        clearB.Format = DXGI_FORMAT_D32_FLOAT;
        clearB.DepthStencil = {0.875f, 0u};
        D3D12_RESOURCE_DESC twinDesc = depthDesc;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> depthA, depthB, twinA, twinB;
        D3D12_DESCRIPTOR_HEAP_DESC dsvHd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        ComPtr<ID3D12DescriptorHeap> dsvHeap;
        if (FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearA, IID_PPV_ARGS(&depthA))) ||
            FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &depthDesc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearB, IID_PPV_ARGS(&depthB))) ||
            FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinA))) ||
            FAILED(fx.device->CreateCommittedResource(&fx.defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&twinB))) ||
            FAILED(fx.device->CreateDescriptorHeap(&dsvHd, IID_PPV_ARGS(&dsvHeap)))) {
            std::puts("BUG-D BLOCKED: dual DSV resource creation failed");
            return 2;
        }
        const UINT dsvStep = fx.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        const D3D12_CPU_DESCRIPTOR_HANDLE hA = dsvHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE hB{hA.ptr + dsvStep};
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        fx.device->CreateDepthStencilView(depthA.Get(), &dsvDesc, hA);
        fx.device->CreateDepthStencilView(depthB.Get(), &dsvDesc, hB);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 fpBytes = 0ull;
        fx.device->GetCopyableFootprints(&twinDesc, 0u, 1u, 0ull, &fp, nullptr, nullptr, &fpBytes);
        ComPtr<ID3D12Resource> rbA, rbB;
        if (!fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, fpBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, rbA) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, fpBytes, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, rbB)) {
            std::puts("BUG-D BLOCKED: dual DSV readback buffer creation failed");
            return 2;
        }
        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(fx.directAlloc->Reset()) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, fx.directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&cmd)))) {
            std::puts("BUG-D BLOCKED: dual DSV command list creation failed");
            return 2;
        }
        cmd->ClearDepthStencilView(hA, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0u, 0u, nullptr);
        cmd->ClearDepthStencilView(hB, D3D12_CLEAR_FLAG_DEPTH, 0.875f, 0u, 0u, nullptr);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthA.Get(), 0u, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), depthB.Get(), 0u, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);

        ScarlettDescriptorBridge::UavShadowEntry entA{};
        entA.shadowResource = twinA;
        entA.sourceNativeResource = depthA;
        entA.sourceFormat = DXGI_FORMAT_R32_TYPELESS;
        entA.shadowFormat = DXGI_FORMAT_R32_TYPELESS;
        entA.shadowViewFormat = DXGI_FORMAT_R32_FLOAT;
        entA.isDepthStencil = true;
        ScarlettDescriptorBridge::UavShadowEntry entB = entA;
        entB.shadowResource = twinB;
        entB.sourceNativeResource = depthB;
        std::vector<ComPtr<ID3D12Resource>> keepAlive;
        bool clobbered = false;
        if (!fx.bridge->RecordUavShadowPreSync(cmd.Get(), entA, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered) ||
            !fx.bridge->RecordUavShadowPreSync(cmd.Get(), entB, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &keepAlive, &clobbered)) {
            std::puts("FAIL: BUG-D dual same-size DSV pre-sync failed");
            return 1;
        }
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinA.Get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        DepthTwinGpuFixture::EmitBarrier(cmd.Get(), twinB.Get(), 0u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        {
            const auto srcA = DepthTwinGpuFixture::MakeSubresLoc(twinA.Get(), 0u);
            const auto dstA = DepthTwinGpuFixture::MakeFootprintLoc(rbA.Get(), fp);
            cmd->CopyTextureRegion(&dstA, 0u, 0u, 0u, &srcA, nullptr);
            const auto srcB = DepthTwinGpuFixture::MakeSubresLoc(twinB.Get(), 0u);
            const auto dstB = DepthTwinGpuFixture::MakeFootprintLoc(rbB.Get(), fp);
            cmd->CopyTextureRegion(&dstB, 0u, 0u, 0u, &srcB, nullptr);
        }
        if (!fx.RunDirectList(cmd.Get())) {
            std::puts("BUG-D BLOCKED: dual DSV GPU execution failed");
            return 2;
        }
        const D3D12_RANGE noRead{0u, 0u};
        const D3D12_RANGE fpRange{0u, static_cast<SIZE_T>(fpBytes)};
        void *pA = nullptr, *pB = nullptr;
        if (FAILED(rbA->Map(0u, &fpRange, &pA)) || !pA ||
            FAILED(rbB->Map(0u, &fpRange, &pB)) || !pB) {
            std::puts("BUG-D BLOCKED: dual DSV readback map failed");
            return 2;
        }
        bool dualOk = true;
        for (UINT y = 0u; y < DepthTwinGpuFixture::kH && dualOk; ++y) {
            const auto* rowA = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(pA) + UINT64{y} * fp.Footprint.RowPitch);
            const auto* rowB = reinterpret_cast<const float*>(
                static_cast<const uint8_t*>(pB) + UINT64{y} * fp.Footprint.RowPitch);
            for (UINT x = 0u; x < DepthTwinGpuFixture::kW; ++x) {
                if (rowA[x] != 0.25f || rowB[x] != 0.875f) {
                    dualOk = false;
                    break;
                }
            }
        }
        rbA->Unmap(0u, &noRead);
        rbB->Unmap(0u, &noRead);
        if (!dualOk) {
            std::puts("FAIL: BUG-D two same-size distinct DSVs readback mismatch");
            return 1;
        }
    }

    std::puts("PASS: two same-size distinct D32_FLOAT DSV depth twins isolation verified");
    return kTestRcPass;
}

// Historical ID: BUG-D Oracle D4b (cross-queue Compute producer -> Fence Wait -> Direct consumer 64-dword GPU readback).
int RunCrossQueueComputeDirectReadback()
{
    using namespace pc_compat;
    using Microsoft::WRL::ComPtr;

    DepthTwinGpuFixture fx;
    if (!fx.Init()) {
        return ReturnTestBlocked("BUG-D cross-queue fixture init failed");
    }
    const D3D12_RANGE noRead{0u, 0u};

    {
        // Cross-queue Compute producer -> Fence Wait -> Direct consumer readback (64 dwords)
        static constexpr char kCrossQueueHlsl[] =
            "RWByteAddressBuffer g_bvh : register(u0);\n"
            "[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
            "  g_bvh.Store(id.x * 4u, 0xB0700000u | id.x);\n"
            "}\n";
        std::vector<uint8_t> csBc;
        if (!CompileOracleCs50(kCrossQueueHlsl, csBc)) {
            std::puts("BUG-D BLOCKED: cross-queue CS compile failed");
            return 2;
        }
        D3D12_ROOT_PARAMETER uavParam{};
        uavParam.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        uavParam.Descriptor = {0u, 0u};
        uavParam.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc{1u, &uavParam, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3D12RootSignature> csRoot;
        if (!SerializeOracleRootSignature(fx.device.Get(), rsDesc, csRoot)) {
            std::puts("BUG-D BLOCKED: cross-queue root sig failed");
            return 2;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC csDesc{};
        csDesc.pRootSignature = csRoot.Get();
        csDesc.CS = {csBc.data(), csBc.size()};
        ComPtr<ID3D12PipelineState> csPso;
        ComPtr<ID3D12Resource> bvhBuf, bvhRb;
        ComPtr<ID3D12GraphicsCommandList> compCmd, dirCmd;
        if (FAILED(fx.device->CreateComputePipelineState(&csDesc, IID_PPV_ARGS(&csPso))) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_DEFAULT, 256ull, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, bvhBuf) ||
            !fx.CreateBuf(D3D12_HEAP_TYPE_READBACK, 256ull, D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_FLAG_NONE, bvhRb) ||
            FAILED(fx.computeAlloc->Reset()) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, fx.computeAlloc.Get(),
                nullptr, IID_PPV_ARGS(&compCmd))) ||
            FAILED(fx.directAlloc->Reset()) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, fx.directAlloc.Get(),
                nullptr, IID_PPV_ARGS(&dirCmd)))) {
            std::puts("BUG-D BLOCKED: cross-queue resource/list setup failed");
            return 2;
        }
        DepthTwinGpuFixture::EmitBarrier(compCmd.Get(), bvhBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        compCmd->SetComputeRootSignature(csRoot.Get());
        compCmd->SetPipelineState(csPso.Get());
        compCmd->SetComputeRootUnorderedAccessView(0u, bvhBuf->GetGPUVirtualAddress());
        compCmd->Dispatch(1u, 1u, 1u);
        DepthTwinGpuFixture::EmitBarrier(compCmd.Get(), bvhBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (FAILED(compCmd->Close())) {
            std::puts("BUG-D BLOCKED: cross-queue compute Close failed");
            return 2;
        }
        ID3D12CommandList* compLists[]{compCmd.Get()};
        fx.computeQueue->ExecuteCommandLists(1u, compLists);
        const UINT64 prodVal = ++fx.fenceVal;
        if (FAILED(fx.computeQueue->Signal(fx.fence.Get(), prodVal)) ||
            FAILED(fx.directQueue->Wait(fx.fence.Get(), prodVal))) {
            std::puts("BUG-D BLOCKED: cross-queue fence sync failed");
            return 2;
        }
        DepthTwinGpuFixture::EmitBarrier(dirCmd.Get(), bvhBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        dirCmd->CopyBufferRegion(bvhRb.Get(), 0ull, bvhBuf.Get(), 0ull, 256ull);
        if (!fx.RunDirectList(dirCmd.Get())) {
            std::puts("BUG-D BLOCKED: cross-queue direct execution failed");
            return 2;
        }
        void* bvhPtr = nullptr;
        const D3D12_RANGE bvhRange{0u, 256u};
        if (FAILED(bvhRb->Map(0u, &bvhRange, &bvhPtr)) || !bvhPtr) {
            std::puts("BUG-D BLOCKED: cross-queue readback map failed");
            return 2;
        }
        const auto* bvhWords = static_cast<const uint32_t*>(bvhPtr);
        bool xqOk = true;
        for (UINT i = 0u; i < 64u; ++i) {
            if (bvhWords[i] != (0xB0700000u | i)) {
                xqOk = false;
                break;
            }
        }
        bvhRb->Unmap(0u, &noRead);
        if (!xqOk) {
            std::puts("FAIL: BUG-D cross-queue compute->direct GPU readback mismatch");
            return 1;
        }
    }

    std::puts("PASS: cross-queue Compute producer -> Fence Wait -> Direct consumer GPU readback verified");
    return kTestRcPass;
}

} // namespace

void RegisterDepthTwinsAndPsoIndirectCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(MakeCaseSpec(
        "mrt-explicit-null-rtv", "rendering", "graphics", kDepGpu, true, true, false,
        "MRT explicit/typed null hole keeps later output slots and rejects incompatible RTVs",
        []() { return RunMrtExplicitNullRtvs(); }));
    cases.push_back(MakeCaseSpec(
        "quad-sample-mask", "rendering", "graphics", kDepGpu, true, true, false,
        "Uniform quad sample mask verification",
        []() { return RunUniformQuadSampleMask(); }));
    cases.push_back(MakeCaseSpec(
        "compute-pso-pending-fail-closed", "rendering", "pso-indirect,compute", kDepGpu, true, true, false,
        "Direct DispatchX and indirect ExecuteIndirectX fail-closed when compute PSO is pending",
        []() { return RunComputePsoPendingFailClosed(); }));
    cases.push_back(MakeCaseSpec(
        "indirect-gpu-producer-and-cpu-uma-records", "rendering", "pso-indirect,compute,uma", kDepGpu, true, true, false,
        "GPU producer -> ExecuteIndirect consumer readback and CPU-authored UMA indirect records",
        []() { return RunIndirectGpuProducerAndCpuUmaRecords(); }));
    cases.push_back(MakeCaseSpec(
        "indirect-compute-root-constant-shadow", "rendering", "pso-indirect,compute", kDepGpu, true, true, false,
        "GPU-written root constants reset exactly and preserve sibling words and parameters",
        &RunIndirectComputeRootConstantShadow));
    cases.push_back(MakeCaseSpec(
        "indirect-mixed-xmem-ownership", "rendering", "pso-indirect,compute,uma", kGpuXmemDeps, true, true, false,
        "Mixed CPU/GPU indirect argument and count ownership on split XMem pages",
        []() { return RunIndirectMixedXmemOwnership(); }));
    cases.push_back(MakeCaseSpec(
        "indirect-projected-bounds-and-first-touch", "rendering", "pso-indirect,projected", kDepGpu, true, true, false,
        "Projected indirect argument/count lazy window first touch, GPU dispatch, and logical bounds",
        []() { return RunIndirectProjectedBoundsAndFirstTouch(); }));
    cases.push_back(MakeCaseSpec(
        "depth-twin-d16-multislice", "rendering", "depth-twins", kDepGpu, true, true, false,
        "6-slice D16_UNORM multi-slice depth twin GPU readback",
        []() { return RunDepthTwinD16Multislice(); }));
    cases.push_back(MakeCaseSpec(
        "depth-twin-d32s8-stencil-preserve", "rendering", "depth-twins", kDepGpu, true, true, false,
        "D32_FLOAT_S8X24_UINT depth twin pre/post sync and stencil preservation GPU readback",
        []() { return RunDepthTwinD32S8StencilPreserve(); }));
    cases.push_back(MakeCaseSpec(
        "depth-twin-d24s8-planes-and-compute-reject", "rendering", "depth-twins", kDepGpu, true, true, false,
        "D24_UNORM_S8_UINT compute-queue rejection and divergent-plane depth+stencil preservation",
        []() { return RunDepthTwinD24S8PlanesAndComputeReject(); }));
    cases.push_back(MakeCaseSpec(
        "depth-twin-pipeline-statistics-isolation", "diagnostics", "", kDepGpu, false, true, true,
        "Opt-in oracle for D24S8 internal seed/pack/draw exclusion from title pipeline statistics",
        []() { return RunDepthTwinPipelineStatisticsIsolation(); }));
    cases.push_back(MakeCaseSpec(
        "depth-twin-dual-dsv-isolation", "rendering", "depth-twins", kDepGpu, true, true, false,
        "Two same-size distinct D32_FLOAT DSVs depth twin isolation",
        []() { return RunDepthTwinDualDsvIsolation(); }));
    cases.push_back(MakeCaseSpec(
        "cross-queue-compute-direct-readback", "rendering", "depth-twins,submission", kDepGpu, true, true, false,
        "Cross-queue Compute producer -> Fence Wait -> Direct consumer 64-dword GPU readback",
        []() { return RunCrossQueueComputeDirectReadback(); }));
}

void RegisterC03P05BarriersStateCases(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    const size_t startIdx = cases.size();
    pc_compat::tests::c03_p05_oracles::RegisterC03P05BarriersStateOracleCases(cases);
    pc_compat::tests::RegisterSelfTextureCopyReplayCase(cases);
    pc_compat::tests::RegisterMappedTextureDmaReadbackCase(cases);
    for (size_t i = startIdx; i < cases.size(); ++i) {
        cases[i].mandatory = true;
    }
}

void RegisterDepthTwinPipelineStatisticsGuardCase(std::vector<pc_compat::test_runner::CaseSpec>& cases)
{
    using pc_compat::test_runner::kDepGpu;

    cases.push_back(MakeCaseSpec(
        "depth-twin-pipeline-statistics-guard", "rendering", "depth-twins,queries", kDepGpu, true, true, false,
        "D24S8 seed and copy-back guard plus native pipeline statistics controls",
        []() { return RunDepthTwinPipelineStatisticsGuard(); }));
}

} // namespace pc_compat::uma_coherency_test
