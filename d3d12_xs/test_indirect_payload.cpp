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

    // Three 24-byte Xbox records. The second exceeds the protected group budget.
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
        D3D12_RESOURCE_STATE_COPY_DEST, 16384u, readback.GetAddressOf())));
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
    std::array<UINT, drawCount * 4u + 4u + 5u + 6u> draws{};
    for (UINT i = 0; i < drawCount; ++i) {
        draws[i * 4u] = 3u + i;
        draws[i * 4u + 1u] = i + 1u;
        draws[i * 4u + 2u] = 17u + i * 2u;
        draws[i * 4u + 3u] = 40u + i;
    }
    constexpr UINT revised[]{99u, 2u, 31u, 7u};
    constexpr UINT indexed[]{6u, 3u, 11u, 0xfffffffdu, 8u};
    constexpr UINT rejectedIndexed[]{1u << 23, 2u, 13u, 0xfffffffbu, 9u, 0x43210000u};
    constexpr UINT rejectedIndexedOffset = indexedOffset + sizeof(indexed);
    std::memcpy(draws.data() + drawCount * 4u, revised, sizeof(revised));
    std::memcpy(draws.data() + drawCount * 4u + 4u, indexed, sizeof(indexed));
    std::memcpy(draws.data() + drawCount * 4u + 4u + 5u, rejectedIndexed, sizeof(rejectedIndexed));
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
    draw.options.strideBytes = sizeof(rejectedIndexed);
    draw.options.srcArgsOffsetBytes += sizeof(indexed);
    draw.options.dstArgsOffsetBytes = rejectedIndexedOffset;
    CHECK(SUCCEEDED(pass.Record(list.Get(), scratch, drawSource.Get(), nullptr, draw.options)));

    // Exercise the budget independently of the small valid payloads above.
    // Only convert parameters here; never actually launch the huge work.
    constexpr UINT guardInput[]{
        1u << 22, UINT_MAX, 5u, 9u,  // instance count clamps to 16: cost 2^26
        1u << 23, 1u, 7u, 11u,      // invalid vertex count, with valid start fields
        65536u, 1u, 1u, 0u,         // invalid mesh axis
        1024u, 1024u, 1u, 0u,        // compute cost 2^26
        3u, 1u, 4u, 5u,             // rejected once recording budget is full
    };
    ComPtr<ID3D12Resource> guardUpload;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(guardInput), guardUpload.GetAddressOf())));
    CHECK(SUCCEEDED(guardUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, guardInput, sizeof(guardInput));
    guardUpload->Unmap(0, nullptr);
    ScarlettIndirectClampPass::ListScratch guard, grown;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, guard)));
    CHECK(SUCCEEDED(pass.AcquireListScratch(8192u, grown)));
    CHECK(SUCCEEDED(pass.BeginList(guard, 2u)));
    ScarlettIndirectClampPass::Options guarded{};
    guarded.kind = IndirectArgumentKind::DrawInstanced;
    guarded.strideBytes = 16u;
    guarded.maxRecords = 1u;
    CHECK(SUCCEEDED(pass.Record(list.Get(), guard, guardUpload.Get(), nullptr, guarded)));
    guarded.srcArgsOffsetBytes = 16u;
    guarded.dstArgsOffsetBytes = 16u;
    CHECK(SUCCEEDED(pass.Record(list.Get(), guard, guardUpload.Get(), nullptr, guarded)));
    guarded.kind = IndirectArgumentKind::DispatchMesh;
    guarded.srcArgsOffsetBytes = 32u;
    guarded.dstArgsOffsetBytes = 32u;
    CHECK(SUCCEEDED(pass.Record(list.Get(), guard, guardUpload.Get(), nullptr, guarded)));
    pass.FinalizeListToCommon(list.Get(), guard);
    CHECK(SUCCEEDED(pass.BeginList(grown, 2u)));
    auto* originalBudget = guard.Budget();
    grown.ContinueBudgetFrom(guard);
    CHECK(grown.Budget() == originalBudget);
    ScarlettIndirectClampPass::BatchJob budgetJob{};
    budgetJob.source = guardUpload.Get();
    budgetJob.options = guarded;
    budgetJob.options.kind = IndirectArgumentKind::Dispatch;
    budgetJob.options.srcArgsOffsetBytes = 48u;
    budgetJob.options.dstArgsOffsetBytes = 0u;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), grown, 3u, 2u, thread, nullptr, 0u, budgetJob)));
    grown.CloseLiveBatch();
    guarded.kind = IndirectArgumentKind::DrawInstanced;
    guarded.srcArgsOffsetBytes = 64u;
    guarded.dstArgsOffsetBytes = 16u;
    CHECK(SUCCEEDED(pass.Record(list.Get(), grown, guardUpload.Get(), nullptr, guarded)));
    pass.FinalizeListToCommon(list.Get(), grown);

    const auto copyCommon = [&](ID3D12Resource* res, UINT dst, UINT bytes) {
        D3D12_RESOURCE_BARRIER transition{};
        transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        transition.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1u, &transition);
        list->CopyBufferRegion(readback.Get(), dst, res, 0u, bytes);
        std::swap(transition.Transition.StateBefore, transition.Transition.StateAfter);
        list->ResourceBarrier(1u, &transition);
    };
    // The original scratch and its replacement must both stay live.
    copyCommon(guard.Arguments(), 512u, 48u);
    copyCommon(grown.Arguments(), 560u, 32u);
    copyCommon(grown.Budget(), 592u, 8u);
    // A new recording resets the budget even if the scratch is reused.
    CHECK(SUCCEEDED(pass.BeginList(grown, 3u)));
    guarded.dstArgsOffsetBytes = 0u;
    CHECK(SUCCEEDED(pass.Record(list.Get(), grown, guardUpload.Get(), nullptr, guarded)));
    pass.FinalizeListToCommon(list.Get(), grown);
    copyCommon(grown.Arguments(), 608u, 16u);
    copyCommon(grown.Budget(), 624u, 8u);

    // Wide compute X dispatches (1440p/4K tiled lighting), per-axis clamping,
    // zero-axis zeroing, and trailing-dword preservation for strides > 12 bytes.
    constexpr UINT wideStride = 20u;
    constexpr UINT wideRecords = 6u;
    constexpr UINT wideBytes = wideRecords * wideStride;
    constexpr UINT wideReadAt = 640u;
    constexpr UINT wideInput[]{
        67440u, 1u, 1u, 0x11223344u, 0x55667788u,    // 1440p 8x4 tile lighting passes through
        259200u, 1u, 1u, 0xaabbccddu, 0xeeff0011u,   // 4K 8x4 tile lighting passes through
        2u, 70000u, 1u, 0x13579bdfu, 0x2468ace0u,    // Y > 65535 clamps to 65535
        1048576u, 1u, 1u, 0x10203040u, 0x50607080u,  // maximum wide X passes through
        1048577u, 1u, 1u, 0xdead0001u, 0xbeef0002u,  // X above the wide range falls back
        67440u, 0u, 1u, 0x01020304u, 0x05060708u,    // zero axis zeros dispatch
    };
    ComPtr<ID3D12Resource> wideUpload;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(wideInput), wideUpload.GetAddressOf())));
    CHECK(SUCCEEDED(wideUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, wideInput, sizeof(wideInput));
    wideUpload->Unmap(0, nullptr);
    ScarlettIndirectClampPass::ListScratch wideScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, wideScratch)));
    CHECK(SUCCEEDED(pass.BeginList(wideScratch, 6u)));
    ScarlettIndirectClampPass::Options wideOpts{};
    wideOpts.kind = IndirectArgumentKind::Dispatch;
    wideOpts.strideBytes = wideStride;
    wideOpts.maxRecords = wideRecords;
    CHECK(SUCCEEDED(pass.Record(list.Get(), wideScratch, wideUpload.Get(), nullptr, wideOpts)));
    pass.FinalizeListToCommon(list.Get(), wideScratch);
    copyCommon(wideScratch.Arguments(), wideReadAt, wideBytes);
    copyCommon(wideScratch.Budget(), wideReadAt + wideBytes, 8u);

    // Console mesh records use X only. Adjacent DWORDs can contain stale values.
    // Exercise both source layouts with leading padding and a nonempty suffix.
    constexpr UINT meshStride = 24u;
    constexpr UINT meshInput[]{
        0x11111111u, 65535u, UINT_MAX, 9u, 0x1234u, 0x5678u,
        0x22222222u, 65536u, 1u, 1u, 0x2345u, 0x6789u,
        0x33333333u, 7u, UINT_MAX, UINT_MAX, 0x3456u, 0x789au,
        0x44444444u, 0u, UINT_MAX, UINT_MAX, 0x4567u, 0x89abu,
    };
    constexpr UINT meshSingleAt = wideReadAt + wideBytes + 8u;
    constexpr UINT meshBatchAt = meshSingleAt + sizeof(meshInput) + 8u;
    ComPtr<ID3D12Resource> meshUpload;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(meshInput), meshUpload.GetAddressOf())));
    CHECK(SUCCEEDED(meshUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, meshInput, sizeof(meshInput));
    meshUpload->Unmap(0, nullptr);

    for (const bool batched : {false, true}) {
        const UINT64 generation = batched ? 8u : 7u;
        CHECK(SUCCEEDED(pass.BeginList(wideScratch, generation)));
        ScarlettIndirectClampPass::BatchJob mesh{};
        mesh.source = meshUpload.Get();
        mesh.options.kind = IndirectArgumentKind::DispatchMesh;
        mesh.options.strideBytes = meshStride;
        mesh.options.payloadOffsetBytes = 4u;
        mesh.options.maxRecords = 2u;
        if (batched) {
            CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), wideScratch, 5u, generation, thread, nullptr, 0u, mesh)));
        } else {
            CHECK(SUCCEEDED(pass.Record(list.Get(), wideScratch, mesh.source, nullptr, mesh.options)));
        }
        mesh.options.srcArgsOffsetBytes = 2u * meshStride;
        mesh.options.dstArgsOffsetBytes = 2u * meshStride;
        mesh.options.flags = ScarlettIndirectClampPass::kFlagXboxMeshX;
        auto truncated = mesh;
        truncated.options.strideBytes = 16u; // After the 4-byte prefix, only a plain mesh payload fits.
        if (batched) {
            CHECK(pass.AppendLiveBatchJob(wideScratch, 5u, generation, thread, truncated) == E_INVALIDARG);
            CHECK(SUCCEEDED(pass.AppendLiveBatchJob(wideScratch, 5u, generation, thread, mesh)));
        } else {
            CHECK(pass.Record(list.Get(), wideScratch, mesh.source, nullptr, truncated.options) == E_INVALIDARG);
            CHECK(SUCCEEDED(pass.Record(list.Get(), wideScratch, mesh.source, nullptr, mesh.options)));
        }
        pass.FinalizeListToCommon(list.Get(), wideScratch);
        const UINT readAt = batched ? meshBatchAt : meshSingleAt;
        copyCommon(wideScratch.Arguments(), readAt, sizeof(meshInput));
        copyCommon(wideScratch.Budget(), readAt + sizeof(meshInput), 8u);
    }

    // A counted draw crosses both the 64-lane standalone group and the
    // 256-lane live-batch round. Saturation must not consume the unused tail,
    // overflow the total, or refuse a small record that still fits.
    constexpr UINT aggregateRecords = 321u;
    constexpr UINT aggregateActive = 319u;
    constexpr UINT aggregateCost = (1u << 22) - 1u;
    constexpr UINT aggregateBytes = aggregateRecords * 16u;
    constexpr UINT aggregateSpan = aggregateBytes + 4u;
    constexpr UINT aggregateSingleAt = 1024u;
    static_assert(meshBatchAt + sizeof(meshInput) + 8u <= aggregateSingleAt);
    constexpr UINT aggregateBatchAt = aggregateSingleAt + aggregateSpan + 8u;
    constexpr UINT aggregateReadEnd = aggregateBatchAt + aggregateSpan + 8u;
    std::array<UINT, aggregateRecords * 4u> aggregateInput{};
    for (UINT i = 0; i < aggregateRecords; ++i) {
        aggregateInput[i * 4u] = aggregateCost;
        aggregateInput[i * 4u + 1u] = 1u;
        aggregateInput[i * 4u + 2u] = i + 1u;
        aggregateInput[i * 4u + 3u] = 7u;
    }
    aggregateInput[4u] = 1u << 23; // malformed record, counted once
    aggregateInput[(aggregateActive - 1u) * 4u] = 3u;
    ComPtr<ID3D12Resource> aggregateUpload, aggregateCount;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(aggregateInput), aggregateUpload.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(UINT), aggregateCount.GetAddressOf())));
    CHECK(SUCCEEDED(aggregateUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, aggregateInput.data(), sizeof(aggregateInput));
    aggregateUpload->Unmap(0, nullptr);
    CHECK(SUCCEEDED(aggregateCount->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, &aggregateActive, sizeof(aggregateActive));
    aggregateCount->Unmap(0, nullptr);

    ScarlettIndirectClampPass::ListScratch aggregateSingle, aggregateBatch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(8192u, aggregateSingle)));
    CHECK(SUCCEEDED(pass.AcquireListScratch(8192u, aggregateBatch)));
    CHECK(SUCCEEDED(pass.BeginList(aggregateSingle, 4u)));
    CHECK(SUCCEEDED(pass.BeginList(aggregateBatch, 5u)));
    ScarlettIndirectClampPass::Options aggregate{};
    aggregate.kind = IndirectArgumentKind::DrawInstanced;
    aggregate.strideBytes = 16u;
    aggregate.maxRecords = aggregateRecords;
    aggregate.flags = ScarlettIndirectClampPass::kFlagHasCountBuffer;
    aggregate.writeCountToScratch = true;
    CHECK(SUCCEEDED(pass.Record(list.Get(), aggregateSingle,
        aggregateUpload.Get(), aggregateCount.Get(), aggregate)));
    pass.FinalizeListToCommon(list.Get(), aggregateSingle);
    copyCommon(aggregateSingle.Arguments(), aggregateSingleAt, aggregateSpan);
    copyCommon(aggregateSingle.Budget(), aggregateSingleAt + aggregateSpan, 8u);

    ScarlettIndirectClampPass::BatchJob aggregateJob{};
    aggregateJob.source = aggregateUpload.Get();
    aggregateJob.count = aggregateCount.Get();
    aggregateJob.options = aggregate;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), aggregateBatch, 4u, 5u, thread,
        nullptr, 0u, aggregateJob)));
    aggregateBatch.CloseLiveBatch();
    pass.FinalizeListToCommon(list.Get(), aggregateBatch);
    copyCommon(aggregateBatch.Arguments(), aggregateBatchAt, aggregateSpan);
    copyCommon(aggregateBatch.Budget(), aggregateBatchAt + aggregateSpan, 8u);

    barrier.Transition.pResource = scratch.Arguments();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(readback.Get(), 0u, scratch.Arguments(), 0u, 512u);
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

    const D3D12_RANGE readRange{0, aggregateReadEnd};
    CHECK(SUCCEEDED(readback->Map(0, &readRange, &cpu)));
    const auto* words = static_cast<const UINT*>(cpu);
    const auto matches = [words](UINT offset, UINT x, UINT y, UINT z, UINT trail = 0u) {
        const UINT expected[]{x, y, z, trail, 0u, 0u};
        return std::memcmp(words + offset / sizeof(UINT), expected, sizeof(expected)) == 0;
    };
    CHECK(matches(0u, 2u, 3u, 4u, 0xfeedfaceu));
    CHECK(matches(32u, 5u, 2u, 1u, 0x20u));
    CHECK(matches(64u, 2u, 3u, 4u, 0xfeedfaceu));
    CHECK(matches(64u + stride, 0u, 0u, 0u, 0xfeedfaceu));
    CHECK(matches(64u + 2u * stride, 0u, 0u, 0u));
    CHECK(words[(64u + 3u * stride) / sizeof(UINT)] == actualCount);
    CHECK(matches(160u, 0u, 0u, 0u, 0xfeedfaceu));
    CHECK(matches(192u, 9u, 3u, 1u, 0x20u));
    CHECK(matches(224u, 0u, 0u, 0u, 0xfeedfaceu));
    CHECK(words[(224u + stride) / sizeof(UINT)] == 1u);
    CHECK(std::memcmp(words + drawBase / sizeof(UINT), draws.data(), drawCount * drawStride) == 0);
    CHECK(std::memcmp(words + revisedOffset / sizeof(UINT), revised, sizeof(revised)) == 0);
    CHECK(std::memcmp(words + indexedOffset / sizeof(UINT), indexed, sizeof(indexed)) == 0);
    const UINT expectedRejectedIndexed[]{0u, 0u, 13u, 0xfffffffbu, 9u, 0x43210000u};
    CHECK(std::memcmp(words + rejectedIndexedOffset / 4u, expectedRejectedIndexed, sizeof(expectedRejectedIndexed)) == 0);
    const UINT expectedGuard[]{1u << 22, 16u, 5u, 9u, 0u, 0u, 7u, 11u, 0u, 0u, 0u, 0u};
    const UINT expectedGrown[]{1024u, 1024u, 1u, 0u, 0u, 0u, 4u, 5u};
    const UINT expectedReset[]{3u, 1u, 4u, 5u};
    CHECK(std::memcmp(words + 512u / 4u, expectedGuard, sizeof(expectedGuard)) == 0);
    CHECK(std::memcmp(words + 560u / 4u, expectedGrown, sizeof(expectedGrown)) == 0);
    CHECK(words[592u / 4u] == (1u << 27) && words[596u / 4u] == 4u);
    CHECK(std::memcmp(words + 608u / 4u, expectedReset, sizeof(expectedReset)) == 0);
    CHECK(words[624u / 4u] == 3u && words[628u / 4u] == 0u);
    const UINT expectedWide[]{
        67440u, 1u, 1u, 0x11223344u, 0x55667788u,
        259200u, 1u, 1u, 0xaabbccddu, 0xeeff0011u,
        2u, 65535u, 1u, 0x13579bdfu, 0x2468ace0u,
        1048576u, 1u, 1u, 0x10203040u, 0x50607080u,
        65535u, 1u, 1u, 0xdead0001u, 0xbeef0002u,
        0u, 0u, 0u, 0x01020304u, 0x05060708u,
    };
    CHECK(std::memcmp(words + wideReadAt / 4u, expectedWide, sizeof(expectedWide)) == 0);
    const UINT expectedWideCost = (67440u + 259200u + 131070u + 1048576u + 65535u) * 64u;
    CHECK(words[(wideReadAt + wideBytes) / 4u] == expectedWideCost &&
          words[(wideReadAt + wideBytes + 4u) / 4u] == 2u);
    const UINT expectedMesh[]{
        65535u, 1u, 1u, 0x1234u, 0x5678u, 0u,
        0u, 0u, 0u, 0x2345u, 0x6789u, 0u,
        7u, 1u, 1u, 0x3456u, 0x789au, 0u,
        0u, 1u, 1u, 0x4567u, 0x89abu, 0u,
    };
    for (const UINT start : {meshSingleAt, meshBatchAt}) {
        CHECK(std::memcmp(words + start / 4u, expectedMesh, sizeof(expectedMesh)) == 0);
        CHECK(words[(start + sizeof(meshInput)) / 4u] == (65535u + 7u) * 128u);
        CHECK(words[(start + sizeof(meshInput) + 4u) / 4u] == 1u);
    }
    for (const UINT start : {aggregateSingleAt, aggregateBatchAt}) {
        UINT admittedLarge = 0u;
        const UINT zeros[4]{};
        for (UINT i = 0; i < aggregateRecords; ++i) {
            const UINT* actual = words + start / 4u + i * 4u;
            const UINT* expected = aggregateInput.data() + i * 4u;
            if (i >= aggregateActive) {
                CHECK(std::memcmp(actual, zeros, sizeof(zeros)) == 0);
                continue;
            }
            CHECK(actual[2] == expected[2] && actual[3] == expected[3]);
            const bool suppressed = actual[0] == 0u && actual[1] == 0u;
            if (i == 1u) {
                CHECK(suppressed);
            } else if (i == aggregateActive - 1u) {
                CHECK(std::memcmp(actual, expected, sizeof(zeros)) == 0);
            } else if (!suppressed) {
                CHECK(std::memcmp(actual, expected, sizeof(zeros)) == 0);
                ++admittedLarge;
            }
        }
        // Cross-group admission order is unspecified; the sum is exact.
        CHECK(admittedLarge == 32u);
        CHECK(words[(start + aggregateBytes) / 4u] == aggregateActive);
        CHECK(words[(start + aggregateSpan) / 4u] == 32u * aggregateCost + 3u);
        CHECK(words[(start + aggregateSpan + 4u) / 4u] == aggregateActive - 33u);
    }
    readback->Unmap(0, &noRead);
    std::puts("PASS: console mesh record layouts, single/batch parity and wide-X fallback");
    std::puts("PASS: grouped GPU admission across standalone groups and batch rounds; exact counted tail and saturation");
    std::puts("PASS: per-record and cumulative GPU budget, scratch growth and recording reset");
    std::puts("PASS: 12 Graphics Indirect records, intervening GPU producer and signed indexed base vertex");
    std::puts("PASS: GPU-written indirect payloads, large group counts, counted chunks and DispatchX flags");
    return 0;
}
