#pragma once

#include "../binding/binding_internal.h"
#include "../../scarlett_present_capture.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../translated/terrain_mesh_gpu_capture.h"

namespace pc_compat::d3d12_internal::indirect_mesh_input_capture {

inline constexpr UINT64 kShaderPrefix = 0x5dbc4bd373817984ull;
inline constexpr UINT64 kStaticPixelPrefix = 0xf66ef7959856e7feull;
namespace terrain = translated_gfx::terrain_mesh_gpu_capture;

inline bool IsStaticInputDumpShader(UINT64 prefix) noexcept
{
    return prefix == 0x5dbc4bd373817984ull ||
        prefix == 0x94ffdd50760fe8e3ull ||
        prefix == 0x810ce19e70b667c7ull ||
        prefix == 0x59cfc00c8ea597c8ull ||
        prefix == 0x59abb174bad7a1a6ull ||
        prefix == 0x4f8bf693379d2811ull ||
        prefix == 0xe319a52828540057ull ||
        prefix == 0x5392a58d0cb619f7ull ||
        prefix == 0x323c955b5d71118eull ||
        prefix == 0xfac76e20421f9fb6ull;
}

inline bool ExtractDirectCompactList(
    const UINT* words, UINT count, UINT& outHeapIdx, UINT& outFirstElem) noexcept
{
    outHeapIdx = 0u;
    outFirstElem = 0u;
    if (!words || count <= 11u) return false;
    const UINT compactWord = (count > 13u) ? words[13] : words[11];
    if (((compactWord >> 28u) & 1u) == 0u || ((compactWord >> 27u) & 1u) != 0u) {
        return false;
    }
    outHeapIdx = compactWord & 1023u;
    outFirstElem = (compactWord >> 6u) & 0x1ffff0u;
    return true;
}

inline UINT StaticInputDumpElementBytes(DXGI_FORMAT fmt, UINT stride) noexcept
{
    if (stride > 0u) return stride;
    switch (fmt) {
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return 1u;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        return 2u;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return 8u;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16u;
    default:
        return 4u;
    }
}

inline bool ResolvePublishedLeaseRawSrv(
    const translated_gfx::TranslatedDrawContext& ctx,
    std::span<const Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>> leases,
    const UINT* cb0, UINT table, UINT slot,
    ID3D12Resource*& outResource, UINT64& outBegin, UINT64& outBytes) noexcept
{
    outResource = nullptr;
    outBegin = 0u;
    outBytes = 0u;
    if (!cb0 || !ctx.viewHeap) return false;
    const UINT logical = (std::min)((cb0[8u + table] + 32u * slot) >> 5u, 499999u);
    for (auto it = leases.rbegin(); it != leases.rend(); ++it) {
        const auto* lease = it->Get();
        if (!lease || lease->VisibleHeap() != ctx.viewHeap || logical < lease->BaseIndex() ||
            logical - lease->BaseIndex() >= lease->Count()) continue;
        const auto* published = lease->FindPublishedRawSrv(logical - lease->BaseIndex());
        if (!published || !published->resource) return false;
        if (published->desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER ||
            published->desc.Format != DXGI_FORMAT_R32_TYPELESS ||
            (published->desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) == 0u ||
            published->desc.Buffer.FirstElement > UINT64_MAX / 4u) {
            return false;
        }
        const auto desc = published->resource->GetDesc();
        const UINT64 begin = published->desc.Buffer.FirstElement * 4u;
        const UINT64 bytes = UINT64{published->desc.Buffer.NumElements} * 4u;
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !bytes ||
            begin > desc.Width || bytes > desc.Width - begin) {
            return false;
        }
        outResource = published->resource;
        outBegin = begin;
        outBytes = bytes;
        return true;
    }
    return false;
}

template <typename Retain>
inline UINT RecordStaticInputDumpReadback(
    const translated_gfx::TranslatedDrawContext& ctx,
    const ScarlettDescriptorBridge& descriptors,
    std::span<const Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>> leases,
    ID3D12Resource& readback, UINT64 readbackOffset, Retain&& retain,
    UINT64& outRootTitleVa, UINT64& outRootOffset, UINT64& outT1S2Offset,
    UINT& outCompactFirstElem) noexcept
{
    outRootTitleVa = 0u;
    outRootOffset = 0u;
    outT1S2Offset = 0u;
    outCompactFirstElem = 0u;
    const auto* cache = ctx.stateCache;
    if (!ctx.cmdList || !ctx.plan || !cache || readbackOffset > readback.GetDesc().Width ||
        readback.GetDesc().Width - readbackOffset < 288u) {
        return 0u;
    }
    auto canCopyBuf = [&](ID3D12Resource* res, UINT64 off, UINT64 reqBytes, UINT64& copyBytes) noexcept -> bool {
        copyBytes = 0u;
        if (!res) return false;
        const auto desc = res->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || off >= desc.Width) return false;
        D3D12_HEAP_PROPERTIES heapProps{};
        if (FAILED(res->GetHeapProperties(&heapProps, nullptr)) ||
            heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
            return false;
        }
        copyBytes = ((std::min)(reqBytes, desc.Width - off)) & ~3ull;
        return copyBytes > 0u && retain(res);
    };

    UINT mask = 0u;
    if (ctx.rootDescriptors.size() > 3u && ctx.rootDescriptors[3].bound) {
        outRootTitleVa = ctx.rootDescriptors[3].titleVa;
    }
    if (cache->lastRootSrv3Valid && cache->lastRootSrv3Resource) {
        UINT64 copyBytes = 0u;
        if (canCopyBuf(cache->lastRootSrv3Resource, cache->lastRootSrv3Offset, 128u, copyBytes)) {
            ctx.cmdList->CopyBufferRegion(&readback, readbackOffset + 0u,
                cache->lastRootSrv3Resource, cache->lastRootSrv3Offset, copyBytes);
            outRootOffset = cache->lastRootSrv3Offset;
            mask |= 1u;
        }
    }
    const auto& ms = cache->stageConsts.front();
    const bool nativeCb0 = cache->rootSigValid && cache->boundRootSig == ctx.translatedRoot &&
        ms.valid && ms.count > 11u && ms.param == ctx.plan->ms.desktopUserDataParamIndex && ctx.meshStages.empty();
    if (nativeCb0 && ctx.rawViewsBase == 500000u) {
        if (ms.count > 13u) {
            ID3D12Resource* res2 = nullptr;
            UINT64 begin2 = 0u, bytes2 = 0u, copyBytes2 = 0u;
            if (ResolvePublishedLeaseRawSrv(ctx, leases, ms.data.data(), 1u, 2u, res2, begin2, bytes2) &&
                canCopyBuf(res2, begin2, (std::min)(UINT64{64u}, bytes2), copyBytes2)) {
                ctx.cmdList->CopyBufferRegion(&readback, readbackOffset + 128u, res2, begin2, copyBytes2);
                outT1S2Offset = begin2;
                mask |= 2u;
            }
            ID3D12Resource* res4 = nullptr;
            UINT64 begin4 = 0u, bytes4 = 0u, copyBytes4 = 0u;
            if (ResolvePublishedLeaseRawSrv(ctx, leases, ms.data.data(), 1u, 4u, res4, begin4, bytes4) &&
                canCopyBuf(res4, begin4, (std::min)(UINT64{64u}, bytes4), copyBytes4)) {
                ctx.cmdList->CopyBufferRegion(&readback, readbackOffset + 192u, res4, begin4, copyBytes4);
                mask |= 4u;
            }
        }
        UINT heapIdx = 0u;
        UINT firstElem = 0u;
        if (ctx.viewHeap && ExtractDirectCompactList(ms.data.data(), ms.count, heapIdx, firstElem)) {
            outCompactFirstElem = firstElem;
            ScarlettDescriptorBridge::DirectSlotInspection info{};
            if (descriptors.InspectDirectVisibleSlot(ctx.viewHeap, heapIdx, info) &&
                !info.unordered && info.resource &&
                info.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                const UINT elemBytes = StaticInputDumpElementBytes(
                    info.srv.Format, info.srv.Buffer.StructureByteStride);
                const UINT64 totalElems = info.srv.Buffer.FirstElement + UINT64{firstElem};
                if (elemBytes > 0u && totalElems <= UINT64_MAX / elemBytes) {
                    const UINT64 clOff = totalElems * elemBytes;
                    UINT64 copyBytesCl = 0u;
                    if (canCopyBuf(info.resource.Get(), clOff, 32u, copyBytesCl)) {
                        ctx.cmdList->CopyBufferRegion(&readback, readbackOffset + 256u,
                            info.resource.Get(), clOff, copyBytesCl);
                        mask |= 8u;
                    }
                }
            }
        }
    }
    return mask;
}

inline bool Requested(const uint8_t* shader) noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_INPUTS", value, 2u) == 1u &&
            value[0] == L'1';
    }();
    if (!enabled || !shader || !sync_diag::ActiveRing()) return false;
    return terrain::ShaderPrefix(shader) == kShaderPrefix;
}

inline void Record(const translated_gfx::TranslatedDrawContext& ctx,
                   UINT64 recordingGeneration, UINT64 operation) noexcept
{
    if (!ctx.stateCache || !ctx.meshStages.empty()) return;
    // The bridge just bound the Mesh stage at index zero. Its state cache
    // contains the actual desktop CB0 constants, including lease heap bases.
    const auto& ms = ctx.stateCache->stageConsts.front();
    if (!ms.valid || ms.count <= 14u) return;
    const UINT64 list = sync_diag::Ptr(ctx.cmdList);
    const UINT64 titleTable = ctx.tables.size() > 1 && ctx.tables[1].bound
        ? ctx.tables[1].titleHandle : 0ull;
    const auto& data = ms.data;
    // 78: list, generation, op, CB0[8]|CB0[9]<<32, CB0[13]|CB0[14]<<32,
    //     title-table-1 base, native view heap identity.
    sync_diag::Note(sync_diag::IndirectMeshUserData, list, recordingGeneration, operation,
        UINT64{data[8]} | (UINT64{data[9]} << 32),
        UINT64{data[13]} | (UINT64{data[14]} << 32),
        titleTable, sync_diag::Ptr(ctx.viewHeap));
    if (titleTable < 0x10000ull) return;

    using Token = ScarlettDescriptorBridge::CpuMirrorToken;
    for (const UINT slot : {1u, 2u, 5u}) {
        if (titleTable > UINT64_MAX - slot * sizeof(Token)) break;
        const auto* src = reinterpret_cast<const void*>(
            static_cast<UINT_PTR>(titleTable + slot * sizeof(Token)));
        Token token{};
        if (!binding_detail::CopyTitleTableBytes(&token, src, sizeof(token))) continue;
        UINT64 words[4]{};
        std::memcpy(words, &token, sizeof(words));
        // 79: list/generation, op in low 32 bits and table slot in high
        //     32 bits, then four title descriptor words. These tokens may
        //     differ from the native views after lease publication/restaging.
        sync_diag::Note(sync_diag::IndirectMeshTitleDescriptor, list, recordingGeneration,
            (operation & UINT32_MAX) | (UINT64{slot} << 32),
            words[0], words[1], words[2], words[3]);
    }
}

struct TerrainIndirectSource {
    const ID3D12Resource* argumentResource = nullptr;
    UINT64 argumentOffset = 0u;
    UINT64 argumentTitleVa = 0u;
    UINT64 argumentBindingToken = 0u;
    const ID3D12Resource* countResource = nullptr;
    UINT64 countOffset = 0u;
    UINT64 scratchOffset = 0u;
    UINT maxCount = 0u;
    UINT stride = 0u;
    bool hasConstantArgs = false;
    bool titleScissorSet = false;
    UINT titleScissorCount = 0u;
    D3D12_RECT titleScissor0{};
};

using TerrainLease = ScarlettDescriptorBridge::DynamicTableLease;

inline HRESULT RecordDepthStencilBeforeDraw(
    ScarlettCommandList& list, const translated_gfx::TranslatedDrawContext& ctx, ID3D12Device& device,
    ScarlettCaptureFrame frame, UINT operation, UINT64 shader) noexcept
{
    const auto* cache = ctx.stateCache;
    auto* dsv = list.clearAttachments.depth.resource.Get();
    if (!cache || !cache->boundHasDsv || !dsv || cache->boundDsvResource != dsv ||
        !list.textureStates.IsTracked(dsv)) return E_INVALIDARG;
    const auto& range = cache->boundDsvRange;
    const ScarlettGbufferCapture::DsvView view{cache->boundDsvFormat, range.mip, range.firstArraySlice,
        range.arraySize, cache->boundDsvFlags, cache->boundDsvHandle.ptr};
    const auto desc = dsv->GetDesc();
    const UINT depth = ScarlettGbufferCapture::DsvSubresource(desc, view, 0u);
    const UINT stencil = ScarlettGbufferCapture::DsvSubresource(desc, view, 1u);
    if (depth == UINT_MAX || stencil == UINT_MAX) return E_INVALIDARG;
    constexpr auto unknown = static_cast<D3D12_RESOURCE_STATES>(UINT_MAX);
    return ScarlettGbufferCapture::TryRecordDrawBeforeDepthStencil(
        &device, ctx.cmdList, frame, list.bindingIdentity, list.recordingGeneration, operation, shader, dsv, view,
        list.textureStates.Lookup(dsv, depth, unknown), list.textureStates.Lookup(dsv, stencil, unknown),
        list.gbufferDrawBeforeLeases);
}

inline void RecordTerrainNativeSrv(
    const translated_gfx::TranslatedDrawContext& ctx,
    std::span<const Microsoft::WRL::ComPtr<TerrainLease>> leases, ScarlettCaptureFrame frame,
    UINT64 generation, UINT64 operation, const UINT* cb0, UINT table, UINT slot) noexcept
{
    // The validated DXIL first converts the CB0 byte table to a logical heap
    // index and then adds the raw twin heap base. Read the backing registered
    // for that exact lease slot, including any native raw conversion.
    const UINT logical = (std::min)((cb0[8u + table] + 32u * slot) >> 5u, 499999u);
    const TerrainLease::PublishedRawSrvBinding* published = nullptr;
    const TerrainLease* matched = nullptr;
    for (auto it = leases.rbegin(); it != leases.rend(); ++it) {
        const auto* lease = it->Get();
        if (!lease || lease->VisibleHeap() != ctx.viewHeap || logical < lease->BaseIndex() ||
            logical - lease->BaseIndex() >= lease->Count()) continue;
        matched = lease;
        published = lease->FindPublishedRawSrv(logical - lease->BaseIndex());
        break;
    }

    UINT64 begin = 0u, bytes = 0u, gpuVa = 0u;
    ID3D12Resource* resource = published ? published->resource : nullptr;
    const char* status = resource ? "invalid-view" : matched ? "lease-slot-unresolved" : "lease-unresolved";
    if (resource && published->desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
        published->desc.Format == DXGI_FORMAT_R32_TYPELESS &&
        (published->desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0 &&
        published->desc.Buffer.FirstElement <= UINT64_MAX / 4u) {
        const auto desc = resource->GetDesc();
        begin = published->desc.Buffer.FirstElement * 4u;
        bytes = UINT64{published->desc.Buffer.NumElements} * 4u;
        gpuVa = resource->GetGPUVirtualAddress();
        status = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && gpuVa && bytes &&
            begin <= desc.Width && bytes <= desc.Width - begin ? "resolved" : "invalid-range";
    }

    // CBuffer register 3 component y is DWORD 13 in the disassembly of both
    // variants. Bit 27 gates the slot-86 load along with a nonzero group mode.
    const UINT control = cb0[13u];
    const bool slot86 = table == 0u && slot == 86u;
    const bool slot86Read = (control >> 29u) != 0u && (control & 0x08000000u) != 0u;
    const char* access = slot86 ? (slot86Read ? "known" : "disabled") : (table == 0u ? "dynamic" : "known");
    const UINT64 readOffset = slot86 ? UINT64{control & 0x07ffffffu} * 4u : table == 1u && slot == 1u ? 20u : 0u;
    present_capture_detail::WriteCaptureEvent(ScarlettGbufferCapture::OutputDir(), frame.scene,
        "mesh-native-srv list=%p recording=%llu op=%llu present=%llu table=%u slot=%u "
        "heap=%p heap-index=%u lease=%p resource=%p gpu-va=0x%llx range-offset=0x%llx "
        "range-bytes=%llu access=%s read-offset=0x%llx cb0-13=0x%08x status=%s",
        static_cast<void*>(ctx.cmdList), generation, operation, frame.present, table, slot,
        static_cast<void*>(ctx.viewHeap), logical + ctx.rawViewsBase, static_cast<const void*>(matched),
        static_cast<void*>(resource), gpuVa, begin, bytes, access, readOffset, control, status);
}

inline void RecordMeshSnapshot(const translated_gfx::TranslatedDrawContext& ctx,
                                  const ScarlettDescriptorBridge& descriptors, ScarlettCaptureFrame frame,
                                  UINT64 recordingGeneration, UINT64 operation,
                                  const TerrainIndirectSource& source,
                                  std::span<const Microsoft::WRL::ComPtr<TerrainLease>> leases,
                                  bool staticProbe) noexcept
{
    if (!ctx.plan || !ctx.plan->hasMs) return;
    const auto prefix = terrain::ShaderPrefix(ctx.plan->primarySha256.data());
    const char* const probe = staticProbe ? "static-mesh" : "mesh";
    const auto* directory = ScarlettGbufferCapture::OutputDir();
    const auto scene = frame.scene;
    auto* const list = static_cast<void*>(ctx.cmdList);
    const auto* cache = ctx.stateCache;
    const auto pso = terrain::ReadPsoIdentity(ctx.desktopPso);
    char warmKey[65u]{};
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < pso.warmRecordSha.size(); ++i) {
        warmKey[2u * i] = digits[pso.warmRecordSha[i] >> 4];
        warmKey[2u * i + 1u] = digits[pso.warmRecordSha[i] & 15u];
    }
    // The resolver supplies the exact indirect payload before the clamp.
    // List, generation and operation identify all the lines for this draw.
    present_capture_detail::WriteCaptureEvent(directory, scene,
        "%s-source list=%p recording=%llu op=%llu ms=%016llx ps=%016llx present=%llu "
        "pso=%p root=%p pso-fingerprint=%016llx gpr-sha=%s arg=%p arg-offset=0x%llx arg-title=0x%llx arg-token=0x%llx "
        "count=%p count-offset=0x%llx scratch-offset=0x%llx max-count=%u stride=%u constant-args=%u",
        probe, list, recordingGeneration, operation, prefix,
        ctx.plan->hasPs ? terrain::ShaderPrefix(ctx.plan->psSha256.data()) : 0ull, frame.present,
        static_cast<void*>(ctx.desktopPso), static_cast<void*>(ctx.translatedRoot),
        pso.descriptorFingerprint, warmKey,
        static_cast<const void*>(source.argumentResource), source.argumentOffset, source.argumentTitleVa,
        source.argumentBindingToken, static_cast<const void*>(source.countResource), source.countOffset,
        source.scratchOffset, source.maxCount, source.stride, static_cast<UINT>(source.hasConstantArgs));

    // The binder records the actual native values. OM cache matches can be
    // disabled while the most recently bound DSV and RTVs are still known.
    if (!cache || cache->cmdList != ctx.cmdList || cache->recordingGeneration != recordingGeneration ||
        !cache->viewportValid || !cache->scissorValid || !cache->stencilValid ||
        !cache->psoValid || cache->boundPso != ctx.desktopPso) {
        present_capture_detail::WriteCaptureEvent(directory, scene,
            "%s-raster list=%p recording=%llu op=%llu ms=%016llx state=unavailable",
            probe, list, recordingGeneration, operation, prefix);
        return;
    }

    // Both targets use viewport and scissor slot zero. The counts distinguish
    // unbound slots from actual zero-sized rectangles.
    const auto vp = cache->boundViewportCount ? cache->boundViewports[0] : D3D12_VIEWPORT{};
    const auto sc = cache->boundScissorCount ? cache->boundScissors[0] : D3D12_RECT{};
    const auto ts = source.titleScissor0;
    present_capture_detail::WriteCaptureEvent(directory, scene,
        "%s-raster list=%p recording=%llu op=%llu ms=%016llx state=native-cache "
        "viewport-count=%u viewport0=%.9g,%.9g,%.9g,%.9g,%.9g,%.9g "
        "scissor-count=%u scissor0=%ld,%ld,%ld,%ld stencil-ref=0x%X dsv=%p dsv-flags=0x%X "
        "dsv-handle=0x%llx dsv-format=%u dsv-range=%u,%u,%u,%u rtv-count=%u rt0=%p "
        "title-scissor-set=%u title-scissor-count=%u title-scissor0=%ld,%ld,%ld,%ld",
        probe, list, recordingGeneration, operation, prefix,
        cache->boundViewportCount, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, vp.MinDepth, vp.MaxDepth,
        cache->boundScissorCount, sc.left, sc.top, sc.right, sc.bottom, cache->boundStencilRef,
        static_cast<const void*>(cache->boundDsvResource), static_cast<UINT>(cache->boundDsvFlags),
        static_cast<UINT64>(cache->boundDsvHandle.ptr), static_cast<UINT>(cache->boundDsvFormat),
        cache->boundDsvRange.mip, cache->boundDsvRange.plane, cache->boundDsvRange.firstArraySlice,
        cache->boundDsvRange.arraySize, cache->boundRtvCount,
        cache->boundRtvCount ? static_cast<const void*>(cache->boundRtvResources.front()) : nullptr,
        static_cast<UINT>(source.titleScissorSet), source.titleScissorCount, ts.left, ts.top, ts.right, ts.bottom);

    const auto& ms = cache->stageConsts.front();
    const bool nativeCb0 = cache->rootSigValid && cache->boundRootSig == ctx.translatedRoot &&
        ms.valid && ms.count > 0u && ms.param == ctx.plan->ms.desktopUserDataParamIndex && ctx.meshStages.empty();
    if (nativeCb0) {
        std::array<uint32_t, 16u> w{};
        const UINT copyWords = (std::min)(ms.count, static_cast<UINT>(w.size()));
        for (UINT i = 0u; i < copyWords; ++i) {
            w[i] = ms.data[i];
        }
        present_capture_detail::WriteCaptureEvent(directory, scene,
            "%s-cb0 list=%p recording=%llu op=%llu param=%u count=%u heap=%p raw-base=%u "
            "words=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x",
            probe, list, recordingGeneration, operation, ms.param, ms.count, static_cast<void*>(ctx.viewHeap), ctx.rawViewsBase,
            w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
        if (staticProbe && ms.count > 11u) {
            // Compacted typed-buffer path uses CB0[13] (16-word CB0) or CB0[11] (12-word CB0)
            // bit 28. The selected element advances by Mesh GroupId.x.
            const UINT compactWord = (ms.count > 13u) ? w[13] : w[11];
            present_capture_detail::WriteCaptureEvent(directory, scene,
                "static-mesh-compact-list list=%p recording=%llu op=%llu present=%llu enabled=%u "
                "heap-index=%u first-element=%u",
                list, recordingGeneration, operation, frame.present, (compactWord >> 28u) & 1u,
                compactWord & 1023u, (compactWord >> 6u) & 0x1ffff0u);
        }
    } else {
        present_capture_detail::WriteCaptureEvent(directory, scene,
            "%s-cb0 list=%p recording=%llu op=%llu state=unavailable",
            probe, list, recordingGeneration, operation);
    }

    // The Mesh t3,space1 record joins the staged title address to the value
    // actually passed as the native descriptor table or root VA.
    for (const auto& rd : ctx.plan->rootDescriptors) {
        if (rd.titleSlot != 3u || rd.paramType != D3D12_ROOT_PARAMETER_TYPE_SRV) continue;
        const auto param = rd.desktopParamIndex;
        const bool nativeBound = cache->rootSigValid && cache->boundRootSig == ctx.translatedRoot &&
            param < cache->rootParamValues.size() && (cache->rootParamValidMask & (UINT64{1} << param));
        const bool titleBound = rd.titleSlot < ctx.rootDescriptors.size() && ctx.rootDescriptors[rd.titleSlot].bound;
        const UINT64 titleVa = titleBound ? ctx.rootDescriptors[rd.titleSlot].titleVa : 0ull;
        present_capture_detail::WriteCaptureEvent(directory, scene,
            "%s-root-srv list=%p recording=%llu op=%llu slot=%u param=%u bounded=%u "
            "title-bound=%u title-va=0x%llx native-bound=%u native-value=0x%llx "
            "res=%p off=0x%llx rem=%llu uma=%u",
            probe, list, recordingGeneration, operation, static_cast<UINT>(rd.titleSlot), param,
            static_cast<UINT>(rd.boundedTable), static_cast<UINT>(titleBound), titleVa,
            static_cast<UINT>(nativeBound), nativeBound ? cache->rootParamValues[param] : 0ull,
            cache->lastRootSrv3Valid ? static_cast<const void*>(cache->lastRootSrv3Resource) : nullptr,
            cache->lastRootSrv3Valid ? cache->lastRootSrv3Offset : 0ull,
            cache->lastRootSrv3Valid ? cache->lastRootSrv3Bytes : 0ull,
            cache->lastRootSrv3Valid ? static_cast<UINT>(cache->lastRootSrv3UmaPool) : 0u);
        if (staticProbe && titleBound && titleVa >= 0x10000ull && IsStaticInputDumpShader(prefix)) {
            std::array<UINT32, 32u> cpuWords{};
            const bool cpuCopied = binding_detail::CopyTitleTableBytes(
                cpuWords.data(), reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleVa)),
                sizeof(cpuWords));
            present_capture_detail::WriteCaptureEvent(directory, scene,
                "static-mesh-root-cpu list=%p recording=%llu op=%llu ms=%016llx title-va=0x%llx "
                "copied=%u dw0=%08x dw24_30=%08x,%08x,%08x,%08x,%08x,%08x,%08x",
                list, recordingGeneration, operation, prefix, titleVa, static_cast<UINT>(cpuCopied),
                cpuWords[0], cpuWords[24], cpuWords[25], cpuWords[26], cpuWords[27],
                cpuWords[28], cpuWords[29], cpuWords[30]);
        }
    }

    UINT compactHeapIdx = 0u;
    UINT compactFirstElem = 0u;
    if (staticProbe && nativeCb0 && ctx.viewHeap && IsStaticInputDumpShader(prefix) &&
        ExtractDirectCompactList(ms.data.data(), ms.count, compactHeapIdx, compactFirstElem)) {
        ScarlettDescriptorBridge::DirectSlotInspection info{};
        const bool ok = descriptors.InspectDirectVisibleSlot(ctx.viewHeap, compactHeapIdx, info);
        const bool isBufSrv = ok && !info.unordered && info.resource &&
            info.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
        present_capture_detail::WriteCaptureEvent(directory, scene,
            "static-mesh-compact-srv list=%p recording=%llu op=%llu heap-index=%u "
            "ok=%u slot-state=%u lazy-srv=%u pending-raw=%u uav=%u inspect=%u resource=%p "
            "format=%u first-element=%llu element-count=%u stride=%u flags=0x%x",
            list, recordingGeneration, operation, compactHeapIdx, static_cast<UINT>(ok),
            static_cast<UINT>(info.slotState), static_cast<UINT>(info.hasLazySrv),
            static_cast<UINT>(info.hasPendingRaw), static_cast<UINT>(info.unordered),
            static_cast<UINT>(isBufSrv ? 1u : 0u), static_cast<void*>(info.resource.Get()),
            isBufSrv ? static_cast<UINT>(info.srv.Format) : 0u,
            isBufSrv ? info.srv.Buffer.FirstElement : 0ull,
            isBufSrv ? info.srv.Buffer.NumElements : 0u,
            isBufSrv ? info.srv.Buffer.StructureByteStride : info.encodedStride,
            isBufSrv ? static_cast<UINT>(info.srv.Buffer.Flags) : 0u);
    }

    // Native heap publication may restage these source tokens. Report their
    // logical descriptors separately from the bound CB0 and GPU payload.
    struct SourceSlot { UINT table; UINT slot; };
    constexpr SourceSlot terrainSlots[] = {{0u, 86u}, {0u, 89u}, {1u, 1u}, {1u, 3u}};
    constexpr SourceSlot staticSlots[] = {{0u, 86u}, {0u, 89u}, {1u, 0u}, {1u, 1u}, {1u, 2u}, {1u, 3u}, {1u, 4u}};
    const auto slots = staticProbe ? std::span<const SourceSlot>(staticSlots)
                                   : std::span<const SourceSlot>(terrainSlots);
    for (const auto [table, slot] : slots) {
        const bool wantNativeSrv = nativeCb0 && ms.count > 13u && ctx.rawViewsBase == 500000u &&
            ((!staticProbe && pso.siblingStatus == S_OK) ||
             (staticProbe && table == 1u && (slot == 2u || slot == 4u)));
        if (wantNativeSrv) {
            RecordTerrainNativeSrv(ctx, leases, frame, recordingGeneration, operation, ms.data.data(), table, slot);
        }
        const UINT64 base = table < ctx.tables.size() && ctx.tables[table].bound ? ctx.tables[table].titleHandle : 0u;
        using Token = ScarlettDescriptorBridge::CpuMirrorToken;
        const UINT64 offset = UINT64{slot} * sizeof(Token);
        Token token{};
        const bool copied = base >= 0x10000ull && base <= UINT64_MAX - offset &&
            binding_detail::CopyTitleTableBytes(&token,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(base + offset)), sizeof(token));
        UINT64 words[4]{};
        std::memcpy(words, &token, sizeof(words));
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        ScarlettDescriptorBridge::BufferProjectionRange projection{};
        const auto status = copied ? descriptors.InspectCpuMirrorBufferSrvEx(token, view, resource, nullptr, &projection)
                                   : ScarlettDescriptorBridge::BufferSrvInspectStatus::NotBuffer;
        present_capture_detail::WriteCaptureEvent(directory, scene,
            "%s-title-srv list=%p recording=%llu op=%llu table=%u slot=%u title-table=0x%llx "
            "copied=%u token=%016llx,%016llx,%016llx,%016llx inspect=%u resource=%p "
            "format=%u first-element=%llu element-count=%u stride=%u flags=0x%x "
            "projection-va=0x%llx projection-token=0x%llx projection-bytes=%llu",
            probe, list, recordingGeneration, operation, table, slot, base, static_cast<UINT>(copied),
            words[0], words[1], words[2], words[3], static_cast<UINT>(status), static_cast<void*>(resource.Get()),
            static_cast<UINT>(view.Format), view.Buffer.FirstElement, view.Buffer.NumElements,
            view.Buffer.StructureByteStride, static_cast<UINT>(view.Buffer.Flags),
            projection.titleVa, projection.token, projection.spanBytes);
    }
}

} // namespace pc_compat::d3d12_internal::indirect_mesh_input_capture
