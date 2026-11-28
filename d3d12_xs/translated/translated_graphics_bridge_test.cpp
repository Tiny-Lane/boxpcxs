#include "translated_graphics_bridge.h"

#include "../scarlett_compute_binding.h"

#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <cstdio>
#include <cstdlib>

namespace {

using Microsoft::WRL::ComPtr;
namespace cache = pc_compat::translated_shader_cache;
namespace gfx = pc_compat::translated_gfx;
namespace compute = pc_compat::scarlett_compute;

void Check(bool ok, const char* expression, int line)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expression);
        std::exit(1);
    }
}

void CheckHr(HRESULT hr, const char* expression, int line)
{
    if (FAILED(hr)) {
        std::fprintf(stderr, "HRESULT 0x%08lx\n", static_cast<unsigned long>(hr));
        Check(false, expression, line);
    }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)
#define CHECK_HR(expression) CheckHr((expression), #expression, __LINE__)

template<class T>
T LoadSystemProc(const wchar_t* dll, const char* proc)
{
    const auto module = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(module != nullptr);
    const auto address = GetProcAddress(module, proc);
    CHECK(address != nullptr);
    return std::bit_cast<T>(address);
}

gfx::ShaderSha256 Sha(std::string_view hex)
{
    CHECK(hex.size() == 64);
    gfx::ShaderSha256 hash{};
    const auto digit = [](char ch) { return ch <= '9' ? ch - '0' : ch - 'a' + 10; };
    for (size_t i = 0; i < hash.size(); ++i) {
        hash[i] = static_cast<uint8_t>(16 * digit(hex[i * 2]) + digit(hex[i * 2 + 1]));
    }
    return hash;
}

cache::TranslatedShaderRecord Load(cache::PackCache& pack, cache::Stage stage, std::string_view sha)
{
    const auto key = Sha(sha);
    const auto* index = pack.FindIndexEntry(stage, key);
    CHECK(index != nullptr);
    cache::TranslatedShaderRecord record;
    CHECK(pack.LoadRecordFromEntry(*index, record));
    CHECK(record.sourceSha256 == key);
    CHECK(record.viewHeapLimit == pack.Header().viewHeapLimit);
    return record;
}

cache::TranslatedStagePlan StagePlan(const cache::TranslatedShaderRecord& record, UINT param)
{
    return {record.stage, param, record.userDataDwords, record.featureMask, record.userData};
}

D3D12_SHADER_BYTECODE Bytecode(const cache::TranslatedShaderRecord& record)
{
    return {record.dxil.data(), record.dxil.size()};
}

ComPtr<ID3D12Resource> Resource(ID3D12Device* device, D3D12_HEAP_TYPE type,
                              const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state,
                              const D3D12_CLEAR_VALUE* clear = nullptr)
{
    ComPtr<ID3D12Resource> resource;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    CHECK_HR(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                            clear, IID_PPV_ARGS(resource.GetAddressOf())));
    return resource;
}

ComPtr<ID3D12Resource> Buffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE type)
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return Resource(device, type, desc, type == D3D12_HEAP_TYPE_UPLOAD ?
        D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST);
}

ComPtr<ID3D12DescriptorHeap> Heap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count,
                                D3D12_DESCRIPTOR_HEAP_FLAGS flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
{
    D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, flags, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK_HR(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.GetAddressOf())));
    return heap;
}

void Write(ID3D12Resource* buffer, const void* data, size_t size)
{
    const D3D12_RANGE noRead{0, 0};
    void* mapped = nullptr;
    CHECK_HR(buffer->Map(0, &noRead, &mapped));
    std::memcpy(mapped, data, size);
    const D3D12_RANGE written{0, size};
    buffer->Unmap(0, &written);
}

constexpr UINT kSize = 16;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

struct Fixture {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> info;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12DescriptorHeap> views, samplers, rtvHeap;
    ComPtr<ID3D12Resource> target;
    UINT64 signal = 0;

    Fixture(ID3D12Device* adapter, UINT limit) : device(adapter)
    {
        CHECK_HR(device.As(&info));
        info->ClearStoredMessages();
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        CHECK_HR(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf())));
        CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(allocator.GetAddressOf())));
        CHECK_HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                          IID_PPV_ARGS(list.GetAddressOf())));
        CHECK_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));
        views = Heap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, limit + 1);
        samplers = Heap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                        D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE);
        rtvHeap = Heap(device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = desc.Height = kSize;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = kFormat;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = kFormat;
        clear.Color[0] = clear.Color[2] = clear.Color[3] = 1;
        target = Resource(device.Get(), D3D12_HEAP_TYPE_DEFAULT, desc,
                          D3D12_RESOURCE_STATE_RENDER_TARGET, &clear);
        device->CreateRenderTargetView(target.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
        RawSrv(limit);
        D3D12_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        auto handle = samplers->GetCPUDescriptorHandleForHeapStart();
        const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (UINT i = 0; i < D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE; ++i) {
            device->CreateSampler(&sampler, handle);
            handle.ptr += step;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE View(UINT index) const
    {
        auto handle = views->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T{index} *
            device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        return handle;
    }

    void RawSrv(UINT index)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.Buffer.NumElements = 1;
        desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(nullptr, &desc, View(index));
    }

    void Cbv(UINT index, ID3D12Resource* buffer, UINT size)
    {
        const D3D12_CONSTANT_BUFFER_VIEW_DESC view{buffer->GetGPUVirtualAddress(), size};
        device->CreateConstantBufferView(&view, View(index));
    }

    void Begin()
    {
        const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        const float clear[]{1, 0, 1, 1};
        list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(kSize), static_cast<float>(kSize), 0, 1};
        const D3D12_RECT rect{0, 0, kSize, kSize};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &rect);
    }

    void TargetBarrier(D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {target.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        list->ResourceBarrier(1, &barrier);
    }

    void CheckDebug(bool rootSignatureSetup = false)
    {
        UINT64 problems = 0;
        const auto count = info->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T size = 0;
            CHECK_HR(info->GetMessage(i, nullptr, &size));
            std::vector<char> storage(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            CHECK_HR(info->GetMessage(i, message, &size));
            if (rootSignatureSetup && message->ID == D3D12_MESSAGE_ID_DEPRECATED_API &&
                message->Severity == D3D12_MESSAGE_SEVERITY_WARNING &&
                std::strstr(message->pDescription, "ID3D12Device::CheckFeatureSupport is superseded")) {
                continue;
            }
            if (message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
                ++problems;
                std::fprintf(stderr, "D3D12 %u: %s\n",
                             static_cast<UINT>(message->ID), message->pDescription);
            }
        }
        CHECK(problems == 0);
        info->ClearStoredMessages();
    }

    void Submit()
    {
        CheckDebug();
        CHECK_HR(list->Close());
        ID3D12CommandList* const lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        CHECK_HR(queue->Signal(fence.Get(), ++signal));
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CHECK(event != nullptr);
        CHECK_HR(fence->SetEventOnCompletion(signal, event));
        CHECK(WaitForSingleObject(event, 20000) == WAIT_OBJECT_0);
        CloseHandle(event);
        CHECK_HR(device->GetDeviceRemovedReason());
        CheckDebug();
    }

    void Reset()
    {
        CHECK_HR(allocator->Reset());
        CHECK_HR(list->Reset(allocator.Get(), nullptr));
    }

    void ExpectCenter(const std::array<uint8_t, 4>& expected)
    {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 bytes = 0;
        const auto desc = target->GetDesc();
        device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
        auto readback = Buffer(device.Get(), bytes, D3D12_HEAP_TYPE_READBACK);
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = target.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        TargetBarrier(D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        TargetBarrier(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Submit();
        const size_t offset = static_cast<size_t>(footprint.Offset) +
            (kSize / 2) * footprint.Footprint.RowPitch + (kSize / 2) * 4;
        const D3D12_RANGE read{offset, offset + expected.size()};
        void* mapping = nullptr;
        CHECK_HR(readback->Map(0, &read, &mapping));
        CHECK(std::memcmp(static_cast<const uint8_t*>(mapping) + offset,
                          expected.data(), expected.size()) == 0);
        const D3D12_RANGE noWrite{0, 0};
        readback->Unmap(0, &noWrite);
        Reset();
    }
};

D3D12_GRAPHICS_PIPELINE_STATE_DESC BasePso(ID3D12RootSignature* root)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.SampleMask = UINT_MAX;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = kFormat;
    desc.SampleDesc.Count = 1;
    return desc;
}

bool ResolveTable(void* context, UINT64 title, gfx::ResolvedGraphicsTable& out) noexcept
{
    if (title > UINT_MAX) {
        return false;
    }
    out = {static_cast<ID3D12DescriptorHeap*>(context), static_cast<UINT>(title), false};
    return true;
}

bool ResolveSamplerTable(void* context, UINT64 title, gfx::ResolvedGraphicsTable& out) noexcept
{
    if (title > UINT_MAX) {
        return false;
    }
    out = {static_cast<ID3D12DescriptorHeap*>(context), static_cast<UINT>(title), true};
    return true;
}

bool ResolveVa(void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type,
               compute::ResolvedRootGpuVa& out) noexcept
{
    auto* resource = static_cast<ID3D12Resource*>(context);
    if (!resource || titleVa != 0x1000 || type != D3D12_ROOT_PARAMETER_TYPE_SRV) {
        return false;
    }
    out.resource = resource;
    out.desc = resource->GetDesc();
    out.gpuVirtualAddress = resource->GetGPUVirtualAddress() + 16u;
    out.remainingBytes = out.desc.Width - 16u;
    return true;
}

bool MakeBoundedTestRootView(void*, ID3D12DescriptorHeap* heap, D3D12_ROOT_PARAMETER_TYPE type,
                             const compute::ResolvedRootGpuVa& root,
                             D3D12_GPU_DESCRIPTOR_HANDLE& out) noexcept
{
    ComPtr<ID3D12Device> device;
    if (type != D3D12_ROOT_PARAMETER_TYPE_SRV ||
        FAILED(heap->GetDevice(IID_PPV_ARGS(device.GetAddressOf())))) {
        return false;
    }
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    constexpr UINT slot = 24u;
    const UINT64 offset = root.gpuVirtualAddress - root.resource->GetGPUVirtualAddress();
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    desc.Buffer.FirstElement = offset / sizeof(UINT);
    desc.Buffer.NumElements = static_cast<UINT>(root.remainingBytes / sizeof(UINT));
    desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    device->CreateShaderResourceView(root.resource.Get(), &desc,
        {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T{slot} * increment});
    out.ptr = heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64{slot} * increment;
    return true;
}

void TestDraws(Fixture& fixture, const cache::TranslatedShaderRecord& vs,
               const cache::TranslatedShaderRecord& ps)
{
    cache::TranslatedGraphicsPlan plan;
    plan.vs = StagePlan(vs, 0);
    plan.ps = StagePlan(ps, 1);
    plan.hasPs = true;
    plan.featureMask = vs.featureMask | ps.featureMask;
    plan.viewHeapLimit = ps.viewHeapLimit;
    const cache::StageSynthesisInput stages[]{
        {&vs, D3D12_SHADER_VISIBILITY_VERTEX}, {&ps, D3D12_SHADER_VISIBILITY_PIXEL}
    };
    ComPtr<ID3D12RootSignature> root;
    CHECK_HR(cache::SynthesizeTranslatedRootSignature(fixture.device.Get(), stages, true,
             plan.rootDescriptors, root.GetAddressOf()));
    fixture.CheckDebug(true);
    const auto base = BasePso(root.Get());
    auto desc = base;
    desc.VS = Bytecode(vs);
    desc.PS = Bytecode(ps);
    ComPtr<ID3D12PipelineState> pso;
    CHECK_HR(fixture.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())));

    auto buffer = Buffer(fixture.device.Get(), 256, D3D12_HEAP_TYPE_UPLOAD);
    const float color[]{0, 1, 0, 1};
    Write(buffer.Get(), color, sizeof(color));
    fixture.Cbv(8, buffer.Get(), 256);
    const std::array<uint16_t, 3> indices{0, 1, 2};
    auto ib = Buffer(fixture.device.Get(), sizeof(indices), D3D12_HEAP_TYPE_UPLOAD);
    Write(ib.Get(), indices.data(), sizeof(indices));

    std::array tables{gfx::StagedGraphicsTable{true, 7}};

    gfx::TranslatedDrawContext ctx{};
    ctx.cmdList = fixture.list.Get();
    ctx.desktopPso = pso.Get();
    ctx.translatedRoot = root.Get();
    ctx.plan = &plan;
    ctx.tables = tables;
    ctx.resolveTable = ResolveTable;
    ctx.tableContext = fixture.views.Get();
    ctx.viewHeap = fixture.views.Get();
    ctx.samplerHeap = fixture.samplers.Get();
    ctx.heapContentsReady = true;
    ctx.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    ctx.indexBuffer = {ib->GetGPUVirtualAddress(), static_cast<UINT>(sizeof(indices)), DXGI_FORMAT_R16_UINT};

    gfx::TranslatedDrawCounters counters;
    const char* reason = nullptr;
    tables[0].bound = false;
    CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3, 1, 0, 0, counters, &reason));
    CHECK(std::string_view(reason) == "translated-unresolved-descriptor-table");
    tables[0].bound = true;
    ctx.tableContext = fixture.samplers.Get();
    CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3, 1, 0, 0, counters, &reason));
    CHECK(std::string_view(reason) == "translated-table-heap-not-bound");
    ctx.tableContext = fixture.views.Get();
    ctx.viewHeap = nullptr;
    CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3, 1, 0, 0, counters, &reason));
    CHECK(std::string_view(reason) == "translated-incompatible-heaps");
    ctx.viewHeap = fixture.views.Get();

    fixture.Begin();
    CHECK(gfx::TryRecordTranslatedDrawInstanced(ctx, 3, 1, 0, 0, counters, &reason));
    CHECK(reason == nullptr);
    fixture.ExpectCenter({0, 255, 0, 255});
    fixture.Begin();
    CHECK(!gfx::TryRecordTranslatedDrawIndexed(ctx, 4, 1, 0, 0, 0, counters, &reason));
    CHECK(std::string_view(reason) == "translated-invalid-indexed-draw");
    CHECK(gfx::TryRecordTranslatedDrawIndexed(ctx, 3, 1, 0, 0, 0, counters, &reason));
    CHECK(reason == nullptr);
    fixture.ExpectCenter({0, 255, 0, 255});
    CHECK(counters.execDrawIndexed == 1 && counters.execDrawInstanced == 1);
    CHECK(counters.skipUnboundTable == 1 && counters.skipHeapNotBound == 2 &&
          counters.skipInvalidDraw == 1);

    // Single-heap (CBV_SRV_UAV only) path: allowed when no sampler table is required,
    // rejected if sampler heap is wrong type or if a table resolves to a sampler heap.
    auto fallbackSamplers = gfx::AcquireFallbackSamplerHeap(fixture.device.Get());
    CHECK(fallbackSamplers && *fallbackSamplers);
    ctx.samplerHeap = fixture.views.Get();
    CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3, 1, 0, 0, counters, &reason));
    CHECK(std::string_view(reason) == "translated-incompatible-heaps");
    ctx.samplerHeap = nullptr;
    ctx.fallbackSamplerHeap = nullptr;
    CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3, 1, 0, 0, counters, &reason));
    CHECK(std::string_view(reason) == "translated-incompatible-heaps");
    ctx.fallbackSamplerHeap = (*fallbackSamplers).Get();
    ctx.resolveTable = ResolveSamplerTable;
    ctx.tableContext = fixture.samplers.Get();
    CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3, 1, 0, 0, counters, &reason));
    CHECK(std::string_view(reason) == "translated-table-heap-not-bound");
    ctx.resolveTable = ResolveTable;
    ctx.tableContext = fixture.views.Get();
    fixture.Begin();
    CHECK(gfx::TryRecordTranslatedDrawInstanced(ctx, 3, 1, 0, 0, counters, &reason));
    CHECK(reason == nullptr);
    fixture.ExpectCenter({0, 255, 0, 255});
    CHECK(counters.execDrawInstanced == 2 && counters.skipHeapNotBound == 5);

    // Translated ExecuteIndirect (DrawInstanced + DrawIndexed) on WARP.
    D3D12_INDIRECT_ARGUMENT_DESC drawArgDesc{};
    drawArgDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC drawSigDesc{};
    drawSigDesc.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
    drawSigDesc.NumArgumentDescs = 1;
    drawSigDesc.pArgumentDescs = &drawArgDesc;
    ComPtr<ID3D12CommandSignature> drawSig;
    CHECK_HR(fixture.device->CreateCommandSignature(&drawSigDesc, nullptr, IID_PPV_ARGS(drawSig.GetAddressOf())));

    D3D12_INDIRECT_ARGUMENT_DESC drawIdxArgDesc{};
    drawIdxArgDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    D3D12_COMMAND_SIGNATURE_DESC drawIdxSigDesc{};
    drawIdxSigDesc.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
    drawIdxSigDesc.NumArgumentDescs = 1;
    drawIdxSigDesc.pArgumentDescs = &drawIdxArgDesc;
    ComPtr<ID3D12CommandSignature> drawIdxSig;
    CHECK_HR(fixture.device->CreateCommandSignature(&drawIdxSigDesc, nullptr, IID_PPV_ARGS(drawIdxSig.GetAddressOf())));

    auto indirectArgs = Buffer(fixture.device.Get(), 256, D3D12_HEAP_TYPE_UPLOAD);
    struct IndirectPayload {
        D3D12_DRAW_ARGUMENTS draw;
        UINT pad0;
        D3D12_DRAW_INDEXED_ARGUMENTS drawIndexed;
    };
    IndirectPayload payload{};
    payload.draw = {3, 1, 0, 0};
    payload.drawIndexed = {3, 1, 0, 0, 0};
    Write(indirectArgs.Get(), &payload, sizeof(payload));

    CHECK(!gfx::TryRecordTranslatedExecuteIndirect(
        ctx, nullptr, 1, indirectArgs.Get(), 0, nullptr, 0, false, false, counters, &reason));
    CHECK(std::string_view(reason) == "translated-invalid-execute-indirect");
    CHECK(!gfx::TryRecordTranslatedExecuteIndirect(
        ctx, drawSig.Get(), 0, indirectArgs.Get(), 0, nullptr, 0, false, false, counters, &reason));
    CHECK(std::string_view(reason) == "translated-invalid-execute-indirect");

    fixture.Begin();
    CHECK(gfx::TryRecordTranslatedExecuteIndirect(
        ctx, drawSig.Get(), 1, indirectArgs.Get(), offsetof(IndirectPayload, draw),
        nullptr, 0, false, false, counters, &reason));
    CHECK(reason == nullptr);
    fixture.ExpectCenter({0, 255, 0, 255});

    fixture.Begin();
    CHECK(gfx::TryRecordTranslatedExecuteIndirect(
        ctx, drawIdxSig.Get(), 1, indirectArgs.Get(), offsetof(IndirectPayload, drawIndexed),
        nullptr, 0, false, true, counters, &reason));
    CHECK(reason == nullptr);
    fixture.ExpectCenter({0, 255, 0, 255});
    CHECK(counters.execExecuteIndirect == 2);

    gfx::TranslatedGraphicsSkipBreakdown breakdown{};
    breakdown.recording = 1;
    breakdown.pendingCustom = 2;
    breakdown.providerRtv = 3;
    breakdown.providerDsv = 4;
    breakdown.bridgeTable = 5;
    breakdown.bridgeRootVa = 6;
    CHECK(breakdown.Total() == 21);
    std::puts("PASS WARP translated DrawInstanced, DrawIndexedInstanced and ExecuteIndirect, exact RGBA readback");
}

template<class T>
constexpr size_t kStreamTail =
    (alignof(void*) - ((std::max)(sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE), alignof(T)) +
                      sizeof(T)) % alignof(void*)) % alignof(void*);

template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class T, size_t Tail = kStreamTail<T>>
struct alignas(void*) Subobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    T value{};
    std::array<std::byte, Tail> padding{};
};

template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class T>
struct alignas(void*) Subobject<Type, T, 0> {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    T value{};
};

struct MeshStream {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> formats;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> samples;
};

struct DepthOnlyMeshStream {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> formats;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsvFormat;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> samples;
};

void TestMesh(Fixture& fixture, const cache::TranslatedShaderRecord& ms,
              const cache::TranslatedShaderRecord& ps, bool nativePlan)
{
    cache::TranslatedGraphicsPlan plan;
    plan.viewHeapLimit = ms.viewHeapLimit;
    const std::array meshStages{StagePlan(ms, 0), StagePlan(ps, 1)};
    const cache::StageSynthesisInput stages[]{
        {&ms, D3D12_SHADER_VISIBILITY_MESH}, {&ps, D3D12_SHADER_VISIBILITY_PIXEL}
    };
    ComPtr<ID3D12RootSignature> root;
    if (nativePlan) {
        plan.hasMs = plan.hasPs = true;
        plan.ms = meshStages[0];
        plan.ps = meshStages[1];
        plan.featureMask = ms.featureMask | ps.featureMask;
        CHECK_HR(cache::SynthesizeTranslatedRootSignatureWithStrides(fixture.device.Get(), stages, false,
                 plan.rootDescriptors, root.GetAddressOf(), &plan.strides));
    } else {
        CHECK_HR(cache::SynthesizeTranslatedRootSignature(fixture.device.Get(), stages, false,
                 plan.rootDescriptors, root.GetAddressOf()));
    }
    fixture.CheckDebug(true);
    const auto base = BasePso(root.Get());
    MeshStream stream{};
    stream.root.value = root.Get();
    stream.ms.value = Bytecode(ms);
    stream.ps.value = Bytecode(ps);
    stream.rasterizer.value = base.RasterizerState;
    stream.depth.value = base.DepthStencilState;
    stream.blend.value = base.BlendState;
    stream.formats.value.NumRenderTargets = 1;
    stream.formats.value.RTFormats[0] = kFormat;
    stream.samples.value = base.SampleDesc;
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
    ComPtr<ID3D12Device2> device2;
    CHECK_HR(fixture.device.As(&device2));
    ComPtr<ID3D12PipelineState> pso;
    CHECK_HR(device2->CreatePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())));
    ComPtr<ID3D12GraphicsCommandList6> list6;
    CHECK_HR(fixture.list.As(&list6));

    auto zeroBuffer = Buffer(fixture.device.Get(), 65536, D3D12_HEAP_TYPE_UPLOAD);
    const std::array<uint8_t, 65536> zero{};
    Write(zeroBuffer.Get(), zero.data(), zero.size());
    fixture.RawSrv(18);
    fixture.RawSrv(20);
    fixture.Cbv(21, zeroBuffer.Get(), static_cast<UINT>(zero.size()));
    std::array<gfx::StagedGraphicsTable, 2> tables{};
    tables[1] = {true, 16};
    std::array<gfx::StagedGraphicsRootDescriptor, 4> descriptors{};
    descriptors[3] = {true, D3D12_ROOT_PARAMETER_TYPE_SRV, 0x1000};
    compute::StagedRootConstants constants;
    const UINT32 word = 0;
    constants.Stage(4, {&word, 1}, 0);

    gfx::StrideUploadRing ring(fixture.device.Get(), 1);
    const std::array strideEntries{gfx::StrideEntry{18, 4}, gfx::StrideEntry{20, 4}};
    gfx::TranslatedDrawContext ctx{};
    ctx.cmdList = fixture.list.Get();
    ctx.desktopPso = pso.Get();
    ctx.translatedRoot = root.Get();
    ctx.plan = &plan;
    if (!nativePlan) {
        ctx.meshStages = meshStages;
    }
    ctx.viewHeap = fixture.views.Get();
    ctx.samplerHeap = fixture.samplers.Get();
    ctx.heapContentsReady = true;
    ctx.tables = tables;
    ctx.resolveTable = ResolveTable;
    ctx.tableContext = fixture.views.Get();
    ctx.constants = &constants;
    ctx.rootDescriptors = descriptors;
    ctx.resolveRootVa = ResolveVa;
    ctx.makeBoundedRootView = MakeBoundedTestRootView;
    ctx.rootVaContext = zeroBuffer.Get();
    ctx.strideRing = &ring;
    ctx.strideTicket = {fixture.fence.Get(), fixture.signal + 1};

    gfx::TranslatedDrawCounters counters;
    const char* reason = nullptr;
    descriptors[3].titleVa = 0x1800;
    CHECK(!gfx::TryRecordTranslatedDispatchMesh(list6.Get(), ctx, 1, 1, 1, counters, &reason));
    CHECK(std::string_view(reason) == "translated-unbacked-root-va");
    descriptors[3].titleVa = 0x1000;
    CHECK(!gfx::TryRecordTranslatedDispatchMesh(list6.Get(), ctx, 1, 1, 1, counters, &reason));
    CHECK(std::string_view(reason) == "translated-unavailable-stride-table");
    ctx.sparseStrides = strideEntries;
    ctx.sparseStridesComplete = true;
    fixture.Begin();
    CHECK(gfx::TryRecordTranslatedDispatchMesh(list6.Get(), ctx, 1, 1, 1, counters, &reason));
    CHECK(reason == nullptr);
    CHECK(ring.Stage(strideEntries, ctx.strideTicket) != 0);
    const std::array differentStrides{gfx::StrideEntry{18, 16}};
    CHECK(ring.Stage(differentStrides, ctx.strideTicket) == 0);
    ctx.sparseStrides = {};
    CHECK(gfx::TryRecordTranslatedDispatchMesh(list6.Get(), ctx, 1, 1, 1, counters, &reason));
    CHECK(reason == nullptr);
    fixture.Submit();
    CHECK(counters.execDispatchMesh == 2 && counters.skipUnbackedRootVa == 2);

    // Strict constant validation vs runtime zero-default constants + single-heap DispatchMesh.
    fixture.Reset();
    compute::StagedRootConstants emptyConstants;
    ctx.constants = &emptyConstants;
    ctx.allowZeroDefaultConstants = false;
    ctx.strideTicket = {fixture.fence.Get(), fixture.signal + 1};
    CHECK(!gfx::TryRecordTranslatedDispatchMesh(list6.Get(), ctx, 1, 1, 1, counters, &reason));
    CHECK(std::string_view(reason) == "translated-unbound-root-constant");
    CHECK(counters.skipUnboundTable == 1);

    auto fallbackSamplers = gfx::AcquireFallbackSamplerHeap(fixture.device.Get());
    CHECK(fallbackSamplers && *fallbackSamplers);
    ctx.allowZeroDefaultConstants = true;
    ctx.samplerHeap = nullptr;
    ctx.fallbackSamplerHeap = (*fallbackSamplers).Get();
    ctx.sparseStrides = strideEntries;
    fixture.Begin();
    CHECK(gfx::TryRecordTranslatedDispatchMesh(list6.Get(), ctx, 1, 1, 1, counters, &reason));
    CHECK(reason == nullptr);
    ctx.constants = nullptr;
    CHECK(gfx::TryRecordTranslatedDispatchMesh(list6.Get(), ctx, 1, 1, 1, counters, &reason));
    CHECK(reason == nullptr);
    fixture.Submit();
    CHECK(counters.execDispatchMesh == 4);

    CHECK(ring.Stage(strideEntries, {fixture.fence.Get(), fixture.signal + 1}) != 0);
    ring.DiscardUnsubmitted({fixture.fence.Get(), fixture.signal + 1});
    std::printf("PASS translated DispatchMesh with %s plan, t255, dummy SRV and fenced uploads\n",
                nativePlan ? "native" : "explicit");
}

void TestDepthOnlyMesh(Fixture& fixture, const cache::TranslatedShaderRecord& ms)
{
    cache::TranslatedGraphicsPlan plan;
    plan.hasMs = true;
    plan.hasPs = false;
    plan.ms = StagePlan(ms, 0);
    plan.featureMask = ms.featureMask;
    plan.viewHeapLimit = ms.viewHeapLimit;
    plan.numRenderTargets = 0;
    plan.dsvFormat = DXGI_FORMAT_D32_FLOAT;
    const cache::StageSynthesisInput stages[]{{&ms, D3D12_SHADER_VISIBILITY_MESH}};
    ComPtr<ID3D12RootSignature> root;
    CHECK_HR(cache::SynthesizeTranslatedRootSignatureWithStrides(fixture.device.Get(), stages, false,
             plan.rootDescriptors, root.GetAddressOf(), &plan.strides));
    fixture.CheckDebug(true);

    const auto base = BasePso(root.Get());
    DepthOnlyMeshStream stream{};
    stream.root.value = root.Get();
    stream.ms.value = Bytecode(ms);
    stream.blend.value = base.BlendState;
    stream.rasterizer.value = base.RasterizerState;
    stream.depth.value.DepthEnable = TRUE;
    stream.depth.value.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    stream.depth.value.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    stream.formats.value.NumRenderTargets = 0;
    stream.dsvFormat.value = DXGI_FORMAT_D32_FLOAT;
    stream.samples.value = base.SampleDesc;
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
    ComPtr<ID3D12Device2> device2;
    CHECK_HR(fixture.device.As(&device2));
    ComPtr<ID3D12PipelineState> pso;
    CHECK_HR(device2->CreatePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())));
    ComPtr<ID3D12GraphicsCommandList6> list6;
    CHECK_HR(fixture.list.As(&list6));

    D3D12_RESOURCE_DESC dsvResDesc{};
    dsvResDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dsvResDesc.Width = dsvResDesc.Height = kSize;
    dsvResDesc.DepthOrArraySize = dsvResDesc.MipLevels = 1;
    dsvResDesc.Format = DXGI_FORMAT_D32_FLOAT;
    dsvResDesc.SampleDesc.Count = 1;
    dsvResDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE dsvClear{};
    dsvClear.Format = DXGI_FORMAT_D32_FLOAT;
    auto depthTex = Resource(fixture.device.Get(), D3D12_HEAP_TYPE_DEFAULT, dsvResDesc,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE, &dsvClear);
    auto dsvHeap = Heap(fixture.device.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1,
                        D3D12_DESCRIPTOR_HEAP_FLAG_NONE);
    fixture.device->CreateDepthStencilView(depthTex.Get(), nullptr, dsvHeap->GetCPUDescriptorHandleForHeapStart());

    auto zeroBuffer = Buffer(fixture.device.Get(), 65536, D3D12_HEAP_TYPE_UPLOAD);
    const std::array<uint8_t, 65536> zero{};
    Write(zeroBuffer.Get(), zero.data(), zero.size());
    fixture.RawSrv(18);
    fixture.RawSrv(20);
    fixture.Cbv(21, zeroBuffer.Get(), static_cast<UINT>(zero.size()));
    std::array<gfx::StagedGraphicsTable, 2> tables{};
    tables[1] = {true, 16};
    std::array<gfx::StagedGraphicsRootDescriptor, 4> descriptors{};
    descriptors[3] = {true, D3D12_ROOT_PARAMETER_TYPE_SRV, 0x1000};
    auto zeroStrides = cache::AcquireZeroStrideBuffer(fixture.device.Get());
    CHECK(zeroStrides && *zeroStrides);
    auto fallbackSamplers = gfx::AcquireFallbackSamplerHeap(fixture.device.Get());
    CHECK(fallbackSamplers && *fallbackSamplers);

    const auto dsvHandle = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    fixture.list->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
    fixture.list->OMSetRenderTargets(0, nullptr, FALSE, &dsvHandle);
    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(kSize), static_cast<float>(kSize), 0, 1};
    const D3D12_RECT rect{0, 0, kSize, kSize};
    fixture.list->RSSetViewports(1, &viewport);
    fixture.list->RSSetScissorRects(1, &rect);

    gfx::TranslatedDrawContext ctx{};
    ctx.cmdList = fixture.list.Get();
    ctx.desktopPso = pso.Get();
    ctx.translatedRoot = root.Get();
    ctx.plan = &plan;
    ctx.viewHeap = fixture.views.Get();
    ctx.samplerHeap = nullptr;
    ctx.fallbackSamplerHeap = (*fallbackSamplers).Get();
    ctx.heapContentsReady = true;
    ctx.tables = tables;
    ctx.resolveTable = ResolveTable;
    ctx.tableContext = fixture.views.Get();
    ctx.rootDescriptors = descriptors;
    ctx.resolveRootVa = ResolveVa;
    ctx.makeBoundedRootView = MakeBoundedTestRootView;
    ctx.rootVaContext = zeroBuffer.Get();
    ctx.strideBufferVa = (*zeroStrides)->GetGPUVirtualAddress();
    ctx.strideBufferBytes = (*zeroStrides)->GetDesc().Width;
    ctx.allowZeroDefaultConstants = true;

    gfx::TranslatedDrawCounters counters;
    const char* reason = nullptr;
    CHECK(gfx::TryRecordTranslatedDispatchMesh(list6.Get(), ctx, 1, 1, 1, counters, &reason));
    CHECK(reason == nullptr);
    fixture.Submit();
    CHECK(counters.execDispatchMesh == 1);
    std::puts("PASS translated depth-only DispatchMesh (MS without PS, 0 RTV, single heap)");
}

bool MeshSupported(ID3D12Device* device)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};
    return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) &&
           options.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
}

void TestHalfViewsBridgeContract(ID3D12Device* device)
{
    using pc_compat::HalfViewPlace;
    using pc_compat::ScarlettDescriptorBridge;

    ComPtr<ID3D12CommandAllocator> alloc;
    CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())));
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    CHECK_HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                       IID_PPV_ARGS(cmdList.GetAddressOf())));

    auto fallbackSamplers = gfx::AcquireFallbackSamplerHeap(device);
    CHECK(fallbackSamplers && *fallbackSamplers);

    // Minimal root signature pointer (Prepare() only validates non-null before Bind()).
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rsDesc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                            D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> rsBlob;
    ComPtr<ID3DBlob> rsErr;
    const auto serializeRoot = LoadSystemProc<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        L"d3d12.dll", "D3D12SerializeVersionedRootSignature");
    CHECK_HR(serializeRoot(&rsDesc, rsBlob.GetAddressOf(), rsErr.GetAddressOf()));
    ComPtr<ID3D12RootSignature> dummyRoot;
    CHECK_HR(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                         IID_PPV_ARGS(dummyRoot.GetAddressOf())));
    auto* const fakePso = reinterpret_cast<ID3D12PipelineState*>(static_cast<uintptr_t>(0x1000u));

    // Descriptor bridge with dynamic lease pool for UINT twin + stride verification.
    ScarlettDescriptorBridge bridge(device);
    bridge.SetCpuCopyMirrorEnabled(false);
    constexpr UINT kViewHeapCount = 1000000u;
    constexpr UINT kViewHeapLimit = 999999u;
    D3D12_DESCRIPTOR_HEAP_DESC visDesc{};
    visDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    visDesc.NumDescriptors = kViewHeapCount;
    visDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ScarlettDescriptorBridge::HeapOptions opts{};
    opts.xboxGpu = {0x10000000ull, 32u};
    opts.xboxCpu = {0x20000000ull, device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)};
    opts.visiblePrefixOnFailure = 65536u;
    std::unique_ptr<ScarlettDescriptorBridge::Heap> bridgeHeap;
    CHECK_HR(bridge.CreateHeap(visDesc, opts, bridgeHeap));
    ID3D12DescriptorHeap* const viewHeap = bridgeHeap ? bridgeHeap->NativeVisibleHeap() : nullptr;
    CHECK(viewHeap != nullptr);

    auto uavBuf = [&]() {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = 4096u;
        d.Height = 1u;
        d.DepthOrArraySize = 1u;
        d.MipLevels = 1u;
        d.SampleDesc.Count = 1u;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return Resource(device, D3D12_HEAP_TYPE_DEFAULT, d, D3D12_RESOURCE_STATE_COMMON);
    }();
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = 32u;
        CHECK_HR(bridge.CreateShaderResourceView(
            uavBuf.Get(), &srv, {static_cast<SIZE_T>(opts.xboxCpu.base)}));

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R16_SINT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = 32u;
        CHECK_HR(bridge.CreateUnorderedAccessView(
            uavBuf.Get(), nullptr, &uav,
            {static_cast<SIZE_T>(opts.xboxCpu.base + UINT64{2u} * opts.xboxCpu.increment)}));
    }

    auto makeBasePlan = [&]() {
        cache::TranslatedGraphicsPlan plan{};
        plan.hasPs = true;
        plan.viewHeapLimit = kViewHeapLimit;
        plan.featureMask = cache::kFeatHalfViews | cache::kFeatSlotTableStrides;
        plan.strides.slotTableStridesParamIndex = 2u;
        plan.vs.stage = cache::Stage::Vertex;
        plan.vs.desktopUserDataParamIndex = 0u;
        plan.vs.userDataDwords = 1u;
        plan.vs.featureMask = cache::kFeatHalfViews;
        plan.vs.userData.push_back({0u, 0u, cache::kRootKindTable, 0u, 0u});
        plan.vs.halfViews.push_back(HalfViewPlace{0u, 16u}); // relIdx 2
        plan.ps.stage = cache::Stage::Pixel;
        plan.ps.desktopUserDataParamIndex = 1u;
        plan.ps.userDataDwords = 1u;
        plan.ps.featureMask = cache::kFeatHalfViews;
        plan.ps.userData.push_back({0u, 0u, cache::kRootKindTable, 0u, 0u});
        plan.ps.halfViews.push_back(HalfViewPlace{0u, 0u}); // relIdx 0
        return plan;
    };

    struct HalfResolveState {
        ScarlettDescriptorBridge* bridge = nullptr;
        ID3D12DescriptorHeap* viewHeap = nullptr;
        ID3D12DescriptorHeap* samplerHeap = nullptr;
        bool forceSampler = false;
        bool forceTruncated = false;
        bool forceOob = false;
        UINT callCount = 0u;
        std::vector<uint32_t> capturedSlots;
        uint32_t capturedRequiredSpan = 0u;
        UINT lastHeapIndex = 0u;
        ComPtr<ScarlettDescriptorBridge::DynamicTableLease> lastLease;
    };

    const auto resolveEx = [](void* raw, const gfx::GraphicsTableResolveRequest& req,
                              gfx::ResolvedGraphicsTable& out) noexcept -> bool {
        auto& st = *static_cast<HalfResolveState*>(raw);
        ++st.callCount;
        st.capturedSlots.assign(req.halfViewRelSlots.begin(), req.halfViewRelSlots.end());
        st.capturedRequiredSpan = req.halfViewRequiredSpan;
        if (st.forceSampler) {
            out = {st.samplerHeap, 0u, true, req.halfViewRequiredSpan};
            return true;
        }
        if (st.forceTruncated) {
            out = {st.viewHeap, 0u, false, (req.halfViewRequiredSpan > 1u) ? (req.halfViewRequiredSpan - 1u) : 0u};
            return true;
        }
        if (st.forceOob) {
            out = {st.viewHeap, kViewHeapLimit - 1u, false, req.halfViewRequiredSpan};
            return true;
        }
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        D3D12_DESCRIPTOR_HEAP_TYPE type{};
        st.lastLease.Reset();
        const UINT span = (std::max)(3u, req.halfViewRequiredSpan);
        const HRESULT hr = st.bridge->ResolveGpuTableForTranslated(
            req.titleHandle, span, gpu, &out.heap, &out.heapIndex, &type, &st.lastLease,
            true, false, req.halfViewRelSlots);
        if (FAILED(hr) || !out.heap) {
            return false;
        }
        out.isSampler = (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        out.resolvedSpan = st.lastLease ? st.lastLease->Count() : span;
        st.lastHeapIndex = out.heapIndex;
        return true;
    };

    std::array<gfx::StagedGraphicsTable, 4u> tables{};
    tables[0] = {true, opts.xboxGpu.base};
    compute::StagedRootConstants constants;
    gfx::TranslatedDrawCounters counters;
    const char* reason = nullptr;

    auto makeCtx = [&](const cache::TranslatedGraphicsPlan& plan, HalfResolveState& st) {
        gfx::TranslatedDrawContext ctx{};
        ctx.cmdList = cmdList.Get();
        ctx.desktopPso = fakePso;
        ctx.translatedRoot = dummyRoot.Get();
        ctx.plan = &plan;
        ctx.constants = &constants;
        ctx.tables = tables;
        ctx.resolveTableEx = resolveEx;
        ctx.tableContext = &st;
        ctx.viewHeap = viewHeap;
        ctx.samplerHeap = (*fallbackSamplers).Get();
        ctx.heapContentsReady = true;
        ctx.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        return ctx;
    };

    // 1. Merged VS+PS stage-slot half_views -> UINT twin lease + unsigned stride propagation.
    // Intentionally omit strideBufferVa so Prepare() runs full table/half-view resolution and
    // stops cleanly before Bind() without needing a compiled DXIL PSO.
    {
        const auto plan = makeBasePlan();
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        auto ctx = makeCtx(plan, st);
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-unavailable-stride-table");
        CHECK(st.callCount == 2u);
        CHECK(st.capturedSlots.size() == 2u && st.capturedSlots[0] == 0u && st.capturedSlots[1] == 2u);
        CHECK(st.capturedRequiredSpan == 3u);
        CHECK(st.lastLease != nullptr);
        CHECK(st.lastHeapIndex > 0u);
        ID3D12Resource* const strideRes = bridge.AcquireLiveStrideBufferForNativeHeap(viewHeap);
        CHECK(strideRes != nullptr);
        void* mapped = nullptr;
        const D3D12_RANGE readAll{0u, static_cast<SIZE_T>(strideRes->GetDesc().Width)};
        CHECK_HR(strideRes->Map(0u, &readAll, &mapped));
        const auto* words = static_cast<const uint32_t*>(mapped);
        CHECK(words[st.lastHeapIndex + 0u] == (8u | pc_compat::kHalfViewStrideUnsignedIntFlag));
        CHECK(words[st.lastHeapIndex + 2u] == (2u | pc_compat::kHalfViewStrideUnsignedIntFlag));
        CHECK(words[0u] == 8u);
        CHECK(words[2u] == (2u | pc_compat::kHalfViewStrideSignedIntFlag));
        strideRes->Unmap(0u, nullptr);
    }

    // 2. Fail closed: kFeatHalfViews set without halfViews metadata.
    {
        auto plan = makeBasePlan();
        plan.vs.halfViews.clear();
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        auto ctx = makeCtx(plan, st);
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-half-views-missing-metadata");
    }

    // 3. Fail closed: missing resolveTableEx callback.
    {
        const auto plan = makeBasePlan();
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        auto ctx = makeCtx(plan, st);
        ctx.resolveTableEx = nullptr;
        ctx.resolveTable = ResolveTable;
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-half-views-resolver-missing");
    }

    // 4. Fail closed: unaligned dwordOffset.
    {
        auto plan = makeBasePlan();
        plan.vs.halfViews[0] = HalfViewPlace{0u, 4u};
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        auto ctx = makeCtx(plan, st);
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-half-views-unaligned-place");
    }

    // 5. Fail closed: unsupported rootSlot (not a userData table slot).
    {
        auto plan = makeBasePlan();
        plan.vs.halfViews[0] = HalfViewPlace{2u, 0u};
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        auto ctx = makeCtx(plan, st);
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-half-views-unsupported-slot");
    }

    // 6. Fail closed: unbound half-view table.
    {
        const auto plan = makeBasePlan();
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        auto ctx = makeCtx(plan, st);
        std::array<gfx::StagedGraphicsTable, 4u> unboundTables{};
        ctx.tables = unboundTables;
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-half-views-table-unbound");
    }

    // 7. Fail closed: sampler table returned for half-view slot.
    {
        const auto plan = makeBasePlan();
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        st.forceSampler = true;
        auto ctx = makeCtx(plan, st);
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-half-views-sampler-table");
    }

    // 8. Fail closed: truncated resolvedSpan.
    {
        const auto plan = makeBasePlan();
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        st.forceTruncated = true;
        auto ctx = makeCtx(plan, st);
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-half-views-span-truncated");
    }

    // 9. Fail closed: out-of-bounds half-view slot span.
    {
        const auto plan = makeBasePlan();
        HalfResolveState st{&bridge, viewHeap, (*fallbackSamplers).Get()};
        st.forceOob = true;
        auto ctx = makeCtx(plan, st);
        CHECK(!gfx::TryRecordTranslatedDrawInstanced(ctx, 3u, 1u, 0u, 0u, counters, &reason));
        CHECK(reason != nullptr && std::string_view(reason) == "translated-half-views-slot-oob");
    }

    std::puts("PASS translated half_views consumer bridge contract");
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    const auto debugFn = LoadSystemProc<PFN_D3D12_GET_DEBUG_INTERFACE>(L"d3d12.dll", "D3D12GetDebugInterface");
    ComPtr<ID3D12Debug> debug;
    CHECK_HR(debugFn(IID_PPV_ARGS(debug.GetAddressOf())));
    debug->EnableDebugLayer();
    if (GetEnvironmentVariableW(L"W42_GPU_VALIDATION", nullptr, 0)) {
        ComPtr<ID3D12Debug1> validation;
        CHECK_HR(debug.As(&validation));
        validation->SetEnableGPUBasedValidation(TRUE);
    }
    const auto createDevice = LoadSystemProc<PFN_D3D12_CREATE_DEVICE>(L"d3d12.dll", "D3D12CreateDevice");
    using CreateFactoryFn = HRESULT (WINAPI*)(UINT, REFIID, void**);
    const auto createFactory = LoadSystemProc<CreateFactoryFn>(L"dxgi.dll", "CreateDXGIFactory2");
    ComPtr<IDXGIFactory6> factory;
    CHECK_HR(createFactory(0, IID_PPV_ARGS(factory.GetAddressOf())));
    ComPtr<IDXGIAdapter> warp;
    CHECK_HR(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf())));
    ComPtr<ID3D12Device> warpDevice;
    CHECK_HR(createDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(warpDevice.GetAddressOf())));

    TestHalfViewsBridgeContract(warpDevice.Get());

    wchar_t envPath[32768]{};
    if (argc <= 1) {
        const DWORD length = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK", envPath,
            static_cast<DWORD>(std::size(envPath)));
        if (length == 0u) {
            std::puts("SKIP translated graphics bridge: no shader test pack specified");
            return 0;
        }
        CHECK(length < std::size(envPath));
    }
    const wchar_t* path = argc > 1 ? argv[1] : envPath;
    cache::PackCache pack;
    CHECK(pack.Open(path));
    CHECK(pack.Header().IsValidated());
    const auto vs = Load(pack, cache::Stage::Vertex,
        "291e2769b0863df0df989f1cdd97fa2b8a99fd540622a9eb32bbc109deb6c499");
    const auto ps = Load(pack, cache::Stage::Pixel,
        "0985d4be8c7cae3d1d8662b72ab263156c6134a1010b78106c7365cd4f184535");
    {
        Fixture fixture(warpDevice.Get(), pack.Header().viewHeapLimit);
        TestDraws(fixture, vs, ps);
    }

    const auto ms = Load(pack, cache::Stage::Mesh,
        "0042da81be39e81f73b1f084e629fef65dffbaee491f06aff1472c486d4457b5");
    const auto meshPs = Load(pack, cache::Stage::Pixel,
        "d899809dfb10c2fb201ad159ffc1f63d383ad7519aa16596eb9fb24a2c058b71");
    bool meshTested = false;
    if (MeshSupported(warpDevice.Get())) {
        std::puts("Testing mesh on WARP");
        for (const bool nativePlan : {false, true}) {
            Fixture fixture(warpDevice.Get(), pack.Header().viewHeapLimit);
            TestMesh(fixture, ms, meshPs, nativePlan);
        }
        {
            Fixture fixture(warpDevice.Get(), pack.Header().viewHeapLimit);
            TestDepthOnlyMesh(fixture, ms);
        }
        meshTested = true;
    }
    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                       IID_PPV_ARGS(adapter.GetAddressOf())))) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        CHECK_HR(adapter->GetDesc1(&desc));
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            continue;
        }
        ComPtr<ID3D12Device> hardware;
        if (SUCCEEDED(createDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                   IID_PPV_ARGS(hardware.GetAddressOf()))) && MeshSupported(hardware.Get())) {
            std::printf("Testing mesh on %ls\n", desc.Description);
            {
                Fixture fixture(hardware.Get(), pack.Header().viewHeapLimit);
                TestMesh(fixture, ms, meshPs, true);
            }
            {
                Fixture fixture(hardware.Get(), pack.Header().viewHeapLimit);
                TestDepthOnlyMesh(fixture, ms);
            }
            meshTested = true;
            break;
        }
    }
    if (!meshTested) {
        std::puts("SKIP mesh shaders: no supporting adapter");
    }
    std::puts("PASS zero D3D12 debug errors or draw/dispatch warnings");
    return 0;
}
