#include "translated/translated_indirect_clamp.h"

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;
using pc_compat::IndirectArgumentKind;
using pc_compat::ScarlettIndirectClampPass;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (false)

static HRESULT MakeBuffer(ID3D12Device* device, D3D12_HEAP_TYPE type,
                          D3D12_RESOURCE_STATES state, UINT64 size,
                          ID3D12Resource** out)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                            state, nullptr, IID_PPV_ARGS(out));
}

int main()
{
    const HMODULE dll = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = dll ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(dll, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    CHECK(create && SUCCEEDED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))));
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC qd{};
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))));
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                             nullptr, IID_PPV_ARGS(list.GetAddressOf()))));

    // Three 24-byte Xbox records. The second exceeds the old group budget.
    // The third carries a DispatchX flag after the three dimensions.
    constexpr UINT stride = 24u;
    const UINT input[]{0xdeadbeefu, 0xffffffffu, 2u, 3u, 4u, 0xfeedfaceu,
                       0xcafebabeu, 0xffffffffu, 1024u, 1025u, 1u, 0xfeedfaceu,
                       0xabcdabcdu, 0xffffffffu, 65u, 9u, 1u, 0x20u};
    ComPtr<ID3D12Resource> upload, source, count, readback;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(input), upload.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COPY_DEST, sizeof(input), source.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(UINT), count.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_STATE_COPY_DEST, 1024u, readback.GetAddressOf())));
    D3D12_RANGE noRead{0, 0};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(upload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, input, sizeof(input));
    upload->Unmap(0, nullptr);
    list->CopyBufferRegion(source.Get(), 0u, upload.Get(), 0u, sizeof(input));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1, &barrier);
    CHECK(SUCCEEDED(count->Map(0, &noRead, &cpu)));
    const UINT actualCount = 2u;
    std::memcpy(cpu, &actualCount, sizeof(actualCount));
    count->Unmap(0, nullptr);

    ScarlettIndirectClampPass pass(device.Get());
    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, scratch)));
    CHECK(SUCCEEDED(pass.BeginList(scratch, 1u)));

    ScarlettIndirectClampPass::Options single{};
    single.kind = IndirectArgumentKind::Dispatch;
    single.strideBytes = stride;
    single.payloadOffsetBytes = 8u;
    single.maxRecords = 1u;
    single.syncSourceUavBeforeRead = true;
    CHECK(SUCCEEDED(pass.Record(list.Get(), scratch, source.Get(), nullptr, single)));

    // DispatchL2 takes USE_THREAD_DIMENSIONS from the signature. Its record
    // has no flags word, even when the stride includes trailing padding.
    auto dispatchL2 = single;
    dispatchL2.srcArgsOffsetBytes = 2u * stride;
    dispatchL2.dstArgsOffsetBytes = 32u;
    dispatchL2.dispatchFlags = 0x20u;
    dispatchL2.threadGroupSize = {16u, 8u, 1u};
    CHECK(SUCCEEDED(pass.Record(list.Get(), scratch, source.Get(), nullptr, dispatchL2)));

    auto multi = single;
    multi.maxRecords = 3u;
    multi.dstArgsOffsetBytes = 64u;
    multi.flags |= ScarlettIndirectClampPass::kFlagHasCountBuffer;
    multi.writeCountToScratch = true;
    CHECK(SUCCEEDED(pass.Record(list.Get(), scratch, source.Get(), count.Get(), multi)));

    auto countedChunk = multi;
    countedChunk.maxRecords = 1u;
    countedChunk.countRecordBase = 1u;
    countedChunk.srcArgsOffsetBytes = stride;
    countedChunk.dstArgsOffsetBytes = 224u;
    CHECK(SUCCEEDED(pass.Record(list.Get(), scratch, source.Get(), count.Get(), countedChunk)));

    ScarlettIndirectClampPass::BatchJob first{};
    first.source = source.Get();
    first.options = single;
    first.options.srcArgsOffsetBytes = stride;
    first.options.dstArgsOffsetBytes = 160u;
    const UINT thread = GetCurrentThreadId();
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), scratch, 1u, 1u, thread,
                                       nullptr, 0u, first)));
    auto second = first;
    second.options.srcArgsOffsetBytes = 2u * stride;
    second.options.dstArgsOffsetBytes = 192u;
    second.options.flags |= ScarlettIndirectClampPass::kFlagXboxDispatchX;
    second.options.threadGroupSize = {8u, 4u, 1u};
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(scratch, 1u, 1u, thread, second)));
    scratch.CloseLiveBatch();

    // Replay a sequence of single-record graphics conversions, then change
    // the source through a GPU copy. The next conversion must observe that
    // producer, while earlier scratch records retain their original values.
    constexpr UINT drawCount = 12u;
    constexpr UINT drawStride = 16u;
    constexpr UINT drawBase = 256u;
    constexpr UINT revisedOffset = drawBase + drawCount * drawStride;
    constexpr UINT indexedOffset = revisedOffset + drawStride;
    std::array<UINT, drawCount * 4u + 4u + 5u> draws{};
    for (UINT i = 0; i < drawCount; ++i) {
        draws[i * 4u] = 3u + i;
        draws[i * 4u + 1u] = i + 1u;
        draws[i * 4u + 2u] = 17u + i * 2u;
        draws[i * 4u + 3u] = 40u + i;
    }
    constexpr UINT revised[]{99u, 2u, 31u, 7u};
    constexpr UINT indexed[]{6u, 3u, 11u, 0xfffffffdu, 8u};
    std::memcpy(draws.data() + drawCount * 4u, revised, sizeof(revised));
    std::memcpy(draws.data() + drawCount * 4u + 4u, indexed, sizeof(indexed));
    ComPtr<ID3D12Resource> drawUpload, drawSource;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(draws), drawUpload.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COPY_DEST, sizeof(draws), drawSource.GetAddressOf())));
    CHECK(SUCCEEDED(drawUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, draws.data(), sizeof(draws));
    drawUpload->Unmap(0, nullptr);
    list->CopyBufferRegion(drawSource.Get(), 0, drawUpload.Get(), 0, sizeof(draws));
    barrier.Transition = {drawSource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1, &barrier);

    ScarlettIndirectClampPass::BatchJob draw{};
    draw.source = drawSource.Get();
    draw.options.kind = IndirectArgumentKind::DrawInstanced;
    draw.options.strideBytes = drawStride;
    draw.options.maxRecords = 1;
    draw.options.syncSourceUavBeforeRead = true;
    draw.options.dstArgsOffsetBytes = drawBase;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), scratch, 2u, 1u, thread, nullptr, 0, draw)));
    for (UINT i = 1; i < drawCount; ++i) {
        draw.options.srcArgsOffsetBytes = i * drawStride;
        draw.options.dstArgsOffsetBytes = drawBase + i * drawStride;
        CHECK(SUCCEEDED(pass.AppendLiveBatchJob(scratch, 2u, 1u, thread, draw)));
    }
    scratch.CloseLiveBatch();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(drawSource.Get(), 0, drawUpload.Get(), drawCount * drawStride, sizeof(revised));
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &barrier);
    draw.options.srcArgsOffsetBytes = 0;
    draw.options.dstArgsOffsetBytes = revisedOffset;
    CHECK(SUCCEEDED(pass.Record(list.Get(), scratch, drawSource.Get(), nullptr, draw.options)));

    draw.options.kind = IndirectArgumentKind::DrawIndexed;
    draw.options.strideBytes = sizeof(indexed);
    draw.options.srcArgsOffsetBytes = drawCount * drawStride + sizeof(revised);
    draw.options.dstArgsOffsetBytes = indexedOffset;
    CHECK(SUCCEEDED(pass.Record(list.Get(), scratch, drawSource.Get(), nullptr, draw.options)));

    barrier.Transition.pResource = scratch.Arguments();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback.Get(), 0u, scratch.Arguments(), 0u, 1024u);
    CHECK(SUCCEEDED(list->Close()));
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
    CHECK(SUCCEEDED(queue->Signal(fence.Get(), 1u)));
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(event);
    CHECK(SUCCEEDED(fence->SetEventOnCompletion(1u, event)));
    const DWORD wait = WaitForSingleObject(event, 30000u);
    CloseHandle(event);
    CHECK(wait == WAIT_OBJECT_0 && fence->GetCompletedValue() == 1u);
    CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));

    const D3D12_RANGE readRange{0, 1024u};
    CHECK(SUCCEEDED(readback->Map(0, &readRange, &cpu)));
    const auto* words = static_cast<const UINT*>(cpu);
    const auto matches = [words](UINT offset, UINT x, UINT y, UINT z) {
        const UINT expected[]{x, y, z, 0u, 0u, 0u};
        return std::memcmp(words + offset / sizeof(UINT), expected, sizeof(expected)) == 0;
    };
    CHECK(matches(0u, 2u, 3u, 4u));
    CHECK(matches(32u, 5u, 2u, 1u));
    CHECK(matches(64u, 2u, 3u, 4u));
    CHECK(matches(64u + stride, 1024u, 1025u, 1u));
    CHECK(matches(64u + 2u * stride, 0u, 0u, 0u));
    CHECK(words[(64u + 3u * stride) / sizeof(UINT)] == actualCount);
    CHECK(matches(160u, 1024u, 1025u, 1u));
    CHECK(matches(192u, 9u, 3u, 1u));
    CHECK(matches(224u, 1024u, 1025u, 1u));
    CHECK(words[(224u + stride) / sizeof(UINT)] == 1u);
    CHECK(std::memcmp(words + drawBase / sizeof(UINT), draws.data(), drawCount * drawStride) == 0);
    CHECK(std::memcmp(words + revisedOffset / sizeof(UINT), revised, sizeof(revised)) == 0);
    CHECK(std::memcmp(words + indexedOffset / sizeof(UINT), indexed, sizeof(indexed)) == 0);
    readback->Unmap(0, &noRead);
    std::puts("PASS: 12 Graphics Indirect records, intervening GPU producer and signed indexed base vertex");
    std::puts("PASS: GPU-written indirect payloads, large group counts, counted chunks and DispatchX flags");
    return 0;
}
