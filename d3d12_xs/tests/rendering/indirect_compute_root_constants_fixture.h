#pragma once

#include "../integration/uma_coherency_common.h"

namespace pc_compat::uma_coherency_test {

inline int RunIndirectComputeRootConstantShadow()
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    namespace compute = pc_compat::scarlett_compute;
    namespace cache = pc_compat::translated_shader_cache;
    using pc_compat::test_fixtures::CreateSeededUploadBuffer;
    using pc_compat::test_fixtures::ReadbackBufferBytes;
    using pc_compat::test_fixtures::TransitionBarrier;

    DirectQueueFixture fx;
    if (!fx.Init()) return ReturnTestBlocked("indirect root constants: D3D12 device unavailable");

    D3D12_ROOT_PARAMETER guestParams[3]{};
    guestParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    guestParams[0].Constants = {0u, 0u, 3u};
    guestParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    guestParams[1].Constants = {1u, 0u, 1u};
    guestParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    guestParams[2].Descriptor = {0u, 0u};
    auto hostConstants = guestParams[0];
    hostConstants.Constants.Num32BitValues = 4u;
    const D3D12_ROOT_PARAMETER hostParams[]{hostConstants, guestParams[2]};
    const D3D12_ROOT_SIGNATURE_DESC guestDesc{3u, guestParams, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const D3D12_ROOT_SIGNATURE_DESC hostDesc{2u, hostParams, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> guestRoot, hostRoot;
    if (!SerializeOracleRootSignature(fx.device.Get(), guestDesc, guestRoot) ||
        !SerializeOracleRootSignature(fx.device.Get(), hostDesc, hostRoot)) {
        return ReturnTestBlocked("indirect root constants: root signatures unavailable");
    }
    auto rootEntry = std::make_shared<compute::RootSignatureCatalog::Entry>();
    rootEntry->root = guestRoot;
    rootEntry->params.resize(3u);
    for (UINT i = 0u; i < 3u; ++i) rootEntry->params[i].type = guestParams[i].ParameterType;
    rootEntry->params[0].num32BitValues = 3u;
    rootEntry->params[1].num32BitValues = 1u;

    const auto createPso = [&](const char* source, ComPtr<ID3D12PipelineState>& pso) {
        std::vector<uint8_t> bytecode;
        if (!CompileOracleCs50(source, bytecode)) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = hostRoot.Get();
        desc.CS = {bytecode.data(), bytecode.size()};
        return SUCCEEDED(fx.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso)));
    };
    static constexpr char kWriteShader[] = R"hlsl(
cbuffer UserData : register(b0) { uint replaced; uint other; uint left; uint record; }
RWByteAddressBuffer output : register(u0);
[numthreads(1,1,1)]
void main() { output.Store4(16u * record, uint4(left, replaced, record, other)); }
)hlsl";
    ComPtr<ID3D12PipelineState> writePso, noWritePso;
    if (!createPso(kWriteShader, writePso) ||
        !createPso("[numthreads(1,1,1)] void main() {}", noWritePso)) {
        return ReturnTestBlocked("indirect root constants: compute pipelines unavailable");
    }

    constexpr UINT32 kGpuWord = 0x12345678u;
    constexpr std::array<UINT32, 4> packedArgs{kGpuWord, 1u, 1u, 1u};
    constexpr UINT32 zeroCount = 0u;
    D3D12_INDIRECT_ARGUMENT_DESC arguments[2]{};
    arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    arguments[0].Constant = {0u, 1u, 1u};
    arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC sigDesc{static_cast<UINT>(sizeof(packedArgs)), 2u, arguments, 0u};
    ComPtr<ID3D12CommandSignature> signature;
    ComPtr<ID3D12Resource> args, noCommands;
    ComPtr<ID3D12DescriptorHeap> viewHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    if (FAILED(fx.device->CreateCommandSignature(&sigDesc, guestRoot.Get(), IID_PPV_ARGS(&signature))) ||
        FAILED(RegisterCommandSignatureMeta(signature.Get(), sigDesc)) ||
        FAILED(CreateSeededUploadBuffer(fx.device.Get(), std::as_bytes(std::span(packedArgs)), args)) ||
        FAILED(CreateSeededUploadBuffer(fx.device.Get(), &zeroCount, sizeof(zeroCount), noCommands)) ||
        FAILED(fx.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&viewHeap)))) {
        return ReturnTestBlocked("indirect root constants: commands or heap unavailable");
    }

    using OwnedList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
    const auto* const vtable = GetScarlettCommandListVTable(false, true, false);
    const auto open = [&](ID3D12PipelineState* pso, const std::shared_ptr<cache::TranslatedComputePlan>& plan) {
        OwnedList list(nullptr, &ScarlettCommandList::Release);
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> native;
        if (FAILED(fx.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
            FAILED(fx.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                nullptr, IID_PPV_ARGS(&native)))) return list;
        list.reset(new ScarlettCommandList(std::move(native), allocator.Get(), false, nullptr));
        if (!list->stream.Initialize(vtable, 64u)) {
            list.reset();
            return list;
        }
        list->activeDesktopDescriptorHeaps[0] = viewHeap.Get();
        list->activeDesktopDescriptorHeapCount = 1u;
        list->lastPipelineWasCompute = true;
        auto entry = std::make_shared<compute::ComputePipelineRegistry::Entry>();
        entry->pipeline = pso;
        entry->root = guestRoot;
        entry->translatedRoot = hostRoot;
        entry->translatedPlan = plan;
        list->computeRecording.BindComputeRootSignature(guestRoot.Get(), rootEntry);
        list->computeRecording.BindComputePipeline(std::move(entry), pso);
        return list;
    };
    using ExecuteIndirectFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, void*, UINT, void*, UINT64, void*, UINT64);
    using DispatchFn = void(STDMETHODCALLTYPE*)(ScarlettCommandList*, UINT, UINT, UINT);
    const auto indirect = std::bit_cast<ExecuteIndirectFn>(vtable[0x1E8u / sizeof(FARPROC)]);
    const auto dispatch = std::bit_cast<DispatchFn>(vtable[0x70u / sizeof(FARPROC)]);
    const auto emit = [&](ScarlettCommandList& list, ID3D12Resource* count = nullptr) {
        const UINT32 before = list.recentOpTotal;
        indirect(&list, signature.Get(), 1u, args.Get(), 0ull, count, 0ull);
        return SUCCEEDED(list.recordingStatus) && list.recentOpTotal == before + 1u;
    };

    // Different guest and host order: guest slot 0 word 1 maps to host word 0.
    auto writePlan = std::make_shared<cache::TranslatedComputePlan>();
    writePlan->cs.userDataDwords = 4u;
    writePlan->cs.userData = {
        {0u, 0u, cache::kRootKindConstants, 0u, 1u},
        {1u, 1u, cache::kRootKindConstants, 0u, 0u},
        {2u, 0u, cache::kRootKindConstants, 0u, 0u},
        {3u, 0u, cache::kRootKindConstants, 0u, 2u},
    };
    writePlan->rootDescriptors.push_back({1u, 2u, D3D12_ROOT_PARAMETER_TYPE_UAV, false});

    constexpr UINT kUavBufferBytes = 256u;
    ComPtr<ID3D12Resource> output, readback;
    if (!fx.CreateBuffer(kUavBufferBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, output,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        !fx.CreateBuffer(kUavBufferBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback)) {
        return ReturnTestBlocked("indirect root constants: readback buffers unavailable");
    }
    ScopedUmaResourceHygiene hygiene({args.Get(), noCommands.Get(), output.Get()});
    alignas(256) std::array<std::byte, kUavBufferBytes> guestStorage{};
    auto list = open(writePso.Get(), writePlan);
    if (!list) return ReturnTestBlocked("indirect root constants: command list unavailable");
    list->resourceRegistry = ScarlettResourceAddressRegistry::Create();
    if (!list->resourceRegistry) return kTestRcBlocked;
    const UINT64 guestVa = reinterpret_cast<UINT64>(guestStorage.data());
    const auto registration = list->resourceRegistry->Register(guestVa, guestStorage.size(), output.Get());
    if (!registration.Valid()) return kTestRcBlocked;
    auto toUav = TransitionBarrier(output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->desktop->ResourceBarrier(1u, &toUav);

    constexpr UINT32 kLeft = 0x1111u, kOld = 0x2222u, kOtherParameter = 0x3333u;
    const UINT32 guest0[]{kLeft, kOld, 0u};
    auto& rec = list->computeRecording;
    rec.StageRootUav(2u, guestVa);
    if (FAILED(rec.StageRoot32BitConstants(0u, guest0, 0u)) ||
        FAILED(rec.StageRoot32BitConstant(1u, kOtherParameter, 0u)) || !emit(*list)) {
        std::puts("FAIL: indirect root constants: initial indirect dispatch was not recorded");
        return kTestRcFail;
    }
    if (FAILED(rec.StageRoot32BitConstant(0u, 1u, 2u))) return kTestRcFail;
    dispatch(list.get(), 1u, 1u, 1u);

    // MaxCount is one, but the runtime count is zero. The call still clobbers
    // the signature's one word; the following direct dispatch must see zero.
    const UINT32 nextGuest0[]{kOld, 2u};
    if (FAILED(rec.StageRoot32BitConstants(0u, nextGuest0, 1u)) || !emit(*list, noCommands.Get()))
        return kTestRcFail;
    dispatch(list.get(), 1u, 1u, 1u);
    if (FAILED(list->recordingStatus) || list->recentOpTotal != 4u) return kTestRcFail;
    cmdlist_core_detail::FlushPendingBarriersIfAny(list.get());
    auto toCopy = TransitionBarrier(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->desktop->ResourceBarrier(1u, &toCopy);
    constexpr std::array<UINT32, 12> expected{
        kLeft, kGpuWord, 0u, kOtherParameter,
        kLeft, 0u, 1u, kOtherParameter,
        kLeft, 0u, 2u, kOtherParameter,
    };
    list->desktop->CopyBufferRegion(readback.Get(), 0ull, output.Get(), 0ull, sizeof(expected));
    if (FAILED(ScarlettCommandList::Close(list.get()))) return kTestRcFail;
    ID3D12CommandList* const nativeLists[]{list->desktop.Get()};
    fx.queue->ExecuteCommandLists(1u, nativeLists);
    if (!fx.WaitQueue()) return ReturnTestBlocked("indirect root constants: readback did not retire");
    std::array<UINT32, expected.size()> actual{};
    if (FAILED(ReadbackBufferBytes(readback.Get(), 0ull, actual.data(), sizeof(actual))) || actual != expected) {
        std::puts("FAIL: indirect root constants: modified word not reset or inherited word clobbered");
        return kTestRcFail;
    }

    // Recording-only admission oracles use a shader with no outputs so no
    // other CPU root binding can accidentally satisfy the legacy fallback.
    auto gpuOnlyPlan = std::make_shared<cache::TranslatedComputePlan>();
    gpuOnlyPlan->cs.userDataDwords = 4u;
    gpuOnlyPlan->cs.userData.push_back({0u, 0u, cache::kRootKindConstants, 0u, 1u});
    auto gpuOnly = open(noWritePso.Get(), gpuOnlyPlan);
    if (!gpuOnly) return kTestRcBlocked;
    if (gpuOnly->computeRecording.HasAnyStagedRootBinding() || !emit(*gpuOnly) ||
        !gpuOnly->computeRecording.HasStagedConstant(0u, 1u) ||
        gpuOnly->computeRecording.HasStagedConstant(0u, 0u) ||
        gpuOnly->computeRecording.HasStagedConstant(0u, 2u)) {
        std::puts("FAIL: indirect root constants: GPU-only word did not become its precise guest reset");
        return kTestRcFail;
    }

    auto uncoveredPlan = std::make_shared<cache::TranslatedComputePlan>(*gpuOnlyPlan);
    uncoveredPlan->cs.userData.push_back({1u, 0u, cache::kRootKindConstants, 0u, 2u});
    auto uncovered = open(noWritePso.Get(), uncoveredPlan);
    if (!uncovered) return kTestRcBlocked;
    if (emit(*uncovered)) {
        std::puts("FAIL: indirect root constants: an uncovered adjacent word was admitted");
        return kTestRcFail;
    }

    auto memoryPlan = std::make_shared<cache::TranslatedComputePlan>(*gpuOnlyPlan);
    memoryPlan->memory = {2u, 3u, true};
    auto memory = open(noWritePso.Get(), memoryPlan);
    if (!memory) return kTestRcBlocked;
    if (FAILED(memory->computeRecording.StageRoot32BitConstant(0u, kOld, 1u))) return kTestRcFail;
    indirect(memory.get(), signature.Get(), 1u, args.Get(), 0ull, nullptr, 0ull);
    const auto* side = cmdlist_core_detail::FindSideState(memory.get());
    if (memory->recordingStatus != E_NOTIMPL || memory->indirectClampScratch || !side ||
        std::strcmp(side->firstFailureOp, "ExecuteIndirectX: GPU constant pages") != 0) {
        std::puts("FAIL: indirect root constants: unproven GPU page dependencies were not rejected early");
        return kTestRcFail;
    }
    std::puts("PASS: indirect root constant remap, exact reset, counted zero, GPU-only source and dependency guards");
    return kTestRcPass;
}

} // namespace pc_compat::uma_coherency_test
