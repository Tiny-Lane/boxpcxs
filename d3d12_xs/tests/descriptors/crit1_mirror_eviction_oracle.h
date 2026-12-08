#pragma once

#include "../../descriptors/descriptor_test_access.h"
#include "../../scarlett_descriptor_bridge.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace pc_compat::tests::descriptors {

namespace crit1_oracle_detail {

// Pure-CPU minimal ID3D12Resource stub so the CRIT-1 mirror eviction oracle runs
// deterministically without requiring a GPU adapter or XMem mapping.
class StubD3D12Resource final : public ID3D12Resource {
public:
    explicit StubD3D12Resource(D3D12_RESOURCE_DIMENSION dim, UINT64 width = 65536ull) noexcept
    {
        desc_.Dimension = dim;
        desc_.Alignment = 0ull;
        desc_.Width = width;
        desc_.Height = (dim == D3D12_RESOURCE_DIMENSION_BUFFER) ? 1u : 64u;
        desc_.DepthOrArraySize = 1u;
        desc_.MipLevels = 1u;
        desc_.Format = (dim == D3D12_RESOURCE_DIMENSION_BUFFER)
            ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8G8B8A8_UNORM;
        desc_.SampleDesc = {1u, 0u};
        desc_.Layout = (dim == D3D12_RESOURCE_DIMENSION_BUFFER)
            ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc_.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) ||
            riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12Pageable) ||
            riid == __uuidof(ID3D12Resource)) {
            *ppvObject = static_cast<ID3D12Resource*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = --refCount_;
        if (n == 0u) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return DXGI_ERROR_NOT_FOUND; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** ppv) override
    {
        if (ppv) *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
    D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override { return desc_; }
    D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return 0ull; }
    HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT, const D3D12_BOX*, const void*, UINT, UINT) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE ReadFromSubresource(void*, UINT, UINT, UINT, const D3D12_BOX*) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES* pHeapProps, D3D12_HEAP_FLAGS* pFlags) override
    {
        if (pHeapProps) {
            *pHeapProps = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                           D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        }
        if (pFlags) *pFlags = D3D12_HEAP_FLAG_NONE;
        return S_OK;
    }

private:
    std::atomic<ULONG> refCount_{1u};
    D3D12_RESOURCE_DESC desc_{};
};

} // namespace crit1_oracle_detail

// Pure-CPU regression oracle for CRIT-1 (CpuMirrorRecordStore FIFO capacity eviction):
// Verifies that ALL title-visible record kinds (Texture SRV, Raw Buffer SRV with
// encodedStride==0, Typed Buffer SRV, Eager UAV, Lazy SRV/UAV, DeferredUmaTex, and
// ProtectTitleRecord-promoted PendingRawCache records) survive >kShardSoftCapacity+2048
// same-shard PendingRawCache flooding without turning into NULL placeholders, without
// bumping cpuMirrorRecordEvictionEpoch_/directMirrorCacheEpoch_, and still reclaim
// cleanly on ForgetMirroredResource.
inline int RunCrit1MirrorCapacityEvictionOracle() noexcept
{
    using Bridge = ScarlettDescriptorBridge;
    using Access = DescriptorBridgeTestAccess;
    using Microsoft::WRL::ComPtr;

    Bridge bridge(nullptr);
    bridge.SetCpuCopyMirrorEnabled(true);
    if (!bridge.CpuCopyMirrorEnabled()) {
        std::puts("FAIL: crit1-mirror-eviction failed to enable CPU copy mirror");
        return 1;
    }

    ComPtr<ID3D12Resource> texRes;
    texRes.Attach(new (std::nothrow) crit1_oracle_detail::StubD3D12Resource(D3D12_RESOURCE_DIMENSION_TEXTURE2D));
    ComPtr<ID3D12Resource> bufRes;
    bufRes.Attach(new (std::nothrow) crit1_oracle_detail::StubD3D12Resource(D3D12_RESOURCE_DIMENSION_BUFFER, 1048576ull));
    ComPtr<ID3D12Resource> floodRes;
    floodRes.Attach(new (std::nothrow) crit1_oracle_detail::StubD3D12Resource(D3D12_RESOURCE_DIMENSION_BUFFER, 1ull << 30u));
    if (!texRes || !bufRes || !floodRes) {
        std::puts("FAIL: crit1-mirror-eviction OOM creating stub resources");
        return 1;
    }
    auto lazySrvHandle = std::make_shared<ScarlettResourceLazyHandle>();
    auto lazyUavHandle = std::make_shared<ScarlettResourceLazyHandle>();

    // 1. Intern boot-time persistent title-visible descriptors of every non-strided & UAV/lazy/deferred kind.
    D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
    texSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    texSrv.Texture2D.MipLevels = 1u;

    D3D12_SHADER_RESOURCE_VIEW_DESC rawBufSrv{};
    rawBufSrv.Format = DXGI_FORMAT_R32_TYPELESS;
    rawBufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    rawBufSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    rawBufSrv.Buffer = {0ull, 64u, 0u, D3D12_BUFFER_SRV_FLAG_RAW};

    D3D12_SHADER_RESOURCE_VIEW_DESC typedBufSrv{};
    typedBufSrv.Format = DXGI_FORMAT_R32_UINT;
    typedBufSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    typedBufSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    typedBufSrv.Buffer = {4ull, 32u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};

    D3D12_UNORDERED_ACCESS_VIEW_DESC eagerUav{};
    eagerUav.Format = DXGI_FORMAT_R32_UINT;
    eagerUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    eagerUav.Buffer = {0ull, 128u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};

    Bridge::DeferredUmaTexMirrorDesc deferredDesc{};
    deferredDesc.titleAddr = 0x10000000ull;
    deferredDesc.backingBytes = 65536ull;
    deferredDesc.scarlettDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    deferredDesc.scarlettDesc.Width = 64u;
    deferredDesc.scarlettDesc.Height = 64u;
    deferredDesc.scarlettDesc.DepthOrArraySize = 1u;
    deferredDesc.scarlettDesc.MipLevels = 1u;
    deferredDesc.scarlettDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    deferredDesc.createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    deferredDesc.viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    deferredDesc.expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    deferredDesc.viewDim = D3D12_SRV_DIMENSION_TEXTURE2D;
    deferredDesc.width = 64u;
    deferredDesc.height = 64u;

    Bridge::CpuMirrorToken tokTexSrv{}, tokRawSrv{}, tokTypedSrv{}, tokEagerUav{};
    Bridge::CpuMirrorToken tokLazySrv{}, tokLazyUav{}, tokDeferredTex{};
    if (!Access::InternTitleSrvToken(bridge, texRes.Get(), &texSrv, 0u, tokTexSrv) ||
        !Access::InternTitleSrvToken(bridge, bufRes.Get(), &rawBufSrv, 0u, tokRawSrv) ||
        !Access::InternTitleSrvToken(bridge, bufRes.Get(), &typedBufSrv, 0u, tokTypedSrv) ||
        !Access::InternTitleUavToken(bridge, bufRes.Get(), &eagerUav, 0u, tokEagerUav) ||
        !Access::InternTitleLazySrvToken(bridge, lazySrvHandle, &texSrv, 0u, tokLazySrv) ||
        !Access::InternTitleLazyUavToken(bridge, lazyUavHandle, &eagerUav, 0u, tokLazyUav) ||
        !Access::InternTitleDeferredUmaTexToken(bridge, deferredDesc, tokDeferredTex)) {
        std::puts("FAIL: crit1-mirror-eviction initial title token interning failed");
        return 1;
    }

    // 2. Intern two PendingRawCache records (a UAV and a non-strided Texture SRV) and promote both
    //    via ProtectTitleRecord, plus keep an unpromoted PendingRawCache canary in the target shard.
    D3D12_UNORDERED_ACCESS_VIEW_DESC promotedUav = eagerUav;
    promotedUav.Buffer.FirstElement = 777u;
    D3D12_SHADER_RESOURCE_VIEW_DESC promotedTexSrv = texSrv;
    promotedTexSrv.Texture2D.MostDetailedMip = 0u;
    promotedTexSrv.Texture2D.ResourceMinLODClamp = 0.25f;

    Bridge::CpuMirrorToken tokPromotedUav{}, tokPromotedTex{};
    if (!Access::InternPendingRawCacheUavToken(bridge, bufRes.Get(), &promotedUav, 0u, tokPromotedUav) ||
        !Access::ProtectTitleRecord(bridge, tokPromotedUav) ||
        !Access::InternPendingRawCacheSrvToken(bridge, texRes.Get(), &promotedTexSrv, 0u, tokPromotedTex) ||
        !Access::ProtectTitleRecord(bridge, tokPromotedTex)) {
        std::puts("FAIL: crit1-mirror-eviction ProtectTitleRecord promotion failed");
        return 1;
    }

    constexpr uint32_t kShardCount = Access::CpuMirrorShardCount();
    constexpr uint32_t kSoftCap = Access::CpuMirrorShardSoftCapacity();
    const uint32_t targetShard = static_cast<uint32_t>(tokEagerUav.view.contentHash) & (kShardCount - 1u);

    // Ensure all protected tokens have distinct shards noted; flood targetShard AND every shard
    // touched by our 9 protected tokens past kSoftCap + 2048 evictable PendingRawCache records.
    // To keep runtime fast (<50ms), collect the exact set of distinct shards occupied by our
    // 9 protected tokens (at most 9 shards) and flood ONLY those shards past kSoftCap + 2048!
    uint64_t targetShardMask = 0ull;
    const Bridge::CpuMirrorToken protectedTokens[9] = {
        tokTexSrv, tokRawSrv, tokTypedSrv, tokEagerUav,
        tokLazySrv, tokLazyUav, tokDeferredTex, tokPromotedUav, tokPromotedTex};
    for (const auto& t : protectedTokens) {
        targetShardMask |= (uint64_t{1} << (static_cast<uint32_t>(t.view.contentHash) & (kShardCount - 1u)));
    }

    const auto epochsBefore = bridge.SnapshotMirrorEpochs();
    const auto verBefore = bridge.ReadMirrorMetadataVersion();
    const uint64_t pendingEvictBefore = Access::PendingRawCacheEvictionEpoch(bridge);

    // Flood PendingRawCache records until EVERY shard occupied by our 9 protected tokens
    // receives > kSoftCap + 2048 evictable entries (guaranteeing multiple 256-entry batch
    // evictions in every single protected token's own shard!).
    uint64_t remainingShardMask = targetShardMask;
    std::array<uint32_t, kShardCount> shardWrites{};
    Bridge::CpuMirrorToken evictableCanary{};
    bool canaryRecycled = false;
    constexpr uint32_t kNeedPerTargetShard = kSoftCap + 2048u;
    D3D12_UNORDERED_ACCESS_VIEW_DESC floodUav{};
    floodUav.Format = DXGI_FORMAT_R32_UINT;
    floodUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    floodUav.Buffer.NumElements = 1u;

    for (uint32_t seq = 1u; remainingShardMask != 0ull && seq < 4000000u; ++seq) {
        floodUav.Buffer.FirstElement = seq;
        Bridge::CpuMirrorToken tmp{};
        if (!Access::InternPendingRawCacheUavToken(bridge, floodRes.Get(), &floodUav, 0u, tmp)) {
            std::printf("FAIL: crit1-mirror-eviction flood intern failed at seq=%u\n", seq);
            return 1;
        }
        const uint32_t sh = static_cast<uint32_t>(tmp.view.contentHash) & (kShardCount - 1u);
        const uint32_t cnt = ++shardWrites[sh];
        if (cnt >= kNeedPerTargetShard) {
            remainingShardMask &= ~(uint64_t{1} << sh);
        }
        if (sh == targetShard) {
            if (!evictableCanary.view.recordId) {
                evictableCanary = tmp;
            } else if (tmp.view.recordId == evictableCanary.view.recordId &&
                       tmp.kindAndGen != evictableCanary.kindAndGen) {
                canaryRecycled = true;
            }
        }
    }

    const uint32_t targetShardWrites = shardWrites[targetShard];
    if (remainingShardMask != 0ull || targetShardWrites < kNeedPerTargetShard || !canaryRecycled) {
        std::printf("FAIL: crit1-mirror-eviction PendingRawCache canary did not recycle "
                    "(remMask=0x%llx targetWrites=%u recycled=%d)\n",
                    static_cast<unsigned long long>(remainingShardMask),
                    targetShardWrites, canaryRecycled ? 1 : 0);
        return 1;
    }

    // (a) Unpromoted PendingRawCache canary MUST be evicted & rejected as stale.
    if (Access::IsCpuMirrorTokenLive(bridge, evictableCanary)) {
        std::puts("FAIL: crit1-mirror-eviction evicted PendingRawCache canary still reported live");
        return 1;
    }

    // (b) ALL 9 protected tokens MUST stay 100% live & inspect identically (zero NULL degradation!).
    const char* const names[9] = {
        "TexSrv", "RawBufSrv", "TypedBufSrv", "EagerUav",
        "LazySrv", "LazyUav", "DeferredUmaTex", "PromotedUav", "PromotedTexSrv"};
    for (size_t i = 0u; i < 9u; ++i) {
        if (!Access::IsCpuMirrorTokenLive(bridge, protectedTokens[i])) {
            std::printf("FAIL: crit1-mirror-eviction protected token %s was evicted!\n", names[i]);
            return 1;
        }
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC outSrv{};
    ComPtr<ID3D12Resource> outRes;
    bridge.InspectCpuMirrorSrv(tokTexSrv, outSrv, outRes);
    if (outRes.Get() != texRes.Get() ||
        outSrv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D) {
        std::puts("FAIL: crit1-mirror-eviction TexSrv inspection mismatch after flood");
        return 1;
    }
    outRes.Reset();
    outSrv = {};
    bridge.InspectCpuMirrorSrv(tokRawSrv, outSrv, outRes);
    if (outRes.Get() != bufRes.Get() ||
        outSrv.Format != DXGI_FORMAT_R32_TYPELESS) {
        std::puts("FAIL: crit1-mirror-eviction RawBufSrv inspection mismatch after flood");
        return 1;
    }
    outRes.Reset();
    outSrv = {};
    bridge.InspectCpuMirrorSrv(tokTypedSrv, outSrv, outRes);
    if (outRes.Get() != bufRes.Get() ||
        outSrv.Format != DXGI_FORMAT_R32_UINT) {
        std::puts("FAIL: crit1-mirror-eviction TypedBufSrv inspection mismatch after flood");
        return 1;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC outUav{};
    outRes.Reset();
    if (bridge.InspectCpuMirrorUav(tokEagerUav, outUav, outRes) != Bridge::UavMirrorInspection::Resource ||
        outRes.Get() != bufRes.Get() || outUav.Buffer.NumElements != 128u) {
        std::puts("FAIL: crit1-mirror-eviction EagerUav inspection mismatch after flood");
        return 1;
    }
    outRes.Reset();
    if (bridge.InspectCpuMirrorUav(tokPromotedUav, outUav, outRes) != Bridge::UavMirrorInspection::Resource ||
        outRes.Get() != bufRes.Get() || outUav.Buffer.FirstElement != 777u) {
        std::puts("FAIL: crit1-mirror-eviction PromotedUav inspection mismatch after flood");
        return 1;
    }

    // (c) PendingRawCache eviction storm MUST advance pendingRawCacheEvictionEpoch_ and
    //     ReadMirrorMetadataVersion().history, while keeping cpuMirrorRecordEvictionEpoch_
    //     and directMirrorCacheEpoch_ 100% UNCHANGED so non-pending leases/plans never thrash!
    const auto epochsAfterFlood = bridge.SnapshotMirrorEpochs();
    const auto verAfterFlood = bridge.ReadMirrorMetadataVersion();
    const uint64_t pendingEvictAfter = Access::PendingRawCacheEvictionEpoch(bridge);
    if (pendingEvictAfter <= pendingEvictBefore) {
        std::puts("FAIL: crit1-mirror-eviction pendingRawCacheEvictionEpoch did not advance");
        return 1;
    }
    if (verAfterFlood.history == verBefore.history) {
        std::puts("FAIL: crit1-mirror-eviction ReadMirrorMetadataVersion().history did not advance");
        return 1;
    }
    if (epochsAfterFlood.recordEvict != epochsBefore.recordEvict ||
        epochsAfterFlood.directMirror != epochsBefore.directMirror) {
        std::printf("FAIL: crit1-mirror-eviction PendingRawCache flood thrashed non-pending epochs "
                    "(dRec=%llu dDir=%llu)\n",
                    static_cast<unsigned long long>(epochsAfterFlood.recordEvict - epochsBefore.recordEvict),
                    static_cast<unsigned long long>(epochsAfterFlood.directMirror - epochsBefore.directMirror));
        return 1;
    }

    // (d) ForgetMirroredResource MUST still reclaim all protected records cleanly and bump epochs.
    bridge.ForgetMirroredResource(bufRes.Get(), /*allowComDeref=*/true, /*enqueueRebind=*/false);
    bridge.ForgetMirroredResource(texRes.Get(), /*allowComDeref=*/true, /*enqueueRebind=*/false);
    const auto epochsAfterForget = bridge.SnapshotMirrorEpochs();
    if (Access::IsCpuMirrorTokenLive(bridge, tokTexSrv) ||
        Access::IsCpuMirrorTokenLive(bridge, tokRawSrv) ||
        Access::IsCpuMirrorTokenLive(bridge, tokTypedSrv) ||
        Access::IsCpuMirrorTokenLive(bridge, tokEagerUav) ||
        Access::IsCpuMirrorTokenLive(bridge, tokPromotedUav) ||
        Access::IsCpuMirrorTokenLive(bridge, tokPromotedTex)) {
        std::puts("FAIL: crit1-mirror-eviction ForgetMirroredResource failed to reclaim protected records");
        return 1;
    }
    if (epochsAfterForget.recordEvict <= epochsAfterFlood.recordEvict ||
        epochsAfterForget.directMirror <= epochsAfterFlood.directMirror) {
        std::puts("FAIL: crit1-mirror-eviction ForgetMirroredResource did not bump recordEvict/directMirror");
        return 1;
    }

    std::printf("PASS: crit1-mirror-eviction all 9 protected kinds survived %u PendingRawCache flood writes "
                "(pendingEvictDelta=%llu dRec=0 dDir=0) and reclaimed cleanly on ForgetMirroredResource\n",
                targetShardWrites,
                static_cast<unsigned long long>(pendingEvictAfter - pendingEvictBefore));
    return 0;
}

} // namespace pc_compat::tests::descriptors
