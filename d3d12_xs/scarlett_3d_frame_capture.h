#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "scarlett_attachment_binding.h"
#include "scarlett_descriptor_reverse_map.h"
#include "material/scarlett_stream_parser.h"
#include "scarlett_sha256.h"
#include "scarlett_uma_upload.h"

namespace pc_compat {

// Env-gated single-frame 3D capture (PC_COMPAT_D3D12_CAPTURE_3D_PATH=<file>).
// Completely dormant (single relaxed atomic check) when env var is unset.
// Auto-arms on the first live 6-MRT bind (count == 6, 3D World G-Buffer after loading)
// and captures through 2 PresentX calls (1+ full 3D frame), then flushes & closes.
class Scarlett3DFrameCapture {
public:
    static Scarlett3DFrameCapture& Instance() noexcept
    {
        static Scarlett3DFrameCapture inst;
        return inst;
    }

    bool IsEnabled() const noexcept
    {
        return enabled_.load(std::memory_order_relaxed);
    }

    bool IsArmed() const noexcept
    {
        return state_.load(std::memory_order_acquire) == 1u;
    }

    void RegisterLargeFrameBuffer(const void* scarlettRes, UINT64 titleAddr, UINT64 widthBytes) noexcept
    {
        if (!scarlettRes || !titleAddr || widthBytes < (64ull << 20)) {
            return;
        }
        std::lock_guard<std::mutex> lock(psoMutex_);
        // Prefer and lock onto RAGE 9's primary 182,452,224-byte (0xAE00000) L0 frame buffer
        // so later 64 MB / 94 MB streaming buffers never overwrite its CPU base pointer.
        constexpr UINT64 kPrimaryFrameBufBytes = 182452224ull;
        if (largeFrameBufBytes_ == kPrimaryFrameBufBytes && widthBytes != kPrimaryFrameBufBytes) {
            return;
        }
        if (largeFrameBufRes_ != 0 && widthBytes < largeFrameBufBytes_ && widthBytes != kPrimaryFrameBufBytes) {
            return;
        }
        largeFrameBufRes_ = reinterpret_cast<UINT64>(scarlettRes);
        largeFrameBufCpuBase_ = TranslateScarlettUmaAlias(titleAddr);
        largeFrameBufBytes_ = widthBytes;
    }

    void RecordPso(const void* titlePso, const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
                   const void* /*unusedForensics*/ = nullptr) noexcept
    {
        if (!IsEnabled() || !titlePso || !stream.pPipelineStateSubobjectStream || stream.SizeInBytes != 0x2B0) {
            return;
        }
        const auto* bytes = static_cast<const uint8_t*>(stream.pPipelineStateSubobjectStream);
        auto readU32 = [bytes](size_t off) noexcept -> UINT {
            UINT v = 0;
            std::memcpy(&v, bytes + off, sizeof(v));
            return v;
        };
        auto readPtr = [bytes](size_t off) noexcept -> const void* {
            const void* p = nullptr;
            std::memcpy(&p, bytes + off, sizeof(p));
            return p;
        };
        auto readSize = [bytes](size_t off) noexcept -> SIZE_T {
            SIZE_T s = 0;
            std::memcpy(&s, bytes + off, sizeof(s));
            return s;
        };

        const void* rootPtr = readPtr(0x08);
        const UINT tag10 = readU32(0x10);
        const void* stage1Ptr = readPtr(0x18);
        const SIZE_T stage1Len = readSize(0x20);
        const UINT tag28 = readU32(0x28);
        const void* psPtr = readPtr(0x30);
        const SIZE_T psLen = readSize(0x38);
        const UINT tag40 = readU32(0x40);
        const UINT tag58 = readU32(0x58);
        const UINT tag70 = readU32(0x70);
        const UINT tag260 = readU32(0x260);
        const UINT tag280 = readU32(0x280);
        const UINT numRtv = readU32(0x2A4);
        const UINT dsvFmt = readU32(0x2AC);
        DXGI_FORMAT rtvs[8]{};
        std::memcpy(rtvs, bytes + 0x284, sizeof(rtvs));

        SigKey key{rootPtr, tag10, stage1Ptr, stage1Len, psPtr, psLen, numRtv,
                   numRtv > 0 ? static_cast<UINT>(rtvs[0]) : 0u, dsvFmt};
        try {
            std::shared_ptr<std::string> meta;
            {
                std::lock_guard<std::mutex> lock(psoMutex_);
                const auto it = bySig_.find(key);
                if (it != bySig_.end()) {
                    meta = it->second;
                }
            }
            if (!meta) {
                std::string s;
                char hdr[512]{};
                std::snprintf(hdr, sizeof(hdr),
                              "root=%p tags=[0x10=%u,0x28=%u,0x40=%u,0x58=%u,0x70=%u,0x260=%u,0x280=%u] "
                              "rt=%u rtv=[%u,%u,%u,%u,%u,%u] dsv=%u ",
                              rootPtr, tag10, tag28, tag40, tag58, tag70, tag260, tag280, numRtv,
                              static_cast<UINT>(rtvs[0]), static_cast<UINT>(rtvs[1]),
                              static_cast<UINT>(rtvs[2]), static_cast<UINT>(rtvs[3]),
                              static_cast<UINT>(rtvs[4]), static_cast<UINT>(rtvs[5]), dsvFmt);
                s += hdr;

                auto appendSha = [&](const char* label, const void* ptr, SIZE_T len) {
                    if (!ptr || len == 0 || len > 16u * 1024u * 1024u) {
                        char b[64]{};
                        std::snprintf(b, sizeof(b), "%s=none(%zu) ", label, static_cast<size_t>(len));
                        s += b;
                        return;
                    }
                    uint8_t digest[32]{};
                    ComputeSha256(ptr, len, digest);
                    char hex[65]{};
                    for (int i = 0; i < 32; ++i) {
                        std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
                    }
                    char b[128]{};
                    std::snprintf(b, sizeof(b), "%s=%s(%zu) ", label, hex, static_cast<size_t>(len));
                    s += b;
                };
                appendSha(tag10 == 0x18u ? "ms" : "vs", stage1Ptr, stage1Len);
                appendSha("ps", psPtr, psLen);

                const auto parsed = ParseScarlettGraphicsPipelineStream(stream);
                if (SUCCEEDED(parsed.parseStatus)) {
                    s += parsed.isMeshShader ? "stream_kind=MESH_SHADER" : "stream_kind=CLASSIC_VS_PS";
                } else {
                    s += "stream_kind=NON_CLASSIC_MS_OR_AS";
                }
                meta = std::make_shared<std::string>(std::move(s));
            }
            std::lock_guard<std::mutex> lock(psoMutex_);
            bySig_.emplace(key, meta);
            byPso_[titlePso] = std::move(meta);
        } catch (...) {
        }
    }

    void OnSetRenderTargets(const void* list, UINT count, SIZE_T firstRtvHandle, SIZE_T dsvHandle,
                            const ScarlettBoundAttachments& att) noexcept
    {
        if (!IsEnabled()) {
            return;
        }
        if (state_.load(std::memory_order_acquire) == 0u && count == 6u &&
            scenePresents_.load(std::memory_order_relaxed) >= skipScenePresents_) {
            ArmInternal();
        }
        if (!IsArmed()) {
            return;
        }
        std::string line;
        char hdr[160]{};
        std::snprintf(hdr, sizeof(hdr), "RTV tid=0x%lX list=%p cnt=%u h0=0x%llX dsvH=0x%llX",
                      GetCurrentThreadId(), list, count,
                      static_cast<unsigned long long>(firstRtvHandle),
                      static_cast<unsigned long long>(dsvHandle));
        line += hdr;
        for (UINT i = 0; i < att.count && i < att.color.size(); ++i) {
            AppendRes(line, " rt", i, att.color[i].resource.Get(), att.color[i].format);
        }
        if (att.depth.resource) {
            AppendRes(line, " dsv", UINT_MAX, att.depth.resource.Get(), att.depth.format);
        }
        WriteLine(line.c_str());
    }

    void OnBindPso(const void* list, const void* pso) noexcept
    {
        if (!IsArmed() || !pso) {
            return;
        }
        bool emitMeta = false;
        std::shared_ptr<std::string> meta;
        {
            std::lock_guard<std::mutex> lock(psoMutex_);
            if (dumpedPsos_.insert(pso).second) {
                emitMeta = true;
                const auto it = byPso_.find(pso);
                if (it != byPso_.end()) {
                    meta = it->second;
                }
            }
        }
        WriteFmt("BIND tid=0x%lX list=%p pso=%p", GetCurrentThreadId(), list, pso);
        if (emitMeta) {
            WriteFmt("PSO_META pso=%p %s", pso, meta ? meta->c_str() : "(unrecorded)");
        }
    }

    void OnRootTable(const void* list, const void* pso, UINT param, UINT64 baseDesc,
                     const ScarlettDescriptorReverseMap* revMap) noexcept
    {
        if (!IsArmed() || !baseDesc) {
            return;
        }
        bool alreadyExpanded = false;
        {
            uint64_t h = reinterpret_cast<uintptr_t>(pso);
            h ^= static_cast<uint64_t>(param) * 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= baseDesc * 0xbf58476d1ce4e5b9ull + (h << 6) + (h >> 2);
            std::lock_guard<std::mutex> lock(psoMutex_);
            alreadyExpanded = !dumpedTables_.insert(h).second;
        }
        if (alreadyExpanded) {
            WriteFmt("TBL tid=0x%lX list=%p pso=%p p=%u base=0x%llX (dup)",
                     GetCurrentThreadId(), list, pso, param, static_cast<unsigned long long>(baseDesc));
            return;
        }
        WriteFmt("TBL tid=0x%lX list=%p pso=%p p=%u base=0x%llX",
                 GetCurrentThreadId(), list, pso, param, static_cast<unsigned long long>(baseDesc));
        if (!revMap) {
            return;
        }
        struct SeenBuf {
            DescriptorProvenanceKind kind;
            const void* res;
            UINT fmt;
            UINT width;
            UINT firstSlot;
            UINT count;
        };
        std::vector<SeenBuf> seenBufs;
        for (UINT slot = 0; slot < 32u; ++slot) {
            DescriptorProvenance prov{};
            if (!revMap->ReadAndResolve(baseDesc, slot, prov)) {
                continue;
            }
            if (prov.kind == DescriptorProvenanceKind::Cbv) {
                std::string cbvLine;
                char hdr[192]{};
                std::snprintf(hdr, sizeof(hdr),
                              "  TBL_CBV p=%u slot=%u title=0x%llX(%uB) gpuVa=0x%llX(%uB)",
                              param, slot,
                              static_cast<unsigned long long>(prov.cbvTitleAddr), prov.cbvTitleSize,
                              static_cast<unsigned long long>(prov.cbvDesktopGpuVa), prov.cbvDesktopSize);
                cbvLine += hdr;
                AppendDwordsAndFloats(cbvLine, prov.cbvTitleAddr,
                                      prov.cbvTitleSize > 512u ? 512u : prov.cbvTitleSize);
                WriteLine(cbvLine.c_str());
            } else if (prov.kind == DescriptorProvenanceKind::Srv ||
                       prov.kind == DescriptorProvenanceKind::Uav) {
                const char* k = prov.kind == DescriptorProvenanceKind::Srv ? "TBL_SRV" : "TBL_UAV";
                if (prov.srvDimension == D3D12_SRV_DIMENSION_BUFFER) {
                    bool merged = false;
                    for (auto& sb : seenBufs) {
                        if (sb.kind == prov.kind && sb.res == prov.srvResource.Get() &&
                            sb.fmt == static_cast<UINT>(prov.srvFormat) && sb.width == prov.srvWidth) {
                            ++sb.count;
                            merged = true;
                            break;
                        }
                    }
                    if (!merged) {
                        seenBufs.push_back(SeenBuf{prov.kind, prov.srvResource.Get(),
                                                   static_cast<UINT>(prov.srvFormat), prov.srvWidth, slot, 1u});
                    }
                } else {
                    WriteFmt("  %s p=%u slot=%u res=%p title=0x%llX fmt=%u dim=%u size=%ux%u",
                             k, param, slot, prov.srvResource.Get(),
                             static_cast<unsigned long long>(prov.srvTitleAddr),
                             static_cast<UINT>(prov.srvFormat),
                             static_cast<UINT>(prov.srvDimension),
                             prov.srvWidth, prov.srvHeight);
                }
            }
        }
        for (const auto& sb : seenBufs) {
            const char* k = sb.kind == DescriptorProvenanceKind::Srv ? "TBL_SRV" : "TBL_UAV";
            WriteFmt("  %s p=%u slot=%u(x%u) res=%p fmt=%u dim=1 size=%ux1",
                     k, param, sb.firstSlot, sb.count, sb.res, sb.fmt, sb.width);
        }
    }

    void OnRootVa(const void* list, const char* tag, const void* pso, UINT param, UINT64 va) noexcept
    {
        if (!IsArmed()) {
            return;
        }
        if (tag && std::strcmp(tag, "SRV160") == 0) {
            std::lock_guard<std::mutex> lock(psoMutex_);
            listProbeState_[list].lastSrv160Va = va;
            listProbeState_[list].lastSrv160Param = param;
        }
        std::string line;
        char hdr[160]{};
        std::snprintf(hdr, sizeof(hdr), "ROOT_%s tid=0x%lX list=%p pso=%p p=%u va=0x%llX",
                      tag, GetCurrentThreadId(), list, pso, param, static_cast<unsigned long long>(va));
        line += hdr;
        if (va >= 0x10000ull) {
            AppendDwordsAndFloats(line, va, 64u);
        }
        WriteLine(line.c_str());
    }

    void OnRootConstants(const void* list, const void* pso, UINT param, UINT numVals,
                         const void* dataPtr, UINT destOff) noexcept
    {
        if (!IsArmed()) {
            return;
        }
        if (dataPtr && numVals > 0u) {
            UINT32 vals[2]{};
            SIZE_T got = 0;
            const SIZE_T want = (numVals >= 2u ? 2u : 1u) * sizeof(UINT32);
            if (ReadProcessMemory(GetCurrentProcess(), dataPtr, vals, want, &got) && got >= 4u) {
                std::lock_guard<std::mutex> lock(psoMutex_);
                auto& st = listProbeState_[list];
                st.lastC32Param = param;
                st.lastC32Dw0 = vals[0];
                st.lastC32Dw1 = (got >= 8u) ? vals[1] : 0u;
                st.hasC32 = true;
            }
        }
        std::string line;
        char hdr[160]{};
        std::snprintf(hdr, sizeof(hdr), "ROOT_C32 tid=0x%lX list=%p pso=%p p=%u n=%u off=%u",
                      GetCurrentThreadId(), list, pso, param, numVals, destOff);
        line += hdr;
        if (dataPtr && numVals > 0u) {
            const UINT bytes = (numVals > 16u ? 16u : numVals) * 4u;
            AppendDwordsAndFloats(line, reinterpret_cast<UINT64>(dataPtr), bytes);
        }
        WriteLine(line.c_str());
    }

    void OnDraw60(const void* list, const void* pso, const ScarlettBoundAttachments& att,
                  UINT verts, UINT inst, UINT startV, UINT startInst,
                  UINT64 vbVa, UINT vbStride) noexcept
    {
        if (!IsArmed()) {
            return;
        }
        std::string line;
        char hdr[220]{};
        std::snprintf(hdr, sizeof(hdr),
                      "DRAW60 tid=0x%lX list=%p pso=%p verts=%u inst=%u sv=%u si=%u vb=0x%llX(s=%u)",
                      GetCurrentThreadId(), list, pso, verts, inst, startV, startInst,
                      static_cast<unsigned long long>(vbVa), vbStride);
        line += hdr;
        if (att.count > 0u) {
            AppendRes(line, " rt", 0u, att.color[0].resource.Get(), att.color[0].format);
        }
        if (att.depth.resource) {
            AppendRes(line, " dsv", UINT_MAX, att.depth.resource.Get(), att.depth.format);
        }
        WriteLine(line.c_str());
    }

    void OnDraw68(const void* list, const void* pso, const ScarlettBoundAttachments& att,
                  UINT idxCnt, UINT inst, UINT startI, INT baseV, UINT startInst,
                  UINT64 vbVa, UINT vbStride, UINT64 ibVa) noexcept
    {
        if (!IsArmed()) {
            return;
        }
        std::string line;
        char hdr[256]{};
        std::snprintf(hdr, sizeof(hdr),
                      "DRAW68 tid=0x%lX list=%p pso=%p idx=%u inst=%u si=%u bv=%d sinst=%u vb=0x%llX(s=%u) ib=0x%llX",
                      GetCurrentThreadId(), list, pso, idxCnt, inst, startI, baseV, startInst,
                      static_cast<unsigned long long>(vbVa), vbStride,
                      static_cast<unsigned long long>(ibVa));
        line += hdr;
        if (att.count > 0u) {
            AppendRes(line, " rt", 0u, att.color[0].resource.Get(), att.color[0].format);
        }
        if (att.depth.resource) {
            AppendRes(line, " dsv", UINT_MAX, att.depth.resource.Get(), att.depth.format);
        }
        WriteLine(line.c_str());
    }

    void OnIndirect1E8(const void* list, const void* pso, const ScarlettBoundAttachments& att,
                       UINT64 cmdSig, UINT64 maxCount, UINT64 argBuf, UINT64 argOff,
                       UINT64 countBuf, UINT64 countOff) noexcept
    {
        if (!IsArmed()) {
            return;
        }
        std::string line;
        char hdr[256]{};
        std::snprintf(hdr, sizeof(hdr),
                      "INDIRECT1E8 tid=0x%lX list=%p pso=%p sig=0x%llX max=%llu argBuf=0x%llX+0x%llX cntBuf=0x%llX+0x%llX",
                      GetCurrentThreadId(), list, pso,
                      static_cast<unsigned long long>(cmdSig),
                      static_cast<unsigned long long>(maxCount),
                      static_cast<unsigned long long>(argBuf),
                      static_cast<unsigned long long>(argOff),
                      static_cast<unsigned long long>(countBuf),
                      static_cast<unsigned long long>(countOff));
        line += hdr;
        if (att.count > 0u) {
            AppendRes(line, " rt", 0u, att.color[0].resource.Get(), att.color[0].format);
        }
        if (att.depth.resource) {
            AppendRes(line, " dsv", UINT_MAX, att.depth.resource.Get(), att.depth.format);
        }
        WriteLine(line.c_str());
        if (att.count >= 3u) {
            MaybeEmitMeshProbe(list, pso, "INDIRECT1E8", att.count, argBuf, argOff);
        }
        MaybeEmitCullHeaderProbe(argBuf, argOff);
    }

    void OnDispatchMesh408(const void* list, const void* pso, const ScarlettBoundAttachments& att,
                           UINT64 gx, UINT64 gy, UINT64 gz, UINT64 extra) noexcept
    {
        if (!IsArmed()) {
            return;
        }
        std::string line;
        char hdr[220]{};
        std::snprintf(hdr, sizeof(hdr),
                      "MESH408 tid=0x%lX list=%p pso=%p groups=(%llu,%llu,%llu) extra=0x%llX",
                      GetCurrentThreadId(), list, pso,
                      static_cast<unsigned long long>(gx),
                      static_cast<unsigned long long>(gy),
                      static_cast<unsigned long long>(gz),
                      static_cast<unsigned long long>(extra));
        line += hdr;
        if (att.count > 0u) {
            AppendRes(line, " rt", 0u, att.color[0].resource.Get(), att.color[0].format);
        }
        if (att.depth.resource) {
            AppendRes(line, " dsv", UINT_MAX, att.depth.resource.Get(), att.depth.format);
        }
        WriteLine(line.c_str());
        if (att.count >= 3u) {
            MaybeEmitMeshProbe(list, pso, "MESH408", att.count, 0ull, 0ull);
        }
    }

    void OnTranslatedOutput(const void* list, const void* pso, const ScarlettBoundAttachments& attachments,
                            UINT targetCount, const std::array<uint8_t, 32>& pixelHash, bool indirect) noexcept
    {
        if (IsArmed() && targetCount != 0u && attachments.count != 0u && attachments.color[0].resource) {
            WriteFmt("TRANSLATED_OUTPUT list=%p pso=%p native=%p targets=%u fmt=%u indirect=%u "
                     "ps=%02x%02x%02x%02x%02x%02x%02x%02x",
                list, pso, attachments.color[0].resource.Get(), targetCount, attachments.color[0].format,
                indirect ? 1u : 0u, unsigned(pixelHash[0]), unsigned(pixelHash[1]), unsigned(pixelHash[2]),
                unsigned(pixelHash[3]), unsigned(pixelHash[4]), unsigned(pixelHash[5]), unsigned(pixelHash[6]),
                unsigned(pixelHash[7]));
        }
    }

    void OnTargetClear(const void* list, const void* native, const std::array<float, 4>& color) noexcept
    {
        if (IsArmed()) {
            WriteFmt("TARGET_CLEAR list=%p native=%p color=(%.4f,%.4f,%.4f,%.4f)",
                list, native, color[0], color[1], color[2], color[3]);
        }
    }

    void OnSubmit(const void* queue, const void* list, UINT64 generation) noexcept
    {
        if (IsArmed()) {
            WriteFmt("SUBMIT queue=%p list=%p gen=%llu", queue, list, static_cast<unsigned long long>(generation));
        }
    }

    void OnPresent(UINT planeCount, const void* firstRes, const void* native, UINT64 frame,
                   bool sceneWork) noexcept
    {
        if (sceneWork && skipScenePresents_ != 0u && state_.load(std::memory_order_relaxed) == 0u) {
            scenePresents_.fetch_add(1u, std::memory_order_relaxed);
        }
        if (!IsArmed()) {
            return;
        }
        const uint32_t seen = presentsCaptured_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        WriteFmt("PRESENT #%u frame=%llu tid=0x%lX planes=%u firstRes=%p native=%p",
                 seen, static_cast<unsigned long long>(frame), GetCurrentThreadId(), planeCount, firstRes, native);
        if (seen >= 2u) {
            DisarmAndClose();
        }
    }

    void WriteRawLine(const char* line) noexcept
    {
        if (IsArmed() && line) {
            WriteLine(line);
        }
    }

private:
    struct SigKey {
        const void* root = nullptr;
        UINT tag10 = 0;
        const void* s1Ptr = nullptr;
        SIZE_T s1Len = 0;
        const void* psPtr = nullptr;
        SIZE_T psLen = 0;
        UINT numRtv = 0;
        UINT rtv0 = 0;
        UINT dsv = 0;
        bool operator==(const SigKey&) const noexcept = default;
    };
    struct SigHash {
        size_t operator()(const SigKey& k) const noexcept
        {
            size_t h = std::hash<const void*>{}(k.root);
            auto mix = [&](size_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
            mix(k.tag10);
            mix(std::hash<const void*>{}(k.s1Ptr));
            mix(k.s1Len);
            mix(std::hash<const void*>{}(k.psPtr));
            mix(k.psLen);
            mix((static_cast<size_t>(k.numRtv) << 24) ^ (static_cast<size_t>(k.rtv0) << 12) ^ k.dsv);
            return h;
        }
    };

    Scarlett3DFrameCapture() noexcept
    {
        wchar_t buf[MAX_PATH]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_CAPTURE_3D_PATH", buf, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            path_.assign(buf, len);
            wchar_t skip[16]{};
            const DWORD skipLen = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_CAPTURE_3D_SKIP", skip, ARRAYSIZE(skip));
            if (skipLen != 0u && skipLen < ARRAYSIZE(skip)) {
                skipScenePresents_ = static_cast<UINT>((std::min)(wcstoul(skip, nullptr, 10), 300ul));
            }
            enabled_.store(true, std::memory_order_release);
        }
    }

    ~Scarlett3DFrameCapture()
    {
        DisarmAndClose();
    }

    void ArmInternal() noexcept
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        if (state_.load(std::memory_order_relaxed) != 0u) {
            return;
        }
        FILE* f = nullptr;
        if (_wfopen_s(&f, path_.c_str(), L"w") != 0 || !f) {
            state_.store(2u, std::memory_order_release);
            return;
        }
        file_ = f;
        state_.store(1u, std::memory_order_release);
        std::fprintf(file_, "# Scarlett 3D Frame Capture armed on first 6-MRT G-Buffer bind\n");
        std::fflush(file_);
    }

    void DisarmAndClose() noexcept
    {
        std::lock_guard<std::mutex> lock(fileMutex_);
        state_.store(2u, std::memory_order_release);
        if (file_) {
            std::fprintf(file_, "# Capture closed lines=%llu\n",
                         static_cast<unsigned long long>(linesWritten_));
            std::fflush(file_);
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    static void AppendRes(std::string& out, const char* prefix, UINT idx,
                          ID3D12Resource* res, DXGI_FORMAT viewFmt) noexcept
    {
        char buf[160]{};
        UINT64 w = 0;
        UINT h = 0;
        UINT resFmt = 0;
        if (res) {
            const auto d = res->GetDesc();
            w = d.Width;
            h = d.Height;
            resFmt = static_cast<UINT>(d.Format);
        }
        if (idx == UINT_MAX) {
            std::snprintf(buf, sizeof(buf), "%s=(%p fmt=%u/%u %llux%u)",
                          prefix, res, static_cast<UINT>(viewFmt), resFmt,
                          static_cast<unsigned long long>(w), h);
        } else {
            std::snprintf(buf, sizeof(buf), "%s%u=(%p fmt=%u/%u %llux%u)",
                          prefix, idx, res, static_cast<UINT>(viewFmt), resFmt,
                          static_cast<unsigned long long>(w), h);
        }
        out += buf;
    }

    static void AppendDwordsAndFloats(std::string& out, UINT64 addr, UINT byteLen) noexcept
    {
        const UINT dwords = byteLen / 4u;
        if (!addr || dwords == 0u) {
            return;
        }
        const UINT64 cpuAddr = TranslateScarlettUmaAlias(addr);
        if (cpuAddr != addr) {
            char tb[40]{};
            std::snprintf(tb, sizeof(tb), " cpu=0x%llX", static_cast<unsigned long long>(cpuAddr));
            out += tb;
        }
        const UINT cap = dwords > 128u ? 128u : dwords;
        UINT32 raw[128]{};
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(),
                               reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuAddr)),
                               raw, cap * sizeof(UINT32), &got) || got < 4u) {
            out += " [unreadable]";
            return;
        }
        const UINT n = static_cast<UINT>(got / 4u);
        out += " f=[";
        for (UINT i = 0; i < n; ++i) {
            float fv = 0.0f;
            std::memcpy(&fv, &raw[i], sizeof(fv));
            char b[40]{};
            if (std::isfinite(fv) && (fv == 0.0f || (std::fabs(fv) >= 1e-6f && std::fabs(fv) <= 1e7f))) {
                std::snprintf(b, sizeof(b), i ? ",%.4g" : "%.4g", static_cast<double>(fv));
            } else {
                std::snprintf(b, sizeof(b), i ? ",0x%X" : "0x%X", raw[i]);
            }
            out += b;
        }
        out += "]";
    }

    static void AppendHexDwords(std::string& out, UINT64 addr, UINT byteLen) noexcept
    {
        const UINT dwords = byteLen / 4u;
        if (!addr || dwords == 0u) {
            return;
        }
        const UINT64 cpuAddr = TranslateScarlettUmaAlias(addr);
        const UINT cap = dwords > 64u ? 64u : dwords;
        UINT32 raw[64]{};
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(),
                               reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuAddr)),
                               raw, cap * sizeof(UINT32), &got) || got < 4u) {
            out += " hex=[unreadable]";
            return;
        }
        const UINT n = static_cast<UINT>(got / 4u);
        out += " hex=[";
        for (UINT i = 0; i < n; ++i) {
            char b[16]{};
            std::snprintf(b, sizeof(b), i ? ",%08X" : "%08X", raw[i]);
            out += b;
        }
        out += "]";
    }

    struct ListProbeState {
        UINT64 lastSrv160Va = 0;
        UINT lastSrv160Param = 0;
        UINT lastC32Param = 0;
        UINT32 lastC32Dw0 = 0;
        UINT32 lastC32Dw1 = 0;
        bool hasC32 = false;
    };

    void MaybeEmitMeshProbe(const void* list, const void* pso, const char* kind,
                            UINT rtCount, UINT64 argBuf, UINT64 argOff) noexcept
    {
        ListProbeState st{};
        UINT64 fbRes = 0, fbCpu = 0, fbBytes = 0;
        uint32_t probeIdx = 0;
        {
            std::lock_guard<std::mutex> lock(psoMutex_);
            if (meshProbesEmitted_ >= 24u) {
                return;
            }
            probeIdx = ++meshProbesEmitted_;
            const auto it = listProbeState_.find(list);
            if (it != listProbeState_.end()) {
                st = it->second;
            }
            fbRes = largeFrameBufRes_;
            fbCpu = largeFrameBufCpuBase_;
            fbBytes = largeFrameBufBytes_;
        }
        WriteFmt("  MESH_PROBE #%u kind=%s rt=%u pso=%p fbRes=0x%llX fbCpu=0x%llX srv160(p=%u)=0x%llX c32(p=%u)=0x%08X,0x%08X",
                 probeIdx, kind, rtCount, pso,
                 static_cast<unsigned long long>(fbRes),
                 static_cast<unsigned long long>(fbCpu),
                 st.lastSrv160Param, static_cast<unsigned long long>(st.lastSrv160Va),
                 st.lastC32Param, st.lastC32Dw0, st.lastC32Dw1);
        if (argBuf && fbRes && argBuf == fbRes && fbCpu && argOff + 32ull <= fbBytes) {
            std::string argLine = "    PROBE_ARG";
            AppendHexDwords(argLine, fbCpu + argOff, 32u);
            WriteLine(argLine.c_str());
        }
        if (st.lastSrv160Va >= 0x10000ull) {
            std::string srvHex = "    PROBE_SRV160_HEX";
            AppendHexDwords(srvHex, st.lastSrv160Va, 256u);
            WriteLine(srvHex.c_str());
            std::string srvFlt = "    PROBE_SRV160_FLT";
            AppendDwordsAndFloats(srvFlt, st.lastSrv160Va, 256u);
            WriteLine(srvFlt.c_str());
        }
        if (st.hasC32 && fbCpu && st.lastC32Dw1 > 0u &&
            static_cast<UINT64>(st.lastC32Dw1) + 256ull <= fbBytes) {
            std::string dw1Hex = "    PROBE_DW1_HEX";
            AppendHexDwords(dw1Hex, fbCpu + st.lastC32Dw1, 256u);
            WriteLine(dw1Hex.c_str());
            std::string dw1Flt = "    PROBE_DW1_FLT";
            AppendDwordsAndFloats(dw1Flt, fbCpu + st.lastC32Dw1, 256u);
            WriteLine(dw1Flt.c_str());
        }
    }

    void MaybeEmitCullHeaderProbe(UINT64 argBuf, UINT64 argOff) noexcept
    {
        UINT64 fbRes = 0, fbCpu = 0, fbBytes = 0;
        uint32_t probeIdx = 0;
        {
            std::lock_guard<std::mutex> lock(psoMutex_);
            if (!largeFrameBufRes_ || argBuf != largeFrameBufRes_ ||
                argOff + 0x70ull > largeFrameBufBytes_ ||
                (cullProbesEmitted_ >= 12u && cullDiagEmitted_ >= 4u)) {
                return;
            }
            fbRes = largeFrameBufRes_;
            fbCpu = largeFrameBufCpuBase_;
            fbBytes = largeFrameBufBytes_;
        }
        uint32_t hdr[28]{};
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(),
                               reinterpret_cast<const void*>(static_cast<UINT_PTR>(fbCpu + argOff)),
                               hdr, sizeof(hdr), &got) || got < sizeof(hdr)) {
            return;
        }
        // RAGE 9 r15 cull header: [0]=batchCount, [1]=1, [2]=1, [8]=meshletCount, [9]=1, [10]=1,
        // [24]=batchArrayOff (+0x60), [25]=matrixArrayOff (+0x64), [26]=meshletIdxOff (+0x68).
        if ((argOff & 0x1Full) != 0ull) {
            return;
        }
        const bool looksRealCull =
            hdr[1] == 1u && hdr[2] == 1u && hdr[9] == 1u && hdr[10] == 1u &&
            hdr[0] >= 1u && hdr[0] <= 65536u &&
            hdr[24] >= 0x1000u && (hdr[24] & 3u) == 0u &&
            hdr[25] >= 0x1000u && (hdr[25] & 15u) == 0u &&
            hdr[24] != hdr[25] &&
            static_cast<UINT64>(hdr[24]) + 24ull <= fbBytes &&
            static_cast<UINT64>(hdr[25]) + 48ull <= fbBytes;
        const bool isLowRegionDiagnostic = (!looksRealCull && argOff < 0x2800000ull && hdr[1] == 1u && hdr[2] == 1u);
        if (!looksRealCull && !isLowRegionDiagnostic) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(psoMutex_);
            if (looksRealCull) {
                if (cullProbesEmitted_ >= 12u) {
                    return;
                }
                probeIdx = ++cullProbesEmitted_;
            } else {
                if (cullDiagEmitted_ >= 4u) {
                    return;
                }
                probeIdx = 100u + (++cullDiagEmitted_);
            }
        }
        WriteFmt("  CULL_HEADER #%u real=%u r15Off=0x%llX batches=%u meshlets=%u batchOff=0x%08X matOff=0x%08X idxOff=0x%08X hdr9=%u hdr10=%u",
                 probeIdx, looksRealCull ? 1u : 0u, static_cast<unsigned long long>(argOff),
                 hdr[0], hdr[8], hdr[24], hdr[25], hdr[26], hdr[9], hdr[10]);
        if (looksRealCull) {
            std::string bHex = "    CULL_BATCHES_HEX";
            AppendHexDwords(bHex, fbCpu + hdr[24], 96u); // 4 x 24B entries
            WriteLine(bHex.c_str());
            std::string mFlt = "    CULL_MATRICES_FLT";
            AppendDwordsAndFloats(mFlt, fbCpu + hdr[25], 192u); // 4 x 48B 3x4 matrices
            WriteLine(mFlt.c_str());
        } else {
            std::string rawHex = "    CULL_RAW_HDR";
            AppendHexDwords(rawHex, fbCpu + argOff, 112u);
            WriteLine(rawHex.c_str());
        }
    }

    void WriteLine(const char* line) noexcept
    {
        if (!line) {
            return;
        }
        std::lock_guard<std::mutex> lock(fileMutex_);
        if (!file_ || state_.load(std::memory_order_relaxed) != 1u) {
            return;
        }
        std::fputs(line, file_);
        std::fputc('\n', file_);
        ++linesWritten_;
        if ((linesWritten_ & 255u) == 0u) {
            std::fflush(file_);
        }
        if (linesWritten_ >= 120000u) {
            state_.store(2u, std::memory_order_release);
            std::fprintf(file_, "# Capture line cap reached (%llu)\n",
                         static_cast<unsigned long long>(linesWritten_));
            std::fflush(file_);
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    void WriteFmt(const char* fmt, ...) noexcept
    {
        char buf[1024]{};
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        WriteLine(buf);
    }

    std::wstring path_;
    std::atomic<bool> enabled_{false};
    std::atomic<uint32_t> state_{0u}; // 0=idle, 1=armed, 2=done
    std::atomic<uint32_t> presentsCaptured_{0u};
    std::atomic<UINT> scenePresents_{0u};
    UINT skipScenePresents_ = 0u;

    std::mutex fileMutex_;
    FILE* file_ = nullptr;
    uint64_t linesWritten_ = 0;

    std::mutex psoMutex_;
    std::unordered_map<SigKey, std::shared_ptr<std::string>, SigHash> bySig_;
    std::unordered_map<const void*, std::shared_ptr<std::string>> byPso_;
    std::unordered_set<const void*> dumpedPsos_;
    std::unordered_set<uint64_t> dumpedTables_;
    std::unordered_map<const void*, ListProbeState> listProbeState_;
    UINT64 largeFrameBufRes_ = 0;
    UINT64 largeFrameBufCpuBase_ = 0;
    UINT64 largeFrameBufBytes_ = 0;
    uint32_t meshProbesEmitted_ = 0;
    uint32_t cullProbesEmitted_ = 0;
    uint32_t cullDiagEmitted_ = 0;
};

} // namespace pc_compat
