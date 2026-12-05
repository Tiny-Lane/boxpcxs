#include "d3d12_xs_internal.h"
#include "cmdlist_telemetry.h"
#include "gpu_pass_profiler.h"
#include "binding/binding_internal.h"
#include "binding/cmdlist_binding_internal.h"
#include "binding/pre_resolved_binding.h"
#include "binding/compute_pso_demand.h"
#include "cmdlist/cmdlist_core_internal.h"
#include "translated_gfx/direct_bindless_shadow_sync.h"
#include "translated_gfx/translated_gfx_internal.h"
#include "../translated/compute_resource_access.h"
#include "uma/uma_buffer_refresh.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../hwrt/scarlett_hwrt.h"
#include "../uma_upload/uma_upload_memory.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../scarlett_sync_diagnostics.h"

#include <bit>
#include <shared_mutex>

namespace pc_compat::d3d12_internal {

void AddComputeTblUmaSubTicks(UINT64 texTicks, UINT64 bufTicks) noexcept;

using namespace binding_detail;
using namespace cmdlist_binding_detail;

namespace {

bool ResolveComputeTableTlasTitleVa(
    const ScarlettCommandList* self,
    UINT64 titleHandle,
    uint32_t tableDword,
    uint64_t& outTitleVa) noexcept
{
    outTitleVa = 0ull;
    if (!self || titleHandle < 0x10000ull || (tableDword & 7u) != 0u) {
        return false;
    }
    if (ResolveTableViewTitleVaFromHandle(self, titleHandle, tableDword, outTitleVa) &&
        outTitleVa != 0ull) {
        return true;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const Bridge* const descriptors = self->descriptors.get();
    if (!descriptors) {
        return false;
    }
    const UINT64 descIdx = static_cast<UINT64>(tableDword / 8u);
    Bridge::CpuMirrorToken tok{};
    if (!CopyTitleTableBytes(
            &tok,
            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle)) +
                static_cast<SIZE_T>(descIdx) * sizeof(Bridge::CpuMirrorToken),
            sizeof(tok)) ||
        tok.magic != Bridge::kCpuMirrorTokenMagic) {
        return false;
    }
    Bridge::CpuMirrorToken effectiveTok = tok;
    if (Bridge::IsPendingRawToken(tok)) {
        Bridge::PendingRawMaterializeResult matRes{};
        if (descriptors->ResolvePendingRawTokenForExternal(tok, effectiveTok, &matRes) && matRes.ok) {
            if (!matRes.isUav && !matRes.useDefaultDesc &&
                matRes.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE &&
                matRes.srvDesc.RaytracingAccelerationStructure.Location != 0ull) {
                outTitleVa = matRes.srvDesc.RaytracingAccelerationStructure.Location;
                return true;
            }
            if (matRes.isNull) {
                return false;
            }
        }
    }
    const uint8_t kind = static_cast<uint8_t>(effectiveTok.kindAndGen & 0xFu);
    if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav ||
        kind == Bridge::kCpuMirrorKindCbv) {
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    ComPtr<ID3D12Resource> resource;
    descriptors->InspectCpuMirrorSrv(effectiveTok, srvDesc, resource);
    if (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE &&
        srvDesc.RaytracingAccelerationStructure.Location != 0ull) {
        outTitleVa = srvDesc.RaytracingAccelerationStructure.Location;
        return true;
    }
    return false;
}

void RecordCsUavDiagIfTargetFrame(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    const pc_compat::translated_shader_cache::TranslatedComputePlan& plan,
    const pc_compat::scarlett_compute::ComputeResourceAccess& access,
    const OptTranslatedComputeExec& execIn,
    UINT groupsX,
    UINT groupsY,
    UINT groupsZ,
    bool indexesGlobalHeap,
    bool hasUnknownBufferWrites,
    bool isComputeQueueList,
    std::span<ID3D12Resource* const> uavBarrierResources,
    std::span<const TextureViewAccess> textureViews,
    std::span<const pc_compat::scarlett_compute::ResolvedRootGpuVa> resolvedVas,
    std::span<const OptResolvedTableInfo> dispatchTables) noexcept
try
{
    if (!gbuffer_pipeline_diag::IsEnabled()) [[likely]] {
        return;
    }
    if (!self || !desktop || (!access.mayWriteBufferUav && !access.mayWriteTextureUav)) {
        return;
    }
    const UINT cur3dFrame = self->activePassShared
        ? static_cast<UINT>(self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed) + 1u)
        : 0u;
    if (cur3dFrame != gbuffer_pipeline_diag::Target3dFrame()) {
        return;
    }
    if (desktop->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        return;
    }
    ComPtr<ID3D12Device> devHold;
    ID3D12Device* dev = self->cachedDesktopDevice.Get();
    if (!dev) {
        if (FAILED(desktop->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf()))) || !devHold) {
            return;
        }
        dev = devHold.Get();
    }
    auto* const lease = gbuffer_pipeline_diag::ActiveLeaseMap::Instance().GetOrCreate(
        self, self->recordingGeneration, dev, cur3dFrame, /*allowPipelineStats=*/!isComputeQueueList);
    if (!lease) {
        return;
    }
    cmdlist_core_detail::FlushPendingBarriersIfAny(self);

    uint64_t csSha64 = 0ull;
    std::memcpy(&csSha64, plan.sourceSha256.data(), sizeof(csSha64));
    const bool isIndirect = execIn.isIndirect;

    auto peekTitleVa = [&](ID3D12Resource* res) noexcept -> uint64_t {
        if (!res || !self->resourceRegistry) {
            return 0ull;
        }
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata sm{};
        return self->resourceRegistry->TryPeekByNativeMetadata(res, sm) ? sm.baseAddress : 0ull;
    };

    UINT capturedBufs = 0u;
    if (access.mayWriteBufferUav) {
        for (ID3D12Resource* res : uavBarrierResources) {
            if (!res || capturedBufs >= 4u) {
                continue;
            }
            const auto d = res->GetDesc();
            if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                continue;
            }
            D3D12_HEAP_PROPERTIES hp{};
            const bool hasHp = SUCCEEDED(res->GetHeapProperties(&hp, nullptr));
            if (hasHp && hp.Type == D3D12_HEAP_TYPE_READBACK) {
                continue;
            }
            const bool isUpload = hasHp &&
                (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
            if (!self->computeRecording.RetainExternalObject(res)) {
                continue;
            }
            gbuffer_pipeline_diag::CsUavMeta m{};
            m.csSha64 = csSha64;
            m.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res));
            m.widthBytes = d.Width;
            m.height = 1u;
            m.groupsX = groupsX;
            m.groupsY = groupsY;
            m.groupsZ = groupsZ;
            m.isIndirect = isIndirect;
            m.isTexture = false;
            m.usesDirectHeap = indexesGlobalHeap;
            m.hasUnknownBufWrites = hasUnknownBufferWrites;
            m.titleBaseVa = peekTitleVa(res);
            const auto curState = isUpload
                ? D3D12_RESOURCE_STATE_GENERIC_READ
                : self->computeRecording.UmaPoolStateBeforeCopy(res);
            (void)lease->RecordCsUavSnapshot(
                desktop, m, res, curState, isUpload,
                !isUpload && ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0));
            ++capturedBufs;
        }
        if (capturedBufs == 0u && indexesGlobalHeap) {
            gbuffer_pipeline_diag::CsUavMeta m{};
            m.csSha64 = csSha64;
            m.groupsX = groupsX;
            m.groupsY = groupsY;
            m.groupsZ = groupsZ;
            m.isIndirect = isIndirect;
            m.isTexture = false;
            m.usesDirectHeap = true;
            m.hasUnknownBufWrites = hasUnknownBufferWrites;
            (void)lease->RecordCsUavSnapshot(desktop, m, nullptr, D3D12_RESOURCE_STATE_COMMON, false, false);
        }
    }

    bool anyR32TexUav = false;
    if (access.mayWriteTextureUav) {
        UINT capturedTex = 0u;
        for (const auto& tv : textureViews) {
            if (!tv.write || !tv.resource || capturedTex >= 4u) {
                continue;
            }
            ID3D12Resource* const res = tv.resource.Get();
            const auto d = res->GetDesc();
            if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                continue;
            }
            if (d.Format == DXGI_FORMAT_R32_TYPELESS ||
                d.Format == DXGI_FORMAT_R32_FLOAT ||
                d.Format == DXGI_FORMAT_R16_FLOAT) {
                anyR32TexUav = true;
            }
            if (!self->computeRecording.RetainExternalObject(res)) {
                continue;
            }
            gbuffer_pipeline_diag::CsUavMeta m{};
            m.csSha64 = csSha64;
            m.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res));
            m.widthBytes = d.Width;
            m.height = d.Height;
            m.groupsX = groupsX;
            m.groupsY = groupsY;
            m.groupsZ = groupsZ;
            m.format = static_cast<uint16_t>(d.Format);
            m.mipLevels = d.MipLevels;
            m.mipSlice = static_cast<uint8_t>((std::min)(tv.firstMip, 255u));
            m.isIndirect = isIndirect;
            m.isTexture = true;
            m.usesDirectHeap = indexesGlobalHeap;
            m.hasUnknownBufWrites = hasUnknownBufferWrites;
            m.titleBaseVa = peekTitleVa(res);
            (void)lease->RecordCsUavSnapshot(
                desktop, m, res, D3D12_RESOURCE_STATE_COMMON, false, false);
            ++capturedTex;
        }
    }

    const bool wantCsInputs =
        (isIndirect && access.mayWriteBufferUav) ||
        anyR32TexUav ||
        (access.mayWriteBufferUav && !uavBarrierResources.empty() && indexesGlobalHeap);
    if (!wantCsInputs || lease->HasCsInputSha(csSha64)) {
        return;
    }

    if (isIndirect && execIn.argBuffer) {
        ID3D12Resource* const argRes = execIn.argBuffer;
        const auto d = argRes->GetDesc();
        D3D12_HEAP_PROPERTIES hp{};
        const bool hasHp = SUCCEEDED(argRes->GetHeapProperties(&hp, nullptr));
        const bool isReadback = hasHp && (hp.Type == D3D12_HEAP_TYPE_READBACK);
        const bool isUpload = hasHp &&
            (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !isReadback &&
            execIn.argOffset < d.Width &&
            self->computeRecording.RetainExternalObject(argRes)) {
            gbuffer_pipeline_diag::CsInputMeta im{};
            im.csSha64 = csSha64;
            im.kind = gbuffer_pipeline_diag::CsInputKind::IndArg;
            im.slotIndex = execIn.maxCount;
            im.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(argRes));
            im.titleVa = peekTitleVa(argRes);
            const auto argState = isUpload
                ? D3D12_RESOURCE_STATE_GENERIC_READ
                : D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            (void)lease->RecordCsInputBufSnapshot(
                desktop, im, argRes, execIn.argOffset, argState, isUpload, false);
        }
    }

    UINT capturedRootBufs = 0u;
    const size_t rootCount = (std::min)(plan.rootDescriptors.size(), resolvedVas.size());
    for (size_t i = 0u; i < rootCount && capturedRootBufs < 4u; ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.paramType != D3D12_ROOT_PARAMETER_TYPE_CBV &&
            rd.paramType != D3D12_ROOT_PARAMETER_TYPE_SRV) {
            continue;
        }
        if (pc_compat::translated_shader_cache::IsHwRtTlasRootSlot(rd.titleSlot)) {
            continue;
        }
        ID3D12Resource* const res = resolvedVas[i].resource.Get();
        if (!res) {
            continue;
        }
        const auto d = res->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            continue;
        }
        D3D12_HEAP_PROPERTIES hp{};
        const bool hasHp = SUCCEEDED(res->GetHeapProperties(&hp, nullptr));
        if (hasHp && hp.Type == D3D12_HEAP_TYPE_READBACK) {
            continue;
        }
        const bool isUpload = hasHp &&
            (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
        const UINT64 baseVa = res->GetGPUVirtualAddress();
        if (baseVa == 0ull || resolvedVas[i].gpuVirtualAddress < baseVa) {
            continue;
        }
        const UINT64 byteOffset = resolvedVas[i].gpuVirtualAddress - baseVa;
        if (byteOffset >= d.Width || !self->computeRecording.RetainExternalObject(res)) {
            continue;
        }
        gbuffer_pipeline_diag::CsInputMeta im{};
        im.csSha64 = csSha64;
        im.kind = (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV)
            ? gbuffer_pipeline_diag::CsInputKind::RootCbv
            : gbuffer_pipeline_diag::CsInputKind::RootSrv;
        im.slotIndex = rd.titleSlot;
        im.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res));
        if (rd.titleSlot < pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams) {
            im.titleVa = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot).titleVa;
        }
        if (im.titleVa == 0ull) {
            im.titleVa = peekTitleVa(res);
        }
        const auto curState = isUpload
            ? D3D12_RESOURCE_STATE_GENERIC_READ
            : self->computeRecording.UmaPoolStateBeforeCopy(res);
        if (lease->RecordCsInputBufSnapshot(
                desktop, im, res, byteOffset, curState, isUpload,
                !isUpload && ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0))) {
            ++capturedRootBufs;
        }
    }

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const Bridge* const descriptors = self->descriptors.get();
    UINT capturedTableCbvs = 0u;
    UINT capturedTableBufSrvs = 0u;
    UINT capturedTableTexSrvs = 0u;
    std::array<ID3D12Resource*, 8u> seenTexInputs{};
    UINT seenTexCount = 0u;
    auto markSeenTex = [&](ID3D12Resource* r) noexcept -> bool {
        for (UINT k = 0u; k < seenTexCount; ++k) {
            if (seenTexInputs[k] == r) {
                return false;
            }
        }
        if (seenTexCount < seenTexInputs.size()) {
            seenTexInputs[seenTexCount++] = r;
        }
        return true;
    };

    UINT scannedTables = 0u;
    for (size_t ti = 0u; ti < dispatchTables.size() && scannedTables < 4u; ++ti) {
        const auto& dt = dispatchTables[ti];
        if (dt.isSampler || dt.titleHandle < 0x10000ull || dt.resolvedCount == 0u) {
            continue;
        }
        ++scannedTables;
        const UINT tableTag = static_cast<UINT>(ti) << 16u;
        const UINT scanSlots = (std::min)(dt.resolvedCount, 32u);
        std::array<Bridge::CpuMirrorToken, 32u> toks{};
        if (!CopyTitleTableBytes(
                toks.data(),
                reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(dt.titleHandle)),
                static_cast<SIZE_T>(scanSlots) * sizeof(Bridge::CpuMirrorToken))) {
            continue;
        }
        for (UINT s = 0u; s < scanSlots; ++s) {
            if (capturedTableCbvs >= 4u && capturedTableBufSrvs >= 4u && capturedTableTexSrvs >= 4u) {
                break;
            }
            const auto& tok = toks[s];
            if (tok.magic != Bridge::kCpuMirrorTokenMagic) {
                continue;
            }
            if (Bridge::IsValidCbvMirrorToken(tok)) {
                if (capturedTableCbvs < 4u && tok.cbv.titleAddr >= 0x10000ull && tok.cbv.titleSize > 0u) {
                    uint8_t cbvBytes[64]{};
                    const UINT wantBytes = (std::min)(tok.cbv.titleSize, 64u);
                    if (pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                            reinterpret_cast<const void*>(static_cast<uintptr_t>(tok.cbv.titleAddr)),
                            cbvBytes, wantBytes)) {
                        gbuffer_pipeline_diag::CsInputMeta im{};
                        im.csSha64 = csSha64;
                        im.kind = gbuffer_pipeline_diag::CsInputKind::TableCbv;
                        im.slotIndex = tableTag | s;
                        im.titleVa = tok.cbv.titleAddr;
                        im.widthBytes = tok.cbv.titleSize;
                        im.height = 1u;
                        if (lease->RecordCsInputCpuSnapshot(im, cbvBytes, wantBytes)) {
                            ++capturedTableCbvs;
                        }
                    }
                }
                continue;
            }
            if (!descriptors) {
                continue;
            }
            Bridge::CpuMirrorToken effectiveTok = tok;
            if (Bridge::IsPendingRawToken(tok)) {
                Bridge::PendingRawMaterializeResult matRes{};
                if (descriptors->ResolvePendingRawTokenForExternal(tok, effectiveTok, &matRes) &&
                    matRes.ok && matRes.isNull) {
                    continue;
                }
            }
            const uint8_t kind = static_cast<uint8_t>(effectiveTok.kindAndGen & 0xFu);
            if (kind != Bridge::kCpuMirrorKindSrv && kind != Bridge::kCpuMirrorKindLazySrv) {
                continue;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            ComPtr<ID3D12Resource> srvRes;
            descriptors->InspectCpuMirrorSrv(effectiveTok, srvDesc, srvRes);
            if (!srvRes) {
                continue;
            }
            if (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER && capturedTableBufSrvs < 4u) {
                const auto d = srvRes->GetDesc();
                if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                    continue;
                }
                D3D12_HEAP_PROPERTIES hp{};
                const bool hasHp = SUCCEEDED(srvRes->GetHeapProperties(&hp, nullptr));
                if (hasHp && hp.Type == D3D12_HEAP_TYPE_READBACK) {
                    continue;
                }
                const bool isUpload = hasHp &&
                    (hp.Type == D3D12_HEAP_TYPE_UPLOAD || hp.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
                UINT64 byteOffset = 0ull;
                if ((srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0) {
                    byteOffset = srvDesc.Buffer.FirstElement * 4ull;
                } else if (srvDesc.Buffer.StructureByteStride > 0u) {
                    byteOffset = srvDesc.Buffer.FirstElement * static_cast<UINT64>(srvDesc.Buffer.StructureByteStride);
                } else if (srvDesc.Buffer.FirstElement != 0ull) {
                    continue;
                }
                if (byteOffset >= d.Width || !self->computeRecording.RetainExternalObject(srvRes.Get())) {
                    continue;
                }
                gbuffer_pipeline_diag::CsInputMeta im{};
                im.csSha64 = csSha64;
                im.kind = gbuffer_pipeline_diag::CsInputKind::TableBufSrv;
                im.slotIndex = tableTag | s;
                im.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(srvRes.Get()));
                im.titleVa = peekTitleVa(srvRes.Get());
                im.srvFormat = static_cast<uint16_t>(srvDesc.Format);
                const auto curState = isUpload
                    ? D3D12_RESOURCE_STATE_GENERIC_READ
                    : self->computeRecording.UmaPoolStateBeforeCopy(srvRes.Get());
                if (lease->RecordCsInputBufSnapshot(
                        desktop, im, srvRes.Get(), byteOffset, curState, isUpload,
                        !isUpload && ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0))) {
                    ++capturedTableBufSrvs;
                }
            } else if (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && capturedTableTexSrvs < 4u) {
                const auto d = srvRes->GetDesc();
                if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                    d.SampleDesc.Count != 1u ||
                    (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                    d.MipLevels == 0u ||
                    !markSeenTex(srvRes.Get()) ||
                    !self->computeRecording.RetainExternalObject(srvRes.Get())) {
                    continue;
                }
                gbuffer_pipeline_diag::CsInputMeta im{};
                im.csSha64 = csSha64;
                im.kind = gbuffer_pipeline_diag::CsInputKind::TableTexSrv;
                im.slotIndex = tableTag | s;
                im.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(srvRes.Get()));
                im.titleVa = peekTitleVa(srvRes.Get());
                const UINT detMip = (std::min)(srvDesc.Texture2D.MostDetailedMip, UINT{d.MipLevels} - 1u);
                im.mipSlice = static_cast<uint8_t>((std::min)(detMip, 255u));
                if (lease->RecordCsInputTexSnapshot(
                        desktop, im, srvRes.Get(), srvDesc.Format, D3D12_RESOURCE_STATE_COMMON)) {
                    ++capturedTableTexSrvs;
                }
            }
        }
    }

    for (const auto& tv : textureViews) {
        if (capturedTableTexSrvs >= 4u) {
            break;
        }
        if (tv.write || !tv.resource) {
            continue;
        }
        ID3D12Resource* const res = tv.resource.Get();
        const auto d = res->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            d.SampleDesc.Count != 1u ||
            (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
            d.MipLevels == 0u) {
            continue;
        }
        if (d.Format != DXGI_FORMAT_R32_TYPELESS &&
            d.Format != DXGI_FORMAT_R32_FLOAT &&
            d.Format != DXGI_FORMAT_R16_FLOAT) {
            continue;
        }
        if (!markSeenTex(res) || !self->computeRecording.RetainExternalObject(res)) {
            continue;
        }
        gbuffer_pipeline_diag::CsInputMeta im{};
        im.csSha64 = csSha64;
        im.kind = gbuffer_pipeline_diag::CsInputKind::TableTexSrv;
        const UINT mip = (std::min)(tv.firstMip, UINT{d.MipLevels} - 1u);
        im.slotIndex = 0xFFFF0000u | mip;
        im.resPtr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res));
        im.titleVa = peekTitleVa(res);
        im.mipSlice = static_cast<uint8_t>((std::min)(mip, 255u));
        if (lease->RecordCsInputTexSnapshot(
                desktop, im, res, d.Format, D3D12_RESOURCE_STATE_COMMON)) {
            ++capturedTableTexSrvs;
        }
    }
}
catch (...) {
}

bool TryRecordTranslatedComputeOptimized(
    ScarlettCommandList* self,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    const OptTranslatedComputeExec& execIn,
    ComputeRootVaResolveContext& resolveCtx,
    const UmaBufferRefreshContext& tableRefreshCtx,
    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& outReport,
    bool* outMayMutateLiveBatchInputs = nullptr) noexcept
{
    using Rec = pc_compat::scarlett_compute::ComputeCommandRecording;
    using Outcome = Rec::DispatchOutcome;
    if (!self || !self->desktop) {
        return false;
    }
    // Own the entries for the full recording operation, including resource callbacks.
    const auto activePso = self->computeRecording.ActivePso();
    const auto activeRoot = self->computeRecording.ActiveRoot();
    if (!activePso || activePso->pendingTranslation || !activePso->pipeline ||
        !activePso->translatedPlan || !activePso->translatedRoot ||
        !activeRoot || !activeRoot->root ||
        !activePso->root || activePso->root.Get() != activeRoot->root.Get()) {
        return false;
    }

    ID3D12GraphicsCommandList* const desktop = self->desktop.Get();
    const pc_compat::ScarlettDescriptorBridge* const descriptors = self->descriptors.get();
    const auto& plan = *activePso->translatedPlan;
    const PreResolvedComputeBinding* const prep =
        AcquirePreResolvedComputeBinding(activePso->translatedPlan, activeRoot);
    const auto access = prep
        ? prep->access
        : pc_compat::scarlett_compute::ClassifyComputeResourceAccess(plan, plan.cs.psv0);
    auto& counters = pc_compat::scarlett_compute::GetComputeDispatchCounters();
    auto& translatedCounters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();

    auto traceEvent = [&plan, &translatedCounters](bool recorded, const char* reason) noexcept {
        auto& count = recorded ? translatedCounters.recorded : translatedCounters.skipped;
        const auto n = count.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if ((n <= 16ull || std::has_single_bit(n)) && pc_compat::TraceEnabled()) {
            const auto& hash = plan.sourceSha256;
            pc_compat::Trace(
                "[pc_compat][translated-compute] %s reason=%s sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                recorded ? "exec" : "skip", reason,
                unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
        }
    };
    auto rejectDispatch = [&](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr,
        UINT failedParamIndex = UINT_MAX,
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
        UINT64 failedTitleVa = 0ull) noexcept -> bool {
        traceEvent(false, reason);
        const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
        const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
        if (skipCounter) {
            skipCounter->fetch_add(1ull, std::memory_order_relaxed);
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = Rec::DispatchReport{
            Outcome::StrictRejected, E_NOTIMPL, reason,
            failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
        return true;
    };

    UINT groupsX = execIn.groupsX;
    UINT groupsY = execIn.groupsY;
    UINT groupsZ = execIn.groupsZ;
    bool convertedThreadDims = false;
    if (execIn.isIndirect) {
        if (!execIn.cmdSig || !execIn.argBuffer || execIn.maxCount == 0u) {
            return rejectDispatch("translated-invalid-indirect-args", &counters.skippedUnbackedRootVa);
        }
    } else {
        if ((execIn.dispatchFlags & pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions) != 0u &&
            pc_compat::scarlett_compute::DispatchThreadDimensionsEnabled()) {
            const auto dims = pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(plan);
            if (dims[0] > 0u && dims[1] > 0u && dims[2] > 0u) {
                groupsX = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsX, dims[0]);
                groupsY = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsY, dims[1]);
                groupsZ = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsZ, dims[2]);
                convertedThreadDims = true;
            } else {
                return rejectDispatch("translated-missing-thread-group-dimensions");
            }
        }
        if (const char* reason = pc_compat::scarlett_compute::ValidateTranslatedDispatchGroups(
                groupsX, groupsY, groupsZ)) {
            return rejectDispatch(reason, &counters.skippedUnbackedRootVa);
        }
    }

    OptComputeListState* const statePtr = AcquireOptComputeListState(self, desktop);
    if (!statePtr) {
        return false;
    }
    OptComputeListState& state = *statePtr;
    RefreshOptComputeHeapState(state, activeDesktopHeaps);
    if (!state.viewHeap) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectDispatch("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
    }
    if ((plan.viewHeapLimit != 0u && plan.viewHeapLimit >= state.viewHeapNumDescriptors) ||
        (plan.rawViewsBase != 0u &&
         (plan.rawViewsBase <= (plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)) ||
          UINT64{plan.rawViewsBase} + UINT64{plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)} >=
              UINT64{state.viewHeapNumDescriptors}))) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectDispatch("translated-incompatible-view-heap", &counters.skippedUnresolvedTable);
    }

    const bool isComputeQueueList = state.isComputeQueueList;
    const bool indexesGlobalHeap = prep
        ? prep->indexesGlobalHeap
        : pc_compat::translated_shader_cache::UsesDirectResourceHeap(plan.cs.featureMask);
    const UINT rawThreadsX = (!execIn.isIndirect && convertedThreadDims) ? execIn.groupsX : 0u;
    // CPU completion observation is only telemetry. Traversal can consume a
    // prior GPU build in the same recording and can fault in mapped nodes.
    const bool bvhTraversalEnabled = self->bvhRaytracingActive;
    const bool tracksBvhBuild = !execIn.isIndirect && self->bvhRaytracingActive &&
        self->translatedPageDirectory && IsBvh4Constructor(*activePso);
    const bool needsBindlessUmaRefresh = prep
        ? prep->needsBindlessUmaRefresh
        : pc_compat::translated_shader_cache::NeedsBindlessHeapUmaRefresh(plan.cs.featureMask);

    // Always run the resource preparation and write-publication path. The
    // descriptor bridge owns immutable leases; do not replay a dispatch snapshot.
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (!state.samplerHeap) {
        ID3D12Device* dev = resolveCtx.desktopDevice;
        ComPtr<ID3D12Device> fallbackDev;
        if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
            dev = fallbackDev.Get();
        }
        if (dev) {
            fallbackSamplerHeap = self->computeRecording.AcquireFallbackSamplerHeap(dev);
        }
        if (!fallbackSamplerHeap) {
            translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
        }
    }

    self->PrepareDynamicTableLeases();
    const size_t leasesBefore = self->dynamicTableLeases.size();
    const bool anyRootBindingStaged = self->computeRecording.HasAnyStagedRootBinding();

    enum class UdFailSubcase : UINT8 {
        None = 0u,
        Const,
        TableUnbound,
        TableResolve,
        TableHeapBound,
        TableLimit,
    };
    UdFailSubcase udFailSubcase = UdFailSubcase::None;
    std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> udDwords{};
    uint32_t udCount = 0u;
    uint8_t failedUdSlot = 0u;
    const char* udFailReason = "translated-userdata-failed";
    const char* tableFailure = nullptr;
    HRESULT udTableResolveHr = S_OK;
    UINT failedRequestedCount = 0u;
    UINT failedHalfSpan = 0u;

    std::array<OptResolvedTableInfo, 16u> dispatchTables{};
    UINT dispatchTableCount = 0u;
    struct ScopedClearOptScratchRefs {
        OptComputeListState& st;
        ~ScopedClearOptScratchRefs() noexcept { st.ClearDispatchScratchRefs(); }
    } clearScratchGuard{state};
    auto& uavBarrierResources = state.scratchUavBarrierResources;
    uavBarrierResources.clear();
    bool hasUnresolvedTableUav = false;
    bool anyUnscannedViewTable = false;
    bool workListAllocationFailed = false;
    auto& uavShadowLeases = state.scratchUavShadowLeases;
    uavShadowLeases.clear();
    auto& directUavShadowTables = state.scratchDirectUavShadowTables;
    directUavShadowTables.clear();
    auto& dispatchBoundAliasTwins = state.scratchBoundAliasTwins;
    dispatchBoundAliasTwins.clear();
    auto& textureViews = state.scratchTextureViews;
    textureViews.clear();
    auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    auto addUavBarrierResource = [&](ID3D12Resource* res) noexcept {
        try {
            AppendUniqueResource(uavBarrierResources, res);
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    auto addUavShadowLease = [&](const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease) noexcept {
        if (!lease || lease->UavShadows().empty() ||
            std::find(uavShadowLeases.begin(), uavShadowLeases.end(), lease) != uavShadowLeases.end()) {
            return;
        }
        try {
            uavShadowLeases.push_back(lease);
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    auto addDirectUavShadowTable = [&](UINT64 handle, UINT count) noexcept {
        if (handle == 0ull || count == 0u) {
            return;
        }
        for (auto& table : directUavShadowTables) {
            if (table.titleHandle == handle) {
                table.count = (std::max)(table.count, count);
                return;
            }
        }
        try {
            directUavShadowTables.push_back({handle, count});
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    const auto recordViewAccess = [&](UINT64 handle, UINT count, const OptComputeTableScan& scan,
                                      std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preTokens,
                                      bool wantTextures = true,
                                      bool wantWriters = true) noexcept {
        if (!wantTextures && !wantWriters) {
            return;
        }
        try {
            auto& aliasOut = state.scratchAliasAccess;
            // Note parameter order: (scanUavs, collectTextures). Texture UAVs also need
            // TextureViewAccess entries for state transitions and GPU-written tracking.
            ScanTableAliasAccessInto(
                descriptors, handle, count, &scan, wantWriters,
                wantTextures || wantWriters, preTokens, aliasOut);
            if (wantWriters) {
                anyUnscannedViewTable |= !aliasOut.complete;
            }
            for (auto* twin : aliasOut.boundTwins) {
                AppendUniqueResource(dispatchBoundAliasTwins, twin);
            }
            for (auto* writer : aliasOut.writers) {
                if (self->computeRecording.RetainExternalObject(writer)) {
                    addUavBarrierResource(writer);
                } else {
                    hasUnresolvedTableUav = true;
                }
            }
            for (auto& texture : aliasOut.textures) {
                textureViews.push_back(std::move(texture));
            }
            aliasOut.textures.clear();
        } catch (...) {
            state.scratchAliasAccess.textures.clear();
            workListAllocationFailed = true;
        }
    };
    auto maybeRefreshTableUma = [&](UINT64 titleHandle, UINT resolvedCount,
                                    const OptComputeTableScan* scan,
                                    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScanned = {},
                                    bool mayAccessBufSrv = true,
                                    bool mayAccessTexSrv = true) noexcept {
        if (!tableRefreshCtx.resourceRegistry || !descriptors) {
            return;
        }
        const bool runTexSync = mayAccessTexSrv &&
            (!scan || !scan->valid || scan->scannedCount < resolvedCount ||
             scan->hasNonTokenNonZero || scan->hasSrvOrLazySrvToken || scan->hasDeferredUmaTexToken);
        const UINT refreshCount = mayAccessBufSrv
            ? ComputeTableUmaBufferRefreshCount(scan, resolvedCount)
            : 0u;
        if (!runTexSync && refreshCount == 0u) {
            return;
        }
        ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
        const bool profTblUma = cmdlist_telemetry::IsPhaseProfileEnabledFast();
        LARGE_INTEGER t0{};
        LARGE_INTEGER t1{};
        if (profTblUma) {
            QueryPerformanceCounter(&t0);
        }
        if (runTexSync) {
            // Sync CPU-updated UMA textures bound in this compute table (O(1) cached per
            // command list and skipped immediately when scan proves no SRV tokens exist).
            bool recordedTexUpload = false;
            translated_gfx_detail::SyncTranslatedTableUmaTextures(
                *self, titleHandle, resolvedCount, recordedTexUpload, scan, preScanned);
            if (recordedTexUpload) {
                self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
                self->desktopGfxCache.InvalidateAll();
                state.InvalidateBindFilter();
            }
        }
        UINT64 texTicks = 0ull;
        if (profTblUma) {
            QueryPerformanceCounter(&t1);
            if (runTexSync && t1.QuadPart > t0.QuadPart) {
                texTicks = static_cast<UINT64>(t1.QuadPart - t0.QuadPart);
            }
        }
        if (refreshCount == 0u) {
            if (profTblUma && texTicks != 0ull) {
                AddComputeTblUmaSubTicks(texTicks, 0ull);
            }
            return;
        }
        PreScannedTableUmaHint umaHint{};
        const bool hasHint = BuildOptTableUmaHint(scan, refreshCount, preScanned, umaHint);
        (void)RefreshTranslatedTableUmaBuffers(
            tableRefreshCtx, descriptors, titleHandle, refreshCount, preScanned,
            hasHint ? &umaHint : nullptr);
        if (profTblUma) {
            LARGE_INTEGER t2{};
            QueryPerformanceCounter(&t2);
            const UINT64 bufTicks =
                (t2.QuadPart > t1.QuadPart) ? static_cast<UINT64>(t2.QuadPart - t1.QuadPart) : 0ull;
            AddComputeTblUmaSubTicks(texTicks, bufTicks);
        }
    };
    const bool hasDispatchThreadsXUd = prep
        ? prep->hasDispatchThreadsXUd
        : std::any_of(plan.cs.userData.begin(), plan.cs.userData.end(), [](const auto& u) {
            return u.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                   u.otherCode == pc_compat::translated_shader_cache::kUserDispatchThreadsX;
        });

    OptSpecialUdHelper specialHelper{self};
    pc_compat::translated_shader_cache::SpecialUserDataContext specialCtx{};
    specialCtx.context = &specialHelper;
    specialCtx.resolveViewAddress = &OptSpecialUdHelper::ResolveViewAddress;
    specialCtx.resolveViewBias = &OptSpecialUdHelper::ResolveViewBias;
    specialCtx.resolveRootAddress = &OptSpecialUdHelper::ResolveRootAddress;
    specialCtx.dispatchThreadsX = rawThreadsX;
    specialCtx.bvhEmpty = pc_compat::translated_shader_cache::BvhEmptyUserData(bvhTraversalEnabled);

    pc_compat::translated_shader_cache::TranslatedPageDirectoryBinding memBinding{};
    pc_compat::ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket slotMemoryBvhCompletion{};
    uint64_t smallSlotMemoryWriteVa = 0ull;
    if (plan.memory.Required()) {
        auto* pageDir = self->translatedPageDirectory.get();
        if (!pageDir || !descriptors ||
            !EnsureHeapRegisteredWithPageDirectory(pageDir, self->descriptors.get(), state.viewHeap)) {
            if (execIn.isIndirect) {
                translatedCounters.skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
            }
            return rejectDispatch("slot-memory-heap-unavailable", &counters.skippedUnbackedRootVa);
        }
        SlotMemoryAddressSet addressSet{};
        const auto appendRootAddr = [&](uint64_t va) noexcept {
            addressSet.Append(va);
        };
        const auto appendWrittenAddr = [&](uint64_t va, uint64_t viewSpanBytes) noexcept {
            addressSet.Append(va, true, ResolveWrittenAddressWindowBytes(self, va, viewSpanBytes));
        };
        auto isRootSlotUav = [&](uint8_t slot, D3D12_ROOT_PARAMETER_TYPE stagedType) noexcept -> bool {
            if (stagedType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                return true;
            }
            return activeRoot &&
                   slot < activeRoot->params.size() &&
                   activeRoot->params[slot].type == D3D12_ROOT_PARAMETER_TYPE_UAV;
        };
        for (const auto& rd : plan.rootDescriptors) {
            const auto staged = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot);
            if (staged.bound && staged.titleVa != 0ull) {
                appendRootAddr(staged.titleVa);
                if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                    isRootSlotUav(rd.titleSlot, staged.type)) {
                    appendWrittenAddr(staged.titleVa, 0ull);
                }
            }
        }
        // Translated kFeatSlotMemory builders lower title root descriptors into
        // kUserRootAddressLo/Hi (and ray-traversal shaders lower table views into
        // kUserViewAddressLo/Hi), leaving plan.rootDescriptors empty. Inspect both
        // to open UAV bindings for writes and map referenced pages.
        bool hasRootAddrUd = false;
        bool hasRawRootUav = false;
        bool hasViewAddrUd = false;
        bool hasTableUd = false;
        if (prep) {
            hasTableUd = prep->hasTableUd;
            hasRootAddrUd = prep->hasRootAddrUd;
            hasViewAddrUd = prep->hasViewAddrSpecialUd;
            for (const auto& slotInfo : prep->memRootAddrSlots) {
                const auto staged = self->computeRecording.GetStagedRootDescriptor(slotInfo.slot);
                if (staged.bound && staged.titleVa != 0ull) {
                    appendRootAddr(staged.titleVa);
                    if (staged.type == D3D12_ROOT_PARAMETER_TYPE_UAV || slotInfo.rootParamIsUav) {
                        hasRawRootUav = true;
                        appendWrittenAddr(staged.titleVa, 0ull);
                    }
                }
            }
            for (const auto& viewEntry : prep->memViewAddrEntries) {
                uint64_t viewVa = 0ull;
                if (OptSpecialUdHelper::ResolveViewAddress(&specialHelper, viewEntry.slot, viewEntry.dword, viewVa) &&
                    viewVa != 0ull) {
                    appendRootAddr(viewVa);
                    if (specialHelper.cachedViewUav) {
                        appendWrittenAddr(viewVa, specialHelper.cachedViewSpanBytes);
                    }
                }
            }
        } else {
            uint64_t seenRootAddrSlotMask = 0ull;
            for (const auto& u : plan.cs.userData) {
                if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable) {
                    hasTableUd = true;
                } else if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther) {
                    if (u.otherCode == pc_compat::translated_shader_cache::kUserRootAddressLo ||
                        u.otherCode == pc_compat::translated_shader_cache::kUserRootAddressHi) {
                        hasRootAddrUd = true;
                        const uint64_t slotBit = (u.slot < 64u) ? (uint64_t{1} << u.slot) : 0ull;
                        if (slotBit == 0ull || (seenRootAddrSlotMask & slotBit) == 0ull) {
                            seenRootAddrSlotMask |= slotBit;
                            const auto staged = self->computeRecording.GetStagedRootDescriptor(u.slot);
                            if (staged.bound && staged.titleVa != 0ull) {
                                appendRootAddr(staged.titleVa);
                                if (isRootSlotUav(u.slot, staged.type)) {
                                    hasRawRootUav = true;
                                    appendWrittenAddr(staged.titleVa, 0ull);
                                }
                            }
                        }
                    } else if (u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressLo ||
                               u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressHi) {
                        hasViewAddrUd = true;
                        uint64_t viewVa = 0ull;
                        if (OptSpecialUdHelper::ResolveViewAddress(&specialHelper, u.slot, u.dword, viewVa) &&
                            viewVa != 0ull) {
                            appendRootAddr(viewVa);
                            if (specialHelper.cachedViewUav) {
                                appendWrittenAddr(viewVa, specialHelper.cachedViewSpanBytes);
                            }
                        }
                    }
                }
            }
        }
        pc_compat::SlotMemoryDispatchClassInput classInput{};
        classInput.isKnownBvhConstructor = tracksBvhBuild;
        classInput.usesDispatchThreadsX = hasDispatchThreadsXUd;
        classInput.usesRootAddressUserData = hasRootAddrUd;
        classInput.usesViewAddressUserData = hasViewAddrUd;
        classInput.usesDescriptorTables = hasTableUd || !plan.cs.tableSpans.empty();
        classInput.hasNativeRootDescriptors = !plan.rootDescriptors.empty();
        classInput.hasRawRootUav = hasRawRootUav;
        classInput.hasAnyWrittenAddress = (addressSet.writtenCount > 0u);
        const pc_compat::SlotMemoryDispatchKind dispatchKind =
            pc_compat::ClassifySlotMemoryDispatch(classInput);
        const bool isBuilderDispatch =
            (dispatchKind == pc_compat::SlotMemoryDispatchKind::StructureBuilder);
        if (isBuilderDispatch && activeRoot) {
            const UINT paramLimit = static_cast<UINT>((std::min)(
                activeRoot->params.size(),
                static_cast<size_t>(pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams)));
            for (UINT slot = 0u; slot < paramLimit; ++slot) {
                const auto staged = self->computeRecording.GetStagedRootDescriptor(slot);
                if (!staged.bound || staged.titleVa == 0ull) {
                    continue;
                }
                if (addressSet.writtenCount == 0u) {
                    const bool isUav = prep
                        ? (staged.type == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                           std::find(prep->memBuilderUavRootSlots.begin(), prep->memBuilderUavRootSlots.end(),
                                     static_cast<uint8_t>(slot)) != prep->memBuilderUavRootSlots.end())
                        : isRootSlotUav(static_cast<uint8_t>(slot), staged.type);
                    if (isUav) {
                        appendRootAddr(staged.titleVa);
                        appendWrittenAddr(staged.titleVa, 0ull);
                        continue;
                    }
                }
                // Include read-only root SRV/CBV buffer addresses for builder dispatches so
                // TLAS instance-descriptor upload rings get scanned for 40-bit BLAS pointers.
                if (staged.titleVa >= 0x100000000ull &&
                    (staged.type == D3D12_ROOT_PARAMETER_TYPE_SRV ||
                     staged.type == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
                    appendRootAddr(staged.titleVa);
                }
            }
        }
        std::vector<uint32_t> rootConsts;
        if (addressSet.overflow || !CollectSeparatedRootConstants(
            [&](UINT slot, const UINT32*& ptr, UINT& cnt) noexcept {
                return self->computeRecording.TryGetStagedConstantsPadded(slot, ptr, cnt);
            }, rootConsts)) {
            return rejectDispatch("slot-memory-dependency-collection", &counters.skippedUnbackedRootVa);
        }
        pc_compat::ScarlettTranslatedPageDirectory::DispatchPrepareRequest memReq{};
        memReq.cmdList = desktop;
        memReq.visibleHeap = state.viewHeap;
        memReq.frameIndex = self->activePassShared
            ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : 0ull;
        memReq.rootAddresses = addressSet.addresses.data();
        memReq.rootAddressCount = addressSet.count;
        memReq.writtenAddresses = addressSet.written.data();
        memReq.writtenAddressCount = addressSet.writtenCount;
        memReq.writtenAddressWindowBytes = addressSet.writtenWindows.data();
        memReq.rootConstants = rootConsts.data();
        memReq.rootConstantCount = rootConsts.size();
        memReq.isBuilder = isBuilderDispatch;
        memReq.dispatchKind = dispatchKind;
        memReq.recordingReferences = std::addressof(self->slotMemoryReferences);
        if (tracksBvhBuild) {
            memReq.bvhOutput = pc_compat::FindSlotMemoryBvhBuildOutput(self->computeRecording);
            if (memReq.bvhOutput.titleAddress != 0ull) {
                memReq.bvhCompletion = &slotMemoryBvhCompletion;
            }
        }
        {
            ScopedPhaseTimer subSlotMem(GetPhaseProfileCounters().computeSubSlotMemoryTicks);
            memBinding = pageDir->PrepareForDispatch(memReq);
        }
        const UINT viewHeapSize = state.viewHeapNumDescriptors;
        if (!memBinding.Satisfies(plan.memory, viewHeapSize)) {
            if (execIn.isIndirect) {
                translatedCounters.skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
            }
            return rejectDispatch("slot-memory-binding-unsatisfied", &counters.skippedUnbackedRootVa);
        }
        specialCtx.memoryHeapBaseSlot = memBinding.memoryHeapBaseSlot;
        specialCtx.hasMemoryHeapBase = true;
        if (ID3D12Resource* dirRes = pageDir->DirectoryGpuResourceForTesting()) {
            (void)self->computeRecording.RetainExternalObject(dirRes);
        }
        if (ID3D12Resource* faultRes = pageDir->FaultResourceForTesting()) {
            (void)self->computeRecording.RetainExternalObject(faultRes);
        }
        self->slotMemoryUsedInList = true;
        // Size/counter kernels have a single thread and a bounded output.
        // Do not read back large builder or traversal buffers on every dispatch.
        if (!execIn.isIndirect && isBuilderDispatch && addressSet.writtenCount == 1u &&
            groupsX == 1u && groupsY == 1u && groupsZ == 1u &&
            pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(plan) ==
                std::array<UINT, 3>{1u, 1u, 1u}) {
            smallSlotMemoryWriteVa = addressSet.written[0];
            if (self->slotMemoryReferences) {
                self->slotMemoryReferences->hasBvhSizeQuery = true;
            }
            // Conservative pre-populate safety floor when a 1-thread postbuild
            // compacted-size query (infoType == 1) targets a zeroed 8-byte slot;
            // synchronous publication at ExecuteCommandLists then overwrites it
            // with the exact GPU-computed compacted size.
            if ((smallSlotMemoryWriteVa & 7ull) == 0ull &&
                rootConsts.size() >= 3u &&
                rootConsts[1] >= 1u && rootConsts[1] <= 0x1Fu &&
                rootConsts[2] == 1u) {
                const uint64_t srcBvhVa =
                    uint64_t{rootConsts[0]} | (uint64_t{rootConsts[1]} << 32u);
                constexpr uint64_t kMaxConservativeBvhBytes = 64ull * 1024ull * 1024ull;
                uint64_t conservativeBytes = 0ull;
                if ((srcBvhVa & 0xFFull) == 0ull && srcBvhVa >= 0x100000000ull &&
                    (srcBvhVa >> pc_compat::ScarlettTranslatedPageDirectory::kPageShift) <
                        pc_compat::ScarlettTranslatedPageDirectory::kClampSentinelPage) {
                    const uint64_t srcCpu = pc_compat::mapped_identity::ResolveDirectReadableCpuVa(srcBvhVa, 8u);
                    if (srcCpu != 0ull) {
                        uint32_t hdrWords[2]{};
                        if (pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                                reinterpret_cast<const void*>(static_cast<uintptr_t>(srcCpu)),
                                hdrWords, sizeof(hdrWords))) {
                            const auto packedHdr = pc_compat::mapped_identity::DecodePackedBvhHeader(
                                hdrWords[0], hdrWords[1], srcBvhVa,
                                0x100000000ull,
                                uint64_t{pc_compat::ScarlettTranslatedPageDirectory::kClampSentinelPage} <<
                                    pc_compat::ScarlettTranslatedPageDirectory::kPageShift);
                            if (packedHdr.valid) {
                                conservativeBytes = (packedHdr.byteLength + 255ull) & ~255ull;
                            }
                        }
                    }
                    if (conservativeBytes == 0ull && self->resourceRegistry) {
                        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata bvhMeta{};
                        if (self->resourceRegistry->TryPeekAnyMetadata(
                                srcBvhVa, bvhMeta, D3D12_RESOURCE_DIMENSION_BUFFER) &&
                            bvhMeta.exactBase &&
                            bvhMeta.backingBytes >= 256ull &&
                            bvhMeta.backingBytes <= kMaxConservativeBvhBytes) {
                            conservativeBytes = (bvhMeta.backingBytes + 255ull) & ~255ull;
                        }
                    }
                }
                if (conservativeBytes >= 256ull && conservativeBytes <= kMaxConservativeBvhBytes) {
                    const uint64_t dstCpu =
                        pc_compat::mapped_identity::ResolveDirectReadableCpuVa(smallSlotMemoryWriteVa, 8u);
                    if (dstCpu != 0ull &&
                        pc_compat::mapped_identity::VerifyCpuRangeAccess(dstCpu, 8u, /*requireWritable=*/true)) {
                        uint64_t existingVal = 0ull;
                        if (pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                                reinterpret_cast<const void*>(static_cast<uintptr_t>(dstCpu)),
                                &existingVal, sizeof(existingVal)) &&
                            existingVal == 0ull) {
                            (void)pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                                &conservativeBytes,
                                reinterpret_cast<void*>(static_cast<uintptr_t>(dstCpu)),
                                sizeof(conservativeBytes));
                        }
                    }
                }
            }
            // A native resource uses the existing per-dispatch readback. Raw
            // pages are snapshotted at submission boundaries instead.
            self->slotMemoryRawWritePages.insert(smallSlotMemoryWriteVa >>
                pc_compat::ScarlettTranslatedPageDirectory::kPageShift);
        }
    }

    const bool planHasHalfViews = prep
        ? prep->planHasHalfViews
        : ((((plan.featureMask | plan.cs.featureMask) & pc_compat::translated_shader_cache::kFeatHalfViews) != 0u) ||
           plan.cs.HasHalfViews());
    bool halfViewsPreValid = true;
    if (planHasHalfViews) {
        if (prep) {
            if (!prep->halfViewsStaticValid) {
                halfViewsPreValid = false;
                udFailSubcase = prep->halfViewsFailIsLimit ? UdFailSubcase::TableLimit : UdFailSubcase::TableResolve;
                udTableResolveHr = prep->halfViewsFailIsLimit ? S_OK : E_INVALIDARG;
                udFailReason = prep->halfViewsStaticFailReason;
                failedUdSlot = prep->halfViewsStaticFailSlot;
            } else {
                for (const uint8_t reqSlot : prep->halfViewRequiredSlots) {
                    const auto staged = self->computeRecording.GetStagedTable(reqSlot);
                    if (!staged.bound || staged.titleHandle == 0ull) {
                        halfViewsPreValid = false;
                        udFailSubcase = UdFailSubcase::TableUnbound;
                        udFailReason = "translated-half-views-table-unbound";
                        failedUdSlot = reqSlot;
                        break;
                    }
                }
            }
        } else if (!plan.cs.HasHalfViews()) {
            halfViewsPreValid = false;
            udFailSubcase = UdFailSubcase::TableResolve;
            udTableResolveHr = E_INVALIDARG;
            udFailReason = "translated-half-views-missing-metadata";
        } else {
            constexpr UINT kMaxHalfViewSpan = 4096u;
            for (const auto& place : plan.cs.halfViews) {
                if (!place.IsDescriptorSlotAligned()) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unaligned-place";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                bool inUserDataTable = false;
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable &&
                        u.slot == place.rootSlot) {
                        inUserDataTable = true;
                        break;
                    }
                }
                bool isRootDesc = false;
                for (const auto& rd : plan.rootDescriptors) {
                    if (rd.titleSlot == place.rootSlot) {
                        isRootDesc = true;
                        break;
                    }
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (place.rootSlot >= pc_compat::translated_shader_cache::kMinSyntheticRootSlot ||
                    !inUserDataTable || isRootDesc ||
                    !activeRoot->AcceptsDescriptorTable(place.rootSlot)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unsupported-slot";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                if (relIdx == UINT32_MAX || relIdx + 1u > kMaxHalfViewSpan ||
                    (plan.viewHeapLimit != 0u && relIdx >= plan.viewHeapLimit)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableLimit;
                    udFailReason = "translated-half-views-slot-oob";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                const auto staged = self->computeRecording.GetStagedTable(place.rootSlot);
                if (!staged.bound || staged.titleHandle == 0ull) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableUnbound;
                    udFailReason = "translated-half-views-table-unbound";
                    failedUdSlot = place.rootSlot;
                    break;
                }
            }
        }
    }

    auto resolveTableSlot = [&](
        uint8_t titleSlot,
        const PreResolvedComputeBinding::TableSlotPlan* preTable,
        uint32_t& outHeapIndex,
        bool& outIsSampler) noexcept -> bool {
            const auto stagedTable = self->computeRecording.GetStagedTable(titleSlot);
            if (!stagedTable.bound || !descriptors) {
                udFailSubcase = UdFailSubcase::TableUnbound;
                return false;
            }
            const UINT64 titleHandle = stagedTable.titleHandle;
            std::array<uint32_t, 64u> fallbackHalfViewSlots{};
            std::span<const uint32_t> halfViewRelSlots{};
            uint32_t halfRequiredSpan = 0u;
            uint64_t halfViewSig = 0ull;
            bool boundedTable = false;
            bool shaderMayReadCbv = false;
            bool tableMayAccessBufferSrv = true;
            bool tableMayAccessTextureSrv = true;
            bool tableMayAccessUav = true;
            bool tableHasExactAccessFlags = false;
            bool reqFullSpan = false;
            bool samplerTable = false;
            bool slotHasHalfViews = false;
            UINT shaderSpanDescriptors = 0u;
            UINT tableCount = 0u;
            if (preTable && prep) {
                if (preTable->halfViewStaticError) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = preTable->halfViewStaticFailReason;
                    return false;
                }
                boundedTable = preTable->boundedTable;
                shaderMayReadCbv = preTable->shaderMayReadCbv;
                tableMayAccessBufferSrv = preTable->mayAccessBufferSrv;
                tableMayAccessTextureSrv = preTable->mayAccessTextureSrv;
                tableMayAccessUav = preTable->mayAccessUav;
                tableHasExactAccessFlags = preTable->hasExactAccessFlags;
                reqFullSpan = preTable->reqFullSpan;
                samplerTable = preTable->samplerTable;
                slotHasHalfViews = preTable->slotHasHalfViews;
                shaderSpanDescriptors = preTable->shaderSpanDescriptors;
                tableCount = preTable->baseTableCount;
                halfRequiredSpan = preTable->halfRequiredSpan;
                halfViewSig = preTable->halfViewSig;
                halfViewRelSlots = prep->HalfViewSlotsFor(*preTable);
            } else {
                boundedTable =
                    activeRoot->AcceptsDescriptorTable(titleSlot) &&
                    !activeRoot->params[titleSlot].tableHasUnboundedRange &&
                    activeRoot->params[titleSlot].tableDescriptorCount != 0u;
                const bool rootHasCbv = activeRoot->TableHasCbvRange(titleSlot);
                const auto shaderSpan = plan.cs.TableSpan(titleSlot);
                shaderSpanDescriptors = shaderSpan.descriptors;
                constexpr UINT kMaxHalfViewSpan = 4096u;
                const UINT rawBoundedCount = boundedTable
                    ? activeRoot->params[titleSlot].tableDescriptorCount
                    : 0u;
                uint32_t halfViewCount = 0u;
                uint32_t halfUnalignedCount = 0u;
                if (planHasHalfViews) {
                    if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                            plan.cs.halfViews, titleSlot, 0u,
                            fallbackHalfViewSlots.data(), static_cast<uint32_t>(fallbackHalfViewSlots.size()),
                            halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                        halfUnalignedCount != 0u) {
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_INVALIDARG;
                        tableFailure = "half-view-invalid-places";
                        return false;
                    }
                }
                halfViewRelSlots = std::span<const uint32_t>(fallbackHalfViewSlots.data(), halfViewCount);
                slotHasHalfViews = !halfViewRelSlots.empty();
                if (slotHasHalfViews && (halfRequiredSpan == 0u || halfRequiredSpan > kMaxHalfViewSpan)) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-invalid-span";
                    return false;
                }
                halfViewSig = slotHasHalfViews
                    ? pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots)
                    : 0ull;
                if (shaderSpan.descriptors != 0u) {
                    tableCount = shaderSpan.descriptors;
                } else if (boundedTable) {
                    tableCount = rawBoundedCount;
                } else {
                    tableCount = activeRoot->EstimateTableDescriptorCount(titleSlot, 64u, UINT_MAX);
                }
                if (slotHasHalfViews) {
                    tableCount = (std::max)(tableCount, halfRequiredSpan);
                }
                tableHasExactAccessFlags = shaderSpan.HasExactAccessFlags();
                shaderMayReadCbv = tableHasExactAccessFlags
                    ? shaderSpan.MayAccessCbv()
                    : ((shaderSpan.descriptors != 0u) ? shaderSpan.hasCbv : rootHasCbv);
                tableMayAccessBufferSrv = shaderSpan.MayAccessBufferSrv();
                tableMayAccessTextureSrv = shaderSpan.MayAccessTextureSrv();
                tableMayAccessUav = shaderSpan.MayAccessAnyUav();
                reqFullSpan = slotHasHalfViews || shaderSpan.descriptors != 0u || boundedTable;
                samplerTable = activeRoot->AcceptsDescriptorTable(titleSlot) &&
                    !activeRoot->params[titleSlot].ranges.empty() &&
                    activeRoot->params[titleSlot].ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            }
            failedRequestedCount = tableCount;
            failedHalfSpan = halfRequiredSpan;
            auto commitResolvedTable =
                [&](UINT resolvedHeapIdx,
                    bool resolvedIsSampler,
                    UINT resolvedSpan,
                    bool resolvedCbvVerified,
                    bool recordDispatchEntry) noexcept -> bool {
                outHeapIndex = resolvedHeapIdx;
                outIsSampler = resolvedIsSampler;
                if (recordDispatchEntry && dispatchTableCount < dispatchTables.size()) {
                    dispatchTables[dispatchTableCount++] = OptResolvedTableInfo{
                        titleHandle, tableCount, resolvedHeapIdx, resolvedIsSampler,
                        halfViewSig, resolvedSpan, resolvedCbvVerified};
                }
                return true;
            };
            for (UINT c = 0u; c < dispatchTableCount; ++c) {
                if (dispatchTables[c].titleHandle == titleHandle &&
                    dispatchTables[c].requestedCount == tableCount &&
                    dispatchTables[c].halfViewSig == halfViewSig &&
                    (!reqFullSpan || dispatchTables[c].resolvedCount >= tableCount) &&
                    (dispatchTables[c].isSampler || !shaderMayReadCbv || dispatchTables[c].cbvVerified)) {
                    return commitResolvedTable(
                        dispatchTables[c].heapIndex, dispatchTables[c].isSampler,
                        dispatchTables[c].resolvedCount, dispatchTables[c].cbvVerified,
                        false);
                }
            }

            auto& scan = state.scratchScan;
            scan.ResetPreservingCapacity();
            std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken,
                       OptComputeTableScan::kUmaPrefixTokenCapacity> scanPrefix;
            if (!samplerTable && descriptors->CpuCopyMirrorEnabled()) {
                ScanOptComputeTableTokensInto(titleHandle, tableCount, true, scanPrefix, scan);
            }
            auto preScannedTokens = scan.valid
                ? std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>(
                      scanPrefix.data(), scan.prefixTokenCount)
                : std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>{};
            // Only a complete scan can prove that the table has no CBVs.
            const bool cbvsAbsent = scan.valid && scan.scannedCount == tableCount &&
                !scan.hasCbvToken && !scan.hasNonTokenNonZero;
            const bool effectiveRequireCbvSnapshot =
                (shaderMayReadCbv || (!tableHasExactAccessFlags && shaderSpanDescriptors == 0u && scan.hasCbvToken)) && !cbvsAbsent;
            const bool cbvVerified = cbvsAbsent || effectiveRequireCbvSnapshot;
            const bool scannedPrefix = scan.valid && !scan.hasNonTokenNonZero;
            const UINT minimumCount = (std::max)({1u, shaderSpanDescriptors, halfRequiredSpan,
                scannedPrefix ? scan.populatedEnd : 1u});

            D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
            const UINT requestedCount = !reqFullSpan && scannedPrefix
                ? (std::min)(tableCount, (std::max)(minimumCount, 256u)) : tableCount;
            constexpr UINT stepDownCounts[] = {256u, 64u};
            UINT resolvedCount = 0u;
            {
                ScopedPhaseTimer subUdRes(GetPhaseProfileCounters().computeSubUdResolveTicks);
                udTableResolveHr = binding_detail::ResolveTranslatedTable(
                    *descriptors, titleHandle, requestedCount, minimumCount,
                    reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots,
                    scannedPrefix ? std::span<const UINT>{stepDownCounts} : std::span<const UINT>{},
                    gpuHandle, visibleHeap, heapIdx, heapType, lease, resolvedCount);
            }
            if (FAILED(udTableResolveHr) || !visibleHeap) {
                udFailSubcase = UdFailSubcase::TableResolve;
                tableFailure = udTableResolveHr == E_OUTOFMEMORY ? "descriptor-lease-oom" : "descriptor-resolve";
                return false;
            }
            const bool isSampler = (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            if (heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !isSampler) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            if (slotHasHalfViews && isSampler) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            const bool heapBound = isSampler
                ? (visibleHeap == state.samplerHeap)
                : (visibleHeap == state.viewHeap);
            if (!heapBound) {
                udFailSubcase = UdFailSubcase::TableHeapBound;
                return false;
            }
            if (!isSampler && plan.viewHeapLimit != 0u && heapIdx >= plan.viewHeapLimit) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            if (!isSampler && tableMayAccessUav &&
                ((!reqFullSpan && shaderSpanDescriptors == 0u) ||
                 (resolvedCount < tableCount &&
                  (!scan.valid || scan.hasNonTokenNonZero || resolvedCount < scan.populatedEnd)))) {
                anyUnscannedViewTable = true;
            }
            if (slotHasHalfViews) {
                D3D12_CPU_DESCRIPTOR_HANDLE staging{};
                const bool coversHalfViews = lease ? lease->Count() >= halfRequiredSpan :
                    descriptors->TryResolveGpuToStagingCpu(titleHandle, halfRequiredSpan, staging);
                if (resolvedCount < halfRequiredSpan || !coversHalfViews) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-truncated-range";
                    return false;
                }
                if (plan.viewHeapLimit != 0u &&
                    UINT64{heapIdx} + UINT64{halfRequiredSpan} > UINT64{plan.viewHeapLimit}) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
            }

            const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* storedLeasePtr = nullptr;
            if (lease) {
                try {
                    storedLeasePtr = lease.Get();
                    self->dynamicTableLeases.push_back(std::move(lease));
                    addUavShadowLease(storedLeasePtr);
                } catch (...) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_OUTOFMEMORY;
                    return false;
                }
            }
            if (!isSampler) {
                const bool isDirectVis = (storedLeasePtr == nullptr);
                // Materialization can replace lazy/packed descriptors. A pre-resolve
                // token snapshot must not drive barriers or resource ownership after
                // the bridge has changed the slot's backing.
                if (scan.valid && (scan.hasLazyToken || scan.hasPendingRawToken ||
                    scan.hasDeferredUmaTexToken || scan.hasNonTokenNonZero)) {
                    scan.ResetPreservingCapacity();
                    ScanOptComputeTableTokensInto(titleHandle, resolvedCount, true, scanPrefix, scan);
                    preScannedTokens = scan.valid
                        ? std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>(
                            scanPrefix.data(), scan.prefixTokenCount)
                        : std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>{};
                }
                if (!scan.valid && tableMayAccessUav) anyUnscannedViewTable = true;
                recordViewAccess(titleHandle, resolvedCount, scan, preScannedTokens,
                    tableMayAccessTextureSrv, tableMayAccessUav);
                if (tableMayAccessUav && scan.valid && !scan.uavTokens.empty()) {
                    auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
                    const uint64_t curReclaim = tracker.CpuReclaimEpoch();
                    if (curReclaim != 0ull) {
                        struct ReclaimSeenEntry {
                            UINT64 handle = 0ull;
                            UINT count = 0u;
                            uint64_t reclaimEpoch = 0ull;
                        };
                        static thread_local std::array<ReclaimSeenEntry, 32u> s_reclaimSeen{};
                        static thread_local uint32_t s_reclaimVictim = 0u;
                        bool alreadyMarked = false;
                        for (const auto& e : s_reclaimSeen) {
                            if (e.handle == titleHandle && e.count == resolvedCount &&
                                e.reclaimEpoch == curReclaim) {
                                alreadyMarked = true;
                                break;
                            }
                        }
                        if (!alreadyMarked) {
                            for (const auto& uavTok : scan.uavTokens) {
                                ComPtr<ID3D12Resource> uavRes;
                                bool isNull = false;
                                D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
                                if (pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                                        descriptors, uavTok, uavRes, isNull, &uavDesc) &&
                                    !isNull && uavRes &&
                                    uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                                    tracker.MarkUavWritten(uavRes.Get(), &uavDesc);
                                }
                            }
                            bool updated = false;
                            for (auto& e : s_reclaimSeen) {
                                if (e.handle == titleHandle && e.count == resolvedCount) {
                                    e.reclaimEpoch = curReclaim;
                                    updated = true;
                                    break;
                                }
                            }
                            if (!updated) {
                                s_reclaimSeen[s_reclaimVictim++ & 31u] =
                                    ReclaimSeenEntry{titleHandle, resolvedCount, curReclaim};
                            }
                        }
                    }
                }
                if (isDirectVis && (tableMayAccessUav || tableMayAccessTextureSrv)) {
                    addDirectUavShadowTable(titleHandle, resolvedCount);
                }
                maybeRefreshTableUma(
                    titleHandle, resolvedCount, scan.valid ? &scan : nullptr, preScannedTokens,
                    tableMayAccessBufferSrv, tableMayAccessTextureSrv);
            }
            return commitResolvedTable(
                heapIdx, isSampler, resolvedCount, cbvVerified, true);
    };

    bool udOk = false;
    if (halfViewsPreValid) {
        if (prep && prep->canUseFastPack) {
            namespace cache = pc_compat::translated_shader_cache;
            udCount = prep->effectiveUdCount;
            std::memset(udDwords.data(), 0, static_cast<size_t>(udCount) * sizeof(uint32_t));
            udOk = true;
            // 1. Coalesced root-constant runs (one staged lookup per run).
            for (const auto& run : prep->constRuns) {
                const UINT32* ptr = nullptr;
                UINT stagedCount = 0u;
                if (self->computeRecording.TryGetStagedConstantsPadded(run.titleSlot, ptr, stagedCount) && ptr) {
                    for (UINT ci = 0u; ci < run.count; ++ci) {
                        const UINT src = UINT{run.srcDword} + ci;
                        udDwords[UINT{run.destUdIndex} + ci] = (src < stagedCount) ? ptr[src] : 0u;
                    }
                } else if (anyRootBindingStaged && run.rootAllowsZeroFallback &&
                           UINT32{run.srcDword} + UINT32{run.count} <= run.rootNum32BitValues) {
                    // Already zero-initialized above.
                } else {
                    udFailSubcase = UdFailSubcase::Const;
                    failedUdSlot = run.titleSlot;
                    udFailReason = "translated-unbound-root-constant";
                    udOk = false;
                    break;
                }
            }
            // 2. Pre-resolved unique descriptor-table slots.
            if (udOk) {
                for (const auto& t : prep->tables) {
                    uint32_t heapIndex = 0u;
                    bool isSampler = false;
                    if (!resolveTableSlot(t.titleSlot, &t, heapIndex, isSampler)) {
                        failedUdSlot = t.titleSlot;
                        udFailReason = "translated-unresolved-descriptor-table";
                        udOk = false;
                        break;
                    }
                    const uint32_t offsetBytes = heapIndex * (isSampler ? 16u : 32u);
                    for (uint8_t k = 0u; k < t.udIndexCount; ++k) {
                        udDwords[t.udIndices[k]] = offsetBytes;
                    }
                }
            }
            // 3. Pre-filtered special user-data entries (empty for most shaders).
            if (udOk && !prep->specialUds.empty()) {
                bool hasCachedRootVa = false;
                uint8_t cachedRootSlot = 0u;
                uint64_t cachedRootVa = 0ull;
                for (const auto& su : prep->specialUds) {
                    switch (su.otherCode) {
                    case cache::kUserMemoryBase:
                        if (!specialCtx.hasMemoryHeapBase) {
                            failedUdSlot = su.slot;
                            udFailReason = "translated-special-memory-base-unsupported";
                            udOk = false;
                        } else {
                            udDwords[su.udIndex] = specialCtx.memoryHeapBaseSlot;
                        }
                        break;
                    case cache::kUserViewAddressLo:
                    case cache::kUserViewAddressHi: {
                        uint64_t titleVa = 0ull;
                        if (!OptSpecialUdHelper::ResolveViewAddress(&specialHelper, su.slot, su.dword, titleVa)) {
                            titleVa = 0ull;
                        }
                        udDwords[su.udIndex] = (su.otherCode == cache::kUserViewAddressLo)
                            ? static_cast<uint32_t>(titleVa & 0xFFFFFFFFull)
                            : static_cast<uint32_t>(titleVa >> 32u);
                        break;
                    }
                    case cache::kUserViewBias:
                        // Populated after AcquireBoundedRootView when bounded root descriptors bind.
                        break;
                    case cache::kUserRootAddressLo:
                    case cache::kUserRootAddressHi: {
                        uint64_t titleVa = 0ull;
                        if (hasCachedRootVa && cachedRootSlot == su.slot) {
                            titleVa = cachedRootVa;
                        } else {
                            if (!OptSpecialUdHelper::ResolveRootAddress(&specialHelper, su.slot, titleVa)) {
                                titleVa = 0ull;
                            }
                            hasCachedRootVa = true;
                            cachedRootSlot = su.slot;
                            cachedRootVa = titleVa;
                        }
                        udDwords[su.udIndex] = (su.otherCode == cache::kUserRootAddressLo)
                            ? static_cast<uint32_t>(titleVa & 0xFFFFFFFFull)
                            : static_cast<uint32_t>(titleVa >> 32u);
                        break;
                    }
                    case cache::kUserDispatchThreadsX:
                        udDwords[su.udIndex] = specialCtx.dispatchThreadsX;
                        break;
                    case cache::kUserNanSlot:
                        udDwords[su.udIndex] = 0u;
                        break;
                    case cache::kUserBvhEmpty:
                        udDwords[su.udIndex] = specialCtx.bvhEmpty ? 1u : 0u;
                        break;
                    default:
                        failedUdSlot = su.slot;
                        udFailReason = "translated-special-userdata-unsupported";
                        udOk = false;
                        break;
                    }
                    if (!udOk) {
                        break;
                    }
                }
            }
        } else {
            udOk = pc_compat::translated_shader_cache::FillTranslatedUserDataDwords(
                plan.cs,
                [&](uint8_t titleSlot, uint32_t dwordIdx, uint32_t& outVal) noexcept -> bool {
                    if (dwordIdx >= pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
                        udFailSubcase = UdFailSubcase::Const;
                        return false;
                    }
                    const UINT32* ptr = nullptr;
                    UINT stagedCount = 0u;
                    if (self->computeRecording.TryGetStagedConstantsPadded(titleSlot, ptr, stagedCount) && ptr) {
                        outVal = (dwordIdx < stagedCount) ? ptr[dwordIdx] : 0u;
                        return true;
                    }
                    if (anyRootBindingStaged &&
                        titleSlot < activeRoot->params.size() &&
                        activeRoot->params[titleSlot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                        dwordIdx < activeRoot->params[titleSlot].num32BitValues) {
                        outVal = 0u;
                        return true;
                    }
                    udFailSubcase = UdFailSubcase::Const;
                    return false;
                },
                [&](uint8_t titleSlot, uint32_t& outHeapIndex, bool& outIsSampler) noexcept -> bool {
                    return resolveTableSlot(titleSlot, nullptr, outHeapIndex, outIsSampler);
                },
                udDwords, udCount, &failedUdSlot, &udFailReason, &specialCtx);
        }
    }

    if (!udOk) {
        self->dynamicTableLeases.resize(leasesBefore);
        translatedCounters.skipUserData.fetch_add(1ull, std::memory_order_relaxed);
        switch (udFailSubcase) {
        case UdFailSubcase::Const:
            translatedCounters.skipUdConst.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableUnbound:
            translatedCounters.skipUdTableUnbound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableResolve: {
            const auto sample = translatedCounters.skipUdTableResolve.fetch_add(
                1ull, std::memory_order_relaxed) + 1ull;
            if ((sample <= 16ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                const auto staged = self->computeRecording.GetStagedTable(failedUdSlot);
                const auto& hash = plan.sourceSha256;
                pc_compat::Trace(
                    "[pc_compat][translated-compute] table-resolve sample=%llu cs=%02X%02X%02X%02X "
                    "slot=%u handle=0x%llX "
                    "req=%u halfSpan=%u hr=0x%08lX reason=%s indirect=%u",
                    static_cast<unsigned long long>(sample),
                    static_cast<UINT>(hash[0]), static_cast<UINT>(hash[1]),
                    static_cast<UINT>(hash[2]), static_cast<UINT>(hash[3]),
                    static_cast<UINT>(failedUdSlot),
                    static_cast<unsigned long long>(staged.titleHandle),
                    failedRequestedCount, failedHalfSpan, static_cast<DWORD>(udTableResolveHr),
                    tableFailure ? tableFailure : udFailReason, execIn.isIndirect ? 1u : 0u);
            }
            break;
        }
        case UdFailSubcase::TableHeapBound:
            translatedCounters.skipUdTableHeapBound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableLimit:
            translatedCounters.skipUdTableLimit.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::None:
            break;
        }
        return rejectDispatch(udFailReason, &counters.skippedUnresolvedTable, failedUdSlot);
    }

    constexpr size_t kMaxRootDescs = pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables;
    if (plan.rootDescriptors.size() > kMaxRootDescs) {
        self->dynamicTableLeases.resize(leasesBefore);
        return rejectDispatch("translated-too-many-root-descs", &counters.skippedMissingRootOrMismatch);
    }
    std::array<pc_compat::scarlett_compute::ResolvedRootGpuVa, kMaxRootDescs> resolvedVas{};
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, kMaxRootDescs> boundedTables{};
    bool hasUmaPoolRoots = false;
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (pc_compat::translated_shader_cache::IsHwRtTlasRootSlot(rd.titleSlot) &&
            rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            const auto* tb = plan.cs.FindTlasBinding(rd.titleSlot);
            if (!tb) {
                self->dynamicTableLeases.resize(leasesBefore);
                translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-missing-tlas-binding", &counters.skippedMissingRootOrMismatch,
                                      rd.titleSlot, rd.paramType, 0ull);
            }
            uint64_t consoleTlasVa = 0ull;
            const auto tlasTable = self->computeRecording.GetStagedTable(tb->tableSlot);
            if (tlasTable.bound) {
                (void)ResolveComputeTableTlasTitleVa(self, tlasTable.titleHandle, tb->tableDword, consoleTlasVa);
            }
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            D3D12_GPU_VIRTUAL_ADDRESS hostTlasVa = 0ull;
            ComPtr<ID3D12Resource> hostTlasRes;
            if (!dev || !pc_compat::hwrt::ResolveTlasForShaderBind(
                    dev, consoleTlasVa, hostTlasVa, hostTlasRes) ||
                hostTlasVa == 0ull || !hostTlasRes) {
                self->dynamicTableLeases.resize(leasesBefore);
                translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-tlas-unavailable", &counters.skippedUnbackedRootVa,
                                      rd.titleSlot, rd.paramType, consoleTlasVa);
            }
            pc_compat::scarlett_compute::ResolvedRootGpuVa tlasResolved{};
            tlasResolved.resource = std::move(hostTlasRes);
            tlasResolved.gpuVirtualAddress = hostTlasVa;
            tlasResolved.remainingBytes = 0ull;
            tlasResolved.isUmaPoolBacked = false;
            resolvedVas[i] = std::move(tlasResolved);
            continue;
        }
        if (rd.titleSlot >= pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unsupported-root-slot", &counters.skippedExtendedDisabled,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        const auto staged = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot);
        if (!staged.bound || staged.type != rd.paramType) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unbound-root-desc", &counters.skippedUnboundParam,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        if (staged.titleVa == 0ull) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-null-root-va", &counters.skippedUnbackedRootVa,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        pc_compat::scarlett_compute::ResolvedRootGpuVa resolved{};
        bool ok = ResolveComputeRootGpuVa(&resolveCtx, staged.titleVa, rd.paramType, resolved);
        if ((!ok || !IsOptComputeRootVaCompat(resolved, rd.paramType)) &&
            resolveCtx.umaPool != nullptr &&
            (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            pc_compat::scarlett_compute::ResolvedRootGpuVa umaRes{};
            if (dev && resolveCtx.umaPool->Resolve(dev, staged.titleVa, rd.paramType, umaRes)) {
                resolved = std::move(umaRes);
                ok = true;
            }
        }
        if (!ok || !IsOptComputeRootVaCompat(resolved, rd.paramType)) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unbacked-root-va", &counters.skippedUnbackedRootVa,
                                  rd.titleSlot, rd.paramType, staged.titleVa);
        }
        if (resolved.isUmaPoolBacked) {
            hasUmaPoolRoots = true;
        }
        if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            hasUnresolvedTableUav |= !resolved.resource;
            addUavBarrierResource(resolved.resource.Get());
        }
        if (rd.boundedTable) {
            UINT byteBias = 0u;
            if (!translated_gfx_detail::AcquireBoundedRootView(
                    *self, state.viewHeap, resolved.resource.Get(), resolved.gpuVirtualAddress,
                    resolved.remainingBytes & ~3ull, rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV,
                    true, boundedTables[i], byteBias)) {
                self->dynamicTableLeases.resize(leasesBefore);
                return rejectDispatch("translated-bounded-root-allocation", &counters.skippedUnbackedRootVa,
                                      rd.titleSlot, rd.paramType, staged.titleVa);
            }
            if (prep && i < prep->rootDescViewBias.size() && !prep->rootDescViewBias[i].overflowed) {
                const auto& biasMap = prep->rootDescViewBias[i];
                for (uint8_t k = 0u; k < biasMap.count; ++k) {
                    udDwords[biasMap.udIndices[k]] = byteBias;
                }
            } else {
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                        u.otherCode == pc_compat::translated_shader_cache::kUserViewBias && u.slot == rd.titleSlot &&
                        u.index < udDwords.size()) {
                        udDwords[u.index] = byteBias;
                    }
                }
            }
        }
        resolvedVas[i] = std::move(resolved);
    }

    if (descriptors && state.viewHeap && (indexesGlobalHeap || needsBindlessUmaRefresh)) {
        // Only true bindless compute shaders dynamically index
        // ResourceDescriptorHeap[computed_idx] outside bound root tables; non-bindless
        // dispatches already materialize their exact bound table ranges above.
        if (indexesGlobalHeap && descriptors->HasAnyShaderVisiblePendingRawDirty()) {
            ScopedPhaseTimer subMatDirty(GetPhaseProfileCounters().computeSubMatDirtyTicks);
            if (descriptors->MaterializeDirtyForVisibleHeap(state.viewHeap) != 0u) {
                translated_gfx_detail::NoteDirectBindlessShadowHeapMaterialized();
            }
        }
        if (needsBindlessUmaRefresh) {
            ScopedPhaseTimer subBindless(GetPhaseProfileCounters().computeSubBindlessUmaTicks);
            const UINT64 curFrame = self->activePassShared
                ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                : 0ull;
            (void)RefreshBindlessHeapUmaBuffers(
                tableRefreshCtx, descriptors, state.viewHeap, curFrame);
        }
    }

    if (descriptors && self->resourceRegistry &&
        descriptors->GetResourceAddressRegistry() == nullptr) {
        descriptors->SetResourceAddressRegistry(self->resourceRegistry.get());
    }

    D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0ull;
    ID3D12Resource* chosenStride = nullptr;
    if (plan.strides.Required()) {
        ID3D12Resource* liveStride = nullptr;
        if (descriptors && state.viewHeap) {
            if (state.strideBridge == descriptors && state.liveStride != nullptr) {
                liveStride = state.liveStride;
            } else {
                liveStride = descriptors->AcquireLiveStrideBufferForNativeHeap(state.viewHeap);
                if (liveStride) {
                    state.strideBridge = descriptors;
                    state.liveStride = liveStride;
                }
            }
        }
        chosenStride = liveStride
            ? liveStride
            : (plan.zeroStrideBuffer ? plan.zeroStrideBuffer->Get() : nullptr);
        if (!chosenStride) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        strideVa = chosenStride->GetGPUVirtualAddress();
        if (!strideVa ||
            (chosenStride != state.retainedStride &&
             !self->computeRecording.RetainExternalObject(chosenStride))) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        state.retainedStride = chosenStride;
    }

    D3D12_GPU_VIRTUAL_ADDRESS viewAddressVa = 0ull;
    if (plan.strides.HasViewAddresses() ||
        (plan.featureMask & pc_compat::translated_shader_cache::kFeatSlotViewAddresses) != 0u) {
        if (plan.strides.slotViewAddressesParamIndex == UINT_MAX || !descriptors || !state.viewHeap) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-view-address-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        ID3D12Resource* const liveViewAddr =
            descriptors->AcquireLiveViewAddressBufferForNativeHeap(
                state.viewHeap, self->resourceRegistry.get());
        if (!liveViewAddr) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-view-address-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        viewAddressVa = liveViewAddr->GetGPUVirtualAddress();
        if (!viewAddressVa ||
            !self->computeRecording.RetainExternalObject(liveViewAddr)) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-view-address-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
    }

    ID3D12PipelineState* const retainPsoPtr = activePso->pipeline.Get();
    ID3D12RootSignature* const retainRootPtr = activePso->translatedRoot.Get();
    if ((retainPsoPtr != state.retainedPso && !self->computeRecording.RetainExternalObject(retainPsoPtr)) ||
        (retainRootPtr != state.retainedRoot && !self->computeRecording.RetainExternalObject(retainRootPtr)) ||
        (state.viewHeap != state.retainedViewHeap && !self->computeRecording.RetainExternalObject(state.viewHeap)) ||
        (state.samplerHeap && state.samplerHeap != state.retainedSamplerHeap &&
         !self->computeRecording.RetainExternalObject(state.samplerHeap)) ||
        (fallbackSamplerHeap && !self->computeRecording.RetainExternalObject(fallbackSamplerHeap)) ||
        (execIn.isIndirect &&
         (!self->computeRecording.RetainExternalObject(execIn.cmdSig) ||
          !self->computeRecording.RetainExternalObject(execIn.argBuffer) ||
          (execIn.countBuffer && !self->computeRecording.RetainExternalObject(execIn.countBuffer))))) {
        self->dynamicTableLeases.resize(leasesBefore);
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        return true;
    }
    state.retainedPso = retainPsoPtr;
    state.retainedRoot = retainRootPtr;
    state.retainedViewHeap = state.viewHeap;
    if (state.samplerHeap) {
        state.retainedSamplerHeap = state.samplerHeap;
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        if (resolvedVas[i].resource &&
            !self->computeRecording.RetainExternalObject(resolvedVas[i].resource.Get())) {
            self->dynamicTableLeases.resize(leasesBefore);
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    std::array<ID3D12Resource*, kMaxRootDescs> umaRestoreResources{};
    UINT umaRestoreCount = 0u;
    if (hasUmaPoolRoots) {
        bool aliasConflict = false;
        if (!self->computeRecording.PrepareTranslatedUmaPoolBarriers(
                desktop, plan.rootDescriptors,
                std::span<const pc_compat::scarlett_compute::ResolvedRootGpuVa>(
                    resolvedVas.data(), plan.rootDescriptors.size()),
                umaRestoreResources, umaRestoreCount, aliasConflict)) {
            self->dynamicTableLeases.resize(leasesBefore);
            if (aliasConflict) {
                translatedCounters.skipAlias.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-uma-srv-uav-alias", &counters.skippedUnbackedRootVa);
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    auto& syncedUavEntries = state.scratchSyncedUavEntries;
    syncedUavEntries.clear();
    {
        ScopedPhaseTimer subUavShadow(GetPhaseProfileCounters().computeSubUavShadowTicks);
        if (workListAllocationFailed || !CollectAndSyncOptUavShadows(
                self, desktop, tableRefreshCtx, descriptors,
                uavShadowLeases, directUavShadowTables, syncedUavEntries)) {
            self->dynamicTableLeases.resize(leasesBefore);
            if (umaRestoreCount > 0u) {
                self->computeRecording.RestoreTranslatedUmaPoolBarriers(
                    desktop, umaRestoreResources, umaRestoreCount);
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            if (!workListAllocationFailed && self->recordingStatus == DXGI_ERROR_UNSUPPORTED) {
                self->RecordFailure("ComputeDepthShadowPreSync", 0u, nullptr, DXGI_ERROR_UNSUPPORTED);
                outReport = {Outcome::StrictRejected, DXGI_ERROR_UNSUPPORTED,
                             "translated-depth-shadow-sync-unsupported"};
            } else {
                outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "translated-resource-tracking-oom"};
            }
            return true;
        }
        if (pc_compat::translated_shader_cache::UsesDirectResourceHeapBufferRead(plan.cs.featureMask) &&
            descriptors && state.viewHeap) {
            cmdlist_core_detail::FlushPendingBarriersIfAny(self);
            bool emittedGlobalUavBarrier = false;
            (void)translated_gfx_detail::SyncDirectBindlessReadOnlyBufferShadows(
                self, self->recordingGeneration, desktop, descriptors, state.viewHeap,
                [&](const pc_compat::ScarlettDescriptorBridge::UavShadowEntry& shadow, UINT64 copyBytes) noexcept {
                    (void)RefreshBufferShadowSource(
                        tableRefreshCtx, shadow, copyBytes, self->slotMemoryUsedInList,
                        /*protectUntrackedWrites=*/true);
                },
                [&](ID3D12Resource* srcRes) noexcept {
                    return self->computeRecording.UmaPoolStateBeforeCopy(srcRes);
                },
                [&](ID3D12Resource* res) noexcept {
                    return self->computeRecording.RetainExternalObject(res);
                },
                &emittedGlobalUavBarrier);
            if (emittedGlobalUavBarrier && self->indirectClampScratch) {
                self->indirectClampScratch->NoteGlobalUavBarrierEmittedForGeneration(
                    self->recordingGeneration, self->indirectClampBarrierEpoch);
            }
        }
    }
    const UINT uavBarrierResCount = static_cast<UINT>(uavBarrierResources.size());
    if (!dispatchBoundAliasTwins.empty()) {
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, desktop,
            dispatchBoundAliasTwins.data(), static_cast<UINT>(dispatchBoundAliasTwins.size()),
            uavBarrierResources.data(), uavBarrierResCount);
    }
    if (!textureViews.empty()) {
        const HRESULT viewHr = PrepareComputeTextureViews(*self, textureViews, syncedUavEntries);
        if (FAILED(viewHr)) {
            self->RestoreTextureStates();
            self->RecordFailure("ComputeTextureViews", 0u, nullptr, viewHr);
            return rejectDispatch("translated-texture-state-failed", nullptr,
                                  UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull);
        }
    }

    const UINT64 nativeBindEpoch = self->computeRecording.DesktopStateEpoch();
    // Payload-only ExecuteIndirect does not reset root parameters. Actual
    // clamp passes and other native pipeline changes advance the epoch.
    if (state.bindFilterEpoch != nativeBindEpoch) {
        state.InvalidateBindFilter();
    }
    size_t smallReadbackIndex = SIZE_MAX;
    if (smallSlotMemoryWriteVa != 0ull || (access.mayWriteBufferUav && !uavBarrierResources.empty())) {
        ScopedPhaseTimer subUavRb(GetPhaseProfileCounters().computeSubUavReadbackTicks);
        if (smallSlotMemoryWriteVa != 0ull) {
            smallReadbackIndex = BeginSmallSlotMemoryReadback(self, smallSlotMemoryWriteVa);
        }
        if (access.mayWriteBufferUav && !uavBarrierResources.empty()) {
            PrepareSelectiveComputeUavReadbacks(self, uavBarrierResources);
        }
    }
    ScopedPhaseTimer subNativeRec(GetPhaseProfileCounters().computeSubNativeRecTicks);
    ID3D12RootSignature* const targetRoot = activePso->translatedRoot.Get();
    ID3D12PipelineState* const targetPso = activePso->pipeline.Get();
    ApplyOptComputePipelineBindings(
        desktop, state, fallbackSamplerHeap, targetRoot, targetPso,
        plan.cs.desktopUserDataParamIndex, udCount, udDwords.data());
    self->desktopGfxCache.InvalidatePso();
    if (fallbackSamplerHeap != nullptr) {
        self->desktopGfxCache.InvalidateHeapsAndRoot();
    }
    auto bindRootVaIfChanged = [&](UINT paramIdx, D3D12_ROOT_PARAMETER_TYPE ptype,
                                   D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept {
        BindOptComputeRootVa(desktop, state, paramIdx, ptype, gpuVa);
    };
    if (plan.strides.slotStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.strides.slotTableStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotTableStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.strides.slotViewAddressesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotViewAddressesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, viewAddressVa);
    }
    if (plan.memory.Required()) {
        if (plan.memory.slotMemoryParamIndex != UINT_MAX) {
            bindRootVaIfChanged(plan.memory.slotMemoryParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV,
                                memBinding.pageDirectoryVa);
        }
        if (plan.memory.slotFaultsParamIndex != UINT_MAX) {
            bindRootVaIfChanged(plan.memory.slotFaultsParamIndex, D3D12_ROOT_PARAMETER_TYPE_UAV,
                                memBinding.faultBufferVa);
        }
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.boundedTable) {
            desktop->SetComputeRootDescriptorTable(rd.desktopParamIndex, boundedTables[i]);
        } else {
            bindRootVaIfChanged(rd.desktopParamIndex, rd.paramType, resolvedVas[i].gpuVirtualAddress);
        }
    }
    pc_compat::gpu_pass_profiler::NoteScope(
        self->gpuPassProfileLease.Get(), desktop,
        pc_compat::gpu_pass_profiler::PassKind::ComputeSha,
        pc_compat::gpu_pass_profiler::ShaPrefix64(plan.sourceSha256.data()));
    if (execIn.isIndirect) {
        desktop->ExecuteIndirect(
            execIn.cmdSig, execIn.maxCount,
            execIn.argBuffer, execIn.argOffset,
            execIn.countBuffer, execIn.countOffset);
        if (execIn.mutatesRootConstants) {
            // Indirect CONSTANT arguments mutate desktop root constants on the GPU;
            // drop the CPU shadow so later dispatches re-upload staged constants.
            state.lastUdParam = UINT_MAX;
            state.lastUdCount = 0u;
        }
    } else {
        desktop->Dispatch(groupsX, groupsY, groupsZ);
    }

    subNativeRec.Stop();
    const bool hasUnknownTextureWrites = access.HasUnknownTextureWrites(
        anyUnscannedViewTable, hasUnresolvedTableUav);
    const bool hasUnknownBufferWrites = access.HasUnknownBufferWrites(
        anyUnscannedViewTable, hasUnresolvedTableUav);
    const bool needsGlobalUavBarrier = access.NeedsGlobalBarrier(
        execIn.isIndirect, anyUnscannedViewTable, hasUnresolvedTableUav);
    auto enqueueBvhCompletion = [&](IUnknown* ticket, UINT64 address) noexcept {
        if (ticket && address != 0ull && self->computeRecording.RetainExternalObject(ticket)) {
            const auto marker = std::pair<UINT64, UINT64>{address, 1ull};
            if (std::find(self->deferredCompletionWrites.begin(), self->deferredCompletionWrites.end(), marker) ==
                self->deferredCompletionWrites.end()) {
                try {
                    self->deferredCompletionWrites.push_back(marker);
                } catch (...) {
                    // The next build for this output may retry attaching the marker.
                }
            }
        }
    };
    if (slotMemoryBvhCompletion.keepAlive) {
        enqueueBvhCompletion(slotMemoryBvhCompletion.keepAlive.Get(), slotMemoryBvhCompletion.address);
    } else if (tracksBvhBuild && !plan.memory.Required()) {
        const auto output = self->computeRecording.GetStagedRootDescriptor(0u);
        if (output.bound && output.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            for (size_t i = 0; i < plan.rootDescriptors.size(); ++i) {
                const auto& rd = plan.rootDescriptors[i];
                if (rd.titleSlot == 0u && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                    !resolvedVas[i].isUmaPoolBacked) {
                    uint64_t completionAddr = 0ull;
                    const auto completion = self->translatedPageDirectory->PrepareBvhBuildCompletion(
                        resolvedVas[i].resource.Get(), output.titleVa, completionAddr);
                    static std::atomic<uint64_t> bvhBuildSamples{0ull};
                    const auto sample = bvhBuildSamples.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                    if ((sample <= 8ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                        pc_compat::Trace(
                            "[pc_compat][translated-compute] bvh-build sample=%llu titleVa=0x%llX "
                            "completionTicket=%u alreadyCompleted=%u",
                            static_cast<unsigned long long>(sample),
                            static_cast<unsigned long long>(output.titleVa), completion ? 1u : 0u,
                            self->translatedPageDirectory->HasCompletedBvhBuild() ? 1u : 0u);
                    }
                    enqueueBvhCompletion(completion.Get(), completionAddr);
                    break;
                }
            }
        }
    }
    const bool deferPostDispatchUav = !self->textureStates.HasTrackedResources() &&
        syncedUavEntries.empty() && smallReadbackIndex == SIZE_MAX && umaRestoreCount == 0u;
    if (!deferPostDispatchUav) {
        self->EnqueuePostDispatchUavBarriers(uavBarrierResources, needsGlobalUavBarrier, /*defer=*/false);
    }
    if (access.mayWriteTextureUav) {
        for (const auto& texture : textureViews) {
            if (texture.write) pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(texture.resource.Get());
        }
    }
    if (access.mayWriteBufferUav) {
        auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
        for (ID3D12Resource* const bufUav : uavBarrierResources) {
            if (bufUav) {
                gpuTracker.AdvanceWriteEpoch(bufUav);
            }
        }
        if (!uavBarrierResources.empty()) {
            translated_gfx_detail::NoteListDirectBindlessKnownBufWrites(
                self, self->recordingGeneration, uavBarrierResources.data(), uavBarrierResources.size());
        }
        if (hasUnknownBufferWrites) {
            translated_gfx_detail::NoteListDirectBindlessBufUavWrite(self, self->recordingGeneration);
        }
        // Do not call InvalidateUnknownWrites() for direct-bindless buffer UAVs:
        // unknownWriteEpoch_ invalidates unrelated read-only shadow copies in
        // CollectAndSyncOptUavShadows (cleanRo) and texture alias twins, causing
        // redundant GPU CopyBufferRegion traffic on every indirect compute batch.
    }
    self->RestoreTextureStates();
    if (deferPostDispatchUav) {
        self->EnqueuePostDispatchUavBarriers(uavBarrierResources, needsGlobalUavBarrier);
    }
    bool copiedBackToLiveInput = false;
    if (!syncedUavEntries.empty() && descriptors) {
        bool anyDepthBlitClobbered = false;
        for (const auto& entry : syncedUavEntries) {
            if (entry.readOnly) {
                continue;
            }
            if (entry.isDepthStencil && !isComputeQueueList) {
                self->RestoreTextureStates();
            }
            auto* const source = entry.sourceNativeResource.Get();
            if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                    *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(source),
                    false, self->transferResources, &anyDepthBlitClobbered)) {
                if (outMayMutateLiveBatchInputs && self->indirectClampScratch) {
                    copiedBackToLiveInput |= self->indirectClampScratch->LiveBatchTracksResource(source);
                } else if (!outMayMutateLiveBatchInputs) {
                    self->NotifyIndirectClampBarrierOrWrite(source);
                }
                // Shadow copy-back is a real write regardless of the shader's UAV ops.
                if (!hasUnknownTextureWrites &&
                    (!access.mayWriteTextureUav ||
                     std::find(uavBarrierResources.begin(), uavBarrierResources.end(), source) ==
                        uavBarrierResources.end())) {
                    aliasReg.MarkSourceWritten(source);
                }
                TraceIndirectProducer(*self, plan.sourceSha256.data(), nullptr, 0u, &source, 1u,
                    false, execIn.isIndirect);
            } else if (entry.isDepthStencil) {
                self->RecordFailure("ComputeDepthShadowCopyBack", 0u, nullptr, DXGI_ERROR_UNSUPPORTED);
            }
        }
        if (anyDepthBlitClobbered) {
            self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            self->desktopGfxCache.InvalidateAll();
            state.InvalidateBindFilter();
        }
    }
    if (smallReadbackIndex != SIZE_MAX || (access.mayWriteBufferUav && !uavBarrierResources.empty())) {
        ScopedPhaseTimer subUavRbPost(GetPhaseProfileCounters().computeSubUavReadbackTicks);
        if (smallReadbackIndex != SIZE_MAX) {
            FinishSmallSlotMemoryReadback(self, smallReadbackIndex);
        }
        if (access.mayWriteBufferUav && !uavBarrierResources.empty()) {
            PropagateSelectiveComputeUavCrossAliases(self, uavBarrierResources);
        }
    }
    TraceIndirectProducer(*self, plan.sourceSha256.data(), uavBarrierResources.data(),
        access.mayWriteBufferUav ? uavBarrierResCount : 0u, nullptr, 0u,
        hasUnknownBufferWrites, execIn.isIndirect);
    if (access.mayWriteTextureUav) {
        MarkCrossFormatAliasSourcesAfterCompute(uavBarrierResources, hasUnknownTextureWrites);
    }
    if (outMayMutateLiveBatchInputs) {
        const auto* scratch = self->indirectClampScratch.get();
        // Root UAVs are already in the writer set. The UMA restore list also
        // contains read-only SRVs and CBVs, whose transitions follow the clamp.
        *outMayMutateLiveBatchInputs = scratch &&
            scratch->HasOpenLiveBatch() &&
            !scratch->IsLiveBatchGpuImmutableInputsOnly() &&
            (scratch->LiveBatchInputsMayBeWritten(
                 access.mayWriteBufferUav ? std::span<ID3D12Resource* const>{uavBarrierResources} :
                     std::span<ID3D12Resource* const>{},
                 hasUnknownBufferWrites) ||
             copiedBackToLiveInput);
    }
    if (umaRestoreCount > 0u) {
        self->computeRecording.RestoreTranslatedUmaPoolBarriers(
            desktop, umaRestoreResources, umaRestoreCount);
    }
    if (gbuffer_pipeline_diag::IsEnabled()) [[unlikely]] {
        RecordCsUavDiagIfTargetFrame(
            self, desktop, plan, access, execIn, groupsX, groupsY, groupsZ,
            indexesGlobalHeap, hasUnknownBufferWrites,
            isComputeQueueList, uavBarrierResources, textureViews,
            std::span<const pc_compat::scarlett_compute::ResolvedRootGpuVa>(
                resolvedVas.data(), plan.rootDescriptors.size()),
            std::span<const OptResolvedTableInfo>(
                dispatchTables.data(), dispatchTableCount));
    }

    state.bindFilterEpoch = nativeBindEpoch;
    if (self->computeRecording.DesktopStateEpoch() != nativeBindEpoch) {
        state.InvalidateBindFilter();
    }

    self->computeRecording.NotifyFastTranslatedDesktopBind();
    counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    const char* const okReason = execIn.isIndirect
        ? "translated-indirect-dispatch"
        : (plan.strides.Required() ? "zero-stride-fallback" : "translated-cache-dispatch");
    traceEvent(true, okReason);
    outReport = Rec::DispatchReport{
        Outcome::RecordedNative, S_OK, okReason,
        UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
        groupsX, groupsY, groupsZ, convertedThreadDims};
    return true;
}

// Keep address resolution and UMA refresh state identical for direct and indirect work.
struct ComputeDispatchContext {
    ComputeRootVaResolveContext resolve{};
    UmaBufferRefreshContext refresh{};

    explicit ComputeDispatchContext(ScarlettCommandList& list) noexcept
    {
        resolve.registry = list.resourceRegistry.get();
        resolve.desktopDevice = list.cachedDesktopDevice.Get();
        resolve.desktopList = list.desktop.Get();
        resolve.umaPool = list.computeRegistry ? &list.computeRegistry->UmaRootBuffers() : nullptr;
        resolve.ownerToken = list.computeRegistry;
        resolve.registryEpoch = resolve.registry ? resolve.registry->MutationEpoch() : 0ull;

        refresh = MakeBindingUmaRefreshContext(list, resolve.desktopDevice);
    }
};

pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport RecordComputeWorkload(
    ScarlettCommandList* self,
    std::span<ID3D12DescriptorHeap* const> activeHeaps,
    const OptTranslatedComputeExec& exec,
    ComputeDispatchContext& context,
    bool* outMayMutateLiveBatchInputs = nullptr) noexcept
{
    using Rec = pc_compat::scarlett_compute::ComputeCommandRecording;
    auto& resolveCtx = context.resolve;
    auto& tableRefreshCtx = context.refresh;
    const auto& activePso = self->computeRecording.ActivePso();
    if (activePso && (activePso->translatedPlan || activePso->translatedRoot)) {
        Rec::DispatchReport report{};
        if (TryRecordTranslatedComputeOptimized(
                self, activeHeaps, exec, resolveCtx, tableRefreshCtx,
                report, outMayMutateLiveBatchInputs)) {
            return report;
        }
        return {Rec::DispatchOutcome::StrictRejected, E_FAIL, "translated-recording-unavailable"};
    }
    if (exec.isIndirect) {
        return {Rec::DispatchOutcome::StrictRejected, E_NOTIMPL, "native-indirect-compute-unsupported"};
    }

    if (outMayMutateLiveBatchInputs) {
        *outMayMutateLiveBatchInputs = true;
    }
    // Native DXIL does not use the PCSH binding ABI.
    const auto activeRoot = self->computeRecording.ActiveRoot();
    ScopedPhaseTimer subFallback(GetPhaseProfileCounters().computeSubFallbackTicks);
    ScopedFallbackComputeUavShadowSync fallbackShadowSync(
        self, self->descriptors.get());
    std::vector<ID3D12Resource*> nativeWriters;
    if (pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().HasActiveTwins() && activeRoot) {
        try {
            std::vector<ID3D12Resource*> boundTwins;
            for (UINT slot = 0u; slot < activeRoot->params.size(); ++slot) {
                const auto staged = self->computeRecording.GetStagedTable(slot);
                const auto& param = activeRoot->params[slot];
                if (!staged.bound || param.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
                    (!param.ranges.empty() && param.ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) {
                    continue;
                }
                const UINT count = activeRoot->EstimateTableDescriptorCount(slot, 512u, 8192u);
                const auto access = ScanTableAliasAccess(self->descriptors.get(), staged.titleHandle, count);
                for (auto* twin : access.boundTwins) {
                    AppendUniqueResource(boundTwins, twin);
                }
                for (auto* writer : access.writers) {
                    AppendUniqueResource(nativeWriters, writer);
                }
            }
            SyncCrossFormatAliasTwinsBeforeCompute(
                self, self->desktop.Get(), boundTwins.data(), static_cast<UINT>(boundTwins.size()),
                nativeWriters.data(), static_cast<UINT>(nativeWriters.size()));
        } catch (...) {
            return {Rec::DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "native-alias-tracking-oom"};
        }
    }
    const auto resolve = (resolveCtx.registry || resolveCtx.umaPool) ? &ResolveComputeRootGpuVa : nullptr;
    const auto refresh = (tableRefreshCtx.resourceRegistry || self->descriptors)
        ? &RefreshComputeTableUmaBuffersTrampoline : nullptr;
    self->PrepareDynamicTableLeases();
    const auto report = self->computeRecording.TryRecordNativeDispatch(
        self->dynamicTableLeases, self->desktop.Get(), self->descriptors.get(), activeHeaps,
        exec.groupsX, exec.groupsY, exec.groupsZ,
        resolve, &resolveCtx, resolveCtx.umaPool, refresh, &tableRefreshCtx,
        exec.dispatchFlags);
    const bool recorded = report.outcome == Rec::DispatchOutcome::RecordedNative;
    fallbackShadowSync.Finish(recorded);
    if (recorded) {
        TraceIndirectProducer(*self, activePso ? activePso->shaderHash.data() : nullptr,
            nativeWriters.data(), static_cast<UINT>(nativeWriters.size()), nullptr, 0u, true, false);
        MarkCrossFormatAliasSourcesAfterCompute(nativeWriters, true);
    }
    return report;
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsPipelineX(ScarlettCommandList* self, const void* titlePipeline)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(titlePipeline));
        return;
    }
    // Hot fast-path: re-binding the already-active compute PSO skips both pipelineRegistry
    // and computeRegistry mutex lookups.
    if (titlePipeline != nullptr &&
        self->lastPipelineWasCompute &&
        self->computeRecording.ActiveTitlePso() == titlePipeline &&
        self->computeRecording.ActivePso() != nullptr &&
        !self->computeRecording.ActivePso()->pendingTranslation &&
        !pc_compat::TraceEnabled()) {
        const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        if (FAILED(streamHr)) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), streamHr,
                                TraceArgValue(titlePipeline));
            return;
        }
        return;
    }
    HRESULT hr = E_NOINTERFACE;
    const bool isComputeQueue =
        (self->desktop != nullptr && self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
    if (self->pipelineRegistry && !isComputeQueue) {
        hr = self->graphicsRecording.RecordPipeline(self->desktop.Get(), self->stream, *self->pipelineRegistry,
                                                  titlePipeline);
        if (SUCCEEDED(hr)) {
            const void* const prevTitlePso = self->graphicsPipelineIdentity;
            self->graphicsPipelineIdentity = titlePipeline;
            self->lastPipelineWasCompute = false;
            self->computeRecording.OnGraphicsPipelineBound();
            const auto& binding = self->graphicsRecording.Active();
            if (prevTitlePso != titlePipeline || (binding && binding->pipeline != nullptr)) {
                self->desktopGfxCache.InvalidatePso();
            }
            if (binding && !binding->pipeline) {
                binding->translatedOverlay.RequestDemandPrewarm();
            }
            if (pc_compat::TraceEnabled()) {
                static std::atomic<uint64_t> s_bindC8Trace{0};
                if (pc_compat::ShouldSampleHotTrace(s_bindC8Trace, false)) {
                    pc_compat::Trace("[pc_compat] Scarlett graphics bind 0xC8 list=%p pso=%p -> 0x00000000",
                                     self, titlePipeline);
                }
            }
            return;
        }
        if (hr != E_NOINTERFACE) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), hr, TraceArgValue(titlePipeline));
            return;
        }
    } else {
        const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        if (FAILED(streamHr)) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), streamHr,
                                TraceArgValue(titlePipeline));
            return;
        }
    }
    if (auto computeEntry = LookupCachedComputePipeline(self->computeRegistry.get(), titlePipeline)) {
        // Begin foreground-priority prewarm at bind, but leave blocking
        // resolution to dispatch. Staging a PSO must not consume its wait.
        if (computeEntry->pendingTranslation && !computeEntry->unavailableTranslation) {
            pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global()
                .PromotePrewarmOnBind(titlePipeline);
        }
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = true;
        self->desktopGfxCache.InvalidatePso();
        self->computeRecording.BindComputePipeline(computeEntry, titlePipeline);
        if (pc_compat::TraceEnabled()) {
            AcquireComputeProbeSlot(self).lastUnregisteredPso = nullptr;
            static std::atomic<UINT64> computeBindCount{0};
            static std::mutex computeDistinctMutex;
            static std::array<const void*, 32> distinctComputePsos{};
            static size_t distinctComputeCount = 0;
            static std::atomic<size_t> distinctComputeCountAtomic{0};
            bool isNewDistinct = false;
            if (distinctComputeCountAtomic.load(std::memory_order_relaxed) < distinctComputePsos.size()) {
                std::lock_guard lock(computeDistinctMutex);
                const auto end = distinctComputePsos.begin() + static_cast<std::ptrdiff_t>(distinctComputeCount);
                if (std::find(distinctComputePsos.begin(), end, titlePipeline) == end &&
                    distinctComputeCount < distinctComputePsos.size()) {
                    distinctComputePsos[distinctComputeCount++] = titlePipeline;
                    distinctComputeCountAtomic.store(distinctComputeCount, std::memory_order_relaxed);
                    isNewDistinct = true;
                }
            }
            UINT64 sample = 0;
            if (ShouldSampleTrace(computeBindCount, sample) || isNewDistinct) {
                pc_compat::Trace("[pc_compat] Scarlett compute bind 0xC8 list=%p pso=%p pending=%u slot=0x%X "
                                 "distinct=%u -> 0x00000000 (sample=%llu)",
                                 self, titlePipeline, computeEntry->pendingTranslation ? 1u : 0u,
                                 computeEntry->creationSlot,
                                 isNewDistinct ? 1u : 0u, static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    self->computeRecording.ClearActivePipeline();
    if (hr == E_NOINTERFACE) {
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = false;
        if (pc_compat::TraceEnabled()) {
            AcquireComputeProbeSlot(self).lastUnregisteredPso = titlePipeline;
            static std::atomic<UINT64> unregBindCount{0};
            static std::mutex distinctMutex;
            static std::array<const void*, 16> distinctPsos{};
            static size_t distinctCount = 0;
            static std::atomic<size_t> distinctCountAtomic{0};
            bool isNewDistinct = false;
            if (distinctCountAtomic.load(std::memory_order_relaxed) < distinctPsos.size()) {
                std::lock_guard lock(distinctMutex);
                const auto end = distinctPsos.begin() + static_cast<std::ptrdiff_t>(distinctCount);
                if (std::find(distinctPsos.begin(), end, titlePipeline) == end &&
                    distinctCount < distinctPsos.size()) {
                    distinctPsos[distinctCount++] = titlePipeline;
                    distinctCountAtomic.store(distinctCount, std::memory_order_relaxed);
                    isNewDistinct = true;
                }
            }
            UINT64 sample = 0;
            if (ShouldSampleTrace(unregBindCount, sample) || isNewDistinct) {
                pc_compat::Trace("[pc_compat] Scarlett pipeline bind 0xC8 unregistered list=%p pso=%p distinct=%u -> 0x00000000 (sample=%llu)",
                                 self, titlePipeline, isNewDistinct ? 1u : 0u,
                                 static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), hr, TraceArgValue(titlePipeline));
    static std::atomic<uint64_t> s_bindC8Trace{0};
    if (pc_compat::ShouldSampleHotTrace(s_bindC8Trace, true)) {
        pc_compat::Trace("[pc_compat] Scarlett graphics bind 0xC8 list=%p pso=%p -> 0x%08lX",
                         self, titlePipeline, static_cast<DWORD>(hr));
    }
}


void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRootSignatureX", 0x108, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, TraceArgValue(titleRoot));
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRootSignatureX", 0x108, _ReturnAddress(),
                            streamHr, TraceArgValue(titleRoot));
        return;
    }
    // Per D3D12 spec, re-binding the identical registered compute root signature is a no-op
    // that preserves staged root arguments and avoids cache/probe churn.
    if (titleRoot != nullptr &&
        titleRoot == self->computeRecording.ActiveTitleRoot() &&
        self->computeRecording.ActiveRoot() != nullptr) {
        if (self->computeRecording.ActiveTitlePso() != nullptr || self->graphicsPipelineIdentity == nullptr) {
            self->lastPipelineWasCompute = true;
        }
        return;
    }
    auto rsEntry = LookupCachedRootSignature(self->rootSignatureCatalog.get(), titleRoot);
    if (self->computeRecording.ActiveTitlePso() != nullptr || self->graphicsPipelineIdentity == nullptr) {
        self->lastPipelineWasCompute = true;
    }
    self->computeRecording.BindComputeRootSignature(titleRoot, rsEntry);
    if (pc_compat::TraceEnabled()) {
        auto& probe = AcquireComputeProbeSlot(self);
        if (probe.root != titleRoot) {
            probe.root = titleRoot;
            probe.params = {};
        }
    }
    if (!rsEntry) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> unreg108Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(unreg108Count, sample)) {
                const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x108 list=%p pso=%p rva=0x%llX "
                                 "root=%p -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), titleRoot,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootDescriptorTableX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, baseDescriptor);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            streamHr, rootParameterIndex, baseDescriptor);
        return;
    }
    if (rootParameterIndex >= pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            E_INVALIDARG, rootParameterIndex, baseDescriptor);
        return;
    }
    self->computeRecording.StageDescriptorTable(rootParameterIndex, baseDescriptor);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        auto& probe = AcquireComputeProbeSlot(self);
        if (rootParameterIndex < probe.params.size()) {
            auto& slotParam = probe.params[rootParameterIndex];
            if (slotParam.kind != ComputeRootProbeSlot::Kind::Table || slotParam.value != baseDescriptor) {
                slotParam = {ComputeRootProbeSlot::Kind::Table, baseDescriptor, 0u};
            }
        }
    }
    if (!traceEnabled) {
        return;
    }
    const auto& activeRoot = self->computeRecording.ActiveRoot();
    D3D12_GPU_DESCRIPTOR_HANDLE nativeGpu{};
    ID3D12DescriptorHeap* visibleHeap = nullptr;
    const bool resolved = self->descriptors &&
        SUCCEEDED(self->descriptors->ResolveGpu(baseDescriptor, 1u, nativeGpu, &visibleHeap)) &&
        visibleHeap != nullptr;
    if (!activeRoot || !resolved) {
        static std::atomic<UINT64> staged118Count{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(staged118Count, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x118 list=%p pso=%p rva=0x%llX "
                             "p=%u desc=0x%llX resolved=%u -> 0x00000000 (sample=%llu)",
                             self, self->computeRecording.ActiveTitlePso(),
                             static_cast<unsigned long long>(rva), rootParameterIndex,
                             static_cast<unsigned long long>(baseDescriptor), resolved ? 1u : 0u,
                             static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRoot32BitConstantX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            streamHr, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    const HRESULT stageHr = self->computeRecording.StageRoot32BitConstant(
        rootParameterIndex, srcData, destOffsetIn32BitValues);
    if (FAILED(stageHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            stageHr, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        const UINT32 val = srcData;
        StageComputeProbeC32(self, rootParameterIndex, &val, 1u, destOffsetIn32BitValues);
    }
    if (traceEnabled) {
        const auto& activeRoot = self->computeRecording.ActiveRoot();
        const bool accepted =
            activeRoot && activeRoot->Accepts32BitConstants(rootParameterIndex, 1u, destOffsetIn32BitValues);
        if (!accepted) {
            static std::atomic<UINT64> staged128Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(staged128Count, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x128 list=%p pso=%p rva=0x%llX "
                                 "p=%u val=0x%08X off=%u -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), rootParameterIndex,
                                 srcData, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            streamHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    constexpr UINT kMaxDwords = pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam;
    if (num32BitValues > kMaxDwords) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    UINT32 values[kMaxDwords];
    if (num32BitValues > 0u) {
        const SIZE_T wantBytes = static_cast<SIZE_T>(num32BitValues) * sizeof(UINT32);
        if (!pSrcData || !pc_compat::detail::SehCopyCurrentProcessMemory(values, pSrcData, wantBytes)) {
            self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                                E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
            return;
        }
    }
    const HRESULT stageHr = self->computeRecording.StageRoot32BitConstants(
        rootParameterIndex,
        std::span<const UINT32>(values, num32BitValues),
        destOffsetIn32BitValues);
    if (FAILED(stageHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            stageHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        StageComputeProbeC32(self, rootParameterIndex, values, num32BitValues, destOffsetIn32BitValues);
    }
    if (traceEnabled) {
        const auto& activeRoot = self->computeRecording.ActiveRoot();
        const bool accepted =
            activeRoot && activeRoot->Accepts32BitConstants(rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        if (!accepted) {
            static std::atomic<UINT64> staged138Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(staged138Count, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x138 list=%p pso=%p rva=0x%llX "
                                 "p=%u n=%u off=%u -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), rootParameterIndex,
                                 num32BitValues, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

namespace {

template<UINT Slot, ComputeRootProbeSlot::Kind Kind, auto Stage, auto Accepts>
void SetComputeRootView(
    ScarlettCommandList* list, UINT rootParameterIndex, UINT64 bufferLocation,
    const char* operation, void* caller)
{
    if (FAILED(list->recordingStatus)) {
        return;
    }
    if (list->closed) {
        list->RecordFailure(operation, Slot, caller, DXGI_ERROR_INVALID_CALL,
                            rootParameterIndex, bufferLocation);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(list->stream);
    if (FAILED(streamHr)) {
        list->RecordFailure(operation, Slot, caller, streamHr, rootParameterIndex, bufferLocation);
        return;
    }
    if (rootParameterIndex >= pc_compat::scarlett_compute::ComputeCommandRecording::kMaxTitleRootParams) {
        list->RecordFailure(operation, Slot, caller, E_INVALIDARG, rootParameterIndex, bufferLocation);
        return;
    }
    (list->computeRecording.*Stage)(rootParameterIndex, bufferLocation);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        auto& probe = AcquireComputeProbeSlot(list);
        if (rootParameterIndex < probe.params.size()) {
            auto& slotParam = probe.params[rootParameterIndex];
            if (slotParam.kind != Kind || slotParam.value != bufferLocation) {
                slotParam = {Kind, bufferLocation, 0u};
            }
        }
    }
    if (!traceEnabled) {
        return;
    }
    const auto& activeRoot = list->computeRecording.ActiveRoot();
    if (activeRoot && (activeRoot.get()->*Accepts)(rootParameterIndex)) {
        return;
    }
    static std::atomic<UINT64> stagedCount{0};
    UINT64 sample = 0;
    if (ShouldSampleTrace(stagedCount, sample)) {
        const UINT_PTR rva = ResolveCallerRvaCached(caller);
        pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x%X list=%p pso=%p rva=0x%llX "
                         "p=%u va=0x%llX -> 0x00000000 (sample=%llu)",
                         Slot, list, list->computeRecording.ActiveTitlePso(),
                         static_cast<unsigned long long>(rva), rootParameterIndex,
                         static_cast<unsigned long long>(bufferLocation),
                         static_cast<unsigned long long>(sample));
    }
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootCbvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x148, ComputeRootProbeSlot::Kind::Cbv,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootCbv,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootCbv>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootCbvX", _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootSrvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x158, ComputeRootProbeSlot::Kind::Srv,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootSrv,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootSrv>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootSrvX", _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootUavX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x168, ComputeRootProbeSlot::Kind::Uav,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootUav,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootUav>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootUavX", _ReturnAddress());
}

template<UINT Slot>
void ScarlettCommandList::DispatchCommon(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure(opName, Slot, caller,
                            DXGI_ERROR_INVALID_CALL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure(opName, Slot, caller,
                            streamHr, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    GetPhaseProfileCounters().computeRecordingAttempts.fetch_add(1ull);
    // A zero group count is a legal no-op, not a missing producer.
    if (threadGroupCountX == 0u || threadGroupCountY == 0u || threadGroupCountZ == 0u) {
        return;
    }
    const void* const curTitlePso = self->computeRecording.ActiveTitlePso();

    HRESULT demandPsoHr = S_FALSE;
    auto activeComputePso = self->computeRecording.ActivePso();
    if (activeComputePso && (activeComputePso->dropOnly || activeComputePso->unavailableTranslation)) {
        pc_compat::d3d12_internal::AccumulateTranslatedComputePsoDropSample(
            activeComputePso.get(), curTitlePso, /*indirect=*/false);
        self->RecordFailure("DispatchX: missing compute translation", Slot, caller,
                            E_NOTIMPL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    demandPsoHr = ResolveDemandedComputePipeline(*self);
    activeComputePso = self->computeRecording.ActivePso();
    if (activeComputePso && activeComputePso->translatedPlan &&
        activeComputePso->translatedPlan->memory.Required() &&
        !self->translatedPageDirectory) {
        auto& counters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
        counters.skipped.fetch_add(1ull, std::memory_order_relaxed);
        counters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
        self->RecordFailure("DispatchX: slot-memory backing unavailable", Slot, caller,
                            E_NOTIMPL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    const bool computePipelineUnavailable =
        (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline);
    const auto activeHeaps = std::span<ID3D12DescriptorHeap* const>(
        self->activeDesktopDescriptorHeaps.data(), self->activeDesktopDescriptorHeapCount);

    if (computePipelineUnavailable) {
        const bool pendingOrTimedOut =
            (demandPsoHr == E_PENDING || demandPsoHr == HRESULT_FROM_WIN32(ERROR_TIMEOUT)) &&
            activeComputePso && activeComputePso->pendingTranslation;
        if (pendingOrTimedOut) {
            auto& counters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
            counters.skipped.fetch_add(1ull, std::memory_order_relaxed);
            static std::atomic<uint64_t> pendingSkips{0ull};
            if (pc_compat::ShouldSampleHotTrace(pendingSkips)) {
                pc_compat::Trace(
                    "[pc_compat][compute-pending] demanded PSO timed out; failing closed; list=%p pso=%p hr=0x%08X",
                    self, curTitlePso, static_cast<unsigned>(demandPsoHr));
            }
            UINT64 sha = 0;
            std::memcpy(&sha, activeComputePso->shaderHash.data(), sizeof(sha));
            sync_diag::Note(sync_diag::PendingComputeWork, sync_diag::Ptr(self->desktop.Get()),
                self->recordingGeneration, sync_diag::Ptr(curTitlePso), sha,
                threadGroupCountX, threadGroupCountY, threadGroupCountZ);
            self->RecordFailure("DispatchX: demanded compute PSO timed out", Slot, caller,
                                (demandPsoHr == E_PENDING) ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : demandPsoHr,
                                threadGroupCountX, threadGroupCountY, threadGroupCountZ);
            return;
        }
        self->RecordFailure("DispatchX: demanded compute PSO unavailable", Slot, caller,
                            FAILED(demandPsoHr) ? demandPsoHr : E_FAIL,
                            threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }

    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport report{};
    bool mayMutateLiveBatchInputs = true;
    {
        auto& phase = GetPhaseProfileCounters();
        ScopedPhaseTimer timer(phase.computeDispatchTicks, &phase.computeDispatchCount);
        ComputeDispatchContext context(*self);
        ScopedActiveComputeRefreshList activeRefreshGuard(self, context.refresh.listGeneration);
        OptTranslatedComputeExec exec{};
        exec.groupsX = threadGroupCountX;
        exec.groupsY = threadGroupCountY;
        exec.groupsZ = threadGroupCountZ;
        exec.dispatchFlags = flags;
        report = RecordComputeWorkload(self, activeHeaps, exec, context, &mayMutateLiveBatchInputs);
    }
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        self->desktopGraphicsRootClobbered = true;
        self->activeDesktopGraphicsRoot = nullptr;
        if (mayMutateLiveBatchInputs) {
            const auto& activePsoCheck = self->computeRecording.ActivePso();
            if (activePsoCheck && activePsoCheck->translatedPlan && self->indirectClampScratch) {
                // TryRecordTranslatedComputeOptimized already enqueued/emitted post-dispatch UAV
                // barriers covering its writes (flushed before the next clamp).
                self->hasUnrestoredDefaultWrite = true;
                self->indirectClampScratch->CloseLiveBatch();
            } else {
                self->NotifyIndirectClampBarrierOrWrite(nullptr);
            }
        }
        const UINT effectiveX = report.convertedThreadDimensions ? report.effectiveGroupsX : threadGroupCountX;
        const UINT effectiveY = report.convertedThreadDimensions ? report.effectiveGroupsY : threadGroupCountY;
        const UINT effectiveZ = report.convertedThreadDimensions ? report.effectiveGroupsZ : threadGroupCountZ;
        {
            const auto& activePso = self->computeRecording.ActivePso();
            const uint8_t* shaPtr = (activePso && activePso->translatedPlan)
                ? activePso->translatedPlan->sourceSha256.data()
                : nullptr;
            self->PushRecentOpTrace(1u, shaPtr, effectiveX, effectiveY, effectiveZ,
                                    static_cast<UINT64>(flags));
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> nativeCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(nativeCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett compute native dispatch 0x%X list=%p pso=%p root=%p "
                                 "groups=(%u,%u,%u) threads=(%u,%u,%u) threadDims=%u flags=0x%X (sample=%llu)",
                                 Slot, self, self->computeRecording.ActiveTitlePso(),
                                 self->computeRecording.ActiveTitleRoot(),
                                 effectiveX, effectiveY, effectiveZ,
                                 threadGroupCountX, threadGroupCountY, threadGroupCountZ,
                                 report.convertedThreadDimensions ? 1u : 0u,
                                 flags, static_cast<unsigned long long>(sample));
                TraceComputeDispatchCountersSummary("native", sample);
            }
        }
        return;
    }
    if (pc_compat::TraceEnabled()) {
        TraceSampledComputeSkipDiagnostic(Slot, self, report, caller);
    }
    // A valid compute PSO is bound; drop only this individual dispatch on transient
    // resource/descriptor rejection rather than poisoning the entire command list.
}

template void ScarlettCommandList::DispatchCommon<0x70>(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller);
template void ScarlettCommandList::DispatchCommon<0x280>(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller);

HRESULT ResolveDemandedComputePipeline(ScarlettCommandList& list, bool* attemptedLazyResolve) noexcept
{
    namespace cache = pc_compat::translated_shader_cache;
    auto& recording = list.computeRecording;
    const auto& registry = list.computeRegistry;
    if (attemptedLazyResolve) {
        *attemptedLazyResolve = false;
    }
    const auto& active = recording.ActivePso();
    if (active && (active->dropOnly || active->unavailableTranslation)) {
        return E_NOTIMPL;
    }
    if (active && !active->pendingTranslation && active->pipeline) {
        return S_OK;
    }
    const void* const titlePso = recording.ActiveTitlePso();
    if (!titlePso || !registry) {
        return S_FALSE;
    }

    // Another recording thread may have published the PSO while this list was bound.
    const auto bindReady = [&]() noexcept {
        auto latest = registry->Find(titlePso);
        if (!latest || latest->pendingTranslation || !latest->pipeline ||
            latest->dropOnly || latest->unavailableTranslation) {
            return false;
        }
        recording.BindComputePipeline(latest, titlePso);
        return true;
    };
    if (bindReady()) {
        return S_OK;
    }
    if (attemptedLazyResolve) {
        *attemptedLazyResolve = true;
    }
    HRESULT hr = S_FALSE;
    auto& lazy = cache::LazyComputePsoRegistry::Global();
    if (auto mat = lazy.ResolveOnBind(titlePso, true,
                                      nullptr, &hr, /*unregisterOnResolve=*/false)) {
        hr = registry->AttachTranslatedOverlay(
            titlePso, mat->pipeline.Get(), mat->rootSignature.Get(), mat->plan);
        if (SUCCEEDED(hr)) {
            lazy.Unregister(titlePso);
        }
    }
    return bindReady() ? S_OK : (hr == S_OK ? E_FAIL : hr);
}

bool ScarlettCommandList::TryRecordTranslatedIndirectCompute(
    ID3D12CommandSignature* cmdSig, UINT maxCount, ID3D12Resource* clampedArgs,
    UINT64 clampedArgOffset, ID3D12Resource* countBuf, UINT64 countOffset,
    bool* outMayMutateLiveBatchInputs,
    bool mutatesRootConstants) noexcept
{
    if (outMayMutateLiveBatchInputs) {
        *outMayMutateLiveBatchInputs = true;
    }
    using namespace binding_detail;
    if (FAILED(recordingStatus) || closed || !desktop || !cmdSig || !clampedArgs || maxCount == 0u) {
        return false;
    }
    const D3D12_COMMAND_LIST_TYPE listType = desktop->GetType();
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return false;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        RestoreTextureStates();
    }
    // The outer recorder invalidates native state when a clamp really runs.
    // Appending to an existing batch emits no clamp, so its bindings may survive.
    // The outer indirect recorder resolves demand before recording any clamp
    // or chunk. Do not wait a second time after modifying the native list.
    const auto activeComputePso = computeRecording.ActivePso();
    if (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline ||
        !activeComputePso->translatedPlan || !activeComputePso->translatedRoot) {
        RecordFailure("ExecuteIndirectX: demanded compute PSO unavailable", 0x1E8,
                      _ReturnAddress(), E_FAIL, maxCount);
        return false;
    }
    const auto activeHeaps = std::span<ID3D12DescriptorHeap* const>(
        activeDesktopDescriptorHeaps.data(), activeDesktopDescriptorHeapCount);
    auto& phase = GetPhaseProfileCounters();
    ScopedPhaseTimer timer(phase.computeDispatchTicks, &phase.computeDispatchCount);
    ComputeDispatchContext context(*this);
    ScopedActiveComputeRefreshList activeRefreshGuard(this, context.refresh.listGeneration);
    OptTranslatedComputeExec exec{};
    exec.isIndirect = true;
    exec.mutatesRootConstants = mutatesRootConstants;
    exec.cmdSig = cmdSig;
    exec.maxCount = maxCount;
    exec.argBuffer = clampedArgs;
    exec.argOffset = clampedArgOffset;
    exec.countBuffer = countBuf;
    exec.countOffset = countOffset;
    const auto report = RecordComputeWorkload(
        this, activeHeaps, exec, context, outMayMutateLiveBatchInputs);
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        {
            const uint8_t* shaPtr = (activeComputePso && activeComputePso->translatedPlan)
                ? activeComputePso->translatedPlan->sourceSha256.data()
                : nullptr;
            PushRecentOpTrace(2u, shaPtr, maxCount, static_cast<UINT32>(clampedArgOffset),
                              static_cast<UINT32>(countOffset), countBuf ? 1ull : 0ull);
        }
        desktopGraphicsRootClobbered = true;
        activeDesktopGraphicsRoot = nullptr;
        return true;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> s_indirectSkipCount{0ull};
        UINT64 sample = 0ull;
        if (ShouldSampleTrace(s_indirectSkipCount, sample)) {
            pc_compat::Trace(
                "[pc_compat][translated-compute] indirect-skip reason=%s list=%p pso=%p maxCount=%u (sample=%llu)",
                report.reason ? report.reason : "unknown", this,
                computeRecording.ActiveTitlePso(), maxCount,
                static_cast<unsigned long long>(sample));
        }
    }
    // Drop only this indirect compute workload on transient resource/descriptor
    // rejection; TryRecordTranslatedExecuteIndirect records the skip without poisoning.
    return false;
}



} // namespace pc_compat::d3d12_internal
