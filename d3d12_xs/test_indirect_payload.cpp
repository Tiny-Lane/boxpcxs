#include "translated/translated_indirect_clamp.h"
#include "translated/compute_resource_access.h"
#include "translated/graphics_resource_access.h"
#include "core/binding/root_buffer_range.h"
#include "core/translated_gfx/direct_bindless_shadow_sync.h"
#include "memory/scarlett_physical_budget.h"
#include "scarlett_gpu_written_tracker.h"
#include "srv_backing/srv_backing_placed_heap_order.h"
#include "test_common_runner.h"
#include "tests/fixtures/buffer_readback_fixture.h"
#include "tests/fixtures/native_indirect_gap_fixture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using pc_compat::IndirectArgumentKind;
using pc_compat::ScarlettIndirectClampPass;
using pc_compat::test_fixtures::CreateCommittedBuffer;
using pc_compat::test_fixtures::CreateSeededUploadBuffer;
using pc_compat::test_fixtures::RecordCopyCommonBufferToReadback;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (false)

namespace {

struct IndirectPayloadGpuFixture {
    pc_compat::test_fixtures::NativeDeviceFixture deviceFixture;
    pc_compat::test_fixtures::CommandQueueFixture queueFixture;
    std::unique_ptr<ScarlettIndirectClampPass> pass;
    bool initialized = false;
    bool initAttempted = false;
    pc_compat::test_runner::CaseResult initResult = pc_compat::test_runner::CaseResult::Pass();

    void Reset() noexcept
    {
        pass.reset();
        queueFixture.Reset();
        deviceFixture.Reset();
        initialized = false;
    }

    ~IndirectPayloadGpuFixture()
    {
        Reset();
    }

    [[nodiscard]] ID3D12Device* Device() const noexcept { return deviceFixture.Device(); }
    [[nodiscard]] ID3D12GraphicsCommandList* List() const noexcept { return queueFixture.List(); }

    pc_compat::test_runner::CaseResult EnsureInitialized()
    {
        using pc_compat::test_runner::CaseResult;
        if (initAttempted) {
            return initResult;
        }
        initAttempted = true;
        if (FAILED(deviceFixture.Initialize(D3D_FEATURE_LEVEL_11_0))) {
            Reset();
            initResult = CaseResult::Skip("D3D12 device unavailable");
            return initResult;
        }
        if (FAILED(queueFixture.Initialize(deviceFixture.Device(), D3D12_COMMAND_LIST_TYPE_DIRECT, true))) {
            Reset();
            initResult = CaseResult::Fail("D3D12 fixture object creation failed");
            return initResult;
        }
        pass = std::make_unique<ScarlettIndirectClampPass>(
            deviceFixture.Device(), /*diagnosticBudget=*/true, /*sampleMesh=*/true);
        initialized = true;
        initResult = CaseResult::Pass();
        return initResult;
    }

    int BeginCommandList()
    {
        CHECK(SUCCEEDED(queueFixture.BeginRecording()));
        return 0;
    }

    int SubmitAndWait(DWORD timeoutMs = 30000u)
    {
        CHECK(!queueFixture.IsListClosed());
        CHECK(SUCCEEDED(queueFixture.SubmitAndWait(timeoutMs)));
        return 0;
    }
};

// ---------------------------------------------------------------------------
// CPU Cases (zero D3D12 device initialization)
// ---------------------------------------------------------------------------

int TestRootVaAndTrackerContracts()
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

int TestDirectBindlessShadowCpuContracts()
{
    namespace detail = pc_compat::d3d12_internal::translated_gfx_detail;

    // Source epoch policy: non-UAV static buffers ignore direct-bindless UAV
    // epochs while ALLOW_UNORDERED_ACCESS buffers invalidate on both known
    // per-resource writes and direct-bindless buffer UAV writes.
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

    const auto& epochs = detail::GetDirectBindlessShadowSyncEpochs();
    const uint64_t k0 = epochs.knownBufWriteEpoch.load(std::memory_order_acquire);
    const uint64_t m0 = epochs.heapMaterializedEpoch.load(std::memory_order_acquire);
    detail::NoteDirectBindlessKnownBufWrite();
    detail::NoteDirectBindlessShadowHeapMaterialized();
    CHECK(epochs.knownBufWriteEpoch.load(std::memory_order_acquire) == k0 + 1ull);
    CHECK(epochs.heapMaterializedEpoch.load(std::memory_order_acquire) == m0 + 1ull);

    // Retained shadow state is scoped to the recording, and writes invalidate across recordings.
    auto& tls = detail::direct_bindless_shadow_detail::GetTls();
    constexpr UINT64 listA = 0x18A00001ull;
    constexpr UINT64 listB = 0x18B00002ull;
    auto* const trackedSrc = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x18C00003u));
    auto* const untrackedSrc = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x18D00004u));
    auto* const fakeShadow = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x18E00005u));

    // Known writes use the shared source set. Unknown writes are relevant
    // once the heap publishes a shadow of a UAV-capable source.
    {
        auto& mutEpochs = detail::GetDirectBindlessShadowSyncEpochs();
        std::array<uint64_t, detail::DirectBindlessShadowSyncEpochs::kTrackedSourceWords> savedMask{};
        for (size_t w = 0u; w < savedMask.size(); ++w) {
            savedMask[w] = mutEpochs.trackedSourceMask[w].exchange(0ull, std::memory_order_acq_rel);
        }
        const uint32_t savedHasUav = mutEpochs.hasAnyUavWritableShadow.exchange(0u, std::memory_order_acq_rel);

        const uint64_t gk0 = mutEpochs.knownBufWriteEpoch.load(std::memory_order_acquire);
        const uint64_t gd0 = mutEpochs.directBufUavWriteEpoch.load(std::memory_order_acquire);
        detail::NoteDirectBindlessKnownBufWrites(&untrackedSrc, 1u);
        CHECK(mutEpochs.knownBufWriteEpoch.load(std::memory_order_acquire) == gk0);
        detail::NoteDirectBindlessBufUavWrite();
        CHECK(mutEpochs.directBufUavWriteEpoch.load(std::memory_order_acquire) == gd0);

        detail::direct_bindless_shadow_detail::MarkSourceTrackedGlobally(mutEpochs, trackedSrc);
        CHECK(detail::direct_bindless_shadow_detail::MayTrackSourceGlobally(mutEpochs, trackedSrc));
        detail::NoteDirectBindlessKnownBufWrites(&trackedSrc, 1u);
        CHECK(mutEpochs.knownBufWriteEpoch.load(std::memory_order_acquire) == gk0 + 1ull);

        mutEpochs.hasAnyUavWritableShadow.store(1u, std::memory_order_release);
        detail::NoteDirectBindlessBufUavWrite();
        CHECK(mutEpochs.directBufUavWriteEpoch.load(std::memory_order_acquire) == gd0 + 1ull);

        mutEpochs.hasAnyUavWritableShadow.store(savedHasUav, std::memory_order_release);
        for (size_t w = 0u; w < savedMask.size(); ++w) {
            mutEpochs.trackedSourceMask[w].store(savedMask[w], std::memory_order_release);
        }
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

    // A new command list with the same local generation has never copied this range.
    CHECK(!detail::direct_bindless_shadow_detail::QueryCleanDirectShadow(
        tls, listB, 1ull, fakeShadow, trackedSrc, 16ull, 48ull, 100ull, alreadyUma));
    CHECK(!alreadyUma);

    // ShadowMetaCache hit/miss and directMirrorEp invalidation.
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

    // MergeCachedReadOnlyShadow expands copyBytes to the max span when multiple slots
    // share a bucket-aligned shadow buffer at the same (src, offset), and preserves distinct offsets.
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
    return 0;
}

int TestPhysicalBudgetStreamedAccountingCpu()
{
    using namespace pc_compat::physical_budget;

    // Logical cache membership can disappear before either native lease ends.
    {
        PhysicalMemoryAccount acct{};
        constexpr auto pool = PhysicalMemoryPool::Streamed;
        constexpr auto card = PhysicalMemoryPlace::Card;
        PhysicalMemoryAccountTestAccess::RecordStreamedHeapAlloc(acct, 64ull * kMiB);
        acct.ReserveStreamedHeapSpan(40ull * kMiB);
        acct.AddLogicalSrvTextureBytes(40ull * kMiB);

        const PhysicalMemorySnapshot placed = acct.Snapshot();
        CHECK(placed.logicalSrvTextureBytes == 40ull * kMiB);
        CHECK(placed.streamedHeapTotalBytes == 64ull * kMiB);
        CHECK(placed.streamedHeapTakenBytes == 40ull * kMiB);
        CHECK(placed.streamedHeapFreeBytes == 24ull * kMiB);
        CHECK(placed.PoolBytes(pool, card) == 40ull * kMiB);
        CHECK(placed.TotalBytes(card) == 64ull * kMiB);

        acct.AddPoolBytes(pool, card, 80ull * kMiB); // independent committed storage
        acct.AddLogicalSrvTextureBytes(80ull * kMiB);
        const PhysicalMemorySnapshot mixed = acct.Snapshot();
        CHECK(mixed.logicalSrvTextureBytes == 120ull * kMiB);
        CHECK(mixed.PoolBytes(pool, card) == 120ull * kMiB);
        CHECK(mixed.streamedHeapTakenBytes == 40ull * kMiB);
        CHECK(mixed.streamedHeapFreeBytes == 24ull * kMiB);
        CHECK(mixed.StreamedAllocationBytes(card) == 144ull * kMiB);
        CHECK(acct.StreamedAllocationBytes(card) == 144ull * kMiB);
        CHECK(mixed.TotalBytes(card) == 144ull * kMiB);

        acct.SubLogicalSrvTextureBytes(120ull * kMiB);
        const PhysicalMemorySnapshot unbound = acct.Snapshot();
        CHECK(unbound.logicalSrvTextureBytes == 0ull);
        CHECK(unbound.streamedHeapTakenBytes == 40ull * kMiB);
        CHECK(unbound.streamedHeapFreeBytes == 24ull * kMiB);
        CHECK(unbound.TotalBytes(card) == 144ull * kMiB);

        acct.ReleaseStreamedHeapSpan(40ull * kMiB);
        const PhysicalMemorySnapshot spare = acct.Snapshot();
        CHECK(spare.streamedHeapTakenBytes == 0ull);
        CHECK(spare.streamedHeapFreeBytes == 64ull * kMiB);
        CHECK(spare.TotalBytes(card) == 144ull * kMiB);
        acct.SubPoolBytes(pool, card, 80ull * kMiB);
        CHECK(acct.Snapshot().TotalBytes(card) == 64ull * kMiB);
        PhysicalMemoryAccountTestAccess::RecordStreamedHeapFree(acct, 64ull * kMiB);
        const PhysicalMemorySnapshot gone = acct.Snapshot();
        CHECK(gone.streamedHeapTotalBytes == 0ull);
        CHECK(gone.streamedHeapFreeBytes == 0ull);
        CHECK(gone.TotalBytes(card) == 0ull);
    }

    // L0 committed bytes are tracked on Pc independently of the Card parent heap.
    {
        PhysicalMemoryAccount acct{};
        constexpr auto pool = PhysicalMemoryPool::Streamed;
        constexpr auto card = PhysicalMemoryPlace::Card;
        constexpr auto pc = PhysicalMemoryPlace::Pc;
        const D3D12_HEAP_PROPERTIES l0{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
            D3D12_MEMORY_POOL_L0, 1u, 1u};
        acct.AddPoolBytes(pool, ClassifyHeapPlace(l0), 80ull * kMiB);
        PhysicalMemoryAccountTestAccess::RecordStreamedHeapAlloc(acct, 64ull * kMiB);
        acct.ReserveStreamedHeapSpan(40ull * kMiB);
        const auto snap = acct.Snapshot();
        CHECK(snap.TotalBytes(card) == 64ull * kMiB);
        CHECK(snap.TotalBytes(pc) == 80ull * kMiB);
        CHECK(snap.StreamedAllocationBytes(pc) == 80ull * kMiB);
        CHECK(acct.StreamedAllocationBytes(pc) == 80ull * kMiB);
        CHECK(snap.streamedHeapFreeBytes == 24ull * kMiB);
    }

    return 0;
}

int TestPlacedHeapCandidateOrderCpu()
{
    struct HeapUsage {
        std::atomic<std::uint64_t> usedBytes{0ull};
    };
    using Candidate = pc_compat::srv_backing::PlacedHeapRankCandidate<HeapUsage>;
    std::array<Candidate, 4> candidates{};
    constexpr std::array<std::uint64_t, 4> before{8ull, 48ull, 24ull, 24ull};
    constexpr std::array<std::uint64_t, 4> later{60ull, 1ull, 9ull, 56ull};
    for (size_t i = 0u; i < candidates.size(); ++i) {
        candidates[i].heap = std::make_shared<HeapUsage>();
        candidates[i].heap->usedBytes.store(before[i], std::memory_order_relaxed);
        candidates[i].SampleOccupancy();
    }
    const auto* const sparse = candidates[0].heap.get();
    const auto* const fullest = candidates[1].heap.get();
    const auto* const middleA = candidates[2].heap.get();
    const auto* const middleB = candidates[3].heap.get();
    for (size_t i = 0u; i < candidates.size(); ++i) {
        candidates[i].heap->usedBytes.store(later[i], std::memory_order_relaxed);
    }
    CHECK(!Candidate::MoreOccupied(candidates[0], candidates[0]));
    CHECK(!Candidate::MoreOccupied(candidates[2], candidates[3]));
    CHECK(!Candidate::MoreOccupied(candidates[3], candidates[2]));
    std::sort(candidates.begin(), candidates.end(), Candidate::MoreOccupied);
    CHECK(candidates.front().heap.get() == fullest);
    CHECK(candidates.back().heap.get() == sparse);
    CHECK((candidates[1].heap.get() == middleA && candidates[2].heap.get() == middleB) ||
          (candidates[1].heap.get() == middleB && candidates[2].heap.get() == middleA));
    std::printf("[H15] frozen occupancy orders fullest first and retains equal ranks\n");
    return 0;
}

// ---------------------------------------------------------------------------
// GPU Cases (lazy shared IndirectPayloadGpuFixture, independently runnable)
// ---------------------------------------------------------------------------

int TestIndirectDispatchAndGraphicsGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();

    // Read back three 24-byte Xbox records without executing them. The second
    // exceeds the old product cap with legal axes; the third carries a DispatchX flag.
    constexpr UINT stride = 24u;
    const UINT input[]{0xdeadbeefu, 0xffffffffu, 2u, 3u, 4u, 0xfeedfaceu,
                       0xcafebabeu, 0xffffffffu, 1024u, 1025u, 1u, 0xfeedfaceu,
                       0xabcdabcdu, 0xffffffffu, 65u, 9u, 1u, 0x20u,
                       0u, 0u, 16u, 8u, 1u, 0u,
                       0u, 0u, 16u, 8u, 1u, 0x20u};
    const UINT actualCount = 2u;
    ComPtr<ID3D12Resource> upload, source, count, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, input, sizeof(input), upload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                               D3D12_RESOURCE_STATE_COPY_DEST, sizeof(input), source.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, &actualCount, sizeof(actualCount), count.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, 1024u, readback.GetAddressOf())));

    list->CopyBufferRegion(source.Get(), 0u, upload.Get(), 0u, sizeof(input));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1u, &barrier);

    ScarlettIndirectClampPass::ListScratch scratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, scratch)));
    CHECK(SUCCEEDED(pass.BeginList(scratch, 1u)));

    ScarlettIndirectClampPass::Options single{};
    single.kind = IndirectArgumentKind::Dispatch;
    single.strideBytes = stride;
    single.payloadOffsetBytes = 8u;
    single.maxRecords = 1u;
    single.syncSourceUavBeforeRead = true;
    CHECK(SUCCEEDED(pass.Record(list, scratch, source.Get(), nullptr, single)));

    // DispatchL2 takes USE_THREAD_DIMENSIONS from the signature. Its record
    // has no flags word, even when the stride includes trailing padding.
    auto dispatchL2 = single;
    dispatchL2.srcArgsOffsetBytes = 2u * stride;
    dispatchL2.dstArgsOffsetBytes = 32u;
    dispatchL2.dispatchFlags = 0x20u;
    dispatchL2.threadGroupSize = {16u, 8u, 1u};
    CHECK(SUCCEEDED(pass.Record(list, scratch, source.Get(), nullptr, dispatchL2)));

    // Unknown guest dimensions cannot discard an entire mixed DispatchX batch.
    auto mixedDispatchX = single;
    mixedDispatchX.flags |= ScarlettIndirectClampPass::kFlagXboxDispatchX;
    mixedDispatchX.srcArgsOffsetBytes = 3u * stride;
    mixedDispatchX.dstArgsOffsetBytes = 640u;
    mixedDispatchX.maxRecords = 2u;
    mixedDispatchX.threadGroupSize = {};
    CHECK(SUCCEEDED(pass.Record(list, scratch, source.Get(), nullptr, mixedDispatchX)));
    mixedDispatchX.dstArgsOffsetBytes = 704u;
    mixedDispatchX.threadGroupSize = {8u, 8u, 1u};
    CHECK(SUCCEEDED(pass.Record(list, scratch, source.Get(), nullptr, mixedDispatchX)));

    auto multi = single;
    multi.maxRecords = 3u;
    multi.dstArgsOffsetBytes = 64u;
    multi.flags |= ScarlettIndirectClampPass::kFlagHasCountBuffer;
    multi.writeCountToScratch = true;
    CHECK(SUCCEEDED(pass.Record(list, scratch, source.Get(), count.Get(), multi)));

    auto countedChunk = multi;
    countedChunk.maxRecords = 1u;
    countedChunk.countRecordBase = 1u;
    countedChunk.srcArgsOffsetBytes = stride;
    countedChunk.dstArgsOffsetBytes = 224u;
    CHECK(SUCCEEDED(pass.Record(list, scratch, source.Get(), count.Get(), countedChunk)));

    ScarlettIndirectClampPass::BatchJob first{};
    first.source = source.Get();
    first.options = single;
    first.options.srcArgsOffsetBytes = stride;
    first.options.dstArgsOffsetBytes = 160u;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, scratch, 1u, 1u, thread, nullptr, 0u, first)));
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
    std::array<UINT, drawCount * 4u + 4u + 5u + 6u + 4u + 6u> draws{};
    for (UINT i = 0u; i < drawCount; ++i) {
        draws[i * 4u] = 3u + i;
        draws[i * 4u + 1u] = i + 1u;
        draws[i * 4u + 2u] = 17u + i * 2u;
        draws[i * 4u + 3u] = 40u + i;
    }
    constexpr UINT revised[]{99u, 2u, 31u, 7u};
    constexpr UINT indexed[]{6u, 3u, 11u, 0xfffffffdu, 8u};
    constexpr UINT rejectedIndexed[]{1u << 23, 2u, 13u, 0xfffffffbu, 9u, 0x43210000u};
    constexpr UINT rejectedIndexedOffset = indexedOffset + sizeof(indexed);
    // Start+Count wraps past UINT_MAX (64-bit envelope): both records must
    // convert to zero-count draws with the start words preserved.
    constexpr UINT wrapDraw[]{3u, 1u, 0xFFFFFFFEu, 0u};
    constexpr UINT wrapIndexed[]{6u, 1u, 0xFFFFFFFEu, 0u, 0u, 0xBEEFCAFEu};
    constexpr UINT wrapDrawOffset = rejectedIndexedOffset + sizeof(rejectedIndexed);
    constexpr UINT wrapIndexedOffset = wrapDrawOffset + sizeof(wrapDraw);
    std::memcpy(draws.data() + drawCount * 4u, revised, sizeof(revised));
    std::memcpy(draws.data() + drawCount * 4u + 4u, indexed, sizeof(indexed));
    std::memcpy(draws.data() + drawCount * 4u + 4u + 5u, rejectedIndexed, sizeof(rejectedIndexed));
    std::memcpy(draws.data() + drawCount * 4u + 4u + 5u + 6u, wrapDraw, sizeof(wrapDraw));
    std::memcpy(draws.data() + drawCount * 4u + 4u + 5u + 6u + 4u, wrapIndexed, sizeof(wrapIndexed));

    ComPtr<ID3D12Resource> drawUpload, drawSource;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, draws.data(), sizeof(draws), drawUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                               D3D12_RESOURCE_STATE_COPY_DEST, sizeof(draws), drawSource.GetAddressOf())));
    list->CopyBufferRegion(drawSource.Get(), 0u, drawUpload.Get(), 0u, sizeof(draws));
    barrier.Transition = {drawSource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    list->ResourceBarrier(1u, &barrier);

    ScarlettIndirectClampPass::BatchJob draw{};
    draw.source = drawSource.Get();
    draw.options.kind = IndirectArgumentKind::DrawInstanced;
    draw.options.strideBytes = drawStride;
    draw.options.maxRecords = 1u;
    draw.options.syncSourceUavBeforeRead = true;
    draw.options.dstArgsOffsetBytes = drawBase;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, scratch, 2u, 1u, thread, nullptr, 0u, draw)));
    for (UINT i = 1u; i < drawCount; ++i) {
        draw.options.srcArgsOffsetBytes = i * drawStride;
        draw.options.dstArgsOffsetBytes = drawBase + i * drawStride;
        CHECK(SUCCEEDED(pass.AppendLiveBatchJob(scratch, 2u, 1u, thread, draw)));
    }
    scratch.CloseLiveBatch();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(drawSource.Get(), 0u, drawUpload.Get(), drawCount * drawStride, sizeof(revised));
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1u, &barrier);
    draw.options.srcArgsOffsetBytes = 0u;
    draw.options.dstArgsOffsetBytes = revisedOffset;
    CHECK(SUCCEEDED(pass.Record(list, scratch, drawSource.Get(), nullptr, draw.options)));

    draw.options.kind = IndirectArgumentKind::DrawIndexed;
    draw.options.strideBytes = sizeof(indexed);
    draw.options.srcArgsOffsetBytes = drawCount * drawStride + sizeof(revised);
    draw.options.dstArgsOffsetBytes = indexedOffset;
    CHECK(SUCCEEDED(pass.Record(list, scratch, drawSource.Get(), nullptr, draw.options)));
    draw.options.strideBytes = sizeof(rejectedIndexed);
    draw.options.srcArgsOffsetBytes += sizeof(indexed);
    draw.options.dstArgsOffsetBytes = rejectedIndexedOffset;
    CHECK(SUCCEEDED(pass.Record(list, scratch, drawSource.Get(), nullptr, draw.options)));

    draw.options.kind = IndirectArgumentKind::DrawInstanced;
    draw.options.strideBytes = sizeof(wrapDraw);
    draw.options.srcArgsOffsetBytes = drawCount * drawStride + sizeof(revised) + sizeof(indexed) + sizeof(rejectedIndexed);
    draw.options.dstArgsOffsetBytes = wrapDrawOffset;
    CHECK(SUCCEEDED(pass.Record(list, scratch, drawSource.Get(), nullptr, draw.options)));
    draw.options.kind = IndirectArgumentKind::DrawIndexed;
    draw.options.strideBytes = sizeof(wrapIndexed);
    draw.options.srcArgsOffsetBytes += sizeof(wrapDraw);
    draw.options.dstArgsOffsetBytes = wrapIndexedOffset;
    CHECK(SUCCEEDED(pass.Record(list, scratch, drawSource.Get(), nullptr, draw.options)));

    barrier.Transition.pResource = scratch.Arguments();
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(readback.Get(), 0u, scratch.Arguments(), 0u, 1024u);

    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, 1024u};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const auto* words = static_cast<const UINT*>(cpu);
    const auto matches = [words](UINT offset, UINT x, UINT y, UINT z, UINT trail = 0u) {
        const UINT expected[]{x, y, z, trail, 0u, 0u};
        return std::memcmp(words + offset / sizeof(UINT), expected, sizeof(expected)) == 0;
    };
    CHECK(matches(0u, 2u, 3u, 4u, 0xfeedfaceu));
    CHECK(matches(32u, 5u, 2u, 1u, 0x20u));
    CHECK(matches(640u, 16u, 8u, 1u, 0u));
    CHECK(matches(640u + stride, 0u, 0u, 0u, 0x20u));
    CHECK(matches(704u, 16u, 8u, 1u, 0u));
    CHECK(matches(704u + stride, 2u, 1u, 1u, 0x20u));
    CHECK(matches(64u, 2u, 3u, 4u, 0xfeedfaceu));
    CHECK(matches(64u + stride, 1024u, 1025u, 1u, 0xfeedfaceu));
    CHECK(matches(64u + 2u * stride, 0u, 0u, 0u));
    CHECK(words[(64u + 3u * stride) / sizeof(UINT)] == actualCount);
    CHECK(matches(160u, 1024u, 1025u, 1u, 0xfeedfaceu));
    CHECK(matches(192u, 9u, 3u, 1u, 0x20u));
    CHECK(matches(224u, 1024u, 1025u, 1u, 0xfeedfaceu));
    CHECK(words[(224u + stride) / sizeof(UINT)] == 1u);
    CHECK(std::memcmp(words + drawBase / sizeof(UINT), draws.data(), drawCount * drawStride) == 0);
    CHECK(std::memcmp(words + revisedOffset / sizeof(UINT), revised, sizeof(revised)) == 0);
    CHECK(std::memcmp(words + indexedOffset / sizeof(UINT), indexed, sizeof(indexed)) == 0);
    const UINT expectedRejectedIndexed[]{0u, 0u, 13u, 0xfffffffbu, 9u, 0x43210000u};
    CHECK(std::memcmp(words + rejectedIndexedOffset / 4u, expectedRejectedIndexed, sizeof(expectedRejectedIndexed)) == 0);
    const UINT expectedWrapDraw[]{0u, 0u, 0xFFFFFFFEu, 0u};
    CHECK(std::memcmp(words + wrapDrawOffset / 4u, expectedWrapDraw, sizeof(expectedWrapDraw)) == 0);
    const UINT expectedWrapIndexed[]{0u, 0u, 0xFFFFFFFEu, 0u, 0u, 0xBEEFCAFEu};
    CHECK(std::memcmp(words + wrapIndexedOffset / 4u, expectedWrapIndexed, sizeof(expectedWrapIndexed)) == 0);
    readback->Unmap(0u, &noWrite);
    return 0;
}

int TestIndirectQuotaGrowthAndResetGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();

    // Exercise independent conversion across the former per-list quota.
    // Only convert parameters here; never actually launch the huge work.
    constexpr UINT guardInput[]{
        1u << 22, UINT_MAX, 5u, 9u,  // instance count clamps to 16: cost 2^26
        1u << 23, 1u, 7u, 11u,       // invalid vertex count, with valid start fields
        65536u, 1u, 1u, 0u,          // invalid mesh axis
        1024u, 1024u, 1u, 0u,        // compute cost 2^26
        3u, 1u, 4u, 5u,              // remains valid after the former recording quota
        33u, 9u, 3u, 0u,             // probe records nontrivial source and converted XYZ
    };
    ComPtr<ID3D12Resource> guardUpload, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, guardInput, sizeof(guardInput), guardUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, 256u, readback.GetAddressOf())));

    ScarlettIndirectClampPass::ListScratch guard, grown;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, guard)));
    CHECK(SUCCEEDED(pass.AcquireListScratch(8192u, grown)));
    CHECK(SUCCEEDED(pass.BeginList(guard, 2u)));

    ScarlettIndirectClampPass::Options guarded{};
    guarded.kind = IndirectArgumentKind::DrawInstanced;
    guarded.strideBytes = 16u;
    guarded.maxRecords = 1u;
    CHECK(SUCCEEDED(pass.Record(list, guard, guardUpload.Get(), nullptr, guarded)));
    guarded.srcArgsOffsetBytes = 16u;
    guarded.dstArgsOffsetBytes = 16u;
    CHECK(SUCCEEDED(pass.Record(list, guard, guardUpload.Get(), nullptr, guarded)));
    guarded.kind = IndirectArgumentKind::DispatchMesh;
    guarded.flags = ScarlettIndirectClampPass::kFlagArgumentProbe;
    guarded.srcArgsOffsetBytes = 32u;
    guarded.dstArgsOffsetBytes = 32u;
    CHECK(SUCCEEDED(pass.Record(list, guard, guardUpload.Get(), nullptr, guarded)));
    guarded.flags = 0u;
    pass.FinalizeListToCommon(list, guard);

    CHECK(SUCCEEDED(pass.BeginList(grown, 2u)));
    auto* originalBudget = guard.Budget();
    grown.ContinueBudgetFrom(guard);
    using ProbeKind = ScarlettIndirectClampPass::ArgumentProbeKind;
    CHECK(grown.Budget() == originalBudget && grown.ProbeKind() == ProbeKind::Mesh);
    ScarlettIndirectClampPass::BatchJob budgetJob{};
    budgetJob.source = guardUpload.Get();
    budgetJob.options = guarded;
    budgetJob.options.kind = IndirectArgumentKind::Dispatch;
    budgetJob.options.srcArgsOffsetBytes = 48u;
    budgetJob.options.dstArgsOffsetBytes = 0u;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, grown, 3u, 2u, thread, nullptr, 0u, budgetJob)));
    grown.CloseLiveBatch();
    guarded.kind = IndirectArgumentKind::DrawInstanced;
    guarded.srcArgsOffsetBytes = 64u;
    guarded.dstArgsOffsetBytes = 16u;
    CHECK(SUCCEEDED(pass.Record(list, grown, guardUpload.Get(), nullptr, guarded)));
    auto budgetProbe = pass.CreateBudgetProbe();
    CHECK(budgetProbe);
    pass.FinalizeListToCommon(list, grown, budgetProbe.Get());
    CHECK(grown.BudgetProbe(2u) == budgetProbe.Get());
    // An empty recording can reuse the list without touching its cached clamp scratch.
    CHECK(grown.BudgetProbe(3u) == nullptr);

    // The original scratch and its replacement must both stay live.
    RecordCopyCommonBufferToReadback(list, readback.Get(), 0u, guard.Arguments(), 0ull, 48u);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 48u, grown.Arguments(), 0ull, 32u);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 80u, grown.Budget(), 0ull, 8u);
    CHECK(fx.SubmitAndWait() == 0);

    // A new recording resets the budget even if the scratch is reused after GPU completion.
    CHECK(fx.BeginCommandList() == 0);
    CHECK(SUCCEEDED(pass.BeginList(grown, 3u)));
    CHECK(grown.ProbeKind() == ProbeKind::None);
    guarded.dstArgsOffsetBytes = 0u;
    const ScarlettIndirectClampPass::BatchJob resetJob{guardUpload.Get(), nullptr, guarded};
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, grown, 4u, 3u, thread, nullptr, 0u, resetJob)));
    auto computeJob = resetJob;
    computeJob.options.kind = IndirectArgumentKind::Dispatch;
    computeJob.options.flags = ScarlettIndirectClampPass::kFlagArgumentProbe;
    computeJob.options.dispatchFlags = 0x20u; // Thread dimensions, rounded up by the CS group size.
    computeJob.options.threadGroupSize = {8u, 4u, 2u};
    computeJob.options.srcArgsOffsetBytes = 80u;
    computeJob.options.dstArgsOffsetBytes = 16u;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(grown, 4u, 3u, thread, computeJob)));
    CHECK(grown.ProbeKind() == ProbeKind::Compute);
    auto computeProbe = pass.CreateBudgetProbe();
    CHECK(computeProbe);
    pass.FinalizeListToCommon(list, grown, computeProbe.Get());
    CHECK(grown.BudgetProbe(3u) == computeProbe.Get());
    RecordCopyCommonBufferToReadback(list, readback.Get(), 96u, grown.Arguments(), 0ull, 16u);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 112u, grown.Budget(), 0ull, 8u);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 120u, grown.Arguments(), 16ull, 12u);
    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, 132u};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const auto* words = static_cast<const UINT*>(cpu);

    const UINT expectedGuard[]{1u << 22, 16u, 5u, 9u, 0u, 0u, 7u, 11u, 0u, 0u, 0u, 0u};
    const UINT expectedGrown[]{1024u, 1024u, 1u, 0u, 3u, 1u, 4u, 5u};
    const UINT expectedReset[]{3u, 1u, 4u, 5u};
    CHECK(std::memcmp(words + 0u / 4u, expectedGuard, sizeof(expectedGuard)) == 0);
    CHECK(std::memcmp(words + 48u / 4u, expectedGrown, sizeof(expectedGrown)) == 0);
    CHECK(words[80u / 4u] == (1u << 27) + 3u && words[84u / 4u] == 3u);
    {
        void* probeData = nullptr;
        const D3D12_RANGE probeRead{0u, ScarlettIndirectClampPass::kArgumentProbeBytes};
        CHECK(SUCCEEDED(budgetProbe->Map(0u, &probeRead, &probeData)) && probeData);
        const bool same = std::memcmp(probeData, words + 80u / 4u, ScarlettIndirectClampPass::kBudgetBytes) == 0;
        const UINT expectedMeshProbe[]{65536u, 0u, 0u, 0u, 0u, 0u};
        const bool meshSame = std::memcmp(static_cast<const UINT*>(probeData) + 2u,
                                          expectedMeshProbe, sizeof(expectedMeshProbe)) == 0;
        budgetProbe->Unmap(0u, &noWrite);
        CHECK(same && meshSame);
    }
    CHECK(std::memcmp(words + 96u / 4u, expectedReset, sizeof(expectedReset)) == 0);
    CHECK(words[112u / 4u] == 3u + 5u * 3u * 2u * 64u && words[116u / 4u] == 0u);
    {
        void* probeData = nullptr;
        const D3D12_RANGE probeRead{0u, ScarlettIndirectClampPass::kArgumentProbeBytes};
        CHECK(SUCCEEDED(computeProbe->Map(0u, &probeRead, &probeData)) && probeData);
        const auto* probeWords = static_cast<const UINT*>(probeData);
        const UINT expectedSource[]{33u, 9u, 3u};
        const UINT expectedConverted[]{5u, 3u, 2u};
        const bool matched = std::memcmp(probeWords + 2u, expectedSource, sizeof(expectedSource)) == 0 &&
            std::memcmp(probeWords + 5u, words + 120u / 4u, sizeof(expectedConverted)) == 0 &&
            std::memcmp(probeWords + 5u, expectedConverted, sizeof(expectedConverted)) == 0;
        computeProbe->Unmap(0u, &noWrite);
        CHECK(matched);
    }
    readback->Unmap(0u, &noWrite);
    return 0;
}

int TestIndirectWideComputeDispatchGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();

    // Signatures without the group-offset constant can execute only desktop-legal
    // dimensions. Rejected records keep their otherwise valid trailing dwords.
    constexpr UINT wideStride = 20u;
    constexpr UINT wideRecords = 7u;
    constexpr UINT wideBytes = wideRecords * wideStride;
    constexpr UINT wideInput[]{
        65535u, 1u, 1u, 0x11223344u, 0x55667788u,
        65536u, 1u, 1u, 0xaabbccddu, 0xeeff0011u,
        2u, 65536u, 1u, 0x13579bdfu, 0x2468ace0u,
        1048576u, 1u, 1u, 0x10203040u, 0x50607080u,
        1048577u, 1u, 1u, 0xdead0001u, 0xbeef0002u,
        1u, 1u, 65536u, 0x01020304u, 0x05060708u,
        5u, 0u, 1u, 0x50403020u, 0x04030201u,
    };
    constexpr UINT wideThreadStride = 24u;
    constexpr UINT wideThreadInput[]{
        0x11111111u, 65535u * 4u, 2u, 1u, 0x20u, 0xfeed0001u,
        0x22222222u, 65535u * 4u + 1u, 2u, 1u, 0x20u, 0xfeed0002u,
    };
    ComPtr<ID3D12Resource> wideUpload, wideThreadUpload, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, wideInput, sizeof(wideInput), wideUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, wideThreadInput, sizeof(wideThreadInput), wideThreadUpload.GetAddressOf())));
    constexpr UINT wideBatchOutBytes = wideBytes + sizeof(wideThreadInput);
    constexpr UINT rbTotal = wideBytes + 8u + wideBatchOutBytes + 8u;
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, rbTotal, readback.GetAddressOf())));

    // Standalone Record path
    ScarlettIndirectClampPass::ListScratch wideScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, wideScratch)));
    CHECK(SUCCEEDED(pass.BeginList(wideScratch, 6u)));
    ScarlettIndirectClampPass::Options wideOpts{};
    wideOpts.kind = IndirectArgumentKind::Dispatch;
    wideOpts.strideBytes = wideStride;
    wideOpts.maxRecords = wideRecords;
    CHECK(SUCCEEDED(pass.Record(list, wideScratch, wideUpload.Get(), nullptr, wideOpts)));
    pass.FinalizeListToCommon(list, wideScratch);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 0u, wideScratch.Arguments(), 0ull, wideBytes);
    RecordCopyCommonBufferToReadback(list, readback.Get(), wideBytes, wideScratch.Budget(), 0ull, 8u);

    // The live batch has the same limits. DispatchX checks them after conversion
    // from threads to groups and preserves the signature's constant prefix.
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
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, wideBatchScratch, 400u, 13u, thread, wideExtras, 1u, wideJob)));
    wideJob.options.srcArgsOffsetBytes = 3u * wideStride;
    wideJob.options.dstArgsOffsetBytes = 3u * wideStride;
    wideJob.options.maxRecords = wideRecords - 3u;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(wideBatchScratch, 400u, 13u, thread, wideJob)));
    ScarlettIndirectClampPass::BatchJob wideThreadJob{};
    wideThreadJob.source = wideThreadUpload.Get();
    wideThreadJob.options.kind = IndirectArgumentKind::Dispatch;
    wideThreadJob.options.strideBytes = wideThreadStride;
    wideThreadJob.options.payloadOffsetBytes = 4u;
    wideThreadJob.options.maxRecords = 2u;
    wideThreadJob.options.flags = ScarlettIndirectClampPass::kFlagXboxDispatchX |
        ScarlettIndirectClampPass::kFlagPreservePrefix;
    wideThreadJob.options.threadGroupSize = {4u, 2u, 1u};
    wideThreadJob.options.srcArgsOffsetBytes = 0u;
    wideThreadJob.options.dstArgsOffsetBytes = wideBytes;
    wideThreadJob.options.syncSourceUavBeforeRead = false;
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(wideBatchScratch, 400u, 13u, thread, wideThreadJob)));
    pass.FinalizeListToCommon(list, wideBatchScratch);

    constexpr UINT batchReadAt = wideBytes + 8u;
    constexpr UINT batchBudgetAt = batchReadAt + wideBatchOutBytes;
    RecordCopyCommonBufferToReadback(list, readback.Get(), batchReadAt, wideBatchScratch.Arguments(), 0ull, wideBatchOutBytes);
    RecordCopyCommonBufferToReadback(list, readback.Get(), batchBudgetAt, wideBatchScratch.Budget(), 0ull, 8u);
    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, rbTotal};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const auto* words = static_cast<const UINT*>(cpu);

    const UINT expectedWide[]{
        65535u, 1u, 1u, 0x11223344u, 0x55667788u,
        0u, 0u, 0u, 0xaabbccddu, 0xeeff0011u,
        0u, 0u, 0u, 0x13579bdfu, 0x2468ace0u,
        0u, 0u, 0u, 0x10203040u, 0x50607080u,
        0u, 0u, 0u, 0xdead0001u, 0xbeef0002u,
        0u, 0u, 0u, 0x01020304u, 0x05060708u,
        0u, 0u, 0u, 0x50403020u, 0x04030201u,
    };
    const UINT expectedWideThread[]{
        0x11111111u, 65535u, 1u, 1u, 0x20u, 0xfeed0001u,
        0x22222222u, 0u, 0u, 0u, 0x20u, 0xfeed0002u,
    };
    const UINT expectedWideCost = 65535u * 64u;
    CHECK(std::memcmp(words, expectedWide, sizeof(expectedWide)) == 0);
    CHECK(words[wideBytes / 4u] == expectedWideCost && words[(wideBytes + 4u) / 4u] == 5u);
    CHECK(std::memcmp(words + batchReadAt / 4u, expectedWide, sizeof(expectedWide)) == 0);
    CHECK(std::memcmp(words + (batchReadAt + wideBytes) / 4u, expectedWideThread, sizeof(expectedWideThread)) == 0);
    const UINT expectedWideBatchCost = expectedWideCost * 2u;
    CHECK(words[batchBudgetAt / 4u] == expectedWideBatchCost &&
          words[(batchBudgetAt + 4u) / 4u] == 6u);
    readback->Unmap(0u, &noWrite);
    return 0;
}

int TestIndirectWideExpandGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;

    // Exercise the conversion bytes and then execute the same records through
    // the offset-bearing signature. Each global thread has a hit counter.
    constexpr UINT expandStride = 12u;
    constexpr UINT expandInput[]{
        65535u, 1u, 1u,
        65536u, 1u, 1u,
        70000u, 2u, 3u,
        1048576u, 1u, 1u,
        1048577u, 1u, 1u,
        1u, 65536u, 1u,
        1u, 1u, 65536u,
        70000u, 0u, 1u,
        100u, 1u, 1u, // Beyond the count buffer's prefix.
    };
    constexpr UINT expandRecords = sizeof(expandInput) / expandStride;
    constexpr UINT activeRecords = expandRecords - 1u;
    constexpr UINT expandBytes = expandRecords * ScarlettIndirectClampPass::kWideDstStrideBytes;
    constexpr UINT countedArgumentBytes = expandBytes + sizeof(UINT);
    constexpr UINT resultGroups = 1048576u;
    constexpr UINT resultThreads = 2u * resultGroups;
    constexpr UINT resultWords = resultThreads + 1u; // Last word records invalid thread IDs.
    constexpr UINT resultBytes = resultWords * sizeof(UINT);
    constexpr UINT readbackBytes = countedArgumentBytes + resultBytes;
    ComPtr<ID3D12Resource> expandUpload, expandCount, result, zeroUpload, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, expandInput, sizeof(expandInput), expandUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, &activeRecords, sizeof(activeRecords), expandCount.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST,
          resultBytes, result.GetAddressOf(), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));
    const std::vector<UINT> zeroWords(resultWords);
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, zeroWords.data(), resultBytes, zeroUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, readbackBytes, readback.GetAddressOf())));

    constexpr std::string_view shader = R"hlsl(
cbuffer UserData : register(b0) { uint segmentBase; };
RWByteAddressBuffer Hits : register(u0);

[numthreads(2, 1, 1)]
void Main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID,
          uint3 threadId : SV_DispatchThreadID)
{
    uint globalGroup = segmentBase + group.x;
    uint globalThread = segmentBase * 2u + threadId.x;
    uint ignored;
    if (globalGroup >= 1048576u || globalThread != globalGroup * 2u + local.x) {
        Hits.InterlockedAdd(2097152u * 4u, 1u, ignored);
        return;
    }
    Hits.InterlockedAdd(globalThread * 4u, 1u, ignored);
}
)hlsl";
    std::vector<uint8_t> dxbc;
    CHECK(pc_compat::test_fixtures::CompileHlslShaderDxbc(shader, "Main", "cs_5_1",
          D3DCOMPILE_OPTIMIZATION_LEVEL3, dxbc));

    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants = {0u, 0u, 1u};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    parameters[1].Descriptor = {0u, 0u};
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{2u, parameters, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
    CHECK(d3d12);
    const auto serialize = std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(d3d12, "D3D12SerializeRootSignature"));
    CHECK(serialize);
    ComPtr<ID3DBlob> rootBlob;
    CHECK(SUCCEEDED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, rootBlob.GetAddressOf(), nullptr)));
    ComPtr<ID3D12RootSignature> root;
    CHECK(SUCCEEDED(device->CreateRootSignature(0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
          IID_PPV_ARGS(root.GetAddressOf()))));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
    pipelineDesc.pRootSignature = root.Get();
    pipelineDesc.CS = {dxbc.data(), dxbc.size()};
    ComPtr<ID3D12PipelineState> pipeline;
    CHECK(SUCCEEDED(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(pipeline.GetAddressOf()))));
    D3D12_INDIRECT_ARGUMENT_DESC arguments[2]{};
    arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    arguments[0].Constant = {0u, 0u, 1u};
    arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_COMMAND_SIGNATURE_DESC signatureDesc{
        ScarlettIndirectClampPass::kWideSegmentBytes, 2u, arguments, 0u};
    ComPtr<ID3D12CommandSignature> signature;
    CHECK(SUCCEEDED(device->CreateCommandSignature(&signatureDesc, root.Get(),
          IID_PPV_ARGS(signature.GetAddressOf()))));

    ScarlettIndirectClampPass::ListScratch expandScratch;
    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, expandScratch)));
    CHECK(SUCCEEDED(pass.BeginList(expandScratch, 77u)));
    ScarlettIndirectClampPass::Options expandOpts{};
    expandOpts.kind = IndirectArgumentKind::Dispatch;
    expandOpts.strideBytes = expandStride;
    expandOpts.dstStrideBytes = ScarlettIndirectClampPass::kWideDstStrideBytes;
    expandOpts.maxRecords = expandRecords;
    expandOpts.flags = ScarlettIndirectClampPass::kFlagWideExpand | ScarlettIndirectClampPass::kFlagHasCountBuffer;
    expandOpts.writeCountToScratch = true;
    CHECK(SUCCEEDED(pass.Record(list, expandScratch, expandUpload.Get(), expandCount.Get(), expandOpts)));
    pass.FinalizeListToCommon(list, expandScratch);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 0u, expandScratch.Arguments(), 0ull, countedArgumentBytes);

    list->CopyBufferRegion(result.Get(), 0u, zeroUpload.Get(), 0u, resultBytes);
    using pc_compat::test_fixtures::TransitionBarrier;
    const D3D12_RESOURCE_BARRIER executeBarriers[]{
        TransitionBarrier(result.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        TransitionBarrier(expandScratch.Arguments(), D3D12_RESOURCE_STATE_COMMON,
                          D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT),
    };
    list->ResourceBarrier(2u, executeBarriers);
    list->SetComputeRootSignature(root.Get());
    list->SetPipelineState(pipeline.Get());
    list->SetComputeRootUnorderedAccessView(1u, result->GetGPUVirtualAddress());
    list->ExecuteIndirect(signature.Get(), expandRecords * ScarlettIndirectClampPass::kWideSegmentCount,
                          expandScratch.Arguments(), 0ull, expandScratch.Arguments(), expandBytes);
    D3D12_RESOURCE_BARRIER writes{};
    writes.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    writes.UAV.pResource = result.Get();
    list->ResourceBarrier(1u, &writes);
    // Replay only the second segment of 65536 without a count buffer. Its
    // nonzero root constant must be reset when native ExecuteIndirect returns.
    list->ExecuteIndirect(signature.Get(), 1u, expandScratch.Arguments(),
                          ScarlettIndirectClampPass::kWideDstStrideBytes + ScarlettIndirectClampPass::kWideSegmentBytes,
                          nullptr, 0ull);
    list->ResourceBarrier(1u, &writes);
    list->Dispatch(1u, 1u, 1u);
    const auto copyResult = TransitionBarrier(
        result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1u, &copyResult);
    list->CopyBufferRegion(readback.Get(), countedArgumentBytes, result.Get(), 0u, resultBytes);
    CHECK(fx.SubmitAndWait() == 0);

    std::array<UINT, countedArgumentBytes / sizeof(UINT)> expected{};
    const auto putSeg = [&](UINT record, UINT seg, UINT gx, UINT gy, UINT gz, UINT base) noexcept {
        UINT* dst = expected.data() + record * (ScarlettIndirectClampPass::kWideDstStrideBytes / 4u) + seg * 4u;
        dst[0] = base; dst[1] = gx; dst[2] = gy; dst[3] = gz;
    };
    putSeg(0u, 0u, 65535u, 1u, 1u, 0u);
    putSeg(1u, 0u, 65535u, 1u, 1u, 0u);
    putSeg(1u, 1u, 1u, 1u, 1u, 65535u);
    putSeg(2u, 0u, 65535u, 2u, 3u, 0u);
    putSeg(2u, 1u, 4465u, 2u, 3u, 65535u);
    for (UINT seg = 0u; seg < 16u; ++seg) {
        putSeg(3u, seg, 65535u, 1u, 1u, seg * 65535u);
    }
    putSeg(3u, 16u, 16u, 1u, 1u, 1048560u);
    expected.back() = activeRecords * ScarlettIndirectClampPass::kWideSegmentCount;

    const D3D12_RANGE readRange{0u, readbackBytes};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const bool same = std::memcmp(cpu, expected.data(), countedArgumentBytes) == 0;
    const auto* hits = static_cast<const UINT*>(cpu) + expected.size();
    bool correct = hits[resultThreads] == 0u;
    for (UINT group = 0u; group < resultGroups && correct; ++group) {
        const UINT expectedHits = 1u + (group < 65535u ? 1u : 0u) +
            (group < 65536u ? 1u : 0u) + (group < 70000u ? 6u : 0u) +
            (group == 65535u ? 1u : 0u) + (group == 0u ? 1u : 0u);
        if (hits[group * 2u] != expectedHits || hits[group * 2u + 1u] != expectedHits) {
            std::fprintf(stderr, "Wide segment group %u: hits %u/%u, expected %u\n",
                group, hits[group * 2u], hits[group * 2u + 1u], expectedHits);
            correct = false;
        }
    }
    readback->Unmap(0u, &noWrite);
    CHECK(same && correct);
    return 0;
}

int TestIndirectMeshLayoutsGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();

    // Console mesh records use X only. Adjacent DWORDs can contain stale values.
    // Exercise both source layouts with leading padding, nonempty suffix, and projected window bounds.
    constexpr UINT meshStride = 24u;
    constexpr UINT meshInput[]{
        0x11111111u, 65535u, UINT_MAX, 9u, 0x1234u, 0x5678u,
        0x22222222u, 65536u, 1u, 1u, 0x2345u, 0x6789u,
        0x33333333u, 7u, UINT_MAX, UINT_MAX, 0x3456u, 0x789au,
        0x44444444u, 0u, UINT_MAX, UINT_MAX, 0x4567u, 0x89abu,
    };
    constexpr UINT64 meshNativeOrigin = 64ull;
    constexpr UINT64 meshWindowEnd = meshNativeOrigin + sizeof(meshInput);
    const UINT adjacentMeshRecord[]{0x55555555u, 19u, 1u, 1u, 0x5555u, 0x6666u};

    ComPtr<ID3D12Resource> meshUpload, readback;
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_UPLOAD,
                               D3D12_RESOURCE_STATE_GENERIC_READ,
                               meshWindowEnd + sizeof(adjacentMeshRecord), meshUpload.GetAddressOf())));
    {
        const D3D12_RANGE noRead{0u, 0u};
        void* cpu = nullptr;
        CHECK(SUCCEEDED(meshUpload->Map(0u, &noRead, &cpu)) && cpu != nullptr);
        std::memcpy(static_cast<std::byte*>(cpu) + meshNativeOrigin, meshInput, sizeof(meshInput));
        std::memcpy(static_cast<std::byte*>(cpu) + meshWindowEnd, adjacentMeshRecord, sizeof(adjacentMeshRecord));
        meshUpload->Unmap(0u, nullptr);
    }
    constexpr UINT meshSingleAt = 0u;
    constexpr UINT meshBatchAt = sizeof(meshInput) + 8u;
    constexpr UINT rbTotal = meshBatchAt + sizeof(meshInput) + 8u;
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, rbTotal, readback.GetAddressOf())));

    std::array<ScarlettIndirectClampPass::ListScratch, 2u> meshScratches;
    ComPtr<ID3D12Resource> appendedMeshProbe;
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
        mesh.options.srcArgsOffsetBytes = meshNativeOrigin;
        mesh.options.knownSource = {meshWindowEnd, meshUpload->GetGPUVirtualAddress(), false, true, true};
        if (batched) {
            CHECK(SUCCEEDED(pass.OpenLiveBatch(list, meshScratch, 5u, generation, thread, nullptr, 0u, mesh)));
        } else {
            CHECK(SUCCEEDED(pass.Record(list, meshScratch, mesh.source, nullptr, mesh.options)));
        }
        mesh.options.srcArgsOffsetBytes = meshNativeOrigin + 2u * meshStride;
        mesh.options.dstArgsOffsetBytes = 2u * meshStride;
        mesh.options.flags = ScarlettIndirectClampPass::kFlagXboxMeshX;
        auto truncated = mesh;
        truncated.options.strideBytes = 16u; // After the 4-byte prefix, only a plain mesh payload fits.
        if (batched) {
            CHECK(pass.AppendLiveBatchJob(meshScratch, 5u, generation, thread, truncated) == E_INVALIDARG);
            mesh.options.flags |= ScarlettIndirectClampPass::kFlagArgumentProbe;
            mesh.options.maxRecords = 1u;
            CHECK(SUCCEEDED(pass.AppendLiveBatchJob(meshScratch, 5u, generation, thread, mesh)));
            // The next job cannot overwrite the recording's already selected sample.
            mesh.options.srcArgsOffsetBytes += meshStride;
            mesh.options.dstArgsOffsetBytes += meshStride;
            CHECK(pass.AppendLiveBatchJob(meshScratch, 5u, generation, thread, mesh) == E_INVALIDARG);
            mesh.options.flags &= ~ScarlettIndirectClampPass::kFlagArgumentProbe;
            CHECK(SUCCEEDED(pass.AppendLiveBatchJob(meshScratch, 5u, generation, thread, mesh)));
            appendedMeshProbe = pass.CreateBudgetProbe();
            CHECK(appendedMeshProbe && meshScratch.ProbeKind() == ScarlettIndirectClampPass::ArgumentProbeKind::Mesh);
        } else {
            CHECK(pass.Record(list, meshScratch, mesh.source, nullptr, truncated.options) == E_INVALIDARG);
            CHECK(SUCCEEDED(pass.Record(list, meshScratch, mesh.source, nullptr, mesh.options)));
        }
        // The neighboring record fits in the GPU resource. Both conversion
        // paths must reject reading it through this projected window.
        auto beyond = mesh;
        beyond.options.srcArgsOffsetBytes = meshWindowEnd - meshStride;
        beyond.options.dstArgsOffsetBytes = sizeof(meshInput) + meshStride;
        beyond.options.maxRecords = 2u;
        if (batched) {
            CHECK(pass.AppendLiveBatchJob(meshScratch, 5u, generation, thread, beyond) == E_INVALIDARG);
        } else {
            CHECK(pass.Record(list, meshScratch, mesh.source, nullptr, beyond.options) == E_INVALIDARG);
        }
        pass.FinalizeListToCommon(list, meshScratch, batched ? appendedMeshProbe.Get() : nullptr);
        const UINT readAt = batched ? meshBatchAt : meshSingleAt;
        RecordCopyCommonBufferToReadback(list, readback.Get(), readAt, meshScratch.Arguments(), 0ull, sizeof(meshInput));
        RecordCopyCommonBufferToReadback(list, readback.Get(), readAt + sizeof(meshInput), meshScratch.Budget(), 0ull, 8u);
    }
    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, rbTotal};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const auto* words = static_cast<const UINT*>(cpu);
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
    readback->Unmap(0u, &noWrite);

    void* probeData = nullptr;
    const D3D12_RANGE probeRead{0u, ScarlettIndirectClampPass::kArgumentProbeBytes};
    CHECK(SUCCEEDED(appendedMeshProbe->Map(0u, &probeRead, &probeData)) && probeData != nullptr);
    const UINT expectedAppendedMesh[]{7u, 0u, 0u, 7u, 1u, 1u};
    const bool appendedMeshSame = std::memcmp(static_cast<const UINT*>(probeData) + 2u,
                                              expectedAppendedMesh, sizeof(expectedAppendedMesh)) == 0;
    appendedMeshProbe->Unmap(0u, &noWrite);
    CHECK(appendedMeshSame);
    return 0;
}

int TestIndirectCountedAggregateParityGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();

    // A counted draw crosses both the 64-lane standalone group and the
    // 256-lane live-batch round. Saturation must not consume the unused tail,
    // overflow the total, or refuse a small record that still fits.
    constexpr UINT aggregateRecords = 321u;
    constexpr UINT aggregateActive = 319u;
    constexpr UINT aggregateCost = (1u << 22) - 1u;
    constexpr UINT aggregateBytes = aggregateRecords * 16u;
    constexpr UINT aggregateSpan = aggregateBytes + 4u;
    constexpr UINT aggregateSingleAt = 0u;
    constexpr UINT aggregateBatchAt = aggregateSingleAt + aggregateSpan + 8u;
    constexpr UINT aggregateReadEnd = aggregateBatchAt + aggregateSpan + 8u;

    std::array<UINT, aggregateRecords * 4u> aggregateInput{};
    for (UINT i = 0u; i < aggregateRecords; ++i) {
        aggregateInput[i * 4u] = aggregateCost;
        aggregateInput[i * 4u + 1u] = 1u;
        aggregateInput[i * 4u + 2u] = i + 1u;
        aggregateInput[i * 4u + 3u] = 7u;
    }
    aggregateInput[4u] = 1u << 23; // malformed record, counted once
    aggregateInput[(aggregateActive - 1u) * 4u] = 3u;

    ComPtr<ID3D12Resource> aggregateUpload, aggregateCount, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, aggregateInput.data(), sizeof(aggregateInput), aggregateUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, &aggregateActive, sizeof(aggregateActive), aggregateCount.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, aggregateReadEnd, readback.GetAddressOf())));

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
    CHECK(SUCCEEDED(pass.Record(list, aggregateSingle, aggregateUpload.Get(), aggregateCount.Get(), aggregate)));
    pass.FinalizeListToCommon(list, aggregateSingle);
    RecordCopyCommonBufferToReadback(list, readback.Get(), aggregateSingleAt, aggregateSingle.Arguments(), 0ull, aggregateSpan);
    RecordCopyCommonBufferToReadback(list, readback.Get(), aggregateSingleAt + aggregateSpan, aggregateSingle.Budget(), 0ull, 8u);

    ScarlettIndirectClampPass::BatchJob aggregateJob{};
    aggregateJob.source = aggregateUpload.Get();
    aggregateJob.count = aggregateCount.Get();
    aggregateJob.options = aggregate;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, aggregateBatch, 4u, 5u, thread, nullptr, 0u, aggregateJob)));
    aggregateBatch.CloseLiveBatch();
    pass.FinalizeListToCommon(list, aggregateBatch);
    RecordCopyCommonBufferToReadback(list, readback.Get(), aggregateBatchAt, aggregateBatch.Arguments(), 0ull, aggregateSpan);
    RecordCopyCommonBufferToReadback(list, readback.Get(), aggregateBatchAt + aggregateSpan, aggregateBatch.Budget(), 0ull, 8u);

    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, aggregateReadEnd};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const auto* words = static_cast<const UINT*>(cpu);
    for (const UINT start : {aggregateSingleAt, aggregateBatchAt}) {
        const UINT zeros[4]{};
        for (UINT i = 0u; i < aggregateRecords; ++i) {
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
    readback->Unmap(0u, &noWrite);
    return 0;
}

int TestIndirectHeterogeneousBatchAndReclaimGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();
    using AppendStatus = ScarlettIndirectClampPass::LiveBatchAppendStatus;

    // Multi-record heterogeneous live batching with pre-bound extraInputs,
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
    ComPtr<ID3D12Resource> hetBufA, hetBufB, hetUnbound, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, hetBufAData, sizeof(hetBufAData), hetBufA.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, hetBufBData, sizeof(hetBufBData), hetBufB.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_UPLOAD,
                               D3D12_RESOURCE_STATE_GENERIC_READ, 64u, hetUnbound.GetAddressOf())));
    constexpr UINT hetOutBytes = 176u;
    constexpr UINT reclaimOutBytes = 8u * 16u;
    constexpr UINT hetBudgetAt = hetOutBytes;
    constexpr UINT reclaimReadAt = hetBudgetAt + 8u;
    constexpr UINT rbTotal = reclaimReadAt + reclaimOutBytes;
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, rbTotal, readback.GetAddressOf())));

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
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, hetScratch, 10u, 9u, thread, hetExtras, 1u, hetJob0)));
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
    pass.FinalizeListToCommon(list, hetScratch);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 0u, hetScratch.Arguments(), 0ull, hetOutBytes);
    RecordCopyCommonBufferToReadback(list, readback.Get(), hetBudgetAt, hetScratch.Budget(), 0ull, 8u);

    // Verify tail reclamation keeps 8 consecutive small batches inside the single 64 KiB upload table.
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
        CHECK(SUCCEEDED(pass.OpenLiveBatch(list, reclaimScratch, 20u + b, 10u, thread, nullptr, 0u, tiny)));
        reclaimScratch.CloseLiveBatch();
    }
    CHECK(reclaimScratch.BatchJobTable() == reclaimTableRes);
    CHECK(reclaimScratch.BatchJobTableCapacityBytes() == 65536u);
    CHECK(reclaimScratch.BatchJobTableUsedBytes() ==
          8u * (ScarlettIndirectClampPass::kLiveBatchHeaderBytes +
                ScarlettIndirectClampPass::kLiveBatchJobDescBytes));
    pass.FinalizeListToCommon(list, reclaimScratch);
    RecordCopyCommonBufferToReadback(list, readback.Get(), reclaimReadAt, reclaimScratch.Arguments(), 0ull, reclaimOutBytes);
    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, rbTotal};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const auto* words = static_cast<const UINT*>(cpu);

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
    CHECK(std::memcmp(words, expectedHet, sizeof(expectedHet)) == 0);
    CHECK(words[hetBudgetAt / 4u] == 1367u && words[hetBudgetAt / 4u + 1u] == 1u);
    for (UINT b = 0u; b < 8u; ++b) {
        const UINT* expectedRec = ((b & 1u) == 0u) ? (expectedHet + 0u) : (expectedHet + 4u);
        CHECK(std::memcmp(words + (reclaimReadAt + b * 16u) / 4u, expectedRec, 16u) == 0);
    }
    readback->Unmap(0u, &noWrite);
    return 0;
}

int TestIndirectHazardSplitAndImmutableGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();
    using AppendStatus = ScarlettIndirectClampPass::LiveBatchAppendStatus;

    // Hazard split boundary (mutable DEFAULT batch epoch split across GPU copy,
    // plus GPU-immutable UPLOAD-only batch rejecting DEFAULT-heap appends).
    constexpr UINT hazInitData[]{
        10u, 2u, 3u, 4u,
        20u, 3u, 5u, 6u,
        77u, 5u, 8u, 9u,
    };
    constexpr UINT immBufAData[]{6u, 2u, 10u, 3u};
    constexpr UINT immBufBData[]{12u, 2u, 4u, 0xfffffffeu, 1u, 0x778899aau};

    ComPtr<ID3D12Resource> hazUpload, hazDefault, disjointBuf, immBufA, immBufB, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, hazInitData, sizeof(hazInitData), hazUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                               D3D12_RESOURCE_STATE_COPY_DEST, 32u, hazDefault.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                               D3D12_RESOURCE_STATE_COMMON, 64u, disjointBuf.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, immBufAData, sizeof(immBufAData), immBufA.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, immBufBData, sizeof(immBufBData), immBufB.GetAddressOf())));
    constexpr UINT hazOutBytes = 88u;
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, hazOutBytes, readback.GetAddressOf())));

    list->CopyBufferRegion(hazDefault.Get(), 0u, hazUpload.Get(), 0u, 32u);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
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
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, hazScratch, 100u, 11u, thread, nullptr, 0u, hazJob)));
    CHECK(!hazScratch.IsLiveBatchGpuImmutableInputsOnly());
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten({}, textureWriter.HasUnknownBufferWrites(true, true)));
    ID3D12Resource* disjointWriters[]{disjointBuf.Get()};
    ID3D12Resource* argumentWriters[]{hazDefault.Get()};

    access_cache::TranslatedGraphicsPlan graphicsPlan{};
    graphicsPlan.vs.psv0.parsed = true;
    graphicsPlan.vs.psv0.srvCount = 1u;
    const auto graphicsAccess = access_gfx::ClassifyGraphicsUavAccess(graphicsPlan);
    CHECK(!graphicsAccess.writes.Any());
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten({},
        graphicsAccess.opaque.Any() || graphicsAccess.writes.Any()));

    access_cache::TranslatedComputePlan computePlan{};
    computePlan.cs.psv0.parsed = true;
    computePlan.cs.psv0.srvCount = 1u;
    const auto readOnly = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(computePlan, computePlan.cs.psv0);
    CHECK(!readOnly.mayWriteUav);
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten({}, readOnly.HasUnknownWrites(true, false)));
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten(disjointWriters, false));

    auto textureGfx = graphicsPlan;
    textureGfx.featureMask = access_cache::kFeatDirectHeap;
    textureGfx.vs.psv0 = csAccess;
    const auto textureAccess = access_gfx::ClassifyGraphicsUavAccess(textureGfx);
    CHECK(textureAccess.opaque.texture || textureAccess.writes.texture);
    CHECK(!hazScratch.LiveBatchInputsMayBeWritten({},
        textureAccess.opaque.buffer || textureAccess.writes.buffer));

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
    CHECK(access_gfx::ClassifyGraphicsUavAccess(graphicsPlan).writes.Any());
    CHECK(writer.mayWriteUav && !writer.HasUnknownWrites(false, false));
    CHECK(hazScratch.LiveBatchInputsMayBeWritten(argumentWriters, writer.HasUnknownWrites(false, false)));
    const auto graphicsWriterAccess = access_gfx::ClassifyGraphicsUavAccess(graphicsPlan);
    CHECK(hazScratch.LiveBatchInputsMayBeWritten({},
        graphicsWriterAccess.opaque.Any() || graphicsWriterAccess.writes.Any()));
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
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, hazScratch, 101u, 11u, thread, nullptr, 0u, hazJob)));
    hazScratch.CloseLiveBatch();

    const ScarlettIndirectClampPass::LiveBatchInputSpec immExtras[]{
        {immBufB.Get(), 0ull, false},
    };
    ScarlettIndirectClampPass::BatchJob immJob0{};
    immJob0.source = immBufA.Get();
    immJob0.options.kind = IndirectArgumentKind::DrawInstanced;
    immJob0.options.strideBytes = 16u;
    immJob0.options.maxRecords = 1u;
    immJob0.options.dstArgsOffsetBytes = 48u;
    immJob0.options.syncSourceUavBeforeRead = false;
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, hazScratch, 200u, 11u, thread, immExtras, 1u, immJob0)));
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
    immJob1.source = immBufB.Get();
    immJob1.options.kind = IndirectArgumentKind::DrawIndexed;
    immJob1.options.strideBytes = 24u;
    immJob1.options.maxRecords = 1u;
    immJob1.options.dstArgsOffsetBytes = 64u;
    immJob1.options.syncSourceUavBeforeRead = false;
    CHECK(hazScratch.CheckLiveBatchAppend(200u, 11u, thread, immJob1) == AppendStatus::Ready);
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(hazScratch, 200u, 11u, thread, immJob1)));
    pass.FinalizeListToCommon(list, hazScratch);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 0u, hazScratch.Arguments(), 0ull, hazOutBytes);
    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, hazOutBytes};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const UINT expectedHaz[]{
        10u, 2u, 3u, 4u,
        20u, 3u, 5u, 6u,
        77u, 5u, 8u, 9u,
        6u, 2u, 10u, 3u,
        12u, 2u, 4u, 0xfffffffeu, 1u, 0x778899aau,
    };
    static_assert(sizeof(expectedHaz) == hazOutBytes);
    CHECK(std::memcmp(cpu, expectedHaz, sizeof(expectedHaz)) == 0);
    readback->Unmap(0u, &noWrite);
    return 0;
}

int TestIndirectCountedTailBoundariesGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();

    // Counted tail boundaries inside a single live batch
    // (count < maxRecords, partial countRecordBase tail, countRecordBase >= count, count > maxRecords).
    constexpr UINT tailStride = 20u;
    constexpr UINT tailArgsData[]{
        10u, 1u, 100u, 1u, 0xa001u,
        20u, 2u, 200u, 2u, 0xa002u,
        30u, 3u, 300u, 3u, 0xa003u,
        40u, 4u, 400u, 4u, 0xa004u,
        1u << 23, 1u, 500u, 5u, 0xa005u, // inactive when count == 3; must not charge or count as limited
    };
    const UINT tailActualCount = 3u;
    constexpr UINT tailOutBytes = 276u;
    ComPtr<ID3D12Resource> tailArgsUpload, tailCountUpload, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, tailArgsData, sizeof(tailArgsData), tailArgsUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, &tailActualCount, sizeof(tailActualCount), tailCountUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, tailOutBytes + 8u, readback.GetAddressOf())));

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
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, tailScratch, 300u, 12u, thread, nullptr, 0u, tailJob)));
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
    pass.FinalizeListToCommon(list, tailScratch);
    RecordCopyCommonBufferToReadback(list, readback.Get(), 0u, tailScratch.Arguments(), 0ull, tailOutBytes);
    RecordCopyCommonBufferToReadback(list, readback.Get(), tailOutBytes, tailScratch.Budget(), 0ull, 8u);
    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, tailOutBytes + 8u};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const auto* words = static_cast<const UINT*>(cpu);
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
    CHECK(std::memcmp(words, expectedTail, sizeof(expectedTail)) == 0);
    CHECK(words[tailOutBytes / 4u] == 320u && words[tailOutBytes / 4u + 1u] == 0u);
    readback->Unmap(0u, &noWrite);
    return 0;
}

int TestIndirectPreservePrefixParityGpu(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const list = fx.List();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();

    // kFlagPreservePrefix (CONSTANT + DISPATCH/DispatchX) single vs live-batch parity.
    constexpr UINT prefixStride = 24u;
    constexpr UINT prefixDispatchInput[]{
        0x11110001u, 0x22220001u, 4u, 2u, 1u, 0xaaaa0001u,         // active normal record
        0x11110002u, 0x22220002u, 1048577u, 1u, 1u, 0xaaaa0002u,   // active wide-X overflow -> zeroed payload
        0x11110003u, 0x22220003u, 65535u, 65535u, 1u, 0xaaaa0003u, // legal axes; diagnostic cost wraps
        0xdead0001u, 0xdead0002u, 8u, 8u, 1u, 0xdead0003u,         // inactive (record 3 >= count 3) -> full zero
    };
    constexpr UINT prefixDispatchXInput[]{
        0x33330001u, 13u, 5u, 2u, 0x20u, 0xbbbb0001u,              // thread dimensions -> 4x3x2, keep prefix & flags/trail
        0x33330002u, 0u, 5u, 1u, 0x20u, 0xbbbb0002u,               // zero axis -> 0x0x0, keep prefix & flags/trail
    };
    const UINT prefixActualCount = 3u;
    constexpr UINT prefixJobABytes = sizeof(prefixDispatchInput) + sizeof(UINT);
    constexpr UINT prefixOutBytes = prefixJobABytes + sizeof(prefixDispatchXInput);
    constexpr UINT prefixSingleReadAt = 0u;
    constexpr UINT prefixSingleBudgetAt = prefixSingleReadAt + prefixOutBytes;
    constexpr UINT prefixBatchReadAt = prefixSingleBudgetAt + 8u;
    constexpr UINT prefixBatchBudgetAt = prefixBatchReadAt + prefixOutBytes;
    constexpr UINT rbTotal = prefixBatchBudgetAt + 8u;

    ComPtr<ID3D12Resource> prefixDispatchUpload, prefixDispatchXUpload, prefixCountUpload, readback;
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, prefixDispatchInput, sizeof(prefixDispatchInput), prefixDispatchUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, prefixDispatchXInput, sizeof(prefixDispatchXInput), prefixDispatchXUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateSeededUploadBuffer(device, &prefixActualCount, sizeof(prefixActualCount), prefixCountUpload.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, rbTotal, readback.GetAddressOf())));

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
    CHECK(SUCCEEDED(pass.Record(list, prefixSingleScratch, prefixJobA.source, prefixJobA.count, prefixJobA.options)));
    CHECK(SUCCEEDED(pass.Record(list, prefixSingleScratch, prefixJobB.source, nullptr, prefixJobB.options)));
    pass.FinalizeListToCommon(list, prefixSingleScratch);

    CHECK(SUCCEEDED(pass.AcquireListScratch(4096u, prefixBatchScratch)));
    CHECK(SUCCEEDED(pass.BeginList(prefixBatchScratch, 15u)));
    const ScarlettIndirectClampPass::LiveBatchInputSpec prefixExtras[]{
        {prefixDispatchXUpload.Get(), 0ull, false},
    };
    CHECK(SUCCEEDED(pass.OpenLiveBatch(list, prefixBatchScratch, 500u, 15u, thread, prefixExtras, 1u, prefixJobA)));
    CHECK(SUCCEEDED(pass.AppendLiveBatchJob(prefixBatchScratch, 500u, 15u, thread, prefixJobB)));
    pass.FinalizeListToCommon(list, prefixBatchScratch);

    RecordCopyCommonBufferToReadback(list, readback.Get(), prefixSingleReadAt, prefixSingleScratch.Arguments(), 0ull, prefixOutBytes);
    RecordCopyCommonBufferToReadback(list, readback.Get(), prefixSingleBudgetAt, prefixSingleScratch.Budget(), 0ull, 8u);
    RecordCopyCommonBufferToReadback(list, readback.Get(), prefixBatchReadAt, prefixBatchScratch.Arguments(), 0ull, prefixOutBytes);
    RecordCopyCommonBufferToReadback(list, readback.Get(), prefixBatchBudgetAt, prefixBatchScratch.Budget(), 0ull, 8u);
    CHECK(fx.SubmitAndWait() == 0);

    const D3D12_RANGE readRange{0u, rbTotal};
    const D3D12_RANGE noWrite{0u, 0u};
    void* cpu = nullptr;
    CHECK(SUCCEEDED(readback->Map(0u, &readRange, &cpu)) && cpu != nullptr);
    const auto* words = static_cast<const UINT*>(cpu);

    const UINT expectedPrefix[]{
        // Job A: 2-dword prefix + Dispatch + 1-dword trail, counted (3 of 4 active) + written count.
        0x11110001u, 0x22220001u, 4u, 2u, 1u, 0xaaaa0001u,
        0x11110002u, 0x22220002u, 0u, 0u, 0u, 0xaaaa0002u,
        0x11110003u, 0x22220003u, 65535u, 65535u, 1u, 0xaaaa0003u,
        0u, 0u, 0u, 0u, 0u, 0u,
        3u,
        // Job B: 1-dword prefix + DispatchX (thread dims 4x2x1) + flags + 1-dword trail.
        0x33330001u, 4u, 3u, 2u, 0x20u, 0xbbbb0001u,
        0x33330002u, 0u, 0u, 0u, 0x20u, 0xbbbb0002u,
    };
    static_assert(sizeof(expectedPrefix) == prefixOutBytes);
    // Only conversion ran. Preserve the modulo cost's upper bit without
    // counting the large, per-axis-legal dispatch as limited.
    constexpr UINT expectedPrefixCost = static_cast<UINT>((8ull + 24ull + 65535ull * 65535ull) * 64ull);
    for (const auto [readAt, budgetAt] : std::array<std::pair<UINT, UINT>, 2>{
             {{prefixSingleReadAt, prefixSingleBudgetAt}, {prefixBatchReadAt, prefixBatchBudgetAt}}}) {
        CHECK(std::memcmp(words + readAt / 4u, expectedPrefix, sizeof(expectedPrefix)) == 0);
        CHECK(words[budgetAt / 4u] == expectedPrefixCost && words[budgetAt / 4u + 1u] == 1u);
    }
    readback->Unmap(0u, &noWrite);
    return 0;
}

int TestIndirectWriteLogAndWalkingWindowGpu(IndirectPayloadGpuFixture& fx)
{
    ID3D12Device* const device = fx.Device();
    auto& pass = *fx.pass;
    const UINT thread = GetCurrentThreadId();
    using AppendStatus = ScarlettIndirectClampPass::LiveBatchAppendStatus;

    ComPtr<ID3D12CommandAllocator> uAlloc;
    ComPtr<ID3D12GraphicsCommandList> uList;
    CHECK(SUCCEEDED(device->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(uAlloc.GetAddressOf()))));
    CHECK(SUCCEEDED(device->CreateCommandList(
        0u, D3D12_COMMAND_LIST_TYPE_DIRECT, uAlloc.Get(), nullptr, IID_PPV_ARGS(uList.GetAddressOf()))));
    ComPtr<ID3D12Resource> ringBuf;
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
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

    auto padded = rJob;
    padded.options.dstStrideBytes = padded.options.strideBytes;
    CHECK(uScratch.TryFindDuplicateLiveBatchJob(700u, 77u, thread, padded, dupDst));
    padded.options.dstStrideBytes += 4u;
    CHECK(!uScratch.TryFindDuplicateLiveBatchJob(700u, 77u, thread, padded, dupDst));

    // Disjoint write [0, 256) keeps the open batch alive for reads at [1024, ...).
    CHECK(!uScratch.InvalidateLiveBatchRange(ringBuf.Get(), 0ull, 256ull));
    CHECK(uScratch.HasOpenLiveBatch());
    CHECK(uScratch.TryFindDuplicateLiveBatchJob(700u, 77u, thread, rJob, dupDst) && dupDst == 0ull);

    // Appending a job that reads inside the written [0, 256) range must report EpochChanged.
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

    CHECK(!uScratch.TryLookupWalkingWindow(
        700u, 77u, thread, ringBuf.Get(), 1056u, padded.options, dupDst));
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

    pass.FinalizeListToCommon(uList.Get(), uScratch);
    CHECK(SUCCEEDED(uList->Close()));
    return 0;
}

int TestDirectBindlessShadowGpuCopy(IndirectPayloadGpuFixture& fx)
{
    CHECK(fx.BeginCommandList() == 0);
    ID3D12Device* const device = fx.Device();
    ID3D12GraphicsCommandList* const cmdList = fx.List();

    // Real GPU batched unaligned shadow copy (+16B and +80B slices sharing the
    // same DEFAULT ALLOW_UNORDERED_ACCESS source arena) using
    // RecordBatchedReadOnlyBufferShadowCopies with a global UAV barrier and
    // deduplicated source transition.
    ComPtr<ID3D12Resource> uploadSrc, gpuSkinArena, shadowBufA, shadowBufB, readbackBuf;
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_UPLOAD,
                               D3D12_RESOURCE_STATE_GENERIC_READ, 256ull, uploadSrc.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                               D3D12_RESOURCE_STATE_COMMON, 256ull, gpuSkinArena.GetAddressOf(),
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                               D3D12_RESOURCE_STATE_COMMON, 48ull, shadowBufA.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_DEFAULT,
                               D3D12_RESOURCE_STATE_COMMON, 48ull, shadowBufB.GetAddressOf())));
    CHECK(SUCCEEDED(CreateCommittedBuffer(device, D3D12_HEAP_TYPE_READBACK,
                               D3D12_RESOURCE_STATE_COPY_DEST, 96ull, readbackBuf.GetAddressOf())));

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
    void* mapped = nullptr;
    CHECK(SUCCEEDED(uploadSrc->Map(0u, nullptr, &mapped)) && mapped != nullptr);
    std::memset(mapped, 0, 256u);
    std::memcpy(static_cast<uint8_t*>(mapped) + 16u, expectedVertsA.data(), sizeof(expectedVertsA));
    std::memcpy(static_cast<uint8_t*>(mapped) + 80u, expectedVertsB.data(), sizeof(expectedVertsB));
    // Store non-zero stale-VRAM poison pattern at +192B to simulate recycled shadow buffers.
    std::array<UINT32, 12> stalePoison{};
    stalePoison.fill(0xDEADBEEFu);
    std::memcpy(static_cast<uint8_t*>(mapped) + 192u, stalePoison.data(), sizeof(stalePoison));
    uploadSrc->Unmap(0u, nullptr);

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
    CHECK(SUCCEEDED(pc_compat::binding_common::RecordBatchedReadOnlyBufferShadowCopies(
        cmdList, copies.data(), copies.size(), /*needUavBarrier=*/true,
        preBarriers, postBarriers)));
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

    CHECK(fx.SubmitAndWait(10000u) == 0);

    void* rbMapped = nullptr;
    const D3D12_RANGE readRange{0u, 96u};
    const D3D12_RANGE emptyWrite{0u, 0u};
    CHECK(SUCCEEDED(readbackBuf->Map(0u, &readRange, &rbMapped)) && rbMapped != nullptr);
    std::array<UINT32, 12> actualVertsA{};
    std::array<UINT32, 12> actualVertsB{};
    std::memcpy(actualVertsA.data(), rbMapped, sizeof(actualVertsA));
    std::memcpy(actualVertsB.data(), static_cast<const uint8_t*>(rbMapped) + 48u, sizeof(actualVertsB));
    readbackBuf->Unmap(0u, &emptyWrite);
    CHECK(actualVertsA == expectedVertsA);
    CHECK(actualVertsB == expectedVertsB);
    return 0;
}

// ---------------------------------------------------------------------------
// Case Registry and Shared Test Runner Dispatch (N02 / E10)
// ---------------------------------------------------------------------------

template <int (*Fn)()>
pc_compat::test_runner::CaseResult WrapCpuCase(const pc_compat::test_runner::CaseContext&)
{
    return Fn() == 0
        ? pc_compat::test_runner::CaseResult::Pass()
        : pc_compat::test_runner::CaseResult::Fail("assertion failed");
}

template <int (*Fn)(IndirectPayloadGpuFixture&)>
pc_compat::test_runner::CaseResult WrapGpuCase(const pc_compat::test_runner::CaseContext& ctx)
{
    auto* const fx = static_cast<IndirectPayloadGpuFixture*>(ctx.userData);
    if (!fx) {
        return pc_compat::test_runner::CaseResult::Fail("missing GPU fixture");
    }
    const auto init = fx->EnsureInitialized();
    if (init.outcome != pc_compat::test_runner::CaseOutcome::Pass) {
        return init;
    }
    return Fn(*fx) == 0
        ? pc_compat::test_runner::CaseResult::Pass()
        : pc_compat::test_runner::CaseResult::Fail("assertion failed");
}

int TestIndirectGeometryBoundariesCpu()
{
    return pc_compat::test_fixtures::CheckNativeIndirectGeometryBoundaries() ? 0 : 1;
}

int TestIndirectGapGpu(IndirectPayloadGpuFixture& fx)
{
    return pc_compat::test_fixtures::CheckNativeIndirectGap(fx.Device()) ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv)
{
    using namespace pc_compat::test_runner;

    IndirectPayloadGpuFixture gpuFixture{};
    RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_indirect_payload_test";
    cfg.userData = &gpuFixture;

    const std::vector<CaseSpec> cases = {
        {"root_va_and_tracker", "cpu", nullptr, kDepCpu, true, false, false,
         "targeted buffer-UAV epoch isolation and short-tail root CBV range contracts",
         &WrapCpuCase<TestRootVaAndTrackerContracts>},
        {"direct_bindless_shadow_cpu", "cpu", nullptr, kDepCpu, true, false, false,
         "direct-bindless buffer shadow epoch isolation, TLS clean-shadow, meta cache, span merge",
         &WrapCpuCase<TestDirectBindlessShadowCpuContracts>},
        {"physical_budget_streamed_accounting_cpu", "cpu", nullptr, kDepCpu, true, false, false,
         "H04 physical streamed-heap lease vs logical SRV texture accounting and zero double-count",
         &WrapCpuCase<TestPhysicalBudgetStreamedAccountingCpu>},
        {"placed_heap_candidate_order_cpu", "cpu", nullptr, kDepCpu, true, false, false,
         "placed texture candidate packing uses frozen occupancy samples before actual fit recheck",
         &WrapCpuCase<TestPlacedHeapCandidateOrderCpu>},
        {"indirect_dispatch_and_graphics", "gpu", nullptr, kDepGpu, true, false, false,
         "GPU-written indirect payloads, DispatchL2/DispatchX, counted chunks, 12 DrawInstanced + producer + DrawIndexed",
         &WrapGpuCase<TestIndirectDispatchAndGraphicsGpu>},
        {"indirect_quota_growth_and_reset", "gpu", nullptr, kDepGpu, true, false, false,
         "independent record conversion, diagnostic counters, scratch growth, mesh probe and generation reset",
         &WrapGpuCase<TestIndirectQuotaGrowthAndResetGpu>},
        {"indirect_wide_compute_dispatch", "gpu", nullptr, kDepGpu, true, false, false,
         "narrow indirect dispatch axis rejection, prefix preservation and thread-dimension parity",
         &WrapGpuCase<TestIndirectWideComputeDispatchGpu>},
        {"indirect_wide_expand_segments", "gpu", nullptr, kDepGpu, true, false, false,
         "native counted and uncounted wide-X segments with exact GPU global thread coverage and root reset",
         &WrapGpuCase<TestIndirectWideExpandGpu>},
        {"indirect_mesh_layouts", "gpu", nullptr, kDepGpu, true, false, false,
         "console Xbox MeshX layouts, single/batch parity, probe enforcement and projected window rejection",
         &WrapGpuCase<TestIndirectMeshLayoutsGpu>},
        {"indirect_counted_aggregate_parity", "gpu", nullptr, kDepGpu, true, false, false,
         "321-record counted draw across standalone 64-lane and live-batch 256-lane rounds",
         &WrapGpuCase<TestIndirectCountedAggregateParityGpu>},
        {"indirect_heterogeneous_batch_and_reclaim", "gpu", nullptr, kDepGpu, true, false, false,
         "multi-record heterogeneous live batching, append checks and 64 KiB job-table tail reclamation",
         &WrapGpuCase<TestIndirectHeterogeneousBatchAndReclaimGpu>},
        {"indirect_hazard_split_and_immutable", "gpu", nullptr, kDepGpu, true, false, false,
         "mutable DEFAULT hazard split across GPU copy, UAV access classification and UPLOAD-only batch isolation",
         &WrapGpuCase<TestIndirectHazardSplitAndImmutableGpu>},
        {"indirect_counted_tail_boundaries", "gpu", nullptr, kDepGpu, true, false, false,
         "counted tail boundaries (<maxRecords, partial base, exhausted base, >maxRecords) in one live batch",
         &WrapGpuCase<TestIndirectCountedTailBoundariesGpu>},
        {"indirect_preserve_prefix_parity", "gpu", nullptr, kDepGpu, true, false, false,
         "kFlagPreservePrefix CONSTANT+DISPATCH/DispatchX single vs live-batch parity",
         &WrapGpuCase<TestIndirectPreservePrefixParityGpu>},
        {"indirect_write_log_and_walking_window", "gpu", nullptr, kDepGpu, true, false, false,
         "byte-range WriteLog, duplicate-job dedup and walking Window(<=64) invariants",
         &WrapGpuCase<TestIndirectWriteLogAndWalkingWindowGpu>},
        {"direct_bindless_shadow_gpu", "gpu", nullptr, kDepGpu, true, false, false,
         "batched unaligned +16B/+80B read-only buffer shadow copies with UAV barrier and GPU readback",
         &WrapGpuCase<TestDirectBindlessShadowGpuCopy>},
        {"indirect_geometry_boundaries", "cpu", nullptr, kDepCpu, true, false, false,
         "wide segment arithmetic overflow safety and indirect segment slot parity",
         &WrapCpuCase<TestIndirectGeometryBoundariesCpu>},
        {"indirect_gap_boundaries", "gpu", nullptr, kDepGpu, true, false, false,
         "count decoupling, wide DispatchX/DispatchL2 conversion, explicit rejections, batch record budget",
         &WrapGpuCase<TestIndirectGapGpu>},
    };

    return RunSuite(cfg, cases, argc, argv);
}
