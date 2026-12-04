#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <d3d12.h>
#include <wrl/client.h>

#include "../../memory/scarlett_resource_pool_core.h"
#include "../../../common/pc_compat_config.h"
#include "../../../common/runtime_context.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::gbuffer_pipeline_diag {

// Opt-in 1-frame GPU pipeline statistics (D3D12_QUERY_TYPE_PIPELINE_STATISTICS1) +
// indirect argument readback diagnostic for proving where missing geometry dies
// (indirect arg==0 vs MS 0 prims vs clipper 0 prims vs PS invocations).
// Strictly zero-overhead when PC_COMPAT_D3D12_DIAG_GBUFFER_FRAME is unset.

enum class DrawOpKind : uint8_t {
    DrawInstanced = 0u,
    DrawIndexed = 1u,
    DispatchMesh = 2u,
    IndirectDraw = 3u,
    IndirectIndexed = 4u,
    IndirectMesh = 5u,
};

inline const char* DrawOpKindName(DrawOpKind k) noexcept
{
    switch (k) {
    case DrawOpKind::DrawInstanced:   return "draw_inst";
    case DrawOpKind::DrawIndexed:     return "draw_idx";
    case DrawOpKind::DispatchMesh:    return "mesh";
    case DrawOpKind::IndirectDraw:    return "ind_draw";
    case DrawOpKind::IndirectIndexed: return "ind_idx";
    case DrawOpKind::IndirectMesh:    return "ind_mesh";
    }
    return "unknown";
}

inline UINT ReadTarget3dFrameEnv() noexcept
{
    wchar_t val[24]{};
    const DWORD n = ::GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_DIAG_GBUFFER_FRAME", val, static_cast<DWORD>(std::size(val)));
    if (n > 0u && n < std::size(val)) {
        const unsigned long parsed = std::wcstoul(val, nullptr, 10);
        if (parsed >= 1ul && parsed <= 100000ul) {
            return static_cast<UINT>(parsed);
        }
    }
    return 0u;
}

inline UINT Target3dFrame() noexcept
{
    if (pc_compat::runtime_context::IsTestProcess()) {
        return ReadTarget3dFrameEnv();
    }
    static const UINT s_frame = ReadTarget3dFrameEnv();
    return s_frame;
}

inline bool IsEnabled() noexcept
{
    return Target3dFrame() != 0u;
}

struct DrawMeta {
    uint64_t primarySha64 = 0ull;
    uint64_t psSha64 = 0ull;
    DrawOpKind opKind = DrawOpKind::DrawInstanced;
    uint8_t rtCount = 0u;
    uint8_t renderFlags = 0u;
    bool isIndirect = false;
    bool hasCount = false;
    uint16_t rtv0Fmt = 0u;
    uint16_t dsvFmt = 0u;
    uint32_t rtW = 0u;
    uint32_t rtH = 0u;
    uint32_t directX = 0u;
    uint32_t directY = 0u;
    uint32_t directZ = 0u;
    uint32_t maxCount = 0u;
};

struct AggKey {
    uint64_t primarySha64 = 0ull;
    uint64_t psSha64 = 0ull;
    uint8_t opKind = 0u;
    uint8_t rtCount = 0u;
    uint8_t renderFlags = 0u;
    uint16_t rtv0Fmt = 0u;
    uint16_t dsvFmt = 0u;

    bool operator==(const AggKey& o) const noexcept = default;
};

struct AggKeyHash {
    size_t operator()(const AggKey& k) const noexcept
    {
        uint64_t h = k.primarySha64 ^ (k.psSha64 * 0x9E3779B97F4A7C15ull);
        h ^= (static_cast<uint64_t>(k.opKind) << 0u) |
             (static_cast<uint64_t>(k.rtCount) << 8u) |
             (static_cast<uint64_t>(k.renderFlags) << 16u) |
             (static_cast<uint64_t>(k.rtv0Fmt) << 24u) |
             (static_cast<uint64_t>(k.dsvFmt) << 40u);
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return static_cast<size_t>(h);
    }
};

struct AggStats {
    uint64_t draws = 0ull;
    uint64_t zeroArgDraws = 0ull;
    uint64_t nonZeroArgDraws = 0ull;
    uint64_t sumArg0 = 0ull;
    uint64_t sumArg1 = 0ull;
    uint64_t sumArg2 = 0ull;
    uint64_t sumCount = 0ull;
    uint64_t maxArg0 = 0ull;
    uint64_t sumIaVerts = 0ull;
    uint64_t sumIaPrims = 0ull;
    uint64_t sumVs = 0ull;
    uint64_t sumMs = 0ull;
    uint64_t sumMsPrim = 0ull;
    uint64_t sumCInv = 0ull;
    uint64_t sumCPrim = 0ull;
    uint64_t sumPs = 0ull;
    uint64_t drawsMsNoPrim = 0ull;
    uint64_t drawsCInvNoCPrim = 0ull;
    uint64_t drawsCPrimNoPs = 0ull;
    uint64_t drawsWithPs = 0ull;
    uint32_t sampleRtW = 0u;
    uint32_t sampleRtH = 0u;
    uint32_t sampleArgs[6]{};
};

class Aggregator final {
public:
    static Aggregator& Instance() noexcept
    {
        static auto* s_inst = new Aggregator();
        return *s_inst;
    }

    void Absorb(
        UINT frame3d,
        bool usedStats1,
        const DrawMeta* metas,
        size_t drawCount,
        const uint8_t* statsBytes,
        size_t statStride,
        const uint32_t* argSlots) noexcept
    {
        if (!metas || drawCount == 0u || !statsBytes) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        capturedFrame_ = frame3d;
        usedStats1_ = usedStats1_ || usedStats1;
        ++retiredLists_;

        for (size_t i = 0u; i < drawCount; ++i) {
            uint64_t firstQword = UINT64_MAX;
            std::memcpy(&firstQword, statsBytes + i * statStride, sizeof(firstQword));
            if (firstQword == UINT64_MAX) {
                // Unexecuted command list sentinel; do not pollute report.
                ++skippedUnexecuted_;
                return;
            }
            uint64_t iaVerts = 0ull, iaPrims = 0ull, vsInv = 0ull;
            uint64_t cInv = 0ull, cPrim = 0ull, psInv = 0ull;
            uint64_t msInv = 0ull, msPrim = 0ull;
            if (usedStats1) {
                D3D12_QUERY_DATA_PIPELINE_STATISTICS1 s1{};
                std::memcpy(&s1, statsBytes + i * statStride, sizeof(s1));
                iaVerts = s1.IAVertices;
                iaPrims = s1.IAPrimitives;
                vsInv = s1.VSInvocations;
                cInv = s1.CInvocations;
                cPrim = s1.CPrimitives;
                psInv = s1.PSInvocations;
                msInv = s1.MSInvocations;
                msPrim = s1.MSPrimitives;
            } else {
                D3D12_QUERY_DATA_PIPELINE_STATISTICS s0{};
                std::memcpy(&s0, statsBytes + i * statStride, sizeof(s0));
                iaVerts = s0.IAVertices;
                iaPrims = s0.IAPrimitives;
                vsInv = s0.VSInvocations;
                cInv = s0.CInvocations;
                cPrim = s0.CPrimitives;
                psInv = s0.PSInvocations;
            }

            const DrawMeta& m = metas[i];
            uint32_t a[6]{};
            if (m.isIndirect && argSlots) {
                std::memcpy(a, argSlots + i * 6u, sizeof(a));
            } else {
                a[0] = m.directX;
                a[1] = m.directY;
                a[2] = m.directZ;
                a[5] = 1u;
            }
            const bool isMeshOp =
                (m.opKind == DrawOpKind::DispatchMesh || m.opKind == DrawOpKind::IndirectMesh);
            bool zeroArg = false;
            if (m.isIndirect && m.hasCount && a[5] == 0u) {
                zeroArg = true;
            } else if (isMeshOp) {
                zeroArg = (a[0] == 0u || a[1] == 0u || a[2] == 0u);
            } else {
                zeroArg = (a[0] == 0u || a[1] == 0u);
            }

            AggKey key{};
            key.primarySha64 = m.primarySha64;
            key.psSha64 = m.psSha64;
            key.opKind = static_cast<uint8_t>(m.opKind);
            key.rtCount = m.rtCount;
            key.renderFlags = m.renderFlags;
            key.rtv0Fmt = m.rtv0Fmt;
            key.dsvFmt = m.dsvFmt;

            auto& agg = groups_[key];
            if (agg.draws == 0ull) {
                agg.sampleRtW = m.rtW;
                agg.sampleRtH = m.rtH;
                std::memcpy(agg.sampleArgs, a, sizeof(a));
            }
            ++agg.draws;
            ++totalDraws_;
            if (zeroArg) {
                ++agg.zeroArgDraws;
            } else {
                ++agg.nonZeroArgDraws;
                if (agg.sampleArgs[0] == 0u && a[0] != 0u) {
                    std::memcpy(agg.sampleArgs, a, sizeof(a));
                }
            }
            agg.sumArg0 += a[0];
            agg.sumArg1 += a[1];
            agg.sumArg2 += a[2];
            agg.sumCount += m.hasCount ? a[5] : m.maxCount;
            if (a[0] > agg.maxArg0) {
                agg.maxArg0 = a[0];
            }
            agg.sumIaVerts += iaVerts;
            agg.sumIaPrims += iaPrims;
            agg.sumVs += vsInv;
            agg.sumMs += msInv;
            agg.sumMsPrim += msPrim;
            agg.sumCInv += cInv;
            agg.sumCPrim += cPrim;
            agg.sumPs += psInv;
            if (msInv > 0ull && msPrim == 0ull) ++agg.drawsMsNoPrim;
            if (cInv > 0ull && cPrim == 0ull) ++agg.drawsCInvNoCPrim;
            if (cPrim > 0ull && psInv == 0ull) ++agg.drawsCPrimNoPs;
            if (psInv > 0ull) ++agg.drawsWithPs;
        }
        dirty_ = true;
    }

    void FlushReport(bool forceWrite = false) noexcept
    try
    {
        if (!IsEnabled()) {
            return;
        }
        std::vector<std::pair<AggKey, AggStats>> rows;
        UINT frame3d = 0u;
        bool usedStats1 = false;
        uint64_t retiredLists = 0ull;
        uint64_t totalDraws = 0ull;
        uint64_t skippedUnexec = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!forceWrite && !dirty_) {
                return;
            }
            if (totalDraws_ == 0ull && !forceWrite) {
                return;
            }
            dirty_ = false;
            frame3d = capturedFrame_ ? capturedFrame_ : Target3dFrame();
            usedStats1 = usedStats1_;
            retiredLists = retiredLists_;
            totalDraws = totalDraws_;
            skippedUnexec = skippedUnexecuted_;
            rows.reserve(groups_.size());
            for (const auto& kv : groups_) {
                rows.push_back(kv);
            }
        }

        std::wstring outPath = ResolveOutputPath(frame3d);
        if (outPath.empty()) {
            return;
        }

        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            if (a.first.rtCount != b.first.rtCount) return a.first.rtCount > b.first.rtCount;
            if (a.second.draws != b.second.draws) return a.second.draws > b.second.draws;
            return a.first.primarySha64 < b.first.primarySha64;
        });

        uint64_t totZeroArg = 0ull, totMs = 0ull, totMsPrim = 0ull;
        uint64_t totVs = 0ull, totCInv = 0ull, totCPrim = 0ull, totPs = 0ull;
        uint64_t totMsNoPrim = 0ull, totCInvNoCPrim = 0ull, totCPrimNoPs = 0ull;
        for (const auto& [k, s] : rows) {
            (void)k;
            totZeroArg += s.zeroArgDraws;
            totVs += s.sumVs;
            totMs += s.sumMs;
            totMsPrim += s.sumMsPrim;
            totCInv += s.sumCInv;
            totCPrim += s.sumCPrim;
            totPs += s.sumPs;
            totMsNoPrim += s.drawsMsNoPrim;
            totCInvNoCPrim += s.drawsCInvNoCPrim;
            totCPrimNoPs += s.drawsCPrimNoPs;
        }

        std::string text;
        text.reserve(rows.size() * 256u + 512u);
        char buf[1024]{};
        int n = std::snprintf(
            buf, sizeof(buf),
            "[pc_compat][gbuffer_diag] frame3d=%u stats1=%u lists=%llu draws=%llu groups=%zu "
            "skippedUnexec=%llu zeroArgDraws=%llu msNoPrim=%llu cInvNoCPrim=%llu cPrimNoPs=%llu "
            "totals(vs=%llu ms=%llu msPrim=%llu cInv=%llu cPrim=%llu ps=%llu)\n",
            frame3d, usedStats1 ? 1u : 0u,
            static_cast<unsigned long long>(retiredLists),
            static_cast<unsigned long long>(totalDraws),
            rows.size(),
            static_cast<unsigned long long>(skippedUnexec),
            static_cast<unsigned long long>(totZeroArg),
            static_cast<unsigned long long>(totMsNoPrim),
            static_cast<unsigned long long>(totCInvNoCPrim),
            static_cast<unsigned long long>(totCPrimNoPs),
            static_cast<unsigned long long>(totVs),
            static_cast<unsigned long long>(totMs),
            static_cast<unsigned long long>(totMsPrim),
            static_cast<unsigned long long>(totCInv),
            static_cast<unsigned long long>(totCPrim),
            static_cast<unsigned long long>(totPs));
        if (n > 0) {
            const size_t appendLen = (std::min)(static_cast<size_t>(n), sizeof(buf) - 1u);
            text.append(buf, appendLen);
        }
        for (const auto& [k, s] : rows) {
            n = std::snprintf(
                buf, sizeof(buf),
                "[pc_compat][gbuffer_diag_group] op=%s sha=%016llX ps=%016llX "
                "rt=%u(fmt0=%u dsv=%u %ux%u) flags=0x%02X draws=%llu(zArg=%llu nzArg=%llu) "
                "argSum=(%llu,%llu,%llu cnt=%llu max0=%llu sample=%u,%u,%u,%u,%u cnt=%u) "
                "stats(iaV=%llu iaP=%llu vs=%llu ms=%llu msP=%llu cInv=%llu cP=%llu ps=%llu) "
                "drop(msNoP=%llu cNoP=%llu cNoPs=%llu psOk=%llu)\n",
                DrawOpKindName(static_cast<DrawOpKind>(k.opKind)),
                static_cast<unsigned long long>(k.primarySha64),
                static_cast<unsigned long long>(k.psSha64),
                static_cast<unsigned>(k.rtCount),
                static_cast<unsigned>(k.rtv0Fmt),
                static_cast<unsigned>(k.dsvFmt),
                static_cast<unsigned>(s.sampleRtW),
                static_cast<unsigned>(s.sampleRtH),
                static_cast<unsigned>(k.renderFlags),
                static_cast<unsigned long long>(s.draws),
                static_cast<unsigned long long>(s.zeroArgDraws),
                static_cast<unsigned long long>(s.nonZeroArgDraws),
                static_cast<unsigned long long>(s.sumArg0),
                static_cast<unsigned long long>(s.sumArg1),
                static_cast<unsigned long long>(s.sumArg2),
                static_cast<unsigned long long>(s.sumCount),
                static_cast<unsigned long long>(s.maxArg0),
                s.sampleArgs[0], s.sampleArgs[1], s.sampleArgs[2],
                s.sampleArgs[3], s.sampleArgs[4], s.sampleArgs[5],
                static_cast<unsigned long long>(s.sumIaVerts),
                static_cast<unsigned long long>(s.sumIaPrims),
                static_cast<unsigned long long>(s.sumVs),
                static_cast<unsigned long long>(s.sumMs),
                static_cast<unsigned long long>(s.sumMsPrim),
                static_cast<unsigned long long>(s.sumCInv),
                static_cast<unsigned long long>(s.sumCPrim),
                static_cast<unsigned long long>(s.sumPs),
                static_cast<unsigned long long>(s.drawsMsNoPrim),
                static_cast<unsigned long long>(s.drawsCInvNoCPrim),
                static_cast<unsigned long long>(s.drawsCPrimNoPs),
                static_cast<unsigned long long>(s.drawsWithPs));
            if (n > 0) {
                const size_t appendLen = (std::min)(static_cast<size_t>(n), sizeof(buf) - 1u);
                text.append(buf, appendLen);
            }
        }

        const std::wstring tmpPath = outPath + L".tmp";
        HANDLE h = ::CreateFileW(
            tmpPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            const BOOL ok = ::WriteFile(
                h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
            ::CloseHandle(h);
            if (ok && written == text.size()) {
                ::MoveFileExW(tmpPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING);
            } else {
                ::DeleteFileW(tmpPath.c_str());
            }
        }
    }
    catch (...) {
    }

private:
    static std::wstring ResolveOutputPath(UINT frame3d)
    {
        std::wstring telPath;
        if (pc_compat::ReadEnvString(L"PC_COMPAT_TELEMETRY_FILE", telPath) && !telPath.empty()) {
            return telPath + L".gbuffer_diag.txt";
        }
        std::wstring dir;
        if (pc_compat::ReadEnvString(L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_DIR", dir) && !dir.empty()) {
            wchar_t tail[64]{};
            std::swprintf(tail, std::size(tail), L"\\gbuffer_diag_f%04u.txt", frame3d);
            return dir + tail;
        }
        return {};
    }

    std::mutex mutex_;
    std::unordered_map<AggKey, AggStats, AggKeyHash> groups_;
    UINT capturedFrame_ = 0u;
    bool usedStats1_ = false;
    bool dirty_ = false;
    uint64_t retiredLists_ = 0ull;
    uint64_t totalDraws_ = 0ull;
    uint64_t skippedUnexecuted_ = 0ull;
};

struct DiagLease final : public IUnknown {
    static constexpr UINT kMaxDrawsPerList = 4096u;
    static constexpr UINT kArgSlotDwords = 6u;
    static constexpr UINT kArgSlotBytes = kArgSlotDwords * sizeof(uint32_t);

    std::atomic<ULONG> refs{1u};
    UINT frame3d = 0u;
    bool useStats1 = true;
    bool resolved = false;
    UINT statStride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
    UINT64 argBaseOffset = 0ull;
    UINT64 totalReadbackBytes = 0ull;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    std::vector<DrawMeta> metas;

    static DiagLease* Create(ID3D12Device* device, UINT frame) noexcept
    try
    {
        if (!device) return nullptr;
        auto* lease = new (std::nothrow) DiagLease();
        if (!lease) return nullptr;
        lease->frame3d = frame;

        D3D12_QUERY_HEAP_DESC qhDesc{};
        qhDesc.Count = kMaxDrawsPerList;
        qhDesc.NodeMask = 0u;
        qhDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1;
        lease->useStats1 = true;
        lease->statStride = static_cast<UINT>(sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1));
        if (FAILED(device->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(lease->queryHeap.GetAddressOf())))) {
            qhDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
            lease->useStats1 = false;
            lease->statStride = static_cast<UINT>(sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
            if (FAILED(device->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(lease->queryHeap.GetAddressOf())))) {
                delete lease;
                return nullptr;
            }
        }

        const UINT64 statsBytes =
            (static_cast<UINT64>(kMaxDrawsPerList) * lease->statStride + 255ull) & ~255ull;
        const UINT64 argBytes = static_cast<UINT64>(kMaxDrawsPerList) * kArgSlotBytes;
        lease->argBaseOffset = statsBytes;
        lease->totalReadbackBytes = statsBytes + argBytes;

        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        hp.CreationNodeMask = 1u;
        hp.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = lease->totalReadbackBytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(lease->readback.GetAddressOf())))) {
            delete lease;
            return nullptr;
        }
        // Initialize stats region with 0xFF sentinel so unsubmitted command lists are skipped.
        const D3D12_RANGE noRead{0u, 0u};
        void* mapped = nullptr;
        if (SUCCEEDED(lease->readback->Map(0u, &noRead, &mapped)) && mapped) {
            std::memset(mapped, 0xFF, static_cast<size_t>(lease->argBaseOffset));
            std::memset(static_cast<uint8_t*>(mapped) + lease->argBaseOffset, 0, static_cast<size_t>(argBytes));
            lease->readback->Unmap(0u, nullptr);
        }
        lease->metas.reserve(256u);
        return lease;
    }
    catch (...) {
        return nullptr;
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
        return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG rem = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            if (pool_core::IsProcessShuttingDown()) {
                static_cast<void>(queryHeap.Detach());
                static_cast<void>(readback.Detach());
            } else if (resolved && !metas.empty() && readback) {
                const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(totalReadbackBytes)};
                void* mapped = nullptr;
                if (SUCCEEDED(readback->Map(0u, &readRange, &mapped)) && mapped) {
                    const auto* base = static_cast<const uint8_t*>(mapped);
                    Aggregator::Instance().Absorb(
                        frame3d, useStats1, metas.data(), metas.size(),
                        base, statStride,
                        reinterpret_cast<const uint32_t*>(base + argBaseOffset));
                    const D3D12_RANGE noWrite{0u, 0u};
                    readback->Unmap(0u, &noWrite);
                    Aggregator::Instance().FlushReport(/*forceWrite=*/false);
                }
            }
            delete this;
        }
        return rem;
    }

    D3D12_QUERY_TYPE QueryType() const noexcept
    {
        return useStats1
            ? D3D12_QUERY_TYPE_PIPELINE_STATISTICS1
            : D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    }

    UINT BeginDraw(
        ID3D12GraphicsCommandList* cmd,
        const DrawMeta& meta,
        ID3D12Resource* clampedArgs = nullptr,
        UINT64 clampedOffset = 0ull,
        UINT argCopyBytes = 0u,
        ID3D12Resource* clampedCount = nullptr,
        UINT64 clampedCountOffset = 0ull) noexcept
    try
    {
        if (!cmd || !queryHeap || !readback || metas.size() >= kMaxDrawsPerList) {
            return UINT_MAX;
        }
        const UINT slot = static_cast<UINT>(metas.size());
        if (meta.isIndirect && clampedArgs && argCopyBytes > 0u) {
            const UINT copyBytes = (std::min)(argCopyBytes, 20u);
            D3D12_RESOURCE_BARRIER toCopy{};
            toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCopy.Transition.pResource = clampedArgs;
            toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cmd->ResourceBarrier(1u, &toCopy);

            const UINT64 dstOff = argBaseOffset + static_cast<UINT64>(slot) * kArgSlotBytes;
            cmd->CopyBufferRegion(readback.Get(), dstOff, clampedArgs, clampedOffset, copyBytes);
            if (meta.hasCount && clampedCount == clampedArgs) {
                cmd->CopyBufferRegion(readback.Get(), dstOff + 20ull, clampedArgs, clampedCountOffset, 4ull);
            }

            std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
            cmd->ResourceBarrier(1u, &toCopy);
        }
        metas.push_back(meta);
        cmd->BeginQuery(queryHeap.Get(), QueryType(), slot);
        return slot;
    }
    catch (...) {
        return UINT_MAX;
    }

    void EndDraw(ID3D12GraphicsCommandList* cmd, UINT slot) noexcept
    {
        if (cmd && queryHeap && slot != UINT_MAX) {
            cmd->EndQuery(queryHeap.Get(), QueryType(), slot);
        }
    }

    void Resolve(ID3D12GraphicsCommandList* cmd) noexcept
    {
        if (resolved || !cmd || !queryHeap || !readback || metas.empty()) {
            return;
        }
        cmd->ResolveQueryData(
            queryHeap.Get(), QueryType(), 0u, static_cast<UINT>(metas.size()),
            readback.Get(), 0ull);
        resolved = true;
    }
};

struct ActiveListKey {
    const void* listPtr = nullptr;
    UINT64 recordingGen = 0ull;
    bool operator==(const ActiveListKey& o) const noexcept = default;
};

struct ActiveListKeyHash {
    size_t operator()(const ActiveListKey& k) const noexcept
    {
        return (reinterpret_cast<uintptr_t>(k.listPtr) * 11400714819323198485ull) ^
               (k.recordingGen * 14029467366897019727ull);
    }
};

class ActiveLeaseMap final {
public:
    static ActiveLeaseMap& Instance() noexcept
    {
        static auto* s_inst = new ActiveLeaseMap();
        return *s_inst;
    }

    DiagLease* GetOrCreate(const void* listPtr, UINT64 recGen, ID3D12Device* dev, UINT frame) noexcept
    try
    {
        const ActiveListKey key{listPtr, recGen};
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(key);
        if (it != map_.end()) {
            return it->second.Get();
        }
        Microsoft::WRL::ComPtr<DiagLease> created;
        created.Attach(DiagLease::Create(dev, frame));
        if (!created) {
            return nullptr;
        }
        DiagLease* raw = created.Get();
        map_.emplace(key, std::move(created));
        return raw;
    }
    catch (...) {
        return nullptr;
    }

    Microsoft::WRL::ComPtr<DiagLease> Take(const void* listPtr, UINT64 recGen) noexcept
    {
        const ActiveListKey key{listPtr, recGen};
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(key);
        if (it == map_.end()) {
            return {};
        }
        Microsoft::WRL::ComPtr<DiagLease> out = std::move(it->second);
        map_.erase(it);
        return out;
    }

    void DetachAllOnExit() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& kv : map_) {
            static_cast<void>(kv.second.Detach());
        }
        map_.clear();
    }

private:
    std::mutex mutex_;
    std::unordered_map<ActiveListKey, Microsoft::WRL::ComPtr<DiagLease>, ActiveListKeyHash> map_;
};

struct ScopedDrawGuard {
    DiagLease* lease = nullptr;
    ID3D12GraphicsCommandList* cmd = nullptr;
    UINT slot = UINT_MAX;

    ScopedDrawGuard() noexcept = default;
    ScopedDrawGuard(const ScopedDrawGuard&) = delete;
    ScopedDrawGuard& operator=(const ScopedDrawGuard&) = delete;
    ScopedDrawGuard(ScopedDrawGuard&& o) noexcept
        : lease(o.lease), cmd(o.cmd), slot(o.slot)
    {
        o.lease = nullptr;
        o.cmd = nullptr;
        o.slot = UINT_MAX;
    }
    ScopedDrawGuard& operator=(ScopedDrawGuard&& o) noexcept
    {
        if (this != &o) {
            End();
            lease = o.lease;
            cmd = o.cmd;
            slot = o.slot;
            o.lease = nullptr;
            o.cmd = nullptr;
            o.slot = UINT_MAX;
        }
        return *this;
    }

    void End() noexcept
    {
        if (lease && cmd && slot != UINT_MAX) {
            lease->EndDraw(cmd, slot);
            slot = UINT_MAX;
        }
    }
    ~ScopedDrawGuard() noexcept { End(); }
};

inline ScopedDrawGuard BeginDrawIfTargetFrame(
    const void* listPtr,
    UINT64 recordingGen,
    ID3D12Device* device,
    ID3D12GraphicsCommandList* cmd,
    UINT cur3dFrame,
    UINT64 rtW,
    UINT rtH,
    bool hasDepth,
    UINT rtCount,
    DXGI_FORMAT rtv0Fmt,
    DXGI_FORMAT dsvFmt,
    uint8_t renderFlags,
    const uint8_t* primarySha256,
    const uint8_t* psSha256,
    DrawOpKind opKind,
    UINT directX,
    UINT directY,
    UINT directZ,
    UINT maxCount,
    bool isIndirect,
    bool hasCount,
    ID3D12Resource* clampedArgs = nullptr,
    UINT64 clampedArgPayloadOffset = 0ull,
    UINT argCopyBytes = 0u,
    ID3D12Resource* clampedCount = nullptr,
    UINT64 clampedCountOffset = 0ull) noexcept
{
    ScopedDrawGuard guard{};
    if (!IsEnabled()) [[likely]] {
        return guard;
    }
    const UINT target = Target3dFrame();
    if (cur3dFrame != target || !hasDepth || rtW < 640ull || rtH < 360u || !device || !cmd) {
        return guard;
    }
    DiagLease* lease = ActiveLeaseMap::Instance().GetOrCreate(listPtr, recordingGen, device, cur3dFrame);
    if (!lease) {
        return guard;
    }
    DrawMeta meta{};
    if (primarySha256) {
        std::memcpy(&meta.primarySha64, primarySha256, sizeof(meta.primarySha64));
    }
    if (psSha256) {
        std::memcpy(&meta.psSha64, psSha256, sizeof(meta.psSha64));
    }
    meta.opKind = opKind;
    meta.rtCount = static_cast<uint8_t>((std::min)(rtCount, 255u));
    meta.renderFlags = renderFlags;
    meta.isIndirect = isIndirect;
    meta.hasCount = hasCount;
    meta.rtv0Fmt = static_cast<uint16_t>(rtv0Fmt);
    meta.dsvFmt = static_cast<uint16_t>(dsvFmt);
    meta.rtW = static_cast<uint32_t>((std::min)(rtW, static_cast<UINT64>(UINT32_MAX)));
    meta.rtH = static_cast<uint32_t>(rtH);
    meta.directX = directX;
    meta.directY = directY;
    meta.directZ = directZ;
    meta.maxCount = maxCount;

    const UINT slot = lease->BeginDraw(
        cmd, meta, clampedArgs, clampedArgPayloadOffset, argCopyBytes,
        clampedCount, clampedCountOffset);
    if (slot != UINT_MAX) {
        guard.lease = lease;
        guard.cmd = cmd;
        guard.slot = slot;
    }
    return guard;
}

inline void FlushReport(bool isExit) noexcept
{
    if (!IsEnabled()) {
        return;
    }
    Aggregator::Instance().FlushReport(/*forceWrite=*/isExit);
    if (isExit) {
        ActiveLeaseMap::Instance().DetachAllOnExit();
    }
}

} // namespace pc_compat::d3d12_internal::gbuffer_pipeline_diag
