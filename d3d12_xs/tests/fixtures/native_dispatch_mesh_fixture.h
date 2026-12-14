#pragma once

#include "native_graphics_fixture.h"
#include "../../translated/compute_shader_compiler.h"

namespace pc_compat::test_fixtures {

// Native DispatchMesh fallback control cases. The guest stream carries the
// Scarlett MS subobject tag 0x18 with desktop DXBC mesh and pixel shaders, so
// the created binding records native desktop mesh provenance. A standard
// view list (CreateCommandListX flags 0) bound through its pipeline and root
// slots must then dispatch natively at slot 0x408 and Close successfully.
// The VS control reaches the same dispatch with no mesh provenance and must
// be rejected, as must a mesh PSO bound under a different root signature.
inline bool CheckNativeDispatchMesh(void* device, auto create,
                                    std::array<unsigned char, 0x2B0> meshBytes,
                                    ID3D12RootSignature* root)
{
    using Microsoft::WRL::ComPtr;
    if (!device || !root) return false;
    auto* guest = static_cast<ID3D12Device*>(device);
    ComPtr<ID3D12Device> desktop;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 meshCaps{};
    if (FAILED(root->GetDevice(IID_PPV_ARGS(&desktop))) || !desktop ||
        FAILED(desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &meshCaps,
                                            sizeof(meshCaps)))) {
        return false;
    }
    if (meshCaps.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED) {
        std::puts("SKIP: native DispatchMesh requires MeshShaderTier support");
        return true;
    }
    constexpr char meshSource[] =
        "struct OutputVertex { float4 position : SV_Position; };\n"
        "[outputtopology(\"triangle\")]\n"
        "[numthreads(32, 1, 1)]\n"
        "void main(uint i:SV_GroupIndex,out vertices OutputVertex verts[3], out indices uint3 tris[1]) {\n"
        "  SetMeshOutputCounts(3, 1);\n"
        "  if (i != 0) return;\n"
        "  verts[0].position = float4(-1, -1, 0, 1);\n"
        "  verts[1].position = float4(3, -1, 0, 1);\n"
        "  verts[2].position = float4(-1, 3, 0, 1);\n"
        "  tris[0] = uint3(0, 1, 2);\n"
        "}\n";
    constexpr char psSource[] =
        "float4 main() : SV_Target { return float4(0, 1, 0, 1); }";
    constexpr char vsSource[] =
        "float4 main(uint id : SV_VertexID) : SV_Position { return float4(0, 0, 0, 1); }";
    std::vector<uint8_t> meshDxbc, psDxbc, vsDxbc;
    // Use one shader model and validated DXIL throughout. A legacy SM5
    // pixel shader would mix bytecode generations in the mesh pipeline.
    using translated_shader_cache::owned_cpp_compute::CompileNativeSource;
    if (FAILED(CompileNativeSource(meshSource, L"ms_6_5", meshDxbc)) ||
        FAILED(CompileNativeSource(psSource, L"ps_6_5", psDxbc)) ||
        FAILED(CompileNativeSource(vsSource, L"vs_6_5", vsDxbc))) {
        std::fprintf(stderr,"FAIL: native DispatchMesh stage compilation\n");
        return false;
    }
    const auto packStream = [](std::array<unsigned char, 0x2B0> bytes, UINT stageTag,
                               const std::vector<uint8_t>& stage,
                               const std::vector<uint8_t>& pixel) {
        const D3D12_SHADER_BYTECODE stageBc{stage.data(), static_cast<UINT>(stage.size())};
        const D3D12_SHADER_BYTECODE pixelBc{pixel.data(), static_cast<UINT>(pixel.size())};
        std::memcpy(bytes.data() + 0x10, &stageTag, sizeof(stageTag));
        std::memcpy(bytes.data() + 0x18, &stageBc, sizeof(stageBc));
        std::memcpy(bytes.data() + 0x30, &pixelBc, sizeof(pixelBc));
        std::vector<unsigned char> packed;
        for (auto [begin, end] : {std::pair{0, 0x40}, std::pair{0x88, 0x260},
                                  std::pair{0x278, 0x2B0}}) {
            packed.insert(packed.end(), bytes.begin() + begin, bytes.begin() + end);
        }
        return packed;
    };
    const auto createFromStream = [&](const std::vector<unsigned char>& packed,
                                      ComPtr<ID3D12PipelineState>& pipeline) {
        const D3D12_PIPELINE_STATE_STREAM_DESC stream{packed.size(), const_cast<unsigned char*>(packed.data())};
        return create(device, &stream, IID_PPV_ARGS(&pipeline));
    };
    ComPtr<ID3D12PipelineState> meshPso, vsPso;
    const auto meshPacked = packStream(meshBytes, 0x18u, meshDxbc, psDxbc);
    const auto vsPacked = packStream(meshBytes,
                                     D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, vsDxbc, psDxbc);
    const HRESULT meshHr = createFromStream(meshPacked, meshPso);
    const HRESULT vsHr = createFromStream(vsPacked, vsPso);
    if (FAILED(meshHr) || !meshPso || FAILED(vsHr) || !vsPso) {
        std::fprintf(stderr, "FAIL: native DispatchMesh DXIL PSO creation MS=0x%08lX VS=0x%08lX\n",
                     static_cast<DWORD>(meshHr), static_cast<DWORD>(vsHr));
        return false;
    }
    // A distinct desktop root for the identity-mismatch subcase.
    const HMODULE d3d12 = ::LoadLibraryW(L"d3d12.dll");
    const auto serializeRoot = d3d12 ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        ::GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
    ComPtr<ID3DBlob> otherBlob;
    ComPtr<ID3D12RootSignature> otherRoot;
    D3D12_ROOT_SIGNATURE_DESC emptyDesc{};
    emptyDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (!serializeRoot ||
        FAILED(serializeRoot(&emptyDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                             otherBlob.GetAddressOf(), nullptr)) ||
        FAILED(desktop->CreateRootSignature(0u, otherBlob->GetBufferPointer(),
                                            otherBlob->GetBufferSize(),
                                            IID_PPV_ARGS(&otherRoot))) ||
        !otherRoot) {
        std::fprintf(stderr, "FAIL: native DispatchMesh mismatch root creation\n");
        return false;
    }

    using CreateList = HRESULT(STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    const auto createList = std::bit_cast<CreateList>(
        (*reinterpret_cast<const FARPROC* const*>(guest))[0x248 / 8]);
    if (!createList) return false;

    constexpr UINT size = 8, pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    const auto recordStandardMesh = [&](ID3D12PipelineState* pso,
                                        ID3D12RootSignature* bindRoot,
                                        bool expectPass, const char* caseName) -> bool {
        const auto props = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        const auto texture = Texture2DDesc(size, size, DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1,
                                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        const D3D12_CLEAR_VALUE clear{texture.Format, {0, 0, 1, 1}};
        ComPtr<ID3D12DescriptorHeap> heap;
        ComPtr<ID3D12Resource> color, readback;
        const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        if (FAILED(guest->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))) ||
            FAILED(desktop->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &texture,
                D3D12_RESOURCE_STATE_RENDER_TARGET, &clear, IID_PPV_ARGS(&color))) ||
            FAILED(CreateCommittedBuffer(desktop.Get(), D3D12_HEAP_TYPE_READBACK,
                D3D12_RESOURCE_STATE_COPY_DEST, pitch * size, readback))) {
            std::fprintf(stderr, "FAIL: native DispatchMesh %s target creation\n", caseName);
            return false;
        }
        using Start = UINT64(STDMETHODCALLTYPE*)(void*);
        const auto* heapTable = *reinterpret_cast<const FARPROC* const*>(heap.Get());
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv{
            std::bit_cast<Start>(heapTable[9])(heap.Get())};
        guest->CreateRenderTargetView(color.Get(), nullptr, rtv);
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12Fence> fence;
        D3D12_COMMAND_QUEUE_DESC direct{};
        if (FAILED(guest->CreateCommandQueue(&direct, IID_PPV_ARGS(&queue))) ||
            FAILED(desktop->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   IID_PPV_ARGS(&allocator))) ||
            FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                        IID_PPV_ARGS(&fence)))) {
            std::fprintf(stderr, "FAIL: native DispatchMesh %s queue creation\n", caseName);
            return false;
        }
        ComPtr<ID3D12GraphicsCommandList> list;
        const ScarlettCommandListDesc desc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 1, 0};
        if (FAILED(allocator->Reset()) ||
            FAILED(createList(guest, &desc, allocator.Get(), nullptr,
                              IID_PPV_ARGS(&list))) ||
            !list) {
            std::fprintf(stderr, "FAIL: native DispatchMesh %s list creation\n", caseName);
            return false;
        }
        const auto* slots = *reinterpret_cast<const FARPROC* const*>(list.Get());
        using RootBind = void(STDMETHODCALLTYPE*)(void*, const void*);
        using Targets = void(STDMETHODCALLTYPE*)(void*, UINT,
            const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
        using DispatchMesh = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
        list->SetPipelineState(pso);
        std::bit_cast<RootBind>(slots[0x110 / 8])(list.Get(), bindRoot);
        std::bit_cast<Targets>(slots[0x190 / 8])(list.Get(), 1, &rtv, TRUE, nullptr);
        const D3D12_VIEWPORT viewport{0, 0, 8, 8, 0, 1};
        const D3D12_RECT rect{0, 0, 8, 8};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &rect);
        std::bit_cast<DispatchMesh>(slots[0x408 / 8])(list.Get(), 1, 1, 1);
        const HRESULT closeHr = list->Close();
        if (!expectPass) {
            const bool rejected = FAILED(closeHr);
            if (!rejected) {
                std::fprintf(stderr,
                             "FAIL: native DispatchMesh %s accepted, Close=0x%08lX\n",
                             caseName, static_cast<DWORD>(closeHr));
            }
            return rejected;
        }
        if (FAILED(closeHr)) {
            std::fprintf(stderr, "FAIL: native DispatchMesh %s Close=0x%08lX\n",
                         caseName, static_cast<DWORD>(closeHr));
            return false;
        }
        ID3D12CommandList* submitted[]{list.Get()};
        queue->ExecuteCommandLists(1, submitted);
        using Signal = HRESULT(STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);
        const auto signal = std::bit_cast<Signal>(
            (*reinterpret_cast<const FARPROC* const*>(queue.Get()))[0x80 / 8]);
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!done) return false;
        const bool submittedOk = SUCCEEDED(signal(queue.Get(), fence.Get(), 1)) &&
            SUCCEEDED(fence->SetEventOnCompletion(1, done)) &&
            WaitForSingleObject(done, 10000) == WAIT_OBJECT_0 &&
            fence->GetCompletedValue() == 1 && SUCCEEDED(desktop->GetDeviceRemovedReason());
        CloseHandle(done);
        if (!submittedOk) {
            std::fprintf(stderr, "FAIL: native DispatchMesh %s submission\n", caseName);
            return false;
        }
        CommandQueueFixture readbackQueue;
        if (FAILED(readbackQueue.Initialize(desktop.Get())) ||
            FAILED(readbackQueue.BeginRecording())) {
            return false;
        }
        auto* readbackList = readbackQueue.List();
        // The standard list binds an already renderable desktop texture.
        // Unlike a translated draw, it does not stage it through COMMON.
        const auto ready = TransitionBarrier(color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                             D3D12_RESOURCE_STATE_COPY_SOURCE);
        readbackList->ResourceBarrier(1, &ready);
        D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(),
                                        D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint.Footprint = {texture.Format, size, size, 1, pitch};
        D3D12_TEXTURE_COPY_LOCATION src{color.Get(),
                                        D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        readbackList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (FAILED(readbackQueue.SubmitAndWait())) return false;
        void* pixels = nullptr;
        if (FAILED(readback->Map(0, nullptr, &pixels))) return false;
        bool ok = true;
        for (UINT y = 0; y < size && ok; ++y) {
            for (UINT x = 0; x < size; ++x) {
                const UINT actual = static_cast<const UINT*>(pixels)[y * pitch / 4 + x];
                if (actual != 0xff00ff00u) {
                    std::fprintf(stderr,
                                 "FAIL: native DispatchMesh %s pixel (%u,%u) "
                                 "expected ff00ff00 got %08X\n",
                                 caseName, x, y, actual);
                    ok = false;
                    break;
                }
            }
        }
        const D3D12_RANGE none{};
        readback->Unmap(0, &none);
        return ok;
    };

    if (!recordStandardMesh(meshPso.Get(), root, true, "native-mesh")) return false;
    if (!recordStandardMesh(vsPso.Get(), root, false, "vs-control")) return false;
    if (!recordStandardMesh(meshPso.Get(), otherRoot.Get(), false, "root-mismatch")) {
        return false;
    }
    std::puts("PASS: native DispatchMesh standard view, VS control rejection, "
              "root mismatch rejection and 8x8 green readback");
    return true;
}

} // namespace pc_compat::test_fixtures
