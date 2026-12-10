#pragma once

#include "../integration/uma_coherency_common.h"

namespace pc_compat::uma_coherency_test {

inline int RunPlacedAliasSrvReadback(bool crossFormat)
{
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;
    using translated_detail::MakeTransitionBarrier;
    DirectQueueFixture fx;
    if (!fx.Init()) return ReturnTestSkip("placed alias SRV requires D3D12");
    auto* const device = fx.device.Get();
    auto registry = ScarlettResourceAddressRegistry::Create();
    if (!registry) return kTestRcBlocked;
    Bridge bridge(device, registry);
    bridge.SetCpuCopyMirrorEnabled(true);
    bridge.SetTranslatedHeapLayout(1601u, 0u);
    registry->SetVaMutationCallback(
        [](void* ctx, UINT64 address, UINT64 bytes, bool clear) noexcept {
            static_cast<Bridge*>(ctx)->NotifyRegistryVaMutated(address, bytes, clear);
        }, &bridge);
    struct DetachObserver {
        ScarlettResourceAddressRegistry& registry;
        ~DetachObserver() { registry.SetVaMutationCallback(nullptr, nullptr); }
    } observer{*registry};
    constexpr auto kViewHeap = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    constexpr auto kProducerFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    const DXGI_FORMAT aliasFormat = crossFormat ? DXGI_FORMAT_R32_UINT : kProducerFormat;
    const UINT stride = device->GetDescriptorHandleIncrementSize(kViewHeap);
    std::array<Bridge::CpuMirrorToken, 64> tokens{};
    const auto base = reinterpret_cast<UINT64>(tokens.data());
    Bridge::HeapOptions options{};
    options.xboxCpu = options.xboxGpu = {base, stride};
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC viewHeapDesc{kViewHeap, static_cast<UINT>(tokens.size()),
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (stride != sizeof(tokens[0]) || FAILED(bridge.CreateHeap(viewHeapDesc, options, heap)) || !heap)
        return kTestRcBlocked;

    constexpr UINT64 kTitleVa = 0x65A5100000ull;
    const D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC aliasDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 4ull, 4u, 1u, 2u,
        aliasFormat, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    auto writerDesc = aliasDesc;
    writerDesc.Format = kProducerFormat;
    writerDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ScarlettResourceLazySpec spec{};
    spec.desktopDevice = device;
    spec.nativeDesc = aliasDesc;
    spec.plannedHeap = defaultHeap;
    spec.estBytes = 65536ull;
    spec.aliasedPoolCandidate = true;
    spec.fn = +[](void*, ScarlettResource&, ScarlettResourceMaterialization&) noexcept -> HRESULT {
        // A same-VA consumer must use the GPU-written target. The standalone
        // allocation is deliberately unavailable in this regression fixture.
        return E_OUTOFMEMORY;
    };
    ComPtr<ID3D12Resource> alias;
    if (FAILED(ScarlettResource::CreateLazy(spec, kTitleVa, 65536ull, true,
            IID_PPV_ARGS(&alias), registry, &aliasDesc))) return kTestRcBlocked;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = aliasFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MostDetailedMip = 1u;
    srv.Texture2D.MipLevels = 1u;
    if (FAILED(bridge.CreateShaderResourceView(alias.Get(), &srv, {static_cast<SIZE_T>(base)}))) {
        std::puts("FAIL: authoring a placed pool SRV attempted a standalone allocation before the writer exists");
        return kTestRcFail;
    }
    const auto authoredToken = tokens[0];

    const char* const shader = crossFormat
        ? "Texture2D<uint> src:register(t0); RWBuffer<uint> dst:register(u0);"
          "[numthreads(1,1,1)] void main(){ dst[0] = src.Load(int3(0,0,0)); }"
        : "Texture2D<float4> src:register(t0); RWBuffer<uint> dst:register(u0);"
          "[numthreads(1,1,1)] void main(){ uint4 b = (uint4)round(src.Load(int3(0,0,0)) * 255);"
          "dst[0] = b.x | (b.y << 8) | (b.z << 16) | (b.w << 24); }";
    const D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, 1u}};
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {2u, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{1u, &param, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    std::vector<uint8_t> bytecode;
    if (!CompileOracleCs50(shader, bytecode) || !SerializeOracleRootSignature(device, rootDesc, root))
        return kTestRcBlocked;
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    ComPtr<ID3D12PipelineState> pso;
    const D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2u,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))) ||
        FAILED(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)))) return kTestRcBlocked;

    ComPtr<ID3D12Resource> out, readback;
    const D3D12_RESOURCE_DESC outDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4ull, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &outDesc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&out))) ||
        !fx.CreateBuffer(8u, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback))
        return kTestRcBlocked;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = 1u;
    if (FAILED(bridge.CreateUnorderedAccessView(out.Get(), nullptr, &uav, {static_cast<SIZE_T>(base + stride)})))
        return kTestRcBlocked;

    constexpr std::array<UINT32, 2> expected{0x08040201u, 0x40201008u};
    auto& twinRegistry = srv_backing::CrossFormatAliasTwinRegistry::Instance();
    // Keep both allocations alive even after retirement so stale selection
    // produces the old pixel and cannot pass through a native pointer ABA.
    std::array<ComPtr<ID3D12Resource>, expected.size()> targets;
    for (auto& producer : targets) {
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &writerDesc,
                D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&producer)))) return kTestRcBlocked;
    }
    struct ForgetTwins {
        srv_backing::CrossFormatAliasTwinRegistry& registry;
        const std::array<ComPtr<ID3D12Resource>, 2>& targets;
        ~ForgetTwins() { for (const auto& target : targets) registry.OnSourceDestroyed(target.Get()); }
    } forgetTwins{twinRegistry, targets};
    for (UINT generation = 0u; generation < targets.size(); ++generation) {
        auto* const producer = targets[generation].Get();
        auto registration = registry->Register(kTitleVa, 65536ull, producer, &writerDesc);
        if (!registration.Valid()) return kTestRcBlocked;
        D3D12_GPU_DESCRIPTOR_HANDLE table{};
        ComPtr<Bridge::DynamicTableLease> lease;
        UINT count = 0u;
        if (FAILED(bridge.ResolveGpuTableForTranslated(base, 2u, table, nullptr, nullptr, nullptr,
                &lease, true, generation != 0u, {}, &count, 2u)) || !lease || count != 2u ||
            lease->HasUnresolvedSlot() || std::memcmp(&authoredToken, tokens.data(), sizeof(authoredToken)) != 0) {
            std::puts("FAIL: a late producer did not resolve the original placed alias token");
            return kTestRcFail;
        }
        const auto summary = lease->ResourceAccessSummary();
        if (!summary || summary->textureEntries.size() != 1u) return kTestRcFail;
        auto* const bound = summary->textureEntries.front().resource;
        if (crossFormat ? !twinRegistry.IsTrackedTwin(bound) : bound != producer) {
            std::puts("FAIL: the table did not bind the expected producer or cross-format twin");
            return kTestRcFail;
        }

        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
                IID_PPV_ARGS(&cmd)))) return kTestRcBlocked;
        auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = kProducerFormat;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(producer, &rtvDesc, rtv);
        constexpr float unusedMip[]{1.f, 1.f, 1.f, 1.f};
        cmd->ClearRenderTargetView(rtv, unusedMip, 0u, nullptr);
        rtvDesc.Texture2D.MipSlice = 1u;
        rtv.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        device->CreateRenderTargetView(producer, &rtvDesc, rtv);
        float color[4]{};
        for (UINT channel = 0u; channel < std::size(color); ++channel)
            color[channel] = static_cast<float>((expected[generation] >> (8u * channel)) & 0xffu) / 255.f;
        cmd->ClearRenderTargetView(rtv, color, 0u, nullptr);
        const auto producerReadable = MakeTransitionBarrier(producer, D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1u, &producerReadable);
        std::vector<ComPtr<ID3D12Resource>> transfers;
        if (crossFormat) {
            twinRegistry.MarkSourceWritten(producer);
            const auto sourceState = +[](void*, ID3D12Resource*, std::span<const D3D12_RESOURCE_STATES>&) noexcept {
                return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            };
            const UINT copied = twinRegistry.SyncBoundTwins(device, cmd.Get(), 1ull, &bound, 1u,
                &transfers, nullptr, 0u, sourceState);
            twinRegistry.OnCommandListClosing(cmd.Get(), 1ull);
            if (copied != 1u) return kTestRcFail;
        }
        ID3D12DescriptorHeap* heaps[]{heap->NativeVisibleHeap()};
        cmd->SetDescriptorHeaps(1u, heaps);
        cmd->SetComputeRootSignature(root.Get());
        cmd->SetComputeRootDescriptorTable(0u, table);
        cmd->Dispatch(1u, 1u, 1u);
        const auto outReadable = MakeTransitionBarrier(out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd->ResourceBarrier(1u, &outReadable);
        cmd->CopyBufferRegion(readback.Get(), generation * sizeof(UINT32), out.Get(), 0u, sizeof(UINT32));
        const auto outWritable = MakeTransitionBarrier(out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1u, &outWritable);
        if (FAILED(cmd->Close())) return kTestRcFail;
        ID3D12CommandList* batch[]{cmd.Get()};
        fx.queue->ExecuteCommandLists(1u, batch);
        if (!fx.WaitQueue()) return kTestRcFail;
    }
    const D3D12_RANGE readRange{0u, sizeof(expected)};
    const D3D12_RANGE noWrites{};
    void* mapped = nullptr;
    if (FAILED(readback->Map(0u, &readRange, &mapped))) return kTestRcBlocked;
    std::array<UINT32, expected.size()> pixels{};
    std::memcpy(pixels.data(), mapped, sizeof(pixels));
    readback->Unmap(0u, &noWrites);
    if (pixels != expected) {
        std::printf("FAIL: %s placed alias readback %08x/%08x, expected %08x/%08x\n",
            crossFormat ? "cross-format" : "same-format", pixels[0], pixels[1], expected[0], expected[1]);
        return kTestRcFail;
    }
    return kTestRcPass;
}

inline int RunPlacedAliasSrv()
{
    const int sameFormat = RunPlacedAliasSrvReadback(false);
    return sameFormat == kTestRcPass ? RunPlacedAliasSrvReadback(true) : sameFormat;
}

} // namespace pc_compat::uma_coherency_test
