#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace pc_compat::scarlett_compute { class ComputeCommandRecording; }
namespace pc_compat { class ScarlettDescriptorBridge; }

namespace pc_compat::hwrt {

struct CompactionReadbackBatch;
void StampCompactionReadback(const std::shared_ptr<CompactionReadbackBatch>& batch,
    ID3D12Fence* fence, uint64_t value) noexcept;
void RetireCompactionReadback(const std::shared_ptr<CompactionReadbackBatch>& batch) noexcept;

// Console ABI structures matching XboxBvhBuilder.dll x64 layout verbatim.
#pragma pack(push, 8)
struct XboxBuildInputs {
    uint32_t kind;        // 0 = TOP_LEVEL, 1 = BOTTOM_LEVEL
    uint32_t flags;       // D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS (+ console bits)
    uint32_t numDescs;
    uint32_t descsLayout; // 0 = ARRAY, 1 = ARRAY_OF_POINTERS
    uint64_t descs;       // InstanceDescs GPU VA (TLAS) or pointer to XboxGeometryDesc[*] (BLAS)
};
static_assert(sizeof(XboxBuildInputs) == 0x18u);

struct XboxGeometryDesc {
    uint32_t kind;  // 0 = TRIANGLES, 1 = PROCEDURAL_PRIMITIVE_AABBS
    uint32_t flags; // D3D12_RAYTRACING_GEOMETRY_FLAGS
    uint64_t data[6];
};
static_assert(sizeof(XboxGeometryDesc) == 0x38u);

struct XboxBuildDesc {
    uint64_t destVa;
    XboxBuildInputs inputs;
    uint64_t sourceVa;
    uint64_t scratchVa;
};
static_assert(sizeof(XboxBuildDesc) == 0x30u);

struct XboxPostbuildDesc {
    uint64_t destBuffer;
    uint32_t infoType; // 0 = COMPACTED_SIZE, 1 = TOOLS_VISUALIZATION, 2 = SERIALIZATION, 3 = CURRENT_SIZE
    uint32_t pad;
};
static_assert(sizeof(XboxPostbuildDesc) == 0x10u);

struct XboxBatchedBuildDesc2 {
    XboxBuildDesc desc;
    uint32_t numPostbuildInfoDescs;
    uint32_t pad;
    const XboxPostbuildDesc* postbuildInfoDescs;
    uint64_t streamDesc[2];
};
static_assert(sizeof(XboxBatchedBuildDesc2) == 0x50u);

struct XboxPrebuildInfo {
    uint64_t resultDataMaxSize;
    uint64_t scratchDataSize;
    uint64_t updateScratchDataSize;
};
static_assert(sizeof(XboxPrebuildInfo) == 0x18u);
#pragma pack(pop)

// Narrow C ABI vtable exported by d3d12_xs.dll (BoxPcXsHwRtQueryApiV1) and
// loaded dynamically via GetModuleHandleW / GetProcAddress by XboxBvhBuilder.dll.
struct BoxPcXsHwRtApiV1 {
    uint32_t structSize;
    uint32_t version;
    void(__stdcall* onBuilderCreated)(void* xboxDevice, bool rehydrateOnly) noexcept;
    void(__stdcall* onBuilderDestroyed)() noexcept;
    void(__stdcall* getPrebuildInfo)(
        const XboxBuildInputs* inputs,
        const void* streamDesc,
        XboxPrebuildInfo* outInfo) noexcept;
    void(__stdcall* buildSingle)(
        void* xboxCmdList,
        const XboxBuildDesc* desc,
        uint32_t numPostbuild,
        const XboxPostbuildDesc* postbuild) noexcept;
    void(__stdcall* buildBatched2)(
        void* xboxCmdList,
        uint32_t numDescs,
        const XboxBatchedBuildDesc2* descs) noexcept;
    void(__stdcall* copyAs)(
        void* xboxCmdList,
        uint64_t destVa,
        uint64_t srcVa,
        uint32_t mode) noexcept;
    HRESULT(__stdcall* rehydrateBatched2)(
        void* xboxCmdList,
        uint32_t numDescs,
        const XboxBuildDesc* descs,
        const uint64_t* srcVas) noexcept;
    bool(__stdcall* queryReady)(
        void* xboxDevice,
        uint64_t* outDummyTlasGpuVa) noexcept;
    void(__stdcall* releaseDevice)(
        void* xboxDevice) noexcept;
};

inline constexpr uint32_t kBoxPcXsHwRtApiVersion = 1u;

struct HwRtBackingTotals {
    uint64_t liveCount = 0ull;
    uint64_t liveBytes = 0ull;
    uint64_t allocatedBytes = 0ull;
    uint64_t releasedBytes = 0ull;
};

// Native allocation sizes, independent of segment residency and VRAM budgets.
struct HwRtMemorySnapshot {
    bool enabled = false;
    bool ownersSampled = false;
    uint64_t trackingFailures = 0ull;
    HwRtBackingTotals blas;
    HwRtBackingTotals tlas;
    HwRtBackingTotals scratch;
    HwRtBackingTotals upload;
    uint64_t activeAsEntries = 0ull;
    uint64_t retiredAsEntries = 0ull;
    uint64_t pinnedBlasVectorBytes = 0ull;
};

struct HwRtTelemetrySnapshot {
    bool active = false;
    bool initOk = false;
    uint64_t initFails = 0ull;
    uint64_t blasBuilds = 0ull;
    uint64_t blasRefits = 0ull;
    uint64_t tlasBuilds = 0ull;
    uint64_t rehydrates = 0ull;
    uint64_t copies = 0ull;
    uint64_t bindHits = 0ull;
    uint64_t bindDummyFallback = 0ull;
    uint64_t bindFails = 0ull;
    uint64_t blasGeomsBuilt = 0ull;
    uint64_t blasGeomsSkipped = 0ull;
    uint64_t blasEmptySkipped = 0ull;
    uint64_t blasFixupRollbacks = 0ull;
    uint64_t tlasRemapTableDrops = 0ull;
    uint64_t slabResolved = 0ull;
    uint64_t asSlabBackingBytes = 0ull;
    uint64_t asSlabLiveBytes = 0ull;
    uint64_t unmapAliasEvicts = 0ull;
    uint64_t tlasRemapCacheHits = 0ull;
    HwRtMemorySnapshot memory;
};

// Runtime feature gates & device capability queries.
[[nodiscard]] bool IsHwRtRefitEnabledByEnv() noexcept;
[[nodiscard]] bool DeviceSupportsHwRtTier11(ID3D12Device* device) noexcept;
[[nodiscard]] bool IsHwRtActiveForDevice(ID3D12Device* device) noexcept;
[[nodiscard]] HwRtTelemetrySnapshot SnapshotHwRtTelemetry() noexcept;

// Bounded raw data for one BLAS. Its prefix is one uint32 byte offset per
// native geometry. A zero offset denotes geometry with no triangle data.
struct NativeBlasGeometryView {
    ID3D12Resource* resource = nullptr;
    uint64_t firstByte = 0ull;
    uint64_t byteSize = 0ull;
};

struct NativeTlasBinding {
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
    D3D12_GPU_VIRTUAL_ADDRESS triangleInstancesGpuVa = 0ull;
    uint32_t geometryHeapBase = 0u;
    NativeBlasGeometryView triangleInstances;
    // RayQuery InstanceIndex addresses a uint32 ordinal into these views.
    // The TLAS recording hold keeps the buffer and this span alive.
    std::span<const NativeBlasGeometryView> triangleBlases;
};

struct DynamicTlasBinding {
    uint64_t titleVa = 0ull;
    NativeTlasBinding binding;
    // A dynamic table publishes the captured version directly and retains
    // this owner with its descriptor ranges until the submission's fence.
    Microsoft::WRL::ComPtr<IUnknown> version;
};

// Resolves and pins the exact TLAS version (including every BLAS slice in its
// remap snapshot) on the recording before exposing its GPU VA. An unbuilt/zero
// VA binds the empty TLAS, with no BLAS dependencies.
[[nodiscard]] bool ResolveTlasForShaderBind(
    ID3D12Device* device,
    uint64_t consoleTlasVa,
    scarlett_compute::ComputeCommandRecording& recording,
    D3D12_GPU_VIRTUAL_ADDRESS& outGpuVa) noexcept;
[[nodiscard]] bool ResolveTlasForShaderBind(
    ID3D12Device* device,
    uint64_t consoleTlasVa,
    scarlett_compute::ComputeCommandRecording& recording,
    NativeTlasBinding& out) noexcept;
[[nodiscard]] bool ResolveTlasForTriangleBind(
    ID3D12Device* device,
    uint64_t consoleTlasVa,
    const ScarlettDescriptorBridge& descriptors,
    ID3D12DescriptorHeap* visibleHeap,
    scarlett_compute::ComputeCommandRecording& recording,
    NativeTlasBinding& out) noexcept;
[[nodiscard]] uint64_t CurrentTlasMapGeneration() noexcept;
[[nodiscard]] bool SnapshotDynamicTlasBindings(
    ID3D12Device* device, std::vector<DynamicTlasBinding>& bindings) noexcept;

// Lifecycle hooks called on PresentX, XMem unmap eviction, and device teardown.
void NotifyHwRtFramePresented(uint64_t frameIndex) noexcept;
void NotifyHwRtRangeUnmapped(uint64_t consoleVa, uint64_t byteSize) noexcept;
void ReleaseHwRtResourcesForDevice(ID3D12Device* device) noexcept;

struct ResolvedHostBuffer {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    Microsoft::WRL::ComPtr<ID3D12Resource> titleProxy;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
    uint64_t offsetBytes = 0ull;
    uint64_t titleOffsetBytes = 0ull;
    uint64_t remainingBytes = 0ull;
};

// Reusable production HWRT helpers (meshlet index decoding, instance remap shader/hash,
// console buffer resolution, and postbuild info emission).
[[nodiscard]] bool DecodeMeshletIndexBuffer(
    uint64_t ibVa,
    uint32_t indexCount,
    uint32_t vertexCount,
    uint64_t rawVertexStride,
    uint16_t* outIndices,
    uint32_t maxIndices,
    uint32_t& outIndexCount) noexcept;
[[nodiscard]] std::string_view RemapInstancesShaderHlsl() noexcept;
[[nodiscard]] uint32_t HashConsoleAsVa(uint64_t consoleVa) noexcept;
[[nodiscard]] bool ResolveConsoleBuffer(
    ID3D12Device* device,
    void* scarlettCmdList,
    uint64_t consoleVa,
    uint64_t requiredBytes,
    ResolvedHostBuffer& out) noexcept;
void EmitPostbuildInfos(
    ID3D12Device* device,
    void* scarlettCmdList,
    D3D12_GPU_VIRTUAL_ADDRESS asGpuVa,
    uint64_t resultMaxSize,
    const XboxPostbuildDesc* descs,
    uint32_t numDescs) noexcept;

} // namespace pc_compat::hwrt

extern "C" const pc_compat::hwrt::BoxPcXsHwRtApiV1* __stdcall BoxPcXsHwRtQueryApiV1() noexcept;
