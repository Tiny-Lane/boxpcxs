#pragma once

#include "buffer_readback_fixture.h"
#include "../../translated/translated_indirect_clamp.h"
#include "../../translated/compute_dispatch_geometry.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define PC_XS_INDIRECT_GAP_REQUIRE(cond)                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL native_indirect_gap line %d: %s\n",   \
                         __LINE__, #cond);                                   \
            return false;                                                    \
        }                                                                    \
    } while (false)

namespace pc_compat::test_fixtures {

// CPU-only geometry contract: wide-X segment arithmetic for the direct path
// must partition [1, kXboxMaxGroupsAxisX] exactly, stay overflow-safe at
// UINT_MAX, and agree with the fixed indirect segment slot count.
inline bool CheckNativeIndirectGeometryBoundaries()
{
    namespace geo = pc_compat::scarlett_compute;
    using Pass = pc_compat::ScarlettIndirectClampPass;

    PC_XS_INDIRECT_GAP_REQUIRE(Pass::kWideSegmentCount ==
        geo::WideDispatchSegmentCountX(geo::kXboxMaxGroupsAxisX));
    PC_XS_INDIRECT_GAP_REQUIRE(Pass::kWideDstStrideBytes ==
        Pass::kWideSegmentCount * Pass::kWideSegmentBytes);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::kXboxMaxGroupsAxisX == 1048576u);
    PC_XS_INDIRECT_GAP_REQUIRE(
        D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION == 65535u);

    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentCountX(0u) == 0u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentCountX(1u) == 1u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentCountX(65535u) == 1u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentCountX(65536u) == 2u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentCountX(1048576u) == 17u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentCountX(1048577u) == 17u);
    // (UINT_MAX + 65534) wraps in the naive form; the count must still hold.
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentCountX(0xFFFFFFFFu) == 65537u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentBaseX(16u) == 1048560u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentBaseX(17u) == 1114095u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentBaseX(0xFFFFFFFFu) == 0xFFFFFFFFu);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentSizeX(1048576u, 16u) == 16u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentSizeX(1048576u, 17u) == 0u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentSizeX(0u, 0u) == 0u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentSizeX(70000u, 0xFFFFFFFFu) == 0u);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentSizeX(0xFFFFFFFFu, 65536u) == 65535u);

    for (const UINT groupsX : std::array<UINT, 5>{1u, 65535u, 65536u, 70000u, 1048576u}) {
        const UINT count = geo::WideDispatchSegmentCountX(groupsX);
        UINT sum = 0u;
        for (UINT seg = 0u; seg < count; ++seg) {
            const UINT base = geo::WideDispatchSegmentBaseX(seg);
            const UINT size = geo::WideDispatchSegmentSizeX(groupsX, seg);
            PC_XS_INDIRECT_GAP_REQUIRE(base == seg * 65535u);
            PC_XS_INDIRECT_GAP_REQUIRE(size >= 1u && size <= 65535u);
            sum += size;
        }
        PC_XS_INDIRECT_GAP_REQUIRE(sum == groupsX);
        PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentSizeX(groupsX, count) == 0u);
    }

    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentationApplies(65536u, 1u, 1u, true));
    PC_XS_INDIRECT_GAP_REQUIRE(geo::WideDispatchSegmentationApplies(1048576u, 65535u, 65535u, true));
    PC_XS_INDIRECT_GAP_REQUIRE(!geo::WideDispatchSegmentationApplies(65535u, 1u, 1u, true));
    PC_XS_INDIRECT_GAP_REQUIRE(!geo::WideDispatchSegmentationApplies(1048577u, 1u, 1u, true));
    PC_XS_INDIRECT_GAP_REQUIRE(!geo::WideDispatchSegmentationApplies(65536u, 0u, 1u, true));
    PC_XS_INDIRECT_GAP_REQUIRE(!geo::WideDispatchSegmentationApplies(65536u, 1u, 65536u, true));
    PC_XS_INDIRECT_GAP_REQUIRE(!geo::WideDispatchSegmentationApplies(65536u, 1u, 1u, false));

    PC_XS_INDIRECT_GAP_REQUIRE(geo::ValidateTranslatedDispatchGroups(1u, 1u, 1u) == nullptr);
    PC_XS_INDIRECT_GAP_REQUIRE(geo::ValidateTranslatedDispatchGroups(65535u, 65535u, 65535u) == nullptr);
    const char* zeroReason = geo::ValidateTranslatedDispatchGroups(0u, 1u, 1u);
    PC_XS_INDIRECT_GAP_REQUIRE(zeroReason &&
        std::strcmp(zeroReason, "translated-zero-thread-groups") == 0);
    const char* limitReason = geo::ValidateTranslatedDispatchGroups(65536u, 1u, 1u);
    PC_XS_INDIRECT_GAP_REQUIRE(limitReason &&
        std::strcmp(limitReason, "translated-group-dimension-limit") == 0);
    const char* limitReasonY = geo::ValidateTranslatedDispatchGroups(1u, 65536u, 1u);
    PC_XS_INDIRECT_GAP_REQUIRE(limitReasonY &&
        std::strcmp(limitReasonY, "translated-group-dimension-limit") == 0);
    return true;
}

// GPU indirect-clamp gap coverage on a native desktop device:
//  - count input/output decoupling (base without written count; written
//    count without a count input; the same written count for wide segments)
//  - wide expansion combined with DispatchX per-record thread dimensions,
//    static thread dimensions, and unknown (all-zero) guest dimensions
//  - explicit E_INVALIDARG rejection of every unsupported wide/probe/pitch
//    combination, with a valid record still converting afterwards
//  - the per-batch record budget boundary (65536 accepted, +1 rejected)
inline bool CheckNativeIndirectGap(ID3D12Device* device)
{
    using Microsoft::WRL::ComPtr;
    using Pass = pc_compat::ScarlettIndirectClampPass;
    using Options = Pass::Options;
    if (!device) return false;

    CommandQueueFixture queue;
    PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
        queue.Initialize(device, D3D12_COMMAND_LIST_TYPE_DIRECT, true)));
    Pass pass(device, /*diagnosticBudget=*/true, /*argumentProbe=*/true);
    const UINT thread = static_cast<UINT>(GetCurrentThreadId());
    ID3D12GraphicsCommandList* list = nullptr;
    const D3D12_RANGE noWrite{0u, 0u};

    // --- Count decoupling -------------------------------------------------
    {
        constexpr UINT strideB = 12u;
        const UINT inputB[]{11u, 1u, 1u, 22u, 2u, 1u, 33u, 3u, 1u, 44u, 4u, 1u};
        UINT countB = 3u;
        ComPtr<ID3D12Resource> uploadB, countResB, readbackB;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateSeededUploadBuffer(
            device, inputB, sizeof(inputB), uploadB)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateSeededUploadBuffer(
            device, &countB, sizeof(countB), countResB)));
        constexpr UINT rbB = 384u;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateCommittedBuffer(device,
            D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, rbB, readbackB)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(queue.BeginRecording()));
        list = queue.List();

        auto makeOptsB = []() {
            Options o{};
            o.kind = pc_compat::IndirectArgumentKind::Dispatch;
            o.strideBytes = 12u;
            return o;
        };
        Pass::ListScratch scratchB;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.AcquireListScratch(4096u, scratchB)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.BeginList(scratchB, 9101u)));

        // Sentinel: record + active count min(3, 1) at bytes 48..63.
        Options b0 = makeOptsB();
        b0.maxRecords = 1u;
        b0.dstArgsOffsetBytes = 48u;
        b0.flags = Pass::kFlagHasCountBuffer;
        b0.writeCountToScratch = true;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.Record(list, scratchB, uploadB.Get(), countResB.Get(), b0)));

        // Counted with base 1 and no written count: 2 active of 4, and the
        // sentinel dword at byte 48 must survive untouched.
        Options b1 = makeOptsB();
        b1.maxRecords = 4u;
        b1.flags = Pass::kFlagHasCountBuffer;
        b1.countRecordBase = 1u;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.Record(list, scratchB, uploadB.Get(), countResB.Get(), b1)));

        // Written count without a count input: the value is maxRecords.
        Options b2 = makeOptsB();
        b2.maxRecords = 2u;
        b2.dstArgsOffsetBytes = 64u;
        b2.writeCountToScratch = true;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.Record(list, scratchB, uploadB.Get(), nullptr, b2)));

        // Wide written count without a count input: 17 segment slots.
        Options b3 = makeOptsB();
        b3.maxRecords = 1u;
        b3.srcArgsOffsetBytes = 2u * strideB;
        b3.dstArgsOffsetBytes = 96u;
        b3.dstStrideBytes = Pass::kWideDstStrideBytes;
        b3.flags = Pass::kFlagWideExpand;
        b3.writeCountToScratch = true;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.Record(list, scratchB, uploadB.Get(), nullptr, b3)));

        pass.FinalizeListToCommon(list, scratchB);
        RecordCopyCommonBufferToReadback(list, readbackB.Get(), 0ull,
            scratchB.Arguments(), 0ull, 372u);
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(queue.SubmitAndWait(30000u)));

        const D3D12_RANGE rbRangeB{0u, rbB};
        void* cpuB = nullptr;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(readbackB->Map(0u, &rbRangeB, &cpuB)) && cpuB);
        const auto* w = static_cast<const UINT*>(cpuB);
        PC_XS_INDIRECT_GAP_REQUIRE(w[0] == 11u && w[1] == 1u && w[2] == 1u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[3] == 22u && w[4] == 2u && w[5] == 1u);
        for (UINT i = 6u; i < 12u; ++i) PC_XS_INDIRECT_GAP_REQUIRE(w[i] == 0u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[12] == 11u && w[13] == 1u && w[14] == 1u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[15] == b0.maxRecords);
        PC_XS_INDIRECT_GAP_REQUIRE(w[16] == 11u && w[17] == 1u && w[18] == 1u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[19] == 22u && w[20] == 2u && w[21] == 1u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[22] == 2u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[24] == 0u && w[25] == 33u && w[26] == 3u && w[27] == 1u);
        for (UINT i = 28u; i < 92u; ++i) PC_XS_INDIRECT_GAP_REQUIRE(w[i] == 0u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[92] == Pass::kWideSegmentCount);
        readbackB->Unmap(0u, &noWrite);
    }

    // --- Wide expansion with thread-dimension conversion ------------------
    {
        const UINT dxInput[]{
            262140u, 2u, 1u, 0x20u,   // -> (65535,1,1) with dims (4,2,1)
            8u, 4u, 2u, 0x20u,        // -> (2,2,2)
            70000u, 1u, 1u, 0u,       // group counts as-is -> 2 segments
            262144u, 2u, 1u, 0x20u,   // -> (65536,1,1) -> 2 segments
            4u, 0u, 1u, 0x20u,        // zero Y threads -> all zero
        };
        const UINT l2Input[]{
            262144u, 1u, 1u,          // static dims (2,1,1) -> 131072 -> 3 segments
            131070u, 1u, 1u,          // -> 65535 -> 1 segment
            0u, 1u, 1u,               // -> zero
        };
        ComPtr<ID3D12Resource> dxUpload, l2Upload, readbackC;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateSeededUploadBuffer(
            device, dxInput, sizeof(dxInput), dxUpload)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateSeededUploadBuffer(
            device, l2Input, sizeof(l2Input), l2Upload)));
        constexpr UINT wideRecordsC = 10u;
        constexpr UINT wideBytesC = wideRecordsC * Pass::kWideDstStrideBytes;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateCommittedBuffer(device,
            D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, wideBytesC, readbackC)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(queue.BeginRecording()));
        list = queue.List();

        Pass::ListScratch scratchC;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.AcquireListScratch(8192u, scratchC)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.BeginList(scratchC, 9102u)));

        const Pass::LiveBatchInputSpec extrasC[]{
            {dxUpload.Get(), 0ull, false},
            {l2Upload.Get(), 0ull, false},
        };
        Pass::BatchJob jobC{};
        jobC.source = dxUpload.Get();
        jobC.options.kind = pc_compat::IndirectArgumentKind::Dispatch;
        jobC.options.strideBytes = 16u;
        jobC.options.maxRecords = 5u;
        jobC.options.flags = Pass::kFlagXboxDispatchX | Pass::kFlagWideExpand;
        jobC.options.dstStrideBytes = Pass::kWideDstStrideBytes;
        jobC.options.threadGroupSize = {4u, 2u, 1u};
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.OpenLiveBatch(
            list, scratchC, 9100u, 9102u, thread, extrasC, 2u, jobC)));

        Pass::BatchJob jobL2{};
        jobL2.source = l2Upload.Get();
        jobL2.options.kind = pc_compat::IndirectArgumentKind::Dispatch;
        jobL2.options.strideBytes = 12u;
        jobL2.options.maxRecords = 3u;
        jobL2.options.flags = Pass::kFlagWideExpand;
        jobL2.options.dispatchFlags = 0x20u;
        jobL2.options.dstStrideBytes = Pass::kWideDstStrideBytes;
        jobL2.options.threadGroupSize = {2u, 1u, 1u};
        jobL2.options.dstArgsOffsetBytes = 5u * Pass::kWideDstStrideBytes;
        PC_XS_INDIRECT_GAP_REQUIRE(scratchC.CheckLiveBatchAppend(
            9100u, 9102u, thread, jobL2) == Pass::LiveBatchAppendStatus::Ready);
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.AppendLiveBatchJob(scratchC, 9100u, 9102u, thread, jobL2)));

        // Unknown guest dimensions: the flagged record zeroes, the plain
        // group-count record still expands.
        Pass::BatchJob jobUnknown{};
        jobUnknown.source = dxUpload.Get();
        jobUnknown.options = jobC.options;
        jobUnknown.options.maxRecords = 2u;
        jobUnknown.options.srcArgsOffsetBytes = 16u;
        jobUnknown.options.dstArgsOffsetBytes = 8u * Pass::kWideDstStrideBytes;
        jobUnknown.options.threadGroupSize = {};
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.AppendLiveBatchJob(scratchC, 9100u, 9102u, thread, jobUnknown)));
        PC_XS_INDIRECT_GAP_REQUIRE(scratchC.LiveBatchJobCount() == 3u);
        PC_XS_INDIRECT_GAP_REQUIRE(scratchC.LiveBatchTotalRecords() == wideRecordsC);

        pass.FinalizeListToCommon(list, scratchC);
        RecordCopyCommonBufferToReadback(list, readbackC.Get(), 0ull,
            scratchC.Arguments(), 0ull, wideBytesC);
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(queue.SubmitAndWait(30000u)));

        std::vector<UINT> expectedC(wideBytesC / sizeof(UINT), 0u);
        const auto putSeg = [&expectedC](UINT ordinal, UINT seg, UINT base,
                                         UINT x, UINT y, UINT z) {
            UINT* dst = expectedC.data() + ordinal * 17u * 4u + seg * 4u;
            dst[0] = base; dst[1] = x; dst[2] = y; dst[3] = z;
        };
        putSeg(0u, 0u, 0u, 65535u, 1u, 1u);
        putSeg(1u, 0u, 0u, 2u, 2u, 2u);
        putSeg(2u, 0u, 0u, 65535u, 1u, 1u);
        putSeg(2u, 1u, 65535u, 4465u, 1u, 1u);
        putSeg(3u, 0u, 0u, 65535u, 1u, 1u);
        putSeg(3u, 1u, 65535u, 1u, 1u, 1u);
        putSeg(5u, 0u, 0u, 65535u, 1u, 1u);
        putSeg(5u, 1u, 65535u, 65535u, 1u, 1u);
        putSeg(5u, 2u, 131070u, 2u, 1u, 1u);
        putSeg(6u, 0u, 0u, 65535u, 1u, 1u);
        putSeg(9u, 0u, 0u, 65535u, 1u, 1u);
        putSeg(9u, 1u, 65535u, 4465u, 1u, 1u);

        const D3D12_RANGE rbRangeC{0u, wideBytesC};
        void* cpuC = nullptr;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(readbackC->Map(0u, &rbRangeC, &cpuC)) && cpuC);
        const bool sameC = std::memcmp(cpuC, expectedC.data(), wideBytesC) == 0;
        if (!sameC) {
            const auto* actual = static_cast<const UINT*>(cpuC);
            for (size_t i = 0u; i < expectedC.size(); ++i) {
                if (actual[i] != expectedC[i]) {
                    std::fprintf(stderr,
                        "FAIL native_indirect_gap wide segment word %llu: got %u expected %u\n",
                        static_cast<unsigned long long>(i), actual[i], expectedC[i]);
                    break;
                }
            }
        }
        readbackC->Unmap(0u, &noWrite);
        PC_XS_INDIRECT_GAP_REQUIRE(sameC);
    }

    // --- Explicit rejections, then a valid record and a wider pitch -------
    {
        const UINT dxInputD[]{7u, 1u, 1u, 9u, 1u, 1u, 11u, 1u, 1u, 13u, 1u, 1u};
        const UINT drawInputD[]{3u, 1u, 5u, 9u, 4u, 2u, 6u, 10u};
        UINT countD = 1u;
        ComPtr<ID3D12Resource> dxUploadD, drawUploadD, countResD, readbackD;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateSeededUploadBuffer(
            device, dxInputD, sizeof(dxInputD), dxUploadD)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateSeededUploadBuffer(
            device, drawInputD, sizeof(drawInputD), drawUploadD)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateSeededUploadBuffer(
            device, &countD, sizeof(countD), countResD)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateCommittedBuffer(device,
            D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, 128u, readbackD)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(queue.BeginRecording()));
        list = queue.List();

        Pass::ListScratch scratchD;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.AcquireListScratch(4096u, scratchD)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.BeginList(scratchD, 9103u)));

        auto baseD = []() {
            Options o{};
            o.kind = pc_compat::IndirectArgumentKind::Dispatch;
            o.strideBytes = 12u;
            o.maxRecords = 1u;
            return o;
        };
        // Baseline valid record (7,1,1) at dst 0.
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.Record(list, scratchD, dxUploadD.Get(), nullptr, baseD())));

        auto expectInvalid = [&](const Options& o, ID3D12Resource* countRes,
                                 const char* what) -> bool {
            const HRESULT hr = pass.Record(list, scratchD, dxUploadD.Get(), countRes, o);
            if (hr != E_INVALIDARG) {
                std::fprintf(stderr,
                    "FAIL native_indirect_gap reject %s: hr=0x%08lX expected E_INVALIDARG\n",
                    what, static_cast<unsigned long>(hr));
                return false;
            }
            return true;
        };

        Options bad = baseD();
        bad.strideBytes = 16u;
        bad.payloadOffsetBytes = 4u;
        bad.dstStrideBytes = Pass::kWideDstStrideBytes;
        bad.flags = Pass::kFlagWideExpand;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "wide payload offset"));

        bad = baseD();
        bad.dstStrideBytes = Pass::kWideDstStrideBytes;
        bad.flags = Pass::kFlagWideExpand | Pass::kFlagPreservePrefix;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "wide preserve prefix"));

        bad = baseD();
        bad.kind = pc_compat::IndirectArgumentKind::DispatchMesh;
        bad.dstStrideBytes = Pass::kWideDstStrideBytes;
        bad.flags = Pass::kFlagWideExpand;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "wide mesh kind"));

        bad = baseD();
        bad.dstStrideBytes = 16u;
        bad.flags = Pass::kFlagWideExpand;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "wide dst stride"));

        bad = baseD();
        bad.dstStrideBytes = Pass::kWideDstStrideBytes;
        bad.flags = Pass::kFlagWideExpand | Pass::kFlagArgumentProbe;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "wide argument probe"));

        bad = baseD();
        bad.flags = Pass::kFlagArgumentProbe | Pass::kFlagHasCountBuffer;
        bad.writeCountToScratch = true;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, countResD.Get(), "probe counted"));

        bad = baseD();
        bad.maxRecords = 2u;
        bad.flags = Pass::kFlagArgumentProbe;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "probe multi-record"));

        bad = baseD();
        bad.countRecordBase = 1u;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "record base without count"));

        bad = baseD();
        bad.maxRecords = 0u;
        bad.flags = Pass::kFlagHasCountBuffer;
        bad.writeCountToScratch = true;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, countResD.Get(), "written count zero records"));

        bad = baseD();
        bad.strideBytes = 16u;
        bad.dstStrideBytes = 8u;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "dst pitch below stride"));

        bad = baseD();
        bad.strideBytes = 16u;
        bad.dstStrideBytes = 18u;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "dst pitch unaligned"));

        bad = baseD();
        bad.threadGroupSize = {8u, 0u, 1u};
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "partial zero group size"));

        bad = baseD();
        bad.strideBytes = 16u;
        bad.dstStrideBytes = Pass::kWideDstStrideBytes;
        bad.flags = Pass::kFlagWideExpand | Pass::kFlagXboxMeshX;
        PC_XS_INDIRECT_GAP_REQUIRE(expectInvalid(bad, nullptr, "wide mesh-x flag on dispatch"));

        // The rejected attempts recorded nothing; a valid record converts.
        Options good = baseD();
        good.srcArgsOffsetBytes = 12u;
        good.dstArgsOffsetBytes = 12u;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.Record(list, scratchD, dxUploadD.Get(), nullptr, good)));

        // A destination pitch wider than the source stride is kept.
        Options pitch{};
        pitch.kind = pc_compat::IndirectArgumentKind::DrawInstanced;
        pitch.strideBytes = 16u;
        pitch.dstStrideBytes = 20u;
        pitch.maxRecords = 2u;
        pitch.dstArgsOffsetBytes = 64u;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.Record(list, scratchD, drawUploadD.Get(), nullptr, pitch)));

        pass.FinalizeListToCommon(list, scratchD);
        RecordCopyCommonBufferToReadback(list, readbackD.Get(), 0ull,
            scratchD.Arguments(), 0ull, 104u);
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(queue.SubmitAndWait(30000u)));

        const D3D12_RANGE rbRangeD{0u, 128u};
        void* cpuD = nullptr;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(readbackD->Map(0u, &rbRangeD, &cpuD)) && cpuD);
        const auto* w = static_cast<const UINT*>(cpuD);
        PC_XS_INDIRECT_GAP_REQUIRE(w[0] == 7u && w[1] == 1u && w[2] == 1u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[3] == 9u && w[4] == 1u && w[5] == 1u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[16] == 3u && w[17] == 1u && w[18] == 5u && w[19] == 9u);
        PC_XS_INDIRECT_GAP_REQUIRE(w[21] == 4u && w[22] == 2u && w[23] == 6u && w[24] == 10u);
        readbackD->Unmap(0u, &noWrite);
    }

    // --- Per-batch record budget boundary ---------------------------------
    {
        constexpr UINT recordsE = 65536u;
        constexpr UINT strideE = 16u;
        constexpr UINT bytesE = recordsE * strideE;
        ComPtr<ID3D12Resource> uploadE, readbackE;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateCommittedBuffer(device,
            D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, bytesE, uploadE)));
        {
            void* cpuE = nullptr;
            const D3D12_RANGE noReadE{0u, 0u};
            PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(uploadE->Map(0u, &noReadE, &cpuE)) && cpuE);
            std::memset(cpuE, 0, bytesE);
            auto* wordsE = static_cast<UINT*>(cpuE);
            wordsE[0] = 3u; wordsE[1] = 1u; wordsE[2] = 5u; wordsE[3] = 9u;
            UINT* lastE = wordsE + (recordsE - 1u) * (strideE / sizeof(UINT));
            lastE[0] = 4u; lastE[1] = 2u; lastE[2] = 6u; lastE[3] = 10u;
            const D3D12_RANGE writtenE{0u, static_cast<SIZE_T>(bytesE)};
            uploadE->Unmap(0u, &writtenE);
        }
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(CreateCommittedBuffer(device,
            D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, bytesE, readbackE)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(queue.BeginRecording()));
        list = queue.List();

        Pass::ListScratch scratchE;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.AcquireListScratch(2u * 1024u * 1024u, scratchE)));
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.BeginList(scratchE, 9104u)));

        Pass::BatchJob jobE{};
        jobE.source = uploadE.Get();
        jobE.options.kind = pc_compat::IndirectArgumentKind::DrawInstanced;
        jobE.options.strideBytes = strideE;
        jobE.options.maxRecords = recordsE - 1u;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(pass.OpenLiveBatch(
            list, scratchE, 9103u, 9104u, thread, nullptr, 0u, jobE)));
        PC_XS_INDIRECT_GAP_REQUIRE(scratchE.LiveBatchTotalRecords() == recordsE - 1u);

        Pass::BatchJob lastJobE = jobE;
        lastJobE.options.maxRecords = 1u;
        lastJobE.options.srcArgsOffsetBytes = static_cast<UINT64>(recordsE - 1u) * strideE;
        lastJobE.options.dstArgsOffsetBytes = static_cast<UINT64>(recordsE - 1u) * strideE;
        PC_XS_INDIRECT_GAP_REQUIRE(scratchE.CheckLiveBatchAppend(
            9103u, 9104u, thread, lastJobE) == Pass::LiveBatchAppendStatus::Ready);
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(
            pass.AppendLiveBatchJob(scratchE, 9103u, 9104u, thread, lastJobE)));
        PC_XS_INDIRECT_GAP_REQUIRE(scratchE.LiveBatchTotalRecords() == recordsE);
        PC_XS_INDIRECT_GAP_REQUIRE(scratchE.LiveBatchJobCount() == 2u);

        Pass::BatchJob overJobE = lastJobE;
        overJobE.options.srcArgsOffsetBytes = 0ull;
        overJobE.options.dstArgsOffsetBytes = bytesE;
        PC_XS_INDIRECT_GAP_REQUIRE(scratchE.CheckLiveBatchAppend(
            9103u, 9104u, thread, overJobE) == Pass::LiveBatchAppendStatus::InvalidOrFull);
        PC_XS_INDIRECT_GAP_REQUIRE(pass.AppendLiveBatchJob(
            scratchE, 9103u, 9104u, thread, overJobE) == E_INVALIDARG);
        PC_XS_INDIRECT_GAP_REQUIRE(scratchE.LiveBatchTotalRecords() == recordsE);

        pass.FinalizeListToCommon(list, scratchE);
        RecordCopyCommonBufferToReadback(list, readbackE.Get(), 0ull,
            scratchE.Arguments(), 0ull, bytesE);
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(queue.SubmitAndWait(30000u)));

        const D3D12_RANGE rbRangeE{0u, bytesE};
        void* cpuE2 = nullptr;
        PC_XS_INDIRECT_GAP_REQUIRE(SUCCEEDED(readbackE->Map(0u, &rbRangeE, &cpuE2)) && cpuE2);
        const auto* w = static_cast<const UINT*>(cpuE2);
        PC_XS_INDIRECT_GAP_REQUIRE(w[0] == 3u && w[1] == 1u && w[2] == 5u && w[3] == 9u);
        const UINT* lastW = w + (recordsE - 1u) * (strideE / sizeof(UINT));
        PC_XS_INDIRECT_GAP_REQUIRE(lastW[0] == 4u && lastW[1] == 2u &&
                                   lastW[2] == 6u && lastW[3] == 10u);
        readbackE->Unmap(0u, &noWrite);
    }

    return true;
}

} // namespace pc_compat::test_fixtures

#undef PC_XS_INDIRECT_GAP_REQUIRE
