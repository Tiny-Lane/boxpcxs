#include "../common/reserve_for_append.h"
#include "../common/recording_pointer_set.h"
#include "scarlett_translated_shader_cache.h"
#include "scarlett_compute_binding.h"
#include "scarlett_fallback_sampler_heap.h"
#include "scarlett_frame_timing.h"
#include "d3d12_xs_abi.h"
#include "core/binding/uav_shadow_copy.h"
#include "core/binding/pre_resolved_binding.h"
#include "memory/sparse_copy_publication.h"
#include "translated/compute_dispatch_geometry.h"
#include "translated/compute_resource_access.h"
#include "translated/graphics_warm_record.h"
#include "translated/graphics_resource_access.h"
#include "translated/translated_depth_plane_blit.h"

#include <barrier>
#include <cstdio>
#include <thread>

namespace {
using namespace pc_compat::translated_shader_cache;

bool TestSparseCopyPublication()
{
    using pc_compat::memory::sparse_copy_detail::SparseCopyPublication;
    SparseCopyPublication publication;
    std::atomic<UINT64> lastNativeSignal{0ull};
    UINT64 idleFence = 1ull;
    if (!publication.TryReadIdleFence(idleFence) || idleFence != 0ull) return false;

    publication.MarkOutstandingLocked();
    const HRESULT initial = publication.SubmitLocked(lastNativeSignal, [&]() noexcept {
        lastNativeSignal.store(17ull, std::memory_order_relaxed);
        return S_OK;
    });
    if (initial != S_OK || !publication.TryReadIdleFence(idleFence) || idleFence != 17ull) return false;

    // Pause the producer at queue, detached, partial native signal, and full
    // publication boundaries. These are CPU-only observations of the same
    // publication wrapper used by SparseCopyQueue; no D3D queue is created.
    std::barrier phase{2};
    auto checkpoint = [&]() noexcept {
        phase.arrive_and_wait();
        phase.arrive_and_wait();
    };
    HRESULT sent = E_FAIL;
    HRESULT failed = S_OK;
    HRESULT retry = S_OK;
    bool retryRan = false;
    std::thread producer([&]() {
        publication.MarkOutstandingLocked();
        checkpoint();
        sent = publication.SubmitLocked(lastNativeSignal, [&]() noexcept {
            checkpoint();
            lastNativeSignal.store(18ull, std::memory_order_relaxed);
            checkpoint();
            lastNativeSignal.store(19ull, std::memory_order_relaxed);
            return S_OK;
        });
        checkpoint();
        publication.MarkOutstandingLocked();
        failed = publication.SubmitLocked(lastNativeSignal, [&]() noexcept {
            lastNativeSignal.store(20ull, std::memory_order_relaxed);
            return E_OUTOFMEMORY; // Earlier native signal did not finish this batch.
        });
        checkpoint();
        retry = publication.SubmitLocked(lastNativeSignal, [&]() noexcept {
            retryRan = true;
            return S_OK;
        });
    });

    bool correct = true;
    for (const UINT64 expected : {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64{19}, UINT64_MAX}) {
        phase.arrive_and_wait();
        UINT64 fence = 0ull;
        const bool ready = publication.TryReadIdleFence(fence);
        correct = correct && (expected == UINT64_MAX ? !ready : ready && fence == expected);
        phase.arrive_and_wait();
    }
    producer.join();
    return correct && sent == S_OK && failed == E_OUTOFMEMORY &&
        retry == E_OUTOFMEMORY && !retryRan && publication.FailureLocked() == E_OUTOFMEMORY;
}

int RunSparseCopyPublicationTest()
{
    const bool passed = TestSparseCopyPublication();
    std::puts(passed ? "PASS Q6 sparse copy fence publication" : "FAIL Q6 sparse copy fence publication");
    return passed ? 0 : 1;
}

bool TestSyncParamValidation()
{
    const ScarlettResourceBarrierSyncParams top{0x4000u, 0u, 0u, kScarlettFlushRangeAll};
    const ScarlettResourceBarrierSyncParams bottom{0x700000u, 0u, 0x10000u, 0x20000u};
    const ScarlettResourceBarrierSyncParams reserved{0x10000u, 0u, 0u, 0u};
    const ScarlettResourceBarrierSyncParams reservedControl{0u, 1u, 0u, 0u};
    const ScarlettResourceBarrierSyncParams overflow{0x4000u, 0u, UINT64_MAX - 7u, 16u};
    return ValidateScarlettSyncParams(nullptr, true) == S_OK &&
        ValidateScarlettSyncParams(&top, true) == S_OK &&
        ValidateScarlettSyncParams(&bottom, false) == S_OK &&
        ValidateScarlettSyncParams(&bottom, true) == E_INVALIDARG &&
        ValidateScarlettSyncParams(&reserved, false) == E_INVALIDARG &&
        ValidateScarlettSyncParams(&reservedControl, true) == E_INVALIDARG &&
        ValidateScarlettSyncParams(&overflow, true) == E_INVALIDARG;
}

bool TestFrameStatistics()
{
    using namespace pc_compat;
    ScarlettFrameTiming timing(ScarlettFrameTimingMode::Diagnostic);
    constexpr UINT types = ScarlettFrameTiming::StatisticsPresent | ScarlettFrameTiming::StatisticsDisplay;
    UINT64 token = 0;
    if (FAILED(timing.WaitFrameEventX(0, 0, nullptr, 0, &token)) || !token) return false;

    ScarlettFrameStatistics stats[2]{};
    stats[1].type = 0xDEADBEEFu;
    UINT count = 1;
    if (FAILED(timing.GetFrameStatisticsX(token, types, &count, stats)) || count != 0) return false;

    // Inject deterministic observations, not timestamps generated by the query.
    timing.RecordPresent(token + 1, 0, 1, 100, 200);
    timing.RecordPresent(token, 0, 2, 100, 200);
    timing.RecordPresent(token, 1, 2, 120, 220);
    count = 1;
    if (FAILED(timing.GetFrameStatisticsX(token, types, &count, stats)) || count != 1 ||
        stats[0].type != ScarlettFrameTiming::StatisticsPresent || stats[1].type != 0xDEADBEEFu ||
        stats[0].present.planeIndex != 0 || stats[0].present.planeCount != 2 ||
        stats[0].present.presentCallTime != 100 || stats[0].present.presentReturnTime != 200 ||
        stats[0].present.presentQueueTime != 0) return false;

    count = 2;
    if (FAILED(timing.GetFrameStatisticsX(token, types, &count, stats)) || count != 2 ||
        stats[1].type != ScarlettFrameTiming::StatisticsPresent ||
        stats[1].present.planeIndex != 1 || stats[1].present.presentCallTime != 120) return false;
    count = 2;
    if (FAILED(timing.GetFrameStatisticsX(token, ScarlettFrameTiming::StatisticsDisplay, &count, stats)) ||
        count != 0) return false;

    // A reused history slot must never expose the previous token's statistics.
    for (UINT i = 0; i < 64; ++i) {
        UINT64 next = 0;
        if (FAILED(timing.WaitFrameEventX(0, 0, nullptr, 0, &next))) return false;
    }
    count = 2;
    if (FAILED(timing.GetFrameStatisticsX(token, types, &count, stats)) || count != 0) return false;
    count = 1;
    return timing.GetFrameStatisticsX(token, types, &count, nullptr) == E_INVALIDARG && count == 0;
}

bool TestDescriptorTokenAndTableBounds()
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using namespace pc_compat::descriptor_bridge_detail;
    const auto cbv = Bridge::BuildCbvMirrorToken({0x100000ull, 256u}, 0x200000ull, 228u);
    auto torn = cbv;
    torn.cbv.titleSize += 4u;
    Bridge::CpuMirrorToken pending{};
    pending.magic = Bridge::kCpuMirrorTokenMagic;
    pending.kindAndGen = (1u << 4u) | Bridge::kCpuMirrorKindLazySrv;
    pending.view.recordId = Bridge::kPendingRawRecordFlag | 9u;
    if (!Bridge::IsValidCbvMirrorToken(cbv) || Bridge::IsValidCbvMirrorToken(torn) ||
        Bridge::IsPendingRawToken(cbv) || !Bridge::IsPendingRawToken(pending) ||
        !Bridge::IsTokenSigMatched(cbv, 19ull, 19ull | (1ull << 40u)) ||
        Bridge::IsTokenSigMatched(pending, 19ull, 19ull | (1ull << 40u))) {
        return false;
    }
    const UINT tail = AvailableTableSpan(510u, 8u, 512u);
    const UINT direct = AvailableTableSpan(250u, 12u, 256u);
    return tail == 2u && direct == 6u &&
        TableResultCovers(8u, tail, 2u) && !TableResultCovers(8u, tail, 3u) &&
        !TableResultCovers(12u, direct, 12u) && AvailableTableSpan(512u, 1u, 512u) == 0u;
}

bool TestIncrementalDescriptorTracking()
{
    using namespace pc_compat::descriptor_bridge_detail;

    // Drain one write from a leaf while another write in that leaf is pending.
    std::atomic<uint64_t> summary{0ull};
    std::atomic<uint64_t> leaf{0ull};
    constexpr UINT word = 19u;
    constexpr uint64_t first = 1ull << 3u;
    constexpr uint64_t second = 1ull << 42u;
    leaf.store(first | second);
    PublishDirtyWord(&summary, 1u, word);
    leaf.fetch_and(~first);
    PruneDirtyWord(&summary, 1u, word, leaf);
    if (summary.load() != (1ull << word) || leaf.load() != second) {
        return false;
    }
    leaf.fetch_and(~second);
    PruneDirtyWord(&summary, 1u, word, leaf);
    if (summary.load() != 0ull) {
        return false;
    }
    leaf.store(first);
    PublishDirtyWord(&summary, 1u, word);
    if (summary.load() != (1ull << word)) {
        return false;
    }

    // A partial prefix supplies only the slots already read. The suffix
    // must still be scanned, and a raw-twin copy stops at its heap boundary.
    const UINT prefix = AvailableTableSpan(0u, 256u, 64u);
    if (prefix != 64u || 256u - prefix != 192u ||
        AvailableTableSpan(256u, 8u, 64u) != 0u ||
        AvailableTableSpan(508u, 16u, 512u) != 4u) {
        return false;
    }

    constexpr SIZE_T slot = 0x11000u;
    constexpr SIZE_T adjacentSlot = slot + 32u;
    const uint32_t cachedVersion = LoadSrvSlotInvGen(slot);
    const uint32_t adjacentVersion = LoadSrvSlotInvGen(adjacentSlot);
    NoteSrvSlotInvalidated(slot);
    return LoadSrvSlotInvGen(slot) != cachedVersion &&
        LoadSrvSlotInvGen(adjacentSlot) == adjacentVersion;
}

bool TestShadowTrimOrder()
{
    using pc_compat::descriptor_bridge_detail::FindOldestIdleShadow;
    struct Entry {
        UINT64 lastUse;
        unsigned owners;
    };
    std::map<unsigned, Entry> cache{{0u, {1ull, 2u}}, {1u, {2ull, 1u}}, {2u, {3ull, 1u}}};
    const auto isIdle = [](const Entry& entry) noexcept { return entry.owners == 1u; };
    cache.at(1u).lastUse = 4ull; // A cache hit makes the second entry most recent.
    auto victim = FindOldestIdleShadow(cache, isIdle);
    if (victim == cache.end() || victim->first != 2u) {
        return false;
    }
    cache.erase(victim);
    --cache.at(0u).owners; // The recording/submission owner releases after completion.
    victim = FindOldestIdleShadow(cache, isIdle);
    return victim != cache.end() && victim->first == 0u;
}

bool TestBindingCacheVersions()
{
    using pc_compat::binding_common::BindingCacheVersion;
    using namespace pc_compat::descriptor_bridge_detail;
    constexpr SIZE_T slot = 0x11000u;
    const auto slotVersion = LoadSrvSlotInvGen(slot);
    const BindingCacheVersion first{HeapGeneration(), 2ull, 3ull, 4ull, 5ull};
    NoteSrvSlotInvalidated(slot);
    NoteHeapChanged();
    auto current = first;
    current.heap = HeapGeneration();
    if (current == first || LoadSrvSlotInvGen(slot) != slotVersion + 1u) {
        return false;
    }
    for (const auto member : {&BindingCacheVersion::mirror, &BindingCacheVersion::registry,
                              &BindingCacheVersion::copies, &BindingCacheVersion::recording}) {
        current = first;
        ++(current.*member);
        if (current == first) {
            return false;
        }
    }
    current = first;
    return current == first;
}

bool TestBufferShadowCopyPlan()
{
    using pc_compat::binding_common::PlanBufferShadowCopy;
    const auto read = PlanBufferShadowCopy(4096ull, 512ull, 3840ull, 768ull, D3D12_HEAP_TYPE_UPLOAD, true);
    const auto write = PlanBufferShadowCopy(4096ull, 512ull, 3840ull, 128ull, D3D12_HEAP_TYPE_DEFAULT, false);
    return read.bytes == 256ull && read.uploadSource && write.bytes == 128ull && !write.uploadSource &&
        PlanBufferShadowCopy(4096ull, 512ull, 3840ull, 128ull, D3D12_HEAP_TYPE_UPLOAD, false).bytes == 0ull &&
        PlanBufferShadowCopy(4096ull, 512ull, 4096ull, 128ull, D3D12_HEAP_TYPE_DEFAULT, false).bytes == 0ull;
}

bool TestGraphicsIndirectResourceAccess()
{
    using namespace pc_compat::translated_gfx;
    TranslatedGraphicsPlan plan{};
    auto access = ClassifyGraphicsUavAccess(plan);
    if (!access.opaque.Any()) return false;

    plan.vs.psv0.parsed = true;
    plan.hasPs = true;
    plan.ps.psv0.parsed = true;
    plan.ps.psv0.srvCount = 1u;
    plan.ps.userData.emplace_back().rootKind = kRootKindTable;
    plan.featureMask = kFeatSlotStrides | kFeatSlotTableStrides | kFeatRootIndexedViews;
    plan.ps.featureMask = plan.featureMask;
    access = ClassifyGraphicsUavAccess(plan);
    if (access.writes.Any() || access.opaque.Any()) return false;

    plan.ps.psv0.uavCount = 1u;
    access = ClassifyGraphicsUavAccess(plan);
    if (!access.opaque.Any()) return false;
    plan.ps.featureMask = 0u;
    plan.featureMask = 0u;
    access = ClassifyGraphicsUavAccess(plan);
    if (!access.writes.Any() || access.opaque.Any() ||
        !(access.opaque.Any() || access.writes.Any())) return false;
    plan.ps.psv0.uavCount = 0u;

    for (const auto feature : {kFeatDirectHeap, kFeatSlotMemory}) {
        plan.featureMask = feature;
        access = ClassifyGraphicsUavAccess(plan);
        if (!access.opaque.Any()) return false;
    }
    plan.featureMask = 0u;
    plan.rootDescriptors.emplace_back().paramType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    access = ClassifyGraphicsUavAccess(plan);
    if (!access.writes.Any()) return false;
    plan.rootDescriptors.clear();

    plan.hasMs = true;
    plan.vs.psv0 = {};
    plan.ms.psv0.parsed = true;
    access = ClassifyGraphicsUavAccess(plan);
    if (access.writes.Any()) return false;
    plan.ms.psv0.uavCount = 1u;
    access = ClassifyGraphicsUavAccess(plan);
    if (!access.writes.Any() || access.opaque.Any()) return false;
    plan.featureMask = kFeatDirectHeap;
    plan.ms.psv0.dxilOpsParsed = true;
    plan.ms.psv0.hasDirectHeapOp = true;
    plan.ps.psv0.dxilOpsParsed = true;
    plan.ps.psv0.hasDirectHeapOp = true;
    access = ClassifyGraphicsUavAccess(plan);
    if (access.writes.Any() || access.opaque.Any()) return false;
    plan.ps.psv0.hasTextureUavWriteOp = true;
    access = ClassifyGraphicsUavAccess(plan);
    if (!access.opaque.texture || !access.writes.texture ||
        !(access.opaque.texture || access.writes.texture) ||
        access.opaque.buffer || MayWriteGraphicsBufferUav(plan) ||
        access.opaque.buffer || access.writes.buffer) return false;
    plan.ms.psv0.hasBufferUavWriteOp = true;
    access = ClassifyGraphicsUavAccess(plan);
    if (!access.opaque.buffer) return false;
    plan.ps.psv0.hasTextureUavWriteOp = false;
    access = ClassifyGraphicsUavAccess(plan);
    if (access.opaque.texture || access.writes.texture) return false;
    std::puts("PASS graphics PSV0 and DXIL indirect input hazard classification");
    return true;
}

bool TestDeferredUmaTextureAliasCoverage()
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using pc_compat::scarlett_compute::ClassifyComputeResourceAccess;
    using pc_compat::scarlett_compute::ClassifyTableAliasToken;
    Bridge::CpuMirrorToken token{};
    token.magic = Bridge::kCpuMirrorTokenMagic;
    token.kindAndGen = (1u << 4u) | Bridge::kCpuMirrorKindDeferredUmaTex;
    token.view.recordId = 1u;
    const auto coverage = ClassifyTableAliasToken(token);
    TranslatedComputePlan plan{};
    plan.cs.psv0.parsed = true;
    plan.cs.psv0.uavCount = 1u; // A different, resolved slot supplies the shader UAV.
    const auto compute = ClassifyComputeResourceAccess(plan, plan.cs.psv0);
    if (!coverage.complete || coverage.cacheable ||
        compute.HasUnknownWrites(!coverage.complete, false) ||
        !compute.HasUnknownWrites(!coverage.complete, true)) return false;
    std::puts("PASS deferred UMA texture keeps writer coverage and requires a fresh alias scan");
    return true;
}

bool TestGraphicsWarmRecord()
{
    namespace warm = pc_compat::translated_gfx::warm;
    warm::Record src{};
    src.primary[0] = 1;
    src.pixel[31] = 2;
    src.hostIdentity[0] = 3;
    src.hasPixel = true;
    src.depth1 = true;
    src.rect = true;
    src.gsIdentity = 12345;
    src.desc.SampleDesc = {4, 0};
    src.desc.NumRenderTargets = 2;
    src.desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    src.desc.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    src.desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    src.desc.SampleMask = UINT_MAX;
    src.desc.BlendState.RenderTarget[1].BlendEnable = TRUE;
    src.desc.RasterizerState.DepthBias = -2;
    src.ds1.DepthBoundsTestEnable = TRUE;
    // Pointers must never be serialized, even if present in live state.
    src.desc.pRootSignature = reinterpret_cast<ID3D12RootSignature*>(uintptr_t{0x12345678});
    src.desc.VS = {reinterpret_cast<void*>(uintptr_t{0x98765432}), 123};
    src.names = {"POSITION", "TEXCOORD"};
    src.elements = {{nullptr, 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                     D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {nullptr, 1, DXGI_FORMAT_R32G32_FLOAT, 1, 12,
                     D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 2}};
    src.Fixup();
    std::vector<uint8_t> encoded, again;
    warm::Record decoded{};
    if (!warm::Encode(src, encoded) || !warm::Decode(encoded, decoded) ||
        !warm::Encode(decoded, again) || again != encoded ||
        decoded.desc.pRootSignature || decoded.desc.VS.pShaderBytecode ||
        decoded.desc.VS.BytecodeLength || decoded.desc.InputLayout.NumElements != 2 ||
        std::strcmp(decoded.desc.InputLayout.pInputElementDescs[1].SemanticName, "TEXCOORD") ||
        decoded.elements[1].InstanceDataStepRate != 2 ||
        decoded.gsIdentity != src.gsIdentity || !decoded.ds1.DepthBoundsTestEnable)
        return false;
    const auto original = encoded;
    src.desc.pRootSignature = nullptr;
    src.desc.VS = {};
    if (!warm::Encode(src, encoded) || encoded != original) return false;
    src.desc.RTVFormats[1] = DXGI_FORMAT_R16G16_FLOAT;
    if (!warm::Encode(src, encoded) || encoded == original) return false;
    for (size_t i = 0; i < original.size(); ++i)
        if (warm::Decode(std::span(original).first(i), decoded)) return false;
    encoded = original;
    encoded.push_back(0);
    if (warm::Decode(encoded, decoded)) return false;
    encoded = original;
    encoded[0] = 0xff;
    if (warm::Decode(encoded, decoded)) return false;
    src.mesh = true;
    if (warm::Encode(src, encoded)) return false;
    std::puts("PASS exact Graphics warm state roundtrip, pointer exclusion and malformed records");
    return true;
}

bool TestGraphicsPendingPromotion()
{
    using Slot = pc_compat::scarlett_pipeline::GraphicsPipelineRegistry::TranslatedOverlaySlot;
    Slot slot;
    if (slot.DemandStatus() != E_FAIL) return false;
    unsigned promotions = 0;
    uint64_t attempt = 0;
    bool earlyUrgency = false;
    if (!slot.SetLazyCompile([&](uint64_t id) -> HRESULT {
        attempt = id;
        earlyUrgency = slot.BindPendingPromotion(id, [&] { ++promotions; });
        return S_FALSE;
    })) return false;
    // Demand can arrive before preparation publishes the compiler key.
    slot.PromotePendingCompile();
    if (!slot.TriggerLazyCompile() || !earlyUrgency || !attempt ||
        slot.DemandStatus() != E_PENDING || slot.WaitForPendingOverlay(0u)) return false;
    slot.PromotePendingCompile();
    if (promotions != 1) return false;
    slot.FinishLazyCompileFailure(attempt, E_FAIL);
    slot.PromotePendingCompile();
    if (promotions != 1 || slot.DemandStatus() != E_PENDING) return false;
    const auto oldAttempt = attempt;
    if (!slot.TriggerLazyCompile() || attempt == oldAttempt ||
        slot.BindPendingPromotion(oldAttempt, [&] { promotions += 100; })) return false;
    slot.PromotePendingCompile();
    if (promotions != 2) return false;
    slot.FinishLazyCompileFailure(attempt, E_FAIL, true);
    slot.PromotePendingCompile();
    if (slot.HasPendingCompilation() || promotions != 2 || slot.DemandStatus() != E_FAIL) return false;
    // Actual foreground demand may outlast speculative frame budget. A
    // delayed publication must be observed, while a stalled compile reports
    // a bounded error rather than masquerading as a successful draw.
    Slot delayed;
    std::jthread publisher;
    if (!delayed.SetLazyCompile([&](uint64_t id) -> HRESULT {
        publisher = std::jthread([&delayed, id] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            delayed.PublishLazyOverlay(id, {});
        });
        return S_FALSE;
    })) return false;
    if (delayed.ResolveDemandedOverlay(500u, 5u) != S_OK || !delayed.LoadRaw()) return false;
    Slot stalled;
    if (!stalled.SetLazyCompile([](uint64_t) { return S_FALSE; }) ||
        stalled.ResolveDemandedOverlay(10u, 2u) != HRESULT_FROM_WIN32(ERROR_TIMEOUT) ||
        stalled.DemandStatus() != E_PENDING) return false;
    if (BvhEmptyUserData(true) || !BvhEmptyUserData(false)) return false;
    std::puts("PASS Graphics demand waits for delayed publication, reports a bounded timeout, and rejects stale attempts");
    std::puts("PASS BVH user data disables traversal only by explicit policy, not CPU completion");
    return true;
}

bool TestTranslatedDispatchGeometry()
{
    using pc_compat::scarlett_compute::ValidateTranslatedDispatchGroups;
    using pc_compat::scarlett_compute::WideDispatchSegmentBaseX;
    using pc_compat::scarlett_compute::WideDispatchSegmentationApplies;
    using pc_compat::scarlett_compute::WideDispatchSegmentCountX;
    using pc_compat::scarlett_compute::WideDispatchSegmentSizeX;
    // Legal large producer grids must not be limited by an arbitrary work budget.
    constexpr UINT axis = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    // Wide-X decomposition (P04): host-legal segments tile the full extent.
    const auto tilesExact = [](UINT groupsX) noexcept {
        UINT64 total = 0ull;
        for (UINT i = 0u; i < WideDispatchSegmentCountX(groupsX); ++i) {
            const UINT size = WideDispatchSegmentSizeX(groupsX, i);
            if (size == 0u || size > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
                WideDispatchSegmentBaseX(i) + size > groupsX) {
                return false;
            }
            total += size;
        }
        return total == groupsX;
    };
    return ValidateTranslatedDispatchGroups(8192, 4096, 1) == nullptr &&
        ValidateTranslatedDispatchGroups(axis, 1, 1) == nullptr &&
        ValidateTranslatedDispatchGroups(axis + 1, 1, 1) != nullptr &&
        ValidateTranslatedDispatchGroups(1, axis + 1, 1) != nullptr &&
        ValidateTranslatedDispatchGroups(1, 1, axis + 1) != nullptr &&
        WideDispatchSegmentCountX(0u) == 0u &&
        WideDispatchSegmentCountX(axis) == 1u &&
        WideDispatchSegmentCountX(axis + 1u) == 2u &&
        WideDispatchSegmentSizeX(axis + 1u, 1u) == 1u &&
        WideDispatchSegmentBaseX(1u) == axis &&
        WideDispatchSegmentCountX(1048576u) == 17u &&
        WideDispatchSegmentSizeX(1048576u, 16u) == 16u &&
        WideDispatchSegmentBaseX(16u) == 1048560u &&
        tilesExact(1u) && tilesExact(axis) && tilesExact(axis + 1u) &&
        tilesExact(1048576u) && tilesExact(70000u) &&
        // Segmentation gate: capable programs only, wide X only, Y/Z host-limited.
        WideDispatchSegmentationApplies(70000u, 1u, 1u, true) &&
        WideDispatchSegmentationApplies(1048576u, 65535u, 1u, true) &&
        !WideDispatchSegmentationApplies(70000u, 1u, 1u, false) &&
        !WideDispatchSegmentationApplies(axis, 1u, 1u, true) &&
        !WideDispatchSegmentationApplies(1048577u, 1u, 1u, true) &&
        !WideDispatchSegmentationApplies(70000u, axis + 1u, 1u, true) &&
        !WideDispatchSegmentationApplies(70000u, 1u, axis + 1u, true) &&
        !WideDispatchSegmentationApplies(70000u, 0u, 1u, true);
}

bool TestRootIndexedDescriptorIndexFailClosed()
{
    using RivSpec = pc_compat::translated_shader_cache::RootIndexedViewSpec;
    const auto evaluateRiv = [](const RivSpec& specArg, uint32_t value) noexcept {
        return pc_compat::translated_shader_cache::TranslatedStagePlan::
            EvaluateRootIndexedDescriptorIndex(specArg, value);
    };
    constexpr uint32_t kOverflow = (std::numeric_limits<uint32_t>::max)();
    RivSpec spec{};
    spec.byteOffset = 64u;
    spec.shift = 5u;
    const bool okIndex = evaluateRiv(spec, 3u) == 5u;
    const bool wrapRejected = evaluateRiv(spec, 0xFFFFFFFFu) == kOverflow;
    spec.shift = 33u;
    const bool shiftRejected = evaluateRiv(spec, 1u) == kOverflow;
    spec.shift = 5u;
    spec.byteOffset = 48u;
    const bool unalignedRejected = evaluateRiv(spec, 0u) == kOverflow;
    if (!okIndex || !wrapRejected || !shiftRejected || !unalignedRejected) {
        return false;
    }
    std::puts("PASS Root-indexed descriptor evaluation rejects wrap, excess shift, and unaligned offsets");
    return true;
}

bool TestFallbackSamplerReuse()
{
    using Microsoft::WRL::ComPtr;
    const HMODULE d3d = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = d3d ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return false;
    }
    pc_compat::FallbackSamplerHeapCache graphics, compute;
    auto* heap = graphics.Acquire(device.Get());
    if (!heap || heap->GetDesc().NumDescriptors != D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE ||
        heap->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ||
        heap->GetDesc().Flags != D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) return false;
    for (unsigned i = 0; i < 4096u; ++i) {
        if (compute.Acquire(device.Get()) != heap || graphics.Acquire(device.Get()) != heap) return false;
    }
    std::puts("fallback sampler: 8193 acquisitions, one native heap across two owners");
    return true;
}

bool TestRetentionIndex()
{
    std::vector<uint32_t> objects(8192u);
    pc_compat::RecordingPointerSet<uint32_t> index;
    for (unsigned pass = 0; pass < 3u; ++pass) {
        for (auto& obj : objects) {
            if (index.Contains(&obj) || !index.Insert(&obj)) return false;
        }
        for (auto it = objects.rbegin(); it != objects.rend(); ++it) {
            if (!index.Contains(&*it) || index.Insert(&*it)) return false;
        }
        index.Clear();
    }
    std::puts("retention index: 8192 distinct objects, repeated reverse lookups and reset");
    return true;
}

bool TestGrowth()
{
    std::vector<uint32_t> exact, geometric;
    size_t exactAlloc = 0, geometricAlloc = 0, exactMoves = 0, geometricMoves = 0;
    for (uint32_t i = 0; i < 8192u; ++i) {
        const auto oldExact = exact.capacity();
        const auto oldGeometric = geometric.capacity();
        exact.reserve(exact.size() + 1u);
        pc_compat::ReserveForAppend(geometric, 1u);
        if (oldExact != exact.capacity()) {
            ++exactAlloc;
            exactMoves += exact.size();
        }
        if (oldGeometric != geometric.capacity()) {
            ++geometricAlloc;
            geometricMoves += geometric.size();
        }
        if (geometric.capacity() <= geometric.size()) return false;
        exact.push_back(i);
        geometric.push_back(i);
    }
    std::printf("append growth: reallocations %zu -> %zu; relocated elements %zu -> %zu\n",
        exactAlloc, geometricAlloc, exactMoves, geometricMoves);
    return exact == geometric && geometricAlloc < 40u && geometricMoves < 32768u;
}

bool TestTitleRootSlotBoundaries()
{
    using Constants = pc_compat::scarlett_compute::StagedRootConstants;
    Constants constants;
    TranslatedStagePlan plan;
    plan.userDataDwords = 4u;
    constexpr std::array<uint8_t, 4> slots{31u, 32u, 63u, 127u};
    for (uint32_t i = 0; i < slots.size(); ++i) {
        const UINT32 value = 0x12340000u + slots[i];
        if (FAILED(constants.Stage(slots[i], std::span(&value, 1u), 63u))) return false;
        plan.userData.push_back({i, slots[i], kRootKindConstants, 0u, 63u});
    }
    const UINT32 bad = 0xDEADBEEFu;
    if (constants.Stage(128u, std::span(&bad, 1u), 0u) != E_INVALIDARG ||
        constants.Stage(127u, std::span(&bad, 1u), 64u) != E_INVALIDARG) return false;
    const UINT32 pair[] = {bad, bad};
    if (constants.Stage(127u, pair, 63u) != E_INVALIDARG) return false;
    std::array<uint32_t, kMaxUserDataDwords> packed{};
    uint32_t count = 0;
    auto getConst = [&](uint8_t slot, uint32_t dword, uint32_t& value) noexcept {
        const UINT32* data = nullptr;
        UINT size = 0;
        if (!constants.TryGetPadded(slot, data, size) || dword >= size) return false;
        value = data[dword];
        return true;
    };
    auto noTable = [](uint8_t, uint32_t&, bool&) noexcept { return false; };
    if (!FillTranslatedUserDataDwords(plan, getConst, noTable, packed, count) || count != slots.size())
        return false;
    for (uint32_t i = 0; i < count; ++i)
        if (packed[i] != 0x12340000u + slots[i]) return false;
    constants.Reset();
    for (const UINT slot : slots) {
        const UINT32* data = nullptr;
        UINT size = 0;
        if (constants.TryGetPadded(slot, data, size)) return false;
    }
    return true;
}

bool TestSlotMemoryDependencies()
{
    using namespace pc_compat::d3d12_internal::binding_detail;
    SlotMemoryAddressSet addresses{};
    for (uint64_t i = 0; i < 128u; ++i) {
        const uint64_t va = 0x100000000ull + i * 65536u;
        addresses.Append(va);
        addresses.Append(va, true, 4096u);
        addresses.Append(va, true, 8192u);
    }
    if (addresses.overflow || addresses.count != 128u || addresses.writtenCount != 128u) return false;
    for (size_t i = 0; i < addresses.count; ++i) {
        if (addresses.addresses[i] != addresses.written[i] || addresses.writtenWindows[i] != 8192u) return false;
    }
    pc_compat::scarlett_compute::StagedRootConstants staged{};
    const UINT32 words[] = {0x12340000u, 0x00000001u};
    // Both addresses used to be truncated by the 64-DWORD scan limit.
    for (UINT slot : {1u, 63u, 64u, 127u}) {
        if (FAILED(staged.Stage(slot, std::span(words), 62u))) return false;
    }
    std::vector<uint32_t> constants;
    if (!CollectSeparatedRootConstants([&](UINT slot, const UINT32*& ptr, UINT& n) noexcept {
            return staged.TryGetPadded(slot, ptr, n);
        }, constants) || constants.size() != 4u * 65u) return false;
    for (size_t i = 0; i < 4u; ++i) {
        if (constants[i * 65u + 62u] != words[0] ||
            constants[i * 65u + 63u] != words[1] ||
            constants[i * 65u + 64u] != 0u) return false;
    }
    return true;
}

bool TestPacking()
{
    TranslatedStagePlan plan;
    plan.userDataDwords = 64u;
    for (uint32_t i = 0; i < 64u; ++i) {
        const uint8_t slot = i % 2u == 0u ? uint8_t{0} : uint8_t{255};
        plan.userData.push_back(UserDataEntry{i, slot, kRootKindTable, 0u, 0u});
    }
    std::array<uint32_t, kMaxUserDataDwords> words{};
    uint32_t count = 0, calls = 0, generation = 0;
    auto constant = [](uint8_t, uint32_t, uint32_t&) noexcept { return false; };
    auto resolve = [&](uint8_t slot, uint32_t& index, bool& sampler) noexcept {
        ++calls;
        sampler = slot == 255u;
        index = (sampler ? 7u : 0u) + generation;
        return true;
    };
    for (generation = 0; generation < 2u; ++generation) {
        if (!FillTranslatedUserDataDwords(plan, constant, resolve, words, count) ||
            count != 64u || calls != (generation + 1u) * 2u) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t expected = i % 2u == 0u ? generation * 32u : (7u + generation) * 16u;
            if (words[i] != expected) return false;
        }
    }
    std::printf("table packing: resolver calls per stage 64 -> %u; fresh resolution on next stage\n", calls / 2u);
    uint8_t failed = 0;
    const char* reason = nullptr;
    auto reject = [](uint8_t slot, uint32_t& index, bool& sampler) noexcept {
        index = 0;
        sampler = false;
        return slot != 255u;
    };
    return !FillTranslatedUserDataDwords(plan, constant, reject, words, count, &failed, &reason) &&
        failed == 255u && reason != nullptr;
}

bool TestDepthPlaneSentinelAndPendingInvariants()
{
    constexpr D3D12_RESOURCE_STATES sentinel =
        pc_compat::ScarlettDepthPlaneBlitPass::kInheritDepthPlaneState;
    constexpr D3D12_RESOURCE_STATES kValidStates[] = {
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
        D3D12_RESOURCE_STATE_INDEX_BUFFER,
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_DEPTH_WRITE,
        D3D12_RESOURCE_STATE_DEPTH_READ,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
    };
    for (const auto state : kValidStates) {
        if (state == sentinel || static_cast<UINT>(state & sentinel) != 0u) {
            return false;
        }
    }
    pc_compat::scarlett_compute::ComputePipelineRegistry::Entry pendingEntry{};
    pendingEntry.pendingTranslation = true;
    return pendingEntry.pipeline == nullptr && !pendingEntry.dropOnly &&
        !pendingEntry.unavailableTranslation;
}
}

int main(int argc, char** argv)
{
    if (argc == 2 && std::strcmp(argv[1], "--sparse-publication-only") == 0) {
        return RunSparseCopyPublicationTest();
    }
    if (!TestTitleRootSlotBoundaries() || !TestSlotMemoryDependencies()) {
        std::puts("FAIL S-18 title root staging and PC user-data packing");
        return 1;
    }
    std::puts("PASS S-18 title root staging, PC user-data packing and all 128 slot-memory dependencies");
    // CPU-only gate for parallel agents; the full suite creates a native heap.
    if (argc == 2 && std::strcmp(argv[1], "--title-root-only") == 0) return 0;
    if (RunSparseCopyPublicationTest() != 0) return 1;
    if (!TestSyncParamValidation()) {
        std::puts("FAIL GDKX sync stage, flags and range validation");
        return 1;
    }
    std::puts("PASS GDKX sync stage, flags and range validation");
    if (!TestFrameStatistics()) {
        std::puts("FAIL measured frame statistics and token lifetime");
        return 1;
    }
    std::puts("PASS measured frame statistics and token lifetime");
    if (!TestDescriptorTokenAndTableBounds() || !TestIncrementalDescriptorTracking() ||
        !TestShadowTrimOrder() ||
        !TestBindingCacheVersions() || !TestBufferShadowCopyPlan()) {
        std::puts("FAIL descriptor token, table bounds, shadow LRU, or binding version regression");
        return 1;
    }
    std::puts("PASS descriptor token, table bounds, shadow LRU, and binding version regressions");
    if (!TestGraphicsIndirectResourceAccess() || !TestDeferredUmaTextureAliasCoverage() ||
        !TestGraphicsWarmRecord() || !TestGraphicsPendingPromotion() ||
        !TestTranslatedDispatchGeometry() || !TestRootIndexedDescriptorIndexFailClosed() ||
        !TestGrowth() || !TestPacking() ||
        !TestFallbackSamplerReuse() || !TestRetentionIndex() ||
        !TestDepthPlaneSentinelAndPendingInvariants()) {
        std::puts("recording CPU regression FAILED");
        return 1;
    }
    std::puts("recording CPU regression PASSED");
    return 0;
}
