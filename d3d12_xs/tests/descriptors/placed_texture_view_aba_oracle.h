#pragma once

#include "../integration/uma_coherency_common.h"

namespace pc_compat::uma_coherency_test {

// Production title SRV/UAV writers, registry mutation notifications and translated
// tables; the native queue is gated so a CPU-only lookup cannot pass this case.
inline int RunPlacedTextureViewAbaSpan(UINT width)
{
    using Microsoft::WRL::ComPtr;
    using Bridge = ScarlettDescriptorBridge;
    using Registry = ScarlettResourceAddressRegistry;
    using d3d12_internal::ScarlettDevice;
    using translated_detail::MakeTransitionBarrier;
    DirectQueueFixture fx;
    if (!fx.Init()) return ReturnTestSkip("placed texture ABA requires D3D12");
    auto* device = fx.device.Get();
    ScarlettDevice writer{};
    writer.desktop = fx.device;
    writer.resourceRegistry = Registry::Create();
    writer.srvBacking = ScarlettSrvBackingResolver::Create(device, writer.resourceRegistry);
    writer.descriptors = std::make_shared<Bridge>(device, writer.resourceRegistry);
    if (!writer.resourceRegistry || !writer.srvBacking) return kTestRcBlocked;
    auto& bridge = *writer.descriptors;
    writer.resourceRegistry->SetVaMutationCallback(
        [](void* ctx, UINT64 va, UINT64 bytes, bool clear) noexcept {
            static_cast<Bridge*>(ctx)->NotifyRegistryVaMutated(va, bytes, clear);
        }, &bridge);
    struct DetachObserver {
        Registry& registry;
        ~DetachObserver() { registry.SetVaMutationCallback(nullptr, nullptr); }
    } observer{*writer.resourceRegistry};
    bridge.SetCpuCopyMirrorEnabled(true);
    // All 385 source slots fit in the direct bank; two snapshots fit, not three.
    bridge.SetTranslatedHeapLayout(1601u, 0u);
    const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    std::array<Bridge::CpuMirrorToken, 512> tokens{};
    const UINT64 base = reinterpret_cast<UINT64>(tokens.data());
    constexpr UINT start = 8u;
    Bridge::HeapOptions options{};
    options.xboxCpu = options.xboxGpu = {base, stride};
    options.mirrorXboxCpu = true;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        static_cast<UINT>(tokens.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    std::unique_ptr<Bridge::Heap> heap;
    if (stride != sizeof(tokens[0]) || FAILED(bridge.CreateHeap(hd, options, heap)) || !heap ||
        start + width > heap->DirectVisibleCount()) return kTestRcBlocked;
    const UINT64 table = base + UINT64{start} * stride;
    const UINT srvOffset = width - 2u;
    const UINT uavOffset = width - 1u;

    // Two generations x (source, target). Each pair has exactly the same title
    // VAs, formats, shapes, and descriptor payloads, but disjoint GPU storage.
    constexpr std::array<UINT64, 2> titleVa{0x65A4100000ull, 0x65A4200000ull};
    constexpr std::array<float, 4> seeds{0.25f, -1.0f, 0.75f, -1.0f};
    constexpr UINT pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    constexpr UINT step = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 1ull, 1u, 1u, 1u,
        DXGI_FORMAT_R32_FLOAT, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    std::array<ComPtr<ID3D12Resource>, 4> textures;
    ComPtr<ID3D12Resource> upload, readback;
    if (!fx.CreateBuffer(4u * step, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !fx.CreateBuffer(2u * step, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback))
        return kTestRcBlocked;
    const D3D12_RANGE empty{};
    void* data = nullptr;
    if (FAILED(upload->Map(0u, &empty, &data))) return kTestRcBlocked;
    for (UINT i = 0; i < seeds.size(); ++i)
        std::memcpy(static_cast<std::byte*>(data) + i * step, &seeds[i], sizeof(float));
    const D3D12_RANGE written{0u, 3u * step + sizeof(float)};
    upload->Unmap(0u, &written);

    std::array<ComPtr<ID3D12CommandAllocator>, 3> alloc;
    std::array<ComPtr<ID3D12GraphicsCommandList>, 3> lists;
    for (UINT i = 0; i < lists.size(); ++i)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[i]))) ||
            FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[i].Get(), nullptr,
                IID_PPV_ARGS(&lists[i])))) return kTestRcBlocked;
    const auto footprint = [&](ID3D12Resource* buffer, UINT index) {
        D3D12_TEXTURE_COPY_LOCATION location{};
        location.pResource = buffer;
        location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        location.PlacedFootprint = {UINT64{index} * step, {desc.Format, 1u, 1u, 1u, pitch}};
        return location;
    };
    const auto texture = [](ID3D12Resource* resource) {
        D3D12_TEXTURE_COPY_LOCATION location{};
        location.pResource = resource;
        location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        return location;
    };
    for (UINT i = 0; i < textures.size(); ++i) {
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&textures[i])))) return kTestRcBlocked;
        const auto src = footprint(upload.Get(), i), dst = texture(textures[i].Get());
        lists[0]->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        const auto b = MakeTransitionBarrier(textures[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            i % 2u ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        lists[0]->ResourceBarrier(1u, &b);
    }
    const auto submit = [&](UINT list) {
        ID3D12CommandList* batch[]{lists[list].Get()};
        fx.queue->ExecuteCommandLists(1u, batch);
    };
    if (FAILED(lists[0]->Close())) return kTestRcBlocked;
    submit(0u);
    if (!fx.WaitQueue()) return kTestRcBlocked;

    static constexpr char cs[] =
        "Texture2D<float> src:register(t0); RWTexture2D<float> dst:register(u0);"
        "[numthreads(1,1,1)] void main(){ dst[uint2(0,0)] = src.Load(int3(0,0,0)); }";
    const D3D12_DESCRIPTOR_RANGE ranges[]{
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, srvOffset},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, uavOffset}};
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {2u, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rs{1u, &param, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    std::vector<uint8_t> blobs;
    if (!CompileOracleCs50(cs, blobs) || !SerializeOracleRootSignature(device, rs, root)) return kTestRcBlocked;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {blobs.data(), blobs.size()};
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Fence> gate;
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)))) return kTestRcBlocked;

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = desc.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1u;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = desc.Format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    std::array<std::array<uint8_t, 64>, 2> payload{};
    std::memcpy(payload[0].data(), &srv, sizeof(srv));
    std::memcpy(payload[1].data(), &uav, sizeof(uav));
    for (size_t i = 0; i < titleVa.size(); ++i)
        std::memcpy(payload[i].data() + 0x28u, &titleVa[i], sizeof(UINT64));
    std::array<Registry::Registration, 4> registrations;
    std::array<ComPtr<Bridge::DynamicTableLease>, 2> leases;
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, 2> handles{};
    const auto bind = [&](UINT version) {
        for (UINT i = 0; i < 2u; ++i) {
            auto& reg = registrations[2u * version + i];
            reg = writer.resourceRegistry->Register(titleVa[i], 65536u, textures[2u * version + i].Get(), &desc);
            if (!reg.Valid()) return false;
        }
        ScarlettDevice::WriteShaderResourceViewX(&writer, &desc, payload[0].data(), table + UINT64{srvOffset} * stride);
        ScarlettDevice::WriteUnorderedAccessViewX(&writer, &desc, payload[1].data(), table + UINT64{uavOffset} * stride);
        UINT resolved = 0u;
        const HRESULT hr = bridge.ResolveGpuTableForTranslated(table, width, handles[version], nullptr, nullptr, nullptr,
            &leases[version], true, version != 0u, {}, &resolved, width);
        if (FAILED(hr) || !leases[version] || leases[version]->BaseIndex() < heap->DirectVisibleCount() ||
            leases[version]->Count() != width || resolved != width || leases[version]->HasUnresolvedSlot()) {
            std::printf("FAIL: %u-slot generation %u did not receive a full retained table (hr=%08lx)\n",
                width, version, static_cast<unsigned long>(hr));
            return false;
        }
        return true;
    };
    const auto record = [&](UINT version) {
        auto* cl = lists[version + 1u].Get();
        auto* target = textures[version * 2u + 1u].Get();
        ID3D12DescriptorHeap* heaps[]{heap->NativeVisibleHeap()};
        cl->SetDescriptorHeaps(1u, heaps);
        cl->SetComputeRootSignature(root.Get());
        cl->SetPipelineState(pso.Get());
        cl->SetComputeRootDescriptorTable(0u, handles[version]);
        cl->Dispatch(1u, 1u, 1u);
        const auto b = MakeTransitionBarrier(target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cl->ResourceBarrier(1u, &b);
        const auto dst = footprint(readback.Get(), version), src = texture(target);
        cl->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        return SUCCEEDED(cl->Close());
    };
    if (!bind(0u) || !record(0u)) return kTestRcFail;
    if (FAILED(fx.queue->Wait(gate.Get(), 1ull))) return kTestRcBlocked;
    submit(1u);
    const UINT64 oldCompletion = ++fx.fenceVal;
    // Never leave the queue gated on a negative assertion or setup failure.
    const bool replaced = [&] {
        if (FAILED(fx.queue->Signal(fx.fence.Get(), oldCompletion)) ||
            fx.fence->GetCompletedValue() >= oldCompletion || !bind(1u) ||
            handles[0].ptr == handles[1].ptr) return false;
        // Retire the old resource *after* the new title writes. Keep both
        // physical allocations valid so a failure is a wrong pixel, not a GPU fault.
        for (UINT i = 0; i < 2u; ++i) {
            (void)registrations[i].Reset();
            bridge.ForgetMirroredResource(textures[i].Get());
        }
        if (!record(1u)) return false;
        submit(2u);
        return true;
    }();
    const HRESULT released = gate->Signal(1ull);
    const UINT64 end = ++fx.fenceVal;
    if (FAILED(released) || FAILED(fx.queue->Signal(fx.fence.Get(), end)) ||
        FAILED(WaitForFenceProgress(fx.fence.Get(), end, 5000u, device))) return kTestRcFail;
    if (!replaced) {
        std::puts("FAIL: replacement did not publish a distinct SRV/UAV table while the old list was in flight");
        return kTestRcFail;
    }
    if (width == 385u) {
        // Both snapshots remain live. Change the SRV so even a future exact-content
        // cache cannot legally satisfy the third request by sharing an existing lease.
        if (FAILED(bridge.CreateShaderResourceView(textures[1].Get(), &srv,
                {static_cast<SIZE_T>(table + UINT64{srvOffset} * stride)}))) return kTestRcBlocked;
        ComPtr<Bridge::DynamicTableLease> excess;
        D3D12_GPU_DESCRIPTOR_HANDLE excessGpu{1ull};
        UINT excessCount = UINT_MAX;
        const HRESULT hr = bridge.ResolveGpuTableForTranslated(table, width, excessGpu, nullptr, nullptr, nullptr,
            &excess, true, false, {}, &excessCount, width);
        if (hr != E_OUTOFMEMORY || excess || excessGpu.ptr || excessCount) {
            std::puts("FAIL: exhausted exact table published a handle or did not report out of memory");
            return kTestRcFail;
        }
    }
    const D3D12_RANGE reads{0u, step + sizeof(float)};
    if (FAILED(readback->Map(0u, &reads, &data))) return kTestRcBlocked;
    std::array<float, 2> pixels{};
    for (UINT i = 0; i < pixels.size(); ++i)
        std::memcpy(&pixels[i], static_cast<const std::byte*>(data) + i * step, sizeof(float));
    readback->Unmap(0u, &empty);
    if (pixels[0] != seeds[0] || pixels[1] != seeds[2]) {
        std::printf("FAIL: placed-view ABA readback old=%f new=%f (expected 0.25/0.75)\n", pixels[0], pixels[1]);
        return kTestRcFail;
    }
    std::printf("PASS: %u-slot gated table readback old=%.2f new=%.2f\n", width, pixels[0], pixels[1]);
    return kTestRcPass;
}

inline int RunPlacedTextureViewAba()
{
    const int narrow = RunPlacedTextureViewAbaSpan(2u);
    return narrow == kTestRcPass ? RunPlacedTextureViewAbaSpan(385u) : narrow;
}

} // namespace pc_compat::uma_coherency_test
