#include "translated_gfx_internal.h"
#include "../gpu_pass_profiler.h"
#include "../binding/compute_pso_demand.h"
#include "../binding/translated_ia.h"
#include "../cmdlist/cmdlist_core_internal.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../translated/compute_resource_access.h"
#include "../../translated/graphics_resource_access.h"

namespace pc_compat::d3d12_internal {

using namespace translated_gfx_detail;
using namespace translated_ia;

namespace {

namespace gfx = pc_compat::translated_gfx;

constexpr UINT kXboxDispatchXArgType = 0x68u;
constexpr UINT kXboxDispatchMeshXArgType = 0x6Bu;
constexpr UINT kInitialIndirectClampScratchBytes = 256u * 1024u;
constexpr UINT kMaxLiveBatchAutoGrowScratchBytes = 2u * 1024u * 1024u;
constexpr UINT kMaxIndirectClampScratchBytes = 64u * 1024u * 1024u;

struct IndirectClampPassCache {
    std::mutex mutex;
    ID3D12Device* cachedDevice = nullptr;
    std::weak_ptr<pc_compat::ScarlettIndirectClampPass> cachedPass;

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        const std::lock_guard lock(mutex);
        if (cachedDevice == device) {
            cachedDevice = nullptr;
            cachedPass.reset();
        }
    }
};

IndirectClampPassCache& GetIndirectClampPassCache() noexcept
{
    static IndirectClampPassCache s_cache;
    return s_cache;
}

struct TranslatedComputeIndirectSigCache {
    static constexpr UINT kMaxRemappedDescs = 65u;
    static constexpr size_t kMaxCacheEntries = 256u;

    struct Entry {
        ID3D12Device* device = nullptr;
        ComPtr<ID3D12RootSignature> root;
        UINT byteStride = 0u;
        UINT descCount = 0u;
        std::array<D3D12_INDIRECT_ARGUMENT_DESC, kMaxRemappedDescs> descs{};
        ComPtr<ID3D12CommandSignature> cmdSig;
    };

    std::mutex mutex;
    ID3D12Device* cachedDevice = nullptr;
    std::vector<Entry> entries;
    size_t nextEvict = 0u;

    static void ReleaseEntriesOutsideLock(std::vector<Entry>& dropped) noexcept
    {
        if (pc_compat::pool_core::IsProcessShuttingDown()) {
            for (auto& e : dropped) {
                static_cast<void>(e.cmdSig.Detach());
                static_cast<void>(e.root.Detach());
            }
            return;
        }
        dropped.clear();
    }

    ~TranslatedComputeIndirectSigCache() noexcept
    {
        ReleaseEntriesOutsideLock(entries);
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        std::vector<Entry> dropped;
        {
            const std::lock_guard lock(mutex);
            if (cachedDevice == device) {
                dropped.swap(entries);
                cachedDevice = nullptr;
                nextEvict = 0u;
            }
        }
        ReleaseEntriesOutsideLock(dropped);
    }
};

TranslatedComputeIndirectSigCache& GetTranslatedComputeIndirectSigCache() noexcept
{
    static TranslatedComputeIndirectSigCache s_cache;
    return s_cache;
}

std::shared_ptr<pc_compat::ScarlettIndirectClampPass> AcquireDeviceIndirectClampPass(
    ID3D12Device* device) noexcept
try
{
    if (!device) {
        return {};
    }
    auto& cache = GetIndirectClampPassCache();
    const std::lock_guard lock(cache.mutex);
    if (cache.cachedDevice == device) {
        if (auto existing = cache.cachedPass.lock()) {
            return existing;
        }
    }
    auto created = std::make_shared<pc_compat::ScarlettIndirectClampPass>(device);
    created->SetDiagnosticBudgetEnabled(
        sync_diag::ActiveRing() != nullptr || pc_compat::ScarlettIndirectClampPass::MeshProbeEnabled());
    cache.cachedDevice = device;
    cache.cachedPass = created;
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
    bool recordedUmaGpuCopy = false;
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
    bool recordedUmaGpuCopy = false;
    if (list.resourceRegistry) {
        UINT64 refreshTitleVa = resolvedTitleVa;
        if (refreshTitleVa == 0ull) {
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions regOpts{};
            regOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            regOpts.includeProxy = false;
            regOpts.includeNative = false;
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry regEntry{};
            if (list.resourceRegistry->ResolveByNative(native.Get(), regEntry, regOpts) &&
                regEntry.baseAddress != 0ull && effectiveOffset <= regEntry.backingBytes &&
                regEntry.baseAddress <= UINT64_MAX - effectiveOffset) {
                resolvedTitleBaseVa = regEntry.baseAddress;
                refreshTitleVa = regEntry.baseAddress + effectiveOffset;
            }
        }
        if (refreshTitleVa != 0ull) {
            const UINT64 refreshSpan = (std::max)(minRequiredBytes, 65536ull);
            ComPtr<ID3D12Device> devHold;
            const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
                MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                native.Get(), refreshTitleVa, refreshSpan);
            recordedUmaGpuCopy = refreshRes.recordedGpuCopy;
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
    out.recordedUmaGpuCopy = recordedUmaGpuCopy;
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
    UINT64 bindingIdentity = 0ull;
    UINT64 recordingGeneration = 0ull;
    std::array<Entry, kMaxTracked> entries{};
    UINT count = 0u;
    // Cross-recording candidates (opaque pointer keys validated via resourceRegistry->ResolveByNative
    // before dereferencing) so the very first OpenLiveBatch on a new list pre-binds hot buffers.
    std::array<Entry, kMaxTracked> crossListEntries{};
    UINT crossListCount = 0u;

    void EnsureList(const ScarlettCommandList& cur) noexcept
    {
        if (list != &cur ||
            desktop != cur.desktop.Get() ||
            bindingIdentity != cur.bindingIdentity ||
            recordingGeneration != cur.recordingGeneration) {
            if (count > 0u) {
                crossListEntries = entries;
                crossListCount = count;
            }
            list = &cur;
            desktop = cur.desktop.Get();
            bindingIdentity = cur.bindingIdentity;
            recordingGeneration = cur.recordingGeneration;
            count = 0u;
        }
    }

    static void InsertMru(
        std::array<Entry, kMaxTracked>& arr,
        UINT& arrCount,
        ID3D12Resource* res,
        UINT64 baseShift,
        bool isUploadHeap) noexcept
    {
        for (UINT i = 0u; i < arrCount; ++i) {
            if (arr[i].resource == res && arr[i].baseShift == baseShift) {
                arr[i].isUploadHeap = isUploadHeap;
                if (i > 0u) {
                    const Entry hit = arr[i];
                    for (UINT j = i; j > 0u; --j) {
                        arr[j] = arr[j - 1u];
                    }
                    arr[0] = hit;
                }
                return;
            }
        }
        const UINT insertCount = (arrCount < kMaxTracked) ? (arrCount + 1u) : kMaxTracked;
        for (UINT j = insertCount - 1u; j > 0u; --j) {
            arr[j] = arr[j - 1u];
        }
        arr[0] = Entry{res, baseShift, isUploadHeap};
        arrCount = insertCount;
    }

    void Record(const ScarlettCommandList& cur, ID3D12Resource* res, UINT64 baseShift, bool isUploadHeap) noexcept
    {
        if (!res) {
            return;
        }
        EnsureList(cur);
        InsertMru(entries, count, res, baseShift, isUploadHeap);
        InsertMru(crossListEntries, crossListCount, res, baseShift, isUploadHeap);
    }

    UINT CollectCompatibleExtras(
        ScarlettCommandList& cur,
        ID3D12Resource* primaryArg,
        UINT64 primaryArgBaseShift,
        bool hasPrimaryCount,
        ID3D12Resource* primaryCount,
        UINT64 primaryCountBaseShift,
        bool wantUploadOnly,
        UINT maxCrossListPrime,
        pc_compat::ScarlettIndirectClampPass::LiveBatchInputSpec* outSpecs,
        UINT maxSpecs) noexcept
    {
        EnsureList(cur);
        UINT outCount = 0u;
        auto alreadyOut = [&](ID3D12Resource* res, UINT64 shift) noexcept -> bool {
            if ((res == primaryArg && shift == primaryArgBaseShift) ||
                (hasPrimaryCount && res == primaryCount && shift == primaryCountBaseShift)) {
                return true;
            }
            for (UINT k = 0u; k < outCount; ++k) {
                if (outSpecs[k].resource == res && outSpecs[k].baseShift == shift) {
                    return true;
                }
            }
            return false;
        };
        for (UINT i = 0u; i < count && outCount < maxSpecs; ++i) {
            const auto& e = entries[i];
            if (!e.resource || alreadyOut(e.resource, e.baseShift)) {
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
        // Safely prime from prior command-list hot indirect inputs in the same
        // domain (compute vs graphics) by verifying live residency via
        // resourceRegistry->ResolveByNative (opaque key lookup, zero raw deref).
        if (cur.resourceRegistry && crossListCount > 0u && maxCrossListPrime > 0u && outCount < maxSpecs) {
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions regOpts{};
            regOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            regOpts.includeProxy = false;
            regOpts.includeNative = true;
            UINT crossAdded = 0u;
            for (UINT i = 0u; i < crossListCount && outCount < maxSpecs && crossAdded < maxCrossListPrime; ++i) {
                const auto& e = crossListEntries[i];
                if (!e.resource || alreadyOut(e.resource, e.baseShift)) {
                    continue;
                }
                if (wantUploadOnly && !e.isUploadHeap) {
                    continue;
                }
                pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry regEntry{};
                if (!cur.resourceRegistry->ResolveByNative(e.resource, regEntry, regOpts) ||
                    regEntry.native.Get() != e.resource ||
                    regEntry.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                    continue;
                }
                if (cur.computeRecording.UmaPoolStateBeforeCopy(regEntry.native.Get()) != D3D12_RESOURCE_STATE_COMMON) {
                    continue;
                }
                if (!RetainResource(cur, regEntry.native.Get())) {
                    continue;
                }
                outSpecs[outCount++] = pc_compat::ScarlettIndirectClampPass::LiveBatchInputSpec{
                    regEntry.native.Get(), e.baseShift, !e.isUploadHeap};
                ++crossAdded;
            }
        }
        return outCount;
    }
};
// Keep compute and graphics indirect input histories disjoint so compute cull
// dispatches do not pre-bind downstream graphics argument buffers (which they
// themselves write, triggering LiveBatchInputsMayBeWritten self-closes).
thread_local RecentIndirectBatchInputs g_recentComputeIndirectBatchInputs{};
thread_local RecentIndirectBatchInputs g_recentGraphicsIndirectBatchInputs{};

RecentIndirectBatchInputs& GetRecentIndirectBatchInputs(bool isComputeDispatch) noexcept
{
    return isComputeDispatch ? g_recentComputeIndirectBatchInputs : g_recentGraphicsIndirectBatchInputs;
}

// Buffer-only indirect batch epoch. Texture/RT/DS state transitions, post-submit
// CPU completion writes, and unrelated GPU frame markers do not mutate indirect inputs.
UINT64 MakeIndirectBufferBatchEpoch(const ScarlettCommandList& list) noexcept
{
    return list.cpuCopyMutationEpoch ^
        (list.indirectClampBarrierEpoch * 0x2545F4914F6CDD1Dull);
}

pc_compat::ScarlettIndirectClampPass::KnownBufferInfo MakeKnownBufferInfo(
    const ResolvedIndirectBuffer& buf) noexcept
{
    return pc_compat::ScarlettIndirectClampPass::KnownBufferInfo{
        buf.widthBytes,
        buf.gpuVa,
        buf.allowUav,
        buf.isUploadHeap,
        buf.gpuVa != 0ull && buf.widthBytes > 0ull
    };
}

UINT64 SplitRawViewBaseShift(UINT64 offsetBytes, UINT64 spanBytes) noexcept
{
    return (offsetBytes <= (0xFFFFFFFFull - spanBytes)) ? 0ull : (offsetBytes & ~255ull);
}

void RecordRecentIndirectInputs(
    const ScarlettCommandList& list,
    bool isComputeDispatch,
    const ResolvedIndirectBuffer& resolvedArg,
    UINT64 chunkSrcOffset,
    UINT64 clampArgBytes,
    bool hasCount,
    const ResolvedIndirectBuffer& resolvedCount) noexcept
{
    auto& recent = GetRecentIndirectBatchInputs(isComputeDispatch);
    const UINT64 argBaseShift = SplitRawViewBaseShift(chunkSrcOffset, clampArgBytes);
    recent.Record(list, resolvedArg.resource.Get(), argBaseShift, resolvedArg.isUploadHeap);
    if (hasCount && resolvedCount.resource) {
        const UINT64 cntBaseShift = SplitRawViewBaseShift(resolvedCount.byteOffset, 4ull);
        recent.Record(list, resolvedCount.resource.Get(), cntBaseShift, resolvedCount.isUploadHeap);
    }
}

struct PreparedIndirectCommandSignature {
    ComPtr<ID3D12CommandSignature> nativeCmdSig;
    CommandSignatureMeta sigMeta{};
    pc_compat::IndirectArgumentKind kind = pc_compat::IndirectArgumentKind::DrawIndexed;
    UINT payloadOffset = 0u;
    UINT clampBaseFlags = 0u;
    bool xboxMeshX = false;
    bool xboxDispatchX = false;
    bool hasConstantArgs = false;
};

// Remaps a title command signature containing CONSTANT + DISPATCH onto the
// translated compute root signature's flattened user-data constant parameter.
bool PrepareIndirectCommandSignature(
    void* cmdSig,
    PreparedIndirectCommandSignature& out,
    IndirectSkipBucket& outBucket,
    bool& outPoisonList) noexcept
{
    out = {};
    outBucket = IndirectSkipBucket::ClosedOrNull;
    outPoisonList = false;

    out.nativeCmdSig.Attach(TryUnwrapCommandSignatureRawSeh(cmdSig));
    if (!out.nativeCmdSig) {
        outBucket = IndirectSkipBucket::NoNativeSig;
        outPoisonList = true;
        return false;
    }
    if (!LookupCommandSignatureMeta(
            static_cast<UINT64>(reinterpret_cast<UINT_PTR>(out.nativeCmdSig.Get())), out.sigMeta)) {
        outBucket = IndirectSkipBucket::NoSigMeta;
        outPoisonList = true;
        return false;
    }
    // Reject signatures carrying raw untranslated Xbox GPU VAs (VB/IB/CBV/SRV/UAV)
    // or invalid strides. Contiguous 32-bit CONSTANT arguments followed by a compute
    // DISPATCH contain pure values and are remapped onto the translated user-data slot.
    if (out.sigMeta.hasUnsupportedRootArgs ||
        out.sigMeta.byteStride == 0u ||
        (out.sigMeta.byteStride & 3u) != 0u) {
        outBucket = IndirectSkipBucket::RootArgsOrStride;
        return false;
    }
    const bool hasConstantArgs = (out.sigMeta.constantArgCount > 0u);
    if (!hasConstantArgs) {
        if (out.sigMeta.hasRootArgs || out.sigMeta.numArguments != 1u) {
            outBucket = IndirectSkipBucket::RootArgsOrStride;
            return false;
        }
    } else {
        if (out.sigMeta.hasLeadingPadding ||
            out.sigMeta.numArguments != out.sigMeta.constantArgCount + 1u) {
            outBucket = IndirectSkipBucket::RootArgsOrStride;
            return false;
        }
        UINT expectedOff = 0u;
        for (UINT i = 0u; i < out.sigMeta.constantArgCount; ++i) {
            const auto& ca = out.sigMeta.constantArgs[i];
            if (ca.byteOffset != expectedOff || ca.num32BitValuesToSet == 0u) {
                outBucket = IndirectSkipBucket::RootArgsOrStride;
                return false;
            }
            expectedOff += ca.num32BitValuesToSet * static_cast<UINT>(sizeof(UINT32));
        }
        if (expectedOff != out.sigMeta.primaryArgumentByteOffset) {
            outBucket = IndirectSkipBucket::RootArgsOrStride;
            return false;
        }
    }

    out.payloadOffset = out.sigMeta.primaryArgumentByteOffset;
    bool kindKnown = false;
    if (out.sigMeta.isDrawInstanced ||
        out.sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)) {
        out.kind = pc_compat::IndirectArgumentKind::DrawInstanced;
        kindKnown = true;
    } else if (out.sigMeta.hasDrawIndexed ||
               out.sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)) {
        out.kind = pc_compat::IndirectArgumentKind::DrawIndexed;
        if (out.payloadOffset == 0u && out.sigMeta.drawIndexedByteOffset != 0u) {
            out.payloadOffset = out.sigMeta.drawIndexedByteOffset;
        }
        kindKnown = true;
    } else if (out.sigMeta.isDispatch || out.sigMeta.isXboxExtendedDispatch ||
               out.sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)) {
        out.kind = pc_compat::IndirectArgumentKind::Dispatch;
        kindKnown = true;
    } else if (out.sigMeta.isDispatchMesh ||
               out.sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)) {
        out.kind = pc_compat::IndirectArgumentKind::DispatchMesh;
        kindKnown = true;
    }

    using IndirectConversion = pc_compat::ScarlettIndirectClampPass;
    out.xboxMeshX = out.sigMeta.primaryArgumentType == kXboxDispatchMeshXArgType;
    out.xboxDispatchX = out.sigMeta.primaryArgumentType == kXboxDispatchXArgType;
    if (hasConstantArgs && out.kind != pc_compat::IndirectArgumentKind::Dispatch) {
        outBucket = IndirectSkipBucket::RootArgsOrStride;
        return false;
    }
    out.hasConstantArgs = hasConstantArgs;
    out.clampBaseFlags =
        (out.xboxMeshX ? IndirectConversion::kFlagXboxMeshX : 0u) |
        (out.xboxDispatchX ? IndirectConversion::kFlagXboxDispatchX : 0u) |
        (out.hasConstantArgs ? IndirectConversion::kFlagPreservePrefix : 0u);
    const UINT payloadBytes = IndirectConversion::SourcePayloadSizeBytes(out.kind, out.clampBaseFlags);
    if (!kindKnown || payloadBytes == 0u || (out.payloadOffset & 3u) != 0u ||
        out.payloadOffset > out.sigMeta.byteStride ||
        payloadBytes > out.sigMeta.byteStride - out.payloadOffset) {
        outBucket = IndirectSkipBucket::BadKindOrPayload;
        outPoisonList = true;
        return false;
    }
    return true;
}

bool EnsureIndirectClampScratchAndReserve(
    ScarlettCommandList& list,
    UINT requiredBytes,
    UINT64& outClampedOffset,
    bool growOnWrap = false) noexcept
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
        const UINT prevCap = list.indirectClampScratch->CapacityBytes();
        const bool shouldGrowForBatch =
            growOnWrap && prevCap < kMaxLiveBatchAutoGrowScratchBytes;
        if (!shouldGrowForBatch && alignedReq <= prevCap) {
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

struct IndirectClampContext {
    const PreparedIndirectCommandSignature& sig;
    const ResolvedIndirectBuffer& resolvedArg;
    const ResolvedIndirectBuffer& resolvedCount;
    bool hasCount = false;
    bool isComputeDispatch = false;
    bool allInputsGpuImmutableUpload = false;
    UINT64 countBytes = 0ull;
    std::array<UINT, 3> threadGroupSize{1u, 1u, 1u};
};

void TraceIndirectExecution(
    const ScarlettCommandList& list,
    const IndirectClampContext& ctx,
    UINT chunkRecords,
    UINT64 offset,
    bool appendedClamp) noexcept
{
    // A candidate is only useful after native recording succeeds. The
    // diagnostic describes necessary merge conditions, not proof that
    // intervening bindings, memory refreshes and barriers are absent.
    const UINT64 flags = UINT64(ctx.sig.kind) | (ctx.hasCount ? 0x100ull : 0ull) |
        (appendedClamp ? 0x200ull : 0ull) | (UINT64(list.recentOpTotal) << 32);
    sync_diag::Note(sync_diag::IndirectExecution, sync_diag::Ptr(list.desktop.Get()),
        list.recordingGeneration, sync_diag::Ptr(ctx.sig.nativeCmdSig.Get()),
        sync_diag::Ptr(list.indirectClampScratch->Arguments()), offset,
        UINT64(chunkRecords) | (UINT64(ctx.sig.sigMeta.byteStride) << 32), flags);
}

// Convert only requested records. Same-epoch live batching is safe,
// but speculative windows would charge unused records or reuse a
// budget charge across multiple ExecuteIndirect calls.
bool ClampIndirectChunk(
    ScarlettCommandList& list,
    const IndirectClampContext& ctx,
    UINT64 chunkSrcOffset,
    UINT chunkRecords,
    UINT chunkRecordBase,
    bool allowBatchOpen,
    UINT64& outClampedOffset,
    bool& outAppendedClamp) noexcept
{
    using IndirectConversion = pc_compat::ScarlettIndirectClampPass;
    using AppendStatus = IndirectConversion::LiveBatchAppendStatus;

    outClampedOffset = 0ull;
    outAppendedClamp = false;
    // The trace joins resolved input identities to producer candidates
    // and native submission history, without a synchronous GPU readback.
    const bool traceEnabled = sync_diag::ActiveRing() != nullptr;
    if (traceEnabled) {
        const UINT64 packed = UINT64(chunkRecords) | (UINT64(ctx.sig.sigMeta.byteStride) << 32);
        const UINT64 flags = UINT64(ctx.sig.kind) | (ctx.hasCount ? 0x100ull : 0ull);
        sync_diag::Note(sync_diag::IndirectInput, sync_diag::Ptr(list.desktop.Get()),
            list.recordingGeneration, sync_diag::Ptr(ctx.resolvedArg.resource.Get()),
            chunkSrcOffset, packed, flags, list.recentOpTotal);
        if (ctx.hasCount) {
            sync_diag::Note(sync_diag::IndirectInput, sync_diag::Ptr(list.desktop.Get()),
                list.recordingGeneration, sync_diag::Ptr(ctx.resolvedCount.resource.Get()),
                ctx.resolvedCount.byteOffset, chunkRecordBase, flags | 0x200ull, list.recentOpTotal);
        }
    }

    const UINT clampFlags =
        ctx.sig.clampBaseFlags | (ctx.hasCount ? IndirectConversion::kFlagHasCountBuffer : 0u);
    const UINT clampRecords = chunkRecords;
    const UINT effectiveClampStride = ctx.sig.sigMeta.byteStride;
    const UINT64 clampArgBytes = static_cast<UINT64>(clampRecords) * effectiveClampStride;
    const UINT64 clampReqBytes64 = clampArgBytes + ctx.countBytes;
    if (clampReqBytes64 == 0ull ||
        clampReqBytes64 > static_cast<UINT64>(kMaxIndirectClampScratchBytes)) {
        return false;
    }

    // Refresh any argument range beyond the initial 64 KiB refresh performed in
    // ResolveIndirectBufferResource (e.g. multi-chunk arguments).
    if (list.resourceRegistry && ctx.resolvedArg.titleBaseVa != 0ull &&
        chunkSrcOffset <= UINT64_MAX - ctx.resolvedArg.titleBaseVa &&
        (chunkSrcOffset > ctx.resolvedArg.byteOffset || clampArgBytes > 65536ull)) {
        ComPtr<ID3D12Device> devHold;
        const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
            MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
            ctx.resolvedArg.resource.Get(),
            ctx.resolvedArg.titleBaseVa + chunkSrcOffset,
            clampArgBytes);
        if (refreshRes.recordedGpuCopy) {
            list.NotifyIndirectClampBarrierOrWrite(ctx.resolvedArg.resource.Get());
        }
    }
    if (!RetainResource(list, ctx.resolvedArg.resource.Get()) ||
        (ctx.hasCount && !RetainResource(list, ctx.resolvedCount.resource.Get()))) {
        return false;
    }

    IndirectConversion::Options clampOpts{};
    clampOpts.kind = ctx.sig.kind;
    clampOpts.strideBytes = effectiveClampStride;
    clampOpts.payloadOffsetBytes = ctx.sig.payloadOffset;
    clampOpts.maxRecords = clampRecords;
    clampOpts.srcArgsOffsetBytes = chunkSrcOffset;
    clampOpts.dstArgsOffsetBytes = 0ull;
    clampOpts.flags = clampFlags;
    clampOpts.countOffsetBytes = ctx.hasCount ? ctx.resolvedCount.byteOffset : 0ull;
    clampOpts.writeCountToScratch = ctx.hasCount;
    // UPLOAD and GPU_UPLOAD heaps are GENERIC_READ and cannot be UAV write targets.
    clampOpts.syncSourceUavBeforeRead = !ctx.allInputsGpuImmutableUpload;
    clampOpts.countRecordBase = ctx.hasCount ? chunkRecordBase : 0u;
    clampOpts.dispatchFlags = ctx.sig.sigMeta.staticDispatchFlags;
    clampOpts.threadGroupSize = ctx.threadGroupSize;
    clampOpts.knownSource = MakeKnownBufferInfo(ctx.resolvedArg);
    if (ctx.hasCount) {
        clampOpts.knownCount = MakeKnownBufferInfo(ctx.resolvedCount);
    }
    if (traceEnabled && clampRecords == 1u && !ctx.hasCount &&
        ctx.sig.kind == pc_compat::IndirectArgumentKind::DispatchMesh && IndirectConversion::MeshProbeEnabled() &&
        (!list.indirectClampScratch || list.indirectClampScratch->RecordingGeneration() != list.recordingGeneration ||
         !list.indirectClampScratch->HasMeshProbe())) {
        static std::atomic_uint64_t probeSequence{0u};
        if ((probeSequence.fetch_add(1u, std::memory_order_relaxed) & 31u) == 0u) {
            clampOpts.flags |= IndirectConversion::kFlagMeshProbe;
            const UINT64 titleBase = ctx.resolvedArg.titleBaseVa;
            const UINT64 payloadOffset = chunkSrcOffset + ctx.sig.payloadOffset;
            const UINT64 titleVa = titleBase && payloadOffset <= UINT64_MAX - titleBase
                ? titleBase + payloadOffset : 0u;
            sync_diag::Note(sync_diag::IndirectMeshProbe, sync_diag::Ptr(list.desktop.Get()),
                list.recordingGeneration, sync_diag::Ptr(ctx.resolvedArg.resource.Get()),
                payloadOffset, titleVa, list.recentOpTotal);
        }
    }

    std::array<ID3D12Resource*, pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables> clampRestore{};
    UINT clampRestoreCount = 0u;
    if (list.computeRecording.UmaPoolStateBeforeCopy(ctx.resolvedArg.resource.Get()) != D3D12_RESOURCE_STATE_COMMON) {
        clampRestore[clampRestoreCount++] = ctx.resolvedArg.resource.Get();
    }
    if (ctx.hasCount &&
        ctx.resolvedCount.resource.Get() != ctx.resolvedArg.resource.Get() &&
        list.computeRecording.UmaPoolStateBeforeCopy(ctx.resolvedCount.resource.Get()) != D3D12_RESOURCE_STATE_COMMON) {
        clampRestore[clampRestoreCount++] = ctx.resolvedCount.resource.Get();
    }

    // Any valid indirect workload (including graphics/compute writers) may append
    // as the final consumer of an already-open batch; allowBatchOpen gates only
    // opening a new batch so self-closing writers avoid wasted table setup.
    const bool canAppendToLiveBatch =
        clampRecords > 0u &&
        clampRecords <= IndirectConversion::kMaxBatchTotalRecords;
    const bool canOpenLiveBatch = canAppendToLiveBatch && allowBatchOpen;
    const UINT32 ownerTid = static_cast<UINT32>(GetCurrentThreadId());
    const UINT64 batchEpoch = MakeIndirectBufferBatchEpoch(list);
    // UPLOAD and GPU_UPLOAD buffers are GENERIC_READ. CPU copies advance cpuCopyMutationEpoch.
    const UINT64 uploadEpoch = list.cpuCopyMutationEpoch;
    auto appendStatus = AppendStatus::InvalidOrFull;
    const bool hadOpenBatch = list.indirectClampScratch && list.indirectClampScratch->HasOpenLiveBatch();

    // Fast path: append to an already-open live batch in the exact same write/barrier
    // epoch with zero additional GPU dispatches or resource barriers.
    bool batchOverflowedScratch = false;
    if (canAppendToLiveBatch &&
        clampRestoreCount == 0u &&
        list.indirectClampPass &&
        hadOpenBatch) {
        const bool openIsGpuImmutable = list.indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly();
        // UPLOAD-only open batches survive mutable-buffer barriers under uploadEpoch and
        // can only accept GPU-immutable UPLOAD jobs; mutable batches run under batchEpoch
        // and safely accept both graphics and compute jobs referencing bound input streams.
        const bool compatibleMutability = !openIsGpuImmutable || ctx.allInputsGpuImmutableUpload;
        const UINT64 appendEpoch = openIsGpuImmutable ? uploadEpoch : batchEpoch;
        const UINT reqBytes = static_cast<UINT>(clampReqBytes64);
        const UINT usedBytes = list.indirectClampScratch->UsedBytes();
        const UINT capBytes = list.indirectClampScratch->CapacityBytes();
        if (compatibleMutability && reqBytes <= capBytes && usedBytes <= (capBytes - reqBytes)) {
            IndirectConversion::BatchJob appendJob{};
            appendJob.source = ctx.resolvedArg.resource.Get();
            appendJob.count = ctx.hasCount ? ctx.resolvedCount.resource.Get() : nullptr;
            appendJob.options = clampOpts;
            appendJob.options.dstArgsOffsetBytes = static_cast<UINT64>(usedBytes);
            appendStatus = list.indirectClampScratch->CheckLiveBatchAppend(
                appendEpoch, list.recordingGeneration, ownerTid, appendJob);
            if (appendStatus == AppendStatus::Ready) {
                ID3D12Resource* const jobTableRes = list.indirectClampScratch->BatchJobTable();
                if (RetainIndirectClampScratch(list, *list.indirectClampPass, *list.indirectClampScratch) &&
                    RetainIndirectClampJobTable(list, *list.indirectClampScratch, jobTableRes)) {
                    UINT64 reservedOffset = 0ull;
                    if (list.indirectClampScratch->TryReserveRange(reqBytes, reservedOffset)) {
                        appendJob.options.dstArgsOffsetBytes = reservedOffset;
                        if (SUCCEEDED(list.indirectClampPass->AppendLiveBatchJob(
                                *list.indirectClampScratch,
                                appendEpoch,
                                list.recordingGeneration,
                                ownerTid,
                                appendJob))) {
                            outClampedOffset = reservedOffset;
                            outAppendedClamp = true;
                            RecordRecentIndirectInputs(
                                list, ctx.isComputeDispatch, ctx.resolvedArg, chunkSrcOffset, clampArgBytes,
                                ctx.hasCount, ctx.resolvedCount);
                            g_translatedIndirectCounters.batchAppends.fetch_add(
                                1ull, std::memory_order_relaxed);
                            if (ctx.isComputeDispatch) {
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
        } else if (reqBytes <= capBytes && usedBytes > (capBytes - reqBytes)) {
            batchOverflowedScratch = true;
        }
        list.indirectClampScratch->CloseLiveBatch();
    } else if (hadOpenBatch) {
        list.indirectClampScratch->CloseLiveBatch();
    }
    if (ctx.isComputeDispatch) {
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

    if (!EnsureIndirectClampScratchAndReserve(
            list, static_cast<UINT>(clampReqBytes64), outClampedOffset, batchOverflowedScratch)) {
        return false;
    }
    clampOpts.dstArgsOffsetBytes = outClampedOffset;
    if (clampRestoreCount > 0u) {
        list.computeRecording.RestoreTranslatedUmaPoolBarriers(list.desktop.Get(), clampRestore, clampRestoreCount);
    }

    if (canOpenLiveBatch) {
        ID3D12Resource* jobTableRes = nullptr;
        if (SUCCEEDED(list.indirectClampPass->PrepareLiveBatchTable(*list.indirectClampScratch, jobTableRes)) &&
            RetainIndirectClampJobTable(list, *list.indirectClampScratch, jobTableRes)) {
            IndirectConversion::BatchJob firstJob{};
            firstJob.source = ctx.resolvedArg.resource.Get();
            firstJob.count = ctx.hasCount ? ctx.resolvedCount.resource.Get() : nullptr;
            firstJob.options = clampOpts;
            const UINT64 primaryArgShift = SplitRawViewBaseShift(chunkSrcOffset, clampArgBytes);
            const UINT64 primaryCountShift =
                ctx.hasCount ? SplitRawViewBaseShift(ctx.resolvedCount.byteOffset, 4ull) : 0ull;
            std::array<IndirectConversion::LiveBatchInputSpec, IndirectConversion::kMaxBatchInputBuffers> extraInputs{};
            const UINT maxCrossListPrime = ctx.isComputeDispatch ? 4u : 8u;
            const UINT extraInputCount = GetRecentIndirectBatchInputs(ctx.isComputeDispatch).CollectCompatibleExtras(
                list,
                firstJob.source,
                primaryArgShift,
                ctx.hasCount,
                firstJob.count,
                primaryCountShift,
                ctx.allInputsGpuImmutableUpload,
                maxCrossListPrime,
                extraInputs.data(),
                static_cast<UINT>(extraInputs.size()));
            const UINT64 openEpoch = ctx.allInputsGpuImmutableUpload ? uploadEpoch : batchEpoch;
            pc_compat::gpu_pass_profiler::NoteScope(
                list.gpuPassProfileLease.Get(), list.desktop.Get(),
                pc_compat::gpu_pass_profiler::PassKind::IndirectClampBatch);
            const HRESULT openHr = list.indirectClampPass->OpenLiveBatch(
                list.desktop.Get(),
                *list.indirectClampScratch,
                openEpoch,
                list.recordingGeneration,
                ownerTid,
                extraInputCount > 0u ? extraInputs.data() : nullptr,
                extraInputCount,
                firstJob);
            if (SUCCEEDED(openHr)) {
                RecordRecentIndirectInputs(
                    list, ctx.isComputeDispatch, ctx.resolvedArg, chunkSrcOffset, clampArgBytes,
                    ctx.hasCount, ctx.resolvedCount);
                list.computeRecording.InvalidateDesktopPipeline();
                g_translatedIndirectCounters.batchOpens.fetch_add(1ull, std::memory_order_relaxed);
                if (ctx.isComputeDispatch) {
                    g_translatedIndirectCounters.computeBatchOpens.fetch_add(
                        1ull, std::memory_order_relaxed);
                }
                return true;
            }
        }
    }

    pc_compat::gpu_pass_profiler::NoteScope(
        list.gpuPassProfileLease.Get(), list.desktop.Get(),
        pc_compat::gpu_pass_profiler::PassKind::IndirectClampSingle);
    const HRESULT clampHr = list.indirectClampPass->Record(
        list.desktop.Get(),
        *list.indirectClampScratch,
        ctx.resolvedArg.resource.Get(),
        ctx.hasCount ? ctx.resolvedCount.resource.Get() : nullptr,
        clampOpts);
    list.computeRecording.InvalidateDesktopPipeline();
    if (SUCCEEDED(clampHr)) {
        g_translatedIndirectCounters.singleClamps.fetch_add(1ull, std::memory_order_relaxed);
        if (clampRecords == 1u) {
            g_translatedIndirectCounters.singleFastClamps.fetch_add(
                1ull, std::memory_order_relaxed);
        }
        RecordRecentIndirectInputs(
            list, ctx.isComputeDispatch, ctx.resolvedArg, chunkSrcOffset, clampArgBytes,
            ctx.hasCount, ctx.resolvedCount);
    }
    return SUCCEEDED(clampHr);
}

template <typename ExecuteChunkFn>
bool ExecuteClampedIndirectChunks(
    ScarlettCommandList& list,
    const IndirectClampContext& clampCtx,
    UINT64 totalRecords64,
    UINT64 hardCapRecords64,
    bool allowBatchOpen,
    ExecuteChunkFn&& executeChunk,
    IndirectSkipBucket& outFailureBucket) noexcept
{
    UINT64 remaining = totalRecords64;
    UINT64 chunkRecordBase = 0ull;
    while (remaining > 0ull) {
        // A previous compute chunk may have deferred its post-dispatch UAV barriers.
        cmdlist_core_detail::FlushPendingBarriersIfAny(&list);
        const UINT chunkCount = static_cast<UINT>((std::min)(remaining, hardCapRecords64));
        const UINT64 chunkSrcOffset =
            clampCtx.resolvedArg.byteOffset +
            chunkRecordBase * static_cast<UINT64>(clampCtx.sig.sigMeta.byteStride);
        const UINT64 chunkArgBytes = static_cast<UINT64>(chunkCount) * clampCtx.sig.sigMeta.byteStride;
        UINT64 clampedOffset = 0ull;
        bool appendedClamp = false;
        if (!ClampIndirectChunk(
                list,
                clampCtx,
                chunkSrcOffset,
                chunkCount,
                static_cast<UINT>(chunkRecordBase),
                allowBatchOpen,
                clampedOffset,
                appendedClamp)) {
            outFailureBucket = IndirectSkipBucket::ClampFail;
            return false;
        }
        if (!executeChunk(chunkCount, chunkRecordBase, chunkArgBytes, clampedOffset, appendedClamp, outFailureBucket)) {
            return false;
        }
        remaining -= chunkCount;
        chunkRecordBase += chunkCount;
    }
    return true;
}

} // namespace

namespace translated_gfx_detail {

bool ResolveTranslatedComputeIndirectCommandSignature(
    ID3D12Device* device,
    ID3D12RootSignature* translatedRoot,
    const pc_compat::translated_shader_cache::TranslatedStagePlan& csPlan,
    const CommandSignatureMeta& sigMeta,
    ComPtr<ID3D12CommandSignature>& outCmdSig) noexcept
try
{
    outCmdSig.Reset();
    if (!device || !translatedRoot ||
        csPlan.desktopUserDataParamIndex == UINT_MAX ||
        csPlan.userDataDwords == 0u ||
        sigMeta.constantArgCount == 0u ||
        sigMeta.constantArgCount > CommandSignatureMeta::kMaxConstantArgs) {
        return false;
    }

    constexpr UINT kMaxRemappedDescs = TranslatedComputeIndirectSigCache::kMaxRemappedDescs;
    std::array<D3D12_INDIRECT_ARGUMENT_DESC, kMaxRemappedDescs> descs{};
    UINT descCount = 0u;
    for (UINT ci = 0u; ci < sigMeta.constantArgCount; ++ci) {
        const auto& c = sigMeta.constantArgs[ci];
        using Constants = pc_compat::scarlett_compute::StagedRootConstants;
        if (c.rootParameterIndex >= Constants::kMaxParams ||
            c.destOffsetIn32BitValues > Constants::kMaxDwordsPerParam ||
            c.num32BitValuesToSet == 0u ||
            c.num32BitValuesToSet > Constants::kMaxDwordsPerParam - c.destOffsetIn32BitValues) {
            return false;
        }
        for (UINT d = 0u; d < c.num32BitValuesToSet; ++d) {
            const UINT titleSlot = c.rootParameterIndex;
            const UINT titleDword = c.destOffsetIn32BitValues + d;
            UINT matchCount = 0u;
            UINT targetUdIndex = UINT_MAX;
            for (const auto& u : csPlan.userData) {
                if (u.rootKind == pc_compat::translated_shader_cache::kRootKindConstants &&
                    u.slot == titleSlot && u.dword == titleDword) {
                    targetUdIndex = u.index;
                    ++matchCount;
                }
            }
            if (matchCount != 1u || targetUdIndex >= csPlan.userDataDwords) {
                return false;
            }
            if (descCount > 0u &&
                descs[descCount - 1u].Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT &&
                descs[descCount - 1u].Constant.RootParameterIndex == csPlan.desktopUserDataParamIndex &&
                descs[descCount - 1u].Constant.DestOffsetIn32BitValues +
                    descs[descCount - 1u].Constant.Num32BitValuesToSet == targetUdIndex) {
                ++descs[descCount - 1u].Constant.Num32BitValuesToSet;
            } else {
                if (descCount + 1u >= kMaxRemappedDescs) {
                    return false;
                }
                D3D12_INDIRECT_ARGUMENT_DESC arg{};
                arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
                arg.Constant.RootParameterIndex = csPlan.desktopUserDataParamIndex;
                arg.Constant.DestOffsetIn32BitValues = targetUdIndex;
                arg.Constant.Num32BitValuesToSet = 1u;
                descs[descCount++] = arg;
            }
        }
    }
    D3D12_INDIRECT_ARGUMENT_DESC dispatchArg{};
    dispatchArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    descs[descCount++] = dispatchArg;

    auto& sigCache = GetTranslatedComputeIndirectSigCache();
    std::vector<TranslatedComputeIndirectSigCache::Entry> staleDeviceEntries;
    bool hit = false;
    {
        const std::lock_guard lock(sigCache.mutex);
        if (sigCache.cachedDevice != device) {
            staleDeviceEntries.swap(sigCache.entries);
            sigCache.nextEvict = 0u;
            sigCache.cachedDevice = device;
        }
        for (const auto& e : sigCache.entries) {
            if (e.root.Get() == translatedRoot &&
                e.byteStride == sigMeta.byteStride &&
                e.descCount == descCount &&
                std::memcmp(e.descs.data(), descs.data(),
                            static_cast<size_t>(descCount) * sizeof(D3D12_INDIRECT_ARGUMENT_DESC)) == 0) {
                outCmdSig = e.cmdSig;
                hit = (outCmdSig != nullptr);
                break;
            }
        }
    }
    if (!staleDeviceEntries.empty()) {
        TranslatedComputeIndirectSigCache::ReleaseEntriesOutsideLock(staleDeviceEntries);
    }
    if (hit) {
        return true;
    }

    D3D12_COMMAND_SIGNATURE_DESC nativeDesc{};
    nativeDesc.ByteStride = sigMeta.byteStride;
    nativeDesc.NumArgumentDescs = descCount;
    nativeDesc.pArgumentDescs = descs.data();
    ComPtr<ID3D12CommandSignature> created;
    if (FAILED(device->CreateCommandSignature(
            &nativeDesc, translatedRoot, IID_PPV_ARGS(created.GetAddressOf()))) ||
        !created) {
        return false;
    }
    std::vector<TranslatedComputeIndirectSigCache::Entry> evictedEntries;
    {
        const std::lock_guard lock(sigCache.mutex);
        if (sigCache.cachedDevice == device) {
            TranslatedComputeIndirectSigCache::Entry entry{};
            entry.device = device;
            entry.root = translatedRoot;
            entry.byteStride = sigMeta.byteStride;
            entry.descCount = descCount;
            std::memcpy(entry.descs.data(), descs.data(),
                        static_cast<size_t>(descCount) * sizeof(D3D12_INDIRECT_ARGUMENT_DESC));
            entry.cmdSig = created;
            if (sigCache.entries.size() < TranslatedComputeIndirectSigCache::kMaxCacheEntries) {
                sigCache.entries.push_back(std::move(entry));
            } else {
                evictedEntries.push_back(std::move(sigCache.entries[sigCache.nextEvict]));
                sigCache.entries[sigCache.nextEvict] = std::move(entry);
                sigCache.nextEvict =
                    (sigCache.nextEvict + 1u) % TranslatedComputeIndirectSigCache::kMaxCacheEntries;
            }
        }
    }
    if (!evictedEntries.empty()) {
        TranslatedComputeIndirectSigCache::ReleaseEntriesOutsideLock(evictedEntries);
    }
    outCmdSig = std::move(created);
    return true;
}
catch (...) {
    outCmdSig.Reset();
    return false;
}

void ReleaseTranslatedIndirectCachesForDevice(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    GetTranslatedComputeIndirectSigCache().ReleaseForDevice(device);
    GetIndirectClampPassCache().ReleaseForDevice(device);
}

} // namespace translated_gfx_detail

void ScarlettCommandList::FinalizeTranslatedIndirectScratch() noexcept
{
    if (desktop && !closed) {
        RestoreTextureStates();
    }
    if (desktop) {
        pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().OnCommandListClosing(
            desktop.Get(), recordingGeneration);
    }
    if (!desktop || closed || !indirectClampPass || !indirectClampScratch ||
        !indirectClampScratch->IsValid()) {
        return;
    }
    if (indirectClampScratch->NeedsFinalizeToCommon()) {
        static std::atomic_uint64_t probeSequence{0u};
        const bool sampleBudget = sync_diag::ActiveRing() && (indirectClampScratch->HasMeshProbe() ||
            (probeSequence.fetch_add(1u, std::memory_order_relaxed) & 31u) == 0u);
        ComPtr<ID3D12Resource> probe;
        if (sampleBudget) {
            probe = indirectClampPass->CreateBudgetProbe();
            if (probe && !computeRecording.RetainExternalObject(probe.Get())) {
                probe.Reset();
            }
        }
        indirectClampPass->FinalizeListToCommon(desktop.Get(), *indirectClampScratch, probe.Get());
    }
}

bool ScarlettCommandList::TryRecordTranslatedExecuteIndirect(
    void* cmdSig, UINT maxCount, void* argBuffer, UINT64 argOffset,
    void* countBuffer, UINT64 countOffset) noexcept
{
    GetPhaseProfileCounters().indirectRecordingAttempts.fetch_add(1ull);
    const auto skipIndirect = [&](IndirectSkipBucket bucket, bool poisonList = false) noexcept -> bool {
        if (desktop) {
            RestoreTextureStates();
        }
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
    PreparedIndirectCommandSignature preparedSig{};
    IndirectSkipBucket sigFailBucket = IndirectSkipBucket::ClosedOrNull;
    bool sigPoisonList = false;
    if (!PrepareIndirectCommandSignature(cmdSig, preparedSig, sigFailBucket, sigPoisonList)) {
        return skipIndirect(sigFailBucket, sigPoisonList);
    }
    const auto& sigMeta = preparedSig.sigMeta;
    const auto kind = preparedSig.kind;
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
    if (resolvedArg.recordedUmaGpuCopy) {
        NotifyIndirectClampBarrierOrWrite(resolvedArg.resource.Get());
    }
    if (resolvedCount.recordedUmaGpuCopy) {
        NotifyIndirectClampBarrierOrWrite(resolvedCount.resource.Get());
    }

    const D3D12_COMMAND_LIST_TYPE listType = desktop->GetType();
    const bool isComputeDispatch = kind == pc_compat::IndirectArgumentKind::Dispatch;
    const bool allInputsGpuImmutableUpload =
        resolvedArg.isUploadHeap && (!hasCount || resolvedCount.isUploadHeap);

    IndirectClampContext clampCtx{
        preparedSig,
        resolvedArg,
        resolvedCount,
        hasCount,
        isComputeDispatch,
        allInputsGpuImmutableUpload,
        countBytes,
        {1u, 1u, 1u}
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
                } else if (attemptedLazyResolve &&
                           (lazyResolveHr == E_PENDING || lazyResolveHr == HRESULT_FROM_WIN32(ERROR_TIMEOUT))) {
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
            const bool pendingOrTimedOut =
                (lazyResolveHr == E_PENDING || lazyResolveHr == HRESULT_FROM_WIN32(ERROR_TIMEOUT)) &&
                activeComputePso && activeComputePso->pendingTranslation;
            if (pendingOrTimedOut) {
                UINT64 sha = 0;
                std::memcpy(&sha, activeComputePso->shaderHash.data(), sizeof(sha));
                sync_diag::Note(sync_diag::PendingComputeWork, sync_diag::Ptr(desktop.Get()),
                    recordingGeneration, sync_diag::Ptr(curTitlePso), sha, maxCount, 0, 0);
                RecordFailure("ExecuteIndirectX: demanded compute PSO timed out", 0x1E8, _ReturnAddress(),
                    (lazyResolveHr == E_PENDING) ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : lazyResolveHr,
                    maxCount);
                return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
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
        if (preparedSig.xboxDispatchX ||
            (sigMeta.staticDispatchFlags & pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions) != 0u) {
            clampCtx.threadGroupSize = pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(
                *activeComputePso->translatedPlan);
            if (clampCtx.threadGroupSize[0] == 0u || clampCtx.threadGroupSize[1] == 0u ||
                clampCtx.threadGroupSize[2] == 0u) {
                RecordFailure("ExecuteIndirectX: missing compute thread group dimensions", 0x1E8,
                              _ReturnAddress(), E_NOTIMPL, maxCount);
                return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
            }
        }
        ID3D12CommandSignature* effectiveComputeCmdSig = preparedSig.nativeCmdSig.Get();
        ComPtr<ID3D12CommandSignature> translatedComputeCmdSig;
        if (preparedSig.hasConstantArgs) {
            ComPtr<ID3D12Device> devHold;
            ID3D12Device* dev = ResolveDesktopDevice(*this, devHold);
            if (!ResolveTranslatedComputeIndirectCommandSignature(
                    dev,
                    activeComputePso->translatedRoot.Get(),
                    activeComputePso->translatedPlan->cs,
                    sigMeta,
                    translatedComputeCmdSig)) {
                return skipIndirect(IndirectSkipBucket::RootArgsOrStride);
            }
            effectiveComputeCmdSig = translatedComputeCmdSig.Get();
        }
        // ExecuteIndirect does not retain COM references for a recorded command.
        if (!computeRecording.RetainExternalObject(effectiveComputeCmdSig)) {
            RecordFailure("ExecuteIndirectX: retain command signature", 0x1E8,
                          _ReturnAddress(), E_OUTOFMEMORY, maxCount);
            return skipIndirect(IndirectSkipBucket::ExecFail, /*poisonList=*/true);
        }
        if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            // Emit any real output transitions before the clamp epoch is captured.
            RestoreTextureStates();
        }
        // Opaque compute writers (SLOT_MEMORY, direct heap, unparsed PSV0, etc.)
        // always close a mutable batch after dispatch, so avoid opening a doomed
        // mutable batch while still allowing them to append as the final consumer.
        const auto& computePlan = *activeComputePso->translatedPlan;
        const auto computeAccess = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(
            computePlan, computePlan.cs.psv0);
        const bool allowBatchOpen = allInputsGpuImmutableUpload || !computeAccess.opaqueBufferUavAccess;
        // Safe live-batching for consecutive compute indirect dispatches sharing the same
        // write/barrier epoch: barriers, copies, clears, UMA buffer copies to a tracked
        // source, direct producer dispatches, and UAV writes targeting a tracked source
        // automatically close the live batch and advance indirectClampBarrierEpoch.
        IndirectSkipBucket computeFailBucket = IndirectSkipBucket::ExecFail;
        const bool computeOk = ExecuteClampedIndirectChunks(
            *this,
            clampCtx,
            totalRecords64,
            hardCapRecords64,
            allowBatchOpen,
            [&](UINT chunkCount, UINT64 /*chunkRecordBase*/, UINT64 chunkArgBytes,
                UINT64 clampedOffset, bool appendedClamp, IndirectSkipBucket& failBucket) noexcept -> bool {
                bool mayMutateLiveBatchInputs = false;
                const bool ok = TryRecordTranslatedIndirectCompute(
                    effectiveComputeCmdSig,
                    chunkCount,
                    indirectClampScratch->Arguments(),
                    clampedOffset,
                    hasCount ? indirectClampScratch->Arguments() : nullptr,
                    hasCount ? clampedOffset + chunkArgBytes : 0ull,
                    &mayMutateLiveBatchInputs,
                    preparedSig.hasConstantArgs);
                if (!ok) {
                    // Binding can record uploads or shadow copies before rejecting a dispatch.
                    NotifyIndirectClampBarrierOrWrite(nullptr);
                    g_translatedIndirectSkipBreakdown.execFailCompute.fetch_add(1ull, std::memory_order_relaxed);
                    failBucket = IndirectSkipBucket::ExecFail;
                    return false;
                }
                TraceIndirectExecution(*this, clampCtx, chunkCount, clampedOffset, appendedClamp);
                GetPhaseProfileCounters().indirectComputeChunks.fetch_add(1ull);
                if (mayMutateLiveBatchInputs && indirectClampScratch->HasOpenLiveBatch() &&
                    !indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly()) {
                    // Appending would move the next argument/count read before this
                    // producer. The compute recorder can emit UAV barriers itself.
                    g_translatedIndirectCounters.computeBatchClosedForWrite.fetch_add(1ull, std::memory_order_relaxed);
                    NotifyIndirectClampBarrierOrWrite(nullptr);
                }
                return true;
            },
            computeFailBucket);
        if (!computeOk) {
            return skipIndirect(computeFailBucket);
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
        if (FAILED(target.failure)) {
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
        const bool timedOut = target.failure == HRESULT_FROM_WIN32(ERROR_TIMEOUT) ||
            target.failure == E_PENDING;
        return skipIndirect(timedOut ? IndirectSkipBucket::GfxPending : IndirectSkipBucket::GfxNoOverlay,
                            /*poisonList=*/true);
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
    resolvers.isIndirect = true;
    gfx::TranslatedDrawContext ctx{};
    RetainedDrawBindingsMark retainMark{};
    if (PrepareTranslatedDrawContextAndRetain(
            *this, resolvers, ready, plan, targetPso, targetRoot,
            boundViewHeap, boundSamplerHeap, fallbackSamplerHeap, gpuRectList,
            ctx, retainMark) != PreparedDrawContextStatus::Ok) {
        return skipIndirect(IndirectSkipBucket::GfxState);
    }

    // ExecuteIndirect does not retain COM references for a recorded command.
    // Keep the signature alive through the same recording retirement as compute.
    if (!computeRecording.RetainExternalObject(preparedSig.nativeCmdSig.Get())) {
        RecordFailure("ExecuteIndirectX: retain command signature", 0x1E8,
                      _ReturnAddress(), E_OUTOFMEMORY, maxCount);
        return skipIndirect(IndirectSkipBucket::GfxState, /*poisonList=*/true);
    }
    // Declared writers can keep a mutable batch open when the resolved
    // bindings prove their targets are disjoint from the clamp inputs.
    const bool allowBatchForDraw = allInputsGpuImmutableUpload || !gfx::HasOpaqueGraphicsBufferUavAccess(plan);
    IndirectSkipBucket gfxFailBucket = IndirectSkipBucket::ExecFail;
    const bool gfxOk = ExecuteClampedIndirectChunks(
        *this,
        clampCtx,
        totalRecords64,
        hardCapRecords64,
        allowBatchForDraw,
        [&](UINT chunkCount, UINT64 chunkRecordBase, UINT64 chunkArgBytes,
            UINT64 clampedOffset, bool appendedClamp, IndirectSkipBucket& failBucket) noexcept -> bool {
            if (chunkRecordBase > 0ull) {
                resolvers.umaUavCount = 0u;
                resolvers.aliasTwinWrittenSourceCount = 0u;
                resolvers.cachedTableCount = 0u;
                resolvers.uavShadowSyncCount = 0u;
                resolvers.incompleteTableAccess = false;
            }

            std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2u> postBarriers{};
            UINT barrierCount = 0u;
            BindTranslatedOutputAndRasterState(*this, plan);
            if (FAILED(recordingStatus)) {
                failBucket = IndirectSkipBucket::GfxState;
                return false;
            }
            if (nativeIbResource) {
                AppendNativeIndexBufferReadBarrier(
                    *this, nativeIbResource, postBarriers.data(), barrierCount,
                    static_cast<UINT>(postBarriers.size()));
            }

            PushRecentOpTrace(
                isMesh ? 5u : 4u,
                plan.primarySha256.data(),
                chunkCount,
                isMesh ? 1u : 0u,
                isIndexed ? 1u : 0u,
                clampedOffset,
                hasCount ? 1u : 0u);

            pc_compat::gpu_pass_profiler::NoteScope(
                gpuPassProfileLease.Get(), desktop.Get(),
                isMesh ? pc_compat::gpu_pass_profiler::PassKind::GfxMeshSha
                       : pc_compat::gpu_pass_profiler::PassKind::GfxDrawSha,
                pc_compat::gpu_pass_profiler::ShaPrefix64(plan.primarySha256.data()));
            const bool recorded = gfx::TryRecordTranslatedExecuteIndirect(
                ctx,
                preparedSig.nativeCmdSig.Get(),
                chunkCount,
                indirectClampScratch->Arguments(),
                clampedOffset,
                hasCount ? indirectClampScratch->Arguments() : nullptr,
                hasCount ? clampedOffset + chunkArgBytes : 0ull,
                isMesh,
                isIndexed,
                g_translatedIndirectGfxCounters,
                &reason);
            (void)FinishUavShadowPostSyncForDraw(desktop.Get(), descriptors.get(), recorded, resolvers);
            EmitMergedPostDrawBarriers(desktop.Get(), recorded, resolvers, postBarriers.data(), barrierCount);
            if (!recorded) {
                NotifyIndirectClampBarrierOrWrite(nullptr);
                RestoreTextureStates();
                // Keep transferResources intact because ClampIndirectChunk already recorded GPU work referencing them.
                if (chunkRecordBase == 0ull) {
                    boundDescriptorHeaps.resize(retainMark.heapsBefore);
                    dynamicTableLeases.resize(retainMark.leasesBefore);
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
                failBucket = IndirectSkipBucket::ExecFail;
                return false;
            }
            NoteTranslatedGraphicsDecayEffects(
                plan,
                gfx::MayWriteGraphicsUav(plan),
                resolvers.recordedUmaUploads,
                resolvers.uavShadowSyncCount > 0u);
            TraceIndirectExecution(*this, clampCtx, chunkCount, clampedOffset, appendedClamp);
            InvalidateIndirectBatchAfterGraphics(*this, plan, resolvers);
            MarkCrossFormatAliasSourcesAfterGfxDraw(*this, plan, resolvers);
            return true;
        },
        gfxFailBucket);
    if (!gfxOk) {
        return skipIndirect(gfxFailBucket);
    }

    CommitTranslatedGraphicsDrawSuccess(*this, targetRoot, isMesh);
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
