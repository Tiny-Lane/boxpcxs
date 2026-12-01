#include "device_internal.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../memory/scarlett_write_watch_journal.h"
#include "../../scarlett_resource_bridge.h"
#include "../../scarlett_sha256.h"
#include "../../translated/translated_ambient_pass.h"
#include "../../translated/translated_depth_plane_blit.h"
#include "../../translated/translated_root_signature_cache.h"

#include <cstdio>
#include <filesystem>

namespace pc_compat::d3d12_internal {

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;
void NoteSrvSlotInvalidatedShared(SIZE_T destination) noexcept;

namespace device_detail {

namespace {

// {5B47C9D1-82A4-4E6F-B931-6F8E2C1A4D73}
constexpr GUID kDeviceFastRootSigSentinelGuid = {
    0x5b47c9d1u, 0x82a4u, 0x4e6fu,
    {0xb9u, 0x31u, 0x6fu, 0x8eu, 0x2cu, 0x1au, 0x4du, 0x73u}};

class DeviceFastRootSigSentinel final : public IUnknown {
public:
    DeviceFastRootSigSentinel(
        std::weak_ptr<DeviceFastState> state,
        const void* rawPtr,
        const void* canonicalPtr) noexcept
        : state_(std::move(state))
        , rawPtr_(rawPtr)
        , canonicalPtr_(canonicalPtr)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown))) {
            AddRef();
            *ppvObject = static_cast<IUnknown*>(this);
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            if (auto state = state_.lock()) {
                state->OnRootSignatureDestroyed(rawPtr_, canonicalPtr_);
            }
            delete this;
        }
        return remaining;
    }

private:
    std::atomic<ULONG> refs_{1u};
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

using pc_compat::view_reconcile_detail::ResolveConcreteViewSliceCount;
using pc_compat::view_reconcile_detail::IsMultiPlaneDxgiFormat;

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
        if (mostDetailed >= mips) {
            mostDetailed = mips - 1u;
        }
        const UINT rem = mips - mostDetailed;
        if (mipLevels == 0u) {
            mipLevels = rem;
        } else if (mipLevels != UINT_MAX && mipLevels > rem) {
            mipLevels = rem;
        }
        if (!std::isfinite(minLod) || minLod < 0.0f) {
            minLod = 0.0f;
        }
    };
    switch (desc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        clampMipAndLod(desc.Texture1D.MostDetailedMip, desc.Texture1D.MipLevels, desc.Texture1D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        clampMipAndLod(desc.Texture1DArray.MostDetailedMip, desc.Texture1DArray.MipLevels, desc.Texture1DArray.ResourceMinLODClamp);
        if (desc.Texture1DArray.FirstArraySlice >= slices) {
            desc.Texture1DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture1DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        clampMipAndLod(desc.Texture2D.MostDetailedMip, desc.Texture2D.MipLevels, desc.Texture2D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        clampMipAndLod(desc.Texture2DArray.MostDetailedMip, desc.Texture2DArray.MipLevels, desc.Texture2DArray.ResourceMinLODClamp);
        if (desc.Texture2DArray.FirstArraySlice >= slices) {
            desc.Texture2DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        if (desc.Texture2DMSArray.FirstArraySlice >= slices) {
            desc.Texture2DMSArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DMSArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices);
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
        {
            const UINT maxCubes = (slices - desc.TextureCubeArray.First2DArrayFace) / 6u;
            if (maxCubes > 0u) {
                if (desc.TextureCubeArray.NumCubes == 0u ||
                    desc.TextureCubeArray.NumCubes == UINT_MAX ||
                    desc.TextureCubeArray.NumCubes > maxCubes) {
                    desc.TextureCubeArray.NumCubes = maxCubes;
                }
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
        desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        return;
    }
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:
        if (desc.Texture1D.MipSlice >= mips) {
            desc.Texture1D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        if (desc.Texture1DArray.MipSlice >= mips) {
            desc.Texture1DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture1DArray.FirstArraySlice >= slices) {
            desc.Texture1DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture1DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
        if (desc.Texture2D.MipSlice >= mips) {
            desc.Texture2D.MipSlice = mips - 1u;
        }
        if (IsMultiPlaneDxgiFormat(rdesc.Format)) {
            desc.Texture2D.PlaneSlice = (desc.Texture2D.PlaneSlice <= 1u) ? desc.Texture2D.PlaneSlice : 0u;
        } else {
            desc.Texture2D.PlaneSlice = 0u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
        if (desc.Texture2DArray.MipSlice >= mips) {
            desc.Texture2DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture2DArray.FirstArraySlice >= slices) {
            desc.Texture2DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        if (IsMultiPlaneDxgiFormat(rdesc.Format)) {
            desc.Texture2DArray.PlaneSlice = (desc.Texture2DArray.PlaneSlice <= 1u) ? desc.Texture2DArray.PlaneSlice : 0u;
        } else {
            desc.Texture2DArray.PlaneSlice = 0u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
        if (desc.Texture3D.MipSlice >= mips) {
            desc.Texture3D.MipSlice = mips - 1u;
        }
        const UINT mipDepth = (std::max)(1u, slices >> desc.Texture3D.MipSlice);
        if (desc.Texture3D.FirstWSlice >= mipDepth) {
            desc.Texture3D.FirstWSlice = mipDepth - 1u;
        }
        desc.Texture3D.WSize = ResolveConcreteViewSliceCount(
            desc.Texture3D.FirstWSlice, desc.Texture3D.WSize, mipDepth);
        break;
    }
    default:
        break;
    }
}

inline void ClampRtvDescToResourceLocal(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_RENDER_TARGET_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_RTV_DIMENSION_BUFFER) {
        return;
    }
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D:
        if (desc.Texture1D.MipSlice >= mips) {
            desc.Texture1D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
        if (desc.Texture1DArray.MipSlice >= mips) {
            desc.Texture1DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture1DArray.FirstArraySlice >= slices) {
            desc.Texture1DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture1DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2D:
        if (desc.Texture2D.MipSlice >= mips) {
            desc.Texture2D.MipSlice = mips - 1u;
        }
        if (IsMultiPlaneDxgiFormat(rdesc.Format)) {
            desc.Texture2D.PlaneSlice = (desc.Texture2D.PlaneSlice <= 1u) ? desc.Texture2D.PlaneSlice : 0u;
        } else {
            desc.Texture2D.PlaneSlice = 0u;
        }
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
        if (desc.Texture2DArray.MipSlice >= mips) {
            desc.Texture2DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture2DArray.FirstArraySlice >= slices) {
            desc.Texture2DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        if (IsMultiPlaneDxgiFormat(rdesc.Format)) {
            desc.Texture2DArray.PlaneSlice = (desc.Texture2DArray.PlaneSlice <= 1u) ? desc.Texture2DArray.PlaneSlice : 0u;
        } else {
            desc.Texture2DArray.PlaneSlice = 0u;
        }
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
        if (desc.Texture2DMSArray.FirstArraySlice >= slices) {
            desc.Texture2DMSArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DMSArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices);
        break;
    case D3D12_RTV_DIMENSION_TEXTURE3D: {
        if (desc.Texture3D.MipSlice >= mips) {
            desc.Texture3D.MipSlice = mips - 1u;
        }
        const UINT mipDepth = (std::max)(1u, slices >> desc.Texture3D.MipSlice);
        if (desc.Texture3D.FirstWSlice >= mipDepth) {
            desc.Texture3D.FirstWSlice = mipDepth - 1u;
        }
        desc.Texture3D.WSize = ResolveConcreteViewSliceCount(
            desc.Texture3D.FirstWSlice, desc.Texture3D.WSize, mipDepth);
        break;
    }
    default:
        break;
    }
}

inline void ClampDsvDescToResourceLocal(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_DEPTH_STENCIL_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return;
    }
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D:
        if (desc.Texture1D.MipSlice >= mips) {
            desc.Texture1D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
        if (desc.Texture1DArray.MipSlice >= mips) {
            desc.Texture1DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture1DArray.FirstArraySlice >= slices) {
            desc.Texture1DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture1DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2D:
        if (desc.Texture2D.MipSlice >= mips) {
            desc.Texture2D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
        if (desc.Texture2DArray.MipSlice >= mips) {
            desc.Texture2DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture2DArray.FirstArraySlice >= slices) {
            desc.Texture2DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
        if (desc.Texture2DMSArray.FirstArraySlice >= slices) {
            desc.Texture2DMSArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DMSArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices);
        break;
    default:
        break;
    }
}

} // namespace

bool BuildShaderBytecodeKey(const void* ptr, SIZE_T length, ShaderBytecodeKey& outKey) noexcept
{
    constexpr SIZE_T kMaxShaderBytes = 16u * 1024u * 1024u;
    if (!ptr || length == 0u || length > kMaxShaderBytes) {
        return false;
    }
    uint8_t head[24]{};
    uint8_t mid[8]{};
    uint8_t tail[8]{};
    const SIZE_T headLen = (std::min)(length, SIZE_T{24u});
    const SIZE_T midOff = length / 2u;
    const SIZE_T midLen = (std::min)(length - midOff, SIZE_T{8u});
    const SIZE_T tailLen = (std::min)(length, SIZE_T{8u});
    const auto* base = static_cast<const uint8_t*>(ptr);
    if (!FastSehCopyCurrentProcessMemory(head, base, headLen) ||
        !FastSehCopyCurrentProcessMemory(mid, base + midOff, midLen) ||
        !FastSehCopyCurrentProcessMemory(tail, base + (length - tailLen), tailLen)) {
        return false;
    }
    outKey.ptr = ptr;
    outKey.length = length;
    std::memcpy(&outKey.head0, head + 0u, 8u);
    std::memcpy(&outKey.head1, head + 8u, 8u);
    std::memcpy(&outKey.head2, head + 16u, 8u);
    std::memcpy(&outKey.mid0, mid, 8u);
    std::memcpy(&outKey.tail0, tail, 8u);
    return true;
}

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
            const HRESULT hr = dir->Initialize(
                self->desktop.Get(),
                self->resourceRegistry,
                self->addressRanges,
                &pc_compat::ScarlettWriteWatchJournal::SharedInstance());
            if (SUCCEEDED(hr)) {
                dir->SetRuntimeWiringReady(true);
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

std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory>
DeviceFastState::GetTranslatedPageDirectory() noexcept
{
    std::lock_guard<std::mutex> lock(translatedPageDirectoryMutex);
    return translatedPageDirectory;
}

std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedPageDirectoryResources>
DeviceFastState::GetPopulatedTranslatedPageDirectoryResources() noexcept
{
    auto dir = GetTranslatedPageDirectory();
    return dir ? dir->SnapshotPopulatedResources() : nullptr;
}

bool DeviceFastState::IsTranslatedSlotMemoryReadyForPsoGate(ScarlettDevice* self) noexcept
{
    auto dir = EnsureTranslatedPageDirectory(self);
    return dir != nullptr && dir->CanEnableSlotMemoryPsoCreation();
}

bool DeviceFastState::QueryDepthBoundsTestSupportedCached(ID3D12Device* desktop) noexcept
{
    const uint8_t state = depthBoundsTestSupport.load(std::memory_order_acquire);
    if (state != 0u) {
        return state == 2u;
    }
    if (!desktop) {
        return false;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS2 opt2{};
    const bool supported =
        SUCCEEDED(desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &opt2, sizeof(opt2))) &&
        opt2.DepthBoundsTestSupported != FALSE;
    depthBoundsTestSupport.store(supported ? 2u : 1u, std::memory_order_release);
    return supported;
}

bool DeviceFastState::QueryIndependentStencilMasksSupportedCached(ID3D12Device* desktop) noexcept
{
    const uint8_t state = independentStencilMaskSupport.load(std::memory_order_acquire);
    if (state != 0u) {
        return state == 2u;
    }
    if (!desktop) {
        return false;
    }
    const bool supported = translated_gfx::SupportsIndependentStencilMasks(desktop);
    independentStencilMaskSupport.store(supported ? 2u : 1u, std::memory_order_release);
    return supported;
}

bool DeviceFastState::QueryMeshShaderSupportedCached(ID3D12Device* desktop) noexcept
{
    const uint8_t state = meshShaderSupport.load(std::memory_order_acquire);
    if (state != 0u) {
        return state == 2u;
    }
    if (!desktop) {
        return false;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 opt7{};
    const bool supported =
        SUCCEEDED(desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof(opt7))) &&
        opt7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
    meshShaderSupport.store(supported ? 2u : 1u, std::memory_order_release);
    return supported;
}

std::shared_ptr<pc_compat::translated_shader_cache::AsyncPsoCompiler> DeviceFastState::EnsureTranslatedCompiler(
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
            wchar_t envBuf[MAX_PATH]{};
            const DWORD envLen = GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_PSO_CACHE_DIR", envBuf, static_cast<DWORD>(std::size(envBuf)));
            if (envLen > 0u && envLen < std::size(envBuf)) {
                cacheDir = std::filesystem::path(envBuf);
            } else {
                const std::wstring packPath =
                    pc_compat::translated_shader_cache::detail::ResolveDefaultPackPath();
                if (!packPath.empty()) {
                    cacheDir = std::filesystem::path(packPath).parent_path();
                } else {
                    wchar_t modPath[MAX_PATH]{};
                    HMODULE hMod = nullptr;
                    static const int kModuleAnchor = 0;
                    if (GetModuleHandleExW(
                            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&kModuleAnchor), &hMod) &&
                        GetModuleFileNameW(hMod, modPath, MAX_PATH) > 0u) {
                        cacheDir = std::filesystem::path(modPath).parent_path().parent_path() / L"cache" / L"psolib";
                    }
                }
            }
            if (!cacheDir.empty()) {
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
                    if (pack.IsLoaded()) {
                        uint32_t computeRejectMask =
                            pc_compat::translated_shader_cache::kRejectFeatureMaskWithMemory &
                            ~pc_compat::translated_shader_cache::kFeatHalfViews;
                        if (pc_compat::translated_shader_cache::RootIndexedViewsOptInEnabledByEnv()) {
                            computeRejectMask &= ~pc_compat::translated_shader_cache::kFeatRootIndexedViews;
                        }
                        pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global()
                            .StartKnownComputePrewarm(
                                desktop, pack, translatedLib, asyncPsoCompiler, computeRejectMask);
                    }
                    if (lazyGfxMaterializer) {
                        lazyGfxMaterializer->StartKnownPrewarm(desktop, pack,
                            translatedLib, asyncPsoCompiler);
                    }
                    const auto poolTel = asyncPsoCompiler->WorkerPoolTelemetry();
                    pc_compat::Trace(
                        "[pc_compat][translated-psolib] ready path=%ls blobBytes=%llu warm=%u "
                        "shards=%u workers(cache=%u cold=%u screen=%u) slowThrottle=%u",
                        translatedLib->Path().c_str(),
                        static_cast<unsigned long long>(translatedLib->Telemetry().blobBytes),
                        translatedLib->IsWarmLibrary() ? 1u : 0u,
                        translatedLib->LibraryShardCount(),
                        poolTel.cacheLoadWorkers,
                        poolTel.coldCompileWorkers,
                        poolTel.screenWorkers,
                        poolTel.slowThrottleActive ? 1u : 0u);
                }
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
        try {
            indirectClampPass = std::make_shared<pc_compat::ScarlettIndirectClampPass>(desktop);
        } catch (...) {
            indirectClampPass.reset();
        }
    }
    return indirectClampPass;
}


bool DeviceFastState::QueryFormatSupportCached(
    ID3D12Device* desktop,
    DXGI_FORMAT fmt,
    D3D12_FEATURE_DATA_FORMAT_SUPPORT& outSupport) noexcept
{
    outSupport = {};
    if (!desktop || fmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    const UINT idx = static_cast<UINT>(fmt);
    if (idx >= kFormatCacheSize) {
        outSupport.Format = fmt;
        return SUCCEEDED(desktop->CheckFeatureSupport(
            D3D12_FEATURE_FORMAT_SUPPORT, &outSupport, sizeof(outSupport)));
    }
    auto& slot = formatSupport[idx];
    if (slot.state.load(std::memory_order_acquire) == 2u) {
        outSupport.Format = fmt;
        outSupport.Support1 = slot.support1;
        outSupport.Support2 = slot.support2;
        return slot.supportedOk;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT queried{};
    queried.Format = fmt;
    const bool ok = SUCCEEDED(desktop->CheckFeatureSupport(
        D3D12_FEATURE_FORMAT_SUPPORT, &queried, sizeof(queried)));
    uint8_t expected = 0u;
    if (slot.state.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
        slot.supportedOk = ok;
        slot.support1 = queried.Support1;
        slot.support2 = queried.Support2;
        slot.state.store(2u, std::memory_order_release);
    }
    outSupport = queried;
    return ok;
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
    {
        std::unique_lock<std::shared_mutex> lock(rootSigMutex);
        if (rawPtr) {
            rootSigCache.erase(rawPtr);
        }
        if (canonicalPtr && canonicalPtr != rawPtr) {
            rootSigCache.erase(canonicalPtr);
        }
    }
    {
        std::unique_lock<std::shared_mutex> lock(nonBinkMutex);
        if (rawPtr) {
            knownBinkRoots.erase(rawPtr);
        }
        if (canonicalPtr && canonicalPtr != rawPtr) {
            knownBinkRoots.erase(canonicalPtr);
        }
    }
}

bool DeviceFastState::IsKnownNonBinkPair(
    const ShaderBytecodeKey& vsKey,
    const ShaderBytecodeKey& psKey,
    const void* rootPtr) const noexcept
{
    std::shared_lock<std::shared_mutex> lock(nonBinkMutex);
    if (rootPtr && knownBinkRoots.find(rootPtr) != knownBinkRoots.end()) {
        return false;
    }
    return nonBinkPairCache.find(ShaderPairKey{vsKey, psKey}) != nonBinkPairCache.end();
}

bool DeviceFastState::IsKnownBinkRoot(const void* rootPtr) const noexcept
{
    if (!rootPtr) {
        return false;
    }
    std::shared_lock<std::shared_mutex> lock(nonBinkMutex);
    return knownBinkRoots.find(rootPtr) != knownBinkRoots.end();
}

void DeviceFastState::MarkBinkObserved(const void* rootPtr) noexcept
{
    anyBinkRegistered.store(true, std::memory_order_release);
    if (!rootPtr) {
        return;
    }
    try {
        std::unique_lock<std::shared_mutex> lock(nonBinkMutex);
        knownBinkRoots.insert(rootPtr);
    } catch (...) {
    }
}

void DeviceFastState::RecordNonBinkPair(const ShaderBytecodeKey& vsKey, const ShaderBytecodeKey& psKey) noexcept
{
    try {
        std::unique_lock<std::shared_mutex> lock(nonBinkMutex);
        if (nonBinkPairCache.size() >= kMaxNonBinkPairEntries) {
            nonBinkPairCache.clear();
        }
        nonBinkPairCache.emplace(ShaderPairKey{vsKey, psKey});
    } catch (...) {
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

void* DeviceFastState::AllocateCpuStagingMirror(size_t bytes) noexcept
{
    if (bytes == 0u || bytes > kMaxSingleCpuMirrorBytes) {
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(cpuMirrorMutex);
        if (bytes > kMaxTotalCpuMirrorBytes ||
            cpuMirrorTotalBytes > kMaxTotalCpuMirrorBytes - bytes) {
            return nullptr;
        }
    }
    void* mem = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) {
        return nullptr;
    }
    try {
        std::lock_guard<std::mutex> lock(cpuMirrorMutex);
        if (cpuMirrorTotalBytes > kMaxTotalCpuMirrorBytes - bytes) {
            VirtualFree(mem, 0u, MEM_RELEASE);
            return nullptr;
        }
        cpuMirrorAllocations.push_back(mem);
        cpuMirrorTotalBytes += bytes;
        return mem;
    } catch (...) {
        VirtualFree(mem, 0u, MEM_RELEASE);
        return nullptr;
    }
}

void DeviceFastState::ReleaseCpuStagingMirror(void* ptr, size_t bytes) noexcept
{
    if (!ptr) {
        return;
    }
    bool owned = false;
    {
        std::lock_guard<std::mutex> lock(cpuMirrorMutex);
        for (auto it = cpuMirrorAllocations.begin(); it != cpuMirrorAllocations.end(); ++it) {
            if (*it == ptr) {
                cpuMirrorAllocations.erase(it);
                cpuMirrorTotalBytes = (cpuMirrorTotalBytes >= bytes) ? (cpuMirrorTotalBytes - bytes) : 0u;
                owned = true;
                break;
            }
        }
    }
    if (owned) {
        VirtualFree(ptr, 0u, MEM_RELEASE);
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
        std::unique_lock<std::shared_mutex> lock(shaderSha256Mutex);
        shaderSha256Cache.clear();
    }
    {
        std::unique_lock<std::shared_mutex> lock(nonBinkMutex);
        nonBinkPairCache.clear();
        knownBinkRoots.clear();
    }
    std::vector<void*> mirrorsToFree;
    {
        std::lock_guard<std::mutex> lock(cpuMirrorMutex);
        mirrorsToFree.swap(cpuMirrorAllocations);
        cpuMirrorTotalBytes = 0u;
    }
    for (void* ptr : mirrorsToFree) {
        if (ptr) {
            VirtualFree(ptr, 0u, MEM_RELEASE);
        }
    }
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
    if (compilerDeviceToStop) {
        pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global()
            .StopKnownComputePrewarm(compilerDeviceToStop);
    }
    if (lazyGfxMaterializer) lazyGfxMaterializer->StopKnownPrewarm();
    if (compilerToStop) {
        (void)compilerToStop->Shutdown();
    } else if (libToSave) {
        (void)libToSave->SaveIfDirty(true);
    }
    pc_compat::translated_shader_cache::RegisterPrimaryPsoTelemetry(nullptr, nullptr);
    if (lazyGfxMaterializer) {
        lazyGfxMaterializer->ClearTemplateCache();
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
        pc_compat::ScarlettTranslatedPageDirectory::SetPrimaryInstance(nullptr);
        pageDirToStop->Shutdown();
    }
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
        auto created = std::make_shared<DeviceFastState>();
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
        if (resolved && self->desktop) {
            resolved->EnsureDetilePsoWarmupStarted(self->desktop.Get());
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
        removed->Shutdown();
    }
    if (self->desktop) {
        pc_compat::ScarlettTranslatedAmbientPass::ReleaseForDevice(self->desktop.Get());
        pc_compat::ScarlettDepthPlaneBlitPass::ReleaseForDevice(self->desktop.Get());
        pc_compat::translated_shader_cache::ReleaseDeviceTranslationCaches(self->desktop.Get());
    }
}

bool GetOrComputeShaderSha256(
    DeviceFastState* state,
    const void* ptr,
    SIZE_T length,
    std::array<uint8_t, 32>& outDigest,
    ShaderBytecodeKey* outKey) noexcept
{
    ShaderBytecodeKey key{};
    if (!BuildShaderBytecodeKey(ptr, length, key)) {
        return false;
    }
    if (outKey) {
        *outKey = key;
    }
    if (state && length > 64u) {
        std::shared_lock<std::shared_mutex> lock(state->shaderSha256Mutex);
        const auto it = state->shaderSha256Cache.find(key);
        if (it != state->shaderSha256Cache.end()) {
            outDigest = it->second;
            return true;
        }
    }
    pc_compat::ComputeSha256(ptr, length, outDigest.data());
    if (state && length > 64u) {
        try {
            std::unique_lock<std::shared_mutex> lock(state->shaderSha256Mutex);
            if (state->shaderSha256Cache.size() >= DeviceFastState::kMaxShaderSha256Entries) {
                state->shaderSha256Cache.clear();
            }
            state->shaderSha256Cache.insert_or_assign(key, outDigest);
        } catch (...) {
        }
    }
    return true;
}

void FormatSha256HexLower(const uint8_t digest[32], char (&out)[65]) noexcept
{
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; ++i) {
        out[i * 2u] = kHex[(digest[i] >> 4u) & 0xFu];
        out[i * 2u + 1u] = kHex[digest[i] & 0xFu];
    }
    out[64] = '\0';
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
    const UINT64 liveTex = self->srvBacking->LiveUmaTextureBytes();
    self->srvBacking->TrimUmaTexturesTo(liveTex / 2ull);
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
        if (desc && FastSehCopyCurrentProcessMemory(&sanitizedFallback, desc, sizeof(sanitizedFallback)) &&
            sanitizedFallback.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
            (static_cast<UINT>(sanitizedFallback.Buffer.Flags) & kScarlettBufferSrvFlagStridedTyped) != 0u) {
            fallbackDesc = pc_compat::ReconcileDesktopSrvDesc(
                *self->desktop.Get(), resource, &sanitizedFallback, reconciledFallback);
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
        D3D12_RESOURCE_DESC rdesc{};
        if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc)) {
            ClampSrvDescToResource(rdesc, translated);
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
        if (desc && FastSehCopyCurrentProcessMemory(&sanitizedFallback, desc, sizeof(sanitizedFallback)) &&
            sanitizedFallback.ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
            (static_cast<UINT>(sanitizedFallback.Buffer.Flags) & kScarlettBufferUavFlagStridedTyped) != 0u) {
            fallbackDesc = pc_compat::ReconcileDesktopUavDesc(
                *self->desktop.Get(), resource, &sanitizedFallback, reconciledFallback);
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
        D3D12_RESOURCE_DESC rdesc{};
        if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc)) {
            ClampUavDescToResourceLocal(rdesc, translated);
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
    if (!self) {
        return;
    }
    if (!self->descriptors) {
        self->desktop->CreateRenderTargetView(pc_compat::ScarlettResource::Unwrap(resource), desc, dest);
        return;
    }
    D3D12_RENDER_TARGET_VIEW_DESC translated{};
    const D3D12_RENDER_TARGET_VIEW_DESC* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        {
            const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                translated.Format, ScarlettFormatUse::RenderTarget);
            if (mapped != translated.Format) {
                translated.Format = mapped;
            }
        }
        D3D12_RESOURCE_DESC rdesc{};
        if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc)) {
            ClampRtvDescToResourceLocal(rdesc, translated);
        }
        effectiveDesc = &translated;
    }
    const HRESULT hr = self->descriptors->CreateRenderTargetView(resource, effectiveDesc, dest);
    if (FAILED(hr) || Enabled(L"PC_COMPAT_D3D12_TRACE_ATTACHMENT_WRITES")) {
        D3D12_RENDER_TARGET_VIEW_DESC snapshot{};
        const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
        pc_compat::Trace("[pc_compat] Scarlett attachment write kind=RTV title=0x%llX resource=%p "
                         "desc=%p descReadable=%u viewFormat=%u viewDimension=%u hr=0x%08lX",
                         static_cast<unsigned long long>(dest.ptr), resource, desc,
                         readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                         static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE CreateDepthStencilViewSafe(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!self) {
        return;
    }
    if (!self->descriptors) {
        self->desktop->CreateDepthStencilView(pc_compat::ScarlettResource::Unwrap(resource), desc, dest);
        return;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC translated{};
    const D3D12_DEPTH_STENCIL_VIEW_DESC* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        {
            const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                translated.Format, ScarlettFormatUse::DepthStencil);
            if (mapped != translated.Format) {
                translated.Format = mapped;
            }
        }
        D3D12_RESOURCE_DESC rdesc{};
        if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc)) {
            ClampDsvDescToResourceLocal(rdesc, translated);
        }
        effectiveDesc = &translated;
    }
    const HRESULT hr = self->descriptors->CreateDepthStencilView(resource, effectiveDesc, dest);
    if (FAILED(hr) || Enabled(L"PC_COMPAT_D3D12_TRACE_ATTACHMENT_WRITES")) {
        D3D12_DEPTH_STENCIL_VIEW_DESC snapshot{};
        const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
        pc_compat::Trace("[pc_compat] Scarlett attachment write kind=DSV title=0x%llX resource=%p "
                         "desc=%p descReadable=%u viewFormat=%u viewDimension=%u hr=0x%08lX",
                         static_cast<unsigned long long>(dest.ptr), resource, desc,
                         readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                         static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr));
    }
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
    const HRESULT regHr = dir->RegisterHeapRun(alloc);
    if (SUCCEEDED(regHr) || regHr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
        return true;
    }
    return false;
}

} // namespace pc_compat::d3d12_internal
