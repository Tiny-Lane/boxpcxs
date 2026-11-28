#include "translated_indirect_clamp.h"

#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using pc_compat::IndirectArgumentKind;
using pc_compat::ScarlettIndirectClampPass;

void Fail(const char* expr, int line)
{
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    std::exit(1);
}

void CheckHr(HRESULT hr, const char* expr, int line)
{
    if (FAILED(hr)) {
        std::fprintf(stderr, "HRESULT 0x%08lX at line %d: %s\n",
                     static_cast<unsigned long>(hr), line, expr);
        std::exit(1);
    }
}

#define CHECK(expr) do { if (!(expr)) { Fail(#expr, __LINE__); } } while (0)
#define CHECK_HR(expr) CheckHr((expr), #expr, __LINE__)

template<class Fn>
Fn LoadSystemProc(const wchar_t* dllName, const char* procName)
{
    HMODULE mod = LoadLibraryExW(dllName, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(mod != nullptr);
    FARPROC sym = GetProcAddress(mod, procName);
    CHECK(sym != nullptr);
    return std::bit_cast<Fn>(sym);
}

struct TestHarness {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> infoQueue;
    ComPtr<ID3D12CommandQueue> directQueue;
    ComPtr<ID3D12CommandAllocator> directAlloc;
    ComPtr<ID3D12GraphicsCommandList> directList;
    ComPtr<ID3D12Fence> directFence;
    UINT64 directFenceVal = 0u;
    HANDLE directEvent = nullptr;

    ComPtr<ID3D12CommandQueue> computeQueue;
    ComPtr<ID3D12CommandAllocator> computeAlloc;
    ComPtr<ID3D12GraphicsCommandList> computeList;
    ComPtr<ID3D12Fence> computeFence;
    UINT64 computeFenceVal = 0u;
    HANDLE computeEvent = nullptr;

    decltype(&D3DCompile) compileFn = nullptr;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeRsFn = nullptr;

    ~TestHarness()
    {
        if (directEvent) {
            CloseHandle(directEvent);
        }
        if (computeEvent) {
            CloseHandle(computeEvent);
        }
    }

    void Init()
    {
        compileFn = LoadSystemProc<decltype(&D3DCompile)>(L"d3dcompiler_47.dll", "D3DCompile");
        serializeRsFn = LoadSystemProc<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            L"d3d12.dll", "D3D12SerializeRootSignature");

        HMODULE d3d12Mod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        CHECK(d3d12Mod != nullptr);
        auto getDebug = std::bit_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(
            GetProcAddress(d3d12Mod, "D3D12GetDebugInterface"));
        if (getDebug) {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(getDebug(IID_PPV_ARGS(debug.GetAddressOf())))) {
                debug->EnableDebugLayer();
                ComPtr<ID3D12Debug1> debug1;
                if (SUCCEEDED(debug.As(&debug1))) {
                    debug1->SetEnableGPUBasedValidation(TRUE);
                    std::printf("[INFO] D3D12 Debug Layer + GPU-Based Validation enabled\n");
                } else {
                    std::printf("[INFO] D3D12 Debug Layer enabled\n");
                }
            }
        }

        auto createFactory = LoadSystemProc<HRESULT(WINAPI*)(REFIID, void**)>(
            L"dxgi.dll", "CreateDXGIFactory1");
        ComPtr<IDXGIFactory4> factory;
        CHECK_HR(createFactory(IID_PPV_ARGS(factory.GetAddressOf())));

        ComPtr<IDXGIAdapter1> warp;
        CHECK_HR(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf())));

        auto createDevice = LoadSystemProc<PFN_D3D12_CREATE_DEVICE>(
            L"d3d12.dll", "D3D12CreateDevice");
        CHECK_HR(createDevice(
            warp.Get(),
            D3D_FEATURE_LEVEL_12_0,
            IID_PPV_ARGS(device.GetAddressOf())));

        if (SUCCEEDED(device.As(&infoQueue))) {
            infoQueue->ClearStoredMessages();
        }
        CHECK(infoQueue != nullptr);

        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        CHECK_HR(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(directQueue.GetAddressOf())));
        CHECK_HR(device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(directAlloc.GetAddressOf())));
        CHECK_HR(device->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, directAlloc.Get(), nullptr,
            IID_PPV_ARGS(directList.GetAddressOf())));
        CHECK_HR(directList->Close());
        CHECK_HR(device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(directFence.GetAddressOf())));
        directEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CHECK(directEvent != nullptr);

        qDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        CHECK_HR(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(computeQueue.GetAddressOf())));
        CHECK_HR(device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(computeAlloc.GetAddressOf())));
        CHECK_HR(device->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, computeAlloc.Get(), nullptr,
            IID_PPV_ARGS(computeList.GetAddressOf())));
        CHECK_HR(computeList->Close());
        CHECK_HR(device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(computeFence.GetAddressOf())));
        computeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CHECK(computeEvent != nullptr);
    }

    void AssertNoDebugMessages(const char* context)
    {
        if (!infoQueue) {
            return;
        }
        const UINT64 count = infoQueue->GetNumStoredMessages();
        bool bad = false;
        for (UINT64 i = 0u; i < count; ++i) {
            SIZE_T msgLen = 0u;
            if (FAILED(infoQueue->GetMessage(i, nullptr, &msgLen)) || msgLen == 0u) {
                continue;
            }
            std::vector<uint8_t> storage(msgLen);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (FAILED(infoQueue->GetMessage(i, msg, &msgLen))) {
                continue;
            }
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                std::fprintf(stderr, "D3D12 DEBUG [%s] sev=%d id=%d: %s\n",
                             context, static_cast<int>(msg->Severity),
                             static_cast<int>(msg->ID),
                             msg->pDescription ? msg->pDescription : "(null)");
                bad = true;
            }
        }
        infoQueue->ClearStoredMessages();
        CHECK(!bad);
    }

    ComPtr<ID3D12Resource> CreateBuffer(
        UINT64 bytes,
        D3D12_HEAP_TYPE heapType,
        bool allowUav = false)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = heapType;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = allowUav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

        const D3D12_RESOURCE_STATES initState =
            (heapType == D3D12_HEAP_TYPE_UPLOAD)
                ? D3D12_RESOURCE_STATE_GENERIC_READ
                : (heapType == D3D12_HEAP_TYPE_READBACK
                       ? D3D12_RESOURCE_STATE_COPY_DEST
                       : D3D12_RESOURCE_STATE_COMMON);

        ComPtr<ID3D12Resource> res;
        CHECK_HR(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, initState, nullptr,
            IID_PPV_ARGS(res.GetAddressOf())));
        return res;
    }

    void ResetDirect()
    {
        CHECK_HR(directAlloc->Reset());
        CHECK_HR(directList->Reset(directAlloc.Get(), nullptr));
    }

    void ExecuteDirectAndWait()
    {
        CHECK_HR(directList->Close());
        ID3D12CommandList* lists[] = {directList.Get()};
        directQueue->ExecuteCommandLists(1u, lists);
        ++directFenceVal;
        CHECK_HR(directQueue->Signal(directFence.Get(), directFenceVal));
        if (directFence->GetCompletedValue() < directFenceVal) {
            CHECK_HR(directFence->SetEventOnCompletion(directFenceVal, directEvent));
            CHECK(WaitForSingleObject(directEvent, 30000u) == WAIT_OBJECT_0);
        }
    }

    void ResetCompute()
    {
        CHECK_HR(computeAlloc->Reset());
        CHECK_HR(computeList->Reset(computeAlloc.Get(), nullptr));
    }

    void ExecuteComputeAndWait()
    {
        CHECK_HR(computeList->Close());
        ID3D12CommandList* lists[] = {computeList.Get()};
        computeQueue->ExecuteCommandLists(1u, lists);
        ++computeFenceVal;
        CHECK_HR(computeQueue->Signal(computeFence.Get(), computeFenceVal));
        if (computeFence->GetCompletedValue() < computeFenceVal) {
            CHECK_HR(computeFence->SetEventOnCompletion(computeFenceVal, computeEvent));
            CHECK(WaitForSingleObject(computeEvent, 30000u) == WAIT_OBJECT_0);
        }
    }

    ComPtr<ID3D12Resource> CreatePopulatedDefaultBuffer(
        const std::vector<uint32_t>& dwords,
        bool allowUav = false)
    {
        const UINT64 bytes = static_cast<UINT64>(dwords.size()) * sizeof(uint32_t);
        ComPtr<ID3D12Resource> upload = CreateBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD);
        void* mapped = nullptr;
        CHECK_HR(upload->Map(0u, nullptr, &mapped));
        std::memcpy(mapped, dwords.data(), static_cast<size_t>(bytes));
        upload->Unmap(0u, nullptr);

        ComPtr<ID3D12Resource> def = CreateBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, allowUav);
        ResetDirect();
        directList->CopyBufferRegion(def.Get(), 0u, upload.Get(), 0u, bytes);
        ExecuteDirectAndWait();
        return def;
    }

    std::vector<uint32_t> ReadbackDwords(ID3D12Resource* defaultBuf, size_t dwordCount)
    {
        const UINT64 bytes = static_cast<UINT64>(dwordCount) * sizeof(uint32_t);
        ComPtr<ID3D12Resource> rb = CreateBuffer(bytes, D3D12_HEAP_TYPE_READBACK);
        ResetDirect();
        directList->CopyBufferRegion(rb.Get(), 0u, defaultBuf, 0u, bytes);
        ExecuteDirectAndWait();

        std::vector<uint32_t> out(dwordCount, 0u);
        void* mapped = nullptr;
        D3D12_RANGE range{0u, static_cast<SIZE_T>(bytes)};
        CHECK_HR(rb->Map(0u, &range, &mapped));
        std::memcpy(out.data(), mapped, static_cast<size_t>(bytes));
        D3D12_RANGE written{0u, 0u};
        rb->Unmap(0u, &written);
        return out;
    }
};

void Transition(
    ID3D12GraphicsCommandList* list,
    ID3D12Resource* res,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    list->ResourceBarrier(1u, &b);
}

// Test A: Valid records across all 4 kinds preserved verbatim, including prefix/suffix bytes
// and non-zero source/destination offsets; source buffer never mutated.
void TestValidRecordsAndPrefixes(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    // Pack 4 sections into one source buffer at different offsets:
    //  [0..16):   DrawInstanced (stride 16, payloadOffset 0)
    //  [16..48):  DrawIndexed with 8B root-const prefix + 4B suffix (stride 32, payloadOffset 8)
    //  [48..64):  Dispatch with 4B prefix (stride 16, payloadOffset 4)
    //  [64..84):  DispatchMesh with 8B prefix (stride 20, payloadOffset 8)
    const uint32_t negBaseVertex = std::bit_cast<uint32_t>(static_cast<int32_t>(-37));
    const std::vector<uint32_t> srcData = {
        // DrawInstanced @ byte 0 (4 dwords): 128 verts x 3 inst = 384 work
        128u, 3u, 12u, 4u,
        // DrawIndexed @ byte 16 (8 dwords): prefix(2) + draw(5) + suffix(1), 500 idx x 2 inst = 1000 work
        0x11223344u, 0x55667788u,
        500u, 2u, 99u, negBaseVertex, 7u,
        0x99AABBCCu,
        // Dispatch @ byte 48 (4 dwords): prefix(1) + dispatch(3), 32*16*2*64 = 65536 work
        0xAABB0011u, 32u, 16u, 2u,
        // DispatchMesh @ byte 64 (5 dwords): prefix(2) + mesh(3), 64*8*2*128 = 131072 work
        0xCAFE0001u, 0xCAFE0002u, 64u, 8u, 2u,
    };
    const UINT64 expectedBudget = 384u + 1000u + 65536u + 131072u;

    auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK_HR(pass.CreateListScratch(256u, scratch));

    h.ResetDirect();
    Transition(h.directList.Get(), srcBuf.Get(),
               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));

    UINT64 dstOff0 = 0u, dstOff1 = 0u, dstOff2 = 0u, dstOff3 = 0u;
    CHECK(scratch.TryReserveRange(16u, dstOff0));
    CHECK(scratch.TryReserveRange(32u, dstOff1));
    CHECK(scratch.TryReserveRange(16u, dstOff2));
    CHECK(scratch.TryReserveRange(20u, dstOff3));
    CHECK(dstOff0 == 0u && dstOff1 == 16u && dstOff2 == 48u && dstOff3 == 64u);

    ScarlettIndirectClampPass::Options opt{};
    opt.kind = IndirectArgumentKind::DrawInstanced;
    opt.strideBytes = 16u;
    opt.payloadOffsetBytes = 0u;
    opt.maxRecords = 1u;
    opt.srcArgsOffsetBytes = 0u;
    opt.dstArgsOffsetBytes = dstOff0;
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));
    CHECK(scratch.ArgumentState() == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

    opt.kind = IndirectArgumentKind::DrawIndexed;
    opt.strideBytes = 32u;
    opt.payloadOffsetBytes = 8u;
    opt.maxRecords = 1u;
    opt.srcArgsOffsetBytes = 16u;
    opt.dstArgsOffsetBytes = dstOff1;
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));

    opt.kind = IndirectArgumentKind::Dispatch;
    opt.strideBytes = 16u;
    opt.payloadOffsetBytes = 4u;
    opt.maxRecords = 1u;
    opt.srcArgsOffsetBytes = 48u;
    opt.dstArgsOffsetBytes = dstOff2;
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));

    opt.kind = IndirectArgumentKind::DispatchMesh;
    opt.strideBytes = 20u;
    opt.payloadOffsetBytes = 8u;
    opt.maxRecords = 1u;
    opt.srcArgsOffsetBytes = 64u;
    opt.dstArgsOffsetBytes = dstOff3;
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));

    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    CHECK(scratch.ArgumentState() == D3D12_RESOURCE_STATE_COMMON);
    CHECK(!scratch.IsBudgetReady());
    Transition(h.directList.Get(), srcBuf.Get(),
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    h.ExecuteDirectAndWait();

    const auto dstOut = h.ReadbackDwords(scratch.Arguments(), srcData.size());
    CHECK(dstOut == srcData);

    const auto budgetOut = h.ReadbackDwords(scratch.Budget(), 1u);
    CHECK(budgetOut[0] == expectedBudget);

    const auto srcAfter = h.ReadbackDwords(srcBuf.Get(), srcData.size());
    CHECK(srcAfter == srcData);

    h.AssertNoDebugMessages("TestValidRecordsAndPrefixes");
    std::printf("[PASS] TestValidRecordsAndPrefixes\n");
}

// Test B: Poison isolation (preserveRemainingAfterPoison=1) vs strict poison stop (=0),
// across DrawIndexed, Dispatch, DispatchMesh, and legitimate empty draws.
void TestPoisonIsolationAndStrictStop(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    // Part 1: DrawIndexed with 8B root-constant prefix (stride 28, payloadOffset 8), 5 records.
    {
        const std::vector<uint32_t> srcData = {
            // Rec 0: valid (120 * 2 = 240)
            0x11111111u, 0x22222222u, 120u, 2u, 5u, 0xFFFFFFFDu, 1u,
            // Rec 1: poison (0xFFFFFFFF indices)
            0xCAFEBABEu, 0xDEADBEEFu, 0xFFFFFFFFu, 1u, 7u, 9u, 2u,
            // Rec 2: valid (300 * 3 = 900)
            0x33333333u, 0x44444444u, 300u, 3u, 10u, 4u, 0u,
            // Rec 3: poison via product overflow (1<<23 * 32 = 1<<28 > 1<<27)
            0x55555555u, 0x66666666u, ScarlettIndirectClampPass::kMaxVerticesOrIndices, 32u, 1u, 2u, 3u,
            // Rec 4: valid (64 * 1 = 64)
            0x77777777u, 0x88888888u, 64u, 1u, 0u, 0u, 0u,
        };
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(256u, scratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        ScarlettIndirectClampPass::Options opt{};
        opt.kind = IndirectArgumentKind::DrawIndexed;
        opt.strideBytes = 28u;
        opt.payloadOffsetBytes = 8u;
        opt.maxRecords = 5u;
        opt.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
        CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        const auto dst = h.ReadbackDwords(scratch.Arguments(), srcData.size());
        std::vector<uint32_t> expected = srcData;
        // Rec 1 payload zeroed, prefix preserved verbatim.
        for (size_t i = 0u; i < 5u; ++i) {
            expected[7u * 1u + 2u + i] = 0u;
        }
        // Rec 3 payload zeroed, prefix preserved verbatim.
        for (size_t i = 0u; i < 5u; ++i) {
            expected[7u * 3u + 2u + i] = 0u;
        }
        CHECK(dst == expected);

        const auto budget = h.ReadbackDwords(scratch.Budget(), 1u);
        CHECK(budget[0] == (240u + 900u + 64u));
    }

    // Part 2: Dispatch poison (axis > 65535 and total groups > 1<<20) with valid survivors.
    {
        const std::vector<uint32_t> srcData = {
            8u, 4u, 1u,        // valid: 32 * 64 = 2048
            100000u, 1u, 1u,   // poison: axis > 65535
            2048u, 1024u, 1u,  // poison: 2M groups > 1<<20
            4u, 2u, 2u,        // valid: 16 * 64 = 1024
        };
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(128u, scratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        ScarlettIndirectClampPass::Options opt{};
        opt.kind = IndirectArgumentKind::Dispatch;
        opt.strideBytes = 12u;
        opt.payloadOffsetBytes = 0u;
        opt.maxRecords = 4u;
        opt.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
        CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        const auto dst = h.ReadbackDwords(scratch.Arguments(), srcData.size());
        const std::vector<uint32_t> expected = {
            8u, 4u, 1u,
            0u, 0u, 0u,
            0u, 0u, 0u,
            4u, 2u, 2u,
        };
        CHECK(dst == expected);
        const auto budget = h.ReadbackDwords(scratch.Budget(), 1u);
        CHECK(budget[0] == 3072u);
    }

    // Part 3: DispatchMesh poison (total groups > (1<<22)-1, and work > 1<<27) with valid survivor.
    {
        const std::vector<uint32_t> srcData = {
            0xABCD0001u, 2048u, 2048u, 1u, // poison: 4,194,304 > (1<<22)-1
            0xABCD0002u, 2048u, 1024u, 1u, // poison: 2,097,152 * 128 = 2^28 > 2^27
            0xABCD0003u, 16u, 8u, 1u,      // valid: 128 * 128 = 16384
        };
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(128u, scratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        ScarlettIndirectClampPass::Options opt{};
        opt.kind = IndirectArgumentKind::DispatchMesh;
        opt.strideBytes = 16u;
        opt.payloadOffsetBytes = 4u;
        opt.maxRecords = 3u;
        opt.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
        CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        const auto dst = h.ReadbackDwords(scratch.Arguments(), srcData.size());
        const std::vector<uint32_t> expected = {
            0xABCD0001u, 0u, 0u, 0u,
            0xABCD0002u, 0u, 0u, 0u,
            0xABCD0003u, 16u, 8u, 1u,
        };
        CHECK(dst == expected);
        const auto budget = h.ReadbackDwords(scratch.Budget(), 1u);
        CHECK(budget[0] == 16384u);
    }

    // Part 4: flags=0 (preserveRemainingAfterPoison=false):
    //   - Legitimate culled draw (100, 0) does NOT trip poison -> subsequent valid draw survives.
    //   - Poison draw (0xFFFFFFFF, 1) DOES trip poison -> record before survives, poison + after zeroed.
    {
        const std::vector<uint32_t> emptyMidData = {
            50u, 1u, 0u, 0u,
            100u, 0u, 3u, 4u, // culled empty draw, NOT poison
            60u, 1u, 0u, 0u,
        };
        auto emptyMidBuf = h.CreatePopulatedDefaultBuffer(emptyMidData);
        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(128u, scratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        ScarlettIndirectClampPass::Options opt{};
        opt.kind = IndirectArgumentKind::DrawInstanced;
        opt.strideBytes = 16u;
        opt.payloadOffsetBytes = 0u;
        opt.maxRecords = 3u;
        opt.flags = 0u;
        CHECK_HR(pass.Record(h.directList.Get(), scratch, emptyMidBuf.Get(), nullptr, opt));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        const auto dst1 = h.ReadbackDwords(scratch.Arguments(), emptyMidData.size());
        const std::vector<uint32_t> exp1 = {
            50u, 1u, 0u, 0u,
            0u, 0u, 0u, 0u,
            60u, 1u, 0u, 0u,
        };
        CHECK(dst1 == exp1);
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == 110u);

        const std::vector<uint32_t> poisonMidData = {
            50u, 1u, 0u, 0u,
            0xFFFFFFFFu, 1u, 0u, 0u, // poison!
            60u, 1u, 0u, 0u,
        };
        auto poisonMidBuf = h.CreatePopulatedDefaultBuffer(poisonMidData);
        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        CHECK_HR(pass.Record(h.directList.Get(), scratch, poisonMidBuf.Get(), nullptr, opt));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        const auto dst2 = h.ReadbackDwords(scratch.Arguments(), poisonMidData.size());
        const std::vector<uint32_t> exp2 = {
            50u, 1u, 0u, 0u,
            0u, 0u, 0u, 0u,
            0u, 0u, 0u, 0u,
        };
        CHECK(dst2 == exp2);
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == ScarlettIndirectClampPass::kPerListWorkBudget);
    }

    h.AssertNoDebugMessages("TestPoisonIsolationAndStrictStop");
    std::printf("[PASS] TestPoisonIsolationAndStrictStop\n");
}

// Test C: Count buffer clamping (maxRecords=8, countBuf=3 -> only first 3 active;
// stale scratch entries >= 3 zeroed; countBuf=0 and countBuf>maxRecords also checked).
void TestCountBufferClamping(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    std::vector<uint32_t> srcData(8u * 4u, 0u);
    for (uint32_t i = 0u; i < 8u; ++i) {
        srcData[i * 4u + 0u] = (i + 1u) * 100u; // VertexCount
        srcData[i * 4u + 1u] = 2u;              // InstanceCount
        srcData[i * 4u + 2u] = i * 10u;         // StartVertex
        srcData[i * 4u + 3u] = i;               // StartInstance
    }
    auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);

    // Pre-fill scratch with all 8 valid records to ensure records >= effectiveCount overwrite stale data.
    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK_HR(pass.CreateListScratch(256u, scratch));

    ScarlettIndirectClampPass::Options opt{};
    opt.kind = IndirectArgumentKind::DrawInstanced;
    opt.strideBytes = 16u;
    opt.payloadOffsetBytes = 0u;
    opt.maxRecords = 8u;
    opt.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));
    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();
    CHECK(h.ReadbackDwords(scratch.Arguments(), srcData.size()) == srcData);

    // Now clamp with countBuf[3] = 3 at countOffsetBytes = 12.
    const std::vector<uint32_t> countData = {99u, 88u, 77u, 3u, 0u, 999u};
    auto countBuf = h.CreatePopulatedDefaultBuffer(countData);

    opt.flags = ScarlettIndirectClampPass::kFlagHasCountBuffer |
                ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
    opt.countOffsetBytes = 12u;

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), countBuf.Get(), opt));
    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();

    const auto dst3 = h.ReadbackDwords(scratch.Arguments(), srcData.size());
    std::vector<uint32_t> expected3(8u * 4u, 0u);
    std::memcpy(expected3.data(), srcData.data(), 3u * 4u * sizeof(uint32_t));
    CHECK(dst3 == expected3);
    // Only first 3 records charged: (100+200+300) * 2 = 1200.
    CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == 1200u);
    // Count buffer never mutated.
    CHECK(h.ReadbackDwords(countBuf.Get(), countData.size()) == countData);

    // countBuf = 0 at offset 16 -> all 8 zeroed, budget = 0.
    opt.countOffsetBytes = 16u;
    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), countBuf.Get(), opt));
    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();
    CHECK(h.ReadbackDwords(scratch.Arguments(), srcData.size()) == std::vector<uint32_t>(32u, 0u));
    CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == 0u);

    // countBuf = 999 (> maxRecords=8) at offset 20 -> clamped to 8 active records.
    opt.countOffsetBytes = 20u;
    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), countBuf.Get(), opt));
    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();
    CHECK(h.ReadbackDwords(scratch.Arguments(), srcData.size()) == srcData);
    CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == 7200u);

    h.AssertNoDebugMessages("TestCountBufferClamping");
    std::printf("[PASS] TestCountBufferClamping\n");
}

// Test D: List work budget exhaustion and uint32 wraparound torture test.
void TestBudgetExhaustionAndNoWraparound(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    // Subtest D1: Exact budget hit in Dispatch 1 (64 * 2^21 = 2^27), followed by
    // Dispatch 2 on same list -> all records in Dispatch 2 dropped, budget stays 2^27.
    {
        std::vector<uint32_t> batch1(64u * 4u, 0u);
        for (uint32_t i = 0u; i < 64u; ++i) {
            batch1[i * 4u + 0u] = 1u << 21;
            batch1[i * 4u + 1u] = 1u;
            batch1[i * 4u + 2u] = i;
        }
        const std::vector<uint32_t> batch2 = {
            3u, 1u, 0u, 0u,
            6u, 1u, 0u, 0u,
            9u, 1u, 0u, 0u,
            12u, 1u, 0u, 0u,
        };
        auto src1 = h.CreatePopulatedDefaultBuffer(batch1);
        auto src2 = h.CreatePopulatedDefaultBuffer(batch2);

        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(2048u, scratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));

        ScarlettIndirectClampPass::Options opt{};
        opt.kind = IndirectArgumentKind::DrawInstanced;
        opt.strideBytes = 16u;
        opt.maxRecords = 64u;
        opt.dstArgsOffsetBytes = 0u;
        CHECK_HR(pass.Record(h.directList.Get(), scratch, src1.Get(), nullptr, opt));

        opt.maxRecords = 4u;
        opt.dstArgsOffsetBytes = 64u * 16u;
        CHECK_HR(pass.Record(h.directList.Get(), scratch, src2.Get(), nullptr, opt));

        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        const auto dstAll = h.ReadbackDwords(scratch.Arguments(), (64u + 4u) * 4u);
        std::vector<uint32_t> got1(dstAll.begin(), dstAll.begin() + 64u * 4u);
        std::vector<uint32_t> got2(dstAll.begin() + 64u * 4u, dstAll.end());
        CHECK(got1 == batch1);
        CHECK(got2 == std::vector<uint32_t>(16u, 0u));
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == ScarlettIndirectClampPass::kPerListWorkBudget);
    }

    // Subtest D2: Partial-group saturation (10 records * 2^24 -> exact first 8 survive, 8..9 zeroed).
    {
        std::vector<uint32_t> srcData(10u * 4u, 0u);
        for (uint32_t i = 0u; i < 10u; ++i) {
            srcData[i * 4u + 0u] = 1u << 23;
            srcData[i * 4u + 1u] = 2u; // 1<<24 work each
            srcData[i * 4u + 2u] = i + 1u;
        }
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(256u, scratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        ScarlettIndirectClampPass::Options opt{};
        opt.kind = IndirectArgumentKind::DrawInstanced;
        opt.strideBytes = 16u;
        opt.maxRecords = 10u;
        CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        const auto dst = h.ReadbackDwords(scratch.Arguments(), srcData.size());
        std::vector<uint32_t> expected(10u * 4u, 0u);
        std::memcpy(expected.data(), srcData.data(), 8u * 4u * sizeof(uint32_t));
        CHECK(dst == expected);
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == ScarlettIndirectClampPass::kPerListWorkBudget);
    }

    // Subtest D3: 40-group uint32 wraparound torture test!
    // 2560 records (40 groups of 64), EVERY record has work = 1<<27 (kPerListWorkBudget).
    // Naive InterlockedAdd across 40 groups would add 40 * 2^27 = 5 * 2^30 > 2^32 (wrapping uint32!).
    // With saturating reservation, EXACTLY 1 record survives and budget == 1<<27.
    {
        constexpr uint32_t kNumGroups = 40u;
        constexpr uint32_t kRecords = kNumGroups * 64u;
        std::vector<uint32_t> srcData(kRecords * 4u, 0u);
        for (uint32_t i = 0u; i < kRecords; ++i) {
            srcData[i * 4u + 0u] = 1u << 23; // maxVerts
            srcData[i * 4u + 1u] = 16u;      // 1<<23 * 16 = 1<<27 = full list budget
            srcData[i * 4u + 2u] = i + 1u;
            srcData[i * 4u + 3u] = 7u;
        }
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(kRecords * 16u, scratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        ScarlettIndirectClampPass::Options opt{};
        opt.kind = IndirectArgumentKind::DrawInstanced;
        opt.strideBytes = 16u;
        opt.maxRecords = kRecords;
        CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        const auto dst = h.ReadbackDwords(scratch.Arguments(), srcData.size());
        uint32_t survivingRecords = 0u;
        uint64_t survivingWork = 0u;
        for (uint32_t i = 0u; i < kRecords; ++i) {
            const uint32_t v = dst[i * 4u + 0u];
            const uint32_t inst = dst[i * 4u + 1u];
            const uint32_t sv = dst[i * 4u + 2u];
            const uint32_t si = dst[i * 4u + 3u];
            if (v != 0u || inst != 0u || sv != 0u || si != 0u) {
                CHECK(v == (1u << 23));
                CHECK(inst == 16u);
                CHECK(sv == i + 1u);
                CHECK(si == 7u);
                ++survivingRecords;
                survivingWork += static_cast<uint64_t>(v) * inst;
            }
        }
        CHECK(survivingRecords == 1u);
        CHECK(survivingWork == ScarlettIndirectClampPass::kPerListWorkBudget);
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == ScarlettIndirectClampPass::kPerListWorkBudget);
    }

    h.AssertNoDebugMessages("TestBudgetExhaustionAndNoWraparound");
    std::printf("[PASS] TestBudgetExhaustionAndNoWraparound\n");
}

// Test E: End-to-end real D3D12 ExecuteIndirect on WARP (DIRECT + COMPUTE queues),
// including RootConstant+Dispatch signature and pooled ListScratch reuse.
void TestRealExecuteIndirectAndPooling(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    constexpr char kCounterHlsl[] = R"hlsl(
cbuffer AddConst : register(b0)
{
    uint g_addValue;
};
RWByteAddressBuffer g_counter : register(u0);
[numthreads(1, 1, 1)]
void Main()
{
    g_counter.InterlockedAdd(0u, g_addValue);
}
)hlsl";

    ComPtr<ID3DBlob> csBlob;
    ComPtr<ID3DBlob> csErr;
    CHECK_HR(h.compileFn(
        kCounterHlsl, sizeof(kCounterHlsl) - 1u, "counter.hlsl", nullptr, nullptr,
        "Main", "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
        0u, csBlob.GetAddressOf(), csErr.GetAddressOf()));

    D3D12_ROOT_PARAMETER rp[2]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.ShaderRegister = 0u;
    rp[0].Constants.Num32BitValues = 1u;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[1].Descriptor.ShaderRegister = 0u;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 2u;
    rsDesc.pParameters = rp;
    ComPtr<ID3DBlob> rsBlob;
    CHECK_HR(h.serializeRsFn(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, rsBlob.GetAddressOf(), nullptr));

    ComPtr<ID3D12RootSignature> counterRs;
    CHECK_HR(h.device->CreateRootSignature(
        0u, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
        IID_PPV_ARGS(counterRs.GetAddressOf())));

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = counterRs.Get();
    psoDesc.CS = {csBlob->GetBufferPointer(), csBlob->GetBufferSize()};
    ComPtr<ID3D12PipelineState> counterPso;
    CHECK_HR(h.device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(counterPso.GetAddressOf())));

    // Command signature: [1x 32-bit RootConstant @ param 0, Dispatch] -> stride 16, payload offset 4.
    D3D12_INDIRECT_ARGUMENT_DESC argDescs[2]{};
    argDescs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    argDescs[0].Constant.RootParameterIndex = 0u;
    argDescs[0].Constant.DestOffsetIn32BitValues = 0u;
    argDescs[0].Constant.Num32BitValuesToSet = 1u;
    argDescs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;

    D3D12_COMMAND_SIGNATURE_DESC sigDesc{};
    sigDesc.ByteStride = 16u;
    sigDesc.NumArgumentDescs = 2u;
    sigDesc.pArgumentDescs = argDescs;

    ComPtr<ID3D12CommandSignature> cmdSig;
    CHECK_HR(h.device->CreateCommandSignature(
        &sigDesc, counterRs.Get(), IID_PPV_ARGS(cmdSig.GetAddressOf())));

    // 3 records:
    //  Rec 0: add=10, groups=(2, 1, 1) -> +20
    //  Rec 1: add=999, groups=(100000, 1, 1) (POISON!) -> clamped to (0,0,0), +0
    //  Rec 2: add=7, groups=(3, 1, 1) -> +21
    // Expected counter total = 41.
    const std::vector<uint32_t> srcData = {
        10u, 2u, 1u, 1u,
        999u, 100000u, 1u, 1u,
        7u, 3u, 1u, 1u,
    };
    auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);

    // Run 1: DIRECT queue with AcquireListScratch.
    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK_HR(pass.AcquireListScratch(128u, scratch));
    ID3D12Resource* const pooledArgsPtr = scratch.Arguments();
    CHECK(pooledArgsPtr != nullptr);

    auto counterBuf = h.CreatePopulatedDefaultBuffer({0u}, true);

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    ScarlettIndirectClampPass::Options opt{};
    opt.kind = IndirectArgumentKind::Dispatch;
    opt.strideBytes = 16u;
    opt.payloadOffsetBytes = 4u;
    opt.maxRecords = 3u;
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));

    Transition(h.directList.Get(), counterBuf.Get(),
               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    h.directList->SetPipelineState(counterPso.Get());
    h.directList->SetComputeRootSignature(counterRs.Get());
    h.directList->SetComputeRootUnorderedAccessView(1u, counterBuf->GetGPUVirtualAddress());
    h.directList->ExecuteIndirect(cmdSig.Get(), 3u, scratch.Arguments(), 0u, nullptr, 0u);
    Transition(h.directList.Get(), counterBuf.Get(),
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();

    CHECK(h.ReadbackDwords(counterBuf.Get(), 1u)[0] == 41u);

    // Recycle and re-acquire from pool: must reuse the exact same DEFAULT resource!
    pass.RecycleListScratch(std::move(scratch));
    ScarlettIndirectClampPass::ListScratch reused;
    CHECK_HR(pass.AcquireListScratch(64u, reused));
    CHECK(reused.Arguments() == pooledArgsPtr);

    // Run 2: COMPUTE queue with the argument and count in the same scratch buffer.
    auto counterBuf2 = h.CreatePopulatedDefaultBuffer({0u}, true);
    auto titleCount = h.CreatePopulatedDefaultBuffer({3u});
    opt.flags |= ScarlettIndirectClampPass::kFlagHasCountBuffer;
    opt.writeCountToScratch = true;

    h.ResetCompute();
    CHECK_HR(pass.ResetListBudget(h.computeList.Get(), reused));
    CHECK_HR(pass.Record(h.computeList.Get(), reused, srcBuf.Get(), titleCount.Get(), opt));

    Transition(h.computeList.Get(), counterBuf2.Get(),
               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    h.computeList->SetPipelineState(counterPso.Get());
    h.computeList->SetComputeRootSignature(counterRs.Get());
    h.computeList->SetComputeRootUnorderedAccessView(1u, counterBuf2->GetGPUVirtualAddress());
    const UINT64 countOffset = static_cast<UINT64>(opt.maxRecords) * opt.strideBytes;
    h.computeList->ExecuteIndirect(cmdSig.Get(), 3u, reused.Arguments(), 0u, reused.Arguments(), countOffset);
    Transition(h.computeList.Get(), counterBuf2.Get(),
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    pass.FinalizeListToCommon(h.computeList.Get(), reused);
    h.ExecuteComputeAndWait();

    CHECK(h.ReadbackDwords(reused.Arguments(), countOffset / sizeof(UINT) + 1u).back() == 3u);
    CHECK(h.ReadbackDwords(counterBuf2.Get(), 1u)[0] == 41u);
    pass.RecycleListScratch(std::move(reused));

    // Run 3: Real graphics ExecuteIndirect with [RootConstant, DrawIndexed] signature
    // (stride 24, payloadOffset 4) on DIRECT queue!
    {
        constexpr char kVsHlsl[] = R"hlsl(
cbuffer DrawTag : register(b0)
{
    uint g_tag;
};
RWByteAddressBuffer g_vertCounter : register(u0);
float4 Main(uint vid : SV_VertexID) : SV_Position
{
    g_vertCounter.InterlockedAdd(0u, g_tag);
    float2 pos = float2((vid == 1u) ? 1.0f : -1.0f, (vid == 2u) ? 1.0f : -1.0f);
    return float4(pos, 0.0f, 1.0f);
}
)hlsl";
        constexpr char kPsHlsl[] = R"hlsl(
float4 Main() : SV_Target0
{
    return float4(0.0f, 1.0f, 0.0f, 1.0f);
}
)hlsl";

        ComPtr<ID3DBlob> vsBlob;
        ComPtr<ID3DBlob> psBlob;
        ComPtr<ID3DBlob> errBlob;
        CHECK_HR(h.compileFn(
            kVsHlsl, sizeof(kVsHlsl) - 1u, "draw_vs.hlsl", nullptr, nullptr,
            "Main", "vs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
            0u, vsBlob.GetAddressOf(), errBlob.GetAddressOf()));
        CHECK_HR(h.compileFn(
            kPsHlsl, sizeof(kPsHlsl) - 1u, "draw_ps.hlsl", nullptr, nullptr,
            "Main", "ps_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
            0u, psBlob.GetAddressOf(), errBlob.GetAddressOf()));

        D3D12_GRAPHICS_PIPELINE_STATE_DESC gpsoDesc{};
        gpsoDesc.pRootSignature = counterRs.Get();
        gpsoDesc.VS = {vsBlob->GetBufferPointer(), vsBlob->GetBufferSize()};
        gpsoDesc.PS = {psBlob->GetBufferPointer(), psBlob->GetBufferSize()};
        gpsoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gpsoDesc.SampleMask = UINT_MAX;
        gpsoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gpsoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gpsoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gpsoDesc.NumRenderTargets = 1u;
        gpsoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gpsoDesc.SampleDesc.Count = 1u;

        ComPtr<ID3D12PipelineState> drawPso;
        CHECK_HR(h.device->CreateGraphicsPipelineState(&gpsoDesc, IID_PPV_ARGS(drawPso.GetAddressOf())));

        D3D12_INDIRECT_ARGUMENT_DESC drawArgs[2]{};
        drawArgs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        drawArgs[0].Constant.RootParameterIndex = 0u;
        drawArgs[0].Constant.DestOffsetIn32BitValues = 0u;
        drawArgs[0].Constant.Num32BitValuesToSet = 1u;
        drawArgs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;

        D3D12_COMMAND_SIGNATURE_DESC drawSigDesc{};
        drawSigDesc.ByteStride = 24u;
        drawSigDesc.NumArgumentDescs = 2u;
        drawSigDesc.pArgumentDescs = drawArgs;
        ComPtr<ID3D12CommandSignature> drawSig;
        CHECK_HR(h.device->CreateCommandSignature(
            &drawSigDesc, counterRs.Get(), IID_PPV_ARGS(drawSig.GetAddressOf())));

        // 3x uint16 indices = {0, 1, 2} packed into 2 uint32s.
        auto idxBuf = h.CreatePopulatedDefaultBuffer({0x00010000u, 0x00000002u});
        auto vertCounter = h.CreatePopulatedDefaultBuffer({0u}, true);

        // 3 DrawIndexed records (stride 24, payloadOffset 4):
        //  Rec 0: tag=5,  3 indices x 1 inst -> 3 * 5 = 15
        //  Rec 1: tag=99, 0xFFFFFFFF indices x 1 inst (POISON!) -> clamped to 0, +0
        //  Rec 2: tag=2,  3 indices x 2 inst -> 6 * 2 = 12
        // Expected counter total = 27.
        const std::vector<uint32_t> drawSrcData = {
            5u,  3u, 1u, 0u, 0u, 0u,
            99u, 0xFFFFFFFFu, 1u, 0u, 0u, 0u,
            2u,  3u, 2u, 0u, 0u, 0u,
        };
        auto drawSrcBuf = h.CreatePopulatedDefaultBuffer(drawSrcData);

        // Create a tiny 8x8 R8G8B8A8_UNORM render target + RTV heap.
        D3D12_HEAP_PROPERTIES rtHeap{};
        rtHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        rtHeap.CreationNodeMask = 1u;
        rtHeap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rtDesc{};
        rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtDesc.Width = 8u;
        rtDesc.Height = 8u;
        rtDesc.DepthOrArraySize = 1u;
        rtDesc.MipLevels = 1u;
        rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtDesc.SampleDesc.Count = 1u;
        rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> rtTex;
        CHECK_HR(h.device->CreateCommittedResource(
            &rtHeap, D3D12_HEAP_FLAG_NONE, &rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr, IID_PPV_ARGS(rtTex.GetAddressOf())));

        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1u;
        ComPtr<ID3D12DescriptorHeap> rtvHeap;
        CHECK_HR(h.device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(rtvHeap.GetAddressOf())));
        const D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.device->CreateRenderTargetView(rtTex.Get(), nullptr, rtvHandle);

        ScarlettIndirectClampPass::ListScratch drawScratch;
        CHECK_HR(pass.AcquireListScratch(128u, drawScratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), drawScratch));
        ScarlettIndirectClampPass::Options drawOpt{};
        drawOpt.kind = IndirectArgumentKind::DrawIndexed;
        drawOpt.strideBytes = 24u;
        drawOpt.payloadOffsetBytes = 4u;
        drawOpt.maxRecords = 3u;
        CHECK_HR(pass.Record(h.directList.Get(), drawScratch, drawSrcBuf.Get(), nullptr, drawOpt));

        Transition(h.directList.Get(), vertCounter.Get(),
                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(h.directList.Get(), idxBuf.Get(),
                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_INDEX_BUFFER);

        D3D12_VIEWPORT vp{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        D3D12_RECT sc{0, 0, 8, 8};
        D3D12_INDEX_BUFFER_VIEW ibv{};
        ibv.BufferLocation = idxBuf->GetGPUVirtualAddress();
        ibv.SizeInBytes = 6u;
        ibv.Format = DXGI_FORMAT_R16_UINT;

        h.directList->SetPipelineState(drawPso.Get());
        h.directList->SetGraphicsRootSignature(counterRs.Get());
        h.directList->SetGraphicsRootUnorderedAccessView(1u, vertCounter->GetGPUVirtualAddress());
        h.directList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        h.directList->IASetIndexBuffer(&ibv);
        h.directList->RSSetViewports(1u, &vp);
        h.directList->RSSetScissorRects(1u, &sc);
        h.directList->OMSetRenderTargets(1u, &rtvHandle, FALSE, nullptr);
        h.directList->ExecuteIndirect(drawSig.Get(), 3u, drawScratch.Arguments(), 0u, nullptr, 0u);

        Transition(h.directList.Get(), vertCounter.Get(),
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        Transition(h.directList.Get(), idxBuf.Get(),
                   D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_RESOURCE_STATE_COMMON);
        pass.FinalizeListToCommon(h.directList.Get(), drawScratch);
        h.ExecuteDirectAndWait();

        CHECK(h.ReadbackDwords(vertCounter.Get(), 1u)[0] == 27u);
        pass.RecycleListScratch(std::move(drawScratch));
    }

    h.AssertNoDebugMessages("TestRealExecuteIndirectAndPooling");
    std::printf("[PASS] TestRealExecuteIndirectAndPooling\n");
}

// Test G: Multi-group (>64 records across 3 thread groups) with scattered poison & offsets.
void TestMultiGroupScatterAndOffsets(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    constexpr uint32_t kRecords = 130u; // spans 3 groups: [0..63], [64..127], [128..129]
    constexpr uint32_t kSrcPrefixDwords = 5u; // 20B non-256B-aligned src offset
    constexpr uint32_t kDstPrefixDwords = 7u; // 28B non-256B-aligned dst offset
    constexpr uint32_t kStrideDwords = 6u;    // 4B prefix + 20B DrawIndexed = 24B

    std::vector<uint32_t> srcData(kSrcPrefixDwords + kRecords * kStrideDwords, 0xA5A5A5A5u);
    std::vector<uint32_t> expectedOut(kRecords * kStrideDwords, 0u);
    uint32_t expectedBudget = 0u;

    for (uint32_t i = 0u; i < kRecords; ++i) {
        const size_t sOff = kSrcPrefixDwords + i * kStrideDwords;
        const size_t eOff = i * kStrideDwords;
        const uint32_t tag = 0x50000000u + i;
        const bool isPoison = (i == 0u || i == 63u || i == 64u || i == 127u || i == 129u);
        srcData[sOff + 0u] = tag;
        if (isPoison) {
            srcData[sOff + 1u] = ScarlettIndirectClampPass::kMaxVerticesOrIndices + 1u;
            srcData[sOff + 2u] = 1u;
            srcData[sOff + 3u] = 11u;
            srcData[sOff + 4u] = 22u;
            srcData[sOff + 5u] = 33u;
            expectedOut[eOff + 0u] = tag; // prefix preserved verbatim
            // payload dwords [1..5] remain 0
        } else {
            const uint32_t idxCount = 10u + i;
            const uint32_t instCount = (i % 3u) + 1u;
            srcData[sOff + 1u] = idxCount;
            srcData[sOff + 2u] = instCount;
            srcData[sOff + 3u] = i * 3u;
            srcData[sOff + 4u] = std::bit_cast<uint32_t>(static_cast<int32_t>(-static_cast<int32_t>(i)));
            srcData[sOff + 5u] = i & 7u;
            for (uint32_t d = 0u; d < kStrideDwords; ++d) {
                expectedOut[eOff + d] = srcData[sOff + d];
            }
            expectedBudget += idxCount * instCount;
        }
    }

    auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK_HR(pass.CreateListScratch((kDstPrefixDwords + kRecords * kStrideDwords) * 4u, scratch));

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    ScarlettIndirectClampPass::Options opt{};
    opt.kind = IndirectArgumentKind::DrawIndexed;
    opt.strideBytes = kStrideDwords * 4u;
    opt.payloadOffsetBytes = 4u;
    opt.maxRecords = kRecords;
    opt.srcArgsOffsetBytes = kSrcPrefixDwords * 4u;
    opt.dstArgsOffsetBytes = kDstPrefixDwords * 4u;
    opt.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
    CHECK_HR(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt));
    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();

    const auto dstAll = h.ReadbackDwords(
        scratch.Arguments(), kDstPrefixDwords + kRecords * kStrideDwords);
    for (uint32_t p = 0u; p < kDstPrefixDwords; ++p) {
        CHECK(dstAll[p] == 0u);
    }
    std::vector<uint32_t> dstSlice(dstAll.begin() + kDstPrefixDwords, dstAll.end());
    CHECK(dstSlice == expectedOut);
    CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == expectedBudget);

    h.AssertNoDebugMessages("TestMultiGroupScatterAndOffsets");
    std::printf("[PASS] TestMultiGroupScatterAndOffsets\n");
}

// Test F: Validation & error-handling contract.
void TestValidationErrors(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK(pass.CreateListScratch(0u, scratch) == E_INVALIDARG);
    CHECK(pass.CreateListScratch(14u, scratch) == E_INVALIDARG); // not 4B aligned
    CHECK_HR(pass.CreateListScratch(64u, scratch));
    CHECK(pass.CreateListScratch(64u, scratch) == E_INVALIDARG); // already initialized

    auto srcBuf = h.CreatePopulatedDefaultBuffer(std::vector<uint32_t>(16u, 0u));

    h.ResetDirect();
    ScarlettIndirectClampPass::Options opt{};
    opt.kind = IndirectArgumentKind::DrawInstanced;
    opt.strideBytes = 16u;
    opt.maxRecords = 1u;

    // Record before ResetListBudget fails.
    CHECK(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, opt) == E_INVALIDARG);

    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    // Double ResetListBudget before Finalize fails.
    CHECK(pass.ResetListBudget(h.directList.Get(), scratch) == E_INVALIDARG);

    // Invalid kind.
    {
        auto bad = opt;
        bad.kind = static_cast<IndirectArgumentKind>(99u);
        CHECK(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, bad) == E_INVALIDARG);
    }
    // Unknown flag bit.
    {
        auto bad = opt;
        bad.flags = 4u;
        CHECK(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, bad) == E_INVALIDARG);
    }
    // Missing count buffer when kFlagHasCountBuffer set.
    {
        auto bad = opt;
        bad.flags = ScarlettIndirectClampPass::kFlagHasCountBuffer;
        CHECK(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, bad) == E_INVALIDARG);
    }
    // Payload exceeds stride.
    {
        auto bad = opt;
        bad.kind = IndirectArgumentKind::DrawIndexed; // 20B payload
        bad.strideBytes = 20u;
        bad.payloadOffsetBytes = 4u; // 4+20 > 20
        CHECK(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, bad) == E_INVALIDARG);
    }
    // Unaligned stride/offset.
    {
        auto bad = opt;
        bad.strideBytes = 18u;
        CHECK(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, bad) == E_INVALIDARG);
    }
    // Aliasing source == scratch.Arguments().
    CHECK(pass.Record(h.directList.Get(), scratch, scratch.Arguments(), nullptr, opt) == E_INVALIDARG);
    // Undersized scratch (64B scratch, requesting 5 * 16B = 80B).
    {
        auto bad = opt;
        bad.maxRecords = 5u;
        CHECK(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, bad) == E_INVALIDARG);
    }
    // maxRecords == 0 returns S_FALSE cleanly.
    {
        auto zeroOpt = opt;
        zeroOpt.maxRecords = 0u;
        CHECK(pass.Record(h.directList.Get(), scratch, srcBuf.Get(), nullptr, zeroOpt) == S_FALSE);
    }

    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();
    h.AssertNoDebugMessages("TestValidationErrors");
    std::printf("[PASS] TestValidationErrors\n");
}

} // namespace

int main()
{
    TestHarness harness;
    harness.Init();

    ScarlettIndirectClampPass pass(harness.device.Get());
    CHECK_HR(pass.PrewarmPipeline());
    harness.AssertNoDebugMessages("PrewarmPipeline");

    TestValidRecordsAndPrefixes(harness, pass);
    TestPoisonIsolationAndStrictStop(harness, pass);
    TestCountBufferClamping(harness, pass);
    TestBudgetExhaustionAndNoWraparound(harness, pass);
    TestRealExecuteIndirectAndPooling(harness, pass);
    TestMultiGroupScatterAndOffsets(harness, pass);
    TestValidationErrors(harness, pass);

    std::printf("ALL translated_indirect_clamp_test TESTS PASSED!\n");
    return 0;
}
