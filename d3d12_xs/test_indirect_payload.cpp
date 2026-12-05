#include "translated/translated_indirect_clamp.h"
#include "translated/compute_resource_access.h"
#include "translated/graphics_resource_access.h"
#include "core/binding/root_buffer_range.h"
#include "core/translated_gfx/direct_bindless_shadow_sync.h"
#include "core/translated_gfx/gbuffer_pipeline_diag.h"
#include "scarlett_gpu_written_tracker.h"

#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <string>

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

static int TestPhase16DirectBindlessShadowSyncContracts(ID3D12Device* device, ID3D12CommandQueue* directQueue)
{
    namespace detail = pc_compat::d3d12_internal::translated_gfx_detail;

    // 1. Source epoch policy: non-UAV static buffers ignore direct-bindless UAV
    //    epochs while ALLOW_UNORDERED_ACCESS buffers invalidate on both known
    //    per-resource writes and direct-bindless buffer UAV writes.
    {
        const uint64_t staticEp0 = detail::ComputeDirectBindlessShadowSourceEpoch(false, 7ull, 1ull);
        const uint64_t staticEp1 = detail::ComputeDirectBindlessShadowSourceEpoch(false, 7ull, 99ull);
        const uint64_t staticEp2 = detail::ComputeDirectBindlessShadowSourceEpoch(false, 8ull, 99ull);
        CHECK(staticEp0 == staticEp1);
        CHECK(staticEp2 != staticEp1);

        const uint64_t dynEp0 = detail::ComputeDirectBindlessShadowSourceEpoch(true, 7ull, 1ull);
        const uint64_t dynEp1 = detail::ComputeDirectBindlessShadowSourceEpoch(true, 7ull, 2ull);
        const uint64_t dynEp2 = detail::ComputeDirectBindlessShadowSourceEpoch(true, 8ull, 2ull);
        CHECK(dynEp1 != dynEp0);
        CHECK(dynEp2 != dynEp1);

        // Phase 20: selective per-source dirty tracking on ListWriteState deduplicates
        // repeated writes to the same source and falls back to full scan on overflow.
        detail::direct_bindless_shadow_detail::ListWriteState st{};
        auto* const fakeSrcA = reinterpret_cast<const ID3D12Resource*>(static_cast<uintptr_t>(0x10000u));
        auto* const fakeSrcB = reinterpret_cast<const ID3D12Resource*>(static_cast<uintptr_t>(0x20000u));
        detail::direct_bindless_shadow_detail::RecordDirtyKnownSource(st, fakeSrcA);
        detail::direct_bindless_shadow_detail::RecordDirtyKnownSource(st, fakeSrcA);
        CHECK(st.dirtyKnownCount == 1u && !st.dirtyKnownOverflow);
        CHECK(detail::direct_bindless_shadow_detail::IsDirtyKnownSource(st, fakeSrcA));
        CHECK(!detail::direct_bindless_shadow_detail::IsDirtyKnownSource(st, fakeSrcB));
        for (size_t i = 0u; i < detail::direct_bindless_shadow_detail::kDirtyKnownSrcCap; ++i) {
            auto* const r = reinterpret_cast<const ID3D12Resource*>(static_cast<uintptr_t>(0x30000u + i * 0x100u));
            detail::direct_bindless_shadow_detail::RecordDirtyKnownSource(st, r);
        }
        CHECK(st.dirtyKnownOverflow);
        CHECK(detail::direct_bindless_shadow_detail::IsDirtyKnownSource(st, fakeSrcB));

        const auto& epochs = detail::GetDirectBindlessShadowSyncEpochs();
        const uint64_t k0 = epochs.knownBufWriteEpoch.load(std::memory_order_acquire);
        const uint64_t d0 = epochs.directBufUavWriteEpoch.load(std::memory_order_acquire);
        const uint64_t m0 = epochs.heapMaterializedEpoch.load(std::memory_order_acquire);
        detail::NoteDirectBindlessKnownBufWrite();
        detail::NoteDirectBindlessBufUavWrite();
        detail::NoteDirectBindlessShadowHeapMaterialized();
        CHECK(epochs.knownBufWriteEpoch.load(std::memory_order_acquire) == k0 + 1ull);
        CHECK(epochs.directBufUavWriteEpoch.load(std::memory_order_acquire) == d0 + 1ull);
        CHECK(epochs.heapMaterializedEpoch.load(std::memory_order_acquire) == m0 + 1ull);

        // Phase 18 per-list epoch isolation and once-per-list UMA prologue refresh state.
        auto& tls = detail::direct_bindless_shadow_detail::GetTls();
        const void* const listA = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x18A00001u));
        const void* const listB = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x18B00002u));
        auto* const trackedSrc = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x18C00003u));
        auto* const untrackedSrc = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x18D00004u));
        auto* const fakeShadow = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x18E00005u));
        const auto savedListKey = tls.snapshot.listKey;
        const auto savedRecGen = tls.snapshot.recGen;
        const auto savedViewHeap = tls.snapshot.viewHeap;
        const auto savedUniqueSrc = tls.snapshot.uniqueSrcResources;
        tls.snapshot.listKey = listA;
        tls.snapshot.recGen = 1ull;
        tls.snapshot.viewHeap = reinterpret_cast<const ID3D12DescriptorHeap*>(static_cast<uintptr_t>(0x18F00006u));
        tls.snapshot.uniqueSrcResources = {trackedSrc};

        const uint64_t aKnown0 = detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localKnownEp;
        const uint64_t aUav0 = detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localDirUavEp;
        const uint64_t bKnown0 = detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listB, 1ull).localKnownEp;
        const uint64_t bUav0 = detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listB, 1ull).localDirUavEp;

        // Writing an untracked resource does not advance listA's localKnownEp.
        detail::NoteListDirectBindlessKnownBufWrites(listA, 1ull, &untrackedSrc, 1u);
        CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localKnownEp == aKnown0);
        // Writing a tracked shadow source advances listA only (listB unaffected).
        detail::NoteListDirectBindlessKnownBufWrites(listA, 1ull, &trackedSrc, 1u);
        CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localKnownEp == aKnown0 + 1ull);
        CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listB, 1ull).localKnownEp == bKnown0);
        // Direct UAV write advances listA's localDirUavEp only (listB unaffected).
        detail::NoteListDirectBindlessBufUavWrite(listA, 1ull);
        CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localDirUavEp == aUav0 + 1ull);
        CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listB, 1ull).localDirUavEp == bUav0);

        // Phase 21 cross-list visibility: globally tracked shadow sources bump
        // knownBufWriteEpoch (even when a writer's TLS snapshot is stale or
        // bound to another list), while untracked sources incur zero global
        // bumps; unknown direct-bindless UAV writes bump directBufUavWriteEpoch
        // only once a UAV-writable shadow exists process-wide.
        {
            auto& mutEpochs = detail::GetDirectBindlessShadowSyncEpochs();
            std::array<uint64_t, detail::DirectBindlessShadowSyncEpochs::kTrackedSourceWords> savedMask{};
            for (size_t w = 0u; w < savedMask.size(); ++w) {
                savedMask[w] = mutEpochs.trackedSourceMask[w].exchange(0ull, std::memory_order_acq_rel);
            }
            const uint32_t savedHasUav = mutEpochs.hasAnyUavWritableShadow.exchange(0u, std::memory_order_acq_rel);

            const uint64_t gk0 = mutEpochs.knownBufWriteEpoch.load(std::memory_order_acquire);
            const uint64_t gd0 = mutEpochs.directBufUavWriteEpoch.load(std::memory_order_acquire);
            detail::NoteListDirectBindlessKnownBufWrites(listA, 1ull, &untrackedSrc, 1u);
            CHECK(mutEpochs.knownBufWriteEpoch.load(std::memory_order_acquire) == gk0);
            detail::NoteListDirectBindlessBufUavWrite(listA, 1ull);
            CHECK(mutEpochs.directBufUavWriteEpoch.load(std::memory_order_acquire) == gd0);

            detail::direct_bindless_shadow_detail::MarkSourceTrackedGlobally(mutEpochs, trackedSrc);
            CHECK(detail::direct_bindless_shadow_detail::MayTrackSourceGlobally(mutEpochs, trackedSrc));
            // Simulate a stale local snapshot on listA that does not list trackedSrc.
            tls.snapshot.uniqueSrcResources.clear();
            const uint64_t aKnownPre = detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localKnownEp;
            detail::NoteListDirectBindlessKnownBufWrites(listA, 1ull, &trackedSrc, 1u);
            CHECK(mutEpochs.knownBufWriteEpoch.load(std::memory_order_acquire) == gk0 + 1ull);
            CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localKnownEp == aKnownPre + 1ull);
            CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listB, 1ull).localKnownEp == bKnown0);

            mutEpochs.hasAnyUavWritableShadow.store(1u, std::memory_order_release);
            const uint64_t aUavPre = detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localDirUavEp;
            detail::NoteListDirectBindlessBufUavWrite(listA, 1ull);
            CHECK(mutEpochs.directBufUavWriteEpoch.load(std::memory_order_acquire) == gd0 + 1ull);
            CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listA, 1ull).localDirUavEp == aUavPre + 1ull);
            CHECK(detail::direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listB, 1ull).localDirUavEp == bUav0);

            mutEpochs.hasAnyUavWritableShadow.store(savedHasUav, std::memory_order_release);
            for (size_t w = 0u; w < savedMask.size(); ++w) {
                mutEpochs.trackedSourceMask[w].store(savedMask[w], std::memory_order_release);
            }
            tls.snapshot.uniqueSrcResources = {trackedSrc};
        }

        // Once-per-list UMA prologue refresh sticky bit survives epoch change.
        detail::direct_bindless_shadow_detail::RecordCleanDirectShadow(
            tls, listA, 1ull, fakeShadow, trackedSrc, 16ull, 48ull, 100ull, /*umaRefreshed=*/true);
        bool alreadyUma = false;
        CHECK(detail::direct_bindless_shadow_detail::QueryCleanDirectShadow(
            tls, listA, 1ull, fakeShadow, trackedSrc, 16ull, 48ull, 100ull, alreadyUma));
        CHECK(alreadyUma);
        alreadyUma = false;
        CHECK(!detail::direct_bindless_shadow_detail::QueryCleanDirectShadow(
            tls, listA, 1ull, fakeShadow, trackedSrc, 16ull, 48ull, 101ull, alreadyUma));
        CHECK(alreadyUma);

        tls.snapshot.listKey = savedListKey;
        tls.snapshot.recGen = savedRecGen;
        tls.snapshot.viewHeap = savedViewHeap;
        tls.snapshot.uniqueSrcResources = savedUniqueSrc;

        // Phase 19 ShadowMetaCache hit/miss and directMirrorEp invalidation.
        detail::direct_bindless_shadow_detail::StoreShadowMetaCache(
            tls, fakeShadow, trackedSrc, 77ull, 4096ull, 1048576ull, false, true);
        const auto* metaHit = detail::direct_bindless_shadow_detail::LookupShadowMetaCache(
            tls, fakeShadow, trackedSrc, 77ull);
        CHECK(metaHit != nullptr);
        CHECK(metaHit->shadowWidth == 4096ull);
        CHECK(metaHit->srcWidth == 1048576ull);
        CHECK(!metaHit->uploadSource);
        CHECK(metaHit->srcCanBeUavWritten);
        CHECK(detail::direct_bindless_shadow_detail::LookupShadowMetaCache(
            tls, fakeShadow, trackedSrc, 78ull) == nullptr);

        // Phase 23: MergeCachedReadOnlyShadow expands copyBytes to the max span when
        // multiple slots share a bucket-aligned shadow buffer at the same (src, offset),
        // and never drops entries with distinct (src, offset).
        {
            using CachedShadow = detail::direct_bindless_shadow_detail::CachedReadOnlyShadow;
            std::vector<CachedShadow> merged;
            const CachedShadow smallSpan{fakeShadow, trackedSrc, 16ull, 12ull, false, true};
            const CachedShadow largeSpan{fakeShadow, trackedSrc, 16ull, 48ull, false, true};
            const CachedShadow diffOffset{fakeShadow, trackedSrc, 80ull, 24ull, false, true};
            CHECK(!detail::direct_bindless_shadow_detail::MergeCachedReadOnlyShadow(merged, smallSpan));
            merged.push_back(smallSpan);
            CHECK(detail::direct_bindless_shadow_detail::MergeCachedReadOnlyShadow(merged, largeSpan));
            CHECK(merged.size() == 1u);
            CHECK(merged[0].copyBytes == 48ull);
            CHECK(!detail::direct_bindless_shadow_detail::MergeCachedReadOnlyShadow(merged, diffOffset));
            merged.push_back(diffOffset);
            CHECK(merged.size() == 2u);
        }
    }

    // 2. Real GPU batched unaligned shadow copy (+16B and +80B slices sharing the
    //    same DEFAULT ALLOW_UNORDERED_ACCESS source arena) using
    //    RecordBatchedReadOnlyBufferShadowCopies with a global UAV barrier and
    //    deduplicated source transition.
    {
        ComPtr<ID3D12Resource> uploadSrc;
        ComPtr<ID3D12Resource> gpuSkinArena;
        ComPtr<ID3D12Resource> shadowBufA;
        ComPtr<ID3D12Resource> shadowBufB;
        ComPtr<ID3D12Resource> readbackBuf;
        CHECK(SUCCEEDED(MakeBuffer(device, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ, 256ull, &uploadSrc)));
        {
            D3D12_HEAP_PROPERTIES defHeap{};
            defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
            defHeap.CreationNodeMask = 1u;
            defHeap.VisibleNodeMask = 1u;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = 256ull;
            desc.Height = 1u;
            desc.DepthOrArraySize = 1u;
            desc.MipLevels = 1u;
            desc.SampleDesc.Count = 1u;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            CHECK(SUCCEEDED(device->CreateCommittedResource(
                &defHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&gpuSkinArena))));
            desc.Width = 48ull;
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            CHECK(SUCCEEDED(device->CreateCommittedResource(
                &defHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&shadowBufA))));
            CHECK(SUCCEEDED(device->CreateCommittedResource(
                &defHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&shadowBufB))));
        }
        CHECK(SUCCEEDED(MakeBuffer(device, D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST, 96ull, &readbackBuf)));

        void* mapped = nullptr;
        CHECK(SUCCEEDED(uploadSrc->Map(0u, nullptr, &mapped)) && mapped != nullptr);
        std::memset(mapped, 0, 256u);
        const std::array<UINT32, 12> expectedVertsA = {
            0x3F800000u, 0x40000000u, 0x40400000u,
            0x40800000u, 0x40A00000u, 0x40C00000u,
            0x40E00000u, 0x41000000u, 0x41100000u,
            0x41200000u, 0x41300000u, 0x41400000u,
        };
        const std::array<UINT32, 12> expectedVertsB = {
            0x41500000u, 0x41600000u, 0x41700000u,
            0x41800000u, 0x41880000u, 0x41900000u,
            0x41980000u, 0x41A00000u, 0x41A80000u,
            0x41B00000u, 0x41B80000u, 0x41C00000u,
        };
        std::memcpy(static_cast<uint8_t*>(mapped) + 16u, expectedVertsA.data(), sizeof(expectedVertsA));
        std::memcpy(static_cast<uint8_t*>(mapped) + 80u, expectedVertsB.data(), sizeof(expectedVertsB));
        // Phase 23: store a non-zero stale-VRAM poison pattern at +192B to simulate
        // recycled shadow buffers from free-lists before first sync.
        std::array<UINT32, 12> stalePoison{};
        stalePoison.fill(0xDEADBEEFu);
        std::memcpy(static_cast<uint8_t*>(mapped) + 192u, stalePoison.data(), sizeof(stalePoison));
        uploadSrc->Unmap(0u, nullptr);

        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmdList;
        ComPtr<ID3D12Fence> fence;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))));
        CHECK(SUCCEEDED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cmdList))));
        CHECK(SUCCEEDED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));

        // Seed GPU-written DEFAULT UAV arena at unaligned offsets +16B and +80B,
        // and pre-poison both shadows with stale non-zero bytes to verify full overwrite.
        D3D12_RESOURCE_BARRIER seedPre[3]{};
        seedPre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        seedPre[0].Transition = {gpuSkinArena.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        seedPre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        seedPre[1].Transition = {shadowBufA.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        seedPre[2].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        seedPre[2].Transition = {shadowBufB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        cmdList->ResourceBarrier(3u, seedPre);
        cmdList->CopyBufferRegion(gpuSkinArena.Get(), 0ull, uploadSrc.Get(), 0ull, 256ull);
        cmdList->CopyBufferRegion(shadowBufA.Get(), 0ull, uploadSrc.Get(), 192ull, 48ull);
        cmdList->CopyBufferRegion(shadowBufB.Get(), 0ull, uploadSrc.Get(), 192ull, 48ull);
        D3D12_RESOURCE_BARRIER seedPost[3] = {seedPre[0], seedPre[1], seedPre[2]};
        for (auto& b : seedPost) {
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        }
        cmdList->ResourceBarrier(3u, seedPost);

        // Sync both unaligned shadows in one batched call sharing gpuSkinArena.
        const std::array<pc_compat::binding_common::PendingReadOnlyBufferShadowCopy, 2> copies = {{
            {shadowBufA.Get(), gpuSkinArena.Get(), 16ull, 48ull, D3D12_RESOURCE_STATE_COMMON},
            {shadowBufB.Get(), gpuSkinArena.Get(), 80ull, 48ull, D3D12_RESOURCE_STATE_COMMON},
        }};
        std::vector<D3D12_RESOURCE_BARRIER> preBarriers;
        std::vector<D3D12_RESOURCE_BARRIER> postBarriers;
        pc_compat::binding_common::RecordBatchedReadOnlyBufferShadowCopies(
            cmdList.Get(), copies.data(), copies.size(), /*needUavBarrier=*/true,
            preBarriers, postBarriers);
        // 1 UAV(nullptr) + 2 shadows + 1 deduplicated shared source = 4 pre, 3 post.
        CHECK(preBarriers.size() == 4u);
        CHECK(preBarriers[0].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV);
        CHECK(preBarriers[0].UAV.pResource == nullptr);
        CHECK(postBarriers.size() == 3u);

        // Read back both synced shadows to verify exact payloads.
        D3D12_RESOURCE_BARRIER rbPre[2]{};
        rbPre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        rbPre[0].Transition = {shadowBufA.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        rbPre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        rbPre[1].Transition = {shadowBufB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmdList->ResourceBarrier(2u, rbPre);
        cmdList->CopyBufferRegion(readbackBuf.Get(), 0ull, shadowBufA.Get(), 0ull, 48ull);
        cmdList->CopyBufferRegion(readbackBuf.Get(), 48ull, shadowBufB.Get(), 0ull, 48ull);
        D3D12_RESOURCE_BARRIER rbPost[2] = {rbPre[0], rbPre[1]};
        rbPost[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        rbPost[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        rbPost[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        rbPost[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmdList->ResourceBarrier(2u, rbPost);

        CHECK(SUCCEEDED(cmdList->Close()));
        ID3D12CommandList* lists[] = {cmdList.Get()};
        directQueue->ExecuteCommandLists(1u, lists);
        CHECK(SUCCEEDED(directQueue->Signal(fence.Get(), 1ull)));
        HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CHECK(ev != nullptr);
        if (fence->GetCompletedValue() < 1ull) {
            CHECK(SUCCEEDED(fence->SetEventOnCompletion(1ull, ev)));
            CHECK(::WaitForSingleObject(ev, 10000u) == WAIT_OBJECT_0);
        }
        ::CloseHandle(ev);

        void* rbMapped = nullptr;
        D3D12_RANGE readRange{0u, 96u};
        CHECK(SUCCEEDED(readbackBuf->Map(0u, &readRange, &rbMapped)) && rbMapped != nullptr);
        std::array<UINT32, 12> actualVertsA{};
        std::array<UINT32, 12> actualVertsB{};
        std::memcpy(actualVertsA.data(), rbMapped, sizeof(actualVertsA));
        std::memcpy(actualVertsB.data(), static_cast<const uint8_t*>(rbMapped) + 48u, sizeof(actualVertsB));
        D3D12_RANGE emptyWrite{0u, 0u};
        readbackBuf->Unmap(0u, &emptyWrite);
        CHECK(actualVertsA == expectedVertsA);
        CHECK(actualVertsB == expectedVertsB);
    }
    return 0;
}

static int TestPhase15RootVaAndTrackerContracts()
{
    // 1. Targeted buffer-UAV AdvanceWriteEpoch must not bump QueryAliasWriteEpoch
    //    on an unrelated read-only shadow source buffer (preserving compute cleanRo
    //    cache hits and indirect clamp batching), while still advancing the written
    //    buffer's own write epoch.
    {
        auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
        auto* const bufUav = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x15A00000u));
        auto* const roSrc = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x15B00000u));
        tracker.ForgetResource(bufUav);
        tracker.ForgetResource(roSrc);

        const UINT64 roEpoch0 = tracker.QueryAliasWriteEpoch(roSrc);
        const UINT64 uavEpoch0 = tracker.QueryWriteEpoch(bufUav);
        tracker.AdvanceWriteEpoch(bufUav);
        const UINT64 roEpoch1 = tracker.QueryAliasWriteEpoch(roSrc);
        const UINT64 uavEpoch1 = tracker.QueryWriteEpoch(bufUav);
        CHECK(uavEpoch1 > uavEpoch0);
        CHECK(tracker.QueryAliasWriteEpoch(bufUav) >= uavEpoch1);
        CHECK(roEpoch1 == roEpoch0);

        tracker.ForgetResource(bufUav);
        tracker.ForgetResource(roSrc);
    }

    // 2. Short-tail (<256B) CBV range contract matching DefaultResolveGraphicsRootVa:
    //    256B-aligned short tails pass staging lookup (minCbvBytes=1) and fail direct
    //    native binding (minCbvBytes=256), while unaligned offsets are always rejected.
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 512ull;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        CHECK(pc_compat::binding_common::RootBufferRemaining(desc, 256ull, 320ull) == 64ull);
        CHECK(pc_compat::binding_common::CanBindRootBuffer(
            D3D12_ROOT_PARAMETER_TYPE_CBV, desc, 256ull, 320ull, 1ull));
        CHECK(!pc_compat::binding_common::CanBindRootBuffer(
            D3D12_ROOT_PARAMETER_TYPE_CBV, desc, 256ull, 320ull,
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT));
        CHECK(!pc_compat::binding_common::CanBindRootBuffer(
            D3D12_ROOT_PARAMETER_TYPE_CBV, desc, 128ull, 512ull, 1ull));
        CHECK(pc_compat::binding_common::CanBindRootBuffer(
            D3D12_ROOT_PARAMETER_TYPE_CBV, desc, 256ull, 512ull,
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT));
    }
    return 0;
}

static int TestPhase13GbufferPipelineDiagExtras(ID3D12Device* device, ID3D12CommandQueue* directQueue)
{
    namespace diag = pc_compat::d3d12_internal::gbuffer_pipeline_diag;

    // 1. Format resolution unit checks (concrete, typeless+BC, R9G9B9E5, depth rejected).
    {
        bool isBc = true;
        UINT bytes = 0u;
        CHECK(diag::ResolveTexCopyFormat(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, isBc, bytes) ==
              DXGI_FORMAT_R8G8B8A8_UNORM);
        CHECK(!isBc && bytes == 4u);
        CHECK(diag::ResolveTexCopyFormat(DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM, isBc, bytes) ==
              DXGI_FORMAT_BC7_UNORM);
        CHECK(isBc && bytes == 16u);
        CHECK(diag::ResolveTexCopyFormat(DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB, isBc, bytes) ==
              DXGI_FORMAT_BC1_UNORM_SRGB);
        CHECK(isBc && bytes == 8u);
        CHECK(diag::ResolveTexCopyFormat(DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R11G11B10_FLOAT, isBc, bytes) ==
              DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
        CHECK(!isBc && bytes == 4u);
        CHECK(diag::ResolveTexCopyFormat(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_TYPELESS, isBc, bytes) ==
              DXGI_FORMAT_R32_UINT);
        CHECK(!isBc && bytes == 4u);
        CHECK(diag::ResolveTexCopyFormat(DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS, isBc, bytes) ==
              DXGI_FORMAT_UNKNOWN);
        CHECK(bytes == 0u);
        CHECK(diag::ResolveTexCopyFormat(DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_D32_FLOAT, isBc, bytes) ==
              DXGI_FORMAT_UNKNOWN);
        CHECK(bytes == 0u);
    }

    auto makeBufWithFlags = [&](D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES state,
                                D3D12_RESOURCE_FLAGS flags, UINT64 size,
                                ID3D12Resource** out) -> HRESULT {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heapType;
        hp.CreationNodeMask = 1u;
        hp.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = size;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        return device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(out));
    };

    auto makeTex2D = [&](DXGI_FORMAT fmt, ID3D12Resource** out) -> HRESULT {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CreationNodeMask = 1u;
        hp.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = 4u;
        rd.Height = 4u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        return device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out));
    };

    ComPtr<ID3D12Resource> srcBuf, clampedBuf, texNz, texZero, texHiZ, upBuf;
    CHECK(SUCCEEDED(makeBufWithFlags(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, 256ull, srcBuf.GetAddressOf())));
    CHECK(SUCCEEDED(makeBufWithFlags(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_FLAG_NONE, 256ull, clampedBuf.GetAddressOf())));
    CHECK(SUCCEEDED(makeTex2D(DXGI_FORMAT_R8G8B8A8_UNORM, texNz.GetAddressOf())));
    CHECK(SUCCEEDED(makeTex2D(DXGI_FORMAT_R8G8B8A8_UNORM, texZero.GetAddressOf())));
    CHECK(SUCCEEDED(makeTex2D(DXGI_FORMAT_R32_TYPELESS, texHiZ.GetAddressOf())));
    CHECK(SUCCEEDED(makeBufWithFlags(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_RESOURCE_FLAG_NONE, 4608ull, upBuf.GetAddressOf())));

    // Upload staging layout:
    //   [0..255]:     srcBuf (16 dwords 0x11110000..0x1111000F)
    //   [256..511]:   clampedBuf (16 dwords 0x22220000..0x2222000F)
    //   [512..1535]:  texNz 4x4 RGBA8 (RowPitch=256, texel(0,0)=0xAABBCCDD)
    //   [2048..3071]: texZero 4x4 RGBA8 (RowPitch=256, all zeros)
    //   [3072..4095]: texHiZ 4x4 R32_TYPELESS (RowPitch=256, (0,0)=0.25f, (2,2)=0.75f)
    {
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        CHECK(SUCCEEDED(upBuf->Map(0u, &noRead, &mapped)) && mapped != nullptr);
        auto* base = static_cast<uint8_t*>(mapped);
        std::memset(base, 0, 4608u);
        auto* srcWords = reinterpret_cast<uint32_t*>(base + 0u);
        auto* postWords = reinterpret_cast<uint32_t*>(base + 256u);
        for (uint32_t i = 0u; i < 16u; ++i) {
            srcWords[i] = 0x11110000u + i;
            postWords[i] = 0x22220000u + i;
        }
        const uint32_t texelVal = 0xAABBCCDDu;
        std::memcpy(base + 512u, &texelVal, sizeof(texelVal));
        const uint32_t hiZ0 = 0x3E800000u; // 0.25f
        const uint32_t hiZC = 0x3F400000u; // 0.75f
        std::memcpy(base + 3072u, &hiZ0, sizeof(hiZ0));
        std::memcpy(base + 3072u + 2u * 256u + 2u * 4u, &hiZC, sizeof(hiZC));
        upBuf->Unmap(0u, nullptr);
    }

    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
    HANDLE fenceEv = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(fenceEv != nullptr);
    UINT64 fenceVal = 0ull;
    auto waitQueue = [&](ID3D12CommandQueue* q) -> bool {
        const UINT64 target = ++fenceVal;
        if (FAILED(q->Signal(fence.Get(), target))) return false;
        if (fence->GetCompletedValue() < target) {
            if (FAILED(fence->SetEventOnCompletion(target, fenceEv))) return false;
            if (::WaitForSingleObject(fenceEv, 10000u) != WAIT_OBJECT_0) return false;
        }
        return true;
    };

    ComPtr<ID3D12CommandAllocator> dirAlloc;
    ComPtr<ID3D12GraphicsCommandList> dirList;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(dirAlloc.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, dirAlloc.Get(),
                                              nullptr, IID_PPV_ARGS(dirList.GetAddressOf()))));

    // Seed GPU resources and transition back to COMMON.
    dirList->CopyBufferRegion(srcBuf.Get(), 0ull, upBuf.Get(), 0ull, 256ull);
    dirList->CopyBufferRegion(clampedBuf.Get(), 0ull, upBuf.Get(), 256ull, 256ull);
    auto copyTexSeed = [&](ID3D12Resource* dstTex, UINT64 upOff, DXGI_FORMAT fmt) {
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = dstTex;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = 0u;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = upBuf.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint.Offset = upOff;
        srcLoc.PlacedFootprint.Footprint.Format = fmt;
        srcLoc.PlacedFootprint.Footprint.Width = 4u;
        srcLoc.PlacedFootprint.Footprint.Height = 4u;
        srcLoc.PlacedFootprint.Footprint.Depth = 1u;
        srcLoc.PlacedFootprint.Footprint.RowPitch = 256u;
        dirList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
    };
    copyTexSeed(texNz.Get(), 512ull, DXGI_FORMAT_R8G8B8A8_UNORM);
    copyTexSeed(texZero.Get(), 2048ull, DXGI_FORMAT_R8G8B8A8_UNORM);
    copyTexSeed(texHiZ.Get(), 3072ull, DXGI_FORMAT_R32_UINT);
    D3D12_RESOURCE_BARRIER seedDone[5]{};
    ID3D12Resource* const seedRes[5]{
        srcBuf.Get(), clampedBuf.Get(), texNz.Get(), texZero.Get(), texHiZ.Get()};
    for (UINT i = 0u; i < 5u; ++i) {
        seedDone[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        seedDone[i].Transition = {seedRes[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                  D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
    }
    dirList->ResourceBarrier(5u, seedDone);
    CHECK(SUCCEEDED(dirList->Close()));
    ID3D12CommandList* seedLists[]{dirList.Get()};
    directQueue->ExecuteCommandLists(1u, seedLists);
    CHECK(waitQueue(directQueue));

    diag::Aggregator::Instance().ResetForTests();

    // 2. DIRECT DiagLease: indirect pre/post 64B snapshot + bindless PS SRV metadata & 1-texel readbacks.
    {
        CHECK(SUCCEEDED(dirAlloc->Reset()));
        CHECK(SUCCEEDED(dirList->Reset(dirAlloc.Get(), nullptr)));
        ComPtr<diag::DiagLease> directLease;
        directLease.Attach(diag::DiagLease::Create(device, 13u, /*allowPipelineStats=*/true));
        CHECK(directLease != nullptr && directLease->queryHeap != nullptr);

        D3D12_RESOURCE_BARRIER toInd{};
        toInd.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toInd.Transition = {clampedBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
        dirList->ResourceBarrier(1u, &toInd);

        diag::IndirectBufMeta indMeta{};
        indMeta.primarySha64 = 0x123456789ABCDEF0ull;
        indMeta.psSha64 = 0x0FEDCBA987654321ull;
        indMeta.srcResPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(srcBuf.Get()));
        indMeta.srcTitleBaseVa = 0x0000010000000000ull;
        indMeta.srcOffset = 0ull;
        indMeta.srcWidthBytes = 256ull;
        indMeta.gpuWriteEpoch = 7ull;
        indMeta.gpuWasWritten = true;
        indMeta.allowUav = true;
        indMeta.opKind = diag::DrawOpKind::IndirectMesh;
        indMeta.rtCount = 3u;
        indMeta.rtW = 1920u;
        indMeta.rtH = 1080u;
        indMeta.strideBytes = 16u;
        indMeta.maxCount = 1u;
        CHECK(directLease->RecordIndirectBufSnapshot(
            dirList.Get(), indMeta,
            srcBuf.Get(), 0ull, D3D12_RESOURCE_STATE_COMMON,
            clampedBuf.Get(), 0ull, 256ull));

        UINT nzSlot = UINT_MAX, nzBytes = 0u;
        UINT zeroSlot = UINT_MAX, zeroBytes = 0u;
        CHECK(directLease->RecordTexReadbackSlot(
            dirList.Get(), texNz.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM,
            0u, 4u, 4u, D3D12_RESOURCE_STATE_COMMON, nzSlot, nzBytes));
        CHECK(directLease->RecordTexReadbackSlot(
            dirList.Get(), texZero.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM,
            0u, 4u, 4u, D3D12_RESOURCE_STATE_COMMON, zeroSlot, zeroBytes));
        CHECK(nzBytes == 4u && zeroBytes == 4u && nzSlot != zeroSlot);

        diag::BindlessPsDrawMeta dm{};
        dm.primarySha64 = 0x123456789ABCDEF0ull;
        dm.psSha64 = 0xCAFEBABE12345678ull;
        dm.opKind = diag::DrawOpKind::IndirectMesh;
        dm.rtW = 1920u;
        dm.rtH = 1080u;
        dm.directVisibleCount = 368927u;
        dm.viewHeapLimit = 1000000u;
        dm.rawViewsBase = 768000u;
        dm.rootConstCount = 2u;
        dm.rootConsts[0] = 370000u;
        dm.rootConsts[1] = 42u;
        dm.oobCandidateCount = 1u;
        dm.oobCandidates[0] = 370000u;

        diag::BindlessPsSrvMeta sm0{};
        sm0.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texNz.Get()));
        sm0.slotIndex = 370000u;
        sm0.srcKind = 1u;
        sm0.oobDirect = true;
        sm0.oobRawBase = false;
        sm0.nativeFmt = static_cast<uint16_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
        sm0.srvFmt = static_cast<uint16_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
        sm0.width = 4u;
        sm0.height = 4u;
        sm0.resMips = 1u;
        sm0.srvMips = 1u;
        sm0.hasTexReadback = true;
        sm0.texReadbackSlot = nzSlot;
        sm0.texReadBytes = nzBytes;
        dm.srvs.push_back(sm0);

        diag::BindlessPsSrvMeta sm1 = sm0;
        sm1.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texZero.Get()));
        sm1.slotIndex = 42u;
        sm1.srcKind = 2u;
        sm1.oobDirect = false;
        sm1.texReadbackSlot = zeroSlot;
        sm1.texReadBytes = zeroBytes;
        dm.srvs.push_back(sm1);

        directLease->PushBindlessPsDraw(std::move(dm));
        CHECK(directLease->HasBindlessPsSha(0xCAFEBABE12345678ull));

        std::swap(toInd.Transition.StateBefore, toInd.Transition.StateAfter);
        dirList->ResourceBarrier(1u, &toInd);
        directLease->Resolve(dirList.Get());
        CHECK(SUCCEEDED(dirList->Close()));
        ID3D12CommandList* execLists[]{dirList.Get()};
        directQueue->ExecuteCommandLists(1u, execLists);
        CHECK(waitQueue(directQueue));
        directLease.Reset();
    }

    // 3. COMPUTE-style DiagLease (allowPipelineStats=false): CS UAV buffer + texture snapshots.
    {
        ComPtr<ID3D12CommandQueue> csQueue;
        D3D12_COMMAND_QUEUE_DESC cqd{};
        cqd.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        const bool hasCsQueue = SUCCEEDED(device->CreateCommandQueue(&cqd, IID_PPV_ARGS(csQueue.GetAddressOf())));
        const D3D12_COMMAND_LIST_TYPE csType = hasCsQueue ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* const execQueue = hasCsQueue ? csQueue.Get() : directQueue;

        ComPtr<ID3D12CommandAllocator> csAlloc;
        ComPtr<ID3D12GraphicsCommandList> csList;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(csType, IID_PPV_ARGS(csAlloc.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandList(0u, csType, csAlloc.Get(), nullptr, IID_PPV_ARGS(csList.GetAddressOf()))));

        ComPtr<diag::DiagLease> csLease;
        csLease.Attach(diag::DiagLease::Create(device, 13u, /*allowPipelineStats=*/false));
        CHECK(csLease != nullptr && csLease->queryHeap == nullptr);

        diag::CsUavMeta csBuf{};
        csBuf.csSha64 = 0xAA55AA5511223344ull;
        csBuf.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(srcBuf.Get()));
        csBuf.titleBaseVa = 0x0000010000000000ull;
        csBuf.widthBytes = 256ull;
        csBuf.height = 1u;
        csBuf.groupsX = 8u;
        csBuf.groupsY = 1u;
        csBuf.groupsZ = 1u;
        csBuf.usesDirectHeap = true;
        CHECK(csLease->RecordCsUavSnapshot(
            csList.Get(), csBuf, srcBuf.Get(), D3D12_RESOURCE_STATE_COMMON, false, true));

        diag::CsUavMeta csTex{};
        csTex.csSha64 = 0xAA55AA5511223344ull;
        csTex.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texNz.Get()));
        csTex.widthBytes = 4ull;
        csTex.height = 4u;
        csTex.groupsX = 1u;
        csTex.groupsY = 1u;
        csTex.groupsZ = 1u;
        csTex.format = static_cast<uint16_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
        csTex.mipLevels = 1u;
        csTex.mipSlice = 0u;
        csTex.isTexture = true;
        CHECK(csLease->RecordCsUavSnapshot(
            csList.Get(), csTex, texNz.Get(), D3D12_RESOURCE_STATE_COMMON, false, false));

        diag::CsUavMeta csHiZ = csTex;
        csHiZ.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texHiZ.Get()));
        csHiZ.format = static_cast<uint16_t>(DXGI_FORMAT_R32_TYPELESS);
        CHECK(csLease->RecordCsUavSnapshot(
            csList.Get(), csHiZ, texHiZ.Get(), D3D12_RESOURCE_STATE_COMMON, false, false));

        CHECK(!csLease->HasCsInputSha(0xAA55AA5511223344ull));
        diag::CsInputMeta inRoot{};
        inRoot.csSha64 = 0xAA55AA5511223344ull;
        inRoot.kind = diag::CsInputKind::RootCbv;
        inRoot.slotIndex = 1u;
        inRoot.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(srcBuf.Get()));
        inRoot.titleVa = 0x0000010000000010ull;
        CHECK(csLease->RecordCsInputBufSnapshot(
            csList.Get(), inRoot, srcBuf.Get(), 16ull, D3D12_RESOURCE_STATE_COMMON, false, true));
        CHECK(csLease->HasCsInputSha(0xAA55AA5511223344ull));

        const uint32_t cpuCbv[4]{0xDEADBEEFu, 0xCAFEBABEu, 0x12345678u, 0x9ABCDEF0u};
        diag::CsInputMeta inCpu{};
        inCpu.csSha64 = 0xAA55AA5511223344ull;
        inCpu.kind = diag::CsInputKind::TableCbv;
        inCpu.slotIndex = 3u;
        inCpu.titleVa = 0x0000020000001000ull;
        inCpu.widthBytes = 256ull;
        inCpu.height = 1u;
        CHECK(csLease->RecordCsInputCpuSnapshot(inCpu, cpuCbv, sizeof(cpuCbv)));

        diag::CsInputMeta inTex{};
        inTex.csSha64 = 0xAA55AA5511223344ull;
        inTex.kind = diag::CsInputKind::TableTexSrv;
        inTex.slotIndex = 5u;
        inTex.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(texHiZ.Get()));
        inTex.titleVa = 0x00000961A2000000ull;
        inTex.mipSlice = 0u;
        CHECK(csLease->RecordCsInputTexSnapshot(
            csList.Get(), inTex, texHiZ.Get(), DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_STATE_COMMON));

        csLease->Resolve(csList.Get());
        CHECK(SUCCEEDED(csList->Close()));
        ID3D12CommandList* execLists[]{csList.Get()};
        execQueue->ExecuteCommandLists(1u, execLists);
        CHECK(waitQueue(execQueue));
        csLease.Reset();

        // 4. Unexecuted compute lease must be rejected by the 0xCC sentinel guard.
        CHECK(SUCCEEDED(csAlloc->Reset()));
        CHECK(SUCCEEDED(csList->Reset(csAlloc.Get(), nullptr)));
        ComPtr<diag::DiagLease> unexecLease;
        unexecLease.Attach(diag::DiagLease::Create(device, 13u, /*allowPipelineStats=*/false));
        CHECK(unexecLease != nullptr);
        diag::CsUavMeta bogus = csBuf;
        bogus.csSha64 = 0xDEAD0000DEAD0000ull;
        CHECK(unexecLease->RecordCsUavSnapshot(
            csList.Get(), bogus, srcBuf.Get(), D3D12_RESOURCE_STATE_COMMON, false, true));
        unexecLease->Resolve(csList.Get());
        CHECK(SUCCEEDED(csList->Close()));
        // Intentionally DO NOT submit csList to GPU.
        unexecLease.Reset();
    }

    const std::string report = diag::Aggregator::Instance().FormatReportText();
    CHECK(report.find("skippedUnexec=1") != std::string::npos);
    CHECK(report.find("extras(indBufs=1 csUavs=3 bindlessPs=1 csInputs=3)") != std::string::npos);
    CHECK(report.find("[pc_compat][gbuffer_diag_indirect_buf]") != std::string::npos);
    CHECK(report.find("csW=(same=1 ovVa=0)") != std::string::npos);
    CHECK(report.find("pre[64B]=11110000,11110001") != std::string::npos);
    CHECK(report.find("post[64B]=22220000,22220001") != std::string::npos);
    CHECK(report.find("[pc_compat][gbuffer_diag_cs_uav]") != std::string::npos);
    CHECK(report.find("indCons=(same=1 ovVa=0)") != std::string::npos);
    CHECK(report.find("data[64B]=11110000,11110001") != std::string::npos);
    CHECK(report.find("tex0[4B]=AABBCCDD,00000000,00000000,00000000") != std::string::npos);
    CHECK(report.find("tex0[4B]=3E800000,00000000,00000000,00000000 texc=3F400000,00000000,00000000,00000000 f0=0.25 fc=0.75") != std::string::npos);
    CHECK(report.find("[pc_compat][gbuffer_diag_cs_input]") != std::string::npos);
    CHECK(report.find("kind=root_cbv slot=1") != std::string::npos);
    CHECK(report.find("data[64B]=11110004,11110005") != std::string::npos);
    CHECK(report.find("kind=tbl_cbv slot=3") != std::string::npos);
    CHECK(report.find("cpu=1 data[16B]=DEADBEEF,CAFEBABE,12345678,9ABCDEF0") != std::string::npos);
    CHECK(report.find("kind=tbl_tex slot=5") != std::string::npos);
    CHECK(report.find("DEAD0000DEAD0000") == std::string::npos);
    CHECK(report.find("[pc_compat][gbuffer_diag_bindless_ps]") != std::string::npos);
    CHECK(report.find("heap(directVis=368927 viewLim=1000000 rawBase=768000)") != std::string::npos);
    CHECK(report.find("[pc_compat][gbuffer_diag_bindless_ps_srv]") != std::string::npos);
    CHECK(report.find("slot=370000 oobDir=1 oobRaw=0") != std::string::npos);
    CHECK(report.find("rb=1(z=0 AABBCCDD,00000000,00000000,00000000)") != std::string::npos);
    CHECK(report.find("rb=1(z=1 00000000,00000000,00000000,00000000)") != std::string::npos);

    diag::Aggregator::Instance().ResetForTests();
    ::CloseHandle(fenceEv);
    return 0;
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
        D3D12_RESOURCE_STATE_COPY_DEST, 32768u, readback.GetAddressOf())));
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
    CHECK(scratch.LiveBatchJobCount() == 2u);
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

    // Exercise independent conversion across the former per-list quota.
    // Only convert parameters here; never actually launch the huge work.
    constexpr UINT guardInput[]{
        1u << 22, UINT_MAX, 5u, 9u,  // instance count clamps to 16: cost 2^26
        1u << 23, 1u, 7u, 11u,      // invalid vertex count, with valid start fields
        65536u, 1u, 1u, 0u,         // invalid mesh axis
        1024u, 1024u, 1u, 0u,        // compute cost 2^26
        3u, 1u, 4u, 5u,             // remains valid after the former recording quota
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
    auto budgetProbe = pass.CreateBudgetProbe();
    CHECK(budgetProbe);
    pass.FinalizeListToCommon(list.Get(), grown, budgetProbe.Get());
    CHECK(grown.BudgetProbe() == budgetProbe.Get());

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
    // The generation-3 reuse of `grown` runs in a second submission after the
    // first list completes so BeginList resetting grown's upload job table cursor
    // never overwrites unsubmitted generation-2 job descriptors on the same list.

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

    const bool probeMesh = ScarlettIndirectClampPass::MeshProbeEnabled();
    std::array<ComPtr<ID3D12Resource>, 2u> meshProbes;
    std::array<ScarlettIndirectClampPass::ListScratch, 2u> meshScratches;
    for (const bool batched : {false, true}) {
        const UINT64 generation = batched ? 8u : 7u;
        auto& meshScratch = meshScratches[batched ? 1u : 0u];
        CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, meshScratch)));
        CHECK(SUCCEEDED(pass.BeginList(meshScratch, generation)));
        ScarlettIndirectClampPass::BatchJob mesh{};
        mesh.source = meshUpload.Get();
        mesh.options.kind = IndirectArgumentKind::DispatchMesh;
        mesh.options.strideBytes = meshStride;
        mesh.options.payloadOffsetBytes = 4u;
        mesh.options.maxRecords = 2u;
        if (batched) {
            CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), meshScratch, 5u, generation, thread, nullptr, 0u, mesh)));
        } else {
            CHECK(SUCCEEDED(pass.Record(list.Get(), meshScratch, mesh.source, nullptr, mesh.options)));
        }
        mesh.options.srcArgsOffsetBytes = 2u * meshStride;
        mesh.options.dstArgsOffsetBytes = 2u * meshStride;
        mesh.options.flags = ScarlettIndirectClampPass::kFlagXboxMeshX;
        auto truncated = mesh;
        truncated.options.strideBytes = 16u; // After the 4-byte prefix, only a plain mesh payload fits.
        if (probeMesh) {
            mesh.options.maxRecords = 1u;
            mesh.options.flags |= ScarlettIndirectClampPass::kFlagMeshProbe;
        }
        if (batched) {
            CHECK(pass.AppendLiveBatchJob(meshScratch, 5u, generation, thread, truncated) == E_INVALIDARG);
            CHECK(SUCCEEDED(pass.AppendLiveBatchJob(meshScratch, 5u, generation, thread, mesh)));
        } else {
            CHECK(pass.Record(list.Get(), meshScratch, mesh.source, nullptr, truncated.options) == E_INVALIDARG);
            CHECK(SUCCEEDED(pass.Record(list.Get(), meshScratch, mesh.source, nullptr, mesh.options)));
        }
        auto& meshProbe = meshProbes[batched ? 1u : 0u];
        if (probeMesh) {
            CHECK(meshScratch.HasMeshProbe());
            mesh.options.flags &= ~ScarlettIndirectClampPass::kFlagMeshProbe;
            mesh.options.srcArgsOffsetBytes += meshStride;
            mesh.options.dstArgsOffsetBytes += meshStride;
            if (batched) {
                CHECK(SUCCEEDED(pass.AppendLiveBatchJob(meshScratch, 5u, generation, thread, mesh)));
            } else {
                CHECK(SUCCEEDED(pass.Record(list.Get(), meshScratch, mesh.source, nullptr, mesh.options)));
            }
            meshProbe = pass.CreateBudgetProbe();
            CHECK(meshProbe);
        }
        pass.FinalizeListToCommon(list.Get(), meshScratch, meshProbe.Get());
        const UINT readAt = batched ? meshBatchAt : meshSingleAt;
        copyCommon(meshScratch.Arguments(), readAt, sizeof(meshInput));
        copyCommon(meshScratch.Budget(), readAt + sizeof(meshInput), 8u);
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

    // Allocate non-overlapping readback slices for live-batching regression tests.
    constexpr UINT kReadbackBytes = 32768u;
    UINT rbCursor = (aggregateReadEnd + 15u) & ~15u;
    const auto allocReadback = [&](UINT bytes) -> UINT {
        const UINT aligned = (bytes + 3u) & ~3u;
        const UINT offset = rbCursor;
        rbCursor += aligned;
        return offset;
    };

    // Regression 1: Multi-record heterogeneous live batching with pre-bound extraInputs,
    // inline single-group budget reset on a fresh recording, and job-table tail reclamation.
    constexpr UINT hetBufAData[]{
        // 2 DrawInstanced records (stride 16) at byte 0
        6u, 2u, 10u, 3u,
        9u, 4u, 20u, 5u,
        // 2 Dispatch records (stride 24, payloadOffset 8) at byte 32
        0xaaaaaaaau, 0xbbbbbbbbu, 3u, 2u, 1u, 0x12345678u,
        0xccccccccu, 0xddddddddu, 16u, 8u, 1u, 0x20u,
    };
    constexpr UINT hetBufBData[]{
        // 2 DrawIndexed records (stride 24, 1 trailing dword) at byte 0
        12u, 2u, 4u, 0xfffffffeu, 1u, 0x778899aau,
        15u, 1u, 8u, 0xfffffffcu, 2u, 0x11223344u,
        // 2 Xbox MeshX records (stride 24, payloadOffset 4) at byte 48
        0x11111111u, 5u, 0xdeadbeefu, 0xcafebabeu, 0xaaaa1111u, 0xbbbb2222u,
        0x22222222u, 65536u, 1u, 1u, 0xcccc3333u, 0xdddd4444u,
    };
    ComPtr<ID3D12Resource> hetBufA, hetBufB, hetUnbound;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(hetBufAData), hetBufA.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(hetBufBData), hetBufB.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, 64u, hetUnbound.GetAddressOf())));
    CHECK(SUCCEEDED(hetBufA->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, hetBufAData, sizeof(hetBufAData));
    hetBufA->Unmap(0, nullptr);
    CHECK(SUCCEEDED(hetBufB->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, hetBufBData, sizeof(hetBufBData));
    hetBufB->Unmap(0, nullptr);

    ScarlettIndirectClampPass::ListScratch hetScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, hetScratch)));
    CHECK(SUCCEEDED(pass.BeginList(hetScratch, 9u)));
    ID3D12Resource* hetTableRes = nullptr;
    CHECK(SUCCEEDED(pass.PrepareLiveBatchTable(hetScratch, hetTableRes)));
    CHECK(hetTableRes != nullptr && hetScratch.BatchJobTableCapacityBytes() == 65536u);
    const ScarlettIndirectClampPass::LiveBatchInputSpec hetExtras[]{
        {hetBufB.Get(), 0ull, false},
    };
    ScarlettIndirectClampPass::BatchJob hetJob0{};
    hetJob0.source = hetBufA.Get();
    hetJob0.options.kind = IndirectArgumentKind::DrawInstanced;
    hetJob0.options.strideBytes = 16u;
    hetJob0.options.maxRecords = 2u;
    hetJob0.options.srcArgsOffsetBytes = 0u;
    hetJob0.options.dstArgsOffsetBytes = 0u;
    hetJob0.options.syncSourceUavBeforeRead = false;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), hetScratch, 10u, 9u, thread, hetExtras, 1u, hetJob0)));
    CHECK(hetScratch.IsLiveBatchGpuImmutableInputsOnly());
    CHECK(hetScratch.LiveBatchJobCount() == 1u && hetScratch.LiveBatchTotalRecords() == 2u);
    CHECK(hetScratch.BatchJobTableUsedBytes() == ScarlettIndirectClampPass::kLiveBatchTableBytes);

    ScarlettIndirectClampPass::BatchJob hetJob1{};
    hetJob1.source = hetBufB.Get();
    hetJob1.options.kind = IndirectArgumentKind::DrawIndexed;
    hetJob1.options.strideBytes = 24u;
    hetJob1.options.maxRecords = 2u;
    hetJob1.options.srcArgsOffsetBytes = 0u;
    hetJob1.options.dstArgsOffsetBytes = 32u;
    hetJob1.options.syncSourceUavBeforeRead = false;
    using AppendStatus = ScarlettIndirectClampPass::LiveBatchAppendStatus;
    CHECK(hetScratch.CheckLiveBatchAppend(11u, 9u, thread, hetJob1) == AppendStatus::EpochChanged);
    auto hetUnboundJob = hetJob1;
    hetUnboundJob.source = hetUnbound.Get();
    CHECK(hetScratch.CheckLiveBatchAppend(10u, 9u, thread, hetUnboundJob) == AppendStatus::InputLayoutChanged);
    auto hetOverlapJob = hetJob1;
    hetOverlapJob.options.dstArgsOffsetBytes = 16u;
    CHECK(hetScratch.CheckLiveBatchAppend(10u, 9u, thread, hetOverlapJob) == AppendStatus::InvalidOrFull);
    CHECK(hetScratch.CheckLiveBatchAppend(10u, 9u, thread, hetJob1) == AppendStatus::Ready);
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(hetScratch, 10u, 9u, thread, hetJob1)));

    ScarlettIndirectClampPass::BatchJob hetJob2{};
    hetJob2.source = hetBufA.Get();
    hetJob2.options.kind = IndirectArgumentKind::Dispatch;
    hetJob2.options.strideBytes = 24u;
    hetJob2.options.payloadOffsetBytes = 8u;
    hetJob2.options.maxRecords = 1u;
    hetJob2.options.srcArgsOffsetBytes = 32u;
    hetJob2.options.dstArgsOffsetBytes = 80u;
    hetJob2.options.syncSourceUavBeforeRead = false;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(hetScratch, 10u, 9u, thread, hetJob2)));

    auto hetJob2b = hetJob2;
    hetJob2b.options.srcArgsOffsetBytes = 56u;
    hetJob2b.options.dstArgsOffsetBytes = 104u;
    hetJob2b.options.flags = ScarlettIndirectClampPass::kFlagXboxDispatchX;
    hetJob2b.options.threadGroupSize = {8u, 4u, 1u};
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(hetScratch, 10u, 9u, thread, hetJob2b)));

    ScarlettIndirectClampPass::BatchJob hetJob3{};
    hetJob3.source = hetBufB.Get();
    hetJob3.options.kind = IndirectArgumentKind::DispatchMesh;
    hetJob3.options.strideBytes = 24u;
    hetJob3.options.payloadOffsetBytes = 4u;
    hetJob3.options.maxRecords = 2u;
    hetJob3.options.flags = ScarlettIndirectClampPass::kFlagXboxMeshX;
    hetJob3.options.srcArgsOffsetBytes = 48u;
    hetJob3.options.dstArgsOffsetBytes = 128u;
    hetJob3.options.syncSourceUavBeforeRead = false;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(hetScratch, 10u, 9u, thread, hetJob3)));
    CHECK(hetScratch.LiveBatchJobCount() == 5u && hetScratch.LiveBatchTotalRecords() == 8u);
    hetScratch.CloseLiveBatch();
    CHECK(!hetScratch.HasOpenLiveBatch());
    CHECK(hetScratch.BatchJobTableUsedBytes() ==
          ScarlettIndirectClampPass::kLiveBatchHeaderBytes +
          5u * ScarlettIndirectClampPass::kLiveBatchJobDescBytes);
    pass.FinalizeListToCommon(list.Get(), hetScratch);
    constexpr UINT hetOutBytes = 176u;
    const UINT hetReadAt = allocReadback(hetOutBytes);
    const UINT hetBudgetAt = allocReadback(8u);
    copyCommon(hetScratch.Arguments(), hetReadAt, hetOutBytes);
    copyCommon(hetScratch.Budget(), hetBudgetAt, 8u);

    // Verify tail reclamation keeps 8 consecutive small batches inside the single 64 KiB upload table.
    // Use a separate ListScratch because all tests submit in one command list and BeginList resets
    // the upload table cursor for a fresh recording.
    ScarlettIndirectClampPass::ListScratch reclaimScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, reclaimScratch)));
    CHECK(SUCCEEDED(pass.BeginList(reclaimScratch, 10u)));
    ID3D12Resource* reclaimTableRes = nullptr;
    CHECK(SUCCEEDED(pass.PrepareLiveBatchTable(reclaimScratch, reclaimTableRes)));
    CHECK(reclaimTableRes != nullptr && reclaimScratch.BatchJobTableCapacityBytes() == 65536u);
    for (UINT b = 0u; b < 8u; ++b) {
        ID3D12Resource* tablePtr = nullptr;
        CHECK(SUCCEEDED(pass.PrepareLiveBatchTable(reclaimScratch, tablePtr)));
        CHECK(tablePtr == reclaimTableRes);
        ScarlettIndirectClampPass::BatchJob tiny{};
        tiny.source = hetBufA.Get();
        tiny.options.kind = IndirectArgumentKind::DrawInstanced;
        tiny.options.strideBytes = 16u;
        tiny.options.maxRecords = 1u;
        tiny.options.srcArgsOffsetBytes = (b & 1u) * 16u;
        tiny.options.dstArgsOffsetBytes = b * 16u;
        tiny.options.syncSourceUavBeforeRead = false;
        CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), reclaimScratch, 20u + b, 10u, thread, nullptr, 0u, tiny)));
        reclaimScratch.CloseLiveBatch();
    }
    CHECK(reclaimScratch.BatchJobTable() == reclaimTableRes);
    CHECK(reclaimScratch.BatchJobTableCapacityBytes() == 65536u);
    CHECK(reclaimScratch.BatchJobTableUsedBytes() ==
          8u * (ScarlettIndirectClampPass::kLiveBatchHeaderBytes +
                ScarlettIndirectClampPass::kLiveBatchJobDescBytes));
    pass.FinalizeListToCommon(list.Get(), reclaimScratch);
    constexpr UINT reclaimOutBytes = 8u * 16u;
    const UINT reclaimReadAt = allocReadback(reclaimOutBytes);
    copyCommon(reclaimScratch.Arguments(), reclaimReadAt, reclaimOutBytes);

    // Regression 2: Hazard split boundary (mutable DEFAULT batch epoch split across GPU copy,
    // plus GPU-immutable UPLOAD-only batch rejecting DEFAULT-heap appends).
    constexpr UINT hazInitData[]{
        10u, 2u, 3u, 4u,
        20u, 3u, 5u, 6u,
        77u, 5u, 8u, 9u,
    };
    ComPtr<ID3D12Resource> hazUpload, hazDefault;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(hazInitData), hazUpload.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_COPY_DEST, 32u, hazDefault.GetAddressOf())));
    CHECK(SUCCEEDED(hazUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, hazInitData, sizeof(hazInitData));
    hazUpload->Unmap(0, nullptr);
    list->CopyBufferRegion(hazDefault.Get(), 0u, hazUpload.Get(), 0u, 32u);
    barrier.Transition = {hazDefault.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1u, &barrier);

    ScarlettIndirectClampPass::ListScratch hazScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, hazScratch)));
    CHECK(SUCCEEDED(pass.BeginList(hazScratch, 11u)));
    ScarlettIndirectClampPass::BatchJob hazJob{};
    hazJob.source = hazDefault.Get();
    hazJob.options.kind = IndirectArgumentKind::DrawInstanced;
    hazJob.options.strideBytes = 16u;
    hazJob.options.maxRecords = 1u;
    hazJob.options.syncSourceUavBeforeRead = true;
    hazJob.options.srcArgsOffsetBytes = 0u;
    hazJob.options.dstArgsOffsetBytes = 0u;
    namespace access_cache = pc_compat::translated_shader_cache;
    namespace access_gfx = pc_compat::translated_gfx;
    access_cache::TranslatedComputePlan textureWriterPlan{};
    textureWriterPlan.featureMask = access_cache::kFeatDirectHeap;
    auto& csAccess = textureWriterPlan.cs.psv0;
    csAccess.parsed = csAccess.dxilOpsParsed = csAccess.hasDirectHeapOp = true;
    csAccess.hasTextureUavWriteOp = true;
    const auto textureWriter = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(
        textureWriterPlan, csAccess);
    CHECK(textureWriter.opaqueTextureUavAccess && !textureWriter.opaqueBufferUavAccess);
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), hazScratch, 100u, 11u, thread, nullptr, 0u, hazJob)));
    CHECK(!hazScratch.IsLiveBatchGpuImmutableInputsOnly());
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten({}, textureWriter.HasUnknownBufferWrites(true, true)));
    ID3D12Resource* disjointWriters[]{wideScratch.Arguments()};
    ID3D12Resource* argumentWriters[]{hazDefault.Get()};

    pc_compat::translated_shader_cache::TranslatedGraphicsPlan graphicsPlan{};
    graphicsPlan.vs.psv0.parsed = true;
    graphicsPlan.vs.psv0.srvCount = 1u;
    CHECK(!pc_compat::translated_gfx::MayWriteGraphicsUav(graphicsPlan));
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten({},
        pc_compat::translated_gfx::HasUnknownGraphicsUavWrites(graphicsPlan, true)));

    pc_compat::translated_shader_cache::TranslatedComputePlan computePlan{};
    computePlan.cs.psv0.parsed = true;
    computePlan.cs.psv0.srvCount = 1u;
    const auto readOnly = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(computePlan, computePlan.cs.psv0);
    CHECK(!readOnly.mayWriteUav);
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten({}, readOnly.HasUnknownWrites(true, false)));
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten(disjointWriters, false));

    auto textureGfx = graphicsPlan;
    textureGfx.featureMask = access_cache::kFeatDirectHeap;
    textureGfx.vs.psv0 = csAccess;
    CHECK(access_gfx::HasUnknownGraphicsTextureUavWrites(textureGfx, true));
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten({},
        access_gfx::HasUnknownGraphicsBufferUavWrites(textureGfx, true)));

    // A read-only bind can transition and restore the input after the
    // recorded clamp. The appended job still reads the input at the clamp.
    barrier.Transition = {hazDefault.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_INDEX_BUFFER};
    list->ResourceBarrier(1u, &barrier);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1u, &barrier);
    hazJob.options.srcArgsOffsetBytes = 16u;
    hazJob.options.dstArgsOffsetBytes = 16u;
    CHECK(hazScratch.CheckLiveBatchAppend(100u, 11u, thread, hazJob) == AppendStatus::Ready);
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(hazScratch, 100u, 11u, thread, hazJob)));
    CHECK(hazScratch.LiveBatchJobCount() == 2u);

    computePlan.cs.psv0.uavCount = 1u;
    const auto writer = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(computePlan, computePlan.cs.psv0);
    graphicsPlan.vs.psv0.uavCount = 1u;
    CHECK(pc_compat::translated_gfx::MayWriteGraphicsUav(graphicsPlan));
    CHECK(writer.mayWriteUav && !writer.HasUnknownWrites(false, false));
    CHECK(hazScratch.LiveBatchInputsMayBeWritten(argumentWriters, writer.HasUnknownWrites(false, false)));
    CHECK(hazScratch.LiveBatchInputsMayBeWritten({},
        pc_compat::translated_gfx::HasUnknownGraphicsUavWrites(graphicsPlan, true)));
    hazJob.options.srcArgsOffsetBytes = 0u;
    hazJob.options.dstArgsOffsetBytes = 32u;
    CHECK(hazScratch.CheckLiveBatchAppend(101u, 11u, thread, hazJob) == AppendStatus::EpochChanged);
    CHECK(pass.AppendLiveBatchJob(hazScratch, 101u, 11u, thread, hazJob) == E_INVALIDARG);
    if (hazScratch.LiveBatchInputsMayBeWritten(argumentWriters, false)) {
        hazScratch.CloseLiveBatch();
    }
    CHECK(!hazScratch.HasOpenLiveBatch());

    barrier.Transition = {hazDefault.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(hazDefault.Get(), 0u, hazUpload.Get(), 32u, 16u);
    barrier.Transition = {hazDefault.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1u, &barrier);
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), hazScratch, 101u, 11u, thread, nullptr, 0u, hazJob)));
    hazScratch.CloseLiveBatch();

    ScarlettIndirectClampPass::BatchJob immJob0{};
    immJob0.source = hetBufA.Get();
    immJob0.options.kind = IndirectArgumentKind::DrawInstanced;
    immJob0.options.strideBytes = 16u;
    immJob0.options.maxRecords = 1u;
    immJob0.options.dstArgsOffsetBytes = 48u;
    immJob0.options.syncSourceUavBeforeRead = false;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), hazScratch, 200u, 11u, thread, hetExtras, 1u, immJob0)));
    CHECK(hazScratch.IsLiveBatchGpuImmutableInputsOnly());
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten(argumentWriters, writer.HasUnknownWrites(true, false)));
    ScarlettIndirectClampPass::BatchJob badMutable{};
    badMutable.source = hazDefault.Get();
    badMutable.options.kind = IndirectArgumentKind::DrawInstanced;
    badMutable.options.strideBytes = 16u;
    badMutable.options.maxRecords = 1u;
    badMutable.options.dstArgsOffsetBytes = 64u;
    CHECK(hazScratch.CheckLiveBatchAppend(200u, 11u, thread, badMutable) == AppendStatus::InputLayoutChanged);
    badMutable.options.knownSource = {32ull, hazDefault->GetGPUVirtualAddress(), false, false, true};
    CHECK(hazScratch.CheckLiveBatchAppend(200u, 11u, thread, badMutable) == AppendStatus::InputLayoutChanged);
    CHECK(pass.AppendLiveBatchJob(hazScratch, 200u, 11u, thread, badMutable) == E_INVALIDARG);
    ScarlettIndirectClampPass::BatchJob immJob1{};
    immJob1.source = hetBufB.Get();
    immJob1.options.kind = IndirectArgumentKind::DrawIndexed;
    immJob1.options.strideBytes = 24u;
    immJob1.options.maxRecords = 1u;
    immJob1.options.dstArgsOffsetBytes = 64u;
    immJob1.options.syncSourceUavBeforeRead = false;
    CHECK(hazScratch.CheckLiveBatchAppend(200u, 11u, thread, immJob1) == AppendStatus::Ready);
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(hazScratch, 200u, 11u, thread, immJob1)));
    pass.FinalizeListToCommon(list.Get(), hazScratch);
    constexpr UINT hazOutBytes = 88u;
    const UINT hazReadAt = allocReadback(hazOutBytes);
    copyCommon(hazScratch.Arguments(), hazReadAt, hazOutBytes);

    // Regression 3: Counted tail boundaries inside a single live batch
    // (count < maxRecords, partial countRecordBase tail, countRecordBase >= count, count > maxRecords).
    constexpr UINT tailStride = 20u;
    constexpr UINT tailArgsData[]{
        10u, 1u, 100u, 1u, 0xa001u,
        20u, 2u, 200u, 2u, 0xa002u,
        30u, 3u, 300u, 3u, 0xa003u,
        40u, 4u, 400u, 4u, 0xa004u,
        1u << 23, 1u, 500u, 5u, 0xa005u, // inactive when count == 3; must not charge or count as limited
    };
    ComPtr<ID3D12Resource> tailArgsUpload, tailCountUpload;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(tailArgsData), tailArgsUpload.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(UINT), tailCountUpload.GetAddressOf())));
    CHECK(SUCCEEDED(tailArgsUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, tailArgsData, sizeof(tailArgsData));
    tailArgsUpload->Unmap(0, nullptr);
    CHECK(SUCCEEDED(tailCountUpload->Map(0, &noRead, &cpu)));
    const UINT tailActualCount = 3u;
    std::memcpy(cpu, &tailActualCount, sizeof(tailActualCount));
    tailCountUpload->Unmap(0, nullptr);

    ScarlettIndirectClampPass::ListScratch tailScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, tailScratch)));
    CHECK(SUCCEEDED(pass.BeginList(tailScratch, 12u)));
    ScarlettIndirectClampPass::BatchJob tailJob{};
    tailJob.source = tailArgsUpload.Get();
    tailJob.count = tailCountUpload.Get();
    tailJob.options.kind = IndirectArgumentKind::DrawInstanced;
    tailJob.options.strideBytes = tailStride;
    tailJob.options.flags = ScarlettIndirectClampPass::kFlagHasCountBuffer;
    tailJob.options.writeCountToScratch = true;
    tailJob.options.syncSourceUavBeforeRead = false;
    // Job 0: count (3) < maxRecords (5), base 0 -> 3 active, 2 zeroed tail records.
    tailJob.options.maxRecords = 5u;
    tailJob.options.countRecordBase = 0u;
    tailJob.options.srcArgsOffsetBytes = 0u;
    tailJob.options.dstArgsOffsetBytes = 0u;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), tailScratch, 300u, 12u, thread, nullptr, 0u, tailJob)));
    // Job 1: partial tail with countRecordBase = 1 -> 2 active, 2 zeroed tail records.
    tailJob.options.maxRecords = 4u;
    tailJob.options.countRecordBase = 1u;
    tailJob.options.srcArgsOffsetBytes = 1u * tailStride;
    tailJob.options.dstArgsOffsetBytes = 104u;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(tailScratch, 300u, 12u, thread, tailJob)));
    // Job 2: exhausted tail (countRecordBase == count) -> 0 active, 0 budget charged.
    tailJob.options.maxRecords = 2u;
    tailJob.options.countRecordBase = 3u;
    tailJob.options.srcArgsOffsetBytes = 3u * tailStride;
    tailJob.options.dstArgsOffsetBytes = 188u;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(tailScratch, 300u, 12u, thread, tailJob)));
    // Job 3: count (3) > maxRecords (2) -> clamped to 2 active.
    tailJob.options.maxRecords = 2u;
    tailJob.options.countRecordBase = 0u;
    tailJob.options.srcArgsOffsetBytes = 0u;
    tailJob.options.dstArgsOffsetBytes = 232u;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(tailScratch, 300u, 12u, thread, tailJob)));
    CHECK(tailScratch.LiveBatchJobCount() == 4u && tailScratch.LiveBatchTotalRecords() == 13u);
    pass.FinalizeListToCommon(list.Get(), tailScratch);
    constexpr UINT tailOutBytes = 276u;
    const UINT tailReadAt = allocReadback(tailOutBytes);
    const UINT tailBudgetAt = allocReadback(8u);
    copyCommon(tailScratch.Arguments(), tailReadAt, tailOutBytes);
    copyCommon(tailScratch.Budget(), tailBudgetAt, 8u);

    // Regression 4: Wide-X compute and kUseThreadDimensions fallback parity in a live batch.
    constexpr UINT wideThreadStride = 24u;
    constexpr UINT wideThreadInput[]{
        0x11111111u, 67440u * 4u, 2u, 1u, 0x20u, 0xfeed0001u,   // divides to 67440x1x1 (wide-X pass-through)
        0x22222222u, 1048577u * 4u, 2u, 1u, 0x20u, 0xfeed0002u, // divides to 1048577x1x1 -> fallback 65535
    };
    ComPtr<ID3D12Resource> wideThreadUpload;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(wideThreadInput), wideThreadUpload.GetAddressOf())));
    CHECK(SUCCEEDED(wideThreadUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, wideThreadInput, sizeof(wideThreadInput));
    wideThreadUpload->Unmap(0, nullptr);

    ScarlettIndirectClampPass::ListScratch wideBatchScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, wideBatchScratch)));
    CHECK(SUCCEEDED(pass.BeginList(wideBatchScratch, 13u)));
    const ScarlettIndirectClampPass::LiveBatchInputSpec wideExtras[]{
        {wideThreadUpload.Get(), 0ull, false},
    };
    ScarlettIndirectClampPass::BatchJob wideJob{};
    wideJob.source = wideUpload.Get();
    wideJob.options.kind = IndirectArgumentKind::Dispatch;
    wideJob.options.strideBytes = wideStride;
    wideJob.options.maxRecords = 3u;
    wideJob.options.srcArgsOffsetBytes = 0u;
    wideJob.options.dstArgsOffsetBytes = 0u;
    wideJob.options.syncSourceUavBeforeRead = false;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), wideBatchScratch, 400u, 13u, thread, wideExtras, 1u, wideJob)));
    wideJob.options.srcArgsOffsetBytes = 3u * wideStride;
    wideJob.options.dstArgsOffsetBytes = 3u * wideStride;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(wideBatchScratch, 400u, 13u, thread, wideJob)));
    ScarlettIndirectClampPass::BatchJob wideThreadJob{};
    wideThreadJob.source = wideThreadUpload.Get();
    wideThreadJob.options.kind = IndirectArgumentKind::Dispatch;
    wideThreadJob.options.strideBytes = wideThreadStride;
    wideThreadJob.options.payloadOffsetBytes = 4u;
    wideThreadJob.options.maxRecords = 2u;
    wideThreadJob.options.flags = ScarlettIndirectClampPass::kFlagXboxDispatchX;
    wideThreadJob.options.threadGroupSize = {4u, 2u, 1u};
    wideThreadJob.options.srcArgsOffsetBytes = 0u;
    wideThreadJob.options.dstArgsOffsetBytes = wideBytes;
    wideThreadJob.options.syncSourceUavBeforeRead = false;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(wideBatchScratch, 400u, 13u, thread, wideThreadJob)));
    pass.FinalizeListToCommon(list.Get(), wideBatchScratch);
    constexpr UINT wideBatchOutBytes = wideBytes + sizeof(wideThreadInput);
    const UINT wideBatchReadAt = allocReadback(wideBatchOutBytes);
    const UINT wideBatchBudgetAt = allocReadback(8u);
    copyCommon(wideBatchScratch.Arguments(), wideBatchReadAt, wideBatchOutBytes);
    copyCommon(wideBatchScratch.Budget(), wideBatchBudgetAt, 8u);

    // Regression 5: kFlagPreservePrefix (CONSTANT + DISPATCH/DispatchX) single vs live-batch parity.
    constexpr UINT prefixStride = 24u;
    constexpr UINT prefixDispatchInput[]{
        0x11110001u, 0x22220001u, 4u, 2u, 1u, 0xaaaa0001u,        // active normal record
        0x11110002u, 0x22220002u, 1048577u, 1u, 1u, 0xaaaa0002u,  // active wide-X overflow -> fallback 65535
        0x11110003u, 0x22220003u, 65535u, 65535u, 1u, 0xaaaa0003u,// active product overflow -> zeroed payload, preserved prefix/trail
        0xdead0001u, 0xdead0002u, 8u, 8u, 1u, 0xdead0003u,        // inactive (record 3 >= count 3) -> full zero
    };
    constexpr UINT prefixDispatchXInput[]{
        0x33330001u, 13u, 5u, 2u, 0x20u, 0xbbbb0001u,             // thread dimensions -> 4x3x2, keep prefix & flags/trail
        0x33330002u, 0u, 5u, 1u, 0x20u, 0xbbbb0002u,              // zero axis -> 0x0x0, keep prefix & flags/trail
    };
    ComPtr<ID3D12Resource> prefixDispatchUpload, prefixDispatchXUpload, prefixCountUpload;
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(prefixDispatchInput), prefixDispatchUpload.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(prefixDispatchXInput), prefixDispatchXUpload.GetAddressOf())));
    CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, sizeof(UINT), prefixCountUpload.GetAddressOf())));
    CHECK(SUCCEEDED(prefixDispatchUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, prefixDispatchInput, sizeof(prefixDispatchInput));
    prefixDispatchUpload->Unmap(0, nullptr);
    CHECK(SUCCEEDED(prefixDispatchXUpload->Map(0, &noRead, &cpu)));
    std::memcpy(cpu, prefixDispatchXInput, sizeof(prefixDispatchXInput));
    prefixDispatchXUpload->Unmap(0, nullptr);
    CHECK(SUCCEEDED(prefixCountUpload->Map(0, &noRead, &cpu)));
    const UINT prefixActualCount = 3u;
    std::memcpy(cpu, &prefixActualCount, sizeof(prefixActualCount));
    prefixCountUpload->Unmap(0, nullptr);

    ScarlettIndirectClampPass::BatchJob prefixJobA{};
    prefixJobA.source = prefixDispatchUpload.Get();
    prefixJobA.count = prefixCountUpload.Get();
    prefixJobA.options.kind = IndirectArgumentKind::Dispatch;
    prefixJobA.options.strideBytes = prefixStride;
    prefixJobA.options.payloadOffsetBytes = 8u;
    prefixJobA.options.maxRecords = 4u;
    prefixJobA.options.flags =
        ScarlettIndirectClampPass::kFlagPreservePrefix | ScarlettIndirectClampPass::kFlagHasCountBuffer;
    prefixJobA.options.writeCountToScratch = true;
    prefixJobA.options.dstArgsOffsetBytes = 0u;
    prefixJobA.options.syncSourceUavBeforeRead = false;

    constexpr UINT prefixJobABytes = sizeof(prefixDispatchInput) + sizeof(UINT);
    ScarlettIndirectClampPass::BatchJob prefixJobB{};
    prefixJobB.source = prefixDispatchXUpload.Get();
    prefixJobB.options.kind = IndirectArgumentKind::Dispatch;
    prefixJobB.options.strideBytes = prefixStride;
    prefixJobB.options.payloadOffsetBytes = 4u;
    prefixJobB.options.maxRecords = 2u;
    prefixJobB.options.flags =
        ScarlettIndirectClampPass::kFlagPreservePrefix | ScarlettIndirectClampPass::kFlagXboxDispatchX;
    prefixJobB.options.threadGroupSize = {4u, 2u, 1u};
    prefixJobB.options.dstArgsOffsetBytes = prefixJobABytes;
    prefixJobB.options.syncSourceUavBeforeRead = false;

    ScarlettIndirectClampPass::ListScratch prefixSingleScratch, prefixBatchScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, prefixSingleScratch)));
    CHECK(SUCCEEDED(pass.BeginList(prefixSingleScratch, 14u)));
    CHECK(SUCCEEDED(pass.Record(list.Get(), prefixSingleScratch, prefixJobA.source, prefixJobA.count, prefixJobA.options)));
    CHECK(SUCCEEDED(pass.Record(list.Get(), prefixSingleScratch, prefixJobB.source, nullptr, prefixJobB.options)));
    pass.FinalizeListToCommon(list.Get(), prefixSingleScratch);

    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, prefixBatchScratch)));
    CHECK(SUCCEEDED(pass.BeginList(prefixBatchScratch, 15u)));
    const ScarlettIndirectClampPass::LiveBatchInputSpec prefixExtras[]{
        {prefixDispatchXUpload.Get(), 0ull, false},
    };
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list.Get(), prefixBatchScratch, 500u, 15u, thread, prefixExtras, 1u, prefixJobA)));
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(prefixBatchScratch, 500u, 15u, thread, prefixJobB)));
    pass.FinalizeListToCommon(list.Get(), prefixBatchScratch);

    constexpr UINT prefixOutBytes = prefixJobABytes + sizeof(prefixDispatchXInput);
    const UINT prefixSingleReadAt = allocReadback(prefixOutBytes);
    const UINT prefixSingleBudgetAt = allocReadback(8u);
    const UINT prefixBatchReadAt = allocReadback(prefixOutBytes);
    const UINT prefixBatchBudgetAt = allocReadback(8u);
    CHECK(rbCursor <= kReadbackBytes);
    copyCommon(prefixSingleScratch.Arguments(), prefixSingleReadAt, prefixOutBytes);
    copyCommon(prefixSingleScratch.Budget(), prefixSingleBudgetAt, 8u);
    copyCommon(prefixBatchScratch.Arguments(), prefixBatchReadAt, prefixOutBytes);
    copyCommon(prefixBatchScratch.Budget(), prefixBatchBudgetAt, 8u);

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

    // A new recording resets the budget even if the scratch is reused after GPU completion.
    CHECK(SUCCEEDED(allocator->Reset()));
    CHECK(SUCCEEDED(list->Reset(allocator.Get(), nullptr)));
    CHECK(SUCCEEDED(pass.BeginList(grown, 3u)));
    guarded.dstArgsOffsetBytes = 0u;
    CHECK(SUCCEEDED(pass.Record(list.Get(), grown, guardUpload.Get(), nullptr, guarded)));
    pass.FinalizeListToCommon(list.Get(), grown);
    copyCommon(grown.Arguments(), 608u, 16u);
    copyCommon(grown.Budget(), 624u, 8u);
    CHECK(SUCCEEDED(list->Close()));
    queue->ExecuteCommandLists(1, lists);
    CHECK(SUCCEEDED(queue->Signal(fence.Get(), 2u)));
    const HANDLE event2 = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(event2);
    CHECK(SUCCEEDED(fence->SetEventOnCompletion(2u, event2)));
    const DWORD wait2 = WaitForSingleObject(event2, 30000u);
    CloseHandle(event2);
    CHECK(wait2 == WAIT_OBJECT_0 && fence->GetCompletedValue() == 2u);
    CHECK(SUCCEEDED(device->GetDeviceRemovedReason()));

    const D3D12_RANGE readRange{0, rbCursor};
    CHECK(SUCCEEDED(readback->Map(0, &readRange, &cpu)));
    const auto* words = static_cast<const UINT*>(cpu);
    if (probeMesh) {
        for (const auto& probe : meshProbes) {
            void* meshData = nullptr;
            const D3D12_RANGE range{0u, ScarlettIndirectClampPass::kMeshProbeBytes};
            CHECK(SUCCEEDED(probe->Map(0u, &range, &meshData)) && meshData);
            const UINT expected[]{7u, 7u, 1u, 1u};
            const bool exact = std::memcmp(static_cast<const UINT*>(meshData) + 2u, expected, sizeof(expected)) == 0;
            probe->Unmap(0u, &noRead);
            CHECK(exact);
        }
    }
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
    const UINT expectedGrown[]{1024u, 1024u, 1u, 0u, 3u, 1u, 4u, 5u};
    const UINT expectedReset[]{3u, 1u, 4u, 5u};
    CHECK(std::memcmp(words + 512u / 4u, expectedGuard, sizeof(expectedGuard)) == 0);
    CHECK(std::memcmp(words + 560u / 4u, expectedGrown, sizeof(expectedGrown)) == 0);
    CHECK(words[592u / 4u] == (1u << 27) + 3u && words[596u / 4u] == 3u);
    {
        // The opt-in probe must report the same diagnostic counters.
        void* probeData = nullptr;
        const D3D12_RANGE probeRead{0u, ScarlettIndirectClampPass::kBudgetBytes};
        CHECK(SUCCEEDED(budgetProbe->Map(0u, &probeRead, &probeData)) && probeData);
        const bool same = std::memcmp(probeData, words + 592u / 4u, ScarlettIndirectClampPass::kBudgetBytes) == 0;
        const D3D12_RANGE noWrites{};
        budgetProbe->Unmap(0u, &noWrites);
        CHECK(same);
    }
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
        const UINT zeros[4]{};
        for (UINT i = 0; i < aggregateRecords; ++i) {
            const UINT* actual = words + start / 4u + i * 4u;
            const UINT* expected = aggregateInput.data() + i * 4u;
            if (i >= aggregateActive) {
                CHECK(std::memcmp(actual, zeros, sizeof(zeros)) == 0);
            } else if (i == 1u) {
                // Existing individual record validation, not cumulative admission.
                CHECK(actual[0] == 0u && actual[1] == 0u);
                CHECK(actual[2] == expected[2] && actual[3] == expected[3]);
            } else {
                // Every individually valid record must survive regardless of
                // previous group, batch round or recording work count.
                CHECK(std::memcmp(actual, expected, sizeof(zeros)) == 0);
            }
        }
        CHECK(words[(start + aggregateBytes) / 4u] == aggregateActive);
        CHECK(words[(start + aggregateSpan) / 4u] == (aggregateActive - 2u) * aggregateCost + 3u);
        CHECK(words[(start + aggregateSpan + 4u) / 4u] == 1u);
    }

    // Verify Regression 1: heterogeneous multi-record batching + inline reset.
    const UINT expectedHet[]{
        // Job 0: DrawInstanced x2
        6u, 2u, 10u, 3u,
        9u, 4u, 20u, 5u,
        // Job 1: DrawIndexed x2 (with signed negative BaseVertex and trailing dword)
        12u, 2u, 4u, 0xfffffffeu, 1u, 0x778899aau,
        15u, 1u, 8u, 0xfffffffcu, 2u, 0x11223344u,
        // Job 2 + 2b: Dispatch + DispatchX
        3u, 2u, 1u, 0x12345678u, 0u, 0u,
        2u, 2u, 1u, 0x20u, 0u, 0u,
        // Job 3: DispatchMesh Xbox MeshX x2 (second exceeds 65535 -> suppressed)
        5u, 1u, 1u, 0xaaaa1111u, 0xbbbb2222u, 0u,
        0u, 0u, 0u, 0xcccc3333u, 0xdddd4444u, 0u,
    };
    static_assert(sizeof(expectedHet) == hetOutBytes);
    CHECK(std::memcmp(words + hetReadAt / 4u, expectedHet, sizeof(expectedHet)) == 0);
    CHECK(words[hetBudgetAt / 4u] == 1367u && words[hetBudgetAt / 4u + 1u] == 1u);
    for (UINT b = 0u; b < 8u; ++b) {
        const UINT* expectedRec = ((b & 1u) == 0u) ? (expectedHet + 0u) : (expectedHet + 4u);
        CHECK(std::memcmp(words + (reclaimReadAt + b * 16u) / 4u, expectedRec, 16u) == 0);
    }

    // Verify Regression 2: hazard split across GPU copy + UPLOAD-only batch isolation.
    const UINT expectedHaz[]{
        10u, 2u, 3u, 4u,
        20u, 3u, 5u, 6u,
        77u, 5u, 8u, 9u,
        6u, 2u, 10u, 3u,
        12u, 2u, 4u, 0xfffffffeu, 1u, 0x778899aau,
    };
    static_assert(sizeof(expectedHaz) == hazOutBytes);
    CHECK(std::memcmp(words + hazReadAt / 4u, expectedHaz, sizeof(expectedHaz)) == 0);

    // Verify Regression 3: counted tail boundaries in a single live batch.
    const UINT expectedTail[]{
        // Job 0: 3 active + 2 zeroed + count 3
        10u, 1u, 100u, 1u, 0xa001u,
        20u, 2u, 200u, 2u, 0xa002u,
        30u, 3u, 300u, 3u, 0xa003u,
        0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u,
        3u,
        // Job 1: base 1 -> 2 active + 2 zeroed + count 2
        20u, 2u, 200u, 2u, 0xa002u,
        30u, 3u, 300u, 3u, 0xa003u,
        0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u,
        2u,
        // Job 2: base 3 >= count 3 -> 0 active + count 0
        0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u,
        0u,
        // Job 3: count 3 > maxRecords 2 -> 2 active + count 2
        10u, 1u, 100u, 1u, 0xa001u,
        20u, 2u, 200u, 2u, 0xa002u,
        2u,
    };
    static_assert(sizeof(expectedTail) == tailOutBytes);
    CHECK(std::memcmp(words + tailReadAt / 4u, expectedTail, sizeof(expectedTail)) == 0);
    CHECK(words[tailBudgetAt / 4u] == 320u && words[tailBudgetAt / 4u + 1u] == 0u);

    // Verify Regression 4: wide-X compute and thread-dimension fallback parity in live batch.
    const UINT expectedWideThread[]{
        67440u, 1u, 1u, 0x20u, 0xfeed0001u, 0u,
        65535u, 1u, 1u, 0x20u, 0xfeed0002u, 0u,
    };
    CHECK(std::memcmp(words + wideBatchReadAt / 4u, expectedWide, sizeof(expectedWide)) == 0);
    CHECK(std::memcmp(words + (wideBatchReadAt + wideBytes) / 4u, expectedWideThread, sizeof(expectedWideThread)) == 0);
    const UINT expectedWideBatchCost = expectedWideCost + (67440u + 65535u) * 64u;
    CHECK(words[wideBatchBudgetAt / 4u] == expectedWideBatchCost &&
          words[wideBatchBudgetAt / 4u + 1u] == 3u);

    // Verify Regression 5: kFlagPreservePrefix single Record and live-batch parity.
    const UINT expectedPrefix[]{
        // Job A: 2-dword prefix + Dispatch + 1-dword trail, counted (3 of 4 active) + written count.
        0x11110001u, 0x22220001u, 4u, 2u, 1u, 0xaaaa0001u,
        0x11110002u, 0x22220002u, 65535u, 1u, 1u, 0xaaaa0002u,
        0x11110003u, 0x22220003u, 0u, 0u, 0u, 0xaaaa0003u,
        0u, 0u, 0u, 0u, 0u, 0u,
        3u,
        // Job B: 1-dword prefix + DispatchX (thread dims 4x2x1) + flags + 1-dword trail.
        0x33330001u, 4u, 3u, 2u, 0x20u, 0xbbbb0001u,
        0x33330002u, 0u, 0u, 0u, 0x20u, 0xbbbb0002u,
    };
    static_assert(sizeof(expectedPrefix) == prefixOutBytes);
    const UINT expectedPrefixCost = (8u + 65535u + 24u) * 64u;
    for (const auto [readAt, budgetAt] : std::array<std::pair<UINT, UINT>, 2>{
             {{prefixSingleReadAt, prefixSingleBudgetAt}, {prefixBatchReadAt, prefixBatchBudgetAt}}}) {
        CHECK(std::memcmp(words + readAt / 4u, expectedPrefix, sizeof(expectedPrefix)) == 0);
        CHECK(words[budgetAt / 4u] == expectedPrefixCost && words[budgetAt / 4u + 1u] == 2u);
    }

    readback->Unmap(0, &noRead);

    // Regression 6: Byte-range WriteLog, duplicate-job dedup, walking Window(<=64),
    // and consecutive 1-record ExecuteIndirect merge state invariants.
    {
        ComPtr<ID3D12CommandAllocator> uAlloc;
        ComPtr<ID3D12GraphicsCommandList> uList;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(uAlloc.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, uAlloc.Get(), nullptr, IID_PPV_ARGS(uList.GetAddressOf()))));
        ComPtr<ID3D12Resource> ringBuf;
        CHECK(SUCCEEDED(MakeBuffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, 4096u, ringBuf.GetAddressOf())));

        ScarlettIndirectClampPass::ListScratch uScratch;
        CHECK(SUCCEEDED(pass.AcquireListScratch(8192u, uScratch)));
        CHECK(SUCCEEDED(pass.BeginList(uScratch, 77u)));

        ScarlettIndirectClampPass::BatchJob rJob{};
        rJob.source = ringBuf.Get();
        rJob.options.kind = IndirectArgumentKind::DrawInstanced;
        rJob.options.strideBytes = 16u;
        rJob.options.maxRecords = 1u;
        rJob.options.srcArgsOffsetBytes = 1024u;
        rJob.options.dstArgsOffsetBytes = 0u;
        rJob.options.syncSourceUavBeforeRead = true;
        CHECK(SUCCEEDED(pass.OpenLiveBatch(uList.Get(), uScratch, 700u, 77u, thread, nullptr, 0u, rJob)));

        // Duplicate-job dedup returns the existing scratch offset without allocating.
        UINT64 dupDst = UINT64_MAX;
        CHECK(uScratch.TryFindDuplicateLiveBatchJob(700u, 77u, thread, rJob, dupDst));
        CHECK(dupDst == 0ull);

        // Disjoint write [0, 256) keeps the open batch alive for reads at [1024, ...).
        CHECK(!uScratch.InvalidateLiveBatchRange(ringBuf.Get(), 0ull, 256ull));
        CHECK(uScratch.HasOpenLiveBatch());
        CHECK(uScratch.TryFindDuplicateLiveBatchJob(700u, 77u, thread, rJob, dupDst) && dupDst == 0ull);

        // Appending a job that reads inside the written [0, 256) range must report EpochChanged!
        auto staleReadJob = rJob;
        staleReadJob.options.srcArgsOffsetBytes = 64u;
        staleReadJob.options.dstArgsOffsetBytes = 16u;
        CHECK(uScratch.CheckLiveBatchAppend(700u, 77u, thread, staleReadJob) == AppendStatus::EpochChanged);
        CHECK(pass.AppendLiveBatchJob(uScratch, 700u, 77u, thread, staleReadJob) == E_INVALIDARG);

        // Appending a job reading disjoint bytes [1040, 1056) succeeds and triggers walking window.
        uScratch.NoteSingleRecordClamped(ringBuf.Get(), 1024u, rJob.options);
        auto walkJob = rJob;
        walkJob.options.srcArgsOffsetBytes = 1040u;
        walkJob.options.dstArgsOffsetBytes = 16u;
        CHECK(uScratch.ShouldOpenWalkingWindow(ringBuf.Get(), 1040u, walkJob.options));
        walkJob.options.maxRecords = ScarlettIndirectClampPass::kMaxWalkingWindowRecords;
        CHECK(uScratch.CheckLiveBatchAppend(700u, 77u, thread, walkJob) == AppendStatus::Ready);
        CHECK(SUCCEEDED(pass.AppendLiveBatchJob(uScratch, 700u, 77u, thread, walkJob)));
        uScratch.RegisterWalkingWindow(
            ringBuf.Get(), rJob.options, 1040u, 16u, ScarlettIndirectClampPass::kMaxWalkingWindowRecords);

        // Verify walking window O(1) hits across all 64 slots and miss past end.
        for (UINT k = 0u; k < ScarlettIndirectClampPass::kMaxWalkingWindowRecords; ++k) {
            UINT64 winDst = UINT64_MAX;
            CHECK(uScratch.TryLookupWalkingWindow(
                700u, 77u, thread, ringBuf.Get(), 1040u + UINT64{k} * 16u, rJob.options, winDst));
            CHECK(winDst == 16u + UINT64{k} * 16u);
        }
        UINT64 oobDst = 0ull;
        CHECK(!uScratch.TryLookupWalkingWindow(
            700u, 77u, thread, ringBuf.Get(),
            1040u + UINT64{ScarlettIndirectClampPass::kMaxWalkingWindowRecords} * 16u,
            rJob.options, oobDst));

        // Overlapping write invalidates the walking window and evicts the overlapped slot.
        CHECK(uScratch.InvalidateLiveBatchRange(ringBuf.Get(), 1100ull, 1120ull));
        CHECK(!uScratch.TryLookupWalkingWindow(
            700u, 77u, thread, ringBuf.Get(), 1040u, rJob.options, oobDst));
        CHECK(!uScratch.HasOpenLiveBatch());

        // Consecutive 1-record ExecuteIndirect merge state: contiguous merge up to 64,
        // auto-flush on cap, non-contiguous gap, or stateEpoch change.
        auto* fakeSig = reinterpret_cast<ID3D12CommandSignature*>(static_cast<uintptr_t>(0x1000u));
        auto* fakeSig2 = reinterpret_cast<ID3D12CommandSignature*>(static_cast<uintptr_t>(0x2000u));
        ScarlettIndirectClampPass::PendingMergedExec flushed{};
        bool didFlush = false;
        for (UINT k = 0u; k < ScarlettIndirectClampPass::kMaxMergedExecRecords; ++k) {
            CHECK(uScratch.TryAccumulateMergedExec(
                fakeSig, uScratch.Arguments(), UINT64{k} * 16u, 16u, 1u, flushed, didFlush));
            CHECK(!didFlush);
        }
        // 65th contiguous draw flushes the 64-record run and starts a new 1-record run.
        CHECK(uScratch.TryAccumulateMergedExec(
            fakeSig, uScratch.Arguments(),
            UINT64{ScarlettIndirectClampPass::kMaxMergedExecRecords} * 16u, 16u, 1u, flushed, didFlush));
        CHECK(didFlush && flushed.count == ScarlettIndirectClampPass::kMaxMergedExecRecords &&
              flushed.firstDstOffset == 0ull && flushed.cmdSig == fakeSig);
        // State epoch change flushes immediately.
        CHECK(uScratch.TryAccumulateMergedExec(
            fakeSig, uScratch.Arguments(),
            UINT64{ScarlettIndirectClampPass::kMaxMergedExecRecords + 1u} * 16u, 16u, 2u, flushed, didFlush));
        CHECK(didFlush && flushed.count == 1u && flushed.stateEpoch == 1u);
        // Signature change flushes immediately.
        CHECK(uScratch.TryAccumulateMergedExec(
            fakeSig2, uScratch.Arguments(), 2048u, 16u, 2u, flushed, didFlush));
        CHECK(didFlush && flushed.count == 1u && flushed.cmdSig == fakeSig);
        CHECK(uScratch.TakePendingMergedExec(flushed) && flushed.count == 1u &&
              flushed.cmdSig == fakeSig2 && flushed.firstDstOffset == 2048u);
        CHECK(!uScratch.HasPendingMergedExec());

        pass.FinalizeListToCommon(uList.Get(), uScratch);
        CHECK(SUCCEEDED(uList->Close()));
    }

    if (TestPhase13GbufferPipelineDiagExtras(device.Get(), queue.Get()) != 0) {
        return 1;
    }
    if (TestPhase15RootVaAndTrackerContracts() != 0) {
        return 1;
    }
    if (TestPhase16DirectBindlessShadowSyncContracts(device.Get(), queue.Get()) != 0) {
        return 1;
    }

    std::puts("PASS: console mesh record layouts, single/batch parity and wide-X fallback");
    std::puts("PASS: all valid GPU indirect records preserved beyond former quota, standalone and batch; exact counted tail");
    std::puts("PASS: independent record conversion and diagnostic counters across scratch growth and reset");
    std::puts("PASS: 12 Graphics Indirect records, intervening GPU producer and signed indexed base vertex");
    std::puts("PASS: GPU-written indirect payloads, large group counts, counted chunks and DispatchX flags");
    std::puts("PASS: multi-record heterogeneous batching, tail reclamation, hazard split, counted tail and wide-X live-batch parity");
    std::puts("PASS: kFlagPreservePrefix CONSTANT+DISPATCH/DispatchX single and live-batch parity");
    std::puts("PASS: byte-range WriteLog, duplicate-job dedup, walking Window(<=64), and merged ExecuteIndirect invariants");
    std::puts("PASS: Phase 13 Frame-13 indirect/CS-UAV/bindless-PS GPU readbacks, cross-ref, zero-texel detection and sentinel guard");
    std::puts("PASS: Phase 15 targeted buffer-UAV epoch isolation and short-tail root CBV range contracts");
    std::puts("PASS: Phase 16 direct-bindless buffer shadow epoch isolation and unaligned +16B GPU copy parity");
    return 0;
}
