#pragma once

namespace pc_compat {

// Both entry points use the same Xbox-to-D3D12 record conversion. The batch
// job table is populated before submission. Each record has its own output
// range, so conversion uses no global work counter or cross-job GPU ordering.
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
static const uint kMaxGroupsAxis = 65535u;
static const uint kMaxMeshGroups = 1u << 22;

RWByteAddressBuffer g_dstArgs : register(u0);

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

void ConvertRecord(Job job, uint record, uint activeCount)
{
    uint src = job.srcArgsOffsetBytes + record * job.strideBytes + job.payloadOffsetBytes;
    uint dst = job.dstArgsOffsetBytes + record * job.strideBytes;
    uint wordCount = job.kind == 0u ? 4u : (job.kind == 1u ? 5u : 3u);
    uint4 first = uint4(0u, 0u, 0u, 0u);
    uint last = 0u;
    if (record < activeCount) {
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
            }
            // Desktop cannot express a wider axis or an oversized mesh grid.
            // Clear the whole invalid command instead of executing a partial grid.
            if (any(first.xyz > kMaxGroupsAxis) ||
                (job.kind == 3u && all(first.xyz > 0u) &&
                 first.x * first.y > kMaxMeshGroups / max(1u, first.z))) {
                first.xyz = uint3(0u, 0u, 0u);
            }
        }
    }
    g_dstArgs.Store3(dst, first.xyz);
    if (wordCount >= 4u) {
        g_dstArgs.Store(dst + 12u, first.w);
    }
    if (wordCount == 5u) {
        g_dstArgs.Store(dst + 16u, last);
    }
    for (uint i = wordCount * 4u; i < job.strideBytes; i += 4u) {
        g_dstArgs.Store(dst + i, 0u);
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

[numthreads(256, 1, 1)]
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

    for (uint record = lane; record < header.y; record += 256u) {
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
        Job job = LoadJob(lo);
        ConvertRecord(job, record - job.firstRecord, gs_activeCount[lo]);
    }
}
#else
[numthreads(64, 1, 1)]
void Main(uint3 thread : SV_DispatchThreadID)
{
    uint record = thread.x;
    if (record >= g_job.maxRecords) {
        return;
    }
    uint activeCount = ActiveCount(g_job);
    if (record == 0u) {
        StoreCount(g_job, activeCount);
    }
    ConvertRecord(g_job, record, activeCount);
}
#endif
)hlsl";

} // namespace pc_compat
