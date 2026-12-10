#pragma once

#include "../../hwrt/scarlett_hwrt.h"
#include "../../memory/scarlett_sparse_buffer_pool.h"
#include "../../test_common_runner.h"
#include "../../uma_upload/uma_auxiliary_queue_wait.h"
#include "../fixtures/device_fixture.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace pc_compat::tests::resources {

// Real-GPU + CPU oracle for C04 (sparse tile unmap/map/copy chronological ordering,
// deferred consumer-fence tile unmap, immediate remap GPU consumer-fence wait,
// CPU timeout and tile-only failed-signal retirement, multi-slot allocator/list reset,
// contiguous copy coalescing) and P08
// (2 MiB Geometry sparse chunk granularity, 2 MiB AsSlabPool / 1 MiB standalone).
inline pc_compat::test_runner::CaseResult RunC04SparseCrossQueueAndP08Oracle(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::memory::AsSlabPool;
    using pc_compat::memory::CardBufferBudgetPool;
    using pc_compat::memory::CardBufferHeapPool;
    using pc_compat::memory::SparseBuffer;
    using pc_compat::memory::SparseBufferClass;
    using pc_compat::memory::SparseChunkBytesForClass;
    using pc_compat::memory::SparseCopyQueue;
    using pc_compat::memory::SparseCopyQueueStats;
    using pc_compat::test_runner::CaseResult;
    using pc_compat::uma_upload::ConsumerQueueFencePoint;
    using pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry;

    // 1. P08-B compile-time sizing invariants (2 MiB Geometry chunks, 2 MiB AsSlabs / 1 MiB standalone).
    static_assert(SparseChunkBytesForClass(SparseBufferClass::Geometry) == 2ull * 1024ull * 1024ull);
    static_assert(AsSlabPool::kSlabBytes == 2ull * 1024ull * 1024ull);
    static_assert(AsSlabPool::kStandaloneThresholdBytes == 1ull * 1024ull * 1024ull);

    pc_compat::test_fixtures::NativeDeviceFixture holder;
    if (FAILED(holder.InitializeFromExisting(existingDevice)) || !holder) {
        return CaseResult::Blocked("D3D12CreateDevice unavailable for C04/P08 oracle");
    }
    ID3D12Device* const dev = holder.Device();

    auto cleanupMod = [&]() noexcept {
        if (dev) {
            if (auto cq = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(dev)) {
                static_cast<void>(cq->FlushAndWaitCpu());
            }
            static_cast<void>(CardBufferHeapPool::Instance().TrimEmptyHeaps(dev, 0u));
        }
        holder.Reset();
    };

    const auto fail = [&](const std::string& msg) -> CaseResult {
        cleanupMod();
        return CaseResult::Fail(msg);
    };

    // 2. P08-B AsSlabPool (2 MiB slabs / 1 MiB standalone threshold) + 2 MiB SparseBuffer Geometry check.
    {
        AsSlabPool asPool;
        std::vector<std::shared_ptr<AsSlabPool::Lease>> packed;
        packed.reserve(32u);
        for (int i = 0; i < 32; ++i) {
            auto lease = asPool.Allocate(dev, 16ull * 1024ull);
            if (!lease || !lease->Resource() || lease->IsStandalone() ||
                (lease->OffsetBytes() % AsSlabPool::kAsAlignBytes) != 0ull ||
                (lease->GpuVa() % AsSlabPool::kAsAlignBytes) != 0ull) {
                return fail("P08 AsSlabPool packed 16 KiB lease failed");
            }
            packed.push_back(std::move(lease));
        }
        // 1.5 MiB exceeds the new 1 MiB standalone threshold (previously 2 MiB).
        auto midStandalone = asPool.Allocate(dev, 1536ull * 1024ull);
        const auto asStats = asPool.SnapshotStats();
        if (!midStandalone || !midStandalone->IsStandalone() ||
            asStats.liveSlabs != 1ull ||
            asStats.slabBackingBytes != AsSlabPool::kSlabBytes ||
            asStats.packedLeaseCount != 32ull ||
            asStats.standaloneCount != 1ull) {
            return fail("P08 AsSlabPool 2 MiB slab / 1 MiB standalone stats mismatch");
        }
        packed.clear();
        midStandalone.reset();
        asPool.TrimEmptySlabs(0u);
        const auto asAfter = asPool.SnapshotStats();
        if (asAfter.liveSlabs != 0ull || asAfter.packedLeaseCount != 0ull || asAfter.standaloneCount != 0ull) {
            return fail("P08 AsSlabPool did not release empty slabs symmetrically");
        }

        auto geoBuf = SparseBuffer::Create(
            dev, 4ull * 1024ull * 1024ull, SparseBufferClass::Geometry,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        if (!geoBuf || !geoBuf->Resource() || !geoBuf->PinRange(0ull, 256ull * 1024ull)) {
            return fail("P08-B SparseBuffer Geometry 2 MiB chunk create/pin failed");
        }
        if (!geoBuf->IsHardwareFallback() &&
            (geoBuf->MappedChunkCount() != 1ull ||
             geoBuf->MappedBytes() != 2ull * 1024ull * 1024ull ||
             !geoBuf->IsRangeFullyMapped(0ull, 256ull * 1024ull) ||
             geoBuf->IsRangeFullyMapped(2ull * 1024ull * 1024ull, 256ull * 1024ull))) {
            geoBuf->UnpinRange(0ull, 256ull * 1024ull);
            return fail("P08-B SparseBuffer Geometry did not map 2 MiB chunk granularity or IsRangeFullyMapped mismatch");
        }
        geoBuf->UnpinRange(0ull, 256ull * 1024ull);
        static_cast<void>(geoBuf->UnmapIdleChunks(::GetTickCount64(), /*forceAllUnpinned=*/true));
        geoBuf.reset();
        if (auto cq = pc_compat::memory::SparseCopyQueueRegistry::Instance().Find(dev)) {
            static_cast<void>(cq->FlushAndWaitCpu());
        }
        static_cast<void>(CardBufferHeapPool::Instance().TrimEmptyHeaps(dev, 0u));
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) ||
        opts.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_1) {
        cleanupMod();
        return CaseResult::Skip("D3D12 TiledResourcesTier < Tier1; skipping GPU sparse tile C04 oracles");
    }

    // Create dedicated Direct consumer queue + fence + gate fence + command allocators/lists.
    D3D12_COMMAND_QUEUE_DESC directDesc{};
    directDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> directQueue;
    ComPtr<ID3D12Fence> directFence;
    ComPtr<ID3D12Fence> gateFence;
    if (FAILED(dev->CreateCommandQueue(&directDesc, IID_PPV_ARGS(directQueue.GetAddressOf()))) || !directQueue ||
        FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(directFence.GetAddressOf()))) || !directFence ||
        FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gateFence.GetAddressOf()))) || !gateFence) {
        return fail("Failed to create Direct consumer queue/fences for C04 oracle");
    }
    HANDLE waitEv = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!waitEv) {
        return fail("CreateEventW failed in C04 oracle");
    }
    auto waitFence = [&](ID3D12Fence* f, UINT64 val) noexcept -> HRESULT {
        return pc_compat::WaitForFenceProgress(f, val, 5000u);
    };

    auto makeReadback = [&](UINT64 bytes, ComPtr<ID3D12Resource>& out) noexcept -> bool {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        hp.CreationNodeMask = 1u;
        hp.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(dev->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(out.GetAddressOf()))) && out != nullptr;
    };

    auto verifyReadbackDword = [](ID3D12Resource* rb, UINT64 bytes, uint32_t expected) noexcept -> bool {
        const D3D12_RANGE range{0u, static_cast<SIZE_T>(bytes)};
        void* p = nullptr;
        if (FAILED(rb->Map(0u, &range, &p)) || !p) return false;
        const auto* words = static_cast<const uint32_t*>(p);
        const size_t count = static_cast<size_t>(bytes / sizeof(uint32_t));
        bool ok = true;
        for (size_t i = 0u; i < count; ++i) {
            if (words[i] != expected) {
                ok = false;
                break;
            }
        }
        constexpr D3D12_RANGE kWriteNone{0u, 0u};
        rb->Unmap(0u, &kWriteNone);
        return ok;
    };

    constexpr UINT64 kTileBytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES; // 64 KiB
    D3D12_RESOURCE_DESC resDesc{};
    resDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resDesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    resDesc.Width = 2ull * kTileBytes;
    resDesc.Height = 1u;
    resDesc.DepthOrArraySize = 1u;
    resDesc.MipLevels = 1u;
    resDesc.SampleDesc.Count = 1u;
    resDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    resDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> reservedBuf;
    if (FAILED(dev->CreateReservedResource(
            &resDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(reservedBuf.GetAddressOf()))) || !reservedBuf) {
        ::CloseHandle(waitEv);
        return fail("CreateReservedResource failed in C04 oracle");
    }

    auto copyQueue = std::make_shared<SparseCopyQueue>(dev);
    if (!copyQueue->Initialize()) {
        ::CloseHandle(waitEv);
        return fail("SparseCopyQueue::Initialize failed in C04 oracle");
    }

    std::vector<ComPtr<ID3D12CommandAllocator>> retainedDirectAllocs;
    std::vector<ComPtr<ID3D12GraphicsCommandList>> retainedDirectLists;
    auto submitDirectCopy = [&](ID3D12Resource* src, UINT64 srcOff, ID3D12Resource* dst, UINT64 bytes,
                                UINT64 signalVal, bool waitGate, UINT64 gateVal) noexcept -> bool {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                          IID_PPV_ARGS(list.GetAddressOf())))) {
            return false;
        }
        list->CopyBufferRegion(dst, 0ull, src, srcOff, bytes);
        if (FAILED(list->Close())) return false;
        if (waitGate && FAILED(directQueue->Wait(gateFence.Get(), gateVal))) return false;
        ID3D12CommandList* const lists[1]{list.Get()};
        directQueue->ExecuteCommandLists(1u, lists);
        if (FAILED(directQueue->Signal(directFence.Get(), signalVal))) return false;
        try {
            retainedDirectAllocs.push_back(std::move(alloc));
            retainedDirectLists.push_back(std::move(list));
        } catch (...) {
            return false;
        }
        return true;
    };

    auto stagePattern = [&](UINT64 dstOff, UINT64 bytes, uint32_t dwordVal,
                            const std::shared_ptr<SparseCopyQueue::StagedRangeUse>& rangeUse = {}) noexcept -> bool {
        SparseCopyQueue::StagingWriteGuard guard;
        if (!copyQueue->BeginStagedCopy(reservedBuf, dstOff, bytes, guard, rangeUse) || !guard.mappedPtr) {
            return false;
        }
        auto* outWords = reinterpret_cast<uint32_t*>(guard.mappedPtr);
        const size_t count = static_cast<size_t>(bytes / sizeof(uint32_t));
        for (size_t i = 0u; i < count; ++i) {
            outWords[i] = dwordVal;
        }
        return true;
    };

    UINT64 directFenceSeq = 0ull;

    // 3. C04 Oracle A: Single-batch chronological Copy -> Unmap proof on shared physical tile.
    //    Both tile 0 and tile 1 alias leaseShared. Clear to 0, then in ONE unflushed batch
    //    Copy(0xCCCCCCCC -> tile 0) followed by Unmap(tile 0 -> NULL). Reading tile 1 MUST see
    //    0xCCCCCCCC (proving Copy ran strictly BEFORE Unmap; the old unmap-first bug dropped the write).
    {
        auto leaseShared = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        ComPtr<ID3D12Resource> rbTile1;
        if (!leaseShared || !makeReadback(kTileBytes, rbTile1)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle A lease/readback alloc failed");
        }
        copyQueue->QueueTileMap(reservedBuf, 0u, leaseShared);
        copyQueue->QueueTileMap(reservedBuf, 1u, leaseShared);
        if (!stagePattern(0ull, kTileBytes, 0x00000000u) || FAILED(copyQueue->FlushAndWaitCpu())) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle A seed zero failed");
        }
        // Single unflushed batch: Copy(tile 0, 0xCCCCCCCC) -> Unmap(tile 0).
        if (!stagePattern(0ull, kTileBytes, 0xCCCCCCCCu)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle A stage 0xCCCCCCCC failed");
        }
        copyQueue->QueueTileUnmap(reservedBuf, 0u, 1u, nullptr);
        if (FAILED(pc_compat::memory::SparseCopyQueueTestAccess::FlushAndQueueGpuWait(*copyQueue, directQueue.Get())) ||
            !submitDirectCopy(reservedBuf.Get(), kTileBytes, rbTile1.Get(), kTileBytes, ++directFenceSeq, false, 0ull) ||
            FAILED(waitFence(directFence.Get(), directFenceSeq))) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle A GPU copy/wait failed");
        }
        if (!verifyReadbackDword(rbTile1.Get(), kTileBytes, 0xCCCCCCCCu)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle A FAILED: Unmap reordered ahead of Copy in single batch");
        }
        copyQueue->QueueTileUnmap(reservedBuf, 1u, 1u, leaseShared);
        if (FAILED(copyQueue->FlushAndWaitCpu())) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle A cleanup unmap failed");
        }
    }

    // 4. C04 Oracle B: Single-batch multi-phase Map(A) -> Copy1(0xAA) -> Unmap(A) -> Map(B) -> Copy2(0xBB).
    //    Verifies sub-batch CmdSlot splitting (zero Reset() on in-flight allocator) & exact final bytes.
    {
        auto leaseA = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        auto leaseB = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        ComPtr<ID3D12Resource> rbFinal;
        if (!leaseA || !leaseB || !makeReadback(kTileBytes, rbFinal)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle B alloc failed");
        }
        SparseCopyQueueStats beforeSt{};
        copyQueue->AccumulateStats(beforeSt);

        copyQueue->QueueTileMap(reservedBuf, 0u, leaseA);
        if (!stagePattern(0ull, kTileBytes, 0xAAAAAAAAu)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle B stage A failed");
        }
        copyQueue->QueueTileUnmap(reservedBuf, 0u, 1u, leaseA);
        copyQueue->QueueTileMap(reservedBuf, 0u, leaseB);
        if (!stagePattern(0ull, kTileBytes, 0xBBBBBBBBu)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle B stage B failed");
        }
        if (FAILED(pc_compat::memory::SparseCopyQueueTestAccess::FlushAndQueueGpuWait(*copyQueue, directQueue.Get())) ||
            !submitDirectCopy(reservedBuf.Get(), 0ull, rbFinal.Get(), kTileBytes, ++directFenceSeq, false, 0ull) ||
            FAILED(waitFence(directFence.Get(), directFenceSeq))) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle B GPU submit/wait failed");
        }
        SparseCopyQueueStats afterSt{};
        copyQueue->AccumulateStats(afterSt);
        if ((afterSt.copyBatchesSubmitted - beforeSt.copyBatchesSubmitted) < 2ull) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle B did not split multi-phase Copy1 -> Unmap -> Map -> Copy2 across CmdSlots");
        }
        if (!verifyReadbackDword(rbFinal.Get(), kTileBytes, 0xBBBBBBBBu)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle B readback mismatch (expected 0xBBBBBBBB)");
        }
        copyQueue->QueueTileUnmap(reservedBuf, 0u, 1u, leaseB);
        static_cast<void>(copyQueue->FlushAndWaitCpu());
    }

    // 5. C04 Oracle C + D: Consumer-queue fence deferred unmap AND immediate tile remap ordering.
    {
        struct ProviderState {
            ID3D12Device* dev = nullptr;
            ID3D12Fence* fence = nullptr;
            std::atomic<UINT64> value{0ull};
            std::atomic<bool> failSnapshot{false};
        };
        static ProviderState s_provider{};
        s_provider.dev = dev;
        s_provider.fence = directFence.Get();
        s_provider.value.store(0ull, std::memory_order_release);
        s_provider.failSnapshot.store(false, std::memory_order_release);

        const auto providerFn = +[](ID3D12Device* d, std::vector<ConsumerQueueFencePoint>& out) noexcept -> bool {
            if (d != s_provider.dev || !s_provider.fence) return true;
            const UINT64 v = s_provider.value.load(std::memory_order_acquire);
            if (v > 0ull) {
                try {
                    out.push_back(ConsumerQueueFencePoint{s_provider.fence, v});
                } catch (...) {
                    return false;
                }
            }
            return !s_provider.failSnapshot.load(std::memory_order_acquire);
        };
        auto& waitReg = UmaAuxiliaryQueueWaitRegistry::Instance();
        if (!waitReg.RegisterConsumerQueueFenceProvider(providerFn)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C RegisterConsumerQueueFenceProvider failed");
        }
        auto unregProvider = [&]() noexcept {
            s_provider.value.store(0ull, std::memory_order_release);
            s_provider.failSnapshot.store(false, std::memory_order_release);
            SparseCopyQueue::FailNextConsumerSnapshotAdoptionForTest(false);
            waitReg.UnregisterConsumerQueueFenceProvider(providerFn);
        };

        auto leaseOld = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        auto leaseNew = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        ComPtr<ID3D12Resource> rbOld, rbNew;
        if (!leaseOld || !leaseNew || !makeReadback(kTileBytes, rbOld) || !makeReadback(kTileBytes, rbNew)) {
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C alloc failed");
        }

        // Seed tile 0 with 0x11223344 on leaseOld and flush cleanly.
        copyQueue->QueueTileMap(reservedBuf, 0u, leaseOld);
        if (!stagePattern(0ull, kTileBytes, 0x11223344u) || FAILED(pc_compat::memory::SparseCopyQueueTestAccess::FlushAndQueueGpuWait(*copyQueue, directQueue.Get()))) {
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C seed leaseOld failed");
        }

        // Submit gated Direct read of tile 0 -> rbOld; publish active consumer fence point.
        const UINT64 consumerFenceReadOld = ++directFenceSeq;
        if (!submitDirectCopy(reservedBuf.Get(), 0ull, rbOld.Get(), kTileBytes, consumerFenceReadOld, true, 1ull)) {
            static_cast<void>(gateFence->Signal(1ull));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C gated Direct read submit failed");
        }
        s_provider.value.store(consumerFenceReadOld, std::memory_order_release);

        // Unmap tile 0 while Direct read is still blocked behind gateFence==1 -> MUST defer.
        copyQueue->QueueTileUnmap(reservedBuf, 0u, 1u, leaseOld);
        copyQueue->PollAndFlushPending();
        SparseCopyQueueStats deferredBefore{};
        copyQueue->AccumulateStats(deferredBefore);
        if (deferredBefore.deferredUnmapsPending != 1u || leaseOld.use_count() < 2) {
            static_cast<void>(gateFence->Signal(1ull));
            static_cast<void>(waitFence(directFence.Get(), consumerFenceReadOld));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C failed to defer tile unmap while consumer fence was incomplete");
        }
        leaseOld.reset();

        // Immediate remap of tile 0 -> leaseNew + write 0x55667788 while consumer read is STILL gated!
        SparseCopyQueueStats remapBefore{};
        copyQueue->AccumulateStats(remapBefore);
        copyQueue->QueueTileMap(reservedBuf, 0u, leaseNew);
        const auto rangeUse = std::make_shared<SparseCopyQueue::StagedRangeUse>();
        if (!stagePattern(0ull, kTileBytes, 0x55667788u, rangeUse) || rangeUse.use_count() != 2 ||
            FAILED(pc_compat::memory::SparseCopyQueueTestAccess::FlushAndQueueGpuWait(*copyQueue, directQueue.Get()))) {
            static_cast<void>(gateFence->Signal(1ull));
            static_cast<void>(waitFence(directFence.Get(), consumerFenceReadOld));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C pending range use or immediate remap flush failed");
        }
        SparseCopyQueueStats remapAfter{};
        copyQueue->AccumulateStats(remapAfter);
        if (remapAfter.deferredUnmapsPending != 0u ||
            remapAfter.immediateRemapConsumerWaits <= remapBefore.immediateRemapConsumerWaits) {
            static_cast<void>(gateFence->Signal(1ull));
            static_cast<void>(waitFence(directFence.Get(), consumerFenceReadOld));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C immediate remap did not promote deferred unmap with GPU consumer-fence wait");
        }

        // The CPU wait must report the real pending point while the Direct queue is gated.
        const UINT64 remapFence = copyQueue->EmittedFenceForRetirement();
        if (remapFence == 0ull ||
            copyQueue->FlushAndWaitCpu(20u) != HRESULT_FROM_WIN32(ERROR_TIMEOUT) ||
            copyQueue->CompletedFence() >= remapFence ||
            copyQueue->EmittedFenceForRetirement() != remapFence || rangeUse.use_count() != 2) {
            static_cast<void>(gateFence->Signal(1ull));
            static_cast<void>(waitFence(directFence.Get(), consumerFenceReadOld));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C gated Sparse Copy lost its range use or reported completion");
        }

        // Queue second Direct read (tile 0 -> rbNew) ordered after copyQueue's new copy.
        const UINT64 consumerFenceReadNew = ++directFenceSeq;
        if (!submitDirectCopy(reservedBuf.Get(), 0ull, rbNew.Get(), kTileBytes, consumerFenceReadNew, false, 0ull)) {
            static_cast<void>(gateFence->Signal(1ull));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C second Direct read submit failed");
        }

        // Release gateFence -> full DAG executes: readOld (0x11223344) -> unmap/remap/copy (0x55667788) -> readNew.
        if (FAILED(gateFence->Signal(1ull)) ||
            FAILED(waitFence(directFence.Get(), consumerFenceReadNew)) ||
            FAILED(copyQueue->FlushAndWaitCpu()) || rangeUse.use_count() != 1) {
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C DAG completion failed");
        }
        if (!verifyReadbackDword(rbOld.Get(), kTileBytes, 0x11223344u) ||
            !verifyReadbackDword(rbNew.Get(), kTileBytes, 0x55667788u)) {
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle C GPU bytes mismatch across immediate remap consumer-fence ordering");
        }

        // Oracle D: Pure idle deferred unmap promotion after consumer fence completes (no immediate remap).
        const UINT64 consumerFenceIdle = ++directFenceSeq;
        if (!submitDirectCopy(reservedBuf.Get(), 0ull, rbOld.Get(), kTileBytes, consumerFenceIdle, true, 2ull)) {
            static_cast<void>(gateFence->Signal(2ull));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle D gated Direct read failed");
        }
        // A failed initial collection carries no consumer point. The next
        // complete collection finds the gated Direct read, but adopting the
        // snapshot fails before publication. Neither failure may unmap it.
        s_provider.value.store(0ull, std::memory_order_release);
        s_provider.failSnapshot.store(true, std::memory_order_release);
        SparseCopyQueueStats idleBefore{};
        copyQueue->AccumulateStats(idleBefore);
        const bool idleUnmapQueued = copyQueue->QueueTileUnmap(reservedBuf, 0u, 1u, leaseNew);
        s_provider.value.store(consumerFenceIdle, std::memory_order_release);
        s_provider.failSnapshot.store(false, std::memory_order_release);
        SparseCopyQueue::FailNextConsumerSnapshotAdoptionForTest();
        copyQueue->PollAndFlushPending();
        SparseCopyQueueStats failedAdoption{};
        copyQueue->AccumulateStats(failedAdoption);
        if (!idleUnmapQueued || failedAdoption.deferredUnmapsPending != 1u ||
            failedAdoption.tileUnmapOps != idleBefore.tileUnmapOps || leaseNew.use_count() < 2) {
            static_cast<void>(gateFence->Signal(2ull));
            static_cast<void>(waitFence(directFence.Get(), consumerFenceIdle));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle D failed snapshot adoption published Complete or lost the tile lease");
        }
        // A successful retry must still wait for the actual consumer.
        copyQueue->PollAndFlushPending();
        SparseCopyQueueStats idleMid{};
        copyQueue->AccumulateStats(idleMid);
        if (idleMid.deferredUnmapsPending != 1u || idleMid.tileUnmapOps != idleBefore.tileUnmapOps) {
            static_cast<void>(gateFence->Signal(2ull));
            static_cast<void>(waitFence(directFence.Get(), consumerFenceIdle));
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle D unmapped prematurely while consumer fence was still incomplete");
        }
        if (FAILED(gateFence->Signal(2ull)) || FAILED(waitFence(directFence.Get(), consumerFenceIdle)) ||
            !verifyReadbackDword(rbOld.Get(), kTileBytes, 0x55667788u)) {
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle D gate release failed");
        }
        copyQueue->PollAndFlushPending();
        static_cast<void>(copyQueue->FlushAndWaitCpu());
        SparseCopyQueueStats idleAfter{};
        copyQueue->AccumulateStats(idleAfter);
        if (idleAfter.deferredUnmapsPending != 0u || idleAfter.tileUnmapOps <= idleBefore.tileUnmapOps) {
            unregProvider();
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle D failed to promote completed deferred unmap");
        }

        // Oracle F: A remap issues only native Wait/UpdateTileMappings. It still needs
        // a completion marker and must keep both physical tile allocations alive.
        SparseCopyQueue retireQueue(dev);
        auto oldTiles = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        auto newTiles = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        const auto failRetirement = [&](const char* message) {
            static_cast<void>(gateFence->Signal(3ull));
            static_cast<void>(waitFence(directFence.Get(), directFenceSeq));
            unregProvider();
            static_cast<void>(retireQueue.Shutdown());
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail(message);
        };
        if (!oldTiles || !newTiles || !retireQueue.Initialize()) {
            return failRetirement("C04 Oracle F failed to initialize tile-only sparse queue");
        }
        retireQueue.QueueTileMap(reservedBuf, 0u, oldTiles);
        if (FAILED(retireQueue.FlushAndWaitCpu())) {
            return failRetirement("C04 Oracle F initial tile mapping failed");
        }
        const UINT64 emittedBeforeFailure = retireQueue.EmittedFenceForRetirement();
        if (FAILED(directQueue->Wait(gateFence.Get(), 3ull)) ||
            FAILED(directQueue->Signal(directFence.Get(), directFenceSeq + 1ull))) {
            return failRetirement("C04 Oracle F failed to gate native Direct fence");
        }
        s_provider.value.store(++directFenceSeq, std::memory_order_release);
        std::weak_ptr<const CardBufferHeapPool::TileLease> oldTilesHold = oldTiles;
        if (!retireQueue.QueueTileUnmap(reservedBuf, 0u, 1u, oldTiles) ||
            !retireQueue.QueueTileMap(reservedBuf, 0u, newTiles)) {
            return failRetirement("C04 Oracle F failed to queue tile-only remap");
        }
        oldTiles.reset();
        constexpr HRESULT kFailedSignal = HRESULT_FROM_WIN32(ERROR_RETRY);
        SparseCopyQueue::FailNextSignalForTest(kFailedSignal);
        const HRESULT flushHr = retireQueue.FlushAndWaitCpu();
        SparseCopyQueue::FailNextSignalForTest(S_OK);
        SparseCopyQueueStats retirementStats{};
        retireQueue.AccumulateStats(retirementStats);
        if (flushHr != kFailedSignal ||
            retireQueue.EmittedFenceForRetirement() != emittedBeforeFailure + 1ull ||
            retirementStats.copyBatchesSubmitted != 0ull || retirementStats.tileUnmapOps != 1ull ||
            oldTilesHold.expired()) {
            return failRetirement("C04 Oracle F failed to retain submitted tile-only work");
        }

        SparseCopyQueue::FailNextSignalForTest(E_FAIL);
        const HRESULT firstShutdown = retireQueue.Shutdown(0u);
        SparseCopyQueue::FailNextSignalForTest(S_OK);
        if (firstShutdown != E_FAIL || oldTilesHold.expired()) {
            return failRetirement("C04 Oracle F failed recovery signal released submitted tiles");
        }
        const HRESULT pendingShutdown = retireQueue.Shutdown(0u);
        const UINT64 coveringFence = retireQueue.EmittedFenceForRetirement();
        if (pendingShutdown != HRESULT_FROM_WIN32(ERROR_TIMEOUT) ||
            coveringFence != emittedBeforeFailure + 1ull || retireQueue.CompletedFence() >= coveringFence ||
            oldTilesHold.expired() || retireQueue.FlushAndWaitCpu(0u) != kFailedSignal ||
            pc_compat::memory::SparseCopyQueueTestAccess::FlushAndQueueGpuWait(retireQueue, directQueue.Get()) != kFailedSignal) {
            return failRetirement("C04 Oracle F teardown marker retired early or republished failed work");
        }
        if (FAILED(gateFence->Signal(3ull)) || FAILED(waitFence(directFence.Get(), directFenceSeq)) ||
            FAILED(retireQueue.Shutdown()) || !oldTilesHold.expired()) {
            return failRetirement("C04 Oracle F failed to retire tiles after native covering fence completion");
        }
        unregProvider();
        if (!retireQueue.Initialize()) {
            return failRetirement("C04 Oracle F failed to reopen the drained queue");
        }
        // The remapped tile still belongs to this test. Remove the mapping before
        // returning its lease to a pool used by the following GPU reads.
        if (!retireQueue.QueueTileUnmap(reservedBuf, 0u, 1u, newTiles)) {
            return failRetirement("C04 Oracle F reopened queue rejected the test tile unmap");
        }
        newTiles.reset();
        if (FAILED(retireQueue.FlushAndWaitCpu()) || retireQueue.EmittedFenceForRetirement() != 1ull ||
            FAILED(retireQueue.Shutdown())) {
            return failRetirement("C04 Oracle F reopened queue failed to unmap the test tile");
        }

        // Oracle G: a partial original snapshot already knows a consumer.
        // A failed adoption at shutdown must retain the lease and its
        // original point. Even a later complete, empty snapshot must not
        // discard that point (e.g. its provider no longer reports it).
        if (!waitReg.RegisterConsumerQueueFenceProvider(providerFn)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle G provider registration failed");
        }
        const auto failShutdownSnapshot = [&](const char* message) {
            static_cast<void>(gateFence->Signal(4ull));
            static_cast<void>(waitFence(directFence.Get(), directFenceSeq));
            unregProvider();
            static_cast<void>(copyQueue->Shutdown());
            ::CloseHandle(waitEv);
            return fail(message);
        };
        auto shutdownTiles = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        if (!shutdownTiles || !copyQueue->QueueTileMap(reservedBuf, 0u, shutdownTiles) ||
            !stagePattern(0ull, kTileBytes, 0x89ABCDEFu) ||
            FAILED(copyQueue->FlushAndWaitCpu())) {
            return failShutdownSnapshot("C04 Oracle G seed mapping failed");
        }
        const UINT64 shutdownConsumer = ++directFenceSeq;
        if (!submitDirectCopy(reservedBuf.Get(), 0ull, rbOld.Get(), kTileBytes,
                              shutdownConsumer, true, 4ull)) {
            return failShutdownSnapshot("C04 Oracle G gated consumer failed");
        }
        s_provider.value.store(shutdownConsumer, std::memory_order_release);
        s_provider.failSnapshot.store(true, std::memory_order_release);
        std::weak_ptr<const CardBufferHeapPool::TileLease> shutdownTilesHold = shutdownTiles;
        if (!copyQueue->QueueTileUnmap(reservedBuf, 0u, 1u, shutdownTiles)) {
            return failShutdownSnapshot("C04 Oracle G failed to retain partial snapshot");
        }
        shutdownTiles.reset();
        s_provider.value.store(0ull, std::memory_order_release);
        s_provider.failSnapshot.store(false, std::memory_order_release);
        SparseCopyQueueStats shutdownBefore{};
        copyQueue->AccumulateStats(shutdownBefore);
        SparseCopyQueue::FailNextConsumerSnapshotAdoptionForTest();
        const HRESULT failedSnapshotShutdown = copyQueue->Shutdown(0u);
        SparseCopyQueueStats shutdownFailed{};
        copyQueue->AccumulateStats(shutdownFailed);
        if (failedSnapshotShutdown != E_FAIL || shutdownTilesHold.expired() ||
            shutdownFailed.deferredUnmapsPending != 1u ||
            shutdownFailed.tileUnmapOps != shutdownBefore.tileUnmapOps) {
            return failShutdownSnapshot("C04 Oracle G failed adoption permitted shutdown unmap");
        }
        const HRESULT pendingSnapshotShutdown = copyQueue->Shutdown(0u);
        SparseCopyQueueStats shutdownPending{};
        copyQueue->AccumulateStats(shutdownPending);
        if (pendingSnapshotShutdown != HRESULT_FROM_WIN32(ERROR_TIMEOUT) ||
            shutdownTilesHold.expired() ||
            shutdownPending.deferredUnmapsPending != 1u ||
            shutdownPending.tileUnmapOps != shutdownBefore.tileUnmapOps) {
            return failShutdownSnapshot("C04 Oracle G complete retry discarded the original consumer point");
        }
        if (FAILED(gateFence->Signal(4ull)) || FAILED(waitFence(directFence.Get(), shutdownConsumer)) ||
            !verifyReadbackDword(rbOld.Get(), kTileBytes, 0x89ABCDEFu) ||
            FAILED(copyQueue->Shutdown()) || !shutdownTilesHold.expired()) {
            return failShutdownSnapshot("C04 Oracle G failed to retire after real consumer completion");
        }
        unregProvider();
        if (!copyQueue->Initialize()) {
            ::CloseHandle(waitEv);
            return fail("C04 Oracle G failed to reopen copy queue");
        }
    }

    // 6. C04 Oracle E: Allocator/list Reset saturation across 8 batches (> kCmdSlotCount=4) +
    //    adjacent contiguous CopyBufferRegion coalescing verification.
    {
        auto leaseSat = CardBufferHeapPool::Instance().AcquireTiles(
            dev, kTileBytes, CardBufferBudgetPool::Geometry);
        ComPtr<ID3D12Resource> rbSat;
        if (!leaseSat || !makeReadback(8192ull, rbSat)) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle E alloc failed");
        }
        copyQueue->QueueTileMap(reservedBuf, 0u, leaseSat);
        SparseCopyQueueStats coalBefore{};
        copyQueue->AccumulateStats(coalBefore);
        for (uint32_t b = 0u; b < 8u; ++b) {
            const uint32_t pat = 0xCAFE0000u | b;
            // Two contiguous 4 KiB slices in the same batch coalesce into 1 CopyBufferRegion.
            if (!stagePattern(0ull, 4096ull, pat) || !stagePattern(4096ull, 4096ull, pat) ||
                FAILED(pc_compat::memory::SparseCopyQueueTestAccess::FlushAndQueueGpuWait(*copyQueue, directQueue.Get()))) {
                copyQueue->Shutdown();
                ::CloseHandle(waitEv);
                return fail("C04 Oracle E saturated slot flush failed");
            }
        }
        if (!submitDirectCopy(reservedBuf.Get(), 0ull, rbSat.Get(), 8192ull, ++directFenceSeq, false, 0ull) ||
            FAILED(waitFence(directFence.Get(), directFenceSeq)) ||
            FAILED(copyQueue->FlushAndWaitCpu())) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle E readback wait failed");
        }
        SparseCopyQueueStats coalAfter{};
        copyQueue->AccumulateStats(coalAfter);
        if (!verifyReadbackDword(rbSat.Get(), 8192ull, 0xCAFE0007u) ||
            coalAfter.coalescedCopyOps <= coalBefore.coalescedCopyOps) {
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail("C04 Oracle E readback or contiguous CopyBufferRegion coalescing failed");
        }
        copyQueue->QueueTileUnmap(reservedBuf, 0u, 1u, leaseSat);
        static_cast<void>(copyQueue->FlushAndWaitCpu());
    }

    // 7. RES-01: failed unmap enqueue leaves the actual mapped lease with its SparseBuffer.
    {
        auto& tilePool = CardBufferHeapPool::Instance();
        const UINT64 beforeLeases = tilePool.SnapshotStats(dev).tileLeasesActive;
        auto sparse = SparseBuffer::Create(dev, kTileBytes, SparseBufferClass::Structures, D3D12_RESOURCE_FLAG_NONE);
        ComPtr<ID3D12Resource> readback;
        constexpr uint32_t kRetainedPattern = 0x04687ABCu;
        const auto failUnmap = [&](const char* message) {
            if (sparse) {
                auto queue = sparse->CopyQueue();
                if (queue->Initialize()) {
                    sparse->UnpinRange(0ull, kTileBytes);
                    static_cast<void>(sparse->UnmapIdleChunks(::GetTickCount64(), true));
                    static_cast<void>(queue->FlushAndWaitCpu());
                } else {
                    static_cast<void>(queue->Shutdown());
                }
            }
            copyQueue->Shutdown();
            ::CloseHandle(waitEv);
            return fail(message);
        };
        if (!sparse || sparse->IsHardwareFallback() || !sparse->PinRange(0ull, kTileBytes) ||
            !makeReadback(kTileBytes, readback)) {
            return failUnmap("RES-01 sparse backing/readback creation failed");
        }
        const auto queue = sparse->CopyQueue();
        {
            SparseCopyQueue::StagingWriteGuard write;
            if (!queue->BeginStagedCopy(sparse->ResourceComPtr(), 0ull, kTileBytes, write)) {
                return failUnmap("RES-01 sparse staging failed");
            }
            std::fill_n(reinterpret_cast<uint32_t*>(write.mappedPtr),
                        kTileBytes / sizeof(uint32_t), kRetainedPattern);
        }
        if (FAILED(queue->FlushAndWaitCpu()) || FAILED(queue->Shutdown())) {
            return failUnmap("RES-01 failed to complete seeded mapping or close the copy queue");
        }
        sparse->UnpinRange(0ull, kTileBytes);
        const auto retainsMapping = [&]() {
            return sparse->IsRangeFullyMapped(0ull, kTileBytes) &&
                sparse->TotalChunksUnmapped() == 0ull &&
                tilePool.SnapshotStats(dev).tileLeasesActive == beforeLeases + 1ull;
        };
        if (sparse->UnmapIdleChunks(::GetTickCount64(), true) != 0ull || !retainsMapping() ||
            !queue->Initialize()) {
            return failUnmap("RES-01 closed queue released a still-mapped tile");
        }

        // Fail the pending-op insertion after creating its ownership record.
        SparseCopyQueue::FailNextUnmapEnqueueForTest();
        if (sparse->UnmapIdleChunks(::GetTickCount64(), true) != 0ull || !retainsMapping() ||
            FAILED(queue->FlushAndWaitCpu()) || queue->EmittedFenceForRetirement() != 0ull ||
            !submitDirectCopy(sparse->Resource(), 0ull, readback.Get(), kTileBytes, ++directFenceSeq, false, 0ull) ||
            FAILED(waitFence(directFence.Get(), directFenceSeq)) ||
            !verifyReadbackDword(readback.Get(), kTileBytes, kRetainedPattern)) {
            return failUnmap("RES-01 failed unmap enqueue lost bytes, mapped state, or lease accounting");
        }

        SparseCopyQueueStats unmapBefore{};
        queue->AccumulateStats(unmapBefore);
        if (sparse->UnmapIdleChunks(::GetTickCount64(), true) != kTileBytes ||
            sparse->IsRangeFullyMapped(0ull, kTileBytes) || sparse->TotalChunksUnmapped() != 1ull ||
            tilePool.SnapshotStats(dev).tileLeasesActive != beforeLeases + 1ull) {
            return failUnmap("RES-01 accepted unmap failed to transfer ownership of the physical tile");
        }
        SparseCopyQueue::FailNextSignalForTest(E_FAIL);
        const HRESULT closeHr = queue->Shutdown();
        SparseCopyQueue::FailNextSignalForTest(S_OK);
        if (closeHr != E_FAIL || queue->EmittedFenceForRetirement() != 1ull ||
            tilePool.SnapshotStats(dev).tileLeasesActive != beforeLeases + 1ull ||
            FAILED(queue->Shutdown()) || tilePool.SnapshotStats(dev).tileLeasesActive != beforeLeases ||
            !queue->Initialize()) {
            return failUnmap("RES-01 shutdown failed to retain the tile until its native NULL mapping completed");
        }
        SparseCopyQueueStats unmapAfter{};
        queue->AccumulateStats(unmapAfter);
        if (unmapAfter.tileUnmapOps != unmapBefore.tileUnmapOps + 1ull) {
            return failUnmap("RES-01 shutdown did not emit exactly one native NULL mapping");
        }
    }

    // 8. P08 HWRT telemetry & lifecycle smoke check (zero crash on UI PresentX / alias unmap).
    {
        pc_compat::hwrt::NotifyHwRtFramePresented(1ull);
        pc_compat::hwrt::NotifyHwRtRangeUnmapped(0x100000000ull, 65536ull);
        const auto hwSnap = pc_compat::hwrt::SnapshotHwRtTelemetry();
        static_cast<void>(hwSnap.asSlabBackingBytes);
        static_cast<void>(hwSnap.tlasRemapCacheHits);
        static_cast<void>(hwSnap.unmapAliasEvicts);
    }

    if (directFenceSeq > 0ull) {
        static_cast<void>(waitFence(directFence.Get(), directFenceSeq));
    }
    retainedDirectLists.clear();
    retainedDirectAllocs.clear();
    copyQueue->Shutdown();
    ::CloseHandle(waitEv);
    cleanupMod();
    return CaseResult::Pass();
}

} // namespace pc_compat::tests::resources
