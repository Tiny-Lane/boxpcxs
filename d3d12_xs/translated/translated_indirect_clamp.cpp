#include "translated_indirect_clamp.h"

#include <d3dcompiler.h>

#include <bit>
#include <cstring>
#include <new>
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

struct BatchClampRootConstants {
    UINT jobCount;
    UINT totalRecords;
    UINT headerMode; // 0 = direct root constants (jobs at +0), 1 = live upload header at +0 (jobs at +16)
    UINT pad1;
};
static_assert(sizeof(BatchClampRootConstants) == 4u * sizeof(UINT));

struct LiveBatchTableHeader {
    UINT jobCount;
    UINT totalRecords;
    UINT reserved0;
    UINT reserved1;
};
static_assert(sizeof(LiveBatchTableHeader) == ScarlettIndirectClampPass::kLiveBatchHeaderBytes);

struct BatchJobGpuDesc {
    UINT kind;
    UINT strideBytes;
    UINT payloadOffsetBytes;
    UINT maxRecords;
    UINT srcArgsOffsetBytes;
    UINT dstArgsOffsetBytes;
    UINT flags;
    UINT countOffsetBytes;
    UINT maxDispatchMeshGroups;
    UINT srcSlot;
    UINT countSlot;
    UINT firstGlobalRecord;
};
static_assert(sizeof(BatchJobGpuDesc) == 12u * sizeof(UINT));
static_assert(sizeof(BatchJobGpuDesc) == 48u);
static_assert(sizeof(BatchJobGpuDesc) == ScarlettIndirectClampPass::kLiveBatchJobDescBytes);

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

// Clean-room SM 5.1 single-thread compute shader for maxRecords == 1 clamps and
// ResetListBudget. Shares the exact root signature (b0/t0/t1/u0/u1) with
// kIndirectClampHlsl while avoiding 64-thread launches, groupshared LDS,
// GroupMemoryBarrierWithGroupSync, globallycoherent atomic CAS loops, and
// duplicate source loads for packed 12B/16B/20B indirect records.
constexpr char kIndirectClampSingleHlsl[] = R"hlsl(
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
RWByteAddressBuffer g_budget : register(u1);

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

uint EvaluateSingleDispatchWork(
    uint3 groups,
    out bool outPoison,
    out bool outUseClampedGroups,
    out uint3 outClampedGroups)
{
    outPoison = false;
    outUseClampedGroups = false;
    outClampedGroups = uint3(0u, 0u, 0u);
    uint work = 0u;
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
                    uint candidateWork = (xy * eff.z) * 64u;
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
                uint candidateWork = (xy * groups.z) * 64u;
                if (candidateWork > kPerListWorkBudget) {
                    outPoison = true;
                } else {
                    work = candidateWork;
                }
            }
        }
    }
    return work;
}

uint EvaluateSingleMeshWork(
    uint3 groups,
    out bool outPoison,
    out bool outUseClampedGroups,
    out uint3 outClampedGroups)
{
    outPoison = false;
    outUseClampedGroups = false;
    outClampedGroups = uint3(0u, 0u, 0u);
    uint work = 0u;
    uint meshLimit = (g_maxDispatchMeshGroups != 0u && g_maxDispatchMeshGroups < kMaxDispatchMeshGroups)
        ? g_maxDispatchMeshGroups
        : kMaxDispatchMeshGroups;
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
                    uint candidateWork = (xy * groups.z) * 128u;
                    if (candidateWork > kPerListWorkBudget) {
                        outPoison = true;
                    } else {
                        work = candidateWork;
                    }
                }
            }
        }
    }
    return work;
}

uint EvaluateSingleDrawWork(uint2 counts, out bool outPoison)
{
    outPoison = false;
    uint work = 0u;
    bool isAhead = (g_flags & kFlagInternalAheadWindow) != 0u;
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
    return work;
}

[numthreads(1, 1, 1)]
void Main()
{
    if ((g_flags & kFlagInternalResetBudget) != 0u) {
        g_budget.Store(0u, 0u);
        return;
    }

    uint activeCount = 1u;
    if ((g_flags & kFlagHasCountBuffer) != 0u) {
        activeCount = min(1u, g_countBuf.Load(g_countOffsetBytes));
    }
    uint dstBase = g_dstArgsOffsetBytes;
    if ((g_flags & kFlagInternalWriteCount) != 0u) {
        g_dstArgs.Store(dstBase + g_strideBytes, activeCount);
    }
    if (activeCount == 0u) {
        if (g_strideBytes == 12u) {
            g_dstArgs.Store3(dstBase, uint3(0u, 0u, 0u));
        } else if (g_strideBytes == 16u) {
            g_dstArgs.Store4(dstBase, uint4(0u, 0u, 0u, 0u));
        } else if (g_strideBytes == 20u) {
            g_dstArgs.Store4(dstBase, uint4(0u, 0u, 0u, 0u));
            g_dstArgs.Store(dstBase + 16u, 0u);
        } else {
            for (uint offset = 0u; offset < g_strideBytes; offset += 4u) {
                g_dstArgs.Store(dstBase + offset, 0u);
            }
        }
        return;
    }

    uint srcBase = g_srcArgsOffsetBytes;
    uint payloadBase = srcBase + g_payloadOffsetBytes;
    uint payloadBytes = PayloadSizeBytes(g_kind);
    bool fastPacked = (g_payloadOffsetBytes == 0u) && (g_strideBytes == payloadBytes);

    uint work = 0u;
    bool isPoison = false;
    bool useClampedGroups = false;
    uint3 clampedGroups = uint3(0u, 0u, 0u);
    uint3 cachedGroups = uint3(0u, 0u, 0u);
    uint4 cachedDraw4 = uint4(0u, 0u, 0u, 0u);
    uint cachedWord4 = 0u;

    if (g_kind == kKindDispatch) {
        cachedGroups = g_srcArgs.Load3(payloadBase);
        work = EvaluateSingleDispatchWork(cachedGroups, isPoison, useClampedGroups, clampedGroups);
    } else if (g_kind <= kKindDrawIndexed) {
        if (fastPacked) {
            cachedDraw4 = g_srcArgs.Load4(payloadBase);
            if (g_kind == kKindDrawIndexed) {
                cachedWord4 = g_srcArgs.Load(payloadBase + 16u);
            }
            work = EvaluateSingleDrawWork(cachedDraw4.xy, isPoison);
        } else {
            work = EvaluateSingleDrawWork(g_srcArgs.Load2(payloadBase), isPoison);
        }
    } else if ((g_flags & kFlagXboxMeshX) != 0u) {
        uint groupCountX = g_srcArgs.Load(payloadBase);
        if (groupCountX > kMaxGroupsAxis ||
            (g_maxDispatchMeshGroups != 0u && groupCountX > g_maxDispatchMeshGroups)) {
            isPoison = true;
        } else if (groupCountX != 0u) {
            useClampedGroups = true;
            clampedGroups = uint3(groupCountX, 1u, 1u);
            work = groupCountX * 128u;
        }
    } else {
        cachedGroups = g_srcArgs.Load3(payloadBase);
        work = EvaluateSingleMeshWork(cachedGroups, isPoison, useClampedGroups, clampedGroups);
    }

    bool preserveAfterPoison = (g_flags & kFlagPreserveRemainingAfterPoison) != 0u;
    uint laneCharge = isPoison ? (preserveAfterPoison ? 0u : kSaturatedWork) : work;
    bool fits = false;
    if (laneCharge > 0u) {
        uint cur = g_budget.Load(0u);
        uint next = cur;
        if (cur < kPerListWorkBudget) {
            uint rem = kPerListWorkBudget - cur;
            if (laneCharge <= rem) {
                next = cur + laneCharge;
                fits = true;
            } else if (!preserveAfterPoison) {
                next = kPerListWorkBudget;
            }
        }
        if (next != cur) {
            g_budget.Store(0u, next);
        }
    }

    bool keepPayload = (!isPoison) && (work != 0u) && fits;
    if (fastPacked) {
        if (g_kind == kKindDispatch || g_kind == kKindDispatchMesh) {
            uint3 outGroups = keepPayload
                ? (useClampedGroups ? clampedGroups : cachedGroups)
                : uint3(0u, 0u, 0u);
            g_dstArgs.Store3(dstBase, outGroups);
        } else if (g_kind == kKindDrawInstanced) {
            g_dstArgs.Store4(dstBase, keepPayload ? cachedDraw4 : uint4(0u, 0u, 0u, 0u));
        } else {
            g_dstArgs.Store4(dstBase, keepPayload ? cachedDraw4 : uint4(0u, 0u, 0u, 0u));
            g_dstArgs.Store(dstBase + 16u, keepPayload ? cachedWord4 : 0u);
        }
        return;
    }

    uint payloadEnd = g_payloadOffsetBytes + payloadBytes;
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
// Clean-room SM 5.1 compute shader for bounded multi-job ordered GPU indirect clamping.
// Layout:
//   b0:     4x uint32 root constants (BatchClampRootConstants)
//   t0:     jobTable ByteAddressBuffer (up to 256 x 48B BatchJobGpuDesc records)
//   t1..t8: up to 8 deduplicated source/count ByteAddressBuffers
//   u0:     dstArgs RWByteAddressBuffer (device-local scratch argument buffer)
//   u1:     budget RWByteAddressBuffer (4B per-list saturating work counter)
// Executes in a single 256-thread group to guarantee strict FIFO job and record order
// against the shared per-list work budget with zero inter-group atomic reordering.
constexpr char kIndirectClampBatchHlsl[] = R"hlsl(
cbuffer BatchClampParams : register(b0)
{
    uint g_jobCount;
    uint g_totalRecords;
    uint g_headerMode;
    uint g_pad1;
};

ByteAddressBuffer g_jobTable : register(t0);
ByteAddressBuffer g_in0 : register(t1);
ByteAddressBuffer g_in1 : register(t2);
ByteAddressBuffer g_in2 : register(t3);
ByteAddressBuffer g_in3 : register(t4);
ByteAddressBuffer g_in4 : register(t5);
ByteAddressBuffer g_in5 : register(t6);
ByteAddressBuffer g_in6 : register(t7);
ByteAddressBuffer g_in7 : register(t8);

RWByteAddressBuffer g_dstArgs : register(u0);
globallycoherent RWByteAddressBuffer g_budget : register(u1);

static const uint kKindDrawInstanced = 0u;
static const uint kKindDrawIndexed = 1u;
static const uint kKindDispatch = 2u;
static const uint kKindDispatchMesh = 3u;

static const uint kFlagHasCountBuffer = 1u;
static const uint kFlagPreserveRemainingAfterPoison = 2u;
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

groupshared uint gs_jobEnd[256];
groupshared uint gs_activeCount[256];
groupshared uint gs_costs[256];
groupshared uint gs_preserve[256];
groupshared uint gs_fits[256];
groupshared uint gs_runningBudget;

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

uint LoadInput1(uint slot, uint byteOffset)
{
    [branch]
    switch (slot) {
    case 0u: return g_in0.Load(byteOffset);
    case 1u: return g_in1.Load(byteOffset);
    case 2u: return g_in2.Load(byteOffset);
    case 3u: return g_in3.Load(byteOffset);
    case 4u: return g_in4.Load(byteOffset);
    case 5u: return g_in5.Load(byteOffset);
    case 6u: return g_in6.Load(byteOffset);
    default: return g_in7.Load(byteOffset);
    }
}

uint2 LoadInput2(uint slot, uint byteOffset)
{
    [branch]
    switch (slot) {
    case 0u: return g_in0.Load2(byteOffset);
    case 1u: return g_in1.Load2(byteOffset);
    case 2u: return g_in2.Load2(byteOffset);
    case 3u: return g_in3.Load2(byteOffset);
    case 4u: return g_in4.Load2(byteOffset);
    case 5u: return g_in5.Load2(byteOffset);
    case 6u: return g_in6.Load2(byteOffset);
    default: return g_in7.Load2(byteOffset);
    }
}

uint3 LoadInput3(uint slot, uint byteOffset)
{
    [branch]
    switch (slot) {
    case 0u: return g_in0.Load3(byteOffset);
    case 1u: return g_in1.Load3(byteOffset);
    case 2u: return g_in2.Load3(byteOffset);
    case 3u: return g_in3.Load3(byteOffset);
    case 4u: return g_in4.Load3(byteOffset);
    case 5u: return g_in5.Load3(byteOffset);
    case 6u: return g_in6.Load3(byteOffset);
    default: return g_in7.Load3(byteOffset);
    }
}

uint EvaluateBatchRecordWork(
    uint srcSlot,
    uint kind,
    uint flags,
    uint maxDispatchMeshGroups,
    uint payloadByteOffset,
    out bool outPoison,
    out bool outUseClampedGroups,
    out uint3 outClampedGroups)
{
    outPoison = false;
    outUseClampedGroups = false;
    outClampedGroups = uint3(0u, 0u, 0u);
    uint work = 0u;
    bool isAhead = (flags & kFlagInternalAheadWindow) != 0u;
    if (kind <= kKindDrawIndexed) {
        uint2 counts = LoadInput2(srcSlot, payloadByteOffset);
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
    } else if (kind == kKindDispatch) {
        uint3 groups = LoadInput3(srcSlot, payloadByteOffset);
        bool clampWide = (flags & kFlagInternalClampWideDispatchAxis) != 0u;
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
    } else if ((flags & kFlagXboxMeshX) != 0u) {
        uint groupCountX = LoadInput1(srcSlot, payloadByteOffset);
        if (groupCountX > kMaxGroupsAxis ||
            (maxDispatchMeshGroups != 0u && groupCountX > maxDispatchMeshGroups)) {
            outPoison = true;
        } else if (groupCountX != 0u) {
            outUseClampedGroups = true;
            outClampedGroups = uint3(groupCountX, 1u, 1u);
            work = groupCountX * 128u;
        }
    } else {
        uint meshLimit = (maxDispatchMeshGroups != 0u && maxDispatchMeshGroups < kMaxDispatchMeshGroups)
            ? maxDispatchMeshGroups
            : kMaxDispatchMeshGroups;
        uint3 groups = LoadInput3(srcSlot, payloadByteOffset);
        if (groups.x > kMaxGroupsAxis ||
            groups.y > kMaxGroupsAxis ||
            groups.z > kMaxGroupsAxis) {
            outPoison = true;
        } else if (groups.x != 0u && groups.y != 0u && groups.z != 0u) {
            if (maxDispatchMeshGroups != 0u) {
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

[numthreads(256, 1, 1)]
void Main(uint lane : SV_GroupIndex)
{
    uint jobCount = g_jobCount;
    uint totalRecords = g_totalRecords;
    uint jobTableBase = 0u;
    if (g_headerMode != 0u) {
        uint4 hdr = g_jobTable.Load4(0u);
        jobCount = min(hdr.x, 256u);
        totalRecords = hdr.y;
        jobTableBase = 16u;
    }
    if (jobCount == 0u || totalRecords == 0u) {
        return;
    }

    if (lane < jobCount) {
        uint jobBase = jobTableBase + lane * 48u;
        uint4 w0 = g_jobTable.Load4(jobBase + 0u);
        uint4 w1 = g_jobTable.Load4(jobBase + 16u);
        uint4 w2 = g_jobTable.Load4(jobBase + 32u);
        uint strideBytes = w0.y;
        uint maxRec = w0.w;
        uint dstArgsOff = w1.y;
        uint flags = w1.z;
        uint countOff = w1.w;
        uint countSlot = w2.z;
        uint firstRec = w2.w;
        gs_jobEnd[lane] = firstRec + maxRec;
        uint act = maxRec;
        if ((flags & kFlagHasCountBuffer) != 0u) {
            act = min(act, LoadInput1(countSlot, countOff));
        }
        gs_activeCount[lane] = act;
        if ((flags & kFlagInternalWriteCount) != 0u) {
            g_dstArgs.Store(dstArgsOff + maxRec * strideBytes, act);
        }
    } else {
        gs_jobEnd[lane] = 0xFFFFFFFFu;
        gs_activeCount[lane] = 0u;
    }
    if (lane == 0u) {
        gs_runningBudget = g_budget.Load(0u);
    }
    GroupMemoryBarrierWithGroupSync();

    for (uint base = 0u; base < totalRecords; base += 256u) {
        uint globalRec = base + lane;
        bool hasRec = (globalRec < totalRecords);

        uint kind = 0u;
        uint strideBytes = 0u;
        uint payloadOffsetBytes = 0u;
        uint srcSlot = 0u;
        uint srcBase = 0u;
        uint dstBase = 0u;
        bool inActiveRange = false;
        uint work = 0u;
        bool isPoison = false;
        bool useClampedGroups = false;
        uint3 clampedGroups = uint3(0u, 0u, 0u);
        uint laneCharge = 0u;
        uint lanePreserve = 1u;

        if (hasRec) {
            uint lo = 0u;
            uint hi = jobCount - 1u;
            [unroll]
            for (uint step = 0u; step < 8u; ++step) {
                uint mid = (lo + hi) >> 1u;
                if (globalRec < gs_jobEnd[mid]) {
                    hi = mid;
                } else {
                    lo = mid + 1u;
                }
            }
            uint jobIdx = lo;
            uint jobBase = jobTableBase + jobIdx * 48u;
            uint4 w0 = g_jobTable.Load4(jobBase + 0u);
            uint4 w1 = g_jobTable.Load4(jobBase + 16u);
            uint4 w2 = g_jobTable.Load4(jobBase + 32u);

            kind = w0.x;
            strideBytes = w0.y;
            payloadOffsetBytes = w0.z;
            uint srcArgsOff = w1.x;
            uint dstArgsOff = w1.y;
            uint flags = w1.z;
            uint maxMeshGroups = w2.x;
            srcSlot = w2.y;
            uint firstRec = w2.w;

            uint record = globalRec - firstRec;
            uint activeCount = gs_activeCount[jobIdx];
            inActiveRange = (record < activeCount);
            srcBase = srcArgsOff + record * strideBytes;
            dstBase = dstArgsOff + record * strideBytes;

            bool preserveAfterPoison = (flags & kFlagPreserveRemainingAfterPoison) != 0u;
            lanePreserve = preserveAfterPoison ? 1u : 0u;

            if (inActiveRange) {
                work = EvaluateBatchRecordWork(
                    srcSlot,
                    kind,
                    flags,
                    maxMeshGroups,
                    srcBase + payloadOffsetBytes,
                    isPoison,
                    useClampedGroups,
                    clampedGroups);
                laneCharge = work;
                if (isPoison) {
                    laneCharge = preserveAfterPoison ? 0u : kSaturatedWork;
                }
            }
        }

        gs_costs[lane] = laneCharge;
        gs_preserve[lane] = lanePreserve;
        gs_fits[lane] = 0u;
        GroupMemoryBarrierWithGroupSync();

        if (lane == 0u) {
            uint chunkCount = min(256u, totalRecords - base);
            uint at = gs_runningBudget;
            for (uint k = 0u; k < chunkCount; ++k) {
                uint c = gs_costs[k];
                bool pres = (gs_preserve[k] != 0u);
                if (c == 0u || at >= kPerListWorkBudget) {
                    gs_fits[k] = 0u;
                } else if (c <= (kPerListWorkBudget - at)) {
                    at += c;
                    gs_fits[k] = 1u;
                } else {
                    gs_fits[k] = 0u;
                    if (!pres) {
                        at = kPerListWorkBudget;
                    }
                }
            }
            gs_runningBudget = at;
        }
        GroupMemoryBarrierWithGroupSync();

        if (hasRec) {
            if (!inActiveRange) {
                for (uint offset = 0u; offset < strideBytes; offset += 4u) {
                    g_dstArgs.Store(dstBase + offset, 0u);
                }
            } else {
                bool keepPayload = (!isPoison) && (work != 0u) && (gs_fits[lane] != 0u);
                uint payloadEnd = payloadOffsetBytes + PayloadSizeBytes(kind);
                for (uint offset = 0u; offset < strideBytes; offset += 4u) {
                    bool inPayload = (offset >= payloadOffsetBytes) && (offset < payloadEnd);
                    uint value = (inPayload && !keepPayload) ? 0u : LoadInput1(srcSlot, srcBase + offset);
                    if (inPayload && keepPayload && useClampedGroups) {
                        uint rel = offset - payloadOffsetBytes;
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
        }
        GroupMemoryBarrierWithGroupSync();
    }

    if (lane == 0u) {
        g_budget.Store(0u, gs_runningBudget);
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

HRESULT CreateUploadBuffer(
    ID3D12Device* device,
    UINT64 bytes,
    ComPtr<ID3D12Resource>& out) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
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
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    return device->CreateCommittedResource(
        &heap,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ,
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
    bool* outAllowUav = nullptr,
    UINT64* outGpuVa = nullptr,
    bool* outIsUploadHeap = nullptr) noexcept
{
    if (outAllowUav) {
        *outAllowUav = false;
    }
    if (outGpuVa) {
        *outGpuVa = 0ull;
    }
    if (outIsUploadHeap) {
        *outIsUploadHeap = false;
    }
    if (!resource) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    bool isCpuUpload = false;
    if (requireSrvReadable || outIsUploadHeap) {
        if ((desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
            if (requireSrvReadable) {
                return false;
            }
        }
        D3D12_HEAP_PROPERTIES heapProps{};
        if (SUCCEEDED(resource->GetHeapProperties(&heapProps, nullptr))) {
            if (heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
                if (requireSrvReadable) {
                    return false;
                }
            }
            isCpuUpload = heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
                heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD;
        }
    }
    const UINT64 gpuVa = resource->GetGPUVirtualAddress();
    if (!gpuVa) {
        return false;
    }
    if (outAllowUav && !isCpuUpload &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        *outAllowUav = true;
    }
    if (outGpuVa) {
        *outGpuVa = gpuVa;
    }
    if (outIsUploadHeap) {
        *outIsUploadHeap = isCpuUpload;
    }
    return offset <= desc.Width && size <= (desc.Width - offset);
}

bool CoversBufferRangeFast(
    ID3D12Resource* resource,
    UINT64 offset,
    UINT64 size,
    const ScarlettIndirectClampPass::KnownBufferInfo& known,
    bool* outAllowUav = nullptr,
    UINT64* outGpuVa = nullptr,
    bool* outIsUploadHeap = nullptr) noexcept
{
    if (!known.valid) {
        return CoversBufferRange(resource, offset, size, true, outAllowUav, outGpuVa, outIsUploadHeap);
    }
    if (outAllowUav) {
        *outAllowUav = false;
    }
    if (outGpuVa) {
        *outGpuVa = 0ull;
    }
    if (outIsUploadHeap) {
        *outIsUploadHeap = false;
    }
    if (!resource || !known.gpuVa || (known.gpuVa & 3ull) != 0ull) {
        return false;
    }
    if (offset > known.widthBytes || size > (known.widthBytes - offset)) {
        return false;
    }
    if (outAllowUav) {
        *outAllowUav = !known.isUploadHeap && known.allowUav;
    }
    if (outGpuVa) {
        *outGpuVa = known.gpuVa;
    }
    if (outIsUploadHeap) {
        *outIsUploadHeap = known.isUploadHeap;
    }
    return true;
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

struct ValidatedJobInfo {
    bool hasCount = false;
    bool srcAllowUav = false;
    bool countAllowUav = false;
    bool srcIsUploadHeap = false;
    bool countIsUploadHeap = false;
    UINT64 recordBytes = 0ull;
    UINT64 scratchBytes = 0ull;
    UINT64 srcBaseShift = 0ull;
    UINT64 dstBaseShift = 0ull;
    UINT64 countBaseShift = 0ull;
    UINT srcRelOffset = 0u;
    UINT dstRelOffset = 0u;
    UINT countRelOffset = 0u;
    UINT64 srcGpuVa = 0ull;
    UINT64 countGpuVa = 0ull;
};

bool ValidateOptionsBasic(
    const ScarlettIndirectClampPass::Options& options,
    UINT64& outRecordBytes,
    UINT64& outScratchBytes,
    bool& outHasCount) noexcept
{
    outRecordBytes = 0ull;
    outScratchBytes = 0ull;
    const bool xboxMeshX = (options.flags & ScarlettIndirectClampPass::kFlagXboxMeshX) != 0u;
    const UINT payloadBytes = xboxMeshX
        ? ScarlettIndirectClampPass::kXboxMeshXArgumentBytes
        : ScarlettIndirectClampPass::PayloadSizeBytes(options.kind);
    outHasCount = (options.flags & ScarlettIndirectClampPass::kFlagHasCountBuffer) != 0u;
    constexpr UINT kAllowedFlags =
        ScarlettIndirectClampPass::kFlagHasCountBuffer |
        ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison |
        ScarlettIndirectClampPass::kFlagXboxMeshX;

    if (payloadBytes == 0u ||
        (xboxMeshX && options.kind != IndirectArgumentKind::DispatchMesh) ||
        (options.flags & ~kAllowedFlags) != 0u ||
        (options.writeCountToScratch && (!outHasCount || options.maxRecords == 0u)) ||
        ((options.strideBytes | options.payloadOffsetBytes) & 3u) != 0u ||
        ((options.srcArgsOffsetBytes | options.dstArgsOffsetBytes | options.countOffsetBytes) & 3ull) != 0ull ||
        options.payloadOffsetBytes > options.strideBytes ||
        payloadBytes > (options.strideBytes - options.payloadOffsetBytes) ||
        options.maxRecords > ScarlettIndirectClampPass::kMaxRecordsPerCall) {
        return false;
    }

    if (options.maxRecords == 0u) {
        return true;
    }

    outRecordBytes = static_cast<UINT64>(options.strideBytes) * options.maxRecords;
    const UINT64 extraCount = options.writeCountToScratch ? sizeof(UINT) : 0ull;
    if (outRecordBytes > (UINT64_MAX - extraCount)) {
        return false;
    }
    outScratchBytes = outRecordBytes + extraCount;
    return true;
}

bool ValidateJobAgainstScratch(
    const ScarlettIndirectClampPass::BatchJob& job,
    ID3D12Resource* args,
    UINT64 argsCapacityBytes,
    UINT64 argsGpuVa,
    ID3D12Resource* budget,
    UINT64 budgetGpuVa,
    UINT64 dummyGpuVa,
    bool requireDstBaseZero,
    ValidatedJobInfo& out) noexcept
{
    out = {};
    if (!ValidateOptionsBasic(job.options, out.recordBytes, out.scratchBytes, out.hasCount)) {
        return false;
    }
    if (job.options.maxRecords == 0u) {
        return true;
    }
    if (job.source == args ||
        job.source == budget ||
        !CoversBufferRangeFast(
            job.source, job.options.srcArgsOffsetBytes, out.recordBytes,
            job.options.knownSource, &out.srcAllowUav, &out.srcGpuVa, &out.srcIsUploadHeap) ||
        !args ||
        !argsGpuVa ||
        job.options.dstArgsOffsetBytes > argsCapacityBytes ||
        out.scratchBytes > (argsCapacityBytes - job.options.dstArgsOffsetBytes)) {
        return false;
    }
    if (out.hasCount) {
        if (job.count == args ||
            job.count == budget ||
            !CoversBufferRangeFast(
                job.count, job.options.countOffsetBytes, 4ull,
                job.options.knownCount, &out.countAllowUav, &out.countGpuVa, &out.countIsUploadHeap)) {
            return false;
        }
    } else {
        out.countGpuVa = dummyGpuVa;
    }
    if (!SplitBufferOffsetForRawView(
            job.options.srcArgsOffsetBytes, out.recordBytes, out.srcBaseShift, out.srcRelOffset) ||
        !SplitBufferOffsetForRawView(
            job.options.dstArgsOffsetBytes, out.scratchBytes, out.dstBaseShift, out.dstRelOffset)) {
        return false;
    }
    if (requireDstBaseZero && out.dstBaseShift != 0ull) {
        return false;
    }
    if (out.hasCount) {
        if (!SplitBufferOffsetForRawView(
                job.options.countOffsetBytes, 4ull, out.countBaseShift, out.countRelOffset)) {
            return false;
        }
    }
    if (!out.srcGpuVa || !out.countGpuVa || !budgetGpuVa ||
        ((out.srcGpuVa | argsGpuVa | budgetGpuVa | out.countGpuVa) & 3ull) != 0ull) {
        return false;
    }
    return true;
}

bool RangesOverlap(UINT64 aStart, UINT64 aEnd, UINT64 bStart, UINT64 bEnd) noexcept
{
    return aStart < bEnd && bStart < aEnd;
}

} // namespace

bool ScarlettIndirectClampPass::BoundedJobGroup::CanAppend(const BatchJob& job) const noexcept
{
    if (jobCount_ >= kMaxBatchJobs) {
        return false;
    }
    UINT64 recordBytes = 0ull;
    UINT64 scratchBytes = 0ull;
    bool hasCount = false;
    if (!ValidateOptionsBasic(job.options, recordBytes, scratchBytes, hasCount)) {
        return false;
    }
    if (job.options.maxRecords == 0u) {
        return true;
    }
    if (!job.source || (hasCount && !job.count)) {
        return false;
    }
    if (job.options.maxRecords > kMaxBatchTotalRecords ||
        totalRecords_ > (kMaxBatchTotalRecords - job.options.maxRecords)) {
        return false;
    }
    if (job.options.dstArgsOffsetBytes > (0xFFFFFFFFull - scratchBytes)) {
        return false;
    }
    const UINT64 dstStart = job.options.dstArgsOffsetBytes;
    const UINT64 dstEnd = dstStart + scratchBytes;
    for (UINT i = 0u; i < dstRangeCount_; ++i) {
        if (RangesOverlap(dstStart, dstEnd, dstRanges_[i].start, dstRanges_[i].end)) {
            return false;
        }
    }

    UINT64 srcBaseShift = 0ull;
    UINT srcRel = 0u;
    if (!SplitBufferOffsetForRawView(job.options.srcArgsOffsetBytes, recordBytes, srcBaseShift, srcRel)) {
        return false;
    }
    UINT64 countBaseShift = 0ull;
    UINT countRel = 0u;
    if (hasCount &&
        !SplitBufferOffsetForRawView(job.options.countOffsetBytes, 4ull, countBaseShift, countRel)) {
        return false;
    }

    UINT neededSlots = 0u;
    bool srcFound = false;
    for (UINT i = 0u; i < inputCount_; ++i) {
        if (inputs_[i].resource == job.source && inputs_[i].baseShift == srcBaseShift) {
            srcFound = true;
            break;
        }
    }
    if (!srcFound) {
        ++neededSlots;
    }
    if (hasCount) {
        bool countMatchesSrc = (job.count == job.source && countBaseShift == srcBaseShift);
        if (!countMatchesSrc) {
            bool countFound = false;
            for (UINT i = 0u; i < inputCount_; ++i) {
                if (inputs_[i].resource == job.count && inputs_[i].baseShift == countBaseShift) {
                    countFound = true;
                    break;
                }
            }
            if (!countFound) {
                ++neededSlots;
            }
        }
    }
    return inputCount_ + neededSlots <= kMaxBatchInputBuffers;
}

bool ScarlettIndirectClampPass::BoundedJobGroup::TryAppend(const BatchJob& job) noexcept
{
    if (!CanAppend(job)) {
        return false;
    }
    jobs_[jobCount_++] = job;
    if (job.options.maxRecords == 0u) {
        return true;
    }
    const bool hasCount = (job.options.flags & kFlagHasCountBuffer) != 0u;
    const UINT64 recordBytes = static_cast<UINT64>(job.options.strideBytes) * job.options.maxRecords;
    const UINT64 scratchBytes = recordBytes + (job.options.writeCountToScratch ? sizeof(UINT) : 0ull);
    UINT64 srcBaseShift = 0ull;
    UINT srcRel = 0u;
    (void)SplitBufferOffsetForRawView(job.options.srcArgsOffsetBytes, recordBytes, srcBaseShift, srcRel);
    auto addInput = [this](ID3D12Resource* res, UINT64 shift) noexcept {
        for (UINT i = 0u; i < inputCount_; ++i) {
            if (inputs_[i].resource == res && inputs_[i].baseShift == shift) {
                return;
            }
        }
        inputs_[inputCount_++] = InputKey{res, shift};
    };
    addInput(job.source, srcBaseShift);
    if (hasCount) {
        UINT64 countBaseShift = 0ull;
        UINT countRel = 0u;
        (void)SplitBufferOffsetForRawView(job.options.countOffsetBytes, 4ull, countBaseShift, countRel);
        addInput(job.count, countBaseShift);
    }
    dstRanges_[dstRangeCount_++] = DstRange{
        job.options.dstArgsOffsetBytes,
        job.options.dstArgsOffsetBytes + scratchBytes
    };
    totalRecords_ += job.options.maxRecords;
    return true;
}

void ScarlettIndirectClampPass::BoundedJobGroup::Clear() noexcept
{
    jobCount_ = 0u;
    inputCount_ = 0u;
    dstRangeCount_ = 0u;
    totalRecords_ = 0u;
}

void ScarlettIndirectClampPass::ListScratch::ReleaseBatchJobTableMapping() noexcept
{
    CloseLiveBatch();
    if (batchJobTable_ && batchJobTableMapped_) {
        batchJobTable_->Unmap(0u, nullptr);
        batchJobTableMapped_ = nullptr;
    }
}

ScarlettIndirectClampPass::ListScratch::~ListScratch() noexcept
{
    ReleaseBatchJobTableMapping();
}

ScarlettIndirectClampPass::ListScratch::ListScratch(ListScratch&& other) noexcept
    : arguments_(std::move(other.arguments_)),
      budget_(std::move(other.budget_)),
      batchJobTable_(std::move(other.batchJobTable_)),
      retiredBatchJobTables_(std::move(other.retiredBatchJobTables_)),
      batchJobTableMapped_(other.batchJobTableMapped_),
      argumentsGpuVa_(other.argumentsGpuVa_),
      budgetGpuVa_(other.budgetGpuVa_),
      batchJobTableGpuVa_(other.batchJobTableGpuVa_),
      retainedBatchJobTable_(other.retainedBatchJobTable_),
      capacityBytes_(other.capacityBytes_),
      batchJobTableCapacityBytes_(other.batchJobTableCapacityBytes_),
      batchJobTableCursorBytes_(other.batchJobTableCursorBytes_),
      cursorBytes_(other.cursorBytes_),
      recordingGeneration_(other.recordingGeneration_),
      retainedGeneration_(other.retainedGeneration_),
      argumentState_(other.argumentState_),
      budgetState_(other.budgetState_),
      budgetReady_(other.budgetReady_),
      budgetDirtyUav_(other.budgetDirtyUav_),
      cachedWindows_(other.cachedWindows_),
      nextWindowSlot_(other.nextWindowSlot_),
      lastSingleSource_(other.lastSingleSource_),
      lastSingleOffsetBytes_(other.lastSingleOffsetBytes_),
      lastSingleNextOffsetBytes_(other.lastSingleNextOffsetBytes_),
      lastSingleEpoch_(other.lastSingleEpoch_),
      lastSingleStrideBytes_(other.lastSingleStrideBytes_),
      lastSingleStepBytes_(other.lastSingleStepBytes_),
      lastSinglePayloadOffsetBytes_(other.lastSinglePayloadOffsetBytes_),
      lastSingleFlags_(other.lastSingleFlags_),
      lastSingleMeshCap_(other.lastSingleMeshCap_),
      sequentialStreak_(other.sequentialStreak_),
      lastSingleKind_(other.lastSingleKind_),
      hasLastSingle_(other.hasLastSingle_),
      lastSingleIsUploadHeap_(other.lastSingleIsUploadHeap_)
{
    other.batchJobTableMapped_ = nullptr;
    other.argumentsGpuVa_ = 0ull;
    other.budgetGpuVa_ = 0ull;
    other.batchJobTableGpuVa_ = 0ull;
    other.retainedBatchJobTable_ = nullptr;
    other.capacityBytes_ = 0u;
    other.batchJobTableCapacityBytes_ = 0u;
    other.batchJobTableCursorBytes_ = 0u;
    other.cursorBytes_ = 0u;
    other.recordingGeneration_ = 0ull;
    other.retainedGeneration_ = 0ull;
    other.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    other.budgetState_ = D3D12_RESOURCE_STATE_COMMON;
    other.budgetReady_ = false;
    other.budgetDirtyUav_ = false;
    other.liveBatch_.reset();
    other.InvalidateWindowCache();
}

ScarlettIndirectClampPass::ListScratch&
ScarlettIndirectClampPass::ListScratch::operator=(ListScratch&& other) noexcept
{
    if (this == &other) {
        return *this;
    }
    ReleaseBatchJobTableMapping();
    arguments_ = std::move(other.arguments_);
    budget_ = std::move(other.budget_);
    batchJobTable_ = std::move(other.batchJobTable_);
    retiredBatchJobTables_ = std::move(other.retiredBatchJobTables_);
    batchJobTableMapped_ = other.batchJobTableMapped_;
    argumentsGpuVa_ = other.argumentsGpuVa_;
    budgetGpuVa_ = other.budgetGpuVa_;
    batchJobTableGpuVa_ = other.batchJobTableGpuVa_;
    retainedBatchJobTable_ = other.retainedBatchJobTable_;
    capacityBytes_ = other.capacityBytes_;
    batchJobTableCapacityBytes_ = other.batchJobTableCapacityBytes_;
    batchJobTableCursorBytes_ = other.batchJobTableCursorBytes_;
    cursorBytes_ = other.cursorBytes_;
    recordingGeneration_ = other.recordingGeneration_;
    retainedGeneration_ = other.retainedGeneration_;
    argumentState_ = other.argumentState_;
    budgetState_ = other.budgetState_;
    budgetReady_ = other.budgetReady_;
    budgetDirtyUav_ = other.budgetDirtyUav_;
    cachedWindows_ = other.cachedWindows_;
    nextWindowSlot_ = other.nextWindowSlot_;
    lastSingleSource_ = other.lastSingleSource_;
    lastSingleOffsetBytes_ = other.lastSingleOffsetBytes_;
    lastSingleNextOffsetBytes_ = other.lastSingleNextOffsetBytes_;
    lastSingleEpoch_ = other.lastSingleEpoch_;
    lastSingleStrideBytes_ = other.lastSingleStrideBytes_;
    lastSingleStepBytes_ = other.lastSingleStepBytes_;
    lastSinglePayloadOffsetBytes_ = other.lastSinglePayloadOffsetBytes_;
    lastSingleFlags_ = other.lastSingleFlags_;
    lastSingleMeshCap_ = other.lastSingleMeshCap_;
    sequentialStreak_ = other.sequentialStreak_;
    lastSingleKind_ = other.lastSingleKind_;
    hasLastSingle_ = other.hasLastSingle_;
    lastSingleIsUploadHeap_ = other.lastSingleIsUploadHeap_;
    liveBatch_.reset();

    other.batchJobTableMapped_ = nullptr;
    other.argumentsGpuVa_ = 0ull;
    other.budgetGpuVa_ = 0ull;
    other.batchJobTableGpuVa_ = 0ull;
    other.retainedBatchJobTable_ = nullptr;
    other.capacityBytes_ = 0u;
    other.batchJobTableCapacityBytes_ = 0u;
    other.batchJobTableCursorBytes_ = 0u;
    other.cursorBytes_ = 0u;
    other.recordingGeneration_ = 0ull;
    other.retainedGeneration_ = 0ull;
    other.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    other.budgetState_ = D3D12_RESOURCE_STATE_COMMON;
    other.budgetReady_ = false;
    other.budgetDirtyUav_ = false;
    other.liveBatch_.reset();
    other.InvalidateWindowCache();
    return *this;
}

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
    if (hasExternalRef(arguments_.Get()) ||
        hasExternalRef(budget_.Get()) ||
        hasExternalRef(batchJobTable_.Get())) {
        return true;
    }
    for (const auto& retired : retiredBatchJobTables_) {
        if (hasExternalRef(retired.Get())) {
            return true;
        }
    }
    return false;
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

void ScarlettIndirectClampPass::ListScratch::CloseLiveBatch() noexcept
{
    if (!liveBatch_) {
        return;
    }
    liveBatch_->open = false;
    liveBatch_->gpuImmutableInputsOnly = false;
    liveBatch_->epoch = 0ull;
    liveBatch_->recordingGeneration = 0ull;
    liveBatch_->ownerThreadId = 0u;
    liveBatch_->jobTableResource = nullptr;
    liveBatch_->headerCpu = nullptr;
    liveBatch_->jobsCpu = nullptr;
    liveBatch_->jobCount = 0u;
    liveBatch_->totalRecords = 0u;
    liveBatch_->inputCount = 0u;
    liveBatch_->dstRangeCount = 0u;
}

bool ScarlettIndirectClampPass::ListScratch::LiveBatchTracksResource(
    const ID3D12Resource* resource) const noexcept
{
    if (!resource || !HasOpenLiveBatch()) {
        return false;
    }
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        if (liveBatch_->inputs[s].resource == resource) {
            return true;
        }
    }
    return false;
}

bool ScarlettIndirectClampPass::ListScratch::CanAppendToLiveBatch(
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const BatchJob& job) const noexcept
{
    if (!liveBatch_ ||
        !liveBatch_->open ||
        liveBatch_->epoch != epoch ||
        liveBatch_->recordingGeneration != recordingGeneration ||
        liveBatch_->ownerThreadId != ownerThreadId ||
        !IsValid() ||
        !budgetReady_ ||
        argumentState_ != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        !liveBatch_->jobTableResource ||
        liveBatch_->jobTableResource != batchJobTable_.Get() ||
        !liveBatch_->headerCpu ||
        !liveBatch_->jobsCpu ||
        liveBatch_->jobCount == 0u ||
        liveBatch_->jobCount >= kMaxBatchJobs ||
        job.options.maxRecords == 0u ||
        job.options.maxRecords > kMaxBatchTotalRecords ||
        liveBatch_->totalRecords > (kMaxBatchTotalRecords - job.options.maxRecords)) {
        return false;
    }

    UINT64 recordBytes = 0ull;
    UINT64 scratchBytes = 0ull;
    bool hasCount = false;
    if (!ValidateOptionsBasic(job.options, recordBytes, scratchBytes, hasCount) ||
        !job.source ||
        (hasCount && !job.count)) {
        return false;
    }
    if (job.options.dstArgsOffsetBytes > (0xFFFFFFFFull - scratchBytes) ||
        job.options.dstArgsOffsetBytes > static_cast<UINT64>(capacityBytes_) ||
        scratchBytes > (static_cast<UINT64>(capacityBytes_) - job.options.dstArgsOffsetBytes)) {
        return false;
    }
    if (liveBatch_->gpuImmutableInputsOnly) {
        if ((job.options.knownSource.valid && !job.options.knownSource.isUploadHeap) ||
            (hasCount && job.options.knownCount.valid && !job.options.knownCount.isUploadHeap)) {
            return false;
        }
    }

    const UINT64 dstStart = job.options.dstArgsOffsetBytes;
    const UINT64 dstEnd = dstStart + scratchBytes;
    for (UINT i = 0u; i < liveBatch_->dstRangeCount; ++i) {
        if (RangesOverlap(dstStart, dstEnd, liveBatch_->dstRanges[i].start, liveBatch_->dstRanges[i].end)) {
            return false;
        }
    }

    UINT64 srcBaseShift = 0ull;
    UINT srcRel = 0u;
    if (!SplitBufferOffsetForRawView(job.options.srcArgsOffsetBytes, recordBytes, srcBaseShift, srcRel)) {
        return false;
    }
    bool srcFound = false;
    for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
        if (liveBatch_->inputs[s].resource == job.source &&
            liveBatch_->inputs[s].baseShift == srcBaseShift) {
            srcFound = true;
            break;
        }
    }
    if (!srcFound) {
        return false;
    }

    if (hasCount) {
        UINT64 countBaseShift = 0ull;
        UINT countRel = 0u;
        if (!SplitBufferOffsetForRawView(job.options.countOffsetBytes, 4ull, countBaseShift, countRel)) {
            return false;
        }
        bool countFound = false;
        for (UINT s = 0u; s < liveBatch_->inputCount; ++s) {
            if (liveBatch_->inputs[s].resource == job.count &&
                liveBatch_->inputs[s].baseShift == countBaseShift) {
                countFound = true;
                break;
            }
        }
        if (!countFound) {
            return false;
        }
    }
    return true;
}

void ScarlettIndirectClampPass::ListScratch::InvalidateWindowCache() noexcept
{
    CloseLiveBatch();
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
    lastSingleIsUploadHeap_ = false;
}

void ScarlettIndirectClampPass::ListScratch::InvalidateCachedWindowsForSource(
    ID3D12Resource* source) noexcept
{
    if (!source) {
        return;
    }
    if (LiveBatchTracksResource(source)) {
        CloseLiveBatch();
    }
    for (auto& w : cachedWindows_) {
        if (w.valid && w.source == source) {
            w.valid = false;
        }
    }
    if (hasLastSingle_ && lastSingleSource_ == source) {
        hasLastSingle_ = false;
        sequentialStreak_ = 0u;
        lastSingleIsUploadHeap_ = false;
    }
}

void ScarlettIndirectClampPass::ListScratch::InvalidateMutableCachedWindowsOnly() noexcept
{
    for (auto& w : cachedWindows_) {
        if (w.valid && !w.isUploadHeap) {
            w.valid = false;
        }
    }
    if (hasLastSingle_ && !lastSingleIsUploadHeap_) {
        hasLastSingle_ = false;
        sequentialStreak_ = 0u;
    }
}

void ScarlettIndirectClampPass::ListScratch::InvalidateMutableCachedWindows() noexcept
{
    if (HasOpenLiveBatch() && !liveBatch_->gpuImmutableInputsOnly) {
        CloseLiveBatch();
    }
    InvalidateMutableCachedWindowsOnly();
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
    UINT stepBytes,
    bool isUploadHeap) noexcept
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
        lastSingleIsUploadHeap_ = isUploadHeap;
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
        true,
        isUploadHeap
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

HRESULT ScarlettIndirectClampPass::PrewarmBatchPipeline() noexcept
{
    return EnsureBatchPipeline();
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

    ComPtr<ID3DBlob> singleShader;
    ComPtr<ID3DBlob> singleErrors;
    hr = compiler.compile(
        kIndirectClampSingleHlsl,
        sizeof(kIndirectClampSingleHlsl) - 1u,
        "scarlett_indirect_clamp_single.hlsl",
        nullptr,
        nullptr,
        "Main",
        "cs_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
        0u,
        singleShader.GetAddressOf(),
        singleErrors.GetAddressOf());
    if (FAILED(hr)) {
        if (singleErrors && singleErrors->GetBufferPointer()) {
            OutputDebugStringA(static_cast<const char*>(singleErrors->GetBufferPointer()));
        }
        return hr;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC singlePsoDesc{};
    singlePsoDesc.pRootSignature = root.Get();
    singlePsoDesc.CS.pShaderBytecode = singleShader->GetBufferPointer();
    singlePsoDesc.CS.BytecodeLength = singleShader->GetBufferSize();

    ComPtr<ID3D12PipelineState> singlePipeline;
    hr = device_->CreateComputePipelineState(
        &singlePsoDesc, IID_PPV_ARGS(singlePipeline.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    const UINT64 dummyGpuVa = dummy->GetGPUVirtualAddress();
    if (!dummyGpuVa || (dummyGpuVa & 3ull) != 0ull) {
        return E_FAIL;
    }

    root_.Swap(root);
    dummy_.Swap(dummy);
    dummyGpuVa_ = dummyGpuVa;
    pipeline_.Swap(pipeline);
    singlePipeline_.Swap(singlePipeline);
    pipelineReady_.store(true, std::memory_order_release);
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::EnsureBatchPipeline() noexcept
{
    if (batchPipelineReady_.load(std::memory_order_acquire)) {
        return S_OK;
    }
    const HRESULT baseHr = EnsurePipeline();
    if (FAILED(baseHr)) {
        return baseHr;
    }
    const std::lock_guard lock(batchPipelineMutex_);
    if (batchPipeline_) {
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
        kIndirectClampBatchHlsl,
        sizeof(kIndirectClampBatchHlsl) - 1u,
        "scarlett_indirect_clamp_batch.hlsl",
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

    // Root layout:
    //   [0]     b0: BatchClampRootConstants (4 dwords)
    //   [1]     t0: jobTable Root SRV
    //   [2..9]  t1..t8: 8 input buffer Root SRVs
    //   [10]    u0: dstArgs Root UAV
    //   [11]    u1: budget Root UAV
    constexpr UINT kBatchRootParamCount = 4u + kMaxBatchInputBuffers;
    D3D12_ROOT_PARAMETER params[kBatchRootParamCount]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0u;
    params[0].Constants.RegisterSpace = 0u;
    params[0].Constants.Num32BitValues = static_cast<UINT>(sizeof(BatchClampRootConstants) / sizeof(UINT));
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0u;
    params[1].Descriptor.RegisterSpace = 0u;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    for (UINT slot = 0u; slot < kMaxBatchInputBuffers; ++slot) {
        params[2u + slot].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[2u + slot].Descriptor.ShaderRegister = 1u + slot;
        params[2u + slot].Descriptor.RegisterSpace = 0u;
        params[2u + slot].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }

    params[2u + kMaxBatchInputBuffers].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2u + kMaxBatchInputBuffers].Descriptor.ShaderRegister = 0u;
    params[2u + kMaxBatchInputBuffers].Descriptor.RegisterSpace = 0u;
    params[2u + kMaxBatchInputBuffers].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[3u + kMaxBatchInputBuffers].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[3u + kMaxBatchInputBuffers].Descriptor.ShaderRegister = 1u;
    params[3u + kMaxBatchInputBuffers].Descriptor.RegisterSpace = 0u;
    params[3u + kMaxBatchInputBuffers].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = kBatchRootParamCount;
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

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS.pShaderBytecode = shader->GetBufferPointer();
    psoDesc.CS.BytecodeLength = shader->GetBufferSize();

    ComPtr<ID3D12PipelineState> pipeline;
    hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(pipeline.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    batchRoot_.Swap(root);
    batchPipeline_.Swap(pipeline);
    batchPipelineReady_.store(true, std::memory_order_release);
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::EnsureBatchJobTableCapacity(
    ListScratch& scratch,
    UINT byteCount) noexcept
{
    if (!device_ || byteCount == 0u || (byteCount & 15u) != 0u) {
        return E_INVALIDARG;
    }
    const bool needAlloc =
        !scratch.batchJobTable_ ||
        !scratch.batchJobTableMapped_ ||
        byteCount > scratch.batchJobTableCapacityBytes_ ||
        scratch.batchJobTableCursorBytes_ > (scratch.batchJobTableCapacityBytes_ - byteCount);
    if (needAlloc) {
        const UINT64 minPage = 65536ull;
        const UINT64 doubled = static_cast<UINT64>(scratch.batchJobTableCapacityBytes_) * 2ull;
        const UINT64 roundedReq = (static_cast<UINT64>(byteCount) + (minPage - 1ull)) & ~(minPage - 1ull);
        UINT64 newCap64 = minPage;
        if (doubled > newCap64) {
            newCap64 = doubled;
        }
        if (roundedReq > newCap64) {
            newCap64 = roundedReq;
        }
        if (newCap64 > static_cast<UINT64>(UINT_MAX)) {
            return E_OUTOFMEMORY;
        }
        const UINT newCap = static_cast<UINT>(newCap64);
        ComPtr<ID3D12Resource> newTable;
        HRESULT hr = CreateUploadBuffer(device_.Get(), newCap, newTable);
        if (FAILED(hr)) {
            return hr;
        }
        static_cast<void>(newTable->SetName(L"Scarlett indirect clamp batch job table"));
        D3D12_RANGE emptyRead{0u, 0u};
        void* mapped = nullptr;
        hr = newTable->Map(0u, &emptyRead, &mapped);
        if (FAILED(hr) || !mapped) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        if (scratch.batchJobTable_) {
            scratch.ReleaseBatchJobTableMapping();
            try {
                scratch.retiredBatchJobTables_.push_back(std::move(scratch.batchJobTable_));
            } catch (...) {
                newTable->Unmap(0u, nullptr);
                return E_OUTOFMEMORY;
            }
        }
        scratch.batchJobTable_.Swap(newTable);
        scratch.batchJobTableMapped_ = mapped;
        scratch.batchJobTableGpuVa_ = scratch.batchJobTable_->GetGPUVirtualAddress();
        scratch.retainedBatchJobTable_ = nullptr;
        scratch.batchJobTableCapacityBytes_ = newCap;
        scratch.batchJobTableCursorBytes_ = 0u;
    }
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::AllocateBatchJobTableSlice(
    ListScratch& scratch,
    UINT byteCount,
    ID3D12Resource*& outResource,
    UINT64& outOffsetBytes,
    void*& outCpuPtr) noexcept
{
    outResource = nullptr;
    outOffsetBytes = 0ull;
    outCpuPtr = nullptr;
    const HRESULT capHr = EnsureBatchJobTableCapacity(scratch, byteCount);
    if (FAILED(capHr)) {
        return capHr;
    }
    outResource = scratch.batchJobTable_.Get();
    outOffsetBytes = static_cast<UINT64>(scratch.batchJobTableCursorBytes_);
    outCpuPtr = static_cast<uint8_t*>(scratch.batchJobTableMapped_) + scratch.batchJobTableCursorBytes_;
    scratch.batchJobTableCursorBytes_ += byteCount;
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
    const UINT64 argsGpuVa = args->GetGPUVirtualAddress();
    const UINT64 budgetGpuVa = budget->GetGPUVirtualAddress();
    if (!argsGpuVa || !budgetGpuVa || ((argsGpuVa | budgetGpuVa) & 3ull) != 0ull) {
        return E_FAIL;
    }
    scratch.arguments_.Swap(args);
    scratch.budget_.Swap(budget);
    scratch.argumentsGpuVa_ = argsGpuVa;
    scratch.budgetGpuVa_ = budgetGpuVa;
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.capacityBytes_ = capacityBytes;
    scratch.cursorBytes_ = 0u;
    scratch.batchJobTableCursorBytes_ = 0u;
    scratch.retiredBatchJobTables_.clear();
    scratch.recordingGeneration_ = 0ull;
    scratch.retainedGeneration_ = 0ull;
    scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
    scratch.budgetState_ = D3D12_RESOURCE_STATE_COMMON;
    scratch.budgetReady_ = false;
    scratch.budgetDirtyUav_ = false;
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
        completed.batchJobTableCursorBytes_ = 0u;
        completed.retiredBatchJobTables_.clear();
        completed.retainedBatchJobTable_ = nullptr;
        completed.recordingGeneration_ = 0ull;
        completed.retainedGeneration_ = 0ull;
        completed.budgetDirtyUav_ = false;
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
            scratch.batchJobTableCursorBytes_ = 0u;
            scratch.retiredBatchJobTables_.clear();
            scratch.retainedBatchJobTable_ = nullptr;
            scratch.recordingGeneration_ = 0ull;
            scratch.retainedGeneration_ = 0ull;
            scratch.argumentState_ = D3D12_RESOURCE_STATE_COMMON;
            scratch.budgetState_ = D3D12_RESOURCE_STATE_COMMON;
            scratch.budgetReady_ = false;
            scratch.budgetDirtyUav_ = false;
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

    scratch.liveBatch_.reset();
    scratch.cursorBytes_ = 0u;
    scratch.batchJobTableCursorBytes_ = 0u;
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.recordingGeneration_ = 0ull;
    scratch.retainedGeneration_ = 0ull;
    scratch.budgetDirtyUav_ = false;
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
    scratch.retiredBatchJobTables_.clear();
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

    list->SetPipelineState(singlePipeline_.Get());
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRoot32BitConstants(0u, static_cast<UINT>(sizeof(ClampRootConstants) / sizeof(UINT)), &reset, 0u);
    list->SetComputeRootShaderResourceView(1u, dummyGpuVa_);
    list->SetComputeRootShaderResourceView(2u, dummyGpuVa_);
    list->SetComputeRootUnorderedAccessView(3u, scratch.budgetGpuVa_);
    list->SetComputeRootUnorderedAccessView(4u, scratch.budgetGpuVa_);
    list->Dispatch(1u, 1u, 1u);

    scratch.cursorBytes_ = 0u;
    scratch.batchJobTableCursorBytes_ = 0u;
    scratch.retiredBatchJobTables_.clear();
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.budgetReady_ = true;
    scratch.budgetDirtyUav_ = true;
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
    scratch.CloseLiveBatch();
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
        !pipeline_ || !singlePipeline_ || !root_ || !dummy_ ||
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
    UINT64 srcGpuVa = 0ull;
    UINT64 countGpuVa = dummyGpuVa_;
    if (source == args ||
        source == budget ||
        !CoversBufferRangeFast(
            source, options.srcArgsOffsetBytes, recordBytes,
            options.knownSource, &srcAllowUav, &srcGpuVa) ||
        options.dstArgsOffsetBytes > static_cast<UINT64>(scratch.capacityBytes_) ||
        scratchBytes > (static_cast<UINT64>(scratch.capacityBytes_) - options.dstArgsOffsetBytes)) {
        return E_INVALIDARG;
    }
    if (hasCount) {
        if (count == args ||
            count == budget ||
            !CoversBufferRangeFast(
                count, options.countOffsetBytes, 4ull,
                options.knownCount, &countAllowUav, &countGpuVa)) {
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

    const UINT64 dstGpuVa = scratch.argumentsGpuVa_;
    const UINT64 budgetGpuVa = scratch.budgetGpuVa_;
    if (!srcGpuVa || !dstGpuVa || !budgetGpuVa || !countGpuVa ||
        ((srcGpuVa | dstGpuVa | budgetGpuVa | countGpuVa) & 3ull) != 0ull) {
        return E_INVALIDARG;
    }

    // Batch targeted UAV barriers for UAV-capable source/count buffers with the scratch
    // argument transition in a single ResourceBarrier call, avoiding global pipeline stalls.
    D3D12_RESOURCE_BARRIER preBarriers[4]{};
    UINT preBarrierCount = 0u;
    if (options.syncSourceUavBeforeRead) {
        if (srcAllowUav) {
            preBarriers[preBarrierCount++] = MakeUavBarrier(source);
        }
        if (hasCount && countAllowUav && count != source) {
            preBarriers[preBarrierCount++] = MakeUavBarrier(count);
        }
    }
    if (scratch.budgetDirtyUav_) {
        preBarriers[preBarrierCount++] = MakeUavBarrier(budget);
        scratch.budgetDirtyUav_ = false;
    }
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        preBarriers[preBarrierCount++] = MakeTransitionBarrier(
            args, scratch.argumentState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (preBarrierCount > 0u) {
        list->ResourceBarrier(preBarrierCount, preBarriers);
    }

    const bool useSingleRecordPipeline = (options.maxRecords == 1u);
    list->SetPipelineState(useSingleRecordPipeline ? singlePipeline_.Get() : pipeline_.Get());
    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRoot32BitConstants(0u, static_cast<UINT>(sizeof(ClampRootConstants) / sizeof(UINT)), &rootConstants, 0u);
    list->SetComputeRootShaderResourceView(1u, srcGpuVa + srcBaseShift);
    list->SetComputeRootShaderResourceView(
        2u,
        hasCount
            ? (countGpuVa + countBaseShift)
            : dummyGpuVa_);
    list->SetComputeRootUnorderedAccessView(3u, dstGpuVa + dstBaseShift);
    list->SetComputeRootUnorderedAccessView(4u, budgetGpuVa);

    const UINT groupCountX = useSingleRecordPipeline ? 1u : ((options.maxRecords + 63u) / 64u);
    list->Dispatch(groupCountX, 1u, 1u);

    const D3D12_RESOURCE_BARRIER postBarrier = MakeTransitionBarrier(
        args,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    list->ResourceBarrier(1u, &postBarrier);
    scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    scratch.budgetDirtyUav_ = true;
    scratch.InvalidateOverlappingWindows(options.dstArgsOffsetBytes, scratchBytes);
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::RecordBatch(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    const BatchJob* jobs,
    UINT jobCount) noexcept
{
    scratch.CloseLiveBatch();
    const bool validArgState =
        scratch.argumentState_ == D3D12_RESOURCE_STATE_COMMON ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!list ||
        !scratch.IsValid() ||
        !scratch.budgetReady_ ||
        scratch.budgetState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
        !validArgState ||
        jobCount > kMaxBatchJobs ||
        (jobCount > 0u && !jobs)) {
        return E_INVALIDARG;
    }

    const HRESULT pipeHr = EnsureBatchPipeline();
    if (FAILED(pipeHr)) {
        return pipeHr;
    }

    auto* const args = scratch.arguments_.Get();
    auto* const budget = scratch.budget_.Get();

    struct InputSlot {
        ID3D12Resource* resource = nullptr;
        UINT64 baseShift = 0ull;
        UINT64 gpuVa = 0ull;
    };
    struct DstRange {
        UINT64 start = 0ull;
        UINT64 end = 0ull;
    };

    std::array<InputSlot, kMaxBatchInputBuffers> inputSlots{};
    UINT inputSlotCount = 0u;
    std::array<ID3D12Resource*, kMaxBatchInputBuffers> uavSyncResources{};
    UINT uavSyncCount = 0u;
    std::array<DstRange, kMaxBatchJobs> dstRanges{};
    UINT dstRangeCount = 0u;
    std::array<BatchJobGpuDesc, kMaxBatchJobs> gpuDescs{};
    UINT gpuJobCount = 0u;
    UINT totalRecords = 0u;

    auto findOrAddInput = [&](ID3D12Resource* res, UINT64 baseShift, UINT64 gpuVa, UINT& outSlot) noexcept -> bool {
        for (UINT s = 0u; s < inputSlotCount; ++s) {
            if (inputSlots[s].resource == res && inputSlots[s].baseShift == baseShift) {
                outSlot = s;
                return true;
            }
        }
        if (inputSlotCount >= kMaxBatchInputBuffers) {
            return false;
        }
        outSlot = inputSlotCount;
        inputSlots[inputSlotCount++] = InputSlot{res, baseShift, gpuVa + baseShift};
        return true;
    };

    auto addUavSync = [&](ID3D12Resource* res) noexcept {
        for (UINT u = 0u; u < uavSyncCount; ++u) {
            if (uavSyncResources[u] == res) {
                return;
            }
        }
        if (uavSyncCount < kMaxBatchInputBuffers) {
            uavSyncResources[uavSyncCount++] = res;
        }
    };

    for (UINT i = 0u; i < jobCount; ++i) {
        const BatchJob& job = jobs[i];
        ValidatedJobInfo info{};
        if (!ValidateJobAgainstScratch(
                job, args, scratch.capacityBytes_, scratch.argumentsGpuVa_,
                budget, scratch.budgetGpuVa_, dummyGpuVa_, true, info)) {
            return E_INVALIDARG;
        }
        if (job.options.maxRecords == 0u) {
            continue;
        }
        if (job.options.maxRecords > kMaxBatchTotalRecords ||
            totalRecords > (kMaxBatchTotalRecords - job.options.maxRecords)) {
            return E_INVALIDARG;
        }

        const UINT64 dstStart = job.options.dstArgsOffsetBytes;
        const UINT64 dstEnd = dstStart + info.scratchBytes;
        for (UINT r = 0u; r < dstRangeCount; ++r) {
            if (RangesOverlap(dstStart, dstEnd, dstRanges[r].start, dstRanges[r].end)) {
                return E_INVALIDARG;
            }
        }
        dstRanges[dstRangeCount++] = DstRange{dstStart, dstEnd};

        UINT srcSlot = 0u;
        if (!findOrAddInput(job.source, info.srcBaseShift, info.srcGpuVa, srcSlot)) {
            return E_INVALIDARG;
        }
        UINT countSlot = 0u;
        if (info.hasCount) {
            if (!findOrAddInput(job.count, info.countBaseShift, info.countGpuVa, countSlot)) {
                return E_INVALIDARG;
            }
        }
        if (job.options.syncSourceUavBeforeRead) {
            if (info.srcAllowUav) {
                addUavSync(job.source);
            }
            if (info.hasCount && info.countAllowUav) {
                addUavSync(job.count);
            }
        }

        BatchJobGpuDesc desc{};
        desc.kind = static_cast<UINT>(job.options.kind);
        desc.strideBytes = job.options.strideBytes;
        desc.payloadOffsetBytes = job.options.payloadOffsetBytes;
        desc.maxRecords = job.options.maxRecords;
        desc.srcArgsOffsetBytes = info.srcRelOffset;
        desc.dstArgsOffsetBytes = info.dstRelOffset;
        desc.flags = job.options.flags |
            (job.options.writeCountToScratch ? kInternalFlagWriteCount : 0u) |
            (job.options.aheadWindow ? kInternalFlagAheadWindow : 0u) |
            (job.options.clampWideDispatchAxis ? kInternalFlagClampWideDispatchAxis : 0u);
        desc.countOffsetBytes = info.countRelOffset;
        desc.maxDispatchMeshGroups = job.options.maxDispatchMeshGroups;
        desc.srcSlot = srcSlot;
        desc.countSlot = countSlot;
        desc.firstGlobalRecord = totalRecords;
        gpuDescs[gpuJobCount++] = desc;
        totalRecords += job.options.maxRecords;
    }

    if (gpuJobCount == 0u) {
        if (scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            TransitionResource(
                list,
                args,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        }
        return S_FALSE;
    }

    const UINT tableBytes = gpuJobCount * static_cast<UINT>(sizeof(BatchJobGpuDesc));
    ID3D12Resource* jobTableRes = nullptr;
    UINT64 jobTableOffset = 0ull;
    void* jobTableCpu = nullptr;
    const HRESULT allocHr = AllocateBatchJobTableSlice(
        scratch, tableBytes, jobTableRes, jobTableOffset, jobTableCpu);
    if (FAILED(allocHr)) {
        return allocHr;
    }
    std::memcpy(jobTableCpu, gpuDescs.data(), tableBytes);

    D3D12_RESOURCE_BARRIER preBarriers[kMaxBatchInputBuffers + 2u]{};
    UINT preBarrierCount = 0u;
    for (UINT u = 0u; u < uavSyncCount; ++u) {
        preBarriers[preBarrierCount++] = MakeUavBarrier(uavSyncResources[u]);
    }
    if (scratch.budgetDirtyUav_) {
        preBarriers[preBarrierCount++] = MakeUavBarrier(budget);
        scratch.budgetDirtyUav_ = false;
    }
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        preBarriers[preBarrierCount++] = MakeTransitionBarrier(
            args, scratch.argumentState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (preBarrierCount > 0u) {
        list->ResourceBarrier(preBarrierCount, preBarriers);
    }

    BatchClampRootConstants rootConstants{};
    rootConstants.jobCount = gpuJobCount;
    rootConstants.totalRecords = totalRecords;

    list->SetPipelineState(batchPipeline_.Get());
    list->SetComputeRootSignature(batchRoot_.Get());
    list->SetComputeRoot32BitConstants(
        0u, static_cast<UINT>(sizeof(BatchClampRootConstants) / sizeof(UINT)), &rootConstants, 0u);
    list->SetComputeRootShaderResourceView(1u, scratch.batchJobTableGpuVa_ + jobTableOffset);

    for (UINT slot = 0u; slot < kMaxBatchInputBuffers; ++slot) {
        const UINT64 slotVa = (slot < inputSlotCount) ? inputSlots[slot].gpuVa : dummyGpuVa_;
        list->SetComputeRootShaderResourceView(2u + slot, slotVa);
    }
    list->SetComputeRootUnorderedAccessView(2u + kMaxBatchInputBuffers, scratch.argumentsGpuVa_);
    list->SetComputeRootUnorderedAccessView(3u + kMaxBatchInputBuffers, scratch.budgetGpuVa_);

    list->Dispatch(1u, 1u, 1u);

    const D3D12_RESOURCE_BARRIER postBarrier = MakeTransitionBarrier(
        args,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    list->ResourceBarrier(1u, &postBarrier);
    scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    scratch.budgetDirtyUav_ = true;

    for (UINT r = 0u; r < dstRangeCount; ++r) {
        scratch.InvalidateOverlappingWindows(dstRanges[r].start, dstRanges[r].end - dstRanges[r].start);
    }
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::RecordBatch(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    const BoundedJobGroup& group) noexcept
{
    return RecordBatch(list, scratch, group.Data(), group.Count());
}

HRESULT ScarlettIndirectClampPass::RecordOrderedBatches(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    const BatchJob* jobs,
    UINT jobCount,
    BatchDispatchStats* outStats) noexcept
{
    scratch.CloseLiveBatch();
    if (outStats) {
        *outStats = {};
    }
    const bool validArgState =
        scratch.argumentState_ == D3D12_RESOURCE_STATE_COMMON ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!list ||
        !scratch.IsValid() ||
        !scratch.budgetReady_ ||
        scratch.budgetState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
        !validArgState ||
        (jobCount > 0u && !jobs)) {
        return E_INVALIDARG;
    }

    const HRESULT pipeHr = EnsureBatchPipeline();
    if (FAILED(pipeHr)) {
        return pipeHr;
    }

    auto* const args = scratch.arguments_.Get();
    auto* const budget = scratch.budget_.Get();

    // Pass 1: fail-closed full validation before emitting any GPU commands.
    bool anyNonZero = false;
    for (UINT i = 0u; i < jobCount; ++i) {
        ValidatedJobInfo info{};
        const bool requireDstBaseZero = (jobs[i].options.maxRecords <= kMaxBatchTotalRecords);
        if (!ValidateJobAgainstScratch(
                jobs[i], args, scratch.capacityBytes_, scratch.argumentsGpuVa_,
                budget, scratch.budgetGpuVa_, dummyGpuVa_, requireDstBaseZero, info)) {
            return E_INVALIDARG;
        }
        if (jobs[i].options.maxRecords > 0u) {
            anyNonZero = true;
        }
    }

    BatchDispatchStats stats{};
    if (!anyNonZero) {
        stats.jobsSkippedZero = jobCount;
        if (outStats) {
            *outStats = stats;
        }
        if (scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            TransitionResource(
                list,
                args,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
            scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        }
        return S_FALSE;
    }

    // Pass 2: greedily pack consecutive jobs into bounded groups without ever reordering.
    struct InputKey {
        ID3D12Resource* resource = nullptr;
        UINT64 baseShift = 0ull;
    };
    struct DstRange {
        UINT64 start = 0ull;
        UINT64 end = 0ull;
    };

    std::array<InputKey, kMaxBatchInputBuffers> groupInputs{};
    UINT groupInputCount = 0u;
    std::array<DstRange, kMaxBatchJobs> groupDstRanges{};
    UINT groupDstRangeCount = 0u;
    UINT groupStart = 0u;
    UINT groupJobCount = 0u;
    UINT groupTotalRecords = 0u;

    auto resetGroup = [&](UINT nextStart) noexcept {
        groupStart = nextStart;
        groupJobCount = 0u;
        groupInputCount = 0u;
        groupDstRangeCount = 0u;
        groupTotalRecords = 0u;
    };

    auto flushGroup = [&]() noexcept -> HRESULT {
        if (groupJobCount == 0u) {
            return S_OK;
        }
        const HRESULT hr = RecordBatch(list, scratch, jobs + groupStart, groupJobCount);
        if (FAILED(hr)) {
            return hr;
        }
        if (hr == S_OK) {
            ++stats.batchDispatches;
        }
        return S_OK;
    };

    for (UINT i = 0u; i < jobCount; ++i) {
        const BatchJob& job = jobs[i];
        if (job.options.maxRecords == 0u) {
            ++stats.jobsSkippedZero;
            if (groupJobCount == 0u) {
                groupStart = i + 1u;
            } else if (groupJobCount >= kMaxBatchJobs) {
                const HRESULT hr = flushGroup();
                if (FAILED(hr)) {
                    return hr;
                }
                resetGroup(i + 1u);
            } else {
                ++groupJobCount;
            }
            continue;
        }

        if (job.options.maxRecords > kMaxBatchTotalRecords) {
            const HRESULT flushHr = flushGroup();
            if (FAILED(flushHr)) {
                return flushHr;
            }
            resetGroup(i + 1u);
            const HRESULT singleHr = Record(list, scratch, job.source, job.count, job.options);
            if (FAILED(singleHr)) {
                return singleHr;
            }
            ++stats.fallbackSingleDispatches;
            ++stats.jobsProcessed;
            stats.totalRecords += job.options.maxRecords;
            continue;
        }

        const bool hasCount = (job.options.flags & kFlagHasCountBuffer) != 0u;
        const UINT64 recordBytes = static_cast<UINT64>(job.options.strideBytes) * job.options.maxRecords;
        const UINT64 scratchBytes = recordBytes + (job.options.writeCountToScratch ? sizeof(UINT) : 0ull);
        const UINT64 dstStart = job.options.dstArgsOffsetBytes;
        const UINT64 dstEnd = dstStart + scratchBytes;
        UINT64 srcBaseShift = 0ull;
        UINT srcRel = 0u;
        (void)SplitBufferOffsetForRawView(job.options.srcArgsOffsetBytes, recordBytes, srcBaseShift, srcRel);
        UINT64 countBaseShift = 0ull;
        UINT countRel = 0u;
        if (hasCount) {
            (void)SplitBufferOffsetForRawView(job.options.countOffsetBytes, 4ull, countBaseShift, countRel);
        }

        auto fitsCurrentGroup = [&]() noexcept -> bool {
            if (groupJobCount >= kMaxBatchJobs ||
                groupTotalRecords > (kMaxBatchTotalRecords - job.options.maxRecords)) {
                return false;
            }
            for (UINT r = 0u; r < groupDstRangeCount; ++r) {
                if (RangesOverlap(dstStart, dstEnd, groupDstRanges[r].start, groupDstRanges[r].end)) {
                    return false;
                }
            }
            UINT needed = 0u;
            bool srcFound = false;
            for (UINT s = 0u; s < groupInputCount; ++s) {
                if (groupInputs[s].resource == job.source && groupInputs[s].baseShift == srcBaseShift) {
                    srcFound = true;
                    break;
                }
            }
            if (!srcFound) {
                ++needed;
            }
            if (hasCount && !(job.count == job.source && countBaseShift == srcBaseShift)) {
                bool countFound = false;
                for (UINT s = 0u; s < groupInputCount; ++s) {
                    if (groupInputs[s].resource == job.count && groupInputs[s].baseShift == countBaseShift) {
                        countFound = true;
                        break;
                    }
                }
                if (!countFound) {
                    ++needed;
                }
            }
            return (groupInputCount + needed) <= kMaxBatchInputBuffers;
        };

        if (groupJobCount > 0u && !fitsCurrentGroup()) {
            const HRESULT flushHr = flushGroup();
            if (FAILED(flushHr)) {
                return flushHr;
            }
            resetGroup(i);
        }

        if (groupJobCount == 0u) {
            groupStart = i;
        }
        auto addGroupInput = [&](ID3D12Resource* res, UINT64 shift) noexcept {
            for (UINT s = 0u; s < groupInputCount; ++s) {
                if (groupInputs[s].resource == res && groupInputs[s].baseShift == shift) {
                    return;
                }
            }
            groupInputs[groupInputCount++] = InputKey{res, shift};
        };
        addGroupInput(job.source, srcBaseShift);
        if (hasCount) {
            addGroupInput(job.count, countBaseShift);
        }
        groupDstRanges[groupDstRangeCount++] = DstRange{dstStart, dstEnd};
        ++groupJobCount;
        groupTotalRecords += job.options.maxRecords;
        ++stats.jobsProcessed;
        stats.totalRecords += job.options.maxRecords;
    }

    const HRESULT finalHr = flushGroup();
    if (FAILED(finalHr)) {
        return finalHr;
    }
    if (outStats) {
        *outStats = stats;
    }
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::PrepareLiveBatchTable(
    ListScratch& scratch,
    ID3D12Resource*& outTableResource) noexcept
{
    outTableResource = nullptr;
    if (!device_ || !scratch.IsValid()) {
        return E_INVALIDARG;
    }
    const HRESULT pipeHr = EnsureBatchPipeline();
    if (FAILED(pipeHr)) {
        return pipeHr;
    }
    scratch.CloseLiveBatch();
    if (!scratch.liveBatch_) {
        scratch.liveBatch_.reset(new (std::nothrow) ListScratch::LiveBatchState{});
        if (!scratch.liveBatch_) {
            return E_OUTOFMEMORY;
        }
    }
    const HRESULT capHr = EnsureBatchJobTableCapacity(scratch, kLiveBatchTableBytes);
    if (FAILED(capHr)) {
        return capHr;
    }
    outTableResource = scratch.batchJobTable_.Get();
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::OpenLiveBatch(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch,
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const LiveBatchInputSpec* extraInputs,
    UINT extraInputCount,
    const BatchJob& firstJob) noexcept
{
    scratch.CloseLiveBatch();
    const bool validArgState =
        scratch.argumentState_ == D3D12_RESOURCE_STATE_COMMON ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        scratch.argumentState_ == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (!list ||
        !scratch.IsValid() ||
        !scratch.budgetReady_ ||
        scratch.budgetState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
        !validArgState ||
        firstJob.options.maxRecords == 0u ||
        firstJob.options.maxRecords > kMaxBatchTotalRecords ||
        (extraInputCount > 0u && !extraInputs)) {
        return E_INVALIDARG;
    }

    const HRESULT pipeHr = EnsureBatchPipeline();
    if (FAILED(pipeHr)) {
        return pipeHr;
    }

    auto* const args = scratch.arguments_.Get();
    auto* const budget = scratch.budget_.Get();

    ValidatedJobInfo info{};
    if (!ValidateJobAgainstScratch(
            firstJob, args, scratch.capacityBytes_, scratch.argumentsGpuVa_,
            budget, scratch.budgetGpuVa_, dummyGpuVa_, true, info)) {
        return E_INVALIDARG;
    }
    if (!scratch.liveBatch_) {
        scratch.liveBatch_.reset(new (std::nothrow) ListScratch::LiveBatchState{});
        if (!scratch.liveBatch_) {
            return E_OUTOFMEMORY;
        }
    }

    struct InputSlot {
        ID3D12Resource* resource = nullptr;
        UINT64 baseShift = 0ull;
        UINT64 gpuVa = 0ull;
        bool isUploadHeap = false;
    };
    std::array<InputSlot, kMaxBatchInputBuffers> inputSlots{};
    UINT inputSlotCount = 0u;
    std::array<ID3D12Resource*, kMaxBatchInputBuffers> uavSyncResources{};
    UINT uavSyncCount = 0u;

    auto findOrAddInput = [&](
        ID3D12Resource* res, UINT64 baseShift, UINT64 gpuVa, bool isUploadHeap, UINT& outSlot) noexcept -> bool {
        for (UINT s = 0u; s < inputSlotCount; ++s) {
            if (inputSlots[s].resource == res && inputSlots[s].baseShift == baseShift) {
                outSlot = s;
                inputSlots[s].isUploadHeap = inputSlots[s].isUploadHeap && isUploadHeap;
                return true;
            }
        }
        if (inputSlotCount >= kMaxBatchInputBuffers) {
            return false;
        }
        outSlot = inputSlotCount;
        inputSlots[inputSlotCount++] = InputSlot{res, baseShift, gpuVa + baseShift, isUploadHeap};
        return true;
    };
    auto addUavSync = [&](ID3D12Resource* res) noexcept {
        for (UINT u = 0u; u < uavSyncCount; ++u) {
            if (uavSyncResources[u] == res) {
                return;
            }
        }
        if (uavSyncCount < kMaxBatchInputBuffers) {
            uavSyncResources[uavSyncCount++] = res;
        }
    };

    UINT srcSlot = 0u;
    if (!findOrAddInput(firstJob.source, info.srcBaseShift, info.srcGpuVa, info.srcIsUploadHeap, srcSlot)) {
        return E_INVALIDARG;
    }
    UINT countSlot = 0u;
    if (info.hasCount) {
        if (!findOrAddInput(firstJob.count, info.countBaseShift, info.countGpuVa, info.countIsUploadHeap, countSlot)) {
            return E_INVALIDARG;
        }
    }
    if (firstJob.options.syncSourceUavBeforeRead) {
        if (info.srcAllowUav) {
            addUavSync(firstJob.source);
        }
        if (info.hasCount && info.countAllowUav) {
            addUavSync(firstJob.count);
        }
    }

    for (UINT i = 0u; i < extraInputCount && inputSlotCount < kMaxBatchInputBuffers; ++i) {
        const LiveBatchInputSpec& extra = extraInputs[i];
        if (!extra.resource || extra.resource == args || extra.resource == budget ||
            (extra.baseShift & 3ull) != 0ull) {
            continue;
        }
        bool extraAllowUav = false;
        UINT64 extraGpuVa = 0ull;
        bool extraIsUploadHeap = false;
        if (!CoversBufferRange(extra.resource, extra.baseShift, 4ull, true, &extraAllowUav, &extraGpuVa, &extraIsUploadHeap)) {
            continue;
        }
        if (!extraGpuVa || extra.baseShift > UINT64_MAX - extraGpuVa ||
            ((extraGpuVa + extra.baseShift) & 3ull) != 0ull) {
            continue;
        }
        UINT extraSlot = 0u;
        if (findOrAddInput(extra.resource, extra.baseShift, extraGpuVa, extraIsUploadHeap, extraSlot) &&
            extra.syncUavBeforeRead && extraAllowUav) {
            addUavSync(extra.resource);
        }
    }
    bool allSlotsGpuImmutableUpload = (inputSlotCount > 0u);
    for (UINT s = 0u; s < inputSlotCount; ++s) {
        if (!inputSlots[s].isUploadHeap) {
            allSlotsGpuImmutableUpload = false;
            break;
        }
    }

    ID3D12Resource* jobTableRes = nullptr;
    UINT64 jobTableOffset = 0ull;
    void* jobTableCpu = nullptr;
    const HRESULT allocHr = AllocateBatchJobTableSlice(
        scratch, kLiveBatchTableBytes, jobTableRes, jobTableOffset, jobTableCpu);
    if (FAILED(allocHr)) {
        return allocHr;
    }

    BatchJobGpuDesc desc{};
    desc.kind = static_cast<UINT>(firstJob.options.kind);
    desc.strideBytes = firstJob.options.strideBytes;
    desc.payloadOffsetBytes = firstJob.options.payloadOffsetBytes;
    desc.maxRecords = firstJob.options.maxRecords;
    desc.srcArgsOffsetBytes = info.srcRelOffset;
    desc.dstArgsOffsetBytes = info.dstRelOffset;
    desc.flags = firstJob.options.flags |
        (firstJob.options.writeCountToScratch ? kInternalFlagWriteCount : 0u) |
        (firstJob.options.aheadWindow ? kInternalFlagAheadWindow : 0u) |
        (firstJob.options.clampWideDispatchAxis ? kInternalFlagClampWideDispatchAxis : 0u);
    desc.countOffsetBytes = info.countRelOffset;
    desc.maxDispatchMeshGroups = firstJob.options.maxDispatchMeshGroups;
    desc.srcSlot = srcSlot;
    desc.countSlot = countSlot;
    desc.firstGlobalRecord = 0u;

    auto* const jobsCpu = static_cast<uint8_t*>(jobTableCpu) + kLiveBatchHeaderBytes;
    std::memcpy(jobsCpu, &desc, sizeof(desc));
    const LiveBatchTableHeader header{1u, firstJob.options.maxRecords, 0u, 0u};
    std::memcpy(jobTableCpu, &header, sizeof(header));

    D3D12_RESOURCE_BARRIER preBarriers[kMaxBatchInputBuffers + 2u]{};
    UINT preBarrierCount = 0u;
    for (UINT u = 0u; u < uavSyncCount; ++u) {
        preBarriers[preBarrierCount++] = MakeUavBarrier(uavSyncResources[u]);
    }
    if (scratch.budgetDirtyUav_) {
        preBarriers[preBarrierCount++] = MakeUavBarrier(budget);
        scratch.budgetDirtyUav_ = false;
    }
    if (scratch.argumentState_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        preBarriers[preBarrierCount++] = MakeTransitionBarrier(
            args, scratch.argumentState_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        scratch.argumentState_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (preBarrierCount > 0u) {
        list->ResourceBarrier(preBarrierCount, preBarriers);
    }

    BatchClampRootConstants rootConstants{};
    rootConstants.jobCount = 0u;
    rootConstants.totalRecords = 0u;
    rootConstants.headerMode = 1u;

    list->SetPipelineState(batchPipeline_.Get());
    list->SetComputeRootSignature(batchRoot_.Get());
    list->SetComputeRoot32BitConstants(
        0u, static_cast<UINT>(sizeof(BatchClampRootConstants) / sizeof(UINT)), &rootConstants, 0u);
    list->SetComputeRootShaderResourceView(1u, scratch.batchJobTableGpuVa_ + jobTableOffset);

    for (UINT slot = 0u; slot < kMaxBatchInputBuffers; ++slot) {
        const UINT64 slotVa = (slot < inputSlotCount) ? inputSlots[slot].gpuVa : dummyGpuVa_;
        list->SetComputeRootShaderResourceView(2u + slot, slotVa);
    }
    list->SetComputeRootUnorderedAccessView(2u + kMaxBatchInputBuffers, scratch.argumentsGpuVa_);
    list->SetComputeRootUnorderedAccessView(3u + kMaxBatchInputBuffers, scratch.budgetGpuVa_);

    list->Dispatch(1u, 1u, 1u);

    const D3D12_RESOURCE_BARRIER postBarrier = MakeTransitionBarrier(
        args,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    list->ResourceBarrier(1u, &postBarrier);
    scratch.argumentState_ = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    scratch.budgetDirtyUav_ = true;
    scratch.InvalidateOverlappingWindows(firstJob.options.dstArgsOffsetBytes, info.scratchBytes);

    auto& live = *scratch.liveBatch_;
    live.open = true;
    live.gpuImmutableInputsOnly = allSlotsGpuImmutableUpload;
    live.epoch = epoch;
    live.recordingGeneration = recordingGeneration;
    live.ownerThreadId = ownerThreadId;
    live.jobTableResource = jobTableRes;
    live.headerCpu = jobTableCpu;
    live.jobsCpu = jobsCpu;
    live.jobCount = 1u;
    live.totalRecords = firstJob.options.maxRecords;
    live.inputCount = inputSlotCount;
    for (UINT s = 0u; s < inputSlotCount; ++s) {
        live.inputs[s] = ListScratch::LiveBatchInputKey{inputSlots[s].resource, inputSlots[s].baseShift};
    }
    live.dstRangeCount = 1u;
    live.dstRanges[0] = ListScratch::LiveBatchDstRange{
        firstJob.options.dstArgsOffsetBytes,
        firstJob.options.dstArgsOffsetBytes + info.scratchBytes
    };
    return S_OK;
}

HRESULT ScarlettIndirectClampPass::AppendLiveBatchJob(
    ListScratch& scratch,
    UINT64 epoch,
    UINT64 recordingGeneration,
    UINT32 ownerThreadId,
    const BatchJob& job) noexcept
{
    if (!scratch.liveBatch_) {
        return E_INVALIDARG;
    }
    auto& live = *scratch.liveBatch_;
    if (!live.open ||
        live.epoch != epoch ||
        live.recordingGeneration != recordingGeneration ||
        live.ownerThreadId != ownerThreadId ||
        !scratch.IsValid() ||
        !scratch.budgetReady_ ||
        scratch.argumentState_ != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
        !live.jobTableResource ||
        live.jobTableResource != scratch.batchJobTable_.Get() ||
        !live.headerCpu ||
        !live.jobsCpu ||
        !dummy_ ||
        live.jobCount == 0u ||
        live.jobCount >= kMaxBatchJobs ||
        job.options.maxRecords == 0u ||
        job.options.maxRecords > kMaxBatchTotalRecords ||
        live.totalRecords > (kMaxBatchTotalRecords - job.options.maxRecords)) {
        return E_INVALIDARG;
    }

    auto* const args = scratch.arguments_.Get();
    auto* const budget = scratch.budget_.Get();
    ValidatedJobInfo info{};
    if (!ValidateJobAgainstScratch(
            job, args, scratch.capacityBytes_, scratch.argumentsGpuVa_,
            budget, scratch.budgetGpuVa_, dummyGpuVa_, true, info)) {
        return E_INVALIDARG;
    }
    if (live.gpuImmutableInputsOnly &&
        (!info.srcIsUploadHeap || (info.hasCount && !info.countIsUploadHeap))) {
        return E_INVALIDARG;
    }

    const UINT64 dstStart = job.options.dstArgsOffsetBytes;
    const UINT64 dstEnd = dstStart + info.scratchBytes;
    for (UINT r = 0u; r < live.dstRangeCount; ++r) {
        if (RangesOverlap(dstStart, dstEnd, live.dstRanges[r].start, live.dstRanges[r].end)) {
            return E_INVALIDARG;
        }
    }

    UINT srcSlot = kMaxBatchInputBuffers;
    for (UINT s = 0u; s < live.inputCount; ++s) {
        if (live.inputs[s].resource == job.source && live.inputs[s].baseShift == info.srcBaseShift) {
            srcSlot = s;
            break;
        }
    }
    if (srcSlot >= live.inputCount) {
        return E_INVALIDARG;
    }

    UINT countSlot = 0u;
    if (info.hasCount) {
        countSlot = kMaxBatchInputBuffers;
        for (UINT s = 0u; s < live.inputCount; ++s) {
            if (live.inputs[s].resource == job.count && live.inputs[s].baseShift == info.countBaseShift) {
                countSlot = s;
                break;
            }
        }
        if (countSlot >= live.inputCount) {
            return E_INVALIDARG;
        }
    }

    BatchJobGpuDesc desc{};
    desc.kind = static_cast<UINT>(job.options.kind);
    desc.strideBytes = job.options.strideBytes;
    desc.payloadOffsetBytes = job.options.payloadOffsetBytes;
    desc.maxRecords = job.options.maxRecords;
    desc.srcArgsOffsetBytes = info.srcRelOffset;
    desc.dstArgsOffsetBytes = info.dstRelOffset;
    desc.flags = job.options.flags |
        (job.options.writeCountToScratch ? kInternalFlagWriteCount : 0u) |
        (job.options.aheadWindow ? kInternalFlagAheadWindow : 0u) |
        (job.options.clampWideDispatchAxis ? kInternalFlagClampWideDispatchAxis : 0u);
    desc.countOffsetBytes = info.countRelOffset;
    desc.maxDispatchMeshGroups = job.options.maxDispatchMeshGroups;
    desc.srcSlot = srcSlot;
    desc.countSlot = countSlot;
    desc.firstGlobalRecord = live.totalRecords;

    auto* const dstDesc = static_cast<uint8_t*>(live.jobsCpu) +
        static_cast<size_t>(live.jobCount) * sizeof(BatchJobGpuDesc);
    std::memcpy(dstDesc, &desc, sizeof(desc));

    live.dstRanges[live.dstRangeCount++] = ListScratch::LiveBatchDstRange{dstStart, dstEnd};
    live.jobCount += 1u;
    live.totalRecords += job.options.maxRecords;

    const LiveBatchTableHeader header{live.jobCount, live.totalRecords, 0u, 0u};
    std::memcpy(live.headerCpu, &header, sizeof(header));
    scratch.InvalidateOverlappingWindows(dstStart, info.scratchBytes);
    return S_OK;
}

void ScarlettIndirectClampPass::FinalizeListToCommon(
    ID3D12GraphicsCommandList* list,
    ListScratch& scratch) noexcept
{
    scratch.CloseLiveBatch();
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
    scratch.batchJobTableCursorBytes_ = 0u;
    scratch.retainedBatchJobTable_ = nullptr;
    scratch.budgetReady_ = false;
    scratch.budgetDirtyUav_ = false;
    scratch.InvalidateWindowCache();
}

} // namespace pc_compat
