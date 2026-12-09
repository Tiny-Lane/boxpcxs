#include "scarlett_hwrt.h"

#include "../core/binding/root_buffer_range.h"
#include "../core/cmdlist/cmdlist_core_internal.h"
#include "../core/d3d12_xs_internal.h"
#include "../core/uma/uma_buffer_refresh.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../memory/scarlett_sparse_buffer_pool.h"
#include "../memory/scarlett_writable_buffer_use.h"
#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_registry.h"
#include "../scarlett_vram_budget.h"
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
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <unordered_map>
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

// Console geometry compression formats used by XboxBvhBuilder inputs.
constexpr uint32_t kConsoleMeshletIndexFormat = 53u; // DXGI_FORMAT_R16_TYPELESS
constexpr uint32_t kConsoleQuant24VertexFormat = 16u; // DXGI_FORMAT_R32G32_FLOAT (24-24-16 quantized)

// Position magnitude cap matching 1e10f (0x501502F9) and quiet NaN sentinel (0x7FC00000).
// Any component above 1e10, Inf, or NaN is replaced with quiet NaN so DXR marks the
// triangle inactive rather than triggering a BVH builder TDR.
constexpr uint32_t kMaxFinitePosBits = 0x501502F9u;
constexpr uint32_t kQuietNanBits = 0x7FC00000u;

// Per-frame build pacing budgets to stay strictly below Windows 2s TDR on streaming bursts.
constexpr uint32_t kMaxBlasBuildsPerFrame = 256u;
constexpr uint64_t kMaxBlasInputBytesPerFrame = 64ull * 1024ull * 1024ull;
constexpr uint32_t kMaxBlasRefitsPerFrame = 2048u;
constexpr uint32_t kMaxSanitizeDispatchElements = 65535u * 64u;

// Bound the owned snapshot for each public build call before recording any work.
// 4096 is also the batch bound used by the LARP host path; the geometry limit
// keeps the existing 64K descriptor ceiling across the snapshot.
constexpr uint32_t kMaxBuildsPerCall = 4096u;
constexpr uint32_t kMaxGeometriesPerCall = 65536u;
constexpr uint32_t kMaxPostbuildInfoPerBuild = 16u;

// Lease pool parameters (fence-retired via IsComExclusivelyOwned).
constexpr uint64_t kMinLeaseBytes = 64ull * 1024ull;
constexpr uint64_t kMaxLeaseSpareBytes = 12ull * 1024ull * 1024ull;
constexpr uint64_t kMaxUploadLeaseSpareBytes = 4ull * 1024ull * 1024ull;
constexpr uint64_t kMaxTlasLeaseSpareBytes = 12ull * 1024ull * 1024ull;
constexpr uint64_t kIdleLeaseTrimFrames = 4ull;
constexpr uint64_t kTlasStaleEvictFrames = 64ull;
constexpr ULONGLONG kMinHwRtFrameAdvanceMs = 8ull;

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
// Physical VRAM accounting into ScarlettVramBudget is owned by CardBufferHeapPool
// (TagSubHeap + RecordSubHeapPieceAlloc) and TagCommittedResource (zero double-counting).
class HwRtBackingTelemetryTag final : public IUnknown {
public:
    static void Attach(ID3D12Device& device, ID3D12Resource& resource, HwRtBackingKind kind) noexcept
    {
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
    uint triIdx = tid.x;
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
    uint vIdx = tid.x;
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
    if (mag.x > 0x501502F9u || mag.y > 0x501502F9u || mag.z > 0x501502F9u) {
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
    uint g_reserved;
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
    uint idx = tid.x;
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
    bool found = false;

    if ((cLo | cHi) != 0u) {
        uint slot = HashConsoleVa(cLo, cHi) & g_tableMask;
        [loop]
        for (uint step = 0u; step < 128u; ++step) {
            uint at = (slot + step) & g_tableMask;
            uint4 entry = g_table.Load4(at * 16u);
            if ((entry.x | entry.y) == 0u) {
                break;
            }
            if (entry.x == cLo && entry.y == cHi) {
                hLo = entry.z;
                hHi = entry.w;
                found = ((hLo | hHi) != 0u);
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
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM: return 8ull;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:     return 4ull;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:         return 2ull;
    default:                             return 12ull;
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
    if ((bits[0] & 0x7FFFFFFFu) > kMaxFinitePosBits ||
        (bits[1] & 0x7FFFFFFFu) > kMaxFinitePosBits ||
        (bits[2] & 0x7FFFFFFFu) > kMaxFinitePosBits) {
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
    if (numMeshlets == 0u || tris == 0u || numMeshlets > 0x20000u || numPackedTris > 0x400000u) {
        return false;
    }

    const uint64_t meshletBytes = static_cast<uint64_t>(numMeshlets) * 16ull;
    const uint64_t packedTrisOff = 12ull + meshletBytes;
    const uint64_t packedTrisBytes = static_cast<uint64_t>(numPackedTris) * 4ull;
    const uint64_t vertexIndicesOff = packedTrisOff + packedTrisBytes;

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
    if (maxViIdx == 0u || maxViIdx > 0x20100u) {
        return false;
    }

    // Copy the vertex-index array; if tail hits an unmapped page, trim at the exact
    // 4 KiB page boundary instead of halving viCount and truncating valid geometry.
    std::vector<uint16_t> viTable(maxViIdx, 0u);
    size_t viCount = 0u;
    const size_t totalViBytes = static_cast<size_t>(maxViIdx) * sizeof(uint16_t);
    if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
            base + vertexIndicesOff, viTable.data(), totalViBytes)) {
        viCount = maxViIdx;
    } else {
        uint8_t* const dstBytes = reinterpret_cast<uint8_t*>(viTable.data());
        size_t copiedBytes = 0u;
        while (copiedBytes < totalViBytes) {
            const uint64_t curVa = base + vertexIndicesOff + copiedBytes;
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
    if (vbVa < 0x10020ull || vertexCount == 0u || vertexCount > 0x400000u) {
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
    if (srcBytes > 128ull * 1024ull * 1024ull) {
        return false;
    }
    std::vector<uint8_t> rawVb(static_cast<size_t>(srcBytes));
    if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(vbVa, rawVb.data(), rawVb.size())) {
        return false;
    }

    AppendAligned16(stage, outStageOffset);
    const size_t startSize = stage.size();
    stage.resize(startSize + static_cast<size_t>(vertexCount) * 12u);
    float* dst = reinterpret_cast<float*>(stage.data() + startSize);

    for (uint32_t i = 0u; i < vertexCount; ++i) {
        uint32_t words[2]{};
        std::memcpy(words, rawVb.data() + static_cast<size_t>(i) * static_cast<size_t>(stride), sizeof(words));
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
        std::memcpy(dst + static_cast<size_t>(i) * 3u, pos, sizeof(pos));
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
HRESULT CaptureTitleArray(const T* src, uint32_t count, uint32_t limit, std::vector<T>& out)
{
    out.clear();
    if (count == 0u) return S_OK;
    if (!src || count > limit) return E_INVALIDARG;
    const size_t bytes = static_cast<size_t>(count) * sizeof(T);
    if (bytes > UINTPTR_MAX - reinterpret_cast<uintptr_t>(src)) return E_INVALIDARG;
    out.resize(count);
    if (!FastSehCopyCurrentProcessMemory(out.data(), src, bytes)) {
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }
    return S_OK;
}

bool ValidateAabbSpan(OwnedGeometry& geometry) noexcept
{
    if (geometry.aabbCount == 0ull) return true;
    constexpr uint64_t boxBytes = sizeof(D3D12_RAYTRACING_AABB);
    if (geometry.aabbCount > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE ||
        geometry.aabbStride < boxBytes ||
        geometry.aabbStride % D3D12_RAYTRACING_AABB_BYTE_ALIGNMENT != 0ull ||
        geometry.aabbCount - 1ull > (UINT64_MAX - boxBytes) / geometry.aabbStride) {
        return false;
    }
    geometry.aabbBytes = (geometry.aabbCount - 1ull) * geometry.aabbStride + boxBytes;
    return geometry.aabbBytes - 1ull <= UINT64_MAX - geometry.aabbStart;
}

HRESULT CopyXboxGeometries(const XboxBuildInputs& inputs, uint32_t limit, std::vector<OwnedGeometry>& out)
{
    if (inputs.numDescs == 0u) return S_OK;
    if (inputs.numDescs > limit || inputs.descs == 0ull || inputs.descsLayout > 1u) return E_INVALIDARG;
    const auto source = reinterpret_cast<const void*>(static_cast<uintptr_t>(inputs.descs));
    std::vector<XboxGeometryDesc> descriptions;
    std::vector<const XboxGeometryDesc*> pointers;
    const bool arrayOfPointers = inputs.descsLayout == 1u;
    const HRESULT snapshotHr = arrayOfPointers
        ? CaptureTitleArray(static_cast<const XboxGeometryDesc* const*>(source), inputs.numDescs, limit, pointers)
        : CaptureTitleArray(static_cast<const XboxGeometryDesc*>(source), inputs.numDescs, limit, descriptions);
    if (FAILED(snapshotHr)) return snapshotHr;

    out.reserve(inputs.numDescs);
    uint64_t totalAabbs = 0ull;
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
        } else if (g.kind == 1u) {
            og.isTriangles = false;
            og.aabbCount = g.data[0];
            og.aabbStart = g.data[1];
            og.aabbStride = g.data[2];
            if (!ValidateAabbSpan(og) ||
                og.aabbCount > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE -
                    totalAabbs) {
                return E_INVALIDARG;
            }
            totalAabbs += og.aabbCount;
        } else {
            return E_INVALIDARG;
        }
        out.push_back(og);
    }
    if (totalAabbs != 0ull) {
        for (size_t idx : nullIndices) {
            out[idx].isTriangles = false;
        }
    }
    return S_OK;
}

HRESULT CaptureBuildRequest(
    const XboxBuildDesc& desc, bool rehydrate, uint32_t& remainingGeometries, OwnedBuildRequest& out)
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
    const HRESULT geometryHr = CopyXboxGeometries(desc.inputs, remainingGeometries, out.geometries);
    if (SUCCEEDED(geometryHr)) remainingGeometries -= desc.inputs.numDescs;
    return geometryHr;
}

HRESULT CaptureBatchedBuildRequests(
    const XboxBatchedBuildDesc2* descs, uint32_t count, std::vector<OwnedBuildRequest>& out) noexcept
try
{
    std::vector<XboxBatchedBuildDesc2> batch;
    const HRESULT batchHr = CaptureTitleArray(descs, count, kMaxBuildsPerCall, batch);
    if (FAILED(batchHr)) return batchHr;
    uint32_t remainingGeometries = kMaxGeometriesPerCall;
    out.reserve(count);
    std::vector<XboxPostbuildDesc> postbuild;
    for (const auto& item : batch) {
        OwnedBuildRequest request{};
        const HRESULT requestHr = CaptureBuildRequest(item.desc, false, remainingGeometries, request);
        if (FAILED(requestHr)) return requestHr;
        // Preserve the existing 16-entry host postbuild reporting limit.
        const uint32_t postbuildCount = (std::min)(item.numPostbuildInfoDescs, kMaxPostbuildInfoPerBuild);
        const HRESULT postbuildHr = CaptureTitleArray(
            item.postbuildInfoDescs, postbuildCount, kMaxPostbuildInfoPerBuild, postbuild);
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

uint64_t SaturatingAddBytes(uint64_t total, uint64_t bytes) noexcept
{
    return total + (std::min)(bytes, UINT64_MAX - total);
}

uint64_t EstimateBuildInputBytes(const OwnedBuildRequest& req) noexcept
{
    uint64_t total = 0ull;
    for (const auto& g : req.geometries) {
        if (g.isTriangles) {
            const uint64_t idxBytes = (MapConsoleIndexFormat(g.indexFormat) == DXGI_FORMAT_R16_UINT) ? 2ull : 4ull;
            const uint64_t vStride = (g.vertexFormat == kConsoleQuant24VertexFormat)
                ? 12ull
                : (std::max)(g.vertexStride & 0x7FFFull, 12ull);
            total = SaturatingAddBytes(total, static_cast<uint64_t>(g.indexCount) * idxBytes);
            total = SaturatingAddBytes(total, static_cast<uint64_t>(g.vertexCount) * vStride);
        } else {
            total = SaturatingAddBytes(total, g.aabbBytes);
        }
    }
    return total;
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

__declspec(noinline) ID3D12GraphicsCommandList4* UnwrapXboxCmdListRawSeh(
    void* rawList,
    ScarlettCommandList*& outScarlett) noexcept
{
    outScarlett = nullptr;
    if (!rawList || reinterpret_cast<uintptr_t>(rawList) < 0x10000u) {
        return nullptr;
    }
    __try {
        const void* vt = *static_cast<const void* const*>(rawList);
        if (pc_compat::d3d12_internal::IsScarlettCommandListVTable(vt)) {
            auto* sc = static_cast<ScarlettCommandList*>(rawList);
            if (!sc->desktop || sc->closed) {
                return nullptr;
            }
            ID3D12GraphicsCommandList4* list4 = nullptr;
            if (SUCCEEDED(sc->desktop->QueryInterface(
                    __uuidof(ID3D12GraphicsCommandList4), reinterpret_cast<void**>(&list4))) && list4) {
                outScarlett = sc;
                return list4;
            }
            return nullptr;
        }
        // A bare native list has no recording/fence owner for translated AS
        // suballocations or scratch. Do not emit work that cannot be retained.
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outScarlett = nullptr;
        return nullptr;
    }
}

bool UnwrapXboxCmdListSeh(
    void* rawList,
    ScarlettCommandList*& outScarlett,
    ComPtr<ID3D12GraphicsCommandList4>& outList4) noexcept
{
    outScarlett = nullptr;
    outList4.Reset();
    outList4.Attach(UnwrapXboxCmdListRawSeh(rawList, outScarlett));
    return outList4 != nullptr;
}

// ---------------------------------------------------------------------------
// Power-of-2 Fence-Retired LeasePool (via IsComExclusivelyOwned)
// ---------------------------------------------------------------------------

class BufferLeasePool final {
public:
    explicit BufferLeasePool(
        D3D12_HEAP_TYPE heapType,
        D3D12_RESOURCE_FLAGS flags,
        D3D12_RESOURCE_STATES initState,
        uint64_t maxSpareBytes = kMaxLeaseSpareBytes,
        bool allowRangeReuse = false,
        HwRtBackingKind defaultKind = HwRtBackingKind::Scratch) noexcept
        : heapType_(heapType),
          flags_(flags),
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
        if (heapType_ == D3D12_HEAP_TYPE_DEFAULT) {
            // P1-M4: Sub-allocate scratch/remap/decode/TLAS DEFAULT buffers from shared
            // 64 MiB CardBufferHeapPool (RayTracing is ResourceBudgetClass::Required - never refused).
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
            if (FAILED(hr) || !created) {
                return {};
            }
            HwRtBackingTelemetryTag::Attach(*device, *created.Get(), defaultKind_);
            return created;
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = heapType_;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = outBucket;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags_;

        if (FAILED(device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, initState_, nullptr,
                IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
            return {};
        }
        if (auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
            static_cast<void>(budget->TagCommittedResource(
                device, created.Get(), heap, pc_compat::PhysicalMemoryPool::Upload, outBucket));
        }
        HwRtBackingTelemetryTag::Attach(*device, *created.Get(), HwRtBackingKind::Upload);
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
        SweepCompletedLocked();
        if (pool_core::IsComExclusivelyOwned(res.Get())) {
            InsertReadyLocked(std::move(res), bucket);
        } else if (inFlight_.size() < 512u) {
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

    D3D12_HEAP_TYPE heapType_;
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
    explicit BlasDependencies(std::vector<BlasLease> snapshot) noexcept
        : leases(std::move(snapshot)),
          trackedBytes(HwRtMemoryTelemetryEnabled() ? leases.capacity() * sizeof(BlasLease) : 0u)
    {
        if (trackedBytes) g_hwrtPinnedBlasVectorBytes.fetch_add(trackedBytes, std::memory_order_relaxed);
    }

    ~BlasDependencies() noexcept
    {
        if (trackedBytes) g_hwrtPinnedBlasVectorBytes.fetch_sub(trackedBytes, std::memory_order_relaxed);
    }

    const std::vector<BlasLease> leases;
    const uint64_t trackedBytes;
};

// Ownership is immutable once a version is published. The command recording
// and, subsequently, the submitted batch hold this object, not just resource.
struct HostAsEntry final : Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
    uint64_t consoleVa = 0ull;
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
    std::atomic<uint64_t> lastTouchedFrame{0ull};
    std::shared_ptr<const BlasDependencies> blasDependencies;
    bool queuedForRecycle = false; // asMutex_; aliases enqueue a TLAS backing only once.

    ~HostAsEntry() noexcept
    {
        pool_core::SafeReleaseComOnTeardown(resource);
    }
};

constexpr bool ShouldRetireTlasTitleBinding(
    bool hasToken, bool tokenCurrent, bool advancedActiveFrame,
    uint64_t activeFrame, uint64_t lastTouched) noexcept
{
    if (hasToken) return !tokenCurrent;
    return advancedActiveFrame && activeFrame >= lastTouched &&
        activeFrame - lastTouched >= kTlasStaleEvictFrames;
}

// The tracked owner lifetime overrides age; the fallback retains its original
// active-frame threshold and ignores present-only ticks or a younger clock.
static_assert(!ShouldRetireTlasTitleBinding(true, true, true, kTlasStaleEvictFrames + 10, 10));
static_assert(ShouldRetireTlasTitleBinding(true, false, false, 10, 10));
static_assert(!ShouldRetireTlasTitleBinding(false, false, true, kTlasStaleEvictFrames + 9, 10));
static_assert(ShouldRetireTlasTitleBinding(false, false, true, kTlasStaleEvictFrames + 10, 10));
static_assert(!ShouldRetireTlasTitleBinding(false, false, false, kTlasStaleEvictFrames + 10, 10));
static_assert(!ShouldRetireTlasTitleBinding(false, false, true, 9, 10));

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
        if (!token) return true; // No registered owner; keep the existing age policy.
        const auto owner = registry.lock();
        ScarlettResourceAddressRegistry::SpanMetadata now{};
        return owner && owner->TryPeekAnyMetadata(
            base, now, D3D12_RESOURCE_DIMENSION_BUFFER) && now.exactBase && now.token == token;
    }

    [[nodiscard]] bool ShouldRetire(
        bool advancedActiveFrame, uint64_t activeFrame, uint64_t lastTouched) const noexcept
    {
        const bool hasToken = token != 0ull;
        return ShouldRetireTlasTitleBinding(
            hasToken, hasToken && IsCurrent(), advancedActiveFrame, activeFrame, lastTouched);
    }
};

struct AsMapBinding {
    ComPtr<HostAsEntry> version;
    // This belongs to the key, not the version: a copy fallback can share a
    // version with another address but the two title bindings retire independently.
    TlasTitleBinding tlasTitle;
};

struct DeferredBlasEntry {
    OwnedBuildRequest req;
    bool isRefit = false;
    uint64_t inputBytes = 0ull;
    uint64_t aliasConsoleVa = 0ull;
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

    void AttachDevice(ID3D12Device* device) noexcept
    {
        if (!device || !IsHwRtEnabledByEnv() || !CheckDeviceTier11(device)) {
            return;
        }
        std::lock_guard<std::mutex> lock(initMutex_);
        if (device_.Get() == device && device5_) {
            return;
        }
        if (initFailedDevice_ == device) {
            return;
        }
        ResetLocked();
        ComPtr<ID3D12Device5> dev5;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(dev5.GetAddressOf()))) || !dev5) {
            initFailedDevice_ = device;
            initFailCount_.fetch_add(1ull, std::memory_order_relaxed);
            pc_compat::Trace("[pc_compat][hwrt] AttachDevice failed: QueryInterface(ID3D12Device5) failed");
            return;
        }
        device_ = device;
        device5_ = dev5;
        if (!BuildInternalPipelinesLocked()) {
            initFailedDevice_ = device;
            initFailCount_.fetch_add(1ull, std::memory_order_relaxed);
            ResetLocked();
            return;
        }
        if (!EnsureDummyTlasLocked()) {
            initFailedDevice_ = device;
            initFailCount_.fetch_add(1ull, std::memory_order_relaxed);
            pc_compat::Trace("[pc_compat][hwrt] AttachDevice failed: EnsureDummyTlasLocked failed");
            ResetLocked();
            return;
        }
        initFailedDevice_ = nullptr;
        initOk_.store(true, std::memory_order_release);
        pc_compat::Trace("[pc_compat][hwrt] Native DXR 1.1 HWRT manager initialized");
    }

    bool QueryReady(ID3D12Device* device, uint64_t* outDummyTlasGpuVa) noexcept
    {
        if (outDummyTlasGpuVa) {
            *outDummyTlasGpuVa = 0ull;
        }
        if (!device || !IsHwRtEnabledByEnv() || !CheckDeviceTier11(device)) {
            return false;
        }
        AttachDevice(device);
        std::lock_guard<std::mutex> lock(initMutex_);
        if (device_.Get() == device && device5_ &&
            sanitizeRoot_ && clampIbPso_ && sanitizeVbPso_ &&
            remapRoot_ && remapPso_ && dummyTlas_ && dummyTlasGpuVa_ != 0ull) {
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
        snap.active = IsHwRtEnabledByEnv() && tier11Supported_.load(std::memory_order_acquire);
        snap.initOk = initOk_.load(std::memory_order_acquire);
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
        snap.deferredBlasPending = deferredBlasPendingCount_.load(std::memory_order_relaxed);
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
            !inputs || !IsHwRtEnabledByEnv()) return;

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
            if (FAILED(CopyXboxGeometries(inp, kMaxGeometriesPerCall, geoms))) return;
            hostGeoms.reserve(geoms.size());
            for (const auto& g : geoms) {
                if (g.isTriangles) {
                    const DXGI_FORMAT vfmt = MapConsoleVertexFormat(g.vertexFormat);
                    if (DxrVertexAlignment(vfmt) == 0ull || g.vertexCount == 0u) continue;
                    const DXGI_FORMAT ifmtRaw = MapConsoleIndexFormat(g.indexFormat);
                    DXGI_FORMAT ifmt = DXGI_FORMAT_UNKNOWN;
                    UINT icount = 0u;
                    if (g.indexCount > 0u) {
                        if (ifmtRaw != DXGI_FORMAT_R16_UINT && ifmtRaw != DXGI_FORMAT_R32_UINT) continue;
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
                            : (std::max)(g.vertexStride & 0x7FFFull, DxrVertexElementBytes(vfmt));
                    hostGeoms.push_back(d);
                } else {
                    if (g.aabbBytes == 0ull) continue;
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
        if (!xboxCmdList || numDescs == 0u || !IsHwRtEnabledByEnv()) return;

        ScarlettCommandList* scList = nullptr;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        if (!UnwrapXboxCmdListSeh(xboxCmdList, scList, list4) || !list4) return;
        const auto listType = list4->GetType();
        if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            scList->RecordFailure("XboxBvhBuilder::BuildBatched2", 0u, _ReturnAddress(), E_INVALIDARG, numDescs);
            return;
        }

        // Snapshot the whole call before recording a prefix or deferring any of
        // its builds. Neither path may reread caller-owned descriptor arrays.
        std::vector<OwnedBuildRequest> requests;
        const HRESULT captureHr = CaptureBatchedBuildRequests(descs, numDescs, requests);
        if (FAILED(captureHr)) {
            scList->RecordFailure("XboxBvhBuilder::BuildBatched2", 0u, _ReturnAddress(), captureHr, numDescs);
            return;
        }

        ComPtr<ID3D12Device> dev;
        if (FAILED(list4->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) return;
        AttachDevice(dev.Get());

        ComPtr<ID3D12Device5> dev5;
        {
            std::lock_guard<std::mutex> lock(initMutex_);
            if (device_.Get() != dev.Get() || !device5_) return;
            dev5 = device5_;
        }

        bool boundInternalCs = false;
        std::vector<OwnedBuildRequest> blasRun;
        for (auto& req : requests) {
            if (!req.isTlas) {
                blasRun.push_back(std::move(req));
            } else {
                if (!blasRun.empty()) {
                    ExecuteBlasBatch(dev.Get(), dev5.Get(), scList, list4.Get(), blasRun, boundInternalCs);
                    blasRun.clear();
                }
                DrainDeferredBlasBacklog(dev.Get(), dev5.Get(), scList, list4.Get(), boundInternalCs);
                ExecuteTlasBuild(dev.Get(), dev5.Get(), scList, list4.Get(), req, boundInternalCs);
            }
        }
        if (!blasRun.empty()) {
            ExecuteBlasBatch(dev.Get(), dev5.Get(), scList, list4.Get(), blasRun, boundInternalCs);
        }
        if (boundInternalCs && scList) {
            scList->computeRecording.InvalidateDesktopPipeline();
            scList->desktopGfxCache.InvalidatePso();
            scList->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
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
        if (!xboxCmdList || !descs || numDescs > kMaxBuildsPerCall) return E_INVALIDARG;
        // In the intentionally disabled mode the title's fallback needs no DXR work.
        if (!IsHwRtEnabledByEnv()) return S_OK;

        ScarlettCommandList* scList = nullptr;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        if (!UnwrapXboxCmdListSeh(xboxCmdList, scList, list4) || !list4) return E_INVALIDARG;
        const auto listType = list4->GetType();
        if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            return E_INVALIDARG;
        }

        ComPtr<ID3D12Device> dev;
        const HRESULT deviceHr = list4->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()));
        if (FAILED(deviceHr)) return deviceHr;
        if (!dev) return E_FAIL;
        if (!CheckDeviceTier11(dev.Get())) return DXGI_ERROR_UNSUPPORTED;
        AttachDevice(dev.Get());

        ComPtr<ID3D12Device5> dev5;
        {
            std::lock_guard<std::mutex> lock(initMutex_);
            if (device_.Get() != dev.Get() || !device5_) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
            dev5 = device5_;
        }

        std::vector<XboxBuildDesc> descriptions;
        const HRESULT captureHr = CaptureTitleArray(descs, numDescs, kMaxBuildsPerCall, descriptions);
        if (FAILED(captureHr)) return captureHr;
        std::vector<OwnedBuildRequest> blasRun;
        blasRun.reserve(numDescs);
        uint32_t remainingGeometries = kMaxGeometriesPerCall;
        for (const auto& desc : descriptions) {
            OwnedBuildRequest req{};
            const HRESULT requestHr = CaptureBuildRequest(desc, true, remainingGeometries, req);
            if (FAILED(requestHr)) return requestHr;
            blasRun.push_back(std::move(req));
        }
        bool boundInternalCs = false;
        const HRESULT buildHr = ExecuteBlasBatch(dev.Get(), dev5.Get(), scList, list4.Get(), blasRun, boundInternalCs);
        if (boundInternalCs && scList) {
            scList->computeRecording.InvalidateDesktopPipeline();
            scList->desktopGfxCache.InvalidatePso();
            scList->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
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
        if (!xboxCmdList || destVa == 0ull || srcVa == 0ull || !IsHwRtEnabledByEnv()) return;

        ScarlettCommandList* scList = nullptr;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        if (!UnwrapXboxCmdListSeh(xboxCmdList, scList, list4) || !list4) return;

        ComPtr<ID3D12Device> dev;
        if (FAILED(list4->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) return;
        AttachDevice(dev.Get());

        const uint64_t srcAliasVa = TryAliasConsoleVa(srcVa);
        // If srcVa is currently waiting in the deferred BLAS backlog, build it immediately!
        {
            OwnedBuildRequest promoted{};
            bool foundWaiting = false;
            {
                std::lock_guard<std::mutex> lock(budgetMutex_);
                auto it = deferredBlasMap_.find(srcVa);
                if (it == deferredBlasMap_.end() && srcAliasVa != 0ull) {
                    it = deferredBlasMap_.find(srcAliasVa);
                }
                if (it != deferredBlasMap_.end()) {
                    promoted = std::move(it->second.req);
                    deferredBlasMap_.erase(it);
                    deferredBlasPendingCount_.store(
                        static_cast<uint64_t>(deferredBlasMap_.size()), std::memory_order_relaxed);
                    foundWaiting = true;
                }
            }
            if (foundWaiting) {
                ComPtr<ID3D12Device5> dev5;
                {
                    std::lock_guard<std::mutex> lock(initMutex_);
                    dev5 = device5_;
                }
                if (dev5) {
                    bool boundCs = false;
                    std::vector<OwnedBuildRequest> one;
                    one.push_back(std::move(promoted));
                    ExecuteBlasBatch(dev.Get(), dev5.Get(), scList, list4.Get(), one, boundCs, /*forceAll=*/true);
                    if (boundCs && scList) {
                        scList->computeRecording.InvalidateDesktopPipeline();
                        scList->desktopGfxCache.InvalidatePso();
                        scList->NotifyIndirectClampBarrierOrWrite(nullptr);
                    }
                }
            }
        }

        ComPtr<HostAsEntry> srcEntry;
        {
            std::shared_lock<std::shared_mutex> lock(asMutex_);
            auto it = asMap_.find(srcVa);
            if (it == asMap_.end() && srcAliasVa != 0ull) {
                it = asMap_.find(srcAliasVa);
            }
            if (it != asMap_.end() && it->second.tlasTitle.IsCurrent()) {
                srcEntry = it->second.version;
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
                    StoreAsLocked(destVa, srcEntry);
                }
                return;
            }
            dstRes = dstLease->ResourceComPtr();
            dstGpuVa = dstLease->GpuVa();
        } else {
            if (FAILED(CreateTlasBuffer(dev.Get(), dstBytes, dstRes)) || !dstRes) {
                std::unique_lock<std::shared_mutex> lock(asMutex_);
                StoreAsLocked(destVa, srcEntry, tlasTitle);
                return;
            }
            dstGpuVa = dstRes->GetGPUVirtualAddress();
        }
        auto dstEntry = Microsoft::WRL::Make<HostAsEntry>();
        if (!dstEntry) return;
        dstEntry->consoleVa = destVa;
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
        dstEntry->lastTouchedFrame = srcEntry->isTlas
            ? hwrtActiveFrame_.load(std::memory_order_relaxed)
            : currentFrame_.load(std::memory_order_relaxed);
        dstEntry->blasDependencies = srcEntry->blasDependencies;
        if (!RetainOnCmdList(scList, srcEntry.Get()) || !RetainOnCmdList(scList, dstEntry.Get())) return;

        list4->CopyRaytracingAccelerationStructure(dstGpuVa, srcEntry->gpuVa, copyMode);
        const D3D12_RESOURCE_BARRIER uavB = translated_detail::MakeUavBarrier(dstEntry->resource.Get());
        list4->ResourceBarrier(1u, &uavB);

        std::unique_lock<std::shared_mutex> lock(asMutex_);
        StoreAsLocked(destVa, std::move(dstEntry), tlasTitle);
        copyCount_.fetch_add(1ull, std::memory_order_relaxed);
    }
    catch (...) {
    }

    bool ResolveTlas(
        ID3D12Device* device,
        uint64_t consoleTlasVa,
        scarlett_compute::ComputeCommandRecording& recording,
        D3D12_GPU_VIRTUAL_ADDRESS& outGpuVa) noexcept
    {
        outGpuVa = 0ull;
        if (!device || !IsHwRtEnabledByEnv() || !CheckDeviceTier11(device)) {
            return false;
        }
        AttachDevice(device);

        const uint64_t aliasTlasVa = TryAliasConsoleVa(consoleTlasVa);
        if (consoleTlasVa != 0ull) {
            std::shared_lock<std::shared_mutex> lock(asMutex_);
            auto it = asMap_.find(consoleTlasVa);
            if (it == asMap_.end() && aliasTlasVa != 0ull) {
                it = asMap_.find(aliasTlasVa);
            }
            if (it != asMap_.end() && it->second.tlasTitle.IsCurrent()) {
                const auto& version = it->second.version;
                if (version && version->isTlas && version->resource && version->gpuVa != 0ull) {
                    version->lastTouchedFrame.store(
                        hwrtActiveFrame_.load(std::memory_order_relaxed), std::memory_order_relaxed);
                    if (!recording.RetainExternalObject(version.Get())) {
                        tlasResolveFails_.fetch_add(1ull, std::memory_order_relaxed);
                        return false;
                    }
                    outGpuVa = version->gpuVa;
                    tlasResolveHits_.fetch_add(1ull, std::memory_order_relaxed);
                    return true;
                }
            }
        }

        // Fall back cleanly to the GPU-initialized 0-instance empty dummy TLAS.
        std::lock_guard<std::mutex> lock(initMutex_);
        if (device_.Get() == device && EnsureDummyTlasLocked() && dummyTlas_ &&
            recording.RetainExternalObject(dummyTlas_.Get())) {
            outGpuVa = dummyTlasGpuVa_;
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

    void OnFramePresented(uint64_t frameIndex) noexcept
    try
    {
        const uint64_t curFrame = (frameIndex != 0ull)
            ? frameIndex
            : (currentFrame_.load(std::memory_order_relaxed) + 1ull);
        currentFrame_.store(curFrame, std::memory_order_release);

        // Advance TLAS staleness clock ONLY when HWRT actually built a new TLAS
        // AND at least kMinHwRtFrameAdvanceMs elapsed since the prior advance so
        // interleaved 1 ms UI PresentX bursts (and shader ResolveTlas hits) never
        // multi-increment hwrtActiveFrame_ and evict live scene TLASes.
        const uint64_t tlasBuildsNow = tlasBuildCount_.load(std::memory_order_relaxed);
        uint64_t prevTlasBuilds = lastObservedTlasBuilds_.load(std::memory_order_relaxed);
        bool advancedActiveHwRtFrame = false;
        uint64_t curActiveHwRtFrame = hwrtActiveFrame_.load(std::memory_order_relaxed);
        if (tlasBuildsNow > prevTlasBuilds) {
            const ULONGLONG nowMs = ::GetTickCount64();
            const ULONGLONG prevAdvanceMs = lastHwRtFrameAdvanceMs_.load(std::memory_order_relaxed);
            if (prevAdvanceMs == 0ull || (nowMs >= prevAdvanceMs && (nowMs - prevAdvanceMs) >= kMinHwRtFrameAdvanceMs)) {
                if (lastObservedTlasBuilds_.compare_exchange_strong(
                        prevTlasBuilds, tlasBuildsNow, std::memory_order_acq_rel)) {
                    lastHwRtFrameAdvanceMs_.store(nowMs, std::memory_order_relaxed);
                    curActiveHwRtFrame = hwrtActiveFrame_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
                    advancedActiveHwRtFrame = true;
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(budgetMutex_);
            budgetBuildsThisFrame_ = 0u;
            budgetBytesThisFrame_ = 0ull;
            budgetRefitsThisFrame_ = 0u;
        }

        uavLeasePool_.Sweep(curFrame, kIdleLeaseTrimFrames);
        uploadLeasePool_.Sweep(curFrame, kIdleLeaseTrimFrames);
        tlasLeasePool_.Sweep(curFrame, kIdleLeaseTrimFrames);

        std::vector<ComPtr<HostAsEntry>> toRelease;
        {
            std::unique_lock<std::shared_mutex> lock(asMutex_);
            // Staleness is a fallback only for address-only allocations. A
            // registered TLAS stays bindable until its actual owner changes.
            // Periodic ordinary presents reap released registrations even if
            // the current scene does not build any more acceleration structures.
            if (advancedActiveHwRtFrame || curFrame % kTlasStaleEvictFrames == 0ull) {
                for (auto it = asMap_.begin(); it != asMap_.end();) {
                    auto& binding = it->second;
                    auto& entry = binding.version;
                    if (entry && entry->isTlas && binding.tlasTitle.ShouldRetire(
                            advancedActiveHwRtFrame, curActiveHwRtFrame,
                            entry->lastTouchedFrame.load(std::memory_order_relaxed))) {
                        QueueTlasRecycleLocked(entry);
                        it = asMap_.erase(it);
                    } else {
                        ++it;
                    }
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
                uint64_t staleBucket = 0ull;
                std::shared_ptr<const BlasDependencies> stalePins;
                {
                    std::lock_guard<std::mutex> cacheLock(remapCacheMutex_);
                    if (cachedRemapBlasVersion_.load(std::memory_order_relaxed) !=
                        blasMapVersion_.load(std::memory_order_acquire)) {
                        staleTable = std::move(cachedRemapTableBuf_);
                        staleBucket = cachedRemapTableBucketBytes_;
                        cachedRemapTableBucketBytes_ = 0ull;
                        cachedRemapTableMask_ = 0u;
                        cachedRemapBlasVersion_.store(0ull, std::memory_order_release);
                        stalePins = std::move(cachedRemapDependencies_);
                    }
                }
                stalePins.reset();
                if (staleTable) {
                    uploadLeasePool_.TrackInFlight(std::move(staleTable), staleBucket);
                }
            }
            // P1-M4: Trim excess empty AsSlabs (keep 1 spare) and empty CardBufferHeapPool heaps
            // (keep 1 spare). RayTracing is ResourceBudgetClass::Required - ZERO forced live BLAS eviction.
            asSlabPool_.TrimEmptySlabs(pc_compat::memory::AsSlabPool::kMaxSpareEmptySlabs);
            if (device_) {
                static_cast<void>(pc_compat::memory::CardBufferHeapPool::Instance().TrimEmptyHeaps(
                    device_.Get(), pc_compat::memory::CardBufferHeapPool::kMaxSpareEmptyHeaps));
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
            // not be collected. Revoke every title address and deferred job
            // without creating new recycle records on this recovery path.
            // Recordings and submissions still own their immutable versions.
            std::scoped_lock lock(asMutex_, budgetMutex_);
            asMap_.clear();
            retiredAs_.clear();
            deferredBlasOrder_.clear();
            deferredBlasMap_.clear();
            deferredBlasPendingCount_.store(0ull, std::memory_order_relaxed);
            // A later TLAS build must not use the old BLAS address table.
            blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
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
        {
            std::lock_guard<std::mutex> lock(budgetMutex_);
            for (auto it = deferredBlasMap_.begin(); it != deferredBlasMap_.end();) {
                const bool directHit = inRange(it->first);
                const bool cachedAliasHit = !directHit && inRange(it->second.aliasConsoleVa);
                const bool liveAliasHit = !directHit && !cachedAliasHit && inRange(TryAliasConsoleVa(it->first));
                if (directHit || cachedAliasHit || liveAliasHit) {
                    it = deferredBlasMap_.erase(it);
                } else {
                    ++it;
                }
            }
            deferredBlasPendingCount_.store(
                static_cast<uint64_t>(deferredBlasMap_.size()), std::memory_order_relaxed);
        }
    }
    catch (...) {
    }

    uint64_t TrimIdleStaging(uint64_t targetBytes) noexcept
    {
        return uploadLeasePool_.TrimReadyTo(targetBytes);
    }

private:
    ScarlettHwRtManager() noexcept
        : uavLeasePool_(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON, kMaxLeaseSpareBytes, false, HwRtBackingKind::Scratch),
          uploadLeasePool_(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_GENERIC_READ, kMaxUploadLeaseSpareBytes, false, HwRtBackingKind::Upload),
          tlasLeasePool_(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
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
    // NEVER forcefully evicts live BLASes (RayTracing is ResourceBudgetClass::Required).
    void TrimIdleBackingOnOom(uint64_t /*neededBytes*/) noexcept
    try
    {
        static_cast<void>(uavLeasePool_.TrimReadyTo(0ull));
        static_cast<void>(tlasLeasePool_.TrimReadyTo(0ull));
        static_cast<void>(uploadLeasePool_.TrimReadyTo(0ull));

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

    void StoreAsLocked(uint64_t consoleVa, ComPtr<HostAsEntry> entry, TlasTitleBinding tlasTitle = {}) noexcept
    {
        // A title resource may have been replaced while the host build was
        // being recorded. Never republish that older generation as current.
        if (!tlasTitle.IsCurrent()) return;
        const bool isBlas = entry && !entry->isTlas;
        auto it = asMap_.find(consoleVa);
        if (it != asMap_.end() && it->second.version) {
            auto& prev = it->second;
            if (prev.version.Get() == entry.Get()) {
                // In-place BLAS refit or a TLAS fallback sharing the same host copy.
                prev.tlasTitle = std::move(tlasTitle);
                return;
            }
            const bool prevWasBlas = !prev.version->isTlas;
            QueueTlasRecycleLocked(prev.version);
            prev = AsMapBinding{std::move(entry), std::move(tlasTitle)};
            if (isBlas || prevWasBlas) {
                blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
            }
            return;
        }
        try {
            asMap_.emplace(consoleVa, AsMapBinding{std::move(entry), std::move(tlasTitle)});
            if (isBlas) {
                blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
            }
        } catch (...) {
        }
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
        if (!compileShader("hwrt_clamp_ib", kSanitizeHlsl, sizeof(kSanitizeHlsl) - 1u, "ClampIbMain", clampIbBytes) ||
            !compileShader("hwrt_sanitize_vb_v2", kSanitizeHlsl, sizeof(kSanitizeHlsl) - 1u, "SanitizeVbMain", sanitizeVbBytes) ||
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
            asMap_.clear();
            retiredAs_.clear();
        }
        {
            std::lock_guard<std::mutex> lock(budgetMutex_);
            deferredBlasOrder_.clear();
            deferredBlasMap_.clear();
            deferredBlasPendingCount_.store(0ull, std::memory_order_relaxed);
        }
        {
            std::lock_guard<std::mutex> lock(remapCacheMutex_);
            if (pool_core::IsProcessShuttingDown()) {
                static_cast<void>(cachedRemapTableBuf_.Detach());
            } else {
                cachedRemapTableBuf_.Reset();
            }
            cachedRemapDependencies_.reset();
            cachedRemapTableBucketBytes_ = 0ull;
            cachedRemapTableMask_ = 0u;
            cachedRemapBlasVersion_.store(0ull, std::memory_order_release);
        }
        blasMapVersion_.fetch_add(1ull, std::memory_order_acq_rel);
        lastObservedTlasBuilds_.store(tlasBuildCount_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        lastHwRtFrameAdvanceMs_.store(0ull, std::memory_order_relaxed);
        ID3D12Device* const prevDev = device_.Get();
        uavLeasePool_.Clear();
        uploadLeasePool_.Clear();
        tlasLeasePool_.Clear();
        asSlabPool_.Clear();
        if (prevDev && !pool_core::IsProcessShuttingDown()) {
            static_cast<void>(pc_compat::memory::CardBufferHeapPool::Instance().TrimEmptyHeaps(prevDev, 0u));
        }
        if (pool_core::IsProcessShuttingDown()) {
            static_cast<void>(dummyTlas_.Detach());
            static_cast<void>(remapPso_.Detach());
            static_cast<void>(remapRoot_.Detach());
            static_cast<void>(sanitizeVbPso_.Detach());
            static_cast<void>(clampIbPso_.Detach());
            static_cast<void>(sanitizeRoot_.Detach());
            static_cast<void>(device5_.Detach());
            static_cast<void>(device_.Detach());
        } else {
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
        initOk_.store(false, std::memory_order_release);
    }

public:
    bool ResolveConsoleBuffer(
        ID3D12Device* device,
        ScarlettCommandList* scList,
        uint64_t consoleVa,
        uint64_t requiredBytes,
        ResolvedHostBuffer& out) noexcept
    {
        out = {};
        if (consoleVa < 0x10000ull || requiredBytes == 0ull || !scList || !scList->resourceRegistry) {
            return false;
        }
        ScarlettResourceAddressRegistry::ResolveOptions opts{};
        opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        opts.includeProxy = true;
        opts.includeNative = true;
        ScarlettResourceAddressRegistry::ResolvedEntry entry{};
        uint64_t effectiveConsoleVa = consoleVa;
        if (!scList->resourceRegistry->ResolveAny(consoleVa, entry, opts)) {
            const uint64_t aliasVa = TryAliasConsoleVa(consoleVa);
            if (aliasVa == 0ull || !scList->resourceRegistry->ResolveAny(aliasVa, entry, opts)) {
                return false;
            }
            effectiveConsoleVa = aliasVa;
        }
        pc_compat::ScarlettResource::MaterializeRegisteredBuffer(
            *scList->resourceRegistry, effectiveConsoleVa, entry);
        if (!entry.native || entry.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }
        const uint64_t remaining = pc_compat::binding_common::RootBufferRemaining(
            entry.desc, entry.offset, entry.backingBytes, entry.nativeBaseOffset);
        if (remaining < requiredBytes || entry.nativeBaseOffset > (UINT64_MAX - entry.offset)) {
            return false;
        }
        const uint64_t nativeOffset = entry.nativeBaseOffset + entry.offset;
        const D3D12_GPU_VIRTUAL_ADDRESS baseVa = entry.native->GetGPUVirtualAddress();
        if (baseVa == 0ull || nativeOffset > (UINT64_MAX - baseVa)) {
            return false;
        }

        if (!RetainOnCmdList(scList, entry.native.Get())) return false;

        // Refresh UMA dirty CPU writes inline before our sanitize/remap CS reads the buffer.
        pc_compat::d3d12_internal::UmaBufferRefreshContext refreshCtx{};
        refreshCtx.device = device;
        refreshCtx.cmdList = scList->desktop.Get();
        refreshCtx.transferResources = &scList->transferResources;
        refreshCtx.resourceRegistry = scList->resourceRegistry.get();
        refreshCtx.listKey = scList;
        refreshCtx.listIdentity = scList->bindingIdentity;
        refreshCtx.listGeneration =
            scList->recordingGeneration ^ (scList->cpuCopyMutationEpoch * 0x9E3779B97F4A7C15ull);
        refreshCtx.frameKey = scList->activePassShared
            ? (scList->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : 0ull;
        refreshCtx.computeRecording = &scList->computeRecording;
        refreshCtx.deferGpuCopyToPrologue = false;
        refreshCtx.deferSyncToSubmit = false;
        const uint64_t expectedBindingToken = entry.isProjectedBuffer ? entry.token : 0ull;
        static_cast<void>(pc_compat::d3d12_internal::RefreshRegisteredUmaBufferAtVa(
            refreshCtx, entry.native.Get(), effectiveConsoleVa, requiredBytes, expectedBindingToken));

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
        std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>>& leasedList) noexcept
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
        return buf;
    }

    ComPtr<ID3D12Resource> UploadCpuStage(
        ID3D12Device* device,
        ScarlettCommandList* scList,
        const void* data,
        size_t bytes) noexcept
    {
        if (!device || !data || bytes == 0u) return {};
        uint64_t bucket = 0ull;
        ComPtr<ID3D12Resource> buf = uploadLeasePool_.Acquire(device, static_cast<uint64_t>(bytes), bucket);
        if (!buf) return {};
        D3D12_RANGE noRead{0u, 0u};
        void* mapped = nullptr;
        if (FAILED(buf->Map(0u, &noRead, &mapped)) || !mapped) return {};
        std::memcpy(mapped, data, bytes);
        buf->Unmap(0u, nullptr);
        if (!RetainOnCmdList(scList, buf.Get())) return {};
        uploadLeasePool_.TrackInFlight(buf, bucket);
        return buf;
    }

    void EmitPostbuildInfos(
        ID3D12Device* device,
        ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4,
        D3D12_GPU_VIRTUAL_ADDRESS asGpuVa,
        uint64_t resultMaxSize,
        const std::vector<std::pair<uint64_t, uint32_t>>& descs) noexcept
    {
        if (descs.empty() || !list4) return;
        const uint64_t toldSize = AlignUp256(resultMaxSize);
        ComPtr<ID3D12GraphicsCommandList2> list2;
        static_cast<void>(list4->QueryInterface(IID_PPV_ARGS(list2.GetAddressOf())));

        for (const auto& [destVa, infoType] : descs) {
            if (destVa < 0x10000ull) continue;
            if (infoType == 0u || infoType == 3u) {
                // COMPACTED_SIZE / CURRENT_SIZE: write 256-byte-aligned toldSize to GPU + CPU UMA.
                ResolvedHostBuffer resolved{};
                if (list2 && ResolveConsoleBuffer(device, scList, destVa, 8ull, resolved) &&
                    resolved.resource) {
                    D3D12_HEAP_PROPERTIES hp{};
                    if (SUCCEEDED(pc_compat::GetBufferBackingHeapProperties(*resolved.resource.Get(), &hp, nullptr)) &&
                        hp.Type != D3D12_HEAP_TYPE_UPLOAD && hp.Type != D3D12_HEAP_TYPE_GPU_UPLOAD) {
                        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER params[2]{
                            {resolved.gpuVa + 0ull, static_cast<UINT32>(toldSize & 0xFFFFFFFFull)},
                            {resolved.gpuVa + 4ull, static_cast<UINT32>(toldSize >> 32u)}
                        };
                        list2->WriteBufferImmediate(2u, params, nullptr);
                    }
                }
                // Also mirror into CPU-writable UMA memory when directly accessible.
                uint64_t probe = 0ull;
                if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(destVa, &probe, sizeof(probe))) {
                    static_cast<void>(pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                        &toldSize, reinterpret_cast<void*>(static_cast<uintptr_t>(destVa)), sizeof(toldSize)));
                }
            } else if (infoType == 2u) {
                // SERIALIZATION (16 bytes).
                ResolvedHostBuffer resolved{};
                if (!ResolveConsoleBuffer(device, scList, destVa, 16ull, resolved) || !resolved.resource) continue;
                D3D12_HEAP_PROPERTIES hp{};
                if (FAILED(pc_compat::GetBufferBackingHeapProperties(*resolved.resource.Get(), &hp, nullptr)) ||
                    hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
                    continue;
                }
                uint64_t bucket = 0ull;
                ComPtr<ID3D12Resource> pbBuf = uavLeasePool_.Acquire(device, 256ull, bucket);
                if (!pbBuf) continue;
                if (!RetainOnCmdList(scList, pbBuf.Get())) continue;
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
                list4->CopyBufferRegion(resolved.resource.Get(), resolved.offsetBytes, pbBuf.Get(), 0ull, 16ull);
                const D3D12_RESOURCE_BARRIER toCommon = translated_detail::MakeTransitionBarrier(
                    pbBuf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                list4->ResourceBarrier(1u, &toCommon);
                uavLeasePool_.TrackInFlight(std::move(pbBuf), bucket);
            }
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

    void DrainDeferredBlasBacklog(
        ID3D12Device* device,
        ID3D12Device5* dev5,
        ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4,
        bool& boundInternalCs) noexcept
    try
    {
        std::vector<OwnedBuildRequest> admitted;
        {
            std::lock_guard<std::mutex> lock(budgetMutex_);
            std::deque<uint64_t> remaining;
            bool buildsStopped = false;
            bool refitsStopped = false;
            while (!deferredBlasOrder_.empty()) {
                const uint64_t key = deferredBlasOrder_.front();
                deferredBlasOrder_.pop_front();
                auto it = deferredBlasMap_.find(key);
                if (it == deferredBlasMap_.end()) continue;
                const bool isRefit = it->second.isRefit;
                const uint64_t bytes = it->second.inputBytes;
                bool& stopped = isRefit ? refitsStopped : buildsStopped;
                bool fits = false;
                if (!stopped) {
                    if (isRefit) {
                        fits = (budgetRefitsThisFrame_ < kMaxBlasRefitsPerFrame);
                    } else {
                        fits = (budgetBuildsThisFrame_ == 0u) ||
                               (budgetBuildsThisFrame_ < kMaxBlasBuildsPerFrame &&
                                budgetBytesThisFrame_ <= kMaxBlasInputBytesPerFrame &&
                                bytes <= kMaxBlasInputBytesPerFrame - budgetBytesThisFrame_);
                    }
                }
                if (fits) {
                    if (isRefit) {
                        ++budgetRefitsThisFrame_;
                    } else {
                        ++budgetBuildsThisFrame_;
                        budgetBytesThisFrame_ = SaturatingAddBytes(budgetBytesThisFrame_, bytes);
                    }
                    admitted.push_back(std::move(it->second.req));
                    deferredBlasMap_.erase(it);
                } else {
                    stopped = true;
                    remaining.push_back(key);
                }
            }
            deferredBlasOrder_.swap(remaining);
            deferredBlasPendingCount_.store(
                static_cast<uint64_t>(deferredBlasMap_.size()), std::memory_order_relaxed);
        }
        if (!admitted.empty()) {
            ExecuteBlasBatch(device, dev5, scList, list4, admitted, boundInternalCs, /*forceAll=*/true);
        }
    }
    catch (...) {
    }

    HRESULT ExecuteBlasBatch(
        ID3D12Device* device,
        ID3D12Device5* dev5,
        ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4,
        std::vector<OwnedBuildRequest>& batch,
        bool& boundInternalCs,
        bool forceAll = false) noexcept
    try
    {
        if (batch.empty()) return S_OK;

        // Apply per-frame build pacing budget (never deferring builds with postbuild requests).
        std::vector<OwnedBuildRequest> active;
        active.reserve(batch.size());
        for (auto& req : batch) {
            if (req.destVa == 0ull || req.geometries.empty()) continue;
            const bool isRefit =
                !req.isRehydrate &&
                (req.flags & static_cast<uint32_t>(
                    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)) != 0u &&
                IsHwRtRefitEnabledByEnv();
            const uint64_t estBytes = EstimateBuildInputBytes(req);
            if (forceAll || !req.postbuild.empty()) {
                active.push_back(std::move(req));
                continue;
            }
            bool fits = false;
            {
                std::lock_guard<std::mutex> lock(budgetMutex_);
                if (isRefit) {
                    fits = (budgetRefitsThisFrame_ < kMaxBlasRefitsPerFrame);
                    if (fits) ++budgetRefitsThisFrame_;
                } else {
                    fits = (budgetBuildsThisFrame_ == 0u) ||
                           (budgetBuildsThisFrame_ < kMaxBlasBuildsPerFrame &&
                            budgetBytesThisFrame_ <= kMaxBlasInputBytesPerFrame &&
                            estBytes <= kMaxBlasInputBytesPerFrame - budgetBytesThisFrame_);
                    if (fits) {
                        ++budgetBuildsThisFrame_;
                        budgetBytesThisFrame_ = SaturatingAddBytes(budgetBytesThisFrame_, estBytes);
                    }
                }
                if (!fits) {
                    const uint64_t key = req.destVa;
                    const uint64_t aliasVa = TryAliasConsoleVa(key);
                    auto it = deferredBlasMap_.find(key);
                    if (it != deferredBlasMap_.end()) {
                        it->second = DeferredBlasEntry{std::move(req), isRefit, estBytes, aliasVa};
                    } else {
                        deferredBlasOrder_.push_back(key);
                        deferredBlasMap_.emplace(key, DeferredBlasEntry{std::move(req), isRefit, estBytes, aliasVa});
                    }
                    deferredBlasPendingCount_.store(
                        static_cast<uint64_t>(deferredBlasMap_.size()), std::memory_order_relaxed);
                }
            }
            if (fits) active.push_back(std::move(req));
        }

        if (active.empty()) return S_OK;

        // Global UAV barrier before reading GPU-produced geometry (e.g., skinned VBs).
        const D3D12_RESOURCE_BARRIER preUav = translated_detail::MakeUavBarrier(nullptr);
        list4->ResourceBarrier(1u, &preUav);

        std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>> leasedUavBuffers;
        constexpr uint32_t flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        const size_t slots = static_cast<size_t>(std::count_if(active.begin(), active.end(), [](const auto& req) {
            return (req.flags & flags) == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
        }));
        auto compaction = slots ? BeginCompactionCapture(device, scList, list4, slots, leasedUavBuffers)
                                : CompactionCapture{};
        HRESULT result = S_OK;
        for (const auto& req : active) {
            const HRESULT hr = ExecuteSingleBlas(device, dev5, scList, list4, req, leasedUavBuffers, boundInternalCs,
                (req.flags & flags) == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION
                    ? &compaction : nullptr);
            if (req.isRehydrate && FAILED(hr)) {
                result = hr;
                break;
            }
        }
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

    HRESULT ExecuteSingleBlas(
        ID3D12Device* device,
        ID3D12Device5* dev5,
        ScarlettCommandList* scList,
        ID3D12GraphicsCommandList4* list4,
        const OwnedBuildRequest& req,
        std::vector<std::pair<ComPtr<ID3D12Resource>, uint64_t>>& leasedUavBuffers,
        bool& boundInternalCs,
        CompactionCapture* compaction) noexcept
    try
    {
        std::vector<uint8_t> cpuStage;
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> hostGeoms;
        hostGeoms.reserve(req.geometries.size());

        struct StageFixup {
            size_t geomIndex = 0u;
            enum class Field : uint8_t { Index, Vertex, Transform, Aabb } field = Field::Vertex;
            uint64_t stageOffset = 0ull;
        };
        std::vector<StageFixup> fixups;
        std::vector<ID3D12Resource*> sanitizedUavToRead;

        auto dispatchSanitize = [&](
            ID3D12PipelineState* pso,
            D3D12_GPU_VIRTUAL_ADDRESS srcVa,
            uint32_t count,
            uint32_t limit,
            uint32_t mode,
            uint64_t dstBytes,
            D3D12_GPU_VIRTUAL_ADDRESS& outDstVa) noexcept -> bool {
            if (!pso || !sanitizeRoot_ || count == 0u || count > kMaxSanitizeDispatchElements) {
                return false;
            }
            const D3D12_GPU_VIRTUAL_ADDRESS alignedSrc = srcVa & ~15ull;
            const uint32_t srcBias = static_cast<uint32_t>(srcVa - alignedSrc);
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
            list4->Dispatch((count + 63u) / 64u, 1u, 1u);
            boundInternalCs = true;
            sanitizedUavToRead.push_back(dstBuf.Get());
            outDstVa = dstBuf->GetGPUVirtualAddress();
            return true;
        };

        uint64_t geomsSkippedHere = 0ull;
        for (const auto& g : req.geometries) {
            const size_t fixupMark = fixups.size();
            auto skipGeometry = [&]() noexcept {
                if (fixups.size() > fixupMark) {
                    fixups.resize(fixupMark);
                    blasFixupRollbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                }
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
                    const uint64_t rawStride = (std::max)(g.vertexStride & 0x7FFFull, elemBytes);
                    const uint64_t vbBytes = static_cast<uint64_t>(g.vertexCount - 1u) * rawStride + elemBytes;
                    bool vbResolved = false;
                    ResolvedHostBuffer hostVb{};
                    if (ResolveConsoleBuffer(device, scList, g.vertexBuffer, vbBytes, hostVb)) {
                        if (IsFloat32VertexFormat(g.vertexFormat) &&
                            (hostVb.gpuVa & 3ull) == 0ull &&
                            rawStride <= 0xFFFFull &&
                            (rawStride & 3ull) == 0ull &&
                            g.vertexCount <= kMaxSanitizeDispatchElements) {
                            D3D12_GPU_VIRTUAL_ADDRESS sanVa = 0ull;
                            if (dispatchSanitize(
                                    sanitizeVbPso_.Get(), hostVb.gpuVa, g.vertexCount,
                                    static_cast<uint32_t>(rawStride),
                                    Float32VertexComponents(g.vertexFormat),
                                    static_cast<uint64_t>(g.vertexCount) * 12ull, sanVa)) {
                                d.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                                d.Triangles.VertexBuffer.StartAddress = sanVa;
                                d.Triangles.VertexBuffer.StrideInBytes = 12ull;
                                vbResolved = true;
                            }
                        } else if ((hostVb.gpuVa % vAlign) == 0ull) {
                            d.Triangles.VertexBuffer.StartAddress = hostVb.gpuVa;
                            d.Triangles.VertexBuffer.StrideInBytes = rawStride;
                            vbResolved = true;
                        } else if (!IsFloat32VertexFormat(g.vertexFormat) &&
                                   (hostVb.gpuVa & 3ull) == 0ull &&
                                   (vbBytes & 3ull) == 0ull &&
                                   (vbBytes / 4ull) <= kMaxSanitizeDispatchElements) {
                            D3D12_GPU_VIRTUAL_ADDRESS alignedVbVa = 0ull;
                            if (dispatchSanitize(
                                    sanitizeVbPso_.Get(), hostVb.gpuVa,
                                    static_cast<uint32_t>(vbBytes / 4ull), 4u, 0u,
                                    vbBytes, alignedVbVa)) {
                                d.Triangles.VertexBuffer.StartAddress = alignedVbVa;
                                d.Triangles.VertexBuffer.StrideInBytes = rawStride;
                                vbResolved = true;
                            }
                        }
                    }
                    if (!vbResolved) {
                        // Raw UMA CPU staging fallback (16-byte aligned; sanitizes float32 positions).
                        if (vbBytes > 64ull * 1024ull * 1024ull) {
                            skipGeometry();
                            continue;
                        }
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
                                cpuStage, stageOff, decodedCount)) {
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
                            (hostIb.gpuVa & (is32 ? 3ull : 1ull)) == 0ull &&
                            triCount <= kMaxSanitizeDispatchElements) {
                            D3D12_GPU_VIRTUAL_ADDRESS clampedIbVa = 0ull;
                            if (dispatchSanitize(
                                    clampIbPso_.Get(), hostIb.gpuVa, triCount, g.vertexCount,
                                    is32 ? 1u : 0u, static_cast<uint64_t>(triCount) * 12ull, clampedIbVa)) {
                                d.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
                                d.Triangles.IndexCount = triCount * 3u;
                                d.Triangles.IndexBuffer = clampedIbVa;
                                ibResolved = true;
                            }
                        }
                        if (!ibResolved) {
                            if (ibBytes > 64ull * 1024ull * 1024ull) {
                                skipGeometry();
                                continue;
                            }
                            std::vector<uint8_t> tmp(static_cast<size_t>(ibBytes));
                            if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                                    g.indexBuffer, tmp.data(), tmp.size())) {
                                skipGeometry();
                                continue;
                            }
                            uint64_t stageOff = 0ull;
                            AppendAligned16(cpuStage, stageOff);
                            const size_t start = cpuStage.size();
                            cpuStage.resize(start + static_cast<size_t>(triCount) * 12u, 0u);
                            uint32_t* dst = reinterpret_cast<uint32_t*>(cpuStage.data() + start);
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

                // 3. Optional Transform3x4 (48 bytes, 16-byte aligned).
                // Snapshot CPU-written transforms into per-command-list cpuStage at build
                // record time so ring-buffer reuse before GPU submission cannot corrupt
                // BLAS transforms. Fall back to GPU buffer resolution when unreadable from
                // CPU or all-zero in CPU memory (e.g. GPU-generated UAV transforms).
                if (g.transform3x4 >= 0x10000ull) {
                    bool xfResolved = false;
                    uint8_t xf[48]{};
                    bool copiedCpuXf = pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                        g.transform3x4, xf, sizeof(xf));
                    if (!copiedCpuXf) {
                        const uint64_t aliasXfVa = TryAliasConsoleVa(g.transform3x4);
                        if (aliasXfVa != 0ull) {
                            copiedCpuXf = pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                                aliasXfVa, xf, sizeof(xf));
                        }
                    }
                    bool hasNonZeroXf = false;
                    if (copiedCpuXf) {
                        for (uint8_t b : xf) {
                            if (b != 0u) {
                                hasNonZeroXf = true;
                                break;
                            }
                        }
                    }
                    if (copiedCpuXf && hasNonZeroXf) {
                        uint64_t stageOff = 0ull;
                        AppendAligned16(cpuStage, stageOff);
                        cpuStage.insert(cpuStage.end(), xf, xf + sizeof(xf));
                        fixups.push_back(StageFixup{geomIdx, StageFixup::Field::Transform, stageOff});
                        xfResolved = true;
                    }
                    if (!xfResolved) {
                        ResolvedHostBuffer hostXf{};
                        if (ResolveConsoleBuffer(device, scList, g.transform3x4, 48ull, hostXf)) {
                            if ((hostXf.gpuVa & 15ull) == 0ull) {
                                d.Triangles.Transform3x4 = hostXf.gpuVa;
                                xfResolved = true;
                            } else if ((hostXf.gpuVa & 3ull) == 0ull) {
                                D3D12_GPU_VIRTUAL_ADDRESS alignedXfVa = 0ull;
                                if (dispatchSanitize(
                                        sanitizeVbPso_.Get(), hostXf.gpuVa, 12u, 4u, 0u,
                                        48ull, alignedXfVa)) {
                                    d.Triangles.Transform3x4 = alignedXfVa;
                                    xfResolved = true;
                                }
                            }
                        }
                    }
                    if (!xfResolved && copiedCpuXf) {
                        uint64_t stageOff = 0ull;
                        AppendAligned16(cpuStage, stageOff);
                        cpuStage.insert(cpuStage.end(), xf, xf + sizeof(xf));
                        fixups.push_back(StageFixup{geomIdx, StageFixup::Field::Transform, stageOff});
                    }
                }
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
                               (aabbBytes / 4ull) <= kMaxSanitizeDispatchElements) {
                        D3D12_GPU_VIRTUAL_ADDRESS alignedAabbVa = 0ull;
                        if (dispatchSanitize(
                                sanitizeVbPso_.Get(), hostAabb.gpuVa,
                                static_cast<uint32_t>(aabbBytes / 4ull), 4u, 0u,
                                aabbBytes, alignedAabbVa)) {
                            d.AABBs.AABBs.StartAddress = alignedAabbVa;
                            aabbResolved = true;
                        }
                    }
                }
                if (!aabbResolved) {
                    if (aabbBytes <= 16ull * 1024ull * 1024ull) {
                        std::vector<uint8_t> tmp(static_cast<size_t>(aabbBytes));
                        if (!pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(g.aabbStart, tmp.data(), tmp.size())) {
                            skipGeometry();
                            continue;
                        }
                        uint64_t stageOff = 0ull;
                        AppendAligned16(cpuStage, stageOff);
                        cpuStage.insert(cpuStage.end(), tmp.begin(), tmp.end());
                        fixups.push_back(StageFixup{hostGeoms.size(), StageFixup::Field::Aabb, stageOff});
                    } else {
                        skipGeometry();
                        continue;
                    }
                }
                hostGeoms.push_back(d);
            }
        }

        if (geomsSkippedHere != 0ull) {
            blasGeomsSkippedCount_.fetch_add(geomsSkippedHere, std::memory_order_relaxed);
        }

        if (hostGeoms.empty()) {
            blasEmptySkipCount_.fetch_add(1ull, std::memory_order_relaxed);
            // Transition any sanitized buffers back to COMMON before returning.
            for (ID3D12Resource* res : sanitizedUavToRead) {
                const D3D12_RESOURCE_BARRIER b = translated_detail::MakeTransitionBarrier(
                    res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                list4->ResourceBarrier(1u, &b);
            }
            return req.isRehydrate ? DXGI_ERROR_NOT_CURRENTLY_AVAILABLE : S_OK;
        }

        if (!cpuStage.empty()) {
            ComPtr<ID3D12Resource> stageBuf = UploadCpuStage(device, scList, cpuStage.data(), cpuStage.size());
            if (!stageBuf) {
                for (ID3D12Resource* res : sanitizedUavToRead) {
                    const D3D12_RESOURCE_BARRIER b = translated_detail::MakeTransitionBarrier(
                        res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                    list4->ResourceBarrier(1u, &b);
                }
                return E_OUTOFMEMORY;
            }
            const D3D12_GPU_VIRTUAL_ADDRESS stageBase = stageBuf->GetGPUVirtualAddress();
            for (const auto& f : fixups) {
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
            const uint64_t srcAliasVa = TryAliasConsoleVa(req.sourceVa);
            std::shared_lock<std::shared_mutex> lock(asMutex_);
            auto it = asMap_.find(req.sourceVa);
            if (it == asMap_.end() && srcAliasVa != 0ull) {
                it = asMap_.find(srcAliasVa);
            }
            if (it != asMap_.end()) {
                const auto& version = it->second.version;
                if (version && !version->isTlas && version->allowUpdate && version->resource &&
                    version->geomCount == static_cast<uint32_t>(hostGeoms.size())) {
                    srcEntry = version;
                }
            }
        }
        const bool doRefit = (srcEntry != nullptr);
        uint32_t effectiveFlags = req.flags;
        if (!doRefit) {
            effectiveFlags &= ~static_cast<uint32_t>(
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE);
        }
        const bool wantCompaction =
            (effectiveFlags & static_cast<uint32_t>(
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION)) != 0u;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.Flags = MaskPcBuildFlags(effectiveFlags, wantCompaction);
        inputs.NumDescs = static_cast<UINT>(hostGeoms.size());
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = hostGeoms.data();

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
        dev5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);

        const auto restoreSanitized = [&]() noexcept {
            for (ID3D12Resource* res : sanitizedUavToRead) {
                const auto b = translated_detail::MakeTransitionBarrier(
                    res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                list4->ResourceBarrier(1u, &b);
            }
        };
        if (prebuild.ResultDataMaxSizeInBytes == 0ull) {
            restoreSanitized();
            return E_INVALIDARG;
        }
        const uint64_t scratchReq = doRefit
            ? (std::max)(prebuild.UpdateScratchDataSizeInBytes, 256ull)
            : (std::max)(prebuild.ScratchDataSizeInBytes, 256ull);
        ComPtr<ID3D12Resource> scratchBuf = LeaseUavBuffer(device, scList, scratchReq, leasedUavBuffers);
        if (!scratchBuf) {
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
            destEntry->consoleVa = req.destVa;
            destEntry->aliasConsoleVa = TryAliasConsoleVa(req.destVa);
            destEntry->sizeBytes = destLease->SizeBytes();
            destEntry->gpuVa = destLease->GpuVa();
            destEntry->resource = destLease->ResourceComPtr();
            destEntry->asLease = std::move(destLease);
            destEntry->isTlas = false;
            destEntry->allowUpdate = (inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) != 0;
            destEntry->allowCompaction = wantCompaction;
            destEntry->geomCount = static_cast<uint32_t>(hostGeoms.size());
        }
        destEntry->lastTouchedFrame = currentFrame_.load(std::memory_order_relaxed);

        if ((srcEntry && srcEntry.Get() != destEntry.Get() && !RetainOnCmdList(scList, srcEntry.Get())) ||
            !RetainOnCmdList(scList, destEntry.Get())) {
            restoreSanitized();
            return E_OUTOFMEMORY;
        }

        const D3D12_RESOURCE_BARRIER scratchToUav = translated_detail::MakeTransitionBarrier(
            scratchBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list4->ResourceBarrier(1u, &scratchToUav);

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
        buildDesc.DestAccelerationStructureData = destEntry->gpuVa;
        buildDesc.Inputs = inputs;
        buildDesc.SourceAccelerationStructureData = doRefit ? srcEntry->gpuVa : 0ull;
        buildDesc.ScratchAccelerationStructureData = scratchBuf->GetGPUVirtualAddress();
        if (compaction && compaction->batch) {
            // An updatable BLAS can receive in-place refits from other recordings.
            // Its full source capacity remains the only safe copy bound here.
            const auto postbuild = CaptureCompactedSize(*compaction, *destEntry.Get());
            list4->BuildRaytracingAccelerationStructure(&buildDesc, 1u, &postbuild);
        } else {
            list4->BuildRaytracingAccelerationStructure(&buildDesc, 0u, nullptr);
        }

        // UAV barrier on AS + transition leased scratch and sanitized buffers back to COMMON.
        std::vector<D3D12_RESOURCE_BARRIER> postBars;
        postBars.reserve(2u + sanitizedUavToRead.size());
        postBars.push_back(translated_detail::MakeUavBarrier(destEntry->resource.Get()));
        postBars.push_back(translated_detail::MakeTransitionBarrier(
            scratchBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON));
        for (ID3D12Resource* res : sanitizedUavToRead) {
            postBars.push_back(translated_detail::MakeTransitionBarrier(
                res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON));
        }
        list4->ResourceBarrier(static_cast<UINT>(postBars.size()), postBars.data());

        EmitPostbuildInfos(device, scList, list4, destEntry->gpuVa, prebuild.ResultDataMaxSizeInBytes, req.postbuild);

        {
            std::unique_lock<std::shared_mutex> lock(asMutex_);
            StoreAsLocked(req.destVa, std::move(destEntry));
        }
        blasGeomsBuiltCount_.fetch_add(static_cast<uint64_t>(hostGeoms.size()), std::memory_order_relaxed);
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
        const OwnedBuildRequest& req,
        bool& boundInternalCs) noexcept
    try
    {
        if (req.destVa == 0ull) return;
        const auto tlasTitle = TlasTitleBinding::Capture(scList->resourceRegistry, req.destVa);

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
            std::vector<BlasLease> pins;
            std::vector<std::pair<uint64_t, D3D12_GPU_VIRTUAL_ADDRESS>> liveBlases;
            std::vector<std::pair<uint64_t, D3D12_GPU_VIRTUAL_ADDRESS>> aliasBlases;
            {
                std::shared_lock<std::shared_mutex> lock(asMutex_);
                liveBlases.reserve(asMap_.size());
                aliasBlases.reserve(asMap_.size());
                pins.reserve(asMap_.size());
                for (const auto& [va, binding] : asMap_) {
                    const auto& entry = binding.version;
                    if (entry && !entry->isTlas && entry->asLease && entry->gpuVa != 0ull) {
                        liveBlases.emplace_back(va, entry->gpuVa);
                        if (entry->aliasConsoleVa != 0ull) {
                            aliasBlases.emplace_back(entry->aliasConsoleVa, entry->gpuVa);
                        }
                        pins.push_back(entry->asLease);
                    }
                }
            }

            if (!pins.empty()) dependencies = std::make_shared<BlasDependencies>(std::move(pins));

            const size_t totalKeys = liveBlases.size() + aliasBlases.size();
            uint32_t tableCap = 64u;
            const size_t minSlots = (std::max)(static_cast<size_t>(64u), totalKeys * 4u + 32u);
            while (static_cast<size_t>(tableCap) < minSlots && tableCap < (1u << 21u)) {
                tableCap <<= 1u;
            }
            tableMask = tableCap - 1u;
            std::vector<uint64_t> tableData(static_cast<size_t>(tableCap) * 2u, 0ull);
            uint64_t tableDrops = 0ull;
            auto insertKey = [&](uint64_t cVa, D3D12_GPU_VIRTUAL_ADDRESS hVa, bool allowOverwrite) noexcept {
                const uint32_t slot = HashConsoleVaCpu(cVa) & tableMask;
                for (uint32_t step = 0u; step < 128u; ++step) {
                    const uint32_t at = (slot + step) & tableMask;
                    const uint64_t existingKey = tableData[static_cast<size_t>(at) * 2u];
                    if (existingKey == 0ull || (allowOverwrite && existingKey == cVa)) {
                        tableData[static_cast<size_t>(at) * 2u + 0u] = cVa;
                        tableData[static_cast<size_t>(at) * 2u + 1u] = hVa;
                        return true;
                    }
                    if (existingKey == cVa) {
                        return true;
                    }
                }
                return false;
            };
            for (const auto& [cVa, hVa] : liveBlases) {
                if (!insertKey(cVa, hVa, /*allowOverwrite=*/true)) {
                    ++tableDrops;
                }
            }
            for (const auto& [aliasVa, hVa] : aliasBlases) {
                if (!insertKey(aliasVa, hVa, /*allowOverwrite=*/false)) {
                    ++tableDrops;
                }
            }
            if (tableDrops != 0ull) {
                tlasRemapTableDropCount_.fetch_add(tableDrops, std::memory_order_relaxed);
            }

            const size_t tableBytes = tableData.size() * sizeof(uint64_t);
            uint64_t newBucket = 0ull;
            ComPtr<ID3D12Resource> newTableBuf = uploadLeasePool_.Acquire(
                device, static_cast<uint64_t>(tableBytes), newBucket);
            if (newTableBuf) {
                D3D12_RANGE noRead{0u, 0u};
                void* mapped = nullptr;
                if (SUCCEEDED(newTableBuf->Map(0u, &noRead, &mapped)) && mapped) {
                    std::memcpy(mapped, tableData.data(), tableBytes);
                    newTableBuf->Unmap(0u, nullptr);
                    tableBuf = newTableBuf;
                    ComPtr<ID3D12Resource> oldCachedBuf;
                    uint64_t oldCachedBucket = 0ull;
                    {
                        std::lock_guard<std::mutex> cacheLock(remapCacheMutex_);
                        if (blasMapVersion_.load(std::memory_order_acquire) == blasVer) {
                            oldCachedBuf = std::move(cachedRemapTableBuf_);
                            oldCachedBucket = cachedRemapTableBucketBytes_;
                            cachedRemapTableBuf_ = newTableBuf;
                            cachedRemapTableBucketBytes_ = newBucket;
                            cachedRemapTableMask_ = tableMask;
                            cachedRemapBlasVersion_.store(blasVer, std::memory_order_release);
                            cachedRemapDependencies_ = dependencies;
                        } else {
                            // BLAS map changed concurrently during rebuild; use once and retire immediately.
                            oldCachedBuf = std::move(newTableBuf);
                            oldCachedBucket = newBucket;
                        }
                    }
                    if (oldCachedBuf) {
                        uploadLeasePool_.TrackInFlight(std::move(oldCachedBuf), oldCachedBucket);
                    }
                } else {
                    uploadLeasePool_.TrackInFlight(std::move(newTableBuf), newBucket);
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
            const uint64_t instBytes = static_cast<uint64_t>(numInstances) * 64ull;
            D3D12_GPU_VIRTUAL_ADDRESS srcInstVa = 0ull;
            ResolvedHostBuffer resolvedInst{};
            if (ResolveConsoleBuffer(device, scList, req.instanceDescsVa, instBytes, resolvedInst)) {
                srcInstVa = resolvedInst.gpuVa;
            } else if (instBytes <= 64ull * 1024ull * 1024ull) {
                std::vector<uint8_t> tmp(static_cast<size_t>(instBytes));
                if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                        req.instanceDescsVa, tmp.data(), tmp.size())) {
                    ComPtr<ID3D12Resource> stageBuf = UploadCpuStage(device, scList, tmp.data(), tmp.size());
                    if (stageBuf) srcInstVa = stageBuf->GetGPUVirtualAddress();
                }
            }

            if (srcInstVa != 0ull) {
                remappedInstBuf = LeaseUavBuffer(device, scList, instBytes, leasedUavBuffers);
                if (remappedInstBuf) {
                    const D3D12_RESOURCE_BARRIER preBars[2]{
                        translated_detail::MakeUavBarrier(nullptr),
                        translated_detail::MakeTransitionBarrier(
                            remappedInstBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    };
                    list4->ResourceBarrier(2u, preBars);

                    const D3D12_GPU_VIRTUAL_ADDRESS alignedSrc = srcInstVa & ~15ull;
                    const uint32_t srcBias = static_cast<uint32_t>(srcInstVa - alignedSrc);
                    const uint32_t params[4]{numInstances, tableMask, srcBias, 0u};
                    list4->SetPipelineState(remapPso_.Get());
                    list4->SetComputeRootSignature(remapRoot_.Get());
                    list4->SetComputeRoot32BitConstants(0u, 4u, params, 0u);
                    list4->SetComputeRootShaderResourceView(1u, alignedSrc);
                    list4->SetComputeRootShaderResourceView(2u, tableBuf->GetGPUVirtualAddress());
                    list4->SetComputeRootUnorderedAccessView(3u, remappedInstBuf->GetGPUVirtualAddress());
                    list4->Dispatch((numInstances + 63u) / 64u, 1u, 1u);
                    boundInternalCs = true;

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
            entry->consoleVa = req.destVa;
            entry->aliasConsoleVa = TryAliasConsoleVa(req.destVa);
            entry->sizeBytes = tlasBucketBytes;
            entry->gpuVa = tlasRes->GetGPUVirtualAddress();
            entry->resource = tlasRes;
            entry->isTlas = true;
            entry->allowUpdate = (inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE) != 0;
            entry->allowCompaction = allowCompaction;
            entry->instanceCount = inputs.NumDescs;
            entry->lastTouchedFrame.store(hwrtActiveFrame_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            if (inputs.NumDescs != 0u) entry->blasDependencies = std::move(dependencies);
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
            StoreAsLocked(req.destVa, std::move(entry), tlasTitle);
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
    ID3D12Device* initFailedDevice_ = nullptr;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12Device5> device5_;
    ComPtr<ID3D12RootSignature> sanitizeRoot_;
    ComPtr<ID3D12PipelineState> clampIbPso_;
    ComPtr<ID3D12PipelineState> sanitizeVbPso_;
    ComPtr<ID3D12RootSignature> remapRoot_;
    ComPtr<ID3D12PipelineState> remapPso_;
    ComPtr<ID3D12Resource> dummyTlas_;
    D3D12_GPU_VIRTUAL_ADDRESS dummyTlasGpuVa_ = 0ull;

    BufferLeasePool uavLeasePool_;
    BufferLeasePool uploadLeasePool_;
    BufferLeasePool tlasLeasePool_;
    pc_compat::memory::AsSlabPool asSlabPool_;

    mutable std::shared_mutex asMutex_;
    std::unordered_map<uint64_t, AsMapBinding> asMap_;
    std::vector<ComPtr<HostAsEntry>> retiredAs_; // TLAS backings awaiting a recycle pass.
    std::atomic<uint64_t> blasMapVersion_{1ull};

    std::mutex remapCacheMutex_;
    ComPtr<ID3D12Resource> cachedRemapTableBuf_;
    uint64_t cachedRemapTableBucketBytes_ = 0ull;
    uint32_t cachedRemapTableMask_ = 0u;
    std::atomic<uint64_t> cachedRemapBlasVersion_{0ull};
    std::shared_ptr<const BlasDependencies> cachedRemapDependencies_;

    std::mutex budgetMutex_;
    uint32_t budgetBuildsThisFrame_ = 0u;
    uint64_t budgetBytesThisFrame_ = 0ull;
    uint32_t budgetRefitsThisFrame_ = 0u;
    std::deque<uint64_t> deferredBlasOrder_;
    std::unordered_map<uint64_t, DeferredBlasEntry> deferredBlasMap_;

    std::atomic<bool> tier11Supported_{false};
    std::atomic<bool> initOk_{false};
    std::atomic<uint64_t> initFailCount_{0ull};
    std::atomic<uint64_t> currentFrame_{1ull};
    std::atomic<uint64_t> hwrtActiveFrame_{1ull};
    std::atomic<uint64_t> lastObservedTlasBuilds_{0ull};
    std::atomic<ULONGLONG> lastHwRtFrameAdvanceMs_{0ull};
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
    std::atomic<uint64_t> deferredBlasPendingCount_{0ull};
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
        ScarlettHwRtManager::Instance().AttachDevice(dev.Get());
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
    if (!xboxCmdList || !desc || !IsHwRtEnabledByEnv()) return;
    XboxBatchedBuildDesc2 batched{};
    if (!FastSehCopyCurrentProcessMemory(&batched.desc, desc, sizeof(batched.desc))) {
        ScarlettCommandList* scList = nullptr;
        ComPtr<ID3D12GraphicsCommandList4> list4;
        if (UnwrapXboxCmdListSeh(xboxCmdList, scList, list4)) {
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

bool IsHwRtEnabledByEnv() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        wchar_t val[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_HW_RT", val, static_cast<DWORD>(std::size(val)));
        return !(len == 1u && val[0] == L'0');
    }();
    return s_enabled;
}

bool IsHwRtRayQueryLiftEnabledByEnv() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        wchar_t val[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_HW_RT_LIFT", val, static_cast<DWORD>(std::size(val)));
        if (len == 1u && val[0] == L'0') return false;
        if (len == 1u && val[0] == L'1') return true;
        return IsHwRtEnabledByEnv();
    }();
    return s_enabled;
}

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
    return IsHwRtEnabledByEnv() && DeviceSupportsHwRtTier11(device);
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
    return ScarlettHwRtManager::Instance().ResolveTlas(device, consoleTlasVa, recording, outGpuVa);
}

void NotifyHwRtFramePresented(uint64_t frameIndex) noexcept
{
    ScarlettHwRtManager::Instance().OnFramePresented(frameIndex);
}

void NotifyHwRtRangeUnmapped(uint64_t consoleVa, uint64_t byteSize) noexcept
{
    ScarlettHwRtManager::Instance().OnRangeUnmapped(consoleVa, byteSize);
}

uint64_t TrimHwRtIdleStaging(uint64_t targetBytes) noexcept
{
    return ScarlettHwRtManager::Instance().TrimIdleStaging(targetBytes);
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
    ID3D12GraphicsCommandList4* list4,
    D3D12_GPU_VIRTUAL_ADDRESS asGpuVa,
    uint64_t resultMaxSize,
    const XboxPostbuildDesc* descs,
    uint32_t numDescs) noexcept
{
    if (!descs || numDescs == 0u) return;
    try {
        std::vector<std::pair<uint64_t, uint32_t>> pairs;
        pairs.reserve(numDescs);
        for (uint32_t i = 0u; i < numDescs; ++i) {
            pairs.emplace_back(descs[i].destBuffer, descs[i].infoType);
        }
        ScarlettHwRtManager::Instance().EmitPostbuildInfos(
            device, static_cast<ScarlettCommandList*>(scarlettCmdList),
            list4, asGpuVa, resultMaxSize, pairs);
    } catch (...) {
    }
}

} // namespace pc_compat::hwrt

extern "C" const pc_compat::hwrt::BoxPcXsHwRtApiV1* __stdcall BoxPcXsHwRtQueryApiV1() noexcept
{
    return &pc_compat::hwrt::kHwRtApiV1;
}
