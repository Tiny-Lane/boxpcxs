#include "scarlett_hwrt.h"
#include "scarlett_hwrt_test_access.h"
#include "scarlett_hwrt_triangle_snapshot.h"

#include "../core/binding/root_buffer_range.h"
#include "../core/cmdlist/cmdlist_barriers_state.h"
#include "../core/cmdlist/cmdlist_core_internal.h"
#include "../core/d3d12_xs_internal.h"
#include "../core/uma/uma_buffer_refresh.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../memory/scarlett_sparse_buffer_pool.h"
#include "../memory/scarlett_writable_buffer_use.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_registry.h"
#include "../memory/scarlett_physical_budget.h"
#include "../translated/translated_runtime_helpers.h"
#include "../uma_upload/uma_upload_memory.h"
#include "../../common/pc_compat_config.h"

#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pc_compat::hwrt {

// Read the final execution's postbuild results only after both GPU completion
// and recording retirement. A replay can rebuild the same GPU address with a
// different native layout even when the input geometry has not changed.
struct CompactionReadbackBatch {
    explicit CompactionReadbackBatch(size_t capacity) : sizes(capacity) {}

    uint64_t GetSize(size_t index) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!retired) return 0ull;
        ResolveLocked();
        return sizes[index];
    }

    void ResolveLocked() noexcept
    {
        if (!readback || !fence || !fenceValue || !count) return;
        const uint64_t completed = fence->GetCompletedValue();
        if (completed < fenceValue) return;
        if (completed != UINT64_MAX) {
            const D3D12_RANGE read{offset, offset + count * sizeof(uint64_t)};
            void* data = nullptr;
            if (SUCCEEDED(readback->Map(0u, &read, &data)) && data) {
                std::memcpy(sizes.data(), static_cast<std::byte*>(data) + offset,
                    count * sizeof(uint64_t));
                const D3D12_RANGE noWrite{};
                readback->Unmap(0u, &noWrite);
            }
        }
        readback.Reset();
        fence.Reset();
    }

    std::mutex mutex;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0ull;
    uint64_t offset = 0ull;
    size_t count = 0u;
    std::vector<uint64_t> sizes;
    bool retired = false;
};

void StampCompactionReadback(const std::shared_ptr<CompactionReadbackBatch>& batch,
    ID3D12Fence* fence, uint64_t value) noexcept
{
    std::lock_guard<std::mutex> lock(batch->mutex);
    // Replace the previous point even on a failed fence handoff. An older
    // execution's marker cannot establish the newest native write completed.
    batch->fence = fence;
    batch->fenceValue = value;
}

void RetireCompactionReadback(const std::shared_ptr<CompactionReadbackBatch>& batch) noexcept
{
    std::lock_guard<std::mutex> lock(batch->mutex);
    batch->retired = true;
    batch->ResolveLocked();
    if (!batch->fenceValue) batch->readback.Reset();
}

namespace {

using Microsoft::WRL::ComPtr;
using pc_compat::d3d12_internal::FastSehCopyCurrentProcessMemory;
using pc_compat::d3d12_internal::ScarlettCommandList;
using pc_compat::d3d12_internal::ScarlettDevice;
namespace cmdlist = pc_compat::d3d12_internal::cmdlist_core_detail;
namespace barrier_state = pc_compat::d3d12_internal::cmdlist_barrier_state;

// Console geometry compression formats used by XboxBvhBuilder inputs.
constexpr uint32_t kConsoleMeshletIndexFormat = 53u; // DXGI_FORMAT_R16_TYPELESS
constexpr uint32_t kConsoleQuant24VertexFormat = 16u; // DXGI_FORMAT_R32G32_FLOAT (24-24-16 quantized)

// A non-finite component becomes a quiet NaN in X, the DXR inactive-vertex encoding.
constexpr uint32_t kInfinityBits = 0x7F800000u;
constexpr uint32_t kQuietNanBits = 0x7FC00000u;

// HWRT linear kernels use a full D3D12-sized row before moving to Y.
void DispatchHwrtElements(ID3D12GraphicsCommandList* list, uint32_t count) noexcept
{
    constexpr uint32_t groupsPerRow = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
    constexpr uint32_t threadsPerGroup = 64u;
    constexpr uint32_t elementsPerRow = groupsPerRow * threadsPerGroup;
    list->Dispatch((std::min)((count - 1u) / threadsPerGroup + 1u, groupsPerRow),
        (count - 1u) / elementsPerRow + 1u, 1u);
}

// Lease pool parameters (fence-retired via IsComExclusivelyOwned).
constexpr uint64_t kMinLeaseBytes = 64ull * 1024ull;
constexpr size_t kMaxInFlightBufferLeases = 4096u;
constexpr uint64_t kMaxLeaseSpareBytes = 12ull * 1024ull * 1024ull;
constexpr uint64_t kMaxUploadLeaseSpareBytes = 4ull * 1024ull * 1024ull;
constexpr uint64_t kMaxTlasLeaseSpareBytes = 12ull * 1024ull * 1024ull;
constexpr uint64_t kIdleLeaseTrimFrames = 4ull;

constexpr uint64_t AlignUp64K(uint64_t bytes) noexcept
{
    constexpr uint64_t kAlign = 65536ull;
    return (bytes > (UINT64_MAX - (kAlign - 1ull))) ? bytes : ((bytes + (kAlign - 1ull)) & ~(kAlign - 1ull));
}

enum class HwRtBackingKind { Blas, Tlas, Scratch, Upload, Count };

struct HwRtBackingCounters {
    std::atomic<uint64_t> allocatedCount{0ull};
    std::atomic<uint64_t> releasedCount{0ull};
    std::atomic<uint64_t> allocatedBytes{0ull};
    std::atomic<uint64_t> releasedBytes{0ull};

    HwRtBackingTotals Snapshot() const noexcept
    {
        // Read retirements first so allocations concurrent with this sample
        // cannot make an already retired allocation look unaccounted for.
        const uint64_t retiredBytes = releasedBytes.load(std::memory_order_acquire);
        const uint64_t retiredCount = releasedCount.load(std::memory_order_acquire);
        const uint64_t createdBytes = allocatedBytes.load(std::memory_order_relaxed);
        const uint64_t createdCount = allocatedCount.load(std::memory_order_relaxed);
        return {createdCount - retiredCount, createdBytes - retiredBytes, createdBytes, retiredBytes};
    }
};

std::array<HwRtBackingCounters, static_cast<size_t>(HwRtBackingKind::Count)> g_hwrtBackingCounters{};
std::atomic<uint64_t> g_hwrtMemoryTrackingFailures{0ull};
std::atomic<uint64_t> g_hwrtPinnedBlasVectorBytes{0ull};

bool HwRtMemoryTelemetryEnabled() noexcept
{
    static const bool enabled = pc_compat::ReadEnvBoolFlag(L"PC_COMPAT_D3D12_HWRT_MEMORY_TELEMETRY");
    return enabled;
}

HwRtBackingCounters& BackingCounters(HwRtBackingKind kind) noexcept
{
    return g_hwrtBackingCounters[static_cast<size_t>(kind)];
}

// Attach at placed/committed HWRT buffer allocations for HWRT-local memory telemetry.
// Physical VRAM accounting into PhysicalMemoryAccount is owned by CardBufferHeapPool
// (TagSubHeap + RecordSubHeapPieceAlloc) and TagCommittedResource (zero double-counting).
class HwRtBackingTelemetryTag final : public IUnknown {
public:
    static void Attach(ID3D12Device& device, ID3D12Resource& resource, HwRtBackingKind kind) noexcept
    {
        if (!HwRtMemoryTelemetryEnabled()) return;
        const auto desc = resource.GetDesc();
        const uint64_t bytes = device.GetResourceAllocationInfo(1u, 1u, &desc).SizeInBytes;
        if (bytes == 0ull || bytes == UINT64_MAX) {
            g_hwrtMemoryTrackingFailures.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }

        constexpr GUID key{0x0eb4b305u, 0xb98au, 0x4500u,
            {0x94u, 0x85u, 0x73u, 0x98u, 0xe1u, 0xafu, 0x4bu, 0x98u}};
        auto& counters = BackingCounters(kind);
        ComPtr<HwRtBackingTelemetryTag> tag;
        tag.Attach(new (std::nothrow) HwRtBackingTelemetryTag(counters, bytes));
        if (!tag || FAILED(resource.SetPrivateDataInterface(key, tag.Get()))) {
            g_hwrtMemoryTrackingFailures.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }

        counters.allocatedBytes.fetch_add(bytes, std::memory_order_relaxed);
        counters.allocatedCount.fetch_add(1ull, std::memory_order_relaxed);
        tag->attached_ = true;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) delete this;
        return remaining;
    }

private:
    HwRtBackingTelemetryTag(HwRtBackingCounters& counters, uint64_t bytes) noexcept
        : counters_(counters), bytes_(bytes) {}

    ~HwRtBackingTelemetryTag() noexcept
    {
        if (!attached_) return;
        counters_.releasedBytes.fetch_add(bytes_, std::memory_order_release);
        counters_.releasedCount.fetch_add(1ull, std::memory_order_release);
    }

    HwRtBackingCounters& counters_;
    uint64_t bytes_;
    std::atomic<ULONG> refs_{1u};
    bool attached_ = false;
};

// ---------------------------------------------------------------------------
// Internal HLSL Compute Shaders (Stages 1, 2, 3) - zero static D3DCompile
// ---------------------------------------------------------------------------

constexpr char kSanitizeHlsl[] = R"hlsl(
cbuffer Params : register(b0)
{
    uint g_count;
    uint g_limit;
    uint g_srcBias;
    uint g_mode;
};
ByteAddressBuffer g_src : register(t0);
RWByteAddressBuffer g_dst : register(u0);

uint LoadIndexValue(uint idx)
{
    uint value = 0u;
    if (g_mode == 1u) {
        value = g_src.Load(g_srcBias + idx * 4u);
    } else {
        uint byteAt = g_srcBias + idx * 2u;
        uint word = g_src.Load(byteAt & ~3u);
        value = ((byteAt & 2u) != 0u) ? (word >> 16u) : (word & 0xFFFFu);
    }
    return value;
}

[numthreads(64, 1, 1)]
void ClampIbMain(uint3 tid : SV_DispatchThreadID)
{
    uint triIdx = tid.y * (65535u * 64u) + tid.x;
    if (triIdx >= g_count) {
        return;
    }
    uint3 tri = uint3(
        LoadIndexValue(triIdx * 3u),
        LoadIndexValue(triIdx * 3u + 1u),
        LoadIndexValue(triIdx * 3u + 2u));
    if (tri.x >= g_limit || tri.y >= g_limit || tri.z >= g_limit) {
        tri = uint3(0u, 0u, 0u);
    }
    g_dst.Store3(triIdx * 12u, tri);
}

[numthreads(64, 1, 1)]
void SanitizeVbMain(uint3 tid : SV_DispatchThreadID)
{
    uint vIdx = tid.y * (65535u * 64u) + tid.x;
    if (vIdx >= g_count) {
        return;
    }
    if (g_mode == 0u) {
        g_dst.Store(vIdx * 4u, g_src.Load(g_srcBias + vIdx * 4u));
        return;
    }
    uint byteAt = g_srcBias + vIdx * g_limit;
    uint3 pos = uint3(
        g_src.Load(byteAt),
        g_src.Load(byteAt + 4u),
        (g_mode >= 3u) ? g_src.Load(byteAt + 8u) : 0u);
    uint3 mag = pos & 0x7FFFFFFFu;
    if (any(mag >= 0x7F800000u)) {
        pos = uint3(0x7FC00000u, 0x7FC00000u, 0x7FC00000u);
    }
    g_dst.Store3(vIdx * 12u, pos);
}
)hlsl";

constexpr char kRemapInstancesHlsl[] = R"hlsl(
cbuffer Params : register(b0)
{
    uint g_numInstances;
    uint g_tableMask;
    uint g_srcBias;
    uint g_writeTriangleInstances;
};
ByteAddressBuffer g_src : register(t0);
ByteAddressBuffer g_table : register(t1);
RWByteAddressBuffer g_dst : register(u0);

uint HashConsoleVa(uint lo, uint hi)
{
    uint h = lo ^ (hi * 0x9E3779B9u);
    h ^= (h >> 16u);
    h *= 0x85EBCA6Bu;
    h ^= (h >> 13u);
    h *= 0xC2B2AE35u;
    h ^= (h >> 16u);
    return h;
}

[numthreads(64, 1, 1)]
void RemapInstancesMain(uint3 tid : SV_DispatchThreadID)
{
    uint idx = tid.y * (65535u * 64u) + tid.x;
    if (idx >= g_numInstances) {
        return;
    }
    uint srcOff = g_srcBias + idx * 64u;
    uint dstOff = idx * 64u;

    uint4 d0 = g_src.Load4(srcOff + 0u);
    uint4 d1 = g_src.Load4(srcOff + 16u);
    uint4 d2 = g_src.Load4(srcOff + 32u);
    uint4 d3 = g_src.Load4(srcOff + 48u);

    // D3D12_RAYTRACING_INSTANCE_DESC dword 13 packs InstanceContributionToHitGroupIndex (23:0)
    // and InstanceFlags (31:24); strip Xbox-only upper flag bits (e.g. 0xC0) beyond bits 0..3.
    d3.y &= 0x0FFFFFFFu;

    uint cLo = d3.z;
    uint cHi = d3.w;
    uint hLo = 0u;
    uint hHi = 0u;
    uint blasIndex = 0xFFFFFFFFu;
    bool found = false;

    if ((cLo | cHi) != 0u) {
        uint slot = HashConsoleVa(cLo, cHi) & g_tableMask;
        [loop]
        for (uint step = 0u; step <= g_tableMask; ++step) {
            uint at = (slot + step) & g_tableMask;
            uint entryOffset = at * (g_writeTriangleInstances != 0u ? 32u : 16u);
            uint4 entry = g_table.Load4(entryOffset);
            if ((entry.x | entry.y) == 0u) {
                break;
            }
            if (entry.x == cLo && entry.y == cHi) {
                hLo = entry.z;
                hHi = entry.w;
                found = ((hLo | hHi) != 0u);
                if (g_writeTriangleInstances != 0u) {
                    blasIndex = g_table.Load(entryOffset + 16u);
                }
                break;
            }
        }
    }

    if (found) {
        d3.z = hLo;
        d3.w = hHi;
    } else {
        // Mask off InstanceMask (bits 31:24 of dword 12) and clear AccelerationStructure VA.
        d3.x &= 0x00FFFFFFu;
        d3.z = 0u;
        d3.w = 0u;
    }

    g_dst.Store4(dstOff + 0u, d0);
    g_dst.Store4(dstOff + 16u, d1);
    g_dst.Store4(dstOff + 32u, d2);
    g_dst.Store4(dstOff + 48u, d3);
    if (g_writeTriangleInstances != 0u) {
        // RayQuery InstanceIndex is the ordinal of the native instance desc.
        g_dst.Store(g_numInstances * 64u + idx * 4u, blasIndex);
    }
}
)hlsl";

uint64_t TryAliasConsoleVa(uint64_t va) noexcept
{
    if (va < 0x10000ull) {
        return 0ull;
    }
    const uint64_t alias = pc_compat::TranslateScarlettUmaAlias(va);
    return (alias >= 0x10000ull && alias != va) ? alias : 0ull;
}

uint32_t HashConsoleVaCpu(uint64_t va) noexcept
{
    const uint32_t lo = static_cast<uint32_t>(va);
    const uint32_t hi = static_cast<uint32_t>(va >> 32u);
    uint32_t h = lo ^ (hi * 0x9E3779B9u);
    h ^= (h >> 16u);
    h *= 0x85EBCA6Bu;
    h ^= (h >> 13u);
    h *= 0xC2B2AE35u;
    h ^= (h >> 16u);
    return h;
}

uint64_t AlignUp256(uint64_t v) noexcept
{
    const uint64_t clamped = (v < 256ull) ? 256ull : v;
    return (clamped + 255ull) & ~255ull;
}

uint64_t NextLeaseBucket(uint64_t bytes) noexcept
{
    uint64_t b = (bytes < kMinLeaseBytes) ? kMinLeaseBytes : bytes;
    if (b > (1ull << 62u)) {
        return b;
    }
    return std::bit_ceil(b);
}

bool CaptureTriangleSnapshots() noexcept
{
    static const bool enabled = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_HWRT_TRIANGLES", value, 2u) == 1u &&
            value[0] == L'1';
    }();
    return enabled;
}

D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS MaskPcBuildFlags(
    uint32_t consoleFlags, bool allowCompaction) noexcept
{
    uint32_t f = consoleFlags & 0x3Fu;
    if (allowCompaction) {
        f |= static_cast<uint32_t>(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION);
    }
    if ((f & 0x4u) != 0u && (f & 0x8u) != 0u) {
        f &= ~0x8u; // D3D12 forbids PREFER_FAST_TRACE and PREFER_FAST_BUILD together.
    }
    return static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS>(f);
}

DXGI_FORMAT MapConsoleVertexFormat(uint32_t consoleFmt) noexcept
{
    switch (consoleFmt) {
    case 1u:  // R32G32B32A32_TYPELESS
    case 2u:  // R32G32B32A32_FLOAT
    case 5u:  // R32G32B32_TYPELESS
    case 6u:  // R32G32B32_FLOAT
    case kConsoleQuant24VertexFormat:
        return DXGI_FORMAT_R32G32B32_FLOAT;
    case 15u: // R32G32_TYPELESS
        return DXGI_FORMAT_R32G32_FLOAT;
    default:
        return static_cast<DXGI_FORMAT>(consoleFmt);
    }
}

DXGI_FORMAT MapConsoleIndexFormat(uint32_t consoleFmt) noexcept
{
    switch (consoleFmt) {
    case 0u:
        return DXGI_FORMAT_UNKNOWN;
    case 39u: // R32_TYPELESS
    case 42u: // R32_UINT
        return DXGI_FORMAT_R32_UINT;
    case kConsoleMeshletIndexFormat:
    case 57u: // R16_UINT
        return DXGI_FORMAT_R16_UINT;
    default:
        return static_cast<DXGI_FORMAT>(consoleFmt);
    }
}

uint64_t DxrVertexAlignment(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return 4ull;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16_UNORM:
        return 2ull;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8_SNORM:
        return 1ull;
    default:
        return 0ull;
    }
}

uint64_t DxrVertexElementBytes(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32_FLOAT:    return 12ull;
    case DXGI_FORMAT_R32G32_FLOAT:       return 8ull;
    // DXR consumes XYZ only. A packed stream may omit the alpha component.
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM: return 6ull;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:  return 4ull;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:     return 3ull;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:         return 2ull;
    default:                             return 0ull;
    }
}

bool IsFloat32VertexFormat(uint32_t consoleFmt) noexcept
{
    return consoleFmt == 1u || consoleFmt == 2u || consoleFmt == 5u ||
           consoleFmt == 6u || consoleFmt == 15u;
}

uint32_t Float32VertexComponents(uint32_t consoleFmt) noexcept
{
    return (consoleFmt == 15u) ? 2u : 3u;
}

void SanitizePositionCpu(float p[3]) noexcept
{
    uint32_t bits[3]{};
    std::memcpy(bits, p, sizeof(bits));
    if ((bits[0] & 0x7FFFFFFFu) >= kInfinityBits ||
        (bits[1] & 0x7FFFFFFFu) >= kInfinityBits ||
        (bits[2] & 0x7FFFFFFFu) >= kInfinityBits) {
        const uint32_t nan3[3]{kQuietNanBits, kQuietNanBits, kQuietNanBits};
        std::memcpy(p, nan3, sizeof(nan3));
    }
}

void AppendAligned16(std::vector<uint8_t>& stage, uint64_t& outOffset)
{
    const size_t rem = stage.size() & 15u;
    if (rem != 0u) {
        stage.resize(stage.size() + (16u - rem), 0u);
    }
    outOffset = static_cast<uint64_t>(stage.size());
}

template <typename AllocOutFn>
bool DecodeMeshletIndexBufferCore(
    uint64_t ibVa,
    uint32_t indexCount,
    uint32_t vertexCount,
    uint64_t rawVertexStride,
    AllocOutFn&& allocOut,
    uint32_t& outIndexCount)
{
    outIndexCount = 0u;
    const uint64_t base = ibVa & ~3ull;
    const uint32_t reqTris = indexCount / 3u;
    const bool swapWinding = (rawVertexStride & 0x8000ull) != 0ull;
    if (base < 0x10000ull || reqTris == 0u || vertexCount == 0u) {
        return false;
    }
    uint32_t hdr[3]{};
    if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(base, hdr, sizeof(hdr))) {
        return false;
    }
    const uint32_t numMeshlets = hdr[0] & 0x1FFFFu;
    const uint32_t numPackedTris = hdr[1];
    const uint32_t tris = (std::min)(reqTris, numPackedTris);
    if (numMeshlets == 0u || tris == 0u) {
        return false;
    }

    const uint64_t meshletBytes = static_cast<uint64_t>(numMeshlets) * 16ull;
    const uint64_t packedTrisOff = 12ull + meshletBytes;
    const uint64_t packedTrisBytes = static_cast<uint64_t>(numPackedTris) * 4ull;
    const uint64_t vertexIndicesOff = packedTrisOff + packedTrisBytes;
    if (vertexIndicesOff > UINT64_MAX - base) {
        return false;
    }

    std::vector<uint32_t> meshletHdrs(static_cast<size_t>(numMeshlets) * 4u);
    if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
            base + 12ull, meshletHdrs.data(), static_cast<size_t>(meshletBytes))) {
        return false;
    }
    std::vector<uint32_t> packedTris(static_cast<size_t>(tris));
    if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
            base + packedTrisOff, packedTris.data(), static_cast<size_t>(tris) * 4u)) {
        return false;
    }

    // Compute exact maximum referenced vertex-index entry from packedTris instead of
    // blind baseVi + 128u overshoot that could cross an unmapped page boundary.
    uint32_t maxViIdx = 0u;
    for (uint32_t t = 0u; t < tris; ++t) {
        const uint32_t packed = packedTris[t];
        const uint32_t mId = (packed >> 21u) & 0x7FFu;
        if (mId >= numMeshlets) {
            continue;
        }
        const uint32_t i0 = packed & 0x7Fu;
        const uint32_t i1 = (packed >> 7u) & 0x7Fu;
        const uint32_t i2 = (packed >> 14u) & 0x7Fu;
        const uint32_t m0 = meshletHdrs[static_cast<size_t>(mId) * 4u + 0u];
        const uint32_t m1 = meshletHdrs[static_cast<size_t>(mId) * 4u + 1u];
        const uint32_t baseVi = ((m0 << 2u) & 0x10000u) | (m1 & 0xFFFFu);
        const uint32_t endIdx = baseVi + (std::max)(i0, (std::max)(i1, i2)) + 1u;
        if (endIdx > maxViIdx) {
            maxViIdx = endIdx;
        }
    }
    if (maxViIdx == 0u) {
        return false;
    }

    // Copy the vertex-index array; if tail hits an unmapped page, trim at the exact
    // 4 KiB page boundary instead of halving viCount and truncating valid geometry.
    std::vector<uint16_t> viTable(maxViIdx, 0u);
    size_t viCount = 0u;
    const size_t totalViBytes = static_cast<size_t>(maxViIdx) * sizeof(uint16_t);
    const uint64_t vertexIndicesVa = base + vertexIndicesOff;
    if (totalViBytes > UINT64_MAX - vertexIndicesVa) {
        return false;
    }
    if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
            vertexIndicesVa, viTable.data(), totalViBytes)) {
        viCount = maxViIdx;
    } else {
        uint8_t* const dstBytes = reinterpret_cast<uint8_t*>(viTable.data());
        size_t copiedBytes = 0u;
        while (copiedBytes < totalViBytes) {
            const uint64_t curVa = vertexIndicesVa + copiedBytes;
            const size_t toPageEnd = 4096u - static_cast<size_t>(curVa & 4095ull);
            const size_t step = (std::min)(toPageEnd, totalViBytes - copiedBytes);
            if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                    curVa, dstBytes + copiedBytes, step)) {
                break;
            }
            copiedBytes += step;
        }
        viCount = copiedBytes / sizeof(uint16_t);
    }
    if (viCount == 0u) {
        return false;
    }

    uint16_t* const dst = allocOut(tris);
    if (!dst) {
        return false;
    }

    for (uint32_t t = 0u; t < tris; ++t) {
        const uint32_t packed = packedTris[t];
        uint32_t i0 = packed & 0x7Fu;
        const uint32_t i1 = (packed >> 7u) & 0x7Fu;
        uint32_t i2 = (packed >> 14u) & 0x7Fu;
        const uint32_t mId = (packed >> 21u) & 0x7FFu;
        if (mId >= numMeshlets) {
            continue;
        }
        // Console vertexStride bit 15 swaps corners 0 and 2 of packed meshlet triangles.
        if (swapWinding) {
            std::swap(i0, i2);
        }
        const uint32_t m0 = meshletHdrs[static_cast<size_t>(mId) * 4u + 0u];
        const uint32_t m1 = meshletHdrs[static_cast<size_t>(mId) * 4u + 1u];
        const uint32_t baseVi = ((m0 << 2u) & 0x10000u) | (m1 & 0xFFFFu);
        const uint32_t maxLoc = (std::max)(i0, (std::max)(i1, i2));
        if (baseVi + maxLoc >= viCount) {
            continue;
        }
        const uint16_t v0 = viTable[baseVi + i0];
        const uint16_t v1 = viTable[baseVi + i1];
        const uint16_t v2 = viTable[baseVi + i2];
        if (v0 >= vertexCount || v1 >= vertexCount || v2 >= vertexCount) {
            continue;
        }
        dst[static_cast<size_t>(t) * 3u + 0u] = v0;
        dst[static_cast<size_t>(t) * 3u + 1u] = v1;
        dst[static_cast<size_t>(t) * 3u + 2u] = v2;
    }

    outIndexCount = tris * 3u;
    return true;
}

bool DecodeMeshletIndexBufferCpu(
    uint64_t ibVa,
    uint32_t indexCount,
    uint32_t vertexCount,
    uint64_t rawVertexStride,
    std::vector<uint8_t>& stage,
    uint64_t& outStageOffset,
    uint32_t& outIndexCount)
{
    outStageOffset = 0ull;
    return DecodeMeshletIndexBufferCore(
        ibVa, indexCount, vertexCount, rawVertexStride,
        [&](uint32_t tris) -> uint16_t* {
            AppendAligned16(stage, outStageOffset);
            const size_t startSize = stage.size();
            stage.resize(startSize + static_cast<size_t>(tris) * 6u, 0u);
            return reinterpret_cast<uint16_t*>(stage.data() + startSize);
        },
        outIndexCount);
}

bool DecodeQuant24VertexBufferCpu(
    uint64_t vbVa,
    uint32_t vertexCount,
    uint64_t rawStride,
    std::vector<uint8_t>& stage,
    uint64_t& outStageOffset)
{
    outStageOffset = 0ull;
    const uint64_t stride = (std::max)(rawStride & 0x7FFFull, 8ull);
    if (vbVa < 0x10020ull || vertexCount == 0u) {
        return false;
    }
    uint32_t hdr[8]{};
    if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(vbVa - 0x20ull, hdr, sizeof(hdr))) {
        return false;
    }
    float bias[3]{};
    float scale[3]{};
    std::memcpy(bias, hdr, sizeof(bias));
    const uint32_t swizzle = hdr[3];
    std::memcpy(scale, hdr + 4u, sizeof(scale));
    for (int k = 0; k < 3; ++k) {
        if (!std::isfinite(bias[k]) || !std::isfinite(scale[k])) {
            return false;
        }
    }

    const uint64_t srcBytes = static_cast<uint64_t>(vertexCount - 1u) * stride + 8ull;
    const size_t originalStageSize = stage.size();
    const size_t padding = (16u - (originalStageSize & 15u)) & 15u;
    if (srcBytes > UINT64_MAX - vbVa || stage.max_size() - originalStageSize < padding ||
        vertexCount > (stage.max_size() - originalStageSize - padding) / 12u) {
        return false;
    }

    // Decode directly into the upload staging vector. The temporary copy is
    // a block of source vertices, independent of the geometry's total size.
    const size_t verticesPerBlock = 65536u / static_cast<size_t>(stride);
    const size_t firstBlockVertices = (std::min)(size_t{vertexCount}, verticesPerBlock);
    std::vector<uint8_t> rawVb((firstBlockVertices - 1u) * static_cast<size_t>(stride) + 8u);
    AppendAligned16(stage, outStageOffset);
    for (size_t decoded = 0u; decoded < vertexCount;) {
        const size_t block = (std::min)(verticesPerBlock, size_t{vertexCount} - decoded);
        const size_t blockBytes = (block - 1u) * static_cast<size_t>(stride) + 8u;
        if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                vbVa + decoded * stride, rawVb.data(), blockBytes)) {
            stage.resize(originalStageSize);
            outStageOffset = 0ull;
            return false;
        }
        const size_t startSize = stage.size();
        stage.resize(startSize + block * 12u);
        for (size_t i = 0u; i < block; ++i) {
            uint32_t words[2]{};
            std::memcpy(words, rawVb.data() + i * static_cast<size_t>(stride), sizeof(words));
            const uint32_t q0 = words[0] >> 8u;
            const uint32_t q1 = ((words[1] & 0xFFFFu) << 8u) | (words[0] & 0xFFu);
            const uint32_t q2 = words[1] >> 16u;
            const float a = std::fma(scale[0], static_cast<float>(q0), bias[0]);
            const float b = std::fma(scale[1], static_cast<float>(q1), bias[1]);
            const float c = std::fma(scale[2], static_cast<float>(q2), bias[2]);
            float pos[3]{};
            if (swizzle == 0u) {
                pos[0] = c; pos[1] = b; pos[2] = a;
            } else if (swizzle == 1u) {
                pos[0] = b; pos[1] = c; pos[2] = a;
            } else {
                pos[0] = a; pos[1] = b; pos[2] = c;
            }
            SanitizePositionCpu(pos);
            std::memcpy(stage.data() + startSize + i * 12u, pos, sizeof(pos));
        }
        decoded += block;
    }
    return true;
}

struct OwnedGeometry {
    bool isTriangles = true;
    uint32_t flags = 0u;
    uint64_t transform3x4 = 0ull;
    uint32_t indexFormat = 0u;
    uint32_t vertexFormat = 0u;
    uint32_t indexCount = 0u;
    uint32_t vertexCount = 0u;
    uint64_t indexBuffer = 0ull;
    uint64_t vertexBuffer = 0ull;
    uint64_t vertexStride = 0ull;
    uint64_t aabbCount = 0ull;
    uint64_t aabbStart = 0ull;
    uint64_t aabbStride = 0ull;
    uint64_t aabbBytes = 0ull;
};

uint32_t ConsoleTriangleVertexStride(const OwnedGeometry& geometry) noexcept
{
    const uint32_t stride = static_cast<uint32_t>(geometry.vertexStride);
    // In meshlet geometry the console reserves bit 15 for winding, not stride.
    return geometry.indexFormat == kConsoleMeshletIndexFormat ? stride & ~0x8000u : stride;
}

// Keep an explicitly empty slot at its guest ordinal with zero primitives.
// A failed conversion of a nonempty geometry must instead fail the BLAS.
bool AppendEmptyGeometry(const OwnedGeometry& g, std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& out)
{
    if (g.isTriangles ? (g.vertexCount || g.indexCount) : g.aabbCount != 0ull) return false;
    D3D12_RAYTRACING_GEOMETRY_DESC desc{};
    desc.Flags = static_cast<D3D12_RAYTRACING_GEOMETRY_FLAGS>(g.flags & 0x3u);
    if (g.isTriangles) {
        desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        desc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        desc.Triangles.VertexBuffer.StrideInBytes = 12ull;
    } else {
        desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
        desc.AABBs.AABBs.StrideInBytes = sizeof(D3D12_RAYTRACING_AABB);
    }
    out.push_back(desc);
    return true;
}

struct OwnedBuildRequest {
    uint64_t destVa = 0ull;
    uint64_t sourceVa = 0ull;
    bool isTlas = false;
    bool isRehydrate = false;
    uint32_t flags = 0u;
    uint32_t numDescs = 0u;
    uint64_t instanceDescsVa = 0ull;
    std::vector<OwnedGeometry> geometries;
    std::vector<std::pair<uint64_t, uint32_t>> postbuild;
};

template <typename T>
HRESULT CaptureTitleArray(const T* src, size_t count, std::vector<T>& out)
{
    out.clear();
    if (count == 0u) return S_OK;
    const uintptr_t base = reinterpret_cast<uintptr_t>(src);
    if (!src || count > out.max_size() || count > (UINTPTR_MAX - base) / sizeof(T)) {
        return E_INVALIDARG;
    }
    // Snapshot each block before growing the next one. An unreadable input can
    // declare any count, but cannot force a full allocation before its first fault.
    constexpr size_t blockElements = (std::max)(size_t{1u}, size_t{65536u} / sizeof(T));
    for (size_t copied = 0u; copied < count;) {
        const size_t block = (std::min)(blockElements, count - copied);
        out.resize(copied + block);
        const auto* source = reinterpret_cast<const void*>(base + copied * sizeof(T));
        if (!FastSehCopyCurrentProcessMemory(out.data() + copied, source, block * sizeof(T))) {
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        copied += block;
    }
    return S_OK;
}

bool ValidateAabbSpan(OwnedGeometry& geometry) noexcept
{
    if (geometry.aabbCount == 0ull) return true;
    constexpr uint64_t boxBytes = sizeof(D3D12_RAYTRACING_AABB);
    if (geometry.aabbCount > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE) {
        return false;
    }
    // DXR uses a zero stride to repeat one AABB at every primitive index.
    if (geometry.aabbStride % D3D12_RAYTRACING_AABB_BYTE_ALIGNMENT != 0ull ||
        (geometry.aabbStride != 0ull &&
         geometry.aabbCount - 1ull > (UINT64_MAX - boxBytes) / geometry.aabbStride)) {
        return false;
    }
    geometry.aabbBytes = (geometry.aabbCount - 1ull) * geometry.aabbStride + boxBytes;
    return geometry.aabbBytes - 1ull <= UINT64_MAX - geometry.aabbStart;
}

HRESULT CopyXboxGeometries(const XboxBuildInputs& inputs, std::vector<OwnedGeometry>& out)
{
    if (inputs.numDescs == 0u) return S_OK;
    if (inputs.numDescs > D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE ||
        inputs.descs == 0ull || inputs.descsLayout > 1u) return E_INVALIDARG;
    const auto source = reinterpret_cast<const void*>(static_cast<uintptr_t>(inputs.descs));
    std::vector<XboxGeometryDesc> descriptions;
    std::vector<const XboxGeometryDesc*> pointers;
    const bool arrayOfPointers = inputs.descsLayout == 1u;
    const HRESULT snapshotHr = arrayOfPointers
        ? CaptureTitleArray(static_cast<const XboxGeometryDesc* const*>(source), inputs.numDescs, pointers)
        : CaptureTitleArray(static_cast<const XboxGeometryDesc*>(source), inputs.numDescs, descriptions);
    if (FAILED(snapshotHr)) return snapshotHr;

    out.reserve(inputs.numDescs);
    uint64_t totalPrimitives = 0ull;
    bool batchHasAabbs = false;
    std::vector<size_t> nullIndices;
    for (uint32_t i = 0u; i < inputs.numDescs; ++i) {
        XboxGeometryDesc g{};
        if (arrayOfPointers) {
            const XboxGeometryDesc* gp = pointers[i];
            if (!gp) {
                nullIndices.push_back(out.size());
                out.push_back(OwnedGeometry{});
                continue;
            }
            if (!FastSehCopyCurrentProcessMemory(&g, gp, sizeof(g))) {
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
        } else {
            g = descriptions[i];
        }
        OwnedGeometry og{};
        og.flags = g.flags & 0x3u;
        uint64_t primitiveCount = 0ull;
        if (g.kind == 0u) {
            og.isTriangles = true;
            og.transform3x4 = g.data[0];
            og.indexFormat = static_cast<uint32_t>(g.data[1]);
            og.vertexFormat = static_cast<uint32_t>(g.data[1] >> 32u);
            og.indexCount = static_cast<uint32_t>(g.data[2]);
            og.vertexCount = static_cast<uint32_t>(g.data[2] >> 32u);
            og.indexBuffer = g.data[3];
            og.vertexBuffer = g.data[4];
            og.vertexStride = g.data[5];
            primitiveCount = (og.indexCount ? og.indexCount : og.vertexCount) / 3u;
        } else if (g.kind == 1u) {
            og.isTriangles = false;
            og.aabbCount = g.data[0];
            og.aabbStart = g.data[1];
            og.aabbStride = g.data[2];
            if (!ValidateAabbSpan(og)) return E_INVALIDARG;
            primitiveCount = og.aabbCount;
            batchHasAabbs = batchHasAabbs || primitiveCount != 0ull;
        } else {
            return E_INVALIDARG;
        }
        if (primitiveCount > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE -
                totalPrimitives) return E_INVALIDARG;
        totalPrimitives += primitiveCount;
        out.push_back(og);
    }
    if (batchHasAabbs) {
        for (size_t idx : nullIndices) {
            out[idx].isTriangles = false;
        }
    }
    return S_OK;
}

HRESULT CaptureBuildRequest(
    const XboxBuildDesc& desc, bool rehydrate, OwnedBuildRequest& out)
{
    if (desc.inputs.kind > 1u || (rehydrate && desc.inputs.kind == 0u)) return E_INVALIDARG;
    out.destVa = desc.destVa;
    out.sourceVa = rehydrate ? 0ull : desc.sourceVa;
    out.isTlas = desc.inputs.kind == 0u;
    out.isRehydrate = rehydrate;
    out.flags = rehydrate
        ? static_cast<uint32_t>(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE)
        : desc.inputs.flags;
    out.numDescs = desc.inputs.numDescs;
    if (out.isTlas) {
        if (out.numDescs > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE) {
            return E_INVALIDARG;
        }
        out.instanceDescsVa = desc.inputs.descs;
        return S_OK;
    }
    return CopyXboxGeometries(desc.inputs, out.geometries);
}

HRESULT CaptureBatchedBuildRequests(
    const XboxBatchedBuildDesc2* descs, uint32_t count, std::vector<OwnedBuildRequest>& out) noexcept
try
{
    std::vector<XboxBatchedBuildDesc2> batch;
    const HRESULT batchHr = CaptureTitleArray(descs, count, batch);
    if (FAILED(batchHr)) return batchHr;
    out.reserve(count);
    std::vector<XboxPostbuildDesc> postbuild;
    for (const auto& item : batch) {
        OwnedBuildRequest request{};
        const HRESULT requestHr = CaptureBuildRequest(item.desc, false, request);
        if (FAILED(requestHr)) return requestHr;
        const HRESULT postbuildHr = CaptureTitleArray(
            item.postbuildInfoDescs, item.numPostbuildInfoDescs, postbuild);
        if (FAILED(postbuildHr)) return postbuildHr;
        for (const auto& post : postbuild) {
            request.postbuild.emplace_back(post.destBuffer, post.infoType);
        }
        out.push_back(std::move(request));
    }
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

__declspec(noinline) ID3D12Device* UnwrapXboxDeviceRawSeh(void* rawDevice) noexcept
{
    if (!rawDevice || reinterpret_cast<uintptr_t>(rawDevice) < 0x10000u) {
        return nullptr;
    }
    __try {
        const void* vt = *static_cast<const void* const*>(rawDevice);
        if (vt == static_cast<const void*>(pc_compat::d3d12_internal::GetScarlettDeviceVTable())) {
            ID3D12Device* nat = static_cast<ScarlettDevice*>(rawDevice)->desktop.Get();
            if (nat) nat->AddRef();
            return nat;
        }
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(rawDevice)->QueryInterface(
                __uuidof(ID3D12Device), reinterpret_cast<void**>(&dev))) && dev) {
            return dev;
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

ComPtr<ID3D12Device> UnwrapXboxDeviceSeh(void* rawDevice) noexcept
{
    ComPtr<ID3D12Device> dev;
    dev.Attach(UnwrapXboxDeviceRawSeh(rawDevice));
    return dev;
}

__declspec(noinline) ScarlettCommandList* FindScarlettCommandListSeh(void* rawList) noexcept
{
    if (!rawList || reinterpret_cast<uintptr_t>(rawList) < 0x10000u) {
        return nullptr;
    }
    __try {
        const void* vt = *static_cast<const void* const*>(rawList);
        // A bare native list has no recording/fence owner for translated AS
        // suballocations or scratch. Do not emit work that cannot be retained.
        return pc_compat::d3d12_internal::IsScarlettCommandListVTable(vt)
            ? static_cast<ScarlettCommandList*>(rawList) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

struct HwRtRecording
{
    ComPtr<ID3D12GraphicsCommandList4> native;
    ComPtr<IScarlettExternalPassNotifier> notifier;

    HRESULT Open(ScarlettCommandList* list) noexcept
    {
        if (!list || !list->desktop || list->closed) return E_INVALIDARG;
        if (FAILED(list->recordingStatus)) return list->recordingStatus;
        const auto type = cmdlist::GetCachedListType(list);
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            return E_INVALIDARG;
        }
        const HRESULT nativeHr = list->desktop.As(&native);
        if (FAILED(nativeHr)) return nativeHr;
        // HWRT's native pointer remains inside the owning DLL and the recording.
        // Reuse the same entry flush and exit invalidation as external native compute.
        return ScarlettCommandList::QueryInterface(list, kScarlettExternalPassNotifierIid,
            reinterpret_cast<void**>(notifier.GetAddressOf()));
    }
};

// ---------------------------------------------------------------------------
// Power-of-2 Fence-Retired LeasePool (via IsComExclusivelyOwned)
// ---------------------------------------------------------------------------

class BufferLeasePool final {
public:
    explicit BufferLeasePool(
        D3D12_RESOURCE_FLAGS flags,
        D3D12_RESOURCE_STATES initState,
        uint64_t maxSpareBytes = kMaxLeaseSpareBytes,
        bool allowRangeReuse = false,
        HwRtBackingKind defaultKind = HwRtBackingKind::Scratch) noexcept
        : flags_(flags),
          initState_(initState),
          maxSpareBytes_(maxSpareBytes),
          allowRangeReuse_(allowRangeReuse),
          defaultKind_(defaultKind)
    {
    }

    template <typename ReclaimFn>
    ComPtr<ID3D12Resource> AcquireWithBudget(
        ID3D12Device* device,
        uint64_t minBytes,
        uint64_t& outBucket,
        ReclaimFn&& reclaimFn) noexcept
    {
        outBucket = allowRangeReuse_ ? AlignUp256((std::max)(minBytes, kMinLeaseBytes))
                                     : NextLeaseBucket(minBytes);
        if (!device) return {};

        {
            std::lock_guard<std::mutex> lock(mutex_);
            SweepCompletedLocked();
            size_t bestIdx = ready_.size();
            uint64_t bestBucket = UINT64_MAX;
            for (size_t i = ready_.size(); i > 0u; --i) {
                const uint64_t b = ready_[i - 1u].bucket;
                const bool match = allowRangeReuse_
                    ? (b >= outBucket && b <= outBucket * 2ull)
                    : (b == outBucket);
                if (match && b < bestBucket &&
                    pool_core::IsComExclusivelyOwned(ready_[i - 1u].res.Get())) {
                    bestIdx = i - 1u;
                    bestBucket = b;
                    if (!allowRangeReuse_) break;
                }
            }
            if (bestIdx < ready_.size()) {
                ComPtr<ID3D12Resource> res = std::move(ready_[bestIdx].res);
                outBucket = ready_[bestIdx].bucket;
                readyBytes_ = (readyBytes_ >= outBucket) ? (readyBytes_ - outBucket) : 0ull;
                ready_[bestIdx] = std::move(ready_.back());
                ready_.pop_back();
                return res;
            }
        }

        ComPtr<ID3D12Resource> created;
        // Scratch, remap and TLAS buffers share the card heap pool.
        HRESULT hr = pc_compat::memory::CardBufferHeapPool::Instance().CreatePlacedBuffer(
            device, outBucket, flags_, initState_,
            pc_compat::memory::CardBufferBudgetPool::RayTracing, created);
        if (FAILED(hr) || !created) {
            TrimReadyTo(0ull);
            reclaimFn(AlignUp64K(outBucket));
            hr = pc_compat::memory::CardBufferHeapPool::Instance().CreatePlacedBuffer(
                device, outBucket, flags_, initState_,
                pc_compat::memory::CardBufferBudgetPool::RayTracing, created);
        }
        if (FAILED(hr) || !created) return {};
        HwRtBackingTelemetryTag::Attach(*device, *created.Get(), defaultKind_);
        return created;
    }

    ComPtr<ID3D12Resource> Acquire(ID3D12Device* device, uint64_t minBytes, uint64_t& outBucket) noexcept
    {
        return AcquireWithBudget(device, minBytes, outBucket, [](uint64_t) noexcept {});
    }

    void TrackInFlight(ComPtr<ID3D12Resource> res, uint64_t bucket) noexcept
    {
        if (!res) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (pool_core::IsComExclusivelyOwned(res.Get())) {
            InsertReadyLocked(std::move(res), bucket);
        } else {
            // A recording can introduce thousands of temporary leases. Sweep on
            // pressure and regular acquisition/Present instead of scanning all
            // outstanding recordings for every returned buffer in the batch.
            if (inFlight_.size() >= kMaxInFlightBufferLeases) SweepCompletedLocked();
            if (inFlight_.size() >= kMaxInFlightBufferLeases) return;
            try {
                inFlight_.push_back(Entry{bucket, 0ull, std::move(res)});
            } catch (...) {
            }
        }
    }

    void Sweep(uint64_t curFrame = 0ull, uint64_t maxIdleFrames = 0ull) noexcept
    {
        std::vector<Entry> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            SweepCompletedLocked();
            if (curFrame != 0ull && maxIdleFrames > 0ull && !ready_.empty()) {
                size_t i = 0u;
                while (i < ready_.size()) {
                    auto& e = ready_[i];
                    if (e.firstIdleFrame == 0ull) {
                        e.firstIdleFrame = curFrame;
                        ++i;
                    } else if (curFrame >= e.firstIdleFrame + maxIdleFrames) {
                        readyBytes_ = (readyBytes_ >= e.bucket) ? (readyBytes_ - e.bucket) : 0ull;
                        try {
                            dropped.push_back(std::move(e));
                        } catch (...) {
                        }
                        ready_[i] = std::move(ready_.back());
                        ready_.pop_back();
                    } else {
                        ++i;
                    }
                }
            }
        }
        if (pool_core::IsProcessShuttingDown()) {
            for (auto& e : dropped) static_cast<void>(e.res.Detach());
        }
    }

    uint64_t TrimReadyTo(uint64_t targetBytes) noexcept
    {
        std::vector<Entry> dropped;
        uint64_t droppedBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            SweepCompletedLocked();
            while (readyBytes_ > targetBytes && !ready_.empty()) {
                const uint64_t b = ready_.back().bucket;
                readyBytes_ = (readyBytes_ >= b) ? (readyBytes_ - b) : 0ull;
                droppedBytes += b;
                try {
                    dropped.push_back(std::move(ready_.back()));
                } catch (...) {
                }
                ready_.pop_back();
            }
        }
        if (pool_core::IsProcessShuttingDown()) {
            for (auto& e : dropped) static_cast<void>(e.res.Detach());
        }
        return droppedBytes;
    }

    void Clear() noexcept
    {
        std::vector<Entry> dropReady, dropFlight;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            dropReady.swap(ready_);
            dropFlight.swap(inFlight_);
            readyBytes_ = 0ull;
        }
        if (pool_core::IsProcessShuttingDown()) {
            for (auto& e : dropReady) static_cast<void>(e.res.Detach());
            for (auto& e : dropFlight) static_cast<void>(e.res.Detach());
        }
    }

private:
    struct Entry {
        uint64_t bucket = 0ull;
        uint64_t firstIdleFrame = 0ull;
        ComPtr<ID3D12Resource> res;
    };

    void InsertReadyLocked(ComPtr<ID3D12Resource> res, uint64_t bucket) noexcept
    {
        if (!res || bucket > maxSpareBytes_ || readyBytes_ + bucket > maxSpareBytes_) {
            return;
        }
        try {
            ready_.push_back(Entry{bucket, 0ull, std::move(res)});
            readyBytes_ += bucket;
        } catch (...) {
        }
    }

    void SweepCompletedLocked() noexcept
    {
        size_t i = 0u;
        while (i < inFlight_.size()) {
            if (!inFlight_[i].res || pool_core::IsComExclusivelyOwned(inFlight_[i].res.Get())) {
                Entry done = std::move(inFlight_[i]);
                inFlight_[i] = std::move(inFlight_.back());
                inFlight_.pop_back();
                InsertReadyLocked(std::move(done.res), done.bucket);
            } else {
                ++i;
            }
        }
    }

    D3D12_RESOURCE_FLAGS flags_;
    D3D12_RESOURCE_STATES initState_;
    uint64_t maxSpareBytes_ = kMaxLeaseSpareBytes;
    bool allowRangeReuse_ = false;
    HwRtBackingKind defaultKind_ = HwRtBackingKind::Scratch;
    std::mutex mutex_;
    std::vector<Entry> ready_;
    std::vector<Entry> inFlight_;
    uint64_t readyBytes_ = 0ull;
};

using BlasLease = std::shared_ptr<pc_compat::memory::AsSlabPool::Lease>;

// The GPU remap table can select any of its BLAS addresses. Share precisely this
// table generation's slice holds across builds and copies; retaining the slab
// resource alone would not prevent a particular 256-byte range being recycled.
struct BlasDependencies {
    using TableLease = ScarlettDescriptorBridge::DynamicTableLease;
    BlasDependencies(std::vector<BlasLease> snapshot,
        std::vector<ComPtr<ID3D12Resource>> triangleResources,
        std::vector<NativeBlasGeometryView> views) noexcept
        : leases(std::move(snapshot)),
          triangleOwners(std::move(triangleResources)),
          triangleViews(std::move(views)),
          trackedBytes(HwRtMemoryTelemetryEnabled() ? leases.capacity() * sizeof(BlasLease) : 0u)
    {
        if (trackedBytes) g_hwrtPinnedBlasVectorBytes.fetch_add(trackedBytes, std::memory_order_relaxed);
    }

    ~BlasDependencies() noexcept
    {
        if (trackedBytes) g_hwrtPinnedBlasVectorBytes.fetch_sub(trackedBytes, std::memory_order_relaxed);
    }

    const std::vector<BlasLease> leases;
    const std::vector<ComPtr<ID3D12Resource>> triangleOwners;
    const std::vector<NativeBlasGeometryView> triangleViews;
    const uint64_t trackedBytes;

    // The table's slots have the order of the immutable remap snapshot.
    // A retained TLAS keeps its raw bindings alive through queue retirement.
    bool BindGeometry(const ScarlettDescriptorBridge& descriptors, ID3D12DescriptorHeap* heap,
        uint32_t& base) const noexcept
    try {
        if (!heap || triangleViews.empty()) return false;
        std::lock_guard<std::mutex> lock(descriptorMutex);
        auto& entry = descriptorTables[heap];
        if (!entry.second) {
            entry.second = descriptors.LeaseHwRtGeometryViews(heap, triangleViews);
            if (!entry.second) {
                descriptorTables.erase(heap);
                return false;
            }
            // Pin the heap identity explicitly for the map's pointer key.
            entry.first = heap;
        }
        base = entry.second->BaseIndex();
        return true;
    } catch (...) {
        return false;
    }

    mutable std::mutex descriptorMutex;
    mutable std::unordered_map<ID3D12DescriptorHeap*,
        std::pair<ComPtr<ID3D12DescriptorHeap>, ComPtr<TableLease>>> descriptorTables;
};

struct BlasUploadView {
    ID3D12Resource* resource = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
    std::span<const std::byte> bytes;
};

// DXR reports the scratch requirement for all updates during the original
// ALLOW_UPDATE prebuild query. Reuse it only when the native inputs match.
struct BlasPrebuild {
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO sizes{};
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS flags{};
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
    // The index-only staging page remains immutable while this owner pins
    // it. The recycler only reuses exclusively owned resources.
    ComPtr<ID3D12Resource> indexBacking;
    D3D12_GPU_VIRTUAL_ADDRESS indexStageVa = 0ull;
    std::span<const std::byte> indexStageBytes;

    ~BlasPrebuild() noexcept { pool_core::SafeReleaseComOnTeardown(indexBacking); }

    bool MatchesIndices(const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& original,
                        UINT64 candidateOffset, std::span<const uint8_t> candidate) const noexcept
    {
        if (!indexBacking || original.IndexBuffer < indexStageVa) return false;
        const UINT64 originalOffset = original.IndexBuffer - indexStageVa;
        const UINT64 bytes = UINT64{original.IndexCount} *
            (original.IndexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u);
        return originalOffset <= indexStageBytes.size() && bytes <= indexStageBytes.size() - originalOffset &&
            candidateOffset <= candidate.size() && bytes <= candidate.size() - candidateOffset &&
            std::memcmp(indexStageBytes.data() + originalOffset, candidate.data() + candidateOffset,
                        static_cast<size_t>(bytes)) == 0;
    }

    static bool SameGeometry(const D3D12_RAYTRACING_GEOMETRY_DESC& left,
                             const D3D12_RAYTRACING_GEOMETRY_DESC& right) noexcept
    {
        if (left.Type != right.Type || left.Flags != right.Flags) return false;
        // Prebuild may inspect every CPU parameter, including whether a GPU
        // address is null, but it cannot consult the memory at that address.
        if (left.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
            // Staged indices have no native address yet. Capture only accepts
            // an indexed triangle when its complete cooked index span exists.
            return (left.Triangles.Transform3x4 != 0ull) == (right.Triangles.Transform3x4 != 0ull) &&
                (left.Triangles.VertexBuffer.StartAddress != 0ull) == (right.Triangles.VertexBuffer.StartAddress != 0ull) &&
                left.Triangles.IndexFormat == right.Triangles.IndexFormat &&
                left.Triangles.VertexFormat == right.Triangles.VertexFormat &&
                left.Triangles.IndexCount == right.Triangles.IndexCount &&
                left.Triangles.VertexCount == right.Triangles.VertexCount &&
                left.Triangles.VertexBuffer.StrideInBytes == right.Triangles.VertexBuffer.StrideInBytes;
        }
        return (left.AABBs.AABBs.StartAddress != 0ull) == (right.AABBs.AABBs.StartAddress != 0ull) &&
            left.AABBs.AABBCount == right.AABBs.AABBCount &&
            left.AABBs.AABBs.StrideInBytes == right.AABBs.AABBs.StrideInBytes;
    }

    bool MatchesUpdate(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& inputs) const noexcept
    {
        constexpr auto updateFlags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        return (inputs.Flags & ~updateFlags) == (flags & ~updateFlags) &&
            inputs.NumDescs == geometries.size() &&
            std::equal(geometries.begin(), geometries.end(), inputs.pGeometryDescs, SameGeometry);
    }
};

// Ownership is immutable once a version is published. The command recording
// and, subsequently, the submitted batch hold this object, not just resource.
struct HostAsEntry final : Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
    uint64_t aliasConsoleVa = 0ull;
    uint64_t sizeBytes = 0ull;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
    ComPtr<ID3D12Resource> resource;
    // P1-M4 / P08: 256-byte packed AsSlab lease (null for TLASes).
    BlasLease asLease;
    bool isTlas = false;
    bool allowUpdate = false;
    bool allowCompaction = false;
    std::shared_ptr<CompactionReadbackBatch> compactionReadback;
    size_t compactionSlot = 0u;
    uint32_t geomCount = 0u;
    uint32_t instanceCount = 0u;
    std::shared_ptr<const BlasPrebuild> blasPrebuild;
    std::shared_ptr<const BlasDependencies> blasDependencies;
    // BLAS: packed normalized object-space vertices. TLAS: its native instance
    // buffer, with BLAS ordinals appended after the last instance desc.
    ComPtr<ID3D12Resource> triangleData;
    uint64_t triangleDataBytes = 0ull;
    D3D12_GPU_VIRTUAL_ADDRESS triangleInstancesGpuVa = 0ull;
    bool queuedForRecycle = false; // asMutex_; aliases enqueue a TLAS backing only once.

    ~HostAsEntry() noexcept
    {
        pool_core::SafeReleaseComOnTeardown(triangleData);
        pool_core::SafeReleaseComOnTeardown(resource);
    }
};

NativeTlasBinding DescribeNativeTlas(const HostAsEntry& version) noexcept
{
    NativeTlasBinding out{};
    out.gpuVa = version.gpuVa;
    out.triangleInstancesGpuVa = version.triangleInstancesGpuVa;
    if (version.triangleInstancesGpuVa) {
        out.triangleInstances = {version.triangleData.Get(),
            uint64_t{version.instanceCount} * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
            uint64_t{version.instanceCount} * sizeof(uint32_t)};
    }
    if (version.blasDependencies) out.triangleBlases = version.blasDependencies->triangleViews;
    return out;
}

struct TlasTitleBinding {
    std::weak_ptr<ScarlettResourceAddressRegistry> registry;
    uint64_t base = 0ull;
    uint64_t token = 0ull;

    // Track only a declared RTAS allocation at its exact registered base. A
    // containing buffer alone does not reveal the lifetime of a title suballocation.
    static TlasTitleBinding Capture(
        const std::shared_ptr<ScarlettResourceAddressRegistry>& ownerRegistry, uint64_t va) noexcept
    {
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (!ownerRegistry || !ownerRegistry->TryPeekAnyMetadata(
                va, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
            !meta.exactBase || meta.baseAddress != va || !meta.token ||
            meta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || meta.isProjectedBuffer ||
            (!meta.hasNative && !meta.hasProxy) ||
            ((meta.desc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) == 0u &&
             (static_cast<UINT>(meta.scarlettDesc.Flags) &
                 pc_compat::kScarlettResourceFlagRaytracingAccelerationStructure) == 0u)) {
            return {};
        }
        return {ownerRegistry, va, meta.token};
    }

    [[nodiscard]] bool IsCurrent() const noexcept
    {
        if (!token) return true; // XMem invalidation and title replacement retire these keys.
        const auto owner = registry.lock();
        ScarlettResourceAddressRegistry::SpanMetadata now{};
        return owner && owner->TryPeekAnyMetadata(
            base, now, D3D12_RESOURCE_DIMENSION_BUFFER) && now.exactBase && now.token == token;
    }

};

struct AsMapBinding {
    ComPtr<HostAsEntry> version;
    // This belongs to the key, not the version: a copy fallback can share a
    // version with another address but the two title bindings retire independently.
    TlasTitleBinding tlasTitle;
};

// ---------------------------------------------------------------------------
// ScarlettHwRtManager (process-wide native DXR 1.1 state)
// ---------------------------------------------------------------------------

class ScarlettHwRtManager final {
public:
    static ScarlettHwRtManager& Instance() noexcept
    {
        static auto* s_inst = new ScarlettHwRtManager();
        return *s_inst;
    }

    bool CheckDeviceTier11(ID3D12Device* device) noexcept
    {
        if (!device) return false;
        const LUID luid = device->GetAdapterLuid();
        {
            std::shared_lock<std::shared_mutex> lock(capMutex_);
            if (capDevice_ == device &&
                capLuid_.LowPart == luid.LowPart &&
                capLuid_.HighPart == luid.HighPart) {
                return capTier11_;
            }
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
        ComPtr<ID3D12Device5> dev5;
        const bool ok =
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof(opts5))) &&
            opts5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 &&
            SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dev5.GetAddressOf()))) &&
            dev5 != nullptr;
        {
            std::unique_lock<std::shared_mutex> lock(capMutex_);
            capDevice_ = device;
            capLuid_ = luid;
            capTier11_ = ok;
        }
        tier11Supported_.store(ok, std::memory_order_release);
        return ok;
    }

    bool EnsureReady(ID3D12Device* device) noexcept
    {
        if (!device) return false;
        if (readyDevice_.load(std::memory_order_acquire) == device) return true;
        if (!CheckDeviceTier11(device)) return false;

        std::lock_guard<std::mutex> lock(initMutex_);
        if (readyDevice_.load(std::memory_order_relaxed) == device) return true;
        if (initFailedDevice_ == device) return false;
        ResetLocked();
        ComPtr<ID3D12Device5> dev5;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(dev5.GetAddressOf()))) || !dev5) {
            initFailedDevice_ = device;
            initFailCount_.fetch_add(1ull, std::memory_order_relaxed);
            pc_compat::Trace("[pc_compat][hwrt] QueryInterface(ID3D12Device5) failed");
            return false;
        }
        device_ = device;
        device5_ = dev5;
        if (!BuildInternalPipelinesLocked()) {
            initFailedDevice_ = device;
            initFailCount_.fetch_add(1ull, std::memory_order_relaxed);
            ResetLocked();
            return false;
        }
        if (!EnsureDummyTlasLocked()) {
            initFailedDevice_ = device;
            initFailCount_.fetch_add(1ull, std::memory_order_relaxed);
            pc_compat::Trace("[pc_compat][hwrt] Empty TLAS creation failed");
            ResetLocked();
            return false;
        }
        initFailedDevice_ = nullptr;
        readyDevice_.store(device, std::memory_order_release);
        pc_compat::Trace("[pc_compat][hwrt] Native DXR 1.1 HWRT manager initialized");
        return true;
    }

    bool QueryReady(ID3D12Device* device, uint64_t* outDummyTlasGpuVa) noexcept
    {
        if (outDummyTlasGpuVa) {
            *outDummyTlasGpuVa = 0ull;
        }
        if (!EnsureReady(device)) return false;
        std::lock_guard<std::mutex> lock(initMutex_);
        if (readyDevice_.load(std::memory_order_relaxed) == device) {
            if (outDummyTlasGpuVa) {
                *outDummyTlasGpuVa = dummyTlasGpuVa_;
            }
            return true;
        }
        return false;
    }

    HwRtTelemetrySnapshot SnapshotTelemetry() const noexcept
    {
        HwRtTelemetrySnapshot snap{};
        snap.active = tier11Supported_.load(std::memory_order_acquire);
        snap.initOk = readyDevice_.load(std::memory_order_acquire) != nullptr;
        snap.initFails = initFailCount_.load(std::memory_order_relaxed);
        snap.blasBuilds = blasBuildCount_.load(std::memory_order_relaxed);
        snap.blasRefits = blasRefitCount_.load(std::memory_order_relaxed);
        snap.tlasBuilds = tlasBuildCount_.load(std::memory_order_relaxed);
        snap.rehydrates = rehydrateCount_.load(std::memory_order_relaxed);
        snap.copies = copyCount_.load(std::memory_order_relaxed);
        snap.bindHits = tlasResolveHits_.load(std::memory_order_relaxed);
        snap.bindDummyFallback = tlasResolveMisses_.load(std::memory_order_relaxed);
        snap.bindFails = tlasResolveFails_.load(std::memory_order_relaxed);
        snap.blasGeomsBuilt = blasGeomsBuiltCount_.load(std::memory_order_relaxed);
        snap.blasGeomsSkipped = blasGeomsSkippedCount_.load(std::memory_order_relaxed);
        snap.blasEmptySkipped = blasEmptySkipCount_.load(std::memory_order_relaxed);
        snap.blasFixupRollbacks = blasFixupRollbackCount_.load(std::memory_order_relaxed);
        snap.tlasRemapTableDrops = tlasRemapTableDropCount_.load(std::memory_order_relaxed);
        snap.slabResolved = slabResolvedCount_.load(std::memory_order_relaxed);
        const auto slabStats = asSlabPool_.SnapshotStats();
        snap.asSlabBackingBytes = slabStats.slabBackingBytes;
        snap.asSlabLiveBytes = slabStats.packedUsedBytes;
        snap.unmapAliasEvicts = unmapAliasEvictCount_.load(std::memory_order_relaxed);
        snap.tlasRemapCacheHits = tlasRemapCacheHitCount_.load(std::memory_order_relaxed);
        if (HwRtMemoryTelemetryEnabled()) {
            auto& memory = snap.memory;
            memory.enabled = true;
            memory.trackingFailures = g_hwrtMemoryTrackingFailures.load(std::memory_order_relaxed);
            memory.blas.liveCount = slabStats.packedLeaseCount + slabStats.standaloneCount;
            memory.blas.liveBytes = slabStats.slabBackingBytes + slabStats.standaloneBytes;
            memory.blas.allocatedBytes = memory.blas.liveBytes;
            memory.blas.releasedBytes = 0ull;
            memory.tlas = BackingCounters(HwRtBackingKind::Tlas).Snapshot();
            memory.scratch = BackingCounters(HwRtBackingKind::Scratch).Snapshot();
            memory.upload = BackingCounters(HwRtBackingKind::Upload).Snapshot();
            memory.pinnedBlasVectorBytes = g_hwrtPinnedBlasVectorBytes.load(std::memory_order_relaxed);
            // Publication need not wait while the manager updates its ownership index.
            std::shared_lock owners(asMutex_, std::try_to_lock);
            if (owners.owns_lock()) {
                memory.ownersSampled = true;
                memory.activeAsEntries = asMap_.size();
                memory.retiredAsEntries = retiredAs_.size();
            }
        }
        return snap;
    }

    void ReleaseDevice(ID3D12Device* device) noexcept
    {
        if (!device) return;
        std::lock_guard<std::mutex> lock(initMutex_);
        if (initFailedDevice_ == device) {
            initFailedDevice_ = nullptr;
        }
        if (device_.Get() == device) {
            ResetLocked();
        }
    }

    void GetPrebuildInfo(
        const XboxBuildInputs* inputs,
        XboxPrebuildInfo* outInfo) noexcept
    try
    {
        XboxPrebuildInfo result{256ull, 256ull, 256ull};
        if (!FastSehCopyCurrentProcessMemory(outInfo, &result, sizeof(result)) ||
            !inputs) return;

        ComPtr<ID3D12Device5> dev5;
        {
            std::lock_guard<std::mutex> lock(initMutex_);
            dev5 = device5_;
        }
        if (!dev5) return;

        XboxBuildInputs inp{};
        if (!FastSehCopyCurrentProcessMemory(&inp, inputs, sizeof(inp)) || inp.kind > 1u) return;
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> hostGeoms;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS hostInputs{};
        hostInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        hostInputs.Flags = MaskPcBuildFlags(inp.flags, /*allowCompaction=*/false);

        if (inp.kind == 0u) {
            if (inp.numDescs > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE) return;
            hostInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            hostInputs.NumDescs = inp.numDescs;
            hostInputs.InstanceDescs = 0ull;
        } else {
            std::vector<OwnedGeometry> geoms;
            if (FAILED(CopyXboxGeometries(inp, geoms))) return;
            hostGeoms.reserve(geoms.size());
            for (const auto& g : geoms) {
                if (AppendEmptyGeometry(g, hostGeoms)) continue;
                if (g.isTriangles) {
                    const DXGI_FORMAT vfmt = MapConsoleVertexFormat(g.vertexFormat);
                    if (DxrVertexAlignment(vfmt) == 0ull || g.vertexCount == 0u) return;
                    const DXGI_FORMAT ifmtRaw = MapConsoleIndexFormat(g.indexFormat);
                    DXGI_FORMAT ifmt = DXGI_FORMAT_UNKNOWN;
                    UINT icount = 0u;
                    if (g.indexCount > 0u) {
                        if (ifmtRaw != DXGI_FORMAT_R16_UINT && ifmtRaw != DXGI_FORMAT_R32_UINT) return;
                        ifmt = (g.indexFormat == kConsoleMeshletIndexFormat)
                            ? DXGI_FORMAT_R16_UINT
                            : DXGI_FORMAT_R32_UINT;
                        icount = (g.indexCount / 3u) * 3u;
                    }
                    D3D12_RAYTRACING_GEOMETRY_DESC d{};
                    d.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                    d.Flags = static_cast<D3D12_RAYTRACING_GEOMETRY_FLAGS>(g.flags & 0x3u);
                    d.Triangles.Transform3x4 = (g.transform3x4 != 0ull) ? 16ull : 0ull;
                    d.Triangles.IndexFormat = ifmt;
                    d.Triangles.VertexFormat = vfmt;
                    d.Triangles.IndexCount = icount;
                    d.Triangles.VertexCount = g.vertexCount;
                    d.Triangles.VertexBuffer.StrideInBytes =
                        (g.vertexFormat == kConsoleQuant24VertexFormat || IsFloat32VertexFormat(g.vertexFormat))
                            ? 12ull
                            : ConsoleTriangleVertexStride(g);
                    hostGeoms.push_back(d);
                } else {
                    if (g.aabbBytes == 0ull) return;
                    D3D12_RAYTRACING_GEOMETRY_DESC d{};
                    d.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
                    d.Flags = static_cast<D3D12_RAYTRACING_GEOMETRY_FLAGS>(g.flags & 0x3u);
                    d.AABBs.AABBCount = g.aabbCount;
                    d.AABBs.AABBs.StrideInBytes = g.aabbStride;
                    hostGeoms.push_back(d);
                }
            }
            if (hostGeoms.empty()) return;
            hostInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            hostInputs.NumDescs = static_cast<UINT>(hostGeoms.size());
            hostInputs.pGeometryDescs = hostGeoms.data();
        }

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
        dev5->GetRaytracingAccelerationStructurePrebuildInfo(&hostInputs, &info);
        // Host manages its own fence-retired VRAM scratch pool.
        if (info.ResultDataMaxSizeInBytes != 0ull && info.ResultDataMaxSizeInBytes <= UINT64_MAX - 255ull) {
            result.resultDataMaxSize = AlignUp256(info.ResultDataMaxSizeInBytes);
            static_cast<void>(FastSehCopyCurrentProcessMemory(outInfo, &result, sizeof(result)));
        }
    }
    catch (...) {
    }

    void ExecuteBatchedBuilds(
        void* xboxCmdList,
        uint32_t numDescs,
        const XboxBatchedBuildDesc2* descs) noexcept
    try
    {
        if (!xboxCmdList || numDescs == 0u) return;

        auto* const scList = FindScarlettCommandListSeh(xboxCmdList);
        if (!scList) return;
        HwRtRecording recording;
        const HRESULT recordingHr = recording.Open(scList);
        if (FAILED(recordingHr)) {
            scList->RecordFailure("XboxBvhBuilder::BuildBatched2", 0u, _ReturnAddress(), recordingHr, numDescs);
            return;
        }
        auto* const list4 = recording.native.Get();

        // Snapshot the whole call before recording its first build. The call
        // can share caller-owned descriptor arrays with later recordings.
        std::vector<OwnedBuildRequest> requests;
        const HRESULT captureHr = CaptureBatchedBuildRequests(descs, numDescs, requests);
        if (FAILED(captureHr)) {
            scList->RecordFailure("XboxBvhBuilder::BuildBatched2", 0u, _ReturnAddress(), captureHr, numDescs);
            return;
        }

        ComPtr<ID3D12Device> dev;
        if (FAILED(list4->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) return;
        if (!EnsureReady(dev.Get())) return;

        ComPtr<ID3D12Device5> dev5;
        {
            std::lock_guard<std::mutex> lock(initMutex_);
            if (device_.Get() != dev.Get() || !device5_) return;
            dev5 = device5_;
        }

        ScopedExternalNativeComputePass pass(recording.notifier.Get());
        scList->NotifyIndirectClampBarrierOrWrite(nullptr, /*marksUnrestoredDefaultWrite=*/false);
        const std::span<const OwnedBuildRequest> orderedRequests(requests);
        // Do not let a TLAS consume an older BLAS at the same address
        // when a geometry failed to convert on this command list.
        const auto buildRun = [&](std::span<const OwnedBuildRequest> run) {
            const HRESULT hr = ExecuteBlasBatch(dev.Get(), dev5.Get(), scList, list4, run);
            if (FAILED(hr)) {
                scList->RecordFailure("XboxBvhBuilder::BuildBatched2", 0u, _ReturnAddress(), hr, numDescs);
            }
            return SUCCEEDED(hr);
        };
        size_t blasStart = 0u;
        for (size_t i = 0u; i < orderedRequests.size(); ++i) {
            const auto& req = orderedRequests[i];
            if (!req.isTlas) continue;
            if (!buildRun(orderedRequests.subspan(blasStart, i - blasStart))) return;
            ExecuteTlasBuild(dev.Get(), dev5.Get(), scList, list4, req);
            blasStart = i + 1u;
        }
        buildRun(orderedRequests.subspan(blasStart));
    }
    catch (...) {
    }

    HRESULT ExecuteRehydrateBatched(
        void* xboxCmdList,
        uint32_t numDescs,
        const XboxBuildDesc* descs) noexcept
    try
    {
        if (numDescs == 0u) return S_OK;
        if (!xboxCmdList || !descs) return E_INVALIDARG;
        auto* const scList = FindScarlettCommandListSeh(xboxCmdList);
        HwRtRecording recording;
        const HRESULT recordingHr = recording.Open(scList);
        if (FAILED(recordingHr)) return recordingHr;
        auto* const list4 = recording.native.Get();

        ComPtr<ID3D12Device> dev;
        const HRESULT deviceHr = list4->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()));
        if (FAILED(deviceHr)) return deviceHr;
        if (!dev) return E_FAIL;
        if (!EnsureReady(dev.Get())) return CheckDeviceTier11(dev.Get()) ? E_FAIL : DXGI_ERROR_UNSUPPORTED;

        ComPtr<ID3D12Device5> dev5;
        {
            std::lock_guard<std::mutex> lock(initMutex_);
            if (device_.Get() != dev.Get() || !device5_) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
            dev5 = device5_;
        }

        std::vector<XboxBuildDesc> descriptions;
        const HRESULT captureHr = CaptureTitleArray(descs, numDescs, descriptions);
        if (FAILED(captureHr)) return captureHr;
        std::vector<OwnedBuildRequest> blasRun;
        blasRun.reserve(numDescs);
        for (const auto& desc : descriptions) {
            OwnedBuildRequest req{};
            const HRESULT requestHr = CaptureBuildRequest(desc, true, req);
            if (FAILED(requestHr)) return requestHr;
            blasRun.push_back(std::move(req));
        }
        ScopedExternalNativeComputePass pass(recording.notifier.Get());
        scList->NotifyIndirectClampBarrierOrWrite(nullptr, /*marksUnrestoredDefaultWrite=*/false);
        const HRESULT buildHr = ExecuteBlasBatch(dev.Get(), dev5.Get(), scList, list4, blasRun);
        if (FAILED(buildHr)) {
            scList->RecordFailure("XboxBvhBuilder::RehydrateBatched2", 0u, _ReturnAddress(), buildHr, numDescs);
        }
        return buildHr;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    void ExecuteCopy(
        void* xboxCmdList,
        uint64_t destVa,
        uint64_t srcVa,
        uint32_t mode) noexcept
    try
    {
        if (!xboxCmdList || destVa == 0ull || srcVa == 0ull) return;

        auto* const scList = FindScarlettCommandListSeh(xboxCmdList);
        HwRtRecording recording;
        if (FAILED(recording.Open(scList))) return;
        auto* const list4 = recording.native.Get();

        ComPtr<ID3D12Device> dev;
        if (FAILED(list4->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) return;
        if (!EnsureReady(dev.Get())) return;

        ComPtr<HostAsEntry> srcEntry;
        {
            std::shared_lock<std::shared_mutex> lock(asMutex_);
            const auto* binding = FindAsBinding(dev.Get(), srcVa, lock);
            if (binding && binding->tlasTitle.IsCurrent()) {
                srcEntry = binding->version;
            }
        }
        if (!srcEntry || !srcEntry->resource || srcEntry->gpuVa == 0ull) {
            return;
        }

        if (destVa == srcVa) {
            return;
        }
        const auto tlasTitle = srcEntry->isTlas
            ? TlasTitleBinding::Capture(scList->resourceRegistry, destVa)
            : TlasTitleBinding{};

        const bool compact = mode == 1u && srcEntry->allowCompaction;
        const auto copyMode = compact
            ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT
            : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE;
        uint64_t dstBytes = srcEntry->sizeBytes;
        if (compact && srcEntry->compactionReadback) {
            const uint64_t measured = srcEntry->compactionReadback->GetSize(srcEntry->compactionSlot);
            if (measured && measured <= dstBytes) {
                dstBytes = AlignUp256(measured);
            }
        }

        ComPtr<ID3D12Resource> dstRes;
        std::shared_ptr<pc_compat::memory::AsSlabPool::Lease> dstLease;
        D3D12_GPU_VIRTUAL_ADDRESS dstGpuVa = 0ull;
        if (!srcEntry->isTlas) {
            if (!AllocateBlasLease(dev.Get(), dstBytes, dstLease) || !dstLease || !dstLease->Resource()) {
                // Only a non-updatable BLAS can stand in for an independent
                // clone. A later in-place refit must not mutate a copied BLAS.
                if (!srcEntry->allowUpdate) {
                    std::unique_lock<std::shared_mutex> lock(asMutex_);
                    StoreAsLocked(dev.Get(), destVa, srcEntry);
                }
                return;
            }
            dstRes = dstLease->ResourceComPtr();
            dstGpuVa = dstLease->GpuVa();
        } else {
            if (FAILED(CreateTlasBuffer(dev.Get(), dstBytes, dstRes)) || !dstRes) {
                std::unique_lock<std::shared_mutex> lock(asMutex_);
                StoreAsLocked(dev.Get(), destVa, srcEntry, tlasTitle);
                return;
            }
            dstGpuVa = dstRes->GetGPUVirtualAddress();
        }
        auto dstEntry = Microsoft::WRL::Make<HostAsEntry>();
        if (!dstEntry) return;
        dstEntry->aliasConsoleVa = TryAliasConsoleVa(destVa);
        dstEntry->sizeBytes = dstLease ? dstLease->SizeBytes() : dstBytes;
        dstEntry->gpuVa = dstGpuVa;
        dstEntry->resource = std::move(dstRes);
        dstEntry->asLease = std::move(dstLease);
        dstEntry->isTlas = srcEntry->isTlas;
        dstEntry->allowUpdate = srcEntry->allowUpdate;
        dstEntry->allowCompaction = srcEntry->allowCompaction && !compact;
        dstEntry->geomCount = srcEntry->geomCount;
        dstEntry->instanceCount = srcEntry->instanceCount;
        if (!compact) dstEntry->blasPrebuild = srcEntry->blasPrebuild;
        dstEntry->blasDependencies = srcEntry->blasDependencies;
        dstEntry->triangleData = srcEntry->triangleData;
        dstEntry->triangleDataBytes = srcEntry->triangleDataBytes;
        dstEntry->triangleInstancesGpuVa = srcEntry->triangleInstancesGpuVa;
        // TLAS instance tables are immutable. An updatable BLAS, however,
        // can change in place after a native clone or compact copy.
        const bool copyTriangles = !srcEntry->isTlas && srcEntry->allowUpdate && srcEntry->triangleData;
        if (copyTriangles) {
            dstEntry->triangleData.Reset();
            if (FAILED(CreateTriangleBuffer(dev.Get(),
                    dstEntry->triangleDataBytes, dstEntry->triangleData))) return;
        }
        if (!RetainOnCmdList(scList, srcEntry.Get()) || !RetainOnCmdList(scList, dstEntry.Get())) return;

        ScopedExternalNativeComputePass pass(recording.notifier.Get());
        if (copyTriangles) {
            auto* const src = srcEntry->triangleData.Get();
            auto* const dst = dstEntry->triangleData.Get();
            D3D12_RESOURCE_BARRIER barriers[]{
                translated_detail::MakeTransitionBarrier(src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                translated_detail::MakeTransitionBarrier(dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
            list4->ResourceBarrier(_countof(barriers), barriers);
            list4->CopyBufferRegion(dst, 0ull, src, 0ull, dstEntry->triangleDataBytes);
            for (auto& barrier : barriers) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            list4->ResourceBarrier(_countof(barriers), barriers);
        }
        list4->CopyRaytracingAccelerationStructure(dstGpuVa, srcEntry->gpuVa, copyMode);
        const D3D12_RESOURCE_BARRIER uavB = translated_detail::MakeUavBarrier(dstEntry->resource.Get());
        list4->ResourceBarrier(1u, &uavB);

        std::unique_lock<std::shared_mutex> lock(asMutex_);
        StoreAsLocked(dev.Get(), destVa, std::move(dstEntry), tlasTitle);
        copyCount_.fetch_add(1ull, std::memory_order_relaxed);
    }
    catch (...) {
    }

    bool ResolveTlas(
        ID3D12Device* device,
        uint64_t consoleTlasVa,
        scarlett_compute::ComputeCommandRecording& recording,
        NativeTlasBinding& out,
        const ScarlettDescriptorBridge* triangleDescriptors = nullptr,
        ID3D12DescriptorHeap* visibleHeap = nullptr) noexcept
    {
        out = {};
        if (!EnsureReady(device)) return false;

        uint64_t aliasTlasVa = 0ull;
        if (consoleTlasVa != 0ull) {
            std::shared_lock<std::shared_mutex> lock(asMutex_);
            const auto* binding = FindAsBinding(device, consoleTlasVa, lock, &aliasTlasVa);
            if (binding && binding->tlasTitle.IsCurrent()) {
                const auto& version = binding->version;
                if (version && version->isTlas && version->resource && version->gpuVa != 0ull) {
                    if (!recording.RetainExternalObject(version.Get())) {
                        tlasResolveFails_.fetch_add(1ull, std::memory_order_relaxed);
                        return false;
                    }
                    out = DescribeNativeTlas(*version.Get());
                    const auto* dependencies = version->blasDependencies.get();
                    if (triangleDescriptors) {
                        const bool hasInstances = version->instanceCount != 0u;
                        lock.unlock(); // Descriptors have their own allocator locks.
                        if (hasInstances ? (!out.triangleInstancesGpuVa ||
                                (dependencies && !dependencies->triangleViews.empty() &&
                                 !dependencies->BindGeometry(*triangleDescriptors, visibleHeap, out.geometryHeapBase)))
                            : !ResolveEmptyTriangleInstances(device, recording, out)) {
                            out = {};
                            tlasResolveFails_.fetch_add(1ull, std::memory_order_relaxed);
                            return false;
                        }
                    }
                    tlasResolveHits_.fetch_add(1ull, std::memory_order_relaxed);
                    return true;
                }
            }
        }

        // Fall back cleanly to the GPU-initialized 0-instance empty dummy TLAS.
        std::lock_guard<std::mutex> lock(initMutex_);
        if (device_.Get() == device && EnsureDummyTlasLocked() && dummyTlas_ &&
            recording.RetainExternalObject(dummyTlas_.Get())) {
            out.gpuVa = dummyTlasGpuVa_;
            if (triangleDescriptors && !ResolveEmptyTriangleInstancesLocked(recording, out)) {
                out = {};
                tlasResolveFails_.fetch_add(1ull, std::memory_order_relaxed);
                return false;
            }
            const uint64_t missN = tlasResolveMisses_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (missN <= 8ull && pc_compat::TraceEnabled()) {
                uint64_t liveTlasCount = 0ull;
                {
                    std::shared_lock<std::shared_mutex> asLock(asMutex_);
                    for (const auto& [k, binding] : asMap_) {
                        (void)k;
                        if (binding.version && binding.version->isTlas) ++liveTlasCount;
                    }
                }
                pc_compat::Trace(
                    "[pc_compat][hwrt] ResolveTlas dummy fallback #%llu consoleVa=0x%llX aliasVa=0x%llX liveTlas=%llu",
                    static_cast<unsigned long long>(missN),
                    static_cast<unsigned long long>(consoleTlasVa),
                    static_cast<unsigned long long>(aliasTlasVa),
                    static_cast<unsigned long long>(liveTlasCount));
            }
            return true;
        }
        tlasResolveFails_.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    bool ResolveEmptyTriangleInstances(ID3D12Device* device,
        scarlett_compute::ComputeCommandRecording& recording, NativeTlasBinding& out) noexcept
    {
        std::lock_guard<std::mutex> lock(initMutex_);
        return device_.Get() == device && ResolveEmptyTriangleInstancesLocked(recording, out);
    }

    bool ResolveEmptyTriangleInstancesLocked(
        scarlett_compute::ComputeCommandRecording& recording, NativeTlasBinding& out) noexcept
    {
        if (!dummyTriangleInstances_) {
            auto upload = AcquireUpload(device_.Get(), sizeof(uint32_t));
            if (!upload.resource) return false;
            const uint32_t missing = UINT32_MAX;
            std::memcpy(upload.mapped, &missing, sizeof(missing));
            dummyTriangleInstances_ = std::move(upload.resource);
        }
        if (!recording.RetainExternalObject(dummyTriangleInstances_.Get())) return false;
        out.triangleInstancesGpuVa = dummyTriangleInstances_->GetGPUVirtualAddress();
        out.triangleInstances = {dummyTriangleInstances_.Get(), 0ull, sizeof(uint32_t)};
        return out.triangleInstancesGpuVa != 0ull;
    }

    uint64_t TlasMapGeneration() const noexcept
    {
        return tlasMapVersion_.load(std::memory_order_acquire);
    }

    bool SnapshotDynamicTlasBindings(
        ID3D12Device* device, std::vector<DynamicTlasBinding>& bindings) noexcept
    try {
        bindings.clear();
        if (!EnsureReady(device)) return false;
        struct Captured {
            uint64_t key;
            uint64_t versionTitleVa;
            ComPtr<HostAsEntry> version;
        };
        std::vector<Captured> captured;
        {
            std::shared_lock<std::shared_mutex> lock(asMutex_);
            if (readyDevice_.load(std::memory_order_relaxed) != device) return false;
            captured.reserve(liveTlasKeys_.size() * 2u);
            for (uint64_t va : liveTlasKeys_) {
                const auto& binding = asMap_.at(va);
                if (!binding.tlasTitle.IsCurrent()) continue;
                captured.push_back({va, va, binding.version});
                if (const uint64_t alias = binding.version->aliasConsoleVa;
                    alias && !asMap_.contains(alias)) {
                    captured.push_back({alias, va, binding.version});
                }
            }
        }
        std::sort(captured.begin(), captured.end(), [](const Captured& a, const Captured& b) {
            return a.key < b.key;
        });
        bindings.reserve(captured.size());
        for (auto first = captured.begin(); first != captured.end();) {
            const auto last = std::find_if(first + 1, captured.end(), [&](const Captured& other) {
                return other.key != first->key;
            });
            auto chosen = first;
            if (!std::all_of(first + 1, last, [&](const Captured& other) {
                    return other.version.Get() == first->version.Get();
                })) {
                // Only ambiguous aliases need another lookup. Match the same
                // reverse address that the scalar resolver would select.
                const uint64_t ownerVa = TryAliasConsoleVa(first->key);
                chosen = std::find_if(first, last, [&](const Captured& entry) { return entry.versionTitleVa == ownerVa; });
            }
            if (chosen != last) {
                DynamicTlasBinding row{};
                row.titleVa = chosen->key;
                row.binding = DescribeNativeTlas(*chosen->version.Get());
                row.version = std::move(chosen->version);
                bindings.push_back(std::move(row));
            }
            first = last;
        }
        return true;
    } catch (...) {
        bindings.clear();
        return false;
    }

    void OnFramePresented(uint64_t frameIndex) noexcept
    try
    {
        const uint64_t curFrame = (frameIndex != 0ull)
            ? frameIndex
            : (currentFrame_.load(std::memory_order_relaxed) + 1ull);
        currentFrame_.store(curFrame, std::memory_order_release);

        uavLeasePool_.Sweep(curFrame, kIdleLeaseTrimFrames);
        tlasLeasePool_.Sweep(curFrame, kIdleLeaseTrimFrames);

        std::vector<ComPtr<HostAsEntry>> toRelease;
        {
            std::unique_lock<std::shared_mutex> lock(asMutex_);
            // A frame count is not a lifetime proof. An address-only TLAS can
            // remain live across long stretches of unrelated build activity.
            for (auto it = liveTlasKeys_.begin(); it != liveTlasKeys_.end();) {
                const auto mapped = asMap_.find(*it);
                auto& binding = mapped->second;
                if (!binding.tlasTitle.IsCurrent()) {
                    QueueTlasRecycleLocked(binding.version);
                    asMap_.erase(mapped);
                    it = liveTlasKeys_.erase(it);
                    tlasMapVersion_.fetch_add(1ull, std::memory_order_release);
                } else {
                    ++it;
                }
            }
            toRelease.swap(retiredAs_);
        }
        if (!pool_core::IsProcessShuttingDown()) {
            for (const auto& e : toRelease) {
                // Give the pool a *separate* backing reference. The recording's
                // unchanged version prevents reuse until the last fence releases it.
                tlasLeasePool_.TrackInFlight(e->resource, e->sizeBytes);
            }
            toRelease.clear();
            // Drop stale remap cache snapshot promptly so retired BLAS leases can release
            // their AsSlab slices without waiting for the next TLAS build.
            if (cachedRemapBlasVersion_.load(std::memory_order_relaxed) !=
                blasMapVersion_.load(std::memory_order_acquire)) {
                ComPtr<ID3D12Resource> staleTable;
                std::shared_ptr<const BlasDependencies> stalePins;
                {
                    std::lock_guard<std::mutex> cacheLock(remapCacheMutex_);
                    if (cachedRemapBlasVersion_.load(std::memory_order_relaxed) !=
                        blasMapVersion_.load(std::memory_order_acquire)) {
                        staleTable = std::move(cachedRemapTableBuf_);
                        cachedRemapTableMask_ = 0u;
                        cachedRemapBlasVersion_.store(0ull, std::memory_order_release);
                        stalePins = std::move(cachedRemapDependencies_);
                    }
                }
                // Drop the table and BLAS pins outside the cache lock. The
                // upload recycler still observes any recording's COM hold.
            }
        }
    }
    catch (...) {
    }

    void OnRangeUnmapped(uint64_t consoleVa, uint64_t byteSize) noexcept
    try
    {
        if (consoleVa == 0ull && byteSize == UINT64_MAX) {
            // A page-table update reached XMem, but its changed ranges could
            // not be collected. Revoke every title address without creating
            // new recycle records on this recovery path.
            // Recordings and submissions still own their immutable versions.
            std::unique_lock lock(asMutex_);
            asMap_.clear();
            liveTlasKeys_.clear();
            retiredAs_.clear();
            // A later TLAS build must not use the old BLAS address table.
            blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
            tlasMapVersion_.fetch_add(1ull, std::memory_order_release);
            return;
        }
        if (consoleVa == 0ull || byteSize == 0ull) return;
        const uint64_t endVa = (consoleVa <= UINT64_MAX - byteSize) ? (consoleVa + byteSize) : UINT64_MAX;
        const auto inRange = [consoleVa, endVa](uint64_t va) noexcept -> bool {
            return va >= consoleVa && va < endVa;
        };
        bool erasedBlas = false;
        uint64_t aliasEvicts = 0ull;
        {
            std::unique_lock<std::shared_mutex> lock(asMutex_);
            for (auto it = asMap_.begin(); it != asMap_.end();) {
                auto& version = it->second.version;
                const bool directHit = inRange(it->first);
                const bool cachedAliasHit = !directHit && version && inRange(version->aliasConsoleVa);
                const bool liveAliasHit = !directHit && !cachedAliasHit && inRange(TryAliasConsoleVa(it->first));
                if (directHit || cachedAliasHit || liveAliasHit) {
                    if (version && !version->isTlas) {
                        erasedBlas = true;
                    } else if (liveTlasKeys_.erase(it->first)) {
                        tlasMapVersion_.fetch_add(1ull, std::memory_order_release);
                    }
                    if (!directHit) {
                        ++aliasEvicts;
                    }
                    QueueTlasRecycleLocked(version);
                    it = asMap_.erase(it);
                } else {
                    ++it;
                }
            }
            if (erasedBlas) blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
        }
        if (aliasEvicts != 0ull) {
            unmapAliasEvictCount_.fetch_add(aliasEvicts, std::memory_order_relaxed);
        }
    }
    catch (...) {
    }

private:
    ScarlettHwRtManager() noexcept
        : uavLeasePool_(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON, kMaxLeaseSpareBytes, false, HwRtBackingKind::Scratch),
          uploadLeasePool_({.persistentMap = true,
              .policy = {.maxEntries = kMaxUploadLeaseSpareBytes / kMinLeaseBytes,
                  .maxTotalBytes = kMaxUploadLeaseSpareBytes, .maxEntryBytes = kMaxUploadLeaseSpareBytes}}),
          tlasLeasePool_(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, kMaxTlasLeaseSpareBytes,
                         true, HwRtBackingKind::Tlas)
    {
    }

    static bool RetainOnCmdList(ScarlettCommandList* scList, IUnknown* object) noexcept
    {
        return scList && object && scList->computeRecording.RetainExternalObject(object);
    }

    // Drop the map owner without modifying the version itself. Only TLAS buffer
    // recycling needs deferred work; BLAS slices return via their last GPU/CPU hold.
    void QueueTlasRecycleLocked(ComPtr<HostAsEntry>& entry) noexcept
    {
        if (!entry || !entry->isTlas || entry->queuedForRecycle) return;
        entry->queuedForRecycle = true;
        try {
            retiredAs_.push_back(std::move(entry));
        } catch (...) {
            // Recycling is optional. An already recorded command owns its version.
        }
    }

    // Genuine WDDM OOM relief only: drains the pending TLAS recycle cache, trims idle
    // scratch/TLAS/upload lease pools, and drops empty AsSlabs & CardBufferHeapPool spares.
    // Live BLAS allocations remain owned by recordings and title bindings.
    void TrimIdleBackingOnOom(uint64_t /*neededBytes*/) noexcept
    try
    {
        static_cast<void>(uavLeasePool_.TrimReadyTo(0ull));
        static_cast<void>(tlasLeasePool_.TrimReadyTo(0ull));
        static_cast<void>(uploadLeasePool_.TrimToBytes(0ull));

        std::vector<ComPtr<HostAsEntry>> toDrop;
        {
            std::unique_lock<std::shared_mutex> lock(asMutex_);
            toDrop.swap(retiredAs_);
        }
        // Under pressure, skip recycling. In-flight owners remain untouched.
        toDrop.clear();

        asSlabPool_.TrimEmptySlabs(0u);
        if (device_) {
            static_cast<void>(pc_compat::memory::CardBufferHeapPool::Instance().TrimEmptyHeaps(
                device_.Get(), 0u));
        }
    }
    catch (...) {
    }

    // P1-M4: Allocates a 256-byte packed BLAS slice from 4 MiB AsSlabs placed in CardBufferHeapPool
    // (oversized > 2 MiB BLASes receive a dedicated placed/committed buffer via AsSlabPool).
    bool AllocateBlasLease(
        ID3D12Device* device,
        uint64_t sizeBytes,
        std::shared_ptr<pc_compat::memory::AsSlabPool::Lease>& outLease) noexcept
    {
        outLease = asSlabPool_.Allocate(device, (std::max)(sizeBytes, 256ull));
        if (!outLease) {
            TrimIdleBackingOnOom(sizeBytes);
            outLease = asSlabPool_.Allocate(device, (std::max)(sizeBytes, 256ull));
        }
        return outLease != nullptr && outLease->Resource() != nullptr;
    }

    // P1-M4: Allocates a standalone TLAS buffer from CardBufferHeapPool (zero standalone committed churn).
    HRESULT CreateTlasBuffer(
        ID3D12Device* device, uint64_t sizeBytes, ComPtr<ID3D12Resource>& out) noexcept
    {
        const uint64_t alignedSize = AlignUp256((std::max)(sizeBytes, 256ull));
        HRESULT hr = pc_compat::memory::CardBufferHeapPool::Instance().CreatePlacedBuffer(
            device, alignedSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
            pc_compat::memory::CardBufferBudgetPool::RayTracing, out);
        if (FAILED(hr) || !out) {
            TrimIdleBackingOnOom(alignedSize);
            hr = pc_compat::memory::CardBufferHeapPool::Instance().CreatePlacedBuffer(
                device, alignedSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                pc_compat::memory::CardBufferBudgetPool::RayTracing, out);
        }
        if (SUCCEEDED(hr) && out) {
            HwRtBackingTelemetryTag::Attach(*device, *out.Get(), HwRtBackingKind::Tlas);
        }
        return hr;
    }

    HRESULT CreateTriangleBuffer(ID3D12Device* device, uint64_t bytes, ComPtr<ID3D12Resource>& out) noexcept
    {
        // Tight placement still creates a separate resource and lease for
        // each BLAS. Recording and queue ownership stay at that granularity.
        return memory::CardBufferHeapPool::Instance().CreatePlacedBuffer(device, bytes,
            triangleBufferFlags_, D3D12_RESOURCE_STATE_COMMON,
            memory::CardBufferBudgetPool::RayTracing, out);
    }

    void StoreAsLocked(ID3D12Device* device, uint64_t consoleVa, ComPtr<HostAsEntry> entry,
                       TlasTitleBinding tlasTitle = {}) noexcept
    try {
        // A title resource may have been replaced while the host build was
        // being recorded. Never republish that older generation as current.
        if (readyDevice_.load(std::memory_order_relaxed) != device || !tlasTitle.IsCurrent()) return;
        const bool isBlas = entry && !entry->isTlas;
        const bool isTlas = entry && entry->isTlas;
        auto it = asMap_.find(consoleVa);
        const bool indexed = isTlas && liveTlasKeys_.insert(consoleVa).second;
        // Roll back the secondary index if the new native map node cannot be
        // allocated. Existing versions keep their index across replacement.
        auto rollbackIndex = [&]() noexcept { if (indexed) liveTlasKeys_.erase(consoleVa); };
        if (it != asMap_.end() && it->second.version) {
            auto& prev = it->second;
            if (prev.version.Get() == entry.Get()) {
                // In-place BLAS refit or a TLAS fallback sharing the same host copy.
                prev.tlasTitle = std::move(tlasTitle);
                if (isTlas) tlasMapVersion_.fetch_add(1ull, std::memory_order_release);
                return;
            }
            const bool prevWasBlas = !prev.version->isTlas;
            QueueTlasRecycleLocked(prev.version);
            prev = AsMapBinding{std::move(entry), std::move(tlasTitle)};
            if (isBlas || prevWasBlas) {
                blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
            }
            if (isTlas || !prevWasBlas) {
                if (!isTlas) liveTlasKeys_.erase(consoleVa);
                tlasMapVersion_.fetch_add(1ull, std::memory_order_release);
            }
            return;
        }
        try {
            asMap_.emplace(consoleVa, AsMapBinding{std::move(entry), std::move(tlasTitle)});
            if (isBlas) {
                blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
            }
            if (isTlas) tlasMapVersion_.fetch_add(1ull, std::memory_order_release);
        } catch (...) {
            rollbackIndex();
        }
    } catch (...) {
    }

    const AsMapBinding* FindAsBinding(
        ID3D12Device* device, uint64_t va, std::shared_lock<std::shared_mutex>& lock,
        uint64_t* outAlias = nullptr) noexcept
    {
        if (readyDevice_.load(std::memory_order_relaxed) != device) return nullptr;
        auto it = asMap_.find(va);
        if (it != asMap_.end()) return &it->second;

        // Alias resolution can cross into XMem. Keep that work out of the
        // read lock and let a direct publication win when reacquiring it.
        lock.unlock();
        const uint64_t alias = TryAliasConsoleVa(va);
        if (outAlias) *outAlias = alias;
        if (alias == 0ull) return nullptr;
        lock.lock();
        if (readyDevice_.load(std::memory_order_relaxed) != device) return nullptr;
        it = asMap_.find(va);
        if (it == asMap_.end()) it = asMap_.find(alias);
        return it == asMap_.end() ? nullptr : &it->second;
    }

    bool BuildInternalPipelinesLocked() noexcept
    try
    {
        if (!device_) return false;
        const auto& serializer = translated_detail::GetSystemD3D12Serialize();
        if (FAILED(serializer.status) || !serializer.serializeV1) {
            pc_compat::Trace("[pc_compat][hwrt] D3D12SerializeRootSignature unavailable hr=0x%08lX",
                             static_cast<unsigned long>(serializer.status));
            return false;
        }

        constexpr UINT kFlags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
        std::vector<uint8_t> clampIbBytes, sanitizeVbBytes, remapBytes;
        std::string errText;
        auto compileShader = [&](const char* key, const char* src, size_t srcLen, const char* entry,
                                 std::vector<uint8_t>& outBytes) -> bool {
            errText.clear();
            if (!translated_detail::CompileOrLoadCachedDxbc(
                    key, src, srcLen, entry, "cs_5_1", kFlags, nullptr, outBytes, &errText) ||
                outBytes.empty()) {
                pc_compat::Trace("[pc_compat][hwrt] %s (%s) compile failed: %s",
                                 key, entry, errText.empty() ? "unknown" : errText.c_str());
                return false;
            }
            return true;
        };
        if (!compileShader("hwrt_clamp_ib_rows", kSanitizeHlsl, sizeof(kSanitizeHlsl) - 1u, "ClampIbMain", clampIbBytes) ||
            !compileShader("hwrt_sanitize_vb_rows", kSanitizeHlsl, sizeof(kSanitizeHlsl) - 1u, "SanitizeVbMain", sanitizeVbBytes) ||
            !compileShader("hwrt_remap_instances_v3", kRemapInstancesHlsl, sizeof(kRemapInstancesHlsl) - 1u, "RemapInstancesMain", remapBytes)) {
            return false;
        }

        // Sanitize root sig: b0 (4 constants), t0 (src SRV), u0 (dst UAV).
        D3D12_ROOT_PARAMETER sanParams[3]{};
        sanParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        sanParams[0].Constants = {0u, 0u, 4u};
        sanParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        sanParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        sanParams[1].Descriptor = {0u, 0u};
        sanParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        sanParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        sanParams[2].Descriptor = {0u, 0u};
        sanParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC sanDesc{3u, sanParams, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sanBlob;
        HRESULT hr = serializer.serializeV1(&sanDesc, D3D_ROOT_SIGNATURE_VERSION_1, sanBlob.GetAddressOf(), nullptr);
        if (FAILED(hr) || !sanBlob) {
            pc_compat::Trace("[pc_compat][hwrt] sanitize root sig serialize failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
        hr = device_->CreateRootSignature(
            0u, sanBlob->GetBufferPointer(), sanBlob->GetBufferSize(),
            IID_PPV_ARGS(sanitizeRoot_.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            pc_compat::Trace("[pc_compat][hwrt] sanitize CreateRootSignature failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = sanitizeRoot_.Get();
        psoDesc.CS = {clampIbBytes.data(), clampIbBytes.size()};
        hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(clampIbPso_.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            pc_compat::Trace("[pc_compat][hwrt] clampIbPso CreateComputePipelineState failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
        psoDesc.CS = {sanitizeVbBytes.data(), sanitizeVbBytes.size()};
        hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(sanitizeVbPso_.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            pc_compat::Trace("[pc_compat][hwrt] sanitizeVbPso CreateComputePipelineState failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }

        // Remap root sig: b0 (4 constants), t0 (src SRV), t1 (table SRV), u0 (dst UAV).
        D3D12_ROOT_PARAMETER remapParams[4]{};
        remapParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        remapParams[0].Constants = {0u, 0u, 4u};
        remapParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        remapParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        remapParams[1].Descriptor = {0u, 0u};
        remapParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        remapParams[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        remapParams[2].Descriptor = {1u, 0u};
        remapParams[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        remapParams[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        remapParams[3].Descriptor = {0u, 0u};
        remapParams[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC remapDesc{4u, remapParams, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> remapBlob;
        hr = serializer.serializeV1(&remapDesc, D3D_ROOT_SIGNATURE_VERSION_1, remapBlob.GetAddressOf(), nullptr);
        if (FAILED(hr) || !remapBlob) {
            pc_compat::Trace("[pc_compat][hwrt] remap root sig serialize failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
        hr = device_->CreateRootSignature(
            0u, remapBlob->GetBufferPointer(), remapBlob->GetBufferSize(),
            IID_PPV_ARGS(remapRoot_.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            pc_compat::Trace("[pc_compat][hwrt] remap CreateRootSignature failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }

        psoDesc.pRootSignature = remapRoot_.Get();
        psoDesc.CS = {remapBytes.data(), remapBytes.size()};
        hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(remapPso_.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            pc_compat::Trace("[pc_compat][hwrt] remapPso CreateComputePipelineState failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
        if (CaptureTriangleSnapshots()) {
            D3D12_FEATURE_DATA_TIGHT_ALIGNMENT tightAlignment{};
            if (SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT,
                    &tightAlignment, sizeof(tightAlignment))) &&
                tightAlignment.SupportTier >= D3D12_TIGHT_ALIGNMENT_TIER_1) {
                triangleBufferFlags_ |= D3D12_RESOURCE_FLAG_USE_TIGHT_ALIGNMENT;
            }
            std::vector<uint8_t> triangleBytes;
            if (!compileShader("hwrt_triangles", kTriangleSnapshotHlsl,
                    sizeof(kTriangleSnapshotHlsl) - 1u, "TriangleSnapshotMain", triangleBytes)) return false;
            D3D12_ROOT_PARAMETER triangleParams[5]{};
            triangleParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            triangleParams[0].Constants = {0u, 0u, 8u};
            for (UINT i = 0u; i < 3u; ++i) {
                triangleParams[i + 1u].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                triangleParams[i + 1u].Descriptor = {i, 0u};
            }
            triangleParams[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            triangleParams[4].Descriptor = {0u, 0u};
            const D3D12_ROOT_SIGNATURE_DESC triangleDesc{5u, triangleParams, 0u, nullptr,
                D3D12_ROOT_SIGNATURE_FLAG_NONE};
            ComPtr<ID3DBlob> triangleBlob;
            if (FAILED(serializer.serializeV1(&triangleDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                    triangleBlob.GetAddressOf(), nullptr)) || !triangleBlob ||
                FAILED(device_->CreateRootSignature(0u, triangleBlob->GetBufferPointer(),
                    triangleBlob->GetBufferSize(), IID_PPV_ARGS(triangleRoot_.GetAddressOf())))) return false;
            psoDesc.pRootSignature = triangleRoot_.Get();
            psoDesc.CS = {triangleBytes.data(), triangleBytes.size()};
            if (FAILED(device_->CreateComputePipelineState(&psoDesc,
                    IID_PPV_ARGS(trianglePso_.GetAddressOf())))) return false;
        }
        return true;
    }
    catch (...) {
        pc_compat::Trace("[pc_compat][hwrt] BuildInternalPipelinesLocked threw exception");
        return false;
    }

    // One-time GPU initialization of a valid 0-instance DXR 1.1 empty TLAS.
    bool EnsureDummyTlasLocked() noexcept
    {
        if (dummyTlas_ && dummyTlasGpuVa_ != 0ull) return true;
        if (!device_ || !device5_) return false;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.NumDescs = 0u;
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.InstanceDescs = 0ull;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
        device5_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);

        ComPtr<ID3D12Resource> tlasBuf;
        if (FAILED(CreateTlasBuffer(device_.Get(), prebuild.ResultDataMaxSizeInBytes, tlasBuf)) || !tlasBuf) {
            return false;
        }
        ComPtr<ID3D12Resource> scratchBuf;
        if (FAILED(pc_compat::memory::CardBufferHeapPool::Instance().CreatePlacedBuffer(
                device_.Get(),
                AlignUp256((std::max)(prebuild.ScratchDataSizeInBytes, 256ull)),
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                pc_compat::memory::CardBufferBudgetPool::RayTracing,
                scratchBuf)) || !scratchBuf) {
            return false;
        }
        HwRtBackingTelemetryTag::Attach(*device_.Get(), *scratchBuf.Get(), HwRtBackingKind::Scratch);

        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        ComPtr<ID3D12Fence> fence;
        if (FAILED(device_->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))) ||
            FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
            FAILED(device_->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc.Get(), nullptr, IID_PPV_ARGS(list4.GetAddressOf()))) ||
            FAILED(device_->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
            return false;
        }

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
        buildDesc.DestAccelerationStructureData = tlasBuf->GetGPUVirtualAddress();
        buildDesc.Inputs = inputs;
        buildDesc.ScratchAccelerationStructureData = scratchBuf->GetGPUVirtualAddress();

        list4->BuildRaytracingAccelerationStructure(&buildDesc, 0u, nullptr);
        const D3D12_RESOURCE_BARRIER uavB = translated_detail::MakeUavBarrier(tlasBuf.Get());
        list4->ResourceBarrier(1u, &uavB);
        if (FAILED(list4->Close())) return false;

        ID3D12CommandList* rawList = list4.Get();
        queue->ExecuteCommandLists(1u, &rawList);
        if (FAILED(queue->Signal(fence.Get(), 1ull))) return false;
        HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev) return false;
        bool ok = false;
        if (SUCCEEDED(fence->SetEventOnCompletion(1ull, ev))) {
            ok = (::WaitForSingleObject(ev, 5000u) == WAIT_OBJECT_0);
        }
        ::CloseHandle(ev);
        if (!ok) return false;

        dummyTlas_ = std::move(tlasBuf);
        dummyTlasGpuVa_ = dummyTlas_->GetGPUVirtualAddress();
        return dummyTlasGpuVa_ != 0ull;
    }

    void ResetLocked() noexcept
    {
        {
            std::unique_lock<std::shared_mutex> lock(asMutex_);
            // Invalidate under the ownership lock before clearing entries so
            // a shader bind cannot observe the next device's address map.
            readyDevice_.store(nullptr, std::memory_order_release);
            asMap_.clear();
            liveTlasKeys_.clear();
            tlasMapVersion_.fetch_add(1ull, std::memory_order_release);
            retiredAs_.clear();
        }
        {
            std::lock_guard<std::mutex> lock(remapCacheMutex_);
            if (pool_core::IsProcessShuttingDown()) {
                static_cast<void>(cachedRemapTableBuf_.Detach());
            } else {
                cachedRemapTableBuf_.Reset();
            }
            cachedRemapDependencies_.reset();
            cachedRemapTableMask_ = 0u;
            cachedRemapBlasVersion_.store(0ull, std::memory_order_release);
        }
        blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
        ID3D12Device* const prevDev = device_.Get();
        uavLeasePool_.Clear();
        uploadLeasePool_.Clear();
        tlasLeasePool_.Clear();
        asSlabPool_.Clear();
        if (prevDev && !pool_core::IsProcessShuttingDown()) {
            static_cast<void>(pc_compat::memory::CardBufferHeapPool::Instance().TrimEmptyHeaps(prevDev, 0u));
        }
        if (pool_core::IsProcessShuttingDown()) {
            static_cast<void>(dummyTriangleInstances_.Detach());
            static_cast<void>(triangleRoot_.Detach());
            static_cast<void>(trianglePso_.Detach());
            static_cast<void>(dummyTlas_.Detach());
            static_cast<void>(remapPso_.Detach());
            static_cast<void>(remapRoot_.Detach());
            static_cast<void>(sanitizeVbPso_.Detach());
            static_cast<void>(clampIbPso_.Detach());
            static_cast<void>(sanitizeRoot_.Detach());
            static_cast<void>(device5_.Detach());
            static_cast<void>(device_.Detach());
        } else {
            dummyTriangleInstances_.Reset();
            triangleRoot_.Reset();
            trianglePso_.Reset();
            dummyTlas_.Reset();
            remapPso_.Reset();
            remapRoot_.Reset();
            sanitizeVbPso_.Reset();
            clampIbPso_.Reset();
            sanitizeRoot_.Reset();
            device5_.Reset();
            device_.Reset();
        }
        dummyTlasGpuVa_ = 0ull;
        triangleBufferFlags_ = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }

public:
    bool ResolveConsoleBuffer(
        ID3D12Device* device,
        ScarlettCommandList* scList,
        uint64_t consoleVa,
        uint64_t requiredBytes,
        ResolvedHostBuffer& out,
        bool forWrite = false,
        std::span<uint8_t> cpuSnapshot = {}) noexcept
    {
        out = {};
        if (consoleVa < 0x10000ull || requiredBytes == 0ull || !scList) {
            return false;
        }
        // A successful CPU snapshot leaves out empty. Resolve the title alias
        // at most once, whether it supplies the registration or the CPU bytes.
        std::optional<uint64_t> aliasVa;
        const auto resolveAlias = [&]() noexcept {
            if (!aliasVa) aliasVa = TryAliasConsoleVa(consoleVa);
            return *aliasVa;
        };
        const auto captureCpuSnapshot = [&]() noexcept {
            if (cpuSnapshot.empty()) return false;
            if (uma_upload::FastSafeCopyUmaBytesZeroExcept(consoleVa, cpuSnapshot.data(), cpuSnapshot.size())) {
                return true;
            }
            const uint64_t alias = resolveAlias();
            return alias != 0ull && uma_upload::FastSafeCopyUmaBytesZeroExcept(
                alias, cpuSnapshot.data(), cpuSnapshot.size());
        };
        if (!scList->resourceRegistry) return captureCpuSnapshot();
        ScarlettResourceAddressRegistry::ResolveOptions opts{};
        opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        opts.includeProxy = true;
        opts.includeNative = true;
        ScarlettResourceAddressRegistry::ResolvedEntry entry{};
        uint64_t effectiveConsoleVa = consoleVa;
        if (!scList->resourceRegistry->ResolveAny(consoleVa, entry, opts)) {
            const uint64_t alias = resolveAlias();
            if (alias == 0ull || !scList->resourceRegistry->ResolveAny(alias, entry, opts)) {
                return captureCpuSnapshot();
            }
            effectiveConsoleVa = alias;
        }
        pc_compat::ScarlettResource::MaterializeRegisteredBuffer(
            *scList->resourceRegistry, effectiveConsoleVa, entry);
        if (!entry.native || entry.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }
        const uint64_t remaining = pc_compat::binding_common::RootBufferRemaining(
            entry.desc, entry.offset, entry.backingBytes, entry.nativeBaseOffset);
        if (remaining < requiredBytes) {
            return false;
        }
        const uint64_t nativeOffset = entry.nativeBaseOffset + entry.offset;
        const D3D12_GPU_VIRTUAL_ADDRESS baseVa = entry.native->GetGPUVirtualAddress();
        if (baseVa == 0ull || nativeOffset > (UINT64_MAX - baseVa)) {
            return false;
        }

        if (forWrite) {
            // Postbuild overwrites this byte range. Avoid uploading stale title
            // memory over previously recorded writes to the same backing.
            out.titleProxy = std::move(entry.proxy);
            out.titleOffsetBytes = entry.offset;
        } else {
            // A CPU-owned matrix needs a recording-local snapshot. If any part
            // has a GPU writer, let the inline refresh merge the CPU-owned
            // bytes and preserve GPU writes in their original list order.
            if (!cpuSnapshot.empty() &&
                !GpuWrittenResourceTracker::Instance().IsRangeWritten(entry.native.Get(), nativeOffset, requiredBytes) &&
                !d3d12_internal::HasListDeferredGpuWriteOverlap(
                    scList, scList->bindingIdentity, scList->recordingGeneration,
                    entry.native.Get(), nativeOffset, requiredBytes) &&
                captureCpuSnapshot()) return true;
            if (!RetainOnCmdList(scList, entry.native.Get())) return false;

            // Refresh dirty UMA CPU writes before our sanitize/remap CS reads the buffer.
            pc_compat::d3d12_internal::UmaBufferRefreshContext refreshCtx{};
            refreshCtx.device = device;
            refreshCtx.cmdList = scList->desktop.Get();
            refreshCtx.transferResources = &scList->transferResources;
            refreshCtx.resourceRegistry = scList->resourceRegistry.get();
            refreshCtx.listKey = scList;
            refreshCtx.listIdentity = scList->bindingIdentity;
            refreshCtx.listGeneration =
                scList->recordingGeneration ^ (scList->cpuCopyMutationEpoch * 0x9E3779B97F4A7C15ull);
            refreshCtx.listRecordingGeneration = scList->recordingGeneration;
            refreshCtx.frameKey = scList->activePassShared
                ? (scList->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                : 0ull;
            refreshCtx.computeRecording = &scList->computeRecording;
            refreshCtx.deferGpuCopyToPrologue = false;
            refreshCtx.deferSyncToSubmit = false;
            // Materialization established the exact title window. The refresh
            // retains its normal token check without resolving that window again.
            static_cast<void>(pc_compat::d3d12_internal::RefreshUnwrappedUmaBufferRange(
                refreshCtx, entry.native.Get(), entry.baseAddress, entry.backingBytes, entry.offset,
                requiredBytes, entry.token, entry.nativeBaseOffset, entry.isProjectedBuffer));
        }

        if (entry.nativeBaseOffset != 0ull) {
            slabResolvedCount_.fetch_add(1ull, std::memory_order_relaxed);
        }

        out.resource = std::move(entry.native);
        out.offsetBytes = nativeOffset;
        out.gpuVa = baseVa + nativeOffset;
        out.remainingBytes = remaining;
        return true;
    }

    ComPtr<ID3D12Resource> LeaseUavBuffer(
        ID3D12Device* device,
        ScarlettCommandList* scList,
        uint64_t minBytes,
        std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>>& leasedList,
        uint64_t* capacity = nullptr) noexcept
    {
        uint64_t bucket = 0ull;
        ComPtr<ID3D12Resource> buf = uavLeasePool_.AcquireWithBudget(
            device, minBytes, bucket,
            [this](uint64_t needed) noexcept { TrimIdleBackingOnOom(needed); });
        if (!buf || !RetainOnCmdList(scList, buf.Get())) return {};
        try {
            leasedList.emplace_back(buf, bucket);
        } catch (...) {
        }
        if (capacity) *capacity = bucket;
        return buf;
    }

    pool_core::PooledBufferRecycler::AcquiredBuffer AcquireUpload(
        ID3D12Device* device, uint64_t bytes, bool exactBucket = false) noexcept
    {
        pool_core::PooledBufferRecycler::AcquiredBuffer upload;
        if (FAILED(uploadLeasePool_.Acquire(device, bytes, upload, exactBucket))) return {};
        if (!upload.reused) {
            if (auto budget = PhysicalMemoryAccount::GetPrimaryAccount()) {
                const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD,
                    D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                static_cast<void>(budget->TagCommittedResource(
                    device, upload.resource.Get(), heap, PhysicalMemoryPool::Upload, upload.capacityBytes));
            }
            HwRtBackingTelemetryTag::Attach(*device, *upload.resource.Get(), HwRtBackingKind::Upload);
        }
        return upload;
    }

    ComPtr<ID3D12Resource> UploadCpuStage(
        ID3D12Device* device,
        ScarlettCommandList* scList,
        const void* data,
        size_t bytes) noexcept
    {
        if (!data || bytes == 0u) return {};
        auto upload = AcquireUpload(device, bytes);
        if (!upload.resource || !RetainOnCmdList(scList, upload.resource.Get())) return {};
        std::memcpy(upload.mapped, data, bytes);
        return std::move(upload.resource);
    }

    struct BlasUploadPage {
        pool_core::PooledBufferRecycler::AcquiredBuffer buffer;
        D3D12_GPU_VIRTUAL_ADDRESS base = 0ull;
        uint64_t usedBytes = 0ull;
    };

    BlasUploadView UploadBlasStage(
        ID3D12Device* device, ScarlettCommandList* scList,
        BlasUploadPage& batchPage, std::span<const uint8_t> staging, bool exactBucket = false) noexcept
    {
        const uint64_t stride = AlignUp256(staging.size());
        // A large one-off allocation cannot donate its tail to a small BLAS
        // whose retained topology may outlive the one-off allocation's owner.
        BlasUploadPage dedicated;
        auto& page = stride > kMinLeaseBytes ? dedicated : batchPage;
        if (!page.buffer.resource || stride > page.buffer.capacityBytes - page.usedBytes) {
            auto next = AcquireUpload(device, (std::max)(stride, kMinLeaseBytes), exactBucket);
            if (!next.resource) return {};
            const auto base = next.resource->GetGPUVirtualAddress();
            if (!base || !RetainOnCmdList(scList, next.resource.Get())) return {};
            page = {std::move(next), base, 0ull};
        }

        // A recording and its replays hold the page. Only new, aligned ranges
        // in this batch can be written before the last execution retires.
        const BlasUploadView result{page.buffer.resource.Get(), page.base + page.usedBytes,
            {page.buffer.mapped + page.usedBytes, staging.size()}};
        std::memcpy(page.buffer.mapped + page.usedBytes, staging.data(), staging.size());
        page.usedBytes += stride;
        return result;
    }

    void EmitPostbuildInfos(
        ID3D12Device* device,
        ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4,
        D3D12_GPU_VIRTUAL_ADDRESS asGpuVa,
        uint64_t resultMaxSize,
        const std::vector<std::pair<uint64_t, uint32_t>>& descs) noexcept
    {
        if (descs.empty()) return;
        const uint64_t toldSize = AlignUp256(resultMaxSize);
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
        const auto listType = cmdlist::GetCachedListType(scList);
        const bool canWriteImmediate = SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) &&
            (options.WriteBufferImmediateSupportFlags & (1u << listType)) != 0u;
        ComPtr<ID3D12Resource> sizeUpload;
        const auto copyResult = [&](const ResolvedHostBuffer& dst, ID3D12Resource* src, uint64_t bytes) noexcept {
            // The copy stages an unpredicated postbuild query result. CopyBufferRegion
            // obeys the title predicate, so suspend it for this internal copy only.
            const auto* side = cmdlist::FindSideState(scList);
            if (side && side->predicationBuffer) {
                list4->SetPredication(nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
            }
            list4->CopyBufferRegion(dst.resource.Get(), dst.offsetBytes, src, 0ull, bytes);
            if (side && side->predicationBuffer) {
                list4->SetPredication(side->predicationBuffer, side->predicationOffset, side->predicationOp);
            }
        };

        for (const auto& [destVa, infoType] : descs) {
            const bool sizeInfo = infoType == 0u || infoType == 3u;
            if (destVa < 0x10000ull || (!sizeInfo && (infoType != 2u || asGpuVa == 0ull))) continue;
            const uint64_t bytes = sizeInfo ? 8ull : 16ull;
            ResolvedHostBuffer resolved{};
            if (!ResolveConsoleBuffer(device, scList, destVa, bytes, resolved, /*forWrite=*/true)) continue;
            D3D12_HEAP_PROPERTIES heap{};
            if (FAILED(pc_compat::GetBufferBackingHeapProperties(*resolved.resource.Get(), &heap, nullptr))) continue;
            const bool uploadHeap = heap.Type == D3D12_HEAP_TYPE_UPLOAD || heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD;
            const auto* proxy = ScarlettResource::TryFromResource(resolved.titleProxy.Get());
            const bool publishTitleSize = sizeInfo && proxy && proxy->ActiveCpuAddress();
            const bool writeImmediate = sizeInfo && canWriteImmediate && !publishTitleSize &&
                (resolved.gpuVa & 3ull) == 0ull;

            // CPU-visible sizes use the existing fence-ordered readback publisher
            // with the same immutable upload payload used by the GPU copy.
            if (sizeInfo && (!writeImmediate || uploadHeap)) {
                if (uploadHeap && !publishTitleSize) continue;
                if (!sizeUpload) sizeUpload = UploadCpuStage(device, scList, &toldSize, sizeof(toldSize));
                if (!sizeUpload) continue;
            }
            const auto publishSize = [&]() noexcept {
                if (publishTitleSize) {
                    static_cast<void>(cmdlist::TryQueueBufferCpuReadback(scList, nullptr, resolved.titleProxy.Get(),
                        resolved.resource.Get(), resolved.titleOffsetBytes, resolved.offsetBytes, bytes,
                        {.stagedUpload = sizeUpload.Get(), .knownDstHeap = &heap}));
                }
            };
            if (uploadHeap) {
                if (sizeInfo) publishSize();
                continue;
            }

            uint64_t bucket = 0ull;
            ComPtr<ID3D12Resource> pbBuf;
            if (!sizeInfo) {
                pbBuf = uavLeasePool_.Acquire(device, 256ull, bucket);
                if (!pbBuf || !RetainOnCmdList(scList, pbBuf.Get())) continue;
            }
            if (heap.Type == D3D12_HEAP_TYPE_READBACK && !RetainOnCmdList(scList, resolved.resource.Get())) continue;
            barrier_state::ExternalPassResourceSnapshot state{};
            // State belongs to the whole native buffer, which can be a slab shared
            // by multiple title allocations. Mark ownership only for the written bytes.
            const barrier_state::ExternalPassResourceRequest request{
                resolved.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_DEST};
            if (FAILED(barrier_state::TransitionResourceForExternalPass(*scList, request, state))) continue;

            if (writeImmediate) {
                const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER params[2]{
                    {resolved.gpuVa, static_cast<UINT32>(toldSize)},
                    {resolved.gpuVa + sizeof(UINT32), static_cast<UINT32>(toldSize >> 32u)}
                };
                list4->WriteBufferImmediate(2u, params, nullptr);
            } else if (sizeInfo) {
                copyResult(resolved, sizeUpload.Get(), bytes);
            } else {
                const D3D12_RESOURCE_BARRIER toUav = translated_detail::MakeTransitionBarrier(
                    pbBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                list4->ResourceBarrier(1u, &toUav);
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pbDesc{};
                pbDesc.DestBuffer = pbBuf->GetGPUVirtualAddress();
                pbDesc.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION;
                list4->EmitRaytracingAccelerationStructurePostbuildInfo(&pbDesc, 1u, &asGpuVa);
                const D3D12_RESOURCE_BARRIER toCopy = translated_detail::MakeTransitionBarrier(
                    pbBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list4->ResourceBarrier(1u, &toCopy);
                copyResult(resolved, pbBuf.Get(), bytes);
                const D3D12_RESOURCE_BARRIER toCommon = translated_detail::MakeTransitionBarrier(
                    pbBuf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                list4->ResourceBarrier(1u, &toCommon);
                uavLeasePool_.TrackInFlight(std::move(pbBuf), bucket);
            }
            GpuWrittenResourceTracker::Instance().MarkWritten(
                resolved.resource.Get(), resolved.offsetBytes, resolved.offsetBytes + bytes);
            scList->NotifyIndirectClampBarrierOrWrite(resolved.resource.Get(), /*marksUnrestoredDefaultWrite=*/false);
            const HRESULT restoreHr = barrier_state::RestoreResourceAfterExternalPass(*scList, state);
            if (FAILED(restoreHr)) {
                scList->RecordFailure("XboxBvhBuilder::PostbuildInfo", 0u, _ReturnAddress(), restoreHr, destVa, infoType);
                return;
            }
            publishSize();
        }
    }

private:
    struct CompactionCapture {
        std::shared_ptr<CompactionReadbackBatch> batch;
        ComPtr<ID3D12Resource> output;
    };

    CompactionCapture BeginCompactionCapture(
        ID3D12Device* device, ScarlettCommandList* scList, ID3D12GraphicsCommandList4* list4,
        size_t slots, std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>>& leasedUavBuffers) noexcept
    try
    {
        auto* side = d3d12_internal::cmdlist_core_detail::GetOrCreateSideState(scList);
        if (!side) return {};
        auto batch = std::make_shared<CompactionReadbackBatch>(slots);
        const uint64_t bytes = slots * sizeof(uint64_t);
        if (!d3d12_internal::cmdlist_core_detail::AcquireSmallBufferReadback(
                device, bytes, batch->readback, batch->offset) ||
            !RetainOnCmdList(scList, batch->readback.Get())) {
            return {};
        }
        auto output = LeaseUavBuffer(device, scList, bytes, leasedUavBuffers);
        if (!output) return {};
        side->hwrtCompactionReadbacks.push_back(batch);
        const auto barrier = translated_detail::MakeTransitionBarrier(
            output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list4->ResourceBarrier(1u, &barrier);
        return {std::move(batch), std::move(output)};
    }
    catch (...) {
        return {};
    }

    static D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC CaptureCompactedSize(
        const CompactionCapture& capture, HostAsEntry& entry) noexcept
    {
        entry.compactionReadback = capture.batch;
        entry.compactionSlot = capture.batch->count++;
        return {capture.output->GetGPUVirtualAddress() + entry.compactionSlot * sizeof(uint64_t),
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE};
    }

    static void FinishCompactionCapture(
        ID3D12GraphicsCommandList4* list4, const CompactionCapture& capture) noexcept
    {
        if (!capture.batch) return;
        auto state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (capture.batch->count) {
            const auto toCopy = translated_detail::MakeTransitionBarrier(
                capture.output.Get(), state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list4->ResourceBarrier(1u, &toCopy);
            list4->CopyBufferRegion(capture.batch->readback.Get(), capture.batch->offset,
                capture.output.Get(), 0ull, capture.batch->count * sizeof(uint64_t));
            state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        }
        const auto toCommon = translated_detail::MakeTransitionBarrier(
            capture.output.Get(), state, D3D12_RESOURCE_STATE_COMMON);
        list4->ResourceBarrier(1u, &toCommon);
    }

    // Only the scratch addresses are shared by a BLAS run. The native builder
    // may execute independent builds in parallel, so every build gets its
    // own prebuild-sized slice. A page stays in UAV state until it is closed.
    class BlasScratchPage {
    public:
        explicit BlasScratchPage(ID3D12GraphicsCommandList4& list) noexcept : list_(list) {}
        ~BlasScratchPage() noexcept { Close(); }
        BlasScratchPage(const BlasScratchPage&) = delete;
        BlasScratchPage& operator=(const BlasScratchPage&) = delete;

        template <typename LeaseFn>
        D3D12_GPU_VIRTUAL_ADDRESS Allocate(uint64_t bytes, LeaseFn&& lease) noexcept
        {
            if (bytes > UINT64_MAX - 255ull) return 0ull;
            const uint64_t length = AlignUp256(bytes);
            if (!buffer_ || length > capacity_ - cursor_) {
                Close();
                // Use the allocated bucket's slack. Never grow an allocation
                // to reserve space for requirements that are still unknown.
                buffer_ = lease(length, capacity_);
                if (!buffer_) return 0ull;
                base_ = buffer_->GetGPUVirtualAddress();
                const auto toUav = translated_detail::MakeTransitionBarrier(
                    buffer_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                list_.ResourceBarrier(1u, &toUav);
            }
            const auto address = base_ + cursor_;
            cursor_ += length;
            return address;
        }

        void Close() noexcept
        {
            if (!buffer_) return;
            const auto toCommon = translated_detail::MakeTransitionBarrier(
                buffer_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
            list_.ResourceBarrier(1u, &toCommon);
            buffer_.Reset();
            cursor_ = 0ull;
        }

    private:
        ID3D12GraphicsCommandList4& list_;
        ComPtr<ID3D12Resource> buffer_;
        D3D12_GPU_VIRTUAL_ADDRESS base_ = 0ull;
        uint64_t capacity_ = 0ull;
        uint64_t cursor_ = 0ull;
    };

    class BlasBuildBarriers {
    public:
        explicit BlasBuildBarriers(ID3D12GraphicsCommandList4& list) noexcept : list_(list) {}
        ~BlasBuildBarriers() noexcept { Flush(); }

        void Prepare(D3D12_GPU_VIRTUAL_ADDRESS dest, D3D12_GPU_VIRTUAL_ADDRESS source) noexcept
        {
            // The AS slab allocator gives each live BLAS a distinct slice.
            // Only exact addresses can overlap, including two bindings that
            // share an in-place refit or a pending read of the next destination.
            if (count_ == pending_.size()) {
                Flush();
                return;
            }
            for (size_t i = 0u; i < count_; ++i) {
                const auto& prior = pending_[i];
                if (prior.dest == dest || prior.source == dest || prior.dest == source) {
                    Flush();
                    return;
                }
            }
        }

        void Record(ID3D12Resource* destResource, ID3D12Resource* sourceResource,
                    D3D12_GPU_VIRTUAL_ADDRESS dest, D3D12_GPU_VIRTUAL_ADDRESS source) noexcept
        {
            pending_[count_++] = {destResource, sourceResource, dest, source};
        }

        void Flush() noexcept
        {
            if (count_ == 0u) return;
            std::array<D3D12_RESOURCE_BARRIER, 2u * kMaxPending> barriers;
            UINT numBarriers = 0u;
            const auto append = [&](ID3D12Resource* resource) noexcept {
                if (!resource) return;
                const auto end = barriers.begin() + numBarriers;
                if (std::none_of(barriers.begin(), end, [resource](const auto& barrier) {
                        return barrier.UAV.pResource == resource;
                    })) {
                    barriers[numBarriers++] = translated_detail::MakeUavBarrier(resource);
                }
            };
            for (size_t i = 0u; i < count_; ++i) {
                append(pending_[i].destResource);
                append(pending_[i].sourceResource);
            }
            list_.ResourceBarrier(numBarriers, barriers.data());
            count_ = 0u;
        }

    private:
        static constexpr size_t kMaxPending = 16u;
        struct Pending {
            ID3D12Resource* destResource;
            ID3D12Resource* sourceResource;
            D3D12_GPU_VIRTUAL_ADDRESS dest;
            D3D12_GPU_VIRTUAL_ADDRESS source;
        };
        ID3D12GraphicsCommandList4& list_;
        std::array<Pending, kMaxPending> pending_;
        size_t count_ = 0u;
    };

    HRESULT ExecuteBlasBatch(
        ID3D12Device* device,
        ID3D12Device5* dev5,
        ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4,
        std::span<const OwnedBuildRequest> batch) noexcept
    try
    {
        if (batch.empty()) return S_OK;

        // Geometry can be updated, recycled, or unmapped after this recording.
        // Resolve all live inputs on the list that received the request.
        // Global UAV barrier before reading GPU-produced geometry (e.g., skinned VBs).
        const D3D12_RESOURCE_BARRIER preUav = translated_detail::MakeUavBarrier(nullptr);
        list4->ResourceBarrier(1u, &preUav);

        BlasBuildBarriers buildBarriers(*list4);
        BlasUploadPage uploadPage, indexUploadPage;
        std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>> leasedUavBuffers;
        BlasScratchPage scratchPage(*list4);
        constexpr uint32_t flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        const size_t slots = static_cast<size_t>(std::count_if(batch.begin(), batch.end(), [](const auto& req) {
            return (req.flags & flags) == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
        }));
        auto compaction = slots ? BeginCompactionCapture(device, scList, list4, slots, leasedUavBuffers)
                                : CompactionCapture{};
        HRESULT result = S_OK;
        for (const auto& req : batch) {
            if (req.geometries.empty()) continue;
            if (!req.destVa) {
                result = E_INVALIDARG;
                break;
            }
            const HRESULT hr = ExecuteSingleBlas(device, dev5, scList, list4, req,
                leasedUavBuffers, buildBarriers, uploadPage, indexUploadPage, scratchPage,
                (req.flags & flags) == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION
                    ? &compaction : nullptr);
            if (FAILED(hr)) {
                result = hr;
                break;
            }
        }
        scratchPage.Close();
        buildBarriers.Flush();
        FinishCompactionCapture(list4, compaction);

        // Return all leased UAV scratch/sanitized buffers to the fence-retired pool.
        for (auto& [buf, bucket] : leasedUavBuffers) {
            uavLeasePool_.TrackInFlight(std::move(buf), bucket);
        }
        return result;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    HRESULT RecordBlasTriangles(ID3D12Device* device, ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4, std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> geometries,
        HostAsEntry& entry)
    {
        if (!trianglePso_) return S_OK;
        constexpr uint64_t bytesPerTriangle = 9u * sizeof(float);
        constexpr uint64_t addressableBytes = uint64_t{UINT32_MAX} + 1ull;
        const auto primitiveCount = [](const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& triangles) {
            return (triangles.IndexCount ? triangles.IndexCount : triangles.VertexCount) / 3u;
        };
        // The recording retains the owning entry. ExecuteSingleBlas reuses
        // that entry only for a native shape-matched refit, so its immutable
        // geometry prefix does not need a new CPU allocation.
        const bool initialize = !entry.triangleData;
        const uint64_t headerBytes = geometries.size() * sizeof(uint32_t);
        uint64_t bytes = headerBytes;
        std::vector<uint32_t> offsets;
        if (initialize) offsets.resize(geometries.size());
        for (size_t i = 0u; i < geometries.size(); ++i) {
            if (geometries[i].Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) continue;
            const auto& triangles = geometries[i].Triangles;
            const uint32_t primitives = primitiveCount(triangles);
            if (!primitives) continue;
            const uint64_t vertexBase = triangles.VertexBuffer.StartAddress;
            const uint64_t stride = triangles.VertexBuffer.StrideInBytes;
            const uint64_t vertexEnd = (vertexBase & 15ull) + uint64_t{triangles.VertexCount - 1u} * stride +
                DxrVertexElementBytes(triangles.VertexFormat);
            const uint64_t indexEnd = (triangles.IndexBuffer & 15ull) +
                uint64_t{triangles.IndexCount} * (triangles.IndexFormat == DXGI_FORMAT_R32_UINT ? 4ull : 2ull);
            // A refit can supply new source addresses even when its shape
            // and destination layout have already been validated.
            if (vertexEnd > addressableBytes || indexEnd > addressableBytes) {
                return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
            }
            if (initialize) {
                const uint64_t triangleBytes = uint64_t{primitives} * bytesPerTriangle;
                if (triangleBytes > addressableBytes || bytes > addressableBytes - triangleBytes) {
                    return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
                }
                offsets[i] = static_cast<uint32_t>(bytes);
                bytes += triangleBytes;
            }
        }

        if (initialize) {
            if (bytes == headerBytes) return S_OK;
            const HRESULT hr = CreateTriangleBuffer(device, bytes, entry.triangleData);
            if (FAILED(hr)) return hr;
            entry.triangleDataBytes = bytes;
        }
        auto* const data = entry.triangleData.Get();
        ComPtr<ID3D12Resource> headers;
        if (initialize) {
            headers = UploadCpuStage(device, scList, offsets.data(), static_cast<size_t>(headerBytes));
            if (!headers) return E_OUTOFMEMORY;
        }
        if (headers) {
            const auto toCopy = translated_detail::MakeTransitionBarrier(
                data, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            list4->ResourceBarrier(1u, &toCopy);
            list4->CopyBufferRegion(data, 0ull, headers.Get(), 0ull, headerBytes);
        }
        const auto toUav = translated_detail::MakeTransitionBarrier(data,
            headers ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list4->ResourceBarrier(1u, &toUav);
        list4->SetPipelineState(trianglePso_.Get());
        list4->SetComputeRootSignature(triangleRoot_.Get());
        list4->SetComputeRootUnorderedAccessView(4u, data->GetGPUVirtualAddress());
        uint64_t outputOffset = headerBytes;
        for (const auto& geometry : geometries) {
            if (geometry.Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) continue;
            const auto& triangles = geometry.Triangles;
            const uint32_t primitives = primitiveCount(triangles);
            if (!primitives) continue;
            const uint64_t vb = triangles.VertexBuffer.StartAddress;
            const uint64_t ib = triangles.IndexBuffer;
            const uint64_t transform = triangles.Transform3x4;
            const uint64_t vbRoot = vb & ~15ull;
            const uint32_t indexBytes = ib ? (triangles.IndexFormat == DXGI_FORMAT_R32_UINT ? 4u : 2u) : 0u;
            const uint32_t constants[]{primitives, static_cast<uint32_t>(outputOffset), static_cast<uint32_t>(triangles.VertexFormat),
                static_cast<uint32_t>(triangles.VertexBuffer.StrideInBytes), static_cast<uint32_t>(vb & 15ull),
                indexBytes, static_cast<uint32_t>(ib & 15ull), transform ? 1u : 0u};
            list4->SetComputeRoot32BitConstants(0u, _countof(constants), constants, 0u);
            list4->SetComputeRootShaderResourceView(1u, vbRoot);
            list4->SetComputeRootShaderResourceView(2u, ib ? ib & ~15ull : vbRoot);
            list4->SetComputeRootShaderResourceView(3u, transform ? transform : vbRoot);
            DispatchHwrtElements(list4, primitives);
            outputOffset += uint64_t{primitives} * bytesPerTriangle;
        }
        const auto toCommon = translated_detail::MakeTransitionBarrier(
            data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        list4->ResourceBarrier(1u, &toCommon);
        return S_OK;
    }

    HRESULT ExecuteSingleBlas(
        ID3D12Device* device,
        ID3D12Device5* dev5,
        ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4,
        const OwnedBuildRequest& req,
        std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>>& leasedUavBuffers,
        BlasBuildBarriers& buildBarriers,
        BlasUploadPage& uploadPage,
        BlasUploadPage& indexUploadPage,
        BlasScratchPage& scratchPage,
        CompactionCapture* compaction) noexcept
    try
    {
        std::vector<uint8_t> cpuStage;
        std::vector<uint8_t> cookedIndices;
        const bool stageIndexProof = IsHwRtRefitEnabledByEnv() &&
            (req.flags & (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
                          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)) != 0u;
        auto& indexBytes = stageIndexProof ? cookedIndices : cpuStage;
        bool hasGpuCookedIndices = false;
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> hostGeoms;
        hostGeoms.reserve(req.geometries.size());

        struct StageFixup {
            size_t geomIndex = 0u;
            enum class Field : uint8_t { Index, Vertex, Transform, Aabb } field = Field::Vertex;
            uint64_t stageOffset = 0ull;
        };
        std::vector<StageFixup> fixups;
        std::vector<ID3D12Resource*> sanitizedUavToRead;

        auto copyAlignedBuffer = [&](ResolvedHostBuffer& source, uint64_t bytes, uint64_t capacity) noexcept {
            ComPtr<ID3D12Resource> padded = LeaseUavBuffer(device, scList, capacity, leasedUavBuffers);
            if (!padded) return false;
            auto* const original = source.resource.Get();
            const auto current = barrier_state::QueryResourceHostState(*scList, original,
                D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON);
            const bool transitionSource = current.state != D3D12_RESOURCE_STATE_COMMON &&
                !(current.state & D3D12_RESOURCE_STATE_COPY_SOURCE);
            if (transitionSource && current.fixedHeapState) return false;
            if (transitionSource) {
                const auto toSource = translated_detail::MakeTransitionBarrier(original,
                    current.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
                list4->ResourceBarrier(1u, &toSource);
            }
            const auto toDest = translated_detail::MakeTransitionBarrier(
                padded.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            list4->ResourceBarrier(1u, &toDest);
            list4->CopyBufferRegion(padded.Get(), 0ull, original, source.offsetBytes, bytes);
            const auto toCommon = translated_detail::MakeTransitionBarrier(
                padded.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            list4->ResourceBarrier(1u, &toCommon);
            if (transitionSource) {
                const auto restore = translated_detail::MakeTransitionBarrier(original,
                    D3D12_RESOURCE_STATE_COPY_SOURCE, current.state);
                list4->ResourceBarrier(1u, &restore);
            }
            // The copy reads exactly the guest bytes. Any fetched padding
            // lanes in the final DWORD are masked off by the decoder.
            source.gpuVa = padded->GetGPUVirtualAddress();
            source.resource = std::move(padded);
            source.offsetBytes = 0ull;
            source.remainingBytes = capacity;
            return true;
        };

        auto padRawTail = [&](ResolvedHostBuffer& source, uint64_t bytes) noexcept {
            const uint64_t prefix = source.gpuVa & 3ull;
            const uint64_t rawBytes = ((prefix + bytes + 3ull) & ~3ull) - prefix;
            if (rawBytes <= source.remainingBytes) return true;
            // The guest range can end before the native padded shadow. Query
            // that backing only when the existing range proof needs extension.
            const uint64_t hostWidth = source.resource->GetDesc().Width;
            if (source.offsetBytes >= hostWidth || bytes > hostWidth - source.offsetBytes) return false;
            return rawBytes <= hostWidth - source.offsetBytes || copyAlignedBuffer(source, bytes, rawBytes);
        };

        auto dispatchSanitize = [&](
            ID3D12PipelineState* pso,
            D3D12_GPU_VIRTUAL_ADDRESS srcVa,
            uint64_t srcBytes,
            uint32_t count,
            uint32_t limit,
            uint32_t mode,
            uint64_t dstBytes,
            D3D12_GPU_VIRTUAL_ADDRESS& outDstVa) noexcept -> bool {
            const D3D12_GPU_VIRTUAL_ADDRESS alignedSrc = srcVa & ~15ull;
            const uint32_t srcBias = static_cast<uint32_t>(srcVa - alignedSrc);
            // Raw loads use a 32-bit byte offset from the aligned root VA.
            // The last 16-bit index load reads within its enclosing DWORD.
            constexpr uint64_t rawAddressBytes = 1ull << 32u;
            if (!pso || !sanitizeRoot_ || count == 0u ||
                srcBytes > rawAddressBytes - srcBias || dstBytes > rawAddressBytes) {
                return false;
            }
            ComPtr<ID3D12Resource> dstBuf = LeaseUavBuffer(device, scList, dstBytes, leasedUavBuffers);
            if (!dstBuf) return false;
            const D3D12_RESOURCE_BARRIER toUav = translated_detail::MakeTransitionBarrier(
                dstBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list4->ResourceBarrier(1u, &toUav);
            const uint32_t params[4]{count, limit, srcBias, mode};
            list4->SetPipelineState(pso);
            list4->SetComputeRootSignature(sanitizeRoot_.Get());
            list4->SetComputeRoot32BitConstants(0u, 4u, params, 0u);
            list4->SetComputeRootShaderResourceView(1u, alignedSrc);
            list4->SetComputeRootUnorderedAccessView(2u, dstBuf->GetGPUVirtualAddress());
            DispatchHwrtElements(list4, count);
            sanitizedUavToRead.push_back(dstBuf.Get());
            outDstVa = dstBuf->GetGPUVirtualAddress();
            return true;
        };

        uint64_t geomsSkippedHere = 0ull;
        uint64_t validGeomsHere = 0ull;
        for (const auto& g : req.geometries) {
            if (AppendEmptyGeometry(g, hostGeoms)) continue;
            const size_t fixupMark = fixups.size();
            const size_t indexStageMark = cookedIndices.size();
            auto skipGeometry = [&]() noexcept {
                if (fixups.size() > fixupMark) {
                    fixups.resize(fixupMark);
                    blasFixupRollbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                }
                cookedIndices.resize(indexStageMark);
                ++geomsSkippedHere;
            };
            if (g.isTriangles) {
                const DXGI_FORMAT vfmt = MapConsoleVertexFormat(g.vertexFormat);
                const uint64_t vAlign = DxrVertexAlignment(vfmt);
                if (vAlign == 0ull || g.vertexCount == 0u || g.vertexBuffer < 0x10000ull) {
                    skipGeometry();
                    continue;
                }
                D3D12_RAYTRACING_GEOMETRY_DESC d{};
                d.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                d.Flags = static_cast<D3D12_RAYTRACING_GEOMETRY_FLAGS>(g.flags & 0x3u);
                d.Triangles.VertexFormat = vfmt;
                d.Triangles.VertexCount = g.vertexCount;

                // 1. Vertex Buffer (quant24 CPU decode, GPU float sanitizer, or direct/staged).
                const size_t geomIdx = hostGeoms.size();
                if (g.vertexFormat == kConsoleQuant24VertexFormat) {
                    uint64_t stageOff = 0ull;
                    if (!DecodeQuant24VertexBufferCpu(g.vertexBuffer, g.vertexCount, g.vertexStride, cpuStage, stageOff)) {
                        skipGeometry();
                        continue;
                    }
                    d.Triangles.VertexBuffer.StrideInBytes = 12ull;
                    fixups.push_back(StageFixup{geomIdx, StageFixup::Field::Vertex, stageOff});
                } else {
                    const uint64_t elemBytes = DxrVertexElementBytes(vfmt);
                    const uint32_t rawStride = ConsoleTriangleVertexStride(g);
                    const uint64_t vbBytes = static_cast<uint64_t>(g.vertexCount - 1u) * rawStride + elemBytes;
                    bool vbResolved = false;
                    ResolvedHostBuffer hostVb{};
                    if (ResolveConsoleBuffer(device, scList, g.vertexBuffer, vbBytes, hostVb)) {
                        if (IsFloat32VertexFormat(g.vertexFormat) &&
                            (hostVb.gpuVa & 3ull) == 0ull &&
                            (rawStride & 3ull) == 0ull) {
                            D3D12_GPU_VIRTUAL_ADDRESS sanVa = 0ull;
                            if (dispatchSanitize(
                                    sanitizeVbPso_.Get(), hostVb.gpuVa, vbBytes, g.vertexCount,
                                    rawStride,
                                    Float32VertexComponents(g.vertexFormat),
                                    static_cast<uint64_t>(g.vertexCount) * 12ull, sanVa)) {
                                d.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                                d.Triangles.VertexBuffer.StartAddress = sanVa;
                                d.Triangles.VertexBuffer.StrideInBytes = 12ull;
                                vbResolved = true;
                            }
                        } else if ((hostVb.gpuVa % vAlign) == 0ull) {
                            if (trianglePso_ && !padRawTail(hostVb, vbBytes)) {
                                return E_OUTOFMEMORY;
                            }
                            d.Triangles.VertexBuffer.StartAddress = hostVb.gpuVa;
                            d.Triangles.VertexBuffer.StrideInBytes = rawStride;
                            vbResolved = true;
                        }
                    }
                    if (!vbResolved) {
                        // Raw UMA CPU staging fallback (16-byte aligned; sanitizes float32 positions).
                        std::vector<uint8_t> tmp(static_cast<size_t>(vbBytes));
                        if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                                g.vertexBuffer, tmp.data(), tmp.size())) {
                            skipGeometry();
                            continue;
                        }
                        uint64_t stageOff = 0ull;
                        AppendAligned16(cpuStage, stageOff);
                        if (IsFloat32VertexFormat(g.vertexFormat)) {
                            const size_t start = cpuStage.size();
                            cpuStage.resize(start + static_cast<size_t>(g.vertexCount) * 12u);
                            const uint32_t comps = Float32VertexComponents(g.vertexFormat);
                            for (uint32_t v = 0u; v < g.vertexCount; ++v) {
                                float pos[3]{0.0f, 0.0f, 0.0f};
                                std::memcpy(pos, tmp.data() + static_cast<size_t>(v) * static_cast<size_t>(rawStride),
                                            static_cast<size_t>(comps) * sizeof(float));
                                SanitizePositionCpu(pos);
                                std::memcpy(cpuStage.data() + start + static_cast<size_t>(v) * 12u, pos, 12u);
                            }
                            d.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                            d.Triangles.VertexBuffer.StrideInBytes = 12ull;
                        } else {
                            cpuStage.insert(cpuStage.end(), tmp.begin(), tmp.end());
                            d.Triangles.VertexBuffer.StrideInBytes = rawStride;
                        }
                        fixups.push_back(StageFixup{geomIdx, StageFixup::Field::Vertex, stageOff});
                    }
                }

                // 2. Index Buffer (meshlet CPU decode, GPU IB clamp CS, or CPU clamped staging).
                if (g.indexCount > 0u) {
                    const uint32_t triCount = g.indexCount / 3u;
                    if (triCount == 0u || g.indexBuffer < 0x10000ull) {
                        skipGeometry();
                        continue;
                    }
                    if (g.indexFormat == kConsoleMeshletIndexFormat) {
                        uint64_t stageOff = 0ull;
                        uint32_t decodedCount = 0u;
                        if (!DecodeMeshletIndexBufferCpu(
                                g.indexBuffer, g.indexCount, g.vertexCount, g.vertexStride,
                                indexBytes, stageOff, decodedCount)) {
                            skipGeometry();
                            continue;
                        }
                        d.Triangles.IndexFormat = DXGI_FORMAT_R16_UINT;
                        d.Triangles.IndexCount = decodedCount;
                        fixups.push_back(StageFixup{geomIdx, StageFixup::Field::Index, stageOff});
                    } else {
                        const DXGI_FORMAT pcIfmt = MapConsoleIndexFormat(g.indexFormat);
                        if (pcIfmt != DXGI_FORMAT_R16_UINT && pcIfmt != DXGI_FORMAT_R32_UINT) {
                            skipGeometry();
                            continue;
                        }
                        const bool is32 = (pcIfmt == DXGI_FORMAT_R32_UINT);
                        const uint64_t ibBytes = static_cast<uint64_t>(triCount) * 3ull * (is32 ? 4ull : 2ull);
                        bool ibResolved = false;
                        ResolvedHostBuffer hostIb{};
                        if (ResolveConsoleBuffer(device, scList, g.indexBuffer, ibBytes, hostIb) &&
                            (hostIb.gpuVa & (is32 ? 3ull : 1ull)) == 0ull) {
                            if (!padRawTail(hostIb, ibBytes)) return E_OUTOFMEMORY;
                            D3D12_GPU_VIRTUAL_ADDRESS clampedIbVa = 0ull;
                            if (dispatchSanitize(
                                    clampIbPso_.Get(), hostIb.gpuVa, ibBytes, triCount, g.vertexCount,
                                    is32 ? 1u : 0u, static_cast<uint64_t>(triCount) * 12ull, clampedIbVa)) {
                                d.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
                                d.Triangles.IndexCount = triCount * 3u;
                                d.Triangles.IndexBuffer = clampedIbVa;
                                ibResolved = true;
                            }
                        }
                        if (!ibResolved) {
                            std::vector<uint8_t> tmp(static_cast<size_t>(ibBytes));
                            if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                                    g.indexBuffer, tmp.data(), tmp.size())) {
                                skipGeometry();
                                continue;
                            }
                            uint64_t stageOff = 0ull;
                            AppendAligned16(indexBytes, stageOff);
                            const size_t start = indexBytes.size();
                            indexBytes.resize(start + static_cast<size_t>(triCount) * 12u, 0u);
                            uint32_t* dst = reinterpret_cast<uint32_t*>(indexBytes.data() + start);
                            for (uint32_t t = 0u; t < triCount; ++t) {
                                uint32_t tri[3]{};
                                if (is32) {
                                    std::memcpy(tri, tmp.data() + static_cast<size_t>(t) * 12u, 12u);
                                } else {
                                    uint16_t h[3]{};
                                    std::memcpy(h, tmp.data() + static_cast<size_t>(t) * 6u, 6u);
                                    tri[0] = h[0]; tri[1] = h[1]; tri[2] = h[2];
                                }
                                if (tri[0] >= g.vertexCount || tri[1] >= g.vertexCount || tri[2] >= g.vertexCount) {
                                    tri[0] = tri[1] = tri[2] = 0u;
                                }
                                std::memcpy(dst + static_cast<size_t>(t) * 3u, tri, 12u);
                            }
                            d.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
                            d.Triangles.IndexCount = triCount * 3u;
                            fixups.push_back(StageFixup{geomIdx, StageFixup::Field::Index, stageOff});
                        }
                    }
                } else {
                    d.Triangles.IndexFormat = DXGI_FORMAT_UNKNOWN;
                    d.Triangles.IndexCount = 0u;
                }

                // A CPU snapshot survives ring reuse. A GPU-written matrix
                // must stay in the draw's GPU order even if the CPU mirror is readable.
                if (g.transform3x4) {
                    std::array<uint8_t, 12u * sizeof(float)> matrix;
                    ResolvedHostBuffer transform{};
                    if (!ResolveConsoleBuffer(device, scList, g.transform3x4, matrix.size(),
                            transform, /*forWrite=*/false, matrix) ||
                        (transform.resource && (transform.gpuVa & 15ull) != 0ull &&
                         !copyAlignedBuffer(transform, matrix.size(), matrix.size()))) {
                        skipGeometry();
                        continue;
                    }
                    if (transform.resource) {
                        d.Triangles.Transform3x4 = transform.gpuVa;
                    } else {
                        uint64_t stageOff = 0ull;
                        AppendAligned16(cpuStage, stageOff);
                        cpuStage.insert(cpuStage.end(), matrix.begin(), matrix.end());
                        fixups.push_back(StageFixup{geomIdx, StageFixup::Field::Transform, stageOff});
                    }
                }
                hasGpuCookedIndices |= d.Triangles.IndexBuffer != 0ull;
                ++validGeomsHere;
                hostGeoms.push_back(d);
            } else {
                if (g.aabbBytes == 0ull || g.aabbStart < 0x10000ull) {
                    skipGeometry();
                    continue;
                }
                const uint64_t aabbBytes = g.aabbBytes;
                D3D12_RAYTRACING_GEOMETRY_DESC d{};
                d.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
                d.Flags = static_cast<D3D12_RAYTRACING_GEOMETRY_FLAGS>(g.flags & 0x3u);
                d.AABBs.AABBCount = g.aabbCount;
                d.AABBs.AABBs.StrideInBytes = g.aabbStride;
                bool aabbResolved = false;
                ResolvedHostBuffer hostAabb{};
                if (ResolveConsoleBuffer(device, scList, g.aabbStart, aabbBytes, hostAabb)) {
                    if ((hostAabb.gpuVa & 7ull) == 0ull) {
                        d.AABBs.AABBs.StartAddress = hostAabb.gpuVa;
                        aabbResolved = true;
                    } else if ((hostAabb.gpuVa & 3ull) == 0ull &&
                               (aabbBytes & 3ull) == 0ull &&
                               aabbBytes / 4ull <= UINT32_MAX) {
                        D3D12_GPU_VIRTUAL_ADDRESS alignedAabbVa = 0ull;
                        if (dispatchSanitize(
                                sanitizeVbPso_.Get(), hostAabb.gpuVa, aabbBytes,
                                static_cast<uint32_t>(aabbBytes / 4ull), 4u, 0u,
                                aabbBytes, alignedAabbVa)) {
                            d.AABBs.AABBs.StartAddress = alignedAabbVa;
                            aabbResolved = true;
                        }
                    }
                }
                if (!aabbResolved) {
                    std::vector<uint8_t> tmp(static_cast<size_t>(aabbBytes));
                    if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(g.aabbStart, tmp.data(), tmp.size())) {
                        skipGeometry();
                        continue;
                    }
                    uint64_t stageOff = 0ull;
                    AppendAligned16(cpuStage, stageOff);
                    cpuStage.insert(cpuStage.end(), tmp.begin(), tmp.end());
                    fixups.push_back(StageFixup{hostGeoms.size(), StageFixup::Field::Aabb, stageOff});
                }
                ++validGeomsHere;
                hostGeoms.push_back(d);
            }
        }

        if (geomsSkippedHere != 0ull) {
            blasGeomsSkippedCount_.fetch_add(geomsSkippedHere, std::memory_order_relaxed);
        }

        if (geomsSkippedHere || validGeomsHere == 0ull) {
            if (!validGeomsHere) blasEmptySkipCount_.fetch_add(1ull, std::memory_order_relaxed);
            // Do not publish a partial BLAS or renumber subsequent slots.
            // Transition any sanitized buffers back to COMMON before returning.
            for (ID3D12Resource* res : sanitizedUavToRead) {
                const D3D12_RESOURCE_BARRIER b = translated_detail::MakeTransitionBarrier(
                    res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                list4->ResourceBarrier(1u, &b);
            }
            return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
        }

        if (!cpuStage.empty()) {
            const auto stageBase = UploadBlasStage(device, scList, uploadPage, cpuStage).gpuVa;
            if (stageBase == 0ull) {
                for (ID3D12Resource* res : sanitizedUavToRead) {
                    const D3D12_RESOURCE_BARRIER b = translated_detail::MakeTransitionBarrier(
                        res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                    list4->ResourceBarrier(1u, &b);
                }
                return E_OUTOFMEMORY;
            }
            for (const auto& f : fixups) {
                if (stageIndexProof && f.field == StageFixup::Field::Index) continue;
                auto& g = hostGeoms[f.geomIndex];
                const D3D12_GPU_VIRTUAL_ADDRESS va = stageBase + f.stageOffset;
                switch (f.field) {
                case StageFixup::Field::Index:     g.Triangles.IndexBuffer = va; break;
                case StageFixup::Field::Vertex:    g.Triangles.VertexBuffer.StartAddress = va; break;
                case StageFixup::Field::Transform: g.Triangles.Transform3x4 = va; break;
                case StageFixup::Field::Aabb:      g.AABBs.AABBs.StartAddress = va; break;
                }
            }
        }

        // Transition sanitized UAV buffers -> NON_PIXEL_SHADER_RESOURCE before AS build.
        if (!sanitizedUavToRead.empty()) {
            std::vector<D3D12_RESOURCE_BARRIER> bars;
            bars.reserve(sanitizedUavToRead.size());
            for (ID3D12Resource* res : sanitizedUavToRead) {
                bars.push_back(translated_detail::MakeTransitionBarrier(
                    res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
            }
            list4->ResourceBarrier(static_cast<UINT>(bars.size()), bars.data());
        }

        // Determine whether this is a valid BLAS refit (PERFORM_UPDATE) or a full build.
        const bool wantUpdate =
            !req.isRehydrate &&
            IsHwRtRefitEnabledByEnv() &&
            (req.flags & static_cast<uint32_t>(
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)) != 0u;
        ComPtr<HostAsEntry> srcEntry;
        if (wantUpdate && req.sourceVa != 0ull) {
            std::shared_lock<std::shared_mutex> lock(asMutex_);
            const auto* binding = FindAsBinding(device, req.sourceVa, lock);
            if (binding) {
                const auto& version = binding->version;
                if (version && !version->isTlas && version->allowUpdate && version->resource &&
                    version->geomCount == static_cast<uint32_t>(hostGeoms.size())) {
                    srcEntry = version;
                }
            }
        }
        const bool wantCompaction =
            (req.flags & static_cast<uint32_t>(
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION)) != 0u;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.Flags = MaskPcBuildFlags(req.flags, wantCompaction);
        inputs.NumDescs = static_cast<UINT>(hostGeoms.size());
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = hostGeoms.data();

        const auto restoreSanitized = [&]() noexcept {
            for (ID3D12Resource* res : sanitizedUavToRead) {
                const auto b = translated_detail::MakeTransitionBarrier(
                    res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                list4->ResourceBarrier(1u, &b);
            }
        };
        // DXR permits vertex and transform changes, but an update must keep
        // the original index topology. A clamped GPU stream has no CPU-side
        // byte proof, even when its source VA and native shape match.
        const bool doRefit = srcEntry && srcEntry->blasPrebuild && !hasGpuCookedIndices &&
            srcEntry->blasPrebuild->MatchesUpdate(inputs) &&
            (cookedIndices.empty() || std::all_of(fixups.begin(), fixups.end(), [&](const StageFixup& f) {
                return f.field != StageFixup::Field::Index || srcEntry->blasPrebuild->MatchesIndices(
                    srcEntry->blasPrebuild->geometries[f.geomIndex].Triangles, f.stageOffset, cookedIndices);
            }));

        BlasUploadView indexStage;
        if (!cookedIndices.empty()) {
            if (!doRefit) {
                indexStage = UploadBlasStage(device, scList, indexUploadPage, cookedIndices, /*exactBucket=*/true);
                if (!indexStage.gpuVa) {
                    restoreSanitized();
                    return E_OUTOFMEMORY;
                }
            }
            for (const auto& f : fixups) {
                if (f.field == StageFixup::Field::Index) {
                    hostGeoms[f.geomIndex].Triangles.IndexBuffer = doRefit
                        ? srcEntry->blasPrebuild->geometries[f.geomIndex].Triangles.IndexBuffer
                        : indexStage.gpuVa + f.stageOffset;
                }
            }
        }

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
        if (doRefit) {
            prebuild = srcEntry->blasPrebuild->sizes;
        } else {
            srcEntry.Reset();
            inputs.Flags = static_cast<D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS>(
                inputs.Flags & ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE);
            dev5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
        }
        if (prebuild.ResultDataMaxSizeInBytes == 0ull) {
            restoreSanitized();
            return E_INVALIDARG;
        }
        const uint64_t scratchReq = doRefit
            ? (std::max)(prebuild.UpdateScratchDataSizeInBytes, 256ull)
            : (std::max)(prebuild.ScratchDataSizeInBytes, 256ull);
        const auto scratchVa = scratchPage.Allocate(scratchReq, [&](uint64_t bytes, uint64_t& capacity) noexcept {
            return LeaseUavBuffer(device, scList, bytes, leasedUavBuffers, &capacity);
        });
        if (!scratchVa) {
            restoreSanitized();
            return E_OUTOFMEMORY;
        }

        // Reuse existing AS buffer on in-place refit when large enough, otherwise allocate fresh.
        ComPtr<HostAsEntry> destEntry;
        if (doRefit && req.destVa == req.sourceVa &&
            srcEntry->sizeBytes >= AlignUp256(prebuild.ResultDataMaxSizeInBytes)) {
            destEntry = srcEntry;
        } else {
            std::shared_ptr<pc_compat::memory::AsSlabPool::Lease> destLease;
            if (!AllocateBlasLease(device, prebuild.ResultDataMaxSizeInBytes, destLease) ||
                !destLease || !destLease->Resource()) {
                restoreSanitized();
                return E_OUTOFMEMORY;
            }
            destEntry = Microsoft::WRL::Make<HostAsEntry>();
            if (!destEntry) {
                restoreSanitized();
                return E_OUTOFMEMORY;
            }
            destEntry->aliasConsoleVa = TryAliasConsoleVa(req.destVa);
            destEntry->sizeBytes = destLease->SizeBytes();
            destEntry->gpuVa = destLease->GpuVa();
            destEntry->resource = destLease->ResourceComPtr();
            destEntry->asLease = std::move(destLease);
            destEntry->isTlas = false;
            destEntry->allowUpdate = doRefit ||
                (inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) != 0;
            destEntry->allowCompaction = wantCompaction;
            destEntry->geomCount = static_cast<uint32_t>(hostGeoms.size());
            if (doRefit) {
                destEntry->blasPrebuild = srcEntry->blasPrebuild;
            } else if (destEntry->allowUpdate && !hasGpuCookedIndices && stageIndexProof &&
                       prebuild.UpdateScratchDataSizeInBytes != 0ull) {
                try {
                    auto proof = std::make_shared<BlasPrebuild>();
                    proof->sizes = prebuild;
                    proof->flags = inputs.Flags;
                    proof->geometries = hostGeoms;
                    proof->indexBacking = indexStage.resource;
                    proof->indexStageVa = indexStage.gpuVa;
                    proof->indexStageBytes = indexStage.bytes;
                    destEntry->blasPrebuild = std::move(proof);
                } catch (const std::bad_alloc&) {
                    // The native query remains available if the shape could not be retained.
                }
            }
        }

        if ((srcEntry && srcEntry.Get() != destEntry.Get() && !RetainOnCmdList(scList, srcEntry.Get())) ||
            !RetainOnCmdList(scList, destEntry.Get())) {
            restoreSanitized();
            return E_OUTOFMEMORY;
        }

        const HRESULT triangleHr = RecordBlasTriangles(device, scList, list4, hostGeoms, *destEntry.Get());
        if (FAILED(triangleHr)) {
            restoreSanitized();
            return triangleHr;
        }

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
        buildDesc.DestAccelerationStructureData = destEntry->gpuVa;
        buildDesc.Inputs = inputs;
        buildDesc.SourceAccelerationStructureData = doRefit ? srcEntry->gpuVa : 0ull;
        buildDesc.ScratchAccelerationStructureData = scratchVa;
        buildBarriers.Prepare(buildDesc.DestAccelerationStructureData, buildDesc.SourceAccelerationStructureData);
        if (compaction && compaction->batch) {
            // An updatable BLAS can receive in-place refits from other recordings.
            // Its full source capacity remains the only safe copy bound here.
            const auto postbuild = CaptureCompactedSize(*compaction, *destEntry.Get());
            list4->BuildRaytracingAccelerationStructure(&buildDesc, 1u, &postbuild);
        } else {
            list4->BuildRaytracingAccelerationStructure(&buildDesc, 0u, nullptr);
        }
        buildBarriers.Record(destEntry->resource.Get(),
            srcEntry.Get() != destEntry.Get() && srcEntry ? srcEntry->resource.Get() : nullptr,
            buildDesc.DestAccelerationStructureData, buildDesc.SourceAccelerationStructureData);

        // Restore geometry buffers after each use. The disjoint scratch page
        // and AS slices have their own independent barrier boundaries.
        if (!sanitizedUavToRead.empty()) {
            std::vector<D3D12_RESOURCE_BARRIER> postBars;
            postBars.reserve(sanitizedUavToRead.size());
            for (ID3D12Resource* res : sanitizedUavToRead) {
                postBars.push_back(translated_detail::MakeTransitionBarrier(
                    res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON));
            }
            list4->ResourceBarrier(static_cast<UINT>(postBars.size()), postBars.data());
        }

        if (!req.postbuild.empty()) {
            buildBarriers.Flush();
            EmitPostbuildInfos(device, scList, list4, destEntry->gpuVa, prebuild.ResultDataMaxSizeInBytes, req.postbuild);
        }

        bool needsPublish = true;
        if (destEntry.Get() == srcEntry.Get()) {
            // Content changed in place. A reader that still owns this binding
            // already sees the same host address and no map generation changed.
            std::shared_lock<std::shared_mutex> lock(asMutex_);
            const auto it = asMap_.find(req.destVa);
            needsPublish = it == asMap_.end() || it->second.version.Get() != destEntry.Get();
        }
        if (needsPublish) {
            std::unique_lock<std::shared_mutex> lock(asMutex_);
            StoreAsLocked(device, req.destVa, std::move(destEntry));
        }
        blasGeomsBuiltCount_.fetch_add(validGeomsHere, std::memory_order_relaxed);
        if (doRefit) {
            blasRefitCount_.fetch_add(1ull, std::memory_order_relaxed);
        } else if (req.isRehydrate) {
            rehydrateCount_.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            blasBuildCount_.fetch_add(1ull, std::memory_order_relaxed);
        }
        return S_OK;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }

    void ExecuteTlasBuild(
        ID3D12Device* device,
        ID3D12Device5* dev5,
        ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4,
        const OwnedBuildRequest& req) noexcept
    try
    {
        if (req.destVa == 0ull) return;
        const auto tlasTitle = TlasTitleBinding::Capture(scList->resourceRegistry, req.destVa);
        const bool writeTriangleInstances = CaptureTriangleSnapshots();

        // P08: Reuse the compiled GPU remap hash table & pinned BLAS lease snapshot across
        // TLAS builds whenever no BLAS was added/replaced/evicted (avoids per-TLAS XMem alias
        // queries, hash rebuild, and upload staging while preserving full BLAS lease pinning).
        std::shared_ptr<const BlasDependencies> dependencies;
        ComPtr<ID3D12Resource> tableBuf;
        uint32_t tableMask = 0u;
        const uint64_t blasVer = blasMapVersion_.load(std::memory_order_acquire);
        bool remapCacheHit = false;
        {
            std::lock_guard<std::mutex> cacheLock(remapCacheMutex_);
            if (cachedRemapBlasVersion_.load(std::memory_order_acquire) == blasVer && cachedRemapTableBuf_) {
                tableBuf = cachedRemapTableBuf_;
                tableMask = cachedRemapTableMask_;
                dependencies = cachedRemapDependencies_;
                remapCacheHit = true;
            }
        }

        if (!remapCacheHit) {
            struct RemapKey {
                uint64_t guestVa;
                D3D12_GPU_VIRTUAL_ADDRESS nativeVa;
                uint32_t blasIndex;
            };
            std::vector<BlasLease> pins;
            std::vector<ComPtr<ID3D12Resource>> triangleOwners;
            std::vector<NativeBlasGeometryView> triangleViews;
            std::vector<RemapKey> liveBlases;
            std::vector<RemapKey> aliasBlases;
            {
                std::shared_lock<std::shared_mutex> lock(asMutex_);
                liveBlases.reserve(asMap_.size());
                aliasBlases.reserve(asMap_.size());
                pins.reserve(asMap_.size());
                for (const auto& [va, binding] : asMap_) {
                    const auto& entry = binding.version;
                    if (entry && !entry->isTlas && entry->asLease && entry->gpuVa != 0ull) {
                        const auto blasIndex = static_cast<uint32_t>(pins.size());
                        liveBlases.push_back({va, entry->gpuVa, blasIndex});
                        if (entry->aliasConsoleVa != 0ull) {
                            aliasBlases.push_back({entry->aliasConsoleVa, entry->gpuVa, blasIndex});
                        }
                        if (writeTriangleInstances) {
                            triangleOwners.push_back(entry->triangleData);
                            triangleViews.push_back({entry->triangleData.Get(), 0ull, entry->triangleDataBytes});
                        }
                        pins.push_back(entry->asLease);
                    }
                }
            }

            if (!pins.empty()) dependencies = std::make_shared<BlasDependencies>(
                std::move(pins), std::move(triangleOwners), std::move(triangleViews));

            const size_t totalKeys = liveBlases.size() + aliasBlases.size();
            const size_t wordsPerEntry = writeTriangleInstances ? 4u : 2u;
            // Raw Load offsets are uint32. Keep an empty slot at any legal
            // load factor, and do not drop valid keys based on probe count.
            const size_t maxSlots = (uint64_t{UINT32_MAX} + 1ull) / (wordsPerEntry * sizeof(uint64_t));
            if (totalKeys >= maxSlots) return;
            const size_t desiredSlots = (std::max)(size_t{64u}, totalKeys * 4u + 32u);
            const auto tableCap = static_cast<uint32_t>(std::bit_ceil((std::min)(maxSlots, desiredSlots)));
            tableMask = tableCap - 1u;
            std::vector<uint64_t> tableData(static_cast<size_t>(tableCap) * wordsPerEntry, 0ull);
            uint64_t tableDrops = 0ull;
            auto insertKey = [&](const RemapKey& key, bool allowOverwrite) noexcept {
                const uint32_t slot = HashConsoleVaCpu(key.guestVa) & tableMask;
                for (uint32_t step = 0u; step < tableCap; ++step) {
                    const uint32_t at = (slot + step) & tableMask;
                    auto* const record = tableData.data() + static_cast<size_t>(at) * wordsPerEntry;
                    const uint64_t existingKey = record[0];
                    if (existingKey == 0ull || (allowOverwrite && existingKey == key.guestVa)) {
                        record[0] = key.guestVa;
                        record[1] = key.nativeVa;
                        if (writeTriangleInstances) record[2] = key.blasIndex;
                        return true;
                    }
                    if (existingKey == key.guestVa) {
                        return true;
                    }
                }
                return false;
            };
            for (const auto& key : liveBlases) {
                if (!insertKey(key, /*allowOverwrite=*/true)) {
                    ++tableDrops;
                }
            }
            for (const auto& key : aliasBlases) {
                if (!insertKey(key, /*allowOverwrite=*/false)) {
                    ++tableDrops;
                }
            }
            if (tableDrops != 0ull) {
                tlasRemapTableDropCount_.fetch_add(tableDrops, std::memory_order_relaxed);
            }

            const size_t tableBytes = tableData.size() * sizeof(uint64_t);
            auto upload = AcquireUpload(device, tableBytes);
            if (upload.resource) {
                std::memcpy(upload.mapped, tableData.data(), tableBytes);
                tableBuf = std::move(upload.resource);
                ComPtr<ID3D12Resource> oldCachedBuf;
                std::lock_guard<std::mutex> cacheLock(remapCacheMutex_);
                // A changed BLAS map disqualifies this table for later recordings.
                if (blasMapVersion_.load(std::memory_order_acquire) == blasVer) {
                    oldCachedBuf = std::move(cachedRemapTableBuf_);
                    cachedRemapTableBuf_ = tableBuf;
                    cachedRemapTableMask_ = tableMask;
                    cachedRemapBlasVersion_.store(blasVer, std::memory_order_release);
                    cachedRemapDependencies_ = dependencies;
                }
            }
        } else {
            tlasRemapCacheHitCount_.fetch_add(1ull, std::memory_order_relaxed);
        }

        if (tableBuf && !RetainOnCmdList(scList, tableBuf.Get())) return;

        const uint32_t numInstances = req.numDescs;
        std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>> leasedUavBuffers;
        D3D12_GPU_VIRTUAL_ADDRESS remappedInstGpuVa = 0ull;
        ComPtr<ID3D12Resource> remappedInstBuf;

        if (numInstances > 0u && req.instanceDescsVa >= 0x10000ull && remapPso_ && remapRoot_ && tableBuf) {
            const uint64_t instBytes = uint64_t{numInstances} * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
            const uint64_t auxBytes = writeTriangleInstances ? uint64_t{numInstances} * sizeof(uint32_t) : 0ull;
            if (numInstances > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE) return;
            D3D12_GPU_VIRTUAL_ADDRESS srcInstVa = 0ull;
            ResolvedHostBuffer resolvedInst{};
            if (ResolveConsoleBuffer(device, scList, req.instanceDescsVa, instBytes, resolvedInst)) {
                srcInstVa = resolvedInst.gpuVa;
            } else {
                std::vector<uint8_t> tmp(static_cast<size_t>(instBytes));
                if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                        req.instanceDescsVa, tmp.data(), tmp.size())) {
                    ComPtr<ID3D12Resource> stageBuf = UploadCpuStage(device, scList, tmp.data(), tmp.size());
                    if (stageBuf) srcInstVa = stageBuf->GetGPUVirtualAddress();
                }
            }

            if (srcInstVa != 0ull) {
                remappedInstBuf = LeaseUavBuffer(device, scList, instBytes + auxBytes, leasedUavBuffers);
                if (remappedInstBuf) {
                    const D3D12_RESOURCE_BARRIER preBars[2]{
                        translated_detail::MakeUavBarrier(nullptr),
                        translated_detail::MakeTransitionBarrier(
                            remappedInstBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    };
                    list4->ResourceBarrier(2u, preBars);

                    const D3D12_GPU_VIRTUAL_ADDRESS alignedSrc = srcInstVa & ~15ull;
                    const uint32_t srcBias = static_cast<uint32_t>(srcInstVa - alignedSrc);
                    const uint32_t params[4]{numInstances, tableMask, srcBias, writeTriangleInstances ? 1u : 0u};
                    list4->SetPipelineState(remapPso_.Get());
                    list4->SetComputeRootSignature(remapRoot_.Get());
                    list4->SetComputeRoot32BitConstants(0u, 4u, params, 0u);
                    list4->SetComputeRootShaderResourceView(1u, alignedSrc);
                    list4->SetComputeRootShaderResourceView(2u, tableBuf->GetGPUVirtualAddress());
                    list4->SetComputeRootUnorderedAccessView(3u, remappedInstBuf->GetGPUVirtualAddress());
                    DispatchHwrtElements(list4, numInstances);

                    const D3D12_RESOURCE_BARRIER toRead = translated_detail::MakeTransitionBarrier(
                        remappedInstBuf.Get(),
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    list4->ResourceBarrier(1u, &toRead);
                    remappedInstGpuVa = remappedInstBuf->GetGPUVirtualAddress();
                }
            }
        }

        // Always do a fresh TLAS build (TLAS builds are tiny and avoid stale-instance refit issues).
        const uint32_t tlasFlags = req.flags & ~static_cast<uint32_t>(
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE);
        const bool allowCompaction = (tlasFlags &
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION) != 0u;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        inputs.Flags = MaskPcBuildFlags(tlasFlags, allowCompaction);
        inputs.NumDescs = (remappedInstGpuVa != 0ull) ? numInstances : 0u;
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.InstanceDescs = remappedInstGpuVa;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
        dev5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);

        ComPtr<ID3D12Resource> scratchBuf = LeaseUavBuffer(
            device, scList, (std::max)(prebuild.ScratchDataSizeInBytes, 256ull), leasedUavBuffers);
        uint64_t tlasBucketBytes = AlignUp256(prebuild.ResultDataMaxSizeInBytes);
        ComPtr<ID3D12Resource> tlasRes = tlasLeasePool_.AcquireWithBudget(
            device, (std::max)(prebuild.ResultDataMaxSizeInBytes, 256ull), tlasBucketBytes,
            [this](uint64_t needed) noexcept { TrimIdleBackingOnOom(needed); });
        auto entry = Microsoft::WRL::Make<HostAsEntry>();
        if (entry && tlasRes) {
            entry->aliasConsoleVa = TryAliasConsoleVa(req.destVa);
            entry->sizeBytes = tlasBucketBytes;
            entry->gpuVa = tlasRes->GetGPUVirtualAddress();
            entry->resource = tlasRes;
            entry->isTlas = true;
            entry->allowUpdate = (inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) != 0;
            entry->allowCompaction = allowCompaction;
            entry->instanceCount = inputs.NumDescs;
            if (inputs.NumDescs != 0u) entry->blasDependencies = std::move(dependencies);
            if (inputs.NumDescs != 0u && writeTriangleInstances) {
                entry->triangleData = remappedInstBuf;
                entry->triangleInstancesGpuVa = remappedInstGpuVa +
                    uint64_t{inputs.NumDescs} * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
            }
        }
        if (!scratchBuf || !tlasRes || !RetainOnCmdList(scList, entry.Get())) {
            if (remappedInstBuf && remappedInstGpuVa != 0ull) {
                const D3D12_RESOURCE_BARRIER restore = translated_detail::MakeTransitionBarrier(
                    remappedInstBuf.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                list4->ResourceBarrier(1u, &restore);
            }
            for (auto& [buf, bucket] : leasedUavBuffers) uavLeasePool_.TrackInFlight(std::move(buf), bucket);
            return;
        }

        const D3D12_RESOURCE_BARRIER scratchToUav = translated_detail::MakeTransitionBarrier(
            scratchBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list4->ResourceBarrier(1u, &scratchToUav);

        const D3D12_GPU_VIRTUAL_ADDRESS tlasGpuVa = tlasRes->GetGPUVirtualAddress();
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
        buildDesc.DestAccelerationStructureData = tlasGpuVa;
        buildDesc.Inputs = inputs;
        buildDesc.ScratchAccelerationStructureData = scratchBuf->GetGPUVirtualAddress();
        // TLAS builds always create a fresh version, even when the title asks
        // for an update. The same retirement gate applies to GPU-remapped inputs.
        const auto compaction = allowCompaction
            ? BeginCompactionCapture(device, scList, list4, 1u, leasedUavBuffers) : CompactionCapture{};
        if (compaction.batch) {
            const auto postbuild = CaptureCompactedSize(compaction, *entry.Get());
            list4->BuildRaytracingAccelerationStructure(&buildDesc, 1u, &postbuild);
        } else {
            list4->BuildRaytracingAccelerationStructure(&buildDesc, 0u, nullptr);
        }
        FinishCompactionCapture(list4, compaction);

        D3D12_RESOURCE_BARRIER postBars[3]{};
        UINT postCount = 0u;
        postBars[postCount++] = translated_detail::MakeUavBarrier(tlasRes.Get());
        postBars[postCount++] = translated_detail::MakeTransitionBarrier(
            scratchBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        if (remappedInstBuf && remappedInstGpuVa != 0ull) {
            postBars[postCount++] = translated_detail::MakeTransitionBarrier(
                remappedInstBuf.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        list4->ResourceBarrier(postCount, postBars);

        EmitPostbuildInfos(device, scList, list4, tlasGpuVa, prebuild.ResultDataMaxSizeInBytes, req.postbuild);

        {
            std::unique_lock<std::shared_mutex> lock(asMutex_);
            StoreAsLocked(device, req.destVa, std::move(entry), tlasTitle);
        }

        for (auto& [buf, bucket] : leasedUavBuffers) {
            uavLeasePool_.TrackInFlight(std::move(buf), bucket);
        }
        const uint64_t tlasN = tlasBuildCount_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if ((tlasN <= 4ull || (tlasN % 300ull) == 0ull) && pc_compat::TraceEnabled()) {
            pc_compat::Trace(
                "[pc_compat][hwrt] TLAS #%llu dest=0x%llX inst=%u blas=%llu refit=%llu rehyd=%llu copy=%llu hits=%llu miss=%llu slab=%llu",
                static_cast<unsigned long long>(tlasN),
                static_cast<unsigned long long>(req.destVa),
                inputs.NumDescs,
                static_cast<unsigned long long>(blasBuildCount_.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(blasRefitCount_.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(rehydrateCount_.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(copyCount_.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(tlasResolveHits_.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(tlasResolveMisses_.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(slabResolvedCount_.load(std::memory_order_relaxed)));
        }
    }
    catch (...) {
    }

    std::shared_mutex capMutex_;
    ID3D12Device* capDevice_ = nullptr;
    LUID capLuid_{};
    bool capTier11_ = false;

    std::mutex initMutex_;
    std::atomic<ID3D12Device*> readyDevice_{nullptr};
    ID3D12Device* initFailedDevice_ = nullptr;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12Device5> device5_;
    ComPtr<ID3D12RootSignature> sanitizeRoot_;
    ComPtr<ID3D12PipelineState> clampIbPso_;
    ComPtr<ID3D12PipelineState> sanitizeVbPso_;
    ComPtr<ID3D12RootSignature> remapRoot_;
    ComPtr<ID3D12PipelineState> remapPso_;
    ComPtr<ID3D12RootSignature> triangleRoot_;
    ComPtr<ID3D12PipelineState> trianglePso_;
    D3D12_RESOURCE_FLAGS triangleBufferFlags_ = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> dummyTriangleInstances_;
    ComPtr<ID3D12Resource> dummyTlas_;
    D3D12_GPU_VIRTUAL_ADDRESS dummyTlasGpuVa_ = 0ull;

    BufferLeasePool uavLeasePool_;
    pool_core::PooledBufferRecycler uploadLeasePool_;
    BufferLeasePool tlasLeasePool_;
    pc_compat::memory::AsSlabPool asSlabPool_;

    mutable std::shared_mutex asMutex_;
    std::unordered_map<uint64_t, AsMapBinding> asMap_;
    std::unordered_set<uint64_t> liveTlasKeys_;
    std::atomic<uint64_t> tlasMapVersion_{1ull};
    std::vector<ComPtr<HostAsEntry>> retiredAs_; // TLAS backings awaiting a recycle pass.
    std::atomic<uint64_t> blasMapVersion_{1ull};

    std::mutex remapCacheMutex_;
    ComPtr<ID3D12Resource> cachedRemapTableBuf_;
    uint32_t cachedRemapTableMask_ = 0u;
    std::atomic<uint64_t> cachedRemapBlasVersion_{0ull};
    std::shared_ptr<const BlasDependencies> cachedRemapDependencies_;

    std::atomic<bool> tier11Supported_{false};
    std::atomic<uint64_t> initFailCount_{0ull};
    std::atomic<uint64_t> currentFrame_{1ull};
    std::atomic<uint64_t> blasBuildCount_{0ull};
    std::atomic<uint64_t> blasRefitCount_{0ull};
    std::atomic<uint64_t> tlasBuildCount_{0ull};
    std::atomic<uint64_t> rehydrateCount_{0ull};
    std::atomic<uint64_t> copyCount_{0ull};
    std::atomic<uint64_t> tlasResolveHits_{0ull};
    std::atomic<uint64_t> tlasResolveMisses_{0ull};
    std::atomic<uint64_t> tlasResolveFails_{0ull};
    std::atomic<uint64_t> blasGeomsBuiltCount_{0ull};
    std::atomic<uint64_t> blasGeomsSkippedCount_{0ull};
    std::atomic<uint64_t> blasEmptySkipCount_{0ull};
    std::atomic<uint64_t> blasFixupRollbackCount_{0ull};
    std::atomic<uint64_t> tlasRemapTableDropCount_{0ull};
    std::atomic<uint64_t> slabResolvedCount_{0ull};
    std::atomic<uint64_t> unmapAliasEvictCount_{0ull};
    std::atomic<uint64_t> tlasRemapCacheHitCount_{0ull};
};

// ---------------------------------------------------------------------------
// Narrow C ABI Callbacks
// ---------------------------------------------------------------------------

void __stdcall ApiOnBuilderCreated(void* xboxDevice, bool /*rehydrateOnly*/) noexcept
{
    ComPtr<ID3D12Device> dev = UnwrapXboxDeviceSeh(xboxDevice);
    if (dev) {
        ScarlettHwRtManager::Instance().EnsureReady(dev.Get());
    }
}

void __stdcall ApiOnBuilderDestroyed() noexcept
{
}

void __stdcall ApiGetPrebuildInfo(
    const XboxBuildInputs* inputs,
    const void* /*streamDesc*/,
    XboxPrebuildInfo* outInfo) noexcept
{
    ScarlettHwRtManager::Instance().GetPrebuildInfo(inputs, outInfo);
}

void __stdcall ApiBuildSingle(
    void* xboxCmdList,
    const XboxBuildDesc* desc,
    uint32_t numPostbuild,
    const XboxPostbuildDesc* postbuild) noexcept
{
    if (!xboxCmdList || !desc) return;
    XboxBatchedBuildDesc2 batched{};
    if (!FastSehCopyCurrentProcessMemory(&batched.desc, desc, sizeof(batched.desc))) {
        if (auto* const scList = FindScarlettCommandListSeh(xboxCmdList)) {
            scList->RecordFailure("XboxBvhBuilder::BuildSingle", 0u, _ReturnAddress(),
                HRESULT_FROM_WIN32(ERROR_NOACCESS));
        }
        return;
    }
    batched.numPostbuildInfoDescs = numPostbuild;
    batched.postbuildInfoDescs = postbuild;
    ScarlettHwRtManager::Instance().ExecuteBatchedBuilds(xboxCmdList, 1u, &batched);
}

void __stdcall ApiBuildBatched2(
    void* xboxCmdList,
    uint32_t numDescs,
    const XboxBatchedBuildDesc2* descs) noexcept
{
    ScarlettHwRtManager::Instance().ExecuteBatchedBuilds(xboxCmdList, numDescs, descs);
}

void __stdcall ApiCopyAs(
    void* xboxCmdList,
    uint64_t destVa,
    uint64_t srcVa,
    uint32_t mode) noexcept
{
    ScarlettHwRtManager::Instance().ExecuteCopy(xboxCmdList, destVa, srcVa, mode);
}

HRESULT __stdcall ApiRehydrateBatched2(
    void* xboxCmdList,
    uint32_t numDescs,
    const XboxBuildDesc* descs,
    const uint64_t* /*srcVas*/) noexcept
{
    return ScarlettHwRtManager::Instance().ExecuteRehydrateBatched(xboxCmdList, numDescs, descs);
}

bool __stdcall ApiQueryReady(void* xboxDevice, uint64_t* outDummyTlasGpuVa) noexcept
{
    ComPtr<ID3D12Device> dev = UnwrapXboxDeviceSeh(xboxDevice);
    return dev && ScarlettHwRtManager::Instance().QueryReady(dev.Get(), outDummyTlasGpuVa);
}

void __stdcall ApiReleaseDevice(void* xboxDevice) noexcept
{
    ComPtr<ID3D12Device> dev = UnwrapXboxDeviceSeh(xboxDevice);
    if (dev) {
        ScarlettHwRtManager::Instance().ReleaseDevice(dev.Get());
    }
}

const BoxPcXsHwRtApiV1 kHwRtApiV1{
    static_cast<uint32_t>(sizeof(BoxPcXsHwRtApiV1)),
    kBoxPcXsHwRtApiVersion,
    &ApiOnBuilderCreated,
    &ApiOnBuilderDestroyed,
    &ApiGetPrebuildInfo,
    &ApiBuildSingle,
    &ApiBuildBatched2,
    &ApiCopyAs,
    &ApiRehydrateBatched2,
    &ApiQueryReady,
    &ApiReleaseDevice
};

} // namespace

bool IsHwRtRefitEnabledByEnv() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        wchar_t val[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_HW_RT_REFIT", val, static_cast<DWORD>(std::size(val)));
        return !(len == 1u && val[0] == L'0');
    }();
    return s_enabled;
}

bool DeviceSupportsHwRtTier11(ID3D12Device* device) noexcept
{
    return ScarlettHwRtManager::Instance().CheckDeviceTier11(device);
}

bool IsHwRtActiveForDevice(ID3D12Device* device) noexcept
{
    return DeviceSupportsHwRtTier11(device);
}

HwRtTelemetrySnapshot SnapshotHwRtTelemetry() noexcept
{
    return ScarlettHwRtManager::Instance().SnapshotTelemetry();
}

bool ResolveTlasForShaderBind(
    ID3D12Device* device,
    uint64_t consoleTlasVa,
    scarlett_compute::ComputeCommandRecording& recording,
    D3D12_GPU_VIRTUAL_ADDRESS& outGpuVa) noexcept
{
    NativeTlasBinding binding{};
    const bool resolved = ResolveTlasForShaderBind(device, consoleTlasVa, recording, binding);
    outGpuVa = binding.gpuVa;
    return resolved;
}

bool ResolveTlasForShaderBind(
    ID3D12Device* device,
    uint64_t consoleTlasVa,
    scarlett_compute::ComputeCommandRecording& recording,
    NativeTlasBinding& out) noexcept
{
    return ScarlettHwRtManager::Instance().ResolveTlas(device, consoleTlasVa, recording, out);
}

bool ResolveTlasForTriangleBind(
    ID3D12Device* device, uint64_t consoleTlasVa,
    const ScarlettDescriptorBridge& descriptors, ID3D12DescriptorHeap* visibleHeap,
    scarlett_compute::ComputeCommandRecording& recording, NativeTlasBinding& out) noexcept
{
    return ScarlettHwRtManager::Instance().ResolveTlas(
        device, consoleTlasVa, recording, out, &descriptors, visibleHeap);
}

uint64_t CurrentTlasMapGeneration() noexcept
{
    return ScarlettHwRtManager::Instance().TlasMapGeneration();
}

bool SnapshotDynamicTlasBindings(
    ID3D12Device* device, std::vector<DynamicTlasBinding>& bindings) noexcept
{
    return ScarlettHwRtManager::Instance().SnapshotDynamicTlasBindings(device, bindings);
}

void NotifyHwRtFramePresented(uint64_t frameIndex) noexcept
{
    ScarlettHwRtManager::Instance().OnFramePresented(frameIndex);
}

void NotifyHwRtRangeUnmapped(uint64_t consoleVa, uint64_t byteSize) noexcept
{
    ScarlettHwRtManager::Instance().OnRangeUnmapped(consoleVa, byteSize);
}

void ReleaseHwRtResourcesForDevice(ID3D12Device* device) noexcept
{
    ScarlettHwRtManager::Instance().ReleaseDevice(device);
}

bool DecodeMeshletIndexBuffer(
    uint64_t ibVa,
    uint32_t indexCount,
    uint32_t vertexCount,
    uint64_t rawVertexStride,
    uint16_t* outIndices,
    uint32_t maxIndices,
    uint32_t& outIndexCount) noexcept
{
    outIndexCount = 0u;
    if (!outIndices || maxIndices == 0u) return false;
    try {
        return DecodeMeshletIndexBufferCore(
            ibVa, indexCount, vertexCount, rawVertexStride,
            [&](uint32_t tris) -> uint16_t* {
                const uint32_t needed = tris * 3u;
                if (needed > maxIndices) return nullptr;
                std::memset(outIndices, 0, static_cast<size_t>(needed) * sizeof(uint16_t));
                return outIndices;
            },
            outIndexCount);
    } catch (...) {
        outIndexCount = 0u;
        return false;
    }
}

std::string_view RemapInstancesShaderHlsl() noexcept
{
    return std::string_view(kRemapInstancesHlsl, sizeof(kRemapInstancesHlsl) - 1u);
}

uint32_t HashConsoleAsVa(uint64_t consoleVa) noexcept
{
    return HashConsoleVaCpu(consoleVa);
}

bool ResolveConsoleBuffer(
    ID3D12Device* device,
    void* scarlettCmdList,
    uint64_t consoleVa,
    uint64_t requiredBytes,
    ResolvedHostBuffer& out) noexcept
{
    return ScarlettHwRtManager::Instance().ResolveConsoleBuffer(
        device, static_cast<ScarlettCommandList*>(scarlettCmdList),
        consoleVa, requiredBytes, out);
}

void EmitPostbuildInfos(
    ID3D12Device* device,
    void* scarlettCmdList,
    D3D12_GPU_VIRTUAL_ADDRESS asGpuVa,
    uint64_t resultMaxSize,
    const XboxPostbuildDesc* descs,
    uint32_t numDescs) noexcept
{
    if (!device || !descs || numDescs == 0u) return;
    try {
        auto* const list = static_cast<ScarlettCommandList*>(scarlettCmdList);
        HwRtRecording recording;
        if (FAILED(recording.Open(list))) return;
        std::vector<std::pair<uint64_t, uint32_t>> pairs;
        pairs.reserve(numDescs);
        for (uint32_t i = 0u; i < numDescs; ++i) {
            pairs.emplace_back(descs[i].destBuffer, descs[i].infoType);
        }
        ScopedExternalNativeComputePass pass(recording.notifier.Get());
        ScarlettHwRtManager::Instance().EmitPostbuildInfos(
            device, list, recording.native.Get(), asGpuVa, resultMaxSize, pairs);
    } catch (...) {
    }
}

} // namespace pc_compat::hwrt

extern "C" const pc_compat::hwrt::BoxPcXsHwRtApiV1* __stdcall BoxPcXsHwRtQueryApiV1() noexcept
{
    return &pc_compat::hwrt::kHwRtApiV1;
}
