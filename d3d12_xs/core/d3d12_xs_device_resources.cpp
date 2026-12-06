#include "d3d12_xs_internal.h"
#include "device/device_resource_pools_cleanup.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_resource_bridge.h"
#include "uma/uma_buffer_refresh.h"
#include "../../common/pc_compat_hash.h"
#include "../../common/phase_profile_clock.h"
#include "../../common/title_hooks_abi.h"
#include "../memory/scarlett_memory_domains.h"
#include "../memory/scarlett_backing_budget.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/resource_alias_manager.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../memory/scarlett_upload_policy.h"
#include "../memory/scarlett_writable_buffer_publication.h"
#include "../memory/scarlett_writable_buffer_use.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../view_reconcile/packed_hdr_backing.h"
#include "translated_gfx/direct_bindless_shadow_sync.h"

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
    std::weak_ptr<pc_compat::ScarlettResourceAddressRegistry> resourceRegistry;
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
    pc_compat::srv_backing::PlacedUmaTextureRecheckRegistry::Instance().EraseByResource(native);
    if (auto* state = static_cast<ResourceLifecycleState*>(ctx)) {
        state->nativeBufferGpuVas.Unregister(native);
    }
}

HRESULT CreateCommittedWithOomFallback(
    ID3D12Device& desktop, D3D12_HEAP_PROPERTIES& heap, D3D12_RESOURCE_STATES& initialState,
    const D3D12_HEAP_PROPERTIES& gpuUploadFallbackHeap, D3D12_RESOURCE_STATES gpuUploadFallbackState,
    const D3D12_RESOURCE_DESC& scarlettDesc, D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_CLEAR_VALUE* effectiveClear, UINT64 estBytes, bool isUmaDevice,
    pc_compat::ScarlettVramBudget* budget, pc_compat::ScarlettSrvBackingResolver* srvBacking,
    ComPtr<ID3D12Resource>& outCreated) noexcept
{
    bool reclaimedForOom = false;
    const auto tryCreate = [&](const D3D12_RESOURCE_DESC& descAttempt, D3D12_RESOURCE_STATES stateAttempt,
                               const D3D12_CLEAR_VALUE* clearAttempt) noexcept -> HRESULT {
        outCreated.Reset();
        HRESULT hr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
            desktop, heap, D3D12_HEAP_FLAG_NONE, descAttempt, stateAttempt, clearAttempt,
            scarlettDesc.Format, IID_PPV_ARGS(outCreated.GetAddressOf()));
        if (FAILED(hr) && heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
            heap = gpuUploadFallbackHeap;
            initialState = gpuUploadFallbackState;
            outCreated.Reset();
            hr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                desktop, heap, D3D12_HEAP_FLAG_NONE, descAttempt, initialState, clearAttempt,
                scarlettDesc.Format, IID_PPV_ARGS(outCreated.GetAddressOf()));
        }
        if (hr == E_OUTOFMEMORY && heap.Type == D3D12_HEAP_TYPE_DEFAULT) {
            if (!reclaimedForOom && budget) {
                reclaimedForOom = true;
                budget->RefreshMemoryInfo(true);
                if (!budget->TriggerReclaimIfNeeded(estBytes) && srvBacking) {
                    srvBacking->TrimUmaTexturesTo(srvBacking->LiveUmaTextureBytes() / 2ull);
                    srvBacking->DrainRetiredResources();
                }
                outCreated.Reset();
                hr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                    desktop, heap, D3D12_HEAP_FLAG_NONE, descAttempt, stateAttempt, clearAttempt,
                    scarlettDesc.Format, IID_PPV_ARGS(outCreated.GetAddressOf()));
            }
            if (hr == E_OUTOFMEMORY && !isUmaDevice) {
                heap = kSharedL0HeapProps;
                initialState = D3D12_RESOURCE_STATE_COMMON;
                outCreated.Reset();
                hr = pc_compat::CreateCommittedResourcePreferPackedHdrCast(
                    desktop, heap, D3D12_HEAP_FLAG_NONE, descAttempt, initialState, clearAttempt,
                    scarlettDesc.Format, IID_PPV_ARGS(outCreated.GetAddressOf()));
            }
        }
        return hr;
    };
    const auto retryState = [&]() noexcept -> D3D12_RESOURCE_STATES {
        if (IsUploadHeapType(heap.Type)) return D3D12_RESOURCE_STATE_GENERIC_READ;
        if (heap.Type == D3D12_HEAP_TYPE_READBACK) return D3D12_RESOURCE_STATE_COPY_DEST;
        return D3D12_RESOURCE_STATE_COMMON;
    };
    HRESULT hr = tryCreate(nativeDesc, initialState, effectiveClear);
    return pc_compat::RetryScarlettOptionalResourceAttributes(
        hr, scarlettDesc, nativeDesc, effectiveClear,
        [&](const D3D12_RESOURCE_DESC& cand, const D3D12_CLEAR_VALUE* retryClear) {
            return tryCreate(cand, retryState(), retryClear);
        });
}

void UploadInitialUmaCpuContents(
    ID3D12Device* desktopDevice,
    void* srvBackingOwner,
    const std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry>& resourceRegistry,
    const std::shared_ptr<pc_compat::ScarlettUmaUploader>& uploader,
    ID3D12Resource& res,
    const D3D12_RESOURCE_DESC& actualDesc, const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* titlePtr, bool isDefaultHeap, bool hasScarlettTexLayout,
    UINT64 scarlettTexTotalBytes, UINT64 backingBytes) noexcept
{
    if (!uploader || !titlePtr || !isDefaultHeap || actualDesc.SampleDesc.Count != 1u ||
        (actualDesc.Flags != D3D12_RESOURCE_FLAG_NONE && actualDesc.Flags != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        return;
    }
    if (actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (actualDesc.Width <= pc_compat::ScarlettUmaUploader::kMaxSingleUploadBytes) {
            static_cast<void>(uploader->UploadBufferNow(res, titlePtr, actualDesc.Width));
        }
        return;
    }
    if ((scarlettDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0 ||
        !hasScarlettTexLayout) {
        return;
    }
    const bool isTitleUav = (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    if (isTitleUav) {
        if (scarlettTexTotalBytes <= backingBytes) {
            static_cast<void>(uploader->UploadTextureNow(res, scarlettDesc, titlePtr));
        }
        return;
    }

    pc_compat::ScarlettTextureLayout layout{};
    if (pc_compat::ComputeScarlettTextureLayout(scarlettDesc, layout) != S_OK || layout.mipLevels == 0u) {
        if (scarlettTexTotalBytes <= backingBytes) {
            static_cast<void>(uploader->UploadTextureNow(res, scarlettDesc, titlePtr));
        }
        return;
    }

    const UINT64 titleVa = reinterpret_cast<UINT64>(titlePtr);
    const UINT totalMips = actualDesc.MipLevels ? static_cast<UINT>(actualDesc.MipLevels) : 1u;
    const bool isBcFmt = pc_compat::srv_backing::IsBlockCompressedFormat(actualDesc.Format);
    const bool isYCbCrChroma =
        actualDesc.Format == DXGI_FORMAT_R8G8_TYPELESS ||
        actualDesc.Format == DXGI_FORMAT_R8G8_UNORM;
    const bool shouldSeedNeutralGray =
        isBcFmt || isYCbCrChroma ||
        (static_cast<UINT64>(layout.totalSizeBytes) >= pc_compat::srv_backing::kMipOnDemandMinTotalBytes) ||
        (totalMips > 1u);
    const DXGI_FORMAT semFmt = pc_compat::srv_backing::TranslateScarlettSrvFormat(scarlettDesc.Format);

    bool uploadedAny = false;
    bool hasRemainingZeroSubresources = false;
    UINT uploadedMinMip = UINT_MAX;
    if (layout.mipLevels > 1u) {
        UINT probedBase = 0u;
        UINT64 resolvedVa = titleVa;
        bool anyMapped = false;
        pc_compat::srv_backing::ProbeMipOnDemandActiveBase(
            layout, actualDesc.Dimension, actualDesc.Width, actualDesc.Height,
            isBcFmt, titleVa, 0u, probedBase, resolvedVa, anyMapped);
        UINT firstNonZero = UINT_MAX;
        if (anyMapped) {
            UINT nzBase = probedBase;
            if (pc_compat::srv_backing::FindFirstNonZeroCommittedBaseMip(
                    layout, actualDesc.Dimension, actualDesc.Width, actualDesc.Height,
                    isBcFmt, resolvedVa, probedBase, nzBase, nullptr, /*alignBaseMipForClamp=*/false)) {
                firstNonZero = nzBase;
            }
        }
        if (firstNonZero < layout.mipLevels) {
            const bool hasSparseZero = (shouldSeedNeutralGray && desktopDevice) &&
                pc_compat::srv_backing::HasAnyZeroOrUnreadableMipOrSlice(
                    layout, resolvedVa, firstNonZero, layout.mipLevels);
            if (hasSparseZero) {
                // Pre-seed neutral mid-gray across all mips/slices so zero coarser mips
                // or array slices are never overwritten with (0,0,0,0) (neon-green YCbCr).
                (void)pc_compat::srv_backing::UploadNeutralGrayTextureMips(
                    srvBackingOwner, desktopDevice, &res, actualDesc,
                    0u, totalMips, /*waitReservedTilePool=*/false, semFmt);
                UINT minUp = UINT_MAX;
                bool anyUp = false;
                const HRESULT upHr = pc_compat::srv_backing::UploadNonZeroSubresourcesOnly(
                    *uploader.get(), res, scarlettDesc, layout, resolvedVa,
                    firstNonZero, layout.mipLevels, minUp, anyUp);
                if (SUCCEEDED(upHr) && anyUp) {
                    uploadedAny = true;
                    uploadedMinMip = minUp;
                }
                hasRemainingZeroSubresources = true;
            } else {
                const UINT preSeedCount = (shouldSeedNeutralGray && desktopDevice)
                    ? (std::min)(firstNonZero, totalMips) : 0u;
                if (preSeedCount > 0u) {
                    // Seed zero top mips before real upload so ScarlettUmaUploader GPU-waits for
                    // neutral gray before writing populated mips [firstNonZero .. mipLevels).
                    (void)pc_compat::srv_backing::UploadNeutralGrayTextureMips(
                        srvBackingOwner, desktopDevice, &res, actualDesc,
                        0u, preSeedCount, /*waitReservedTilePool=*/false, semFmt);
                }
                const HRESULT upHr = pc_compat::srv_backing::UploadPlacedTextureMipRangeNow(
                    *uploader.get(), res, scarlettDesc, layout, resolvedVa,
                    firstNonZero, layout.mipLevels, /*skipIfAllZero=*/true);
                if (upHr == S_OK) {
                    uploadedAny = true;
                    uploadedMinMip = firstNonZero;
                }
                if (!uploadedAny && shouldSeedNeutralGray && desktopDevice && preSeedCount < totalMips) {
                    (void)pc_compat::srv_backing::UploadNeutralGrayTextureMips(
                        srvBackingOwner, desktopDevice, &res, actualDesc,
                        preSeedCount, totalMips - preSeedCount, /*waitReservedTilePool=*/false, semFmt);
                }
            }
        } else if (shouldSeedNeutralGray && desktopDevice && totalMips > 0u) {
            (void)pc_compat::srv_backing::UploadNeutralGrayTextureMips(
                srvBackingOwner, desktopDevice, &res, actualDesc,
                0u, totalMips, /*waitReservedTilePool=*/false, semFmt);
        }
    } else {
        HRESULT upHr = S_FALSE;
        bool seededNeutralAlready = false;
        if (scarlettTexTotalBytes <= backingBytes) {
            UINT64 probeVa = titleVa;
            bool readable = false;
            pc_compat::srv_backing::ResolveUmaProbeAddressWithAlias(titleVa, layout.totalSizeBytes, probeVa, readable);
            if (readable) {
                const bool hasSparseSlice =
                    (shouldSeedNeutralGray && desktopDevice && !layout.volume && layout.slices > 1u) &&
                    pc_compat::srv_backing::HasAnyZeroOrUnreadableMipOrSlice(layout, probeVa, 0u, 1u);
                if (hasSparseSlice) {
                    (void)pc_compat::srv_backing::UploadNeutralGrayTextureMips(
                        srvBackingOwner, desktopDevice, &res, actualDesc,
                        0u, totalMips, /*waitReservedTilePool=*/false, semFmt);
                    seededNeutralAlready = true;
                    UINT minUp = UINT_MAX;
                    bool anyUp = false;
                    upHr = pc_compat::srv_backing::UploadNonZeroSubresourcesOnly(
                        *uploader.get(), res, scarlettDesc, layout, probeVa,
                        0u, 1u, minUp, anyUp);
                    uploadedAny = SUCCEEDED(upHr) && anyUp;
                    uploadedMinMip = uploadedAny ? minUp : UINT_MAX;
                    hasRemainingZeroSubresources = true;
                } else {
                    upHr = uploader->UploadTextureNow(
                        res, scarlettDesc, reinterpret_cast<const void*>(static_cast<UINT_PTR>(probeVa)),
                        D3D12_RESOURCE_STATE_COMMON, /*skipIfAllZero=*/true, &layout);
                    uploadedAny = (upHr == S_OK);
                    uploadedMinMip = uploadedAny ? 0u : UINT_MAX;
                }
            }
        }
        if (!uploadedAny && !seededNeutralAlready && shouldSeedNeutralGray && desktopDevice) {
            (void)pc_compat::srv_backing::UploadNeutralGrayTextureMips(
                srvBackingOwner, desktopDevice, &res, actualDesc,
                0u, totalMips, /*waitReservedTilePool=*/false, semFmt);
        }
    }

    const bool fullUploaded = uploadedAny && uploadedMinMip == 0u && !hasRemainingZeroSubresources;
    if (srvBackingOwner && resourceRegistry &&
        (!fullUploaded || isBcFmt ||
         static_cast<UINT64>(layout.totalSizeBytes) >= pc_compat::srv_backing::kMipOnDemandMinTotalBytes ||
         totalMips > 1u)) {
        auto& xcrdapi = pc_compat::srv_backing::XcrdapiDirtyRangeTracker::Instance();
        xcrdapi.DrainThrottled();
        const UINT64 aliasVa = pc_compat::srv_backing::TranslateScarlettUmaAliasCached(titleVa);
        const UINT64 curFrame = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
        pc_compat::srv_backing::PlacedUmaTextureRecheckEntry watch{};
        watch.owner = srvBackingOwner;
        watch.resource = &res;
        watch.titleAddr = titleVa;
        watch.aliasAddr = (aliasVa != 0ull && aliasVa != titleVa) ? aliasVa : 0ull;
        watch.totalBytes = static_cast<UINT64>(layout.totalSizeBytes);
        watch.scarlettDesc = scarlettDesc;
        watch.registryWeak = resourceRegistry;
        watch.uploaderWeak = uploader;
        watch.lastProbedXcrdapiEpoch = xcrdapi.CurrentEpoch();
        watch.lastProbedXmemGen = pc_compat::srv_backing::QueryXMemMappingGenerationSrv();
        watch.lastProbedTickMs = ::GetTickCount64();
        watch.uploadedMinMip = uploadedMinMip;
        watch.uploaded = fullUploaded;
        watch.postUploadLooks = 0u;
        watch.nextWatchFrame = (fullUploaded && curFrame != 0ull) ? (curFrame + 4ull) : 0ull;
        pc_compat::srv_backing::PlacedUmaTextureRecheckRegistry::Instance().RegisterOrUpdate(watch);
    }
}

HRESULT MaterializeColdUmaBufferFamily(void* rawCtx, pc_compat::ScarlettResource& seed) noexcept
{
    const auto& ctx = *static_cast<const LazyUmaMaterializerContext*>(rawCtx);
    auto life = ctx.lifecycleState.lock();
    if (!life || !life->writableBufferFamilies) return S_FALSE;

    auto chargeBacking = [](void* state, ID3D12Resource& backing) noexcept -> HRESULT {
        const auto& life = *static_cast<const std::shared_ptr<ResourceLifecycleState>*>(state);
        const auto budget = life->vramBudget.lock();
        if (!budget) {
            return pc_compat::ScarlettBackingBudgetTag::AttachResource(
                &backing, {}, 0ull, true, life, &RetireNativeResourceIdentity);
        }
        ComPtr<ID3D12Device> desktop;
        const HRESULT hr = backing.GetDevice(IID_PPV_ARGS(desktop.GetAddressOf()));
        if (FAILED(hr)) return hr;
        const auto tileHeap = ReferenceWritableBufferTileHeap(backing);
        const UINT64 bytes = tileHeap ? tileHeap->GetDesc().SizeInBytes :
            ComputeActualCommittedBytes(*desktop.Get(), backing, backing.GetDesc().Width);
        // Charge physical storage once, including when virtual tile windows overlap it.
        return pc_compat::ScarlettBackingBudgetTag::AttachResource(
            &backing, budget, bytes, true, life, &RetireNativeResourceIdentity);
    };

    // Mapping publication and unrelated resource registration can invalidate
    // a prepared plan. Rebuild it from live identities before reporting failure.
    HRESULT hr = life->writableBufferFamilies->Materialize(seed, chargeBacking, &life);
    for (unsigned retry = 0u; retry < 2u &&
            (hr == HRESULT_FROM_WIN32(ERROR_RETRY) || hr == HRESULT_FROM_WIN32(ERROR_BUSY)); ++retry) {
        SwitchToThread();
        hr = life->writableBufferFamilies->Materialize(seed, chargeBacking, &life);
    }
    return hr;
}

HRESULT MaterializeLazyUmaResource(
    void* rawCtx, pc_compat::ScarlettResource& self,
    pc_compat::ScarlettResourceMaterialization& result) noexcept
{
    result = {};
    auto* ctx = static_cast<LazyUmaMaterializerContext*>(rawCtx);
    if (!ctx || !ctx->desktopDevice) return E_INVALIDARG;

    auto life = ctx->lifecycleState.lock();
    auto budget = life ? life->vramBudget.lock() : nullptr;
    auto srvBacking = life ? life->srvBacking.lock() : nullptr;

    D3D12_RESOURCE_DESC native = self.PlannedNativeDesc();
    D3D12_HEAP_PROPERTIES heap = ctx->baseHeap;
    D3D12_RESOURCE_STATES initialState = ctx->baseInitialState;
    const UINT64 estBytes = self.EstimatedBytes();
    const bool isRtOrDs = (native.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    const bool isBuffer = (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool explicitTitleUav = (ctx->scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;

    pc_compat::ScarlettResourcePlacementRequest placeReq{};
    placeReq.dimension = native.Dimension;
    placeReq.flags = native.Flags;
    placeReq.byteSize = estBytes;
    placeReq.hasTitleAddress = self.TitleAddress() != 0ull;
    placeReq.requestedHeapProperties = ctx->requestedHeapProperties;
    placeReq.gpuWrite = isRtOrDs || explicitTitleUav;
    placeReq.isLongLivedPool = isBuffer && estBytes >= 256ull * 1024ull;
    if (placeReq.hasTitleAddress && ctx->titleMetadataBytes) {
        placeReq.xmem = pc_compat::QueryScarlettXMemRegionMetadata(self.TitleAddress(), ctx->titleMetadataBytes);
    }
    const auto headroom = pc_compat::QueryDynamicGpuUploadHeadroom(
        ctx->desktopDevice.Get(), budget.get(), 8ull * 1024ull * 1024ull);
    const auto placement = pc_compat::EvaluateScarlettResourcePlacementFromHeadroom(
        headroom, placeReq, pc_compat::ScarlettInPlaceHeapMode::Disabled, false, false,
        ctx->hasCachedArch ? &ctx->cachedArch : nullptr);
    if (placement.shouldReclaimL1 && budget) budget->TriggerReclaimIfNeeded(estBytes);
    if (placement.placement.primary.has_value()) {
        heap = *placement.placement.primary;
        initialState = placement.initialState;
    }

    D3D12_CLEAR_VALUE synthesizedClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = self.PlannedClearValue();
    if (!effectiveClear) {
        effectiveClear = ResolveEffectiveScarlettClearValue(native, &ctx->scarlettDesc, nullptr, synthesizedClear);
    }
    ComPtr<ID3D12Resource> created;
    const HRESULT hr = CreateCommittedWithOomFallback(
        *ctx->desktopDevice.Get(), heap, initialState, ctx->baseHeap, ctx->baseInitialState,
        ctx->scarlettDesc, native, effectiveClear, estBytes, ctx->isUmaDevice,
        budget.get(), srvBacking.get(), created);
    if (FAILED(hr) || !created) return FAILED(hr) ? hr : E_OUTOFMEMORY;

    const D3D12_RESOURCE_DESC actualDesc = created->GetDesc();
    NameScarlettDebugResource(created.Get(), actualDesc, L"lazy UMA");
    const bool matchesPlannedDesc =
        estBytes > 0ull &&
        actualDesc.Dimension == native.Dimension &&
        actualDesc.Width == native.Width &&
        actualDesc.Height == native.Height &&
        actualDesc.DepthOrArraySize == native.DepthOrArraySize &&
        actualDesc.MipLevels == native.MipLevels &&
        actualDesc.Format == native.Format &&
        actualDesc.SampleDesc.Count == native.SampleDesc.Count &&
        actualDesc.Layout == native.Layout &&
        actualDesc.Flags == native.Flags;
    const UINT64 actualBytes = matchesPlannedDesc
        ? estBytes
        : ComputeActualCommittedBytes(*ctx->desktopDevice.Get(), *created.Get(), estBytes);
    D3D12_HEAP_PROPERTIES actualHeap = heap;
    static_cast<void>(created->GetHeapProperties(&actualHeap, nullptr));
    if (actualDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        !IsFixedStateHeapType(actualHeap.Type)) {
        MarkScarlettClearResource(created.Get());
    }
    const HRESULT chargeHr = pc_compat::ScarlettBackingBudgetTag::AttachResource(
        created.Get(), budget, budget ? actualBytes : 0ull, IsLocalL1Heap(actualHeap),
        life, &RetireNativeResourceIdentity);
    if (FAILED(chargeHr)) return chargeHr;
    if (self.MayMaterializeProjectedBuffer() &&
        (actualHeap.Type == D3D12_HEAP_TYPE_DEFAULT || pc_compat::IsGpuOnlyNonLocalBufferHeap(actualHeap)) &&
        initialState == D3D12_RESOURCE_STATE_COMMON) {
        const XMemCompatPhysicalAliasQuery window{self.TitleAddress(), ctx->scarlettDesc.Width};
        pc_compat::mapped_identity::PhysicalLayoutLease layout;
        UINT64 mappingGeneration = 0ull;
        if (pc_compat::mapped_identity::TryGetStableMappingGeneration(mappingGeneration)) {
            const HRESULT capture = pc_compat::mapped_identity::AcquireDirectPhysicalLayoutLease(
                {&window, 1u}, mappingGeneration, layout);
            if (capture == E_OUTOFMEMORY) return capture;
        }
        // The initial upload goes through native admission before the new
        // resource is registered or a descriptor can point to it.
        const HRESULT track = pc_compat::TrackWritableBufferUses(*created.Get(), std::move(layout));
        if (FAILED(track)) return track;
    }
    if (!ctx->isDefaultHeap && actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && life) {
        if (const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = created->GetGPUVirtualAddress(); gpuVa && actualDesc.Width) {
            life->nativeBufferGpuVas.Register(created.Get(), gpuVa, actualDesc.Width);
        }
    }
    if (const UINT64 titleVa = self.TitleAddress(); titleVa != 0ull) {
        if (auto uploader = ctx->umaUploader.lock()) {
            auto reg = ctx->resourceRegistry.lock();
            UploadInitialUmaCpuContents(
                ctx->desktopDevice.Get(), srvBacking.get(), reg, uploader,
                *created.Get(), actualDesc, ctx->scarlettDesc,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleVa)),
                ctx->isDefaultHeap, ctx->hasScarlettTexLayout, ctx->scarlettTexLayoutTotalBytes, ctx->backingBytes);
        }
    }
    result.native = std::move(created);
    if (actualDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        constexpr D3D12_RESOURCE_FLAGS kRtDs = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (const UINT64 titleVa = self.TitleAddress(); titleVa != 0ull && life &&
            ((actualDesc.Flags & kRtDs) != 0 || (ctx->scarlettDesc.Flags & (kRtDs | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0)) {
            if (auto shared = life->activePassShared.lock()) {
                const UINT64 span = (std::max)(ctx->backingBytes, actualBytes);
                shared->InvalidateUmaTextureRange(titleVa, (span && titleVa <= UINT64_MAX - span) ? (titleVa + span) : UINT64_MAX);
                if (const UINT64 aliasedVa = pc_compat::srv_backing::TranslateScarlettUmaAliasCached(titleVa); aliasedVa && aliasedVa != titleVa) {
                    shared->InvalidateUmaTextureRange(aliasedVa, (span && aliasedVa <= UINT64_MAX - span) ? (aliasedVa + span) : UINT64_MAX);
                }
            }
        }
    }
    return S_OK;
}

__declspec(noinline) bool CopyZeroPadSeh(void* dst, size_t dstCap, const void* src, uint8_t n) noexcept
{
    __try {
        std::memcpy(dst, src, n);
        if (n < dstCap) std::memset(static_cast<uint8_t*>(dst) + n, 0, dstCap - n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Single-SEH-frame input snapshot for WriteShaderResourceViewX / WriteUnorderedAccessViewX.
__declspec(noinline) bool ReadDescriptorInputsSeh(
    void* dstRes56, uint8_t& outResRead, void* dstView64, uint8_t& outViewRead,
    const void* srcRes, const void* srcView, uint8_t minViewStructLen, bool allow32ByteFallback) noexcept
{
    outResRead = 0u;
    outViewRead = 0u;
    if (!srcRes || !srcView) return false;
    __try {
        std::memcpy(dstRes56, srcRes, 56u);
        std::memcpy(dstView64, srcView, 64u);
        outResRead = 56u;
        outViewRead = 64u;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (CopyZeroPadSeh(dstRes56, 56u, srcRes, 56u)) outResRead = 56u;
    else if (CopyZeroPadSeh(dstRes56, 56u, srcRes, 24u)) outResRead = 24u;
    else return false;

    const uint8_t viewLens[4] = {64u, 48u, minViewStructLen, allow32ByteFallback ? uint8_t{32u} : uint8_t{0u}};
    for (uint8_t len : viewLens) {
        if (len != 0u && CopyZeroPadSeh(dstView64, 64u, srcView, len)) {
            outViewRead = len;
            return true;
        }
    }
    return false;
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
void InvalidateUmaTextureCacheForVa(
    ScarlettDevice* self,
    UINT64 titleVa,
    UINT64 spanBytes) noexcept
{
    if (titleVa != 0ull) {
        pc_compat::PurgeCpuUmaTextureAtVa(titleVa);
    }
    const UINT64 effectiveSpan = (spanBytes > 0ull) ? spanBytes : 65536ull;
    const UINT64 aliasedVa = (titleVa != 0ull)
        ? pc_compat::srv_backing::TranslateScarlettUmaAliasCached(titleVa) : 0ull;
    if (self && titleVa != 0ull && self->descriptors) {
        self->descriptors->NotifyTitleVaResourceCreated(titleVa, effectiveSpan);
        if (aliasedVa != 0ull && aliasedVa != titleVa) {
            self->descriptors->NotifyTitleVaResourceCreated(aliasedVa, effectiveSpan);
        }
    }
    if (!self || titleVa == 0ull || !self->activePassShared) {
        return;
    }
    const UINT64 endVa = (titleVa <= UINT64_MAX - effectiveSpan)
        ? (titleVa + effectiveSpan) : UINT64_MAX;
    self->activePassShared->InvalidateUmaTextureRange(titleVa, endVa);
    if (aliasedVa != 0ull && aliasedVa != titleVa) {
        const UINT64 aliasEnd = (aliasedVa <= UINT64_MAX - effectiveSpan)
            ? (aliasedVa + effectiveSpan) : UINT64_MAX;
        self->activePassShared->InvalidateUmaTextureRange(aliasedVa, aliasEnd);
    }
}

bool MaterializeUmaUavBuffer(
    ScarlettDevice* self, UINT64 titleAddr, UINT64 readableAddr, UINT64 requiredBytes) noexcept
{
    if (!self || !self->desktop || !self->resourceRegistry || !self->lifecycleState) return false;
    const UINT64 allocBytes = pc_compat::srv_backing::AlignUp256(requiredBytes);
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, allocBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    bool reused = false;
    const bool ok = pc_compat::memory::ResourceAliasManager::Instance().MaterializeUmaUavBacking(
        self->desktop.Get(), self->lifecycleState, self->vramBudget,
        self->resourceRegistry.get(), titleAddr, D3D12_RESOURCE_DIMENSION_BUFFER,
        desc, allocBytes, L"Scarlett UMA UAV backing buffer",
        [&](ID3D12Resource& created) noexcept {
            if (self->umaUploader && readableAddr != 0ull) {
                static_cast<void>(self->umaUploader->UploadBufferNow(
                    created, reinterpret_cast<const void*>(static_cast<UINT_PTR>(readableAddr)),
                    allocBytes, 0ull, D3D12_RESOURCE_STATE_COMMON, /*skipIfAllZero=*/true));
            }
        }, &reused);
    if (ok && !reused && self->descriptors && titleAddr != 0ull) {
        self->descriptors->NotifyTitleVaResourceCreated(
            titleAddr, allocBytes, /*skipRegistryMutationNotify=*/true);
        const UINT64 aliasedVa = pc_compat::srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
        if (aliasedVa != 0ull && aliasedVa != titleAddr) {
            self->descriptors->NotifyTitleVaResourceCreated(
                aliasedVa, allocBytes, /*skipRegistryMutationNotify=*/true);
        }
    }
    return ok;
}

bool MaterializeUmaUavTexture(
    ScarlettDevice* self, UINT64 titleAddr, D3D12_RESOURCE_DIMENSION expectedDim,
    const std::byte* resBuf, SIZE_T resRead,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc) noexcept
{
    if (!self || !self->desktop || !self->resourceRegistry || !self->lifecycleState ||
        !titleAddr || !resBuf || resRead < 0x18u ||
        expectedDim == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
        expectedDim == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    const UINT64 rawWidth = pc_compat::srv_backing::ReadU64(resBuf, 0x10u);
    const UINT rawHeight = (resRead >= 0x1Cu) ? pc_compat::srv_backing::ReadU32(resBuf, 0x18u) : 1u;
    const UINT16 rawDepthOrArray = (resRead >= 0x1Eu) ? pc_compat::srv_backing::ReadU16(resBuf, 0x1Cu) : 1u;
    const UINT16 rawMipLevels = (resRead >= 0x20u) ? pc_compat::srv_backing::ReadU16(resBuf, 0x1Eu) : 1u;
    const DXGI_FORMAT rawResFmt = (resRead >= 0x24u)
        ? static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(resBuf, 0x20u))
        : DXGI_FORMAT_UNKNOWN;
    const UINT64 maxDim = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 2048ull : 16384ull;
    const UINT height = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : rawHeight;
    if (!rawWidth || rawWidth > maxDim || !height || static_cast<UINT64>(height) > maxDim) return false;
    UINT depthOrArray = rawDepthOrArray ? static_cast<UINT>(rawDepthOrArray) : 1u;
    UINT reqMip = 0u;
    const auto extendSlices = [&](UINT first, UINT count) noexcept {
        if (count != UINT_MAX) {
            const UINT64 end = UINT64{first} + (std::max)(UINT64{1u}, UINT64{count});
            if (end > depthOrArray && end <= 2048ull) depthOrArray = static_cast<UINT>(end);
        }
    };
    switch (uavDesc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:      reqMip = uavDesc.Texture1D.MipSlice; break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: reqMip = uavDesc.Texture1DArray.MipSlice; extendSlices(uavDesc.Texture1DArray.FirstArraySlice, uavDesc.Texture1DArray.ArraySize); break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:      reqMip = uavDesc.Texture2D.MipSlice; break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: reqMip = uavDesc.Texture2DArray.MipSlice; extendSlices(uavDesc.Texture2DArray.FirstArraySlice, uavDesc.Texture2DArray.ArraySize); break;
    case D3D12_UAV_DIMENSION_TEXTURE3D:      reqMip = uavDesc.Texture3D.MipSlice; extendSlices(uavDesc.Texture3D.FirstWSlice, uavDesc.Texture3D.WSize); break;
    default: break;
    }
    if (!depthOrArray || depthOrArray > 2048u) return false;
    UINT64 maxExtent = rawWidth;
    if (expectedDim != D3D12_RESOURCE_DIMENSION_TEXTURE1D) maxExtent = (std::max)(maxExtent, static_cast<UINT64>(height));
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) maxExtent = (std::max)(maxExtent, static_cast<UINT64>(depthOrArray));
    const UINT maxMips = static_cast<UINT>(std::bit_width(maxExtent));
    UINT mipLevels = rawMipLevels ? static_cast<UINT>(rawMipLevels) : 1u;
    if (reqMip < maxMips && mipLevels <= reqMip) mipLevels = reqMip + 1u;
    mipLevels = (std::min)(mipLevels, maxMips);

    DXGI_FORMAT baseFmt = pc_compat::TranslateScarlettFormatToDesktop(rawResFmt, pc_compat::ScarlettFormatUse::Resource);
    if (baseFmt == DXGI_FORMAT_UNKNOWN) baseFmt = uavDesc.Format;
    const DXGI_FORMAT createFmt = pc_compat::MapShadowUavResourceFormat(
        *self->desktop.Get(), baseFmt, uavDesc.Format, pc_compat::ExtractUavPlaneSlice(uavDesc));
    const D3D12_RESOURCE_DESC texDesc{
        expectedDim, 0ull, rawWidth, height, static_cast<UINT16>(depthOrArray),
        static_cast<UINT16>(mipLevels), createFmt, {1u, 0u},
        D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    const auto allocInfo = self->desktop->GetResourceAllocationInfo(0u, 1u, &texDesc);
    const UINT64 allocBytes = (allocInfo.SizeInBytes && allocInfo.SizeInBytes != UINT64_MAX) ? allocInfo.SizeInBytes : 0ull;
    bool reused = false;
    const bool ok = pc_compat::memory::ResourceAliasManager::Instance().MaterializeUmaUavBacking(
        self->desktop.Get(), self->lifecycleState, self->vramBudget,
        self->resourceRegistry.get(), titleAddr, expectedDim, texDesc, allocBytes,
        L"Scarlett UMA UAV backing texture", [](ID3D12Resource&) noexcept {}, &reused);
    if (ok && !reused) InvalidateUmaTextureCacheForVa(self, titleAddr, allocBytes);
    return ok;
}

bool StageUnalignedRawCpuUploadShadow(
    ScarlettDevice* self, UINT64 titleStartAddr, UINT64 spanBytes,
    ComPtr<ID3D12Resource>& outResource) noexcept
{
    if (!self) return false;
    return pc_compat::memory::ResourceAliasManager::Instance().StageUnalignedRawCpuShadow(
        self->desktop.Get(), self->lifecycleState, titleStartAddr, spanBytes,
        [](UINT64 cur, uint8_t* dst, SIZE_T chunk) noexcept {
            if (FastSehCopyCurrentProcessMemory(dst, reinterpret_cast<const void*>(static_cast<UINT_PTR>(cur)), chunk)) {
                return true;
            }
            const UINT64 aliased = pc_compat::TranslateScarlettUmaAlias(cur);
            return aliased != 0ull && aliased != cur &&
                FastSehCopyCurrentProcessMemory(dst, reinterpret_cast<const void*>(static_cast<UINT_PTR>(aliased)), chunk);
        },
        outResource);
}

// Handle buffer SRVs placed inside a registered native buffer whose offset violates desktop
// alignment rules (structured at offset%stride!=0 such as 456B culling constants, RAW at
// offset%16!=0 such as +8B color-bake params, typed at offset%elem!=0 such as 12B vertex buffers,
// and Xbox STRIDED_TYPED views). Keeps views bound to the live native buffer (or a coherent
// offset-0 shadow synced from it) rather than falling back to a frozen CPU slab or NULL.
bool TryPeekRegisteredWithAlias(
    const pc_compat::ScarlettResourceAddressRegistry& reg, UINT64 titleAddr,
    D3D12_RESOURCE_DIMENSION dim, UINT64& outLookupAddr,
    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata& outMeta,
    UINT64* outAliasedAddr = nullptr) noexcept
{
    outLookupAddr = titleAddr;
    if (outAliasedAddr) *outAliasedAddr = 0ull;

    // Lock-free per-thread 4-way set-associative POD cache for buffer peeks keyed on
    // (reg, bufMutEpoch, titleAddr). Caches misses and already-materialized native buffer
    // hits (never lazy !hasNative proxies whose native status can change without bumping
    // BufferMutationEpoch).
    if (dim == D3D12_RESOURCE_DIMENSION_BUFFER) {
        constexpr size_t kBufPeekSets = 1024u;
        constexpr size_t kBufPeekWays = 4u;
        constexpr size_t kBufPeekSetMask = kBufPeekSets - 1u;
        struct BufPeekSlot {
            const pc_compat::ScarlettResourceAddressRegistry* reg = nullptr;
            uint64_t bufMutEpoch = 0ull;
            UINT64 titleAddr = 0ull;
            UINT64 lookupAddr = 0ull;
            UINT64 aliasedAddr = 0ull;
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
            bool hit = false;
        };
        struct BufPeekSet {
            std::array<BufPeekSlot, kBufPeekWays> ways{};
            uint8_t nextVictim = 0u;
        };
        static thread_local std::unique_ptr<std::array<BufPeekSet, kBufPeekSets>> s_tlsBufPeek;
        const uint64_t curBufEpoch = reg.BufferMutationEpoch();
        uint64_t h = titleAddr ^ (titleAddr >> 17u);
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 31u;
        const size_t setIdx = static_cast<size_t>(h) & kBufPeekSetMask;
        if (s_tlsBufPeek) {
            const auto& set = (*s_tlsBufPeek)[setIdx];
            for (const auto& slot : set.ways) {
                if (slot.reg == &reg && slot.bufMutEpoch == curBufEpoch && slot.titleAddr == titleAddr) {
                    outLookupAddr = slot.lookupAddr;
                    if (outAliasedAddr) *outAliasedAddr = slot.aliasedAddr;
                    if (slot.hit) {
                        outMeta = slot.meta;
                    }
                    return slot.hit;
                }
            }
        }

        bool hit = reg.TryPeekAnyMetadata(titleAddr, outMeta, dim);
        UINT64 aliased = 0ull;
        if (!hit) {
            aliased = pc_compat::srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
            if (outAliasedAddr) *outAliasedAddr = aliased;
            if (aliased != 0ull && aliased != titleAddr && reg.TryPeekAnyMetadata(aliased, outMeta, dim)) {
                outLookupAddr = aliased;
                hit = true;
            }
        }
        const bool canCache = !hit ||
            (outMeta.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && outMeta.hasNative);
        if (canCache) {
            if (!s_tlsBufPeek) {
                s_tlsBufPeek.reset(new (std::nothrow) std::array<BufPeekSet, kBufPeekSets>{});
            }
            if (s_tlsBufPeek) {
                auto& set = (*s_tlsBufPeek)[setIdx];
                size_t dstWay = kBufPeekWays;
                for (size_t w = 0u; w < kBufPeekWays; ++w) {
                    const auto& slot = set.ways[w];
                    if (slot.reg != &reg || slot.bufMutEpoch != curBufEpoch || slot.titleAddr == titleAddr) {
                        dstWay = w;
                        break;
                    }
                }
                if (dstWay == kBufPeekWays) {
                    dstWay = set.nextVictim & (kBufPeekWays - 1u);
                    set.nextVictim = static_cast<uint8_t>((set.nextVictim + 1u) & (kBufPeekWays - 1u));
                }
                auto& dst = set.ways[dstWay];
                dst.reg = &reg;
                dst.bufMutEpoch = curBufEpoch;
                dst.titleAddr = titleAddr;
                dst.lookupAddr = outLookupAddr;
                dst.aliasedAddr = aliased;
                dst.hit = hit;
                if (hit) {
                    dst.meta = outMeta;
                }
            }
        }
        return hit;
    }

    if (reg.TryPeekAnyMetadata(titleAddr, outMeta, dim)) return true;
    const UINT64 aliased = pc_compat::srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
    if (outAliasedAddr) *outAliasedAddr = aliased;
    if (aliased != 0ull && aliased != titleAddr && reg.TryPeekAnyMetadata(aliased, outMeta, dim)) {
        outLookupAddr = aliased;
        return true;
    }
    return false;
}

bool SupportsTypedBufferSrvFormat(ID3D12Device& device, DXGI_FORMAT fmt) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    return pc_compat::view_reconcile_detail::QueryFormatSupport(device, fmt, support) &&
           (support.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) != 0;
}

bool TryBuildOffsetZeroRawUavShadowResult(
    ScarlettDevice* self, ID3D12Resource* srcNative, UINT64 totalOffBytes, UINT64 spanBytes,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc, UINT encodedStride,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult) noexcept
{
    ComPtr<ID3D12Resource> shadowRes;
    if (!self || !self->descriptors ||
        !self->descriptors->AcquireUnalignedRawBufferShadow(srcNative, totalOffBytes, spanBytes, true, shadowRes)) {
        return false;
    }
    outResult.ok = true;
    outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
        shadowRes, srcNative, totalOffBytes, spanBytes, false,
        {outResult.knownTitleVa, outResult.projectionToken});
    outResult.uavDesc = uavDesc;
    outResult.nativeResourceDesc = shadowRes->GetDesc();
    outResult.hasNativeResourceDesc = true;
    outResult.resource = std::move(shadowRes);
    outResult.encodedStride = encodedStride;
    return true;
}

template <typename DstT, typename SrcT>
void CopyDeferredUmaTexFields(DstT& dst, const SrcT& src) noexcept
{
    dst.titleAddr = src.titleAddr; dst.backingBytes = src.backingBytes;
    dst.scarlettDesc = src.scarlettDesc; dst.createFmt = src.createFmt;
    dst.viewFmt = src.viewFmt; dst.expectedDim = src.expectedDim; dst.viewDim = src.viewDim;
    dst.width = src.width; dst.height = src.height; dst.depthOrArray = src.depthOrArray;
    dst.mipLevels = src.mipLevels; dst.mostDetailedMip = src.mostDetailedMip;
    dst.srvMipLevels = src.srvMipLevels; dst.minResidentMip = src.minResidentMip;
    dst.minLodClamp = src.minLodClamp; dst.shader4ComponentMapping = src.shader4ComponentMapping;
}

bool TryDecodeUnalignedGpuStructuredBufferSrv(
    ScarlettDevice* self,
    const pc_compat::ScarlettDescriptorBridge::PendingRawWriteRequest& req,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult,
    pc_compat::srv_backing::BufferPrePeekHint* outPrePeekHint = nullptr) noexcept
{
    if (outPrePeekHint) *outPrePeekHint = {};
    if (!self || !self->resourceRegistry || req.resLen < 0x18u || req.viewLen < 0x30u) return false;
    const auto* resPtr = reinterpret_cast<const std::byte*>(req.resBytes);
    const auto* viewPtr = reinterpret_cast<const std::byte*>(req.viewBytes);
    if (pc_compat::srv_backing::ReadU32(resPtr, 0x00u) != D3D12_RESOURCE_DIMENSION_BUFFER ||
        static_cast<D3D12_SRV_DIMENSION>(pc_compat::srv_backing::ReadU32(viewPtr, 0x04u)) != D3D12_SRV_DIMENSION_BUFFER) {
        return false;
    }
    const UINT64 resByteSize = pc_compat::srv_backing::ReadU64(resPtr, 0x10u);
    DXGI_FORMAT viewFmt = pc_compat::srv_backing::TranslateScarlettSrvFormat(
        static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(viewPtr, 0x00u)));
    const UINT64 firstElement = pc_compat::srv_backing::ReadU64(viewPtr, 0x10u);
    const UINT numElements = pc_compat::srv_backing::ReadU32(viewPtr, 0x18u);
    const UINT stride = pc_compat::srv_backing::ReadU32(viewPtr, 0x1Cu);
    const auto flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(pc_compat::srv_backing::ReadU32(viewPtr, 0x20u));
    const UINT64 titleAddr = pc_compat::srv_backing::ReadU64(viewPtr, 0x28u);
    if (titleAddr < 0x10000ull || titleAddr >= 0x800000000000ull) return false;

    const bool isRaw = (flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u;
    const bool hasStridedFlag = (static_cast<UINT>(flags) & pc_compat::view_reconcile_detail::kScarlettBufferFlagStridedTyped) != 0u;
    if (isRaw && hasStridedFlag) return false;
    const bool isStructured = !isRaw && viewFmt == DXGI_FORMAT_UNKNOWN;
    const bool isStridedTyped = !isRaw && !isStructured && hasStridedFlag;
    const bool isTyped = !isRaw && !isStructured && !isStridedTyped;
    if (!isStridedTyped && numElements == 0u) return false;

    UINT64 elemBytes = 0ull, stridedStartBytes = 0ull, viewRequiredBytes = 0ull, viewSpanBytes = 0ull;
    UINT typedElemBytes = 0u, strideBytes = stride;
    if (isRaw) {
        if (viewFmt != DXGI_FORMAT_R32_TYPELESS || stride != 0u) return false;
        elemBytes = 4ull;
    } else if (isStructured) {
        if (stride == 0u || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) return false;
        elemBytes = stride;
    } else {
        if (pc_compat::srv_backing::IsTypelessFormat(viewFmt)) viewFmt = pc_compat::srv_backing::DefaultTypedSrvForTypeless(viewFmt);
        typedElemBytes = pc_compat::srv_backing::TypedBufferElementBytes(viewFmt);
        if (typedElemBytes == 0u) return false;
        if (isStridedTyped) {
            strideBytes = stride ? stride : typedElemBytes;
            if (strideBytes > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
                firstElement > UINT64_MAX / strideBytes) return false;
            const UINT64 elemOff = firstElement * strideBytes;
            if (elemOff > UINT64_MAX - numElements) return false;
            stridedStartBytes = elemOff + numElements;
            if (stridedStartBytes > UINT64_MAX - typedElemBytes) return false;
            elemBytes = strideBytes;
            viewRequiredBytes = stridedStartBytes + typedElemBytes;
        } else {
            if (stride != 0u) return false;
            elemBytes = typedElemBytes;
        }
    }
    if (!isStridedTyped) {
        if (firstElement > UINT64_MAX - numElements) return false;
        const UINT64 endElem = firstElement + numElements;
        if (endElem > UINT64_MAX / elemBytes) return false;
        viewRequiredBytes = endElem * elemBytes;
        viewSpanBytes = UINT64{numElements} * elemBytes;
        if (!viewSpanBytes) return false;
    }

    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata peekMeta{};
    UINT64 lookupAddr = titleAddr;
    UINT64 aliasedAddr = 0ull;
    const bool peekHit = TryPeekRegisteredWithAlias(
        *self->resourceRegistry, titleAddr, D3D12_RESOURCE_DIMENSION_BUFFER,
        lookupAddr, peekMeta, &aliasedAddr);
    if (outPrePeekHint) {
        outPrePeekHint->titleAddr = titleAddr;
        outPrePeekHint->aliasedAddr = aliasedAddr;
        outPrePeekHint->lookupAddr = lookupAddr;
        outPrePeekHint->active = true;
        outPrePeekHint->peekHit = peekHit;
        outPrePeekHint->hasNative = peekHit && peekMeta.hasNative;
    }
    if (!peekHit || peekMeta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    const UINT64 viewStartOffsetBytes = isStridedTyped ? stridedStartBytes : (firstElement * elemBytes);
    pc_compat::srv_backing::BufferProjectionWindow peekWindow{peekMeta.offset, 0ull};
    if (peekMeta.isProjectedBuffer && !pc_compat::srv_backing::ResolveBufferProjectionWindow(
            peekMeta.offset, peekMeta.backingBytes, peekMeta.nativeBaseOffset, peekMeta.desc.Width, peekWindow)) {
        return false;
    }
    if (viewStartOffsetBytes > UINT64_MAX - peekWindow.nativeOffset) return false;
    const UINT64 peekTotalStart = peekWindow.nativeOffset + viewStartOffsetBytes;
    if (!(isStridedTyped || ((isStructured || isTyped) && (peekWindow.nativeOffset % elemBytes) != 0ull) ||
          (isRaw && (peekTotalStart & 15ull) != 0ull))) {
        return false;
    }
    if (isTyped && (!self->desktop || !SupportsTypedBufferSrvFormat(*self->desktop.Get(), viewFmt))) {
        return false;
    }
    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
    opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    opts.includeProxy = !peekMeta.hasNative;
    opts.includeNative = true;
    if (!self->resourceRegistry->ResolveAny(lookupAddr, resolved, opts)) {
        return false;
    }
    if (!resolved.native && resolved.proxy &&
        resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (auto sr = pc_compat::ScarlettResource::AcquireFromResource(resolved.proxy.Get())) {
            const D3D12_RESOURCE_DESC planned = sr->PlannedNativeDesc();
            const D3D12_RESOURCE_DESC origDesc = sr->ScarlettDesc();
            if (!(planned.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
                resolved.offset <= planned.Width &&
                viewRequiredBytes <= planned.Width - resolved.offset) {
                ID3D12Resource* const existingNat = sr->NativeResourceIfMaterialized();
                bool gpuWrittenOrUnreadable =
                    ((origDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) ||
                    (existingNat != nullptr &&
                     pc_compat::GpuWrittenResourceTracker::Instance().QueryWriteEpoch(existingNat) != 0ull);
                if (!gpuWrittenOrUnreadable) {
                    const auto probe = pc_compat::srv_backing::QueryUmaRangeStateFastCached(titleAddr, 1u);
                    bool cpuReadable = probe.readable;
                    if (!cpuReadable && aliasedAddr != 0ull && aliasedAddr != titleAddr) {
                        cpuReadable = pc_compat::srv_backing::QueryUmaRangeStateFastCached(aliasedAddr, 1u).readable;
                    }
                    gpuWrittenOrUnreadable = !cpuReadable;
                }
                if (gpuWrittenOrUnreadable) {
                    if (ID3D12Resource* nat = existingNat ? existingNat : sr->EnsureNative()) {
                        resolved.native = nat;
                        resolved.desc = nat->GetDesc();
                        resolved.scarlettDesc = origDesc;
                    }
                }
            }
        }
    }
    if (!resolved.native ||
        resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
        resolved.offset > resolved.desc.Width || viewRequiredBytes > resolved.desc.Width - resolved.offset) {
        return false;
    }
    pc_compat::srv_backing::BufferProjectionWindow window{
        resolved.offset, resolved.desc.Width - resolved.offset};
    if (resolved.isProjectedBuffer &&
        (!pc_compat::srv_backing::ResolveBufferProjectionWindow(
            resolved.offset, resolved.backingBytes, resolved.nativeBaseOffset, resolved.desc.Width, window) ||
         viewRequiredBytes > window.remainingBytes)) {
        return false;
    }
    if (isStridedTyped) {
        const UINT64 avail = window.remainingBytes;
        viewSpanBytes = ((resByteSize > stridedStartBytes && resByteSize <= avail) ? resByteSize : avail) - stridedStartBytes;
        if (!viewSpanBytes) return false;
    }
    const UINT64 totalStartBytes = window.nativeOffset + viewStartOffsetBytes;
    const UINT64 titleStartAddr = (titleAddr <= UINT64_MAX - viewStartOffsetBytes) ? (titleAddr + viewStartOffsetBytes) : 0ull;
    if (resolved.isProjectedBuffer && !titleStartAddr) return false;
    const UINT sanitizedMapping = pc_compat::srv_backing::SanitizeComponentMapping(pc_compat::srv_backing::ReadU32(viewPtr, 0x08u));
    D3D12_HEAP_TYPE hpType = D3D12_HEAP_TYPE_DEFAULT;
    const bool gotHp = pc_compat::srv_backing::TryGetCachedBufferHeapType(
        resolved.native.Get(), self->resourceRegistry->BufferMutationEpoch(), hpType);
    const bool isUpload = gotHp && (hpType == D3D12_HEAP_TYPE_UPLOAD || hpType == D3D12_HEAP_TYPE_GPU_UPLOAD);
    const bool isReadback = gotHp && hpType == D3D12_HEAP_TYPE_READBACK;
    const auto isGpuWrittenLazy = [&]() noexcept -> bool {
        if (isUpload || isReadback) return false;
        if ((resolved.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) return true;
        const D3D12_GPU_VIRTUAL_ADDRESS nativeVa = resolved.native->GetGPUVirtualAddress();
        if (nativeVa && resolved.baseAddress == nativeVa) return true;
        return pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
            resolved.native.Get(), totalStartBytes, viewSpanBytes);
    };

    const auto finishSrv = [&](ComPtr<ID3D12Resource> res, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                               UINT encStride, pc_compat::ScarlettDescriptorBridge::UavShadowEntry sh = {}) noexcept -> bool {
        if (sh.shadowResource != nullptr) {
            translated_gfx_detail::NoteDirectBindlessShadowHeapMaterialized();
        }
        outResult.ok = true;
        outResult.isNull = false;
        outResult.useDefaultDesc = false;
        outResult.uavShadow = std::move(sh);
        outResult.resource = std::move(res);
        outResult.srvDesc = desc;
        outResult.skipReconcileForTrustedBuffer = true;
        outResult.resourceIsNativeUnwrapped = true;
        outResult.encodedStride = encStride;
        if (resolved.isProjectedBuffer) {
            outResult.knownTitleVa = titleStartAddr;
            outResult.projectionToken = resolved.token;
            if (outResult.uavShadow.shadowResource) {
                outResult.uavShadow.projection = {titleStartAddr, resolved.token};
            }
        }
        return true;
    };
    const auto acquireShadow = [&](UINT64 allocSpan, UINT64 copySpan, ComPtr<ID3D12Resource>& outSh,
                                   pc_compat::ScarlettDescriptorBridge::UavShadowEntry& outUavSh) noexcept -> bool {
        outSh.Reset(); outUavSh = {};
        if (!isReadback && self->descriptors &&
            self->descriptors->AcquireUnalignedRawBufferShadow(resolved.native.Get(), totalStartBytes, allocSpan, false, outSh)) {
            outUavSh = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                outSh, resolved.native.Get(), totalStartBytes, copySpan, true);
            return true;
        }
        return !resolved.isProjectedBuffer && !isGpuWrittenLazy() && titleStartAddr != 0ull &&
            StageUnalignedRawCpuUploadShadow(self, titleStartAddr, copySpan, outSh);
    };

    if (isTyped) {
        if ((window.nativeOffset % elemBytes) == 0ull || !self->desktop ||
            !SupportsTypedBufferSrvFormat(*self->desktop.Get(), viewFmt)) return false;
        ComPtr<ID3D12Resource> shRes;
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry shEntry{};
        if (!acquireShadow(viewSpanBytes, viewSpanBytes, shRes, shEntry)) return false;
        D3D12_SHADER_RESOURCE_VIEW_DESC d{viewFmt, D3D12_SRV_DIMENSION_BUFFER, sanitizedMapping, {}};
        d.Buffer = {0ull, numElements, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        return finishSrv(std::move(shRes), d, pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(viewFmt, 0u, false), std::move(shEntry));
    }
    if (isStridedTyped && strideBytes == typedElemBytes && self->desktop &&
        SupportsTypedBufferSrvFormat(*self->desktop.Get(), viewFmt)) {
        const UINT64 elemCount = (std::min)(viewSpanBytes / typedElemBytes, UINT64{UINT_MAX});
        if (!elemCount) return false;
        const UINT enc = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(viewFmt, 0u, false);
        D3D12_SHADER_RESOURCE_VIEW_DESC d{viewFmt, D3D12_SRV_DIMENSION_BUFFER, sanitizedMapping, {}};
        if ((totalStartBytes % typedElemBytes) == 0ull && !isReadback) {
            d.Buffer = {totalStartBytes / typedElemBytes, static_cast<UINT>(elemCount), 0u, D3D12_BUFFER_SRV_FLAG_NONE};
            return finishSrv(std::move(resolved.native), d, enc);
        }
        ComPtr<ID3D12Resource> shRes;
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry shEntry{};
        const UINT64 typedSpanBytes = elemCount * typedElemBytes;
        if (!acquireShadow(typedSpanBytes, typedSpanBytes, shRes, shEntry)) return false;
        d.Buffer = {0ull, static_cast<UINT>(elemCount), 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        return finishSrv(std::move(shRes), d, enc, std::move(shEntry));
    }

    const UINT64 maxRawBytes = UINT64{UINT_MAX} * 4ull;
    const UINT64 copySpanBytes = (std::min)(viewSpanBytes, maxRawBytes);
    const UINT64 paddedRawSpanBytes = (copySpanBytes <= maxRawBytes - 3ull)
        ? ((copySpanBytes + 3ull) & ~3ull)
        : (copySpanBytes & ~3ull);
    if (!copySpanBytes || !paddedRawSpanBytes || (paddedRawSpanBytes / 4ull) > UINT_MAX) return false;
    const bool needsPaddedShadow = (copySpanBytes & 3ull) != 0ull;
    const UINT encodedStride = isRaw
        ? pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(DXGI_FORMAT_R32_TYPELESS, 0u, true)
        : pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(isStridedTyped ? viewFmt : DXGI_FORMAT_UNKNOWN, strideBytes, false);
    if ((totalStartBytes & 15ull) != 0ull || needsPaddedShadow || isReadback) {
        ComPtr<ID3D12Resource> shRes;
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry shEntry{};
        if (!acquireShadow(paddedRawSpanBytes, copySpanBytes, shRes, shEntry)) return false;
        return finishSrv(std::move(shRes), pc_compat::MakeOffsetZeroRawSrvDesc(paddedRawSpanBytes, sanitizedMapping), encodedStride, std::move(shEntry));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER, sanitizedMapping, {}};
    rawDesc.Buffer = {totalStartBytes / 4ull, static_cast<UINT>(paddedRawSpanBytes / 4ull), 0u, D3D12_BUFFER_SRV_FLAG_RAW};
    return finishSrv(std::move(resolved.native), rawDesc, encodedStride);
}

struct PendDecGapXrayCounters {
    std::atomic<UINT64> unalMissCnt{0ull}, unalMissTicks{0ull};
    std::atomic<UINT64> rawCallCnt{0ull}, rawCallTicks{0ull};
    std::atomic<UINT64> postAcqCnt{0ull}, postAcqTicks{0ull};
    std::atomic<UINT64> postShdCnt{0ull}, postShdHitCnt{0ull}, postShdDefCnt{0ull}, postShdCpuCnt{0ull}, postShdTicks{0ull};
    std::atomic<ULONGLONG> lastFlushMs{0ull};
};

PendDecGapXrayCounters& GetPendDecGapXray() noexcept
{
    static auto* s_inst = new PendDecGapXrayCounters();
    return *s_inst;
}

void FlushPendDecGapXrayIfDue(const pc_compat::ScarlettDescriptorBridge* descriptors) noexcept
{
    if (!pc_compat::PhaseProfileEnabled()) return;
    auto& g = GetPendDecGapXray();
    const ULONGLONG nowMs = ::GetTickCount64();
    ULONGLONG prevMs = g.lastFlushMs.load(std::memory_order_relaxed);
    if (prevMs != 0ull && nowMs < prevMs + 2000ull) return;
    if (!g.lastFlushMs.compare_exchange_strong(prevMs, nowMs, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        return;
    }
    wchar_t path[MAX_PATH + 32]{};
    constexpr wchar_t kSuffix[] = L".pend_dec_gap.txt";
    constexpr DWORD kCap = static_cast<DWORD>(std::size(path) - std::size(kSuffix));
    const DWORD len = ::GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, kCap);
    if (len == 0u || len >= kCap) return;
    static const double kInvFreqMs = []() noexcept -> double {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0LL) ? (1000.0 / static_cast<double>(f.QuadPart)) : 0.0;
    }();
    const auto ms = [&](const std::atomic<UINT64>& c) noexcept -> double {
        return static_cast<double>(c.load(std::memory_order_relaxed)) * kInvFreqMs;
    };
    const auto cnt = [&](const std::atomic<UINT64>& c) noexcept -> unsigned long long {
        return static_cast<unsigned long long>(c.load(std::memory_order_relaxed));
    };
    const pc_compat::memory::UnalignedRawShadowCache::PoolStats ps = descriptors
        ? descriptors->SnapshotUnalignedRawShadowStats()
        : pc_compat::memory::UnalignedRawShadowCache::PoolStats{};
    char buf[640]{};
    const int n = std::snprintf(buf, sizeof(buf),
        "[pc_compat][pend_dec_gap] unalMiss=%.2fms/%llu rawCall=%.2fms/%llu "
        "postAcq=%.2fms/%llu postShd=%.2fms/%llu(hit=%llu def=%llu cpu=%llu) "
        "shdPool(h=%llu r=%llu p=%llu c=%llu ef=%llu maxK=%llu)\n",
        ms(g.unalMissTicks), cnt(g.unalMissCnt),
        ms(g.rawCallTicks), cnt(g.rawCallCnt),
        ms(g.postAcqTicks), cnt(g.postAcqCnt),
        ms(g.postShdTicks), cnt(g.postShdCnt), cnt(g.postShdHitCnt),
        cnt(g.postShdDefCnt), cnt(g.postShdCpuCnt),
        static_cast<unsigned long long>(ps.hits),
        static_cast<unsigned long long>(ps.recycled),
        static_cast<unsigned long long>(ps.placed),
        static_cast<unsigned long long>(ps.committed),
        static_cast<unsigned long long>(ps.evictFails),
        static_cast<unsigned long long>(ps.maxSpanBytes >> 10u));
    if (n <= 0) return;
    std::memcpy(path + len, kSuffix, sizeof(kSuffix));
    HANDLE file = ::CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD written = 0u;
        const DWORD wlen = static_cast<DWORD>((std::min)(static_cast<size_t>(n), sizeof(buf) - 1u));
        ::WriteFile(file, buf, wlen, &written, nullptr);
        ::CloseHandle(file);
    }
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
    auto& xray = pc_compat::srv_backing::GetPendDecXrayCounters();
    const bool xrayOn = xray.enabled.load(std::memory_order_relaxed);
    auto& gapXray = GetPendDecGapXray();
    pc_compat::srv_backing::BufferPrePeekHint prePeekHint{};
    const INT64 tUnalign0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
    if (TryDecodeUnalignedGpuStructuredBufferSrv(self, req, outResult, &prePeekHint)) {
        if (xrayOn) {
            const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tUnalign0;
            xray.unalignCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.unalignTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
        return true;
    }
    if (xrayOn) {
        const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tUnalign0;
        gapXray.unalMissCnt.fetch_add(1ull, std::memory_order_relaxed);
        if (dt > 0LL) gapXray.unalMissTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
    }
    bool decodedFromRegistry = false;
    bool resourceIsNativeUnwrapped = false;
    bool srvAlreadyReconciled = false;
    prePeekHint.outDecodedFromRegistry = &decodedFromRegistry;
    prePeekHint.outResourceIsNativeUnwrapped = &resourceIsNativeUnwrapped;
    prePeekHint.outSrvAlreadyReconciled = &srvAlreadyReconciled;
    pc_compat::ScarlettDescriptorBridge::NativeSrv decodedView{};
    pc_compat::ScarlettSrvBackingResolver::DecodedBufferMeta bufMeta{};
    pc_compat::ScarlettSrvBackingResolver::DeferredUmaTextureDesc deferredTex{};
    HRESULT hr = E_FAIL;
    const INT64 tRawCall0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
    {
        pc_compat::srv_backing::ScopedBufferPrePeekHint hintGuard(prePeekHint);
        hr = pc_compat::srv_backing::DecodeWithTrustedOption(
            *self->srvBacking,
            req.resBytes, req.resLen,
            req.viewBytes, 64u,
            decodedView, &bufMeta, &deferredTex,
            /*trustedLocalBuffer=*/true,
            /*allowUmaBufferSlab=*/true);
    }
    if (xrayOn) {
        const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tRawCall0;
        gapXray.rawCallCnt.fetch_add(1ull, std::memory_order_relaxed);
        if (dt > 0LL) gapXray.rawCallTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
    }
    if (hr != S_OK) {
        return false;
    }
    if (deferredTex.isDeferred) {
        outResult.ok = true;
        outResult.isDeferredUmaTex = true;
        CopyDeferredUmaTexFields(outResult.deferredUmaTex, deferredTex);
        return true;
    }
    if (!decodedView.resource && decodedView.useDefaultDesc) {
        return false;
    }
    const INT64 tPostAcq0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
    ComPtr<ID3D12Resource> finalRes = std::move(decodedView.resource);
    D3D12_SHADER_RESOURCE_VIEW_DESC finalSrvDesc = decodedView.desc;
    bool useDefaultDesc = decodedView.useDefaultDesc;
    if (finalRes) {
        // Materialize lazy RT/DSV/UAV proxies at pending-raw bind time so CommitPendingResultToNativeSlot
        // never writes a permanent NULL SRV when UnwrapIfMaterialized() returns nullptr.
        // Buffers already resolved from resourceRegistry are unwrapped native ID3D12Resources.
        const bool alreadyNative = decodedFromRegistry || resourceIsNativeUnwrapped;
        ComPtr<pc_compat::ScarlettResource> sr = alreadyNative
            ? nullptr
            : pc_compat::ScarlettResource::AcquireFromResource(finalRes.Get());
        if (sr) {
            const INT64 tEns0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
            ID3D12Resource* const nat = sr->EnsureNative();
            if (xrayOn) {
                const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tEns0;
                xray.ensNatCnt.fetch_add(1ull, std::memory_order_relaxed);
                if (dt > 0LL) xray.ensNatTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
            }
            if (nat) {
                finalRes = nat;
            } else {
                return false;
            }
        }
        const bool isTrustedBuffer =
            !useDefaultDesc && finalSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
        if (!isTrustedBuffer && !srvAlreadyReconciled && self->desktop) {
            const INT64 tRec0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
            const auto recordSrvRecon = [&]() noexcept {
                if (xrayOn) {
                    const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tRec0;
                    xray.srvReconCnt.fetch_add(1ull, std::memory_order_relaxed);
                    if (dt > 0LL) xray.srvReconTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
                }
            };
            ID3D12Resource* const reconcileRes = sr
                ? static_cast<ID3D12Resource*>(sr.Get())
                : finalRes.Get();
            D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
            pc_compat::ScarlettViewReconcileResult srvDiag{};
            const D3D12_SHADER_RESOURCE_VIEW_DESC* eff = pc_compat::ReconcileDesktopSrvDesc(
                *self->desktop.Get(), reconcileRes,
                useDefaultDesc ? nullptr : &finalSrvDesc,
                reconciled, DXGI_FORMAT_UNKNOWN, &srvDiag,
                /*allowCrossFormatSrvBacking=*/true);
            if (srvDiag.descReadFailed || srvDiag.unsupportedOnDevice) {
                recordSrvRecon();
                return false;
            }
            if (eff) {
                finalSrvDesc = *eff;
                useDefaultDesc = false;
            }
            if (srvDiag.requiresCrossFormatSrvBacking) {
                ComPtr<ID3D12Resource> packedHdrBacking;
                bool usedDirectCast = false;
                if (!pc_compat::view_reconcile_detail::TryResolvePackedHdrSrvBacking(
                        *self->desktop.Get(), finalRes.Get(), finalSrvDesc.Format,
                        packedHdrBacking, usedDirectCast) || !packedHdrBacking) {
                    recordSrvRecon();
                    return false;
                }
                finalRes = std::move(packedHdrBacking);
            }
            recordSrvRecon();
        }
    }
    if (xrayOn) {
        const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tPostAcq0;
        gapXray.postAcqCnt.fetch_add(1ull, std::memory_order_relaxed);
        if (dt > 0LL) gapXray.postAcqTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
    }
    outResult.ok = true;
    outResult.isNull = (finalRes == nullptr);
    outResult.useDefaultDesc = useDefaultDesc;
    outResult.resource = std::move(finalRes);
    outResult.srvDesc = finalSrvDesc;
    outResult.resourceIsNativeUnwrapped = true;
    outResult.skipReconcileForTrustedBuffer =
        !outResult.useDefaultDesc &&
        outResult.resource != nullptr &&
        outResult.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
    if (!outResult.useDefaultDesc && outResult.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        outResult.knownTitleVa = bufMeta.projectedTitleVa;
        outResult.projectionToken = bufMeta.projectionToken;
        if (!decodedFromRegistry && outResult.resource != nullptr && bufMeta.titleAddr != 0ull && self->resourceRegistry) {
            if (prePeekHint.active && !prePeekHint.peekHit && prePeekHint.titleAddr == bufMeta.titleAddr) {
                outResult.umaFallbackBufTitleVa = bufMeta.titleAddr;
            } else {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata regMeta{};
                if (!self->resourceRegistry->TryPeekByNativeMetadata(outResult.resource.Get(), regMeta)) {
                    outResult.umaFallbackBufTitleVa = bufMeta.titleAddr;
                }
            }
        }
        DXGI_FORMAT strideFmt = outResult.srvDesc.Format;
        if ((strideFmt == DXGI_FORMAT_UNKNOWN || strideFmt == DXGI_FORMAT_R32_TYPELESS) && req.viewLen >= 4u) {
            const DXGI_FORMAT rawOrigFmt = static_cast<DXGI_FORMAT>(
                pc_compat::srv_backing::ReadU32(reinterpret_cast<const std::byte*>(req.viewBytes), 0x00u));
            const DXGI_FORMAT translatedOrigFmt = pc_compat::TranslateScarlettFormatToDesktop(
                rawOrigFmt, pc_compat::ScarlettFormatUse::ShaderResource);
            if (translatedOrigFmt != DXGI_FORMAT_UNKNOWN && translatedOrigFmt != DXGI_FORMAT_R32_TYPELESS) {
                strideFmt = translatedOrigFmt;
            }
        }
        outResult.encodedStride = (bufMeta.stride > 0u)
            ? pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                  strideFmt, bufMeta.stride, false)
            : pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                  strideFmt,
                  outResult.srvDesc.Buffer.StructureByteStride,
                  (outResult.srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u);
        if (outResult.resource != nullptr) {
            const bool isRawFlag = (outResult.srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u;
            const bool alreadyAlignedRaw = isRawFlag && ((outResult.srvDesc.Buffer.FirstElement & 3ull) == 0ull);
            const bool isTypedBuf = !isRawFlag && outResult.srvDesc.Format != DXGI_FORMAT_UNKNOWN;
            if (!alreadyAlignedRaw && !isTypedBuf) {
                const INT64 tShd0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
                bool shdUsed = false;
                bool shdDef = false;
                bool shdCpu = false;
                if (!pc_compat::TryConvertStructuredBufferSrvToRaw(outResult.srvDesc)) {
                    UINT64 rawStartBytes = 0ull;
                    UINT64 rawSpanBytes = 0ull;
                    bool needsOffsetZeroShadow = false;
                    if (pc_compat::TryComputeRawBufferSrvRange(
                            outResult.srvDesc, rawStartBytes, rawSpanBytes, needsOffsetZeroShadow) &&
                        needsOffsetZeroShadow) {
                        D3D12_HEAP_TYPE resHeapType = D3D12_HEAP_TYPE_DEFAULT;
                        const bool gotResHeap = pc_compat::srv_backing::TryGetCachedBufferHeapType(
                            outResult.resource.Get(),
                            self->resourceRegistry ? self->resourceRegistry->BufferMutationEpoch() : 0ull,
                            resHeapType);
                        const bool isUploadHeap =
                            gotResHeap &&
                            (resHeapType == D3D12_HEAP_TYPE_UPLOAD ||
                             resHeapType == D3D12_HEAP_TYPE_GPU_UPLOAD);
                        const bool isReadbackHeap =
                            gotResHeap && resHeapType == D3D12_HEAP_TYPE_READBACK;
                        const UINT64 elemBytes = (bufMeta.stride > 0u)
                            ? static_cast<UINT64>(bufMeta.stride)
                            : (((bufMeta.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) ? 4ull : 0ull);
                        const UINT64 titleStartAddr = (bufMeta.titleAddr != 0ull && elemBytes != 0ull)
                            ? (bufMeta.titleAddr + bufMeta.firstElement * elemBytes)
                            : 0ull;
                        const auto isGpuWrittenBufferLazy = [&]() noexcept -> bool {
                            if (isUploadHeap || isReadbackHeap) return false;
                            if (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
                                    outResult.resource.Get(), rawStartBytes, rawSpanBytes)) {
                                return true;
                            }
                            if (self->resourceRegistry && bufMeta.titleAddr != 0ull) {
                                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata pm{};
                                UINT64 unusedAddr = 0ull;
                                if (TryPeekRegisteredWithAlias(*self->resourceRegistry, bufMeta.titleAddr,
                                        D3D12_RESOURCE_DIMENSION_BUFFER, unusedAddr, pm)) {
                                    const D3D12_GPU_VIRTUAL_ADDRESS nativeGpuVa = outResult.resource->GetGPUVirtualAddress();
                                    return ((pm.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) ||
                                           (nativeGpuVa != 0ull && pm.baseAddress == nativeGpuVa);
                                }
                            }
                            return false;
                        };
                        ComPtr<ID3D12Resource> shadowRes;
                        // Always prefer a live GPU buffer-range shadow for any non-READBACK resource
                        // (DEFAULT and UPLOAD/GPU_UPLOAD are both valid CopyBufferRegion sources in
                        // RecordUavShadowSyncImpl) so later UMA refreshes, dynamic UPLOAD writes,
                        // and GPU compute/copy writes stay coherent on every draw/dispatch.
                        if (!isReadbackHeap && self->descriptors &&
                            self->descriptors->AcquireUnalignedRawBufferShadow(
                                outResult.resource.Get(), rawStartBytes, rawSpanBytes, false, shadowRes)) {
                            outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                                shadowRes, outResult.resource.Get(), rawStartBytes, rawSpanBytes, true,
                                {outResult.knownTitleVa, outResult.projectionToken});
                            translated_gfx_detail::NoteDirectBindlessShadowHeapMaterialized();
                            outResult.resource = std::move(shadowRes);
                            outResult.srvDesc = pc_compat::MakeOffsetZeroRawSrvDesc(
                                rawSpanBytes, outResult.srvDesc.Shader4ComponentMapping);
                            shdUsed = true;
                            shdDef = true;
                        } else if (!outResult.projectionToken && !isGpuWrittenBufferLazy() && titleStartAddr != 0ull &&
                                   StageUnalignedRawCpuUploadShadow(self, titleStartAddr, rawSpanBytes, shadowRes)) {
                            outResult.resource = std::move(shadowRes);
                            outResult.srvDesc = pc_compat::MakeOffsetZeroRawSrvDesc(
                                rawSpanBytes, outResult.srvDesc.Shader4ComponentMapping);
                            shdUsed = true;
                            shdCpu = true;
                        }
                        // The translated raw view requires a live, aligned copy of the projected bytes.
                        if (outResult.projectionToken && !shdUsed) {
                            outResult = {};
                            return false;
                        }
                    }
                }
                if (xrayOn) {
                    const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tShd0;
                    gapXray.postShdCnt.fetch_add(1ull, std::memory_order_relaxed);
                    if (shdUsed) gapXray.postShdHitCnt.fetch_add(1ull, std::memory_order_relaxed);
                    if (shdDef) gapXray.postShdDefCnt.fetch_add(1ull, std::memory_order_relaxed);
                    if (shdCpu) gapXray.postShdCpuCnt.fetch_add(1ull, std::memory_order_relaxed);
                    if (dt > 0LL) gapXray.postShdTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
                }
            }
        }
    }
    return true;
}

void ClampTextureUavSlices(const D3D12_RESOURCE_DESC& resDesc, D3D12_UNORDERED_ACCESS_VIEW_DESC& uav) noexcept
{
    if (uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) return;
    const UINT mips = resDesc.MipLevels ? static_cast<UINT>(resDesc.MipLevels) : 1u;
    const UINT arr = resDesc.DepthOrArraySize ? static_cast<UINT>(resDesc.DepthOrArraySize) : 1u;
    switch (uav.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:
        if (uav.Texture1D.MipSlice >= mips) uav.Texture1D.MipSlice = mips - 1u;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        if (uav.Texture1DArray.MipSlice >= mips) uav.Texture1DArray.MipSlice = mips - 1u;
        if (uav.Texture1DArray.FirstArraySlice >= arr) uav.Texture1DArray.FirstArraySlice = arr - 1u;
        uav.Texture1DArray.ArraySize = ResolveConcreteSliceCount(uav.Texture1DArray.FirstArraySlice, uav.Texture1DArray.ArraySize, arr);
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
        if (uav.Texture2D.MipSlice >= mips) uav.Texture2D.MipSlice = mips - 1u;
        uav.Texture2D.PlaneSlice = 0u;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
        if (uav.Texture2DArray.MipSlice >= mips) uav.Texture2DArray.MipSlice = mips - 1u;
        if (uav.Texture2DArray.FirstArraySlice >= arr) uav.Texture2DArray.FirstArraySlice = arr - 1u;
        uav.Texture2DArray.ArraySize = ResolveConcreteSliceCount(uav.Texture2DArray.FirstArraySlice, uav.Texture2DArray.ArraySize, arr);
        uav.Texture2DArray.PlaneSlice = 0u;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
        if (uav.Texture3D.MipSlice >= mips) uav.Texture3D.MipSlice = mips - 1u;
        const UINT mipDepth = (std::max)(1u, arr >> uav.Texture3D.MipSlice);
        if (uav.Texture3D.FirstWSlice >= mipDepth) uav.Texture3D.FirstWSlice = mipDepth - 1u;
        uav.Texture3D.WSize = ResolveConcreteSliceCount(uav.Texture3D.FirstWSlice, uav.Texture3D.WSize, mipDepth);
        break;
    }
    default: break;
    }
}

bool TryMaterializeShadowUavForPendingRaw(
    ScarlettDevice* self, ID3D12Resource* sourceNative, const D3D12_RESOURCE_DESC& sourceDesc,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& requestedUavDesc, const D3D12_UNORDERED_ACCESS_VIEW_DESC& preparedBufDesc,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult, UINT preservedEncodedStride = 0u) noexcept
{
    if (!self || !self->desktop || !sourceNative) return false;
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
            const UINT64 reqCount = (requestedUavDesc.Texture2DArray.ArraySize == UINT_MAX)
                ? 1ull : (std::max)(UINT64{1u}, UINT64{requestedUavDesc.Texture2DArray.ArraySize});
            const UINT64 slices = UINT64{requestedUavDesc.Texture2DArray.FirstArraySlice} + reqCount;
            if (slices > shadowDesc.DepthOrArraySize && slices <= 2048ull) shadowDesc.DepthOrArraySize = static_cast<UINT16>(slices);
        }
    }
    ComPtr<ID3D12Resource> shadowResource = pc_compat::memory::ResourceAliasManager::Instance().GetOrCreateShadowUavTwin(
        self->desktop.Get(), self->lifecycleState, self->vramBudget, sourceNative, shadowDesc);
    if (!shadowResource) return false;

    D3D12_UNORDERED_ACCESS_VIEW_DESC shadowInputDesc =
        (requestedUavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) ? preparedBufDesc : requestedUavDesc;
    if (requestedUavDesc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        shadowInputDesc.Format = pc_compat::MapShadowUavViewFormat(
            self->desktop.Get(), requestedUavDesc.Format, reqPlaneSlice, sourceDesc.Format);
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC shadowReconciled{};
    pc_compat::ScarlettViewReconcileResult shadowDiag{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* effShadowDesc = pc_compat::ReconcileDesktopUavDesc(
        *self->desktop.Get(), shadowResource.Get(), &shadowInputDesc, shadowReconciled, DXGI_FORMAT_UNKNOWN, &shadowDiag);
    if (shadowDiag.descReadFailed || shadowDiag.unsupportedOnDevice) return false;

    const D3D12_RESOURCE_DESC shadowActualDesc = shadowResource->GetDesc();
    D3D12_UNORDERED_ACCESS_VIEW_DESC finalShadowDesc = effShadowDesc ? *effShadowDesc : shadowInputDesc;
    ClampTextureUavSlices(shadowActualDesc, finalShadowDesc);

    outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildTextureOrBufferUavShadowEntry(
        shadowResource, sourceNative, sourceDesc, &requestedUavDesc, &finalShadowDesc);
    outResult.ok = true;
    outResult.resource = std::move(shadowResource);
    outResult.uavDesc = finalShadowDesc;
    outResult.nativeResourceDesc = shadowActualDesc;
    outResult.hasNativeResourceDesc = true;
    if (finalShadowDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        outResult.encodedStride = preservedEncodedStride ? preservedEncodedStride
            : pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                  finalShadowDesc.Format, finalShadowDesc.Buffer.StructureByteStride,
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

    if (!self->resourceRegistry || titleAddr < 0x10000ull || titleAddr >= 0x800000000000ull) return false;
    auto& xray = pc_compat::srv_backing::GetPendDecXrayCounters();
    const bool xrayOn = xray.enabled.load(std::memory_order_relaxed);
    UINT64 lookupAddr = titleAddr;
    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata peekMeta{};
    bool peekHit = TryPeekRegisteredWithAlias(*self->resourceRegistry, titleAddr, expectedDim, lookupAddr, peekMeta);
    if (!peekHit && uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        const UINT64 neededUavBytes = (std::max)(resByteSize, bufViewRequiredBytes);
        if (neededUavBytes > 0ull && neededUavBytes <= pc_compat::memory::ResourceAliasManager::kMaxUavBufBytes) {
            auto probe = pc_compat::srv_backing::QueryUmaRangeStateFastCached(titleAddr, 1u);
            UINT64 readableAddr = probe.readable ? (probe.cpuVa ? probe.cpuVa : titleAddr) : 0ull;
            if (readableAddr == 0ull) {
                const UINT64 aliasedAddr = pc_compat::srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
                if (aliasedAddr != 0ull && aliasedAddr != titleAddr) {
                    const auto aliasProbe = pc_compat::srv_backing::QueryUmaRangeStateFastCached(aliasedAddr, 1u);
                    if (aliasProbe.readable) {
                        readableAddr = aliasProbe.cpuVa ? aliasProbe.cpuVa : aliasedAddr;
                    }
                }
            }
            if (readableAddr != 0ull) {
                const INT64 tMat0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
                const bool matOk = MaterializeUmaUavBuffer(self, titleAddr, readableAddr, neededUavBytes);
                if (xrayOn) {
                    const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tMat0;
                    xray.uavMatCnt.fetch_add(1ull, std::memory_order_relaxed);
                    if (dt > 0LL) xray.uavMatTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
                }
                if (matOk) {
                    lookupAddr = titleAddr;
                    peekHit = self->resourceRegistry->TryPeekAnyMetadata(lookupAddr, peekMeta, expectedDim);
                }
            }
        }
    }
    if (uavDim != D3D12_UAV_DIMENSION_BUFFER &&
        (!peekHit || !peekMeta.exactBase || peekMeta.desc.Dimension != expectedDim)) {
        const INT64 tMat0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
        const bool matOk = MaterializeUmaUavTexture(self, titleAddr, expectedDim, resPtr, req.resLen, uavDesc);
        if (xrayOn) {
            const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tMat0;
            xray.uavMatCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.uavMatTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
        if (matOk) {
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
            if (peekMeta.offset > peekMeta.desc.Width) return false;
            pc_compat::srv_backing::BufferProjectionWindow window{
                peekMeta.offset, peekMeta.desc.Width - peekMeta.offset};
            if ((peekMeta.isProjectedBuffer && !pc_compat::srv_backing::ResolveBufferProjectionWindow(
                    peekMeta.offset, peekMeta.backingBytes, peekMeta.nativeBaseOffset, peekMeta.desc.Width, window)) ||
                bufViewRequiredBytes > window.remainingBytes) {
                return false;
            }
            if (isStridedTyped) {
                const UINT64 availBytes = window.remainingBytes;
                const UINT64 boundedAvail =
                    (resByteSize > stridedStartBytes && resByteSize <= availBytes) ? resByteSize : availBytes;
                const UINT64 totalOff = window.nativeOffset + stridedStartBytes;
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
        !peekMeta.isProjectedBuffer &&
        peekMeta.hasNative &&
        peekMeta.baseAddress != 0ull &&
        peekMeta.baseAddress != lookupAddr &&
        self->resourceRegistry->ResolveAny(peekMeta.baseAddress, resolved, uavResolveOpts) &&
        resolved.native &&
        resolved.exactBase &&
        resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        resolved.token == peekMeta.token &&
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
                    if (uavDim == D3D12_UAV_DIMENSION_BUFFER && self->descriptors) {
                        const UINT64 matTitleVa = sr->TitleAddress();
                        if (matTitleVa != 0ull && resolved.desc.Width > 0ull) {
                            self->descriptors->NotifyTitleVaResourceCreated(
                                matTitleVa, resolved.desc.Width, /*skipRegistryMutationNotify=*/true);
                            const UINT64 aliasedVa = pc_compat::srv_backing::TranslateScarlettUmaAliasCached(matTitleVa);
                            if (aliasedVa != 0ull && aliasedVa != matTitleVa) {
                                self->descriptors->NotifyTitleVaResourceCreated(
                                    aliasedVa, resolved.desc.Width, /*skipRegistryMutationNotify=*/true);
                            }
                        }
                    }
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
        if (resolved.offset > resolved.desc.Width) return false;
        pc_compat::srv_backing::BufferProjectionWindow window{
            resolved.offset, resolved.desc.Width - resolved.offset};
        if ((resolved.isProjectedBuffer && !pc_compat::srv_backing::ResolveBufferProjectionWindow(
                resolved.offset, resolved.backingBytes, resolved.nativeBaseOffset, resolved.desc.Width, window)) ||
            bufViewRequiredBytes > window.remainingBytes) {
            return false;
        }
        const UINT64 localStart = isStridedTyped ? stridedStartBytes : bufFirstElement * bufElemBytes;
        const UINT64 totalOffBytes = window.nativeOffset + localStart;
        if (resolved.isProjectedBuffer) {
            // WriteUnorderedAccessViewX does not carry a separate counter
            // resource. Do not turn encoded counter use into a plain UAV.
            if (pc_compat::srv_backing::ReadU64(viewPtr, 0x18u) != 0ull ||
                localStart > UINT64_MAX - titleAddr) return false;
            outResult.knownTitleVa = titleAddr + localStart;
            outResult.projectionToken = resolved.token;
            outResult.resourceIsNativeUnwrapped = true;
        }
        if (isStridedTyped) {
            const UINT64 availBytes = window.remainingBytes;
            const UINT64 boundedAvail =
                (resByteSize > stridedStartBytes && resByteSize <= availBytes) ? resByteSize : availBytes;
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
                    return TryBuildOffsetZeroRawUavShadowResult(
                        self, resolved.native.Get(), totalOffBytes, rawSpanBytes,
                        pc_compat::MakeOffsetZeroRawUavDesc(rawSpanBytes), origBufEncodedStride, outResult);
                }
                uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                uavDesc.Buffer = {totalOffBytes / 4ull, static_cast<UINT>(rawSpanBytes / 4ull), 0u, 0ull, D3D12_BUFFER_UAV_FLAG_RAW};
            }
        } else {
            const UINT64 viewSpanBytes = static_cast<UINT64>(bufNumElements) * static_cast<UINT64>(bufElemBytes);
            const bool isStructuredOrRaw = (bufEffectiveStride > 0u) || ((bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u);
            if (isStructuredOrRaw && ((totalOffBytes & 15ull) != 0ull) && ((viewSpanBytes & 3ull) == 0ull) &&
                viewSpanBytes > 0ull && (viewSpanBytes / 4ull) <= static_cast<UINT64>(UINT_MAX)) {
                if (TryBuildOffsetZeroRawUavShadowResult(
                        self, resolved.native.Get(), totalOffBytes, viewSpanBytes,
                        pc_compat::MakeOffsetZeroRawUavDesc(viewSpanBytes), origBufEncodedStride, outResult)) {
                    return true;
                }
                if ((window.nativeOffset % static_cast<UINT64>(bufElemBytes)) != 0ull ||
                    resolved.isProjectedBuffer) return false;
            }
            if ((window.nativeOffset % static_cast<UINT64>(bufElemBytes)) == 0ull) {
                uavDesc.Buffer = {totalOffBytes / static_cast<UINT64>(bufElemBytes),
                                  bufNumElements, bufEffectiveStride, 0ull, bufEffectiveFlags};
                if (bufEffectiveStride > 0u) (void)pc_compat::TryConvertStructuredBufferUavToRaw(uavDesc);
            } else {
                if (!isStructuredOrRaw && viewSpanBytes > 0ull && self->desktop &&
                    pc_compat::view_reconcile_detail::SupportsTypedUavStore(*self->desktop.Get(), uavDesc.Format)) {
                    uavDesc.Buffer = {0ull, bufNumElements, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
                    if (TryBuildOffsetZeroRawUavShadowResult(
                            self, resolved.native.Get(), totalOffBytes, viewSpanBytes,
                            uavDesc, origBufEncodedStride, outResult)) {
                        return true;
                    }
                }
                const bool canUseRawAlias = (bufEffectiveStride > 0u) && ((totalOffBytes & 15ull) == 0ull) &&
                    ((viewSpanBytes & 3ull) == 0ull) && viewSpanBytes > 0ull &&
                    (viewSpanBytes / 4ull) <= static_cast<UINT64>(UINT_MAX);
                if (!canUseRawAlias) return false;
                uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                uavDesc.Buffer = {totalOffBytes / 4ull, static_cast<UINT>(viewSpanBytes / 4ull), 0u, 0ull, D3D12_BUFFER_UAV_FLAG_RAW};
            }
        }
    }
    // Validated RAW (R32_TYPELESS, 16B-aligned FirstElement, in bounds) and
    // Structured (UNKNOWN, Stride > 0, in bounds) UAVs on ALLOW_UNORDERED_ACCESS
    // buffers are invariant under ReconcileDesktopUavDesc and never require shadow UAVs.
    bool skipBufUavReconcile = false;
    if (uavDim == D3D12_UAV_DIMENSION_BUFFER &&
        resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        (resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
        resolved.desc.SampleDesc.Count <= 1u &&
        uavDesc.Buffer.CounterOffsetInBytes == 0ull &&
        uavDesc.Buffer.NumElements > 0u) {
        const UINT64 numElems = static_cast<UINT64>(uavDesc.Buffer.NumElements);
        const bool noElemOverflow = (uavDesc.Buffer.FirstElement <= UINT64_MAX - numElems);
        const UINT64 endElem = noElemOverflow ? (uavDesc.Buffer.FirstElement + numElems) : UINT64_MAX;
        const bool validRawUav =
            noElemOverflow &&
            ((uavDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u) &&
            uavDesc.Format == DXGI_FORMAT_R32_TYPELESS &&
            uavDesc.Buffer.StructureByteStride == 0u &&
            ((uavDesc.Buffer.FirstElement & 3ull) == 0ull) &&
            endElem <= (resolved.desc.Width / 4ull);
        const bool validStructUav =
            noElemOverflow &&
            uavDesc.Buffer.Flags == D3D12_BUFFER_UAV_FLAG_NONE &&
            uavDesc.Format == DXGI_FORMAT_UNKNOWN &&
            uavDesc.Buffer.StructureByteStride > 0u &&
            endElem <= (resolved.desc.Width / static_cast<UINT64>(uavDesc.Buffer.StructureByteStride));
        skipBufUavReconcile = validRawUav || validStructUav;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC finalDesc = uavDesc;
    bool willUseShadow = false;
    if (skipBufUavReconcile) {
        if (xrayOn) {
            xray.uavFastBufCnt.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        const INT64 tUavRec0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
        D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
        pc_compat::ScarlettViewReconcileResult uavDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = pc_compat::ReconcileDesktopUavDesc(
            *self->desktop.Get(), resolved.native.Get(), &uavDesc, reconciled, rawResFmt, &uavDiag);
        if (xrayOn) {
            const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tUavRec0;
            xray.uavReconCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.uavReconTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
        if (uavDiag.descReadFailed) {
            return false;
        }
        finalDesc = effDesc ? *effDesc : uavDesc;
        ClampTextureUavSlices(resolved.desc, finalDesc);
        willUseShadow =
            !(resolved.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            uavDiag.requiresTypelessResource ||
            uavDiag.unsupportedOnDevice ||
            resolved.desc.SampleDesc.Count > 1u ||
            (resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
             finalDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY &&
             finalDesc.Texture2DArray.ArraySize != UINT_MAX &&
             (UINT64{finalDesc.Texture2DArray.FirstArraySlice} + UINT64{finalDesc.Texture2DArray.ArraySize}) >
                 resolved.desc.DepthOrArraySize);
    }
    if (resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && resolved.native) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
            resolved.native.Get(), 0ull, UINT64_MAX);
    }
    if (willUseShadow) {
        // The general fallback synchronizes a whole resource. A projected
        // UAV must never copy back outside the registered view's byte range.
        if (resolved.isProjectedBuffer) return false;
        const INT64 tShd0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
        const bool shdOk = TryMaterializeShadowUavForPendingRaw(
            self, resolved.native.Get(), resolved.desc, uavDesc, finalDesc, outResult,
            origBufEncodedStride);
        if (xrayOn) {
            const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - tShd0;
            xray.uavShdCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.uavShdTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
        return shdOk;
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
    auto& xray = pc_compat::srv_backing::GetPendDecXrayCounters();
    const bool xrayOn = pc_compat::PhaseProfileEnabled();
    if (xray.enabled.load(std::memory_order_relaxed) != xrayOn) {
        xray.enabled.store(xrayOn, std::memory_order_relaxed);
    }
    const INT64 t0 = xrayOn ? pc_compat::srv_backing::QueryPendDecQpcNow() : 0LL;
    const bool ok = req.isUav
        ? DecodePendingRawUavSnapshot(self, req, outResult)
        : DecodePendingRawSrvSnapshot(self, req, outResult);
    if (xrayOn) {
        const INT64 dt = pc_compat::srv_backing::QueryPendDecQpcNow() - t0;
        if (req.isUav) {
            xray.uavTotalCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.uavTotalTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        } else {
            xray.srvTotalCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.srvTotalTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
        pc_compat::srv_backing::FlushPendDecXrayFileIfDue();
        FlushPendDecGapXrayIfDue(self ? self->descriptors.get() : nullptr);
    }
    return ok;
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
    void* ctx, ID3D12Resource* nativeRes,
    const pc_compat::ScarlettResourceRetirement& retirement) noexcept
{
    if (!ctx) {
        return;
    }
    auto* state = static_cast<ResourceLifecycleState*>(ctx);
    if (retirement.owned.projectionToken || retirement.primary.projectionToken) {
        if (auto descs = state->descriptors.lock()) {
            descs->ForgetRetiredBufferProjection(retirement.owned.projectionToken);
            descs->ForgetRetiredBufferProjection(retirement.primary.projectionToken);
        }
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
        pc_compat::memory::ResourceAliasManager::Instance().EraseShadowTwinsForSource(nativeRes);
        const D3D12_RESOURCE_DESC destroyedDesc = nativeRes->GetDesc();
        if (destroyedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (auto pageDir = state->translatedPageDirectory.lock()) {
                pageDir->UnregisterTitleBuffer(nativeRes);
            }
            ForgetUmaRefreshedBuffer(nativeRes);
        }
        if (auto descs = state->descriptors.lock()) {
            if ((destroyedDesc.Flags &
                 (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0) {
                descs->PurgeClearViewResource(nativeRes);
            }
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
                                             UINT64 nativeAllocationBytes, bool nativeAllocationL1,
                                             bool* outWrapped) noexcept
{
    if (outWrapped) {
        *outWrapped = false;
    }
    if (self && self->lifecycleState) {
        const HRESULT chargeHr = pc_compat::ScarlettBackingBudgetTag::AttachResource(
            native, self->vramBudget, self->vramBudget ? nativeAllocationBytes : 0ull,
            nativeAllocationL1, self->lifecycleState, &RetireNativeResourceIdentity);
        if (FAILED(chargeHr)) return chargeHr;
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
            if (xmemMetadata.mappingGeneration) {
                UINT64 generation = 0ull;
                if (!pc_compat::mapped_identity::TryGetStableMappingGeneration(generation) ||
                    *xmemMetadata.mappingGeneration != generation) return false;
            }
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
                    } else {
                        inPlaceHook.owner = inPlaceOwner;
                    }
                    bool wasWrapped = false;
                    // In-place buffers live directly in CPU-visible L0 system RAM (CUSTOM heap).
                    // Pass isDefaultHeap=false so CopyBufferRegion does not concurrently CPU-mirror
                    // over the same RAM while the GPU executes the copy.
                    const HRESULT wrapHr = WrapScarlettResource(
                        self, inPlaceRes, titleAddress, inPlaceBackingBytes,
                        iid, out, desc, /*isDefaultHeap=*/false, std::move(inPlaceHook), 0ull, false, &wasWrapped);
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
            !IsFixedStateHeapType(heap.Type)) {
            // Xbox Scarlett allows binding DEFAULT buffers as UAVs without an explicit flag.
            // Only inject when GDKX metadata does not explicitly mark the region GPU-read-only.
            native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                static_cast<UINT>(native.Flags) |
                static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        } else if (!isBuffer &&
                   isDefaultHeap &&
                   !IsFixedStateHeapType(heap.Type) &&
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
        matCtx->resourceRegistry = self->resourceRegistry;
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
        // Reserved title VAs may acquire their physical pages before first
        // use. Family discovery validates the complete mapped windows then.
        using Mapping = pc_compat::ScarlettPhysicalMappingCategory;
        const auto mapping = xmemMetadata.mappingCategory;
        spec.mayMaterializeProjectedBuffer = self->lifecycleState && self->lifecycleState->writableBufferFamilies &&
            isBuffer && isDefaultHeap &&
            (heap.Type == D3D12_HEAP_TYPE_DEFAULT || pc_compat::IsGpuOnlyNonLocalBufferHeap(heap)) &&
            initialState == D3D12_RESOURCE_STATE_COMMON && native.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS &&
            (mapping == Mapping::DynamicPhysicalPool || mapping == Mapping::AliasedPhysicalSection ||
             mapping == Mapping::StaticGraphicsSection || mapping == Mapping::ReservedOrUnmapped);
        if (spec.mayMaterializeProjectedBuffer) spec.familyFn = &MaterializeColdUmaBufferFamily;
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
    const D3D12_CLEAR_VALUE* effectiveClear = ResolveEffectiveScarlettClearValue(native, desc, clear, nativeClear);
    const D3D12_HEAP_PROPERTIES uploadFallbackHeap{
        D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    HRESULT hr = CreateCommittedWithOomFallback(
        *self->desktop.Get(), heap, initialState, uploadFallbackHeap, D3D12_RESOURCE_STATE_GENERIC_READ,
        *desc, native, effectiveClear, estBytes, self->cachedFeatures.isUma,
        self->vramBudget.get(), self->srvBacking.get(), nativeResource);
    UINT64 backingBytes = 0;
    if (SUCCEEDED(hr)) {
        NameScarlettDebugResource(nativeResource.Get(), native, L"UMA");
        backingBytes = pc_compat::ComputeScarlettBackingBytes(*self->desktop.Get(), *desc, native);
        if (hasScarlettTexLayout && static_cast<UINT64>(scarlettTexLayout.totalSizeBytes) > backingBytes) {
            backingBytes = static_cast<UINT64>(scarlettTexLayout.totalSizeBytes);
        }
        const UINT64 actualBytes = ComputeActualCommittedBytes(*self->desktop.Get(), *nativeResource.Get(), estBytes);
        D3D12_HEAP_PROPERTIES actualHeap = heap;
        static_cast<void>(nativeResource->GetHeapProperties(&actualHeap, nullptr));
        if (native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            !IsFixedStateHeapType(actualHeap.Type)) {
            MarkScarlettClearResource(nativeResource.Get());
        }
        pc_compat::ScarlettResourceDestroyHook destroyHook{};
        if (self->lifecycleState) {
            destroyHook = pc_compat::ScarlettResourceDestroyHook{&OnScarlettResourceDestroyed, self->lifecycleState, nullptr};
        }
        hr = WrapScarlettResource(self, nativeResource.Get(), titleAddress, backingBytes,
                                  iid, out, desc, isDefaultHeap, std::move(destroyHook), actualBytes, IsLocalL1Heap(actualHeap));
        if (SUCCEEDED(hr) && titleAddress != nullptr && native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            (isRtOrDs || (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u)) {
            InvalidateUmaTextureCacheForVa(self, reinterpret_cast<UINT64>(titleAddress), (std::max)(backingBytes, estBytes));
        }
        if (SUCCEEDED(hr)) {
            UploadInitialUmaCpuContents(
                self->desktop.Get(), self->srvBacking.get(), self->resourceRegistry, self->umaUploader,
                *nativeResource.Get(), native, *desc, titleAddress,
                isDefaultHeap, hasScarlettTexLayout, scarlettTexLayout.totalSizeBytes, backingBytes);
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
                                &OnScarlettResourceDestroyed, self->lifecycleState, nullptr};
                        }
                        void* wrapped = nullptr;
                        if (SUCCEEDED(WrapScarlettResource(self, nativeRes.Get(), nullptr, backingBytes,
                                                           iid, &wrapped, desc, true,
                                                           std::move(destroyHook), accountedBytes, placedInL1))) {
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
                    &OnScarlettResourceDestroyed, self->lifecycleState, nullptr};
            }
            finalStatus = WrapScarlettResource(self, resource.Get(), titleMemory, info.SizeInBytes,
                                               iid, out, desc, true, std::move(destroyHook), info.SizeInBytes, true);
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
            if (typeless == DXGI_FORMAT_UNKNOWN && pc_compat::IsBlockCompressedDxgiFormat(desc->Format)) {
                typeless = pc_compat::GetDxgiTypelessFamily(desc->Format);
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
                CopyDeferredUmaTexFields(d, res.deferredUmaTex);
                if (SUCCEEDED(self->srvBacking->MaterializeDeferredUmaTextureAndUpload(d, matRes)) &&
                    matRes &&
                    self->srvBacking->BuildSrvDescForDeferredUmaTexture(d, matRes.Get(), matDesc)) {
                    hr = self->descriptors->CreateShaderResourceView(
                        matRes.Get(), &matDesc, {destination});
                }
            }
        } else if (res.skipReconcileForTrustedBuffer) {
            // The decoder may bind an offset-zero shadow. Its descriptor needs
            // the original stride and source range even on an immediate write.
            hr = self->descriptors->WriteDecodedBufferView(res, {destination});
        } else {
            hr = self->descriptors->CreateShaderResourceView(
                res.resource.Get(), res.useDefaultDesc ? nullptr : &res.srvDesc, {destination});
        }
    } else if (res.projectionToken != 0ull) {
        hr = self->descriptors->WriteDecodedBufferView(res, {destination});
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
    if (!ReadDescriptorInputsSeh(rawRes, rawResRead, rawView, rawViewRead, resourceInfo, viewInfo,
            static_cast<uint8_t>(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC)), true) ||
        rawResRead < 24u || rawViewRead < 32u) {
        NoteSrvSlotInvalidated(destination);
        self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        return;
    }
    bool wasDeduplicated = false;
    const HRESULT stageHr = self->descriptors->StagePendingRawWrite(
        destination, false, rawRes, rawResRead, rawView, rawViewRead, nullptr, &wasDeduplicated);
    if (SUCCEEDED(stageHr)) { if (wasDeduplicated) CountSrvWriteDedupHit(); return; }
    if (stageHr == E_INVALIDARG || stageHr == E_ACCESSDENIED) return;
    WriteRawDescriptorImmediateFallback(self, false, rawRes, rawResRead, rawView, rawViewRead, destination);
}

void STDMETHODCALLTYPE ScarlettDevice::WriteUnorderedAccessViewX(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination)
{
    if (!self || !self->descriptors) return;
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
    uint8_t rawResRead = 0u, rawViewRead = 0u;
    if (!ReadDescriptorInputsSeh(rawRes, rawResRead, rawView, rawViewRead, resourceInfo, viewInfo,
            static_cast<uint8_t>(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC)), false) ||
        rawResRead < 24u || rawViewRead < sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC)) {
        NoteSrvSlotInvalidated(destination);
        self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        return;
    }
    bool wasDeduplicated = false;
    const HRESULT stageHr = self->descriptors->StagePendingRawWrite(
        destination, true, rawRes, rawResRead, rawView, rawViewRead, nullptr, &wasDeduplicated);
    if (SUCCEEDED(stageHr)) { if (wasDeduplicated) CountSrvWriteDedupHit(); return; }
    if (stageHr == E_INVALIDARG || stageHr == E_ACCESSDENIED) return;
    WriteRawDescriptorImmediateFallback(self, true, rawRes, rawResRead, rawView, rawViewRead, destination);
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

void ReleaseDeviceResourcePoolsForDevice(ID3D12Device* desktopDevice) noexcept
{
    pc_compat::memory::ResourceAliasManager::Instance().ReleaseForDevice(desktopDevice);
}

} // namespace pc_compat::d3d12_internal
