#include "uma_coherency_common.h"

#include "../../core/binding/translated_ia.h"
#include "../fixtures/buffer_readback_fixture.h"
#include "../fixtures/device_fixture.h"

namespace pc_compat::uma_coherency_test {
namespace {

std::string g_xmemOverridePath;

std::string& ActiveCaseDetailReason() noexcept
{
    static thread_local std::string reason;
    return reason;
}

} // namespace

void SetXmemOverridePath(std::string path)
{
    g_xmemOverridePath = std::move(path);
}

int ReturnTestSkip(const char* reason) noexcept
{
    const char* msg = (reason && reason[0] != '\0') ? reason : "dependency unavailable";
    std::printf("SKIP: %s\n", msg);
    ActiveCaseDetailReason() = msg;
    return kTestRcSkip;
}

int ReturnTestBlocked(const char* reason) noexcept
{
    const char* msg = (reason && reason[0] != '\0') ? reason : "fixture blocked";
    std::printf("BLOCKED: %s\n", msg);
    ActiveCaseDetailReason() = msg;
    return kTestRcBlocked;
}

// Acquire and pin xmem.dll for the process lifetime so cached mapped-identity
// export pointers never dangle across multi-case runs.
HMODULE AcquirePinnedXMemModuleForTest() noexcept
{
    static HMODULE s_pinned = nullptr;
    if (s_pinned) return s_pinned;
    if (!g_xmemOverridePath.empty()) {
        const std::wstring wide = pc_compat::test_runner::Utf8ToWide(g_xmemOverridePath);
        s_pinned = LoadLibraryW(wide.c_str());
        return s_pinned;
    }
    if (test_fixtures::TryLoadGateXMemModule(s_pinned)) return s_pinned;
    if (HMODULE existing = GetModuleHandleW(L"xmem.dll")) {
        s_pinned = existing;
        return s_pinned;
    }
    const wchar_t* const candidates[] = {
        L"xmem.dll",
        L"..\\..\\xmem\\build\\xmem.dll",
        L"..\\xmem\\build\\xmem.dll",
        L"..\\..\\bin\\xmem.dll",
    };
    for (const wchar_t* path : candidates) {
        if (HMODULE mod = LoadLibraryW(path)) {
            s_pinned = mod;
            return s_pinned;
        }
    }
    return nullptr;
}

pc_compat::test_runner::CaseResult WrapLegacyCaseRc(int (*fn)())
{
    using pc_compat::test_runner::CaseResult;
    ActiveCaseDetailReason().clear();
    const int rc = fn();
    std::string detail = std::move(ActiveCaseDetailReason());
    ActiveCaseDetailReason().clear();
    if (rc == kTestRcPass) return CaseResult::Pass(std::move(detail));
    if (rc == kTestRcSkip) {
        return CaseResult::Skip(detail.empty() ? std::string("dependency unavailable") : std::move(detail));
    }
    if (rc == kTestRcBlocked) {
        return CaseResult::Blocked(detail.empty() ? std::string("fixture or dependency blocked") : std::move(detail));
    }
    return CaseResult::Fail(detail.empty() ? std::string("assertion failed") : std::move(detail));
}

HRESULT PrepareTestUmaPrologueForLists(
    ID3D12Device* device,
    D3D12_COMMAND_LIST_TYPE queueType,
    std::span<const pc_compat::d3d12_internal::UmaSubmittedListKey> submittedLists,
    pc_compat::d3d12_internal::UmaBufferPrologueUpload& outUpload) noexcept
{
    using namespace pc_compat::d3d12_internal;
    SubmissionUmaPlan plan{};
    const HRESULT hr = BuildSubmissionUmaPlan(device, submittedLists, /*buildReadbackWaitRanges=*/false, plan);
    if (FAILED(hr)) return hr;
    ExecuteSubmissionUmaPlan(device, plan, /*waitedForReadbacks=*/false);
    return PrepareUmaBufferPrologueUpload(device, queueType, outUpload);
}

// Ownership-only oracle: use the production submission plan without replaying uploads.
void PublishTestSubmissionGpuWrites(
    ID3D12Device* device,
    std::span<const pc_compat::d3d12_internal::UmaSubmittedListKey> submittedLists) noexcept
{
    using namespace pc_compat::d3d12_internal;
    SubmissionUmaPlan plan{};
    if (SUCCEEDED(BuildSubmissionUmaPlan(device, submittedLists, /*buildReadbackWaitRanges=*/false, plan))) {
        PublishSubmissionGpuWrites(plan);
    }
}

bool CreateOracleD3D12Device(Microsoft::WRL::ComPtr<ID3D12Device>& outDevice)
{
    using Microsoft::WRL::ComPtr;
    outDevice.Reset();
    const HMODULE d3dMod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto createDevice = d3dMod ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3dMod, "D3D12CreateDevice")) : nullptr;
    if (!createDevice) {
        return false;
    }
    const HRESULT hwHr = createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&outDevice));
    if (SUCCEEDED(hwHr) && outDevice) {
        return true;
    }
    std::printf("[CreateOracleD3D12Device] hardware D3D12CreateDevice(nullptr) failed hr=0x%08lX; falling back to WARP\n",
        static_cast<unsigned long>(hwHr));
    return pc_compat::test_fixtures::CreateWarpD3D12Device(outDevice, D3D_FEATURE_LEVEL_11_0);
}

bool SerializeOracleRootSignature(
    ID3D12Device* device,
    const D3D12_ROOT_SIGNATURE_DESC& desc,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRoot)
{
    using Microsoft::WRL::ComPtr;
    outRoot.Reset();
    const HMODULE d3dMod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto serializeFn = d3dMod ? std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(d3dMod, "D3D12SerializeRootSignature")) : nullptr;
    if (!device || !serializeFn) {
        return false;
    }
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> err;
    if (FAILED(serializeFn(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) || !blob) {
        return false;
    }
    return SUCCEEDED(device->CreateRootSignature(
        0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&outRoot))) &&
        outRoot != nullptr;
}

bool CompileOracleCs50(const char* src, std::vector<uint8_t>& outBytecode)
{
    if (!src) {
        return false;
    }
    return CompileTestHlsl(src, "oracle_cs.hlsl", outBytecode, "cs_5_0");
}

bool CompileTestHlsl(
    const char* src,
    const char* name,
    std::vector<uint8_t>& outBytecode,
    const char* profile)
{
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
        UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        return false;
    }
    const auto fnCompile = reinterpret_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
    if (!fnCompile) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> err;
    const HRESULT hr = fnCompile(
        src, std::strlen(src), name, nullptr, nullptr,
        "main", profile, 0u, 0u, code.GetAddressOf(), err.GetAddressOf());
    if (FAILED(hr) || !code || code->GetBufferSize() == 0u) {
        return false;
    }
    outBytecode.resize(code->GetBufferSize());
    std::memcpy(outBytecode.data(), code->GetBufferPointer(), code->GetBufferSize());
    return true;
}

bool CompileUmaCopyComputeShader(std::vector<uint8_t>& outBytecode)
{
    static constexpr char kSrc[] =
        "ByteAddressBuffer srcBuf : register(t0);\n"
        "RWByteAddressBuffer dstBuf : register(u0);\n"
        "[numthreads(1,1,1)] void main() { dstBuf.Store2(0, uint2(srcBuf.Load(0), srcBuf.Load(4096))); }\n";
    return CompileTestHlsl(kSrc, "uma_audit_cs.hlsl", outBytecode, "cs_5_0");
}

ULONG ProbeComRefCount(IUnknown* obj) noexcept
{
    if (!obj) {
        return 0u;
    }
    obj->AddRef();
    return obj->Release();
}

bool VirginRoGuardAlloc::Allocate(size_t num64kPages, uintptr_t startVa, uintptr_t searchSpan) noexcept
{
    Release();
    const SIZE_T allocBytes = num64kPages * 65536u;
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    for (uintptr_t va = startVa; va < startVa + searchSpan && !ptr; va += 0x1000000ull) {
        bool virgin = true;
        for (size_t i = 0u; i < num64kPages; ++i) {
            const auto st = roGuard.QueryPageState(static_cast<uint64_t>(va) + i * 65536ull);
            if (st.armed || st.backedOff || st.faultCooldownActive || st.faultCount != 0u) {
                virgin = false;
                break;
            }
        }
        if (!virgin) continue;
        ptr = static_cast<uint8_t*>(VirtualAlloc(
            reinterpret_cast<void*>(va), allocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!ptr) {
        ptr = static_cast<uint8_t*>(VirtualAlloc(
            nullptr, allocBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (ptr) {
        bytes = allocBytes;
        return true;
    }
    return false;
}

void VirginRoGuardAlloc::Release() noexcept
{
    if (ptr) {
        VirtualFree(ptr, 0u, MEM_RELEASE);
        ptr = nullptr;
        bytes = 0u;
    }
}

DirectQueueFixture::~DirectQueueFixture() noexcept
{
    if (device) {
        pc_compat::d3d12_internal::ForgetUmaBufferPrologueDevice(device.Get());
    }
}

bool DirectQueueFixture::Init() noexcept
{
    if (!CreateOracleD3D12Device(device)) {
        return false;
    }
    const D3D12_COMMAND_QUEUE_DESC qd{
        D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    return SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) &&
        SUCCEEDED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));
}

bool DirectQueueFixture::WaitQueue() noexcept
{
    ++fenceVal;
    return queue && fence &&
        SUCCEEDED(queue->Signal(fence.Get(), fenceVal)) &&
        SUCCEEDED(fence->SetEventOnCompletion(fenceVal, nullptr));
}

bool DirectQueueFixture::CreateBuffer(
    UINT64 bytes,
    D3D12_HEAP_TYPE heapType,
    D3D12_RESOURCE_STATES state,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out,
    D3D12_RESOURCE_FLAGS flags) noexcept
{
    const D3D12_HEAP_PROPERTIES hp = test_fixtures::HeapProps(heapType);
    const D3D12_RESOURCE_DESC desc = test_fixtures::BufferDesc(bytes, flags);
    return device &&
        SUCCEEDED(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(out.GetAddressOf()))) &&
        out != nullptr;
}

int MirroredHeapFixture::Init(
    size_t mirror64kPages,
    uintptr_t startVa,
    bool withSrvBackingCbvRestage,
    const char* tag) noexcept
{
    const char* label = (tag && tag[0] != '\0') ? tag : "mirror-fixture";
    const HMODULE dll = LoadLibraryW(L"d3d12.dll");
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) || !device) {
        return ReturnTestSkip("native D3D12 device unavailable");
    }
    descriptorInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (descriptorInc != sizeof(Bridge::CpuMirrorToken)) {
        return ReturnTestSkip("incompatible descriptor increment");
    }
    if (!mirrorMem.Allocate(mirror64kPages, startVa)) {
        std::printf("FAIL: %s VirtualAlloc failed\n", label);
        return kTestRcFail;
    }
    visSlotCount = static_cast<UINT>(mirrorMem.bytes / sizeof(Bridge::CpuMirrorToken));
    visBase = reinterpret_cast<UINT64>(mirrorMem.ptr);

    bridge = std::make_unique<Bridge>(device.Get());
    bridge->SetCpuCopyMirrorEnabled(true);
    if (withSrvBackingCbvRestage) {
        srvBacking = pc_compat::ScarlettSrvBackingResolver::Create(device.Get(), nullptr);
        if (!srvBacking) {
            std::printf("FAIL: %s ScarlettSrvBackingResolver::Create failed\n", label);
            return kTestRcFail;
        }
        bridge->SetCbvRestageCallback(
            [](void* ctx, UINT64 addr, UINT bytes, D3D12_CONSTANT_BUFFER_VIEW_DESC& out,
               Bridge::CbvSnapshotPtr& owner) noexcept {
                return static_cast<pc_compat::ScarlettSrvBackingResolver*>(ctx)->StageConstantBufferView(
                    addr, bytes, out, owner);
            },
            srvBacking.get());
    }

    Bridge::HeapOptions visOpts{};
    visOpts.xboxCpu = {visBase, descriptorInc};
    visOpts.xboxGpu = {visBase, descriptorInc};
    visOpts.mirrorXboxCpu = true;
    D3D12_DESCRIPTOR_HEAP_DESC visHd{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, visSlotCount,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    if (FAILED(bridge->CreateHeap(visHd, visOpts, visHeap)) || !visHeap) {
        std::printf("FAIL: %s visible mirror heap creation failed\n", label);
        return kTestRcFail;
    }
    return kTestRcPass;
}

MirroredHeapFixture::~MirroredHeapFixture() noexcept
{
    if (device) {
        pc_compat::d3d12_internal::ForgetUmaBufferPrologueDevice(device.Get());
    }
    if (bridge) {
        bridge->SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
        bridge->SetPendingRawMaterializeCallback(nullptr, nullptr);
        bridge->SetCbvRestageCallback(nullptr, nullptr);
    }
    visHeap.reset();
    bridge.reset();
    srvBacking.reset();
}

void DeferredMirrorTestDecoder::Attach(Bridge& bridge) noexcept
{
    bridge.SetPendingRawMaterializeCallback(
        [](void* context, const Bridge::PendingRawWriteRequest& req, bool,
           Bridge::PendingRawMaterializeResult& out) noexcept {
            auto& decoder = *static_cast<DeferredMirrorTestDecoder*>(context);
            D3D12_RESOURCE_DESC resource{};
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            if (req.isUav || req.resLen != sizeof(resource) || req.viewLen < sizeof(srv)) return false;
            std::memcpy(&resource, req.resBytes, sizeof(resource));
            std::memcpy(&srv, req.viewBytes, sizeof(srv));
            if (srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER && decoder.buffer) {
                out.resource = decoder.buffer;
                out.resourceIsNativeUnwrapped = true;
                out.srvDesc = srv;
            } else if (srv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                out.isDeferredUmaTex = true;
                auto& tex = out.deferredUmaTex;
                tex.titleAddr = reinterpret_cast<UINT64>(context);
                tex.backingBytes = 65536ull;
                tex.scarlettDesc = resource;
                tex.createFmt = tex.viewFmt = srv.Format;
                tex.expectedDim = resource.Dimension;
                tex.viewDim = srv.ViewDimension;
                tex.width = static_cast<UINT>(resource.Width);
                tex.height = resource.Height;
            } else {
                return false;
            }
            out.ok = true;
            return true;
        }, this);
    bridge.SetDeferredUmaTexMaterializeCallback(
        [](void*, const Bridge::DeferredUmaTexMirrorDesc&, bool,
           Microsoft::WRL::ComPtr<ID3D12Resource>&, D3D12_SHADER_RESOURCE_VIEW_DESC&) noexcept {
            return S_FALSE; // The texture remains unavailable until streaming completes.
        }, this);
}

HRESULT DeferredMirrorTestDecoder::StageTexture(Bridge& bridge, SIZE_T slot) noexcept
{
    const D3D12_RESOURCE_DESC resource{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, 64u, 64u, 1u, 1u,
        DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = resource.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1u;
    return bridge.StagePendingRawWrite(slot, false, &resource, static_cast<uint8_t>(sizeof(resource)),
        &srv, static_cast<uint8_t>(sizeof(srv)));
}

BOOL WINAPI DeferredMirrorTestDecoder::HasWatch(LPCVOID base, SIZE_T bytes) noexcept
{
    ULONG_PTR count = 1u;
    PVOID page = nullptr;
    DWORD granularity = 0u;
    return GetWriteWatch(0u, const_cast<PVOID>(base), (std::min)(bytes, SIZE_T{4096u}),
                         &page, &count, &granularity) == 0u;
}

BOOL WINAPI DeferredMirrorTestDecoder::QueryWatch(
    PVOID base, SIZE_T bytes, PVOID* pages, ULONG_PTR* count,
    LPDWORD granularity, BOOL reset) noexcept
{
    return GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0u, base, bytes, pages, count, granularity) == 0u;
}

// Dispatch against the actual visible descriptor handles while their owners are alive.
bool ReadMirroredRawSrvWords(
    ID3D12Device* device,
    ID3D12DescriptorHeap* visible,
    std::span<const D3D12_GPU_DESCRIPTOR_HANDLE> handles,
    std::span<UINT32> values)
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::translated_detail::CreateDefaultBuffer;
    using pc_compat::translated_detail::MakeTransitionBarrier;

    if (handles.empty() || handles.size() != values.size()) return false;
    const UINT64 bufferBytes = handles.size() * D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
    const D3D12_HEAP_PROPERTIES props = test_fixtures::HeapProps(D3D12_HEAP_TYPE_READBACK);
    const D3D12_RESOURCE_DESC desc = test_fixtures::BufferDesc(bufferBytes);
    ComPtr<ID3D12Resource> output, readback;
    if (FAILED(CreateDefaultBuffer(device, bufferBytes, true, output)) ||
        FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) return false;

    static constexpr char shader[] =
        "ByteAddressBuffer source : register(t0); RWByteAddressBuffer output : register(u0);"
        "[numthreads(1,1,1)] void main() { output.Store(0, source.Load(0)); }";
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1u, &range};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{2u, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    std::vector<uint8_t> bytecode;
    ComPtr<ID3D12RootSignature> root;
    if (!CompileOracleCs50(shader, bytecode) || !SerializeOracleRootSignature(device, rootDesc, root)) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))) ||
        FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(),
            IID_PPV_ARGS(&list))) || FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;
    auto barrier = MakeTransitionBarrier(output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1u, &barrier);
    ID3D12DescriptorHeap* const heaps[]{visible};
    list->SetDescriptorHeaps(1u, heaps);
    list->SetComputeRootSignature(root.Get());
    for (size_t i = 0u; i < handles.size(); ++i) {
        list->SetComputeRootDescriptorTable(0u, handles[i]);
        list->SetComputeRootUnorderedAccessView(1u,
            output->GetGPUVirtualAddress() + i * D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
        list->Dispatch(1u, 1u, 1u);
    }
    barrier = MakeTransitionBarrier(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(readback.Get(), 0u, output.Get(), 0u, bufferBytes);
    if (FAILED(list->Close())) return false;
    HANDLE completed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!completed) return false;
    ID3D12CommandList* const lists[]{list.Get()};
    queue->ExecuteCommandLists(1u, lists);
    const bool done = SUCCEEDED(queue->Signal(fence.Get(), 1ull)) &&
        SUCCEEDED(fence->SetEventOnCompletion(1ull, completed)) && WaitForSingleObject(completed, 5000u) == WAIT_OBJECT_0;
    CloseHandle(completed);
    void* mapped = nullptr;
    const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(bufferBytes)}, noRead{};
    if (!done || FAILED(readback->Map(0u, &readRange, &mapped)) || !mapped) return false;
    for (size_t i = 0u; i < handles.size(); ++i) {
        std::memcpy(&values[i], static_cast<const std::byte*>(mapped) + i * D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT,
            sizeof(values[i]));
    }
    readback->Unmap(0u, &noRead);
    return true;
}

bool CreateMirrorRawSource(
    ID3D12Device* device,
    UINT32 pattern,
    Microsoft::WRL::ComPtr<ID3D12Resource>& source)
{
    const D3D12_HEAP_PROPERTIES props = test_fixtures::HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    const D3D12_RESOURCE_DESC desc = test_fixtures::BufferDesc(kMirrorRawSourceBytes);
    if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&source)))) return false;
    void* mapped = nullptr;
    const D3D12_RANGE noRead{}, dataWritten{0u, sizeof(pattern)};
    if (FAILED(source->Map(0u, &noRead, &mapped)) || !mapped) return false;
    std::memcpy(mapped, &pattern, sizeof(pattern));
    source->Unmap(0u, &dataWritten);
    return true;
}

bool CheckComputeRootSrv(
    pc_compat::d3d12_internal::binding_detail::ComputeRootVaResolveContext& ctx,
    UINT64 titleVa,
    ID3D12Resource* native,
    UINT64 remainingBytes,
    UINT64 nativeOffset)
{
    pc_compat::scarlett_compute::ResolvedRootGpuVa out{};
    const bool ok = ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_SRV, out) &&
        out.resource.Get() == native && out.gpuVirtualAddress == native->GetGPUVirtualAddress() + nativeOffset &&
        out.remainingBytes == remainingBytes && !out.isUmaPoolBacked;
    if (!ok) {
        std::printf("  Root SRV got GPUVA=%llX bytes=%llu, expected GPUVA=%llX bytes=%llu\n",
            out.gpuVirtualAddress, out.remainingBytes, native->GetGPUVirtualAddress() + nativeOffset, remainingBytes);
    }
    return ok;
}

bool CheckComputeRootProjections(ID3D12Device* device, ID3D12Resource* native, UINT64 titleVa)
{
    using namespace pc_compat::d3d12_internal::binding_detail;
    using pc_compat::scarlett_compute::ResolvedRootGpuVa;
    using pc_compat::scarlett_compute::UmaRootBufferPool;
    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    constexpr UINT64 kLogicalBytes = 1026ull;
    constexpr UINT64 kNativeOffset = 260ull;
    constexpr UINT64 kZeroOffsetBytes = 512ull;
    const UINT64 zeroOffsetTitleVa = titleVa + 2048ull;
    auto main = registry->RegisterProjectedBuffer(titleVa, kLogicalBytes, native, kNativeOffset);
    auto second = registry->RegisterProjectedBuffer(zeroOffsetTitleVa, kZeroOffsetBytes, native, 0ull);
    if (!main.Valid() || !second.Valid()) return false;

    ComputeRootVaResolveContext ctx{};
    ctx.registry = registry.get();
    ctx.desktopDevice = device;
    UmaRootBufferPool pool(UmaRootBufferPool::kMinTileBytes, 2u * UmaRootBufferPool::kMinTileBytes);
    ctx.umaPool = &pool;
    ResolvedRootGpuVa out{};
    const UINT64 gpuBase = native->GetGPUVirtualAddress();
    // A nonzero backing origin determines desktop CBV alignment, including
    // when the offset relative to the title window is not itself aligned.
    constexpr UINT64 kCbvTitleOffset = 252ull;
    if (!CheckComputeRootSrv(ctx, titleVa, native, kLogicalBytes, kNativeOffset) ||
        !CheckComputeRootSrv(ctx, zeroOffsetTitleVa, native, kZeroOffsetBytes) ||
        !CheckComputeRootSrv(ctx, titleVa + 4ull, native, kLogicalBytes - 4ull, kNativeOffset + 4ull) ||
        !CheckComputeRootSrv(ctx, titleVa, native, kLogicalBytes, kNativeOffset) ||
        ResolveComputeRootGpuVa(&ctx, titleVa + 1024ull, D3D12_ROOT_PARAMETER_TYPE_SRV, out) || !out.hasProjectedBinding ||
        ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_CBV, out) || !out.hasProjectedBinding ||
        !ResolveComputeRootGpuVa(&ctx, titleVa + kCbvTitleOffset, D3D12_ROOT_PARAMETER_TYPE_CBV, out) ||
        out.gpuVirtualAddress != gpuBase + kNativeOffset + kCbvTitleOffset ||
        out.remainingBytes != kLogicalBytes - kCbvTitleOffset) {
        std::printf("  projected root bounds/alignment (gpuVa=%llX remaining=%llu projected=%u)\n",
            out.gpuVirtualAddress, out.remainingBytes, out.hasProjectedBinding ? 1u : 0u);
        return false;
    }

    const bool resolvedUav = ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_UAV, out);
    auto& writes = pc_compat::GpuWrittenResourceTracker::Instance();
    const bool wroteInside = writes.IsRangeWritten(native, kNativeOffset, 4ull);
    const bool wroteBefore = writes.IsRangeWritten(native, 0ull, kNativeOffset);
    const bool wroteAfter = writes.IsRangeWritten(native, kNativeOffset + kLogicalBytes, 4ull);
    const bool correctWriteWindow = resolvedUav && out.gpuVirtualAddress == gpuBase + kNativeOffset &&
        wroteInside && !wroteBefore && !wroteAfter;
    if (!correctWriteWindow) {
        std::printf("  projected root UAV (resolved=%u gpuVa=%llX expected=%llX outside-before=%u inside=%u outside-after=%u)\n",
            resolvedUav ? 1u : 0u, out.gpuVirtualAddress, gpuBase + kNativeOffset,
            wroteBefore ? 1u : 0u, wroteInside ? 1u : 0u, wroteAfter ? 1u : 0u);
        return false;
    }

    // Device-scoped registries start their epochs independently. A resolved
    // address in the previous registry must not survive a switch to this one.
    auto otherRegistry = pc_compat::ScarlettResourceAddressRegistry::Create();
    auto otherMain = otherRegistry->RegisterProjectedBuffer(titleVa, kLogicalBytes, native, kNativeOffset + 512ull);
    auto otherSecond = otherRegistry->RegisterProjectedBuffer(zeroOffsetTitleVa, kZeroOffsetBytes, native, 0ull);
    if (!otherMain.Valid() || !otherSecond.Valid() || otherRegistry->MutationEpoch() != ctx.registryEpoch) return false;
    ctx.registry = otherRegistry.get();
    return CheckComputeRootSrv(ctx, titleVa, native, kLogicalBytes, kNativeOffset + 512ull);
}

bool CheckInputAssemblerProjections(ID3D12Device* device, ID3D12Resource* native)
{
    using namespace pc_compat::d3d12_internal;
    using Microsoft::WRL::ComPtr;
    const auto release = [](void* address) { if (address) VirtualFree(address, 0u, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> gpuOnlyTitleVa(
        VirtualAlloc(nullptr, kComputeRootScratchBytes, MEM_RESERVE, PAGE_NOACCESS), release);
    if (!gpuOnlyTitleVa) return false;
    const auto titleVa = reinterpret_cast<UINT64>(gpuOnlyTitleVa.get());
    // Clear any stale UMA probe intervals from earlier phases' freed MEM_PRIVATE
    // allocations whose VA the OS may hand back to this MEM_RESERVE PAGE_NOACCESS block.
    for (UINT64 off = 0ull; off < kComputeRootScratchBytes; off += 4096ull) {
        pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(titleVa + off);
    }
    constexpr UINT64 kNativeOrigin = 768ull;
    constexpr UINT kWindowBytes = 512u;
    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    auto binding = registry->RegisterProjectedBuffer(titleVa, kWindowBytes, native, kNativeOrigin);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> desktop;
    if (!binding.Valid() || FAILED(device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&desktop)))) return false;
    std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)> list(
        new ScarlettCommandList(std::move(desktop), allocator.Get(), false, nullptr), &ScarlettCommandList::Release);
    if (!list->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) return false;
    list->resourceRegistry = registry;

    const UINT64 nativeVa = native->GetGPUVirtualAddress() + kNativeOrigin;
    const D3D12_INDEX_BUFFER_VIEW indices{titleVa + 4ull, 6u, DXGI_FORMAT_R16_UINT};
    ScarlettCommandList::SetIndexBufferX(list.get(), &indices);
    D3D12_INDEX_BUFFER_VIEW resolvedIndices{};
    ID3D12Resource* nativeIndices = nullptr;
    if (FAILED(list->recordingStatus) || !translated_gfx_detail::StageTranslatedIndexBuffer(
            *list, resolvedIndices, &nativeIndices) || nativeIndices != native ||
        resolvedIndices.BufferLocation != nativeVa + 4ull || resolvedIndices.SizeInBytes != indices.SizeInBytes) return false;

    // A cache hit must return the same resource for IA barriers. After
    // ClearState the cached view alone cannot establish a binding.
    nativeIndices = nullptr;
    if (!translated_gfx_detail::StageTranslatedIndexBuffer(*list, resolvedIndices, &nativeIndices) ||
        nativeIndices != native || resolvedIndices.BufferLocation != nativeVa + 4ull) return false;
    list->ClearStagedIbFastCache();
    list->vertexBufferStaging.hasPendingIb = false;
    if (translated_gfx_detail::StageTranslatedIndexBuffer(*list, resolvedIndices, &nativeIndices) ||
        nativeIndices || resolvedIndices.BufferLocation) return false;

    const D3D12_VERTEX_BUFFER_VIEW vertices{titleVa + 4ull, kWindowBytes, sizeof(UINT32)};
    ScarlettCommandList::SetVertexBuffersX(list.get(), 0u, 1u, &vertices);
    pc_compat::translated_shader_cache::TranslatedGraphicsPlan plan{};
    plan.inputElements.push_back({0u, 0u, DXGI_FORMAT_R32_UINT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA});
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> resolvedVertices{};
    UINT first = 0u, count = 0u;
    translated_gfx_detail::NativeGraphicsInputs inputs{};
    if (!translated_gfx_detail::StageTranslatedVertexBuffers(inputs, *list, plan, resolvedVertices, first, count) ||
        inputs.count != 1u || inputs.vertices[0] != native ||
        first != 0u || count != 1u || resolvedVertices[0].BufferLocation != nativeVa + 4ull ||
        resolvedVertices[0].SizeInBytes != kWindowBytes - 4u) return false;

    // A missing edge slot still belongs to the IA update. Otherwise the
    // previous native buffer survives a title-side unbind of that slot.
    constexpr UINT kLastSlot = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1u;
    plan.inputElements.push_back({kLastSlot, 0u, DXGI_FORMAT_R32_UINT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA});
    ScarlettCommandList::SetVertexBuffersX(list.get(), kLastSlot, 1u, &vertices);
    const auto stageWholeLayout = [&]() {
        return SUCCEEDED(list->recordingStatus) &&
            translated_gfx_detail::StageTranslatedVertexBuffers(inputs, *list, plan, resolvedVertices, first, count) &&
            first == 0u && count == kLastSlot + 1u;
    };
    const auto isNullVertexView = [](const D3D12_VERTEX_BUFFER_VIEW& view) {
        return view.BufferLocation == 0ull && view.SizeInBytes == 0u && view.StrideInBytes == 0u;
    };
    if (!stageWholeLayout() || resolvedVertices[kLastSlot].BufferLocation != nativeVa + 4ull) return false;
    ScarlettCommandList::SetVertexBuffersX(list.get(), 0u, 1u, nullptr);
    if (!stageWholeLayout() || !isNullVertexView(resolvedVertices[0]) ||
        resolvedVertices[kLastSlot].BufferLocation != nativeVa + 4ull) return false;
    ScarlettCommandList::SetVertexBuffersX(list.get(), kLastSlot, 1u, nullptr);
    if (!stageWholeLayout() || !isNullVertexView(resolvedVertices[0]) ||
        !isNullVertexView(resolvedVertices[kLastSlot]) || inputs.count != 0u) return false;
    plan.inputElements.clear();
    if (!translated_gfx_detail::StageTranslatedVertexBuffers(inputs, *list, plan, resolvedVertices, first, count) ||
        first != 0u || count != 0u) return false;

    const D3D12_INDEX_BUFFER_VIEW pastEnd{titleVa + kWindowBytes - 2ull, 6u, DXGI_FORMAT_R16_UINT};
    ScarlettCommandList::SetIndexBufferX(list.get(), &pastEnd);
    const bool recordingOk = list->recordingStatus == E_NOINTERFACE;

    // QUADLIST synthetic IB: BaseVertexLocation + index must stay within INT
    // range in 64-bit arithmetic; a start near INT_MAX with a full quad's
    // vertices overflows signed 32-bit IA math and must be rejected.
    D3D12_INDEX_BUFFER_VIEW quadIb{};
    UINT quadIndexCount = 0u;
    INT quadBaseVertex = 0;
    const bool overflowRejected = !translated_ia::TryBuildSvVertexIdQuadListIndexBuffer(
        *list, 32u, 0x7FFFFFF0u, quadIb, quadIndexCount, quadBaseVertex);
    const bool validBuilt = translated_ia::TryBuildSvVertexIdQuadListIndexBuffer(
        *list, 32u, 0u, quadIb, quadIndexCount, quadBaseVertex) &&
        quadIndexCount == 48u && quadBaseVertex == 0;
    const bool vertexRangeOk =
        translated_ia::QuadListVertexRangeInBounds64(-3, 3ull, 10ull) &&
        !translated_ia::QuadListVertexRangeInBounds64(-3, 2ull, 10ull) &&
        !translated_ia::QuadListVertexRangeInBounds64((std::numeric_limits<INT>::min)(), 0ull, 0ull) &&
        translated_ia::QuadListVertexRangeInBounds64((std::numeric_limits<INT>::max)(), 0ull, 0ull);

    // Staging reuse validation: a stride-misaligned sub-view must not reuse a
    // staged region, and a corrupted cached quad index view must rebuild.
    bool stagingReuseOk = false;
    {
        std::unique_ptr<void, decltype(release)> vbMem(
            VirtualAlloc(nullptr, 512u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), release);
        if (vbMem) {
            std::memset(vbMem.get(), 0x5A, 512u);
            const UINT64 vbBase = reinterpret_cast<UINT64>(vbMem.get());
            auto& pool = list->vertexBufferStaging;
            ID3D12GraphicsCommandList* const desktopList = list->desktop.Get();
            D3D12_VERTEX_BUFFER_VIEW stagedWhole{}, stagedAligned{}, stagedMisaligned{};
            bool reusedWhole = true, reusedAligned = false, reusedMisaligned = true;
            const D3D12_VERTEX_BUFFER_VIEW whole{vbBase, 256u, 8u};
            const D3D12_VERTEX_BUFFER_VIEW aligned{vbBase + 16ull, 64u, 8u};
            const D3D12_VERTEX_BUFFER_VIEW misaligned{vbBase + 4ull, 64u, 8u};
            const HRESULT hrWhole = pool.StageSingleView(desktopList, whole, stagedWhole, reusedWhole);
            const HRESULT hrAligned = pool.StageSingleView(desktopList, aligned, stagedAligned, reusedAligned);
            const HRESULT hrMisaligned = pool.StageSingleView(desktopList, misaligned, stagedMisaligned, reusedMisaligned);
            D3D12_INDEX_BUFFER_VIEW q1{}, q2{};
            const HRESULT qhr1 = pool.StageQuadListIndices(desktopList, 4u, q1);
            pool.quadListIndexView.Format = DXGI_FORMAT_R16_UINT;
            const HRESULT qhr2 = pool.StageQuadListIndices(desktopList, 4u, q2);
            stagingReuseOk = SUCCEEDED(hrWhole) && !reusedWhole &&
                SUCCEEDED(hrAligned) && reusedAligned &&
                SUCCEEDED(hrMisaligned) && !reusedMisaligned &&
                SUCCEEDED(qhr1) && SUCCEEDED(qhr2) &&
                q2.Format == DXGI_FORMAT_R32_UINT && q2.BufferLocation != 0ull;
        }
    }
    return recordingOk && overflowRejected && validBuilt && vertexRangeOk && stagingReuseOk;
}

bool CheckRegistryRootResolveOptions(
    pc_compat::ScarlettResourceAddressRegistry& registry,
    UINT64 baseVa,
    ID3D12Resource* native)
{
    using Registry = pc_compat::ScarlettResourceAddressRegistry;
    constexpr UINT64 kChildOffset = 256ull;
    constexpr UINT64 kChildBytes = 512ull;
    const UINT64 childVa = baseVa + kChildOffset;
    auto childDesc = native->GetDesc();
    // The registry uses the planned buffer width to size a lazy registration.
    childDesc.Width = kChildBytes;
    auto parent = registry.Register(baseVa, kComputeRootScratchBytes, native);
    // A lazy proxy can reach refcount zero before its registration is removed.
    // Deny reference acquisition to exercise that window without a timing race.
    auto retiringProxy = registry.RegisterLazy(childVa, kChildBytes, native, childDesc, nullptr,
        +[](ID3D12Resource*) noexcept { return false; });
    if (!parent.Valid() || !retiringProxy.Valid()) return false;

    Registry::ResolveOptions withReferences{};
    withReferences.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    auto nativeOnly = withReferences;
    nativeOnly.includeProxy = false;
    auto metadataOnly = nativeOnly;
    metadataOnly.includeNative = false;
    auto proxyOnly = withReferences;
    proxyOnly.includeNative = false;

    Registry::SpanMetadata metadata{};
    Registry::ResolvedEntry hit{};
    if (!registry.TryPeekAnyMetadata(childVa, metadata, D3D12_RESOURCE_DIMENSION_BUFFER) ||
        !metadata.exactBase || !registry.ResolveAny(childVa, hit, withReferences) ||
        hit.exactBase || hit.native.Get() != native || hit.offset != kChildOffset) {
        return false;
    }
    if (!registry.ResolveAny(childVa, hit, metadataOnly) || !hit.exactBase ||
        hit.backingBytes != kChildBytes || hit.native || hit.proxy) {
        return false;
    }
    if (!registry.ResolveAny(childVa, hit, nativeOnly) || !hit.exactBase || hit.native || hit.proxy ||
        !registry.ResolveAny(childVa, hit, proxyOnly) || hit.exactBase || hit.native || hit.proxy) {
        return false;
    }

    retiringProxy.Reset();
    auto liveProxy = registry.RegisterLazy(childVa, kChildBytes, native, childDesc);
    return liveProxy.Valid() &&
        registry.ResolveAny(childVa, hit, nativeOnly) && hit.exactBase && !hit.proxy &&
        registry.ResolveAny(childVa, hit, withReferences) && hit.exactBase &&
        hit.proxy.Get() == native && !hit.native && hit.backingBytes == kChildBytes;
}

bool CheckComputeRootUmaFallback(
    ID3D12Device* device,
    pc_compat::ScarlettResourceAddressRegistry& registry,
    ID3D12Resource* native)
{
    using namespace pc_compat::d3d12_internal::binding_detail;
    using namespace pc_compat::scarlett_compute;
    auto release = [](void* p) { if (p) VirtualFree(p, 0u, MEM_RELEASE); };
    std::unique_ptr<void, decltype(release)> scratch(
        VirtualAlloc(nullptr, kComputeRootScratchBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), release);
    if (!scratch) return false;
    const UINT64 titleVa = reinterpret_cast<UINT64>(scratch.get());
    ComputeRootVaResolveContext ctx{};
    ctx.registry = &registry;
    ctx.desktopDevice = device;
    ResolvedRootGpuVa ignored{};
    // Seed an exact negative decision before registering a native resource at
    // this address. The same context must observe both registration changes.
    if (ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_SRV, ignored)) {
        std::puts("FAIL: PHASE26 unregistered SRV resolved without a UMA pool");
        return false;
    }
    {
        auto registered = registry.Register(titleVa, kComputeRootScratchBytes, native);
        if (!registered.Valid() || !CheckComputeRootSrv(ctx, titleVa, native, kComputeRootScratchBytes)) {
            std::puts("FAIL: PHASE26 Compute Root missed the new exact 4 KiB registration");
            return false;
        }
    }
    if (ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_SRV, ignored)) {
        std::puts("FAIL: PHASE26 Compute Root kept the removed registration");
        return false;
    }

    UmaRootBufferPool pool(UmaRootBufferPool::kMinTileBytes, 2u * UmaRootBufferPool::kMinTileBytes);
    ctx.umaPool = &pool;
    const auto checkStagedCbv = [&](uint32_t marker, ResolvedRootGpuVa& out) {
        std::memcpy(scratch.get(), &marker, sizeof(marker));
        if (!ResolveComputeRootGpuVa(&ctx, titleVa, D3D12_ROOT_PARAMETER_TYPE_CBV, out) ||
            !out.resource || out.isUmaPoolBacked || out.remainingBytes < sizeof(marker)) {
            return false;
        }
        D3D12_HEAP_PROPERTIES props{};
        if (FAILED(out.resource->GetHeapProperties(&props, nullptr)) || props.Type != D3D12_HEAP_TYPE_UPLOAD) {
            return false;
        }
        const auto base = out.resource->GetGPUVirtualAddress();
        if (out.desc.Width < sizeof(marker) || out.gpuVirtualAddress < base ||
            out.gpuVirtualAddress - base > out.desc.Width - sizeof(marker)) {
            return false;
        }
        const SIZE_T offset = static_cast<SIZE_T>(out.gpuVirtualAddress - base);
        const D3D12_RANGE read{offset, offset + sizeof(marker)};
        void* mapped = nullptr;
        if (FAILED(out.resource->Map(0u, &read, &mapped)) || !mapped) return false;
        uint32_t staged = 0u;
        std::memcpy(&staged, static_cast<const uint8_t*>(mapped) + offset, sizeof(staged));
        const D3D12_RANGE noWrite{0u, 0u};
        out.resource->Unmap(0u, &noWrite);
        return staged == marker;
    };
    ResolvedRootGpuVa firstCbv{}, updatedCbv{};
    if (!checkStagedCbv(0x49EDAC71u, firstCbv) || !checkStagedCbv(0x5A0BDB38u, updatedCbv) ||
        firstCbv.gpuVirtualAddress == updatedCbv.gpuVirtualAddress) {
        std::puts("FAIL: PHASE26 Compute Root did not stage both UMA CBV snapshots");
        return false;
    }
    if (!CheckRegistryRootResolveOptions(registry, titleVa, native)) {
        std::puts("FAIL: PHASE26 ResolveAny did not preserve the selected span for each reference option");
        return false;
    }
    return true;
}

} // namespace pc_compat::uma_coherency_test
