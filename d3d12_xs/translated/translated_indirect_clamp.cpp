#include "translated_indirect_clamp.h"

#include <d3dcompiler.h>

#include <bit>
#include <cstring>
#include <utility>

namespace pc_compat {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kInternalFlagResetBudget = 1u << 2;
constexpr UINT kInternalFlagWriteCount = 1u << 3;
constexpr UINT kInternalFlagAheadWindow = 1u << 4;
constexpr UINT kInternalFlagClampWideDispatchAxis = 1u << 5;

struct ClampRootConstants {
    UINT kind;
    UINT strideBytes;
    UINT payloadOffsetBytes;
    UINT maxRecords;
    UINT srcArgsOffsetBytes;
    UINT dstArgsOffsetBytes;
    UINT flags;
    UINT countOffsetBytes;
    UINT maxDispatchMeshGroups;
};
static_assert(sizeof(ClampRootConstants) == 9u * sizeof(UINT));

// Clean-room SM 5.1 compute shader for GPU indirect argument validation and clamping.
// Layout:
//   b0: 9x uint32 root constants (ClampRootConstants)
//   t0: srcArgs ByteAddressBuffer (title source argument buffer, read-only)
//   t1: countBuf ByteAddressBuffer (optional count buffer or 4B dummy buffer)
//   u0: dstArgs RWByteAddressBuffer (device-local scratch argument buffer)
//   u1: budget RWByteAddressBuffer (4B per-list saturating work counter)
constexpr char kIndirectClampHlsl[] = R"hlsl(
cbuffer ClampParams : register(b0)
{
    uint g_kind;
    uint g_strideBytes;
    uint g_payloadOffsetBytes;
    uint g_maxRecords;
    uint g_srcArgsOffsetBytes;
    uint g_dstArgsOffsetBytes;
    uint g_flags;
    uint g_countOffsetBytes;
    uint g_maxDispatchMeshGroups;
};

ByteAddressBuffer g_srcArgs : register(t0);
ByteAddressBuffer g_countBuf : register(t1);
RWByteAddressBuffer g_dstArgs : register(u0);
globallycoherent RWByteAddressBuffer g_budget : register(u1);

static const uint kKindDrawInstanced = 0u;
static const uint kKindDrawIndexed = 1u;
static const uint kKindDispatch = 2u;
static const uint kKindDispatchMesh = 3u;

static const uint kFlagHasCountBuffer = 1u;
static const uint kFlagPreserveRemainingAfterPoison = 2u;
static const uint kFlagInternalResetBudget = 4u;
static const uint kFlagInternalWriteCount = 8u;
static const uint kFlagInternalAheadWindow = 16u;
static const uint kFlagInternalClampWideDispatchAxis = 32u;
static const uint kFlagXboxMeshX = 64u;

static const uint kMaxVertsOrIndices = 1u << 23;
static const uint kMaxInstances = 1u << 26;
static const uint kMaxAheadInstances = 1u << 24;
static const uint kPoisonDispatchAxis = 1u << 24;
static const uint kMaxGroupsAxis = 65535u;
static const uint kMaxDispatchGroups = 1u << 20;
static const uint kMaxDispatchMeshGroups = (1u << 22) - 1u;
static const uint kPerListWorkBudget = 1u << 27;
static const uint kSaturatedWork = kPerListWorkBudget + 1u;
static const uint kMaxBudgetCasRetries = 128u;

groupshared uint gs_costs[64];
groupshared uint gs_fits[64];

uint PayloadSizeBytes(uint kind)
{
    uint bytes = 12u;
    if (kind == kKindDrawInstanced) {
        bytes = 16u;
    } else if (kind == kKindDrawIndexed) {
        bytes = 20u;
    }
    return bytes;
}

uint EvaluateRecordWork(
    uint payloadByteOffset,
    out bool outPoison,
    out bool outUseClampedGroups,
    out uint3 outClampedGroups)
{
    outPoison = false;
    outUseClampedGroups = false;
    outClampedGroups = uint3(0u, 0u, 0u);
    uint work = 0u;
    bool isAhead = (g_flags & kFlagInternalAheadWindow) != 0u;
    if (g_kind <= kKindDrawIndexed) {
        uint2 counts = g_srcArgs.Load2(payloadByteOffset);
        uint primCount = counts.x;
        uint instCount = counts.y;
        if (primCount > kMaxVertsOrIndices || instCount > kMaxInstances ||
            (isAhead && (primCount >= kMaxVertsOrIndices || instCount > kMaxAheadInstances))) {
            outPoison = true;
        } else if (primCount != 0u && instCount != 0u) {
            if (primCount > (kPerListWorkBudget / instCount)) {
                outPoison = true;
            } else {
                work = primCount * instCount;
            }
        }
    } else if (g_kind == kKindDispatch) {
        uint3 groups = g_srcArgs.Load3(payloadByteOffset);
        bool clampWide = (g_flags & kFlagInternalClampWideDispatchAxis) != 0u;
        if (clampWide) {
            if (groups.x >= kPoisonDispatchAxis ||
                groups.y >= kPoisonDispatchAxis ||
                groups.z >= kPoisonDispatchAxis) {
                outPoison = true;
            } else if (groups.x != 0u && groups.y != 0u && groups.z != 0u) {
                uint3 eff = min(groups, uint3(kMaxGroupsAxis, kMaxGroupsAxis, kMaxGroupsAxis));
                if (eff.x != groups.x || eff.y != groups.y || eff.z != groups.z) {
                    outUseClampedGroups = true;
                    outClampedGroups = eff;
                }
                if (eff.x > (kMaxDispatchGroups / eff.y)) {
                    outPoison = true;
                } else {
                    uint xy = eff.x * eff.y;
                    if (xy > (kMaxDispatchGroups / eff.z)) {
                        outPoison = true;
                    } else {
                        uint totalGroups = xy * eff.z;
                        uint candidateWork = totalGroups * 64u;
                        if (candidateWork > kPerListWorkBudget) {
                            outPoison = true;
                        } else {
                            work = candidateWork;
                        }
                    }
                }
            }
        } else if (groups.x > kMaxGroupsAxis ||
                   groups.y > kMaxGroupsAxis ||
                   groups.z > kMaxGroupsAxis) {
            outPoison = true;
        } else if (groups.x != 0u && groups.y != 0u && groups.z != 0u) {
            if (groups.x > (kMaxDispatchGroups / groups.y)) {
                outPoison = true;
            } else {
                uint xy = groups.x * groups.y;
                if (xy > (kMaxDispatchGroups / groups.z)) {
                    outPoison = true;
                } else {
                    uint totalGroups = xy * groups.z;
                    uint candidateWork = totalGroups * 64u;
                    if (candidateWork > kPerListWorkBudget) {
                        outPoison = true;
                    } else {
                        work = candidateWork;
                    }
                }
            }
        }
    } else if ((g_flags & kFlagXboxMeshX) != 0u) {
        // GDKX DispatchMeshX carries X followed by reserved/payload fields.
        uint groupCountX = g_srcArgs.Load(payloadByteOffset);
        if (groupCountX > kMaxGroupsAxis ||
            (g_maxDispatchMeshGroups != 0u && groupCountX > g_maxDispatchMeshGroups)) {
            outPoison = true;
        } else if (groupCountX != 0u) {
            outUseClampedGroups = true;
            outClampedGroups = uint3(groupCountX, 1u, 1u);
            work = groupCountX * 128u;
        }
    } else {
        uint meshLimit = (g_maxDispatchMeshGroups != 0u && g_maxDispatchMeshGroups < kMaxDispatchMeshGroups)
            ? g_maxDispatchMeshGroups
            : kMaxDispatchMeshGroups;
        uint3 groups = g_srcArgs.Load3(payloadByteOffset);
        if (groups.x > kMaxGroupsAxis ||
                   groups.y > kMaxGroupsAxis ||
                   groups.z > kMaxGroupsAxis) {
            outPoison = true;
        } else if (groups.x != 0u && groups.y != 0u && groups.z != 0u) {
            if (g_maxDispatchMeshGroups != 0u) {
                if (groups.x == kMaxGroupsAxis &&
                    groups.y == kMaxGroupsAxis &&
                    groups.z == kMaxGroupsAxis) {
                    outPoison = true;
                } else if (groups.x > meshLimit) {
                    outPoison = true;
                } else {
                    uint effY = groups.y;
                    uint effZ = groups.z;
                    if (effY > 1u || effZ > 1u) {
                        if (groups.x > (meshLimit / effY) ||
                            (groups.x * effY) > (meshLimit / effZ)) {
                            effY = 1u;
                            effZ = 1u;
                            outUseClampedGroups = true;
                            outClampedGroups = uint3(groups.x, 1u, 1u);
                        }
                    }
                    uint totalGroups = groups.x * effY * effZ;
                    uint candidateWork = totalGroups * 128u;
                    if (candidateWork > kPerListWorkBudget) {
                        if (effY > 1u || effZ > 1u) {
                            effY = 1u;
                            effZ = 1u;
                            outUseClampedGroups = true;
                            outClampedGroups = uint3(groups.x, 1u, 1u);
                            totalGroups = groups.x;
                            candidateWork = totalGroups * 128u;
                        }
                        if (candidateWork > kPerListWorkBudget) {
                            outPoison = true;
                        } else {
                            work = candidateWork;
                        }
                    } else {
                        work = candidateWork;
                    }
                }
            } else {
                if (groups.x > (meshLimit / groups.y)) {
                    outPoison = true;
                } else {
                    uint xy = groups.x * groups.y;
                    if (xy > (meshLimit / groups.z)) {
                        outPoison = true;
                    } else {
                        uint totalGroups = xy * groups.z;
                        uint candidateWork = totalGroups * 128u;
                        if (candidateWork > kPerListWorkBudget) {
                            outPoison = true;
                        } else {
                            work = candidateWork;
                        }
                    }
                }
            }
        }
    }
    return work;
}

[numthreads(64, 1, 1)]
void Main(uint lane : SV_GroupIndex, uint3 dispatchId : SV_DispatchThreadID)
{
    if ((g_flags & kFlagInternalResetBudget) != 0u) {
        if (lane == 0u) {
            g_budget.Store(0u, 0u);
        }
        return;
    }

    uint activeCount = g_maxRecords;
    if ((g_flags & kFlagHasCountBuffer) != 0u) {
        activeCount = min(activeCount, g_countBuf.Load(g_countOffsetBytes));
    }

    uint record = dispatchId.x;
    if (record == 0u && (g_flags & kFlagInternalWriteCount) != 0u) {
        g_dstArgs.Store(g_dstArgsOffsetBytes + g_maxRecords * g_strideBytes, activeCount);
    }
    bool inActiveRange = (record < activeCount);
    uint srcBase = 0u;
    uint work = 0u;
    bool isPoison = false;
    bool useClampedGroups = false;
    uint3 clampedGroups = uint3(0u, 0u, 0u);
    if (inActiveRange) {
        srcBase = g_srcArgsOffsetBytes + record * g_strideBytes;
        work = EvaluateRecordWork(
            srcBase + g_payloadOffsetBytes,
            isPoison,
            useClampedGroups,
            clampedGroups);
    }

    bool preserveAfterPoison = (g_flags & kFlagPreserveRemainingAfterPoison) != 0u;
    uint laneCharge = work;
    if (isPoison) {
        laneCharge = preserveAfterPoison ? 0u : kSaturatedWork;
    }

    gs_costs[lane] = laneCharge;
    gs_fits[lane] = 0u;
    GroupMemoryBarrierWithGroupSync();

    // Lane 0 reserves exact fitting work from the per-list counter without uint32 wraparound.
    // When preserveAfterPoison is set, an individual oversized record is skipped with zero
    // budget charge instead of saturating the list budget and zeroing later valid records.
    uint groupFirst = dispatchId.x - lane;
    uint groupActive = (activeCount > groupFirst) ? min(64u, activeCount - groupFirst) : 0u;
    if (lane == 0u && groupActive > 0u) {
        uint seen = 0u;
        g_budget.InterlockedOr(0u, 0u, seen);
        uint committedStart = kPerListWorkBudget;
        bool committed = false;
        [allow_uav_condition]
        for (uint iter = 0u; iter < kMaxBudgetCasRetries; ++iter) {
            uint next = seen;
            for (uint j = 0u; j < groupActive; ++j) {
                uint c = gs_costs[j];
                if (c == 0u) {
                    continue;
                }
                if (next >= kPerListWorkBudget) {
                    break;
                }
                uint rem = kPerListWorkBudget - next;
                if (c > rem) {
                    if (!preserveAfterPoison) {
                        next = kPerListWorkBudget;
                        break;
                    }
                } else {
                    next += c;
                }
            }
            if (next == seen) {
                committedStart = seen;
                committed = true;
                break;
            }
            uint prior = 0u;
            g_budget.InterlockedCompareExchange(0u, seen, next, prior);
            if (prior == seen) {
                committedStart = seen;
                committed = true;
                break;
            }
            seen = prior;
        }
        if (committed) {
            uint at = committedStart;
            for (uint k = 0u; k < groupActive; ++k) {
                uint c = gs_costs[k];
                if (c == 0u || at >= kPerListWorkBudget) {
                    gs_fits[k] = 0u;
                } else if (c <= (kPerListWorkBudget - at)) {
                    at += c;
                    gs_fits[k] = 1u;
                } else {
                    gs_fits[k] = 0u;
                    if (!preserveAfterPoison) {
                        at = kPerListWorkBudget;
                    }
                }
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (record >= g_maxRecords) {
        return;
    }

    uint dstBase = g_dstArgsOffsetBytes + record * g_strideBytes;
    if (!inActiveRange) {
        for (uint offset = 0u; offset < g_strideBytes; offset += 4u) {
            g_dstArgs.Store(dstBase + offset, 0u);
        }
        return;
    }

    bool keepPayload = (!isPoison) && (work != 0u) && (gs_fits[lane] != 0u);
    uint payloadEnd = g_payloadOffsetBytes + PayloadSizeBytes(g_kind);
    for (uint offset = 0u; offset < g_strideBytes; offset += 4u) {
        bool inPayload = (offset >= g_payloadOffsetBytes) && (offset < payloadEnd);
        uint value = (inPayload && !keepPayload) ? 0u : g_srcArgs.Load(srcBase + offset);
        if (inPayload && keepPayload && useClampedGroups) {
            uint rel = offset - g_payloadOffsetBytes;
            if (rel == 0u) {
                value = clampedGroups.x;
            } else if (rel == 4u) {
                value = clampedGroups.y;
            } else if (rel == 8u) {
                value = clampedGroups.z;
            }
        }
        g_dstArgs.Store(dstBase + offset, value);
    }
}
)hlsl";

HRESULT LoadPinnedSystem32Module(
    const wchar_t* suffix,
    size_t suffixCharsWithNull,
    HMODULE& outModule) noexcept
{
    outModule = nullptr;
    wchar_t path[MAX_PATH]{};
    const UINT dirLen = GetSystemDirectoryW(path, MAX_PATH);
    if (dirLen == 0u || dirLen + suffixCharsWithNull > MAX_PATH) {
        return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
    }
    std::memcpy(path + dirLen, suffix, suffixCharsWithNull * sizeof(wchar_t));
    HMODULE loaded = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(loaded),
            &pinned)) {
        const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        FreeLibrary(loaded);
        return hr;
    }
    FreeLibrary(loaded);
    outModule = pinned;
    return S_OK;
}

struct SystemCompilerProc {
    HRESULT status = E_FAIL;
    decltype(&D3DCompile) compile = nullptr;
};

const SystemCompilerProc& GetSystemD3DCompiler() noexcept
{
    static const SystemCompilerProc kProc = []() noexcept -> SystemCompilerProc {
        SystemCompilerProc proc{};
        constexpr wchar_t kSuffix[] = L"\\d3dcompiler_47.dll";
        HMODULE mod = nullptr;
        proc.status = LoadPinnedSystem32Module(kSuffix, ARRAYSIZE(kSuffix), mod);
        if (FAILED(proc.status)) {
            return proc;
        }
        proc.compile = std::bit_cast<decltype(&D3DCompile)>(GetProcAddress(mod, "D3DCompile"));
        proc.status = proc.compile ? S_OK : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        return proc;
    }();
    return kProc;
}

struct SystemD3D12SerializeProc {
    HRESULT status = E_FAIL;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeV1 = nullptr;
};

const SystemD3D12SerializeProc& GetSystemD3D12Serialize() noexcept
{
    static const SystemD3D12SerializeProc kProc = []() noexcept -> SystemD3D12SerializeProc {
        SystemD3D12SerializeProc proc{};
        constexpr wchar_t kSuffix[] = L"\\d3d12.dll";
        HMODULE mod = nullptr;
        proc.status = LoadPinnedSystem32Module(kSuffix, ARRAYSIZE(kSuffix), mod);
        if (FAILED(proc.status)) {
            return proc;
        }
        proc.serializeV1 = std::bit_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
            GetProcAddress(mod, "D3D12SerializeRootSignature"));
        proc.status = proc.serializeV1 ? S_OK : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        return proc;
    }();
    return kProc;
}

HRESULT CreateDefaultBuffer(
    ID3D12Device* device,
    UINT64 bytes,
    bool allowUav,
    ComPtr<ID3D12Resource>& out) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = allowUav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

    // Buffers are always created in COMMON state per D3D12 rules (avoids Debug Layer #1328).
    return device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(out.ReleaseAndGetAddressOf()));
}

D3D12_RESOURCE_BARRIER MakeTransitionBarrier(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

D3D12_RESOURCE_BARRIER MakeUavBarrier(ID3D12Resource* resource) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    return barrier;
}

void TransitionResource(
    ID3D12GraphicsCommandList* list,
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept
{
    if (before == after) {
        return;
    }
    const D3D12_RESOURCE_BARRIER barrier = MakeTransitionBarrier(resource, before, after);
    list->ResourceBarrier(1u, &barrier);
}

bool CoversBufferRange(
    ID3D12Resource* resource,
    UINT64 offset,
    UINT64 size,
    bool requireSrvReadable,
    bool* outAllowUav = nullptr) noexcept
{
    if (outAllowUav) {
        *outAllowUav = false;
    }
    if (!resource) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    bool isCpuUploadOrReadback = false;
    if (requireSrvReadable) {
        if ((desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heapProps{};
        if (SUCCEEDED(resource->GetHeapProperties(&heapProps, nullptr))) {
            if (heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
                return false;
            }
            if (heapProps.Type == D3D12_HEAP_TYPE_UPLOAD) {
                isCpuUploadOrReadback = true;
            }
        }
    }
    if (!resource->GetGPUVirtualAddress()) {
        return false;
    }
    if (outAllowUav && !isCpuUploadOrReadback &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        *outAllowUav = true;
    }
    return offset <= desc.Width && size <= (desc.Width - offset);
}

bool SplitBufferOffsetForRawView(
    UINT64 byteOffset,
    UINT64 accessBytes,
    UINT64& outBaseShift,
    UINT& outRelativeOffset) noexcept
{
    if (accessBytes > 0xFFFFFFFFull) {
        return false;
    }
    if (byteOffset <= (0xFFFFFFFFull - accessBytes)) {
        outBaseShift = 0ull;
        outRelativeOffset = static_cast<UINT>(byteOffset);
        return true;
    }
    // Shift the root SRV/UAV GPU VA by a 256-byte-aligned base so the shader's
    // 32-bit ByteAddressBuffer byte offset never overflows even on >4 GiB buffers.
    const UINT64 baseShift = byteOffset & ~255ull;
    const UINT64 relative = byteOffset - baseShift;
    if (relative > (0xFFFFFFFFull - accessBytes)) {
        return false;
    }
    outBaseShift = baseShift;
    outRelativeOffset = static_cast<UINT>(relative);
    return true;
}

} // namespace

bool ScarlettIndirectClampPass::ListScratch::HasInFlightExternalReferences() const noexcept
{
    auto hasExternalRef = [](ID3D12Resource* res) noexcept -> bool {
        if (!res) {
            return false;
        }
        const ULONG refsAfterAdd = res->AddRef();
        res->Release();
        // refsAfterAdd == 2 means only this ComPtr holds a reference.
        return refsAfterAdd > 2u;
    };
    return hasExternalRef(arguments_.Get()) || hasExternalRef(budget_.Get());
}

bool ScarlettIndirectClampPass::ListScratch::TryReserveRange(
    UINT byteCount,
    UINT64& outDstOffsetBytes) noexcept
{
    if (!arguments_ || (byteCount & 3u) != 0u) {
        return false;
    }
    if (byteCount > capacityBytes_ || cursorBytes_ > (capacityBytes_ - byteCount)) {
        return false;
    }
    outDstOffsetBytes = static_cast<UINT64>(cursorBytes_);
    cursorBytes_ += byteCount;
    return true;
}

void ScarlettIndirectClampPass::ListScratch::InvalidateWindowCache() noexcept
{
    cachedWindows_ = {};
    nextWindowSlot_ = 0u;
    lastSingleSource_ = nullptr;
    lastSingleOffsetBytes_ = 0ull;
    lastSingleNextOffsetBytes_ = 0ull;
    lastSingleEpoch_ = 0ull;
    lastSingleStrideBytes_ = 0u;
    lastSingleStepBytes_ = 0u;
    lastSinglePayloadOffsetBytes_ = 0u;
    lastSingleFlags_ = 0u;
    lastSingleMeshCap_ = 0u;
    sequentialStreak_ = 0u;
    lastSingleKind_ = IndirectArgumentKind::DrawIndexed;
    hasLastSingle_ = false;
}

void ScarlettIndirectClampPass::ListScratch::InvalidateCachedWindowsForSource(
    ID3D12Resource* source) noexcept
{
    if (!source) {
        return;
    }
    for (auto& w : cachedWindows_) {
        if (w.valid && w.source == source) {
            w.valid = false;
        }
    }
    if (hasLastSingle_ && lastSingleSource_ == source) {
        hasLastSingle_ = false;
        sequentialStreak_ = 0u;
    }
}

void ScarlettIndirectClampPass::ListScratch::InvalidateOverlappingWindows(
    UINT64 dstOffsetBytes,
    UINT64 byteLength) noexcept
{
    if (byteLength == 0ull) {
        return;
    }
    const UINT64 writeEnd = (dstOffsetBytes <= UINT64_MAX - byteLength)
        ? (dstOffsetBytes + byteLength)
        : UINT64_MAX;
    for (auto& w : cachedWindows_) {
        if (!w.valid || w.recordCount == 0u || w.strideBytes == 0u) {
            continue;
        }
        const UINT step = (w.stepBytes >= w.strideBytes) ? w.stepBytes : w.strideBytes;
        const UINT64 wBytes = static_cast<UINT64>(w.recordCount) * step;
        const UINT64 wStart = w.dstOffsetBytes;
        const UINT64 wEnd = (wStart <= UINT64_MAX - wBytes) ? (wStart + wBytes) : UINT64_MAX;
        if (dstOffsetBytes < wEnd && wStart < writeEnd) {
            w.valid = false;
        }
    }
}

bool ScarlettIndirectClampPass::ListScratch::TryLookupCachedWindow(
    ID3D12Resource* source,
    UINT64 srcOffsetBytes,
    IndirectArgumentKind kind,
    UINT strideBytes,
    UINT payloadOffsetBytes,
    UINT flags,
    UINT maxDispatchMeshGroups,
    UINT64 epoch,
    UINT64& outDstOffsetBytes) const noexcept
{
    outDstOffsetBytes = 0ull;
    if (!source ||
        !IsValid() ||
        !budgetReady_ ||
        argumentState_ != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        strideBytes == 0u) {
        return false;
    }
    for (const auto& w : cachedWindows_) {
        if (!w.valid ||
            w.source != source ||
            w.kind != kind ||
            w.strideBytes != strideBytes ||
            w.payloadOffsetBytes != payloadOffsetBytes ||
            w.flags != flags ||
            w.maxDispatchMeshGroups != maxDispatchMeshGroups ||
            w.epoch != epoch ||
            w.recordCount == 0u ||
            srcOffsetBytes < w.srcOffsetBytes) {
            continue;
        }
        const UINT64 delta = srcOffsetBytes - w.srcOffsetBytes;
        const UINT step = (w.stepBytes >= w.strideBytes) ? w.stepBytes : w.strideBytes;
        const UINT64 windowBytes = static_cast<UINT64>(w.recordCount) * step;
        if (delta < windowBytes && (delta % step) == 0ull) {
            outDstOffsetBytes = w.dstOffsetBytes + delta;
            return true;
        }
    }
    return false;
}

UINT ScarlettIndirectClampPass::ListScratch::RecommendSingleRecordWindow(
    ID3D12Resource* source,
    UINT64 srcOffsetBytes,
    IndirectArgumentKind kind,
    UINT strideBytes,
    UINT payloadOffsetBytes,
    UINT flags,
    UINT maxDispatchMeshGroups,
    UINT64 epoch,
    UINT maxAvailableRecords,
    UINT* outStepBytes) noexcept
{
    if (outStepBytes) {
        *outStepBytes = strideBytes;
    }
    if (!source || strideBytes == 0u || maxAvailableRecords == 0u) {
        return 1u;
    }
    bool isSequential = false;
    UINT detectedStep = strideBytes;
    if (hasLastSingle_ &&
        lastSingleSource_ == source &&
        lastSingleKind_ == kind &&
        lastSingleStrideBytes_ == strideBytes &&
        lastSinglePayloadOffsetBytes_ == payloadOffsetBytes &&
        lastSingleFlags_ == flags &&
        lastSingleMeshCap_ == maxDispatchMeshGroups &&
        lastSingleEpoch_ == epoch) {
        const UINT prevStep =
            (lastSingleStepBytes_ >= strideBytes && (lastSingleStepBytes_ & 3u) == 0u)
                ? lastSingleStepBytes_
                : strideBytes;
        if (srcOffsetBytes == lastSingleNextOffsetBytes_) {
            isSequential = true;
            detectedStep = prevStep;
        } else if (srcOffsetBytes > lastSingleOffsetBytes_) {
            const UINT64 step = srcOffsetBytes - lastSingleOffsetBytes_;
            const UINT64 maxStep = static_cast<UINT64>(strideBytes) * 4ull;
            if (outStepBytes &&
                step >= strideBytes && step <= 256ull && (step & 3ull) == 0ull &&
                (sequentialStreak_ <= 1u || step == prevStep)) {
                isSequential = true;
                detectedStep = static_cast<UINT>(step);
            } else if (step <= maxStep && (step % strideBytes) == 0ull) {
                isSequential = true;
                detectedStep = strideBytes;
            }
        }
    }
    sequentialStreak_ = isSequential
        ? ((sequentialStreak_ < 64u) ? (sequentialStreak_ + 1u) : 64u)
        : 1u;
    lastSingleSource_ = source;
    lastSingleOffsetBytes_ = srcOffsetBytes;
    lastSingleNextOffsetBytes_ = (srcOffsetBytes <= UINT64_MAX - detectedStep)
        ? (srcOffsetBytes + detectedStep)
        : UINT64_MAX;
    lastSingleEpoch_ = epoch;
    lastSingleStrideBytes_ = strideBytes;
    lastSingleStepBytes_ = detectedStep;
    lastSinglePayloadOffsetBytes_ = payloadOffsetBytes;
    lastSingleFlags_ = flags;
    lastSingleMeshCap_ = maxDispatchMeshGroups;
    lastSingleKind_ = kind;
    hasLastSingle_ = true;

    if (outStepBytes) {
        *outStepBytes = detectedStep;
    }
    if (maxAvailableRecords <= 1u || sequentialStreak_ <= 1u) {
        return 1u;
    }
    const UINT target = (sequentialStreak_ == 2u) ? 64u : 128u;
    return (target < maxAvailableRecords) ? target : maxAvailableRecords;
}

void ScarlettIndirectClampPass::ListScratch::RecordCachedWindow(
    ID3D12Resource* source,
    UINT64 srcOffsetBytes,
    UINT64 dstOffsetBytes,
    UINT recordCount,
    IndirectArgumentKind kind,
    UINT strideBytes,
    UINT payloadOffsetBytes,
    UINT flags,
    UINT maxDispatchMeshGroups,
    UINT64 epoch,
    UINT stepBytes) noexcept
{
    if (!source || recordCount == 0u || strideBytes == 0u) {
        return;
    }
    const UINT effectiveStep =
        (stepBytes >= strideBytes && (stepBytes & 3u) == 0u) ? stepBytes : strideBytes;
    const UINT64 spanBytes = static_cast<UINT64>(recordCount) * effectiveStep;
    if (hasLastSingle_ &&
        lastSingleSource_ == source &&
        lastSingleKind_ == kind &&
        lastSingleStrideBytes_ == strideBytes &&
        lastSinglePayloadOffsetBytes_ == payloadOffsetBytes &&
        lastSingleFlags_ == flags &&
        lastSingleMeshCap_ == maxDispatchMeshGroups &&
        lastSingleOffsetBytes_ == srcOffsetBytes) {
        lastSingleEpoch_ = epoch;
        lastSingleStepBytes_ = effectiveStep;
        lastSingleNextOffsetBytes_ = (srcOffsetBytes <= UINT64_MAX - spanBytes)
            ? (srcOffsetBytes + spanBytes)
            : UINT64_MAX;
    }
    if (recordCount <= 1u) {
        return;
    }
    size_t slot = kMaxCachedWindows;
    for (size_t i = 0u; i < kMaxCachedWindows; ++i) {
        if (cachedWindows_[i].valid &&
            cachedWindows_[i].source == source &&
            cachedWindows_[i].kind == kind &&
            cachedWindows_[i].strideBytes == strideBytes &&
            cachedWindows_[i].payloadOffsetBytes == payloadOffsetBytes &&
            cachedWindows_[i].flags == flags &&
            cachedWindows_[i].maxDispatchMeshGroups == maxDispatchMeshGroups) {
            slot = i;
            break;
        }
    }
    if (slot == kMaxCachedWindows) {
        for (size_t i = 0u; i < kMaxCachedWindows; ++i) {
            if (!cachedWindows_[i].valid) {
                slot = i;
                break;
            }
        }
    }
    if (slot == kMaxCachedWindows) {
        slot = nextWindowSlot_ % kMaxCachedWindows;
        nextWindowSlot_ = (slot + 1u) % kMaxCachedWindows;
    }
    cachedWindows_[slot] = CachedWindow{
        source,
        srcOffsetBytes,
        dstOffsetBytes,
        epoch,
        recordCount,
        strideBytes,
        effectiveStep,
        payloadOffsetBytes,
        flags,
        maxDispatchMeshGroups,
        kind,
        true
    };
}

ScarlettIndirectClampPass::ScarlettIndirectClampPass(ID3D12Device* device) noexcept
    : device_(device)
{
}

HRESULT ScarlettIndirectClampPass::PrewarmPipeline() noexcept
{
    return EnsurePipeline();
}

HRESULT ScarlettIndirectClampPass::EnsurePipeline() noexcept
{
    if (pipelineReady_.load(std::memory_order_acquire)) {
        return S_OK;
    }
    const std::lock_guard lock(pipelineMutex_);
    if (pipeline_) {
        return S_OK;
    }
    if (!device_) {
        return E_POINTER;
    }

    const auto& compiler = GetSystemD3DCompiler();
    if (FAILED(compiler.status)) {
        return compiler.status;
    }
    const auto& serializer = GetSystemD3D12Serialize();
    if (FAILED(serializer.status)) {
        return serializer.status;
    }

    ComPtr<ID3DBlob> shader;
    ComPtr<ID3DBlob> errors;
    HRESULT hr = compiler.compile(
        kIndirectClampHlsl,
        sizeof(kIndirectClampHlsl) - 1u,
        "scarlett_indirect_clamp.hlsl",
        nullptr,
        nullptr,
        "Main",
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
        0u,
        shader.GetAddressOf(),
        errors.GetAddressOf());
    if (FAILED(hr)) {
        if (errors && errors->GetBufferPointer()) {
            OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
        }
        return hr;
    }

    D3D12_ROOT_PARAMETER params[5]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0u;
    params[0].Constants.RegisterSpace = 0u;
    params[0].Constants.Num32BitValues = static_cast<UINT>(sizeof(ClampRootConstants) / sizeof(UINT));
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0u;
    params[1].Descriptor.RegisterSpace = 0u;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[2].Descriptor.ShaderRegister = 1u;
    params[2].Descriptor.RegisterSpace = 0u;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[3].Descriptor.ShaderRegister = 0u;
    params[3].Descriptor.RegisterSpace = 0u;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[4].Descriptor.ShaderRegister = 1u;
    params[4].Descriptor.RegisterSpace = 0u;
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 5u;
    rsDesc.pParameters = params;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3DBlob> rootErrors;
    hr = serializer.serializeV1(
        &rsDesc,
        D3D_ROOT_SIGNATURE_VERSION_1,
        rootBlob.GetAddressOf(),
        rootErrors.GetAddressOf());
    if (FAILED(hr)) {
        if (rootErrors && rootErrors->GetBufferPointer()) {
            OutputDebugStringA(static_cast<const char*>(rootErrors->GetBufferPointer()));
        }
        return hr;
    }

    ComPtr<ID3D12RootSignature> root;
    hr = device_->CreateRootSignature(
        0u,
        rootBlob->GetBufferPointer(),
        rootBlob->GetBufferSize(),
        IID_PPV_ARGS(root.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    ComPtr<ID3D12Resource> dummy;
    hr = CreateDefaultBuffer(device_.Get(), 4ull, false, dummy);
    if (FAILED(hr)) {
        return hr;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS.pShaderBytecode = shader->GetBufferPointer();
    psoDesc.CS.BytecodeLength = shader->GetBufferSize();

    ComPtr<ID3D12PipelineState> pipeline;
    hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pipeline.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    root_.Swap(root);
    dummy_.Swap(dummy);
    pipeline_.Swap(pipeline);
    pipelineReady_.store(true, std::memory_order_release);
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::CreateListScratch(
    UINT capacityBytes,
    ListScratch& scratch) noexcept
{
    if (!device_ || scratch.arguments_ || capacityBytes == 0u || (capacityBytes & 3u) != 0u) {
        return E_INVALIDARG;
    }

    ComPtr<ID3D12Resource> args;
    ComPtr<ID3D12Resource> budget;
    HRESULT hr = CreateDefaultBuffer(device_.Get(), capacityBytes, true, args);
    if (FAILED(hr)) {
        return hr;
    }
    hr = CreateDefaultBuffer(device_.Get(), 4ull, true, budget);
    if (FAILED(hr)) {
        return hr;
    }

    static_cast<void>(args->SetName(L"Scarlett indirect argument scratch"));
    static_cast<void>(budget->SetName(L"Scarlett indirect work budget"));
    scratch.arguments_.Swap(args);
    scratch.budget_.Swap(budget);
    scratch.capacityBytes_ = capacityBytes;
    scratch.cursorBytes_ = 0u;
    scratch.recordingGeneration_ = 0ull;
    scratch.retainedGeneration_ = 0ull;
    scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    scratch.budgetState_ = D3D12_RESOURCE_STATE_COMMON;
    scratch.budgetReady_ = false;
    scratch.InvalidateWindowCache();
    return S_OK;
}

void ScarlettIndirectClampPass::SweepCompletedInFlightLocked() noexcept
{
    size_t i = 0u;
    while (i < inFlightPoolCount_) {
        if (!inFlightPool_[i].IsReadyForPool()) {
            const UINT64 fp = inFlightPool_[i].TotalFootprintBytes();
            const size_t lastIdx = inFlightPoolCount_ - 1u;
            if (i != lastIdx) {
                inFlightPool_[i] = std::move(inFlightPool_[lastIdx]);
            }
            inFlightPool_[lastIdx] = ListScratch{};
            inFlightPoolCount_ = lastIdx;
            pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
            continue;
        }
        if (inFlightPool_[i].HasInFlightExternalReferences()) {
            ++i;
            continue;
        }
        ListScratch completed = std::move(inFlightPool_[i]);
        const size_t lastIdx = inFlightPoolCount_ - 1u;
        if (i != lastIdx) {
            inFlightPool_[i] = std::move(inFlightPool_[lastIdx]);
        }
        inFlightPool_[lastIdx] = ListScratch{};
        inFlightPoolCount_ = lastIdx;
        completed.cursorBytes_ = 0u;
        completed.recordingGeneration_ = 0ull;
        completed.retainedGeneration_ = 0ull;
        completed.InvalidateWindowCache();
        if (scratchPoolCount_ < kMaxPooledScratches) {
            scratchPool_[scratchPoolCount_++] = std::move(completed);
        } else {
            const UINT64 fp = completed.TotalFootprintBytes();
            pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
        }
    }
}

HRESULT ScarlettIndirectClampPass::AcquireListScratch(
    UINT minCapacityBytes,
    ListScratch& scratch) noexcept
{
    if (!device_ || scratch.arguments_ || minCapacityBytes == 0u || (minCapacityBytes & 3u) != 0u) {
        return E_INVALIDARG;
    }

    const UINT64 scaledCap = static_cast<UINT64>(minCapacityBytes) * 4ull;
    const UINT64 floorCap = 4ull * 1024ull * 1024ull;
    const UINT64 maxReuseCap64 = (scaledCap > floorCap) ? scaledCap : floorCap;
    const UINT maxReuseCap = (maxReuseCap64 > static_cast<UINT64>(UINT_MAX))
        ? UINT_MAX
        : static_cast<UINT>(maxReuseCap64);

    {
        const std::lock_guard lock(poolMutex_);
        SweepCompletedInFlightLocked();
        size_t bestIdx = SIZE_MAX;
        UINT bestCap = UINT_MAX;
        size_t i = 0u;
        while (i < scratchPoolCount_) {
            if (!scratchPool_[i].IsReadyForPool() ||
                scratchPool_[i].HasInFlightExternalReferences()) {
                ListScratch displaced = std::move(scratchPool_[i]);
                const size_t lastIdx = scratchPoolCount_ - 1u;
                if (i != lastIdx) {
                    scratchPool_[i] = std::move(scratchPool_[lastIdx]);
                }
                scratchPool_[lastIdx] = ListScratch{};
                scratchPoolCount_ = lastIdx;
                if (displaced.IsReadyForPool() && inFlightPoolCount_ < kMaxInFlightScratches) {
                    inFlightPool_[inFlightPoolCount_++] = std::move(displaced);
                } else {
                    const UINT64 fp = displaced.TotalFootprintBytes();
                    pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
                }
                if (bestIdx == lastIdx) {
                    bestIdx = i;
                }
                continue;
            }
            const UINT cap = scratchPool_[i].capacityBytes_;
            if (cap >= minCapacityBytes && cap <= maxReuseCap && cap < bestCap) {
                bestCap = cap;
                bestIdx = i;
            }
            ++i;
        }
        if (bestIdx != SIZE_MAX && bestIdx < scratchPoolCount_) {
            scratch = std::move(scratchPool_[bestIdx]);
            const UINT64 fp = scratch.TotalFootprintBytes();
            pooledBytes_ = (pooledBytes_ >= fp) ? (pooledBytes_ - fp) : 0ull;
            const size_t lastIdx = scratchPoolCount_ - 1u;
            if (bestIdx != lastIdx) {
                scratchPool_[bestIdx] = std::move(scratchPool_[lastIdx]);
            }
            scratchPool_[lastIdx] = ListScratch{};
            scratchPoolCount_ = lastIdx;
            scratch.cursorBytes_ = 0u;
            scratch.recordingGeneration_ = 0ull;
            scratch.retainedGeneration_ = 0ull;
            scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
            scratch.budgetState_ = D3D12_RESOURCE_STATE_COMMON;
            scratch.budgetReady_ = false;
            scratch.InvalidateWindowCache();
            return S_OK;
        }
    }

    return CreateListScratch(minCapacityBytes, scratch);
}

void ScarlettIndirectClampPass::RecycleListScratch(ListScratch&& scratch) noexcept
{
    if (!scratch.IsReadyForPool()) {
        return;
    }

    scratch.cursorBytes_ = 0u;
    scratch.recordingGeneration_ = 0ull;
    scratch.retainedGeneration_ = 0ull;
    scratch.InvalidateWindowCache();
    const UINT64 footprint = scratch.TotalFootprintBytes();
    const std::lock_guard lock(poolMutex_);
    SweepCompletedInFlightLocked();
    if (scratch.HasInFlightExternalReferences()) {
        if (inFlightPoolCount_ < kMaxInFlightScratches &&
            footprint <= kMaxPooledTotalBytes &&
            pooledBytes_ <= kMaxPooledTotalBytes - footprint) {
            inFlightPool_[inFlightPoolCount_++] = std::move(scratch);
            pooledBytes_ += footprint;
        }
        return;
    }
    if (footprint > kMaxPooledTotalBytes) {
        return;
    }
    while (scratchPoolCount_ > 0u && pooledBytes_ > kMaxPooledTotalBytes - footprint) {
        size_t largestIdx = 0u;
        for (size_t i = 1u; i < scratchPoolCount_; ++i) {
            if (scratchPool_[i].capacityBytes_ > scratchPool_[largestIdx].capacityBytes_) {
                largestIdx = i;
            }
        }
        if (scratchPool_[largestIdx].capacityBytes_ <= scratch.capacityBytes_) {
            break;
        }
        const UINT64 evictedFp = scratchPool_[largestIdx].TotalFootprintBytes();
        const size_t lastIdx = scratchPoolCount_ - 1u;
        if (largestIdx != lastIdx) {
            scratchPool_[largestIdx] = std::move(scratchPool_[lastIdx]);
        }
        scratchPool_[lastIdx] = ListScratch{};
        scratchPoolCount_ = lastIdx;
        pooledBytes_ = (pooledBytes_ >= evictedFp) ? (pooledBytes_ - evictedFp) : 0ull;
    }
    if (scratchPoolCount_ < kMaxPooledScratches &&
        pooledBytes_ <= kMaxPooledTotalBytes - footprint) {
        scratchPool_[scratchPoolCount_++] = std::move(scratch);
        pooledBytes_ += footprint;
    }
}

HRESULT ScarlettIndirectClampPass::ResetListBudget(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch) noexcept
{
    if (!list ||
        !scratch.IsValid() ||
        scratch.argumentState_ != D3D12_RESOURCE_STATE_COMMON ||
        scratch.budgetState_ != D3D12_RESOURCE_STATE_COMMON ||
        scratch.budgetReady_) {
        return E_INVALIDARG;
    }

    const HRESULT hr = EnsurePipeline();
    if (FAILED(hr)) {
        return hr;
    }

    // Batch budget and arguments COMMON -> UNORDERED_ACCESS transitions together so the
    // first Record() call on this list needs no scratch transition barrier.
    D3D12_RESOURCE_BARRIER initBarriers[2]{};
    initBarriers[0] = MakeTransitionBarrier(
        scratch.budget_.Get(),
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    initBarriers[1] = MakeTransitionBarrier(
        scratch.arguments_.Get(),
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(2u, initBarriers);
    scratch.budgetState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    ClampRootConstants reset{};
    reset.flags = kInternalFlagResetBudget;

    list->SetPipelineState(pipeline_.Get());
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRoot32BitConstants(0u, static_cast<UINT>(sizeof(ClampRootConstants) / sizeof(UINT)), &reset, 0u);
    list->SetComputeRootShaderResourceView(1u, dummy_->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2u, dummy_->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(3u, scratch.budget_->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(4u, scratch.budget_->GetGPUVirtualAddress());
    list->Dispatch(1u, 1u, 1u);

    const D3D12_RESOURCE_BARRIER uavBarrier = MakeUavBarrier(scratch.budget_.Get());
    list->ResourceBarrier(1u, &uavBarrier);

    scratch.cursorBytes_ = 0u;
    scratch.budgetReady_ = true;
    scratch.InvalidateWindowCache();
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::Record(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    ID3D12Resource* source,
    ID3D12Resource* count,
    const Options& options) noexcept
{
    const UINT kind = static_cast<UINT>(options.kind);
    const bool xboxMeshX = (options.flags & kFlagXboxMeshX) != 0u;
    const UINT payloadBytes = xboxMeshX ? kXboxMeshXArgumentBytes : PayloadSizeBytes(options.kind);
    const bool hasCount = (options.flags & kFlagHasCountBuffer) != 0u;
    constexpr UINT kAllowedFlags = kFlagHasCountBuffer | kFlagPreserveRemainingAfterPoison | kFlagXboxMeshX;

    const bool validArgState =
        scratch.argumentState_ == D3D12_RESOURCE_STATE_COMMON ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!list ||
        !scratch.IsValid() ||
        !scratch.budgetReady_ ||
        scratch.budgetState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
        !validArgState ||
        !pipeline_ || !root_ || !dummy_ ||
        payloadBytes == 0u ||
        (xboxMeshX && options.kind != IndirectArgumentKind::DispatchMesh) ||
        (options.flags & ~kAllowedFlags) != 0u ||
        (options.writeCountToScratch && (!hasCount || options.maxRecords == 0u)) ||
        ((options.strideBytes | options.payloadOffsetBytes) & 3u) != 0u ||
        ((options.srcArgsOffsetBytes | options.dstArgsOffsetBytes | options.countOffsetBytes) & 3ull) != 0ull ||
        options.payloadOffsetBytes > options.strideBytes ||
        payloadBytes > (options.strideBytes - options.payloadOffsetBytes) ||
        options.maxRecords > kMaxRecordsPerCall) {
        return E_INVALIDARG;
    }

    if (options.maxRecords == 0u) {
        if (scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            TransitionResource(
                list,
                scratch.arguments_.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        }
        return S_FALSE;
    }

    const UINT64 recordBytes = static_cast<UINT64>(options.strideBytes) * options.maxRecords;
    const UINT64 scratchBytes = recordBytes + (options.writeCountToScratch ? sizeof(UINT) : 0u);
    auto* const args = scratch.arguments_.Get();
    auto* const budget = scratch.budget_.Get();

    bool srcAllowUav = false;
    bool countAllowUav = false;
    if (source == args ||
        source == budget ||
        !CoversBufferRange(source, options.srcArgsOffsetBytes, recordBytes, true, &srcAllowUav) ||
        !CoversBufferRange(args, options.dstArgsOffsetBytes, scratchBytes, false)) {
        return E_INVALIDARG;
    }
    if (hasCount) {
        if (count == args ||
            count == budget ||
            !CoversBufferRange(count, options.countOffsetBytes, 4ull, true, &countAllowUav)) {
            return E_INVALIDARG;
        }
    }

    UINT64 srcBaseShift = 0ull;
    UINT64 dstBaseShift = 0ull;
    UINT64 countBaseShift = 0ull;
    ClampRootConstants rootConstants{};
    rootConstants.kind = kind;
    rootConstants.strideBytes = options.strideBytes;
    rootConstants.payloadOffsetBytes = options.payloadOffsetBytes;
    rootConstants.maxRecords = options.maxRecords;
    rootConstants.flags = options.flags |
        (options.writeCountToScratch ? kInternalFlagWriteCount : 0u) |
        (options.aheadWindow ? kInternalFlagAheadWindow : 0u) |
        (options.clampWideDispatchAxis ? kInternalFlagClampWideDispatchAxis : 0u);
    rootConstants.maxDispatchMeshGroups = options.maxDispatchMeshGroups;

    if (!SplitBufferOffsetForRawView(
            options.srcArgsOffsetBytes, recordBytes, srcBaseShift, rootConstants.srcArgsOffsetBytes) ||
        !SplitBufferOffsetForRawView(
            options.dstArgsOffsetBytes, scratchBytes, dstBaseShift, rootConstants.dstArgsOffsetBytes)) {
        return E_INVALIDARG;
    }
    if (hasCount) {
        if (!SplitBufferOffsetForRawView(
                options.countOffsetBytes, 4ull, countBaseShift, rootConstants.countOffsetBytes)) {
            return E_INVALIDARG;
        }
    }

    const UINT64 srcGpuVa = source->GetGPUVirtualAddress();
    const UINT64 dstGpuVa = args->GetGPUVirtualAddress();
    const UINT64 budgetGpuVa = budget->GetGPUVirtualAddress();
    const UINT64 countGpuVa = hasCount ? count->GetGPUVirtualAddress() : dummy_->GetGPUVirtualAddress();
    if (((srcGpuVa | dstGpuVa | budgetGpuVa | countGpuVa) & 3ull) != 0ull) {
        return E_INVALIDARG;
    }

    // Batch targeted UAV barriers for UAV-capable source/count buffers with the scratch
    // argument transition in a single ResourceBarrier call, avoiding global pipeline stalls.
    D3D12_RESOURCE_BARRIER preBarriers[3]{};
    UINT preBarrierCount = 0u;
    if (options.syncSourceUavBeforeRead) {
        if (srcAllowUav) {
            preBarriers[preBarrierCount++] = MakeUavBarrier(source);
        }
        if (hasCount && countAllowUav && count != source) {
            preBarriers[preBarrierCount++] = MakeUavBarrier(count);
        }
    }
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        preBarriers[preBarrierCount++] = MakeTransitionBarrier(
            args, scratch.argumentState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (preBarrierCount > 0u) {
        list->ResourceBarrier(preBarrierCount, preBarriers);
    }

    list->SetPipelineState(pipeline_.Get());
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRoot32BitConstants(0u, static_cast<UINT>(sizeof(ClampRootConstants) / sizeof(UINT)), &rootConstants, 0u);
    list->SetComputeRootShaderResourceView(1u, srcGpuVa + srcBaseShift);
    list->SetComputeRootShaderResourceView(
        2u,
        hasCount
            ? (countGpuVa + countBaseShift)
            : dummy_->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(3u, dstGpuVa + dstBaseShift);
    list->SetComputeRootUnorderedAccessView(4u, budgetGpuVa);

    const UINT groupCountX = (options.maxRecords + 63u) / 64u;
    list->Dispatch(groupCountX, 1u, 1u);

    D3D12_RESOURCE_BARRIER postBarriers[2]{};
    postBarriers[0] = MakeUavBarrier(budget);
    postBarriers[1] = MakeTransitionBarrier(
        args,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    list->ResourceBarrier(2u, postBarriers);
    scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    scratch.InvalidateOverlappingWindows(options.dstArgsOffsetBytes, scratchBytes);
    return S_OK;
}

void ScarlettIndirectClampPass::FinalizeListToCommon(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch) noexcept
{
    if (!list || !scratch.NeedsFinalizeToCommon()) {
        return;
    }

    D3D12_RESOURCE_BARRIER barriers[2]{};
    UINT barrierCount = 0u;
    if (scratch.arguments_ && scratch.argumentState_ != D3D12_RESOURCE_STATE_COMMON) {
        barriers[barrierCount++] = MakeTransitionBarrier(
            scratch.arguments_.Get(),
            scratch.argumentState_,
            D3D12_RESOURCE_STATE_COMMON);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    }
    if (scratch.budget_ && scratch.budgetState_ != D3D12_RESOURCE_STATE_COMMON) {
        barriers[barrierCount++] = MakeTransitionBarrier(
            scratch.budget_.Get(),
            scratch.budgetState_,
            D3D12_RESOURCE_STATE_COMMON);
        scratch.budgetState_ = D3D12_RESOURCE_STATE_COMMON;
    }
    if (barrierCount > 0u) {
        list->ResourceBarrier(barrierCount, barriers);
    }

    scratch.cursorBytes_ = 0u;
    scratch.budgetReady_ = false;
    scratch.InvalidateWindowCache();
}

} // namespace pc_compat
