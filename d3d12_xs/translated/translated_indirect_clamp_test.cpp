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

void PreFillScratchPattern(
    TestHarness& h,
    ScarlettIndirectClampPass::ListScratch& scratch,
    UINT byteCount,
    uint32_t pattern)
{
    const size_t dwords = static_cast<size_t>(byteCount / sizeof(uint32_t));
    std::vector<uint32_t> fill(dwords, pattern);
    auto upload = h.CreateBuffer(byteCount, D3D12_HEAP_TYPE_UPLOAD);
    void* mapped = nullptr;
    CHECK_HR(upload->Map(0u, nullptr, &mapped));
    std::memcpy(mapped, fill.data(), byteCount);
    upload->Unmap(0u, nullptr);

    h.ResetDirect();
    h.directList->CopyBufferRegion(scratch.Arguments(), 0u, upload.Get(), 0u, byteCount);
    h.ExecuteDirectAndWait();
}

// Test G: Bit-for-bit parity between sequential Record() and single-dispatch RecordBatch()
// across all 4 argument kinds, prefixes/suffixes, count buffers, writeCountToScratch,
// aheadWindow, clampWideDispatchAxis, XboxMeshX, maxDispatchMeshGroups, and UAV barriers.
void TestBatchParityAllKindsAndOptions(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    const uint32_t negBaseVertex = std::bit_cast<uint32_t>(static_cast<int32_t>(-19));

    // Source 0 (UAV-capable): DrawInstanced + DrawIndexed (with aheadWindow)
    const std::vector<uint32_t> src0Data = {
        // [0..32): 2x DrawInstanced (stride 16, payload 0)
        120u, 3u, 5u, 1u,          // valid: 360
        0xFFFFFFFFu, 2u, 7u, 9u,   // poison
        // [32..96): 2x DrawIndexed with 8B prefix + 4B suffix (stride 32, payload 8)
        0x11110001u, 0x22220002u, 400u, 2u, 11u, negBaseVertex, 3u, 0x33330003u, // valid: 800
        0x44440004u, 0x55550005u, (1u << 23), 1u, 0u, 0u, 0u, 0x66660006u,       // aheadWindow poison (>= 1<<23)
    };
    // Source 1: Dispatch (wide axis clamp + strict poison) + count value embedded at offset 48
    const std::vector<uint32_t> src1Data = {
        // [0..48): 3x Dispatch with 4B prefix (stride 16, payload 4)
        0xAA000001u, 70000u, 2u, 1u,       // wide X -> clamped to (65535, 2, 1), work = 131070*64
        0xAA000002u, (1u << 24), 1u, 1u,   // poison axis >= 1<<24
        0xAA000003u, 16u, 4u, 2u,          // valid: 128*64 = 8192
        // [48..52): count value = 2 (shared source+count slot test)
        2u,
    };
    // Source 2: DispatchMesh (with maxDispatchMeshGroups cap) + XboxMeshX (stride 20, payload 4)
    const std::vector<uint32_t> src2Data = {
        // [0..48): 3x DispatchMesh (stride 16, payload 4)
        0xBB000001u, 65535u, 65535u, 65535u, // sentinel poison when cap != 0
        0xBB000002u, 64u, 4096u, 1u,         // x*y > cap(1024) -> clamped to (64, 1, 1), work = 64*128
        0xBB000003u, 8u, 4u, 2u,             // valid: 64*128 = 8192
        // [48..88): 2x XboxMeshX (stride 20, payload 4; 4th payload dword preserved!)
        0xCC000001u, 32u, 0x99999999u, 0x88888888u, 0x77777777u, // valid -> (32, 1, 1) + preserved 0x77777777
        0xCC000002u, 5000u, 0x11111111u, 0x22222222u, 0x33333333u, // > cap(1024) -> (0,0,0) + preserved 0x33333333
    };
    // Count buffer 3 (UAV-capable): counts for DrawIndexed (count=2), DispatchMesh (count=2), XboxMeshX (count=0)
    const std::vector<uint32_t> count3Data = {2u, 2u, 0u, 99u};

    auto src0 = h.CreatePopulatedDefaultBuffer(src0Data, true);
    auto src1 = h.CreatePopulatedDefaultBuffer(src1Data, false);
    auto src2 = h.CreatePopulatedDefaultBuffer(src2Data, false);
    auto count3 = h.CreatePopulatedDefaultBuffer(count3Data, true);

    std::vector<ScarlettIndirectClampPass::BatchJob> jobs;
    UINT64 dstCur = 0ull;

    // Job 0: DrawInstanced (2 records, syncSourceUavBeforeRead)
    {
        ScarlettIndirectClampPass::BatchJob j{};
        j.source = src0.Get();
        j.options.kind = IndirectArgumentKind::DrawInstanced;
        j.options.strideBytes = 16u;
        j.options.payloadOffsetBytes = 0u;
        j.options.maxRecords = 2u;
        j.options.srcArgsOffsetBytes = 0ull;
        j.options.dstArgsOffsetBytes = dstCur;
        j.options.syncSourceUavBeforeRead = true;
        jobs.push_back(j);
        dstCur += 32ull;
    }
    // Job 1: DrawIndexed (2 records, aheadWindow, count3[0]=2, writeCountToScratch)
    {
        ScarlettIndirectClampPass::BatchJob j{};
        j.source = src0.Get();
        j.count = count3.Get();
        j.options.kind = IndirectArgumentKind::DrawIndexed;
        j.options.strideBytes = 32u;
        j.options.payloadOffsetBytes = 8u;
        j.options.maxRecords = 2u;
        j.options.srcArgsOffsetBytes = 32ull;
        j.options.dstArgsOffsetBytes = dstCur;
        j.options.flags = ScarlettIndirectClampPass::kFlagHasCountBuffer |
                          ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
        j.options.countOffsetBytes = 0ull;
        j.options.writeCountToScratch = true;
        j.options.aheadWindow = true;
        j.options.syncSourceUavBeforeRead = true;
        jobs.push_back(j);
        dstCur += 68ull;
    }
    // Job 2: Dispatch (3 records, wide axis clamp, count from src1@48 = 2 -> rec 2 zeroed!)
    {
        ScarlettIndirectClampPass::BatchJob j{};
        j.source = src1.Get();
        j.count = src1.Get();
        j.options.kind = IndirectArgumentKind::Dispatch;
        j.options.strideBytes = 16u;
        j.options.payloadOffsetBytes = 4u;
        j.options.maxRecords = 3u;
        j.options.srcArgsOffsetBytes = 0ull;
        j.options.dstArgsOffsetBytes = dstCur;
        j.options.flags = ScarlettIndirectClampPass::kFlagHasCountBuffer |
                          ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
        j.options.countOffsetBytes = 48ull;
        j.options.writeCountToScratch = true;
        j.options.clampWideDispatchAxis = true;
        jobs.push_back(j);
        dstCur += 52ull;
    }
    // Job 3: DispatchMesh (3 records, cap=1024, count3@4=2 -> rec 2 zeroed)
    {
        ScarlettIndirectClampPass::BatchJob j{};
        j.source = src2.Get();
        j.count = count3.Get();
        j.options.kind = IndirectArgumentKind::DispatchMesh;
        j.options.strideBytes = 16u;
        j.options.payloadOffsetBytes = 4u;
        j.options.maxRecords = 3u;
        j.options.srcArgsOffsetBytes = 0ull;
        j.options.dstArgsOffsetBytes = dstCur;
        j.options.flags = ScarlettIndirectClampPass::kFlagHasCountBuffer |
                          ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
        j.options.countOffsetBytes = 4ull;
        j.options.writeCountToScratch = true;
        j.options.maxDispatchMeshGroups = 1024u;
        jobs.push_back(j);
        dstCur += 52ull;
    }
    // Job 4: XboxMeshX (2 records, cap=1024, no count)
    {
        ScarlettIndirectClampPass::BatchJob j{};
        j.source = src2.Get();
        j.options.kind = IndirectArgumentKind::DispatchMesh;
        j.options.strideBytes = 20u;
        j.options.payloadOffsetBytes = 4u;
        j.options.maxRecords = 2u;
        j.options.srcArgsOffsetBytes = 48ull;
        j.options.dstArgsOffsetBytes = dstCur;
        j.options.flags = ScarlettIndirectClampPass::kFlagXboxMeshX |
                          ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
        j.options.maxDispatchMeshGroups = 1024u;
        jobs.push_back(j);
        dstCur += 40ull;
    }
    // Job 5: XboxMeshX with count3@8 = 0 (all records zeroed, written count = 0)
    {
        ScarlettIndirectClampPass::BatchJob j{};
        j.source = src2.Get();
        j.count = count3.Get();
        j.options.kind = IndirectArgumentKind::DispatchMesh;
        j.options.strideBytes = 20u;
        j.options.payloadOffsetBytes = 4u;
        j.options.maxRecords = 2u;
        j.options.srcArgsOffsetBytes = 48ull;
        j.options.dstArgsOffsetBytes = dstCur;
        j.options.flags = ScarlettIndirectClampPass::kFlagXboxMeshX |
                          ScarlettIndirectClampPass::kFlagHasCountBuffer |
                          ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
        j.options.countOffsetBytes = 8ull;
        j.options.writeCountToScratch = true;
        j.options.maxDispatchMeshGroups = 1024u;
        jobs.push_back(j);
        dstCur += 44ull;
    }

    const UINT scratchBytes = static_cast<UINT>((dstCur + 63ull) & ~63ull);
    ScarlettIndirectClampPass::ListScratch refScratch;
    ScarlettIndirectClampPass::ListScratch batchScratch;
    CHECK_HR(pass.CreateListScratch(scratchBytes, refScratch));
    CHECK_HR(pass.CreateListScratch(scratchBytes, batchScratch));
    PreFillScratchPattern(h, refScratch, scratchBytes, 0xDEADC0DEu);
    PreFillScratchPattern(h, batchScratch, scratchBytes, 0xDEADC0DEu);

    // Reference sequential single-job run
    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), refScratch));
    for (const auto& j : jobs) {
        CHECK_HR(pass.Record(h.directList.Get(), refScratch, j.source, j.count, j.options));
    }
    pass.FinalizeListToCommon(h.directList.Get(), refScratch);
    h.ExecuteDirectAndWait();

    // Single-dispatch bounded batch run via BoundedJobGroup
    ScarlettIndirectClampPass::BoundedJobGroup group;
    for (const auto& j : jobs) {
        CHECK(group.CanAppend(j));
        CHECK(group.TryAppend(j));
    }
    CHECK(group.Count() == jobs.size());
    CHECK(group.InputSlotCount() == 4u);

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), batchScratch));
    CHECK_HR(pass.RecordBatch(h.directList.Get(), batchScratch, group));
    CHECK(batchScratch.ArgumentState() == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    CHECK(batchScratch.BatchJobTable() != nullptr);
    pass.FinalizeListToCommon(h.directList.Get(), batchScratch);
    h.ExecuteDirectAndWait();

    const size_t totalDwords = static_cast<size_t>(scratchBytes / sizeof(uint32_t));
    const auto refOut = h.ReadbackDwords(refScratch.Arguments(), totalDwords);
    const auto batchOut = h.ReadbackDwords(batchScratch.Arguments(), totalDwords);
    CHECK(batchOut == refOut);
    const auto refBudget = h.ReadbackDwords(refScratch.Budget(), 1u);
    const auto batchBudget = h.ReadbackDwords(batchScratch.Budget(), 1u);
    CHECK(batchBudget == refBudget);
    CHECK(batchBudget[0] > 0u);

    // Inputs must never be mutated.
    CHECK(h.ReadbackDwords(src0.Get(), src0Data.size()) == src0Data);
    CHECK(h.ReadbackDwords(src1.Get(), src1Data.size()) == src1Data);
    CHECK(h.ReadbackDwords(src2.Get(), src2Data.size()) == src2Data);
    CHECK(h.ReadbackDwords(count3.Get(), count3Data.size()) == count3Data);

    h.AssertNoDebugMessages("TestBatchParityAllKindsAndOptions");
    std::printf("[PASS] TestBatchParityAllKindsAndOptions\n");
}

// Test H: Proves strict FIFO order / no reordering across jobs and records under budget
// exhaustion, strict-stop poison (flags=0), selective skip, and multi-chunk (>256 records).
void TestBatchStrictOrderNoReorder(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    // Subtest H1: Exact 256-job batch (kMaxBatchJobs boundary) hitting budget cliff at job 128.
    // Jobs 0..127 MUST survive; jobs 128..255 MUST have payloads zeroed (prefixes preserved).
    {
        constexpr UINT kJobs = ScarlettIndirectClampPass::kMaxBatchJobs;
        std::vector<uint32_t> srcData(kJobs * 5u, 0u);
        for (UINT i = 0u; i < kJobs; ++i) {
            srcData[i * 5u + 0u] = 0x50000000u + i; // 4B prefix
            srcData[i * 5u + 1u] = 1u << 20;        // 1,048,576 verts * 1 inst = 1<<20 work
            srcData[i * 5u + 2u] = 1u;
            srcData[i * 5u + 3u] = i * 7u;
            srcData[i * 5u + 4u] = i;
        }
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);

        std::vector<ScarlettIndirectClampPass::BatchJob> jobs(kJobs);
        for (UINT i = 0u; i < kJobs; ++i) {
            jobs[i].source = srcBuf.Get();
            jobs[i].options.kind = IndirectArgumentKind::DrawInstanced;
            jobs[i].options.strideBytes = 20u;
            jobs[i].options.payloadOffsetBytes = 4u;
            jobs[i].options.maxRecords = 1u;
            jobs[i].options.srcArgsOffsetBytes = static_cast<UINT64>(i) * 20ull;
            jobs[i].options.dstArgsOffsetBytes = static_cast<UINT64>(i) * 20ull;
        }

        const UINT scratchBytes = kJobs * 20u;
        ScarlettIndirectClampPass::ListScratch refScratch;
        ScarlettIndirectClampPass::ListScratch batchScratch;
        CHECK_HR(pass.CreateListScratch(scratchBytes, refScratch));
        CHECK_HR(pass.CreateListScratch(scratchBytes, batchScratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), refScratch));
        for (const auto& j : jobs) {
            CHECK_HR(pass.Record(h.directList.Get(), refScratch, j.source, nullptr, j.options));
        }
        pass.FinalizeListToCommon(h.directList.Get(), refScratch);
        h.ExecuteDirectAndWait();

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), batchScratch));
        CHECK_HR(pass.RecordBatch(h.directList.Get(), batchScratch, jobs.data(), kJobs));
        pass.FinalizeListToCommon(h.directList.Get(), batchScratch);
        h.ExecuteDirectAndWait();

        const auto refOut = h.ReadbackDwords(refScratch.Arguments(), srcData.size());
        const auto batchOut = h.ReadbackDwords(batchScratch.Arguments(), srcData.size());
        CHECK(batchOut == refOut);
        for (UINT i = 0u; i < kJobs; ++i) {
            CHECK(batchOut[i * 5u + 0u] == 0x50000000u + i);
            if (i < 128u) {
                CHECK(batchOut[i * 5u + 1u] == (1u << 20));
                CHECK(batchOut[i * 5u + 2u] == 1u);
            } else {
                CHECK(batchOut[i * 5u + 1u] == 0u);
                CHECK(batchOut[i * 5u + 2u] == 0u);
            }
        }
        CHECK(h.ReadbackDwords(batchScratch.Budget(), 1u)[0] == ScarlettIndirectClampPass::kPerListWorkBudget);
    }

    // Subtest H2: Strict-stop poison (flags=0) mid-batch must halt all later jobs in the batch.
    {
        const std::vector<uint32_t> srcData = {
            // Job 0 (rec 0): valid 100
            100u, 1u, 1u, 0u,
            // Job 1 (3 recs, flags=0): rec 0 valid 200, rec 1 poison, rec 2 valid 300
            200u, 1u, 2u, 0u,
            0xFFFFFFFFu, 1u, 3u, 0u,
            300u, 1u, 4u, 0u,
            // Job 2 (rec 0, preserveAfterPoison=1): valid 400 (must still be zeroed!)
            400u, 1u, 5u, 0u,
        };
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
        std::vector<ScarlettIndirectClampPass::BatchJob> jobs(3u);
        jobs[0].source = srcBuf.Get();
        jobs[0].options.kind = IndirectArgumentKind::DrawInstanced;
        jobs[0].options.strideBytes = 16u;
        jobs[0].options.maxRecords = 1u;
        jobs[0].options.srcArgsOffsetBytes = 0ull;
        jobs[0].options.dstArgsOffsetBytes = 0ull;

        jobs[1].source = srcBuf.Get();
        jobs[1].options.kind = IndirectArgumentKind::DrawInstanced;
        jobs[1].options.strideBytes = 16u;
        jobs[1].options.maxRecords = 3u;
        jobs[1].options.srcArgsOffsetBytes = 16ull;
        jobs[1].options.dstArgsOffsetBytes = 16ull;
        jobs[1].options.flags = 0u; // strict stop!

        jobs[2].source = srcBuf.Get();
        jobs[2].options.kind = IndirectArgumentKind::DrawInstanced;
        jobs[2].options.strideBytes = 16u;
        jobs[2].options.maxRecords = 1u;
        jobs[2].options.srcArgsOffsetBytes = 64ull;
        jobs[2].options.dstArgsOffsetBytes = 64ull;

        ScarlettIndirectClampPass::ListScratch refScratch;
        ScarlettIndirectClampPass::ListScratch batchScratch;
        CHECK_HR(pass.CreateListScratch(128u, refScratch));
        CHECK_HR(pass.CreateListScratch(128u, batchScratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), refScratch));
        for (const auto& j : jobs) {
            CHECK_HR(pass.Record(h.directList.Get(), refScratch, j.source, nullptr, j.options));
        }
        pass.FinalizeListToCommon(h.directList.Get(), refScratch);
        h.ExecuteDirectAndWait();

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), batchScratch));
        CHECK_HR(pass.RecordBatch(h.directList.Get(), batchScratch, jobs.data(), 3u));
        pass.FinalizeListToCommon(h.directList.Get(), batchScratch);
        h.ExecuteDirectAndWait();

        const auto refOut = h.ReadbackDwords(refScratch.Arguments(), srcData.size());
        const auto batchOut = h.ReadbackDwords(batchScratch.Arguments(), srcData.size());
        CHECK(batchOut == refOut);
        CHECK(batchOut[0] == 100u);
        CHECK(batchOut[4] == 200u);
        CHECK(batchOut[8] == 0u);
        CHECK(batchOut[12] == 0u);
        CHECK(batchOut[16] == 0u);
        CHECK(h.ReadbackDwords(batchScratch.Budget(), 1u)[0] == ScarlettIndirectClampPass::kPerListWorkBudget);
    }

    // Subtest H3: Selective skip near exact budget boundary with preserveAfterPoison=1,
    // plus multi-chunk (>256 total records) across 21 jobs totaling 517 records.
    {
        // First 16 jobs of 32 records each = 512 records, each record = 262140 work:
        // 512 * 262140 = 134,215,680 -> remaining budget = 2,048!
        // Job 16: 3000 work (too big -> skipped)
        // Job 17: 1200 work (fits -> remaining 848)
        // Job 18: 900 work (too big -> skipped)
        // Job 19: 848 work (exact fit -> remaining 0)
        // Job 20: 1 work (exhausted -> dropped)
        constexpr UINT kBulkJobs = 16u;
        constexpr UINT kRecsPerBulk = 32u;
        constexpr UINT kBulkTotalRecs = kBulkJobs * kRecsPerBulk; // 512
        constexpr UINT kTailJobs = 5u;
        constexpr UINT kTotalRecs = kBulkTotalRecs + kTailJobs;

        std::vector<uint32_t> srcData(kTotalRecs * 4u, 0u);
        for (UINT r = 0u; r < kBulkTotalRecs; ++r) {
            srcData[r * 4u + 0u] = 262140u;
            srcData[r * 4u + 1u] = 1u;
            srcData[r * 4u + 2u] = r + 1u;
        }
        const UINT tailWorks[kTailJobs] = {3000u, 1200u, 900u, 848u, 1u};
        for (UINT t = 0u; t < kTailJobs; ++t) {
            const UINT r = kBulkTotalRecs + t;
            srcData[r * 4u + 0u] = tailWorks[t];
            srcData[r * 4u + 1u] = 1u;
            srcData[r * 4u + 2u] = 1000u + t;
        }
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);

        std::vector<ScarlettIndirectClampPass::BatchJob> jobs;
        for (UINT b = 0u; b < kBulkJobs; ++b) {
            ScarlettIndirectClampPass::BatchJob j{};
            j.source = srcBuf.Get();
            j.options.kind = IndirectArgumentKind::DrawInstanced;
            j.options.strideBytes = 16u;
            j.options.maxRecords = kRecsPerBulk;
            j.options.srcArgsOffsetBytes = static_cast<UINT64>(b * kRecsPerBulk) * 16ull;
            j.options.dstArgsOffsetBytes = j.options.srcArgsOffsetBytes;
            jobs.push_back(j);
        }
        for (UINT t = 0u; t < kTailJobs; ++t) {
            ScarlettIndirectClampPass::BatchJob j{};
            j.source = srcBuf.Get();
            j.options.kind = IndirectArgumentKind::DrawInstanced;
            j.options.strideBytes = 16u;
            j.options.maxRecords = 1u;
            j.options.srcArgsOffsetBytes = static_cast<UINT64>(kBulkTotalRecs + t) * 16ull;
            j.options.dstArgsOffsetBytes = j.options.srcArgsOffsetBytes;
            jobs.push_back(j);
        }

        const UINT scratchBytes = kTotalRecs * 16u;
        ScarlettIndirectClampPass::ListScratch refScratch;
        ScarlettIndirectClampPass::ListScratch batchScratch;
        CHECK_HR(pass.CreateListScratch(scratchBytes, refScratch));
        CHECK_HR(pass.CreateListScratch(scratchBytes, batchScratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), refScratch));
        for (const auto& j : jobs) {
            CHECK_HR(pass.Record(h.directList.Get(), refScratch, j.source, nullptr, j.options));
        }
        pass.FinalizeListToCommon(h.directList.Get(), refScratch);
        h.ExecuteDirectAndWait();

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), batchScratch));
        CHECK_HR(pass.RecordBatch(
            h.directList.Get(), batchScratch, jobs.data(), static_cast<UINT>(jobs.size())));
        pass.FinalizeListToCommon(h.directList.Get(), batchScratch);
        h.ExecuteDirectAndWait();

        const auto refOut = h.ReadbackDwords(refScratch.Arguments(), srcData.size());
        const auto batchOut = h.ReadbackDwords(batchScratch.Arguments(), srcData.size());
        CHECK(batchOut == refOut);
        CHECK(batchOut[(kBulkTotalRecs + 0u) * 4u] == 0u);    // 3000 skipped
        CHECK(batchOut[(kBulkTotalRecs + 1u) * 4u] == 1200u); // 1200 survived
        CHECK(batchOut[(kBulkTotalRecs + 2u) * 4u] == 0u);    // 900 skipped
        CHECK(batchOut[(kBulkTotalRecs + 3u) * 4u] == 848u);  // 848 exact fit
        CHECK(batchOut[(kBulkTotalRecs + 4u) * 4u] == 0u);    // 1 dropped
        CHECK(h.ReadbackDwords(batchScratch.Budget(), 1u)[0] == ScarlettIndirectClampPass::kPerListWorkBudget);
    }

    h.AssertNoDebugMessages("TestBatchStrictOrderNoReorder");
    std::printf("[PASS] TestBatchStrictOrderNoReorder\n");
}

// Test I: BoundedJobGroup & RecordOrderedBatches safe splitting (WAW destination overlap,
// >8 input buffers, >256 jobs, zero-record jobs, and oversized >16384-record job fallback)
// with exact order preservation.
void TestBoundedGroupsSplittingAndNoReorder(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    // Subtest I1: WAW overlapping destination offsets -> must split into 3 ordered dispatches,
    // last write wins and all 3 budgets accumulate in strict order.
    {
        const std::vector<uint32_t> srcData = {
            100u, 1u, 11u, 1u,
            200u, 1u, 22u, 2u,
            300u, 1u, 33u, 3u,
        };
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
        ScarlettIndirectClampPass::BatchJob jobs[3]{};
        for (UINT i = 0u; i < 3u; ++i) {
            jobs[i].source = srcBuf.Get();
            jobs[i].options.kind = IndirectArgumentKind::DrawInstanced;
            jobs[i].options.strideBytes = 16u;
            jobs[i].options.maxRecords = 1u;
            jobs[i].options.srcArgsOffsetBytes = static_cast<UINT64>(i) * 16ull;
            jobs[i].options.dstArgsOffsetBytes = 0ull; // intentional WAW overlap!
        }

        ScarlettIndirectClampPass::BoundedJobGroup grp;
        CHECK(grp.TryAppend(jobs[0]));
        CHECK(!grp.CanAppend(jobs[1])); // overlap rejected by BoundedJobGroup!
        CHECK(!grp.TryAppend(jobs[1]));

        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(64u, scratch));
        ScarlettIndirectClampPass::BatchDispatchStats stats{};
        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        CHECK_HR(pass.RecordOrderedBatches(h.directList.Get(), scratch, jobs, 3u, &stats));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        CHECK(stats.batchDispatches == 3u);
        CHECK(stats.jobsProcessed == 3u);
        CHECK(stats.totalRecords == 3u);
        const auto dst = h.ReadbackDwords(scratch.Arguments(), 4u);
        CHECK(dst == std::vector<uint32_t>({300u, 1u, 33u, 3u}));
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == 600u);
    }

    // Subtest I2: 12 distinct input resources (> kMaxBatchInputBuffers=8) -> 2 bounded batches.
    {
        constexpr UINT kBufs = 12u;
        std::vector<ComPtr<ID3D12Resource>> bufs;
        std::vector<ScarlettIndirectClampPass::BatchJob> jobs(kBufs);
        std::vector<uint32_t> expected(kBufs * 4u, 0u);
        UINT64 expectedBudget = 0ull;
        for (UINT i = 0u; i < kBufs; ++i) {
            const std::vector<uint32_t> d = {(i + 1u) * 50u, 2u, i, 7u};
            bufs.push_back(h.CreatePopulatedDefaultBuffer(d));
            std::memcpy(expected.data() + i * 4u, d.data(), 16u);
            expectedBudget += static_cast<UINT64>((i + 1u) * 50u) * 2ull;
            jobs[i].source = bufs.back().Get();
            jobs[i].options.kind = IndirectArgumentKind::DrawInstanced;
            jobs[i].options.strideBytes = 16u;
            jobs[i].options.maxRecords = 1u;
            jobs[i].options.dstArgsOffsetBytes = static_cast<UINT64>(i) * 16ull;
        }

        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(kBufs * 16u, scratch));
        ScarlettIndirectClampPass::BatchDispatchStats stats{};
        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        CHECK_HR(pass.RecordOrderedBatches(h.directList.Get(), scratch, jobs.data(), kBufs, &stats));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        CHECK(stats.batchDispatches == 2u);
        CHECK(stats.jobsProcessed == kBufs);
        CHECK(h.ReadbackDwords(scratch.Arguments(), expected.size()) == expected);
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == expectedBudget);
    }

    // Subtest I3: 300 jobs (> kMaxBatchJobs=256) + 3 zero-record jobs interspersed -> exact parity.
    {
        constexpr UINT kRealJobs = 300u;
        std::vector<uint32_t> srcData(kRealJobs * 4u, 0u);
        for (UINT i = 0u; i < kRealJobs; ++i) {
            srcData[i * 4u + 0u] = 10u + i;
            srcData[i * 4u + 1u] = 1u;
            srcData[i * 4u + 2u] = i;
        }
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);

        std::vector<ScarlettIndirectClampPass::BatchJob> jobs;
        for (UINT i = 0u; i < kRealJobs; ++i) {
            if (i == 0u || i == 150u || i == 299u) {
                ScarlettIndirectClampPass::BatchJob z{};
                z.source = srcBuf.Get();
                z.options.kind = IndirectArgumentKind::DrawInstanced;
                z.options.strideBytes = 16u;
                z.options.maxRecords = 0u;
                jobs.push_back(z);
            }
            ScarlettIndirectClampPass::BatchJob j{};
            j.source = srcBuf.Get();
            j.options.kind = IndirectArgumentKind::DrawInstanced;
            j.options.strideBytes = 16u;
            j.options.maxRecords = 1u;
            j.options.srcArgsOffsetBytes = static_cast<UINT64>(i) * 16ull;
            j.options.dstArgsOffsetBytes = static_cast<UINT64>(i) * 16ull;
            jobs.push_back(j);
        }

        const UINT scratchBytes = kRealJobs * 16u;
        ScarlettIndirectClampPass::ListScratch refScratch;
        ScarlettIndirectClampPass::ListScratch batchScratch;
        CHECK_HR(pass.CreateListScratch(scratchBytes, refScratch));
        CHECK_HR(pass.CreateListScratch(scratchBytes, batchScratch));

        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), refScratch));
        for (const auto& j : jobs) {
            const HRESULT hr = pass.Record(h.directList.Get(), refScratch, j.source, nullptr, j.options);
            CHECK(SUCCEEDED(hr));
        }
        pass.FinalizeListToCommon(h.directList.Get(), refScratch);
        h.ExecuteDirectAndWait();

        ScarlettIndirectClampPass::BatchDispatchStats stats{};
        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), batchScratch));
        CHECK_HR(pass.RecordOrderedBatches(
            h.directList.Get(), batchScratch, jobs.data(), static_cast<UINT>(jobs.size()), &stats));
        pass.FinalizeListToCommon(h.directList.Get(), batchScratch);
        h.ExecuteDirectAndWait();

        CHECK(stats.batchDispatches == 2u);
        CHECK(stats.jobsProcessed == kRealJobs);
        CHECK(stats.jobsSkippedZero == 3u);
        CHECK(stats.totalRecords == kRealJobs);
        CHECK(h.ReadbackDwords(batchScratch.Arguments(), srcData.size()) ==
              h.ReadbackDwords(refScratch.Arguments(), srcData.size()));
        CHECK(h.ReadbackDwords(batchScratch.Budget(), 1u) ==
              h.ReadbackDwords(refScratch.Budget(), 1u));
    }

    // Subtest I4: Oversized job (> kMaxBatchTotalRecords) sandwiched between small jobs.
    // Must flush small job 0, run oversized job 1 via single fallback, then run small job 2
    // in strict order without reordering job 2 before job 1.
    {
        constexpr UINT kBigRecs = ScarlettIndirectClampPass::kMaxBatchTotalRecords + 64u;
        std::vector<uint32_t> bigData(kBigRecs * 4u, 0u);
        for (UINT i = 0u; i < kBigRecs; ++i) {
            bigData[i * 4u + 0u] = 2u;
            bigData[i * 4u + 1u] = 1u;
            bigData[i * 4u + 2u] = i;
        }
        const std::vector<uint32_t> smallData = {
            500u, 1u, 1u, 0u,
            700u, 1u, 2u, 0u,
        };
        auto bigBuf = h.CreatePopulatedDefaultBuffer(bigData);
        auto smallBuf = h.CreatePopulatedDefaultBuffer(smallData);

        ScarlettIndirectClampPass::BatchJob jobs[3]{};
        jobs[0].source = smallBuf.Get();
        jobs[0].options.kind = IndirectArgumentKind::DrawInstanced;
        jobs[0].options.strideBytes = 16u;
        jobs[0].options.maxRecords = 1u;
        jobs[0].options.srcArgsOffsetBytes = 0ull;
        jobs[0].options.dstArgsOffsetBytes = 0ull;

        jobs[1].source = bigBuf.Get();
        jobs[1].options.kind = IndirectArgumentKind::DrawInstanced;
        jobs[1].options.strideBytes = 16u;
        jobs[1].options.maxRecords = kBigRecs;
        jobs[1].options.srcArgsOffsetBytes = 0ull;
        jobs[1].options.dstArgsOffsetBytes = 16ull;

        jobs[2].source = smallBuf.Get();
        jobs[2].options.kind = IndirectArgumentKind::DrawInstanced;
        jobs[2].options.strideBytes = 16u;
        jobs[2].options.maxRecords = 1u;
        jobs[2].options.srcArgsOffsetBytes = 16ull;
        jobs[2].options.dstArgsOffsetBytes = 16ull + static_cast<UINT64>(kBigRecs) * 16ull;

        const UINT scratchBytes = (kBigRecs + 2u) * 16u;
        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(scratchBytes, scratch));
        ScarlettIndirectClampPass::BatchDispatchStats stats{};
        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        CHECK_HR(pass.RecordOrderedBatches(h.directList.Get(), scratch, jobs, 3u, &stats));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        CHECK(stats.batchDispatches == 2u);
        CHECK(stats.fallbackSingleDispatches == 1u);
        CHECK(stats.jobsProcessed == 3u);
        CHECK(stats.totalRecords == kBigRecs + 2u);
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == 500u + kBigRecs * 2u + 700u);
    }

    // Subtest I5: Multi-batch job-table upload buffer growth (> 64 KiB on a single command list).
    // 6 full 256-job batches = 1,536 jobs * 48B = 73,728 bytes > 65,536 initial table capacity.
    // Forces upload table growth and retirement while earlier batches are still pending on the
    // same command list.
    {
        constexpr UINT kBatches = 6u;
        constexpr UINT kPerBatch = ScarlettIndirectClampPass::kMaxBatchJobs;
        constexpr UINT kTotalJobs = kBatches * kPerBatch; // 1536
        std::vector<uint32_t> srcData(kTotalJobs * 4u, 0u);
        UINT64 expectedBudget = 0ull;
        for (UINT i = 0u; i < kTotalJobs; ++i) {
            const UINT verts = 10u + (i % 97u);
            srcData[i * 4u + 0u] = verts;
            srcData[i * 4u + 1u] = 1u;
            srcData[i * 4u + 2u] = i;
            srcData[i * 4u + 3u] = i & 15u;
            expectedBudget += verts;
        }
        auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);

        std::vector<ScarlettIndirectClampPass::BatchJob> jobs(kTotalJobs);
        for (UINT i = 0u; i < kTotalJobs; ++i) {
            jobs[i].source = srcBuf.Get();
            jobs[i].options.kind = IndirectArgumentKind::DrawInstanced;
            jobs[i].options.strideBytes = 16u;
            jobs[i].options.maxRecords = 1u;
            jobs[i].options.srcArgsOffsetBytes = static_cast<UINT64>(i) * 16ull;
            jobs[i].options.dstArgsOffsetBytes = static_cast<UINT64>(i) * 16ull;
        }

        ScarlettIndirectClampPass::ListScratch scratch;
        CHECK_HR(pass.CreateListScratch(kTotalJobs * 16u, scratch));
        ScarlettIndirectClampPass::BatchDispatchStats stats{};
        h.ResetDirect();
        CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
        CHECK_HR(pass.RecordOrderedBatches(
            h.directList.Get(), scratch, jobs.data(), kTotalJobs, &stats));
        pass.FinalizeListToCommon(h.directList.Get(), scratch);
        h.ExecuteDirectAndWait();

        CHECK(stats.batchDispatches == kBatches);
        CHECK(stats.jobsProcessed == kTotalJobs);
        CHECK(stats.totalRecords == kTotalJobs);
        CHECK(h.ReadbackDwords(scratch.Arguments(), srcData.size()) == srcData);
        CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == expectedBudget);
    }

    h.AssertNoDebugMessages("TestBoundedGroupsSplittingAndNoReorder");
    std::printf("[PASS] TestBoundedGroupsSplittingAndNoReorder\n");
}

// Test J: End-to-end real D3D12 ExecuteIndirect consuming batched clamp outputs on both
// DIRECT and COMPUTE queues, plus ListScratch pool reuse with BatchJobTable.
void TestBatchRealExecuteIndirectAndComputeQueue(TestHarness& h, ScarlettIndirectClampPass& pass)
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
        kCounterHlsl, sizeof(kCounterHlsl) - 1u, "batch_counter.hlsl", nullptr, nullptr,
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

    // Job 0: 2 records -> 5*3 + poison(0) = 15
    // Job 1: 3 records with count=2 -> 11*2 + 13*1 + skipped(99) = 35
    // Total = 50.
    const std::vector<uint32_t> srcA = {
        5u, 3u, 1u, 1u,
        777u, 99999u, 1u, 1u,
    };
    const std::vector<uint32_t> srcB = {
        11u, 2u, 1u, 1u,
        13u, 1u, 1u, 1u,
        99u, 1u, 1u, 1u,
    };
    auto bufA = h.CreatePopulatedDefaultBuffer(srcA);
    auto bufB = h.CreatePopulatedDefaultBuffer(srcB);
    auto countB = h.CreatePopulatedDefaultBuffer({2u});

    ScarlettIndirectClampPass::BatchJob jobs[2]{};
    jobs[0].source = bufA.Get();
    jobs[0].options.kind = IndirectArgumentKind::Dispatch;
    jobs[0].options.strideBytes = 16u;
    jobs[0].options.payloadOffsetBytes = 4u;
    jobs[0].options.maxRecords = 2u;
    jobs[0].options.dstArgsOffsetBytes = 0ull;

    jobs[1].source = bufB.Get();
    jobs[1].count = countB.Get();
    jobs[1].options.kind = IndirectArgumentKind::Dispatch;
    jobs[1].options.strideBytes = 16u;
    jobs[1].options.payloadOffsetBytes = 4u;
    jobs[1].options.maxRecords = 3u;
    jobs[1].options.dstArgsOffsetBytes = 32ull;
    jobs[1].options.flags = ScarlettIndirectClampPass::kFlagHasCountBuffer |
                            ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
    jobs[1].options.writeCountToScratch = true;

    // DIRECT queue run + pool recycle
    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK_HR(pass.AcquireListScratch(128u, scratch));
    auto counterDirect = h.CreatePopulatedDefaultBuffer({0u}, true);

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    CHECK_HR(pass.RecordBatch(h.directList.Get(), scratch, jobs, 2u));
    Transition(h.directList.Get(), counterDirect.Get(),
               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    h.directList->SetPipelineState(counterPso.Get());
    h.directList->SetComputeRootSignature(counterRs.Get());
    h.directList->SetComputeRootUnorderedAccessView(1u, counterDirect->GetGPUVirtualAddress());
    h.directList->ExecuteIndirect(cmdSig.Get(), 2u, scratch.Arguments(), 0u, nullptr, 0u);
    h.directList->ExecuteIndirect(cmdSig.Get(), 3u, scratch.Arguments(), 32u, scratch.Arguments(), 32u + 48u);
    Transition(h.directList.Get(), counterDirect.Get(),
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();
    CHECK(h.ReadbackDwords(counterDirect.Get(), 1u)[0] == 50u);

    ID3D12Resource* const prevTablePtr = scratch.BatchJobTable();
    CHECK(prevTablePtr != nullptr);
    pass.RecycleListScratch(std::move(scratch));

    // COMPUTE queue run reusing pooled scratch + batch job table
    ScarlettIndirectClampPass::ListScratch reused;
    CHECK_HR(pass.AcquireListScratch(128u, reused));
    CHECK(reused.BatchJobTable() == prevTablePtr);
    auto counterCompute = h.CreatePopulatedDefaultBuffer({0u}, true);

    h.ResetCompute();
    CHECK_HR(pass.ResetListBudget(h.computeList.Get(), reused));
    CHECK_HR(pass.RecordBatch(h.computeList.Get(), reused, jobs, 2u));
    Transition(h.computeList.Get(), counterCompute.Get(),
               D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    h.computeList->SetPipelineState(counterPso.Get());
    h.computeList->SetComputeRootSignature(counterRs.Get());
    h.computeList->SetComputeRootUnorderedAccessView(1u, counterCompute->GetGPUVirtualAddress());
    h.computeList->ExecuteIndirect(cmdSig.Get(), 2u, reused.Arguments(), 0u, nullptr, 0u);
    h.computeList->ExecuteIndirect(cmdSig.Get(), 3u, reused.Arguments(), 32u, reused.Arguments(), 32u + 48u);
    Transition(h.computeList.Get(), counterCompute.Get(),
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    pass.FinalizeListToCommon(h.computeList.Get(), reused);
    h.ExecuteComputeAndWait();
    CHECK(h.ReadbackDwords(counterCompute.Get(), 1u)[0] == 50u);

    pass.RecycleListScratch(std::move(reused));
    h.AssertNoDebugMessages("TestBatchRealExecuteIndirectAndComputeQueue");
    std::printf("[PASS] TestBatchRealExecuteIndirectAndComputeQueue\n");
}

// Test K: Batch validation boundaries & fail-closed behavior.
void TestBatchValidationAndFailClosed(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK_HR(pass.CreateListScratch(512u, scratch));
    auto srcBuf = h.CreatePopulatedDefaultBuffer({100u, 1u, 0u, 0u, 200u, 1u, 0u, 0u});
    std::vector<ComPtr<ID3D12Resource>> manyBufs;
    for (UINT i = 0u; i < ScarlettIndirectClampPass::kMaxBatchInputBuffers + 1u; ++i) {
        manyBufs.push_back(h.CreatePopulatedDefaultBuffer({10u, 1u, 0u, 0u}));
    }

    ScarlettIndirectClampPass::BatchJob validJob{};
    validJob.source = srcBuf.Get();
    validJob.options.kind = IndirectArgumentKind::DrawInstanced;
    validJob.options.strideBytes = 16u;
    validJob.options.maxRecords = 1u;
    validJob.options.dstArgsOffsetBytes = 0ull;

    h.ResetDirect();
    // Before ResetListBudget -> E_INVALIDARG
    CHECK(pass.RecordBatch(h.directList.Get(), scratch, &validJob, 1u) == E_INVALIDARG);
    CHECK(pass.RecordOrderedBatches(h.directList.Get(), scratch, &validJob, 1u) == E_INVALIDARG);

    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));
    // Null jobs with non-zero count
    CHECK(pass.RecordBatch(h.directList.Get(), scratch, nullptr, 1u) == E_INVALIDARG);
    CHECK(pass.RecordOrderedBatches(h.directList.Get(), scratch, nullptr, 1u) == E_INVALIDARG);
    // > kMaxBatchJobs in RecordBatch
    CHECK(pass.RecordBatch(h.directList.Get(), scratch, &validJob, ScarlettIndirectClampPass::kMaxBatchJobs + 1u) == E_INVALIDARG);
    // Overlapping dst ranges in direct RecordBatch -> E_INVALIDARG
    {
        ScarlettIndirectClampPass::BatchJob overlap[2] = {validJob, validJob};
        CHECK(pass.RecordBatch(h.directList.Get(), scratch, overlap, 2u) == E_INVALIDARG);
    }
    // > kMaxBatchInputBuffers distinct buffers in direct RecordBatch -> E_INVALIDARG
    {
        std::vector<ScarlettIndirectClampPass::BatchJob> manyJobs;
        for (UINT i = 0u; i < ScarlettIndirectClampPass::kMaxBatchInputBuffers + 1u; ++i) {
            ScarlettIndirectClampPass::BatchJob j = validJob;
            j.source = manyBufs[i].Get();
            j.options.dstArgsOffsetBytes = static_cast<UINT64>(i) * 16ull;
            manyJobs.push_back(j);
        }
        CHECK(pass.RecordBatch(
            h.directList.Get(), scratch, manyJobs.data(), static_cast<UINT>(manyJobs.size())) == E_INVALIDARG);
    }
    // Fail-closed RecordOrderedBatches: job 0 valid, job 1 invalid -> E_INVALIDARG and budget untouched!
    {
        ScarlettIndirectClampPass::BatchJob badPair[2] = {validJob, validJob};
        badPair[1].options.strideBytes = 18u; // unaligned
        badPair[1].options.dstArgsOffsetBytes = 16ull;
        CHECK(pass.RecordOrderedBatches(h.directList.Get(), scratch, badPair, 2u) == E_INVALIDARG);
    }
    // Empty / all-zero jobs -> S_FALSE cleanly
    {
        ScarlettIndirectClampPass::BatchJob zeroJob = validJob;
        zeroJob.options.maxRecords = 0u;
        CHECK(pass.RecordBatch(h.directList.Get(), scratch, nullptr, 0u) == S_FALSE);
        CHECK(pass.RecordBatch(h.directList.Get(), scratch, &zeroJob, 1u) == S_FALSE);
        ScarlettIndirectClampPass::BatchDispatchStats stats{};
        CHECK(pass.RecordOrderedBatches(h.directList.Get(), scratch, &zeroJob, 1u, &stats) == S_FALSE);
        CHECK(stats.jobsSkippedZero == 1u && stats.batchDispatches == 0u);
    }

    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();
    // Fail-closed proof: budget is still 0 after all rejected calls!
    CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == 0u);

    h.AssertNoDebugMessages("TestBatchValidationAndFailClosed");
    std::printf("[PASS] TestBatchValidationAndFailClosed\n");
}

void TestLiveBatchOpenAppendAndBarrierSplit(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    // Layout of srcBuf (16 dwords = 64B):
    //   +0  (20B): DrawIndexed(idx=12, inst=3, startIdx=1, baseVtx=2, startInst=0) -> work=36
    //   +20 (16B): DrawInstanced(vtx=99999999, inst=1, 0, 0) -> poison (zeroed)
    //   +36 (16B): DrawInstanced(vtx=24, inst=2, 4, 1) -> work=48
    //   +52 (12B): DispatchMesh(gx=3, gy=1, gz=1) -> work=384
    const std::vector<uint32_t> srcBefore = {
        12u, 3u, 1u, 2u, 0u,
        99999999u, 1u, 0u, 0u,
        24u, 2u, 4u, 1u,
        3u, 1u, 1u,
    };
    // After GPU write between Batch 1 and Batch 2, slot +0 changes to idx=30, inst=4 (work=120).
    const std::vector<uint32_t> srcAfterPatch = {
        30u, 4u, 7u, 8u, 9u,
    };
    auto srcBuf = h.CreatePopulatedDefaultBuffer(srcBefore);
    auto patchSrc = h.CreatePopulatedDefaultBuffer(srcAfterPatch);
    auto cntBuf = h.CreatePopulatedDefaultBuffer({1u});
    auto otherBuf = h.CreatePopulatedDefaultBuffer({6u, 1u, 0u, 0u});

    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK_HR(pass.CreateListScratch(4096u, scratch));

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));

    constexpr UINT64 kEpoch1 = 101ull;
    constexpr UINT64 kEpoch2 = 102ull;
    constexpr UINT64 kGen = 7ull;
    constexpr UINT32 kTid = 42u;

    ID3D12Resource* tableRes = nullptr;
    CHECK_HR(pass.PrepareLiveBatchTable(scratch, tableRes));
    CHECK(tableRes != nullptr);

    UINT64 dst0 = 0ull;
    UINT64 dst1 = 0ull;
    UINT64 dst2 = 0ull;
    CHECK(scratch.TryReserveRange(20u, dst0));
    ScarlettIndirectClampPass::BatchJob job0{};
    job0.source = srcBuf.Get();
    job0.count = cntBuf.Get();
    job0.options.kind = IndirectArgumentKind::DrawIndexed;
    job0.options.strideBytes = 20u;
    job0.options.maxRecords = 1u;
    job0.options.srcArgsOffsetBytes = 0ull;
    job0.options.dstArgsOffsetBytes = dst0;
    job0.options.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison |
                         ScarlettIndirectClampPass::kFlagHasCountBuffer;
    job0.options.countOffsetBytes = 0ull;
    job0.options.writeCountToScratch = false;
    job0.options.syncSourceUavBeforeRead = true;

    CHECK_HR(pass.OpenLiveBatch(
        h.directList.Get(), scratch, kEpoch1, kGen, kTid, nullptr, 0u, job0));
    CHECK(scratch.HasOpenLiveBatch());
    CHECK(scratch.OpenLiveBatchJobCount() == 1u);
    CHECK(scratch.OpenLiveBatchTotalRecords() == 1u);

    // Append job 1 (2x DrawInstanced records: 1 poison + 1 valid) in the SAME live batch.
    CHECK(scratch.TryReserveRange(32u, dst1));
    ScarlettIndirectClampPass::BatchJob job1{};
    job1.source = srcBuf.Get();
    job1.options.kind = IndirectArgumentKind::DrawInstanced;
    job1.options.strideBytes = 16u;
    job1.options.maxRecords = 2u;
    job1.options.srcArgsOffsetBytes = 20ull;
    job1.options.dstArgsOffsetBytes = dst1;
    job1.options.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
    CHECK(scratch.CanAppendToLiveBatch(kEpoch1, kGen, kTid, job1));
    // Reject epoch/gen/thread/overlap/unbound-source mismatches.
    CHECK(!scratch.CanAppendToLiveBatch(kEpoch2, kGen, kTid, job1));
    CHECK(!scratch.CanAppendToLiveBatch(kEpoch1, kGen + 1ull, kTid, job1));
    CHECK(!scratch.CanAppendToLiveBatch(kEpoch1, kGen, kTid + 1u, job1));
    {
        auto overlapJob = job1;
        overlapJob.options.dstArgsOffsetBytes = dst0;
        CHECK(!scratch.CanAppendToLiveBatch(kEpoch1, kGen, kTid, overlapJob));
        auto foreignJob = job1;
        foreignJob.source = otherBuf.Get();
        CHECK(!scratch.CanAppendToLiveBatch(kEpoch1, kGen, kTid, foreignJob));
    }
    CHECK_HR(pass.AppendLiveBatchJob(scratch, kEpoch1, kGen, kTid, job1));
    CHECK(scratch.OpenLiveBatchJobCount() == 2u);
    CHECK(scratch.OpenLiveBatchTotalRecords() == 3u);

    // Append job 2 (counted DispatchMesh with writeCountToScratch) reusing cntBuf slot.
    CHECK(scratch.TryReserveRange(16u, dst2));
    ScarlettIndirectClampPass::BatchJob job2{};
    job2.source = srcBuf.Get();
    job2.count = cntBuf.Get();
    job2.options.kind = IndirectArgumentKind::DispatchMesh;
    job2.options.strideBytes = 12u;
    job2.options.maxRecords = 1u;
    job2.options.srcArgsOffsetBytes = 52ull;
    job2.options.dstArgsOffsetBytes = dst2;
    job2.options.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison |
                         ScarlettIndirectClampPass::kFlagHasCountBuffer;
    job2.options.countOffsetBytes = 0ull;
    job2.options.writeCountToScratch = true;
    CHECK(scratch.CanAppendToLiveBatch(kEpoch1, kGen, kTid, job2));
    CHECK_HR(pass.AppendLiveBatchJob(scratch, kEpoch1, kGen, kTid, job2));
    CHECK(scratch.OpenLiveBatchJobCount() == 3u);
    CHECK(scratch.OpenLiveBatchTotalRecords() == 4u);

    // Simulate a GPU write to srcBuf between Batch 1 and Batch 2: close Batch 1, copy new data,
    // transition back to COMMON, and open Batch 2 under kEpoch2.
    scratch.CloseLiveBatch();
    CHECK(!scratch.HasOpenLiveBatch());
    {
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = srcBuf.Get();
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        h.directList->ResourceBarrier(1u, &toCopy);
        h.directList->CopyBufferRegion(srcBuf.Get(), 0ull, patchSrc.Get(), 0ull, 20ull);
        D3D12_RESOURCE_BARRIER toCommon = toCopy;
        toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        h.directList->ResourceBarrier(1u, &toCommon);
    }

    UINT64 dst3 = 0ull;
    CHECK(scratch.TryReserveRange(20u, dst3));
    ScarlettIndirectClampPass::BatchJob job3{};
    job3.source = srcBuf.Get();
    job3.options.kind = IndirectArgumentKind::DrawIndexed;
    job3.options.strideBytes = 20u;
    job3.options.maxRecords = 1u;
    job3.options.srcArgsOffsetBytes = 0ull;
    job3.options.dstArgsOffsetBytes = dst3;
    job3.options.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
    CHECK_HR(pass.PrepareLiveBatchTable(scratch, tableRes));
    CHECK_HR(pass.OpenLiveBatch(
        h.directList.Get(), scratch, kEpoch2, kGen, kTid, nullptr, 0u, job3));
    CHECK(scratch.HasOpenLiveBatch());
    CHECK(scratch.OpenLiveBatchJobCount() == 1u);

    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    CHECK(!scratch.HasOpenLiveBatch());
    h.ExecuteDirectAndWait();

    const auto outWords = h.ReadbackDwords(scratch.Arguments(), 22u);
    // dst0 (+0): Batch 1 saw BEFORE-write values (12, 3, 1, 2, 0)
    CHECK(outWords[0] == 12u && outWords[1] == 3u && outWords[2] == 1u &&
          outWords[3] == 2u && outWords[4] == 0u);
    // dst1 (+5..+12): record 0 poisoned -> zeroed, record 1 valid -> (24, 2, 4, 1)
    CHECK(outWords[5] == 0u && outWords[6] == 0u && outWords[7] == 0u && outWords[8] == 0u);
    CHECK(outWords[9] == 24u && outWords[10] == 2u && outWords[11] == 4u && outWords[12] == 1u);
    // dst2 (+13..+16): DispatchMesh (3, 1, 1) + appended count = 1
    CHECK(outWords[13] == 3u && outWords[14] == 1u && outWords[15] == 1u && outWords[16] == 1u);
    // dst3 (+17..+21): Batch 2 saw AFTER-write values (30, 4, 7, 8, 9)
    CHECK(outWords[17] == 30u && outWords[18] == 4u && outWords[19] == 7u &&
          outWords[20] == 8u && outWords[21] == 9u);

    // Total work = 36 + 0 + 48 + 384 + 120 = 588.
    const UINT budget = h.ReadbackDwords(scratch.Budget(), 1u)[0];
    CHECK(budget == 588u);

    h.AssertNoDebugMessages("TestLiveBatchOpenAppendAndBarrierSplit");
    std::printf("[PASS] TestLiveBatchOpenAppendAndBarrierSplit\n");
}

void TestSingleRecordFastPathAndKnownBufferInfo(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    // Packed & strided source records (29 dwords = 116B):
    //   +0   (12B) Dispatch valid: (10, 2, 1) -> work = 1280
    //   +12  (12B) Dispatch wide X: (70000, 1, 1) with clampWide -> (65535, 1, 1), work = 4194240
    //   +24  (12B) Dispatch poison: (1<<24, 1, 1) with clampWide -> (0, 0, 0), work = 0
    //   +36  (16B) Dispatch strided (payloadOffset=4): prefix=0xCAFEBABE, (4, 3, 2) -> work = 1536
    //   +52  (16B) DrawInstanced packed: (100, 3, 7, 2) -> work = 300
    //   +68  (20B) DrawIndexed packed: (0, 5, 11, 12, 13) -> work = 0, zeroed payload
    //   +88  (12B) DispatchMesh packed: (5, 1, 1) -> work = 640
    //   +100 (16B) DispatchMesh XboxMeshX: (6, 999, 888, 0x12345678) -> (6, 1, 1, 0x12345678), work = 768
    const std::vector<uint32_t> srcData = {
        10u, 2u, 1u,
        70000u, 1u, 1u,
        1u << 24, 1u, 1u,
        0xCAFEBABEu, 4u, 3u, 2u,
        100u, 3u, 7u, 2u,
        0u, 5u, 11u, 12u, 13u,
        5u, 1u, 1u,
        6u, 999u, 888u, 0x12345678u,
    };
    auto srcBuf = h.CreatePopulatedDefaultBuffer(srcData);
    auto cntBuf = h.CreatePopulatedDefaultBuffer({0u, 1u});

    const D3D12_RESOURCE_DESC srcDesc = srcBuf->GetDesc();
    const D3D12_RESOURCE_DESC cntDesc = cntBuf->GetDesc();
    ScarlettIndirectClampPass::KnownBufferInfo knownSrc{
        srcDesc.Width,
        srcBuf->GetGPUVirtualAddress(),
        (srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0,
        false,
        true
    };
    ScarlettIndirectClampPass::KnownBufferInfo knownCnt{
        cntDesc.Width,
        cntBuf->GetGPUVirtualAddress(),
        (cntDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0,
        false,
        true
    };

    ScarlettIndirectClampPass::ListScratch singleScratch;
    ScarlettIndirectClampPass::ListScratch batchScratch;
    CHECK_HR(pass.CreateListScratch(4096u, singleScratch));
    CHECK_HR(pass.CreateListScratch(4096u, batchScratch));

    std::vector<ScarlettIndirectClampPass::BatchJob> jobs;
    UINT64 cursor = 0ull;
    auto pushJob = [&](
        IndirectArgumentKind kind,
        UINT stride,
        UINT payloadOff,
        UINT64 srcOff,
        UINT flags,
        bool clampWide,
        bool hasCnt,
        UINT64 cntOff,
        bool writeCnt) {
        ScarlettIndirectClampPass::BatchJob j{};
        j.source = srcBuf.Get();
        j.count = hasCnt ? cntBuf.Get() : nullptr;
        j.options.kind = kind;
        j.options.strideBytes = stride;
        j.options.payloadOffsetBytes = payloadOff;
        j.options.maxRecords = 1u;
        j.options.srcArgsOffsetBytes = srcOff;
        j.options.dstArgsOffsetBytes = cursor;
        j.options.flags = flags;
        j.options.clampWideDispatchAxis = clampWide;
        j.options.countOffsetBytes = cntOff;
        j.options.writeCountToScratch = writeCnt;
        j.options.syncSourceUavBeforeRead = true;
        j.options.knownSource = knownSrc;
        if (hasCnt) {
            j.options.knownCount = knownCnt;
        }
        jobs.push_back(j);
        cursor += static_cast<UINT64>(stride) + (writeCnt ? 4ull : 0ull);
    };

    const UINT kPres = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
    const UINT kCnt = ScarlettIndirectClampPass::kFlagHasCountBuffer;
    const UINT kMeshX = ScarlettIndirectClampPass::kFlagXboxMeshX;

    pushJob(IndirectArgumentKind::Dispatch, 12u, 0u, 0ull, kPres, true, false, 0ull, false);
    pushJob(IndirectArgumentKind::Dispatch, 12u, 0u, 12ull, kPres, true, false, 0ull, false);
    pushJob(IndirectArgumentKind::Dispatch, 12u, 0u, 24ull, kPres, true, false, 0ull, false);
    pushJob(IndirectArgumentKind::Dispatch, 16u, 4u, 36ull, kPres, true, false, 0ull, false);
    pushJob(IndirectArgumentKind::DrawInstanced, 16u, 0u, 52ull, kPres, false, false, 0ull, false);
    pushJob(IndirectArgumentKind::DrawIndexed, 20u, 0u, 68ull, kPres, false, false, 0ull, false);
    pushJob(IndirectArgumentKind::DispatchMesh, 12u, 0u, 88ull, kPres, false, false, 0ull, false);
    pushJob(IndirectArgumentKind::DispatchMesh, 16u, 0u, 100ull, kPres | kMeshX, false, false, 0ull, false);
    // Counted single-record Dispatch with count == 0 (should zero args and write count 0)
    pushJob(IndirectArgumentKind::Dispatch, 12u, 0u, 0ull, kPres | kCnt, true, true, 0ull, true);
    // Counted single-record Dispatch with count == 1 (should copy (10,2,1) and write count 1)
    pushJob(IndirectArgumentKind::Dispatch, 12u, 0u, 0ull, kPres | kCnt, true, true, 4ull, true);

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), singleScratch));
    // Verify KnownBufferInfo bounds check fails closed on OOB offset.
    {
        auto oob = jobs[0].options;
        oob.srcArgsOffsetBytes = knownSrc.widthBytes;
        CHECK(pass.Record(h.directList.Get(), singleScratch, srcBuf.Get(), nullptr, oob) == E_INVALIDARG);
    }
    for (const auto& j : jobs) {
        CHECK_HR(pass.Record(h.directList.Get(), singleScratch, j.source, j.count, j.options));
    }
    pass.FinalizeListToCommon(h.directList.Get(), singleScratch);

    CHECK_HR(pass.ResetListBudget(h.directList.Get(), batchScratch));
    CHECK_HR(pass.RecordBatch(h.directList.Get(), batchScratch, jobs.data(), static_cast<UINT>(jobs.size())));
    pass.FinalizeListToCommon(h.directList.Get(), batchScratch);
    h.ExecuteDirectAndWait();

    const UINT totalDwords = static_cast<UINT>(cursor / 4ull);
    const auto singleWords = h.ReadbackDwords(singleScratch.Arguments(), totalDwords);
    const auto batchWords = h.ReadbackDwords(batchScratch.Arguments(), totalDwords);
    CHECK(singleWords == batchWords);

    const UINT singleBudget = h.ReadbackDwords(singleScratch.Budget(), 1u)[0];
    const UINT batchBudget = h.ReadbackDwords(batchScratch.Budget(), 1u)[0];
    const UINT expectedBudget = 1280u + 4194240u + 0u + 1536u + 300u + 0u + 640u + 768u + 0u + 1280u;
    CHECK(singleBudget == expectedBudget);
    CHECK(batchBudget == expectedBudget);
    // Verify strided prefix & XboxMeshX trailing word preserved verbatim.
    CHECK(singleWords[9] == 0xCAFEBABEu && singleWords[10] == 4u && singleWords[11] == 3u && singleWords[12] == 2u);
    CHECK(singleWords[25] == 6u && singleWords[26] == 1u && singleWords[27] == 1u && singleWords[28] == 0x12345678u);
    // Verify counted 0 and counted 1 trailing slots.
    CHECK(singleWords[29] == 0u && singleWords[30] == 0u && singleWords[31] == 0u && singleWords[32] == 0u);
    CHECK(singleWords[33] == 10u && singleWords[34] == 2u && singleWords[35] == 1u && singleWords[36] == 1u);

    h.AssertNoDebugMessages("TestSingleRecordFastPathAndKnownBufferInfo");
    std::printf("[PASS] TestSingleRecordFastPathAndKnownBufferInfo\n");
}

void TestGpuImmutableUploadLiveBatchAndDeferredBudget(TestHarness& h, ScarlettIndirectClampPass& pass)
{
    // Create a D3D12_HEAP_TYPE_UPLOAD buffer (GPU-immutable by D3D12 spec) with two Dispatch records.
    D3D12_HEAP_PROPERTIES upHeap{};
    upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    upHeap.CreationNodeMask = 1u;
    upHeap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC upDesc{};
    upDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upDesc.Width = 256ull;
    upDesc.Height = 1u;
    upDesc.DepthOrArraySize = 1u;
    upDesc.MipLevels = 1u;
    upDesc.SampleDesc.Count = 1u;
    upDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> uploadArgs;
    CHECK_HR(h.device->CreateCommittedResource(
        &upHeap,
        D3D12_HEAP_FLAG_NONE,
        &upDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(uploadArgs.GetAddressOf())));
    void* mapped = nullptr;
    D3D12_RANGE noRead{0u, 0u};
    CHECK_HR(uploadArgs->Map(0u, &noRead, &mapped));
    const uint32_t upWords[6] = {8u, 1u, 1u, 16u, 2u, 1u};
    std::memcpy(mapped, upWords, sizeof(upWords));
    uploadArgs->Unmap(0u, nullptr);

    auto mutableArgs = h.CreatePopulatedDefaultBuffer({4u, 1u, 1u});

    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK_HR(pass.CreateListScratch(4096u, scratch));

    h.ResetDirect();
    CHECK_HR(pass.ResetListBudget(h.directList.Get(), scratch));

    constexpr UINT64 kUploadEpoch = 500ull;
    constexpr UINT64 kMutableEpoch = 700ull;
    constexpr UINT64 kGen = 11ull;
    constexpr UINT32 kTid = 77u;

    ID3D12Resource* tableRes = nullptr;
    CHECK_HR(pass.PrepareLiveBatchTable(scratch, tableRes));
    CHECK(tableRes != nullptr);

    UINT64 dst0 = 0ull;
    CHECK(scratch.TryReserveRange(12u, dst0));
    ScarlettIndirectClampPass::BatchJob upJob0{};
    upJob0.source = uploadArgs.Get();
    upJob0.options.kind = IndirectArgumentKind::Dispatch;
    upJob0.options.strideBytes = 12u;
    upJob0.options.maxRecords = 1u;
    upJob0.options.srcArgsOffsetBytes = 0ull;
    upJob0.options.dstArgsOffsetBytes = dst0;
    upJob0.options.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
    upJob0.options.clampWideDispatchAxis = true;
    upJob0.options.syncSourceUavBeforeRead = true;
    upJob0.options.knownSource = ScarlettIndirectClampPass::KnownBufferInfo{
        256ull, uploadArgs->GetGPUVirtualAddress(), false, true, true};

    CHECK_HR(pass.OpenLiveBatch(
        h.directList.Get(), scratch, kUploadEpoch, kGen, kTid, nullptr, 0u, upJob0));
    CHECK(scratch.HasOpenLiveBatch());
    CHECK(scratch.IsLiveBatchGpuImmutableInputsOnly());

    // InvalidateMutableCachedWindows must preserve a GPU-immutable UPLOAD live batch.
    scratch.InvalidateMutableCachedWindows();
    CHECK(scratch.HasOpenLiveBatch());
    CHECK(scratch.IsLiveBatchGpuImmutableInputsOnly());

    // Mutable DEFAULT buffer must be rejected against an open UPLOAD live batch.
    {
        ScarlettIndirectClampPass::BatchJob badMut = upJob0;
        badMut.source = mutableArgs.Get();
        badMut.options.dstArgsOffsetBytes = 12ull;
        badMut.options.knownSource = ScarlettIndirectClampPass::KnownBufferInfo{
            mutableArgs->GetDesc().Width, mutableArgs->GetGPUVirtualAddress(), true, false, true};
        CHECK(!scratch.CanAppendToLiveBatch(kUploadEpoch, kGen, kTid, badMut));
    }

    UINT64 dst1 = 0ull;
    CHECK(scratch.TryReserveRange(12u, dst1));
    ScarlettIndirectClampPass::BatchJob upJob1 = upJob0;
    upJob1.options.srcArgsOffsetBytes = 12ull;
    upJob1.options.dstArgsOffsetBytes = dst1;
    CHECK(scratch.CanAppendToLiveBatch(kUploadEpoch, kGen, kTid, upJob1));
    CHECK_HR(pass.AppendLiveBatchJob(scratch, kUploadEpoch, kGen, kTid, upJob1));
    CHECK(scratch.OpenLiveBatchJobCount() == 2u);

    // Now open a mutable DEFAULT live batch and confirm InvalidateMutableCachedWindows closes it.
    UINT64 dst2 = 0ull;
    CHECK(scratch.TryReserveRange(12u, dst2));
    ScarlettIndirectClampPass::BatchJob mutJob{};
    mutJob.source = mutableArgs.Get();
    mutJob.options.kind = IndirectArgumentKind::Dispatch;
    mutJob.options.strideBytes = 12u;
    mutJob.options.maxRecords = 1u;
    mutJob.options.srcArgsOffsetBytes = 0ull;
    mutJob.options.dstArgsOffsetBytes = dst2;
    mutJob.options.flags = ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison;
    mutJob.options.clampWideDispatchAxis = true;
    mutJob.options.syncSourceUavBeforeRead = true;
    CHECK_HR(pass.PrepareLiveBatchTable(scratch, tableRes));
    CHECK_HR(pass.OpenLiveBatch(
        h.directList.Get(), scratch, kMutableEpoch, kGen, kTid, nullptr, 0u, mutJob));
    CHECK(scratch.HasOpenLiveBatch());
    CHECK(!scratch.IsLiveBatchGpuImmutableInputsOnly());
    scratch.InvalidateMutableCachedWindows();
    CHECK(!scratch.HasOpenLiveBatch());

    // Follow up with a single-record clamp to verify deferred budget UAV barrier chaining.
    UINT64 dst3 = 0ull;
    CHECK(scratch.TryReserveRange(12u, dst3));
    auto singleOpts = mutJob.options;
    singleOpts.dstArgsOffsetBytes = dst3;
    CHECK_HR(pass.Record(h.directList.Get(), scratch, mutableArgs.Get(), nullptr, singleOpts));

    pass.FinalizeListToCommon(h.directList.Get(), scratch);
    h.ExecuteDirectAndWait();

    const auto out = h.ReadbackDwords(scratch.Arguments(), 12u);
    CHECK(out[0] == 8u && out[1] == 1u && out[2] == 1u);
    CHECK(out[3] == 16u && out[4] == 2u && out[5] == 1u);
    CHECK(out[6] == 4u && out[7] == 1u && out[8] == 1u);
    CHECK(out[9] == 4u && out[10] == 1u && out[11] == 1u);
    // Work = (8 + 32 + 4 + 4) * 64 = 3072.
    CHECK(h.ReadbackDwords(scratch.Budget(), 1u)[0] == 3072u);

    h.AssertNoDebugMessages("TestGpuImmutableUploadLiveBatchAndDeferredBudget");
    std::printf("[PASS] TestGpuImmutableUploadLiveBatchAndDeferredBudget\n");
}

} // namespace

int main()
{
    TestHarness harness;
    harness.Init();

    ScarlettIndirectClampPass pass(harness.device.Get());
    CHECK_HR(pass.PrewarmPipeline());
    CHECK_HR(pass.PrewarmBatchPipeline());
    harness.AssertNoDebugMessages("PrewarmPipeline");

    TestValidRecordsAndPrefixes(harness, pass);
    TestPoisonIsolationAndStrictStop(harness, pass);
    TestCountBufferClamping(harness, pass);
    TestBudgetExhaustionAndNoWraparound(harness, pass);
    TestRealExecuteIndirectAndPooling(harness, pass);
    TestMultiGroupScatterAndOffsets(harness, pass);
    TestValidationErrors(harness, pass);
    TestBatchParityAllKindsAndOptions(harness, pass);
    TestBatchStrictOrderNoReorder(harness, pass);
    TestBoundedGroupsSplittingAndNoReorder(harness, pass);
    TestBatchRealExecuteIndirectAndComputeQueue(harness, pass);
    TestBatchValidationAndFailClosed(harness, pass);
    TestLiveBatchOpenAppendAndBarrierSplit(harness, pass);
    TestSingleRecordFastPathAndKnownBufferInfo(harness, pass);
    TestGpuImmutableUploadLiveBatchAndDeferredBudget(harness, pass);

    std::printf("ALL translated_indirect_clamp_test TESTS PASSED!\n");
    return 0;
}
