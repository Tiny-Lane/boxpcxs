#pragma once

namespace pc_compat {

// Unified batched Xbox-to-D3D12 indirect record conversion shader.
// Reads a persistently mapped job table (16-byte header + up to 256 x 68-byte
// job descriptors) and converts up to kMaxBatchInputBuffers input buffers into
// device-local scratch in a single 256-lane compute dispatch.
// Work counters (g_budget) are diagnostic only and never gate record admission.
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
    uint dstStrideBytes;
};

static const uint kHasCountBuffer = 1u;
static const uint kDispatchX = 2u;
static const uint kPreservePrefix = 4u;
static const uint kWriteCount = 8u;
static const uint kUseThreadDimensions = 0x20u;
static const uint kMaxGroupsAxisX = 1048576u;
static const uint kStandardMaxGroupsAxis = 65535u;
static const uint kMaxMeshGroups = 65535u;
static const uint kWideExpand = 1u << 29;
static const uint kWideSegments = 17u;
static const uint kWideSegPitch = 16u;
static const uint kMaxDraw = 1u << 23;
static const uint kMaxVertexInstances = 1u << 26;
static const uint kResetBudget = 1u << 31;

#define INDIRECT_GROUP_SIZE 256

ByteAddressBuffer g_jobTable : register(t0);
ByteAddressBuffer g_in0  : register(t1);
ByteAddressBuffer g_in1  : register(t2);
ByteAddressBuffer g_in2  : register(t3);
ByteAddressBuffer g_in3  : register(t4);
ByteAddressBuffer g_in4  : register(t5);
ByteAddressBuffer g_in5  : register(t6);
ByteAddressBuffer g_in6  : register(t7);
ByteAddressBuffer g_in7  : register(t8);
ByteAddressBuffer g_in8  : register(t9);
ByteAddressBuffer g_in9  : register(t10);
ByteAddressBuffer g_in10 : register(t11);
ByteAddressBuffer g_in11 : register(t12);
ByteAddressBuffer g_in12 : register(t13);
ByteAddressBuffer g_in13 : register(t14);
ByteAddressBuffer g_in14 : register(t15);
ByteAddressBuffer g_in15 : register(t16);
ByteAddressBuffer g_in16 : register(t17);
ByteAddressBuffer g_in17 : register(t18);
ByteAddressBuffer g_in18 : register(t19);
ByteAddressBuffer g_in19 : register(t20);

RWByteAddressBuffer g_dstArgs : register(u0);
#ifdef INDIRECT_DIAG_BUDGET
// DWORD 0: converted cost (modulo 2^32); DWORD 1: individually clamped records.
// Argument probes store the sampled input and converted XYZ in DWORDs 2..7.
RWByteAddressBuffer g_budget : register(u1);
groupshared uint2 gs_work[INDIRECT_GROUP_SIZE];

void NoteGroupWork(uint lane, uint validLanes, uint cost, bool limited)
{
    // A legal dispatch can use all 32 bits of the modulo cost counter.
    gs_work[lane] = uint2(cost, limited ? 1u : 0u);
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0u) {
        uint total = 0u;
        uint limitedCount = 0u;
        for (uint i = 0u; i < validLanes; ++i) {
            total += gs_work[i].x;
            limitedCount += gs_work[i].y;
        }
        uint ignored;
        if (total != 0u) g_budget.InterlockedAdd(0u, total, ignored);
        if (limitedCount != 0u) g_budget.InterlockedAdd(4u, limitedCount, ignored);
    }
    GroupMemoryBarrierWithGroupSync();
}
#endif

uint LoadInput(uint slot, uint offset)
{
    [branch]
    switch (slot) {
    case 0u:  return g_in0.Load(offset);
    case 1u:  return g_in1.Load(offset);
    case 2u:  return g_in2.Load(offset);
    case 3u:  return g_in3.Load(offset);
    case 4u:  return g_in4.Load(offset);
    case 5u:  return g_in5.Load(offset);
    case 6u:  return g_in6.Load(offset);
    case 7u:  return g_in7.Load(offset);
    case 8u:  return g_in8.Load(offset);
    case 9u:  return g_in9.Load(offset);
    case 10u: return g_in10.Load(offset);
    case 11u: return g_in11.Load(offset);
    case 12u: return g_in12.Load(offset);
    case 13u: return g_in13.Load(offset);
    case 14u: return g_in14.Load(offset);
    case 15u: return g_in15.Load(offset);
    case 16u: return g_in16.Load(offset);
    case 17u: return g_in17.Load(offset);
    case 18u: return g_in18.Load(offset);
    default:  return g_in19.Load(offset);
    }
}

// Count input and count output are independent: the record base only
// saturates the active count, and StoreCount below may run with or without
// a count buffer (active is then maxRecords).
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
    const bool preservePrefix = (job.flags & kPreservePrefix) != 0u;
    const bool wideExpand = (job.flags & kWideExpand) != 0u && job.kind == 2u;
    uint srcBase = job.srcArgsOffsetBytes + record * job.strideBytes;
    uint src = srcBase + job.payloadOffsetBytes;
    const uint dstStride = job.dstStrideBytes != 0u ? job.dstStrideBytes : job.strideBytes;
    uint dstBase = job.dstArgsOffsetBytes + record * dstStride;
    uint dst = preservePrefix ? (dstBase + job.payloadOffsetBytes) : dstBase;
    const bool draw = job.kind <= 1u;
    const uint wordCount = job.kind == 0u ? 4u : (job.kind == 1u ? 5u : 3u);
    uint4 first = uint4(0u, 0u, 0u, 0u);
    uint last = 0u;
    uint cost = 0u;
    bool limited = false;
    if (active) {
        first.x = LoadInput(job.srcSlot, src);
#ifdef INDIRECT_ARGUMENT_PROBE
        const bool sampleArgument = (job.flags & (1u << 30)) != 0u;
        uint3 input = uint3(first.x, 0u, 0u);
#endif
        if (draw) {
            first.y = LoadInput(job.srcSlot, src + 4u);
            first.zw = uint2(LoadInput(job.srcSlot, src + 8u), LoadInput(job.srcSlot, src + 12u));
            if (job.kind == 1u) {
                last = LoadInput(job.srcSlot, src + 16u);
            }
            if (first.x >= kMaxDraw) {
                first.xy = uint2(0u, 0u);
                limited = true;
            } else {
                uint instances = min(first.y, kMaxVertexInstances / max(first.x, 1u));
                limited = instances != first.y;
                first.y = instances;
                // 64-bit Start+Count envelopes in 32-bit lane math: reject
                // records whose vertex/index or instance range wraps UINT.
                const bool startWraps = first.z > 0xFFFFFFFFu - first.x;
                const bool instanceWraps = job.kind == 1u
                    ? (last > 0xFFFFFFFFu - first.y)
                    : (first.w > 0xFFFFFFFFu - first.y);
                if (startWraps || instanceWraps) {
                    first.xy = uint2(0u, 0u);
                    limited = true;
                }
                cost = first.x * first.y;
            }
        } else if (job.kind == 2u) {
            first.yz = uint2(LoadInput(job.srcSlot, src + 4u), LoadInput(job.srcSlot, src + 8u));
#ifdef INDIRECT_ARGUMENT_PROBE
            input.yz = first.yz;
#endif
            uint dispatchFlags = job.dispatchFlags;
            if ((job.flags & kDispatchX) != 0u) {
                dispatchFlags = LoadInput(job.srcSlot, src + 12u);
            }
            if ((dispatchFlags & kUseThreadDimensions) != 0u) {
                const uint3 dims = uint3(job.groupSizeX, job.groupSizeY, job.groupSizeZ);
                if (any(dims == 0u)) {
                    first.xyz = uint3(0u, 0u, 0u);
                    limited = true;
                } else {
                    first.xyz = uint3(DivideUp(first.x, dims.x), DivideUp(first.y, dims.y),
                                      DivideUp(first.z, dims.z));
                }
            }
            // Only the offset-bearing signature can execute a wider X axis.
            // Truncating a producer leaves later consumers with partial results.
            const uint maxX = wideExpand ? kMaxGroupsAxisX : kStandardMaxGroupsAxis;
            limited = limited || any(first.xyz > uint3(maxX, kStandardMaxGroupsAxis, kStandardMaxGroupsAxis));
            if (limited || any(first.xyz == 0u)) {
                first.xyz = uint3(0u, 0u, 0u);
            } else {
                // D3D12 constrains each dispatch axis. The product is only
                // a diagnostic and wraps independently of the emitted XYZ.
                cost = first.x * first.y * first.z * 64u;
            }
        } else if (first.x <= kMaxMeshGroups) {
            // Both console signatures use only X. CalcChunkOffsets can leave
            // Y and Z zero in the title's ordinary 12-byte Mesh record.
            first.yz = uint2(1u, 1u);
            cost = first.x * 128u;
        } else {
            first.x = 0u;
            limited = true;
        }
#ifdef INDIRECT_ARGUMENT_PROBE
        if (sampleArgument) {
            g_budget.Store3(8u, input);
            g_budget.Store3(20u, first.xyz);
        }
#endif
    }
#ifdef INDIRECT_DIAG_BUDGET
    NoteGroupWork(lane, validLanes, cost, limited);
#endif
    if (!valid) return;
    if (wideExpand) {
        // Wide X expansion: fixed segment slots; each active segment record is
        // [segmentBaseX, groupsX, groupsY, groupsZ], unused slots zeroed.
        uint remaining = first.x;
        for (uint seg = 0u; seg < kWideSegments; ++seg) {
            const uint segSize = min(remaining, kStandardMaxGroupsAxis);
            const uint4 rec = segSize > 0u
                ? uint4(seg * kStandardMaxGroupsAxis, segSize, first.y, first.z)
                : uint4(0u, 0u, 0u, 0u);
            g_dstArgs.Store4(dstBase + seg * kWideSegPitch, rec);
            remaining -= segSize;
        }
        return;
    }
    if (preservePrefix) {
        for (uint p = 0u; p < job.payloadOffsetBytes; p += 4u) {
            uint pref = active ? LoadInput(job.srcSlot, srcBase + p) : 0u;
            g_dstArgs.Store(dstBase + p, pref);
        }
    }
    g_dstArgs.Store3(dst, first.xyz);
    if (wordCount >= 4u) {
        g_dstArgs.Store(dst + 12u, first.w);
    }
    if (wordCount == 5u) {
        g_dstArgs.Store(dst + 16u, last);
    }
    if (preservePrefix) {
        for (uint i = job.payloadOffsetBytes + wordCount * 4u; i < job.strideBytes; i += 4u) {
            uint trail = active ? LoadInput(job.srcSlot, srcBase + i) : 0u;
            g_dstArgs.Store(dstBase + i, trail);
        }
    } else {
        const uint sourceBytes = job.strideBytes - job.payloadOffsetBytes;
        for (uint i = wordCount * 4u; i < job.strideBytes; i += 4u) {
            uint trail = 0u;
            if (active && i < sourceBytes) {
                trail = LoadInput(job.srcSlot, src + i);
            }
            g_dstArgs.Store(dstBase + i, trail);
        }
    }
}

void StoreCount(Job job, uint activeCount)
{
    if ((job.flags & kWriteCount) != 0u) {
        const uint dstStride = job.dstStrideBytes != 0u ? job.dstStrideBytes : job.strideBytes;
        const uint wide = (job.flags & kWideExpand) != 0u ? kWideSegments : 1u;
        g_dstArgs.Store(job.dstArgsOffsetBytes + job.maxRecords * dstStride, activeCount * wide);
    }
}

Job LoadJob(uint jobIndex)
{
    uint base = 16u + jobIndex * 68u;
    uint4 a = g_jobTable.Load4(base);
    uint4 b = g_jobTable.Load4(base + 16u);
    uint4 c = g_jobTable.Load4(base + 32u);
    uint4 d = g_jobTable.Load4(base + 48u);
    uint e = g_jobTable.Load(base + 64u);
    Job job = {a.x, a.y, a.z, a.w, b.x, b.y, b.z, b.w, c.x, c.y, c.z, c.w, d.x, d.y, d.z, d.w, e};
    return job;
}

groupshared uint gs_jobEnd[256];
groupshared uint gs_activeCount[256];

[numthreads(INDIRECT_GROUP_SIZE, 1, 1)]
void Main(uint lane : SV_GroupIndex)
{
    // header.x = jobCount, header.y = totalRecords, header.z = headerFlags (kResetBudget).
    uint3 header = g_jobTable.Load3(0u);
#ifdef INDIRECT_DIAG_BUDGET
    if (lane == 0u && (header.z & kResetBudget) != 0u) {
        g_budget.Store2(0u, uint2(0u, 0u));
    }
#endif
    if (lane < header.x) {
        Job job = LoadJob(lane);
        uint activeCount = ActiveCount(job);
        gs_jobEnd[lane] = job.firstRecord + job.maxRecords;
        gs_activeCount[lane] = activeCount;
        StoreCount(job, activeCount);
    }
#ifdef INDIRECT_DIAG_BUDGET
    AllMemoryBarrierWithGroupSync();
#else
    GroupMemoryBarrierWithGroupSync();
#endif

    for (uint base = 0u; base < header.y; base += INDIRECT_GROUP_SIZE) {
        uint validLanes = min((uint)INDIRECT_GROUP_SIZE, header.y - base);
        uint record = base + lane;
#ifndef INDIRECT_DIAG_BUDGET
        if (lane >= validLanes) {
            break;
        }
#endif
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
)hlsl";

} // namespace pc_compat
