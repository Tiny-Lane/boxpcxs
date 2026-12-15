#include "translated_gfx_internal.h"
#include "../gpu_pass_profiler.h"
#include "../binding/compute_pso_demand.h"
#include "../binding/pre_resolved_binding.h"
#include "../binding/root_buffer_range.h"
#include "../binding/translated_ia.h"
#include "../cmdlist/cmdlist_core_internal.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_present_capture.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../translated/compute_resource_access.h"
#include "../../translated/graphics_resource_access.h"
#include "../../../common/pc_compat_hash.h"

#include <condition_variable>
#include <cwchar>
#include <utility>

namespace pc_compat::d3d12_internal {

void FormatDemandedComputeFailureDetails(
    HRESULT resolveHr, const void* titlePso, const scarlett_compute::ComputePipelineRegistry::Entry* pso,
    char (&details)[192]) noexcept;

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
        if (!device) return;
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
        uint64_t descHash = 0ull;
        std::array<D3D12_INDIRECT_ARGUMENT_DESC, kMaxRemappedDescs> descs{};
        ComPtr<ID3D12CommandSignature> cmdSig;
        std::atomic<bool> complete{false};

        ~Entry() noexcept
        {
            if (pc_compat::pool_core::IsProcessShuttingDown()) {
                static_cast<void>(cmdSig.Detach());
                static_cast<void>(root.Detach());
            }
        }
    };

    std::mutex mutex;
    std::condition_variable space;
    std::atomic<uint64_t> resetEpoch{1ull};
    std::array<std::shared_ptr<Entry>, kMaxCacheEntries> entries;
    size_t nextEvict = 0u;

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) return;
        // Multiple devices can record concurrently. Teardown of one must
        // neither evict the others nor call COM Release under the mutex.
        decltype(entries) retired;
        size_t count = 0;
        {
            const std::lock_guard lock(mutex);
            for (auto& entry : entries) {
                if (entry && entry->device == device) retired[count++] = std::move(entry);
            }
            resetEpoch.fetch_add(1ull, std::memory_order_release);
        }
        if (count) space.notify_all();
    }
};

TranslatedComputeIndirectSigCache& GetTranslatedComputeIndirectSigCache() noexcept
{
    static TranslatedComputeIndirectSigCache s_cache;
    return s_cache;
}

bool IndirectMeshProbeRequested() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE", value, 2u) == 1u &&
            value[0] == L'1' && pc_compat::ScarlettGbufferCapture::IsEnabled();
    }();
    return enabled;
}

struct IndirectProbeShaderFilter {
    bool enabled = false;
    bool matchAny = false;
    UINT64 prefix = 0u;

    bool Matches(const uint8_t* sha) const noexcept
    {
        return enabled && (matchAny || (sha && pc_compat::gpu_pass_profiler::ShaPrefix64(sha) == prefix));
    }
};

IndirectProbeShaderFilter ReadIndirectProbeShaderFilter(const wchar_t* name, bool allowAny) noexcept
{
    // Match the little-endian SHA prefix printed by the sync-ring reader.
    wchar_t value[17]{};
    const DWORD length = GetEnvironmentVariableW(name, value, 17u);
    if (length == 0u) return {allowAny, allowAny, 0u};
    if (length != 16u || std::wcsspn(value, L"0123456789abcdefABCDEF") != 16u) return {};
    return {true, false, std::wcstoull(value, nullptr, 16)};
}

bool IndirectMeshProbeMatchesShader(const uint8_t* sha) noexcept
{
    static const auto filter = ReadIndirectProbeShaderFilter(
        L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_SHADER", /*allowAny=*/true);
    return filter.Matches(sha);
}

const IndirectProbeShaderFilter& IndirectComputeProbeFilter() noexcept
{
    static const auto filter = ReadIndirectProbeShaderFilter(
        L"PC_COMPAT_D3D12_INDIRECT_COMPUTE_PROBE_SHADER", /*allowAny=*/false);
    return filter;
}

bool IndirectMeshStatisticsRequested() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_STATS", value, 2u) == 1u &&
            value[0] == L'1';
    }();
    return enabled;
}

__declspec(noinline) ID3D12Resource* TryGetIndirectComResourceRawSeh(
    void* rawPtr, pc_compat::ScarlettResource** outProxy) noexcept
{
    if (!rawPtr || reinterpret_cast<UINT_PTR>(rawPtr) < 0x10000ull) return nullptr;
    __try {
        auto* unk = static_cast<IUnknown*>(rawPtr);
        void* srView = nullptr;
        if (SUCCEEDED(unk->QueryInterface(__uuidof(pc_compat::ScarlettResource), &srView)) && srView) {
            *outProxy = static_cast<pc_compat::ScarlettResource*>(srView);
            return nullptr;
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
    if (!rawPtr || reinterpret_cast<UINT_PTR>(rawPtr) < 0x10000ull) return nullptr;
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
    UINT64 titleVa = 0ull;
    UINT64 bindingToken = 0ull;
    UINT64 byteOffset = 0ull;
    UINT64 remainingBytes = 0ull;
    UINT64 gpuVa = 0ull;
    bool isUploadHeap = false;
    bool allowUav = false;
    bool recordedUmaGpuCopy = false;
    // End offset (native bytes) already covered by the initial refresh in
    // ResolveIndirectBufferResource; zero when no refresh was attempted.
    UINT64 initialRefreshEnd = 0ull;
    bool hasInitialRefresh = false;

    UINT64 TitleVaAtNativeOffset(UINT64 nativeOffset) const noexcept
    {
        if (!titleVa || nativeOffset < byteOffset) return 0ull;
        const UINT64 delta = nativeOffset - byteOffset;
        return delta < remainingBytes && delta <= UINT64_MAX - titleVa ? titleVa + delta : 0ull;
    }
};

constexpr UINT64 InitialIndirectRefreshSpan(bool allowUav, UINT64 requestedBytes) noexcept
{
    constexpr UINT64 kNonUavRefreshFloor = 64ull * 1024ull;
    return allowUav ? requestedBytes : (std::max)(requestedBytes, kNonUavRefreshFloor);
}

UmaBufferRefreshResult RefreshIndirectBuffer(
    ScarlettCommandList& list, ID3D12Resource* native, bool allowUav, UINT64 titleVa,
    UINT64 offset, UINT64 bytes, UINT64 bindingToken) noexcept
{
    auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
    const bool hasGpuWriter = allowUav && tracker.QueryWriteEpoch(native) != 0ull;
    if (hasGpuWriter && (bytes > UINT64_MAX - offset ||
            !tracker.IsXMemGpuReadOnlyRange(native, offset, offset + bytes))) {
        return {UmaBufferRefreshStatus::SkippedGpuWritten, false};
    }

    ComPtr<ID3D12Device> device;
    auto refreshCtx = MakeTranslatedBufRefreshCtx(list, device, nullptr);
    // An epoch can represent a wide UAV write with no recorded byte interval.
    // Recheck the full prologue write footprint even when the read itself is CPU-owned.
    refreshCtx.requireGpuReadOnlyUpload = hasGpuWriter;
    return RefreshRegisteredUmaBufferAtVa(refreshCtx, native, titleVa, bytes, bindingToken);
}

bool ResolveIndirectBufferResource(
    ScarlettCommandList& list,
    void* rawBuffer,
    UINT64 rawOffset,
    UINT64 minRequiredBytes,
    UINT64 requestedBytes,
    ResolvedIndirectBuffer& out) noexcept
try
{
    out = {};
    if (!rawBuffer || minRequiredBytes == 0ull) return false;
    using Registry = pc_compat::ScarlettResourceAddressRegistry;
    using Resource = pc_compat::ScarlettResource;
    UINT64 titleVa = 0ull;
    UINT64 bindingToken = 0ull;
    UINT64 byteOffset = rawOffset;
    UINT64 remainingBytes = UINT64_MAX;
    Resource* queriedProxy = nullptr;
    ComPtr<ID3D12Resource> native;
    native.Attach(TryGetIndirectComResourceRawSeh(rawBuffer, &queriedProxy));
    ComPtr<Resource> proxy;
    proxy.Attach(queriedProxy);
    if (proxy) {
        const bool mayProject = proxy->MayMaterializeProjectedBuffer();
        auto binding = proxy->AcquireNativeBufferBinding();
        native = std::move(binding.native);
        if (!native && mayProject) return false;
        if (binding.origin) {
            if (!binding.TranslateRange(byteOffset, minRequiredBytes)) return false;
            remainingBytes = binding.logicalBytes - rawOffset;
            bindingToken = binding.token;
            if (const UINT64 base = proxy->TitleAddress(); base && rawOffset <= UINT64_MAX - base) {
                titleVa = base + rawOffset;
            }
        }
    }

    if (!native) {
        const UINT64 baseVa = proxy
            ? proxy->GetGPUVirtualAddress()
            : static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawBuffer));
        if (baseVa < 0x10000ull || rawOffset > UINT64_MAX - baseVa) return false;
        const UINT64 requestedVa = baseVa + rawOffset;
        if (list.resourceRegistry) {
            const Registry::ResolveOptions opts{
                D3D12_RESOURCE_DIMENSION_BUFFER, /*includeProxy=*/true, /*includeNative=*/true};
            Registry::ResolvedEntry entry{};
            if (list.resourceRegistry->ResolveAny(baseVa, entry, opts) &&
                entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                entry.offset += rawOffset;
                const auto remaining = [](const Registry::ResolvedEntry& view) noexcept {
                    return binding_common::RootBufferRemaining(
                        view.desc, view.offset, view.backingBytes, view.nativeBaseOffset);
                };
                if (requestedBytes > remaining(entry) && requestedBytes - 1ull <= UINT64_MAX - requestedVa) {
                    // An address has no proxy identity. A short registration
                    // can shadow a sufficient sibling at the same base only.
                    const UINT64 lastVa = requestedVa + (requestedBytes - 1ull);
                    Registry::ResolvedEntry candidate{};
                    if (list.resourceRegistry->ResolveAny(lastVa, candidate, opts) &&
                        candidate.baseAddress == entry.baseAddress && candidate.token != entry.token) {
                        candidate.offset = entry.offset;
                        candidate.exactBase = entry.offset == 0ull;
                        if (requestedBytes <= remaining(candidate)) entry = std::move(candidate);
                    }
                }
            } else if (rawOffset != 0ull) {
                if (!list.resourceRegistry->ResolveAny(requestedVa, entry, opts)) entry = {};
            }
            if (entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                // Re-read the exact registration when lazy materialization changes the native origin.
                const auto* const entryProxy = entry.native ? nullptr : Resource::TryFromResource(entry.proxy.Get());
                const bool mayProject = entryProxy && entryProxy->MayMaterializeProjectedBuffer();
                Resource::MaterializeRegisteredBuffer(*list.resourceRegistry, requestedVa, entry);
                if (entry.native) {
                    remainingBytes = binding_common::RootBufferRemaining(
                        entry.desc, entry.offset, entry.backingBytes, entry.nativeBaseOffset);
                    if (remainingBytes < minRequiredBytes) return false;
                    native = std::move(entry.native);
                    byteOffset = entry.nativeBaseOffset + entry.offset;
                    titleVa = requestedVa;
                    bindingToken = entry.token;
                } else if (entry.isProjectedBuffer || mayProject) {
                    return false;
                }
            }
        }
        if (!native && list.computeRegistry) {
            ComPtr<ID3D12Device> devHold;
            if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                scarlett_compute::ResolvedRootGpuVa resolved{};
                if (list.computeRegistry->UmaRootBuffers().Resolve(
                        dev, requestedVa, D3D12_ROOT_PARAMETER_TYPE_SRV, resolved) &&
                    resolved.resource) {
                    const UINT64 baseGpu = resolved.resource->GetGPUVirtualAddress();
                    if (baseGpu && resolved.gpuVirtualAddress >= baseGpu) {
                        native = resolved.resource;
                        byteOffset = resolved.gpuVirtualAddress - baseGpu;
                        remainingBytes = resolved.remainingBytes;
                    }
                }
            }
        }
    }
    if (!native) return false;

    D3D12_RESOURCE_DESC desc = native->GetDesc();
    D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = native->GetGPUVirtualAddress();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
        !baseGpuVa || byteOffset > UINT64_MAX - baseGpuVa ||
        ((baseGpuVa + byteOffset) & 3ull) != 0ull || (byteOffset & 3ull) != 0ull || byteOffset > desc.Width) {
        return false;
    }
    remainingBytes = (std::min)(remainingBytes, desc.Width - byteOffset);
    if (remainingBytes < minRequiredBytes) return false;
    D3D12_HEAP_PROPERTIES heapProps{};
    bool isUpload = false;
    if (SUCCEEDED(GetBufferBackingHeapProperties(*native.Get(), &heapProps, nullptr))) {
        if (heapProps.Type == D3D12_HEAP_TYPE_READBACK) return false;
        isUpload = heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
                   heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD;
    }
    const bool allowUav = !isUpload && ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
    bool recordedUmaGpuCopy = false;
    UINT64 initialRefreshEnd = 0ull;
    bool hasInitialRefresh = false;
    if (list.resourceRegistry) {
        if (titleVa == 0ull) {
            // A native pointer has no title projection. Never select another
            // member of its backing simply because that binding is newer.
            Registry::SpanMetadata entry{};
            if (list.resourceRegistry->TryPeekUnprojectedBufferMetadata(native.Get(), entry) &&
                entry.baseAddress && byteOffset < entry.backingBytes && byteOffset <= UINT64_MAX - entry.baseAddress) {
                titleVa = entry.baseAddress + byteOffset;
                bindingToken = entry.token;
            }
        }
        if (titleVa != 0ull) {
            const UINT64 refreshSpan = (std::min)(remainingBytes, InitialIndirectRefreshSpan(allowUav, minRequiredBytes));
            const auto refreshRes = RefreshIndirectBuffer(list, native.Get(), allowUav, titleVa,
                byteOffset, refreshSpan, bindingToken);
            recordedUmaGpuCopy = refreshRes.recordedGpuCopy;
            // An attempted refresh that errors, is invalid, or is disabled
            // must not fall through to clamped recording against stale
            // indirect arguments. Intentional omission (no title VA) above
            // keeps the default successful-resolution path.
            if (refreshRes.status == UmaBufferRefreshStatus::Error ||
                refreshRes.status == UmaBufferRefreshStatus::SkippedInvalid ||
                refreshRes.status == UmaBufferRefreshStatus::Disabled) {
                return false;
            }
            hasInitialRefresh = true;
            initialRefreshEnd = byteOffset + refreshSpan;
        }
    }
    out.resource = std::move(native);
    out.titleVa = titleVa;
    out.bindingToken = bindingToken;
    out.byteOffset = byteOffset;
    out.remainingBytes = remainingBytes;
    out.gpuVa = baseGpuVa;
    out.isUploadHeap = isUpload;
    out.allowUav = allowUav;
    out.recordedUmaGpuCopy = recordedUmaGpuCopy;
    out.initialRefreshEnd = initialRefreshEnd;
    out.hasInitialRefresh = hasInitialRefresh;
    return true;
}
catch (...) {
    out = {};
    return false;
}

UINT AlignUp64K(UINT bytes) noexcept
{
    constexpr UINT kAlign = 64u * 1024u;
    if (bytes > UINT_MAX - (kAlign - 1u)) return kMaxIndirectClampScratchBytes;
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
    if (!jobTableRes) return false;
    if (list.recordingGeneration != 0ull &&
        scratch.RetainedGeneration() == list.recordingGeneration &&
        scratch.RetainedBatchJobTable() == jobTableRes) {
        return true;
    }
    if (!RetainResource(list, jobTableRes)) return false;
    scratch.SetRetainedBatchJobTable(jobTableRes);
    return true;
}

UINT64 MakeIndirectBufferBatchEpoch(const ScarlettCommandList& list) noexcept
{
    return list.cpuCopyMutationEpoch ^
        (list.indirectClampBarrierEpoch * 0x2545F4914F6CDD1Dull);
}

pc_compat::ScarlettIndirectClampPass::KnownBufferInfo MakeKnownBufferInfo(
    const ResolvedIndirectBuffer& buf) noexcept
{
    return pc_compat::ScarlettIndirectClampPass::KnownBufferInfo{
        buf.byteOffset + buf.remainingBytes, buf.gpuVa, buf.allowUav, buf.isUploadHeap,
        buf.gpuVa != 0ull && buf.remainingBytes > 0ull
    };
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
    if (alignedReq == 0u || alignedReq > kMaxIndirectClampScratchBytes) return false;

    if (!list.indirectClampPass) {
        ComPtr<ID3D12Device> devHold;
        ID3D12Device* dev = ResolveDesktopDevice(list, devHold);
        if (!dev) return false;
        list.indirectClampPass = AcquireDeviceIndirectClampPass(dev);
        if (!list.indirectClampPass) return false;
    }

    UINT64 carriedGlobalUavGen = 0ull;
    UINT64 carriedGlobalUavEpoch = 0ull;
    if (list.indirectClampScratch) {
        list.indirectClampScratch->PeekPendingGlobalUav(carriedGlobalUavGen, carriedGlobalUavEpoch);
    }
    bool needFresh = !list.indirectClampScratch || !list.indirectClampScratch->IsValid();
    if (!needFresh && list.indirectClampScratch->RecordingGeneration() != list.recordingGeneration) {
        if (list.indirectClampScratch->NeedsFinalizeToCommon()) {
            needFresh = true;
        } else if (list.indirectClampScratch->HasInFlightExternalReferences() ||
                   list.indirectClampScratch->CapacityBytes() < alignedReq) {
            list.indirectClampPass->RecycleListScratch(std::move(*list.indirectClampScratch));
            needFresh = true;
        }
    }
    if (needFresh) {
        const UINT allocCap = (std::min)(
            kMaxIndirectClampScratchBytes,
            AlignUp64K((std::max)(alignedReq, kInitialIndirectClampScratchBytes)));
        auto fresh = std::make_unique<pc_compat::ScarlettIndirectClampPass::ListScratch>();
        if (FAILED(list.indirectClampPass->AcquireListScratch(allocCap, *fresh))) return false;
        if (carriedGlobalUavGen == list.recordingGeneration && carriedGlobalUavGen != 0ull) {
            fresh->NoteGlobalUavBarrierEmittedForGeneration(carriedGlobalUavGen, carriedGlobalUavEpoch);
        }
        list.indirectClampScratch = std::move(fresh);
    }
    if (list.indirectClampScratch->RecordingGeneration() != list.recordingGeneration &&
        FAILED(list.indirectClampPass->BeginList(*list.indirectClampScratch, list.recordingGeneration))) {
        return false;
    }
    if (!list.indirectClampScratch->TryReserveRange(alignedReq, outClampedOffset)) {
        const UINT prevCap = list.indirectClampScratch->CapacityBytes();
        const bool shouldGrowForBatch = growOnWrap && prevCap < kMaxLiveBatchAutoGrowScratchBytes;
        if (!shouldGrowForBatch && alignedReq <= prevCap) {
            list.indirectClampScratch->ResetCursor();
            if (list.indirectClampScratch->TryReserveRange(alignedReq, outClampedOffset)) {
                return RetainIndirectClampScratch(list, *list.indirectClampPass, *list.indirectClampScratch);
            }
        }
        if (!RetainResource(list, list.indirectClampScratch->Arguments())) return false;
        list.indirectClampPass->FinalizeListToCommon(list.desktop.Get(), *list.indirectClampScratch);
        const UINT64 target = (std::min)(
            static_cast<UINT64>(kMaxIndirectClampScratchBytes),
            (std::max)(static_cast<UINT64>(prevCap) * 2ull, static_cast<UINT64>(alignedReq)));
        const UINT newCap = (std::min)(kMaxIndirectClampScratchBytes, AlignUp64K(static_cast<UINT>(target)));
        if (newCap < alignedReq) return false;
        auto grown = std::make_unique<pc_compat::ScarlettIndirectClampPass::ListScratch>();
        if (FAILED(list.indirectClampPass->AcquireListScratch(newCap, *grown)) ||
            FAILED(list.indirectClampPass->BeginList(*grown, list.recordingGeneration)) ||
            !grown->TryReserveRange(alignedReq, outClampedOffset)) {
            return false;
        }
        grown->ContinueBudgetFrom(*list.indirectClampScratch);
        list.indirectClampPass->RecycleListScratch(std::move(*list.indirectClampScratch));
        list.indirectClampScratch = std::move(grown);
    }
    return RetainIndirectClampScratch(list, *list.indirectClampPass, *list.indirectClampScratch);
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
    bool wideExpand = false;
    UINT dstStrideBytes = 0u;
};

void TraceIndirectExecution(
    const ScarlettCommandList& list,
    const IndirectClampContext& ctx,
    ID3D12CommandSignature* nativeSignature,
    UINT chunkRecords,
    UINT64 offset,
    bool appendedClamp) noexcept
{
    const UINT64 flags = UINT64(ctx.sig.kind) | (ctx.hasCount ? 0x100ull : 0ull) |
        (appendedClamp ? 0x200ull : 0ull) | (UINT64(list.recentOpTotal) << 32);
    sync_diag::Note(sync_diag::IndirectExecution, sync_diag::Ptr(list.desktop.Get()),
        list.recordingGeneration, sync_diag::Ptr(nativeSignature),
        sync_diag::Ptr(list.indirectClampScratch->Arguments()), offset,
        UINT64(chunkRecords) | (UINT64(ctx.sig.sigMeta.byteStride) << 32), flags);
}

// Unified clamp recording:
// 1. O(1) walking-window / duplicate-job lookup inside an active open batch.
// 2. Same-epoch AppendLiveBatchJob (auto-expanding into a <=64 walking window on
//    consecutive stride-aligned read-only 1-record sweeps when diagnostics are off).
// 3. Single unified OpenLiveBatch path (closed immediately when !allowBatchOpen).
bool ClampIndirectChunk(
    ScarlettCommandList& list,
    const IndirectClampContext& ctx,
    UINT64 chunkSrcOffset,
    UINT chunkRecords,
    UINT chunkRecordBase,
    bool allowBatchOpen,
    bool sampleArgument,
    UINT64& outClampedOffset,
    bool& outAppendedClamp) noexcept
{
    using IndirectConversion = pc_compat::ScarlettIndirectClampPass;
    using AppendStatus = IndirectConversion::LiveBatchAppendStatus;

    outClampedOffset = 0ull;
    outAppendedClamp = false;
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
        ctx.sig.clampBaseFlags | (ctx.hasCount ? IndirectConversion::kFlagHasCountBuffer : 0u) |
        (sampleArgument ? IndirectConversion::kFlagArgumentProbe : 0u);
    const UINT stride = ctx.sig.sigMeta.byteStride;
    const UINT dstStride = ctx.wideExpand ? IndirectConversion::kWideDstStrideBytes : stride;
    const UINT64 clampArgBytes = static_cast<UINT64>(chunkRecords) * stride;
    const UINT64 clampReqBytes64 =
        static_cast<UINT64>(chunkRecords) * dstStride + ctx.countBytes;
    if (clampReqBytes64 == 0ull ||
        clampReqBytes64 > static_cast<UINT64>(kMaxIndirectClampScratchBytes)) {
        return false;
    }

    // Resolution already refreshed an initial span at the argument base.
    // Refresh only the part of this chunk beyond that covered range so the
    // first chunk does not re-parse its leading segment; later chunks are
    // entirely beyond it and refresh in full.
    const UINT64 chunkEnd = chunkSrcOffset + clampArgBytes;
    UINT64 refreshBegin = chunkSrcOffset;
    UINT64 refreshBytes = clampArgBytes;
    if (ctx.resolvedArg.hasInitialRefresh && chunkEnd <= ctx.resolvedArg.initialRefreshEnd) {
        refreshBytes = 0ull;
    } else if (ctx.resolvedArg.hasInitialRefresh && chunkSrcOffset < ctx.resolvedArg.initialRefreshEnd) {
        refreshBegin = ctx.resolvedArg.initialRefreshEnd;
        refreshBytes = chunkEnd - refreshBegin;
    }
    if (refreshBytes > 0ull) {
        const UINT64 chunkTitleVa = ctx.resolvedArg.TitleVaAtNativeOffset(refreshBegin);
        if (list.resourceRegistry && chunkTitleVa != 0ull) {
            const auto refreshRes = RefreshIndirectBuffer(list, ctx.resolvedArg.resource.Get(),
                ctx.resolvedArg.allowUav, chunkTitleVa, refreshBegin, refreshBytes, ctx.resolvedArg.bindingToken);
            if (refreshRes.status == UmaBufferRefreshStatus::Error ||
                refreshRes.status == UmaBufferRefreshStatus::SkippedInvalid ||
                refreshRes.status == UmaBufferRefreshStatus::Disabled) {
                return false;
            }
            if (refreshRes.recordedGpuCopy) {
                list.NotifyIndirectClampBarrierOrWrite(ctx.resolvedArg.resource.Get());
            }
        }
    }
    if (!RetainResource(list, ctx.resolvedArg.resource.Get()) ||
        (ctx.hasCount && !RetainResource(list, ctx.resolvedCount.resource.Get()))) {
        return false;
    }

    IndirectConversion::Options clampOpts{};
    clampOpts.kind = ctx.sig.kind;
    clampOpts.strideBytes = stride;
    clampOpts.payloadOffsetBytes = ctx.sig.payloadOffset;
    clampOpts.maxRecords = chunkRecords;
    clampOpts.srcArgsOffsetBytes = chunkSrcOffset;
    clampOpts.flags = clampFlags;
    clampOpts.countOffsetBytes = ctx.hasCount ? ctx.resolvedCount.byteOffset : 0ull;
    clampOpts.writeCountToScratch = ctx.hasCount;
    clampOpts.syncSourceUavBeforeRead = !ctx.allInputsGpuImmutableUpload;
    clampOpts.countRecordBase = ctx.hasCount ? chunkRecordBase : 0u;
    clampOpts.dispatchFlags = ctx.sig.sigMeta.staticDispatchFlags;
    clampOpts.threadGroupSize = ctx.threadGroupSize;
    if (ctx.wideExpand) {
        clampOpts.dstStrideBytes = IndirectConversion::kWideDstStrideBytes;
        clampOpts.flags |= IndirectConversion::kFlagWideExpand;
    }
    clampOpts.knownSource = MakeKnownBufferInfo(ctx.resolvedArg);
    if (ctx.hasCount) clampOpts.knownCount = MakeKnownBufferInfo(ctx.resolvedCount);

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

    const UINT32 ownerTid = static_cast<UINT32>(GetCurrentThreadId());
    const UINT64 batchEpoch = MakeIndirectBufferBatchEpoch(list);
    const UINT64 uploadEpoch = list.cpuCopyMutationEpoch;
    const bool hadOpenBatch = list.indirectClampScratch && list.indirectClampScratch->HasOpenLiveBatch();
    const bool diagOff = list.indirectClampPass && !list.indirectClampPass->DiagnosticBudgetEnabled();
    const bool allowWindow = diagOff && !ctx.hasCount && !ctx.wideExpand && chunkRecords == 1u;

    const UINT64 srcBaseShift = IndirectConversion::ComputeRawViewBaseShift(chunkSrcOffset, clampArgBytes);
    const UINT64 cntBaseShift = ctx.hasCount
        ? IndirectConversion::ComputeRawViewBaseShift(ctx.resolvedCount.byteOffset, 4ull)
        : 0ull;
    auto recordRecentInputs = [&]() noexcept {
        if (!list.indirectClampScratch) return;
        list.indirectClampScratch->RecordRecentInput(
            ctx.resolvedArg.resource.Get(), srcBaseShift, clampOpts.knownSource, ctx.isComputeDispatch);
        if (ctx.hasCount) {
            list.indirectClampScratch->RecordRecentInput(
                ctx.resolvedCount.resource.Get(), cntBaseShift, clampOpts.knownCount, ctx.isComputeDispatch);
        }
    };

    auto appendStatus = AppendStatus::InvalidOrFull;
    bool batchOverflowedScratch = false;
    if (chunkRecords > 0u &&
        chunkRecords <= IndirectConversion::kMaxBatchTotalRecords &&
        clampRestoreCount == 0u &&
        list.indirectClampPass &&
        hadOpenBatch) {
        const bool openImmutable = list.indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly();
        const bool compatMut = !openImmutable || ctx.allInputsGpuImmutableUpload;
        const UINT64 appendEpoch = openImmutable ? uploadEpoch : batchEpoch;

        // Fast path A: O(1) walking-window hit.
        if (compatMut && allowWindow &&
            list.indirectClampScratch->TryLookupWalkingWindow(
                appendEpoch, list.recordingGeneration, ownerTid,
                ctx.resolvedArg.resource.Get(), chunkSrcOffset, clampOpts, outClampedOffset)) {
            outAppendedClamp = true;
            recordRecentInputs();
            g_translatedIndirectCounters.batchAppends.fetch_add(1ull, std::memory_order_relaxed);
            if (ctx.isComputeDispatch) {
                g_translatedIndirectCounters.computeBatchAppends.fetch_add(1ull, std::memory_order_relaxed);
            }
            return true;
        }

        // Fast path B: O(1) duplicate-job dedup hit.
        IndirectConversion::BatchJob probeJob{};
        probeJob.source = ctx.resolvedArg.resource.Get();
        probeJob.count = ctx.hasCount ? ctx.resolvedCount.resource.Get() : nullptr;
        probeJob.options = clampOpts;
        if (compatMut && diagOff &&
            list.indirectClampScratch->TryFindDuplicateLiveBatchJob(
                appendEpoch, list.recordingGeneration, ownerTid, probeJob, outClampedOffset)) {
            outAppendedClamp = true;
            recordRecentInputs();
            g_translatedIndirectCounters.batchAppends.fetch_add(1ull, std::memory_order_relaxed);
            if (ctx.isComputeDispatch) {
                g_translatedIndirectCounters.computeBatchAppends.fetch_add(1ull, std::memory_order_relaxed);
            }
            return true;
        }

        // Fast path C: Append to the open live batch (promoting consecutive
        // stride-aligned 1-record sweeps into a <=64 walking window).
        UINT emitRecords = chunkRecords;
        bool openedWindow = false;
        const UINT usedBytes = list.indirectClampScratch->UsedBytes();
        const UINT capBytes = list.indirectClampScratch->CapacityBytes();
        if (compatMut && allowWindow &&
            list.indirectClampScratch->ShouldOpenWalkingWindow(
                ctx.resolvedArg.resource.Get(), chunkSrcOffset, clampOpts)) {
            const UINT64 srcEnd = clampOpts.knownSource.widthBytes;
            const UINT64 srcAvailRecs = (srcEnd - chunkSrcOffset) / stride;
            const UINT64 scrAvailRecs = (usedBytes <= capBytes) ? ((capBytes - usedBytes) / dstStride) : 0ull;
            const UINT curTotal = list.indirectClampScratch->LiveBatchTotalRecords();
            const UINT batchRemRecs = (curTotal < IndirectConversion::kMaxBatchTotalRecords)
                ? (IndirectConversion::kMaxBatchTotalRecords - curTotal) : 0u;
            const UINT64 win64 = (std::min)(
                static_cast<UINT64>(IndirectConversion::kMaxWalkingWindowRecords),
                (std::min)(srcAvailRecs, (std::min)(scrAvailRecs, static_cast<UINT64>(batchRemRecs))));
            if (win64 >= 2ull) {
                emitRecords = static_cast<UINT>(win64);
                openedWindow = true;
            }
        }

        const UINT64 emitReqBytes64 = static_cast<UINT64>(emitRecords) * dstStride + ctx.countBytes;
        const UINT reqBytes = static_cast<UINT>(emitReqBytes64);
        if (compatMut && reqBytes <= capBytes && usedBytes <= (capBytes - reqBytes)) {
            IndirectConversion::BatchJob appendJob = probeJob;
            appendJob.options.maxRecords = emitRecords;
            appendJob.options.dstArgsOffsetBytes = static_cast<UINT64>(usedBytes);
            appendStatus = list.indirectClampScratch->CheckLiveBatchAppend(
                appendEpoch, list.recordingGeneration, ownerTid, appendJob);
            if (appendStatus == AppendStatus::Ready) {
                ID3D12Resource* const jobTableRes = list.indirectClampScratch->BatchJobTable();
                UINT64 reservedOffset = 0ull;
                if (RetainIndirectClampScratch(list, *list.indirectClampPass, *list.indirectClampScratch) &&
                    RetainIndirectClampJobTable(list, *list.indirectClampScratch, jobTableRes) &&
                    list.indirectClampScratch->TryReserveRange(reqBytes, reservedOffset)) {
                    appendJob.options.dstArgsOffsetBytes = reservedOffset;
                    if (SUCCEEDED(list.indirectClampPass->AppendLiveBatchJob(
                            *list.indirectClampScratch, appendEpoch,
                            list.recordingGeneration, ownerTid, appendJob))) {
                        if (openedWindow) {
                            list.indirectClampScratch->RegisterWalkingWindow(
                                ctx.resolvedArg.resource.Get(), clampOpts,
                                chunkSrcOffset, reservedOffset, emitRecords);
                        } else if (allowWindow) {
                            list.indirectClampScratch->NoteSingleRecordClamped(
                                ctx.resolvedArg.resource.Get(), chunkSrcOffset, clampOpts);
                        }
                        outClampedOffset = reservedOffset;
                        outAppendedClamp = true;
                        recordRecentInputs();
                        g_translatedIndirectCounters.batchAppends.fetch_add(1ull, std::memory_order_relaxed);
                        if (ctx.isComputeDispatch) {
                            g_translatedIndirectCounters.computeBatchAppends.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        return true;
                    }
                }
            }
        } else if (!compatMut) {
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

    // Unified batch open (closed immediately when !allowBatchOpen to reclaim job-table tail).
    ID3D12Resource* jobTableRes = nullptr;
    if (FAILED(list.indirectClampPass->PrepareLiveBatchTable(*list.indirectClampScratch, jobTableRes)) ||
        !RetainIndirectClampJobTable(list, *list.indirectClampScratch, jobTableRes)) {
        return false;
    }

    // Elide redundant UAV barriers when inputs are already synced in this recording
    // generation, and prefer targeted MakeUavBarrier(res) over global nullptr drains
    // whenever every unsynced non-upload input allows UAV access.
    const bool srcNeedSync =
        !ctx.resolvedArg.isUploadHeap &&
        !list.indirectClampScratch->IsResourceUavSynced(
            list.indirectClampBarrierEpoch, list.externalNativeUnwrapActive,
            ctx.resolvedArg.resource.Get());
    const bool cntNeedSync =
        ctx.hasCount && !ctx.resolvedCount.isUploadHeap &&
        ctx.resolvedCount.resource.Get() != ctx.resolvedArg.resource.Get() &&
        !list.indirectClampScratch->IsResourceUavSynced(
            list.indirectClampBarrierEpoch, list.externalNativeUnwrapActive,
            ctx.resolvedCount.resource.Get());
    const bool needAnyUavSync = srcNeedSync || cntNeedSync;
    clampOpts.syncSourceUavBeforeRead = needAnyUavSync;
    clampOpts.targetedSourceUavBarrier = needAnyUavSync;

    // Pre-seed recent same-generation indirect arg/count buffers into unused root SRV
    // slots so alternating indirect buffers stay inside one live batch instead of
    // reopening on InputLayoutChanged. Pass 0 prioritizes same-domain inputs; Pass 1
    // folds cross-domain already-synced or upload-heap inputs without adding barriers.
    constexpr UINT kMaxPreseedExtraInputs = 8u;
    std::array<IndirectConversion::LiveBatchInputSpec, kMaxPreseedExtraInputs> extraInputs{};
    UINT extraInputCount = 0u;
    if (allowBatchOpen) {
        const auto recent = list.indirectClampScratch->RecentInputs();
        for (int pass = 0; pass < 2 && extraInputCount < kMaxPreseedExtraInputs; ++pass) {
            const bool matchDomain = (pass == 0);
            for (const auto& entry : recent) {
                if (extraInputCount >= kMaxPreseedExtraInputs) break;
                if ((entry.forCompute == ctx.isComputeDispatch) != matchDomain ||
                    !entry.resource || entry.resource == list.indirectClampScratch->Arguments() ||
                    !entry.knownInfo.valid) {
                    continue;
                }
                if ((entry.resource == ctx.resolvedArg.resource.Get() && entry.baseShift == srcBaseShift) ||
                    (ctx.hasCount && entry.resource == ctx.resolvedCount.resource.Get() && entry.baseShift == cntBaseShift)) {
                    continue;
                }
                bool duplicateExtra = false;
                for (UINT ei = 0u; ei < extraInputCount; ++ei) {
                    if (extraInputs[ei].resource == entry.resource &&
                        extraInputs[ei].baseShift == entry.baseShift) {
                        duplicateExtra = true;
                        break;
                    }
                }
                if (duplicateExtra) {
                    continue;
                }
                if (ctx.allInputsGpuImmutableUpload && !entry.knownInfo.isUploadHeap) {
                    continue;
                }
                if (list.computeRecording.UmaPoolStateBeforeCopy(entry.resource) != D3D12_RESOURCE_STATE_COMMON) {
                    continue;
                }
                const bool extraSynced = entry.knownInfo.isUploadHeap ||
                    list.indirectClampScratch->IsResourceUavSynced(
                        list.indirectClampBarrierEpoch, list.externalNativeUnwrapActive, entry.resource);
                if (!extraSynced) {
                    // Never introduce a new barrier or global drain for a speculative pre-seed,
                    // and never pull unsynced cross-domain buffers into a batch open.
                    if (!matchDomain || !needAnyUavSync || !entry.knownInfo.allowUav) {
                        continue;
                    }
                }
                extraInputs[extraInputCount++] = IndirectConversion::LiveBatchInputSpec{
                    entry.resource, entry.baseShift, !extraSynced, entry.knownInfo
                };
            }
        }
    }

    IndirectConversion::BatchJob firstJob{};
    firstJob.source = ctx.resolvedArg.resource.Get();
    firstJob.count = ctx.hasCount ? ctx.resolvedCount.resource.Get() : nullptr;
    firstJob.options = clampOpts;
    const UINT64 openEpoch = ctx.allInputsGpuImmutableUpload ? uploadEpoch : batchEpoch;

    pc_compat::gpu_pass_profiler::NoteScope(
        list.gpuPassProfileLease.Get(), list.desktop.Get(),
        allowBatchOpen ? pc_compat::gpu_pass_profiler::PassKind::IndirectClampBatch
                       : pc_compat::gpu_pass_profiler::PassKind::IndirectClampSingle);
    const HRESULT openHr = list.indirectClampPass->OpenLiveBatch(
        list.desktop.Get(), *list.indirectClampScratch, openEpoch,
        list.recordingGeneration, ownerTid,
        extraInputCount > 0u ? extraInputs.data() : nullptr, extraInputCount,
        firstJob);
    list.computeRecording.InvalidateDesktopPipeline();
    list.desktopGfxCache.InvalidatePso();
    if (FAILED(openHr)) return false;

    recordRecentInputs();

    if (!ctx.allInputsGpuImmutableUpload) {
        if (!needAnyUavSync) {
            g_translatedIndirectCounters.clampUavElided.fetch_add(1ull, std::memory_order_relaxed);
        } else if (list.indirectClampScratch->LastOpenEmittedGlobalUav()) {
            list.indirectClampScratch->NoteGlobalUavBarrierEmitted(list.indirectClampBarrierEpoch);
            g_translatedIndirectCounters.clampUavGlobal.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            if (!list.externalNativeUnwrapActive) {
                if (srcNeedSync) {
                    list.indirectClampScratch->NoteResourceUavBarrierEmittedForEpoch(
                        ctx.resolvedArg.resource.Get(), list.indirectClampBarrierEpoch);
                }
                if (cntNeedSync) {
                    list.indirectClampScratch->NoteResourceUavBarrierEmittedForEpoch(
                        ctx.resolvedCount.resource.Get(), list.indirectClampBarrierEpoch);
                }
                for (UINT i = 0u; i < extraInputCount; ++i) {
                    if (extraInputs[i].syncUavBeforeRead) {
                        list.indirectClampScratch->NoteResourceUavBarrierEmittedForEpoch(
                            extraInputs[i].resource, list.indirectClampBarrierEpoch);
                    }
                }
            }
            g_translatedIndirectCounters.clampUavTargeted.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    if (!allowBatchOpen) {
        list.indirectClampScratch->CloseLiveBatch();
        g_translatedIndirectCounters.singleClamps.fetch_add(1ull, std::memory_order_relaxed);
        if (chunkRecords == 1u) {
            g_translatedIndirectCounters.singleFastClamps.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        if (allowWindow) {
            list.indirectClampScratch->NoteSingleRecordClamped(
                ctx.resolvedArg.resource.Get(), chunkSrcOffset, clampOpts);
        }
        g_translatedIndirectCounters.batchOpens.fetch_add(1ull, std::memory_order_relaxed);
        if (ctx.isComputeDispatch) {
            g_translatedIndirectCounters.computeBatchOpens.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    return true;
}

template <typename ExecuteChunkFn>
bool ExecuteClampedIndirectChunks(
    ScarlettCommandList& list,
    const IndirectClampContext& clampCtx,
    UINT64 totalRecords64,
    UINT64 hardCapRecords64,
    bool allowBatchOpen,
    const uint8_t* shaderSha,
    ExecuteChunkFn&& executeChunk,
    IndirectSkipBucket& outFailureBucket,
    bool& outHasRecordedChunk) noexcept
{
    // A chunk is recorded only after its dispatch succeeds. If a later chunk
    // fails, the caller poisons the list so recorded chunks do not execute.
    outHasRecordedChunk = false;
    UINT64 remaining = totalRecords64;
    UINT64 chunkRecordBase = 0ull;
    while (remaining > 0ull) {
        cmdlist_core_detail::FlushPendingBarriersIfAny(&list);
        const UINT chunkCount = static_cast<UINT>((std::min)(remaining, hardCapRecords64));
        const UINT64 chunkSrcOffset =
            clampCtx.resolvedArg.byteOffset +
            chunkRecordBase * static_cast<UINT64>(clampCtx.sig.sigMeta.byteStride);
        const UINT chunkDstStride = clampCtx.dstStrideBytes != 0u
            ? clampCtx.dstStrideBytes : clampCtx.sig.sigMeta.byteStride;
        const UINT64 chunkArgBytes = static_cast<UINT64>(chunkCount) * chunkDstStride;
        UINT64 clampedOffset = 0ull;
        bool appendedClamp = false;
        // Sample at most one single-record conversion per native recording.
        // Appended jobs still capture their values at the original GPU conversion.
        using ProbeKind = pc_compat::ScarlettIndirectClampPass::ArgumentProbeKind;
        const bool singleArgument = chunkCount == 1u && !clampCtx.hasCount && !clampCtx.wideExpand;
        const bool selectCompute = singleArgument && clampCtx.isComputeDispatch &&
            IndirectComputeProbeFilter().Matches(shaderSha);
        const bool selectMesh = singleArgument && clampCtx.sig.kind == pc_compat::IndirectArgumentKind::DispatchMesh &&
            IndirectMeshProbeRequested();
        const bool canSample = (selectCompute || selectMesh) && sync_diag::ActiveRing() &&
            (!list.indirectClampScratch || list.indirectClampScratch->RecordingGeneration() != list.recordingGeneration ||
             list.indirectClampScratch->ProbeKind() == ProbeKind::None);
        const auto* side = canSample && selectCompute ? cmdlist_core_detail::FindSideState(&list) : nullptr;
        // A skipped predicated clamp can leave data from an earlier recording in its UAV.
        const bool sampleCompute = canSample && selectCompute && !list.externalNativeUnwrapActive &&
            (!side || !side->predicationBuffer);
        const bool sampleMesh = canSample && selectMesh && list.activePassShared &&
            IndirectMeshProbeMatchesShader(shaderSha) &&
            pc_compat::ScarlettGbufferCapture::IsTarget3dFrame(list.activePassShared->NextCaptureFrame().scene);
        if (!ClampIndirectChunk(
                list, clampCtx, chunkSrcOffset, chunkCount, static_cast<UINT>(chunkRecordBase),
                allowBatchOpen, sampleCompute || sampleMesh,
                clampedOffset, appendedClamp)) {
            outFailureBucket = IndirectSkipBucket::ClampFail;
            return false;
        }
        if (sampleMesh) {
            const UINT64 payloadOffset = chunkSrcOffset + clampCtx.sig.payloadOffset;
            const UINT64 titleVa = clampCtx.resolvedArg.TitleVaAtNativeOffset(payloadOffset);
            sync_diag::Note(sync_diag::IndirectMeshProbe, sync_diag::Ptr(list.desktop.Get()),
                list.recordingGeneration, sync_diag::Ptr(clampCtx.resolvedArg.resource.Get()),
                payloadOffset, titleVa, list.recentOpTotal, IndirectMeshStatisticsRequested());
        }
        if (!executeChunk(chunkCount, chunkRecordBase, chunkArgBytes, clampedOffset,
                appendedClamp, sampleMesh, outFailureBucket)) {
            return false;
        }
        if (sampleCompute) {
            const UINT64 payloadOffset = chunkSrcOffset + clampCtx.sig.payloadOffset;
            sync_diag::Note(sync_diag::IndirectComputeProbe, sync_diag::Ptr(list.desktop.Get()),
                list.recordingGeneration, sync_diag::Ptr(clampCtx.resolvedArg.resource.Get()),
                payloadOffset, clampCtx.resolvedArg.TitleVaAtNativeOffset(payloadOffset),
                list.recentOpTotal, pc_compat::gpu_pass_profiler::ShaPrefix64(shaderSha));
        }
        outHasRecordedChunk = true;
        remaining -= chunkCount;
        chunkRecordBase += chunkCount;
    }
    return true;
}

} // namespace

namespace translated_gfx_detail {

std::shared_ptr<pc_compat::ScarlettIndirectClampPass> AcquireDeviceIndirectClampPass(
    ID3D12Device* device) noexcept
try
{
    if (!device) return {};
    auto& cache = GetIndirectClampPassCache();
    const std::lock_guard lock(cache.mutex);
    if (cache.cachedDevice == device) {
        if (auto existing = cache.cachedPass.lock()) return existing;
    }
    // The eager device, fast device and lazy command-list paths share one
    // configuration. Ordinary execution avoids budget atomics and readbacks.
    auto created = std::make_shared<pc_compat::ScarlettIndirectClampPass>(
        device, sync_diag::ActiveRing() != nullptr,
        IndirectMeshProbeRequested() || IndirectComputeProbeFilter().enabled);
    cache.cachedDevice = device;
    cache.cachedPass = created;
    return created;
}
catch (...) {
    return {};
}

bool ResolveTranslatedComputeIndirectCommandSignature(
    ID3D12Device* device,
    ID3D12RootSignature* translatedRoot,
    const pc_compat::translated_shader_cache::TranslatedStagePlan& csPlan,
    const CommandSignatureMeta& sigMeta,
    ComPtr<ID3D12CommandSignature>& outCmdSig,
    bool wideSegment, UINT wideUdIndex) noexcept
try
{
    outCmdSig.Reset();
    if (!device || !translatedRoot ||
        csPlan.desktopUserDataParamIndex == UINT_MAX ||
        csPlan.userDataDwords == 0u ||
        sigMeta.constantArgCount > CommandSignatureMeta::kMaxConstantArgs ||
        (wideSegment && sigMeta.constantArgCount != 0u) ||
        (!wideSegment && sigMeta.constantArgCount == 0u)) {
        return false;
    }
    const UINT effectiveByteStride = wideSegment
        ? pc_compat::ScarlettIndirectClampPass::kWideSegmentBytes : sigMeta.byteStride;

    constexpr UINT kMaxRemappedDescs = TranslatedComputeIndirectSigCache::kMaxRemappedDescs;
    std::array<D3D12_INDIRECT_ARGUMENT_DESC, kMaxRemappedDescs> descs{};
    UINT descCount = 0u;
    if (wideSegment) {
        // Segment record layout: [group-offset CONSTANT][Dispatch]. The
        // dispatch argument must be the last signature argument, so the
        // group-offset constant occupies DWORD0 and group counts follow.
        if (wideUdIndex >= csPlan.userDataDwords) return false;
        D3D12_INDIRECT_ARGUMENT_DESC constArg{};
        constArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        constArg.Constant.RootParameterIndex = csPlan.desktopUserDataParamIndex;
        constArg.Constant.DestOffsetIn32BitValues = wideUdIndex;
        constArg.Constant.Num32BitValuesToSet = 1u;
        descs[descCount++] = constArg;
        D3D12_INDIRECT_ARGUMENT_DESC dispatchArg{};
        dispatchArg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        descs[descCount++] = dispatchArg;
    } else {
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
            if (matchCount != 1u || targetUdIndex >= csPlan.userDataDwords) return false;
            if (descCount > 0u &&
                descs[descCount - 1u].Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT &&
                descs[descCount - 1u].Constant.RootParameterIndex == csPlan.desktopUserDataParamIndex &&
                descs[descCount - 1u].Constant.DestOffsetIn32BitValues +
                    descs[descCount - 1u].Constant.Num32BitValuesToSet == targetUdIndex) {
                ++descs[descCount - 1u].Constant.Num32BitValuesToSet;
            } else {
                if (descCount + 1u >= kMaxRemappedDescs) return false;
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
    }

    using Cache = TranslatedComputeIndirectSigCache;
    auto& cache = GetTranslatedComputeIndirectSigCache();
    const size_t descBytes = static_cast<size_t>(descCount) * sizeof(descs[0]);
    const uint64_t hash = pc_compat::hash::Fnv1a64Bytes(descs.data(), descBytes);
    const auto matches = [&](const Cache::Entry& e) noexcept {
        return e.device == device && e.root.Get() == translatedRoot &&
            e.byteStride == effectiveByteStride && e.descCount == descCount && e.descHash == hash &&
            std::memcmp(e.descs.data(), descs.data(), descBytes) == 0;
    };

    // A TLS hit borrows the same immutable key and COM lifetimes as the
    // shared cache. Keep only a hash filter here, never a second key copy.
    struct TlsSlot {
        uint64_t epoch = 0;
        uint64_t hash = 0;
        std::weak_ptr<const Cache::Entry> job;
    };
    static thread_local std::array<TlsSlot, 8> slots;
    static thread_local unsigned nextSlot = 0;
    uint64_t epoch = cache.resetEpoch.load(std::memory_order_acquire);
    for (const auto& slot : slots) {
        if (slot.epoch != epoch || slot.hash != hash) continue;
        if (auto hit = slot.job.lock(); hit && matches(*hit)) {
            outCmdSig = hit->cmdSig;
            return true;
        }
    }

    std::shared_ptr<Cache::Entry> job;
    size_t ownerSlot = Cache::kMaxCacheEntries;
    {
        // AddRef and final Release can enter the driver. Keep both outside
        // the registry lock, including when a pending job is evicted by reset.
        ComPtr<ID3D12RootSignature> rootPin{translatedRoot};
        std::shared_ptr<Cache::Entry> retired;
        std::unique_lock lock(cache.mutex);
        for (;;) {
            epoch = cache.resetEpoch.load(std::memory_order_relaxed);
            size_t victim = Cache::kMaxCacheEntries;
            for (size_t i = 0; i < cache.entries.size(); ++i) {
                // Search newest first and prefer the oldest completed job
                // only after all empty slots have been used.
                const size_t index = (cache.nextEvict + cache.entries.size() - 1 - i) % cache.entries.size();
                const auto& entry = cache.entries[index];
                if (entry && matches(*entry)) {
                    job = entry;
                    break;
                }
                if (!entry || ((victim == Cache::kMaxCacheEntries || cache.entries[victim]) &&
                               entry->complete.load(std::memory_order_relaxed))) {
                    victim = index;
                }
            }
            if (job) break;
            if (victim == Cache::kMaxCacheEntries) {
                // Every slot is in flight. Recheck for a concurrent hit too.
                cache.space.wait(lock);
                continue;
            }
            job = std::make_shared<Cache::Entry>();
            job->device = device;
            job->root = std::move(rootPin);
            job->byteStride = effectiveByteStride;
            job->descCount = descCount;
            job->descHash = hash;
            std::memcpy(job->descs.data(), descs.data(), descBytes);
            ownerSlot = victim;
            retired = std::exchange(cache.entries[victim], job);
            cache.nextEvict = (victim + 1) % cache.entries.size();
            break;
        }
    }

    if (ownerSlot != Cache::kMaxCacheEntries) {
        // Insert before creating. A teardown can detach this job, but its
        // completion can never republish a signature into a newer generation.
        const D3D12_COMMAND_SIGNATURE_DESC nativeDesc{effectiveByteStride, descCount, descs.data(), 0u};
        ComPtr<ID3D12CommandSignature> created;
        try {
            if (SUCCEEDED(device->CreateCommandSignature(
                    &nativeDesc, translatedRoot, IID_PPV_ARGS(created.GetAddressOf())))) {
                job->cmdSig = std::move(created);
            }
        } catch (...) {
            // All joiners must wake even if a host wrapper throws.
        }
        {
            const std::lock_guard lock(cache.mutex);
            if (!job->cmdSig && cache.entries[ownerSlot] == job) cache.entries[ownerSlot].reset();
            job->complete.store(true, std::memory_order_release);
        }
        job->complete.notify_all();
        // Several blocked callers can share the newly completed key.
        cache.space.notify_all();
    } else {
        job->complete.wait(false, std::memory_order_acquire);
    }
    if (!job->cmdSig) return false;
    slots[nextSlot++ % slots.size()] = {epoch, hash, job};
    outCmdSig = job->cmdSig;
    return true;
}
catch (...) {
    outCmdSig.Reset();
    return false;
}

void ReleaseTranslatedIndirectCachesForDevice(ID3D12Device* device) noexcept
{
    if (!device) return;
    GetTranslatedComputeIndirectSigCache().ReleaseForDevice(device);
    GetIndirectClampPassCache().ReleaseForDevice(device);
}

} // namespace translated_gfx_detail

void ScarlettCommandList::FinalizeTranslatedIndirectScratch() noexcept
{
    if (desktop && !closed) RestoreTextureStates();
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
        using ProbeKind = pc_compat::ScarlettIndirectClampPass::ArgumentProbeKind;
        const auto probeKind = indirectClampScratch->ProbeKind();
        const auto* side = probeKind == ProbeKind::Compute ? cmdlist_core_detail::FindSideState(this) : nullptr;
        // A predicate bound after the recorded dispatch can also suppress the readback copy.
        const bool allowCopy = probeKind != ProbeKind::Compute ||
            (!externalNativeUnwrapActive && (!side || !side->predicationBuffer));
        const bool sampleBudget = allowCopy && sync_diag::ActiveRing() &&
            (probeKind != ProbeKind::None || (probeSequence.fetch_add(1u, std::memory_order_relaxed) & 31u) == 0u);
        ComPtr<ID3D12Resource> probe(indirectClampScratch->BudgetProbe(recordingGeneration));
        if (sampleBudget && !probe) {
            probe = indirectClampPass->CreateBudgetProbe();
            if (probe && !computeRecording.RetainExternalObject(probe.Get())) probe.Reset();
        }
        indirectClampPass->FinalizeListToCommon(desktop.Get(), *indirectClampScratch, probe.Get());
    }
}

bool ScarlettCommandList::TryRecordTranslatedExecuteIndirect(
    void* cmdSig, UINT maxCount, void* argBuffer, UINT64 argOffset,
    void* countBuffer, UINT64 countOffset) noexcept
{
    GetPhaseProfileCounters().indirectRecordingAttempts.fetch_add(1ull);
    // Signature and buffer checks run before resolving the target. Preserve
    // failures there as well as on a rejected first chunk of a native draw.
    const auto& activeGraphics=graphicsRecording.Active();
    const bool nativeDraw=!lastPipelineWasCompute && activeGraphics &&
        activeGraphics->translatedPlan && activeGraphics->translatedPlan->nativeLayout;
    // A bad argument range or an unmappable constant prefix can fail before
    // the dispatch binder runs. Preserve those errors on native CS lists too.
    const auto& activeCompute=computeRecording.ActivePso();
    const bool nativeDispatch=lastPipelineWasCompute && activeCompute &&
        activeCompute->translatedPlan && activeCompute->translatedPlan->RequiresNativeViews();
    const auto skipIndirect = [&](IndirectSkipBucket bucket, bool poisonList = false,
                                  const char* reason = nullptr) noexcept -> bool {
        if (desktop) RestoreTextureStates();
        RecordIndirectSkip(bucket);
        if (!poisonList && !nativeDraw && !nativeDispatch) return true;
        if (SUCCEEDED(recordingStatus)) {
            RecordFailure("ExecuteIndirectX: recording rejected", 0x1E8, _ReturnAddress(),
                          E_NOTIMPL, maxCount, static_cast<UINT64>(bucket), 0ull, reason);
        }
        return false;
    };
    if (closed || FAILED(recordingStatus) || !desktop || !cmdSig || !argBuffer) {
        return skipIndirect(IndirectSkipBucket::ClosedOrNull, /*poisonList=*/true);
    }
    if (maxCount == 0u) return true;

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
    const UINT64 argumentBytes = static_cast<UINT64>(maxCount) * sigMeta.byteStride;
    if (!ResolveIndirectBufferResource(
            *this, argBuffer, argOffset, static_cast<UINT64>(sigMeta.byteStride), argumentBytes, resolvedArg)) {
        return skipIndirect(IndirectSkipBucket::ArgResolve);
    }
    ResolvedIndirectBuffer resolvedCount{};
    if (hasCount &&
        !ResolveIndirectBufferResource(*this, countBuffer, countOffset, sizeof(UINT), sizeof(UINT), resolvedCount)) {
        return skipIndirect(IndirectSkipBucket::CountResolve);
    }

    const UINT64 availRecords64 = resolvedArg.remainingBytes / static_cast<UINT64>(sigMeta.byteStride);
    const UINT64 countBytes = hasCount ? sizeof(UINT) : 0u;
    const UINT64 scratchCapRecords64 = (kMaxIndirectClampScratchBytes - countBytes) / sigMeta.byteStride;
    const UINT64 clampCapRecords64 = static_cast<UINT64>(pc_compat::ScarlettIndirectClampPass::kMaxBatchTotalRecords);
    const UINT64 hardCapRecords64 = (std::min)(scratchCapRecords64, clampCapRecords64);
    if (availRecords64 == 0ull || hardCapRecords64 == 0ull) {
        return skipIndirect(IndirectSkipBucket::ArgResolve);
    }
    constexpr UINT64 kXboxMaxIndirectCommandCount = 65535ull;
    const UINT64 totalRecords64 = static_cast<UINT64>(maxCount);
    if (totalRecords64 > kXboxMaxIndirectCommandCount || totalRecords64 > availRecords64) {
        RecordFailure("ExecuteIndirectX: argument range too small or count invalid", 0x1E8,
                      _ReturnAddress(), E_INVALIDARG, maxCount, availRecords64);
        return skipIndirect(IndirectSkipBucket::SizeLimit, /*poisonList=*/true);
    }
    const UINT firstChunkMaxCount = static_cast<UINT>((std::min)(totalRecords64, hardCapRecords64));
    if (resolvedArg.recordedUmaGpuCopy) NotifyIndirectClampBarrierOrWrite(resolvedArg.resource.Get());
    if (resolvedCount.recordedUmaGpuCopy) NotifyIndirectClampBarrierOrWrite(resolvedCount.resource.Get());

    const D3D12_COMMAND_LIST_TYPE listType = desktop->GetType();
    const bool isComputeDispatch = (kind == pc_compat::IndirectArgumentKind::Dispatch);
    // A DEFAULT buffer can receive GPU copies even without UAV flags. Use the
    // same heap test as the clamp pass when selecting the live-batch epoch.
    const bool allInputsGpuImmutableUpload =
        resolvedArg.isUploadHeap && (!hasCount || resolvedCount.isUploadHeap);
    IndirectClampContext clampCtx{
        preparedSig, resolvedArg, resolvedCount, hasCount,
        isComputeDispatch, allInputsGpuImmutableUpload, countBytes, {1u, 1u, 1u}
    };

    // Path 1: Indirect Compute Dispatch
    if (isComputeDispatch) {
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
            char failureDetails[192]{};
            FormatDemandedComputeFailureDetails(lazyResolveHr, curTitlePso, activeComputePso.get(), failureDetails);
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
                    maxCount, 0ull, 0ull, failureDetails);
                return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
            }
            RecordFailure("ExecuteIndirectX: demanded compute PSO unavailable", 0x1E8, _ReturnAddress(),
                FAILED(lazyResolveHr) ? lazyResolveHr : E_FAIL, maxCount, 0ull, 0ull, failureDetails);
            return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
        }
        const auto& computePlan = *activeComputePso->translatedPlan;
        if (computePlan.memory.Required() && preparedSig.hasConstantArgs) {
            // Page preparation scans CPU-staged root constants. A GPU prefix
            // can replace an address, and the plan has no proof identifying
            // which words are safe to omit from that dependency scan.
            RecordFailure("ExecuteIndirectX: GPU constant pages", 0x1E8,
                          _ReturnAddress(), E_NOTIMPL, maxCount);
            return skipIndirect(IndirectSkipBucket::RootArgsOrStride, /*poisonList=*/true);
        }
        if (computePlan.memory.Required() && !translatedPageDirectory) {
            pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters()
                .skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            RecordFailure("ExecuteIndirectX: slot-memory backing unavailable", 0x1E8,
                          _ReturnAddress(), E_NOTIMPL, maxCount);
            return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
        }
        if (preparedSig.xboxDispatchX ||
            (sigMeta.staticDispatchFlags & pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions) != 0u) {
            clampCtx.threadGroupSize = activeComputePso->guestThreadGroupDimensions;
            // DispatchX can mix group-count and thread-count records in GPU memory.
            // Only a static thread-count signature can reject the entire batch here.
            if (!preparedSig.xboxDispatchX && clampCtx.threadGroupSize == std::array<UINT, 3>{}) {
                RecordFailure("ExecuteIndirectX: missing compute thread group dimensions", 0x1E8,
                              _ReturnAddress(), E_NOTIMPL, maxCount);
                return skipIndirect(IndirectSkipBucket::ComputeNoPso, /*poisonList=*/true);
            }
        }
        // Wide X indirect expansion (P04): capable plans with plain dispatch
        // records (no title constant args, no payload prefix) expand at clamp
        // time into segment records carrying the group-offset constant.
        UINT wideUdIndex = UINT_MAX;
        bool wideExpand = false;
        if (!preparedSig.hasConstantArgs && preparedSig.payloadOffset == 0u &&
            sigMeta.constantArgCount == 0u) {
            const auto& csPlanWide = activeComputePso->translatedPlan->cs;
            if (csPlanWide.UsesSpecialUserData(
                    pc_compat::translated_shader_cache::kUserDispatchGroupOffsetX)) {
                for (const auto& u : csPlanWide.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                        u.otherCode == pc_compat::translated_shader_cache::kUserDispatchGroupOffsetX) {
                        wideUdIndex = u.index;
                        break;
                    }
                }
                wideExpand = wideUdIndex != UINT_MAX;
            }
        }
        if (wideExpand) {
            clampCtx.wideExpand = true;
            clampCtx.dstStrideBytes = pc_compat::ScarlettIndirectClampPass::kWideDstStrideBytes;
        }
        ID3D12CommandSignature* effectiveComputeCmdSig = preparedSig.nativeCmdSig.Get();
        ComPtr<ID3D12CommandSignature> translatedComputeCmdSig;
        std::span<const CommandSignatureMeta::ConstantArg> guestConstantArgs;
        if (preparedSig.hasConstantArgs || wideExpand) {
            ComPtr<ID3D12Device> devHold;
            ID3D12Device* dev = ResolveDesktopDevice(*this, devHold);
            if (!ResolveTranslatedComputeIndirectCommandSignature(
                    dev, activeComputePso->translatedRoot.Get(),
                    activeComputePso->translatedPlan->cs, sigMeta, translatedComputeCmdSig,
                    wideExpand, wideUdIndex)) {
                return skipIndirect(IndirectSkipBucket::RootArgsOrStride);
            }
            effectiveComputeCmdSig = translatedComputeCmdSig.Get();
        }
        if (preparedSig.hasConstantArgs) {
            // The signature remap already checked the descriptor count and
            // each mapped word. Also prove those ranges exist in the bound
            // guest root before treating the prefix as a source of values.
            guestConstantArgs = std::span(sigMeta.constantArgs).first(sigMeta.constantArgCount);
            const auto root = computeRecording.ActiveRoot();
            for (const auto& arg : guestConstantArgs) {
                if (!root || !root->Accepts32BitConstants(arg.rootParameterIndex,
                        arg.num32BitValuesToSet, arg.destOffsetIn32BitValues)) {
                    RecordFailure("ExecuteIndirectX: GPU root constant range", 0x1E8,
                                  _ReturnAddress(), E_INVALIDARG, arg.rootParameterIndex,
                                  arg.destOffsetIn32BitValues, arg.num32BitValuesToSet);
                    return skipIndirect(IndirectSkipBucket::RootArgsOrStride, /*poisonList=*/true);
                }
            }
        }
        if (!computeRecording.RetainExternalObject(effectiveComputeCmdSig)) {
            RecordFailure("ExecuteIndirectX: retain command signature", 0x1E8,
                          _ReturnAddress(), E_OUTOFMEMORY, maxCount);
            return skipIndirect(IndirectSkipBucket::ExecFail, /*poisonList=*/true);
        }
        if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT) RestoreTextureStates();

        const auto* const preResolvedCompute = binding_detail::AcquirePreResolvedComputeBinding(
            activeComputePso->translatedPlan, computeRecording.ActiveRoot());
        const auto computeAccess = preResolvedCompute
            ? preResolvedCompute->access
            : pc_compat::scarlett_compute::ClassifyComputeResourceAccess(
                  computePlan, computePlan.cs.psv0);
        const bool allowBatchOpen = allInputsGpuImmutableUpload || !computeAccess.opaqueBufferUavAccess;

        IndirectSkipBucket computeFailBucket = IndirectSkipBucket::ExecFail;
        bool computeHasRecordedChunk = false;
        const bool computeOk = ExecuteClampedIndirectChunks(
            *this, clampCtx, totalRecords64, hardCapRecords64, allowBatchOpen, computePlan.sourceSha256.data(),
            [&](UINT chunkCount, UINT64, UINT64 chunkArgBytes, UINT64 clampedOffset,
                bool appendedClamp, bool, IndirectSkipBucket& failBucket) noexcept -> bool {
                bool mayMutateLiveBatchInputs = false;
                const bool ok = TryRecordTranslatedIndirectCompute(
                    effectiveComputeCmdSig,
                    wideExpand ? chunkCount * pc_compat::ScarlettIndirectClampPass::kWideSegmentCount : chunkCount,
                    indirectClampScratch->Arguments(), clampedOffset,
                    hasCount ? indirectClampScratch->Arguments() : nullptr,
                    hasCount ? clampedOffset + chunkArgBytes : 0ull,
                    &mayMutateLiveBatchInputs, guestConstantArgs, wideExpand);
                if (!ok) {
                    NotifyIndirectClampBarrierOrWrite(nullptr);
                    g_translatedIndirectSkipBreakdown.execFailCompute.fetch_add(1ull, std::memory_order_relaxed);
                    failBucket = IndirectSkipBucket::ExecFail;
                    return false;
                }
                // Constant arguments use the signature remapped to the PC root layout.
                TraceIndirectExecution(
                    *this, clampCtx, effectiveComputeCmdSig, chunkCount, clampedOffset, appendedClamp);
                GetPhaseProfileCounters().indirectComputeChunks.fetch_add(1ull);
                if (mayMutateLiveBatchInputs && indirectClampScratch->HasOpenLiveBatch() &&
                    !indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly()) {
                    g_translatedIndirectCounters.computeBatchClosedForWrite.fetch_add(1ull, std::memory_order_relaxed);
                    // TryRecordTranslatedIndirectCompute already emitted/enqueued post-dispatch UAV
                    // barriers (flushed before the next clamp); close the live batch without bumping
                    // indirectClampBarrierEpoch into a duplicate global MakeUavBarrier(nullptr).
                    hasUnrestoredDefaultWrite = true;
                    indirectClampScratch->CloseLiveBatch();
                }
                return true;
            },
            computeFailBucket, computeHasRecordedChunk);
        if (!computeOk) return skipIndirect(computeFailBucket, computeHasRecordedChunk);
        // This is the title call boundary, not a host chunk boundary. Keep
        // inherited words and unrelated parameters intact. A synthetic wide-X
        // offset was never in the title's constants and is not in this span.
        constexpr std::array<UINT32, pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam> zeros{};
        for (const auto& arg : guestConstantArgs) {
            const HRESULT hr = computeRecording.StageRoot32BitConstants(arg.rootParameterIndex,
                std::span(zeros).first(arg.num32BitValuesToSet), arg.destOffsetIn32BitValues);
            if (FAILED(hr)) {
                RecordFailure("ExecuteIndirectX: reset GPU root constants", 0x1E8, _ReturnAddress(),
                              hr, arg.rootParameterIndex, arg.destOffsetIn32BitValues);
                return skipIndirect(IndirectSkipBucket::ExecFail, /*poisonList=*/true);
            }
        }
        g_translatedIndirectCounters.execDispatch.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    // Path 2: Indirect Graphics / Mesh (DrawInstanced, DrawIndexed, DispatchMesh)
    const bool isMesh = (kind == pc_compat::IndirectArgumentKind::DispatchMesh);
    const bool isIndexed = (kind == pc_compat::IndirectArgumentKind::DrawIndexed);
    const auto& binding = graphicsRecording.Active();
    if (!graphicsPipelineIdentity || !binding || listType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return skipIndirect(IndirectSkipBucket::GfxNoPso, /*poisonList=*/true);
    }
    const auto target = ResolveDemandedGraphicsPipeline(*this, *binding, true);
    if (target.overlayOwner) {
        (void)graphicsRecording.RetainOverlay(target.overlayOwner);
    }
    auto* targetPso = target.pipeline;
    auto* targetRoot = target.root;
    const auto* targetPlan = target.plan;
    if (!targetPso || !targetRoot || !targetPlan) {
        if (FAILED(target.failure)) {
            RecordFailure("ExecuteIndirectX: demanded graphics PSO unavailable", 0x1E8,
                          _ReturnAddress(), target.failure, maxCount);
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
    if (PrepareTranslatedGraphicsHeaps(*this, plan, boundViewHeap, boundSamplerHeap, fallbackSamplerHeap)) {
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
    if (!PrepareTranslatedGraphicsState(*this, synthCmd, plan, boundViewHeap, ready, &reason)) {
        return skipIndirect(IndirectSkipBucket::GfxState, FAILED(recordingStatus));
    }
    const bool gpuRectList = !isMesh && gfx::IsXboxRectListTopology(topology);
    if (!isMesh && gpuRectList != target.rectListExpandedByGs) {
        return skipIndirect(IndirectSkipBucket::GfxState);
    }
    if (!isMesh && (ready.topology != topology || topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)) {
        return skipIndirect(IndirectSkipBucket::GfxState);
    }
    if (!isMesh && IsConsoleQuadListTopology(topology)) {
        // The clamp pass preserves DRAW's four words. Even a shader with
        // no IA attributes observes SV_VertexID and needs indices 012023.
        // A GPU count cannot drive the direct draw's CPU index expansion.
        return skipIndirect(IndirectSkipBucket::GfxState, /*poisonList=*/true);
    }
    NativeGraphicsInputs inputs{};
    if (!isMesh) {
        UINT firstVb = 0u, vbCount = 0u;
        if (!StageTranslatedVertexBuffers(inputs, *this, plan, GetBuiltinProviderScratch().vbViews, firstVb, vbCount)) {
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
        ready.firstVertexBufferSlot = firstVb;
        ready.vertexBuffers = vbCount
            ? std::span<const D3D12_VERTEX_BUFFER_VIEW>(GetBuiltinProviderScratch().vbViews.data() + firstVb, vbCount)
            : std::span<const D3D12_VERTEX_BUFFER_VIEW>{};
        if (isIndexed && !StageTranslatedIndexBuffer(*this, ready.indexBuffer, &inputs.index)) {
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
    }
    TranslatedResolvers resolvers{*this, ready, nullptr, plan};
    resolvers.isIndirect = true;
    gfx::TranslatedDrawContext ctx{};
    RetainedDrawBindingsMark retainMark{};
    if (PrepareTranslatedDrawContextAndRetain(
            *this, resolvers, ready, plan, targetPso, targetRoot,
            boundViewHeap, boundSamplerHeap, fallbackSamplerHeap, gpuRectList,
            ctx, retainMark) != PreparedDrawContextStatus::Ok) {
        return skipIndirect(IndirectSkipBucket::GfxState);
    }
    if (!computeRecording.RetainExternalObject(preparedSig.nativeCmdSig.Get())) {
        RecordFailure("ExecuteIndirectX: retain command signature", 0x1E8,
                      _ReturnAddress(), E_OUTOFMEMORY, maxCount);
        return skipIndirect(IndirectSkipBucket::GfxState, /*poisonList=*/true);
    }

    const auto batchUavAccess = gfx::ClassifyGraphicsUavAccess(plan);
    const bool allowBatchForDraw = allInputsGpuImmutableUpload || !batchUavAccess.opaque.buffer;
    IndirectSkipBucket gfxFailBucket = IndirectSkipBucket::ExecFail;
    bool gfxHasRecordedChunk = false;
    const bool gfxOk = ExecuteClampedIndirectChunks(
        *this, clampCtx, totalRecords64, hardCapRecords64, allowBatchForDraw, plan.primarySha256.data(),
        [&](UINT chunkCount, UINT64 chunkRecordBase, UINT64 chunkArgBytes, UINT64 clampedOffset,
            bool appendedClamp, bool sampleMesh, IndirectSkipBucket& failBucket) noexcept -> bool {
            if (chunkRecordBase > 0ull) {
                resolvers.umaUavCount = 0u;
                resolvers.aliasTwinWrittenSourceCount = 0u;
                resolvers.cachedTableCount = 0u;
                resolvers.uavShadowSyncCount = 0u;
                resolvers.nativeTextureUavsPrepared = false;
                resolvers.bufferUavWriters.clear();
                resolvers.incompleteTableAccess = false;
            }
            BindTranslatedOutputAndRasterState(*this, plan);
            if (FAILED(recordingStatus)) {
                (void)FinishUavShadowPostSyncForDraw(desktop.Get(), descriptors.get(), /*recorded=*/false, resolvers);
                failBucket = IndirectSkipBucket::GfxState;
                return false;
            }
            if (!inputs.Prepare(*this)) {
                (void)FinishUavShadowPostSyncForDraw(desktop.Get(), descriptors.get(), false, resolvers);
                failBucket = IndirectSkipBucket::GfxState;
                return false;
            }
            PushRecentOpTrace(isMesh ? 5u : 4u, plan.primarySha256.data(), chunkCount,
                              isMesh ? 1u : 0u, isIndexed ? 1u : 0u, clampedOffset, hasCount ? 1u : 0u,
                              plan.hasPs ? plan.psSha256.data() : nullptr, targetPso);
            pc_compat::gpu_pass_profiler::NoteScope(
                gpuPassProfileLease.Get(), desktop.Get(),
                isMesh ? pc_compat::gpu_pass_profiler::PassKind::GfxMeshSha
                       : pc_compat::gpu_pass_profiler::PassKind::GfxDrawSha,
                pc_compat::gpu_pass_profiler::ShaPrefix64(plan.primarySha256.data()));
            ComPtr<ID3D12QueryHeap> queryHeap;
            ComPtr<ID3D12Resource> statsReadback;
            ComPtr<ID3D12Device> captureDevice;
            gfx::IndirectMeshStatistics statistics{};
            if (sampleMesh && IndirectMeshStatisticsRequested()) {
                ID3D12Device* device = ResolveDesktopDevice(*this, captureDevice);
                D3D12_FEATURE_DATA_D3D12_OPTIONS9 options{};
                HRESULT queryStatus = device
                    ? device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &options, sizeof(options)) : E_POINTER;
                if (SUCCEEDED(queryStatus) && !options.MeshShaderPipelineStatsSupported) {
                    queryStatus = DXGI_ERROR_UNSUPPORTED;
                }
                if (SUCCEEDED(queryStatus)) {
                    const D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1, 1u, 0u};
                    queryStatus = device->CreateQueryHeap(&desc, IID_PPV_ARGS(queryHeap.GetAddressOf()));
                    if (SUCCEEDED(queryStatus)) {
                        statsReadback = indirectClampPass->CreateBudgetProbe(/*withMeshStatistics=*/true);
                        if (!statsReadback || !computeRecording.RetainExternalObject(queryHeap.Get()) ||
                            !computeRecording.RetainExternalObject(statsReadback.Get())) {
                            queryStatus = E_OUTOFMEMORY;
                        }
                    }
                }
                if (SUCCEEDED(queryStatus)) {
                    statistics = {queryHeap.Get(), statsReadback.Get(),
                        pc_compat::ScarlettIndirectClampPass::kMeshStatisticsOffset};
                }
            }
            IUnknown* selectedDrawProbe = plan.hasPs
                ? CaptureSelectedGraphicsBefore(*this, plan.psSha256, targetPso, recentOpTotal - 1u,
                    !isMesh && !isIndexed && chunkCount == 1u && !hasCount) : nullptr;
            const bool recorded = gfx::TryRecordTranslatedExecuteIndirect(
                ctx, preparedSig.nativeCmdSig.Get(), chunkCount,
                indirectClampScratch->Arguments(), clampedOffset,
                hasCount ? indirectClampScratch->Arguments() : nullptr,
                hasCount ? clampedOffset + chunkArgBytes : 0ull,
                isMesh, isIndexed, g_translatedIndirectGfxCounters, &reason,
                /*clampDispatchedPso=*/!appendedClamp,
                /*signatureMutatesState=*/false, statistics.heap ? &statistics : nullptr);
            if (recorded) CaptureSelectedGraphicsAfter(*this, selectedDrawProbe);
            if (recorded && sampleMesh && statistics.heap) {
                indirectClampScratch->SetMeshStatisticsProbe(statsReadback.Get());
            }
            (void)FinishUavShadowPostSyncForDraw(desktop.Get(), descriptors.get(), recorded, resolvers);
            EmitMergedPostDrawBarriers(desktop.Get(), recorded, resolvers);
            if (!recorded) {
                NotifyIndirectClampBarrierOrWrite(nullptr);
                RestoreTextureStates();
                if (chunkRecordBase == 0ull) {
                    boundDescriptorHeaps.resize(retainMark.heapsBefore);
                    RollbackDynamicTableLeases(retainMark.leasesBefore);
                }
                if (resolvers.rootFailure) reason = resolvers.rootFailure;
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
            TraceGeometryDrawCoverage(resolvers);
            if (plan.hasPs && ScarlettPassProbeCapture::WantsExposureTarget()) {
                CaptureExposureRtv(*this, plan.psSha256, targetPso);
            }
            NoteTranslatedGraphicsDecayEffects(
                plan, batchUavAccess.writes.Any(), resolvers.recordedUmaUploads,
                resolvers.uavShadowSyncCount > 0u);
            TraceIndirectExecution(
                *this, clampCtx, preparedSig.nativeCmdSig.Get(), chunkCount, clampedOffset, appendedClamp);
            InvalidateIndirectBatchAfterGraphics(*this, plan, resolvers, batchUavAccess);
            MarkCrossFormatAliasSourcesAfterGfxDraw(*this, plan, resolvers, batchUavAccess);
            return true;
        },
        gfxFailBucket, gfxHasRecordedChunk);
    if (!gfxOk) {
        return skipIndirect(gfxFailBucket, gfxHasRecordedChunk, reason);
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
