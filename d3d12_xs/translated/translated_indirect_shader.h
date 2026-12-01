#pragma once

namespace pc_compat {

// Both entry points use the same Xbox-to-D3D12 record conversion. The batch
// job table is populated before submission. Both paths charge a bounded
// per-recording GPU work counter; the title's source buffers stay untouched.
inline constexpr char kIndirectConversionHlsl[] = R"hlsl(
struct Job
{
    uint kind;
    uint strideBytes;
    uint payloadOffsetBytes;
    uint maxRecords;
    uint srcArgsOffsetBytes;
    uint dstArgsOffsetBytes;
    uint flags;
    uint countOffsetBytes;
    uint countRecordBase;
    uint dispatchFlags;
    uint groupSizeX;
    uint groupSizeY;
    uint groupSizeZ;
    uint srcSlot;
    uint countSlot;
    uint firstRecord;
};

static const uint kHasCountBuffer = 1u;
static const uint kDispatchX = 2u;
static const uint kWriteCount = 8u;
static const uint kMeshX = 64u;
static const uint kUseThreadDimensions = 0x20u;
static const uint kMaxGroupsAxisX = 1048576u;
static const uint kMaxGroupsAxisYZ = 65535u;
static const uint kMaxMeshGroups = 65535u;
static const uint kMaxDraw = 1u << 23;
static const uint kMaxVertexInstances = 1u << 26;
static const uint kMaxComputeGroups = 1u << 20;
static const uint kListBudget = 1u << 27;
static const uint kResetBudget = 1u << 31;

RWByteAddressBuffer g_dstArgs : register(u0);
// DWORD 0: accepted cost; DWORD 1: rejected/clamped records.
RWByteAddressBuffer g_budget : register(u1);

#ifdef INDIRECT_BATCH
#define INDIRECT_GROUP_SIZE 256
#else
#define INDIRECT_GROUP_SIZE 64
#endif

// Cost never exceeds 2^26, leaving a bit for the original clamp diagnostic.
// All lanes, including inactive count-buffer records and tail lanes, must
// reach the barriers. Only lane zero touches the global budget.
static const uint kLimitedBit = 1u << 31;
groupshared uint gs_cost[INDIRECT_GROUP_SIZE];
groupshared uint gs_admitted[INDIRECT_GROUP_SIZE];
groupshared uint gs_allFit;

bool ChargeGroup(uint lane, uint validLanes, uint cost, bool limited)
{
    gs_cost[lane] = cost | (limited ? kLimitedBit : 0u);
    GroupMemoryBarrierWithGroupSync();

    if (lane == 0u) {
        uint total = 0u;
        uint originalLimited = 0u;
        // Saturate before overflow; a group may request many times the budget.
        for (uint i = 0u; i < validLanes; ++i) {
            uint packed = gs_cost[i];
            total = min(kListBudget + 1u, total + (packed & ~kLimitedBit));
            originalLimited += (packed & kLimitedBit) != 0u ? 1u : 0u;
        }
        uint limitedCount = originalLimited;
        gs_allFit = 1u;
        if (total != 0u) {
            uint old;
            g_budget.InterlockedOr(0u, 0u, old);
            [allow_uav_condition]
            while (true) {
                uint next = old;
                limitedCount = originalLimited;
                if (total <= kListBudget - old) {
                    // Common case: one CAS admits every lane.
                    next += total;
                    gs_allFit = 1u;
                } else {
                    gs_allFit = 0u;
                    // Preserve whole-record admission. A record that does
                    // not fit leaves the remainder for smaller later records.
                    for (uint j = 0u; j < validLanes; ++j) {
                        uint packed = gs_cost[j];
                        uint c = packed & ~kLimitedBit;
                        bool fits = c <= kListBudget - next;
                        gs_admitted[j] = fits ? 1u : 0u;
                        if (fits) {
                            next += c;
                        } else if ((packed & kLimitedBit) == 0u) {
                            ++limitedCount;
                        }
                    }
                }
                if (next == old) break;
                uint observed;
                g_budget.InterlockedCompareExchange(0u, old, next, observed);
                if (observed == old) break;
                old = observed;
            }
        }
        if (limitedCount != 0u) {
            uint ignored;
            g_budget.InterlockedAdd(4u, limitedCount, ignored);
        }
    }

    GroupMemoryBarrierWithGroupSync();
    bool accepted = true;
    if (lane < validLanes && gs_allFit == 0u) {
        accepted = gs_admitted[lane] != 0u;
    }
#ifdef INDIRECT_BATCH
    // The next uniform batch round reuses both shared arrays.
    GroupMemoryBarrierWithGroupSync();
#endif
    return accepted;
}

#ifdef INDIRECT_BATCH
ByteAddressBuffer g_jobTable : register(t0);
ByteAddressBuffer g_in0 : register(t1);
ByteAddressBuffer g_in1 : register(t2);
ByteAddressBuffer g_in2 : register(t3);
ByteAddressBuffer g_in3 : register(t4);
ByteAddressBuffer g_in4 : register(t5);
ByteAddressBuffer g_in5 : register(t6);
ByteAddressBuffer g_in6 : register(t7);
ByteAddressBuffer g_in7 : register(t8);

uint LoadInput(uint slot, uint offset)
{
    [branch]
    switch (slot) {
    case 0u: return g_in0.Load(offset);
    case 1u: return g_in1.Load(offset);
    case 2u: return g_in2.Load(offset);
    case 3u: return g_in3.Load(offset);
    case 4u: return g_in4.Load(offset);
    case 5u: return g_in5.Load(offset);
    case 6u: return g_in6.Load(offset);
    default: return g_in7.Load(offset);
    }
}
#else
cbuffer ClampParams : register(b0) { Job g_job; };
ByteAddressBuffer g_srcArgs : register(t0);
ByteAddressBuffer g_countBuf : register(t1);

uint LoadInput(uint slot, uint offset)
{
    return slot == 0u ? g_srcArgs.Load(offset) : g_countBuf.Load(offset);
}
#endif

uint ActiveCount(Job job)
{
    uint active = job.maxRecords;
    [branch]
    if ((job.flags & kHasCountBuffer) != 0u) {
        uint count = LoadInput(job.countSlot, job.countOffsetBytes);
        active = min(count - min(count, job.countRecordBase), active);
    }
    return active;
}

uint DivideUp(uint n, uint d)
{
    return n / d + (n % d != 0u ? 1u : 0u);
}

void ConvertRecord(Job job, uint record, uint activeCount, uint lane, uint validLanes)
{
    const bool valid = lane < validLanes;
    const bool active = valid && record < activeCount;
    uint src = job.srcArgsOffsetBytes + record * job.strideBytes + job.payloadOffsetBytes;
    uint dst = job.dstArgsOffsetBytes + record * job.strideBytes;
    uint wordCount = job.kind == 0u ? 4u : (job.kind == 1u ? 5u : 3u);
    uint4 first = uint4(0u, 0u, 0u, 0u);
    uint last = 0u;
    bool invalidDimensions = false;
    if (active) {
        first.x = LoadInput(job.srcSlot, src);
        if ((job.flags & kMeshX) == 0u) {
            first.y = LoadInput(job.srcSlot, src + 4u);
        }
        if (job.kind <= 1u) {
            first.zw = uint2(LoadInput(job.srcSlot, src + 8u), LoadInput(job.srcSlot, src + 12u));
            if (job.kind == 1u) {
                last = LoadInput(job.srcSlot, src + 16u);
            }
        } else {
            if ((job.flags & kMeshX) != 0u) {
                first.yz = uint2(1u, 1u);
            } else {
                first.z = LoadInput(job.srcSlot, src + 8u);
            }
            if (job.kind == 2u) {
                uint dispatchFlags = job.dispatchFlags;
                if ((job.flags & kDispatchX) != 0u) {
                    dispatchFlags = LoadInput(job.srcSlot, src + 12u);
                }
                if ((dispatchFlags & kUseThreadDimensions) != 0u) {
                    first.xyz = uint3(DivideUp(first.x, job.groupSizeX), DivideUp(first.y, job.groupSizeY),
                                      DivideUp(first.z, job.groupSizeZ));
                }
                // Compute dispatches (e.g. 1440p/4K 8x4 tile lighting) can exceed 65535
                // groups on X. Clamp X to 2^20 and Y/Z to 65535 instead of zeroing the
                // whole dispatch; zero only when any axis is 0 or total groups overflow.
                uint3 clamped = min(first.xyz, uint3(kMaxGroupsAxisX, kMaxGroupsAxisYZ, kMaxGroupsAxisYZ));
                if (any(clamped != first.xyz)) {
                    invalidDimensions = true;
                }
                first.xyz = clamped;
                if (any(first.xyz == 0u)) {
                    first.xyz = uint3(0u, 0u, 0u);
                }
            } else {
                // Unfilled mesh dispatch slots can hold values > 65535; zero them out.
                if (any(first.xyz > kMaxMeshGroups)) {
                    first.xyz = uint3(0u, 0u, 0u);
                    invalidDimensions = true;
                }
            }
        }
    }
    uint cost = 0u;
    bool limited = invalidDimensions;
    if (active) {
        if (job.kind <= 1u) {
            if (first.x >= kMaxDraw) {
                first = uint4(0u, 0u, 0u, 0u);
                last = 0u;
                limited = true;
            } else {
                uint instances = min(first.y, kMaxVertexInstances / max(first.x, 1u));
                limited = instances != first.y;
                first.y = instances;
                cost = first.x * instances;
            }
        } else if (all(first.xyz > 0u)) {
            uint maxGroups = job.kind == 2u ? kMaxComputeGroups : kMaxMeshGroups;
            // Divide before multiplying; malformed dimensions cannot wrap.
            if (first.x > maxGroups / first.y ||
                first.x * first.y > maxGroups / first.z) {
                first.xyz = uint3(0u, 0u, 0u);
                limited = true;
            } else {
                cost = first.x * first.y * first.z * (job.kind == 2u ? 64u : 128u);
            }
        }
    }
    const bool admitted = ChargeGroup(lane, validLanes, cost, limited);
    if (!valid) return;
    if (!admitted) {
        first = uint4(0u, 0u, 0u, 0u);
        last = 0u;
    }
    g_dstArgs.Store3(dst, first.xyz);
    if (wordCount >= 4u) {
        g_dstArgs.Store(dst + 12u, first.w);
    }
    if (wordCount == 5u) {
        g_dstArgs.Store(dst + 16u, last);
    }
    for (uint i = wordCount * 4u; i < job.strideBytes; i += 4u) {
        uint trail = 0u;
        if (active && (job.payloadOffsetBytes + i) < job.strideBytes) {
            trail = LoadInput(job.srcSlot, src + i);
        }
        g_dstArgs.Store(dst + i, trail);
    }
}

void StoreCount(Job job, uint activeCount)
{
    if ((job.flags & kWriteCount) != 0u) {
        g_dstArgs.Store(job.dstArgsOffsetBytes + job.maxRecords * job.strideBytes, activeCount);
    }
}

#ifdef INDIRECT_BATCH
Job LoadJob(uint jobIndex)
{
    uint base = 16u + jobIndex * 64u;
    uint4 a = g_jobTable.Load4(base);
    uint4 b = g_jobTable.Load4(base + 16u);
    uint4 c = g_jobTable.Load4(base + 32u);
    uint4 d = g_jobTable.Load4(base + 48u);
    Job job = {a.x, a.y, a.z, a.w, b.x, b.y, b.z, b.w, c.x, c.y, c.z, c.w, d.x, d.y, d.z, d.w};
    return job;
}

groupshared uint gs_jobEnd[256];
groupshared uint gs_activeCount[256];

[numthreads(INDIRECT_GROUP_SIZE, 1, 1)]
void Main(uint lane : SV_GroupIndex)
{
    uint2 header = g_jobTable.Load2(0u);
    if (lane < header.x) {
        Job job = LoadJob(lane);
        uint activeCount = ActiveCount(job);
        gs_jobEnd[lane] = job.firstRecord + job.maxRecords;
        gs_activeCount[lane] = activeCount;
        StoreCount(job, activeCount);
    }
    GroupMemoryBarrierWithGroupSync();

    // Keep the loop uniform even on the final partial round.
    for (uint base = 0u; base < header.y; base += INDIRECT_GROUP_SIZE) {
        uint validLanes = min((uint)INDIRECT_GROUP_SIZE, header.y - base);
        uint record = base + lane;
        Job job = (Job)0;
        uint localRecord = 0u;
        uint activeCount = 0u;
        if (lane < validLanes) {
            uint lo = 0u;
            uint hi = header.x - 1u;
            while (lo < hi) {
                uint mid = (lo + hi) >> 1u;
                if (record < gs_jobEnd[mid]) {
                    hi = mid;
                } else {
                    lo = mid + 1u;
                }
            }
            job = LoadJob(lo);
            localRecord = record - job.firstRecord;
            activeCount = gs_activeCount[lo];
        }
        ConvertRecord(job, localRecord, activeCount, lane, validLanes);
    }
}
#else
[numthreads(INDIRECT_GROUP_SIZE, 1, 1)]
void Main(uint3 thread : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
    uint record = thread.x;
    if ((g_job.flags & kResetBudget) != 0u) {
        if (record == 0u) g_budget.Store2(0u, uint2(0u, 0u));
        return;
    }
    uint base = record - lane;
    uint validLanes = min((uint)INDIRECT_GROUP_SIZE, g_job.maxRecords - min(base, g_job.maxRecords));
    uint activeCount = ActiveCount(g_job);
    if (record == 0u) {
        StoreCount(g_job, activeCount);
    }
    ConvertRecord(g_job, record, activeCount, lane, validLanes);
}
#endif
)hlsl";

} // namespace pc_compat
