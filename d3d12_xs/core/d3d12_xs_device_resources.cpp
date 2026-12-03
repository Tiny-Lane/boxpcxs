#include "d3d12_xs_internal.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_resource_bridge.h"
#include "uma/uma_buffer_refresh.h"
#include "../../common/title_hooks_abi.h"
#include "../memory/scarlett_memory_domains.h"
#include "../memory/scarlett_backing_budget.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../memory/scarlett_upload_policy.h"
#include "../scarlett_gpu_written_tracker.h"

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <shared_mutex>

namespace pc_compat::d3d12_internal {

namespace {

// Creation errors must survive title assertions even with hot tracing disabled.
void LogUmaResourceFailure(const char* source, HRESULT hr,
                           const D3D12_RESOURCE_DESC& title,
                           const D3D12_RESOURCE_DESC& native) noexcept
{
    wchar_t path[1024]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, 996u);
    if (!len || len >= 996u) return;
    wcscat_s(path, L".resource_fail.txt");
    char line[512]{};
    const int n = std::snprintf(line, sizeof(line),
        "UMA src=%s hr=0x%08lX dim=%u width=%llu height=%u depth=%u mip=%u "
        "titleFmt=%u nativeFmt=%u titleFlags=0x%X nativeFlags=0x%X titleSamples=%u nativeSamples=%u layout=%u alignment=%llu\n",
        source, static_cast<DWORD>(hr), static_cast<UINT>(title.Dimension),
        static_cast<unsigned long long>(title.Width), title.Height, static_cast<UINT>(title.DepthOrArraySize),
        static_cast<UINT>(title.MipLevels), static_cast<UINT>(title.Format), static_cast<UINT>(native.Format),
        static_cast<UINT>(title.Flags), static_cast<UINT>(native.Flags), title.SampleDesc.Count,
        native.SampleDesc.Count, static_cast<UINT>(title.Layout),
        static_cast<unsigned long long>(title.Alignment));
    if (n <= 0) return;
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(file, line, static_cast<DWORD>((std::min)(static_cast<size_t>(n), sizeof(line) - 1)), &written, nullptr);
        CloseHandle(file);
    }
}

HRESULT ReserveScarlettDisplayMemory(SIZE_T bytes, void** memory) noexcept
{
    if (!memory) {
        return E_POINTER;
    }
    *memory = nullptr;
    const BoxPcXsTitleHooksV1* hooks = BoxPcXsLoadTitleHooksFromEnv();
    if (!hooks ||
        hooks->abiVersion != kBoxPcXsTitleHooksAbiVersion ||
        hooks->structSize < offsetof(BoxPcXsTitleHooksV1, reserveDisplayMemory) +
                                sizeof(hooks->reserveDisplayMemory) ||
        !hooks->reserveDisplayMemory) {
        return E_NOTIMPL;
    }
    return hooks->reserveDisplayMemory(bytes, memory);
}


bool IsLocalL1Heap(const D3D12_HEAP_PROPERTIES& heap) noexcept
{
    if (heap.Type == D3D12_HEAP_TYPE_DEFAULT ||
        heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
        return true;
    }
    return heap.Type == D3D12_HEAP_TYPE_CUSTOM &&
           heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L1;
}

constexpr D3D12_HEAP_PROPERTIES kSharedL0HeapProps{
    D3D12_HEAP_TYPE_CUSTOM,
    D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
    D3D12_MEMORY_POOL_L0,
    1u,
    1u};

// Validates that [addr, addr + byteSize) is a 64 KiB-aligned, fully committed MEM_PRIVATE
// readable span. ScarlettInPlaceHeap::OpenFromAddress accepts both MEM_PRIVATE and MEM_MAPPED
// and rounds unaligned subranges, so PrivateAddress callers enforce this boundary explicitly
// to avoid importing unowned/remappable MEM_MAPPED dynamic pools directly.
bool IsEligiblePrivateCommitted64KBuffer(
    const void* addr,
    UINT64 byteSize,
    bool forbidWriteCombine) noexcept
{
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    if (!addr || byteSize == 0ull ||
        (start % pc_compat::ScarlettInPlaceHeap::kAlignmentBytes) != 0u ||
        (byteSize % pc_compat::ScarlettInPlaceHeap::kAlignmentBytes) != 0ull ||
        byteSize > static_cast<UINT64>(static_cast<SIZE_T>(-1) - start)) {
        return false;
    }
    const std::uintptr_t end = start + static_cast<SIZE_T>(byteSize);
    const void* allocationBase = nullptr;
    for (std::uintptr_t cursor = start; cursor < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi))) {
            return false;
        }
        if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE) {
            return false;
        }
        if (!allocationBase) {
            allocationBase = mbi.AllocationBase;
        }
        if (mbi.AllocationBase != allocationBase) {
            return false;
        }
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
            return false;
        }
        const DWORD baseProt = mbi.Protect & 0xFFu;
        const bool readable =
            baseProt == PAGE_READONLY || baseProt == PAGE_READWRITE ||
            baseProt == PAGE_WRITECOPY || baseProt == PAGE_EXECUTE_READ ||
            baseProt == PAGE_EXECUTE_READWRITE || baseProt == PAGE_EXECUTE_WRITECOPY;
        if (!readable) {
            return false;
        }
        if (forbidWriteCombine && (mbi.Protect & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0u) {
            return false;
        }
        const auto regBase = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0u ||
            mbi.RegionSize > (static_cast<SIZE_T>(-1) - regBase) ||
            regBase + mbi.RegionSize <= cursor) {
            return false;
        }
        cursor = regBase + mbi.RegionSize;
    }
    return true;
}

UINT64 ComputeActualCommittedBytes(
    ID3D12Device& device, ID3D12Resource& resource, UINT64 fallbackBytes) noexcept
{
    const D3D12_RESOURCE_DESC actualDesc = resource.GetDesc();
    if (actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return actualDesc.Width;
    }
    const auto allocInfo = device.GetResourceAllocationInfo(0u, 1u, &actualDesc);
    if (allocInfo.SizeInBytes != 0ull && allocInfo.SizeInBytes != UINT64_MAX) {
        return allocInfo.SizeInBytes;
    }
    return (fallbackBytes != UINT64_MAX) ? fallbackBytes : 0ull;
}

void NameScarlettDebugResource(
    ID3D12Resource* resource, const D3D12_RESOURCE_DESC& desc, const wchar_t* allocation) noexcept
{
    if (!resource ||
        (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
                       D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) == 0) {
        return;
    }
    static std::atomic<int> s_debugLayerActive{-1};
    int active = s_debugLayerActive.load(std::memory_order_acquire);
    if (active < 0) {
        bool on = Enabled(L"PC_COMPAT_D3D12_DEBUG");
        if (!on) {
            ComPtr<ID3D12Device> dev;
            ComPtr<ID3D12InfoQueue> iq;
            if (SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev &&
                SUCCEEDED(dev.As(&iq)) && iq) {
                on = true;
            }
        }
        active = on ? 1 : 0;
        s_debugLayerActive.store(active, std::memory_order_release);
    }
    if (active == 0) {
        return;
    }
    wchar_t label[100]{};
    swprintf_s(label, L"Scarlett %ls dim=%u extent=%llux%u fmt=%u flags=0x%X",
        allocation, static_cast<UINT>(desc.Dimension), static_cast<unsigned long long>(desc.Width),
        desc.Height, static_cast<UINT>(desc.Format), static_cast<UINT>(desc.Flags));
    static_cast<void>(resource->SetName(label));
}

const D3D12_CLEAR_VALUE* ResolveEffectiveScarlettClearValue(
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_RESOURCE_DESC* scarlettDesc,
    const D3D12_CLEAR_VALUE* requested,
    D3D12_CLEAR_VALUE& outClear) noexcept
{
    if (const D3D12_CLEAR_VALUE* sanitized =
            pc_compat::SanitizeScarlettClearValue(nativeDesc, requested, outClear)) {
        return sanitized;
    }
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return nullptr;
    }
    const bool hasRt = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool hasDs = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if (hasRt == hasDs) {
        return nullptr;
    }
    D3D12_CLEAR_VALUE translatedReq{};
    const D3D12_CLEAR_VALUE* translatedReqPtr = nullptr;
    if (requested && pc_compat::detail::SehCopyCurrentProcessMemory(
                         &translatedReq, requested, sizeof(translatedReq))) {
        translatedReq.Format = pc_compat::TranslateScarlettFormatToDesktop(
            translatedReq.Format,
            hasDs ? pc_compat::ScarlettFormatUse::DepthStencil
                  : pc_compat::ScarlettFormatUse::RenderTarget);
        translatedReqPtr = &translatedReq;
    }
    DXGI_FORMAT preferredViewFmt = DXGI_FORMAT_UNKNOWN;
    if (scarlettDesc && scarlettDesc->Format != DXGI_FORMAT_UNKNOWN) {
        preferredViewFmt = pc_compat::TranslateScarlettFormatToDesktop(
            scarlettDesc->Format,
            hasDs ? pc_compat::ScarlettFormatUse::DepthStencil
                  : pc_compat::ScarlettFormatUse::RenderTarget);
    }
    return pc_compat::ResolveScarlettOptimizedClearValue(
        nativeDesc, translatedReqPtr, outClear, preferredViewFmt);
}

struct LazyUmaMaterializerContext {
    ComPtr<ID3D12Device> desktopDevice;
    std::weak_ptr<ResourceLifecycleState> lifecycleState;
    std::weak_ptr<pc_compat::ScarlettUmaUploader> umaUploader;
    D3D12_RESOURCE_DESC scarlettDesc{};
    D3D12_HEAP_PROPERTIES baseHeap{};
    D3D12_RESOURCE_STATES baseInitialState = D3D12_RESOURCE_STATE_COMMON;
    std::optional<D3D12_HEAP_PROPERTIES> requestedHeapProperties;
    UINT64 titleMetadataBytes = 0ull;
    pc_compat::MemoryArchitecture cachedArch{};
    bool hasCachedArch = false;
    bool isDefaultHeap = true;
    bool isUmaDevice = false;
    bool hasScarlettTexLayout = false;
    UINT64 scarlettTexLayoutTotalBytes = 0ull;
    UINT64 backingBytes = 0ull;
};

// Native lifetime callback: only pointer-keyed metadata here. Never call
// methods on the dying object or release descriptor/page-directory owners
// from inside its final COM destruction.
void RetireNativeResourceIdentity(void* ctx, ID3D12Resource* native) noexcept
{
    pc_compat::GpuWrittenResourceTracker::Instance().RetireNativeResource(native);
    if (auto* state = static_cast<ResourceLifecycleState*>(ctx)) {
        state->nativeBufferGpuVas.Unregister(native);
    }
}

HRESULT MaterializeLazyUmaResource(
    void* rawCtx,
    pc_compat::ScarlettResource& self,
    ComPtr<ID3D12Resource>& outNative,
    UINT64& outAccountedBytes,
    bool& outIsL1) noexcept
{
    outNative.Reset();
    outAccountedBytes = 0ull;
    outIsL1 = false;

    auto* ctx = static_cast<LazyUmaMaterializerContext*>(rawCtx);
    if (!ctx || !ctx->desktopDevice) {
        return E_INVALIDARG;
    }

    auto life = ctx->lifecycleState.lock();
    auto budget = life ? life->vramBudget.lock() : nullptr;
    auto srvBacking = life ? life->srvBacking.lock() : nullptr;

    D3D12_RESOURCE_DESC native = self.PlannedNativeDesc();
    D3D12_HEAP_PROPERTIES heap = ctx->baseHeap;
    D3D12_RESOURCE_STATES initialState = ctx->baseInitialState;
    const UINT64 estBytes = self.EstimatedBytes();
    const bool isRtOrDs =
        (native.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    const bool isBuffer = (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool explicitTitleUav =
        (ctx->scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;

    // Preserve the title address contract. Only disable the InPlace strategy:
    // a deferred committed resource cannot acquire an imported heap here.
    // Query the live XMem mapping again rather than keeping stale placement
    // hints across a potentially long deferred lifetime.
    pc_compat::ScarlettResourcePlacementRequest placeReq{};
    placeReq.dimension = native.Dimension;
    placeReq.flags = native.Flags;
    placeReq.byteSize = estBytes;
    placeReq.hasTitleAddress = self.TitleAddress() != 0ull;
    placeReq.requestedHeapProperties = ctx->requestedHeapProperties;
    placeReq.gpuWrite = isRtOrDs || explicitTitleUav;
    placeReq.isLongLivedPool = isBuffer && estBytes >= 256ull * 1024ull;
    if (placeReq.hasTitleAddress && ctx->titleMetadataBytes) {
        placeReq.xmem = pc_compat::QueryScarlettXMemRegionMetadata(
            self.TitleAddress(), ctx->titleMetadataBytes);
    }
    const auto headroom = pc_compat::QueryDynamicGpuUploadHeadroom(
        ctx->desktopDevice.Get(), budget.get(), 8ull * 1024ull * 1024ull);
    const auto placement = pc_compat::EvaluateScarlettResourcePlacementFromHeadroom(
        headroom,
        placeReq,
        pc_compat::ScarlettInPlaceHeapMode::Disabled,
        /*staticGraphicsInPlaceEnabled=*/false,
        /*inPlaceUavOptIn=*/false,
        ctx->hasCachedArch ? &ctx->cachedArch : nullptr);
    if (placement.shouldReclaimL1 && budget) {
        budget->TriggerReclaimIfNeeded(estBytes);
    }
    if (placement.placement.primary.has_value()) {
        heap = *placement.placement.primary;
        initialState = placement.initialState;
    }

    ComPtr<ID3D12Resource> created;
    bool reclaimedForOom = false;
    const auto createWithOomFallback = [&](const D3D12_RESOURCE_DESC& descAttempt,
                                           D3D12_RESOURCE_STATES stateAttempt,
                                           const D3D12_CLEAR_VALUE* clearAttempt) noexcept -> HRESULT {
        created.Reset();
        HRESULT createHr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
            *ctx->desktopDevice.Get(), heap, D3D12_HEAP_FLAG_NONE, descAttempt,
            stateAttempt, clearAttempt, ctx->scarlettDesc.Format,
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(createHr) && heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
            heap = ctx->baseHeap;
            initialState = ctx->baseInitialState;
            created.Reset();
            createHr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                *ctx->desktopDevice.Get(), heap, D3D12_HEAP_FLAG_NONE, descAttempt,
                initialState, clearAttempt, ctx->scarlettDesc.Format,
                IID_PPV_ARGS(created.GetAddressOf()));
        }
        if (createHr == E_OUTOFMEMORY && heap.Type == D3D12_HEAP_TYPE_DEFAULT) {
            if (!reclaimedForOom && budget) {
                reclaimedForOom = true;
                budget->RefreshMemoryInfo(true);
                if (!budget->TriggerReclaimIfNeeded(estBytes) && srvBacking) {
                    const UINT64 liveTex = srvBacking->LiveUmaTextureBytes();
                    srvBacking->TrimUmaTexturesTo(liveTex / 2ull);
                    srvBacking->DrainRetiredResources();
                }
                created.Reset();
                createHr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                    *ctx->desktopDevice.Get(), heap, D3D12_HEAP_FLAG_NONE, descAttempt,
                    stateAttempt, clearAttempt, ctx->scarlettDesc.Format,
                    IID_PPV_ARGS(created.GetAddressOf()));
            }
            if (createHr == E_OUTOFMEMORY && !ctx->isUmaDevice) {
                heap = kSharedL0HeapProps;
                initialState = D3D12_RESOURCE_STATE_COMMON;
                created.Reset();
                createHr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                    *ctx->desktopDevice.Get(), heap, D3D12_HEAP_FLAG_NONE, descAttempt,
                    initialState, clearAttempt, ctx->scarlettDesc.Format,
                    IID_PPV_ARGS(created.GetAddressOf()));
            }
        }
        return createHr;
    };

    const auto retryInitialStateForHeap = [&]() noexcept -> D3D12_RESOURCE_STATES {
        if (heap.Type == D3D12_HEAP_TYPE_UPLOAD) {
            return D3D12_RESOURCE_STATE_GENERIC_READ;
        }
        if (heap.Type == D3D12_HEAP_TYPE_READBACK) {
            return D3D12_RESOURCE_STATE_COPY_DEST;
        }
        return D3D12_RESOURCE_STATE_COMMON;
    };

    D3D12_CLEAR_VALUE synthesizedClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = self.PlannedClearValue();
    if (!effectiveClear) {
        effectiveClear = ResolveEffectiveScarlettClearValue(
            native, &ctx->scarlettDesc, nullptr, synthesizedClear);
    }
    HRESULT hr = createWithOomFallback(native, initialState, effectiveClear);
    hr = pc_compat::RetryScarlettOptionalResourceAttributes(
        hr, ctx->scarlettDesc, native, effectiveClear,
        [&](const D3D12_RESOURCE_DESC& candidate, const D3D12_CLEAR_VALUE* retryClear) {
            return createWithOomFallback(candidate, retryInitialStateForHeap(), retryClear);
        });
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }

    const D3D12_RESOURCE_DESC actualDesc = created->GetDesc();
    NameScarlettDebugResource(created.Get(), actualDesc, L"lazy UMA");
    const UINT64 actualBytes =
        ComputeActualCommittedBytes(*ctx->desktopDevice.Get(), *created.Get(), estBytes);
    D3D12_HEAP_PROPERTIES actualHeap = heap;
    static_cast<void>(created->GetHeapProperties(&actualHeap, nullptr));
    const bool placedInL1 = IsLocalL1Heap(actualHeap);
    // All non-buffer DEFAULT/SharedL0 UMA textures are created in D3D12_RESOURCE_STATE_COMMON
    // and rest in COMMON between GPU operations (including CopyTextureRegion/CopyResource on
    // DIRECT lists, where COPY_DEST never decays back to COMMON at ExecuteCommandLists).
    if (actualDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        actualHeap.Type != D3D12_HEAP_TYPE_UPLOAD &&
        actualHeap.Type != D3D12_HEAP_TYPE_READBACK) {
        MarkScarlettClearResource(created.Get());
    }
    const HRESULT chargeHr = pc_compat::ScarlettBackingBudgetTag::AttachResource(
        created.Get(), budget, budget ? actualBytes : 0ull, placedInL1,
        life, &RetireNativeResourceIdentity);
    if (FAILED(chargeHr)) return chargeHr;
    if (budget) {
        const UINT64 deferredBytes = self.LazyDeferredBytes();
        if (deferredBytes > 0ull) {
            budget->RecordLazyUmaFree(deferredBytes);
        }
    }

    // Non-DEFAULT materialized buffers expose native->GetGPUVirtualAddress() to the title.
    if (!ctx->isDefaultHeap && actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && life) {
        const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = created->GetGPUVirtualAddress();
        if (gpuVa != 0ull && actualDesc.Width > 0ull) {
            life->nativeBufferGpuVas.Register(created.Get(), gpuVa, actualDesc.Width);
        }
    }

    // Upload initial CPU UMA contents on first materialization, including UAV-capable
    // textures (UploadTextureNow uses skipIfAllZero=true so blank scratch UAVs skip).
    if (const UINT64 titleVa = self.TitleAddress();
        titleVa != 0ull && ctx->isDefaultHeap &&
        (actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
         (ctx->scarlettDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                     D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) == 0) &&
        (actualDesc.Flags == D3D12_RESOURCE_FLAG_NONE ||
         actualDesc.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
        actualDesc.SampleDesc.Count == 1u) {
        if (auto uploader = ctx->umaUploader.lock()) {
            const void* titlePtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleVa));
            if (actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                actualDesc.Width <= pc_compat::ScarlettUmaUploader::kMaxSingleUploadBytes) {
                static_cast<void>(uploader->UploadBufferNow(*created.Get(), titlePtr, actualDesc.Width));
            } else if (actualDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (ctx->hasScarlettTexLayout && ctx->scarlettTexLayoutTotalBytes <= ctx->backingBytes) {
                    static_cast<void>(uploader->UploadTextureNow(*created.Get(), ctx->scarlettDesc, titlePtr));
                }
            }
        }
    }

    outNative = std::move(created);
    // The native backing owns its budget charge until final COM release.
    outAccountedBytes = 0ull;
    outIsL1 = placedInL1;
    if (actualDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (const UINT64 titleVa = self.TitleAddress();
            titleVa != 0ull && life &&
            ((actualDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0 ||
             (ctx->scarlettDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0)) {
            if (auto shared = life->activePassShared.lock()) {
                const UINT64 spanBytes = (std::max)(ctx->backingBytes, actualBytes);
                const UINT64 endVa = (spanBytes > 0ull && titleVa <= UINT64_MAX - spanBytes)
                    ? (titleVa + spanBytes)
                    : UINT64_MAX;
                shared->InvalidateUmaTextureRange(titleVa, endVa);
                const UINT64 aliasedVa = pc_compat::TranslateScarlettUmaAlias(titleVa);
                if (aliasedVa != 0ull && aliasedVa != titleVa) {
                    const UINT64 aliasEnd = (spanBytes > 0ull && aliasedVa <= UINT64_MAX - spanBytes)
                        ? (aliasedVa + spanBytes)
                        : UINT64_MAX;
                    shared->InvalidateUmaTextureRange(aliasedVa, aliasEnd);
                }
            }
        }
    }
    return S_OK;
}

// Single-SEH-frame input snapshot for WriteShaderResourceViewX.
// Fast path copies 56B of resourceInfo + 64B of D3D12XBOX_SHADER_RESOURCE_VIEW_DESC
// inside ONE __try block, falling back independently on short prefixes.
__declspec(noinline) bool ReadSrvInputsSeh(
    void* dstRes56, uint8_t& outResRead,
    void* dstView64, uint8_t& outViewRead,
    const void* srcRes, const void* srcView) noexcept
{
    outResRead = 0u;
    outViewRead = 0u;
    if (!srcRes || !srcView) {
        return false;
    }
    __try {
        std::memcpy(dstRes56, srcRes, 56u);
        std::memcpy(dstView64, srcView, 64u);
        outResRead = 56u;
        outViewRead = 64u;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    __try {
        std::memcpy(dstRes56, srcRes, 56u);
        outResRead = 56u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try {
        std::memcpy(dstRes56, srcRes, 24u);
        std::memset(static_cast<uint8_t*>(dstRes56) + 24u, 0, 32u);
        outResRead = 24u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
    }
    }
    __try {
        std::memcpy(dstView64, srcView, 64u);
        outViewRead = 64u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try {
            std::memcpy(dstView64, srcView, 48u);
            std::memset(static_cast<uint8_t*>(dstView64) + 48u, 0, 16u);
            outViewRead = 48u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            __try {
                constexpr uint8_t kMinSrvDesc = static_cast<uint8_t>(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC));
                std::memcpy(dstView64, srcView, kMinSrvDesc);
                std::memset(static_cast<uint8_t*>(dstView64) + kMinSrvDesc, 0, 64u - kMinSrvDesc);
                outViewRead = kMinSrvDesc;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                __try {
                    std::memcpy(dstView64, srcView, 32u);
                    std::memset(static_cast<uint8_t*>(dstView64) + 32u, 0, 32u);
                    outViewRead = 32u;
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    return false;
                }
            }
        }
    }
    return true;
}

// Single-SEH-frame input snapshot for WriteUnorderedAccessViewX.
__declspec(noinline) bool ReadUavInputsSeh(
    void* dstRes56, SIZE_T& outResRead,
    void* dstView64, SIZE_T& outViewRead,
    const void* srcRes, const void* srcView) noexcept
{
    outResRead = 0u;
    outViewRead = 0u;
    if (!srcRes || !srcView) {
        return false;
    }
    __try {
        std::memcpy(dstRes56, srcRes, 56u);
        std::memcpy(dstView64, srcView, 64u);
        outResRead = 56u;
        outViewRead = 64u;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    __try {
        std::memcpy(dstRes56, srcRes, 56u);
        outResRead = 56u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try {
            std::memcpy(dstRes56, srcRes, 24u);
            std::memset(static_cast<uint8_t*>(dstRes56) + 24u, 0, 32u);
            outResRead = 24u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }
    __try {
        std::memcpy(dstView64, srcView, 64u);
        outViewRead = 64u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        __try {
            std::memcpy(dstView64, srcView, 48u);
            std::memset(static_cast<uint8_t*>(dstView64) + 48u, 0, 16u);
            outViewRead = 48u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            __try {
                constexpr SIZE_T kMinUavDesc = sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC);
                std::memcpy(dstView64, srcView, kMinUavDesc);
                std::memset(static_cast<uint8_t*>(dstView64) + kMinUavDesc, 0, 64u - kMinUavDesc);
                outViewRead = kMinUavDesc;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
    }
    return true;
}

using pc_compat::descriptor_bridge_detail::NoteSrvSlotInvalidated;

struct alignas(64) SrvWriteDedupCounter {
    std::atomic<UINT64> hits{0};
    std::array<UINT64, 7> padding{};
};

std::array<SrvWriteDedupCounter, 64> g_srvWriteDedupCounters{};

void CountSrvWriteDedupHit() noexcept
{
    const size_t shard = pc_compat::descriptor_bridge_detail::BridgeThreadStripeSeed() &
        (g_srvWriteDedupCounters.size() - 1u);
    g_srvWriteDedupCounters[shard].hits.fetch_add(1u, std::memory_order_relaxed);
}

using pc_compat::view_reconcile_detail::ResolveConcreteViewSliceCount;
inline UINT ResolveConcreteSliceCount(UINT firstSlice, UINT requestedCount, UINT totalSlices) noexcept
{
    return ResolveConcreteViewSliceCount(firstSlice, requestedCount, totalSlices);
}

// Bounded per-device pool of Desktop ALLOW_UNORDERED_ACCESS buffers materialized on demand
// for committed UMA buffer UAVs that were never registered through CreateResourceFromAddressX.
// Uses weak_ptr<ResourceLifecycleState> so stale entries from destroyed devices are pruned
// without creating any COM/device reference cycles.
class UmaBackedUavBufferPool final {
public:
    static constexpr UINT64 kMaxSingleBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kMaxEntries = 256u;

    static UmaBackedUavBufferPool& Instance() noexcept
    {
        static auto* s_pool = new UmaBackedUavBufferPool();
        return *s_pool;
    }

    bool TryMaterializeAndRegister(
        ScarlettDevice* self,
        UINT64 titleAddr,
        UINT64 readableAddr,
        UINT64 requiredBytes) noexcept
    {
        if (!self || !self->desktop || !self->resourceRegistry || !self->lifecycleState ||
            titleAddr == 0ull || requiredBytes == 0ull) {
            return false;
        }
        const UINT64 allocBytes = pc_compat::srv_backing::AlignUp256(requiredBytes);
        if (allocBytes == 0ull || allocBytes > kMaxSingleBytes) {
            return false;
        }

        {
            std::unique_lock<std::mutex> lock(mutex_);
            inFlightCv_.wait(lock, [&]() noexcept {
                return std::find(inFlightAddrs_.begin(), inFlightAddrs_.end(), titleAddr) ==
                       inFlightAddrs_.end();
            });
            PruneExpiredLocked();
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata existing{};
            if (self->resourceRegistry->TryPeekAnyMetadata(
                    titleAddr, existing, D3D12_RESOURCE_DIMENSION_BUFFER)) {
                return true;
            }
            try {
                inFlightAddrs_.push_back(titleAddr);
            } catch (...) {
                return false;
            }
        }
        struct InFlightGuard {
            UmaBackedUavBufferPool& pool;
            UINT64 addr = 0ull;
            ~InFlightGuard() noexcept
            {
                std::lock_guard<std::mutex> lock(pool.mutex_);
                const auto it = std::find(pool.inFlightAddrs_.begin(), pool.inFlightAddrs_.end(), addr);
                if (it != pool.inFlightAddrs_.end()) {
                    pool.inFlightAddrs_.erase(it);
                }
                pool.inFlightCv_.notify_all();
            }
        } inFlightGuard{*this, titleAddr};

        const D3D12_HEAP_PROPERTIES heap{
            D3D12_HEAP_TYPE_DEFAULT,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1u,
            1u};
        const D3D12_RESOURCE_DESC desc{
            D3D12_RESOURCE_DIMENSION_BUFFER,
            0ull,
            allocBytes,
            1u,
            1u,
            1u,
            DXGI_FORMAT_UNKNOWN,
            {1u, 0u},
            D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ComPtr<ID3D12Resource> created;
        const HRESULT hr = self->desktop->CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_COMMON,
            nullptr,
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            return false;
        }

        static_cast<void>(created->SetName(L"Scarlett UMA UAV backing buffer"));
        if (self->umaUploader && readableAddr != 0ull) {
            static_cast<void>(self->umaUploader->UploadBufferNow(
                *created.Get(),
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(readableAddr)),
                allocBytes,
                0ull,
                D3D12_RESOURCE_STATE_COMMON,
                /*skipIfAllZero=*/true));
        }

        std::vector<Entry> evicted;
        bool inserted = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            PruneExpiredLocked();
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata existing{};
            if (self->resourceRegistry->TryPeekAnyMetadata(
                    titleAddr, existing, D3D12_RESOURCE_DIMENSION_BUFFER)) {
                return true;
            }
            while (!entries_.empty() &&
                   (entries_.size() >= kMaxEntries || totalBytes_ + allocBytes > kMaxTotalBytes)) {
                Entry victim = std::move(entries_.front());
                entries_.pop_front();
                totalBytes_ = (totalBytes_ >= victim.bytes) ? (totalBytes_ - victim.bytes) : 0ull;
                try {
                    evicted.push_back(std::move(victim));
                } catch (...) {
                }
            }
            auto reg = self->resourceRegistry->Register(titleAddr, allocBytes, created.Get(), &desc);
            if (reg.Valid()) {
                try {
                    const bool accountBudget = (self->vramBudget != nullptr);
                    entries_.emplace_back(
                        self->lifecycleState,
                        std::move(created),
                        std::move(reg),
                        allocBytes,
                        accountBudget);
                    if (accountBudget) {
                        self->vramBudget->RecordInternalL1Alloc(allocBytes);
                    }
                    totalBytes_ += allocBytes;
                    inserted = true;
                } catch (...) {
                }
            }
        }
        evicted.clear();
        return inserted;
    }

private:
    struct Entry {
        std::weak_ptr<ResourceLifecycleState> lifeWeak;
        ComPtr<ID3D12Resource> resource;
        pc_compat::ScarlettResourceAddressRegistry::Registration registration;
        UINT64 bytes = 0ull;
        bool accountedInBudget = false;

        Entry(std::weak_ptr<ResourceLifecycleState> life,
              ComPtr<ID3D12Resource> res,
              pc_compat::ScarlettResourceAddressRegistry::Registration reg,
              UINT64 entryBytes,
              bool accounted) noexcept
            : lifeWeak(std::move(life)),
              resource(std::move(res)),
              registration(std::move(reg)),
              bytes(entryBytes),
              accountedInBudget(accounted) {}

        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;

        Entry(Entry&& other) noexcept
            : lifeWeak(std::move(other.lifeWeak)),
              resource(std::move(other.resource)),
              registration(std::move(other.registration)),
              bytes(other.bytes),
              accountedInBudget(other.accountedInBudget)
        {
            other.bytes = 0ull;
            other.accountedInBudget = false;
        }

        Entry& operator=(Entry&& other) noexcept
        {
            if (this != &other) {
                ReleaseBudget();
                lifeWeak = std::move(other.lifeWeak);
                resource = std::move(other.resource);
                registration = std::move(other.registration);
                bytes = other.bytes;
                accountedInBudget = other.accountedInBudget;
                other.bytes = 0ull;
                other.accountedInBudget = false;
            }
            return *this;
        }

        ~Entry() noexcept
        {
            ReleaseBudget();
        }

        void ReleaseBudget() noexcept
        {
            if (accountedInBudget && bytes > 0ull) {
                if (auto life = lifeWeak.lock()) {
                    if (auto budget = life->vramBudget.lock()) {
                        budget->RecordInternalL1Free(bytes);
                    }
                }
            }
            accountedInBudget = false;
        }
    };

    void PruneExpiredLocked() noexcept
    {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->lifeWeak.expired()) {
                totalBytes_ = (totalBytes_ >= it->bytes) ? (totalBytes_ - it->bytes) : 0ull;
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable inFlightCv_;
    std::vector<UINT64> inFlightAddrs_;
    std::deque<Entry> entries_;
    UINT64 totalBytes_ = 0ull;
};

void InvalidateUmaTextureCacheForVa(
    ScarlettDevice* self,
    UINT64 titleVa,
    UINT64 spanBytes) noexcept
{
    if (titleVa != 0ull) {
        pc_compat::PurgeCpuUmaTextureAtVa(titleVa);
    }
    const UINT64 effectiveSpan = (spanBytes > 0ull) ? spanBytes : 65536ull;
    if (self && titleVa != 0ull && self->descriptors) {
        self->descriptors->NotifyTitleVaResourceCreated(titleVa, effectiveSpan);
        const UINT64 aliasedVa = pc_compat::TranslateScarlettUmaAlias(titleVa);
        if (aliasedVa != 0ull && aliasedVa != titleVa) {
            self->descriptors->NotifyTitleVaResourceCreated(aliasedVa, effectiveSpan);
        }
    }
    if (!self || titleVa == 0ull || !self->activePassShared) {
        return;
    }
    const UINT64 endVa = (titleVa <= UINT64_MAX - effectiveSpan)
        ? (titleVa + effectiveSpan)
        : UINT64_MAX;
    self->activePassShared->InvalidateUmaTextureRange(titleVa, endVa);
    const UINT64 aliasedVa = pc_compat::TranslateScarlettUmaAlias(titleVa);
    if (aliasedVa != 0ull && aliasedVa != titleVa) {
        const UINT64 aliasEnd = (aliasedVa <= UINT64_MAX - effectiveSpan)
            ? (aliasedVa + effectiveSpan)
            : UINT64_MAX;
        self->activePassShared->InvalidateUmaTextureRange(aliasedVa, aliasEnd);
    }
}


// Bounded pool of colour-twin UAV shadow resources used when lazy/pending-raw UAV
// descriptors target depth-stencil, MSAA, or non-UAV desktop resources.
class ShadowUavTwinPool final {
public:
    static constexpr UINT64 kMaxSingleBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalBytes = 128ull * 1024ull * 1024ull;
    static constexpr size_t kMaxEntries = 128u;

    static ShadowUavTwinPool& Instance() noexcept
    {
        static auto* s_pool = new ShadowUavTwinPool();
        return *s_pool;
    }

    ComPtr<ID3D12Resource> GetOrCreate(
        ScarlettDevice* self,
        ID3D12Resource* sourceNative,
        const D3D12_RESOURCE_DESC& shadowDesc) noexcept
    {
        if (!self || !self->desktop || !sourceNative) {
            return nullptr;
        }
        const Key key{
            sourceNative,
            shadowDesc.Dimension,
            shadowDesc.Format,
            shadowDesc.Width,
            shadowDesc.Height,
            shadowDesc.DepthOrArraySize,
            shadowDesc.MipLevels};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            PruneExpiredLocked();
            for (const auto& e : entries_) {
                if (e.key == key && e.resource) {
                    return e.resource;
                }
            }
        }
        const auto allocInfo = self->desktop->GetResourceAllocationInfo(0u, 1u, &shadowDesc);
        const UINT64 allocBytes = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
            ? shadowDesc.Width
            : ((allocInfo.SizeInBytes != 0ull && allocInfo.SizeInBytes != UINT64_MAX)
                   ? allocInfo.SizeInBytes
                   : 0ull);
        if (allocBytes == 0ull || allocBytes > kMaxSingleBytes) {
            return nullptr;
        }
        const D3D12_HEAP_PROPERTIES defaultHeap{
            D3D12_HEAP_TYPE_DEFAULT,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1u,
            1u};
        const D3D12_RESOURCE_STATES initialState =
            (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                ? D3D12_RESOURCE_STATE_COMMON
                : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> created;
        const HRESULT hr = self->desktop->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &shadowDesc, initialState,
            nullptr, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            return nullptr;
        }
        static_cast<void>(created->SetName(L"Scarlett UAV colour twin"));
        std::vector<Entry> evicted;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            PruneExpiredLocked();
            for (const auto& e : entries_) {
                if (e.key == key && e.resource) {
                    return e.resource;
                }
            }
            while (!entries_.empty() &&
                   (entries_.size() >= kMaxEntries || totalBytes_ + allocBytes > kMaxTotalBytes)) {
                Entry victim = std::move(entries_.front());
                entries_.pop_front();
                totalBytes_ = (totalBytes_ >= victim.bytes) ? (totalBytes_ - victim.bytes) : 0ull;
                try {
                    evicted.push_back(std::move(victim));
                } catch (...) {
                }
            }
            try {
                const bool accountBudget = (self->vramBudget != nullptr);
                entries_.emplace_back(self->lifecycleState, key, created, allocBytes, accountBudget);
                if (accountBudget) {
                    self->vramBudget->RecordInternalL1Alloc(allocBytes);
                }
                totalBytes_ += allocBytes;
            } catch (...) {
            }
        }
        evicted.clear();
        return created;
    }

    void EraseForSource(ID3D12Resource* sourceNative) noexcept
    {
        if (!sourceNative) {
            return;
        }
        std::vector<Entry> removed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = entries_.begin(); it != entries_.end();) {
                if (it->key.source == sourceNative) {
                    totalBytes_ = (totalBytes_ >= it->bytes) ? (totalBytes_ - it->bytes) : 0ull;
                    try {
                        removed.push_back(std::move(*it));
                    } catch (...) {
                    }
                    it = entries_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        removed.clear();
    }

private:
    struct Key {
        ID3D12Resource* source = nullptr;
        D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT64 width = 0ull;
        UINT height = 0u;
        UINT16 depthOrArray = 0u;
        UINT16 mipLevels = 0u;
        bool operator==(const Key&) const noexcept = default;
    };

    struct Entry {
        std::weak_ptr<ResourceLifecycleState> lifeWeak;
        Key key{};
        ComPtr<ID3D12Resource> resource;
        UINT64 bytes = 0ull;
        bool accountedInBudget = false;

        Entry(std::weak_ptr<ResourceLifecycleState> life, Key k, ComPtr<ID3D12Resource> res,
              UINT64 entryBytes, bool accounted) noexcept
            : lifeWeak(std::move(life)),
              key(k),
              resource(std::move(res)),
              bytes(entryBytes),
              accountedInBudget(accounted) {}
        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;
        Entry(Entry&& other) noexcept
            : lifeWeak(std::move(other.lifeWeak)),
              key(other.key),
              resource(std::move(other.resource)),
              bytes(other.bytes),
              accountedInBudget(other.accountedInBudget)
        {
            other.bytes = 0ull;
            other.accountedInBudget = false;
        }
        Entry& operator=(Entry&& other) noexcept
        {
            if (this != &other) {
                ReleaseBudget();
                lifeWeak = std::move(other.lifeWeak);
                key = other.key;
                resource = std::move(other.resource);
                bytes = other.bytes;
                accountedInBudget = other.accountedInBudget;
                other.bytes = 0ull;
                other.accountedInBudget = false;
            }
            return *this;
        }
        ~Entry() noexcept { ReleaseBudget(); }

        void ReleaseBudget() noexcept
        {
            if (accountedInBudget && bytes > 0ull) {
                if (auto life = lifeWeak.lock()) {
                    if (auto budget = life->vramBudget.lock()) {
                        budget->RecordInternalL1Free(bytes);
                    }
                }
            }
            accountedInBudget = false;
        }
    };

    void PruneExpiredLocked() noexcept
    {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->lifeWeak.expired()) {
                totalBytes_ = (totalBytes_ >= it->bytes) ? (totalBytes_ - it->bytes) : 0ull;
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::mutex mutex_;
    std::deque<Entry> entries_;
    UINT64 totalBytes_ = 0ull;
};

// Bounded pool that materializes and registers UAV-capable host textures for placed
// Scarlett texture UAVs (1D/2D/2DArray/3D) that miss ScarlettResourceAddressRegistry.
class UmaBackedUavTexturePool final {
public:
    static constexpr UINT64 kMaxSingleBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalBytes = 128ull * 1024ull * 1024ull;
    static constexpr size_t kMaxEntries = 128u;

    static UmaBackedUavTexturePool& Instance() noexcept
    {
        static auto* s_pool = new UmaBackedUavTexturePool();
        return *s_pool;
    }

    bool TryMaterializeAndRegister(
        ScarlettDevice* self,
        UINT64 titleAddr,
        D3D12_RESOURCE_DIMENSION expectedDim,
        const std::byte* resBuf,
        SIZE_T resRead,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc) noexcept
    {
        if (!self || !self->desktop || !self->resourceRegistry || !self->lifecycleState ||
            titleAddr == 0ull || !resBuf || resRead < 0x18u ||
            expectedDim == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
            expectedDim == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }

        const UINT64 rawWidth = pc_compat::srv_backing::ReadU64(resBuf, 0x10u);
        const UINT rawHeight = (resRead >= 0x1Cu)
            ? pc_compat::srv_backing::ReadU32(resBuf, 0x18u)
            : 1u;
        const UINT16 rawDepthOrArray = (resRead >= 0x1Eu)
            ? pc_compat::srv_backing::ReadU16(resBuf, 0x1Cu)
            : 1u;
        const UINT16 rawMipLevels = (resRead >= 0x20u)
            ? pc_compat::srv_backing::ReadU16(resBuf, 0x1Eu)
            : 1u;
        const DXGI_FORMAT rawResFmt = (resRead >= 0x24u)
            ? static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(resBuf, 0x20u))
            : DXGI_FORMAT_UNKNOWN;

        const UINT64 maxDim = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 2048ull : 16384ull;
        if (rawWidth == 0ull || rawWidth > maxDim) {
            return false;
        }
        const UINT height = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : rawHeight;
        if (height == 0u || static_cast<UINT64>(height) > maxDim) {
            return false;
        }
        UINT depthOrArray = rawDepthOrArray ? static_cast<UINT>(rawDepthOrArray) : 1u;
        UINT requestedMip = 0u;
        switch (uavDesc.ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE1D:
            requestedMip = uavDesc.Texture1D.MipSlice;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            requestedMip = uavDesc.Texture1DArray.MipSlice;
            if (uavDesc.Texture1DArray.ArraySize != UINT_MAX) {
                const UINT64 endSlice = UINT64{uavDesc.Texture1DArray.FirstArraySlice} +
                    (std::max)(UINT64{1u}, UINT64{uavDesc.Texture1DArray.ArraySize});
                if (endSlice > depthOrArray && endSlice <= 2048ull) {
                    depthOrArray = static_cast<UINT>(endSlice);
                }
            }
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            requestedMip = uavDesc.Texture2D.MipSlice;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            requestedMip = uavDesc.Texture2DArray.MipSlice;
            if (uavDesc.Texture2DArray.ArraySize != UINT_MAX) {
                const UINT64 endSlice = UINT64{uavDesc.Texture2DArray.FirstArraySlice} +
                    (std::max)(UINT64{1u}, UINT64{uavDesc.Texture2DArray.ArraySize});
                if (endSlice > depthOrArray && endSlice <= 2048ull) {
                    depthOrArray = static_cast<UINT>(endSlice);
                }
            }
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D:
            requestedMip = uavDesc.Texture3D.MipSlice;
            if (uavDesc.Texture3D.WSize != UINT_MAX) {
                const UINT64 endW = UINT64{uavDesc.Texture3D.FirstWSlice} +
                    (std::max)(UINT64{1u}, UINT64{uavDesc.Texture3D.WSize});
                if (endW > depthOrArray && endW <= 2048ull) {
                    depthOrArray = static_cast<UINT>(endW);
                }
            }
            break;
        default:
            break;
        }
        if (depthOrArray == 0u || depthOrArray > 2048u) {
            return false;
        }

        UINT64 maxExtent = rawWidth;
        if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            maxExtent = (std::max)(maxExtent, static_cast<UINT64>(height));
        }
        if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            maxExtent = (std::max)(maxExtent, static_cast<UINT64>(depthOrArray));
        }
        UINT maxMips = 1u;
        while (maxExtent > 1ull) {
            maxExtent >>= 1u;
            ++maxMips;
        }
        UINT mipLevels = rawMipLevels ? static_cast<UINT>(rawMipLevels) : 1u;
        if (requestedMip < maxMips && mipLevels <= requestedMip) {
            mipLevels = requestedMip + 1u;
        }
        if (mipLevels > maxMips) {
            mipLevels = maxMips;
        }

        DXGI_FORMAT baseFmt = pc_compat::TranslateScarlettFormatToDesktop(
            rawResFmt, pc_compat::ScarlettFormatUse::Resource);
        if (baseFmt == DXGI_FORMAT_UNKNOWN) {
            baseFmt = uavDesc.Format;
        }
        const DXGI_FORMAT createFmt = pc_compat::MapShadowUavResourceFormat(
            *self->desktop.Get(), baseFmt, uavDesc.Format, pc_compat::ExtractUavPlaneSlice(uavDesc));

        D3D12_RESOURCE_DESC texDesc{};
        texDesc.Dimension = expectedDim;
        texDesc.Alignment = 0ull;
        texDesc.Width = rawWidth;
        texDesc.Height = height;
        texDesc.DepthOrArraySize = static_cast<UINT16>(depthOrArray);
        texDesc.MipLevels = static_cast<UINT16>(mipLevels);
        texDesc.Format = createFmt;
        texDesc.SampleDesc = {1u, 0u};
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        const auto allocInfo = self->desktop->GetResourceAllocationInfo(0u, 1u, &texDesc);
        const UINT64 allocBytes = (allocInfo.SizeInBytes != 0ull && allocInfo.SizeInBytes != UINT64_MAX)
            ? allocInfo.SizeInBytes
            : 0ull;
        if (allocBytes == 0ull || allocBytes > kMaxSingleBytes) {
            return false;
        }

        {
            std::unique_lock<std::mutex> lock(mutex_);
            inFlightCv_.wait(lock, [&]() noexcept {
                return std::find(inFlightAddrs_.begin(), inFlightAddrs_.end(), titleAddr) ==
                       inFlightAddrs_.end();
            });
            PruneExpiredLocked();
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata existing{};
            if (self->resourceRegistry->TryPeekAnyMetadata(titleAddr, existing, expectedDim) &&
                existing.exactBase && existing.desc.Dimension == expectedDim) {
                return true;
            }
            try {
                inFlightAddrs_.push_back(titleAddr);
            } catch (...) {
                return false;
            }
        }
        struct InFlightGuard {
            UmaBackedUavTexturePool& pool;
            UINT64 addr = 0ull;
            ~InFlightGuard() noexcept
            {
                std::lock_guard<std::mutex> lock(pool.mutex_);
                const auto it = std::find(pool.inFlightAddrs_.begin(), pool.inFlightAddrs_.end(), addr);
                if (it != pool.inFlightAddrs_.end()) {
                    pool.inFlightAddrs_.erase(it);
                }
                pool.inFlightCv_.notify_all();
            }
        } inFlightGuard{*this, titleAddr};

        const D3D12_HEAP_PROPERTIES defaultHeap{
            D3D12_HEAP_TYPE_DEFAULT,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1u,
            1u};
        ComPtr<ID3D12Resource> created;
        const HRESULT hr = self->desktop->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            return false;
        }
        static_cast<void>(created->SetName(L"Scarlett UMA UAV backing texture"));

        std::vector<Entry> evicted;
        bool inserted = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            PruneExpiredLocked();
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata existing{};
            if (self->resourceRegistry->TryPeekAnyMetadata(titleAddr, existing, expectedDim) &&
                existing.exactBase && existing.desc.Dimension == expectedDim) {
                return true;
            }
            while (!entries_.empty() &&
                   (entries_.size() >= kMaxEntries || totalBytes_ + allocBytes > kMaxTotalBytes)) {
                Entry victim = std::move(entries_.front());
                entries_.pop_front();
                totalBytes_ = (totalBytes_ >= victim.bytes) ? (totalBytes_ - victim.bytes) : 0ull;
                try {
                    evicted.push_back(std::move(victim));
                } catch (...) {
                }
            }
            auto reg = self->resourceRegistry->Register(titleAddr, allocBytes, created.Get(), &texDesc);
            if (reg.Valid()) {
                try {
                    const bool accountBudget = (self->vramBudget != nullptr);
                    entries_.emplace_back(
                        self->lifecycleState,
                        std::move(created),
                        std::move(reg),
                        allocBytes,
                        accountBudget);
                    if (accountBudget) {
                        self->vramBudget->RecordInternalL1Alloc(allocBytes);
                    }
                    totalBytes_ += allocBytes;
                    inserted = true;
                } catch (...) {
                }
            }
        }
        evicted.clear();
        if (inserted) {
            InvalidateUmaTextureCacheForVa(self, titleAddr, allocBytes);
        }
        return inserted;
    }

private:
    struct Entry {
        std::weak_ptr<ResourceLifecycleState> lifeWeak;
        ComPtr<ID3D12Resource> resource;
        pc_compat::ScarlettResourceAddressRegistry::Registration registration;
        UINT64 bytes = 0ull;
        bool accountedInBudget = false;

        Entry(std::weak_ptr<ResourceLifecycleState> life,
              ComPtr<ID3D12Resource> res,
              pc_compat::ScarlettResourceAddressRegistry::Registration reg,
              UINT64 entryBytes,
              bool accounted) noexcept
            : lifeWeak(std::move(life)),
              resource(std::move(res)),
              registration(std::move(reg)),
              bytes(entryBytes),
              accountedInBudget(accounted) {}
        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;
        Entry(Entry&& other) noexcept
            : lifeWeak(std::move(other.lifeWeak)),
              resource(std::move(other.resource)),
              registration(std::move(other.registration)),
              bytes(other.bytes),
              accountedInBudget(other.accountedInBudget)
        {
            other.bytes = 0ull;
            other.accountedInBudget = false;
        }
        Entry& operator=(Entry&& other) noexcept
        {
            if (this != &other) {
                ReleaseBudget();
                lifeWeak = std::move(other.lifeWeak);
                resource = std::move(other.resource);
                registration = std::move(other.registration);
                bytes = other.bytes;
                accountedInBudget = other.accountedInBudget;
                other.bytes = 0ull;
                other.accountedInBudget = false;
            }
            return *this;
        }
        ~Entry() noexcept { ReleaseBudget(); }

        void ReleaseBudget() noexcept
        {
            if (accountedInBudget && bytes > 0ull) {
                if (auto life = lifeWeak.lock()) {
                    if (auto budget = life->vramBudget.lock()) {
                        budget->RecordInternalL1Free(bytes);
                    }
                }
            }
            accountedInBudget = false;
        }
    };

    void PruneExpiredLocked() noexcept
    {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->lifeWeak.expired()) {
                totalBytes_ = (totalBytes_ >= it->bytes) ? (totalBytes_ - it->bytes) : 0ull;
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable inFlightCv_;
    std::vector<UINT64> inFlightAddrs_;
    std::deque<Entry> entries_;
    UINT64 totalBytes_ = 0ull;
};


// Bounded pool of offset-0 UPLOAD buffers for CPU-authored non-16B-aligned
// StructuredBuffer / RAW SRVs. Staging at byte offset 0 ensures NVIDIA
// rawBufferLoad reads exact data even through bindless ResourceDescriptorHeap[].
class UnalignedRawCpuUploadShadowPool final {
public:
    static constexpr UINT64 kMaxSingleBytes = 16ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kMaxEntries = 512u;

    static UnalignedRawCpuUploadShadowPool& Instance() noexcept
    {
        static auto* s_pool = new UnalignedRawCpuUploadShadowPool();
        return *s_pool;
    }

    bool StageFromTitleMemory(
        ScarlettDevice* self,
        UINT64 titleStartAddr,
        UINT64 spanBytes,
        ComPtr<ID3D12Resource>& outResource) noexcept
    {
        outResource.Reset();
        if (!self || !self->desktop || titleStartAddr < 0x10000ull ||
            titleStartAddr >= 0x800000000000ull ||
            spanBytes == 0ull || spanBytes > kMaxSingleBytes) {
            return false;
        }
        const UINT64 alignedBytes = (spanBytes + 255ull) & ~255ull;
        if (alignedBytes == 0ull || alignedBytes > kMaxSingleBytes) {
            return false;
        }
        std::vector<uint8_t> staging;
        try {
            staging.resize(static_cast<size_t>(spanBytes));
        } catch (...) {
            return false;
        }
        // Walk 64 KiB Scarlett title pages individually because adjacent title pages can
        // map to non-contiguous CPU alias pages.
        constexpr UINT64 kTitlePageBytes = 65536ull;
        UINT64 copyCur = titleStartAddr;
        UINT64 copyRem = spanBytes;
        size_t dstOff = 0u;
        while (copyRem > 0ull) {
            const UINT64 pageRem = kTitlePageBytes - (copyCur & (kTitlePageBytes - 1ull));
            const UINT64 chunk = (std::min)(copyRem, pageRem);
            if (!FastSehCopyCurrentProcessMemory(
                    staging.data() + dstOff,
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(copyCur)),
                    static_cast<SIZE_T>(chunk))) {
                const UINT64 aliased = pc_compat::TranslateScarlettUmaAlias(copyCur);
                if (aliased == 0ull || aliased == copyCur ||
                    !FastSehCopyCurrentProcessMemory(
                        staging.data() + dstOff,
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(aliased)),
                        static_cast<SIZE_T>(chunk))) {
                    return false;
                }
            }
            copyCur += chunk;
            copyRem -= chunk;
            dstOff += static_cast<size_t>(chunk);
        }
        uint64_t contentHash = 14695981039346656037ull;
        const size_t fullQwords = staging.size() / sizeof(uint64_t);
        const uint8_t* ptr = staging.data();
        for (size_t i = 0u; i < fullQwords; ++i) {
            uint64_t q = 0ull;
            std::memcpy(&q, ptr + i * sizeof(uint64_t), sizeof(q));
            contentHash ^= q;
            contentHash *= 1099511628211ull;
        }
        for (size_t i = fullQwords * sizeof(uint64_t); i < staging.size(); ++i) {
            contentHash ^= ptr[i];
            contentHash *= 1099511628211ull;
        }

        const Key key{self->desktop.Get(), titleStartAddr, alignedBytes};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = entries_.find(key);
            if (it != entries_.end() && it->second.resource && it->second.mapped &&
                it->second.contentHash == contentHash && it->second.validBytes == spanBytes) {
                it->second.lastUse = ++clock_;
                outResource = it->second.resource;
                return true;
            }
            // Never overwrite a mapped UPLOAD buffer in place while GPU lists may still reference it.
        }

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Alignment = 0ull;
        desc.Width = alignedBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> created;
        if (FAILED(self->desktop->CreateCommittedResource(
                &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
            return false;
        }
        static_cast<void>(created->SetName(L"Scarlett unaligned raw CPU SRV shadow"));
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0u, 0u};
        if (FAILED(created->Map(0u, &readRange, &mapped)) || !mapped) {
            return false;
        }
        std::memcpy(mapped, staging.data(), static_cast<size_t>(spanBytes));
        if (alignedBytes > spanBytes) {
            std::memset(static_cast<uint8_t*>(mapped) + spanBytes, 0,
                        static_cast<size_t>(alignedBytes - spanBytes));
        }

        std::vector<Entry> evicted;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = entries_.find(key);
            if (it != entries_.end() && it->second.resource && it->second.mapped) {
                if (it->second.contentHash == contentHash && it->second.validBytes == spanBytes) {
                    it->second.lastUse = ++clock_;
                    outResource = it->second.resource;
                    created->Unmap(0u, nullptr);
                    return true;
                }
                totalBytes_ = (totalBytes_ >= it->second.bytes) ? (totalBytes_ - it->second.bytes) : 0ull;
                try {
                    evicted.push_back(std::move(it->second));
                } catch (...) {
                }
                entries_.erase(it);
            }
            while ((entries_.size() >= kMaxEntries || totalBytes_ + alignedBytes > kMaxTotalBytes) &&
                   !entries_.empty()) {
                auto oldest = entries_.begin();
                for (auto cur = entries_.begin(); cur != entries_.end(); ++cur) {
                    if (cur->second.lastUse < oldest->second.lastUse) {
                        oldest = cur;
                    }
                }
                totalBytes_ = (totalBytes_ >= oldest->second.bytes) ? (totalBytes_ - oldest->second.bytes) : 0ull;
                try {
                    evicted.push_back(std::move(oldest->second));
                } catch (...) {
                }
                entries_.erase(oldest);
            }
            try {
                Entry entry{};
                entry.resource = created;
                entry.mapped = mapped;
                entry.bytes = alignedBytes;
                entry.validBytes = spanBytes;
                entry.contentHash = contentHash;
                entry.lastUse = ++clock_;
                entries_.emplace(key, std::move(entry));
                totalBytes_ += alignedBytes;
            } catch (...) {
                created->Unmap(0u, nullptr);
            }
        }
        for (auto& e : evicted) {
            if (e.resource && e.mapped) {
                e.resource->Unmap(0u, nullptr);
                e.mapped = nullptr;
            }
        }
        outResource = std::move(created);
        return true;
    }

private:
    struct Key {
        ID3D12Device* device = nullptr;
        UINT64 titleAddr = 0ull;
        UINT64 alignedBytes = 0ull;
        bool operator==(const Key& o) const noexcept
        {
            return device == o.device && titleAddr == o.titleAddr && alignedBytes == o.alignedBytes;
        }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const noexcept
        {
            uint64_t h = reinterpret_cast<uintptr_t>(k.device) ^ (k.titleAddr * 0x9E3779B97F4A7C15ull);
            h ^= k.alignedBytes + 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u);
            return static_cast<size_t>(h);
        }
    };
    struct Entry {
        ComPtr<ID3D12Resource> resource;
        void* mapped = nullptr;
        UINT64 bytes = 0ull;
        UINT64 validBytes = 0ull;
        uint64_t contentHash = 0ull;
        uint64_t lastUse = 0ull;
    };
    std::mutex mutex_;
    std::unordered_map<Key, Entry, KeyHash> entries_;
    UINT64 totalBytes_ = 0ull;
    uint64_t clock_ = 0ull;
};

// Handle buffer SRVs placed inside a registered native buffer whose offset violates desktop
// alignment rules (structured at offset%stride!=0 such as 456B culling constants, RAW at
// offset%16!=0 such as +8B color-bake params, typed at offset%elem!=0 such as 12B vertex buffers,
// and Xbox STRIDED_TYPED views). Keeps views bound to the live native buffer (or a coherent
// offset-0 shadow synced from it) rather than falling back to a frozen CPU slab or NULL.
bool TryDecodeUnalignedGpuStructuredBufferSrv(
    ScarlettDevice* self,
    const pc_compat::ScarlettDescriptorBridge::PendingRawWriteRequest& req,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult) noexcept
{
    if (!self || !self->resourceRegistry ||
        req.resLen < 0x18u || req.viewLen < 0x30u) {
        return false;
    }
    const auto* resPtr = reinterpret_cast<const std::byte*>(req.resBytes);
    const auto* viewPtr = reinterpret_cast<const std::byte*>(req.viewBytes);
    if (pc_compat::srv_backing::ReadU32(resPtr, 0x00u) != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    const auto viewDim = static_cast<D3D12_SRV_DIMENSION>(pc_compat::srv_backing::ReadU32(viewPtr, 0x04u));
    if (viewDim != D3D12_SRV_DIMENSION_BUFFER) {
        return false;
    }
    const UINT64 resByteSize = pc_compat::srv_backing::ReadU64(resPtr, 0x10u);
    const auto rawViewFmt = static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(viewPtr, 0x00u));
    DXGI_FORMAT viewFmt = pc_compat::srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    const UINT64 firstElement = pc_compat::srv_backing::ReadU64(viewPtr, 0x10u);
    const UINT numElements = pc_compat::srv_backing::ReadU32(viewPtr, 0x18u);
    const UINT stride = pc_compat::srv_backing::ReadU32(viewPtr, 0x1Cu);
    const auto flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(pc_compat::srv_backing::ReadU32(viewPtr, 0x20u));
    const UINT64 titleAddr = pc_compat::srv_backing::ReadU64(viewPtr, 0x28u);
    if (titleAddr < 0x10000ull || titleAddr >= 0x800000000000ull) {
        return false;
    }
    constexpr UINT kStridedTypedFlag = pc_compat::view_reconcile_detail::kScarlettBufferFlagStridedTyped;
    const bool isRaw = (flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u;
    const bool hasStridedFlag = (static_cast<UINT>(flags) & kStridedTypedFlag) != 0u;
    if (isRaw && hasStridedFlag) {
        return false;
    }
    const bool isStructured = !isRaw && viewFmt == DXGI_FORMAT_UNKNOWN;
    const bool isStridedTyped = !isRaw && !isStructured && hasStridedFlag;
    const bool isTyped = !isRaw && !isStructured && !isStridedTyped;
    if (!isStridedTyped && numElements == 0u) {
        return false;
    }

    UINT64 elemBytes = 0ull;
    UINT typedElemBytes = 0u;
    UINT strideBytes = stride;
    UINT64 stridedStartBytes = 0ull;
    UINT64 viewRequiredBytes = 0ull;
    UINT64 viewSpanBytes = 0ull;
    if (isRaw) {
        if (viewFmt != DXGI_FORMAT_R32_TYPELESS || stride != 0u) {
            return false;
        }
        elemBytes = 4ull;
    } else if (isStructured) {
        if (stride == 0u || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
            return false;
        }
        elemBytes = static_cast<UINT64>(stride);
    } else if (isStridedTyped) {
        // GDKX 261000 D3D12XBOX_BUFFER_SRV_FLAG_STRIDED_TYPED (0x2):
        // NumElements holds a byte offset (may be 0); StructureByteStride is allowed with a format.
        if (pc_compat::srv_backing::IsTypelessFormat(viewFmt)) {
            viewFmt = pc_compat::srv_backing::DefaultTypedSrvForTypeless(viewFmt);
        }
        typedElemBytes = pc_compat::srv_backing::TypedBufferElementBytes(viewFmt);
        if (typedElemBytes == 0u) {
            return false;
        }
        strideBytes = (stride != 0u) ? stride : typedElemBytes;
        if (strideBytes > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
            return false;
        }
        const UINT64 byteOffset = static_cast<UINT64>(numElements);
        if (firstElement > UINT64_MAX / static_cast<UINT64>(strideBytes)) {
            return false;
        }
        const UINT64 elemOffBytes = firstElement * static_cast<UINT64>(strideBytes);
        if (elemOffBytes > UINT64_MAX - byteOffset) {
            return false;
        }
        stridedStartBytes = elemOffBytes + byteOffset;
        if (stridedStartBytes > UINT64_MAX - static_cast<UINT64>(typedElemBytes)) {
            return false;
        }
        elemBytes = static_cast<UINT64>(strideBytes);
        viewRequiredBytes = stridedStartBytes + static_cast<UINT64>(typedElemBytes);
    } else {
        if (pc_compat::srv_backing::IsTypelessFormat(viewFmt)) {
            viewFmt = pc_compat::srv_backing::DefaultTypedSrvForTypeless(viewFmt);
        }
        typedElemBytes = pc_compat::srv_backing::TypedBufferElementBytes(viewFmt);
        if (typedElemBytes == 0u || stride != 0u) {
            return false;
        }
        elemBytes = static_cast<UINT64>(typedElemBytes);
    }
    if (!isStridedTyped) {
        if (firstElement > UINT64_MAX - static_cast<UINT64>(numElements)) {
            return false;
        }
        const UINT64 endElem = firstElement + static_cast<UINT64>(numElements);
        if (endElem > UINT64_MAX / elemBytes) {
            return false;
        }
        viewRequiredBytes = endElem * elemBytes;
        viewSpanBytes = static_cast<UINT64>(numElements) * elemBytes;
        if (viewSpanBytes == 0ull) {
            return false;
        }
    }

    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata peekMeta{};
    UINT64 lookupAddr = titleAddr;
    bool peekHit = self->resourceRegistry->TryPeekAnyMetadata(
        lookupAddr, peekMeta, D3D12_RESOURCE_DIMENSION_BUFFER);
    if (!peekHit) {
        const UINT64 aliasedAddr = pc_compat::TranslateScarlettUmaAlias(titleAddr);
        if (aliasedAddr != 0ull && aliasedAddr != titleAddr &&
            self->resourceRegistry->TryPeekAnyMetadata(
                aliasedAddr, peekMeta, D3D12_RESOURCE_DIMENSION_BUFFER)) {
            lookupAddr = aliasedAddr;
            peekHit = true;
        }
    }
    if (!peekHit || !peekMeta.hasNative ||
        peekMeta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    const UINT64 viewStartOffsetBytes =
        isStridedTyped ? stridedStartBytes : (firstElement * elemBytes);
    const UINT64 peekTotalStart = peekMeta.offset + viewStartOffsetBytes;
    const bool needsSpecialPath =
        isStridedTyped ||
        (isStructured && (peekMeta.offset % elemBytes) != 0ull) ||
        (isRaw && (peekTotalStart & 15ull) != 0ull) ||
        (isTyped && (peekMeta.offset % elemBytes) != 0ull);
    if (!needsSpecialPath) {
        return false;
    }

    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    pc_compat::ScarlettResourceAddressRegistry::ResolveOptions resolveOpts{};
    resolveOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resolveOpts.includeProxy = false;
    resolveOpts.includeNative = true;
    if (!self->resourceRegistry->ResolveAny(lookupAddr, resolved, resolveOpts) || !resolved.native) {
        return false;
    }
    if (resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
        resolved.offset > resolved.desc.Width ||
        viewRequiredBytes > resolved.desc.Width - resolved.offset) {
        return false;
    }
    if (isStridedTyped) {
        const UINT64 availBytes = resolved.desc.Width - resolved.offset;
        const UINT64 boundedAvail =
            (resByteSize > stridedStartBytes && resByteSize <= availBytes) ? resByteSize : availBytes;
        viewSpanBytes = boundedAvail - stridedStartBytes;
        if (viewSpanBytes == 0ull) {
            return false;
        }
    }
    const UINT64 totalStartBytes = resolved.offset + viewStartOffsetBytes;
    const UINT64 titleStartAddr =
        (titleAddr <= UINT64_MAX - viewStartOffsetBytes) ? (titleAddr + viewStartOffsetBytes) : 0ull;
    const UINT rawMapping = pc_compat::srv_backing::ReadU32(viewPtr, 0x08u);
    const UINT sanitizedMapping = pc_compat::srv_backing::SanitizeComponentMapping(rawMapping);
    D3D12_HEAP_PROPERTIES heapProps{};
    D3D12_HEAP_FLAGS heapFlags = D3D12_HEAP_FLAG_NONE;
    const bool gotHeapProps =
        SUCCEEDED(resolved.native->GetHeapProperties(&heapProps, &heapFlags));
    const bool isUploadHeap =
        gotHeapProps &&
        (heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
         heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
    const bool isReadbackHeap =
        gotHeapProps && heapProps.Type == D3D12_HEAP_TYPE_READBACK;
    const D3D12_GPU_VIRTUAL_ADDRESS nativeGpuVa = resolved.native->GetGPUVirtualAddress();
    const bool isGpuWrittenBuffer =
        !isUploadHeap && !isReadbackHeap &&
        (((resolved.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) ||
         (nativeGpuVa != 0ull && resolved.baseAddress == nativeGpuVa) ||
         pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
             resolved.native.Get(), totalStartBytes, viewSpanBytes));

    auto acquireOffsetZeroShadow =
        [&](UINT64 spanBytes, ComPtr<ID3D12Resource>& outShadow,
            pc_compat::ScarlettDescriptorBridge::UavShadowEntry& outUavShadow) noexcept -> bool {
        outShadow.Reset();
        outUavShadow = {};
        // Always prefer a live GPU buffer-range shadow for any non-READBACK native buffer
        // (DEFAULT and UPLOAD/GPU_UPLOAD heaps are both valid CopyBufferRegion sources in
        // RecordUavShadowSyncImpl). Staging a one-shot UPLOAD copy with an empty uavShadow
        // permanently freezes later CPU/UMA refreshes and later GPU writes at initial zeros.
        if (!isReadbackHeap && self->descriptors &&
            self->descriptors->AcquireUnalignedRawBufferShadow(
                resolved.native.Get(), totalStartBytes, spanBytes, false, outShadow)) {
            outUavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                outShadow, resolved.native.Get(), totalStartBytes, spanBytes, true);
            return true;
        }
        // Last-resort fallback only for READBACK heaps or when shadow pool creation fails.
        if (!isGpuWrittenBuffer && titleStartAddr != 0ull &&
            UnalignedRawCpuUploadShadowPool::Instance().StageFromTitleMemory(
                self, titleStartAddr, spanBytes, outShadow)) {
            return true;
        }
        return false;
    };

    if (isTyped) {
        if ((resolved.offset % elemBytes) == 0ull || !self->desktop ||
            !pc_compat::view_reconcile_detail::SupportsShaderResource(*self->desktop.Get(), viewFmt)) {
            return false;
        }
        ComPtr<ID3D12Resource> shadowRes;
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry shadowEntry{};
        if (!acquireOffsetZeroShadow(viewSpanBytes, shadowRes, shadowEntry)) {
            return false;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC typedDesc{};
        typedDesc.Format = viewFmt;
        typedDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        typedDesc.Shader4ComponentMapping = sanitizedMapping;
        typedDesc.Buffer = {0ull, numElements, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        outResult.ok = true;
        outResult.isNull = false;
        outResult.useDefaultDesc = false;
        outResult.uavShadow = std::move(shadowEntry);
        outResult.resource = std::move(shadowRes);
        outResult.srvDesc = typedDesc;
        outResult.skipReconcileForTrustedBuffer = true;
        outResult.encodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(viewFmt, 0u, false);
        return true;
    }

    if (isStridedTyped && strideBytes == typedElemBytes && self->desktop &&
        pc_compat::view_reconcile_detail::SupportsShaderResource(*self->desktop.Get(), viewFmt)) {
        const UINT64 elemCount = (std::min)(
            viewSpanBytes / static_cast<UINT64>(typedElemBytes),
            static_cast<UINT64>(UINT_MAX));
        if (elemCount == 0ull) {
            return false;
        }
        if ((totalStartBytes % static_cast<UINT64>(typedElemBytes)) == 0ull && !isReadbackHeap) {
            D3D12_SHADER_RESOURCE_VIEW_DESC exactDesc{};
            exactDesc.Format = viewFmt;
            exactDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            exactDesc.Shader4ComponentMapping = sanitizedMapping;
            exactDesc.Buffer = {
                totalStartBytes / static_cast<UINT64>(typedElemBytes),
                static_cast<UINT>(elemCount), 0u, D3D12_BUFFER_SRV_FLAG_NONE};
            outResult.ok = true;
            outResult.isNull = false;
            outResult.useDefaultDesc = false;
            outResult.resource = std::move(resolved.native);
            outResult.srvDesc = exactDesc;
            outResult.skipReconcileForTrustedBuffer = true;
            outResult.encodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(viewFmt, 0u, false);
            return true;
        }
        const UINT64 typedSpanBytes = elemCount * static_cast<UINT64>(typedElemBytes);
        ComPtr<ID3D12Resource> shadowRes;
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry shadowEntry{};
        if (acquireOffsetZeroShadow(typedSpanBytes, shadowRes, shadowEntry)) {
            D3D12_SHADER_RESOURCE_VIEW_DESC typedDesc{};
            typedDesc.Format = viewFmt;
            typedDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            typedDesc.Shader4ComponentMapping = sanitizedMapping;
            typedDesc.Buffer = {0ull, static_cast<UINT>(elemCount), 0u, D3D12_BUFFER_SRV_FLAG_NONE};
            outResult.ok = true;
            outResult.isNull = false;
            outResult.useDefaultDesc = false;
            outResult.uavShadow = std::move(shadowEntry);
            outResult.resource = std::move(shadowRes);
            outResult.srvDesc = typedDesc;
            outResult.skipReconcileForTrustedBuffer = true;
            outResult.encodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(viewFmt, 0u, false);
            return true;
        }
        return false;
    }

    const UINT64 rawSpanBytes = isStridedTyped
        ? (std::min)(viewSpanBytes & ~3ull, static_cast<UINT64>(UINT_MAX) * 4ull)
        : viewSpanBytes;
    if (rawSpanBytes == 0ull || (rawSpanBytes & 3ull) != 0ull ||
        (rawSpanBytes / 4ull) > static_cast<UINT64>(UINT_MAX)) {
        return false;
    }
    const UINT encodedStride = isRaw
        ? pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(DXGI_FORMAT_R32_TYPELESS, 0u, true)
        : pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
              isStridedTyped ? viewFmt : DXGI_FORMAT_UNKNOWN, strideBytes, false);

    if ((totalStartBytes & 15ull) != 0ull || isReadbackHeap) {
        ComPtr<ID3D12Resource> shadowRes;
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry shadowEntry{};
        if (!acquireOffsetZeroShadow(rawSpanBytes, shadowRes, shadowEntry)) {
            return false;
        }
        outResult.ok = true;
        outResult.isNull = false;
        outResult.useDefaultDesc = false;
        outResult.uavShadow = std::move(shadowEntry);
        outResult.resource = std::move(shadowRes);
        outResult.srvDesc = pc_compat::MakeOffsetZeroRawSrvDesc(rawSpanBytes, sanitizedMapping);
        outResult.skipReconcileForTrustedBuffer = true;
        outResult.encodedStride = encodedStride;
        return true;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
    rawDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    rawDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    rawDesc.Shader4ComponentMapping = sanitizedMapping;
    rawDesc.Buffer.FirstElement = totalStartBytes / 4ull;
    rawDesc.Buffer.NumElements = static_cast<UINT>(rawSpanBytes / 4ull);
    rawDesc.Buffer.StructureByteStride = 0u;
    rawDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

    outResult.ok = true;
    outResult.isNull = false;
    outResult.useDefaultDesc = false;
    outResult.resource = std::move(resolved.native);
    outResult.srvDesc = rawDesc;
    outResult.skipReconcileForTrustedBuffer = true;
    outResult.encodedStride = encodedStride;
    return true;
}

bool DecodePendingRawSrvSnapshot(
    ScarlettDevice* self,
    const pc_compat::ScarlettDescriptorBridge::PendingRawWriteRequest& req,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult) noexcept
{
    outResult = {};
    outResult.isUav = false;
    if (!self || !self->srvBacking || req.resLen < 24u || req.viewLen < 32u) {
        return false;
    }
    if (TryDecodeUnalignedGpuStructuredBufferSrv(self, req, outResult)) {
        return true;
    }
    pc_compat::ScarlettDescriptorBridge::NativeSrv decodedView{};
    pc_compat::ScarlettSrvBackingResolver::DecodedBufferMeta bufMeta{};
    pc_compat::ScarlettSrvBackingResolver::DeferredUmaTextureDesc deferredTex{};
    const HRESULT hr = pc_compat::srv_backing::DecodeWithTrustedOption(
        *self->srvBacking,
        req.resBytes, req.resLen,
        req.viewBytes, 64u,
        decodedView, &bufMeta, &deferredTex,
        /*trustedLocalBuffer=*/true,
        /*allowUmaBufferSlab=*/true);
    if (hr != S_OK) {
        return false;
    }
    if (deferredTex.isDeferred) {
        outResult.ok = true;
        outResult.isDeferredUmaTex = true;
        outResult.deferredUmaTex.titleAddr = deferredTex.titleAddr;
        outResult.deferredUmaTex.backingBytes = deferredTex.backingBytes;
        outResult.deferredUmaTex.scarlettDesc = deferredTex.scarlettDesc;
        outResult.deferredUmaTex.createFmt = deferredTex.createFmt;
        outResult.deferredUmaTex.viewFmt = deferredTex.viewFmt;
        outResult.deferredUmaTex.expectedDim = deferredTex.expectedDim;
        outResult.deferredUmaTex.viewDim = deferredTex.viewDim;
        outResult.deferredUmaTex.width = deferredTex.width;
        outResult.deferredUmaTex.height = deferredTex.height;
        outResult.deferredUmaTex.depthOrArray = deferredTex.depthOrArray;
        outResult.deferredUmaTex.mipLevels = deferredTex.mipLevels;
        outResult.deferredUmaTex.mostDetailedMip = deferredTex.mostDetailedMip;
        outResult.deferredUmaTex.srvMipLevels = deferredTex.srvMipLevels;
        outResult.deferredUmaTex.minResidentMip = deferredTex.minResidentMip;
        outResult.deferredUmaTex.minLodClamp = deferredTex.minLodClamp;
        outResult.deferredUmaTex.shader4ComponentMapping = deferredTex.shader4ComponentMapping;
        return true;
    }
    if (!decodedView.resource && decodedView.useDefaultDesc) {
        return false;
    }
    ComPtr<ID3D12Resource> finalRes = std::move(decodedView.resource);
    D3D12_SHADER_RESOURCE_VIEW_DESC finalSrvDesc = decodedView.desc;
    bool useDefaultDesc = decodedView.useDefaultDesc;
    if (finalRes) {
        // Materialize lazy RT/DSV/UAV proxies at pending-raw bind time so CommitPendingResultToNativeSlot
        // never writes a permanent NULL SRV when UnwrapIfMaterialized() returns nullptr.
        if (ComPtr<pc_compat::ScarlettResource> sr =
                pc_compat::ScarlettResource::AcquireFromResource(finalRes.Get())) {
            if (ID3D12Resource* nat = sr->EnsureNative()) {
                finalRes = nat;
            } else {
                return false;
            }
        }
        const bool isTrustedBuffer =
            !useDefaultDesc && finalSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
        if (!isTrustedBuffer && self->desktop) {
            D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
            pc_compat::ScarlettViewReconcileResult srvDiag{};
            const D3D12_SHADER_RESOURCE_VIEW_DESC* eff = pc_compat::ReconcileDesktopSrvDesc(
                *self->desktop.Get(), finalRes.Get(),
                useDefaultDesc ? nullptr : &finalSrvDesc,
                reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag);
            if (srvDiag.descReadFailed || srvDiag.unsupportedOnDevice) {
                return false;
            }
            if (eff) {
                finalSrvDesc = *eff;
                useDefaultDesc = false;
            }
        }
    }
    outResult.ok = true;
    outResult.isNull = (finalRes == nullptr);
    outResult.useDefaultDesc = useDefaultDesc;
    outResult.resource = std::move(finalRes);
    outResult.srvDesc = finalSrvDesc;
    outResult.skipReconcileForTrustedBuffer =
        !outResult.useDefaultDesc &&
        outResult.resource != nullptr &&
        outResult.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
    if (!outResult.useDefaultDesc && outResult.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        outResult.encodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
            outResult.srvDesc.Format,
            outResult.srvDesc.Buffer.StructureByteStride,
            (outResult.srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u);
        if (outResult.resource != nullptr) {
            if (!pc_compat::TryConvertStructuredBufferSrvToRaw(outResult.srvDesc)) {
                UINT64 rawStartBytes = 0ull;
                UINT64 rawSpanBytes = 0ull;
                bool needsOffsetZeroShadow = false;
                if (pc_compat::TryComputeRawBufferSrvRange(
                        outResult.srvDesc, rawStartBytes, rawSpanBytes, needsOffsetZeroShadow) &&
                    needsOffsetZeroShadow) {
                    D3D12_HEAP_PROPERTIES resHeap{};
                    D3D12_HEAP_FLAGS resHeapFlags = D3D12_HEAP_FLAG_NONE;
                    const bool gotResHeap =
                        SUCCEEDED(outResult.resource->GetHeapProperties(&resHeap, &resHeapFlags));
                    const bool isUploadHeap =
                        gotResHeap &&
                        (resHeap.Type == D3D12_HEAP_TYPE_UPLOAD ||
                         resHeap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
                    const bool isReadbackHeap =
                        gotResHeap && resHeap.Type == D3D12_HEAP_TYPE_READBACK;
                    const UINT64 elemBytes = (bufMeta.stride > 0u)
                        ? static_cast<UINT64>(bufMeta.stride)
                        : (((bufMeta.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) ? 4ull : 0ull);
                    const UINT64 titleStartAddr = (bufMeta.titleAddr != 0ull && elemBytes != 0ull)
                        ? (bufMeta.titleAddr + bufMeta.firstElement * elemBytes)
                        : 0ull;
                    bool isGpuWrittenBuffer = false;
                    if (!isUploadHeap && !isReadbackHeap) {
                        if (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
                                outResult.resource.Get(), rawStartBytes, rawSpanBytes)) {
                            isGpuWrittenBuffer = true;
                        } else if (self->resourceRegistry && bufMeta.titleAddr != 0ull) {
                            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata pm{};
                            bool pmHit = self->resourceRegistry->TryPeekAnyMetadata(
                                bufMeta.titleAddr, pm, D3D12_RESOURCE_DIMENSION_BUFFER);
                            if (!pmHit) {
                                const UINT64 aliased = pc_compat::TranslateScarlettUmaAlias(bufMeta.titleAddr);
                                if (aliased != 0ull && aliased != bufMeta.titleAddr) {
                                    pmHit = self->resourceRegistry->TryPeekAnyMetadata(
                                        aliased, pm, D3D12_RESOURCE_DIMENSION_BUFFER);
                                }
                            }
                            if (pmHit) {
                                const D3D12_GPU_VIRTUAL_ADDRESS nativeGpuVa =
                                    outResult.resource->GetGPUVirtualAddress();
                                isGpuWrittenBuffer =
                                    ((pm.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) ||
                                    (nativeGpuVa != 0ull && pm.baseAddress == nativeGpuVa);
                            }
                        }
                    }
                    ComPtr<ID3D12Resource> shadowRes;
                    // Always prefer a live GPU buffer-range shadow for any non-READBACK resource
                    // (DEFAULT and UPLOAD/GPU_UPLOAD are both valid CopyBufferRegion sources in
                    // RecordUavShadowSyncImpl) so later UMA refreshes, dynamic UPLOAD writes,
                    // and GPU compute/copy writes stay coherent on every draw/dispatch.
                    if (!isReadbackHeap && self->descriptors &&
                        self->descriptors->AcquireUnalignedRawBufferShadow(
                            outResult.resource.Get(), rawStartBytes, rawSpanBytes, false, shadowRes)) {
                        outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                            shadowRes, outResult.resource.Get(), rawStartBytes, rawSpanBytes, true);
                        outResult.resource = std::move(shadowRes);
                        outResult.srvDesc = pc_compat::MakeOffsetZeroRawSrvDesc(
                            rawSpanBytes, outResult.srvDesc.Shader4ComponentMapping);
                    } else if (!isGpuWrittenBuffer && titleStartAddr != 0ull &&
                               UnalignedRawCpuUploadShadowPool::Instance().StageFromTitleMemory(
                                   self, titleStartAddr, rawSpanBytes, shadowRes)) {
                        outResult.resource = std::move(shadowRes);
                        outResult.srvDesc = pc_compat::MakeOffsetZeroRawSrvDesc(
                            rawSpanBytes, outResult.srvDesc.Shader4ComponentMapping);
                    }
                }
            }
        }
    }
    return true;
}

bool TryMaterializeShadowUavForPendingRaw(
    ScarlettDevice* self,
    ID3D12Resource* sourceNative,
    const D3D12_RESOURCE_DESC& sourceDesc,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& requestedUavDesc,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& preparedBufDesc,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult,
    UINT preservedEncodedStride = 0u) noexcept
{
    if (!self || !self->desktop || !sourceNative) {
        return false;
    }
    const UINT reqPlaneSlice = pc_compat::ExtractUavPlaneSlice(requestedUavDesc);
    D3D12_RESOURCE_DESC shadowDesc = sourceDesc;
    shadowDesc.Alignment = 0ull;
    shadowDesc.SampleDesc = {1u, 0u};
    shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
        shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    } else {
        shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        shadowDesc.Format = pc_compat::MapShadowUavResourceFormat(
            *self->desktop.Get(), shadowDesc.Format, requestedUavDesc.Format, reqPlaneSlice);
        if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            requestedUavDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
            const UINT64 requestedCount = (requestedUavDesc.Texture2DArray.ArraySize == UINT_MAX)
                ? 1ull
                : (std::max)(UINT64{1u}, UINT64{requestedUavDesc.Texture2DArray.ArraySize});
            const UINT64 slices = UINT64{requestedUavDesc.Texture2DArray.FirstArraySlice} + requestedCount;
            if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) {
                shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
            }
        }
    }

    ComPtr<ID3D12Resource> shadowResource =
        ShadowUavTwinPool::Instance().GetOrCreate(self, sourceNative, shadowDesc);
    if (!shadowResource) {
        return false;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc =
        (requestedUavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) ? preparedBufDesc : requestedUavDesc;
    if (requestedUavDesc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        shadowInputDesc.Format = pc_compat::MapShadowUavViewFormat(
            self->desktop.Get(), requestedUavDesc.Format, reqPlaneSlice, sourceDesc.Format);
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
    pc_compat::ScarlettViewReconcileResult shadowDiag{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* effShadowDesc = pc_compat::ReconcileDesktopUavDesc(
        *self->desktop.Get(), shadowResource.Get(), &shadowInputDesc, shadowReconciled,
        DXGI_FORMAT_UNKNOWN, &shadowDiag);
    if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) {
        return false;
    }

    const D3D12_RESOURCE_DESC shadowActualDesc = shadowResource->GetDesc();
    D3D12_UNORDERED_ACCESS_VIEW_DESC finalShadowDesc = effShadowDesc ? *effShadowDesc : shadowInputDesc;
    if (finalShadowDesc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        const UINT mips = shadowActualDesc.MipLevels ? static_cast<UINT>(shadowActualDesc.MipLevels) : 1u;
        const UINT arraySize = shadowActualDesc.DepthOrArraySize
            ? static_cast<UINT>(shadowActualDesc.DepthOrArraySize)
            : 1u;
        switch (finalShadowDesc.ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE1D:
            if (finalShadowDesc.Texture1D.MipSlice >= mips) {
                finalShadowDesc.Texture1D.MipSlice = mips - 1u;
            }
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            if (finalShadowDesc.Texture1DArray.MipSlice >= mips) {
                finalShadowDesc.Texture1DArray.MipSlice = mips - 1u;
            }
            if (finalShadowDesc.Texture1DArray.FirstArraySlice >= arraySize) {
                finalShadowDesc.Texture1DArray.FirstArraySlice = arraySize - 1u;
            }
            finalShadowDesc.Texture1DArray.ArraySize = ResolveConcreteSliceCount(
                finalShadowDesc.Texture1DArray.FirstArraySlice, finalShadowDesc.Texture1DArray.ArraySize, arraySize);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            if (finalShadowDesc.Texture2D.MipSlice >= mips) {
                finalShadowDesc.Texture2D.MipSlice = mips - 1u;
            }
            finalShadowDesc.Texture2D.PlaneSlice = 0u;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            if (finalShadowDesc.Texture2DArray.MipSlice >= mips) {
                finalShadowDesc.Texture2DArray.MipSlice = mips - 1u;
            }
            if (finalShadowDesc.Texture2DArray.FirstArraySlice >= arraySize) {
                finalShadowDesc.Texture2DArray.FirstArraySlice = arraySize - 1u;
            }
            finalShadowDesc.Texture2DArray.ArraySize = ResolveConcreteSliceCount(
                finalShadowDesc.Texture2DArray.FirstArraySlice, finalShadowDesc.Texture2DArray.ArraySize, arraySize);
            finalShadowDesc.Texture2DArray.PlaneSlice = 0u;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D: {
            if (finalShadowDesc.Texture3D.MipSlice >= mips) {
                finalShadowDesc.Texture3D.MipSlice = mips - 1u;
            }
            const UINT mipDepth = (std::max)(1u, arraySize >> finalShadowDesc.Texture3D.MipSlice);
            if (finalShadowDesc.Texture3D.FirstWSlice >= mipDepth) {
                finalShadowDesc.Texture3D.FirstWSlice = mipDepth - 1u;
            }
            finalShadowDesc.Texture3D.WSize = ResolveConcreteSliceCount(
                finalShadowDesc.Texture3D.FirstWSlice, finalShadowDesc.Texture3D.WSize, mipDepth);
            break;
        }
        default:
            break;
        }
    }

    outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildTextureOrBufferUavShadowEntry(
        shadowResource, sourceNative, sourceDesc, &requestedUavDesc, &finalShadowDesc);
    outResult.ok = true;
    outResult.resource = std::move(shadowResource);
    outResult.uavDesc = finalShadowDesc;
    outResult.nativeResourceDesc = shadowActualDesc;
    outResult.hasNativeResourceDesc = true;
    if (finalShadowDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        outResult.encodedStride = preservedEncodedStride
            ? preservedEncodedStride
            : pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                  finalShadowDesc.Format,
                  finalShadowDesc.Buffer.StructureByteStride,
                  (finalShadowDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u);
    }
    return true;
}

bool DecodePendingRawUavSnapshot(
    ScarlettDevice* self,
    const pc_compat::ScarlettDescriptorBridge::PendingRawWriteRequest& req,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult) noexcept
{
    outResult = {};
    outResult.isUav = true;
    if (!self || !self->desktop || req.resLen < 24u ||
        req.viewLen < sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC)) {
        return false;
    }
    const auto* resPtr = reinterpret_cast<const std::byte*>(req.resBytes);
    const auto* viewPtr = reinterpret_cast<const std::byte*>(req.viewBytes);
    const UINT32 resDimRaw = pc_compat::srv_backing::ReadU32(resPtr, 0x00u);
    const UINT64 resByteSize = pc_compat::srv_backing::ReadU64(resPtr, 0x10u);
    const DXGI_FORMAT rawResFmt = (req.resLen >= 0x24u)
        ? static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(resPtr, 0x20u))
        : DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT rawViewFmt = static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(viewPtr, 0x00u));
    const auto uavDim = static_cast<D3D12_UAV_DIMENSION>(pc_compat::srv_backing::ReadU32(viewPtr, 0x04u));
    const UINT64 titleAddr = (req.viewLen >= 0x30u)
        ? pc_compat::srv_backing::ReadU64(viewPtr, 0x28u)
        : 0ull;

    D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    switch (uavDim) {
    case D3D12_UAV_DIMENSION_BUFFER:
        expectedDim = D3D12_RESOURCE_DIMENSION_BUFFER;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1D:
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
        expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE3D:
        expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        break;
    default:
        return false;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.ViewDimension = uavDim;
    UINT64 bufFirstElement = 0ull;
    UINT bufNumElements = 0u;
    UINT bufElemBytes = 0u;
    UINT bufTypedElemBytes = 0u;
    UINT bufEffectiveStride = 0u;
    D3D12_BUFFER_UAV_FLAGS bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
    UINT64 bufViewRequiredBytes = 0ull;
    bool isStridedTyped = false;
    UINT64 stridedStartBytes = 0ull;

    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (resDimRaw != D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }
        bufFirstElement = pc_compat::srv_backing::ReadU64(viewPtr, 0x08u);
        bufNumElements = pc_compat::srv_backing::ReadU32(viewPtr, 0x10u);
        const UINT rawStride = pc_compat::srv_backing::ReadU32(viewPtr, 0x14u);
        const auto rawFlags = static_cast<D3D12_BUFFER_UAV_FLAGS>(
            pc_compat::srv_backing::ReadU32(viewPtr, 0x20u));
        constexpr UINT kStridedTypedFlag = pc_compat::view_reconcile_detail::kScarlettBufferFlagStridedTyped;
        isStridedTyped = (static_cast<UINT>(rawFlags) & kStridedTypedFlag) != 0u;
        DXGI_FORMAT viewFmt = pc_compat::view_reconcile_detail::StripSrgbDxgiFormat(
            pc_compat::TranslateScarlettFormatToDesktop(rawViewFmt, pc_compat::ScarlettFormatUse::UnorderedAccess));
        if ((rawFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u) {
            if (isStridedTyped || bufNumElements == 0u ||
                viewFmt != DXGI_FORMAT_R32_TYPELESS || rawStride != 0u) {
                return false;
            }
            bufElemBytes = 4u;
            bufEffectiveStride = 0u;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_RAW;
            uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        } else if (isStridedTyped) {
            // GDKX 261000 D3D12XBOX_BUFFER_UAV_FLAG_STRIDED_TYPED (0x2):
            // NumElements holds byte offset; StructureByteStride is allowed with a known format.
            if (viewFmt == DXGI_FORMAT_UNKNOWN) {
                return false;
            }
            if (pc_compat::IsTypelessResourceFormat(viewFmt)) {
                viewFmt = pc_compat::view_reconcile_detail::DefaultUavFormatForTypeless(viewFmt);
            }
            bufTypedElemBytes = pc_compat::srv_backing::TypedBufferElementBytes(viewFmt);
            if (bufTypedElemBytes == 0u) {
                return false;
            }
            const UINT strideBytes = (rawStride != 0u) ? rawStride : bufTypedElemBytes;
            if (strideBytes > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
                return false;
            }
            const UINT64 byteOffset = static_cast<UINT64>(bufNumElements);
            if (bufFirstElement > UINT64_MAX / static_cast<UINT64>(strideBytes)) {
                return false;
            }
            const UINT64 elemOffBytes = bufFirstElement * static_cast<UINT64>(strideBytes);
            if (elemOffBytes > UINT64_MAX - byteOffset) {
                return false;
            }
            stridedStartBytes = elemOffBytes + byteOffset;
            if (stridedStartBytes > UINT64_MAX - static_cast<UINT64>(bufTypedElemBytes)) {
                return false;
            }
            bufElemBytes = strideBytes;
            bufEffectiveStride = strideBytes;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
            uavDesc.Format = viewFmt;
            bufViewRequiredBytes = stridedStartBytes + static_cast<UINT64>(bufTypedElemBytes);
        } else if (viewFmt == DXGI_FORMAT_UNKNOWN) {
            if (bufNumElements == 0u ||
                rawStride == 0u || rawStride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
                return false;
            }
            bufElemBytes = rawStride;
            bufEffectiveStride = rawStride;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
            uavDesc.Format = DXGI_FORMAT_UNKNOWN;
        } else {
            if (bufNumElements == 0u || rawStride != 0u) {
                return false;
            }
            if (pc_compat::IsTypelessResourceFormat(viewFmt)) {
                viewFmt = pc_compat::view_reconcile_detail::DefaultUavFormatForTypeless(viewFmt);
            }
            bufElemBytes = pc_compat::srv_backing::TypedBufferElementBytes(viewFmt);
            if (bufElemBytes == 0u) {
                return false;
            }
            bufEffectiveStride = 0u;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
            uavDesc.Format = viewFmt;
        }
        if (!isStridedTyped) {
            if (bufFirstElement > UINT64_MAX - static_cast<UINT64>(bufNumElements)) {
                return false;
            }
            const UINT64 endElem = bufFirstElement + static_cast<UINT64>(bufNumElements);
            if (endElem > UINT64_MAX / static_cast<UINT64>(bufElemBytes)) {
                return false;
            }
            bufViewRequiredBytes = endElem * static_cast<UINT64>(bufElemBytes);
        }
    } else {
        DXGI_FORMAT texFmt = pc_compat::view_reconcile_detail::StripSrgbDxgiFormat(
            pc_compat::TranslateScarlettFormatToDesktop(rawViewFmt, pc_compat::ScarlettFormatUse::UnorderedAccess));
        if (texFmt == DXGI_FORMAT_UNKNOWN && rawResFmt != DXGI_FORMAT_UNKNOWN) {
            texFmt = pc_compat::view_reconcile_detail::StripSrgbDxgiFormat(
                pc_compat::TranslateScarlettFormatToDesktop(rawResFmt, pc_compat::ScarlettFormatUse::UnorderedAccess));
        }
        uavDesc.Format = texFmt;
        switch (uavDim) {
        case D3D12_UAV_DIMENSION_TEXTURE1D:
            uavDesc.Texture1D.MipSlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x08u);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            uavDesc.Texture1DArray.MipSlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x08u);
            uavDesc.Texture1DArray.FirstArraySlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x0Cu);
            uavDesc.Texture1DArray.ArraySize = pc_compat::srv_backing::ReadU32(viewPtr, 0x10u);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            uavDesc.Texture2D.MipSlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x08u);
            uavDesc.Texture2D.PlaneSlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x0Cu);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            uavDesc.Texture2DArray.MipSlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x08u);
            uavDesc.Texture2DArray.FirstArraySlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x0Cu);
            uavDesc.Texture2DArray.ArraySize = pc_compat::srv_backing::ReadU32(viewPtr, 0x10u);
            uavDesc.Texture2DArray.PlaneSlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x14u);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D:
            uavDesc.Texture3D.MipSlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x08u);
            uavDesc.Texture3D.FirstWSlice = pc_compat::srv_backing::ReadU32(viewPtr, 0x0Cu);
            uavDesc.Texture3D.WSize = pc_compat::srv_backing::ReadU32(viewPtr, 0x10u);
            break;
        default:
            break;
        }
    }

    if (titleAddr == 0ull) {
        if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
            if (isStridedTyped ||
                uavDesc.Format == DXGI_FORMAT_UNKNOWN ||
                (bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u ||
                !pc_compat::view_reconcile_detail::SupportsTypedUavStore(*self->desktop.Get(), uavDesc.Format)) {
                return false;
            }
            uavDesc.Buffer = {0ull, (std::max)(1u, bufNumElements), 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        } else {
            if (pc_compat::IsTypelessResourceFormat(uavDesc.Format)) {
                uavDesc.Format = pc_compat::view_reconcile_detail::DefaultUavFormatForTypeless(uavDesc.Format);
            }
            if (uavDesc.Format == DXGI_FORMAT_UNKNOWN ||
                !pc_compat::view_reconcile_detail::SupportsTypedUavStore(*self->desktop.Get(), uavDesc.Format)) {
                uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
            if (uavDim == D3D12_UAV_DIMENSION_TEXTURE1DARRAY && uavDesc.Texture1DArray.ArraySize == 0u) {
                uavDesc.Texture1DArray.ArraySize = 1u;
            } else if (uavDim == D3D12_UAV_DIMENSION_TEXTURE2DARRAY && uavDesc.Texture2DArray.ArraySize == 0u) {
                uavDesc.Texture2DArray.ArraySize = 1u;
            } else if (uavDim == D3D12_UAV_DIMENSION_TEXTURE3D && uavDesc.Texture3D.WSize == 0u) {
                uavDesc.Texture3D.WSize = 1u;
            }
        }
        outResult.ok = true;
        outResult.isNull = true;
        outResult.uavDesc = uavDesc;
        return true;
    }

    if (!self->resourceRegistry || titleAddr < 0x10000ull || titleAddr >= 0x800000000000ull) {
        return false;
    }
    UINT64 lookupAddr = titleAddr;
    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata peekMeta{};
    bool peekHit = self->resourceRegistry->TryPeekAnyMetadata(lookupAddr, peekMeta, expectedDim);
    if (!peekHit) {
        const UINT64 aliasedAddr = pc_compat::TranslateScarlettUmaAlias(titleAddr);
        if (aliasedAddr != 0ull && aliasedAddr != titleAddr &&
            self->resourceRegistry->TryPeekAnyMetadata(aliasedAddr, peekMeta, expectedDim)) {
            lookupAddr = aliasedAddr;
            peekHit = true;
        }
    }
    if (!peekHit && uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        const UINT64 neededUavBytes = (std::max)(resByteSize, bufViewRequiredBytes);
        if (neededUavBytes > 0ull && neededUavBytes <= UmaBackedUavBufferPool::kMaxSingleBytes) {
            auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, 1u);
            UINT64 readableAddr = probe.readable ? (probe.cpuVa ? probe.cpuVa : titleAddr) : 0ull;
            if (readableAddr == 0ull) {
                const UINT64 aliasedAddr = pc_compat::TranslateScarlettUmaAlias(titleAddr);
                if (aliasedAddr != 0ull && aliasedAddr != titleAddr) {
                    const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliasedAddr, 1u);
                    if (aliasProbe.readable) {
                        readableAddr = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliasedAddr;
                    }
                }
            }
            if (readableAddr != 0ull &&
                UmaBackedUavBufferPool::Instance().TryMaterializeAndRegister(
                    self, titleAddr, readableAddr, neededUavBytes)) {
                lookupAddr = titleAddr;
                peekHit = self->resourceRegistry->TryPeekAnyMetadata(lookupAddr, peekMeta, expectedDim);
            }
        }
    }
    if (uavDim != D3D12_UAV_DIMENSION_BUFFER &&
        (!peekHit || !peekMeta.exactBase || peekMeta.desc.Dimension != expectedDim)) {
        if (UmaBackedUavTexturePool::Instance().TryMaterializeAndRegister(
                self, titleAddr, expectedDim, resPtr, req.resLen, uavDesc)) {
            lookupAddr = titleAddr;
            peekHit = self->resourceRegistry->TryPeekAnyMetadata(lookupAddr, peekMeta, expectedDim);
        }
    }
    if (!peekHit) {
        return false;
    }
    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (peekMeta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }
        if (peekMeta.hasNative) {
            if (peekMeta.offset > peekMeta.desc.Width ||
                bufViewRequiredBytes > peekMeta.desc.Width - peekMeta.offset) {
                return false;
            }
            if (isStridedTyped) {
                const UINT64 availBytes = peekMeta.desc.Width - peekMeta.offset;
                const UINT64 boundedAvail =
                    (resByteSize > stridedStartBytes && resByteSize <= availBytes) ? resByteSize : availBytes;
                const UINT64 totalOff = peekMeta.offset + stridedStartBytes;
                const UINT64 tailBytes = boundedAvail - stridedStartBytes;
                const bool exactTyped =
                    (bufEffectiveStride == bufTypedElemBytes) &&
                    ((totalOff % static_cast<UINT64>(bufTypedElemBytes)) == 0ull) &&
                    ((tailBytes / static_cast<UINT64>(bufTypedElemBytes)) > 0ull);
                const bool rawAligned = ((tailBytes & ~3ull) > 0ull);
                if (!exactTyped && !rawAligned) {
                    return false;
                }
            }
        }
    } else if (!peekMeta.exactBase || peekMeta.desc.Dimension != expectedDim) {
        return false;
    }

    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    pc_compat::ScarlettResourceAddressRegistry::ResolveOptions uavResolveOpts{};
    uavResolveOpts.preferredDimension = expectedDim;
    uavResolveOpts.includeProxy = !peekMeta.hasNative;
    uavResolveOpts.includeNative = true;
    bool uavResolvedOk = false;
    if (uavDim == D3D12_UAV_DIMENSION_BUFFER &&
        peekMeta.hasNative &&
        peekMeta.baseAddress != 0ull &&
        peekMeta.baseAddress != lookupAddr &&
        self->resourceRegistry->ResolveAny(peekMeta.baseAddress, resolved, uavResolveOpts) &&
        resolved.native &&
        resolved.exactBase &&
        resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        resolved.desc.Width == peekMeta.desc.Width) {
        resolved.offset = peekMeta.offset;
        resolved.exactBase = peekMeta.exactBase;
        uavResolvedOk = true;
    } else if (self->resourceRegistry->ResolveAny(lookupAddr, resolved, uavResolveOpts)) {
        uavResolvedOk = true;
    }
    if (!uavResolvedOk) {
        return false;
    }
    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }
    } else if (!resolved.exactBase || resolved.desc.Dimension != expectedDim) {
        return false;
    }
    if (!resolved.native && resolved.proxy) {
        ComPtr<pc_compat::ScarlettResource> sr =
            pc_compat::ScarlettResource::AcquireFromResource(resolved.proxy.Get());
        if (sr) {
            const D3D12_RESOURCE_DESC planned = sr->PlannedNativeDesc();
            if ((planned.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
                if (ID3D12Resource* nat = sr->EnsureNative()) {
                    resolved.native = nat;
                    resolved.desc = nat->GetDesc();
                }
            } else {
                outResult.ok = true;
                outResult.resource = resolved.proxy;
                outResult.uavDesc = uavDesc;
                if (isStridedTyped) {
                    outResult.uavDesc.Buffer.FirstElement = bufFirstElement;
                    outResult.uavDesc.Buffer.NumElements = bufNumElements;
                    outResult.uavDesc.Buffer.StructureByteStride = bufEffectiveStride;
                    outResult.uavDesc.Buffer.CounterOffsetInBytes = 0ull;
                    outResult.uavDesc.Buffer.Flags = static_cast<D3D12_BUFFER_UAV_FLAGS>(
                        pc_compat::view_reconcile_detail::kScarlettBufferFlagStridedTyped);
                }
                if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
                    outResult.encodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                        uavDesc.Format,
                        (isStridedTyped && bufEffectiveStride == bufTypedElemBytes) ? 0u : bufEffectiveStride,
                        (bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u);
                }
                return true;
            }
        }
    }
    if (!resolved.native) {
        return false;
    }
    const UINT origBufEncodedStride = (uavDim == D3D12_UAV_DIMENSION_BUFFER)
        ? pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
              uavDesc.Format,
              (isStridedTyped && bufEffectiveStride == bufTypedElemBytes) ? 0u : bufEffectiveStride,
              (bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u)
        : 0u;
    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (resolved.offset > resolved.desc.Width ||
            bufViewRequiredBytes > resolved.desc.Width - resolved.offset) {
            return false;
        }
        if (isStridedTyped) {
            const UINT64 availBytes = resolved.desc.Width - resolved.offset;
            const UINT64 boundedAvail =
                (resByteSize > stridedStartBytes && resByteSize <= availBytes) ? resByteSize : availBytes;
            const UINT64 totalOffBytes = resolved.offset + stridedStartBytes;
            const UINT64 tailBytes = boundedAvail - stridedStartBytes;
            const bool exactTyped =
                (bufEffectiveStride == bufTypedElemBytes) &&
                ((totalOffBytes % static_cast<UINT64>(bufTypedElemBytes)) == 0ull);
            if (exactTyped) {
                const UINT64 elemCount = (std::min)(
                    tailBytes / static_cast<UINT64>(bufTypedElemBytes),
                    static_cast<UINT64>(UINT_MAX));
                if (elemCount == 0ull) {
                    return false;
                }
                uavDesc.Buffer.FirstElement = totalOffBytes / static_cast<UINT64>(bufTypedElemBytes);
                uavDesc.Buffer.NumElements = static_cast<UINT>(elemCount);
                uavDesc.Buffer.StructureByteStride = 0u;
                uavDesc.Buffer.CounterOffsetInBytes = 0ull;
                uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
            } else {
                const UINT64 rawSpanBytes = (std::min)(
                    tailBytes & ~3ull,
                    static_cast<UINT64>(UINT_MAX) * 4ull);
                if (rawSpanBytes == 0ull) {
                    return false;
                }
                if ((totalOffBytes & 15ull) != 0ull) {
                    ComPtr<ID3D12Resource> shadowRes;
                    if (!self->descriptors ||
                        !self->descriptors->AcquireUnalignedRawBufferShadow(
                            resolved.native.Get(), totalOffBytes, rawSpanBytes, true, shadowRes)) {
                        return false;
                    }
                    outResult.ok = true;
                    outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                        shadowRes, resolved.native.Get(), totalOffBytes, rawSpanBytes, false);
                    outResult.uavDesc = pc_compat::MakeOffsetZeroRawUavDesc(rawSpanBytes);
                    outResult.nativeResourceDesc = shadowRes->GetDesc();
                    outResult.hasNativeResourceDesc = true;
                    outResult.resource = std::move(shadowRes);
                    outResult.encodedStride = origBufEncodedStride;
                    return true;
                }
                uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                uavDesc.Buffer.FirstElement = totalOffBytes / 4ull;
                uavDesc.Buffer.NumElements = static_cast<UINT>(rawSpanBytes / 4ull);
                uavDesc.Buffer.StructureByteStride = 0u;
                uavDesc.Buffer.CounterOffsetInBytes = 0ull;
                uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            }
        } else {
            const UINT64 totalOffBytes =
                resolved.offset + bufFirstElement * static_cast<UINT64>(bufElemBytes);
            const UINT64 viewSpanBytes =
                static_cast<UINT64>(bufNumElements) * static_cast<UINT64>(bufElemBytes);
            const bool isStructuredOrRaw =
                (bufEffectiveStride > 0u) || ((bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u);
            if (isStructuredOrRaw &&
                ((totalOffBytes & 15ull) != 0ull) &&
                ((viewSpanBytes & 3ull) == 0ull) &&
                viewSpanBytes > 0ull &&
                (viewSpanBytes / 4ull) <= static_cast<UINT64>(UINT_MAX)) {
                ComPtr<ID3D12Resource> shadowRes;
                if (self->descriptors &&
                    self->descriptors->AcquireUnalignedRawBufferShadow(
                        resolved.native.Get(), totalOffBytes, viewSpanBytes, true, shadowRes)) {
                    outResult.ok = true;
                    outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                        shadowRes, resolved.native.Get(), totalOffBytes, viewSpanBytes, false);
                    outResult.uavDesc = pc_compat::MakeOffsetZeroRawUavDesc(viewSpanBytes);
                    outResult.nativeResourceDesc = shadowRes->GetDesc();
                    outResult.hasNativeResourceDesc = true;
                    outResult.resource = std::move(shadowRes);
                    outResult.encodedStride = origBufEncodedStride;
                    return true;
                }
                if ((resolved.offset % static_cast<UINT64>(bufElemBytes)) != 0ull) {
                    return false;
                }
            }
            if ((resolved.offset % static_cast<UINT64>(bufElemBytes)) == 0ull) {
                uavDesc.Buffer.FirstElement = bufFirstElement + (resolved.offset / static_cast<UINT64>(bufElemBytes));
                uavDesc.Buffer.NumElements = bufNumElements;
                uavDesc.Buffer.StructureByteStride = bufEffectiveStride;
                uavDesc.Buffer.CounterOffsetInBytes = 0ull;
                uavDesc.Buffer.Flags = bufEffectiveFlags;
                if (bufEffectiveStride > 0u) {
                    (void)pc_compat::TryConvertStructuredBufferUavToRaw(uavDesc);
                }
            } else {
                if (!isStructuredOrRaw &&
                    viewSpanBytes > 0ull &&
                    self->desktop &&
                    pc_compat::view_reconcile_detail::SupportsTypedUavStore(*self->desktop.Get(), uavDesc.Format) &&
                    self->descriptors) {
                    ComPtr<ID3D12Resource> shadowRes;
                    if (self->descriptors->AcquireUnalignedRawBufferShadow(
                            resolved.native.Get(), totalOffBytes, viewSpanBytes, true, shadowRes)) {
                        uavDesc.Buffer = {0ull, bufNumElements, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
                        outResult.ok = true;
                        outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                            shadowRes, resolved.native.Get(), totalOffBytes, viewSpanBytes, false);
                        outResult.uavDesc = uavDesc;
                        outResult.nativeResourceDesc = shadowRes->GetDesc();
                        outResult.hasNativeResourceDesc = true;
                        outResult.resource = std::move(shadowRes);
                        outResult.encodedStride = origBufEncodedStride;
                        return true;
                    }
                }
                const bool canUseRawAlias =
                    (bufEffectiveStride > 0u) &&
                    ((totalOffBytes & 15ull) == 0ull) &&
                    ((viewSpanBytes & 3ull) == 0ull) &&
                    viewSpanBytes > 0ull &&
                    (viewSpanBytes / 4ull) <= static_cast<UINT64>(UINT_MAX);
                if (!canUseRawAlias) {
                    return false;
                }
                uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                uavDesc.Buffer.FirstElement = totalOffBytes / 4ull;
                uavDesc.Buffer.NumElements = static_cast<UINT>(viewSpanBytes / 4ull);
                uavDesc.Buffer.StructureByteStride = 0u;
                uavDesc.Buffer.CounterOffsetInBytes = 0ull;
                uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            }
        }
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
    pc_compat::ScarlettViewReconcileResult uavDiag{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = pc_compat::ReconcileDesktopUavDesc(
        *self->desktop.Get(), resolved.native.Get(), &uavDesc, reconciled, rawResFmt, &uavDiag);
    if (uavDiag.descReadFailed) {
        return false;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC finalDesc = effDesc ? *effDesc : uavDesc;
    if (uavDim != D3D12_UAV_DIMENSION_BUFFER) {
        const UINT mips = resolved.desc.MipLevels ? static_cast<UINT>(resolved.desc.MipLevels) : 1u;
        const UINT arraySize = resolved.desc.DepthOrArraySize ? static_cast<UINT>(resolved.desc.DepthOrArraySize) : 1u;
        switch (finalDesc.ViewDimension) {
        case D3D12_UAV_DIMENSION_TEXTURE1D:
            if (finalDesc.Texture1D.MipSlice >= mips) {
                finalDesc.Texture1D.MipSlice = mips - 1u;
            }
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            if (finalDesc.Texture1DArray.MipSlice >= mips) {
                finalDesc.Texture1DArray.MipSlice = mips - 1u;
            }
            if (finalDesc.Texture1DArray.FirstArraySlice >= arraySize) {
                finalDesc.Texture1DArray.FirstArraySlice = arraySize - 1u;
            }
            finalDesc.Texture1DArray.ArraySize = ResolveConcreteSliceCount(
                finalDesc.Texture1DArray.FirstArraySlice, finalDesc.Texture1DArray.ArraySize, arraySize);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            if (finalDesc.Texture2D.MipSlice >= mips) {
                finalDesc.Texture2D.MipSlice = mips - 1u;
            }
            finalDesc.Texture2D.PlaneSlice = 0u;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            if (finalDesc.Texture2DArray.MipSlice >= mips) {
                finalDesc.Texture2DArray.MipSlice = mips - 1u;
            }
            if (finalDesc.Texture2DArray.FirstArraySlice >= arraySize) {
                finalDesc.Texture2DArray.FirstArraySlice = arraySize - 1u;
            }
            finalDesc.Texture2DArray.ArraySize = ResolveConcreteSliceCount(
                finalDesc.Texture2DArray.FirstArraySlice, finalDesc.Texture2DArray.ArraySize, arraySize);
            finalDesc.Texture2DArray.PlaneSlice = 0u;
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D: {
            if (finalDesc.Texture3D.MipSlice >= mips) {
                finalDesc.Texture3D.MipSlice = mips - 1u;
            }
            const UINT mipDepth = (std::max)(1u, arraySize >> finalDesc.Texture3D.MipSlice);
            if (finalDesc.Texture3D.FirstWSlice >= mipDepth) {
                finalDesc.Texture3D.FirstWSlice = mipDepth - 1u;
            }
            finalDesc.Texture3D.WSize = ResolveConcreteSliceCount(
                finalDesc.Texture3D.FirstWSlice, finalDesc.Texture3D.WSize, mipDepth);
            break;
        }
        default:
            break;
        }
    }
    const bool willUseShadow =
        !(resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        uavDiag.requiresTypelessResource ||
        uavDiag.unsupportedOnDevice ||
        resolved.desc.SampleDesc.Count > 1u ||
        (resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         finalDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
         finalDesc.Texture2DArray.ArraySize != UINT_MAX &&
         (UINT64{finalDesc.Texture2DArray.FirstArraySlice} + UINT64{finalDesc.Texture2DArray.ArraySize}) >
             resolved.desc.DepthOrArraySize);
    if (resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && resolved.native) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
            resolved.native.Get(), 0ull, UINT64_MAX);
    }
    if (willUseShadow) {
        return TryMaterializeShadowUavForPendingRaw(
            self, resolved.native.Get(), resolved.desc, uavDesc, finalDesc, outResult,
            origBufEncodedStride);
    }
    outResult.ok = true;
    outResult.resource = std::move(resolved.native);
    outResult.uavDesc = finalDesc;
    outResult.nativeResourceDesc = resolved.desc;
    outResult.hasNativeResourceDesc = true;
    if (finalDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        outResult.encodedStride = origBufEncodedStride
            ? origBufEncodedStride
            : pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                  finalDesc.Format,
                  finalDesc.Buffer.StructureByteStride,
                  (finalDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u);
    }
    return true;
}

bool MaterializePendingRawDescriptorCallback(
    void* rawCtx,
    const pc_compat::ScarlettDescriptorBridge::PendingRawWriteRequest& req,
    bool commitToDestination,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult) noexcept
{
    auto* self = static_cast<ScarlettDevice*>(rawCtx);
    if (!self) {
        outResult = {};
        return false;
    }
    static_cast<void>(commitToDestination);
    return req.isUav
        ? DecodePendingRawUavSnapshot(self, req, outResult)
        : DecodePendingRawSrvSnapshot(self, req, outResult);
}

inline void EnsurePendingRawCallbacksRegistered(ScarlettDevice* self) noexcept
{
    if (!self || !self->descriptors) {
        return;
    }
    if (!self->descriptors->HasPendingRawMaterializeCallback()) {
        self->descriptors->SetPendingRawMaterializeCallback(&MaterializePendingRawDescriptorCallback, self);
    }
}

} // namespace

UINT64 GetSrvWriteDedupHits() noexcept
{
    UINT64 hits = 0u;
    for (const auto& shard : g_srvWriteDedupCounters) {
        hits += shard.hits.load(std::memory_order_relaxed);
    }
    hits += pc_compat::descriptor_bridge_detail::GetBridgeSrvWriteDedupHits();
    return hits;
}

void NoteSrvSlotInvalidatedShared(SIZE_T destination) noexcept
{
    if (destination != 0u) {
        NoteSrvSlotInvalidated(destination);
    }
}

UINT64 ScarlettDevice::ComputeMockBackingBytes(ID3D12Device& desktop, const D3D12_RESOURCE_DESC& requested,
                                               const D3D12_RESOURCE_DESC& native) noexcept
{
    UINT64 bytes = 0;
    const auto info = desktop.GetResourceAllocationInfo(1, 1, &native);
    if (info.SizeInBytes != 0 && info.SizeInBytes != UINT64_MAX) {
        bytes = info.SizeInBytes;
    }
    if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (requested.Width > bytes) {
            bytes = requested.Width;
        }
    } else {
        if (bytes == 0) {
            const UINT64 height = requested.Height ? requested.Height : 1u;
            const UINT64 depth = requested.DepthOrArraySize ? requested.DepthOrArraySize : 1u;
            bytes = requested.Width * height * depth * 16ull;
        }
        if (native.SampleDesc.Count == 1u) {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
            UINT rows = 0;
            UINT64 totalBytes = 0;
            desktop.GetCopyableFootprints(&native, 0, 1, 0, &footprint, &rows, nullptr, &totalBytes);
            if (totalBytes != UINT64_MAX) {
                // CPU writes may fill the padding of the last row as well.
                const UINT64 linearBytes = UINT64{footprint.Footprint.RowPitch} * rows *
                                           footprint.Footprint.Depth;
                bytes = (std::max)(bytes, linearBytes);
            }
        }
        if (requested.SampleDesc.Count > native.SampleDesc.Count && native.SampleDesc.Count > 0u) {
            const UINT64 scale = (requested.SampleDesc.Count + native.SampleDesc.Count - 1u) /
                                 native.SampleDesc.Count;
            if (scale > 1u && bytes <= UINT64_MAX / scale) {
                bytes *= scale;
            }
        }
    }
    return bytes;
}

void ScarlettDevice::OnScarlettResourceDestroyed(
    void* ctx, ID3D12Resource* nativeRes, UINT64 accountedBytes, bool isL1,
    const pc_compat::ScarlettResourceRetirement& retirement) noexcept
{
    if (!ctx) {
        return;
    }
    auto* state = static_cast<ResourceLifecycleState*>(ctx);
    if (auto budget = state->vramBudget.lock()) {
        budget->RecordUmaFree(accountedBytes, isL1);
    }
    if (nativeRes && retirement.hasSurvivingNativeBinding) {
        // Other title VAs still use the same native backing. Unlink only
        // the retired VA(s), not the shared resource or its ownership state.
        if (auto pageDir = state->translatedPageDirectory.lock()) {
            const auto unlink = [&](const auto& binding) {
                if (binding.native == nativeRes && !binding.sameBaseStillBound)
                    pageDir->UnregisterTitleBufferBinding(nativeRes, binding.baseAddress);
            };
            unlink(retirement.owned);
            unlink(retirement.primary);
        }
        return;
    }
    if (nativeRes) {
        // Revoke VA-dependent owners on final binding removal so they cannot
        // keep the native object alive forever. GPU ownership and native VA
        // identity are retired separately by its native lifetime tag.
        ShadowUavTwinPool::Instance().EraseForSource(nativeRes);
        const D3D12_RESOURCE_DESC destroyedDesc = nativeRes->GetDesc();
        if (destroyedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (auto pageDir = state->translatedPageDirectory.lock()) {
                pageDir->UnregisterTitleBuffer(nativeRes);
            }
            ForgetUmaRefreshedBuffer(nativeRes);
        }
        if (auto descs = state->descriptors.lock()) {
            descs->PurgeClearViewResource(nativeRes);
            descs->ForgetMirroredResource(nativeRes);
        }
        if (auto shared = state->activePassShared.lock()) {
            shared->PurgeResource(nativeRes);
        }
    }
}

void ScarlettDevice::OnScarlettLazyResourceDestroyed(
    void* ctx, pc_compat::ScarlettResource* /*self*/, UINT64 lazyDeferredBytes) noexcept
{
    if (!ctx || lazyDeferredBytes == 0ull) {
        return;
    }
    auto* state = static_cast<ResourceLifecycleState*>(ctx);
    if (auto budget = state->vramBudget.lock()) {
        budget->RecordLazyUmaFree(lazyDeferredBytes);
    }
}

HRESULT ScarlettDevice::WrapScarlettResource(ScarlettDevice* self, ID3D12Resource* native, const void* titleAddress,
                                             UINT64 backingBytes, REFIID iid, void** out,
                                             const D3D12_RESOURCE_DESC* scarlettDesc,
                                             bool isDefaultHeap,
                                             pc_compat::ScarlettResourceDestroyHook destroyHook,
                                             bool* outWrapped) noexcept
{
    if (outWrapped) {
        *outWrapped = false;
    }
    if (self && self->lifecycleState) {
        const HRESULT chargeHr = pc_compat::ScarlettBackingBudgetTag::AttachResource(
            native, self->vramBudget, self->vramBudget ? destroyHook.accountedBytes : 0ull,
            destroyHook.isL1, self->lifecycleState, &RetireNativeResourceIdentity);
        if (FAILED(chargeHr)) return chargeHr;
        destroyHook.accountedBytes = 0ull;
    }
    const HRESULT wrapHr = pc_compat::ScarlettResource::Wrap(
        native, reinterpret_cast<UINT64>(titleAddress), backingBytes, isDefaultHeap, iid, out,
        self ? self->resourceRegistry : nullptr, scarlettDesc, std::move(destroyHook));
    if (wrapHr == E_NOINTERFACE) {
        return native->QueryInterface(iid, out);
    }
    if (SUCCEEDED(wrapHr) && outWrapped) {
        *outWrapped = true;
    }
    // Register native Desktop buffer GPU VA ranges for wrapped buffers whose
    // ScarlettResource::GetGPUVirtualAddress() returns native->GetGPUVirtualAddress()
    // (all non-DEFAULT buffers and all non-UMA buffers with titleAddress == nullptr).
    if (SUCCEEDED(wrapHr) && native && self && self->lifecycleState &&
        (!isDefaultHeap || titleAddress == nullptr)) {
        const D3D12_RESOURCE_DIMENSION dim = scarlettDesc
            ? scarlettDesc->Dimension
            : native->GetDesc().Dimension;
        if (dim == D3D12_RESOURCE_DIMENSION_BUFFER) {
            const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = native->GetGPUVirtualAddress();
            const UINT64 width = native->GetDesc().Width;
            if (gpuVa != 0ull && width > 0ull) {
                self->lifecycleState->nativeBufferGpuVas.Register(native, gpuVa, width);
            }
        }
    }
    if (SUCCEEDED(wrapHr) && native && titleAddress && isDefaultHeap &&
        backingBytes >= pc_compat::ScarlettTranslatedPageDirectory::kPageBytes &&
        self && self->lifecycleState) {
        if (auto pageDir = self->lifecycleState->translatedPageDirectory.lock()) {
            if (!scarlettDesc || scarlettDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                const D3D12_RESOURCE_DESC nativeDesc = native->GetDesc();
                if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u) {
                    (void)pageDir->RegisterTitleBuffer(
                        native,
                        reinterpret_cast<UINT64>(titleAddress),
                        backingBytes,
                        false);
                }
            }
        }
    }
    return wrapHr;
}

HRESULT ScarlettDevice::CreateUmaResource(void* device, const void* titleAddress, const D3D12_RESOURCE_DESC* desc,
                                          REFIID iid, void** out, const char* sourceTag,
                                          const D3D12_HEAP_PROPERTIES* properties,
                                          const D3D12_CLEAR_VALUE* clear)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || !desc->Width) {
        return E_INVALIDARG;
    }
    const auto self = static_cast<ScarlettDevice*>(device);

    // Step 1: Safely read optional title heap properties, sanitize the native resource desc,
    // and estimate allocation size BEFORE any synthetic ALLOW_UNORDERED_ACCESS injection.
    std::optional<D3D12_HEAP_PROPERTIES> requestedHeapProps;
    if (properties) {
        D3D12_HEAP_PROPERTIES snapshot{};
        if (pc_compat::scarlett_format_policy_detail::ReadStructSafePolicy(properties, snapshot)) {
            requestedHeapProps = snapshot;
        }
    }
    D3D12_RESOURCE_DESC native =
        pc_compat::SanitizeScarlettResourceDesc(*self->desktop.Get(), *desc);
    if (!pc_compat::PreservesScarlettRequiredResourceCapabilities(*desc, native)) {
        pc_compat::Trace("[pc_compat] Scarlett UMA unsupported capabilities src=%s requestedFlags=0x%X nativeFlags=0x%X requestedSamples=%u nativeSamples=%u",
                         sourceTag, static_cast<UINT>(desc->Flags), static_cast<UINT>(native.Flags),
                         desc->SampleDesc.Count, native.SampleDesc.Count);
        LogUmaResourceFailure(sourceTag, DXGI_ERROR_UNSUPPORTED, *desc, native);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool isBuffer = (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool isRtOrDs =
        (native.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    const bool explicitTitleUav =
        (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    UINT64 estBytes = 0ull;
    if (isBuffer) {
        estBytes = native.Width;
    } else {
        const auto allocInfo = self->desktop->GetResourceAllocationInfo(0u, 1u, &native);
        if (allocInfo.SizeInBytes != 0ull && allocInfo.SizeInBytes != UINT64_MAX) {
            estBytes = allocInfo.SizeInBytes;
        } else {
            const UINT64 w = native.Width ? native.Width : 1ull;
            const UINT64 h = native.Height ? static_cast<UINT64>(native.Height) : 1ull;
            const UINT64 d = native.DepthOrArraySize ? static_cast<UINT64>(native.DepthOrArraySize) : 1ull;
            if (w <= (1ull << 20) && h <= (1ull << 16) && d <= (1ull << 12)) {
                estBytes = w * h * d * 4ull;
            } else {
                estBytes = 0ull;
            }
        }
    }

    // Step 2: XMem describes the Xbox allocation, not the desktop heap
    // footprint. Desktop alignment/format expansion can exceed its extent.
    pc_compat::ScarlettTextureLayout scarlettTexLayout{};
    const bool hasScarlettTexLayout = !isBuffer &&
        pc_compat::ComputeScarlettTextureLayout(*desc, scarlettTexLayout) == S_OK;
    const UINT64 titleMetadataBytes = isBuffer ? desc->Width :
        (hasScarlettTexLayout ? static_cast<UINT64>(scarlettTexLayout.totalSizeBytes) : 0ull);
    pc_compat::ScarlettXMemRegionMetadata xmemMetadata{};
    if (titleAddress != nullptr && titleMetadataBytes > 0ull) {
        xmemMetadata = pc_compat::QueryScarlettXMemRegionMetadata(
            static_cast<UINT64>(reinterpret_cast<std::uintptr_t>(titleAddress)), titleMetadataBytes);
    }

    // Step 3: Build unified placement request and evaluate once with cached adapter features.
    pc_compat::ScarlettResourcePlacementRequest placeReq{};
    placeReq.dimension = native.Dimension;
    placeReq.flags = native.Flags;
    placeReq.byteSize = estBytes;
    placeReq.hasTitleAddress = (titleAddress != nullptr);
    placeReq.requestedHeapProperties = requestedHeapProps;
    placeReq.gpuWrite = isRtOrDs || explicitTitleUav;
    placeReq.isLongLivedPool = isBuffer && estBytes >= 256ull * 1024ull;
    placeReq.xmem = xmemMetadata;

    pc_compat::MemoryArchitecture knownArch{};
    if (self->cachedFeatures.initialized) {
        knownArch.uma = self->cachedFeatures.isUma;
        knownArch.cacheCoherentUma = self->cachedFeatures.isCacheCoherentUma;
        knownArch.nodeIndex = 0u;
        knownArch.gpuUploadHeapSupported = self->cachedFeatures.gpuUploadHeapSupported;
    }

    pc_compat::ScarlettPlacementDecision placement =
        pc_compat::EvaluateScarlettResourcePlacement(
            self->desktop.Get(),
            placeReq,
            self->vramBudget.get(),
            8ull * 1024ull * 1024ull,
            pc_compat::StaticGraphicsInPlaceEnabled(),
            /*inPlaceUavOptIn=*/false,
            self->cachedFeatures.initialized ? &knownArch : nullptr);

    const bool isReadbackHeap =
        (placement.strategy == pc_compat::ScarlettBackingStrategy::SystemReadbackHeap) ||
        (requestedHeapProps.has_value() && requestedHeapProps->Type == D3D12_HEAP_TYPE_READBACK);

    // Step 4: Attempt zero-copy InPlace L0 import BEFORE synthetic UAV injection.
    // PrivateAddress retains the strict 64 KiB MEM_PRIVATE committed boundary;
    // StaticGraphicsSection is validated by XMemCompatOpenStaticGraphicsView.
    if (placement.strategy == pc_compat::ScarlettBackingStrategy::InPlaceZeroCopyL0 &&
        titleAddress != nullptr && isBuffer) {
        const bool useStaticGraphics =
            (placement.inPlaceKind == pc_compat::ScarlettInPlaceBackingKind::StaticGraphicsSection);
        const bool inPlaceSpanEligible = useStaticGraphics
            ? true
            : IsEligiblePrivateCommitted64KBuffer(titleAddress, native.Width, isReadbackHeap);
        const auto physicalSpan = useStaticGraphics
            ? pc_compat::mapped_identity::QueryDirectPhysicalSpan(
                reinterpret_cast<UINT64>(titleAddress), static_cast<SIZE_T>(native.Width))
            : pc_compat::mapped_identity::DirectPhysicalSpan{};
        const auto mappingStillCurrent = [&]() noexcept {
            if (xmemMetadata.mappingGeneration.has_value() &&
                *xmemMetadata.mappingGeneration != pc_compat::mapped_identity::MappingGeneration())
                return false;
            if (!useStaticGraphics) return true;
            return physicalSpan.SameObservation(pc_compat::mapped_identity::QueryDirectPhysicalSpan(
                reinterpret_cast<UINT64>(titleAddress), static_cast<SIZE_T>(native.Width)));
        };
        if (!mappingStillCurrent()) {
            pc_compat::ScarlettInPlaceHeapTelemetry::Instance().RecordFallback(
                pc_compat::ScarlettInPlaceHeapFailureReason::MappingChangedDuringImport, E_ABORT);
        } else if (!inPlaceSpanEligible) {
            pc_compat::ScarlettInPlaceHeapTelemetry::Instance().RecordFallback(
                pc_compat::ScarlettInPlaceHeapFailureReason::PrivateSpanPolicyRejected, E_INVALIDARG);
        } else {
            struct InPlaceResourceOwner {
                std::shared_ptr<ResourceLifecycleState> lifecycleState;
                pc_compat::ScarlettZeroCopyBufferBinding binding;
            };
            std::shared_ptr<InPlaceResourceOwner> inPlaceOwner;
            try {
                inPlaceOwner = std::make_shared<InPlaceResourceOwner>();
            } catch (...) {
                inPlaceOwner.reset();
            }
            if (inPlaceOwner) {
                inPlaceOwner->lifecycleState = self->lifecycleState;
                const HRESULT inPlaceHr = pc_compat::TryOpenScarlettInPlaceBuffer(
                    *self->desktop.Get(),
                    titleAddress,
                    native,
                    &inPlaceOwner->binding,
                    nullptr,
                    /*requireCpuReadbackSafe=*/isReadbackHeap,
                    self->vramBudget,
                    L"Scarlett 0x428 in-place buffer",
                    useStaticGraphics);
                ID3D12Resource* inPlaceRes = inPlaceOwner->binding.Resource();
                // TryOpenScarlettInPlaceBuffer has already attached the heap lease.
                // A remap between metadata selection and lease acquisition must not
                // publish a resource backed by a different physical allocation.
                const bool currentMapping = mappingStillCurrent();
                if (SUCCEEDED(inPlaceHr) && !currentMapping) {
                    pc_compat::ScarlettInPlaceHeapTelemetry::Instance().RecordFallback(
                        pc_compat::ScarlettInPlaceHeapFailureReason::MappingChangedDuringImport, E_ABORT);
                }
                if (SUCCEEDED(inPlaceHr) && currentMapping && inPlaceRes != nullptr &&
                    inPlaceOwner->binding.ByteOffsetInResource() == 0u &&
                    SUCCEEDED(inPlaceRes->SetPrivateData(
                        kScarlettInPlaceBufferGuid, sizeof(kScarlettInPlaceBufferTag),
                        &kScarlettInPlaceBufferTag))) {
                    const UINT64 inPlaceBackingBytes =
                        pc_compat::ComputeScarlettBackingBytes(*self->desktop.Get(), *desc, native);
                    pc_compat::ScarlettResourceDestroyHook inPlaceHook{};
                    if (self->lifecycleState) {
                        inPlaceHook.fn = &OnScarlettResourceDestroyed;
                        inPlaceHook.owner = inPlaceOwner;
                        inPlaceHook.ctx = self->lifecycleState.get();
                        inPlaceHook.accountedBytes = 0ull;
                        inPlaceHook.isL1 = false;
                    } else {
                        inPlaceHook.owner = inPlaceOwner;
                    }
                    bool wasWrapped = false;
                    // In-place buffers live directly in CPU-visible L0 system RAM (CUSTOM heap).
                    // Pass isDefaultHeap=false so CopyBufferRegion does not concurrently CPU-mirror
                    // over the same RAM while the GPU executes the copy.
                    const HRESULT wrapHr = WrapScarlettResource(
                        self, inPlaceRes, titleAddress, inPlaceBackingBytes,
                        iid, out, desc, /*isDefaultHeap=*/false, std::move(inPlaceHook), &wasWrapped);
                    if (SUCCEEDED(wrapHr) && wasWrapped && *out) {
                        static std::atomic<uint64_t> s_inPlaceUmaTrace{0};
                        if (pc_compat::ShouldSampleHotTrace(s_inPlaceUmaTrace, false)) {
                            pc_compat::Trace(
                                "[pc_compat] Scarlett UMA resource dimension=%u width=%llu height=%u format=%u "
                                "flags=0x%X samples=%u,%u src=%s titleAddr=%p pool=%s backing=%llu -> 0x%08lX",
                                static_cast<UINT>(native.Dimension), static_cast<unsigned long long>(native.Width),
                                native.Height, static_cast<UINT>(native.Format), static_cast<UINT>(native.Flags),
                                native.SampleDesc.Count, native.SampleDesc.Quality, sourceTag, titleAddress,
                                useStaticGraphics ? "STATIC_XMEM" : "INPLACE",
                                static_cast<unsigned long long>(inPlaceBackingBytes), static_cast<DWORD>(wrapHr));
                        }
                        return wrapHr;
                    }
                    if (*out) {
                        static_cast<IUnknown*>(*out)->Release();
                        *out = nullptr;
                    }
                }
            }
        }

        // A changed mapping invalidates the old protection and bandwidth metadata
        // for the committed fallback as well. Refresh only when the epoch changed.
        if (!mappingStillCurrent()) {
            xmemMetadata = pc_compat::QueryScarlettXMemRegionMetadata(
                reinterpret_cast<UINT64>(titleAddress), native.Width);
            placeReq.xmem = xmemMetadata;
        }
        // InPlace path declined or failed: re-evaluate with InPlace disabled so
        // CreateCommittedResource never receives InPlace-specific L0 CUSTOM heap/initialState.
        const auto fallbackHeadroom = pc_compat::QueryDynamicGpuUploadHeadroom(
            self->desktop.Get(), self->vramBudget.get(), 8ull * 1024ull * 1024ull);
        placement = pc_compat::EvaluateScarlettResourcePlacementFromHeadroom(
            fallbackHeadroom,
            placeReq,
            pc_compat::ScarlettInPlaceHeapMode::Disabled,
            /*staticGraphicsInPlaceEnabled=*/false,
            /*inPlaceUavOptIn=*/false,
            self->cachedFeatures.initialized ? &knownArch : nullptr);
    }

    // Step 5: Resolve non-InPlace committed heap properties, initial state, and gate
    // synthetic ALLOW_UNORDERED_ACCESS strictly on placement.allowSyntheticUavFlag.
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_COMMON;
    bool isDefaultHeap = placement.isDefaultHeap;
    if (placement.placement.primary.has_value()) {
        heap = *placement.placement.primary;
        initialState = placement.initialState;
    }
    if (titleAddress != nullptr &&
        placement.strategy != pc_compat::ScarlettBackingStrategy::SystemUploadHeap &&
        placement.strategy != pc_compat::ScarlettBackingStrategy::SystemReadbackHeap) {
        // Non-InPlace title-backed resources without explicit UPLOAD/READBACK heaps must retain
        // isDefaultHeap=true so ScarlettResource preserves titleAddress GPU VA and UMA mirroring.
        isDefaultHeap = true;
    }

    if (placement.allowSyntheticUavFlag) {
        if (isBuffer &&
            isDefaultHeap &&
            heap.Type != D3D12_HEAP_TYPE_UPLOAD &&
            heap.Type != D3D12_HEAP_TYPE_READBACK &&
            heap.Type != D3D12_HEAP_TYPE_GPU_UPLOAD) {
            // Xbox Scarlett allows binding DEFAULT buffers as UAVs without an explicit flag.
            // Only inject when GDKX metadata does not explicitly mark the region GPU-read-only.
            native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                static_cast<UINT>(native.Flags) |
                static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        } else if (!isBuffer &&
                   isDefaultHeap &&
                   heap.Type != D3D12_HEAP_TYPE_UPLOAD &&
                   heap.Type != D3D12_HEAP_TYPE_READBACK &&
                   native.SampleDesc.Count <= 1u &&
                   !(native.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
                   !(native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                   !pc_compat::IsBlockCompressedDxgiFormat(native.Format) &&
                   !pc_compat::view_reconcile_detail::IsSrgbDxgiFormat(native.Format)) {
            // Xbox Scarlett allows compute UAV writes directly into color render targets and
            // non-BC textures without an explicit UAV flag. Enabling ALLOW_UNORDERED_ACCESS
            // when supported avoids detached UAV shadow twins with no copy-back.
            const DXGI_FORMAT uavQueryFmt = pc_compat::ResolveScarlettQueryFormat(
                native.Format, /*forDepthStencil=*/false, /*forUav=*/true);
            D3D12_FEATURE_DATA_FORMAT_SUPPORT uavSupport{};
            if (pc_compat::scarlett_format_policy_detail::QueryFormatSupport(
                    *self->desktop.Get(), uavQueryFmt, uavSupport) &&
                pc_compat::scarlett_format_policy_detail::SupportsTypedUavStore(uavSupport)) {
                native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                    static_cast<UINT>(native.Flags) |
                    static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
            }
        }
    }

    // F1: 0x428 (CreateResourceFromAddressX, titleAddress != nullptr) uses lazy
    // desktop VRAM allocation so unreferenced UMA aliased RTs/DSs/buffers/textures
    // commit 0 bytes of desktop VRAM until first real GPU use (EnsureNative).
    // 0x3F8 (titleAddress == nullptr) stays eager as before.
    if (titleAddress != nullptr) {
        D3D12_CLEAR_VALUE nativeClear{};
        const D3D12_CLEAR_VALUE* sanitizedClear =
            ResolveEffectiveScarlettClearValue(native, desc, clear, nativeClear);

        UINT64 backingBytes = pc_compat::ComputeScarlettBackingBytes(*self->desktop.Get(), *desc, native);
        if (hasScarlettTexLayout &&
            static_cast<UINT64>(scarlettTexLayout.totalSizeBytes) > backingBytes) {
            backingBytes = static_cast<UINT64>(scarlettTexLayout.totalSizeBytes);
        }

        std::shared_ptr<LazyUmaMaterializerContext> matCtx;
        try {
            matCtx = std::make_shared<LazyUmaMaterializerContext>();
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        matCtx->desktopDevice = self->desktop;
        matCtx->lifecycleState = self->lifecycleState;
        matCtx->umaUploader = self->umaUploader;
        matCtx->scarlettDesc = *desc;
        matCtx->baseHeap = heap;
        matCtx->baseInitialState = initialState;
        matCtx->requestedHeapProperties = requestedHeapProps;
        matCtx->titleMetadataBytes = titleMetadataBytes;
        matCtx->cachedArch = knownArch;
        matCtx->hasCachedArch = self->cachedFeatures.initialized;
        matCtx->isDefaultHeap = isDefaultHeap;
        matCtx->isUmaDevice = self->cachedFeatures.isUma;
        matCtx->hasScarlettTexLayout = hasScarlettTexLayout;
        matCtx->scarlettTexLayoutTotalBytes = hasScarlettTexLayout
            ? static_cast<UINT64>(scarlettTexLayout.totalSizeBytes) : 0ull;
        matCtx->backingBytes = backingBytes;

        pc_compat::ScarlettResourceLazySpec spec{};
        spec.fn = &MaterializeLazyUmaResource;
        spec.owner = matCtx;
        spec.ctx = matCtx.get();
        spec.desktopDevice = self->desktop.Get();
        spec.nativeDesc = native;
        spec.plannedHeap = heap;
        if (sanitizedClear) {
            spec.plannedClear = *sanitizedClear;
            spec.hasPlannedClear = true;
        }
        spec.estBytes = estBytes;
        spec.initialState = initialState;
        spec.registry = self->resourceRegistry;
        D3D12_BARRIER_LAYOUT plannedCastLayout = D3D12_BARRIER_LAYOUT_COMMON;
        spec.plannedPackedHdrCastable =
            pc_compat::TryMapLegacyStateToBarrierLayout(initialState, plannedCastLayout) &&
            pc_compat::CanUseRelaxedPackedHdrCasting(native, desc->Format) &&
            pc_compat::SupportsRelaxedFormatCasting(*self->desktop.Get());

        pc_compat::ScarlettResourceDestroyHook destroyHook{};
        if (self->lifecycleState) {
            destroyHook.fn = &OnScarlettResourceDestroyed;
            destroyHook.owner = self->lifecycleState;
            destroyHook.ctx = nullptr;
            destroyHook.accountedBytes = 0ull;
            destroyHook.isL1 = false;
            destroyHook.lazyDeferredBytes = estBytes;
            destroyHook.lazyDestroyFn = &OnScarlettLazyResourceDestroyed;
        }

        const bool lazyRecorded = (self->vramBudget != nullptr && estBytes > 0ull);
        if (lazyRecorded) {
            self->vramBudget->RecordLazyUmaAlloc(estBytes);
        }
        const HRESULT lazyHr = pc_compat::ScarlettResource::CreateLazy(
            spec, reinterpret_cast<UINT64>(titleAddress), backingBytes, isDefaultHeap,
            iid, out, self->resourceRegistry, desc, std::move(destroyHook));
        if (lazyHr != E_NOINTERFACE) {
            if (FAILED(lazyHr) && lazyRecorded) {
                self->vramBudget->RecordLazyUmaFree(estBytes);
            }
            if (SUCCEEDED(lazyHr)) {
                if ((isRtOrDs || explicitTitleUav) &&
                    titleAddress != nullptr &&
                    native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                    InvalidateUmaTextureCacheForVa(
                        self,
                        reinterpret_cast<UINT64>(titleAddress),
                        (std::max)(backingBytes, estBytes));
                }
            }
            static std::atomic<uint64_t> s_lazyUmaTrace{0};
            if (pc_compat::ShouldSampleHotTrace(s_lazyUmaTrace, FAILED(lazyHr))) {
                pc_compat::Trace("[pc_compat] Scarlett UMA resource dimension=%u width=%llu height=%u format=%u "
                                 "flags=0x%X samples=%u,%u src=%s titleAddr=%p pool=LAZY backing=%llu -> 0x%08lX",
                                 static_cast<UINT>(native.Dimension), static_cast<unsigned long long>(native.Width),
                                 native.Height, static_cast<UINT>(native.Format), static_cast<UINT>(native.Flags),
                                 native.SampleDesc.Count, native.SampleDesc.Quality, sourceTag, titleAddress,
                                 static_cast<unsigned long long>(backingBytes), static_cast<DWORD>(lazyHr));
            }
            return lazyHr;
        }
        if (lazyRecorded) {
            self->vramBudget->RecordLazyUmaFree(estBytes);
        }
    }

    if (placement.shouldReclaimL1 && self->vramBudget) {
        self->vramBudget->TriggerReclaimIfNeeded(estBytes);
    }

    ComPtr<ID3D12Resource> nativeResource;
    D3D12_CLEAR_VALUE nativeClear{};
    bool reclaimedForOom = false;
    const auto createWithOomFallback = [&](const D3D12_RESOURCE_DESC& descAttempt,
                                           D3D12_RESOURCE_STATES stateAttempt,
                                           const D3D12_CLEAR_VALUE* clearAttempt) -> HRESULT {
        HRESULT createHr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
            *self->desktop.Get(), heap, D3D12_HEAP_FLAG_NONE, descAttempt,
            stateAttempt, clearAttempt, desc->Format,
            IID_PPV_ARGS(nativeResource.GetAddressOf()));
        if (FAILED(createHr) && heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
            heap = {};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            heap.CreationNodeMask = 1u;
            heap.VisibleNodeMask = 1u;
            initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
            nativeResource.Reset();
            createHr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                *self->desktop.Get(), heap, D3D12_HEAP_FLAG_NONE, descAttempt,
                initialState, clearAttempt, desc->Format,
                IID_PPV_ARGS(nativeResource.GetAddressOf()));
        }
        if (createHr == E_OUTOFMEMORY && heap.Type == D3D12_HEAP_TYPE_DEFAULT) {
            if (!reclaimedForOom && self->vramBudget) {
                reclaimedForOom = true;
                self->vramBudget->RefreshMemoryInfo(true);
                if (!self->vramBudget->TriggerReclaimIfNeeded(estBytes) && self->srvBacking) {
                    const UINT64 liveTex = self->srvBacking->LiveUmaTextureBytes();
                    self->srvBacking->TrimUmaTexturesTo(liveTex / 2ull);
                    self->srvBacking->DrainRetiredResources();
                }
                nativeResource.Reset();
                createHr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                    *self->desktop.Get(), heap, D3D12_HEAP_FLAG_NONE, descAttempt,
                    stateAttempt, clearAttempt, desc->Format,
                    IID_PPV_ARGS(nativeResource.GetAddressOf()));
            }
            if (createHr == E_OUTOFMEMORY && !self->cachedFeatures.isUma) {
                heap = kSharedL0HeapProps;
                initialState = D3D12_RESOURCE_STATE_COMMON;
                nativeResource.Reset();
                createHr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                    *self->desktop.Get(), heap, D3D12_HEAP_FLAG_NONE, descAttempt,
                    initialState, clearAttempt, desc->Format,
                    IID_PPV_ARGS(nativeResource.GetAddressOf()));
            }
        }
        return createHr;
    };

    const auto retryInitialStateForHeap = [&]() noexcept -> D3D12_RESOURCE_STATES {
        if (heap.Type == D3D12_HEAP_TYPE_UPLOAD) {
            return D3D12_RESOURCE_STATE_GENERIC_READ;
        }
        if (heap.Type == D3D12_HEAP_TYPE_READBACK) {
            return D3D12_RESOURCE_STATE_COPY_DEST;
        }
        return D3D12_RESOURCE_STATE_COMMON;
    };

    const D3D12_CLEAR_VALUE* effectiveClear =
        ResolveEffectiveScarlettClearValue(native, desc, clear, nativeClear);
    HRESULT hr = createWithOomFallback(native, initialState, effectiveClear);
    hr = pc_compat::RetryScarlettOptionalResourceAttributes(
        hr, *desc, native, effectiveClear,
        [&](const D3D12_RESOURCE_DESC& candidate, const D3D12_CLEAR_VALUE* retryClear) {
            nativeResource.Reset();
            return createWithOomFallback(candidate, retryInitialStateForHeap(), retryClear);
        });
    UINT64 backingBytes = 0;
    if (SUCCEEDED(hr)) {
        NameScarlettDebugResource(nativeResource.Get(), native, L"UMA");
        backingBytes = pc_compat::ComputeScarlettBackingBytes(*self->desktop.Get(), *desc, native);
        if (hasScarlettTexLayout &&
            static_cast<UINT64>(scarlettTexLayout.totalSizeBytes) > backingBytes) {
            backingBytes = static_cast<UINT64>(scarlettTexLayout.totalSizeBytes);
        }
        const UINT64 actualBytes =
            ComputeActualCommittedBytes(*self->desktop.Get(), *nativeResource.Get(), estBytes);
        D3D12_HEAP_PROPERTIES actualHeap = heap;
        static_cast<void>(nativeResource->GetHeapProperties(&actualHeap, nullptr));
        // All non-buffer DEFAULT/SharedL0 UMA textures are created in D3D12_RESOURCE_STATE_COMMON
        // and must preserve the COMMON resting-state invariant across copies and barriers.
        if (native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            actualHeap.Type != D3D12_HEAP_TYPE_UPLOAD &&
            actualHeap.Type != D3D12_HEAP_TYPE_READBACK) {
            MarkScarlettClearResource(nativeResource.Get());
        }
        const bool placedInL1 = IsLocalL1Heap(actualHeap);
        pc_compat::ScarlettResourceDestroyHook destroyHook{};
        if (self->lifecycleState) {
            destroyHook = pc_compat::ScarlettResourceDestroyHook{
                &OnScarlettResourceDestroyed, self->lifecycleState, nullptr,
                actualBytes, placedInL1};
        }
        hr = WrapScarlettResource(self, nativeResource.Get(), titleAddress, backingBytes,
                                  iid, out, desc, isDefaultHeap, std::move(destroyHook));
        if (SUCCEEDED(hr) && titleAddress != nullptr &&
            native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            (isRtOrDs || (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u)) {
            InvalidateUmaTextureCacheForVa(
                self,
                reinterpret_cast<UINT64>(titleAddress),
                (std::max)(backingBytes, estBytes));
        }
        // Upload initial CPU UMA contents including UAV-capable textures (skipIfAllZero=true).
        if (SUCCEEDED(hr) && titleAddress && self->umaUploader && isDefaultHeap &&
            (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
             (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                             D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) == 0) &&
            (native.Flags == D3D12_RESOURCE_FLAG_NONE ||
             native.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
            native.SampleDesc.Count == 1u) {
            if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                native.Width <= pc_compat::ScarlettUmaUploader::kMaxSingleUploadBytes) {
                static_cast<void>(
                    self->umaUploader->UploadBufferNow(*nativeResource.Get(), titleAddress, native.Width));
            } else if (native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (hasScarlettTexLayout && scarlettTexLayout.totalSizeBytes <= backingBytes) {
                    static_cast<void>(
                        self->umaUploader->UploadTextureNow(*nativeResource.Get(), *desc, titleAddress));
                }
            }
        }
    }
    const char* poolTag =
        (heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD)
            ? "GPU_UPLOAD"
            : ((heap.Type == D3D12_HEAP_TYPE_CUSTOM &&
                heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L0)
                   ? (heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK ? "L0_WB" : "L0")
                   : (isDefaultHeap ? "L1" : "CPU"));
    static std::atomic<uint64_t> s_umaResourceTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_umaResourceTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett UMA resource dimension=%u width=%llu height=%u format=%u "
                         "flags=0x%X samples=%u,%u src=%s titleAddr=%p pool=%s backing=%llu -> 0x%08lX",
                         static_cast<UINT>(native.Dimension), static_cast<unsigned long long>(native.Width),
                         native.Height, static_cast<UINT>(native.Format), static_cast<UINT>(native.Flags),
                         native.SampleDesc.Count, native.SampleDesc.Quality, sourceTag, titleAddress,
                         poolTag, static_cast<unsigned long long>(backingBytes), static_cast<DWORD>(hr));
    }
    if (FAILED(hr)) LogUmaResourceFailure(sourceTag, hr, *desc, native);
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommittedResourceX(
    void* device, const D3D12_HEAP_PROPERTIES* properties, UINT flags, const D3D12_RESOURCE_DESC* desc,
    UINT state, const D3D12_CLEAR_VALUE* clear, const void* extra1, UINT extraCount, const void* extra2,
    REFIID iid, void** out)
{
    if ((flags & 8u) != 0u && desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        const auto self = static_cast<ScarlettDevice*>(device);
        const HRESULT translated = pc_compat::CreateScarlettStartupRenderTarget(
            *self->desktop.Get(), properties, flags, desc, state, clear, extra1, extraCount, extra2,
            iid, out, &ReserveScarlettDisplayMemory);
        pc_compat::Trace("[pc_compat] Scarlett startup target state=%u format=%u flags=0x%X layout=%u align=%llu extra=%u -> 0x%08lX",
                         state, static_cast<UINT>(desc->Format), static_cast<UINT>(desc->Flags),
                         static_cast<UINT>(desc->Layout), desc->Alignment, extraCount, static_cast<DWORD>(translated));
        pc_compat::TraceWords("Scarlett startup target heap properties", properties);
        if (translated != DXGI_ERROR_UNSUPPORTED) {
            if (SUCCEEDED(translated)) {
                MarkScarlettClearResource(static_cast<IUnknown*>(*out));
                {
                    ComPtr<ID3D12Resource> nativeRes;
                    if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(nativeRes.GetAddressOf())))) {
                        const auto nativeDesc = nativeRes->GetDesc();
                        const UINT64 backingBytes = ComputeMockBackingBytes(*self->desktop.Get(), *desc, nativeDesc);
                        const auto allocInfo = self->desktop->GetResourceAllocationInfo(0u, 1u, &nativeDesc);
                        const UINT64 accountedBytes =
                            (allocInfo.SizeInBytes != 0ull && allocInfo.SizeInBytes != UINT64_MAX)
                                ? allocInfo.SizeInBytes
                                : backingBytes;
                        D3D12_HEAP_PROPERTIES nativeHeap{};
                        bool placedInL1 = true;
                        if (SUCCEEDED(nativeRes->GetHeapProperties(&nativeHeap, nullptr))) {
                            placedInL1 = IsLocalL1Heap(nativeHeap);
                        }
                        pc_compat::ScarlettResourceDestroyHook destroyHook{};
                        if (self->lifecycleState) {
                            destroyHook = pc_compat::ScarlettResourceDestroyHook{
                                &OnScarlettResourceDestroyed, self->lifecycleState, nullptr,
                                accountedBytes, placedInL1};
                        }
                        void* wrapped = nullptr;
                        if (SUCCEEDED(WrapScarlettResource(self, nativeRes.Get(), nullptr, backingBytes,
                                                           iid, &wrapped, desc, true,
                                                           std::move(destroyHook)))) {
                            static_cast<IUnknown*>(*out)->Release();
                            *out = wrapped;
                        }
                    }
                }
            }
            return translated;
        }
        D3D12_RESOURCE_DESC native = *desc;
        native.Alignment = 0;
        native.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        native.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        const auto info = self->desktop->GetResourceAllocationInfo(1, 1, &native);
        if (info.SizeInBytes == UINT64_MAX || info.SizeInBytes > SIZE_MAX) {
            return E_INVALIDARG;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_CLEAR_VALUE displayClear{};
        const D3D12_CLEAR_VALUE* effectiveDisplayClear =
            ResolveEffectiveScarlettClearValue(native, desc, clear, displayClear);
        ComPtr<ID3D12Resource> resource;
        const HRESULT createStatus = self->desktop->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &native, D3D12_RESOURCE_STATE_COMMON, effectiveDisplayClear, IID_PPV_ARGS(resource.GetAddressOf()));
        if (FAILED(createStatus)) {
            return createStatus;
        }
        void* titleMemory = nullptr;
        const HRESULT reserveStatus = ReserveScarlettDisplayMemory(
            static_cast<SIZE_T>(info.SizeInBytes), &titleMemory);
        HRESULT finalStatus = reserveStatus;
        if (SUCCEEDED(finalStatus)) {
            MarkScarlettClearResource(resource.Get());
            pc_compat::ScarlettResourceDestroyHook destroyHook{};
            if (self->lifecycleState) {
                destroyHook = pc_compat::ScarlettResourceDestroyHook{
                    &OnScarlettResourceDestroyed, self->lifecycleState, nullptr,
                    info.SizeInBytes, true};
            }
            finalStatus = WrapScarlettResource(self, resource.Get(), titleMemory, info.SizeInBytes,
                                               iid, out, desc, true, std::move(destroyHook));
            if (FAILED(finalStatus) && titleMemory) {
                VirtualFree(titleMemory, 0u, MEM_RELEASE);
                titleMemory = nullptr;
            }

        }
        pc_compat::Trace("[pc_compat] Scarlett display allocation bytes=%llu address=%p -> 0x%08lX",
                         static_cast<unsigned long long>(info.SizeInBytes), titleMemory,
                         static_cast<DWORD>(finalStatus));
        return finalStatus;
    }
    // GDKX ID3D12Device10::CreateCommittedResource3 passes (extra1=pProtectedSession,
    // extraCount=NumCastableFormats, extra2=const DXGI_FORMAT* pCastableFormats).
    // When the caller declares additional castable formats beyond desc->Format, promote
    // a non-typeless texture format to its matching desktop typeless family so desktop
    // RTV/SRV/UAV views across those castable formats remain valid.
    D3D12_RESOURCE_DESC castableDesc{};
    const D3D12_RESOURCE_DESC* effectiveDesc = desc;
    if (desc && desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        extraCount > 0u && extraCount <= 32u && extra2 != nullptr &&
        !pc_compat::IsTypelessDxgiFormat(desc->Format)) {
        const auto* castableFormats = static_cast<const DXGI_FORMAT*>(extra2);
        bool needsTypelessCast = false;
        for (UINT i = 0u; i < extraCount; ++i) {
            if (castableFormats[i] != DXGI_FORMAT_UNKNOWN && castableFormats[i] != desc->Format) {
                needsTypelessCast = true;
                break;
            }
        }
        if (needsTypelessCast) {
            DXGI_FORMAT typeless = pc_compat::scarlett_format_policy_detail::PromoteDepthFormatToTypeless(desc->Format);
            if (typeless == DXGI_FORMAT_UNKNOWN) {
                typeless = pc_compat::scarlett_format_policy_detail::PromoteColorRtUavFormatToTypeless(desc->Format);
            }
            if (typeless != DXGI_FORMAT_UNKNOWN && typeless != desc->Format) {
                castableDesc = *desc;
                castableDesc.Format = typeless;
                effectiveDesc = &castableDesc;
            }
        }
    }
    return CreateUmaResource(device, nullptr, effectiveDesc, iid, out, "0x3F8", properties, clear);
}

namespace {

// Immediate fallback when StagePendingRawWrite cannot stage (e.g. OOM or non-staged heap).
// Reuses DecodePendingRawSrvSnapshot / DecodePendingRawUavSnapshot so there is only one
// SRV/UAV decoder implementation.
void WriteRawDescriptorImmediateFallback(
    ScarlettDevice* self, bool isUav,
    const uint8_t* rawRes, uint8_t rawResLen,
    const uint8_t* rawView, uint8_t rawViewLen,
    SIZE_T destination) noexcept
{
    if (!self || !self->descriptors || destination == 0u) {
        return;
    }
    auto invalidateSlot = [&]() noexcept {
        NoteSrvSlotInvalidated(destination);
        self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
    };
    if (!self->desktop || !rawRes || !rawView || rawResLen < 24u || rawViewLen < 32u) {
        invalidateSlot();
        return;
    }
    pc_compat::ScarlettDescriptorBridge::PendingRawWriteRequest req{};
    req.isUav = isUav;
    req.resLen = rawResLen;
    req.viewLen = rawViewLen;
    std::memcpy(req.resBytes, rawRes, rawResLen);
    std::memcpy(req.viewBytes, rawView, rawViewLen);
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult res{};
    const bool decoded = isUav
        ? DecodePendingRawUavSnapshot(self, req, res)
        : DecodePendingRawSrvSnapshot(self, req, res);
    if (!decoded || !res.ok) {
        invalidateSlot();
        return;
    }
    HRESULT hr = E_FAIL;
    if (!isUav) {
        if (res.isDeferredUmaTex) {
            if (self->srvBacking) {
                ComPtr<ID3D12Resource> matRes;
                D3D12_SHADER_RESOURCE_VIEW_DESC matDesc{};
                pc_compat::ScarlettSrvBackingResolver::DeferredUmaTextureDesc d{};
                d.isDeferred = true;
                d.titleAddr = res.deferredUmaTex.titleAddr;
                d.backingBytes = res.deferredUmaTex.backingBytes;
                d.scarlettDesc = res.deferredUmaTex.scarlettDesc;
                d.createFmt = res.deferredUmaTex.createFmt;
                d.viewFmt = res.deferredUmaTex.viewFmt;
                d.expectedDim = res.deferredUmaTex.expectedDim;
                d.viewDim = res.deferredUmaTex.viewDim;
                d.width = res.deferredUmaTex.width;
                d.height = res.deferredUmaTex.height;
                d.depthOrArray = res.deferredUmaTex.depthOrArray;
                d.mipLevels = res.deferredUmaTex.mipLevels;
                d.mostDetailedMip = res.deferredUmaTex.mostDetailedMip;
                d.srvMipLevels = res.deferredUmaTex.srvMipLevels;
                d.minResidentMip = res.deferredUmaTex.minResidentMip;
                d.minLodClamp = res.deferredUmaTex.minLodClamp;
                d.shader4ComponentMapping = res.deferredUmaTex.shader4ComponentMapping;
                if (SUCCEEDED(self->srvBacking->MaterializeDeferredUmaTextureAndUpload(d, matRes)) &&
                    matRes &&
                    self->srvBacking->BuildSrvDescForDeferredUmaTexture(d, matRes.Get(), matDesc)) {
                    hr = self->descriptors->CreateShaderResourceView(
                        matRes.Get(), &matDesc, {destination});
                }
            }
        } else {
            hr = self->descriptors->CreateShaderResourceView(
                res.resource.Get(), res.useDefaultDesc ? nullptr : &res.srvDesc,
                {destination}, res.skipReconcileForTrustedBuffer);
        }
    } else if (res.uavShadow.shadowResource != nullptr) {
        hr = self->descriptors->WriteShadowedUnorderedAccessView(
            {destination}, res.uavShadow, res.counter.Get(),
            res.useDefaultDesc ? nullptr : &res.uavDesc, res.encodedStride);
    } else {
        hr = self->descriptors->CreateUnorderedAccessView(
            res.resource.Get(), res.counter.Get(), res.useDefaultDesc ? nullptr : &res.uavDesc,
            {destination}, res.hasNativeResourceDesc ? &res.nativeResourceDesc : nullptr);
    }
    if (FAILED(hr)) {
        invalidateSlot();
    }
}

} // namespace

void STDMETHODCALLTYPE ScarlettDevice::WriteShaderResourceViewX(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination)
{
    auto& phase = GetPhaseProfileCounters();
    ScopedPhaseTimer srvTimer(phase.srvWriteTicks, &phase.srvWriteCount);
    if (!self || !self->descriptors) {
        static std::atomic<UINT64> srvFallbackCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(srvFallbackCount, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett device slot 0x230 mock SRV destination=0x%llX (sample=%llu)",
                             static_cast<unsigned long long>(destination),
                             static_cast<unsigned long long>(sample));
        }
        return;
    }
    if (!self->desktop || !self->srvBacking || !resourceInfo || !viewInfo || destination == 0u) {
        if (destination != 0u) {
            NoteSrvSlotInvalidated(destination);
            self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        }
        return;
    }
    EnsurePendingRawCallbacksRegistered(self);
    alignas(8) uint8_t rawRes[56]{};
    alignas(8) uint8_t rawView[64]{};
    uint8_t rawResRead = 0u;
    uint8_t rawViewRead = 0u;
    if (!ReadSrvInputsSeh(rawRes, rawResRead, rawView, rawViewRead, resourceInfo, viewInfo) ||
        rawResRead < 24u || rawViewRead < 32u) {
        NoteSrvSlotInvalidated(destination);
        self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        return;
    }
    bool wasDeduplicated = false;
    const HRESULT stageHr = self->descriptors->StagePendingRawWrite(
        destination, false, rawRes, rawResRead, rawView, rawViewRead,
        nullptr, &wasDeduplicated);
    if (SUCCEEDED(stageHr)) {
        if (wasDeduplicated) {
            CountSrvWriteDedupHit();
        }
        return;
    }
    if (stageHr == E_INVALIDARG || stageHr == E_ACCESSDENIED) {
        return;
    }
    WriteRawDescriptorImmediateFallback(self, false, rawRes, rawResRead, rawView, rawViewRead, destination);
}

void STDMETHODCALLTYPE ScarlettDevice::WriteUnorderedAccessViewX(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination)
{
    if (!self || !self->descriptors) {
        return;
    }
    if (!self->desktop || !resourceInfo || !viewInfo || destination == 0u) {
        if (destination != 0u) {
            NoteSrvSlotInvalidated(destination);
            self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        }
        return;
    }
    EnsurePendingRawCallbacksRegistered(self);
    alignas(8) uint8_t rawRes[56]{};
    alignas(8) uint8_t rawView[64]{};
    SIZE_T rawResRead = 0u;
    SIZE_T rawViewRead = 0u;
    if (!ReadUavInputsSeh(rawRes, rawResRead, rawView, rawViewRead, resourceInfo, viewInfo) ||
        rawResRead < 24u || rawViewRead < sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) ||
        rawResRead > 56u || rawViewRead > 64u) {
        NoteSrvSlotInvalidated(destination);
        self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        return;
    }
    bool wasDeduplicated = false;
    const HRESULT stageHr = self->descriptors->StagePendingRawWrite(
        destination, true,
        rawRes, static_cast<uint8_t>(rawResRead),
        rawView, static_cast<uint8_t>(rawViewRead),
        nullptr, &wasDeduplicated);
    if (SUCCEEDED(stageHr)) {
        if (wasDeduplicated) {
            CountSrvWriteDedupHit();
        }
        return;
    }
    if (stageHr == E_INVALIDARG || stageHr == E_ACCESSDENIED) {
        return;
    }
    WriteRawDescriptorImmediateFallback(
        self, true, rawRes, static_cast<uint8_t>(rawResRead),
        rawView, static_cast<uint8_t>(rawViewRead), destination);
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::RegisterPagePoolX(ScarlettDevice* self, UINT64 address, UINT pages, HANDLE* out)
{
    // GPU-only and reserved ranges are legal registrations. Every CPU
    // consumer must independently prove that the bytes it accesses are live.
    return self->addressRanges->Register(address, pages, out);
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::UnregisterPagePoolX(ScarlettDevice* self, HANDLE handle)
{
    // Registration is coverage, not ownership of the XMem mapping or of
    // native resources already retained by submitted command lists.
    return self->addressRanges->Unregister(handle);
}

} // namespace pc_compat::d3d12_internal
