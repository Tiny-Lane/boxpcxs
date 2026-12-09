#include "memory/scarlett_memory_domains.h"
#include "memory/scarlett_alias_pool_heap.h"
#include "memory/scarlett_upload_policy.h"
#include "scarlett_resource_format_policy.h"
#include "scarlett_resource_proxy.h"
#include "test_common_runner.h"
#include "tests/fixtures/buffer_readback_fixture.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

using namespace pc_compat;

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) noexcept {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] test_placement_policy.cpp:%d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

D3D12_HEAP_PROPERTIES MakeHeapProps(D3D12_HEAP_TYPE type,
                                    D3D12_CPU_PAGE_PROPERTY cpuProp = D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                    D3D12_MEMORY_POOL pool = D3D12_MEMORY_POOL_UNKNOWN) noexcept {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = type;
    props.CPUPageProperty = cpuProp;
    props.MemoryPoolPreference = pool;
    props.CreationNodeMask = 1u;
    props.VisibleNodeMask = 1u;
    return props;
}

void TestGdkxXMemSemanticsDecoding() noexcept {
    // Bandwidth flags share bit 7 (0x80) in GDKX 261000 xmem.h.
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasXMemFlags = true;
        meta.xmemFlags = kXMemFlagGraphics | kXMemFlagStandardBandwidthRequired;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.bandwidthHint == ScarlettXMemBandwidthHint::StandardRequired);
        CHECK(sem.isStandardBandwidth);
        CHECK(!sem.isGpuOptimalBandwidth);
        CHECK(!sem.isGraphics32BitAddress);
    }
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasXMemFlags = true;
        meta.xmemFlags = kXMemFlagGraphics32BitAddress | kXMemFlagMappable |
                         kXMemFlagStandardBandwidthPreferred;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.bandwidthHint == ScarlettXMemBandwidthHint::StandardPreferred);
        CHECK(sem.isStandardBandwidth);
        CHECK(!sem.isGpuOptimalBandwidth);
        CHECK(sem.isGraphics32BitAddress);
        CHECK(sem.isMappable);
    }
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasXMemFlags = true;
        meta.xmemFlags = kXMemFlagGraphics | kXMemFlagGpuOptimalBandwidthRequired;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.bandwidthHint == ScarlettXMemBandwidthHint::GpuOptimalRequired);
        CHECK(sem.isGpuOptimalBandwidth);
        CHECK(!sem.isStandardBandwidth);
    }
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasXMemFlags = true;
        meta.xmemFlags = kXMemFlagGraphics | kXMemFlagGpuOptimalBandwidthPreferred;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.bandwidthHint == ScarlettXMemBandwidthHint::GpuOptimalPreferred);
        CHECK(sem.isGpuOptimalBandwidth);
        CHECK(!sem.isStandardBandwidth);
    }

    // PAGE_GRAPHICS_READONLY + PAGE_WRITECOMBINE proves GPU read-only and CPU WC.
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasOriginalProtect = true;
        meta.originalProtect = PAGE_READWRITE | PAGE_WRITECOMBINE | kPageGraphicsReadOnly;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.gpuReadOnlyKnown);
        CHECK(!sem.gpuWriteAllowedKnown);
        CHECK(sem.cpuWriteCombine);
        CHECK(!sem.cpuCacheable);
        CHECK(!sem.cpuReadOnly);
    }

    // Explicit PAGE_GRAPHICS_READWRITE wins conservatively over a RO memoryType hint.
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasOriginalProtect = true;
        meta.originalProtect = PAGE_READWRITE | kPageGraphicsReadWrite | kPageGraphicsCoherent;
        meta.hasMemoryType = true;
        meta.memoryType = ScarlettXAllocMemoryType::GraphicsWriteCombineGpuReadOnly;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.gpuWriteAllowedKnown);
        CHECK(!sem.gpuReadOnlyKnown);
        CHECK(sem.cpuCacheable);
        CHECK(!sem.cpuWriteCombine);
        CHECK(sem.gpuCoherentOrUncached);
    }

    // Win32-only protect without PAGE_GRAPHICS_* falls back to XALLOC_MEMTYPE_*.
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasOriginalProtect = true;
        meta.originalProtect = PAGE_READWRITE;
        meta.hasMemoryType = true;
        meta.memoryType = ScarlettXAllocMemoryType::GraphicsCacheableNonCoherentGpuReadOnly;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.gpuReadOnlyKnown);
        CHECK(!sem.gpuWriteAllowedKnown);
        CHECK(sem.cpuCacheable);
    }
    // Plain Win32 PAGE_READWRITE must NOT block XALLOC_MEMTYPE_*_WRITECOMBINE / *_UNCACHED.
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasOriginalProtect = true;
        meta.originalProtect = PAGE_READWRITE;
        meta.hasMemoryType = true;
        meta.memoryType = ScarlettXAllocMemoryType::GraphicsWriteCombineGpuReadOnly;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.gpuReadOnlyKnown);
        CHECK(!sem.gpuWriteAllowedKnown);
        CHECK(sem.cpuWriteCombine);
        CHECK(!sem.cpuCacheable);
        CHECK(!sem.cpuUncached);
    }
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasOriginalProtect = true;
        meta.originalProtect = PAGE_READWRITE;
        meta.hasMemoryType = true;
        meta.memoryType = ScarlettXAllocMemoryType::PhysicalUncached;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.cpuUncached);
        CHECK(!sem.cpuCacheable);
        CHECK(!sem.cpuWriteCombine);
    }
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasMemoryType = true;
        meta.memoryType = ScarlettXAllocMemoryType::GraphicsGpuUncached;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.gpuCoherentOrUncached);
        CHECK(sem.gpuWriteAllowedKnown);
        CHECK(!sem.gpuReadOnlyKnown);
    }

    // physicalFlags GPU_OPTIMAL_BANDWIDTH_* and regionFlags decoding.
    {
        ScarlettXMemRegionMetadata meta{};
        meta.hasXMemFlags = true;
        meta.xmemFlags = kXMemFlagGraphics;
        meta.hasPhysicalFlags = true;
        meta.physicalFlags = kXMemFlagGpuOptimalBandwidthRequired;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.bandwidthHint == ScarlettXMemBandwidthHint::GpuOptimalRequired);
        CHECK(sem.isGpuOptimalBandwidth);
        CHECK(!sem.isStandardBandwidth);
    }
    {
        ScarlettXMemRegionMetadata meta{};
        meta.physicalFlags = kXMemFlagGpuOptimalBandwidthPreferred;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.bandwidthHint == ScarlettXMemBandwidthHint::GpuOptimalPreferred);
        CHECK(sem.isGpuOptimalBandwidth);
        CHECK(!sem.isStandardBandwidth);
    }
    {
        ScarlettXMemRegionMetadata meta{};
        meta.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;
        meta.regionFlags = kXMemRegionFlagPendingUnmap | kXMemRegionFlagCommitted;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.hasPendingUnmap);
        CHECK(sem.inPlaceMappingForbidden);
        CHECK(!sem.inPlaceMappingEligible);
    }
    {
        ScarlettXMemRegionMetadata meta{};
        meta.mappingCategory = ScarlettPhysicalMappingCategory::StaticGraphicsSection;
        meta.regionFlags = kXMemRegionFlagDemandCommit;
        const auto sem = DecodeScarlettXMemSemantics(meta);
        CHECK(sem.isDemandCommit);
        CHECK(!sem.isCommittedKnown);
        CHECK(sem.inPlaceMappingForbidden);
        CHECK(!sem.inPlaceMappingEligible);
    }
    {
        CHECK(ConvertXMemCompatMappingCategory(0u) == ScarlettPhysicalMappingCategory::Unknown);
        CHECK(ConvertXMemCompatMappingCategory(1u) == ScarlettPhysicalMappingCategory::PrivateCommitted);
        CHECK(ConvertXMemCompatMappingCategory(2u) == ScarlettPhysicalMappingCategory::PrivateCommitted);
        CHECK(ConvertXMemCompatMappingCategory(3u) == ScarlettPhysicalMappingCategory::PrivateCommitted);
        CHECK(ConvertXMemCompatMappingCategory(4u) == ScarlettPhysicalMappingCategory::StaticGraphicsSection);
        CHECK(ConvertXMemCompatMappingCategory(5u) == ScarlettPhysicalMappingCategory::DynamicPhysicalPool);
        CHECK(ConvertXMemCompatMappingCategory(6u) == ScarlettPhysicalMappingCategory::AliasedPhysicalSection);
        CHECK(ConvertXMemCompatMappingCategory(7u) == ScarlettPhysicalMappingCategory::ReservedOrUnmapped);
        CHECK(ConvertXMemCompatMappingCategory(8u) == ScarlettPhysicalMappingCategory::ReservedOrUnmapped);
    }
}

void TestUnknownMetadataPreservesLegacyBehavior() noexcept {
    ScarlettPlacementEnvironment discreteRebarEnv{};
    discreteRebarEnv.architecture.uma = false;
    discreteRebarEnv.architecture.gpuUploadHeapSupported = true;
    discreteRebarEnv.gpuUploadPolicyEnabled = true;

    ScarlettPlacementEnvironment umaNonCoherentEnv{};
    umaNonCoherentEnv.architecture.uma = true;
    umaNonCoherentEnv.architecture.cacheCoherentUma = false;

    // 1. Non-titleAddress CPU-frequent buffer on discrete ReBAR uses GPU_UPLOAD within limit.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 2ull * 1024ull * 1024ull;
        req.cpuWriteFrequent = true;
        const auto dec = DecideScarlettResourcePlacement(req, discreteRebarEnv);
        CHECK(dec.strategy == ScarlettBackingStrategy::DiscreteGpuUploadBar);
        CHECK(dec.placement.domain == MemoryDomain::SharedUmaBridge);
        CHECK(dec.placement.primary.has_value());
        CHECK(dec.placement.primary->Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
        CHECK(!dec.placement.trackCpuDirtyPages);
    }

    // 2. TitleAddress buffer stays DEFAULT + UPLOAD staging + dirty tracking when InPlace is off.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 2ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.cpuWriteFrequent = true;
        const auto dec = DecideScarlettResourcePlacement(req, discreteRebarEnv);
        CHECK(dec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(dec.placement.primary.has_value());
        CHECK(dec.placement.primary->Type == D3D12_HEAP_TYPE_DEFAULT);
        CHECK(dec.placement.upload.has_value());
        CHECK(dec.placement.upload->Type == D3D12_HEAP_TYPE_UPLOAD);
        CHECK(dec.placement.trackCpuDirtyPages);
    }

    // 3. Non-coherent UMA direct CPU-to-GPU upload uses CUSTOM WRITE_COMBINE L0.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 1024ull * 1024ull;
        req.cpuWriteFrequent = true;
        const auto dec = DecideScarlettResourcePlacement(req, umaNonCoherentEnv);
        CHECK(dec.strategy == ScarlettBackingStrategy::UmaWriteCombineL0);
        CHECK(dec.placement.primary.has_value());
        CHECK(dec.placement.primary->Type == D3D12_HEAP_TYPE_CUSTOM);
        CHECK(dec.placement.primary->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);
        CHECK(dec.placement.primary->MemoryPoolPreference == D3D12_MEMORY_POOL_L0);
    }

    // 4. Formal placement classification (decision.use) matches existing flags.
    {
        ScarlettResourcePlacementRequest uavReq{};
        uavReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        uavReq.flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        CHECK(DecideScarlettResourcePlacement(uavReq, discreteRebarEnv).use ==
              MemoryUse::ComputeOutput);

        ScarlettResourcePlacementRequest srvTex{};
        srvTex.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        CHECK(DecideScarlettResourcePlacement(srvTex, discreteRebarEnv).use ==
              MemoryUse::SrvTexture);

        ScarlettResourcePlacementRequest rtTex{};
        rtTex.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtTex.flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        CHECK(DecideScarlettResourcePlacement(rtTex, discreteRebarEnv).use ==
              MemoryUse::RenderTarget);
    }

    // 5. Upload-path evaluation via EvaluateScarlettResourcePlacementFromHeadroom with unknown metadata.
    {
        GpuUploadHeadroomState headroom{};
        headroom.hardwareSupported = true;
        headroom.hasBudget = true;
        headroom.inPlaceAddressSupported = true;
        headroom.inPlaceAddressWriteCombined = true;
        headroom.availableLocalUploadHeadroomBytes = 256ull * 1024ull * 1024ull;
        headroom.maxSingleDirectUploadBytes = 64ull * 1024ull * 1024ull;
        headroom.dynamicLargeBufferSpillBytes = 16ull * 1024ull * 1024ull;

        // Large CPU-backed write-only pool picks InPlaceZeroCopyL0.
        ScarlettResourcePlacementRequest inPlaceReq{};
        inPlaceReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        inPlaceReq.byteSize = 32ull * 1024ull * 1024ull;
        inPlaceReq.hasTitleAddress = true;
        inPlaceReq.cpuWriteFrequent = true;
        inPlaceReq.isLongLivedPool = true;
        inPlaceReq.uploadPathOnly = true;
        const auto inPlace = EvaluateScarlettResourcePlacementFromHeadroom(
            headroom, inPlaceReq, ScarlettInPlaceHeapMode::Auto);
        CHECK(inPlace.strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(!inPlace.allowCpuReadback);
        CHECK(!inPlace.requiresStagingCopy);

        // CPU readback rejects WC in-place and WC ReBAR, falling back to SystemUploadHeap.
        ScarlettResourcePlacementRequest readbackReq = inPlaceReq;
        readbackReq.cpuReadback = true;
        const auto readback = EvaluateScarlettResourcePlacementFromHeadroom(
            headroom, readbackReq, ScarlettInPlaceHeapMode::Auto);
        CHECK(readback.strategy == ScarlettBackingStrategy::SystemUploadHeap);
        CHECK(readback.allowCpuReadback);
        CHECK(readback.requiresStagingCopy);

        // Small non-long-lived write-only buffer picks DiscreteGpuUploadBar.
        ScarlettResourcePlacementRequest barReq{};
        barReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        barReq.byteSize = 1024ull * 1024ull;
        barReq.cpuWriteFrequent = true;
        barReq.uploadPathOnly = true;
        const auto bar = EvaluateScarlettResourcePlacementFromHeadroom(
            headroom, barReq, ScarlettInPlaceHeapMode::Auto);
        CHECK(bar.strategy == ScarlettBackingStrategy::DiscreteGpuUploadBar);
        CHECK(!bar.allowCpuReadback);
        CHECK(!bar.requiresStagingCopy);
    }
}

void TestDiscreteGpuOptimalBandwidthStaysInL1() noexcept {
    ScarlettPlacementEnvironment discreteEnv{};
    discreteEnv.architecture.uma = false;
    discreteEnv.architecture.gpuUploadHeapSupported = true;
    discreteEnv.gpuUploadPolicyEnabled = true;
    discreteEnv.inPlacePolicyEnabled = true;
    discreteEnv.inPlaceAddressSupported = true;
    discreteEnv.inPlaceFileMappingSupported = true;
    discreteEnv.inPlaceUavSupported = true;
    discreteEnv.staticGraphicsInPlaceEnabled = true;
    discreteEnv.hasLiveBudget = true;
    discreteEnv.maxSingleDirectUploadBytes = 32ull * 1024ull * 1024ull;

    // Large GPU-optimal-bandwidth allocation under soft local pressure must stay in DEFAULT L1.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 32ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.cpuWriteFrequent = true;
        req.isLongLivedPool = true;
        req.localVramUnderPressure = true;
        req.largeBufferSpillBytes = 16ull * 1024ull * 1024ull;
        req.xmem.hasXMemFlags = true;
        req.xmem.xmemFlags = kXMemFlagGraphics | kXMemFlagGpuOptimalBandwidthRequired;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | PAGE_WRITECOMBINE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto dec = DecideScarlettResourcePlacement(req, discreteEnv);
        CHECK(dec.preferL1ForGpuOptimalBandwidth);
        CHECK(!dec.allowSyntheticUavFlag);
        CHECK(dec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(dec.placement.primary.has_value());
        CHECK(dec.placement.primary->Type == D3D12_HEAP_TYPE_DEFAULT);
    }

    // Same metadata with XMEM_GPU_OPTIMAL_BANDWIDTH_PREFERRED also stays in L1.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 32ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.cpuWriteFrequent = true;
        req.isLongLivedPool = true;
        req.largeBufferSpillBytes = 16ull * 1024ull * 1024ull;
        req.xmem.hasXMemFlags = true;
        req.xmem.xmemFlags = kXMemFlagGraphics | kXMemFlagGpuOptimalBandwidthPreferred;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto dec = DecideScarlettResourcePlacement(req, discreteEnv);
        CHECK(dec.preferL1ForGpuOptimalBandwidth);
        CHECK(dec.strategy == ScarlettBackingStrategy::DefaultL1);
    }

    // physicalFlags GPU_OPTIMAL_BANDWIDTH_REQUIRED also keeps discrete allocation in DEFAULT L1.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 32ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.cpuWriteFrequent = true;
        req.isLongLivedPool = true;
        req.localVramUnderPressure = true;
        req.xmem.hasXMemFlags = true;
        req.xmem.xmemFlags = kXMemFlagGraphics;
        req.xmem.hasPhysicalFlags = true;
        req.xmem.physicalFlags = kXMemFlagGpuOptimalBandwidthRequired;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto dec = DecideScarlettResourcePlacement(req, discreteEnv);
        CHECK(dec.preferL1ForGpuOptimalBandwidth);
        CHECK(dec.strategy == ScarlettBackingStrategy::DefaultL1);
    }

    // Upload-path query with GPU-optimal-bandwidth skips L0 in-place and prefers L1 ReBAR.
    {
        GpuUploadHeadroomState headroom{};
        headroom.hardwareSupported = true;
        headroom.hasBudget = true;
        headroom.inPlaceAddressSupported = true;
        headroom.availableLocalUploadHeadroomBytes = 128ull * 1024ull * 1024ull;
        headroom.maxSingleDirectUploadBytes = 64ull * 1024ull * 1024ull;
        headroom.dynamicLargeBufferSpillBytes = 16ull * 1024ull * 1024ull;

        ScarlettXMemRegionMetadata meta{};
        meta.hasXMemFlags = true;
        meta.xmemFlags = kXMemFlagGraphics | kXMemFlagGpuOptimalBandwidthRequired;
        meta.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 32ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.cpuWriteFrequent = true;
        req.isLongLivedPool = true;
        req.uploadPathOnly = true;
        req.xmem = meta;
        const auto dec = EvaluateScarlettResourcePlacementFromHeadroom(
            headroom, req, ScarlettInPlaceHeapMode::Auto);
        CHECK(dec.strategy == ScarlettBackingStrategy::DiscreteGpuUploadBar);
    }

    // Concrete L0 evidence (localVramBudgetExhausted && !nonLocalUnderPressure) permits L0 fallback.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 32ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.cpuWriteFrequent = true;
        req.isLongLivedPool = true;
        req.localVramUnderPressure = true;
        req.localVramBudgetExhausted = true;
        req.nonLocalUnderPressure = false;
        req.xmem.hasXMemFlags = true;
        req.xmem.xmemFlags = kXMemFlagGraphics | kXMemFlagGpuOptimalBandwidthRequired;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto dec = DecideScarlettResourcePlacement(req, discreteEnv);
        CHECK(dec.preferL1ForGpuOptimalBandwidth);
        CHECK(dec.strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);

        // Production evaluator derives exhaustion from the *same* headroom as
        // pressure and placement. Unknown local budget and exact fit must not
        // be interpreted as an exhausted L1 budget.
        req.localVramBudgetExhausted = false;
        GpuUploadHeadroomState headroom{};
        headroom.hasBudget = true;
        headroom.localVramUnderPressure = true;
        headroom.inPlaceAddressSupported = true;
        CHECK(EvaluateScarlettResourcePlacementFromHeadroom(headroom, req).strategy ==
              ScarlettBackingStrategy::DefaultL1);
        headroom.hasLocalBudget = true;
        headroom.availableLocalHeadroomBytes = req.byteSize;
        CHECK(EvaluateScarlettResourcePlacementFromHeadroom(headroom, req).strategy ==
              ScarlettBackingStrategy::DefaultL1);
        headroom.availableLocalHeadroomBytes--;
        CHECK(EvaluateScarlettResourcePlacementFromHeadroom(headroom, req).strategy ==
              ScarlettBackingStrategy::InPlaceZeroCopyL0);
        headroom.nonLocalUnderPressure = true;
        CHECK(EvaluateScarlettResourcePlacementFromHeadroom(headroom, req).strategy ==
              ScarlettBackingStrategy::DefaultL1);
    }

    // On UMA, GPU-optimal-bandwidth has no PCIe penalty and may use L0 in-place directly.
    {
        ScarlettPlacementEnvironment umaEnv = discreteEnv;
        umaEnv.architecture.uma = true;
        umaEnv.architecture.cacheCoherentUma = true;
        umaEnv.architecture.gpuUploadHeapSupported = false;
        umaEnv.gpuUploadPolicyEnabled = false;

        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 32ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.cpuWriteFrequent = true;
        req.isLongLivedPool = true;
        req.xmem.hasXMemFlags = true;
        req.xmem.xmemFlags = kXMemFlagGraphics | kXMemFlagGpuOptimalBandwidthRequired;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto dec = DecideScarlettResourcePlacement(req, umaEnv);
        CHECK(!dec.preferL1ForGpuOptimalBandwidth);
        CHECK(dec.strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
    }
}

void TestInPlaceAndSyntheticUavSafetyBoundaries() noexcept {
    ScarlettPlacementEnvironment env{};
    env.architecture.uma = false;
    env.inPlacePolicyEnabled = true;
    env.inPlaceAddressSupported = true;
    env.inPlaceFileMappingSupported = true;
    env.inPlaceAddressWriteCombined = true;
    env.inPlaceUavSupported = false;
    env.staticGraphicsInPlaceEnabled = true;

    // 1. PAGE_GRAPHICS_READONLY + WC on PrivateCommitted skips synthetic UAV and enters in-place
    //    even when the driver does not support L0 UAVs and returns a WC heap.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 256ull * 1024ull;
        req.hasTitleAddress = true;
        req.xmem.hasXMemFlags = true;
        req.xmem.xmemFlags = kXMemFlagGraphics | kXMemFlagStandardBandwidthPreferred;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | PAGE_WRITECOMBINE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto dec = DecideScarlettResourcePlacement(req, env);
        CHECK(!dec.allowSyntheticUavFlag);
        CHECK(dec.strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(dec.inPlaceKind == ScarlettInPlaceBackingKind::PrivateAddress);
    }

    // 2. PAGE_GRAPHICS_READWRITE keeps allowSyntheticUavFlag=true and stays DEFAULT L1
    //    when the driver does not support L0 UAVs.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 20ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.isLongLivedPool = true;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | PAGE_WRITECOMBINE | kPageGraphicsReadWrite;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto dec = DecideScarlettResourcePlacement(req, env);
        CHECK(dec.allowSyntheticUavFlag);
        CHECK(dec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(dec.inPlaceKind == ScarlettInPlaceBackingKind::None);
    }

    // 2b. PAGE_GRAPHICS_READWRITE + hardware UAV support MUST NOT enter default InPlace
    //     without explicit inPlaceUavOptIn (both for general and uploadPathOnly requests).
    {
        GpuUploadHeadroomState headroom{};
        headroom.hasBudget = true;
        headroom.inPlaceAddressSupported = true;
        headroom.inPlaceFileMappingSupported = true;
        headroom.inPlaceAddressUavSupported = true;
        headroom.inPlaceFileMappingUavSupported = false;
        headroom.inPlacePlacedBufferUavSupported = true;
        headroom.dynamicLargeBufferSpillBytes = 16ull * 1024ull * 1024ull;

        const auto defaultEnv = BuildPlacementEnvironmentFromHeadroom(
            headroom, ScarlettInPlaceHeapMode::Auto, /*staticGraphicsInPlaceEnabled=*/true);
        CHECK(defaultEnv.inPlaceUavSupported);
        CHECK(defaultEnv.inPlaceAddressUavSupported);
        CHECK(!defaultEnv.inPlaceFileMappingUavSupported);
        CHECK(!defaultEnv.inPlaceUavOptIn);

        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 20ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.isLongLivedPool = true;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadWrite;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto defaultDec = DecideScarlettResourcePlacement(req, defaultEnv);
        CHECK(defaultDec.allowSyntheticUavFlag);
        CHECK(defaultDec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(defaultDec.inPlaceKind == ScarlettInPlaceBackingKind::None);

        // Even uploadPathOnly must keep PAGE_GRAPHICS_READWRITE out of default InPlace.
        ScarlettResourcePlacementRequest uploadReq = req;
        uploadReq.cpuWriteFrequent = true;
        uploadReq.uploadPathOnly = true;
        const auto uploadDefault = EvaluateScarlettResourcePlacementFromHeadroom(
            headroom, uploadReq, ScarlettInPlaceHeapMode::Auto, true, false);
        CHECK(uploadDefault.strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);

        // Explicit opt-in + matching hardware UAV capability permits PrivateAddress InPlace.
        const auto optInEnv = BuildPlacementEnvironmentFromHeadroom(
            headroom, ScarlettInPlaceHeapMode::Auto, /*staticGraphicsInPlaceEnabled=*/true,
            /*inPlaceUavOptIn=*/true);
        CHECK(optInEnv.inPlaceUavOptIn);
        const auto optInDec = DecideScarlettResourcePlacement(req, optInEnv);
        CHECK(optInDec.strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(optInDec.inPlaceKind == ScarlettInPlaceBackingKind::PrivateAddress);

        // Per-API UAV isolation: FileMapping path lacks UAV support, so StaticGraphicsSection
        // must stay out of InPlace even when Address path supports UAV and opt-in is enabled.
        ScarlettResourcePlacementRequest fmReq = req;
        fmReq.xmem.mappingCategory = ScarlettPhysicalMappingCategory::StaticGraphicsSection;
        const auto fmDec = DecideScarlettResourcePlacement(fmReq, optInEnv);
        CHECK(fmDec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(fmDec.inPlaceKind == ScarlettInPlaceBackingKind::None);

        // Explicit opt-in WITHOUT hardware UAV support must still reject InPlace.
        GpuUploadHeadroomState noUavHw = headroom;
        noUavHw.inPlaceAddressUavSupported = false;
        noUavHw.inPlaceFileMappingUavSupported = false;
        noUavHw.inPlacePlacedBufferUavSupported = false;
        const auto optInNoHwEnv = BuildPlacementEnvironmentFromHeadroom(
            noUavHw, ScarlettInPlaceHeapMode::Auto, true, true);
        const auto optInNoHwDec = DecideScarlettResourcePlacement(req, optInNoHwEnv);
        CHECK(optInNoHwDec.strategy == ScarlettBackingStrategy::DefaultL1);
    }

    // 2c. Unknown mapping category must NOT select StaticGraphicsSection when
    //     staticGraphicsInPlaceEnabled is false.
    {
        ScarlettPlacementEnvironment fmOnlyEnv{};
        fmOnlyEnv.inPlacePolicyEnabled = true;
        fmOnlyEnv.inPlaceAddressSupported = false;
        fmOnlyEnv.inPlaceFileMappingSupported = true;
        fmOnlyEnv.staticGraphicsInPlaceEnabled = false;

        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 20ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.isLongLivedPool = true;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::Unknown;

        const auto blocked = DecideScarlettResourcePlacement(req, fmOnlyEnv);
        CHECK(blocked.strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(blocked.inPlaceKind == ScarlettInPlaceBackingKind::None);

        fmOnlyEnv.staticGraphicsInPlaceEnabled = true;
        const auto allowed = DecideScarlettResourcePlacement(req, fmOnlyEnv);
        CHECK(allowed.strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(allowed.inPlaceKind == ScarlettInPlaceBackingKind::StaticGraphicsSection);
    }

    // 2d. PENDING_UNMAP and unbacked DEMAND_COMMIT regions are never imported in-place.
    {
        ScarlettPlacementEnvironment forceEnv = env;
        forceEnv.inPlaceForceOn = true;
        forceEnv.inPlaceUavSupported = true;
        forceEnv.inPlaceUavOptIn = true;

        ScarlettResourcePlacementRequest pendingReq{};
        pendingReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        pendingReq.byteSize = 20ull * 1024ull * 1024ull;
        pendingReq.hasTitleAddress = true;
        pendingReq.isLongLivedPool = true;
        pendingReq.xmem.hasOriginalProtect = true;
        pendingReq.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
        pendingReq.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;
        pendingReq.xmem.regionFlags = kXMemRegionFlagPendingUnmap | kXMemRegionFlagCommitted;

        const auto pendingDec = DecideScarlettResourcePlacement(pendingReq, forceEnv);
        CHECK(pendingDec.strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(pendingDec.inPlaceKind == ScarlettInPlaceBackingKind::None);

        ScarlettResourcePlacementRequest demandReq = pendingReq;
        demandReq.xmem.mappingCategory = ScarlettPhysicalMappingCategory::StaticGraphicsSection;
        demandReq.xmem.regionFlags = kXMemRegionFlagDemandCommit;
        const auto demandDec = DecideScarlettResourcePlacement(demandReq, forceEnv);
        CHECK(demandDec.strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(demandDec.inPlaceKind == ScarlettInPlaceBackingKind::None);
    }

    // 3. StaticGraphicsSection + XALLOC_MEMTYPE_GRAPHICS_WRITECOMBINE_GPU_READONLY works with
    //    properties==nullptr (no requestedHeapProperties) and WC in-place heap.
    {
        ScarlettPlacementEnvironment fmWcEnv = env;
        fmWcEnv.inPlaceFileMappingWriteCombined = true;

        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 256ull * 1024ull;
        req.hasTitleAddress = true;
        req.xmem.hasXMemFlags = true;
        req.xmem.xmemFlags = kXMemFlagGraphics32BitAddress | kXMemFlagStandardBandwidthPreferred;
        req.xmem.hasMemoryType = true;
        req.xmem.memoryType = ScarlettXAllocMemoryType::GraphicsWriteCombineGpuReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::StaticGraphicsSection;

        const auto dec = DecideScarlettResourcePlacement(req, fmWcEnv);
        CHECK(!dec.allowSyntheticUavFlag);
        CHECK(dec.strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(dec.inPlaceKind == ScarlettInPlaceBackingKind::StaticGraphicsSection);
        CHECK(!dec.allowCpuReadback);
        CHECK(dec.placement.primary->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE);

        // When CPU readback is required and file-mapping heap is WC, reject WC in-place.
        ScarlettResourcePlacementRequest rbReq = req;
        rbReq.cpuReadback = true;
        const auto rbDec = DecideScarlettResourcePlacement(rbReq, fmWcEnv);
        CHECK(rbDec.strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
    }

    // 4. DynamicPhysicalPool / AliasedPhysicalSection / ReservedOrUnmapped are never imported in-place.
    constexpr ScarlettPhysicalMappingCategory kForbiddenCategories[] = {
        ScarlettPhysicalMappingCategory::DynamicPhysicalPool,
        ScarlettPhysicalMappingCategory::AliasedPhysicalSection,
        ScarlettPhysicalMappingCategory::ReservedOrUnmapped,
    };
    for (const auto cat : kForbiddenCategories) {
        ScarlettPlacementEnvironment forceEnv = env;
        forceEnv.inPlaceForceOn = true;
        forceEnv.inPlaceUavSupported = true;

        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 32ull * 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.isLongLivedPool = true;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = cat;

        const auto dec = DecideScarlettResourcePlacement(req, forceEnv);
        CHECK(dec.strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(dec.inPlaceKind == ScarlettInPlaceBackingKind::None);
    }

    // 5. Explicit D3D12 UAV flag overrides GPU-RO XMem metadata and stays on DEFAULT L1.
    {
        ScarlettPlacementEnvironment uavEnv = env;
        uavEnv.inPlaceUavSupported = true;

        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        req.byteSize = 1024ull * 1024ull;
        req.hasTitleAddress = true;
        req.isLongLivedPool = true;
        req.xmem.hasOriginalProtect = true;
        req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
        req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;

        const auto dec = DecideScarlettResourcePlacement(req, uavEnv);
        CHECK(dec.use == MemoryUse::ComputeOutput);
        CHECK(dec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(dec.allowSyntheticUavFlag);
    }

    // 6. CreatePlacedResourceX(properties=nullptr) with StaticGraphicsSection:
    //    PAGE_GRAPHICS_READONLY disables synthetic UAV and hits StaticGraphicsSection InPlace,
    //    whereas PAGE_GRAPHICS_READWRITE preserves synthetic UAV and stays out of default InPlace.
    {
        GpuUploadHeadroomState headroom{};
        headroom.hasBudget = true;
        headroom.inPlaceAddressSupported = true;
        headroom.inPlaceFileMappingSupported = true;
        headroom.inPlaceFileMappingWriteCombined = true;
        headroom.inPlacePlacedBufferUavSupported = false;
        headroom.dynamicLargeBufferSpillBytes = 16ull * 1024ull * 1024ull;

        ScarlettResourcePlacementRequest roReq{};
        roReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        roReq.flags = D3D12_RESOURCE_FLAG_NONE;
        roReq.byteSize = 256ull * 1024ull;
        roReq.hasTitleAddress = true;
        roReq.isLongLivedPool = true;
        // properties == nullptr -> requestedHeapProperties remains std::nullopt.
        roReq.xmem.hasXMemFlags = true;
        roReq.xmem.xmemFlags = kXMemFlagGraphics32BitAddress | kXMemFlagStandardBandwidthPreferred;
        roReq.xmem.hasOriginalProtect = true;
        roReq.xmem.originalProtect = PAGE_READWRITE | PAGE_WRITECOMBINE | kPageGraphicsReadOnly;
        roReq.xmem.mappingCategory = ScarlettPhysicalMappingCategory::StaticGraphicsSection;

        const auto roDec = EvaluateScarlettResourcePlacementFromHeadroom(
            headroom, roReq, ScarlettInPlaceHeapMode::Auto,
            /*staticGraphicsInPlaceEnabled=*/true, /*inPlaceUavOptIn=*/false);
        CHECK(!roDec.allowSyntheticUavFlag);
        CHECK(roDec.strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(roDec.inPlaceKind == ScarlettInPlaceBackingKind::StaticGraphicsSection);

        ScarlettResourcePlacementRequest rwReq = roReq;
        rwReq.xmem.originalProtect = PAGE_READWRITE | PAGE_WRITECOMBINE | kPageGraphicsReadWrite;
        const auto rwDec = EvaluateScarlettResourcePlacementFromHeadroom(
            headroom, rwReq, ScarlettInPlaceHeapMode::Auto,
            /*staticGraphicsInPlaceEnabled=*/true, /*inPlaceUavOptIn=*/false);
        CHECK(rwDec.allowSyntheticUavFlag);
        CHECK(rwDec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(rwDec.inPlaceKind == ScarlettInPlaceBackingKind::None);
    }
}

void TestRequestedHeapPropertiesAndUmaCoherency() noexcept {
    ScarlettPlacementEnvironment discreteEnv{};
    discreteEnv.architecture.uma = false;
    discreteEnv.architecture.gpuUploadHeapSupported = true;
    discreteEnv.gpuUploadPolicyEnabled = true;
    const auto bufferWithHeap = [](UINT64 bytes, const D3D12_HEAP_PROPERTIES& heap) noexcept {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = bytes;
        req.requestedHeapProperties = heap;
        return req;
    };

    // 1. Requested READBACK heap maps to SystemReadbackHeap / COPY_DEST.
    {
        const auto req = bufferWithHeap(64ull * 1024ull, test_fixtures::HeapProps(D3D12_HEAP_TYPE_READBACK));

        const auto dec = DecideScarlettResourcePlacement(req, discreteEnv);
        CHECK(dec.strategy == ScarlettBackingStrategy::SystemReadbackHeap);
        CHECK(dec.initialState == D3D12_RESOURCE_STATE_COPY_DEST);
        CHECK(!dec.isDefaultHeap);
        CHECK(!dec.allowSyntheticUavFlag);
    }

    // 2. Requested CUSTOM WRITE_COMBINE without titleAddress uses ReBAR GPU_UPLOAD when within limit,
    //    and SystemUploadHeap when exceeding limit.
    {
        const auto smallReq = bufferWithHeap(1024ull * 1024ull, MakeHeapProps(
            D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE, D3D12_MEMORY_POOL_L0));

        const auto smallDec = DecideScarlettResourcePlacement(smallReq, discreteEnv);
        CHECK(smallDec.strategy == ScarlettBackingStrategy::DiscreteGpuUploadBar);
        CHECK(smallDec.placement.primary->Type == D3D12_HEAP_TYPE_GPU_UPLOAD);

        ScarlettResourcePlacementRequest hugeReq = smallReq;
        hugeReq.byteSize = 32ull * 1024ull * 1024ull;
        const auto hugeDec = DecideScarlettResourcePlacement(hugeReq, discreteEnv);
        CHECK(hugeDec.strategy == ScarlettBackingStrategy::SystemUploadHeap);
        CHECK(hugeDec.initialState == D3D12_RESOURCE_STATE_GENERIC_READ);
    }

    // 3. Requested CUSTOM WRITE_BACK stays DEFAULT L1 (preserving legacy UMA proxy semantics).
    {
        const auto req = bufferWithHeap(1024ull * 1024ull, MakeHeapProps(
            D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0));

        const auto dec = DecideScarlettResourcePlacement(req, discreteEnv);
        CHECK(dec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(dec.isDefaultHeap);
    }

    // 4. CacheCoherentUMA with requested UPLOAD selects UmaWriteBackL0.
    {
        ScarlettPlacementEnvironment coherentUma{};
        coherentUma.architecture.uma = true;
        coherentUma.architecture.cacheCoherentUma = true;

        const auto req = bufferWithHeap(1024ull * 1024ull, test_fixtures::HeapProps(D3D12_HEAP_TYPE_UPLOAD));

        const auto dec = DecideScarlettResourcePlacement(req, coherentUma);
        CHECK(dec.strategy == ScarlettBackingStrategy::UmaWriteBackL0);
        CHECK(dec.placement.primary->Type == D3D12_HEAP_TYPE_CUSTOM);
        CHECK(dec.placement.primary->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK);
        CHECK(dec.placement.primary->MemoryPoolPreference == D3D12_MEMORY_POOL_L0);
        CHECK(dec.allowCpuReadback);
    }

    // 5. EvaluateScarlettResourcePlacementFromHeadroom respects knownArchitecture and PC_COMPAT_GPU_UPLOAD_HEAP=0.
    {
        MemoryArchitecture knownDiscreteRebar{};
        knownDiscreteRebar.uma = false;
        knownDiscreteRebar.gpuUploadHeapSupported = true;
        knownDiscreteRebar.nodeIndex = 0u;

        GpuUploadHeadroomState emptyHeadroom{};
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 1024ull * 1024ull;
        req.cpuWriteFrequent = true;

        wchar_t prevVal[16]{};
        const DWORD prevLen = GetEnvironmentVariableW(L"PC_COMPAT_GPU_UPLOAD_HEAP", prevVal, 16u);
        CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GPU_UPLOAD_HEAP", L"0") != FALSE);
        const auto disabledDec = EvaluateScarlettResourcePlacementFromHeadroom(
            emptyHeadroom, req, ScarlettInPlaceHeapMode::Auto, false, false, &knownDiscreteRebar);
        CHECK(disabledDec.strategy != ScarlettBackingStrategy::DiscreteGpuUploadBar);

        CHECK(SetEnvironmentVariableW(L"PC_COMPAT_GPU_UPLOAD_HEAP", L"1") != FALSE);
        const auto enabledDec = EvaluateScarlettResourcePlacementFromHeadroom(
            emptyHeadroom, req, ScarlettInPlaceHeapMode::Auto, false, false, &knownDiscreteRebar);
        CHECK(enabledDec.strategy == ScarlettBackingStrategy::DiscreteGpuUploadBar);

        if (prevLen > 0u && prevLen < 16u) {
            SetEnvironmentVariableW(L"PC_COMPAT_GPU_UPLOAD_HEAP", prevVal);
        } else {
            SetEnvironmentVariableW(L"PC_COMPAT_GPU_UPLOAD_HEAP", nullptr);
        }
    }
}

void TestResourceCreationCapabilityFallback() noexcept {
    auto requested = test_fixtures::Texture2DDesc(
        256ull, 256u, DXGI_FORMAT_R8G8B8A8_UNORM, 1u, 1u, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    requested.SampleDesc = {4u, 0u};

    auto native = requested;
    CHECK(PreservesScarlettRequiredResourceCapabilities(requested, native));
    native.SampleDesc = {2u, 0u};
    CHECK(!PreservesScarlettRequiredResourceCapabilities(requested, native));
    native = requested;
    native.Flags = D3D12_RESOURCE_FLAG_NONE;
    CHECK(!PreservesScarlettRequiredResourceCapabilities(requested, native));

    // Driver rejects an optimized clear. The only retry preserves the
    // multisample attachment and all of its required flags.
    native = requested;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = requested.Format;
    unsigned calls = 0;
    const HRESULT clearHr = RetryScarlettOptionalResourceAttributes(
        E_INVALIDARG, requested, native, &clear,
        [&](const D3D12_RESOURCE_DESC& candidate, const D3D12_CLEAR_VALUE* value) {
            ++calls;
            CHECK(value == nullptr);
            CHECK(candidate.Flags == requested.Flags);
            CHECK(candidate.SampleDesc.Count == requested.SampleDesc.Count);
            return E_INVALIDARG;
        });
    CHECK(clearHr == E_INVALIDARG && calls == 1u);
    CHECK(PreservesScarlettRequiredResourceCapabilities(requested, native));

    // Exact single-plane DS+UAV array from the title crash: the native depth
    // resource keeps DSV capability and the existing UAV twin handles writes.
    auto depthArray = test_fixtures::Texture2DDesc(
        512ull, 512u, DXGI_FORMAT_R16_TYPELESS, 1u, 6u, static_cast<D3D12_RESOURCE_FLAGS>(0x80300006u));
    auto depthNative = depthArray;
    depthNative.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    CHECK(PreservesScarlettRequiredResourceCapabilities(depthArray, depthNative));
    depthNative.DepthOrArraySize = 1u;
    CHECK(!PreservesScarlettRequiredResourceCapabilities(depthArray, depthNative));
    depthNative = depthArray;
    depthNative.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    depthNative.Format = DXGI_FORMAT_R32_TYPELESS;
    CHECK(!PreservesScarlettRequiredResourceCapabilities(depthArray, depthNative));
    depthNative = depthArray;
    depthNative.Flags = D3D12_RESOURCE_FLAG_NONE;
    CHECK(!PreservesScarlettRequiredResourceCapabilities(depthArray, depthNative));

    // The depth/stencil plane implementation also supports packed families.
    for (DXGI_FORMAT format : {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS}) {
        depthArray.Format = format;
        depthArray.Width = 1280;
        depthArray.Height = 720;
        depthArray.DepthOrArraySize = 1;
        depthNative = depthArray;
        depthNative.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        CHECK(PreservesScarlettRequiredResourceCapabilities(depthArray, depthNative));
        depthArray.SampleDesc.Count = 4u;
        depthNative.SampleDesc.Count = 4u;
        CHECK(!PreservesScarlettRequiredResourceCapabilities(depthArray, depthNative));
        depthArray.SampleDesc.Count = 1u;
    }

    // Depth/stencil and explicit UAV flags cannot be silently removed.
    requested.SampleDesc = {1u, 0u};
    requested.Format = DXGI_FORMAT_D32_FLOAT;
    requested.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    native = requested;
    native.Flags = D3D12_RESOURCE_FLAG_NONE;
    CHECK(!PreservesScarlettRequiredResourceCapabilities(requested, native));

    const auto buffer = test_fixtures::BufferDesc(256ull * 1024ull);
    native = buffer;
    native.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto explicitUav = native;
    calls = 0;
    auto retryBuffer = [&](const D3D12_RESOURCE_DESC& candidate, const D3D12_CLEAR_VALUE* value) {
        ++calls;
        CHECK(value == nullptr);
        CHECK(candidate.Flags == D3D12_RESOURCE_FLAG_NONE);
        CHECK(candidate.Width == buffer.Width);
        return S_OK;
    };
    CHECK(RetryScarlettOptionalResourceAttributes(
              E_INVALIDARG, explicitUav, native, nullptr, retryBuffer) == E_INVALIDARG);
    CHECK(calls == 0u && native.Flags == explicitUav.Flags);
    CHECK(!PreservesScarlettRequiredResourceCapabilities(explicitUav, buffer));

    // Synthetic buffer UAV can use existing range shadow/copy-back support.
    // Device loss and exhausted memory must not enter this attribute retry.
    CHECK(RetryScarlettOptionalResourceAttributes(
              DXGI_ERROR_DEVICE_REMOVED, buffer, native, nullptr, retryBuffer) == DXGI_ERROR_DEVICE_REMOVED);
    CHECK(RetryScarlettOptionalResourceAttributes(
              E_OUTOFMEMORY, buffer, native, nullptr, retryBuffer) == E_OUTOFMEMORY);
    CHECK(calls == 0u && native.Flags == explicitUav.Flags);
    CHECK(RetryScarlettOptionalResourceAttributes(
              E_INVALIDARG, buffer, native, nullptr, retryBuffer) == S_OK);
    CHECK(calls == 1u && native.Flags == D3D12_RESOURCE_FLAG_NONE);

    native = explicitUav;
    CHECK(RetryScarlettOptionalResourceAttributes(
              E_INVALIDARG, buffer, native, nullptr,
              [](const D3D12_RESOURCE_DESC&, const D3D12_CLEAR_VALUE*) { return E_OUTOFMEMORY; }) ==
          E_OUTOFMEMORY);
    CHECK(native.Flags == explicitUav.Flags);

    // A detached texture UAV has no general copy-back guarantee.
    requested.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    requested.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    native = requested;
    native.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(RetryScarlettOptionalResourceAttributes(
              E_INVALIDARG, requested, native, nullptr, retryBuffer) == E_INVALIDARG);
    CHECK(calls == 1u);
}

void TestPlacedResourcePolicyDelta() noexcept {
    GpuUploadHeadroomState h{};
    h.inPlaceAddressSupported = true;
    h.inPlaceFileMappingSupported = true;
    const auto eval = [&](const ScarlettResourcePlacementRequest& req) {
        return EvaluateScarlettResourcePlacementFromHeadroom(
            h, req, ScarlettInPlaceHeapMode::Auto, true, false);
    };
    ScarlettResourcePlacementRequest req{};
    req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    req.byteSize = 32ull * 1024ull * 1024ull;
    req.hasTitleAddress = true;
    req.isLongLivedPool = true;
    // Replay the old upload-only request construction and current 0x428
    // construction against the same policy/environment.
    const auto oldRequest = [](ScarlettResourcePlacementRequest r) {
        r.cpuWriteFrequent = true;
        r.uploadPathOnly = true;
        return r;
    };
    for (auto cat : {ScarlettPhysicalMappingCategory::Unknown,
                     ScarlettPhysicalMappingCategory::PrivateCommitted}) {
        req.xmem.mappingCategory = cat;
        CHECK(eval(oldRequest(req)).strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(eval(req).strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(eval(req).allowSyntheticUavFlag);
    }
    req.xmem.hasOriginalProtect = true;
    req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;
    for (auto cat : {ScarlettPhysicalMappingCategory::PrivateCommitted,
                     ScarlettPhysicalMappingCategory::StaticGraphicsSection}) {
        req.xmem.mappingCategory = cat;
        CHECK(eval(oldRequest(req)).strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(eval(req).strategy == ScarlettBackingStrategy::InPlaceZeroCopyL0);
        CHECK(!eval(req).allowSyntheticUavFlag);
    }
    req.xmem.mappingCategory = ScarlettPhysicalMappingCategory::PrivateCommitted;
    req.gpuWrite = true;
    req.flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(eval(oldRequest(req)).strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
    CHECK(eval(req).strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
    req.gpuWrite = false;
    req.flags = D3D12_RESOURCE_FLAG_NONE;
    req.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsNoAccess;
    CHECK(eval(oldRequest(req)).strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
    CHECK(eval(req).strategy != ScarlettBackingStrategy::InPlaceZeroCopyL0);
}

void TestInPlaceImportedBytes() noexcept {
    ScarlettInPlaceHeapTelemetry telemetry;
    telemetry.RecordCreated(65536ull, ScarlettInPlaceHeapSource::Address);
    telemetry.RecordCreated(131072ull, ScarlettInPlaceHeapSource::FileMapping);
    telemetry.RecordDestroyed(65536ull);
    auto snap = telemetry.Snapshot();
    CHECK(snap.inPlaceHeapBytes == 196608ull);
    CHECK(snap.inPlaceHeapLiveBytes == 131072ull);
    CHECK(snap.inPlaceHeapPeakBytes == 196608ull);
    telemetry.RecordDestroyed(131072ull);
    snap = telemetry.Snapshot();
    CHECK(snap.inPlaceHeapLiveBytes == 0ull);
    CHECK(snap.inPlaceHeapBytes == 196608ull);
    CHECK(snap.inPlaceHeapPeakBytes == 196608ull);
}

HMODULE TryLoadXMemModule(const std::wstring& explicitPath, std::wstring* outResolvedPath) {
    if (!explicitPath.empty()) {
        HMODULE mod = ::LoadLibraryW(explicitPath.c_str());
        if (mod && outResolvedPath) *outResolvedPath = explicitPath;
        return mod;
    }
    if (HMODULE existing = ::GetModuleHandleW(L"xmem.dll")) {
        if (outResolvedPath) *outResolvedPath = L"xmem.dll";
        return existing;
    }
    std::vector<std::wstring> candidates;
    wchar_t exeBuf[MAX_PATH]{};
    const DWORD exeLen = ::GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (exeLen > 0u && exeLen < MAX_PATH) {
        std::wstring exeDir(exeBuf, exeLen);
        const size_t slash = exeDir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            exeDir.resize(slash + 1u);
            candidates.push_back(exeDir + L"xmem.dll");
            candidates.push_back(exeDir + L"..\\bin\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\bin\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\xmem\\build\\xmem.dll");
            candidates.push_back(exeDir + L"..\\..\\..\\xmem\\build\\xmem.dll");
        }
    }
    candidates.push_back(L"xmem.dll");
    candidates.push_back(L"..\\bin\\xmem.dll");
    candidates.push_back(L"..\\..\\bin\\xmem.dll");
    candidates.push_back(L"..\\..\\xmem\\build\\xmem.dll");
    candidates.push_back(L"boxpcxs\\bin\\xmem.dll");
    candidates.push_back(L"boxpcxs\\xmem\\build\\xmem.dll");

    for (const auto& candidate : candidates) {
        if (HMODULE mod = ::LoadLibraryW(candidate.c_str())) {
            if (outResolvedPath) *outResolvedPath = candidate;
            return mod;
        }
    }
    return nullptr;
}

test_runner::CaseResult TestLiveXMemMetadata(const test_runner::CaseContext& ctx) {
    const int before = g_failures;
    const std::string& xmemUtf8 = ctx.options ? ctx.options->xmemPath : std::string{};
    const std::wstring xmemWide = test_runner::Utf8ToWide(xmemUtf8);
    std::wstring resolvedPath;
    HMODULE dll = TryLoadXMemModule(xmemWide, &resolvedPath);
    if (!dll) {
        if (!xmemUtf8.empty()) {
            return test_runner::CaseResult::Fail("failed to load explicit xmem.dll: " + xmemUtf8);
        }
        return test_runner::CaseResult::Skip("xmem.dll not found (pass --xmem <path> or --require-xmem)");
    }
    using AllocFn = void* (WINAPI*)(void*, SIZE_T, DWORD, ULONGLONG, DWORD);
    const auto allocate = reinterpret_cast<AllocFn>(GetProcAddress(dll, "XMemVirtualAlloc"));
    CHECK(allocate != nullptr);
    if (!allocate) return test_runner::CaseResult::Fail("XMemVirtualAlloc export missing");
    constexpr UINT64 page = 65536;
    auto* p = static_cast<unsigned char*>(allocate(nullptr, page * 2,
        MEM_RESERVE | MEM_COMMIT, 7ull, PAGE_READWRITE | kPageGraphicsReadOnly));
    CHECK(p != nullptr);
    if (!p) return test_runner::CaseResult::Fail("XMemVirtualAlloc returned null");
    auto meta = QueryScarlettXMemRegionMetadata(reinterpret_cast<UINT64>(p), page * 2);
    CHECK(meta.mappingCategory == ScarlettPhysicalMappingCategory::PrivateCommitted);
    CHECK(meta.mappingGeneration.has_value());
    CHECK(DecodeScarlettXMemSemantics(meta).gpuReadOnlyKnown);
    auto beyond = QueryScarlettXMemRegionMetadata(reinterpret_cast<UINT64>(p), page * 2 + 1);
    CHECK(beyond.mappingCategory == ScarlettPhysicalMappingCategory::ReservedOrUnmapped);
    CHECK(VirtualFree(p + page, page, MEM_DECOMMIT));
    auto hole = QueryScarlettXMemRegionMetadata(reinterpret_cast<UINT64>(p), page * 2);
    CHECK(hole.mappingCategory == ScarlettPhysicalMappingCategory::ReservedOrUnmapped);
    CHECK(VirtualFree(p, 0, MEM_RELEASE));

    // Real dynamic physical pool: placement may use its GPU bandwidth hint
    // even though importing its remappable backing is prohibited.
    using PhysicalAllocFn = BOOL (WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using PhysicalFreeFn = BOOL (WINAPI*)(ULONG_PTR, PULONG_PTR);
    using MapFn = void* (WINAPI*)(void*, ULONG_PTR, PULONG_PTR);
    const auto allocPhysical = reinterpret_cast<PhysicalAllocFn>(
        GetProcAddress(dll, "XMemAllocatePhysicalPages"));
    const auto freePhysical = reinterpret_cast<PhysicalFreeFn>(
        GetProcAddress(dll, "XMemFreePhysicalPages"));
    const auto map = reinterpret_cast<MapFn>(GetProcAddress(dll, "XMemMapPhysicalPages"));
    CHECK(allocPhysical && freePhysical && map);
    if (!allocPhysical || !freePhysical || !map) return test_runner::CaseResult::Fail("XMem physical page exports missing");
    ULONG_PTR gpuPfn = 0, cpuPfn = 0, gpuCount = 1, cpuCount = 1;
    const bool gpuAllocated = allocPhysical(kXMemFlagGpuOptimalBandwidthRequired, &gpuCount, &gpuPfn) && gpuCount == 1;
    const bool cpuAllocated = allocPhysical(kXMemFlagStandardBandwidthPreferred, &cpuCount, &cpuPfn) && cpuCount == 1;
    CHECK(gpuAllocated && cpuAllocated);
    auto* pool = static_cast<unsigned char*>(allocate(nullptr, page * 2,
        MEM_RESERVE | 0x20400000u, kXMemFlagCpu | kXMemFlagMappable, PAGE_READWRITE));
    CHECK(pool != nullptr);
    if (pool && gpuAllocated && cpuAllocated) {
        const auto va = reinterpret_cast<UINT64>(pool);
        CHECK(map(pool, 1, &gpuPfn) == pool);
        const auto gpu = QueryScarlettXMemRegionMetadata(va, page);
        CHECK(gpu.mappingCategory == ScarlettPhysicalMappingCategory::DynamicPhysicalPool);
        CHECK(gpu.hasPhysicalFlags && gpu.physicalFlags == kXMemFlagGpuOptimalBandwidthRequired);
        CHECK(gpu.mappingGeneration.has_value());
        const auto gpuSem = DecodeScarlettXMemSemantics(gpu);
        CHECK(gpuSem.isGpuOptimalBandwidth && gpuSem.inPlaceMappingForbidden);
        ScarlettResourcePlacementRequest req{};
        req.hasTitleAddress = true;
        req.byteSize = page;
        req.xmem = gpu;
        ScarlettPlacementEnvironment env{};
        env.inPlacePolicyEnabled = true;
        env.inPlaceAddressSupported = true;
        env.hasLiveBudget = true;
        const auto decision = DecideScarlettResourcePlacement(req, env);
        CHECK(decision.preferL1ForGpuOptimalBandwidth);
        CHECK(decision.strategy == ScarlettBackingStrategy::DefaultL1);
        const auto unmapped = QueryScarlettXMemRegionMetadata(va, page * 2);
        CHECK(unmapped.mappingCategory == ScarlettPhysicalMappingCategory::ReservedOrUnmapped);
        CHECK(map(pool + page, 1, &cpuPfn) == pool + page);
        const auto cpu = QueryScarlettXMemRegionMetadata(va + page, page);
        CHECK(cpu.mappingCategory == ScarlettPhysicalMappingCategory::DynamicPhysicalPool);
        CHECK(DecodeScarlettXMemSemantics(cpu).isStandardBandwidth);
        const auto mixed = QueryScarlettXMemRegionMetadata(va, page * 2);
        CHECK(mixed.mappingCategory == ScarlettPhysicalMappingCategory::ReservedOrUnmapped);
        CHECK(map(pool, 1, nullptr) == pool);
        CHECK(map(pool + page, 1, nullptr) == pool + page);
        CHECK(map(pool, 1, &cpuPfn) == pool);
        const auto remapped = QueryScarlettXMemRegionMetadata(va, page);
        CHECK(DecodeScarlettXMemSemantics(remapped).isStandardBandwidth);
        CHECK(remapped.mappingGeneration.has_value() &&
              remapped.mappingGeneration != gpu.mappingGeneration);
        // The OS can still report MEM_MAPPED/MEM_COMMIT after physical free.
        // Placement must use live physical identity, not just that OS view.
        CHECK(freePhysical(1, &cpuPfn));
        cpuPfn = 0;
        const auto freed = QueryScarlettXMemRegionMetadata(va, page);
        CHECK(freed.mappingCategory == ScarlettPhysicalMappingCategory::ReservedOrUnmapped);
        CHECK(map(pool, 1, nullptr) == pool);
    }
    if (pool) CHECK(VirtualFree(pool, 0, MEM_RELEASE));
    if (gpuAllocated) CHECK(freePhysical(1, &gpuPfn));
    if (cpuAllocated && cpuPfn) CHECK(freePhysical(1, &cpuPfn));

    // GPU-owned alias-pool reservation (0x2040_2000, 0x23, 0x2404):
    // must be recognized both while unmapped and after physical pages are mapped.
    auto* aliasPoolVa = static_cast<unsigned char*>(allocate(
        nullptr, page * 2, kXMemAliasPoolAllocType, kXMemAliasPoolFlags, kXMemAliasPoolProtect));
    CHECK(aliasPoolVa != nullptr);
    if (aliasPoolVa) {
        const auto apAddr = reinterpret_cast<UINT64>(aliasPoolVa);
        ScarlettXMemReservationInfo rinfo{};
        CHECK(QueryScarlettXMemReservationInfo(apAddr, rinfo));
        CHECK(rinfo.isGpuOwnedAliasPool);
        CHECK(rinfo.regionBase == apAddr);
        CHECK(rinfo.regionSize == page * 2);
        CHECK(rinfo.originalAllocType == kXMemAliasPoolAllocType);
        CHECK(rinfo.xmemFlags == kXMemAliasPoolFlags);
        CHECK(rinfo.originalProtect == kXMemAliasPoolProtect);
        const auto unmappedAp = QueryScarlettXMemRegionMetadata(apAddr, page);
        CHECK(unmappedAp.IsGpuOwnedAliasPoolReservation());
        CHECK(DecodeScarlettXMemSemantics(unmappedAp).isGpuOwnedAliasPool);

        ULONG_PTR apPfn = 0, apCount = 1;
        const bool apPhysOk = allocPhysical(kXMemFlagGpuOptimalBandwidthRequired, &apCount, &apPfn) && apCount == 1;
        CHECK(apPhysOk);
        if (apPhysOk) {
            CHECK(map(aliasPoolVa, 1, &apPfn) == aliasPoolVa);
            const auto mappedAp = QueryScarlettXMemRegionMetadata(apAddr, page);
            CHECK(mappedAp.IsGpuOwnedAliasPoolReservation());
            CHECK(mappedAp.regionBase == apAddr);
            CHECK(mappedAp.regionSize == page * 2);
            CHECK(mappedAp.hasOriginalAllocType && mappedAp.originalAllocType == kXMemAliasPoolAllocType);
            CHECK(mappedAp.hasXMemFlags && mappedAp.xmemFlags == kXMemAliasPoolFlags);
            CHECK(mappedAp.hasOriginalProtect && mappedAp.originalProtect == kXMemAliasPoolProtect);
            CHECK(map(aliasPoolVa, 1, nullptr) == aliasPoolVa);
            CHECK(freePhysical(1, &apPfn));
        }
        CHECK(VirtualFree(aliasPoolVa, 0, MEM_RELEASE));
    }
    std::puts("PASS: live dynamic XMem placement hints, mixed spans, holes, alias-pool and remap");
    // Keep the module loaded: mapped_identity caches exported function addresses.
    const int delta = g_failures - before;
    return delta == 0
        ? test_runner::CaseResult::Pass()
        : test_runner::CaseResult::Fail(std::to_string(delta) + " check failure(s)");
}

void TestReadOnlyNonInPlaceL0Routing() noexcept {
    ScarlettPlacementEnvironment rebarEnv{};
    rebarEnv.architecture.uma = false;
    rebarEnv.architecture.gpuUploadHeapSupported = true;
    rebarEnv.gpuUploadPolicyEnabled = true;
    rebarEnv.inPlacePolicyEnabled = true;
    rebarEnv.inPlaceAddressSupported = true;

    ScarlettPlacementEnvironment l0Env = rebarEnv;
    l0Env.gpuUploadPolicyEnabled = false;

    // Non-InPlace title-address buffers (including < 64 KiB PrivateCommitted and all
    // MEM_MAPPED XMem sections) MUST stay Transitionable (DefaultL1, never UPLOAD or
    // GPU_UPLOAD) so BuildComputeUavAliasPlan can always emit CopyBufferRegion into any
    // VA-aliased or physically-aliased destination.
    ScarlettResourcePlacementRequest smallRo{};
    smallRo.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    smallRo.byteSize = 16ull * 1024ull;
    smallRo.hasTitleAddress = true;
    smallRo.xmem.hasOriginalProtect = true;
    smallRo.xmem.originalProtect = PAGE_READWRITE | kPageGraphicsReadOnly;

    constexpr ScarlettPhysicalMappingCategory kTitleCategories[] = {
        ScarlettPhysicalMappingCategory::PrivateCommitted,
        ScarlettPhysicalMappingCategory::StaticGraphicsSection,
        ScarlettPhysicalMappingCategory::DynamicPhysicalPool,
        ScarlettPhysicalMappingCategory::AliasedPhysicalSection,
    };
    for (const auto cat : kTitleCategories) {
        ScarlettResourcePlacementRequest titleRo = smallRo;
        titleRo.xmem.mappingCategory = cat;
        titleRo.xmem.hasXMemFlags = true;
        titleRo.xmem.xmemFlags = kXMemFlagCpu | kXMemFlagMappable;
        const auto rebarDec = DecideScarlettResourcePlacement(titleRo, rebarEnv);
        CHECK(rebarDec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(rebarDec.placement.primary &&
              rebarDec.placement.primary->Type == D3D12_HEAP_TYPE_DEFAULT);
        CHECK(!rebarDec.allowSyntheticUavFlag);
        const auto l0Dec = DecideScarlettResourcePlacement(titleRo, l0Env);
        CHECK(l0Dec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(l0Dec.placement.primary &&
              l0Dec.placement.primary->Type == D3D12_HEAP_TYPE_DEFAULT);
        CHECK(!l0Dec.allowSyntheticUavFlag);
    }

    // Non-title-address upload-path buffers still route cleanly to GPU_UPLOAD BAR / SystemUploadHeap.
    ScarlettResourcePlacementRequest uploadOnly{};
    uploadOnly.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    uploadOnly.byteSize = 16ull * 1024ull;
    uploadOnly.uploadPathOnly = true;
    const auto barUp = DecideScarlettResourcePlacement(uploadOnly, rebarEnv);
    CHECK(barUp.strategy == ScarlettBackingStrategy::DiscreteGpuUploadBar);
    CHECK(barUp.placement.primary &&
          barUp.placement.primary->Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
    const auto sysUp = DecideScarlettResourcePlacement(uploadOnly, l0Env);
    CHECK(sysUp.strategy == ScarlettBackingStrategy::SystemUploadHeap);
    CHECK(sysUp.placement.primary &&
          sysUp.placement.primary->Type == D3D12_HEAP_TYPE_UPLOAD);
}

void TestGpuOwnedAliasPoolMetadataAndPlacement() noexcept {
    CHECK(IsGpuOwnedAliasPoolSignature(0x20402000u, 0x23ull, 0x2404u));
    CHECK(!IsGpuOwnedAliasPoolSignature(0x20402000u, 0x23ull, 0x2004u)); // pager pool (not WC)
    CHECK(!IsGpuOwnedAliasPoolSignature(0x20003000u, 0x283ull, 0x2404u)); // WC heap (committed)
    CHECK(!IsGpuOwnedAliasPoolSignature(0x20402000u, 0x27ull, 0x2404u)); // 32-bit graphics heap

    ScarlettXMemRegionMetadata meta{};
    meta.hasOriginalAllocType = true;
    meta.originalAllocType = kXMemAliasPoolAllocType;
    meta.hasXMemFlags = true;
    meta.xmemFlags = kXMemAliasPoolFlags;
    meta.hasOriginalProtect = true;
    meta.originalProtect = kXMemAliasPoolProtect;
    meta.regionBase = 0x100000000ull;
    meta.regionSize = 512ull * 1024ull * 1024ull;
    meta.mappingCategory = ScarlettPhysicalMappingCategory::DynamicPhysicalPool;
    CHECK(meta.IsGpuOwnedAliasPoolReservation());

    const auto sem = DecodeScarlettXMemSemantics(meta);
    CHECK(sem.isGpuOwnedAliasPool);
    CHECK(sem.inPlaceMappingForbidden);
    CHECK(!sem.inPlaceMappingEligible);
    CHECK(sem.gpuWriteAllowedKnown);
    CHECK(sem.cpuWriteCombine);

    ScarlettPlacementEnvironment pressuredEnv{};
    pressuredEnv.architecture.uma = false;
    pressuredEnv.architecture.gpuUploadHeapSupported = true;
    pressuredEnv.gpuUploadPolicyEnabled = true;
    pressuredEnv.inPlacePolicyEnabled = true;
    pressuredEnv.inPlaceAddressSupported = true;
    pressuredEnv.hasLiveBudget = true;

    // Pass-lifetime buffer inside GPU-owned alias pool must stay DEFAULT L1 (never
    // InPlace L0, never SharedNonLocalL0, never UPLOAD/GPU_UPLOAD, zero CPU tracking).
    ScarlettResourcePlacementRequest bufReq{};
    bufReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufReq.flags = D3D12_RESOURCE_FLAG_NONE;
    bufReq.byteSize = 32ull * 1024ull * 1024ull;
    bufReq.hasTitleAddress = true;
    bufReq.isLongLivedPool = true;
    bufReq.localVramUnderPressure = true;
    bufReq.localVramBudgetExhausted = true;
    bufReq.xmem = meta;
    const auto bufDec = DecideScarlettResourcePlacement(bufReq, pressuredEnv);
    CHECK(bufDec.strategy == ScarlettBackingStrategy::DefaultL1);
    CHECK(bufDec.isDefaultHeap);
    CHECK(bufDec.placement.primary && bufDec.placement.primary->Type == D3D12_HEAP_TYPE_DEFAULT);
    CHECK(bufDec.initialState == D3D12_RESOURCE_STATE_COMMON);
    CHECK(!bufDec.placement.trackCpuDirtyPages);
    CHECK(!bufDec.allowCpuReadback);
    CHECK(bufDec.allowSyntheticUavFlag);

    // Non-RT texture inside GPU-owned alias pool also stays DEFAULT L1 under pressure.
    ScarlettResourcePlacementRequest texReq{};
    texReq.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texReq.flags = D3D12_RESOURCE_FLAG_NONE;
    texReq.byteSize = 256ull * 1024ull;
    texReq.hasTitleAddress = true;
    texReq.localVramUnderPressure = true;
    texReq.xmem = meta;
    const auto texDec = DecideScarlettResourcePlacement(texReq, pressuredEnv);
    CHECK(texDec.strategy == ScarlettBackingStrategy::DefaultL1);
    CHECK(texDec.isDefaultHeap);
    CHECK(texDec.placement.primary && texDec.placement.primary->Type == D3D12_HEAP_TYPE_DEFAULT);
    CHECK(!texDec.allowCpuReadback);
}

Microsoft::WRL::ComPtr<ID3D12Device> TryCreateD3D12TestDevice() noexcept {
    HMODULE d3d12Mod = ::LoadLibraryW(L"d3d12.dll");
    if (!d3d12Mod) return {};
    using PfnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    const auto createDev = reinterpret_cast<PfnCreateDevice>(
        ::GetProcAddress(d3d12Mod, "D3D12CreateDevice"));
    if (!createDev) return {};

    Microsoft::WRL::ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(createDev(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
        return dev;
    }
    HMODULE dxgiMod = ::LoadLibraryW(L"dxgi.dll");
    if (!dxgiMod) return {};
    using PfnCreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto createFactory = reinterpret_cast<PfnCreateFactory>(
        ::GetProcAddress(dxgiMod, "CreateDXGIFactory1"));
    if (!createFactory) return {};
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    if (FAILED(createFactory(IID_PPV_ARGS(factory.GetAddressOf()))) || !factory) return {};
    Microsoft::WRL::ComPtr<IDXGIAdapter> warp;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf()))) || !warp) return {};
    if (SUCCEEDED(createDev(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
        return dev;
    }
    return {};
}

test_runner::CaseResult TestAliasPoolHeapGpuOracles(const test_runner::CaseContext&) {
    const int before = g_failures;
    auto device = TryCreateD3D12TestDevice();
    if (!device) {
        return test_runner::CaseResult::Skip("no D3D12 device available");
    }

    struct FakePfnTable {
        struct Entry {
            UINT64 va = 0ull;
            UINT64 firstPfn = 0ull;
            UINT64 bytes = 0ull;
        };
        static std::vector<Entry>& Entries() noexcept {
            static std::vector<Entry> s_entries;
            return s_entries;
        }
        static std::atomic<UINT64>& Gen() noexcept {
            static std::atomic<UINT64> s_gen{100ull};
            return s_gen;
        }
        static BOOL WINAPI QueryGen(UINT64* outGen) noexcept {
            if (!outGen) return FALSE;
            *outGen = Gen().load(std::memory_order_acquire);
            return TRUE;
        }
        static BOOL WINAPI QueryBatch(
            const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount,
            XMemCompatPhysicalLayoutSpan* outSpans, UINT32 maxSpans,
            XMemCompatPhysicalAliasSlice* outSlices, UINT32* requiredCount,
            UINT64* outMappingGen) noexcept {
            if (!queries || !outSlices || !requiredCount || !outMappingGen) return FALSE;
            std::vector<XMemCompatPhysicalLayoutSpan> built;
            std::vector<XMemCompatPhysicalAliasSlice> slices(queryCount);
            const auto& table = Entries();
            for (UINT32 i = 0u; i < queryCount; ++i) {
                const UINT32 first = static_cast<UINT32>(built.size());
                for (const auto& e : table) {
                    if (e.va == queries[i].startTitleVa) {
                        XMemCompatPhysicalLayoutSpan sp{};
                        sp.cpuVa = e.va;
                        sp.firstPfn = e.firstPfn;
                        sp.bytes = e.bytes;
                        built.push_back(sp);
                    }
                }
                slices[i] = XMemCompatPhysicalAliasSlice{
                    first, static_cast<UINT32>(built.size()) - first};
            }
            *requiredCount = static_cast<UINT32>(built.size());
            *outMappingGen = Gen().load(std::memory_order_acquire);
            if (!outSpans || maxSpans < built.size()) return FALSE;
            for (size_t i = 0u; i < built.size(); ++i) outSpans[i] = built[i];
            for (UINT32 i = 0u; i < queryCount; ++i) outSlices[i] = slices[i];
            return TRUE;
        }
    };

    auto makeTex = [](UINT64 w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags) noexcept {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1u;
        d.MipLevels = 1u;
        d.Format = fmt;
        d.SampleDesc = {1u, 0u};
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Flags = flags;
        return d;
    };
    auto makeBuf = [](UINT64 bytes) noexcept {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = 1u;
        d.DepthOrArraySize = 1u;
        d.MipLevels = 1u;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc = {1u, 0u};
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return d;
    };

    const D3D12_RESOURCE_DESC rtDesc = makeTex(1024ull, 1024u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const D3D12_RESOURCE_DESC dsDesc = makeTex(1024ull, 1024u, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    const D3D12_RESOURCE_DESC nonRtSmallDesc = makeTex(256ull, 128u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS); // 128 KiB (<= 512 KiB!)
    const D3D12_RESOURCE_DESC nonRtRoDesc = makeTex(512ull, 512u, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
    const D3D12_RESOURCE_DESC bufLargeDesc = makeBuf(2ull * 1024ull * 1024ull);
    const D3D12_RESOURCE_DESC bufSmallDesc = makeBuf(196608ull); // 192 KiB

    D3D12_CLEAR_VALUE rtClear{};
    rtClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_CLEAR_VALUE dsClear{};
    dsClear.Format = DXGI_FORMAT_D32_FLOAT;
    dsClear.DepthStencil.Depth = 1.0f;

    constexpr UINT64 kPool1Base = 0x100000000ull;
    constexpr UINT64 kPool1Size = 256ull * 1024ull * 1024ull;
    constexpr UINT64 kVaRtA      = kPool1Base + 0x00000000ull; // PFNs [1000..2024) 4 MiB
    constexpr UINT64 kVaRtB      = kPool1Base + 0x01000000ull; // PFNs [1000..1512) 2 MiB (shares A, disjoint from C & Buf2)
    constexpr UINT64 kVaDsC      = kPool1Base + 0x02000000ull; // PFNs [1512..2024) 2 MiB (shares A, disjoint from B & Buf1)
    constexpr UINT64 kVaSmallTex = kPool1Base + 0x03000000ull; // PFNs [1000..1032) 128 KiB (<= 512 KiB, non-RT!)
    constexpr UINT64 kVaRoTex    = kPool1Base + 0x04000000ull; // PFNs [1000..1256) 1 MiB (Flags=NONE non-RT!)
    constexpr UINT64 kVaBuf1     = kPool1Base + 0x05000000ull; // PFNs [1000..1512) 2 MiB buffer (shares A/B, disjoint from C/Buf2)
    constexpr UINT64 kVaBuf2     = kPool1Base + 0x06000000ull; // PFNs [1512..1560) 192 KiB buffer (shares A/C, disjoint from B/Buf1)
    constexpr UINT64 kVaSameVaF  = kPool1Base + 0x07000000ull; // Same-VA pair: RT wins, UAV rejected!
    constexpr UINT64 kVaLateTex  = kPool1Base + 0x08000000ull; // Late texture after layout build
    constexpr UINT64 kVaLateBuf  = kPool1Base + 0x09000000ull; // Late buffer after layout build

    FakePfnTable::Gen().store(100ull, std::memory_order_release);
    FakePfnTable::Entries() = {
        {kVaRtA,      1000ull, 4ull * 1024ull * 1024ull},
        {kVaRtB,      1000ull, 2ull * 1024ull * 1024ull},
        {kVaDsC,      1512ull, 2ull * 1024ull * 1024ull},
        {kVaSmallTex, 1000ull, 128ull * 1024ull},
        {kVaRoTex,    1000ull, 1ull * 1024ull * 1024ull},
        {kVaBuf1,     1000ull, 2ull * 1024ull * 1024ull},
        {kVaBuf2,     1512ull, 196608ull},
        {kVaSameVaF,  1000ull, 4ull * 1024ull * 1024ull},
    };

    ScarlettAliasPoolHeap::Config poolCfg{};
    poolCfg.physicalLayoutProvider = {&FakePfnTable::QueryBatch, &FakePfnTable::QueryGen};
    auto pool = std::make_shared<ScarlettAliasPoolHeap>(poolCfg);
    ScarlettAliasPoolHeap::RegisterPrimaryInstance(pool);

    std::atomic<uint32_t> heapCallbackCount{0u};
    ScarlettAliasPoolHeap::BudgetHooks hooks{};
    hooks.allowShare = true;
    hooks.ctx = &heapCallbackCount;
    hooks.onHeapCreated = +[](void* c, ID3D12Heap*) noexcept -> HRESULT {
        static_cast<std::atomic<uint32_t>*>(c)->fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    };

    const uint64_t idA      = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaRtA, 4ull << 20u, rtDesc, rtDesc.Format);
    const uint64_t idB      = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaRtB, 4ull << 20u, rtDesc, rtDesc.Format);
    const uint64_t idC      = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaDsC, 4ull << 20u, dsDesc, dsDesc.Format);
    const uint64_t idSmall  = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaSmallTex, 128ull << 10u, nonRtSmallDesc, nonRtSmallDesc.Format);
    const uint64_t idRoTex  = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaRoTex, 1ull << 20u, nonRtRoDesc, nonRtRoDesc.Format);
    const uint64_t idBuf1   = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaBuf1, 2ull << 20u, bufLargeDesc, DXGI_FORMAT_UNKNOWN);
    const uint64_t idBuf2   = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaBuf2, 196608ull, bufSmallDesc, DXGI_FORMAT_UNKNOWN);
    const uint64_t idFRt    = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaSameVaF, 4ull << 20u, rtDesc, rtDesc.Format);
    const uint64_t idFUav   = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaSameVaF, 4ull << 20u, nonRtSmallDesc, nonRtSmallDesc.Format);
    CHECK(idA && idB && idC && idSmall && idRoTex && idBuf1 && idBuf2 && idFRt && idFUav);

    // 1. Verify BudgetHooks::allowShare == false declines cleanly without creating heaps.
    {
        ScarlettAliasPoolHeap::BudgetHooks disabledHooks{};
        disabledHooks.allowShare = false;
        Microsoft::WRL::ComPtr<ID3D12Heap> hSkip;
        UINT64 offSkip = 0ull, ownSkip = 0ull;
        CHECK(!pool->TryAcquirePlacement(*device.Get(), idA, rtDesc, rtDesc.Format, disabledHooks, hSkip, offSkip, ownSkip));
        CHECK(pool->SnapshotStats().liveHeapCount == 0ull);
    }

    // 2. Secondary same-VA view rejected cleanly.
    {
        Microsoft::WRL::ComPtr<ID3D12Heap> hRej;
        UINT64 offRej = 0ull, ownRej = 0ull;
        CHECK(!pool->TryAcquirePlacement(*device.Get(), idFUav, nonRtSmallDesc, nonRtSmallDesc.Format, hooks, hRej, offRej, ownRej));
        CHECK(pool->SnapshotStats().sameVaRejectedCount == 1ull);
    }

    // 3. Place ALL 8 primary members (RT/DS + <=512 KiB non-RT + RO tex + buffers).
    auto placeMember = [&](uint64_t cid, const D3D12_RESOURCE_DESC& d, const D3D12_CLEAR_VALUE* cv,
                           Microsoft::WRL::ComPtr<ID3D12Heap>& outH, UINT64& outOff, UINT64& outOwn,
                           uint64_t& outSid, Microsoft::WRL::ComPtr<ID3D12Resource>& outRes) -> bool {
        if (!pool->TryAcquirePlacement(*device.Get(), cid, d, d.Format, hooks, outH, outOff, outOwn, &outSid) || !outH) {
            return false;
        }
        const HRESULT hr = CreatePlacedResourcePreferPackedHdrCast(
            *device.Get(), *outH.Get(), outOff, d, D3D12_RESOURCE_STATE_COMMON,
            d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? nullptr : cv,
            d.Format, IID_PPV_ARGS(outRes.GetAddressOf()));
        if (FAILED(hr) || !outRes) return false;
        return ScarlettAliasPoolHeap::AttachPlacedMetadata(outRes.Get(), outH.Get(), outSid, outOff);
    };

    Microsoft::WRL::ComPtr<ID3D12Heap> hA, hB, hC, hSmall, hRo, hBuf1, hBuf2, hFRt;
    UINT64 offA = 0, ownA = 0, offB = 0, ownB = 0, offC = 0, ownC = 0;
    UINT64 offSmall = 0, ownSmall = 0, offRo = 0, ownRo = 0;
    UINT64 offBuf1 = 0, ownBuf1 = 0, offBuf2 = 0, ownBuf2 = 0, offFRt = 0, ownFRt = 0;
    uint64_t sidA = 0, sidB = 0, sidC = 0, sidSmall = 0, sidRo = 0, sidBuf1 = 0, sidBuf2 = 0, sidFRt = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resA, resB, resC, resSmall, resRo, resBuf1, resBuf2, resFRt;

    CHECK(placeMember(idA, rtDesc, &rtClear, hA, offA, ownA, sidA, resA));
    // Unrelated global mappingGen bumps (100 -> 101 -> 102) MUST NOT evict or rebuild Layout!
    FakePfnTable::Gen().store(101ull, std::memory_order_release);
    CHECK(placeMember(idB, rtDesc, &rtClear, hB, offB, ownB, sidB, resB));
    CHECK(placeMember(idC, dsDesc, &dsClear, hC, offC, ownC, sidC, resC));
    FakePfnTable::Gen().store(102ull, std::memory_order_release);
    CHECK(placeMember(idSmall, nonRtSmallDesc, nullptr, hSmall, offSmall, ownSmall, sidSmall, resSmall));
    CHECK(placeMember(idRoTex, nonRtRoDesc, nullptr, hRo, offRo, ownRo, sidRo, resRo));
    CHECK(placeMember(idBuf1, bufLargeDesc, nullptr, hBuf1, offBuf1, ownBuf1, sidBuf1, resBuf1));
    CHECK(placeMember(idBuf2, bufSmallDesc, nullptr, hBuf2, offBuf2, ownBuf2, sidBuf2, resBuf2));
    CHECK(placeMember(idFRt, rtDesc, &rtClear, hFRt, offFRt, ownFRt, sidFRt, resFRt));

    // PFN-disjoint pairs sharing a heap MUST NOT overlap in heap offset!
    if (hB.Get() == hC.Get()) {
        CHECK(offB + ownB <= offC || offC + ownC <= offB);
    }
    if (hBuf1.Get() == hBuf2.Get()) {
        CHECK(offBuf1 + ownBuf1 <= offBuf2 || offBuf2 + ownBuf2 <= offBuf1);
    }
    if (hB.Get() == hBuf2.Get()) {
        CHECK(offB + ownB <= offBuf2 || offBuf2 + ownBuf2 <= offB);
    }

    // Backing-topology contract on placed textures and buffers (native private-data API):
    AliasBackingTopologyInfo buf1Topo{};
    CHECK(ScarlettResource::TryGetNativeAliasBackingTopology(resBuf1.Get(), buf1Topo));
    CHECK(buf1Topo.topology == AliasBackingTopology::AliasPoolGpuOwned);
    CHECK(buf1Topo.physicalStorageId == sidBuf1 && sidBuf1 != 0ull);
    CHECK(buf1Topo.aliasTopologyGen == 1ull);
    CHECK(buf1Topo.aliasHeapOffset == offBuf1);
    CHECK(ScarlettResource::IsNativeAliasedPoolResource(resBuf1.Get()));
    AliasBackingTopologyInfo buf2Topo{};
    CHECK(ScarlettResource::TryGetNativeAliasBackingTopology(resBuf2.Get(), buf2Topo));
    CHECK(buf2Topo.topology == AliasBackingTopology::AliasPoolGpuOwned);
    CHECK(buf2Topo.physicalStorageId == sidBuf2 && sidBuf2 != 0ull);
    CHECK(buf2Topo.aliasHeapOffset == offBuf2);
    CHECK(buf1Topo.SharesPhysicalBackingWith(buf1Topo, 0ull, 0ull));
    if (sidBuf1 == sidBuf2 && offBuf1 != offBuf2) {
        // Distinct offsets in the same alias heap MUST NOT report identical backing.
        CHECK(!buf1Topo.SharesPhysicalBackingWith(buf2Topo, 0ull, 0ull));
    }
    const AliasBackingTopologyInfo shiftedBase{
        AliasBackingTopology::AliasPoolGpuOwned, sidBuf1, 1ull, 0ull};
    const AliasBackingTopologyInfo shiftedSub{
        AliasBackingTopology::AliasPoolGpuOwned, sidBuf1, 1ull, 4096ull};
    CHECK(shiftedBase.SharesPhysicalBackingWith(shiftedSub, 4096ull, 0ull));
    CHECK(!shiftedBase.SharesPhysicalBackingWith(shiftedSub, 0ull, 0ull));
    // Verify topology transition & gen bump on a standalone native buffer.
    {
        D3D12_HEAP_PROPERTIES defHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        Microsoft::WRL::ComPtr<ID3D12Resource> standaloneBuf;
        if (SUCCEEDED(device->CreateCommittedResource(
                &defHeap, D3D12_HEAP_FLAG_NONE, &bufSmallDesc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(standaloneBuf.GetAddressOf()))) && standaloneBuf) {
            const uint64_t sid0 = ScarlettResource::AllocatePhysicalStorageId();
            CHECK(ScarlettResource::SetNativeAliasBackingTopology(
                standaloneBuf.Get(),
                AliasBackingTopologyInfo{AliasBackingTopology::SinglePhysicalBacking, sid0, 1ull}));
            AliasBackingTopologyInfo t0{};
            CHECK(ScarlettResource::TryGetNativeAliasBackingTopology(standaloneBuf.Get(), t0));
            CHECK(t0.topology == AliasBackingTopology::SinglePhysicalBacking);
            CHECK(t0.physicalStorageId == sid0);
            CHECK(t0.aliasTopologyGen == 1ull);
            CHECK(t0.aliasHeapOffset == 0ull);
            CHECK(!t0.SharesPhysicalBackingWith(buf1Topo, 0ull, 0ull));
            CHECK(ScarlettResource::SetNativeAliasBackingTopology(
                standaloneBuf.Get(),
                AliasBackingTopologyInfo{
                    AliasBackingTopology::MultiReplicaShared, sid0, t0.aliasTopologyGen + 1ull}));
            AliasBackingTopologyInfo t1{};
            CHECK(ScarlettResource::TryGetNativeAliasBackingTopology(standaloneBuf.Get(), t1));
            CHECK(t1.topology == AliasBackingTopology::MultiReplicaShared);
            CHECK(t1.physicalStorageId == sid0);
            CHECK(t1.aliasTopologyGen == 2ull);
            CHECK(t1.aliasHeapOffset == 0ull);
        }
    }

    // Verify D3D12_RESOURCE_BARRIER_TYPE_ALIASING(nullptr -> buf) records cleanly on a real command list.
    {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd;
        if (SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) &&
            SUCCEEDED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(cmd.GetAddressOf())))) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            b.Aliasing.pResourceBefore = nullptr;
            b.Aliasing.pResourceAfter = resBuf1.Get();
            cmd->ResourceBarrier(1u, &b);
            b.Aliasing.pResourceAfter = resBuf2.Get();
            cmd->ResourceBarrier(1u, &b);
            CHECK(SUCCEEDED(cmd->Close()));
        }
    }

    // 4. Incremental Late Placement (both texture and buffer) packs into existing Layout (0 extra heaps!).
    FakePfnTable::Entries().push_back({kVaLateTex, 1000ull, 128ull * 1024ull});
    FakePfnTable::Entries().push_back({kVaLateBuf, 1000ull, 196608ull});
    const uint64_t idLateTex = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaLateTex, 128ull << 10u, nonRtSmallDesc, nonRtSmallDesc.Format);
    const uint64_t idLateBuf = pool->RegisterCandidate(kPool1Base, kPool1Size, kVaLateBuf, 196608ull, bufSmallDesc, DXGI_FORMAT_UNKNOWN);
    Microsoft::WRL::ComPtr<ID3D12Heap> hLateTex, hLateBuf;
    UINT64 offLT = 0, ownLT = 0, offLB = 0, ownLB = 0;
    uint64_t sidLT = 0, sidLB = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resLateTex, resLateBuf;
    CHECK(placeMember(idLateTex, nonRtSmallDesc, nullptr, hLateTex, offLT, ownLT, sidLT, resLateTex));
    CHECK(placeMember(idLateBuf, bufSmallDesc, nullptr, hLateBuf, offLB, ownLB, sidLB, resLateBuf));

    const auto midStats = pool->SnapshotStats();
    CHECK(midStats.layoutsBuilt == 1ull);
    CHECK(midStats.placedCount == 10ull);
    CHECK(midStats.placedTextures == 7ull);
    CHECK(midStats.placedBuffers == 3ull);
    CHECK(midStats.latePlacedCount == 2ull);
    CHECK(midStats.liveHeapBytes < midStats.cumulativeOwnBytes);
    CHECK(heapCallbackCount.load(std::memory_order_relaxed) == midStats.liveHeapCount);

    // Release temporary heap handles (placed resources own parent heaps via SetPrivateDataInterface).
    hA.Reset(); hB.Reset(); hC.Reset(); hSmall.Reset(); hRo.Reset();
    hBuf1.Reset(); hBuf2.Reset(); hFRt.Reset(); hLateTex.Reset(); hLateBuf.Reset();
    const UINT64 heapsBeforeRemap = pool->SnapshotStats().liveHeapCount;
    CHECK(heapsBeforeRemap >= 1ull);

    // 5. Same-region Pool Remap detection + old-heap retention until old placed resources die!
    FakePfnTable::Entries() = {
        {kPool1Base + 0x0A000000ull, 9000ull, 4ull * 1024ull * 1024ull},
        {kPool1Base + 0x0B000000ull, 9000ull, 2ull * 1024ull * 1024ull},
    };
    FakePfnTable::Gen().store(200ull, std::memory_order_release);
    const uint64_t idR1 = pool->RegisterCandidate(kPool1Base, kPool1Size, kPool1Base + 0x0A000000ull, 4ull << 20u, rtDesc, rtDesc.Format);
    const uint64_t idR2 = pool->RegisterCandidate(kPool1Base, kPool1Size, kPool1Base + 0x0B000000ull, 2ull << 20u, bufLargeDesc, DXGI_FORMAT_UNKNOWN);
    Microsoft::WRL::ComPtr<ID3D12Heap> hR1, hR2;
    UINT64 offR1 = 0, ownR1 = 0, offR2 = 0, ownR2 = 0;
    uint64_t sidR1 = 0, sidR2 = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resR1, resR2;
    CHECK(placeMember(idR1, rtDesc, &rtClear, hR1, offR1, ownR1, sidR1, resR1));
    CHECK(placeMember(idR2, bufLargeDesc, nullptr, hR2, offR2, ownR2, sidR2, resR2));
    hR1.Reset(); hR2.Reset();
    const auto remapStats = pool->SnapshotStats();
    CHECK(remapStats.currentPlacementGen == 2ull);
    CHECK(remapStats.poolResets == 1ull);
    CHECK(remapStats.layoutsBuilt == 2ull);
    CHECK(remapStats.liveHeapCount > heapsBeforeRemap); // Old + new heaps both alive while old resources exist!

    // Destroying ALL gen-1 placed resources MUST retire gen-1 heaps immediately while keeping gen-2 alive.
    resA.Reset(); resB.Reset(); resC.Reset(); resSmall.Reset(); resRo.Reset();
    resBuf1.Reset(); resBuf2.Reset(); resFRt.Reset(); resLateTex.Reset(); resLateBuf.Reset();
    const auto afterGen1Drop = pool->SnapshotStats();
    CHECK(afterGen1Drop.liveHeapCount >= 1ull && afterGen1Drop.liveHeapCount < remapStats.liveHeapCount);

    // 6. New reservation range bumps placementGen and drops obsolete layouts automatically.
    constexpr UINT64 kPool2Base = 0x200000000ull;
    constexpr UINT64 kPool2Size = 128ull * 1024ull * 1024ull;
    FakePfnTable::Entries() = {
        {kPool2Base + 0x00000000ull, 30000ull, 4ull * 1024ull * 1024ull},
        {kPool2Base + 0x01000000ull, 30000ull, 2ull * 1024ull * 1024ull},
    };
    FakePfnTable::Gen().store(300ull, std::memory_order_release);
    const uint64_t idN1 = pool->RegisterCandidate(kPool2Base, kPool2Size, kPool2Base, 4ull << 20u, rtDesc, rtDesc.Format);
    const uint64_t idN2 = pool->RegisterCandidate(kPool2Base, kPool2Size, kPool2Base + 0x01000000ull, 2ull << 20u, bufLargeDesc, DXGI_FORMAT_UNKNOWN);
    CHECK(pool->SnapshotStats().currentPlacementGen == 3ull);
    CHECK(pool->SnapshotStats().poolResets == 2ull);
    Microsoft::WRL::ComPtr<ID3D12Heap> hN1, hN2;
    UINT64 offN1 = 0, ownN1 = 0, offN2 = 0, ownN2 = 0;
    uint64_t sidN1 = 0, sidN2 = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resN1, resN2;
    CHECK(placeMember(idN1, rtDesc, &rtClear, hN1, offN1, ownN1, sidN1, resN1));
    CHECK(placeMember(idN2, bufLargeDesc, nullptr, hN2, offN2, ownN2, sidN2, resN2));
    hN1.Reset(); hN2.Reset();

    // Release gen-2 and gen-3 placed resources -> ZERO leaked heaps!
    resR1.Reset(); resR2.Reset();
    resN1.Reset(); resN2.Reset();
    CHECK(pool->SnapshotStats().liveHeapCount == 0ull);
    CHECK(pool->SnapshotStats().liveHeapBytes == 0ull);

    // 7. Tier-1 3-heap split verification (RT/DS + non-RT tex + buffer get 3 separate heaps).
    {
        ScarlettAliasPoolHeap::Config t1Cfg{};
        t1Cfg.physicalLayoutProvider = {&FakePfnTable::QueryBatch, &FakePfnTable::QueryGen};
        t1Cfg.maxResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_1;
        auto t1Pool = std::make_shared<ScarlettAliasPoolHeap>(t1Cfg);
        constexpr UINT64 kT1Base = 0x300000000ull;
        constexpr UINT64 kT1Size = 64ull * 1024ull * 1024ull;
        FakePfnTable::Entries() = {
            {kT1Base + 0x00000000ull, 40000ull, 4ull * 1024ull * 1024ull},
            {kT1Base + 0x01000000ull, 40000ull, 128ull * 1024ull},
            {kT1Base + 0x02000000ull, 40000ull, 2ull * 1024ull * 1024ull},
        };
        const uint64_t t1Rt  = t1Pool->RegisterCandidate(kT1Base, kT1Size, kT1Base + 0x00000000ull, 4ull << 20u, rtDesc, rtDesc.Format);
        const uint64_t t1Tex = t1Pool->RegisterCandidate(kT1Base, kT1Size, kT1Base + 0x01000000ull, 128ull << 10u, nonRtSmallDesc, nonRtSmallDesc.Format);
        const uint64_t t1Buf = t1Pool->RegisterCandidate(kT1Base, kT1Size, kT1Base + 0x02000000ull, 2ull << 20u, bufLargeDesc, DXGI_FORMAT_UNKNOWN);
        Microsoft::WRL::ComPtr<ID3D12Heap> h1, h2, h3;
        UINT64 o1 = 0, w1 = 0, o2 = 0, w2 = 0, o3 = 0, w3 = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> r1, r2, r3;
        CHECK(t1Pool->TryAcquirePlacement(*device.Get(), t1Rt, rtDesc, rtDesc.Format, h1, o1, w1) && h1);
        CHECK(SUCCEEDED(device->CreatePlacedResource(h1.Get(), o1, &rtDesc, D3D12_RESOURCE_STATE_COMMON, &rtClear, IID_PPV_ARGS(r1.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(r1.Get(), h1.Get()));
        CHECK(t1Pool->TryAcquirePlacement(*device.Get(), t1Tex, nonRtSmallDesc, nonRtSmallDesc.Format, h2, o2, w2) && h2);
        CHECK(SUCCEEDED(device->CreatePlacedResource(h2.Get(), o2, &nonRtSmallDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(r2.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(r2.Get(), h2.Get()));
        CHECK(t1Pool->TryAcquirePlacement(*device.Get(), t1Buf, bufLargeDesc, DXGI_FORMAT_UNKNOWN, h3, o3, w3) && h3);
        CHECK(SUCCEEDED(device->CreatePlacedResource(h3.Get(), o3, &bufLargeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(r3.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(r3.Get(), h3.Get()));
        CHECK(h1.Get() != h2.Get() && h1.Get() != h3.Get() && h2.Get() != h3.Get());
        CHECK(t1Pool->SnapshotStats().liveHeapCount == 3ull);
        h1.Reset(); h2.Reset(); h3.Reset();
        r1.Reset(); r2.Reset(); r3.Reset();
        CHECK(t1Pool->SnapshotStats().liveHeapCount == 0ull);
        CHECK(t1Pool->SnapshotStats().liveHeapBytes == 0ull);
    }

    // 8. Verify [pc_compat][alias_pool_telemetry] formatting for telemetry.txt.
    std::string telLine;
    ScarlettAliasPoolHeap::AppendAliasPoolTelemetryLine(telLine);
    CHECK(telLine.find("[pc_compat][alias_pool_telemetry]") == 0u);
    CHECK(telLine.find("gen=3") != std::string::npos);
    CHECK(telLine.find("resets=2") != std::string::npos);

    FakePfnTable::Entries().clear();
    std::puts("PASS: P0-M1 ScarlettAliasPoolHeap GPU oracles (PFN packing, buffers, late, remap, Tier-1, topology)");
    const int delta = g_failures - before;
    return delta == 0
        ? test_runner::CaseResult::Pass()
        : test_runner::CaseResult::Fail(std::to_string(delta) + " check failure(s)");
}

test_runner::CaseResult TestAliasPoolStep2Regressions(const test_runner::CaseContext& ctx) {
    using namespace pc_compat;
    const int before = g_failures;

    auto device = TryCreateD3D12TestDevice();
    if (!device) {
        if (ctx.requireGpu) {
            return test_runner::CaseResult::Fail("TryCreateD3D12TestDevice failed with --require-gpu");
        }
        return test_runner::CaseResult::Skip("D3D12 device unavailable");
    }

    auto makeBuf = [](UINT64 bytes) noexcept {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = 1u;
        d.DepthOrArraySize = 1u;
        d.MipLevels = 1u;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc = {1u, 0u};
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return d;
    };

    // 1. M1-2: Sub-4 KiB byte-disjoint allocations sharing a 4 KiB page MUST conflict
    //    via page-aligned VA clustering (never falsely overlapping in the alias heap),
    //    and unaligned spans crossing a 4 KiB page boundary MUST include the tail PFN.
    struct Step2FakePfn {
        struct Entry {
            UINT64 va = 0ull;
            UINT64 firstPfn = 0ull;
            UINT64 bytes = 0ull;
        };
        static std::vector<Entry>& Entries() noexcept {
            static std::vector<Entry> s_entries;
            return s_entries;
        }
        static BOOL WINAPI QueryGen(UINT64* outGen) noexcept {
            if (!outGen) return FALSE;
            *outGen = 777ull;
            return TRUE;
        }
        static BOOL WINAPI QueryBatch(
            const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount,
            XMemCompatPhysicalLayoutSpan* outSpans, UINT32 maxSpans,
            XMemCompatPhysicalAliasSlice* outSlices, UINT32* requiredCount,
            UINT64* outMappingGen) noexcept {
            if (!queries || !outSlices || !requiredCount || !outMappingGen) return FALSE;
            std::vector<XMemCompatPhysicalLayoutSpan> built;
            std::vector<XMemCompatPhysicalAliasSlice> slices(queryCount);
            for (UINT32 i = 0u; i < queryCount; ++i) {
                const UINT32 first = static_cast<UINT32>(built.size());
                for (const auto& e : Entries()) {
                    if (e.va == queries[i].startTitleVa) {
                        XMemCompatPhysicalLayoutSpan sp{};
                        sp.cpuVa = e.va;
                        sp.firstPfn = e.firstPfn;
                        sp.bytes = e.bytes;
                        built.push_back(sp);
                    }
                }
                slices[i] = {first, static_cast<UINT32>(built.size() - first)};
            }
            *requiredCount = static_cast<UINT32>(built.size());
            *outMappingGen = 777ull;
            if (!outSpans || maxSpans < built.size()) return FALSE;
            for (size_t i = 0u; i < built.size(); ++i) outSpans[i] = built[i];
            for (UINT32 i = 0u; i < queryCount; ++i) outSlices[i] = slices[i];
            return TRUE;
        }
    };

    constexpr UINT64 kBase = 0x400000000ull;
    constexpr UINT64 kSize = 64ull * 1024ull * 1024ull;
    // Two byte-disjoint 2 KiB buffers in the SAME 4 KiB page (same PFN 50000):
    constexpr UINT64 kSubPageA = kBase + 0x00000ull;
    constexpr UINT64 kSubPageB = kBase + 0x00800ull;
    // Unaligned 4 KiB buffer crossing page boundary (cpuVa + 0x800, covers PFN 50010 & 50011):
    constexpr UINT64 kUnalignedA = kBase + 0x10800ull;
    // Separate 64 KiB-aligned buffer sharing ONLY the tail PFN 50011:
    constexpr UINT64 kTailPeerB = kBase + 0x20000ull;
    // Distinct PFN peer to anchor the sub-page winner:
    constexpr UINT64 kOtherAnchor = kBase + 0x30000ull;

    Step2FakePfn::Entries() = {
        {kSubPageA,    50000ull, 2048ull},
        {kSubPageB,    50000ull, 2048ull},
        {kUnalignedA,  50010ull, 4096ull},
        {kTailPeerB,   50011ull, 4096ull},
        {kOtherAnchor, 50000ull, 4096ull},
    };
    ScarlettAliasPoolHeap::Config cfg{};
    cfg.physicalLayoutProvider = {&Step2FakePfn::QueryBatch, &Step2FakePfn::QueryGen};
    auto pool = std::make_shared<ScarlettAliasPoolHeap>(cfg);
    const D3D12_RESOURCE_DESC smallBuf = makeBuf(2048ull);
    const D3D12_RESOURCE_DESC pageBuf = makeBuf(4096ull);
    const uint64_t idSubA = pool->RegisterCandidate(kBase, kSize, kSubPageA, 2048ull, smallBuf, DXGI_FORMAT_UNKNOWN);
    const uint64_t idSubB = pool->RegisterCandidate(kBase, kSize, kSubPageB, 2048ull, smallBuf, DXGI_FORMAT_UNKNOWN);
    const uint64_t idUnA  = pool->RegisterCandidate(kBase, kSize, kUnalignedA, 4096ull, pageBuf, DXGI_FORMAT_UNKNOWN);
    const uint64_t idTail = pool->RegisterCandidate(kBase, kSize, kTailPeerB, 4096ull, pageBuf, DXGI_FORMAT_UNKNOWN);
    const uint64_t idAnch = pool->RegisterCandidate(kBase, kSize, kOtherAnchor, 4096ull, pageBuf, DXGI_FORMAT_UNKNOWN);
    CHECK(idSubA && idSubB && idUnA && idTail && idAnch);

    // Sub-page pair [0x0000..0x0800) vs [0x0800..0x1000) shares one 4 KiB page -> idSubA (older id) rejected!
    Microsoft::WRL::ComPtr<ID3D12Heap> hSubA, hSubB, hUnA, hTail, hAnch;
    UINT64 oSubA = 0, wSubA = 0, oSubB = 0, wSubB = 0, oUnA = 0, wUnA = 0, oTail = 0, wTail = 0, oAnch = 0, wAnch = 0;
    CHECK(!pool->TryAcquirePlacement(*device.Get(), idSubA, smallBuf, DXGI_FORMAT_UNKNOWN, hSubA, oSubA, wSubA));
    CHECK(pool->SnapshotStats().sameVaRejectedCount == 1ull);
    // Primary winner idSubB places cleanly and shares heap offset with idAnch (PFN 50000).
    CHECK(pool->TryAcquirePlacement(*device.Get(), idSubB, smallBuf, DXGI_FORMAT_UNKNOWN, hSubB, oSubB, wSubB) && hSubB);
    CHECK(pool->TryAcquirePlacement(*device.Get(), idAnch, pageBuf, DXGI_FORMAT_UNKNOWN, hAnch, oAnch, wAnch) && hAnch);
    CHECK(hSubB.Get() == hAnch.Get() && oSubB == oAnch);
    // Unaligned kUnalignedA (ceil covers PFN 50010 & 50011) MUST share PFN 50011 with kTailPeerB -> same offset!
    CHECK(pool->TryAcquirePlacement(*device.Get(), idUnA, pageBuf, DXGI_FORMAT_UNKNOWN, hUnA, oUnA, wUnA) && hUnA);
    CHECK(pool->TryAcquirePlacement(*device.Get(), idTail, pageBuf, DXGI_FORMAT_UNKNOWN, hTail, oTail, wTail) && hTail);
    CHECK(hUnA.Get() == hTail.Get() && oUnA == oTail);
    // And PFN-disjoint group (50000) vs (50010..50011) MUST NOT overlap in heap offset!
    CHECK(oSubB + wSubB <= oUnA || oUnA + wUnA <= oSubB);
    hSubB.Reset(); hAnch.Reset(); hUnA.Reset(); hTail.Reset();
    Step2FakePfn::Entries().clear();

    // 2. Step 2C: Buffers route directly to projected WritableBufferFamily (familyFn first,
    //    single-pass standalone fallback on S_FALSE), while declined alias-pool textures stay
    //    SinglePhysicalBacking and NEVER stamp AliasPoolGpuOwned.
    {
        struct FallbackCtx {
            ID3D12Device* dev = nullptr;
            int fnCalls = 0;
            int familyCalls = 0;
            bool sawProjectedEnabledInFamily = false;
            int fnOrderAtFamily = -1;
        };
        auto fctx = std::make_shared<FallbackCtx>();
        fctx->dev = device.Get();
        ScarlettResourceLazySpec spec{};
        spec.owner = fctx;
        spec.ctx = fctx.get();
        spec.desktopDevice = device.Get();
        spec.nativeDesc = pageBuf;
        spec.plannedHeap = D3D12_HEAP_PROPERTIES{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        spec.estBytes = 4096ull;
        spec.initialState = D3D12_RESOURCE_STATE_COMMON;
        spec.aliasedPoolCandidate = false;
        spec.mayMaterializeProjectedBuffer = true;
        spec.aliasBackingTopology = AliasBackingTopology::SinglePhysicalBacking;
        spec.familyFn = +[](void* raw, ScarlettResource& self) noexcept -> HRESULT {
            auto* c = static_cast<FallbackCtx*>(raw);
            ++c->familyCalls;
            c->fnOrderAtFamily = c->fnCalls;
            c->sawProjectedEnabledInFamily = self.MayMaterializeProjectedBuffer();
            return S_FALSE; // Simulate standalone non-family buffer -> single-pass fn fallback.
        };
        spec.fn = +[](void* raw, ScarlettResource&, ScarlettResourceMaterialization& out) noexcept -> HRESULT {
            auto* c = static_cast<FallbackCtx*>(raw);
            ++c->fnCalls;
            D3D12_HEAP_PROPERTIES hp{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 4096ull;
            bd.Height = 1u;
            bd.DepthOrArraySize = 1u;
            bd.MipLevels = 1u;
            bd.Format = DXGI_FORMAT_UNKNOWN;
            bd.SampleDesc = {1u, 0u};
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            const HRESULT hr = c->dev->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(out.native.GetAddressOf()));
            if (FAILED(hr) || !out.native) return FAILED(hr) ? hr : E_FAIL;
            out.isAliasedPoolResource = false;
            out.aliasBackingTopology = AliasBackingTopology::SinglePhysicalBacking;
            out.physicalStorageId = ScarlettResource::AllocatePhysicalStorageId();
            out.aliasHeapOffset = 0ull;
            return S_OK;
        };

        Microsoft::WRL::ComPtr<ID3D12Resource> lazyRes;
        CHECK(SUCCEEDED(ScarlettResource::CreateLazy(
            spec, 0x500000000ull, 4096ull, true,
            IID_PPV_ARGS(lazyRes.GetAddressOf()), nullptr, &pageBuf)));
        auto proxy = ScarlettResource::AcquireFromResource(lazyRes.Get());
        CHECK(proxy != nullptr);
        CHECK(!proxy->IsAliasedPoolCandidate());
        CHECK(proxy->BackingTopology() == AliasBackingTopology::SinglePhysicalBacking);
        CHECK(proxy->MayMaterializeProjectedBuffer());
        ID3D12Resource* nat = proxy->EnsureNative();
        CHECK(nat != nullptr);
        CHECK(fctx->familyCalls == 1);
        CHECK(fctx->fnOrderAtFamily == 0);
        CHECK(fctx->sawProjectedEnabledInFamily);
        CHECK(fctx->fnCalls == 1);
        CHECK(!proxy->IsAliasedPoolResource());
        CHECK(proxy->BackingTopology() == AliasBackingTopology::SinglePhysicalBacking);
        CHECK(proxy->AliasHeapOffset() == 0ull);
        CHECK(!ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(lazyRes.Get()));
        CHECK(!ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(nat));
        const auto fallbackTopo = ScarlettResource::QueryResourceOrProxyAliasBackingTopology(nat);
        CHECK(fallbackTopo.topology == AliasBackingTopology::SinglePhysicalBacking);
        CHECK(fallbackTopo.physicalStorageId != 0ull);
        CHECK(fallbackTopo.aliasHeapOffset == 0ull);
    }
    {
        // Declined alias-pool texture candidate stays SinglePhysicalBacking with unique storage ID.
        struct TexFallbackCtx {
            ID3D12Device* dev = nullptr;
            int fnCalls = 0;
        };
        auto tctx = std::make_shared<TexFallbackCtx>();
        tctx->dev = device.Get();
        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = 64ull;
        texDesc.Height = 64u;
        texDesc.DepthOrArraySize = 1u;
        texDesc.MipLevels = 1u;
        texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texDesc.SampleDesc = {1u, 0u};
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        ScarlettResourceLazySpec tspec{};
        tspec.owner = tctx;
        tspec.ctx = tctx.get();
        tspec.desktopDevice = device.Get();
        tspec.nativeDesc = texDesc;
        tspec.plannedHeap = D3D12_HEAP_PROPERTIES{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        tspec.estBytes = 65536ull;
        tspec.initialState = D3D12_RESOURCE_STATE_COMMON;
        tspec.aliasedPoolCandidate = true;
        tspec.mayMaterializeProjectedBuffer = false;
        tspec.aliasBackingTopology = AliasBackingTopology::SinglePhysicalBacking;
        tspec.fn = +[](void* raw, ScarlettResource&, ScarlettResourceMaterialization& out) noexcept -> HRESULT {
            auto* c = static_cast<TexFallbackCtx*>(raw);
            ++c->fnCalls;
            D3D12_HEAP_PROPERTIES hp{
                D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = 64ull;
            td.Height = 64u;
            td.DepthOrArraySize = 1u;
            td.MipLevels = 1u;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc = {1u, 0u};
            td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            const HRESULT hr = c->dev->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(out.native.GetAddressOf()));
            if (FAILED(hr) || !out.native) return FAILED(hr) ? hr : E_FAIL;
            out.isAliasedPoolResource = false;
            out.aliasBackingTopology = AliasBackingTopology::SinglePhysicalBacking;
            out.physicalStorageId = ScarlettResource::AllocatePhysicalStorageId();
            out.aliasHeapOffset = 0ull;
            return S_OK;
        };

        Microsoft::WRL::ComPtr<ID3D12Resource> lazyTex;
        CHECK(SUCCEEDED(ScarlettResource::CreateLazy(
            tspec, 0x510000000ull, 65536ull, true,
            IID_PPV_ARGS(lazyTex.GetAddressOf()), nullptr, &texDesc)));
        auto tproxy = ScarlettResource::AcquireFromResource(lazyTex.Get());
        CHECK(tproxy != nullptr);
        CHECK(tproxy->IsAliasedPoolCandidate());
        CHECK(!tproxy->MayMaterializeProjectedBuffer());
        ID3D12Resource* tnat = tproxy->EnsureNative();
        CHECK(tnat != nullptr);
        CHECK(tctx->fnCalls == 1);
        CHECK(!tproxy->IsAliasedPoolResource());
        CHECK(tproxy->BackingTopology() == AliasBackingTopology::SinglePhysicalBacking);
        CHECK(!ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(lazyTex.Get()));
        CHECK(!ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(tnat));
    }

    // 3. M1-3: Global ALIASING(nullptr, nullptr) barrier records cleanly on DIRECT and COMPUTE lists.
    for (D3D12_COMMAND_LIST_TYPE listType :
         {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE}) {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(listType, IID_PPV_ARGS(alloc.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandList(0u, listType, alloc.Get(), nullptr, IID_PPV_ARGS(cmd.GetAddressOf()))));
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Aliasing.pResourceBefore = nullptr;
        b.Aliasing.pResourceAfter = nullptr;
        cmd->ResourceBarrier(1u, &b);
        CHECK(SUCCEEDED(cmd->Close()));
    }

    std::puts("PASS: Step 2C regressions (sub-page VA guard, ceil PFN, direct WritableBufferFamily, global ALIASING)");
    const int delta = g_failures - before;
    return delta == 0
        ? test_runner::CaseResult::Pass()
        : test_runner::CaseResult::Fail(std::to_string(delta) + " check failure(s)");
}

test_runner::CaseResult TestAliasPoolC02GpuOracles(const test_runner::CaseContext& ctx) {
    using namespace pc_compat;
    const int before = g_failures;

    auto device = TryCreateD3D12TestDevice();
    if (!device) {
        if (ctx.requireGpu) {
            return test_runner::CaseResult::Fail("TryCreateD3D12TestDevice failed with --require-gpu");
        }
        return test_runner::CaseResult::Skip("D3D12 device unavailable");
    }

    // Overflow safety on AliasBackingTopologyInfo::SharesPhysicalBackingWith.
    {
        const uint64_t sid = ScarlettResource::AllocatePhysicalStorageId();
        const AliasBackingTopologyInfo a{AliasBackingTopology::AliasPoolGpuOwned, sid, 1ull, 65536ull};
        const AliasBackingTopologyInfo b{AliasBackingTopology::AliasPoolGpuOwned, sid, 1ull, 0ull};
        CHECK(!a.SharesPhysicalBackingWith(b, UINT64_MAX, 65535ull));
        CHECK(!b.SharesPhysicalBackingWith(a, 65535ull, UINT64_MAX));
        CHECK(a.SharesPhysicalBackingWith(b, 0ull, 65536ull));
    }

    struct ScopedHandle {
        HANDLE h = nullptr;
        ~ScopedHandle() {
            if (h) ::CloseHandle(h);
        }
    };

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) && queue);
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) && fence);
    ScopedHandle fenceEvent{::CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    CHECK(fenceEvent.h != nullptr);
    if (!queue || !fence || !fenceEvent.h) {
        return test_runner::CaseResult::Fail("Failed to create D3D12 command queue / fence");
    }

    UINT64 fenceValue = 0ull;
    auto waitFence = [&](UINT64 target) -> bool {
        if (fence->GetCompletedValue() >= target) return true;
        if (FAILED(fence->SetEventOnCompletion(target, fenceEvent.h))) return false;
        return ::WaitForSingleObject(fenceEvent.h, 15000u) == WAIT_OBJECT_0 &&
               fence->GetCompletedValue() >= target;
    };

    constexpr UINT kTexW = 64u;
    constexpr UINT kTexH = 64u;
    auto makeTex2D = [](D3D12_RESOURCE_FLAGS flags) noexcept {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = kTexW;
        d.Height = kTexH;
        d.DepthOrArraySize = 1u;
        d.MipLevels = 1u;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc = {1u, 0u};
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Flags = flags;
        return d;
    };
    const D3D12_RESOURCE_DESC rtDesc = makeTex2D(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const D3D12_RESOURCE_DESC uavDesc = makeTex2D(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_CLEAR_VALUE rtClear{};
    rtClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT numRows = 0u;
    UINT64 rowBytes = 0ull;
    UINT64 totalCopyBytes = 0ull;
    device->GetCopyableFootprints(&rtDesc, 0u, 1u, 0ull, &fp, &numRows, &rowBytes, &totalCopyBytes);
    CHECK(numRows == kTexH && rowBytes >= kTexW * 4ull && totalCopyBytes > 0ull);

    auto makeCanaryPixel = [](uint32_t seed, UINT x, UINT y) noexcept -> uint32_t {
        return ((seed * 0x9E3779B1u) ^ (x * 0x85EBCA77u) ^ (y * 0xC2B2AE3Du)) | 0xFF000000u;
    };

    auto createUploadWithCanary = [&](uint32_t seed) -> Microsoft::WRL::ComPtr<ID3D12Resource> {
        D3D12_HEAP_PROPERTIES hp = test_fixtures::HeapProps(D3D12_HEAP_TYPE_UPLOAD);
        D3D12_RESOURCE_DESC bd = test_fixtures::BufferDesc(totalCopyBytes);
        Microsoft::WRL::ComPtr<ID3D12Resource> buf;
        if (FAILED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, IID_PPV_ARGS(buf.GetAddressOf()))) || !buf) {
            return {};
        }
        uint8_t* mapped = nullptr;
        D3D12_RANGE noRead{0u, 0u};
        if (FAILED(buf->Map(0u, &noRead, reinterpret_cast<void**>(&mapped))) || !mapped) {
            return {};
        }
        for (UINT y = 0u; y < kTexH; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(mapped + fp.Offset + UINT64{y} * fp.Footprint.RowPitch);
            for (UINT x = 0u; x < kTexW; ++x) {
                row[x] = makeCanaryPixel(seed, x, y);
            }
        }
        buf->Unmap(0u, nullptr);
        return buf;
    };

    auto createReadback = [&]() -> Microsoft::WRL::ComPtr<ID3D12Resource> {
        D3D12_HEAP_PROPERTIES hp = test_fixtures::HeapProps(D3D12_HEAP_TYPE_READBACK);
        D3D12_RESOURCE_DESC bd = test_fixtures::BufferDesc(totalCopyBytes);
        Microsoft::WRL::ComPtr<ID3D12Resource> buf;
        if (FAILED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(buf.GetAddressOf()))) || !buf) {
            return {};
        }
        return buf;
    };

    auto verifyReadbackCanary = [&](ID3D12Resource* rb, uint32_t seed) -> bool {
        if (!rb) return false;
        const uint8_t* mapped = nullptr;
        D3D12_RANGE fullRead{0u, static_cast<SIZE_T>(totalCopyBytes)};
        if (FAILED(rb->Map(0u, &fullRead, reinterpret_cast<void**>(const_cast<uint8_t**>(&mapped)))) || !mapped) {
            return false;
        }
        bool ok = true;
        for (UINT y = 0u; y < kTexH && ok; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(mapped + fp.Offset + UINT64{y} * fp.Footprint.RowPitch);
            for (UINT x = 0u; x < kTexW; ++x) {
                if (row[x] != makeCanaryPixel(seed, x, y)) {
                    ok = false;
                    break;
                }
            }
        }
        D3D12_RANGE noWrite{0u, 0u};
        rb->Unmap(0u, &noWrite);
        return ok;
    };

    auto emitTransition = [](ID3D12GraphicsCommandList* cmd, ID3D12Resource* res,
                             D3D12_RESOURCE_STATES beforeSt, D3D12_RESOURCE_STATES afterSt) noexcept {
        if (beforeSt == afterSt) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = beforeSt;
        b.Transition.StateAfter = afterSt;
        cmd->ResourceBarrier(1u, &b);
    };

    auto emitAliasing = [](ID3D12GraphicsCommandList* cmd, ID3D12Resource* beforeRes,
                           ID3D12Resource* afterRes) noexcept {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        b.Aliasing.pResourceBefore = beforeRes;
        b.Aliasing.pResourceAfter = afterRes;
        cmd->ResourceBarrier(1u, &b);
    };

    auto copyUploadToTex = [&](ID3D12GraphicsCommandList* cmd, ID3D12Resource* up, ID3D12Resource* tex) noexcept {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = up;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = tex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0u;
        cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
    };

    auto copyTexToReadback = [&](ID3D12GraphicsCommandList* cmd, ID3D12Resource* tex, ID3D12Resource* rb) noexcept {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = tex;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0u;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = rb;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = fp;
        cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
    };

    struct C02FakePfn {
        struct Entry {
            UINT64 va = 0ull;
            UINT64 firstPfn = 0ull;
            UINT64 bytes = 0ull;
        };
        static std::vector<Entry>& Entries() noexcept {
            static std::vector<Entry> s_entries;
            return s_entries;
        }
        static std::atomic<UINT64>& Gen() noexcept {
            static std::atomic<UINT64> s_gen{100ull};
            return s_gen;
        }
        static std::atomic<uint32_t>& BatchCalls() noexcept {
            static std::atomic<uint32_t> s_calls{0u};
            return s_calls;
        }
        static std::atomic<bool>& ForceGenFail() noexcept {
            static std::atomic<bool> s_fail{false};
            return s_fail;
        }
        static std::atomic<bool>& ForceBatchFail() noexcept {
            static std::atomic<bool> s_fail{false};
            return s_fail;
        }
        static BOOL WINAPI QueryGen(UINT64* outGen) noexcept {
            if (!outGen || ForceGenFail().load(std::memory_order_acquire)) return FALSE;
            *outGen = Gen().load(std::memory_order_acquire);
            return TRUE;
        }
        static BOOL WINAPI QueryBatch(
            const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount,
            XMemCompatPhysicalLayoutSpan* outSpans, UINT32 maxSpans,
            XMemCompatPhysicalAliasSlice* outSlices, UINT32* requiredCount,
            UINT64* outMappingGen) noexcept {
            if (outSpans == nullptr) {
                BatchCalls().fetch_add(1u, std::memory_order_relaxed);
            }
            if (!queries || !outSlices || !requiredCount || !outMappingGen ||
                ForceBatchFail().load(std::memory_order_acquire)) {
                return FALSE;
            }
            std::vector<XMemCompatPhysicalLayoutSpan> built;
            std::vector<XMemCompatPhysicalAliasSlice> slices(queryCount);
            for (UINT32 i = 0u; i < queryCount; ++i) {
                const UINT32 first = static_cast<UINT32>(built.size());
                for (const auto& e : Entries()) {
                    if (e.va == queries[i].startTitleVa) {
                        XMemCompatPhysicalLayoutSpan sp{};
                        sp.cpuVa = e.va;
                        sp.firstPfn = e.firstPfn;
                        sp.bytes = e.bytes;
                        built.push_back(sp);
                    }
                }
                slices[i] = {first, static_cast<UINT32>(built.size() - first)};
            }
            *requiredCount = static_cast<UINT32>(built.size());
            *outMappingGen = Gen().load(std::memory_order_acquire);
            if (!outSpans || maxSpans < built.size()) return FALSE;
            for (size_t i = 0u; i < built.size(); ++i) outSpans[i] = built[i];
            for (UINT32 i = 0u; i < queryCount; ++i) outSlices[i] = slices[i];
            return TRUE;
        }
    };

    C02FakePfn::ForceGenFail().store(false, std::memory_order_release);
    C02FakePfn::ForceBatchFail().store(false, std::memory_order_release);
    C02FakePfn::BatchCalls().store(0u, std::memory_order_release);

    // Subtest A: Real GPU bidirectional write/read + PFN-disjoint non-clobber + in-flight
    // command list across same-region PFN remap and verified heap retirement symmetry.
    {
        constexpr UINT64 kPoolBase = 0x600000000ull;
        constexpr UINT64 kPoolSize = 128ull * 1024ull * 1024ull;
        constexpr UINT64 kVaA      = kPoolBase + 0x00000000ull; // PFNs [1000..1016)
        constexpr UINT64 kVaAlias  = kPoolBase + 0x00100000ull; // PFNs [1000..1016) (overlaps A)
        constexpr UINT64 kVaB      = kPoolBase + 0x00200000ull; // PFNs [2000..2016) (disjoint from A/Alias)
        constexpr UINT64 kVaG2A    = kPoolBase + 0x00300000ull; // Gen-2 PFNs [9000..9016)
        constexpr UINT64 kVaG2B    = kPoolBase + 0x00400000ull; // Gen-2 PFNs [9100..9116)

        C02FakePfn::Gen().store(100ull, std::memory_order_release);
        C02FakePfn::Entries() = {
            {kVaA,     1000ull, 65536ull},
            {kVaAlias, 1000ull, 65536ull},
            {kVaB,     2000ull, 65536ull},
        };

        ScarlettAliasPoolHeap::Config cfg{};
        cfg.physicalLayoutProvider = {&C02FakePfn::QueryBatch, &C02FakePfn::QueryGen};
        auto pool = std::make_shared<ScarlettAliasPoolHeap>(cfg);

        const uint64_t idA     = pool->RegisterCandidate(kPoolBase, kPoolSize, kVaA, 65536ull, rtDesc, rtDesc.Format);
        const uint64_t idAlias = pool->RegisterCandidate(kPoolBase, kPoolSize, kVaAlias, 65536ull, rtDesc, rtDesc.Format);
        const uint64_t idB     = pool->RegisterCandidate(kPoolBase, kPoolSize, kVaB, 65536ull, uavDesc, uavDesc.Format);
        CHECK(idA && idAlias && idB);

        auto placeTex = [&](uint64_t cid, const D3D12_RESOURCE_DESC& d, const D3D12_CLEAR_VALUE* cv,
                            Microsoft::WRL::ComPtr<ID3D12Heap>& outH, UINT64& outOff, UINT64& outOwn,
                            uint64_t& outSid, Microsoft::WRL::ComPtr<ID3D12Resource>& outRes) -> bool {
            if (!pool->TryAcquirePlacement(*device.Get(), cid, d, d.Format, outH, outOff, outOwn, &outSid) || !outH) {
                return false;
            }
            const HRESULT hr = device->CreatePlacedResource(
                outH.Get(), outOff, &d, D3D12_RESOURCE_STATE_COMMON, cv, IID_PPV_ARGS(outRes.GetAddressOf()));
            if (FAILED(hr) || !outRes) return false;
            return ScarlettAliasPoolHeap::AttachPlacedMetadata(outRes.Get(), outH.Get(), outSid, outOff);
        };

        Microsoft::WRL::ComPtr<ID3D12Heap> hA, hAlias, hB;
        UINT64 offA = 0, ownA = 0, offAlias = 0, ownAlias = 0, offB = 0, ownB = 0;
        uint64_t sidA = 0, sidAlias = 0, sidB = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> texA, texAlias, texB;
        CHECK(placeTex(idA, rtDesc, &rtClear, hA, offA, ownA, sidA, texA));
        CHECK(placeTex(idAlias, rtDesc, &rtClear, hAlias, offAlias, ownAlias, sidAlias, texAlias));
        CHECK(placeTex(idB, uavDesc, nullptr, hB, offB, ownB, sidB, texB));
        CHECK(hA.Get() == hAlias.Get() && offA == offAlias && sidA == sidAlias);
        if (hA.Get() == hB.Get()) {
            CHECK(offA + ownA <= offB || offB + ownB <= offA);
        }
        // Drop local heap refs immediately so PlacedResourceTag + layouts_ are sole owners.
        hA.Reset(); hAlias.Reset(); hB.Reset();

        const auto gen1Stats = pool->SnapshotStats();
        const UINT64 h1Count = gen1Stats.liveHeapCount;
        const UINT64 h1Bytes = gen1Stats.liveHeapBytes;
        CHECK(h1Count >= 1ull && h1Bytes > 0ull);
        CHECK(gen1Stats.placedRtDsTextures == 2ull && gen1Stats.placedNonRtTextures == 1ull);
        CHECK(gen1Stats.retiredHeapCount == 0ull && gen1Stats.retiredHeapBytes == 0ull);
        CHECK(gen1Stats.lastLayoutTier == 1ull || gen1Stats.lastLayoutTier == 2ull);

        auto upA1    = createUploadWithCanary(0x1111u);
        auto upAlias = createUploadWithCanary(0x2222u);
        auto upA2    = createUploadWithCanary(0x3333u);
        auto upB     = createUploadWithCanary(0x4444u);
        auto upG2A   = createUploadWithCanary(0x5555u);
        auto upG2B   = createUploadWithCanary(0x6666u);
        auto rbA1    = createReadback();
        auto rbAlias = createReadback();
        auto rbA2    = createReadback();
        auto rbB     = createReadback();
        auto rbG2A   = createReadback();
        auto rbG2B   = createReadback();
        CHECK(upA1 && upAlias && upA2 && upB && upG2A && upG2B);
        CHECK(rbA1 && rbAlias && rbA2 && rbB && rbG2A && rbG2B);

        // Record cmdGen1 (bidirectional TexA <-> TexAlias aliasing + PFN-disjoint TexB preservation)
        // WITHOUT submitting yet so cmdGen1 is still live across the Gen-1 -> Gen-2 pool remap!
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc1, alloc2;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd1, cmd2;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc1.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc1.Get(), nullptr, IID_PPV_ARGS(cmd1.GetAddressOf()))));

        emitAliasing(cmd1.Get(), nullptr, texB.Get());
        emitTransition(cmd1.Get(), texB.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        copyUploadToTex(cmd1.Get(), upB.Get(), texB.Get());
        emitTransition(cmd1.Get(), texB.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);

        emitAliasing(cmd1.Get(), nullptr, texA.Get());
        emitTransition(cmd1.Get(), texA.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmd1->DiscardResource(texA.Get(), nullptr);
        emitTransition(cmd1.Get(), texA.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        copyUploadToTex(cmd1.Get(), upA1.Get(), texA.Get());
        emitTransition(cmd1.Get(), texA.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyTexToReadback(cmd1.Get(), texA.Get(), rbA1.Get());
        emitTransition(cmd1.Get(), texA.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

        emitAliasing(cmd1.Get(), texA.Get(), texAlias.Get());
        emitTransition(cmd1.Get(), texAlias.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmd1->DiscardResource(texAlias.Get(), nullptr);
        emitTransition(cmd1.Get(), texAlias.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        copyUploadToTex(cmd1.Get(), upAlias.Get(), texAlias.Get());
        emitTransition(cmd1.Get(), texAlias.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyTexToReadback(cmd1.Get(), texAlias.Get(), rbAlias.Get());
        emitTransition(cmd1.Get(), texAlias.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

        emitAliasing(cmd1.Get(), texAlias.Get(), texA.Get());
        emitTransition(cmd1.Get(), texA.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmd1->DiscardResource(texA.Get(), nullptr);
        emitTransition(cmd1.Get(), texA.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        copyUploadToTex(cmd1.Get(), upA2.Get(), texA.Get());
        emitTransition(cmd1.Get(), texA.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyTexToReadback(cmd1.Get(), texA.Get(), rbA2.Get());
        emitTransition(cmd1.Get(), texA.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

        // Read back PFN-disjoint neighbor texB AFTER all TexA <-> TexAlias writes.
        copyTexToReadback(cmd1.Get(), texB.Get(), rbB.Get());
        emitTransition(cmd1.Get(), texB.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        CHECK(SUCCEEDED(cmd1->Close()));

        // Trigger same-region PFN remap WHILE cmd1 (referencing Gen-1 heap H1) has not even executed!
        C02FakePfn::Entries() = {
            {kVaG2A, 9000ull, 65536ull},
            {kVaG2B, 9100ull, 65536ull},
        };
        C02FakePfn::Gen().store(200ull, std::memory_order_release);
        const uint64_t idG2A = pool->RegisterCandidate(kPoolBase, kPoolSize, kVaG2A, 65536ull, rtDesc, rtDesc.Format);
        const uint64_t idG2B = pool->RegisterCandidate(kPoolBase, kPoolSize, kVaG2B, 65536ull, uavDesc, uavDesc.Format);
        Microsoft::WRL::ComPtr<ID3D12Heap> hG2A, hG2B;
        UINT64 offG2A = 0, ownG2A = 0, offG2B = 0, ownG2B = 0;
        uint64_t sidG2A = 0, sidG2B = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> texG2A, texG2B;
        CHECK(placeTex(idG2A, rtDesc, &rtClear, hG2A, offG2A, ownG2A, sidG2A, texG2A));
        CHECK(placeTex(idG2B, uavDesc, nullptr, hG2B, offG2B, ownG2B, sidG2B, texG2B));
        CHECK(sidG2A != sidA && sidG2B != sidB);
        hG2A.Reset(); hG2B.Reset();

        const auto gen2Stats = pool->SnapshotStats();
        CHECK(gen2Stats.currentPlacementGen == 2ull && gen2Stats.poolResets == 1ull);
        CHECK(gen2Stats.liveHeapCount > h1Count && gen2Stats.liveHeapBytes > h1Bytes);
        CHECK(gen2Stats.retiredHeapCount == 0ull);
        const UINT64 h2Count = gen2Stats.liveHeapCount - h1Count;
        const UINT64 h2Bytes = gen2Stats.liveHeapBytes - h1Bytes;

        CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc2.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr, IID_PPV_ARGS(cmd2.GetAddressOf()))));
        emitAliasing(cmd2.Get(), nullptr, texG2A.Get());
        emitTransition(cmd2.Get(), texG2A.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmd2->DiscardResource(texG2A.Get(), nullptr);
        emitTransition(cmd2.Get(), texG2A.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        copyUploadToTex(cmd2.Get(), upG2A.Get(), texG2A.Get());
        emitTransition(cmd2.Get(), texG2A.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyTexToReadback(cmd2.Get(), texG2A.Get(), rbG2A.Get());
        emitTransition(cmd2.Get(), texG2A.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

        emitAliasing(cmd2.Get(), nullptr, texG2B.Get());
        emitTransition(cmd2.Get(), texG2B.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        copyUploadToTex(cmd2.Get(), upG2B.Get(), texG2B.Get());
        emitTransition(cmd2.Get(), texG2B.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyTexToReadback(cmd2.Get(), texG2B.Get(), rbG2B.Get());
        emitTransition(cmd2.Get(), texG2B.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        CHECK(SUCCEEDED(cmd2->Close()));

        // Execute BOTH Gen-1 (remapped-away) and Gen-2 lists on real GPU and fence-wait!
        ID3D12CommandList* list1 = cmd1.Get();
        queue->ExecuteCommandLists(1u, &list1);
        const UINT64 f1 = ++fenceValue;
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), f1)));
        ID3D12CommandList* list2 = cmd2.Get();
        queue->ExecuteCommandLists(1u, &list2);
        const UINT64 f2 = ++fenceValue;
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), f2)));
        CHECK(waitFence(f2));

        CHECK(verifyReadbackCanary(rbA1.Get(), 0x1111u));
        CHECK(verifyReadbackCanary(rbAlias.Get(), 0x2222u));
        CHECK(verifyReadbackCanary(rbA2.Get(), 0x3333u));
        CHECK(verifyReadbackCanary(rbB.Get(), 0x4444u));
        CHECK(verifyReadbackCanary(rbG2A.Get(), 0x5555u));
        CHECK(verifyReadbackCanary(rbG2B.Get(), 0x6666u));

        // Release Gen-1 list + resources after fence -> Gen-1 heap(s) retire cleanly while Gen-2 stays live!
        cmd1.Reset(); alloc1.Reset();
        texA.Reset(); texAlias.Reset(); texB.Reset();
        const auto afterG1Retire = pool->SnapshotStats();
        CHECK(afterG1Retire.liveHeapCount == h2Count);
        CHECK(afterG1Retire.liveHeapBytes == h2Bytes);
        CHECK(afterG1Retire.retiredHeapCount == h1Count);
        CHECK(afterG1Retire.retiredHeapBytes == h1Bytes);

        // Release Gen-2 list + resources -> 100% symmetric retirement!
        cmd2.Reset(); alloc2.Reset();
        texG2A.Reset(); texG2B.Reset();
        const auto afterAllRetire = pool->SnapshotStats();
        CHECK(afterAllRetire.liveHeapCount == 0ull);
        CHECK(afterAllRetire.liveHeapBytes == 0ull);
        CHECK(afterAllRetire.retiredHeapCount == h1Count + h2Count);
        CHECK(afterAllRetire.retiredHeapBytes == h1Bytes + h2Bytes);
        CHECK(afterAllRetire.retiredHeapBytes == afterAllRetire.cumulativeHeapBytes);
    }

    // Subtest B: Tier-1 forced 2-texture heap segregation real-GPU canary & retirement check.
    {
        constexpr UINT64 kT1Base = 0x700000000ull;
        constexpr UINT64 kT1Size = 64ull * 1024ull * 1024ull;
        constexpr UINT64 kVaRt   = kT1Base + 0x00000000ull;
        constexpr UINT64 kVaNrt  = kT1Base + 0x00100000ull;
        C02FakePfn::Gen().store(300ull, std::memory_order_release);
        C02FakePfn::Entries() = {
            {kVaRt,  12000ull, 65536ull},
            {kVaNrt, 12000ull, 65536ull},
        };
        ScarlettAliasPoolHeap::Config t1Cfg{};
        t1Cfg.physicalLayoutProvider = {&C02FakePfn::QueryBatch, &C02FakePfn::QueryGen};
        t1Cfg.maxResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_1;
        auto t1Pool = std::make_shared<ScarlettAliasPoolHeap>(t1Cfg);
        const uint64_t idRt  = t1Pool->RegisterCandidate(kT1Base, kT1Size, kVaRt, 65536ull, rtDesc, rtDesc.Format);
        const uint64_t idNrt = t1Pool->RegisterCandidate(kT1Base, kT1Size, kVaNrt, 65536ull, uavDesc, uavDesc.Format);
        Microsoft::WRL::ComPtr<ID3D12Heap> hRt, hNrt;
        UINT64 oRt = 0, wRt = 0, oNrt = 0, wNrt = 0;
        uint64_t sRt = 0, sNrt = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> rRt, rNrt;
        CHECK(t1Pool->TryAcquirePlacement(*device.Get(), idRt, rtDesc, rtDesc.Format, hRt, oRt, wRt, &sRt) && hRt);
        CHECK(SUCCEEDED(device->CreatePlacedResource(hRt.Get(), oRt, &rtDesc, D3D12_RESOURCE_STATE_COMMON, &rtClear, IID_PPV_ARGS(rRt.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(rRt.Get(), hRt.Get(), sRt, oRt));
        CHECK(t1Pool->TryAcquirePlacement(*device.Get(), idNrt, uavDesc, uavDesc.Format, hNrt, oNrt, wNrt, &sNrt) && hNrt);
        CHECK(SUCCEEDED(device->CreatePlacedResource(hNrt.Get(), oNrt, &uavDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(rNrt.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(rNrt.Get(), hNrt.Get(), sNrt, oNrt));
        CHECK(hRt.Get() != hNrt.Get() && sRt != sNrt);
        hRt.Reset(); hNrt.Reset();

        const auto st = t1Pool->SnapshotStats();
        CHECK(st.lastLayoutTier == 1ull && st.liveHeapCount == 2ull);
        CHECK(st.placedRtDsTextures == 1ull && st.placedNonRtTextures == 1ull);

        auto upRt = createUploadWithCanary(0x7777u);
        auto upNrt = createUploadWithCanary(0x8888u);
        auto rbRt = createReadback();
        auto rbNrt = createReadback();
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmd;
        CHECK(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))));
        CHECK(SUCCEEDED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(cmd.GetAddressOf()))));
        emitAliasing(cmd.Get(), nullptr, rRt.Get());
        emitTransition(cmd.Get(), rRt.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cmd->DiscardResource(rRt.Get(), nullptr);
        emitTransition(cmd.Get(), rRt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        emitAliasing(cmd.Get(), nullptr, rNrt.Get());
        emitTransition(cmd.Get(), rNrt.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        copyUploadToTex(cmd.Get(), upRt.Get(), rRt.Get());
        copyUploadToTex(cmd.Get(), upNrt.Get(), rNrt.Get());
        emitTransition(cmd.Get(), rRt.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        emitTransition(cmd.Get(), rNrt.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        copyTexToReadback(cmd.Get(), rRt.Get(), rbRt.Get());
        copyTexToReadback(cmd.Get(), rNrt.Get(), rbNrt.Get());
        CHECK(SUCCEEDED(cmd->Close()));
        ID3D12CommandList* list = cmd.Get();
        queue->ExecuteCommandLists(1u, &list);
        const UINT64 ft = ++fenceValue;
        CHECK(SUCCEEDED(queue->Signal(fence.Get(), ft)));
        CHECK(waitFence(ft));
        CHECK(verifyReadbackCanary(rbRt.Get(), 0x7777u));
        CHECK(verifyReadbackCanary(rbNrt.Get(), 0x8888u));
        cmd.Reset(); alloc.Reset(); rRt.Reset(); rNrt.Reset();
        const auto t1End = t1Pool->SnapshotStats();
        CHECK(t1End.liveHeapCount == 0ull && t1End.liveHeapBytes == 0ull);
        CHECK(t1End.retiredHeapCount == 2ull && t1End.retiredHeapBytes == t1End.cumulativeHeapBytes);
    }

    // Subtest C: Pre-batch same-VA partial/sub-page overlap reject (0 ExecuteLayoutBatch calls),
    // ERROR_BUSY zero-candidate-leak, cross-pool distinct storage IDs, and M01 fallback stats.
    {
        constexpr UINT64 kP1Base = 0x800000000ull;
        constexpr UINT64 kP1Size = 64ull * 1024ull * 1024ull;
        constexpr UINT64 kP2Base = 0x900000000ull;
        constexpr UINT64 kP2Size = 64ull * 1024ull * 1024ull;
        constexpr UINT64 kVa1    = kP1Base + 0x00000000ull;
        constexpr UINT64 kVa2    = kP1Base + 0x00100000ull;
        C02FakePfn::Gen().store(500ull, std::memory_order_release);
        C02FakePfn::Entries() = {
            {kVa1, 30000ull, 65536ull},
            {kVa2, 30000ull, 65536ull},
        };
        ScarlettAliasPoolHeap::Config cfg{};
        cfg.physicalLayoutProvider = {&C02FakePfn::QueryBatch, &C02FakePfn::QueryGen};
        auto pool = std::make_shared<ScarlettAliasPoolHeap>(cfg);
        ScarlettAliasPoolHeap::RegisterPrimaryInstance(pool);

        const uint64_t id1 = pool->RegisterCandidate(kP1Base, kP1Size, kVa1, 65536ull, rtDesc, rtDesc.Format);
        const uint64_t id2 = pool->RegisterCandidate(kP1Base, kP1Size, kVa2, 65536ull, rtDesc, rtDesc.Format);
        Microsoft::WRL::ComPtr<ID3D12Heap> h1, h2;
        UINT64 o1 = 0, w1 = 0, o2 = 0, w2 = 0;
        uint64_t sidP1 = 0, sidP1b = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> r1, r2;
        CHECK(pool->TryAcquirePlacement(*device.Get(), id1, rtDesc, rtDesc.Format, h1, o1, w1, &sidP1) && h1);
        CHECK(SUCCEEDED(device->CreatePlacedResource(h1.Get(), o1, &rtDesc, D3D12_RESOURCE_STATE_COMMON, &rtClear, IID_PPV_ARGS(r1.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(r1.Get(), h1.Get(), sidP1, o1));
        CHECK(pool->TryAcquirePlacement(*device.Get(), id2, rtDesc, rtDesc.Format, h2, o2, w2, &sidP1b) && h2);
        CHECK(SUCCEEDED(device->CreatePlacedResource(h2.Get(), o2, &rtDesc, D3D12_RESOURCE_STATE_COMMON, &rtClear, IID_PPV_ARGS(r2.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(r2.Get(), h2.Get(), sidP1b, o2));
        h1.Reset(); h2.Reset();
        CHECK(pool->SnapshotStats().liveMemberCount == 0ull);

        // Register 3 conflicting late candidates (exact same VA, partial overlap, sub-4K page share).
        const uint64_t cExact   = pool->RegisterCandidate(kP1Base, kP1Size, kVa1, 65536ull, uavDesc, uavDesc.Format);
        const uint64_t cPartial = pool->RegisterCandidate(kP1Base, kP1Size, kVa1 + 32768ull, 65536ull, uavDesc, uavDesc.Format);
        const uint64_t cSubPage = pool->RegisterCandidate(kP1Base, kP1Size, kVa1 + 2048ull, 2048ull, uavDesc, uavDesc.Format);
        C02FakePfn::BatchCalls().store(0u, std::memory_order_release);
        Microsoft::WRL::ComPtr<ID3D12Heap> hDrop;
        UINT64 oDrop = 0, wDrop = 0;
        CHECK(!pool->TryAcquirePlacement(*device.Get(), cExact, uavDesc, uavDesc.Format, hDrop, oDrop, wDrop));
        CHECK(!pool->TryAcquirePlacement(*device.Get(), cPartial, uavDesc, uavDesc.Format, hDrop, oDrop, wDrop));
        CHECK(!pool->TryAcquirePlacement(*device.Get(), cSubPage, uavDesc, uavDesc.Format, hDrop, oDrop, wDrop));
        CHECK(C02FakePfn::BatchCalls().load(std::memory_order_acquire) == 0u);
        const auto afterPreRej = pool->SnapshotStats();
        CHECK(afterPreRej.sameVaRejectedCount == 3ull);
        CHECK(afterPreRej.busyCount == 0ull);
        CHECK(afterPreRej.liveMemberCount == 0ull);

        // Inject ERROR_BUSY on QueryGen for a non-conflicting late candidate -> zero candidate leak!
        const uint64_t cBusyLate = pool->RegisterCandidate(kP1Base, kP1Size, kP1Base + 0x00300000ull, 65536ull, uavDesc, uavDesc.Format);
        C02FakePfn::ForceGenFail().store(true, std::memory_order_release);
        CHECK(!pool->TryAcquirePlacement(*device.Get(), cBusyLate, uavDesc, uavDesc.Format, hDrop, oDrop, wDrop));
        C02FakePfn::ForceGenFail().store(false, std::memory_order_release);
        CHECK(pool->SnapshotStats().busyCount == 1ull);
        CHECK(pool->SnapshotStats().liveMemberCount == 0ull);

        // Inject ERROR_BUSY on QueryBatch on a fresh reservation (Pool2) -> zero seed candidate leak!
        C02FakePfn::Gen().store(600ull, std::memory_order_release);
        C02FakePfn::Entries() = {
            {kP2Base + 0x00000000ull, 40000ull, 65536ull},
            {kP2Base + 0x00100000ull, 40000ull, 65536ull},
        };
        const uint64_t p2Busy1 = pool->RegisterCandidate(kP2Base, kP2Size, kP2Base + 0x00000000ull, 65536ull, rtDesc, rtDesc.Format);
        const uint64_t p2Busy2 = pool->RegisterCandidate(kP2Base, kP2Size, kP2Base + 0x00100000ull, 65536ull, rtDesc, rtDesc.Format);
        C02FakePfn::ForceBatchFail().store(true, std::memory_order_release);
        CHECK(!pool->TryAcquirePlacement(*device.Get(), p2Busy1, rtDesc, rtDesc.Format, hDrop, oDrop, wDrop));
        C02FakePfn::ForceBatchFail().store(false, std::memory_order_release);
        CHECK(pool->SnapshotStats().busyCount == 2ull);
        CHECK(pool->SnapshotStats().liveMemberCount == 1ull); // p2Busy1 erased; only p2Busy2 remains.

        // Place fresh pair in Pool2 -> cross-pool distinct physicalStorageId!
        const uint64_t p2Ok = pool->RegisterCandidate(kP2Base, kP2Size, kP2Base + 0x00000000ull, 65536ull, rtDesc, rtDesc.Format);
        Microsoft::WRL::ComPtr<ID3D12Heap> hP2a, hP2b;
        UINT64 oP2a = 0, wP2a = 0, oP2b = 0, wP2b = 0;
        uint64_t sidP2a = 0, sidP2b = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> rP2a, rP2b;
        CHECK(pool->TryAcquirePlacement(*device.Get(), p2Ok, rtDesc, rtDesc.Format, hP2a, oP2a, wP2a, &sidP2a) && hP2a);
        CHECK(SUCCEEDED(device->CreatePlacedResource(hP2a.Get(), oP2a, &rtDesc, D3D12_RESOURCE_STATE_COMMON, &rtClear, IID_PPV_ARGS(rP2a.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(rP2a.Get(), hP2a.Get(), sidP2a, oP2a));
        CHECK(pool->TryAcquirePlacement(*device.Get(), p2Busy2, rtDesc, rtDesc.Format, hP2b, oP2b, wP2b, &sidP2b) && hP2b);
        CHECK(SUCCEEDED(device->CreatePlacedResource(hP2b.Get(), oP2b, &rtDesc, D3D12_RESOURCE_STATE_COMMON, &rtClear, IID_PPV_ARGS(rP2b.GetAddressOf()))));
        CHECK(ScarlettAliasPoolHeap::AttachPlacedMetadata(rP2b.Get(), hP2b.Get(), sidP2b, oP2b));
        CHECK(sidP2a != 0ull && sidP2a == sidP2b && sidP2a != sidP1);
        hP2a.Reset(); hP2b.Reset();

        pool->RecordStandaloneFallback(65536ull);
        const auto m01Stats = pool->SnapshotStats();
        CHECK(m01Stats.standaloneFallbackCount == 1ull && m01Stats.standaloneFallbackBytes == 65536ull);
        std::string telLine;
        ScarlettAliasPoolHeap::AppendAliasPoolTelemetryLine(telLine);
        CHECK(telLine.find("rt=") != std::string::npos);
        CHECK(telLine.find("nrt=") != std::string::npos);
        CHECK(telLine.find("tier=") != std::string::npos);
        CHECK(telLine.find("ret=") != std::string::npos);
        CHECK(telLine.find("fb=1/") != std::string::npos);

        r1.Reset(); r2.Reset(); rP2a.Reset(); rP2b.Reset();
        CHECK(pool->SnapshotStats().liveHeapCount == 0ull);
        CHECK(pool->SnapshotStats().liveMemberCount == 0ull);
    }

    C02FakePfn::Entries().clear();
    std::puts("PASS: C02 alias-pool real-GPU oracles (bidirectional canary, in-flight remap/retire, Tier-1, pre-batch VA reject, zero-leak)");
    const int delta = g_failures - before;
    return delta == 0
        ? test_runner::CaseResult::Pass()
        : test_runner::CaseResult::Fail(std::to_string(delta) + " check failure(s)");
}

test_runner::CaseResult TestAliasPoolSameVaReservationRebuildGpu(const test_runner::CaseContext& ctx) {
    using namespace pc_compat;
    const int before = g_failures;

    auto device = TryCreateD3D12TestDevice();
    if (!device) {
        if (ctx.requireGpu) {
            return test_runner::CaseResult::Fail("TryCreateD3D12TestDevice failed with --require-gpu");
        }
        return test_runner::CaseResult::Skip("D3D12 device unavailable");
    }

    struct ScopedHandle {
        HANDLE h = nullptr;
        ~ScopedHandle() {
            if (h) ::CloseHandle(h);
        }
    };

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    CHECK(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.GetAddressOf()))) && queue);
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) && fence);
    ScopedHandle fenceEvent{::CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    CHECK(fenceEvent.h != nullptr);
    if (!queue || !fence || !fenceEvent.h) {
        return test_runner::CaseResult::Fail("Failed to create D3D12 command queue / fence");
    }

    UINT64 fenceValue = 0ull;
    auto waitFence = [&](UINT64 target) -> bool {
        if (fence->GetCompletedValue() >= target) return true;
        if (FAILED(fence->SetEventOnCompletion(target, fenceEvent.h))) return false;
        return ::WaitForSingleObject(fenceEvent.h, 15000u) == WAIT_OBJECT_0 &&
               fence->GetCompletedValue() >= target;
    };

    // Simulated reservation rebuild (ABA) at the same VA: the fake PFN table
    // stands in for reservation destroy/recreate and physical remapping.
    // D3D12 heaps, placed resources, command lists, fences and COM lifetime
    // are real device objects in this case.
    struct AbaFakePfn {
        struct Entry {
            UINT64 va = 0ull;
            UINT64 firstPfn = 0ull;
            UINT64 bytes = 0ull;
        };
        static std::vector<Entry>& Entries() noexcept {
            static std::vector<Entry> s_entries;
            return s_entries;
        }
        static std::atomic<UINT64>& Gen() noexcept {
            static std::atomic<UINT64> s_gen{500ull};
            return s_gen;
        }
        static BOOL WINAPI QueryGen(UINT64* outGen) noexcept {
            if (!outGen) return FALSE;
            *outGen = Gen().load(std::memory_order_acquire);
            return TRUE;
        }
        static BOOL WINAPI QueryBatch(
            const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount,
            XMemCompatPhysicalLayoutSpan* outSpans, UINT32 maxSpans,
            XMemCompatPhysicalAliasSlice* outSlices, UINT32* requiredCount,
            UINT64* outMappingGen) noexcept {
            if (!queries || !outSlices || !requiredCount || !outMappingGen) return FALSE;
            std::vector<XMemCompatPhysicalLayoutSpan> built;
            std::vector<XMemCompatPhysicalAliasSlice> slices(queryCount);
            for (UINT32 i = 0u; i < queryCount; ++i) {
                const UINT32 first = static_cast<UINT32>(built.size());
                for (const auto& e : Entries()) {
                    if (e.va == queries[i].startTitleVa) {
                        XMemCompatPhysicalLayoutSpan sp{};
                        sp.cpuVa = e.va;
                        sp.firstPfn = e.firstPfn;
                        sp.bytes = e.bytes;
                        built.push_back(sp);
                    }
                }
                slices[i] = {first, static_cast<UINT32>(built.size()) - first};
            }
            *requiredCount = static_cast<UINT32>(built.size());
            *outMappingGen = Gen().load(std::memory_order_acquire);
            if (!outSpans || maxSpans < built.size()) return FALSE;
            for (size_t i = 0u; i < built.size(); ++i) outSpans[i] = built[i];
            for (UINT32 i = 0u; i < queryCount; ++i) outSlices[i] = slices[i];
            return TRUE;
        }
    };

    auto makeBuf = [](UINT64 bytes) noexcept {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = 1u;
        d.DepthOrArraySize = 1u;
        d.MipLevels = 1u;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc = {1u, 0u};
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return d;
    };
    const D3D12_RESOURCE_DESC bufDesc = makeBuf(65536ull);

    auto placePlaced = [&](ScarlettAliasPoolHeap& poolArg, uint64_t cid,
                           Microsoft::WRL::ComPtr<ID3D12Heap>& outH, UINT64& outOff, UINT64& outOwn,
                           uint64_t& outSid, Microsoft::WRL::ComPtr<ID3D12Resource>& outRes) -> bool {
        if (!poolArg.TryAcquirePlacement(*device.Get(), cid, bufDesc, DXGI_FORMAT_UNKNOWN,
                                         outH, outOff, outOwn, &outSid) || !outH) {
            return false;
        }
        const HRESULT hr = device->CreatePlacedResource(
            outH.Get(), outOff, &bufDesc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(outRes.GetAddressOf()));
        if (FAILED(hr) || !outRes) return false;
        return ScarlettAliasPoolHeap::AttachPlacedMetadata(outRes.Get(), outH.Get(), outSid, outOff);
    };

    // UPLOAD/READBACK buffers cannot carry ALLOW_UNORDERED_ACCESS (the placed
    // bufDesc has it); clear it for the staging resources.
    const D3D12_RESOURCE_DESC stagingDesc = [&]() noexcept {
        D3D12_RESOURCE_DESC d = bufDesc;
        d.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            d.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        return d;
    }();
    auto createUpload = [&](uint8_t fillByte) -> Microsoft::WRL::ComPtr<ID3D12Resource> {
        const D3D12_HEAP_PROPERTIES hp = test_fixtures::HeapProps(D3D12_HEAP_TYPE_UPLOAD);
        Microsoft::WRL::ComPtr<ID3D12Resource> buf;
        if (FAILED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &stagingDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, IID_PPV_ARGS(buf.GetAddressOf()))) || !buf) {
            return {};
        }
        uint8_t* mapped = nullptr;
        D3D12_RANGE noRead{0u, 0u};
        if (FAILED(buf->Map(0u, &noRead, reinterpret_cast<void**>(&mapped))) || !mapped) return {};
        std::memset(mapped, fillByte, 65536u);
        buf->Unmap(0u, nullptr);
        return buf;
    };

    auto createReadback = [&]() -> Microsoft::WRL::ComPtr<ID3D12Resource> {
        const D3D12_HEAP_PROPERTIES hp = test_fixtures::HeapProps(D3D12_HEAP_TYPE_READBACK);
        Microsoft::WRL::ComPtr<ID3D12Resource> buf;
        if (FAILED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &stagingDesc, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(buf.GetAddressOf()))) || !buf) {
            return {};
        }
        return buf;
    };

    auto verifyReadback = [](ID3D12Resource* rb, uint8_t expected) -> bool {
        if (!rb) return false;
        const uint8_t* mapped = nullptr;
        D3D12_RANGE fullRead{0u, 65536u};
        if (FAILED(rb->Map(0u, &fullRead, reinterpret_cast<void**>(const_cast<uint8_t**>(&mapped)))) || !mapped) {
            return false;
        }
        bool ok = true;
        for (UINT i = 0u; i < 65536u; ++i) {
            if (mapped[i] != expected) {
                ok = false;
                break;
            }
        }
        D3D12_RANGE noWrite{0u, 0u};
        rb->Unmap(0u, &noWrite);
        return ok;
    };

    auto recordCopy = [&](ID3D12Resource* placed, ID3D12Resource* upload, ID3D12Resource* readback,
                          Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& alloc,
                          Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& cmd) -> bool {
        bool ok = SUCCEEDED(device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) && alloc;
        ok = ok && SUCCEEDED(device->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
            IID_PPV_ARGS(cmd.GetAddressOf()))) && cmd;
        if (!ok) return false;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Aliasing.pResourceBefore = nullptr;
        b.Aliasing.pResourceAfter = placed;
        cmd->ResourceBarrier(1u, &b);
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = placed;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        cmd->ResourceBarrier(1u, &b);
        cmd->CopyBufferRegion(placed, 0ull, upload, 0ull, 65536ull);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd->ResourceBarrier(1u, &b);
        cmd->CopyBufferRegion(readback, 0ull, placed, 0ull, 65536ull);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmd->ResourceBarrier(1u, &b);
        return SUCCEEDED(cmd->Close());
    };

    constexpr UINT64 kAbaBase = 0xA00000000ull;
    constexpr UINT64 kAbaSize = 64ull * 1024ull * 1024ull;
    constexpr UINT64 kVaA = kAbaBase + 0x00000000ull;
    constexpr UINT64 kVaB = kAbaBase + 0x00100000ull;
    // A different reservation uses a separate pool instance, matching the
    // production rule that one pool holds one active reservation at a time.
    constexpr UINT64 kCtrlBase = 0xB00000000ull;
    constexpr UINT64 kCtrlSize = 64ull * 1024ull * 1024ull;
    constexpr UINT64 kVaCtrlA = kCtrlBase + 0x00000000ull;
    constexpr UINT64 kVaCtrlB = kCtrlBase + 0x00100000ull;
    constexpr UINT64 kVaCtrlLate = kCtrlBase + 0x00200000ull;

    AbaFakePfn::Gen().store(500ull, std::memory_order_release);
    AbaFakePfn::Entries() = {
        {kVaA,      1000ull, 65536ull},
        {kVaB,      1000ull, 65536ull},
        {kVaCtrlA, 20000ull, 65536ull},
        {kVaCtrlB, 20000ull, 65536ull},
    };

    ScarlettAliasPoolHeap::Config poolCfg{};
    poolCfg.physicalLayoutProvider = {&AbaFakePfn::QueryBatch, &AbaFakePfn::QueryGen};
    auto pool = std::make_shared<ScarlettAliasPoolHeap>(poolCfg);
    auto ctrlPool = std::make_shared<ScarlettAliasPoolHeap>(poolCfg);

    // Generation 1 at the ABA address: both members share PFN 1000.
    const uint64_t idOldA = pool->RegisterCandidate(kAbaBase, kAbaSize, kVaA, 65536ull, bufDesc, DXGI_FORMAT_UNKNOWN);
    const uint64_t idOldB = pool->RegisterCandidate(kAbaBase, kAbaSize, kVaB, 65536ull, bufDesc, DXGI_FORMAT_UNKNOWN);
    CHECK(idOldA && idOldB);
    Microsoft::WRL::ComPtr<ID3D12Heap> hOldA, hOldB;
    UINT64 offOldA = 0, ownOldA = 0, offOldB = 0, ownOldB = 0;
    uint64_t sidOldA = 0, sidOldB = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resOldA, resOldB;
    CHECK(placePlaced(*pool, idOldA, hOldA, offOldA, ownOldA, sidOldA, resOldA));
    CHECK(placePlaced(*pool, idOldB, hOldB, offOldB, ownOldB, sidOldB, resOldB));
    ID3D12Heap* const heapOldRaw = hOldA.Get();
    CHECK(heapOldRaw != nullptr && hOldA.Get() == hOldB.Get());
    CHECK(sidOldA != 0ull && sidOldA == sidOldB);
    CHECK(offOldA == offOldB);
    hOldA.Reset();
    hOldB.Reset();
    const auto gen1Stats = pool->SnapshotStats();
    CHECK(gen1Stats.currentPlacementGen == 1ull && gen1Stats.poolResets == 0ull);
    CHECK(gen1Stats.layoutsBuilt == 1ull && gen1Stats.liveHeapCount == 1ull);
    const UINT64 oldHeapCount = gen1Stats.liveHeapCount;
    const UINT64 oldHeapBytes = gen1Stats.liveHeapBytes;
    CHECK(oldHeapBytes > 0ull);
    AliasBackingTopologyInfo topoOldBefore{};
    CHECK(ScarlettResource::TryGetNativeAliasBackingTopology(resOldA.Get(), topoOldBefore));
    CHECK(topoOldBefore.topology == AliasBackingTopology::AliasPoolGpuOwned);
    CHECK(topoOldBefore.physicalStorageId == sidOldA && topoOldBefore.aliasHeapOffset == offOldA);

    // Control reservation at a different base, placed before the ABA rebuild.
    const uint64_t idCtrlA = ctrlPool->RegisterCandidate(kCtrlBase, kCtrlSize, kVaCtrlA, 65536ull, bufDesc, DXGI_FORMAT_UNKNOWN);
    const uint64_t idCtrlB = ctrlPool->RegisterCandidate(kCtrlBase, kCtrlSize, kVaCtrlB, 65536ull, bufDesc, DXGI_FORMAT_UNKNOWN);
    CHECK(idCtrlA && idCtrlB);
    Microsoft::WRL::ComPtr<ID3D12Heap> hCtrlA, hCtrlB;
    UINT64 offCtrlA = 0, ownCtrlA = 0, offCtrlB = 0, ownCtrlB = 0;
    uint64_t sidCtrlA = 0, sidCtrlB = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resCtrlA, resCtrlB;
    CHECK(placePlaced(*ctrlPool, idCtrlA, hCtrlA, offCtrlA, ownCtrlA, sidCtrlA, resCtrlA));
    CHECK(placePlaced(*ctrlPool, idCtrlB, hCtrlB, offCtrlB, ownCtrlB, sidCtrlB, resCtrlB));
    CHECK(sidCtrlA != 0ull && sidCtrlA == sidCtrlB && sidCtrlA != sidOldA);
    CHECK(offCtrlA == offCtrlB);
    hCtrlA.Reset();
    hCtrlB.Reset();
    const auto ctrlBeforeStats = ctrlPool->SnapshotStats();
    CHECK(ctrlBeforeStats.currentPlacementGen == 1ull && ctrlBeforeStats.poolResets == 0ull);
    CHECK(ctrlBeforeStats.layoutsBuilt == 1ull && ctrlBeforeStats.liveHeapCount == 1ull);

    // Record the generation-1 copy list now; execute it only after the ABA
    // rebuild below, while the generation-1 resources keep the old heap alive.
    auto uploadOld = createUpload(0xA5u);
    auto rbOld = createReadback();
    CHECK(uploadOld && rbOld);
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocOld, allocNew;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmdOld, cmdNew;
    CHECK(recordCopy(resOldA.Get(), uploadOld.Get(), rbOld.Get(), allocOld, cmdOld));

    // Simulate reservation destruction: remove only the subject PFN entries.
    // No pool notification is sent; detection is deferred to the next
    // placement through the mapping-generation and PFN-signature probe.
    AbaFakePfn::Entries() = {
        {kVaCtrlA, 20000ull, 65536ull},
        {kVaCtrlB, 20000ull, 65536ull},
    };
    AbaFakePfn::Gen().store(600ull, std::memory_order_release);
    const auto afterDestroyStats = pool->SnapshotStats();
    CHECK(afterDestroyStats.currentPlacementGen == 1ull && afterDestroyStats.poolResets == 0ull);
    CHECK(afterDestroyStats.layoutsBuilt == 1ull);
    CHECK(afterDestroyStats.liveHeapCount == oldHeapCount && afterDestroyStats.liveHeapBytes == oldHeapBytes);

    // Simulate recreation at the same base with the same size and the same
    // member VAs, but with new physical pages.
    AbaFakePfn::Entries() = {
        {kVaCtrlA, 20000ull, 65536ull},
        {kVaCtrlB, 20000ull, 65536ull},
        {kVaA,      9000ull, 65536ull},
        {kVaB,      9100ull, 65536ull},
    };
    const uint64_t idNewA = pool->RegisterCandidate(kAbaBase, kAbaSize, kVaA, 65536ull, bufDesc, DXGI_FORMAT_UNKNOWN);
    const uint64_t idNewB = pool->RegisterCandidate(kAbaBase, kAbaSize, kVaB, 65536ull, bufDesc, DXGI_FORMAT_UNKNOWN);
    CHECK(idNewA && idNewB && idNewA != idOldA && idNewB != idOldB);
    const auto afterReregisterStats = pool->SnapshotStats();
    // Same interval as before, so registration alone must not advance the
    // placement generation; only the PFN probe on placement may do so.
    CHECK(afterReregisterStats.currentPlacementGen == 1ull && afterReregisterStats.poolResets == 0ull);
    CHECK(afterReregisterStats.liveMemberCount == 2ull);

    Microsoft::WRL::ComPtr<ID3D12Heap> hNewA, hNewB;
    UINT64 offNewA = 0, ownNewA = 0, offNewB = 0, ownNewB = 0;
    uint64_t sidNewA = 0, sidNewB = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resNewA, resNewB;
    CHECK(placePlaced(*pool, idNewA, hNewA, offNewA, ownNewA, sidNewA, resNewA));
    CHECK(placePlaced(*pool, idNewB, hNewB, offNewB, ownNewB, sidNewB, resNewB));
    CHECK(hNewA.Get() != nullptr && hNewA.Get() != heapOldRaw);
    CHECK(sidNewA != 0ull && sidNewA == sidNewB);
    CHECK(sidNewA != sidOldA && sidNewB != sidOldB);
    // New PFNs are disjoint, unlike the shared generation-1 PFNs.
    CHECK(offNewA != offNewB);
    hNewA.Reset();
    hNewB.Reset();
    const auto gen2Stats = pool->SnapshotStats();
    CHECK(gen2Stats.currentPlacementGen == 2ull && gen2Stats.poolResets == 1ull);
    CHECK(gen2Stats.layoutsBuilt == 2ull);
    CHECK(gen2Stats.liveHeapCount > oldHeapCount);
    CHECK(gen2Stats.liveHeapBytes > oldHeapBytes);
    const UINT64 newHeapCount = gen2Stats.liveHeapCount - oldHeapCount;
    CHECK(newHeapCount == 1ull);
    CHECK(gen2Stats.liveMemberCount == 0ull);
    // The in-flight generation-1 placement is unchanged by the rebuild.
    AliasBackingTopologyInfo topoOldAfter{};
    CHECK(ScarlettResource::TryGetNativeAliasBackingTopology(resOldA.Get(), topoOldAfter));
    CHECK(topoOldAfter.physicalStorageId == topoOldBefore.physicalStorageId);
    CHECK(topoOldAfter.aliasHeapOffset == topoOldBefore.aliasHeapOffset);

    // A late placement in the different reservation must reuse its existing
    // layout despite the global mapping-generation bump above.
    AbaFakePfn::Entries().push_back({kVaCtrlLate, 20000ull, 65536ull});
    const uint64_t idCtrlLate = ctrlPool->RegisterCandidate(kCtrlBase, kCtrlSize, kVaCtrlLate, 65536ull, bufDesc, DXGI_FORMAT_UNKNOWN);
    CHECK(idCtrlLate != 0ull);
    Microsoft::WRL::ComPtr<ID3D12Heap> hCtrlLate;
    UINT64 offCtrlLate = 0, ownCtrlLate = 0;
    uint64_t sidCtrlLate = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resCtrlLate;
    CHECK(placePlaced(*ctrlPool, idCtrlLate, hCtrlLate, offCtrlLate, ownCtrlLate, sidCtrlLate, resCtrlLate));
    CHECK(sidCtrlLate == sidCtrlA && offCtrlLate == offCtrlA);
    hCtrlLate.Reset();
    const auto ctrlAfterStats = ctrlPool->SnapshotStats();
    CHECK(ctrlAfterStats.currentPlacementGen == 1ull && ctrlAfterStats.poolResets == 0ull);
    CHECK(ctrlAfterStats.layoutsBuilt == 1ull && ctrlAfterStats.latePlacedCount == 1ull);
    CHECK(ctrlAfterStats.liveHeapCount == ctrlBeforeStats.liveHeapCount);
    CHECK(ctrlAfterStats.liveHeapBytes == ctrlBeforeStats.liveHeapBytes);

    // Execute the pre-ABA generation-1 list and a new generation-2 list.
    auto uploadNew = createUpload(0x5Au);
    auto rbNew = createReadback();
    CHECK(uploadNew && rbNew);
    CHECK(recordCopy(resNewA.Get(), uploadNew.Get(), rbNew.Get(), allocNew, cmdNew));
    ID3D12CommandList* listOld = cmdOld.Get();
    queue->ExecuteCommandLists(1u, &listOld);
    const UINT64 fOld = ++fenceValue;
    CHECK(SUCCEEDED(queue->Signal(fence.Get(), fOld)));
    ID3D12CommandList* listNew = cmdNew.Get();
    queue->ExecuteCommandLists(1u, &listNew);
    const UINT64 fNew = ++fenceValue;
    CHECK(SUCCEEDED(queue->Signal(fence.Get(), fNew)));
    CHECK(waitFence(fNew));
    CHECK(verifyReadback(rbOld.Get(), 0xA5u));
    CHECK(verifyReadback(rbNew.Get(), 0x5Au));
    cmdOld.Reset();
    allocOld.Reset();
    cmdNew.Reset();
    allocNew.Reset();

    // Release generation 2 first: only its heap retires.
    resNewA.Reset();
    resNewB.Reset();
    const auto afterNewReleaseStats = pool->SnapshotStats();
    CHECK(afterNewReleaseStats.liveHeapCount == oldHeapCount);
    CHECK(afterNewReleaseStats.liveHeapBytes == oldHeapBytes);
    AliasBackingTopologyInfo topoOldFinal{};
    CHECK(ScarlettResource::TryGetNativeAliasBackingTopology(resOldA.Get(), topoOldFinal));
    CHECK(topoOldFinal.physicalStorageId == sidOldA && topoOldFinal.aliasHeapOffset == offOldA);

    // Release the last generation-1 resources: the retained parent heap
    // loses its last references and the heap count returns to zero.
    resOldA.Reset();
    resOldB.Reset();
    const auto afterOldReleaseStats = pool->SnapshotStats();
    CHECK(afterOldReleaseStats.liveHeapCount == 0ull && afterOldReleaseStats.liveHeapBytes == 0ull);
    CHECK(afterOldReleaseStats.retiredHeapCount == oldHeapCount + newHeapCount);
    CHECK(afterOldReleaseStats.retiredHeapBytes == afterOldReleaseStats.cumulativeHeapBytes);

    // Release the control reservation last and confirm its heap also drains.
    CHECK(ctrlPool->SnapshotStats().liveHeapCount == 1ull);
    resCtrlA.Reset();
    resCtrlB.Reset();
    resCtrlLate.Reset();
    const auto ctrlEndStats = ctrlPool->SnapshotStats();
    CHECK(ctrlEndStats.liveHeapCount == 0ull && ctrlEndStats.liveHeapBytes == 0ull);
    CHECK(ctrlEndStats.retiredHeapCount == 1ull);
    CHECK(ctrlEndStats.retiredHeapBytes == ctrlEndStats.cumulativeHeapBytes);

    AbaFakePfn::Entries().clear();
    std::puts("PASS: same-VA reservation rebuild ABA (PFN probe rebuild, in-flight retention, control reservation, heap drain)");
    const int delta = g_failures - before;
    return delta == 0
        ? test_runner::CaseResult::Pass()
        : test_runner::CaseResult::Fail(std::to_string(delta) + " check failure(s)");
}

template <void (*Fn)() noexcept>
test_runner::CaseResult WrapVoidCase(const test_runner::CaseContext&) {
    const int before = g_failures;
    Fn();
    const int delta = g_failures - before;
    return delta == 0
        ? test_runner::CaseResult::Pass()
        : test_runner::CaseResult::Fail(std::to_string(delta) + " check failure(s)");
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    using namespace pc_compat::test_runner;

    RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_placement_policy_test";
    cfg.acceptXmemFlag = true;
    cfg.acceptPositionalXmem = true;

    const std::vector<CaseSpec> cases = {
        {"xmem_semantics_decoding", "policy", nullptr, kDepCpu, true, false, false,
         "GDKX XMem bandwidth and graphics semantics decoding", &WrapVoidCase<TestGdkxXMemSemanticsDecoding>},
        {"unknown_metadata_legacy", "policy", nullptr, kDepCpu, true, false, false,
         "Unknown XMem metadata preserves legacy placement", &WrapVoidCase<TestUnknownMetadataPreservesLegacyBehavior>},
        {"discrete_gpu_optimal_l1", "policy", nullptr, kDepCpu, true, false, false,
         "Discrete GPU-optimal bandwidth stays in L1", &WrapVoidCase<TestDiscreteGpuOptimalBandwidthStaysInL1>},
        {"inplace_synthetic_uav_boundaries", "policy", nullptr, kDepCpu, true, false, false,
         "InPlace and synthetic UAV safety boundaries", &WrapVoidCase<TestInPlaceAndSyntheticUavSafetyBoundaries>},
        {"requested_heap_props_uma", "policy", nullptr, kDepCpu, true, false, false,
         "Requested heap properties and UMA coherency", &WrapVoidCase<TestRequestedHeapPropertiesAndUmaCoherency>},
        {"resource_creation_fallback", "policy", nullptr, kDepCpu, true, false, false,
         "Resource creation capability fallback ladder", &WrapVoidCase<TestResourceCreationCapabilityFallback>},
        {"placed_resource_policy_delta", "policy", nullptr, kDepCpu, true, false, false,
         "Placed resource policy delta checks", &WrapVoidCase<TestPlacedResourcePolicyDelta>},
        {"inplace_imported_bytes", "policy", nullptr, kDepCpu, true, false, false,
         "InPlace imported bytes accounting telemetry", &WrapVoidCase<TestInPlaceImportedBytes>},
        {"readonly_non_inplace_l0", "policy", nullptr, kDepCpu, true, false, false,
         "Read-only non-InPlace L0 routing safety", &WrapVoidCase<TestReadOnlyNonInPlaceL0Routing>},
        {"gpu_owned_alias_pool_policy", "alias_pool", nullptr, kDepCpu, true, false, false,
         "GPU-owned alias-pool metadata and placement", &WrapVoidCase<TestGpuOwnedAliasPoolMetadataAndPlacement>},
        {"alias_pool_gpu", "alias_pool", nullptr, kDepGpu, true, false, false,
         "ScarlettAliasPoolHeap GPU oracles (PFN, buffers, late, remap, Tier-1, topology)", &TestAliasPoolHeapGpuOracles},
        {"alias_pool_step2_regressions", "alias_pool", nullptr, kDepGpu, true, false, false,
         "Step 2 M1-1..M1-3 regressions (page-aligned VA, ceil PFN, direct WritableBufferFamily, global ALIASING)", &TestAliasPoolStep2Regressions},
        {"alias_pool_c02_gpu_oracles", "alias_pool", nullptr, kDepGpu, true, false, false,
         "C02 real-GPU bidirectional canary, in-flight remap retirement, Tier-1, pre-batch VA reject, zero-leak", &TestAliasPoolC02GpuOracles},
        {"alias_pool_same_va_aba_gpu", "alias_pool", nullptr, kDepGpu, true, false, false,
         "Same-VA reservation destroy/rebuild (ABA) via PFN probe, in-flight retention, control reservation, heap drain", &TestAliasPoolSameVaReservationRebuildGpu},
        {"live_xmem_metadata", "xmem", nullptr, kDepXmem, true, false, false,
         "Live xmem.dll metadata, remap, holes, and alias-pool reservation", &TestLiveXMemMetadata},
    };

    return RunSuiteWide(cfg, cases, argc, argv);
}
