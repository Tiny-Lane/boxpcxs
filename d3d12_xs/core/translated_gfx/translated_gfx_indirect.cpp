#include "translated_gfx_internal.h"
#include "../binding/compute_pso_demand.h"
#include "../binding/translated_ia.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../translated/graphics_resource_access.h"

namespace pc_compat::d3d12_internal {

using namespace translated_gfx_detail;
using namespace translated_ia;

namespace {

namespace gfx = pc_compat::translated_gfx;

constexpr UINT kXboxDispatchXArgType = 0x68u;
constexpr UINT kXboxDispatchMeshXArgType = 0x6Bu;
constexpr UINT kInitialIndirectClampScratchBytes = 256u * 1024u;
constexpr UINT kMaxIndirectClampScratchBytes = 64u * 1024u * 1024u;

std::shared_ptr<pc_compat::ScarlettIndirectClampPass> AcquireDeviceIndirectClampPass(
    ID3D12Device* device) noexcept
try
{
    if (!device) {
        return {};
    }
    static std::mutex mutex;
    static ID3D12Device* cachedDevice = nullptr;
    static std::weak_ptr<pc_compat::ScarlettIndirectClampPass> cachedPass;
    const std::lock_guard lock(mutex);
    if (cachedDevice == device) {
        if (auto existing = cachedPass.lock()) {
            return existing;
        }
    }
    auto created = std::make_shared<pc_compat::ScarlettIndirectClampPass>(device);
    cachedDevice = device;
    cachedPass = created;
    return created;
}
catch (...) {
    return {};
}

__declspec(noinline) ID3D12Resource* TryUnwrapComResourceRawSeh(
    void* rawPtr, UINT64* outFallbackTitleVa = nullptr) noexcept
{
    if (outFallbackTitleVa) {
        *outFallbackTitleVa = 0ull;
    }
    if (!rawPtr || reinterpret_cast<UINT_PTR>(rawPtr) < 0x10000ull) {
        return nullptr;
    }
    __try {
        auto* unk = static_cast<IUnknown*>(rawPtr);
        void* srView = nullptr;
        if (SUCCEEDED(unk->QueryInterface(__uuidof(pc_compat::ScarlettResource), &srView)) && srView) {
            auto* sr = static_cast<pc_compat::ScarlettResource*>(srView);
            ID3D12Resource* nat = sr->NativeResourceIfMaterialized();
            if (!nat) {
                nat = sr->EnsureNative();
            }
            if (nat) {
                nat->AddRef();
            } else if (outFallbackTitleVa) {
                *outFallbackTitleVa = sr->GetGPUVirtualAddress();
            }
            sr->Release();
            return nat;
        }
        ID3D12Resource* direct = nullptr;
        if (SUCCEEDED(unk->QueryInterface(
                __uuidof(ID3D12Resource), reinterpret_cast<void**>(&direct))) && direct) {
            return direct;
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

__declspec(noinline) ID3D12CommandSignature* TryUnwrapCommandSignatureRawSeh(void* rawPtr) noexcept
{
    if (!rawPtr || reinterpret_cast<UINT_PTR>(rawPtr) < 0x10000ull) {
        return nullptr;
    }
    __try {
        ID3D12CommandSignature* sig = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(rawPtr)->QueryInterface(
                __uuidof(ID3D12CommandSignature), reinterpret_cast<void**>(&sig))) && sig) {
            return sig;
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

struct ResolvedIndirectBuffer {
    ComPtr<ID3D12Resource> resource;
    UINT64 titleBaseVa = 0ull;
    UINT64 byteOffset = 0ull;
    UINT64 remainingBytes = 0ull;
    UINT64 widthBytes = 0ull;
    UINT64 gpuVa = 0ull;
    bool isUploadHeap = false;
    bool allowUav = false;
    bool didUmaSync = false;
};

bool ResolveIndirectBufferResource(
    ScarlettCommandList& list,
    void* rawBuffer,
    UINT64 rawOffset,
    UINT64 minRequiredBytes,
    ResolvedIndirectBuffer& out) noexcept
try
{
    out = {};
    if (!rawBuffer || minRequiredBytes == 0ull) {
        return false;
    }
    UINT64 proxyFallbackTitleVa = 0ull;
    UINT64 resolvedTitleVa = 0ull;
    UINT64 resolvedTitleBaseVa = 0ull;
    ComPtr<ID3D12Resource> native;
    native.Attach(TryUnwrapComResourceRawSeh(rawBuffer, &proxyFallbackTitleVa));
    UINT64 effectiveOffset = rawOffset;
    if (!native) {
        const UINT64 baseVa = (proxyFallbackTitleVa >= 0x10000ull)
            ? proxyFallbackTitleVa
            : static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawBuffer));
        if (baseVa < 0x10000ull || rawOffset > UINT64_MAX - baseVa) {
            return false;
        }
        const UINT64 titleVa = baseVa + rawOffset;
        if (list.resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
            opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            opts.includeProxy = true;
            opts.includeNative = true;
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
            if (list.resourceRegistry->ResolveAny(titleVa, entry, opts)) {
                if (!entry.native && entry.proxy &&
                    entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                    if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(entry.proxy.Get())) {
                        entry.native = materialized;
                        entry.desc = materialized->GetDesc();
                    }
                }
            }
            if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                native = entry.native;
                effectiveOffset = entry.offset;
                resolvedTitleVa = titleVa;
                if (entry.baseAddress != 0ull) {
                    resolvedTitleBaseVa = entry.baseAddress;
                } else if (effectiveOffset <= titleVa) {
                    resolvedTitleBaseVa = titleVa - effectiveOffset;
                }
            }
        }
        if (!native && list.computeRegistry) {
            ComPtr<ID3D12Device> devHold;
            if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                scarlett_compute::ResolvedRootGpuVa resolved{};
                if (list.computeRegistry->UmaRootBuffers().Resolve(
                        dev, titleVa, D3D12_ROOT_PARAMETER_TYPE_SRV, resolved) &&
                    resolved.resource) {
                    const UINT64 baseGpu = resolved.resource->GetGPUVirtualAddress();
                    if (baseGpu && resolved.gpuVirtualAddress >= baseGpu) {
                        native = resolved.resource;
                        effectiveOffset = resolved.gpuVirtualAddress - baseGpu;
                    }
                }
            }
        }
    }
    if (!native) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = native->GetDesc();
    const D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = native->GetGPUVirtualAddress();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
        !baseGpuVa ||
        effectiveOffset > UINT64_MAX - baseGpuVa ||
        ((baseGpuVa + effectiveOffset) & 3ull) != 0ull ||
        (effectiveOffset & 3ull) != 0ull ||
        effectiveOffset > desc.Width ||
        minRequiredBytes > desc.Width - effectiveOffset) {
        return false;
    }
    D3D12_HEAP_PROPERTIES heapProps{};
    bool isUpload = false;
    if (SUCCEEDED(native->GetHeapProperties(&heapProps, nullptr))) {
        if (heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
            return false;
        }
        isUpload = heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
            heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD;
    }
    bool didUmaSync = false;
    if (list.resourceRegistry) {
        const UINT64 refreshSpan = (std::max)(minRequiredBytes, 65536ull);
        if (resolvedTitleVa != 0ull) {
            ComPtr<ID3D12Device> devHold;
            const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
                MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                native.Get(), resolvedTitleVa, refreshSpan);
            didUmaSync = refreshRes.DidSync();
        } else {
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions regOpts{};
            regOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            regOpts.includeProxy = false;
            regOpts.includeNative = false;
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry regEntry{};
            if (list.resourceRegistry->ResolveByNative(native.Get(), regEntry, regOpts) &&
                regEntry.baseAddress != 0ull && effectiveOffset <= regEntry.backingBytes &&
                regEntry.baseAddress <= UINT64_MAX - effectiveOffset) {
                resolvedTitleBaseVa = regEntry.baseAddress;
                ComPtr<ID3D12Device> devHold;
                const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
                    MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                    native.Get(), regEntry.baseAddress + effectiveOffset, refreshSpan);
                didUmaSync = refreshRes.DidSync();
            }
        }
    }
    out.resource = std::move(native);
    out.titleBaseVa = resolvedTitleBaseVa;
    out.byteOffset = effectiveOffset;
    out.remainingBytes = desc.Width - effectiveOffset;
    out.widthBytes = desc.Width;
    out.gpuVa = baseGpuVa;
    out.isUploadHeap = isUpload;
    out.allowUav = !isUpload && ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
    out.didUmaSync = didUmaSync;
    return true;
}
catch (...) {
    out = {};
    return false;
}

UINT AlignUp64K(UINT bytes) noexcept
{
    constexpr UINT kAlign = 64u * 1024u;
    if (bytes > UINT_MAX - (kAlign - 1u)) {
        return kMaxIndirectClampScratchBytes;
    }
    return (bytes + (kAlign - 1u)) & ~(kAlign - 1u);
}

bool RetainIndirectClampScratch(
    ScarlettCommandList& list,
    const pc_compat::ScarlettIndirectClampPass& pass,
    pc_compat::ScarlettIndirectClampPass::ListScratch& scratch) noexcept
{
    if (list.recordingGeneration != 0ull &&
        scratch.RetainedGeneration() == list.recordingGeneration) {
        return true;
    }
    ID3D12Resource* const dummyRes = pass.DummyResource();
    if (!RetainResource(list, scratch.Arguments()) ||
        !RetainResource(list, scratch.Budget()) ||
        (dummyRes && !RetainResource(list, dummyRes))) {
        return false;
    }
    scratch.SetRetainedGeneration(list.recordingGeneration);
    return true;
}

bool RetainIndirectClampJobTable(
    ScarlettCommandList& list,
    pc_compat::ScarlettIndirectClampPass::ListScratch& scratch,
    ID3D12Resource* jobTableRes) noexcept
{
    if (!jobTableRes) {
        return false;
    }
    if (list.recordingGeneration != 0ull &&
        scratch.RetainedGeneration() == list.recordingGeneration &&
        scratch.RetainedBatchJobTable() == jobTableRes) {
        return true;
    }
    if (!RetainResource(list, jobTableRes)) {
        return false;
    }
    scratch.SetRetainedBatchJobTable(jobTableRes);
    return true;
}

struct RecentIndirectBatchInputs {
    static constexpr UINT kMaxTracked = pc_compat::ScarlettIndirectClampPass::kMaxBatchInputBuffers;
    struct Entry {
        ID3D12Resource* resource = nullptr;
        UINT64 baseShift = 0ull;
        bool isUploadHeap = false;
    };
    const ScarlettCommandList* list = nullptr;
    const ID3D12GraphicsCommandList* desktop = nullptr;
    UINT64 recordingGeneration = 0ull;
    std::array<Entry, kMaxTracked> entries{};
    UINT count = 0u;

    void EnsureList(const ScarlettCommandList& cur) noexcept
    {
        if (list != &cur || desktop != cur.desktop.Get() || recordingGeneration != cur.recordingGeneration) {
            list = &cur;
            desktop = cur.desktop.Get();
            recordingGeneration = cur.recordingGeneration;
            count = 0u;
        }
    }

    void Record(const ScarlettCommandList& cur, ID3D12Resource* res, UINT64 baseShift, bool isUploadHeap) noexcept
    {
        if (!res) {
            return;
        }
        EnsureList(cur);
        for (UINT i = 0u; i < count; ++i) {
            if (entries[i].resource == res && entries[i].baseShift == baseShift) {
                entries[i].isUploadHeap = isUploadHeap;
                if (i > 0u) {
                    const Entry hit = entries[i];
                    for (UINT j = i; j > 0u; --j) {
                        entries[j] = entries[j - 1u];
                    }
                    entries[0] = hit;
                }
                return;
            }
        }
        const UINT insertCount = (count < kMaxTracked) ? (count + 1u) : kMaxTracked;
        for (UINT j = insertCount - 1u; j > 0u; --j) {
            entries[j] = entries[j - 1u];
        }
        entries[0] = Entry{res, baseShift, isUploadHeap};
        count = insertCount;
    }

    UINT CollectCompatibleExtras(
        const ScarlettCommandList& cur,
        ID3D12Resource* primaryArg,
        ID3D12Resource* primaryCount,
        bool wantUploadOnly,
        pc_compat::ScarlettIndirectClampPass::LiveBatchInputSpec* outSpecs,
        UINT maxSpecs) noexcept
    {
        EnsureList(cur);
        UINT outCount = 0u;
        for (UINT i = 0u; i < count && outCount < maxSpecs; ++i) {
            const auto& e = entries[i];
            if (!e.resource || e.resource == primaryArg || e.resource == primaryCount) {
                continue;
            }
            if (wantUploadOnly && !e.isUploadHeap) {
                continue;
            }
            if (cur.computeRecording.UmaPoolStateBeforeCopy(e.resource) != D3D12_RESOURCE_STATE_COMMON) {
                continue;
            }
            outSpecs[outCount++] = pc_compat::ScarlettIndirectClampPass::LiveBatchInputSpec{
                e.resource, e.baseShift, !e.isUploadHeap};
        }
        return outCount;
    }
};
thread_local RecentIndirectBatchInputs g_recentIndirectBatchInputs{};

bool EnsureIndirectClampScratchAndReserve(
    ScarlettCommandList& list,
    UINT requiredBytes,
    UINT64& outClampedOffset) noexcept
try
{
    outClampedOffset = 0ull;
    if (!list.desktop || requiredBytes == 0u || requiredBytes > kMaxIndirectClampScratchBytes) {
        return false;
    }
    const UINT alignedReq = (requiredBytes + 3u) & ~3u;
    if (alignedReq == 0u || alignedReq > kMaxIndirectClampScratchBytes) {
        return false;
    }
    if (!list.indirectClampPass) {
        ComPtr<ID3D12Device> devHold;
        ID3D12Device* dev = ResolveDesktopDevice(list, devHold);
        if (!dev) {
            return false;
        }
        list.indirectClampPass = AcquireDeviceIndirectClampPass(dev);
        if (!list.indirectClampPass) {
            return false;
        }
    }

    bool needFresh = !list.indirectClampScratch || !list.indirectClampScratch->IsValid();
    if (!needFresh && list.indirectClampScratch->RecordingGeneration() != list.recordingGeneration) {
        if (list.indirectClampScratch->NeedsFinalizeToCommon()) {
            // Previous list closed without finalize; drop and acquire fresh scratch.
            needFresh = true;
        } else if (list.indirectClampScratch->HasInFlightExternalReferences() ||
                   list.indirectClampScratch->CapacityBytes() < alignedReq) {
            // Previous submission is still in flight or too small; hand back to inFlight/ready pool.
            list.indirectClampPass->RecycleListScratch(std::move(*list.indirectClampScratch));
            needFresh = true;
        }
    }
    if (needFresh) {
        const UINT allocCap = (std::min)(
            kMaxIndirectClampScratchBytes,
            AlignUp64K((std::max)(alignedReq, kInitialIndirectClampScratchBytes)));
        auto fresh = std::make_unique<pc_compat::ScarlettIndirectClampPass::ListScratch>();
        if (FAILED(list.indirectClampPass->AcquireListScratch(allocCap, *fresh))) {
            return false;
        }
        list.indirectClampScratch = std::move(fresh);
    }
    if (list.indirectClampScratch->RecordingGeneration() != list.recordingGeneration &&
        FAILED(list.indirectClampPass->BeginList(*list.indirectClampScratch, list.recordingGeneration))) {
        return false;
    }
    if (!list.indirectClampScratch->TryReserveRange(alignedReq, outClampedOffset)) {
        if (alignedReq <= list.indirectClampScratch->CapacityBytes()) {
            list.indirectClampScratch->ResetCursor();
            if (list.indirectClampScratch->TryReserveRange(alignedReq, outClampedOffset)) {
                return RetainIndirectClampScratch(
                    list, *list.indirectClampPass, *list.indirectClampScratch);
            }
        }
        // Scratch ran out of capacity mid-list: retain & finalize current scratch to COMMON, then grow.
        if (!RetainResource(list, list.indirectClampScratch->Arguments())) {
            return false;
        }
        list.indirectClampPass->FinalizeListToCommon(list.desktop.Get(), *list.indirectClampScratch);
        const UINT prevCap = list.indirectClampScratch->CapacityBytes();
        const UINT64 doubled = static_cast<UINT64>(prevCap) * 2ull;
        const UINT64 target = (std::min)(
            static_cast<UINT64>(kMaxIndirectClampScratchBytes),
            (std::max)(doubled, static_cast<UINT64>(alignedReq)));
        const UINT newCap = (std::min)(kMaxIndirectClampScratchBytes, AlignUp64K(static_cast<UINT>(target)));
        if (newCap < alignedReq) {
            return false;
        }
        auto grown = std::make_unique<pc_compat::ScarlettIndirectClampPass::ListScratch>();
        if (FAILED(list.indirectClampPass->AcquireListScratch(newCap, *grown))) {
            return false;
        }
        if (FAILED(list.indirectClampPass->BeginList(*grown, list.recordingGeneration))) {
            return false;
        }
        if (!grown->TryReserveRange(alignedReq, outClampedOffset)) {
            return false;
        }
        // Growing the argument storage must not restart the GPU work budget.
        grown->ContinueBudgetFrom(*list.indirectClampScratch);
        list.indirectClampPass->RecycleListScratch(std::move(*list.indirectClampScratch));
        list.indirectClampScratch = std::move(grown);
    }
    return RetainIndirectClampScratch(
        list, *list.indirectClampPass, *list.indirectClampScratch);
}
catch (...) {
    outClampedOffset = 0ull;
    return false;
}

} // namespace

void ScarlettCommandList::FinalizeTranslatedIndirectScratch() noexcept
{
    if (desktop && !closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
    }
    if (desktop) {
        pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().OnCommandListClosing(
            desktop.Get(), recordingGeneration);
    }
    GetTranslatedGfxBindFilterCache().Invalidate(this);
    if (!desktop || closed || !indirectClampPass || !indirectClampScratch ||
        !indirectClampScratch->IsValid()) {
        return;
    }
    if (indirectClampScratch->NeedsFinalizeToCommon()) {
        indirectClampPass->FinalizeListToCommon(desktop.Get(), *indirectClampScratch);
    }
}

bool ScarlettCommandList::TryRecordTranslatedExecuteIndirect(
    void* cmdSig, UINT maxCount, void* argBuffer, UINT64 argOffset,
    void* countBuffer, UINT64 countOffset) noexcept
{
    GetPhaseProfileCounters().indirectRecordingAttempts.fetch_add(1ull);
    const auto skipIndirect = [&](IndirectSkipBucket bucket, bool poisonList = false) noexcept -> bool {
        if (desktop) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        }
        GetTranslatedGfxBindFilterCache().InvalidateStreak(this);
        RecordIndirectSkip(bucket);
        // Drop only this indirect workload on transient runtime misses (descriptor/VA/
        // stride/resource state) so the rest of the render pass remains alive.
        if (!poisonList) return true;
        if (SUCCEEDED(recordingStatus)) {
            RecordFailure("ExecuteIndirectX: recording rejected", 0x1E8, _ReturnAddress(),
                          E_NOTIMPL, maxCount, static_cast<UINT64>(bucket));
        }
        return false;
    };
    if (closed || FAILED(recordingStatus) || !desktop || !cmdSig || !argBuffer) {
        return skipIndirect(IndirectSkipBucket::ClosedOrNull, /*poisonList=*/true);
    }
    if (maxCount == 0u) {
        return true;
    }
    ComPtr<ID3D12CommandSignature> nativeCmdSig;
    nativeCmdSig.Attach(TryUnwrapCommandSignatureRawSeh(cmdSig));
    if (!nativeCmdSig) {
        return skipIndirect(IndirectSkipBucket::NoNativeSig, /*poisonList=*/true);
    }
    CommandSignatureMeta sigMeta{};
    if (!LookupCommandSignatureMeta(
            static_cast<UINT64>(reinterpret_cast<UINT_PTR>(nativeCmdSig.Get())), sigMeta)) {
        return skipIndirect(IndirectSkipBucket::NoSigMeta, /*poisonList=*/true);
    }
    // Reject multi-argument signatures (including indirect VERTEX_BUFFER_VIEW /
    // INDEX_BUFFER_VIEW / root arguments): their inline records hold raw untranslated
    // Xbox GPU VAs that would page-fault Desktop ExecuteIndirect.
    if (sigMeta.hasRootArgs ||
        sigMeta.numArguments != 1u ||
        sigMeta.byteStride == 0u ||
        (sigMeta.byteStride & 3u) != 0u) {
        return skipIndirect(IndirectSkipBucket::RootArgsOrStride);
    }
    pc_compat::IndirectArgumentKind kind = pc_compat::IndirectArgumentKind::DrawIndexed;
    UINT payloadOffset = sigMeta.primaryArgumentByteOffset;
    bool kindKnown = false;
    if (sigMeta.isDrawInstanced ||
        sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)) {
        kind = pc_compat::IndirectArgumentKind::DrawInstanced;
        kindKnown = true;
    } else if (sigMeta.hasDrawIndexed ||
               sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)) {
        kind = pc_compat::IndirectArgumentKind::DrawIndexed;
        if (payloadOffset == 0u && sigMeta.drawIndexedByteOffset != 0u) {
            payloadOffset = sigMeta.drawIndexedByteOffset;
        }
        kindKnown = true;
    } else if (sigMeta.isDispatch || sigMeta.isXboxExtendedDispatch ||
               sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)) {
        kind = pc_compat::IndirectArgumentKind::Dispatch;
        kindKnown = true;
    } else if (sigMeta.isDispatchMesh ||
               sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)) {
        kind = pc_compat::IndirectArgumentKind::DispatchMesh;
        kindKnown = true;
    }
    using IndirectConversion = pc_compat::ScarlettIndirectClampPass;
    const bool xboxMeshX = sigMeta.primaryArgumentType == kXboxDispatchMeshXArgType;
    const bool xboxDispatchX = sigMeta.primaryArgumentType == kXboxDispatchXArgType;
    const UINT payloadBytes = xboxMeshX ? IndirectConversion::kXboxMeshXArgumentBytes
        : (xboxDispatchX ? IndirectConversion::kXboxDispatchXArgumentBytes
                         : IndirectConversion::PayloadSizeBytes(kind));
    if (!kindKnown || payloadBytes == 0u || (payloadOffset & 3u) != 0u ||
        payloadOffset > sigMeta.byteStride || payloadBytes > sigMeta.byteStride - payloadOffset) {
        return skipIndirect(IndirectSkipBucket::BadKindOrPayload, /*poisonList=*/true);
    }
    const bool hasCount = (countBuffer != nullptr);
    ResolvedIndirectBuffer resolvedArg{};
    if (!ResolveIndirectBufferResource(
            *this, argBuffer, argOffset, static_cast<UINT64>(sigMeta.byteStride), resolvedArg)) {
        return skipIndirect(IndirectSkipBucket::ArgResolve);
    }
    ResolvedIndirectBuffer resolvedCount{};
    if (hasCount &&
        !ResolveIndirectBufferResource(*this, countBuffer, countOffset, 4ull, resolvedCount)) {
        return skipIndirect(IndirectSkipBucket::CountResolve);
    }

    const UINT64 availRecords64 = resolvedArg.remainingBytes / static_cast<UINT64>(sigMeta.byteStride);
    const UINT64 countBytes = hasCount ? sizeof(UINT) : 0u;
    const UINT64 scratchCapRecords64 =
        (kMaxIndirectClampScratchBytes - countBytes) / sigMeta.byteStride;
    const UINT64 clampPassCapRecords64 =
        static_cast<UINT64>(pc_compat::ScarlettIndirectClampPass::kMaxRecordsPerCall);
    const UINT64 hardCapRecords64 = (std::min)(scratchCapRecords64, clampPassCapRecords64);
    if (availRecords64 == 0ull || hardCapRecords64 == 0ull) {
        return skipIndirect(IndirectSkipBucket::ArgResolve);
    }
    // GDKX bounds MaxCommandCount to 65535. Do not silently shrink a legal
    // workload to the backing window or scratch capacity: this changes the
    // number of producer records observed by downstream work.
    constexpr UINT64 kXboxMaxIndirectCommandCount = 65535ull;
    const UINT64 totalRecords64 = static_cast<UINT64>(maxCount);
    if (totalRecords64 > kXboxMaxIndirectCommandCount || totalRecords64 > availRecords64) {
        RecordFailure("ExecuteIndirectX: argument range too small or count invalid", 0x1E8,
                      _ReturnAddress(), E_INVALIDARG, maxCount, availRecords64);
        return skipIndirect(IndirectSkipBucket::SizeLimit, /*poisonList=*/true);
    }
    const UINT firstChunkMaxCount = static_cast<UINT>((std::min)(totalRecords64, hardCapRecords64));
    if ((resolvedArg.didUmaSync || resolvedCount.didUmaSync) && indirectClampScratch) {
        indirectClampScratch->CloseLiveBatch();
    }

    const D3D12_COMMAND_LIST_TYPE listType = desktop->GetType();
    const bool isComputeDispatch = kind == pc_compat::IndirectArgumentKind::Dispatch;
    const bool allInputsGpuImmutableUpload =
        resolvedArg.isUploadHeap && (!hasCount || resolvedCount.isUploadHeap);

    std::array<UINT, 3> indirectThreadGroupSize{1u, 1u, 1u};
    bool appendedClamp = false;
    const auto traceExecution = [&](UINT chunkRecords, UINT64 offset) noexcept {
        // A candidate is only useful after native recording succeeds. The
        // diagnostic describes necessary merge conditions, not proof that
        // intervening bindings, memory refreshes and barriers are absent.
        const UINT64 flags = UINT64(kind) | (hasCount ? 0x100ull : 0ull) |
            (appendedClamp ? 0x200ull : 0ull) | (UINT64(recentOpTotal) << 32);
        sync_diag::Note(sync_diag::IndirectExecution, sync_diag::Ptr(desktop.Get()),
            recordingGeneration, sync_diag::Ptr(nativeCmdSig.Get()),
            sync_diag::Ptr(indirectClampScratch->Arguments()), offset,
            UINT64(chunkRecords) | (UINT64(sigMeta.byteStride) << 32), flags);
    };

    // Convert only requested records. Same-epoch live batching is safe,
    // but speculative windows would charge unused records or reuse a
    // budget charge across multiple ExecuteIndirect calls.
    auto runClampPassChunk = [&](
        UINT64 chunkSrcOffset,
        UINT chunkRecords,
        UINT chunkRecordBase,
        bool allowBatchOpen,
        UINT64& outClampedOffset) noexcept -> bool {
        outClampedOffset = 0ull;
        appendedClamp = false;
        // The trace joins resolved input identities to producer candidates
        // and native submission history, without a synchronous GPU readback.
        if (sync_diag::ActiveRing()) {
            const UINT64 packed = UINT64(chunkRecords) | (UINT64(sigMeta.byteStride) << 32);
            const UINT64 flags = UINT64(kind) | (hasCount ? 0x100ull : 0ull);
            sync_diag::Note(sync_diag::IndirectInput, sync_diag::Ptr(desktop.Get()),
                recordingGeneration, sync_diag::Ptr(resolvedArg.resource.Get()),
                chunkSrcOffset, packed, flags, recentOpTotal);
            if (hasCount) {
                sync_diag::Note(sync_diag::IndirectInput, sync_diag::Ptr(desktop.Get()),
                    recordingGeneration, sync_diag::Ptr(resolvedCount.resource.Get()),
                    resolvedCount.byteOffset, chunkRecordBase, flags | 0x200ull, recentOpTotal);
            }
        }
        const UINT clampFlags =
            (xboxMeshX ? IndirectConversion::kFlagXboxMeshX : 0u) |
            (xboxDispatchX ? IndirectConversion::kFlagXboxDispatchX : 0u) |
            (hasCount ? IndirectConversion::kFlagHasCountBuffer : 0u);
        const UINT clampRecords = chunkRecords;
        const UINT effectiveClampStride = sigMeta.byteStride;
        const UINT64 clampArgBytes = static_cast<UINT64>(clampRecords) * effectiveClampStride;
        const UINT64 clampReqBytes64 = clampArgBytes + countBytes;
        if (clampReqBytes64 == 0ull ||
            clampReqBytes64 > static_cast<UINT64>(kMaxIndirectClampScratchBytes)) {
            return false;
        }
        // Refresh any argument range beyond the initial 64 KiB refresh performed in
        // ResolveIndirectBufferResource (e.g. multi-chunk arguments).
        if (resourceRegistry && resolvedArg.titleBaseVa != 0ull &&
            chunkSrcOffset <= UINT64_MAX - resolvedArg.titleBaseVa &&
            (chunkSrcOffset > resolvedArg.byteOffset || clampArgBytes > 65536ull)) {
            ComPtr<ID3D12Device> devHold;
            const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
                MakeTranslatedBufRefreshCtx(*this, devHold, nullptr),
                resolvedArg.resource.Get(),
                resolvedArg.titleBaseVa + chunkSrcOffset,
                clampArgBytes);
            if (refreshRes.DidSync() && indirectClampScratch) {
                indirectClampScratch->CloseLiveBatch();
            }
        }
        if (!RetainResource(*this, resolvedArg.resource.Get()) ||
            (hasCount && !RetainResource(*this, resolvedCount.resource.Get()))) {
            return false;
        }

        pc_compat::ScarlettIndirectClampPass::Options clampOpts{};
        clampOpts.kind = kind;
        clampOpts.strideBytes = effectiveClampStride;
        clampOpts.payloadOffsetBytes = payloadOffset;
        clampOpts.maxRecords = clampRecords;
        clampOpts.srcArgsOffsetBytes = chunkSrcOffset;
        clampOpts.dstArgsOffsetBytes = 0ull;
        clampOpts.flags = clampFlags;
        clampOpts.countOffsetBytes = hasCount ? resolvedCount.byteOffset : 0ull;
        clampOpts.writeCountToScratch = hasCount;
        clampOpts.syncSourceUavBeforeRead = true;
        clampOpts.countRecordBase = hasCount ? chunkRecordBase : 0u;
        clampOpts.dispatchFlags = sigMeta.staticDispatchFlags;
        clampOpts.threadGroupSize = indirectThreadGroupSize;
        clampOpts.knownSource = pc_compat::ScarlettIndirectClampPass::KnownBufferInfo{
            resolvedArg.widthBytes,
            resolvedArg.gpuVa,
            resolvedArg.allowUav,
            resolvedArg.isUploadHeap,
            resolvedArg.gpuVa != 0ull && resolvedArg.widthBytes > 0ull
        };
        if (hasCount) {
            clampOpts.knownCount = pc_compat::ScarlettIndirectClampPass::KnownBufferInfo{
                resolvedCount.widthBytes,
                resolvedCount.gpuVa,
                resolvedCount.allowUav,
                resolvedCount.isUploadHeap,
                resolvedCount.gpuVa != 0ull && resolvedCount.widthBytes > 0ull
            };
        }

        std::array<ID3D12Resource*, pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables> clampRestore{};
        UINT clampRestoreCount = 0u;
        if (computeRecording.UmaPoolStateBeforeCopy(resolvedArg.resource.Get()) != D3D12_RESOURCE_STATE_COMMON) {
            clampRestore[clampRestoreCount++] = resolvedArg.resource.Get();
        }
        if (hasCount &&
            resolvedCount.resource.Get() != resolvedArg.resource.Get() &&
            computeRecording.UmaPoolStateBeforeCopy(resolvedCount.resource.Get()) != D3D12_RESOURCE_STATE_COMMON) {
            clampRestore[clampRestoreCount++] = resolvedCount.resource.Get();
        }

        const bool canUseLiveBatch =
            clampRecords > 0u &&
            clampRecords <= pc_compat::ScarlettIndirectClampPass::kMaxBatchTotalRecords &&
            (allowBatchOpen || isComputeDispatch);
        const UINT32 ownerTid = static_cast<UINT32>(GetCurrentThreadId());
        const UINT64 batchEpoch = MakeIndirectClampBatchEpoch(*this);
        // UPLOAD and GPU_UPLOAD buffers are GENERIC_READ. Explicit UMA
        // refreshes close the batch, and CPU copies advance this list's epoch.
        const UINT64 uploadEpoch = cpuCopyMutationEpoch;
        using AppendStatus = pc_compat::ScarlettIndirectClampPass::LiveBatchAppendStatus;
        auto appendStatus = AppendStatus::InvalidOrFull;
        const bool hadOpenBatch = indirectClampScratch && indirectClampScratch->HasOpenLiveBatch();

        // Fast path: append to an already-open live batch in the exact same write/barrier
        // epoch with zero additional GPU dispatches or resource barriers.
        if (canUseLiveBatch &&
            clampRestoreCount == 0u &&
            indirectClampPass &&
            hadOpenBatch) {
            const bool openIsGpuImmutable = indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly();
            // UPLOAD-only open batches survive mutable-buffer barriers under uploadEpoch and
            // can only accept GPU-immutable UPLOAD jobs; mutable batches run under batchEpoch
            // (which tracks barriers/copies/targeted UAV writes) and safely accept both
            // graphics and compute jobs referencing the same bound input streams.
            const bool compatibleMutability = !openIsGpuImmutable || allInputsGpuImmutableUpload;
            const UINT64 appendEpoch = openIsGpuImmutable ? uploadEpoch : batchEpoch;
            const UINT reqBytes = static_cast<UINT>(clampReqBytes64);
            const UINT usedBytes = indirectClampScratch->UsedBytes();
            const UINT capBytes = indirectClampScratch->CapacityBytes();
            if (compatibleMutability && reqBytes <= capBytes && usedBytes <= (capBytes - reqBytes)) {
                pc_compat::ScarlettIndirectClampPass::BatchJob appendJob{};
                appendJob.source = resolvedArg.resource.Get();
                appendJob.count = hasCount ? resolvedCount.resource.Get() : nullptr;
                appendJob.options = clampOpts;
                appendJob.options.dstArgsOffsetBytes = static_cast<UINT64>(usedBytes);
                appendStatus = indirectClampScratch->CheckLiveBatchAppend(
                    appendEpoch, recordingGeneration, ownerTid, appendJob);
                if (appendStatus == AppendStatus::Ready) {
                    ID3D12Resource* const jobTableRes = indirectClampScratch->BatchJobTable();
                    if (RetainIndirectClampScratch(*this, *indirectClampPass, *indirectClampScratch) &&
                        RetainIndirectClampJobTable(*this, *indirectClampScratch, jobTableRes)) {
                        UINT64 reservedOffset = 0ull;
                        if (indirectClampScratch->TryReserveRange(reqBytes, reservedOffset)) {
                            appendJob.options.dstArgsOffsetBytes = reservedOffset;
                            if (SUCCEEDED(indirectClampPass->AppendLiveBatchJob(
                                    *indirectClampScratch,
                                    appendEpoch,
                                    recordingGeneration,
                                    ownerTid,
                                    appendJob))) {
                                outClampedOffset = reservedOffset;
                                appendedClamp = true;
                                g_translatedIndirectCounters.batchAppends.fetch_add(
                                    1ull, std::memory_order_relaxed);
                                if (isComputeDispatch) {
                                    g_translatedIndirectCounters.computeBatchAppends.fetch_add(
                                        1ull, std::memory_order_relaxed);
                                }
                                return true;
                            }
                        }
                    }
                }
            } else if (!compatibleMutability) {
                appendStatus = AppendStatus::InputLayoutChanged;
            }
            indirectClampScratch->CloseLiveBatch();
        } else if (hadOpenBatch) {
            indirectClampScratch->CloseLiveBatch();
        }
        if (isComputeDispatch) {
            if (appendStatus == AppendStatus::EpochChanged) {
                g_translatedIndirectCounters.computeBatchEpochChanged.fetch_add(1ull, std::memory_order_relaxed);
            } else if (appendStatus == AppendStatus::InputLayoutChanged) {
                g_translatedIndirectCounters.computeBatchLayoutChanged.fetch_add(1ull, std::memory_order_relaxed);
            } else if (!hadOpenBatch) {
                g_translatedIndirectCounters.computeBatchClosed.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_translatedIndirectCounters.computeBatchOtherBlocked.fetch_add(1ull, std::memory_order_relaxed);
            }
        }

        if (!EnsureIndirectClampScratchAndReserve(*this, static_cast<UINT>(clampReqBytes64), outClampedOffset)) {
            return false;
        }
        clampOpts.dstArgsOffsetBytes = outClampedOffset;
        if (clampRestoreCount > 0u) {
            computeRecording.RestoreTranslatedUmaPoolBarriers(desktop.Get(), clampRestore, clampRestoreCount);
        }

        if (canUseLiveBatch && allowBatchOpen) {
            ID3D12Resource* jobTableRes = nullptr;
            if (SUCCEEDED(indirectClampPass->PrepareLiveBatchTable(*indirectClampScratch, jobTableRes)) &&
                RetainIndirectClampJobTable(*this, *indirectClampScratch, jobTableRes)) {
                pc_compat::ScarlettIndirectClampPass::BatchJob firstJob{};
                firstJob.source = resolvedArg.resource.Get();
                firstJob.count = hasCount ? resolvedCount.resource.Get() : nullptr;
                firstJob.options = clampOpts;
                std::array<pc_compat::ScarlettIndirectClampPass::LiveBatchInputSpec,
                           pc_compat::ScarlettIndirectClampPass::kMaxBatchInputBuffers> extraInputs{};
                const UINT extraInputCount = g_recentIndirectBatchInputs.CollectCompatibleExtras(
                    *this,
                    firstJob.source,
                    firstJob.count,
                    allInputsGpuImmutableUpload,
                    extraInputs.data(),
                    static_cast<UINT>(extraInputs.size()));
                const UINT64 openEpoch = allInputsGpuImmutableUpload ? uploadEpoch : batchEpoch;
                const HRESULT openHr = indirectClampPass->OpenLiveBatch(
                    desktop.Get(),
                    *indirectClampScratch,
                    openEpoch,
                    recordingGeneration,
                    ownerTid,
                    extraInputCount > 0u ? extraInputs.data() : nullptr,
                    extraInputCount,
                    firstJob);
                if (SUCCEEDED(openHr)) {
                    const UINT64 argBaseShift =
                        (chunkSrcOffset <= (0xFFFFFFFFull - clampArgBytes)) ? 0ull : (chunkSrcOffset & ~255ull);
                    g_recentIndirectBatchInputs.Record(*this, resolvedArg.resource.Get(), argBaseShift, resolvedArg.isUploadHeap);
                    if (hasCount && resolvedCount.resource) {
                        const UINT64 cntBaseShift =
                            (resolvedCount.byteOffset <= (0xFFFFFFFFull - 4ull)) ? 0ull : (resolvedCount.byteOffset & ~255ull);
                        g_recentIndirectBatchInputs.Record(*this, resolvedCount.resource.Get(), cntBaseShift, resolvedCount.isUploadHeap);
                    }
                    computeRecording.InvalidateDesktopPipeline();
                    g_translatedIndirectCounters.batchOpens.fetch_add(1ull, std::memory_order_relaxed);
                    if (isComputeDispatch) {
                        g_translatedIndirectCounters.computeBatchOpens.fetch_add(
                            1ull, std::memory_order_relaxed);
                    }
                    return true;
                }
            }
        }

        const HRESULT clampHr = indirectClampPass->Record(
            desktop.Get(),
            *indirectClampScratch,
            resolvedArg.resource.Get(),
            hasCount ? resolvedCount.resource.Get() : nullptr,
            clampOpts);
        computeRecording.InvalidateDesktopPipeline();
        if (SUCCEEDED(clampHr)) {
            g_translatedIndirectCounters.singleClamps.fetch_add(1ull, std::memory_order_relaxed);
            if (clampRecords == 1u) {
                g_translatedIndirectCounters.singleFastClamps.fetch_add(
                    1ull, std::memory_order_relaxed);
            }
        }
        if (SUCCEEDED(clampHr)) {
            const UINT64 argBaseShift =
                (chunkSrcOffset <= (0xFFFFFFFFull - clampArgBytes)) ? 0ull : (chunkSrcOffset & ~255ull);
            g_recentIndirectBatchInputs.Record(*this, resolvedArg.resource.Get(), argBaseShift, resolvedArg.isUploadHeap);
            if (hasCount && resolvedCount.resource) {
                const UINT64 cntBaseShift =
                    (resolvedCount.byteOffset <= (0xFFFFFFFFull - 4ull)) ? 0ull : (resolvedCount.byteOffset & ~255ull);
                g_recentIndirectBatchInputs.Record(*this, resolvedCount.resource.Get(), cntBaseShift, resolvedCount.isUploadHeap);
            }
        }
        return SUCCEEDED(clampHr);
    };

    // -----------------------------------------------------------------------
    // Path 1: Indirect Compute Dispatch
    // -----------------------------------------------------------------------
    if (isComputeDispatch) {
        // The entry must survive clamp recording and nested resource callbacks.
        auto activeComputePso = computeRecording.ActivePso();
        if (activeComputePso && (activeComputePso->dropOnly || activeComputePso->unavailableTranslation)) {
            g_translated3DDiag.cPsoMock.fetch_add(1ull, std::memory_order_relaxed);
            g_translated3DDiag.cPsoMockDrop.fetch_add(1ull, std::memory_order_relaxed);
            pc_compat::d3d12_internal::AccumulateTranslatedComputePsoDropSample(
                activeComputePso.get(), computeRecording.ActiveTitlePso(), /*indirect=*/true);
            RecordFailure("ExecuteIndirectX: missing compute translation", 0x1E8,
                          _ReturnAddress(), E_NOTIMPL, maxCount);
            return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
        }
        const void* const curTitlePso = computeRecording.ActiveTitlePso();
        bool attemptedLazyResolve = false;
        const HRESULT lazyResolveHr = ResolveDemandedComputePipeline(*this, &attemptedLazyResolve);
        activeComputePso = computeRecording.ActivePso();
        if ((listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) ||
            !activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline ||
            !activeComputePso->translatedPlan || !activeComputePso->translatedRoot) {
            if (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline) {
                g_translated3DDiag.cPsoMock.fetch_add(1ull, std::memory_order_relaxed);
                if (!activeComputePso || !curTitlePso) {
                    g_translated3DDiag.cPsoMockNull.fetch_add(1ull, std::memory_order_relaxed);
                } else if (activeComputePso->dropOnly || activeComputePso->unavailableTranslation) {
                    g_translated3DDiag.cPsoMockDrop.fetch_add(1ull, std::memory_order_relaxed);
                } else if (attemptedLazyResolve && lazyResolveHr == E_PENDING) {
                    g_translated3DDiag.cPsoMockPending.fetch_add(1ull, std::memory_order_relaxed);
                } else if (attemptedLazyResolve && FAILED(lazyResolveHr)) {
                    g_translated3DDiag.cPsoMockFail.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    g_translated3DDiag.cPsoMockUnreg.fetch_add(1ull, std::memory_order_relaxed);
                    RecordUnregComputePso(curTitlePso, activeComputePso.get());
                }
            } else {
                g_translated3DDiag.cPsoNoPlan.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_indCpSkips{0ull};
                const UINT64 n = s_indCpSkips.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                    pc_compat::Trace("[pc_compat][ind-skip] cPso #%llu mock=%u hasPipe=%u hasPlan=%u hasRoot=%u titlePso=%p",
                        static_cast<unsigned long long>(n),
                        activeComputePso ? (activeComputePso->pendingTranslation ? 1u : 0u) : 2u,
                        (activeComputePso && activeComputePso->pipeline) ? 1u : 0u,
                        (activeComputePso && activeComputePso->translatedPlan) ? 1u : 0u,
                        (activeComputePso && activeComputePso->translatedRoot) ? 1u : 0u,
                        computeRecording.ActiveTitlePso());
                }
            }
            if (lazyResolveHr == E_PENDING && activeComputePso && activeComputePso->pendingTranslation) {
                UINT64 sha = 0;
                std::memcpy(&sha, activeComputePso->shaderHash.data(), sizeof(sha));
                sync_diag::Note(sync_diag::PendingComputeWork, sync_diag::Ptr(desktop.Get()),
                    recordingGeneration, sync_diag::Ptr(curTitlePso), sha, maxCount, 0, 0);
                return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/false);
            }
            RecordFailure("ExecuteIndirectX: demanded compute PSO unavailable", 0x1E8, _ReturnAddress(),
                FAILED(lazyResolveHr) ? lazyResolveHr : E_FAIL, maxCount);
            return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
        }
        if (activeComputePso->translatedPlan->memory.Required() && !translatedPageDirectory) {
            pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters()
                .skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            if (pc_compat::TraceEnabled()) {
                static std::atomic<uint64_t> slotMemorySkips{0ull};
                if (pc_compat::ShouldSampleHotTrace(slotMemorySkips)) {
                    pc_compat::Trace("[pc_compat][ind-skip] slot-memory backing unavailable");
                }
            }
            RecordFailure("ExecuteIndirectX: slot-memory backing unavailable", 0x1E8,
                          _ReturnAddress(), E_NOTIMPL, maxCount);
            return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
        }
        if (xboxDispatchX ||
            (sigMeta.staticDispatchFlags & pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions) != 0u) {
            indirectThreadGroupSize = pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(
                *activeComputePso->translatedPlan);
            if (indirectThreadGroupSize[0] == 0u || indirectThreadGroupSize[1] == 0u ||
                indirectThreadGroupSize[2] == 0u) {
                RecordFailure("ExecuteIndirectX: missing compute thread group dimensions", 0x1E8,
                              _ReturnAddress(), E_NOTIMPL, maxCount);
                return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
            }
        }
        if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            // Emit any real output transitions before the clamp epoch is captured.
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        }
        // SLOT_MEMORY writes can reach arbitrary pages, so the dispatch must
        // end a mutable batch. It can still consume the final job of a batch
        // that was safe up to this dispatch.
        const bool allowBatchOpen = allInputsGpuImmutableUpload ||
            !activeComputePso->translatedPlan->memory.Required();
        // Safe live-batching for consecutive compute indirect dispatches sharing the same
        // write/barrier epoch: barriers, copies, clears, UMA buffer copies to a tracked
        // source, direct producer dispatches, and UAV writes targeting a tracked source
        // automatically close the live batch and advance indirectClampBarrierEpoch.
        UINT64 remaining = totalRecords64;
        UINT64 chunkRecordBase = 0ull;
        while (remaining > 0ull) {
            const UINT chunkCount = static_cast<UINT>((std::min)(remaining, hardCapRecords64));
            const UINT64 chunkSrcOffset =
                resolvedArg.byteOffset + chunkRecordBase * static_cast<UINT64>(sigMeta.byteStride);
            const UINT64 chunkArgBytes = static_cast<UINT64>(chunkCount) * sigMeta.byteStride;
            UINT64 clampedOffset = 0ull;
            // Never speculatively pre-clamp future records for indirect compute dispatches:
            // compute producers frequently fill sequential slots between adjacent ExecuteIndirect calls.
            if (!runClampPassChunk(
                    chunkSrcOffset,
                    chunkCount,
                    static_cast<UINT>(chunkRecordBase),
                    allowBatchOpen,
                    clampedOffset)) {
                return skipIndirect(IndirectSkipBucket::ClampFail);
            }
            bool mayMutateLiveBatchInputs = false;
            const bool ok = TryRecordTranslatedIndirectCompute(
                nativeCmdSig.Get(),
                chunkCount,
                indirectClampScratch->Arguments(),
                clampedOffset,
                hasCount ? indirectClampScratch->Arguments() : nullptr,
                hasCount ? clampedOffset + chunkArgBytes : 0ull,
                &mayMutateLiveBatchInputs);
            if (!ok) {
                // Binding can record uploads or shadow copies before rejecting a dispatch.
                NotifyIndirectClampBarrierOrWrite(nullptr);
                g_translatedIndirectSkipBreakdown.execFailCompute.fetch_add(1ull, std::memory_order_relaxed);
                return skipIndirect(IndirectSkipBucket::ExecFail);
            }
            traceExecution(chunkCount, clampedOffset);
            GetPhaseProfileCounters().indirectComputeChunks.fetch_add(1ull);
            if (mayMutateLiveBatchInputs && indirectClampScratch->HasOpenLiveBatch() &&
                !indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly()) {
                // Appending would move the next argument/count read before this
                // producer. The compute recorder can emit UAV barriers itself.
                g_translatedIndirectCounters.computeBatchClosedForWrite.fetch_add(1ull, std::memory_order_relaxed);
                NotifyIndirectClampBarrierOrWrite(nullptr);
            }
            remaining -= chunkCount;
            chunkRecordBase += chunkCount;
        }
        g_translatedIndirectCounters.execDispatch.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    // -----------------------------------------------------------------------
    // Path 2: Indirect Graphics / Mesh (DrawInstanced, DrawIndexed, DispatchMesh)
    // -----------------------------------------------------------------------
    const bool isMesh = (kind == pc_compat::IndirectArgumentKind::DispatchMesh);
    const bool isIndexed = (kind == pc_compat::IndirectArgumentKind::DrawIndexed);
    const auto& binding = graphicsRecording.Active();
    if (!graphicsPipelineIdentity || !binding || listType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return skipIndirect(IndirectSkipBucket::GfxNoPso, /*poisonList=*/true);
    }
    const auto target = ResolveDemandedGraphicsPipeline(*this, *binding, true);
    auto* targetPso = target.pipeline;
    auto* targetRoot = target.root;
    const auto* targetPlan = target.plan;
    const bool rectListExpandedByGs = target.rectListExpandedByGs;
    if (!targetPso || !targetRoot || !targetPlan) {
        if (FAILED(target.failure) && target.failure != E_PENDING) {
            RecordFailure("ExecuteIndirectX: demanded graphics PSO unavailable", 0x1E8,
                          _ReturnAddress(), target.failure, maxCount);
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_indNoOv{0ull};
            const UINT64 n = s_indNoOv.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                pc_compat::Trace("[pc_compat][ind-skip] gNoOv #%llu isMesh=%u pso=%p hasTargetPso=%u hasRoot=%u hasPlan=%u",
                    static_cast<unsigned long long>(n), isMesh ? 1u : 0u, binding.get(),
                    targetPso ? 1u : 0u, targetRoot ? 1u : 0u, targetPlan ? 1u : 0u);
            }
        }
        g_translatedGfxNoOverlay.fetch_add(1ull, std::memory_order_relaxed);
        RecordGfxNoOverlayDiag(*binding, graphicsPipelineIdentity, true, static_cast<UINT>(kind));
        return target.failure == E_PENDING
            ? skipIndirect(IndirectSkipBucket::GfxPending, /*poisonList=*/false)
            : skipIndirect(IndirectSkipBucket::GfxNoOverlay, /*poisonList=*/true);
    }
    const auto& plan = *targetPlan;
    if (lastPipelineWasCompute || isMesh != plan.hasMs ||
        FAILED(pipeline_binding::detail::ValidateVtableRecording(stream)) ||
        !binding->titleRoot || binding->titleRoot != lastBoundTitleRoot) {
        return skipIndirect(IndirectSkipBucket::GfxPolicyOrRoot);
    }
    ID3D12DescriptorHeap* boundViewHeap = nullptr;
    ID3D12DescriptorHeap* boundSamplerHeap = nullptr;
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (PrepareTranslatedGraphicsHeaps(
            *this, boundViewHeap, boundSamplerHeap, fallbackSamplerHeap)) {
        return skipIndirect(IndirectSkipBucket::GfxHeap);
    }
    const TranslatedGraphicsCommand synthCmd{
        isMesh ? TranslatedGraphicsOperation::DispatchMesh
               : (isIndexed ? TranslatedGraphicsOperation::DrawIndexed
                            : TranslatedGraphicsOperation::DrawInstanced),
        firstChunkMaxCount, 1u, 0u, 0, 0u
    };
    TranslatedGraphicsReadyState ready{};
    const char* reason = nullptr;
    const bool readyForDraw = PrepareTranslatedGraphicsState(*this, synthCmd, plan, boundViewHeap, ready, &reason);
    if (!readyForDraw) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_gstA{0ull};
            const UINT64 n = s_gstA.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                pc_compat::Trace("[pc_compat][ind-skip] gSt-provider #%llu isMesh=%u reason=%s",
                    static_cast<unsigned long long>(n), isMesh ? 1u : 0u, reason ? reason : "null");
            }
        }
        return skipIndirect(IndirectSkipBucket::GfxState);
    }
    const bool gpuRectList = !isMesh && gfx::IsXboxRectListTopology(topology);
    if (!isMesh && gpuRectList != rectListExpandedByGs) {
        return skipIndirect(IndirectSkipBucket::GfxState);
    }
    const bool cpuQuadList = !isMesh && IsConsoleQuadListTopology(topology);
    if (!isMesh && (ready.topology != topology || topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_gstB{0ull};
            const UINT64 n = s_gstB.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                pc_compat::Trace("[pc_compat][ind-skip] gSt-topo #%llu readyTopo=%u topo=%u",
                    static_cast<unsigned long long>(n), static_cast<UINT>(ready.topology), static_cast<UINT>(topology));
            }
        }
        return skipIndirect(IndirectSkipBucket::GfxState);
    }
    if (cpuQuadList) {
        // Indirect console QUADLIST can only execute directly when no per-vertex VB expansion is needed.
        // Do not reject on stale VBs from earlier draws when the active PSO has no per-vertex input elements.
        if (isIndexed || HasPerVertexInputElements(plan)) {
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_gstC{0ull};
                const UINT64 n = s_gstC.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                    pc_compat::Trace("[pc_compat][ind-skip] gSt-consolePoly #%llu isIdx=%u vbMask=0x%X",
                        static_cast<unsigned long long>(n), isIndexed ? 1u : 0u, vertexBufferStaging.pendingVbValidMask);
                }
            }
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
        static std::atomic<UINT64> s_indConsolePolyOnce{0ull};
        if (pc_compat::TraceEnabled() &&
            s_indConsolePolyOnce.fetch_add(1ull, std::memory_order_relaxed) == 0ull) {
            pc_compat::Trace(
                "[pc_compat][quadlist-svid] indirect SV_VertexID QUADLIST topo=%u pso=%02X%02X%02X%02X",
                static_cast<UINT>(topology),
                static_cast<UINT>(plan.primarySha256[0]), static_cast<UINT>(plan.primarySha256[1]),
                static_cast<UINT>(plan.primarySha256[2]), static_cast<UINT>(plan.primarySha256[3]));
        }
        ready.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
    ID3D12Resource* nativeIbResource = nullptr;
    if (!isMesh) {
        UINT firstVb = 0u;
        UINT vbCount = 0u;
        if (!StageTranslatedVertexBuffers(*this, plan, GetBuiltinProviderScratch().vbViews, firstVb, vbCount)) {
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_gstD{0ull};
                const UINT64 n = s_gstD.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                    pc_compat::Trace("[pc_compat][ind-skip] gSt-vbStage #%llu vbMask=0x%X",
                        static_cast<unsigned long long>(n), vertexBufferStaging.pendingVbValidMask);
                }
            }
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
        ready.firstVertexBufferSlot = firstVb;
        ready.vertexBuffers = vbCount
            ? std::span<const D3D12_VERTEX_BUFFER_VIEW>(GetBuiltinProviderScratch().vbViews.data() + firstVb, vbCount)
            : std::span<const D3D12_VERTEX_BUFFER_VIEW>{};
        if (isIndexed && !StageTranslatedIndexBuffer(*this, ready.indexBuffer, &nativeIbResource)) {
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_gstE{0ull};
                const UINT64 n = s_gstE.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                    pc_compat::Trace("[pc_compat][ind-skip] gSt-ibStage #%llu", static_cast<unsigned long long>(n));
                }
            }
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
    }
    TranslatedResolvers resolvers{
        *this,
        ready,
        nullptr,
        plan
    };
    resolvers.boundViewHeap = boundViewHeap;
    gfx::TranslatedDrawContext ctx{};
    ctx.cmdList = desktop.Get();
    ctx.desktopPso = targetPso;
    ctx.translatedRoot = targetRoot;
    ctx.plan = &plan;
    ctx.constants = &stagedGraphicsRootConstants;
    ctx.tables = translatedGraphicsTables;
    ctx.resolveTableEx = ResolveTableEx;
    ctx.tableContext = &resolvers;
    ctx.resolveRootIndexedTable = ResolveRootIndexedTable;
    ctx.rootIndexedTableContext = &resolvers;
    ctx.rootDescriptors = translatedGraphicsRootDescriptors;
    ctx.resolveRootVa = ResolveRootVa;
    ctx.makeBoundedRootViewEx = &MakeBoundedRootView;
    ctx.rootVaContext = &resolvers;
    ctx.resolveTableViewTitleVa = &ResolveGraphicsTableViewTitleVa;
    ctx.tableViewVaContext = this;
    ctx.refreshBindlessHeapBuffers = &RefreshGraphicsBindlessHeapBuffers;
    ctx.bindlessHeapContext = &resolvers;
    ctx.viewHeap = boundViewHeap;
    ctx.samplerHeap = boundSamplerHeap;
    ctx.fallbackSamplerHeap = fallbackSamplerHeap;
    ctx.heapContentsReady = true;
    ctx.rawViewsBase = ready.rawViewsBase;
    ctx.topology = ready.topology;
    ctx.firstVertexBufferSlot = ready.firstVertexBufferSlot;
    ctx.vertexBuffers = ready.vertexBuffers;
    ctx.indexBuffer = ready.indexBuffer;
    ctx.allowZeroDefaultConstants = true;
    ctx.rectListExpandedByGs = gpuRectList;
    ctx.bvhEmpty =
        !(bvhRaytracingActive && translatedPageDirectory &&
          translatedPageDirectory->HasCompletedBvhBuild());
    if (plan.memory.Required()) {
        ctx.pageDirectory = PrepareGraphicsPageDirectory(*this, boundViewHeap, plan);
    }
    if (ready.strideBuffer) {
        if (!ValidateStrideBufferCached(*this, ready.strideBuffer, ctx.strideBufferVa, ctx.strideBufferBytes)) {
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
    }

    PrepareDynamicTableLeases();
    const size_t retainedBefore = transferResources.size();
    const size_t heapsBefore = boundDescriptorHeaps.size();
    const size_t leasesBefore = dynamicTableLeases.size();
    if (!RetainTranslatedGraphicsBindings(*this, plan, ready.strideBuffer,
                                          boundViewHeap, boundSamplerHeap, fallbackSamplerHeap)) {
        transferResources.resize(retainedBefore);
        boundDescriptorHeaps.resize(heapsBefore);
        dynamicTableLeases.resize(leasesBefore);
        return skipIndirect(IndirectSkipBucket::GfxState);
    }

    // ExecuteIndirect does not retain COM references for a recorded command.
    // Keep the signature alive through the same recording retirement as compute.
    if (!computeRecording.RetainExternalObject(nativeCmdSig.Get())) {
        RecordFailure("ExecuteIndirectX: retain command signature", 0x1E8,
                      _ReturnAddress(), E_OUTOFMEMORY, maxCount);
        return skipIndirect(IndirectSkipBucket::GfxState, /*poisonList=*/true);
    }
    const bool mayWriteIndirectInputs = gfx::MayWriteGraphicsUav(plan);
    // Never speculate across mutable GPU argument buffers. A later title
    // draw can produce the next record through a descriptor table or an
    // alias even if the current shader has no explicit root UAV.
    const bool allowBatchForDraw = allInputsGpuImmutableUpload || !mayWriteIndirectInputs;
    UINT64 remaining = totalRecords64;
    UINT64 chunkRecordBase = 0ull;
    while (remaining > 0ull) {
        if (chunkRecordBase > 0ull) {
            resolvers.umaUavCount = 0u;
            resolvers.aliasTwinWrittenSourceCount = 0u;
            resolvers.cachedTableCount = 0u;
            resolvers.uavShadowSyncCount = 0u;
        }
        const UINT chunkCount = static_cast<UINT>((std::min)(remaining, hardCapRecords64));
        const UINT64 chunkSrcOffset =
            resolvedArg.byteOffset + chunkRecordBase * static_cast<UINT64>(sigMeta.byteStride);
        const UINT64 chunkArgBytes = static_cast<UINT64>(chunkCount) * sigMeta.byteStride;
        UINT64 clampedOffset = 0ull;
        if (!runClampPassChunk(
                chunkSrcOffset,
                chunkCount,
                static_cast<UINT>(chunkRecordBase),
                allowBatchForDraw,
                clampedOffset)) {
            return skipIndirect(IndirectSkipBucket::ClampFail);
        }

        std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2u> postBarriers{};
        UINT barrierCount = BindTranslatedOutputAndRasterState(*this, plan, postBarriers);
        if (nativeIbResource) {
            AppendNativeIndexBufferReadBarrier(
                *this, nativeIbResource, postBarriers.data(), barrierCount,
                static_cast<UINT>(postBarriers.size()));
        }
        resolvers.activePostBarriers = postBarriers.data();
        resolvers.activePostBarrierCount = barrierCount;

        PushRecentOpTrace(
            isMesh ? 5u : 4u,
            plan.primarySha256.data(),
            chunkCount,
            isMesh ? 1u : 0u,
            isIndexed ? 1u : 0u,
            clampedOffset,
            hasCount ? 1u : 0u);

        const bool recorded = gfx::TryRecordTranslatedExecuteIndirect(
            ctx,
            nativeCmdSig.Get(),
            chunkCount,
            indirectClampScratch->Arguments(),
            clampedOffset,
            hasCount ? indirectClampScratch->Arguments() : nullptr,
            hasCount ? clampedOffset + chunkArgBytes : 0ull,
            isMesh,
            isIndexed,
            g_translatedGfxCounters,
            &reason);
        const bool copiedBack = FinishUavShadowPostSyncForDraw(
            desktop.Get(), descriptors.get(), recorded, resolvers);
        EmitMergedPostDrawBarriers(desktop.Get(), recorded, resolvers, postBarriers.data(), barrierCount);
        if (!recorded) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
            GetTranslatedGfxBindFilterCache().InvalidateStreak(this);
            // Keep transferResources intact because runClampPassChunk already recorded GPU work referencing them.
            if (chunkRecordBase == 0ull) {
                boundDescriptorHeaps.resize(heapsBefore);
                dynamicTableLeases.resize(leasesBefore);
            }
            TraceResult(*this, synthCmd, TraceKind::Bridge, reason ? reason : "skip=indirect-bridge-rejected",
                        resolvers.lastTitleHandle, resolvers.lastTitleVa);
            if (isMesh) {
                g_translatedIndirectSkipBreakdown.execFailGfxMesh.fetch_add(1ull, std::memory_order_relaxed);
            } else if (isIndexed) {
                g_translatedIndirectSkipBreakdown.execFailGfxIndexed.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_translatedIndirectSkipBreakdown.execFailGfxDraw.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (resolvers.lastTableResolveHr == E_OUTOFMEMORY) {
                g_translatedIndirectSkipBreakdown.execFailGfxTableOom.fetch_add(1ull, std::memory_order_relaxed);
            }
            return skipIndirect(IndirectSkipBucket::ExecFail);
        }
        traceExecution(chunkCount, clampedOffset);
        if (resolvers.umaUavCount > 0u || copiedBack || mayWriteIndirectInputs ||
            resolvers.recordedUmaUploads) {
            if (indirectClampScratch) {
                indirectClampScratch->CloseLiveBatch();
            }
        }
        MarkCrossFormatAliasSourcesAfterGfxDraw(*this, plan, resolvers);
        remaining -= chunkCount;
        chunkRecordBase += chunkCount;
    }

    CommitResolvedTableLeasesToCache(*this, resolvers);

    activeDesktopGraphicsRoot = targetRoot;
    desktopGraphicsRootClobbered = true;
    GetTranslatedGfxBindFilterCache().MarkStreakCommitted(*this, targetRoot);
    computeRecording.InvalidateDesktopPipeline();
    RecordTranslatedFrameDrawCounters(*this, isMesh);
    if (isMesh) {
        g_translatedIndirectCounters.execDispatchMesh.fetch_add(1ull, std::memory_order_relaxed);
    } else if (isIndexed) {
        g_translatedIndirectCounters.execIndexed.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        g_translatedIndirectCounters.execDraw.fetch_add(1ull, std::memory_order_relaxed);
    }
    return true;
}

} // namespace pc_compat::d3d12_internal
