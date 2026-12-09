#include "device_internal.h"
#include "device_resource_pools_cleanup.h"
#include "../translated_gfx/translated_gfx_internal.h"
#include "../uma/uma_buffer_refresh.h"
#include "../uma/uma_native_root_cbv.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../scarlett_resource_bridge.h"
#include "../../scarlett_sha256.h"
#include "../../srv_backing/srv_backing_uma_texture.h"
#include "../../srv_backing/srv_backing_upload.h"
#include "../../hwrt/scarlett_hwrt.h"
#include "../../translated/menu_pso_prewarm.h"
#include "../../translated/translated_depth_plane_blit.h"
#include "../../translated/translated_root_signature_cache.h"

#include <condition_variable>
#include <cstdio>
#include <filesystem>

namespace pc_compat::d3d12_internal {

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;
void NoteSrvSlotInvalidatedShared(SIZE_T destination) noexcept;
void UnregisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept;

namespace cmdlist3d::uma_internal {
void ReleaseCmdListStagingPoolsForDevice(ID3D12Device* device) noexcept;
} // namespace cmdlist3d::uma_internal

namespace device_detail {

namespace {

// {5B47C9D1-82A4-4E6F-B931-6F8E2C1A4D73}
constexpr GUID kDeviceFastRootSigSentinelGuid = {
    0x5b47c9d1u, 0x82a4u, 0x4e6fu,
    {0xb9u, 0x31u, 0x6fu, 0x8eu, 0x2cu, 0x1au, 0x4du, 0x73u}};

class DeviceFastRootSigSentinel final
    : public pc_compat::srv_backing::PrivateDataIUnknownBase<DeviceFastRootSigSentinel> {
public:
    DeviceFastRootSigSentinel(
        std::weak_ptr<DeviceFastState> state,
        const void* rawPtr,
        const void* canonicalPtr) noexcept
        : state_(std::move(state)), rawPtr_(rawPtr), canonicalPtr_(canonicalPtr)
    {
    }

private:
    friend class pc_compat::srv_backing::PrivateDataIUnknownBase<DeviceFastRootSigSentinel>;
    ~DeviceFastRootSigSentinel() noexcept
    {
        if (auto state = state_.lock()) state->OnRootSignatureDestroyed(rawPtr_, canonicalPtr_);
    }

    std::weak_ptr<DeviceFastState> state_;
    const void* rawPtr_ = nullptr;
    const void* canonicalPtr_ = nullptr;
};

struct DeviceFastStateRegistry {
    std::atomic<const ScarlettDevice*> primaryDevice{nullptr};
    std::atomic<DeviceFastState*> primaryState{nullptr};
    mutable std::shared_mutex mutex;
    std::unordered_map<const ScarlettDevice*, std::shared_ptr<DeviceFastState>> states;
};

DeviceFastStateRegistry& GetDeviceFastStateRegistry() noexcept
{
    static DeviceFastStateRegistry* s_reg = new DeviceFastStateRegistry();
    return *s_reg;
}

struct NativeDeviceCacheRegistry {
    struct Entry {
        ComPtr<ID3D12Device> device;
        std::shared_ptr<NativeDevicePsoState> psoState;
        size_t owners = 0u;
        DWORD retiringThread = 0u;
    };

    std::mutex mutex;
    std::condition_variable retired;
    std::unordered_map<IUnknown*, Entry> entries;
};

NativeDeviceCacheRegistry& GetNativeDeviceCacheRegistry()
{
    static auto* registry = new NativeDeviceCacheRegistry();
    return *registry;
}

void ReleaseNativeDeviceCaches(ID3D12Device* device) noexcept
{
    UnregisterPrimaryDesktopDeviceForCrashForensics(device);
    pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().ClearForDevice(device);
    ReleaseDeviceResourcePoolsForDevice(device);
    pc_compat::srv_backing::UmaUploadRecyclePool::Instance().ReleaseForDevice(device);
    translated_gfx_detail::ReleaseTranslatedIndirectCachesForDevice(device);
    cmdlist3d::uma_internal::ReleaseCmdListStagingPoolsForDevice(device);
    pc_compat::srv_backing::PlacedUmaTextureHeapPool::Instance().ReleaseForDevice(device);
    InvalidateNativeRootCbvBlocksForDevice(device);
    pc_compat::ScarlettDepthPlaneBlitPass::ReleaseForDevice(device);
    pc_compat::translated_shader_cache::ReleaseDeviceTranslationCaches(device);
    pc_compat::hwrt::ReleaseHwRtResourcesForDevice(device);
    ForgetUmaBufferPrologueDevice(device);
}

using pc_compat::view_reconcile_detail::ResolveConcreteViewSliceCount;
using pc_compat::IsMultiPlaneDxgiFormat;

inline bool TryGetResourceDescWithoutMaterializing(
    const ScarlettDevice* self,
    ID3D12Resource* resource,
    D3D12_RESOURCE_DESC& outDesc) noexcept
{
    outDesc = {};
    if (!resource) {
        return false;
    }
    ID3D12Resource* unwrapped = resource;
    auto* const sr = pc_compat::ScarlettResource::TryFromResource(resource);
    if (sr) {
        if (!sr->IsMaterialized()) {
            outDesc = sr->PlannedNativeDesc();
            return true;
        }
        unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
        if (!unwrapped) {
            return false;
        }
    }
    if (self && self->resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (self->resourceRegistry->TryPeekByNativeMetadata(unwrapped, meta)) {
            outDesc = meta.desc;
            return true;
        }
    }
    if (sr) {
        // Materialized non-registry ScarlettResource (e.g. CreateCommittedResource with titleAddr==0)
        // already caches native->GetDesc() in PlannedNativeDesc(); avoid COM virtual GetDesc().
        outDesc = sr->PlannedNativeDesc();
        return true;
    }
    outDesc = unwrapped->GetDesc();
    return true;
}

inline void ClampMipSlice(UINT& mipSlice, UINT mips) noexcept
{
    if (mipSlice >= mips) mipSlice = mips - 1u;
}

inline void ClampArraySliceRange(UINT& first, UINT& count, UINT total) noexcept
{
    if (first >= total) first = total - 1u;
    count = ResolveConcreteViewSliceCount(first, count, total);
}

inline void ClampPlaneSlice(UINT& planeSlice, DXGI_FORMAT fmt) noexcept
{
    planeSlice = (IsMultiPlaneDxgiFormat(fmt) && planeSlice <= 1u) ? planeSlice : 0u;
}

inline void Clamp3dSliceRange(UINT& mipSlice, UINT& firstW, UINT& wSize, UINT mips, UINT depth) noexcept
{
    ClampMipSlice(mipSlice, mips);
    const UINT mipDepth = (std::max)(1u, depth >> mipSlice);
    ClampArraySliceRange(firstW, wSize, mipDepth);
}

inline void ClampSrvDescToResource(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        return;
    }
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    const auto clampMipAndLod = [&](UINT& mostDetailed, UINT& mipLevels, float& minLod) noexcept {
        ClampMipSlice(mostDetailed, mips);
        const UINT rem = mips - mostDetailed;
        if (mipLevels == 0u || (mipLevels != UINT_MAX && mipLevels > rem)) mipLevels = rem;
        if (!std::isfinite(minLod) || minLod < 0.0f) minLod = 0.0f;
    };
    switch (desc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        clampMipAndLod(desc.Texture1D.MostDetailedMip, desc.Texture1D.MipLevels, desc.Texture1D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        clampMipAndLod(desc.Texture1DArray.MostDetailedMip, desc.Texture1DArray.MipLevels, desc.Texture1DArray.ResourceMinLODClamp);
        ClampArraySliceRange(desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        clampMipAndLod(desc.Texture2D.MostDetailedMip, desc.Texture2D.MipLevels, desc.Texture2D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        clampMipAndLod(desc.Texture2DArray.MostDetailedMip, desc.Texture2DArray.MipLevels, desc.Texture2DArray.ResourceMinLODClamp);
        ClampArraySliceRange(desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        ClampArraySliceRange(desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        clampMipAndLod(desc.Texture3D.MostDetailedMip, desc.Texture3D.MipLevels, desc.Texture3D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        clampMipAndLod(desc.TextureCube.MostDetailedMip, desc.TextureCube.MipLevels, desc.TextureCube.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        clampMipAndLod(desc.TextureCubeArray.MostDetailedMip, desc.TextureCubeArray.MipLevels, desc.TextureCubeArray.ResourceMinLODClamp);
        if (desc.TextureCubeArray.First2DArrayFace >= slices) {
            desc.TextureCubeArray.First2DArrayFace = 0u;
        }
        if (const UINT maxCubes = (slices - desc.TextureCubeArray.First2DArrayFace) / 6u; maxCubes > 0u) {
            if (desc.TextureCubeArray.NumCubes == 0u ||
                desc.TextureCubeArray.NumCubes == UINT_MAX ||
                desc.TextureCubeArray.NumCubes > maxCubes) {
                desc.TextureCubeArray.NumCubes = maxCubes;
            }
        }
        break;
    default:
        break;
    }
}

inline void ClampUavDescToResourceLocal(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_UNORDERED_ACCESS_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) return;
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:      ClampMipSlice(desc.Texture1D.MipSlice, mips); break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: ClampMipSlice(desc.Texture1DArray.MipSlice, mips); ClampArraySliceRange(desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices); break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:      ClampMipSlice(desc.Texture2D.MipSlice, mips); ClampPlaneSlice(desc.Texture2D.PlaneSlice, rdesc.Format); break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: ClampMipSlice(desc.Texture2DArray.MipSlice, mips); ClampArraySliceRange(desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices); ClampPlaneSlice(desc.Texture2DArray.PlaneSlice, rdesc.Format); break;
    case D3D12_UAV_DIMENSION_TEXTURE3D:      Clamp3dSliceRange(desc.Texture3D.MipSlice, desc.Texture3D.FirstWSlice, desc.Texture3D.WSize, mips, slices); break;
    default: break;
    }
}

inline void ClampRtvDescToResourceLocal(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_RENDER_TARGET_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_RTV_DIMENSION_BUFFER) return;
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D:        ClampMipSlice(desc.Texture1D.MipSlice, mips); break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:   ClampMipSlice(desc.Texture1DArray.MipSlice, mips); ClampArraySliceRange(desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices); break;
    case D3D12_RTV_DIMENSION_TEXTURE2D:        ClampMipSlice(desc.Texture2D.MipSlice, mips); ClampPlaneSlice(desc.Texture2D.PlaneSlice, rdesc.Format); break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:   ClampMipSlice(desc.Texture2DArray.MipSlice, mips); ClampArraySliceRange(desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices); ClampPlaneSlice(desc.Texture2DArray.PlaneSlice, rdesc.Format); break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY: ClampArraySliceRange(desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices); break;
    case D3D12_RTV_DIMENSION_TEXTURE3D:        Clamp3dSliceRange(desc.Texture3D.MipSlice, desc.Texture3D.FirstWSlice, desc.Texture3D.WSize, mips, slices); break;
    default: break;
    }
}

inline void ClampDsvDescToResourceLocal(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_DEPTH_STENCIL_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return;
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D:        ClampMipSlice(desc.Texture1D.MipSlice, mips); break;
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:   ClampMipSlice(desc.Texture1DArray.MipSlice, mips); ClampArraySliceRange(desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices); break;
    case D3D12_DSV_DIMENSION_TEXTURE2D:        ClampMipSlice(desc.Texture2D.MipSlice, mips); break;
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:   ClampMipSlice(desc.Texture2DArray.MipSlice, mips); ClampArraySliceRange(desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices); break;
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY: ClampArraySliceRange(desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices); break;
    default: break;
    }
}

template <typename ProbeFn>
inline bool QueryCachedTriStateBool(std::atomic<uint8_t>& slot, ID3D12Device* desktop, ProbeFn&& probe) noexcept
{
    const uint8_t state = slot.load(std::memory_order_acquire);
    if (state != 0u) return state == 2u;
    if (!desktop) return false;
    const bool supported = probe(desktop);
    slot.store(supported ? 2u : 1u, std::memory_order_release);
    return supported;
}

template <typename DescT, typename ClampFn, typename DesktopCreateFn, typename BridgeCreateFn>
inline void CreateAttachmentViewSafeImpl(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const DescT* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest,
    ScarlettFormatUse formatUse,
    const char* kindTag,
    ClampFn&& clampFn,
    DesktopCreateFn&& desktopCreateFn,
    BridgeCreateFn&& bridgeCreateFn) noexcept
{
    if (!self) return;
    if (!self->descriptors) {
        desktopCreateFn(pc_compat::ScarlettResource::Unwrap(resource), desc, dest);
        return;
    }
    DescT translated{};
    const DescT* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        translated.Format = TranslateScarlettFormatToDesktop(translated.Format, formatUse);
        D3D12_RESOURCE_DESC rdesc{};
        if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc)) {
            clampFn(rdesc, translated);
        }
        effectiveDesc = &translated;
    }
    const HRESULT hr = bridgeCreateFn(resource, effectiveDesc, dest);
    if (FAILED(hr) || Enabled(L"PC_COMPAT_D3D12_TRACE_ATTACHMENT_WRITES")) {
        DescT snapshot{};
        const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
        pc_compat::Trace("[pc_compat] Scarlett attachment write kind=%s title=0x%llX resource=%p "
                         "desc=%p descReadable=%u viewFormat=%u viewDimension=%u hr=0x%08lX",
                         kindTag, static_cast<unsigned long long>(dest.ptr), resource, desc,
                         readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                         static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr));
    }
}

} // namespace

std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory>
DeviceFastState::EnsureTranslatedPageDirectory(ScarlettDevice* self) noexcept
{
    if (!self || !self->desktop) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(translatedPageDirectoryMutex);
    if (!translatedPageDirectoryAttempted) {
        translatedPageDirectoryAttempted = true;
        try {
            auto dir = std::make_shared<pc_compat::ScarlettTranslatedPageDirectory>();
            // Defer the 16 MiB GPU page directory and fault buffer allocations
            // until the first active slot-memory consumer binds a heap or BVH build.
            const HRESULT hr = dir->ConfigureLazy(
                self->desktop.Get(),
                self->resourceRegistry,
                self->addressRanges,
                &pc_compat::ScarlettWriteWatchJournal::SharedInstance());
            if (SUCCEEDED(hr)) {
                dir->MarkRuntimeWiringReady();
                if (self->lifecycleState) {
                    self->lifecycleState->translatedPageDirectory = dir;
                }
                pc_compat::ScarlettTranslatedPageDirectory::SetPrimaryInstance(dir);
                translatedPageDirectory = std::move(dir);
            }
        } catch (...) {
            translatedPageDirectory.reset();
        }
    }
    return translatedPageDirectory;
}

bool DeviceFastState::IsTranslatedSlotMemoryReadyForPsoGate(ScarlettDevice* self) noexcept
{
    auto dir = EnsureTranslatedPageDirectory(self);
    return dir != nullptr && dir->CanEnableSlotMemoryPsoCreation();
}

bool DeviceFastState::QueryDepthBoundsTestSupportedCached(ID3D12Device* desktop) noexcept
{
    return QueryCachedTriStateBool(depthBoundsTestSupport, desktop, [](ID3D12Device* dev) noexcept {
        D3D12_FEATURE_DATA_D3D12_OPTIONS2 opt2{};
        return SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &opt2, sizeof(opt2))) &&
               opt2.DepthBoundsTestSupported != FALSE;
    });
}

bool DeviceFastState::QueryIndependentStencilMasksSupportedCached(ID3D12Device* desktop) noexcept
{
    return QueryCachedTriStateBool(independentStencilMaskSupport, desktop, [](ID3D12Device* dev) noexcept {
        return translated_gfx::SupportsIndependentStencilMasks(dev);
    });
}

bool DeviceFastState::QueryMeshShaderSupportedCached(ID3D12Device* desktop) noexcept
{
    return QueryCachedTriStateBool(meshShaderSupport, desktop, [](ID3D12Device* dev) noexcept {
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 opt7{};
        return SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof(opt7))) &&
               opt7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
    });
}

std::shared_ptr<pc_compat::translated_shader_cache::AsyncPsoCompiler> NativeDevicePsoState::EnsureTranslatedCompiler(
    ID3D12Device* desktop,
    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary>* outLib) noexcept
{
    if (outLib) {
        outLib->reset();
    }
    if (!desktop) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(translatedCompilerMutex);
    if (!translatedCompilerInitAttempted) {
        translatedCompilerInitAttempted = true;
        try {
            std::filesystem::path cacheDir;
            wchar_t envBuf[32768]{};
            const DWORD envLen = GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_PSO_CACHE_DIR", envBuf, static_cast<DWORD>(std::size(envBuf)));
            if (envLen > 0u && envLen < std::size(envBuf)) {
                cacheDir = std::filesystem::path(envBuf);
            }
            // A launcher chooses the disk destination. An empty directory
            // retains the native pipeline library and async compiler in memory.
            auto lib = std::make_shared<pc_compat::translated_shader_cache::TranslatedPipelineLibrary>(
                desktop, cacheDir);
            if (SUCCEEDED(lib->Status())) {
                translatedLib = std::move(lib);
                asyncPsoCompiler = std::make_shared<pc_compat::translated_shader_cache::AsyncPsoCompiler>(
                    translatedLib, 0u);
                translatedCompilerDevice = desktop;
                pc_compat::translated_shader_cache::RegisterPrimaryPsoTelemetry(
                    translatedLib, asyncPsoCompiler);
                auto& pack = pc_compat::translated_shader_cache::PackCache::DefaultInstance();
                const bool warmLib = translatedLib->IsWarmLibrary();
                auto menuOpts = pc_compat::translated_shader_cache::ResolveMenuPrewarmOptionsFromEnv(warmLib);
                menuOpts.expectComputeFeeder = pack.IsLoaded() &&
                    pc_compat::translated_shader_cache::PrewarmComputePsoEnabled();
                menuOpts.expectGraphicsFeeder = pack.IsLoaded() && (lazyGfxMaterializer != nullptr);
                std::weak_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> weakLib =
                    translatedLib;
                std::weak_ptr<pc_compat::translated_gfx::LazyGraphicsPsoMaterializer> weakGfxMat =
                    lazyGfxMaterializer;
                const bool menuPrewarmArmed =
                    pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global().Arm(
                        this,
                        menuOpts,
                        asyncPsoCompiler,
                        []() noexcept -> pc_compat::translated_shader_cache::MenuPrewarmRawProgress {
                            const auto cs = pc_compat::translated_shader_cache::SnapshotComputePrewarmProgress();
                            const auto gfx = pc_compat::translated_gfx::SnapshotGraphicsPrewarmProgress();
                            pc_compat::translated_shader_cache::MenuPrewarmRawProgress out{};
                            out.computeQueued = cs.queued;
                            out.computeOutstanding = cs.outstanding;
                            out.computeReady = cs.ready;
                            out.computeFailed = cs.failed;
                            out.computeCancelled = cs.cancelled;
                            out.computeCached = cs.cached;
                            out.computeCompiled = cs.compiled;
                            out.graphicsQueued = gfx.queued;
                            out.graphicsOutstanding = gfx.outstanding;
                            out.graphicsReady = gfx.ready;
                            out.graphicsFailed = gfx.failed;
                            out.graphicsCancelled = gfx.cancelled;
                            out.graphicsStale = gfx.stale;
                            out.graphicsCached = gfx.cached;
                            out.graphicsCompiled = gfx.compiled;
                            return out;
                        },
                        [weakLib, weakGfxMat](
                            pc_compat::translated_shader_cache::MenuPrewarmReleaseReason reason,
                            uint64_t compiledCount) noexcept {
                            if (auto libRef = weakLib.lock()) {
                                if (compiledCount > 0ull ||
                                    reason == pc_compat::translated_shader_cache::MenuPrewarmReleaseReason::Drained) {
                                    (void)libRef->SaveIfDirty(/*force=*/true);
                                }
                                libRef->TrimIdleState(/*force=*/true);
                            }
                            if (auto matRef = weakGfxMat.lock()) {
                                matRef->TrimIdleTemplateCache(
                                    pc_compat::translated_shader_cache::CurrentPsoLruClockMs(),
                                    /*force=*/true);
                            }
                        });
                const bool sweepAllCompute = menuPrewarmArmed &&
                    pc_compat::translated_shader_cache::ShouldSweepAllComputePackEntries(warmLib);
                if (pack.IsLoaded()) {
                    uint32_t computeRejectMask =
                        pc_compat::translated_shader_cache::kRejectFeatureMaskWithMemory &
                        ~pc_compat::translated_shader_cache::kFeatHalfViews;
                    if (pc_compat::translated_shader_cache::RootIndexedViewsOptInEnabledByEnv()) {
                        computeRejectMask &= ~pc_compat::translated_shader_cache::kFeatRootIndexedViews;
                    }
                    pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global()
                        .StartKnownComputePrewarm(
                            desktop, pack, translatedLib, asyncPsoCompiler, computeRejectMask,
                            [this]() noexcept {
                                pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global()
                                    .NotifyFeederFinished(this, /*isGraphics=*/false);
                            },
                            sweepAllCompute);
                }
                if (lazyGfxMaterializer) {
                    lazyGfxMaterializer->StartKnownPrewarm(
                        desktop, pack, translatedLib, asyncPsoCompiler,
                        /*blobWarmMode=*/menuPrewarmArmed,
                        [this]() noexcept {
                            pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global()
                                .NotifyFeederFinished(this, /*isGraphics=*/true);
                        });
                }
                const auto poolTel = asyncPsoCompiler->WorkerPoolTelemetry();
                pc_compat::Trace(
                    "[pc_compat][translated-psolib] ready path=%ls blobBytes=%llu warm=%u "
                    "shards=%u workers(cache=%u cold=%u screen=%u) slowThrottle=%u menuPrewarm=%u",
                    translatedLib->Path().c_str(),
                    static_cast<unsigned long long>(translatedLib->Telemetry().blobBytes),
                    translatedLib->IsWarmLibrary() ? 1u : 0u,
                    translatedLib->LibraryShardCount(),
                    poolTel.cacheLoadWorkers,
                    poolTel.coldCompileWorkers,
                    poolTel.screenWorkers,
                    poolTel.slowThrottleActive ? 1u : 0u,
                    menuPrewarmArmed ? 1u : 0u);
            }
        } catch (...) {
            asyncPsoCompiler.reset();
            translatedLib.reset();
            translatedCompilerDevice = nullptr;
        }
    }
    if (outLib && translatedLib) {
        *outLib = translatedLib;
    }
    return asyncPsoCompiler;
}

std::shared_ptr<pc_compat::ScarlettIndirectClampPass> DeviceFastState::EnsureIndirectClampPass(ID3D12Device* desktop) noexcept
{
    if (!desktop) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(indirectClampMutex);
    if (!indirectClampPass) {
        indirectClampPass = translated_gfx_detail::AcquireDeviceIndirectClampPass(desktop);
    }
    return indirectClampPass;
}


bool DeviceFastState::QueryMsaaSampleCountCached(
    ID3D12Device* desktop,
    DXGI_FORMAT fmt,
    UINT sampleCount) noexcept
{
    if (!desktop || fmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    if (sampleCount <= 1u) {
        return true;
    }
    auto queryDirect = [&](UINT count) noexcept -> bool {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{};
        levels.Format = fmt;
        levels.SampleCount = count;
        return SUCCEEDED(desktop->CheckFeatureSupport(
                   D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels))) &&
               levels.NumQualityLevels > 0u;
    };
    const UINT idx = static_cast<UINT>(fmt);
    if (idx >= kFormatCacheSize) {
        return queryDirect(sampleCount);
    }
    constexpr uint8_t kValid = 1u << 0u;
    constexpr uint8_t k2x = 1u << 1u;
    constexpr uint8_t k4x = 1u << 2u;
    constexpr uint8_t k8x = 1u << 3u;
    constexpr uint8_t k16x = 1u << 4u;
    uint8_t bits = msaaSupportBits[idx].load(std::memory_order_acquire);
    if ((bits & kValid) == 0u) {
        uint32_t computed = kValid;
        if (queryDirect(2u)) computed |= k2x;
        if (queryDirect(4u)) computed |= k4x;
        if (queryDirect(8u)) computed |= k8x;
        if (queryDirect(16u)) computed |= k16x;
        const uint8_t packed = static_cast<uint8_t>(computed);
        msaaSupportBits[idx].store(packed, std::memory_order_release);
        bits = packed;
    }
    switch (sampleCount) {
    case 2u: return (bits & k2x) != 0u;
    case 4u: return (bits & k4x) != 0u;
    case 8u: return (bits & k8x) != 0u;
    case 16u: return (bits & k16x) != 0u;
    default: return queryDirect(sampleCount);
    }
}

void DeviceFastState::OnRootSignatureDestroyed(const void* rawPtr, const void* canonicalPtr) noexcept
{
    std::unique_lock<std::shared_mutex> lock(rootSigMutex);
    if (rawPtr) {
        rootSigCache.erase(rawPtr);
    }
    if (canonicalPtr && canonicalPtr != rawPtr) {
        rootSigCache.erase(canonicalPtr);
    }
}

void DeviceFastState::EnsureDetilePsoWarmupStarted(ID3D12Device* desktop) noexcept
{
    if (!desktop || !pc_compat::Rdna2DetileCs::IsEnvEnabled()) {
        return;
    }
    if (detileWarmupTriggered.load(std::memory_order_acquire)) {
        return;
    }
    if (!detileWarmupTriggered.exchange(true, std::memory_order_acq_rel)) {
        (void)detilePsoWarmup.Start(desktop);
    }
}

std::shared_ptr<void> DeviceFastState::AllocateCpuStagingMirror(
    size_t bytes, bool trackCpuWrites) noexcept
{
    if (bytes == 0u || bytes > kMaxSingleCpuMirrorBytes) {
        return {};
    }
    auto owner = weak_from_this().lock();
    if (!owner) {
        return {};
    }
    {
        std::lock_guard<std::mutex> lock(cpuMirrorMutex);
        if (cpuMirrorTotalBytes > kMaxTotalCpuMirrorBytes - bytes) {
            return {};
        }
        cpuMirrorTotalBytes += bytes;
    }
    // A recording that keeps a title heap alive also keeps its mirror alive.
    // Device cache shutdown must never reclaim the heap's published CPU address.
    auto release = [owner = std::move(owner), bytes](void* ptr) noexcept {
        if (ptr) {
            VirtualFree(ptr, 0u, MEM_RELEASE);
        }
        std::lock_guard<std::mutex> lock(owner->cpuMirrorMutex);
        owner->cpuMirrorTotalBytes -= bytes;
    };
    // Title code can write shader-visible mirror tokens directly. WriteWatch
    // lets queue submission consume those edits.
    DWORD allocationType = MEM_COMMIT | MEM_RESERVE;
    if (trackCpuWrites) allocationType |= MEM_WRITE_WATCH;
    void* mem = VirtualAlloc(nullptr, bytes, allocationType, PAGE_READWRITE);
    if (!mem) {
        release(nullptr);
        return {};
    }
    try {
        return std::shared_ptr<void>(mem, std::move(release));
    } catch (...) {
        // shared_ptr invokes release if creating its control block fails.
        return {};
    }
}

NativeDevicePsoState::~NativeDevicePsoState()
{
    Shutdown();
}

void NativeDevicePsoState::UnregisterGraphicsIdleTrimHook(const void* tag) noexcept
{
    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> library;
    {
        const std::lock_guard lock(translatedCompilerMutex);
        library = translatedLib;
    }
    if (library) {
        library->UnregisterIdleTrimHook(tag);
    }
}

void NativeDevicePsoState::Shutdown() noexcept
{
    std::shared_ptr<pc_compat::translated_shader_cache::AsyncPsoCompiler> compilerToStop;
    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> libToSave;
    ID3D12Device* compilerDeviceToStop = nullptr;
    {
        std::lock_guard<std::mutex> lock(translatedCompilerMutex);
        compilerToStop = std::move(asyncPsoCompiler);
        libToSave = std::move(translatedLib);
        compilerDeviceToStop = translatedCompilerDevice;
        translatedCompilerDevice = nullptr;
    }
    if (!compilerToStop && !libToSave) {
        return;
    }
    if (compilerDeviceToStop) {
        pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global()
            .Disarm(this);
        pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global()
            .StopKnownComputePrewarm(compilerDeviceToStop);
    }
    if (lazyGfxMaterializer) lazyGfxMaterializer->StopKnownPrewarm();
    const HRESULT saveHr = compilerToStop ? compilerToStop->Shutdown()
        : (libToSave ? libToSave->SaveIfDirty(true) : S_FALSE);
    if (FAILED(saveHr)) {
        pc_compat::Trace("[pc_compat][translated-psolib] shutdown save failed hr=0x%08lX pendingStoreFailures=%llu",
            static_cast<unsigned long>(saveHr),
            static_cast<unsigned long long>(libToSave ? libToSave->Telemetry().pendingStoreFailureCount : 0u));
    }
    pc_compat::translated_shader_cache::ClearPrimaryPsoTelemetryIf(libToSave, compilerToStop);
    if (lazyGfxMaterializer) {
        lazyGfxMaterializer->ClearTemplateCache();
    }
}

void DeviceFastState::Shutdown() noexcept
{
    detilePsoWarmup.Shutdown();
    {
        std::unique_lock<std::shared_mutex> lock(rootSigMutex);
        rootSigCache.clear();
    }
    {
        std::lock_guard<std::mutex> lock(indirectClampMutex);
        indirectClampPass.reset();
    }
    std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory> pageDirToStop;
    {
        std::lock_guard<std::mutex> lock(translatedPageDirectoryMutex);
        pageDirToStop = std::move(translatedPageDirectory);
        translatedPageDirectoryAttempted = false;
    }
    if (pageDirToStop) {
        pc_compat::ScarlettTranslatedPageDirectory::ClearPrimaryInstanceIf(pageDirToStop);
        pageDirToStop->Shutdown();
    }
}

NativeDeviceCacheLease::NativeDeviceCacheLease(NativeDeviceCacheLease&& other) noexcept
    : identity_(std::exchange(other.identity_, nullptr))
{
}

NativeDeviceCacheLease::~NativeDeviceCacheLease()
{
    Reset();
}

HRESULT NativeDeviceCacheLease::Acquire(ComPtr<ID3D12Device>& device) noexcept
try
{
    if (!device || identity_) {
        return E_INVALIDARG;
    }
    ComPtr<IUnknown> identity;
    const HRESULT hr = device.As(&identity);
    if (FAILED(hr)) {
        return hr;
    }

    auto deviceRef = device;
    ID3D12Device* sharedDevice = nullptr;
    auto& registry = GetNativeDeviceCacheRegistry();
    {
        std::unique_lock lock(registry.mutex);
        for (;;) {
            auto [it, inserted] = registry.entries.try_emplace(identity.Get());
            auto& entry = it->second;
            if (inserted) {
                entry.device = std::move(deviceRef);
            }
            if (entry.retiringThread == 0u) {
                ++entry.owners;
                sharedDevice = entry.device.Get();
                identity_ = identity.Get();
                break;
            }
            // A cache destructor can reenter on this thread. It cannot
            // wait on its own teardown or publish into the retiring session.
            if (entry.retiringThread == ::GetCurrentThreadId()) {
                return HRESULT_FROM_WIN32(ERROR_BUSY);
            }
            registry.retired.wait(lock);
        }
    }
    // Existing caches use the raw ID3D12Device interface address as their key.
    // The registered lease keeps this pointer live after unlocking the registry.
    if (device.Get() != sharedDevice) {
        device = sharedDevice;
    }
    return S_OK;
}
catch (const std::bad_alloc&)
{
    return E_OUTOFMEMORY;
}

std::shared_ptr<NativeDevicePsoState> NativeDeviceCacheLease::GetPsoState() const
{
    if (!identity_) {
        return std::make_shared<NativeDevicePsoState>();
    }
    auto& registry = GetNativeDeviceCacheRegistry();
    const std::lock_guard lock(registry.mutex);
    auto& state = registry.entries.at(identity_).psoState;
    if (!state) {
        state = std::make_shared<NativeDevicePsoState>();
    }
    return state;
}

void NativeDeviceCacheLease::Reset() noexcept
{
    IUnknown* const identity = std::exchange(identity_, nullptr);
    if (!identity) {
        return;
    }
    auto& registry = GetNativeDeviceCacheRegistry();
    ComPtr<ID3D12Device> device;
    std::shared_ptr<NativeDevicePsoState> psoState;
    {
        std::lock_guard lock(registry.mutex);
        auto& entry = registry.entries.at(identity);
        if (--entry.owners != 0u) {
            return;
        }
        entry.retiringThread = ::GetCurrentThreadId();
        device = std::move(entry.device);
        psoState = std::move(entry.psoState);
    }
    // Teardown can release COM objects and join workers. Keep only the retiring
    // identity in the registry so same-device creation waits outside teardown.
    if (psoState) {
        psoState->Shutdown();
    }
    ReleaseNativeDeviceCaches(device.Get());
    {
        std::lock_guard lock(registry.mutex);
        registry.entries.erase(identity);
    }
    registry.retired.notify_all();
}

// Caller must hold a live reference to self (true for all COM device methods).
std::shared_ptr<DeviceFastState> GetOrCreateDeviceFastStateShared(const ScarlettDevice* self) noexcept
{
    if (!self) {
        return nullptr;
    }
    auto& reg = GetDeviceFastStateRegistry();
    {
        std::shared_lock<std::shared_mutex> lock(reg.mutex);
        const auto it = reg.states.find(self);
        if (it != reg.states.end()) {
            return it->second;
        }
    }
    try {
        auto created = std::make_shared<DeviceFastState>(self->nativeCacheLease.GetPsoState());
        std::shared_ptr<DeviceFastState> resolved;
        {
            std::unique_lock<std::shared_mutex> lock(reg.mutex);
            auto [it, inserted] = reg.states.try_emplace(self, std::move(created));
            resolved = it->second;
            if (reg.primaryDevice.load(std::memory_order_relaxed) == nullptr) {
                reg.primaryState.store(resolved.get(), std::memory_order_release);
                reg.primaryDevice.store(self, std::memory_order_release);
            }
        }
        return resolved;
    } catch (...) {
        return nullptr;
    }
}

DeviceFastState* GetOrCreateDeviceFastState(const ScarlettDevice* self) noexcept
{
    if (!self) {
        return nullptr;
    }
    auto& reg = GetDeviceFastStateRegistry();
    if (reg.primaryDevice.load(std::memory_order_acquire) == self) {
        if (DeviceFastState* fast = reg.primaryState.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return GetOrCreateDeviceFastStateShared(self).get();
}

void DestroyDeviceFastState(const ScarlettDevice* self) noexcept
{
    if (!self) {
        return;
    }
    auto& reg = GetDeviceFastStateRegistry();
    std::shared_ptr<DeviceFastState> removed;
    {
        std::unique_lock<std::shared_mutex> lock(reg.mutex);
        if (reg.primaryDevice.load(std::memory_order_relaxed) == self) {
            reg.primaryDevice.store(nullptr, std::memory_order_release);
            reg.primaryState.store(nullptr, std::memory_order_release);
        }
        const auto it = reg.states.find(self);
        if (it != reg.states.end()) {
            removed = std::move(it->second);
            reg.states.erase(it);
        }
    }
    if (removed) {
        removed->psoState->UnregisterGraphicsIdleTrimHook(self->pipelineRegistry.get());
        removed->Shutdown();
    }
}

void FormatSha256HexLower(const uint8_t digest[32], char (&out)[65]) noexcept
{
    pc_compat::FormatHexLower(std::span<const uint8_t>(digest, 32u), out);
}

bool TryReclaimVramOnOom(ScarlettDevice* self) noexcept
{
    if (!self || !self->vramBudget || !self->srvBacking) {
        return false;
    }
    try {
        self->vramBudget->RefreshMemoryInfo(true);
    } catch (...) {
    }
    self->srvBacking->PurgeKeptTextures();
    self->srvBacking->TrimUmaBuffersTo(16ull * 1024ull * 1024ull);
    self->srvBacking->DrainRetiredResources();
    return true;
}

__declspec(noinline) void LogDeviceFatalFailureSlow(
    ID3D12Device* desktopDevice,
    const pc_compat::ScarlettVramBudget* vramBudget,
    const char* methodName,
    HRESULT hr,
    void* callerReturnAddr,
    bool retriedAfterOom) noexcept
{
    static std::atomic<uint32_t> s_deviceFailLines{0u};
    static std::atomic<bool> s_deviceRemovedLogged{false};
    const HRESULT removedReason = desktopDevice ? desktopDevice->GetDeviceRemovedReason() : S_OK;
    const bool deviceRemoved = FAILED(removedReason) ||
        (desktopDevice && IsFatalDeviceFailureHr(hr) && hr != E_OUTOFMEMORY);
    const bool firstRemoval = deviceRemoved &&
        !s_deviceRemovedLogged.exchange(true, std::memory_order_acq_rel);
    const uint32_t idx = s_deviceFailLines.fetch_add(1u, std::memory_order_relaxed);
    if (idx >= 32u && !firstRemoval) {
        return;
    }

    const UINT_PTR callerRva = callerReturnAddr ? ResolveCallerRva(callerReturnAddr) : 0u;

    double availPhysMB = 0.0;
    double totalPhysMB = 0.0;
    double availPageMB = 0.0;
    double totalPageMB = 0.0;
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem) != 0) {
        constexpr double kMiB = 1024.0 * 1024.0;
        availPhysMB = static_cast<double>(mem.ullAvailPhys) / kMiB;
        totalPhysMB = static_cast<double>(mem.ullTotalPhys) / kMiB;
        availPageMB = static_cast<double>(mem.ullAvailPageFile) / kMiB;
        totalPageMB = static_cast<double>(mem.ullTotalPageFile) / kMiB;
    }

    double dxgiLocalMB = 0.0;
    double dxgiBudgetMB = 0.0;
    double dxgiNonLocalMB = 0.0;
    double srvTexMB = 0.0;
    double umaL1MB = 0.0;
    double stagingMB = 0.0;
    UINT64 reclaims = 0ull;
    try {
        std::shared_ptr<pc_compat::ScarlettVramBudget> primaryBudget;
        const pc_compat::ScarlettVramBudget* budgetPtr = vramBudget;
        if (!budgetPtr) {
            primaryBudget = pc_compat::ScarlettVramBudget::GetPrimaryInstance();
            budgetPtr = primaryBudget.get();
        }
        if (budgetPtr) {
            constexpr double kMiB = 1024.0 * 1024.0;
            const auto snap = budgetPtr->SnapshotStats();
            dxgiLocalMB = static_cast<double>(snap.dxgiLocalUsageBytes) / kMiB;
            dxgiBudgetMB = static_cast<double>(snap.dxgiLocalBudgetBytes) / kMiB;
            dxgiNonLocalMB = static_cast<double>(snap.dxgiNonLocalUsageBytes) / kMiB;
            srvTexMB = static_cast<double>(snap.liveSrvTexL1Bytes) / kMiB;
            umaL1MB = static_cast<double>(snap.liveUmaL1Bytes) / kMiB;
            stagingMB = static_cast<double>(snap.liveStagingL0Bytes) / kMiB;
            reclaims = snap.reclaimTriggers;
        }
    } catch (...) {
    }

    char line[768]{};
    const int n = std::snprintf(
        line, sizeof(line),
        "[pc_compat][device_fail] #%u tid=%lu method=%s hr=0x%08lX devRemoved=0x%08lX "
        "callerRva=0x%llX retried=%u dxgi=%.1f/%.1fMB nonLocal=%.1fMB srvTex=%.1fMB "
        "umaL1=%.1fMB stg=%.1fMB reclaims=%llu availPhys=%.0f/%.0fMB availPage=%.0f/%.0fMB\r\n",
        static_cast<unsigned>(idx + 1u),
        static_cast<unsigned long>(GetCurrentThreadId()),
        methodName ? methodName : "unknown",
        static_cast<DWORD>(hr),
        static_cast<DWORD>(removedReason),
        static_cast<unsigned long long>(callerRva),
        retriedAfterOom ? 1u : 0u,
        dxgiLocalMB, dxgiBudgetMB, dxgiNonLocalMB, srvTexMB, umaL1MB, stagingMB,
        static_cast<unsigned long long>(reclaims),
        availPhysMB, totalPhysMB, availPageMB, totalPageMB);
    if (n <= 0) {
        return;
    }
    const DWORD bytesToWrite = static_cast<DWORD>(
        (static_cast<size_t>(n) < sizeof(line)) ? static_cast<size_t>(n) : (sizeof(line) - 1u));
    OutputDebugStringA(line);

    wchar_t telPath[1024]{};
    const DWORD tlen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 24u));
    if (tlen > 0u && tlen < std::size(telPath) - 24u) {
        wchar_t failPath[1056]{};
        std::swprintf(failPath, std::size(failPath), L"%ls.device_fail.txt", telPath);
        HANDLE fh = CreateFileW(
            failPath,
            FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
            nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fh, line, bytesToWrite, &written, nullptr);
            CloseHandle(fh);
        }
    }
    if (firstRemoval) {
        DumpDeviceRemovedForensics(desktopDevice, methodName ? methodName : "device_failure");
    }
}

void StoreRootSignatureFastRecord(
    const ScarlettDevice* self,
    ID3D12RootSignature* root,
    const void* blob,
    SIZE_T blobBytes) noexcept
{
    constexpr SIZE_T kMaxRootBlobBytes = 1024u * 1024u;
    if (!self || !root || !blob || blobBytes == 0u || blobBytes > kMaxRootBlobBytes) {
        return;
    }
    DeviceFastState* fast = GetOrCreateDeviceFastState(self);
    if (!fast) {
        return;
    }
    ComPtr<IUnknown> canonical;
    const void* canonicalPtr = root;
    if (SUCCEEDED(root->QueryInterface(IID_PPV_ARGS(canonical.GetAddressOf()))) && canonical) {
        canonicalPtr = canonical.Get();
    }
    try {
        auto rec = std::make_shared<RootSigFastRecord>();
        rec->bytes.resize(blobBytes);
        std::memcpy(rec->bytes.data(), blob, blobBytes);
        pc_compat::ComputeSha256(rec->bytes.data(), rec->bytes.size(), rec->sha256.data());

        std::weak_ptr<DeviceFastState> weakFast = fast->weak_from_this();
        auto* sentinel = new (std::nothrow) DeviceFastRootSigSentinel(
            std::move(weakFast), root, canonicalPtr);
        if (sentinel) {
            (void)root->SetPrivateDataInterface(kDeviceFastRootSigSentinelGuid, sentinel);
            sentinel->Release();
        }

        std::unique_lock<std::shared_mutex> lock(fast->rootSigMutex);
        if (fast->rootSigCache.size() >= DeviceFastState::kMaxRootSigEntries) {
            fast->rootSigCache.clear();
        }
        fast->rootSigCache.insert_or_assign(root, rec);
        if (canonicalPtr != root) {
            fast->rootSigCache.insert_or_assign(canonicalPtr, std::move(rec));
        }
    } catch (...) {
    }
}

std::shared_ptr<const RootSigFastRecord> LookupRootSignatureFastRecord(
    const ScarlettDevice* self,
    ID3D12RootSignature* root) noexcept
{
    if (!self || !root) {
        return nullptr;
    }
    DeviceFastState* fast = GetOrCreateDeviceFastState(self);
    if (!fast) {
        return nullptr;
    }
    try {
        {
            std::shared_lock<std::shared_mutex> lock(fast->rootSigMutex);
            const auto it = fast->rootSigCache.find(root);
            if (it != fast->rootSigCache.end()) {
                return it->second;
            }
        }
        ComPtr<IUnknown> canonical;
        if (SUCCEEDED(root->QueryInterface(IID_PPV_ARGS(canonical.GetAddressOf()))) &&
            canonical && canonical.Get() != static_cast<const void*>(root)) {
            std::shared_lock<std::shared_mutex> lock(fast->rootSigMutex);
            const auto it = fast->rootSigCache.find(canonical.Get());
            if (it != fast->rootSigCache.end()) {
                return it->second;
            }
        }
    } catch (...) {
    }
    return nullptr;
}

bool TryExtractEmbeddedRts0Chunk(
    const D3D12_SHADER_BYTECODE& cs,
    std::vector<uint8_t>& outBlob) noexcept
{
    outBlob.clear();
    if (!cs.pShaderBytecode || cs.BytecodeLength < 36u) {
        return false;
    }
    const auto* bytes = static_cast<const uint8_t*>(cs.pShaderBytecode);
    const size_t totalLen = cs.BytecodeLength;
    if (std::memcmp(bytes, "DXBC", 4u) != 0) {
        return false;
    }
    UINT32 version = 0u;
    UINT32 containerSize = 0u;
    UINT32 chunkCount = 0u;
    std::memcpy(&version, bytes + 20u, sizeof(version));
    std::memcpy(&containerSize, bytes + 24u, sizeof(containerSize));
    std::memcpy(&chunkCount, bytes + 28u, sizeof(chunkCount));
    if (version != 1u || containerSize < 36u || containerSize > totalLen ||
        chunkCount == 0u || chunkCount > 64u ||
        32u + static_cast<size_t>(chunkCount) * 4u > containerSize) {
        return false;
    }
    for (UINT32 i = 0u; i < chunkCount; ++i) {
        UINT32 chunkOff = 0u;
        std::memcpy(&chunkOff, bytes + 32u + static_cast<size_t>(i) * 4u, sizeof(chunkOff));
        if (chunkOff < 32u || static_cast<size_t>(chunkOff) + 8u > containerSize) {
            continue;
        }
        if (std::memcmp(bytes + chunkOff, "RTS0", 4u) != 0) {
            continue;
        }
        UINT32 chunkSize = 0u;
        std::memcpy(&chunkSize, bytes + chunkOff + 4u, sizeof(chunkSize));
        if (chunkSize < 24u || static_cast<size_t>(chunkOff) + 8u + static_cast<size_t>(chunkSize) > containerSize) {
            return false;
        }
        try {
            outBlob.resize(chunkSize);
            std::memcpy(outBlob.data(), bytes + chunkOff + 8u, chunkSize);
            return true;
        } catch (...) {
            outBlob.clear();
            return false;
        }
    }
    return false;
}

bool ResolveComputeRootSignatureContext(
    const ScarlettDevice* self,
    ID3D12RootSignature* rootSig,
    const D3D12_SHADER_BYTECODE& cs,
    std::shared_ptr<const RootSigFastRecord>& outFastRecord,
    std::vector<uint8_t>& outFallbackBlob,
    std::array<uint8_t, 32>& outSha256) noexcept
{
    outFastRecord.reset();
    outFallbackBlob.clear();
    outSha256.fill(0u);

    if (self && rootSig) {
        outFastRecord = LookupRootSignatureFastRecord(self, rootSig);
        if (outFastRecord && !outFastRecord->bytes.empty()) {
            outSha256 = outFastRecord->sha256;
            return true;
        }
    }

    if (outFallbackBlob.empty()) {
        TryExtractEmbeddedRts0Chunk(cs, outFallbackBlob);
    }

    if (outFallbackBlob.empty()) {
        return false;
    }
    pc_compat::ComputeSha256(outFallbackBlob.data(), outFallbackBlob.size(), outSha256.data());
    return true;
}

void PopulateComputeTranslationOptions(
    const ScarlettDevice* self,
    ID3D12RootSignature* rootSig,
    const D3D12_SHADER_BYTECODE& cs,
    uint64_t callerRva,
    pc_compat::ComputeTranslationOptions& outOptions,
    std::shared_ptr<const RootSigFastRecord>& outFastRecordStorage,
    std::vector<uint8_t>& outRootBlobStorage,
    std::array<uint8_t, 32>& outRootSha256Storage) noexcept
{
    outOptions = {};
    outOptions.callerRva = callerRva;

    if (ResolveComputeRootSignatureContext(
            self, rootSig, cs, outFastRecordStorage, outRootBlobStorage, outRootSha256Storage)) {
        if (outFastRecordStorage && !outFastRecordStorage->bytes.empty()) {
            outOptions.serializedRootSignature = outFastRecordStorage->bytes.data();
            outOptions.serializedRootSignatureSize = outFastRecordStorage->bytes.size();
        } else {
            outOptions.serializedRootSignature = outRootBlobStorage.data();
            outOptions.serializedRootSignatureSize = outRootBlobStorage.size();
        }
        outOptions.rootSignatureSha256 = outRootSha256Storage.data();
    }
}

void STDMETHODCALLTYPE CreateShaderResourceViewFast(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!self) {
        return;
    }
    if (!self->descriptors) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sanitizedFallback{};
        D3D12_SHADER_RESOURCE_VIEW_DESC reconciledFallback{};
        const D3D12_SHADER_RESOURCE_VIEW_DESC* fallbackDesc = desc;
        if (desc && FastSehCopyCurrentProcessMemory(&sanitizedFallback, desc, sizeof(sanitizedFallback))) {
            if (pc_compat::IsExplicitEmptyRawBufferView(sanitizedFallback) &&
                (!resource || resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
                const auto empty = pc_compat::MakeNullRawBufferSrvDesc(sanitizedFallback.Shader4ComponentMapping);
                self->desktop->CreateShaderResourceView(nullptr, &empty, dest);
                return;
            }
            if (sanitizedFallback.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                (static_cast<UINT>(sanitizedFallback.Buffer.Flags) & kScarlettBufferSrvFlagStridedTyped) != 0u) {
                fallbackDesc = pc_compat::ReconcileDesktopSrvDesc(
                    *self->desktop.Get(), resource, &sanitizedFallback, reconciledFallback);
            }
        }
        self->desktop->CreateShaderResourceView(pc_compat::ScarlettResource::Unwrap(resource), fallbackDesc, dest);
        return;
    }
    auto& phase = GetPhaseProfileCounters();
    ScopedPhaseTimer srvTimer(phase.srvWriteTicks, &phase.srvWriteCount);

    D3D12_SHADER_RESOURCE_VIEW_DESC translated{};
    const D3D12_SHADER_RESOURCE_VIEW_DESC* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        {
            const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                translated.Format, ScarlettFormatUse::ShaderResource);
            if (mapped != translated.Format) {
                translated.Format = mapped;
            }
        }
        translated.Shader4ComponentMapping = SanitizeSrvComponentMapping(translated.Shader4ComponentMapping);
        // The texture pre-clamp is a no-op for buffer/acceleration-structure
        // views. Reconciliation below still validates their actual byte range.
        if (translated.ViewDimension != D3D12_SRV_DIMENSION_BUFFER &&
            translated.ViewDimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
            D3D12_RESOURCE_DESC rdesc{};
            if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc)) {
                ClampSrvDescToResource(rdesc, translated);
            }
        }
        effectiveDesc = &translated;
    }

    const HRESULT hr = self->descriptors->CreateShaderResourceView(resource, effectiveDesc, dest);
    if (FAILED(hr)) {
        NoteSrvSlotInvalidatedShared(dest.ptr);
        static std::atomic<UINT> failCount{0};
        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 16u) {
            D3D12_SHADER_RESOURCE_VIEW_DESC snapshot{};
            const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CreateShaderResourceView "
                             "dest=0x%llX resource=%p desc=%p readable=%u fmt=%u dim=%u -> 0x%08lX (sample %u/16)",
                             static_cast<unsigned long long>(dest.ptr), resource, desc,
                             readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                             static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr), sample);
        }
    }
}

void STDMETHODCALLTYPE CreateUnorderedAccessViewFast(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!self) {
        return;
    }
    if (!self->descriptors) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC sanitizedFallback{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC reconciledFallback{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* fallbackDesc = desc;
        if (desc && FastSehCopyCurrentProcessMemory(&sanitizedFallback, desc, sizeof(sanitizedFallback))) {
            if (!counter && pc_compat::IsExplicitEmptyRawBufferView(sanitizedFallback) &&
                (!resource || resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
                const auto empty = pc_compat::MakeNullRawBufferUavDesc();
                self->desktop->CreateUnorderedAccessView(nullptr, nullptr, &empty, dest);
                return;
            }
            if (sanitizedFallback.ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
                (static_cast<UINT>(sanitizedFallback.Buffer.Flags) & kScarlettBufferUavFlagStridedTyped) != 0u) {
                fallbackDesc = pc_compat::ReconcileDesktopUavDesc(
                    *self->desktop.Get(), resource, &sanitizedFallback, reconciledFallback);
            }
        }
        self->desktop->CreateUnorderedAccessView(
            pc_compat::ScarlettResource::Unwrap(resource),
            pc_compat::ScarlettResource::Unwrap(counter),
            fallbackDesc, dest);
        return;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC translated{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        {
            const DXGI_FORMAT mapped = pc_compat::view_reconcile_detail::StripSrgbDxgiFormat(
                TranslateScarlettFormatToDesktop(translated.Format, ScarlettFormatUse::UnorderedAccess));
            if (mapped != translated.Format) {
                translated.Format = mapped;
            }
        }
        if (translated.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
            D3D12_RESOURCE_DESC rdesc{};
            if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc)) {
                ClampUavDescToResourceLocal(rdesc, translated);
            }
        }
        effectiveDesc = &translated;
    }

    const HRESULT hr = self->descriptors->CreateUnorderedAccessView(resource, counter, effectiveDesc, dest);
    if (FAILED(hr)) {
        NoteSrvSlotInvalidatedShared(dest.ptr);
        static std::atomic<UINT> failCount{0};
        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 16u) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC snapshot{};
            const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CreateUnorderedAccessView "
                             "dest=0x%llX resource=%p counter=%p desc=%p readable=%u fmt=%u dim=%u -> 0x%08lX (sample %u/16)",
                             static_cast<unsigned long long>(dest.ptr), resource, counter, desc,
                             readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                             static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr), sample);
        }
    }
}

void STDMETHODCALLTYPE CreateRenderTargetViewSafe(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_RENDER_TARGET_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    CreateAttachmentViewSafeImpl(
        self, resource, desc, dest, ScarlettFormatUse::RenderTarget, "RTV",
        ClampRtvDescToResourceLocal,
        [self](ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
            self->desktop->CreateRenderTargetView(r, d, h);
        },
        [self](ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
            return self->descriptors->CreateRenderTargetView(r, d, h);
        });
}

void STDMETHODCALLTYPE CreateDepthStencilViewSafe(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    CreateAttachmentViewSafeImpl(
        self, resource, desc, dest, ScarlettFormatUse::DepthStencil, "DSV",
        ClampDsvDescToResourceLocal,
        [self](ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
            self->desktop->CreateDepthStencilView(r, d, h);
        },
        [self](ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) {
            return self->descriptors->CreateDepthStencilView(r, d, h);
        });
}

} // namespace device_detail

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateRootSignature(
    ScarlettDevice* self, UINT nodeMask, const void* blob, SIZE_T blobBytes, REFIID iid, void** out)
{
    const HRESULT hr = device_detail::CreateWithOomRetry(
        self, "CreateRootSignature", _ReturnAddress(),
        [&]() {
            if (out) {
                *out = nullptr;
            }
            return self->desktop->CreateRootSignature(nodeMask, blob, blobBytes, iid, out);
        });
    if (SUCCEEDED(hr) && out && *out && blob && blobBytes > 0u) {
        ComPtr<ID3D12RootSignature> rs;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(rs.GetAddressOf())))) {
            device_detail::StoreRootSignatureFastRecord(self, rs.Get(), blob, blobBytes);
            if (self->rootSignatureCatalog) {
                self->rootSignatureCatalog->Register(
                    rs.Get(), blob, blobBytes,
                    Runtime().createVersionedRootSignatureDeserializer,
                    Runtime().createRootSignatureDeserializer);
            }
        }
    }
    return hr;
}

bool IsTranslatedBvhRaytracingEnabled() noexcept
{
    return pc_compat::translated_shader_cache::BvhRaytracingEnabledByEnv();
}

bool EnsureHeapRegisteredWithPageDirectory(
    pc_compat::ScarlettTranslatedPageDirectory* dir,
    pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* visibleHeap) noexcept
{
    if (!dir || !descriptors || !visibleHeap) {
        return false;
    }
    // Fast-cache hit retained as the lock-free path: registration publishes
    // the heap into the 16-slot cache before RegisterHeapRun returns, so a
    // heap registered within capacity never repeats the mapping-table
    // lookup below. A miss is not an allocation decision; the authoritative
    // lookup runs inside the registration mutex so concurrent first
    // registration of the same heap leases exactly one dynamic run. The
    // page-directory mutex is not held across AllocateReservedHeapRun,
    // whose pressure-drain retry may wait on queue fences.
    if (dir->IsHeapRegisteredFast(visibleHeap)) {
        return true;
    }
    static std::mutex heapRegistrationMutex;
    const std::lock_guard lock(heapRegistrationMutex);
    if (dir->IsHeapRegisteredFast(visibleHeap)) {
        return true;
    }
    const auto existing = dir->BuildBindingForHeap(visibleHeap);
    if (existing.memoryHeapSlotCount >= 2u) {
        return true;
    }
    constexpr UINT kSlotCount = pc_compat::ScarlettTranslatedPageDirectory::kMaxCopies + 1u;
    pc_compat::ScarlettTranslatedPageDirectory::HeapRunAllocation alloc{};
    alloc.visibleHeap = visibleHeap;
    alloc.slotCount = kSlotCount;
    const HRESULT allocHr = descriptors->AllocateReservedHeapRun(
        visibleHeap, kSlotCount,
        alloc.cpuStart, alloc.descriptorIncrement, alloc.baseSlot, alloc.leaseKeepAlive);
    if (FAILED(allocHr)) {
        return false;
    }
    return SUCCEEDED(dir->RegisterHeapRun(alloc));
}

} // namespace pc_compat::d3d12_internal
