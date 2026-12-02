#include "../common/reserve_for_append.h"
#include "../common/recording_pointer_set.h"
#include "scarlett_translated_shader_cache.h"
#include "scarlett_fallback_sampler_heap.h"
#include "core/binding/uav_shadow_copy.h"
#include "translated/compute_dispatch_geometry.h"
#include "translated/compute_resource_access.h"
#include "translated/graphics_warm_record.h"
#include "translated/graphics_resource_access.h"

#include <cstdio>

namespace {
using namespace pc_compat::translated_shader_cache;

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
    if (!HasUnknownGraphicsUavWrites(plan, false)) return false;

    plan.vs.psv0.parsed = true;
    plan.hasPs = true;
    plan.ps.psv0.parsed = true;
    plan.ps.psv0.srvCount = 1u;
    plan.ps.userData.emplace_back().rootKind = kRootKindTable;
    plan.featureMask = kFeatSlotStrides | kFeatSlotTableStrides | kFeatRootIndexedViews;
    plan.ps.featureMask = plan.featureMask;
    if (MayWriteGraphicsUav(plan) || HasUnknownGraphicsUavWrites(plan, true)) return false;

    plan.ps.psv0.uavCount = 1u;
    if (!HasUnknownGraphicsUavWrites(plan, false)) return false;
    plan.ps.featureMask = 0u;
    plan.featureMask = 0u;
    if (!MayWriteGraphicsUav(plan) || HasUnknownGraphicsUavWrites(plan, false) ||
        !HasUnknownGraphicsUavWrites(plan, true)) return false;
    plan.ps.psv0.uavCount = 0u;

    for (const auto feature : {kFeatDirectHeap, kFeatSlotMemory}) {
        plan.featureMask = feature;
        if (!HasUnknownGraphicsUavWrites(plan, false)) return false;
    }
    plan.featureMask = 0u;
    plan.rootDescriptors.emplace_back().paramType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    if (!MayWriteGraphicsUav(plan)) return false;
    plan.rootDescriptors.clear();

    plan.hasMs = true;
    plan.vs.psv0 = {};
    plan.ms.psv0.parsed = true;
    if (MayWriteGraphicsUav(plan)) return false;
    plan.ms.psv0.uavCount = 1u;
    if (!MayWriteGraphicsUav(plan) || HasUnknownGraphicsUavWrites(plan, false)) return false;
    plan.featureMask = kFeatDirectHeap;
    plan.ms.psv0.dxilOpsParsed = true;
    plan.ms.psv0.hasDirectHeapOp = true;
    plan.ps.psv0.dxilOpsParsed = true;
    plan.ps.psv0.hasDirectHeapOp = true;
    if (MayWriteGraphicsUav(plan) || HasUnknownGraphicsUavWrites(plan, true)) return false;
    plan.ps.psv0.hasTextureUavWriteOp = true;
    if (!HasOpaqueGraphicsTextureUavAccess(plan) || !MayWriteGraphicsTextureUav(plan) ||
        !HasUnknownGraphicsTextureUavWrites(plan, true) ||
        HasOpaqueGraphicsBufferUavAccess(plan) || MayWriteGraphicsBufferUav(plan) ||
        HasUnknownGraphicsBufferUavWrites(plan, true)) return false;
    plan.ms.psv0.hasBufferUavWriteOp = true;
    if (!HasUnknownGraphicsBufferUavWrites(plan, false)) return false;
    plan.ps.psv0.hasTextureUavWriteOp = false;
    if (HasUnknownGraphicsTextureUavWrites(plan, true)) return false;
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
    std::puts("PASS Graphics demand distinguishes pending, retryable and terminal failure; promotion and stale attempts");
    return true;
}

bool TestTranslatedDispatchGeometry()
{
    using pc_compat::scarlett_compute::ValidateTranslatedDispatchGroups;
    // Legal large producer grids must not be limited by an arbitrary work budget.
    constexpr UINT axis = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    return ValidateTranslatedDispatchGroups(8192, 4096, 1) == nullptr &&
        ValidateTranslatedDispatchGroups(axis, 1, 1) == nullptr &&
        ValidateTranslatedDispatchGroups(axis + 1, 1, 1) != nullptr &&
        ValidateTranslatedDispatchGroups(1, axis + 1, 1) != nullptr &&
        ValidateTranslatedDispatchGroups(1, 1, axis + 1) != nullptr;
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
}

int main()
{
    if (!TestDescriptorTokenAndTableBounds() || !TestIncrementalDescriptorTracking() ||
        !TestShadowTrimOrder() ||
        !TestBindingCacheVersions() || !TestBufferShadowCopyPlan()) {
        std::puts("FAIL descriptor token, table bounds, shadow LRU, or binding version regression");
        return 1;
    }
    std::puts("PASS descriptor token, table bounds, shadow LRU, and binding version regressions");
    if (!TestGraphicsIndirectResourceAccess() || !TestDeferredUmaTextureAliasCoverage() ||
        !TestGraphicsWarmRecord() || !TestGraphicsPendingPromotion() ||
        !TestTranslatedDispatchGeometry() || !TestGrowth() || !TestPacking() ||
        !TestFallbackSamplerReuse() || !TestRetentionIndex()) {
        std::puts("recording CPU regression FAILED");
        return 1;
    }
    std::puts("recording CPU regression PASSED");
    return 0;
}
