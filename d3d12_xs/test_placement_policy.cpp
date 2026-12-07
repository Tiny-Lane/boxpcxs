#include "memory/scarlett_memory_domains.h"
#include "memory/scarlett_upload_policy.h"
#include "scarlett_resource_format_policy.h"

#include <cstdio>
#include <cstdlib>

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
        CHECK(!dec.placement.deferGpuLanding);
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

    // 4. GPU write domain classification matches existing flags.
    {
        ScarlettResourcePlacementRequest uavReq{};
        uavReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        uavReq.flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        CHECK(IsScarlettResourceGpuWriteDomain(uavReq));

        ScarlettResourcePlacementRequest srvTex{};
        srvTex.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        CHECK(!IsScarlettResourceGpuWriteDomain(srvTex));

        ScarlettResourcePlacementRequest rtTex{};
        rtTex.dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtTex.flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        CHECK(IsScarlettResourceGpuWriteDomain(rtTex));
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
        headroom.dynamicSystemStagingCapBytes = 96ull * 1024ull * 1024ull;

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
        CHECK(dec.shouldReclaimL1);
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
        CHECK(dec.shouldReclaimL1);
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
        CHECK(!dec.placement.deferGpuLanding);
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

    // 1. Requested READBACK heap maps to SystemReadbackHeap / COPY_DEST.
    {
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 64ull * 1024ull;
        req.requestedHeapProperties = MakeHeapProps(D3D12_HEAP_TYPE_READBACK);

        const auto dec = DecideScarlettResourcePlacement(req, discreteEnv);
        CHECK(dec.strategy == ScarlettBackingStrategy::SystemReadbackHeap);
        CHECK(dec.initialState == D3D12_RESOURCE_STATE_COPY_DEST);
        CHECK(!dec.isDefaultHeap);
        CHECK(!dec.allowSyntheticUavFlag);
    }

    // 2. Requested CUSTOM WRITE_COMBINE without titleAddress uses ReBAR GPU_UPLOAD when within limit,
    //    and SystemUploadHeap when exceeding limit.
    {
        ScarlettResourcePlacementRequest smallReq{};
        smallReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        smallReq.byteSize = 1024ull * 1024ull;
        smallReq.requestedHeapProperties = MakeHeapProps(
            D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE, D3D12_MEMORY_POOL_L0);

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
        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 1024ull * 1024ull;
        req.requestedHeapProperties = MakeHeapProps(
            D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0);

        const auto dec = DecideScarlettResourcePlacement(req, discreteEnv);
        CHECK(dec.strategy == ScarlettBackingStrategy::DefaultL1);
        CHECK(dec.isDefaultHeap);
    }

    // 4. CacheCoherentUMA with requested UPLOAD selects UmaWriteBackL0.
    {
        ScarlettPlacementEnvironment coherentUma{};
        coherentUma.architecture.uma = true;
        coherentUma.architecture.cacheCoherentUma = true;

        ScarlettResourcePlacementRequest req{};
        req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        req.byteSize = 1024ull * 1024ull;
        req.requestedHeapProperties = MakeHeapProps(D3D12_HEAP_TYPE_UPLOAD);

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
    D3D12_RESOURCE_DESC requested{};
    requested.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    requested.Width = 256u;
    requested.Height = 256u;
    requested.DepthOrArraySize = 1u;
    requested.MipLevels = 1u;
    requested.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    requested.SampleDesc = {4u, 0u};
    requested.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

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
    D3D12_RESOURCE_DESC depthArray{};
    depthArray.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    depthArray.Width = 512u;
    depthArray.Height = 512u;
    depthArray.DepthOrArraySize = 6u;
    depthArray.MipLevels = 1u;
    depthArray.Format = DXGI_FORMAT_R16_TYPELESS;
    depthArray.SampleDesc = {1u, 0u};
    depthArray.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x80300006u);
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

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = 256ull * 1024ull;
    buffer.Height = 1u;
    buffer.DepthOrArraySize = 1u;
    buffer.MipLevels = 1u;
    buffer.SampleDesc = {1u, 0u};
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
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

void TestLiveXMemMetadata(const wchar_t* dllPath) noexcept {
    HMODULE dll = LoadLibraryW(dllPath);
    if (!dll) {
        CHECK(dll != nullptr);
        return;
    }
    using AllocFn = void* (WINAPI*)(void*, SIZE_T, DWORD, ULONGLONG, DWORD);
    const auto allocate = reinterpret_cast<AllocFn>(GetProcAddress(dll, "XMemVirtualAlloc"));
    CHECK(allocate != nullptr);
    if (!allocate) return;
    constexpr UINT64 page = 65536;
    auto* p = static_cast<unsigned char*>(allocate(nullptr, page * 2,
        MEM_RESERVE | MEM_COMMIT, 7ull, PAGE_READWRITE | kPageGraphicsReadOnly));
    CHECK(p != nullptr);
    if (!p) return;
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
    if (!allocPhysical || !freePhysical || !map) return;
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
    std::puts("PASS: live dynamic XMem placement hints, mixed spans, holes and remap");
    // Keep the module loaded: mapped_identity caches exported function addresses.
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

} // namespace

int wmain(int argc, wchar_t** argv) {
    TestGdkxXMemSemanticsDecoding();
    TestUnknownMetadataPreservesLegacyBehavior();
    TestDiscreteGpuOptimalBandwidthStaysInL1();
    TestInPlaceAndSyntheticUavSafetyBoundaries();
    TestRequestedHeapPropertiesAndUmaCoherency();
    TestResourceCreationCapabilityFallback();
    TestPlacedResourcePolicyDelta();
    TestInPlaceImportedBytes();
    TestReadOnlyNonInPlaceL0Routing();
    if (argc > 1) TestLiveXMemMetadata(argv[1]);
    else std::puts("SKIP: live XMem metadata (pass xmem.dll path)");

    if (g_failures != 0) {
        std::fprintf(stderr, "test_placement_policy: %d failure(s)\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("test_placement_policy: PASS\n");
    return EXIT_SUCCESS;
}
