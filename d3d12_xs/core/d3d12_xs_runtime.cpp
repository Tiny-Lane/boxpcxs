#include "d3d12_xs_internal.h"

#include <csignal>
#include <cstdarg>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <tlhelp32.h>

namespace pc_compat::d3d12_internal {

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;

namespace {

HRESULT LastWin32Failure() noexcept
{
    const DWORD error = GetLastError();
    return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error);
}

struct PinnedModuleResult {
    HRESULT status = E_FAIL;
    HMODULE module = nullptr;
};

PinnedModuleResult LoadSystem32PinnedModule(const wchar_t* dllFileName) noexcept
{
    wchar_t path[MAX_PATH];
    const UINT sysDirLen = GetSystemDirectoryW(path, ARRAYSIZE(path));
    if (sysDirLen == 0) {
        return {LastWin32Failure(), nullptr};
    }

    const size_t nameLen = std::wcslen(dllFileName);
    // Need space for backslash, dllFileName, and terminating NUL.
    if (static_cast<size_t>(sysDirLen) + 1u + nameLen + 1u > ARRAYSIZE(path)) {
        return {HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER), nullptr};
    }

    path[sysDirLen] = L'\\';
    std::wmemcpy(path + sysDirLen + 1u, dllFileName, nameLen + 1u);

    const HMODULE loaded = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) {
        return {LastWin32Failure(), nullptr};
    }

    // Pin System32 module because returned Desktop D3D12/DXGI COM objects can outlive d3d12_xs.dll.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(loaded),
            &pinned)) {
        const HRESULT err = LastWin32Failure();
        FreeLibrary(loaded);
        return {err, nullptr};
    }
    FreeLibrary(loaded);
    return {S_OK, pinned};
}

DesktopRuntime LoadDesktopRuntime() noexcept
{
    DesktopRuntime rt{};

    const PinnedModuleResult d3d12 = LoadSystem32PinnedModule(L"d3d12.dll");
    rt.d3d12LoadStatus = d3d12.status;
    if (SUCCEEDED(d3d12.status) && d3d12.module) {
        rt.serializeRootSignature = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
            GetProcAddress(d3d12.module, "D3D12SerializeVersionedRootSignature"));
        rt.createRootSignatureDeserializer = std::bit_cast<PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER>(
            GetProcAddress(d3d12.module, "D3D12CreateRootSignatureDeserializer"));
        rt.createVersionedRootSignatureDeserializer = std::bit_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER>(
            GetProcAddress(d3d12.module, "D3D12CreateVersionedRootSignatureDeserializer"));
        rt.createDevice = std::bit_cast<PFN_D3D12_CREATE_DEVICE>(
            GetProcAddress(d3d12.module, "D3D12CreateDevice"));
        rt.getDebugInterface = std::bit_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(
            GetProcAddress(d3d12.module, "D3D12GetDebugInterface"));
    }

    const PinnedModuleResult dxgi = LoadSystem32PinnedModule(L"dxgi.dll");
    rt.dxgiLoadStatus = dxgi.status;
    if (SUCCEEDED(dxgi.status) && dxgi.module) {
        rt.createDxgiFactory2 = std::bit_cast<PFN_CREATE_DXGI_FACTORY_2>(
            GetProcAddress(dxgi.module, "CreateDXGIFactory2"));
        rt.createDxgiFactory1 = std::bit_cast<PFN_CREATE_DXGI_FACTORY_1>(
            GetProcAddress(dxgi.module, "CreateDXGIFactory1"));
    }

    return rt;
}

// ---------------------------------------------------------------------------
// Verified Workspace DXGI Format Mapping (aligned with ttdb_texture_db.cpp)
// ---------------------------------------------------------------------------

static_assert(DXGI_FORMAT_R16G16B16A16_FLOAT == 10);
static_assert(DXGI_FORMAT_R16G16B16A16_UNORM == 11);
static_assert(DXGI_FORMAT_R10G10B10A2_UNORM == 24);
static_assert(DXGI_FORMAT_R8G8B8A8_UNORM == 28);
static_assert(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB == 29);
static_assert(DXGI_FORMAT_R16G16_FLOAT == 34);
static_assert(DXGI_FORMAT_R32_FLOAT == 41);
static_assert(DXGI_FORMAT_R8G8_UNORM == 49);
static_assert(DXGI_FORMAT_R16_FLOAT == 54);
static_assert(DXGI_FORMAT_R16_UNORM == 56);
static_assert(DXGI_FORMAT_R8_UNORM == 61);
static_assert(DXGI_FORMAT_A8_UNORM == 65);
static_assert(DXGI_FORMAT_BC1_UNORM == 71);
static_assert(DXGI_FORMAT_BC1_UNORM_SRGB == 72);
static_assert(DXGI_FORMAT_BC2_TYPELESS == 73);
static_assert(DXGI_FORMAT_BC2_UNORM == 74);
static_assert(DXGI_FORMAT_BC2_UNORM_SRGB == 75);
static_assert(DXGI_FORMAT_BC3_UNORM == 77);
static_assert(DXGI_FORMAT_BC3_UNORM_SRGB == 78);
static_assert(DXGI_FORMAT_BC4_UNORM == 80);
static_assert(DXGI_FORMAT_BC4_SNORM == 81);
static_assert(DXGI_FORMAT_BC5_UNORM == 83);
static_assert(DXGI_FORMAT_BC5_SNORM == 84);
static_assert(DXGI_FORMAT_B8G8R8A8_UNORM == 87);
static_assert(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB == 91);
static_assert(DXGI_FORMAT_BC6H_UF16 == 95);
static_assert(DXGI_FORMAT_BC6H_SF16 == 96);
static_assert(DXGI_FORMAT_BC7_UNORM == 98);
static_assert(DXGI_FORMAT_BC7_UNORM_SRGB == 99);

void PopulateWorkspaceDxgiFormatMetadata(
    DXGI_FORMAT format,
    D3D12XBOX_DXGI_FORMAT_INFO& outInfo) noexcept
{
    outInfo = {};
    outInfo.InputFormat = format;
    outInfo.ConcreteDesktopFormat = format;
    outInfo.IsRecognizedWorkspaceFormat = TRUE;

    switch (format) {
    // Block-compressed formats (BC1..BC7) verified in ttdb_texture_db.cpp
    case DXGI_FORMAT_BC1_UNORM:      // 71
        outInfo.BytesPerElementOrBlock = 8u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = FALSE;
        break;
    case DXGI_FORMAT_BC1_UNORM_SRGB: // 72
        outInfo.BytesPerElementOrBlock = 8u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = TRUE;
        break;
    case DXGI_FORMAT_BC2_TYPELESS:   // 73 -> concrete BC2_UNORM (74)
        outInfo.ConcreteDesktopFormat = DXGI_FORMAT_BC2_UNORM;
        outInfo.BytesPerElementOrBlock = 16u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = FALSE;
        break;
    case DXGI_FORMAT_BC2_UNORM:      // 74
        outInfo.BytesPerElementOrBlock = 16u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = FALSE;
        break;
    case DXGI_FORMAT_BC2_UNORM_SRGB: // 75
        outInfo.BytesPerElementOrBlock = 16u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = TRUE;
        break;
    case DXGI_FORMAT_BC3_UNORM:      // 77
        outInfo.BytesPerElementOrBlock = 16u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = FALSE;
        break;
    case DXGI_FORMAT_BC3_UNORM_SRGB: // 78
        outInfo.BytesPerElementOrBlock = 16u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = TRUE;
        break;
    case DXGI_FORMAT_BC4_UNORM:      // 80
    case DXGI_FORMAT_BC4_SNORM:      // 81
        outInfo.BytesPerElementOrBlock = 8u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = FALSE;
        break;
    case DXGI_FORMAT_BC5_UNORM:      // 83
    case DXGI_FORMAT_BC5_SNORM:      // 84
    case DXGI_FORMAT_BC6H_UF16:      // 95
    case DXGI_FORMAT_BC6H_SF16:      // 96
    case DXGI_FORMAT_BC7_UNORM:      // 98
        outInfo.BytesPerElementOrBlock = 16u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = FALSE;
        break;
    case DXGI_FORMAT_BC7_UNORM_SRGB: // 99
        outInfo.BytesPerElementOrBlock = 16u;
        outInfo.IsBlockCompressed = TRUE;
        outInfo.IsSrgb = TRUE;
        break;

    // Uncompressed 64bpp (8 bytes/pixel)
    case DXGI_FORMAT_R16G16B16A16_FLOAT: // 10
    case DXGI_FORMAT_R16G16B16A16_UNORM: // 11
        outInfo.BytesPerElementOrBlock = 8u;
        outInfo.IsBlockCompressed = FALSE;
        outInfo.IsSrgb = FALSE;
        break;

    // Uncompressed 32bpp (4 bytes/pixel)
    case DXGI_FORMAT_R10G10B10A2_UNORM:  // 24
    case DXGI_FORMAT_R8G8B8A8_UNORM:     // 28
    case DXGI_FORMAT_R16G16_FLOAT:       // 34
    case DXGI_FORMAT_R32_FLOAT:          // 41
    case DXGI_FORMAT_B8G8R8A8_UNORM:     // 87
        outInfo.BytesPerElementOrBlock = 4u;
        outInfo.IsBlockCompressed = FALSE;
        outInfo.IsSrgb = FALSE;
        break;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: // 29
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: // 91
        outInfo.BytesPerElementOrBlock = 4u;
        outInfo.IsBlockCompressed = FALSE;
        outInfo.IsSrgb = TRUE;
        break;

    // Uncompressed 16bpp (2 bytes/pixel)
    case DXGI_FORMAT_R8G8_UNORM:  // 49
    case DXGI_FORMAT_R16_FLOAT:   // 54
    case DXGI_FORMAT_R16_UNORM:   // 56
        outInfo.BytesPerElementOrBlock = 2u;
        outInfo.IsBlockCompressed = FALSE;
        outInfo.IsSrgb = FALSE;
        break;

    // Uncompressed 8bpp (1 byte/pixel)
    case DXGI_FORMAT_R8_UNORM:    // 61
    case DXGI_FORMAT_A8_UNORM:    // 65
        outInfo.BytesPerElementOrBlock = 1u;
        outInfo.IsBlockCompressed = FALSE;
        outInfo.IsSrgb = FALSE;
        break;

    default:
        outInfo.IsRecognizedWorkspaceFormat = FALSE;
        break;
    }
}

bool HashUmaBytesDirect(const void* src, SIZE_T bytes, UINT64& outHash, bool& outHasNonZero) noexcept
{
    __try {
        constexpr UINT64 kFnvOffset = 14695981039346656037ull;
        constexpr UINT64 kFnvPrime = 1099511628211ull;
        const auto* p = static_cast<const unsigned char*>(src);
        UINT64 hash = kFnvOffset;
        UINT64 orAcc = 0ull;
        SIZE_T i = 0u;
        const SIZE_T unrollEnd = bytes & ~static_cast<SIZE_T>(31u);
        while (i < unrollEnd) {
            UINT64 w0 = 0ull;
            UINT64 w1 = 0ull;
            UINT64 w2 = 0ull;
            UINT64 w3 = 0ull;
            std::memcpy(&w0, p + i, sizeof(w0));
            std::memcpy(&w1, p + i + 8u, sizeof(w1));
            std::memcpy(&w2, p + i + 16u, sizeof(w2));
            std::memcpy(&w3, p + i + 24u, sizeof(w3));
            orAcc |= (w0 | w1 | w2 | w3);
            hash ^= w0;
            hash *= kFnvPrime;
            hash ^= w1;
            hash *= kFnvPrime;
            hash ^= w2;
            hash *= kFnvPrime;
            hash ^= w3;
            hash *= kFnvPrime;
            i += 32u;
        }
        const SIZE_T fullEnd = bytes & ~static_cast<SIZE_T>(7u);
        while (i < fullEnd) {
            UINT64 w = 0ull;
            std::memcpy(&w, p + i, sizeof(w));
            orAcc |= w;
            hash ^= w;
            hash *= kFnvPrime;
            i += sizeof(w);
        }
        while (i < bytes) {
            const UINT64 b = static_cast<UINT64>(p[i]);
            orAcc |= b;
            hash ^= b;
            hash *= kFnvPrime;
            ++i;
        }
        hash ^= static_cast<UINT64>(bytes);
        hash *= kFnvPrime;
        outHash = hash;
        outHasNonZero = (orAcc != 0ull);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outHash = 0ull;
        outHasNonZero = false;
        return false;
    }
}

// Lock-free per-format capability cache for SanitizeMockResourceDesc on the primary
// production device (DXGI_FORMAT values < 256). Avoids repeating 3-7 CheckFeatureSupport
// COM calls on every resource creation. Multi-device test processes bypass this cache.
enum : uint32_t {
    kFmtCacheSupportValid = 1u << 0u,
    kFmtCacheDepthStencil = 1u << 1u,
    kFmtCacheRenderTarget = 1u << 2u,
    kFmtCacheTypedUavStore = 1u << 3u,
    kFmtCacheMsaaValid = 1u << 4u,
    kFmtCacheMsaa2x = 1u << 5u,
    kFmtCacheMsaa4x = 1u << 6u,
    kFmtCacheMsaa8x = 1u << 7u,
    kFmtCacheMsaa16x = 1u << 8u,
};

struct PrimaryDeviceFormatCache {
    std::atomic<ID3D12Device*> device{nullptr};
    std::array<std::atomic<uint32_t>, 256u> flags{};

    bool MatchesDevice(ID3D12Device* dev) noexcept
    {
        if (!dev || ShouldBypassEnvVarCache()) {
            return false;
        }
        ID3D12Device* cur = device.load(std::memory_order_acquire);
        if (cur == dev) {
            return true;
        }
        if (cur != nullptr) {
            return false;
        }
        ID3D12Device* expected = nullptr;
        return device.compare_exchange_strong(expected, dev, std::memory_order_acq_rel, std::memory_order_acquire) ||
               expected == dev;
    }

    uint32_t QueryFormatBits(ID3D12Device& dev, DXGI_FORMAT fmt) noexcept
    {
        if (fmt == DXGI_FORMAT_UNKNOWN) {
            return 0u;
        }
        const UINT idx = static_cast<UINT>(fmt);
        const bool canCache = (idx < flags.size()) && MatchesDevice(&dev);
        if (canCache) {
            const uint32_t cached = flags[idx].load(std::memory_order_acquire);
            if ((cached & kFmtCacheSupportValid) != 0u) {
                return cached;
            }
        }
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        support.Format = fmt;
        uint32_t bits = kFmtCacheSupportValid;
        if (SUCCEEDED(dev.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))) {
            if ((support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) != 0u) {
                bits |= kFmtCacheDepthStencil;
            }
            if ((support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0u) {
                bits |= kFmtCacheRenderTarget;
            }
            if ((support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0u &&
                (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0u) {
                bits |= kFmtCacheTypedUavStore;
            }
        }
        if (canCache) {
            flags[idx].fetch_or(bits, std::memory_order_release);
        }
        return bits;
    }

    bool QueryMsaaSampleCount(ID3D12Device& dev, DXGI_FORMAT fmt, UINT sampleCount) noexcept
    {
        if (fmt == DXGI_FORMAT_UNKNOWN || sampleCount <= 1u) {
            return false;
        }
        auto queryDirect = [&](UINT count) noexcept -> bool {
            D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{};
            levels.Format = fmt;
            levels.SampleCount = count;
            return SUCCEEDED(dev.CheckFeatureSupport(
                       D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels))) &&
                   levels.NumQualityLevels > 0u;
        };
        const UINT idx = static_cast<UINT>(fmt);
        const bool standardCount = (sampleCount == 2u || sampleCount == 4u || sampleCount == 8u || sampleCount == 16u);
        if (!standardCount || idx >= flags.size() || !MatchesDevice(&dev)) {
            return queryDirect(sampleCount);
        }
        uint32_t cached = flags[idx].load(std::memory_order_acquire);
        if ((cached & kFmtCacheMsaaValid) == 0u) {
            uint32_t msaaBits = kFmtCacheMsaaValid;
            if (queryDirect(2u)) msaaBits |= kFmtCacheMsaa2x;
            if (queryDirect(4u)) msaaBits |= kFmtCacheMsaa4x;
            if (queryDirect(8u)) msaaBits |= kFmtCacheMsaa8x;
            if (queryDirect(16u)) msaaBits |= kFmtCacheMsaa16x;
            cached = flags[idx].fetch_or(msaaBits, std::memory_order_acq_rel) | msaaBits;
        }
        switch (sampleCount) {
        case 2u: return (cached & kFmtCacheMsaa2x) != 0u;
        case 4u: return (cached & kFmtCacheMsaa4x) != 0u;
        case 8u: return (cached & kFmtCacheMsaa8x) != 0u;
        case 16u: return (cached & kFmtCacheMsaa16x) != 0u;
        default: return false;
        }
    }
};

PrimaryDeviceFormatCache& GetPrimaryFormatCache() noexcept
{
    static PrimaryDeviceFormatCache s_cache{};
    return s_cache;
}

// Atomic count mirroring ActivePassForensicsStore::loggedPsos.size() so TraceOnBind and
// RecordStream skip locking once the 24-PSO sample cap is reached (or when trace is off).
std::atomic<uint32_t>& ActivePassLoggedCount() noexcept
{
    static std::atomic<uint32_t> s_logged{0u};
    return s_logged;
}

} // namespace

// ---------------------------------------------------------------------------
// Desktop Runtime Loading & Cross-TU Utilities
// ---------------------------------------------------------------------------

const DesktopRuntime& Runtime() noexcept
{
    static const DesktopRuntime runtime = LoadDesktopRuntime();
    return runtime;
}

DXGI_FORMAT ResolveMockQueryFormat(DXGI_FORMAT format, bool forDepthStencil, bool forUav) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R24G8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R32_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_D32_FLOAT : (forUav ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_FLOAT);
    case DXGI_FORMAT_R16_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_D16_UNORM : (forUav ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R16_FLOAT);
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC7_TYPELESS:
        return DXGI_FORMAT_UNKNOWN;
    default:
        return format;
    }
}

DXGI_FORMAT TranslateScarlettFormatToDesktop(DXGI_FORMAT format, ScarlettFormatUse use) noexcept
{
    switch (static_cast<UINT>(format)) {
    case kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT:
    case kScarlettDxgiFormatR10G10B10_6E4_A2_FLOAT:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case kScarlettDxgiFormatD16_UNORM_S8_UINT:
        if (use == ScarlettFormatUse::DepthStencil) {
            return DXGI_FORMAT_D24_UNORM_S8_UINT;
        }
        if (use == ScarlettFormatUse::ShaderResource) {
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        }
        return DXGI_FORMAT_R24G8_TYPELESS;
    case kScarlettDxgiFormatR16_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case kScarlettDxgiFormatX16_TYPELESS_G8_UINT:
        return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    default:
        return format;
    }
}

D3D12_RESOURCE_DESC SanitizeMockResourceDesc(ID3D12Device& device, const D3D12_RESOURCE_DESC& desc) noexcept
{
    D3D12_RESOURCE_DESC native = desc;
    native.Format = TranslateScarlettFormatToDesktop(native.Format, ScarlettFormatUse::Resource);
    native.Alignment = 0;
    native.SampleDesc = {1u, 0u};
    if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        native.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(desc.Flags) & static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        return native;
    }

    native.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    constexpr UINT kDesktopResourceFlagsMask =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    UINT flags = static_cast<UINT>(desc.Flags) & kDesktopResourceFlagsMask;

    if (native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                    D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }
    if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    } else {
        flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }

    auto& fmtCache = GetPrimaryFormatCache();

    // Promote legacy/console-only RT/UAV formats to desktop-supported stand-ins
    // before capability-based flag stripping, matching Scarlett resource format policy.
    if (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        const bool wantRt = (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u;
        const bool wantUav = (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u;
        if (native.Format == DXGI_FORMAT_B4G4R4A4_UNORM ||
            native.Format == DXGI_FORMAT_B5G5R5A1_UNORM) {
            const uint32_t bits = fmtCache.QueryFormatBits(device, native.Format);
            const bool hasRt = (bits & kFmtCacheRenderTarget) != 0u;
            const bool hasUav = (bits & kFmtCacheTypedUavStore) != 0u;
            if ((wantRt && !hasRt) || (wantUav && !hasUav)) {
                native.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        } else if (native.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
            const uint32_t bits = fmtCache.QueryFormatBits(device, native.Format);
            const bool hasRt = (bits & kFmtCacheRenderTarget) != 0u;
            const bool hasUav = (bits & kFmtCacheTypedUavStore) != 0u;
            if ((wantRt && !hasRt) || (wantUav && !hasUav)) {
                const uint32_t r11Bits = fmtCache.QueryFormatBits(device, DXGI_FORMAT_R11G11B10_FLOAT);
                const bool r11HasRt = (r11Bits & kFmtCacheRenderTarget) != 0u;
                const bool r11HasUav = (r11Bits & kFmtCacheTypedUavStore) != 0u;
                native.Format = ((!wantRt || r11HasRt) && (!wantUav || r11HasUav))
                    ? DXGI_FORMAT_R11G11B10_FLOAT
                    : DXGI_FORMAT_R16G16B16A16_FLOAT;
            }
        }
    }

    if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        const DXGI_FORMAT dsFormat = ResolveMockQueryFormat(native.Format, /*forDepthStencil=*/true, /*forUav=*/false);
        if ((fmtCache.QueryFormatBits(device, dsFormat) & kFmtCacheDepthStencil) == 0u) {
            flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
        }
    }
    if (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
        const DXGI_FORMAT rtFormat = ResolveMockQueryFormat(native.Format, /*forDepthStencil=*/false, /*forUav=*/false);
        if ((fmtCache.QueryFormatBits(device, rtFormat) & kFmtCacheRenderTarget) == 0u) {
            flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        }
    }
    if (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
        const DXGI_FORMAT uavFormat = ResolveMockQueryFormat(native.Format, /*forDepthStencil=*/false, /*forUav=*/true);
        if ((fmtCache.QueryFormatBits(device, uavFormat) & kFmtCacheTypedUavStore) == 0u) {
            flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        }
    }

    if (native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        desc.SampleDesc.Count > 1u &&
        (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) {
        const bool isDepth = (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        const DXGI_FORMAT msFormat = ResolveMockQueryFormat(native.Format, isDepth, /*forUav=*/false);
        if (msFormat != DXGI_FORMAT_UNKNOWN) {
            auto supportsSampleCount = [&](UINT count) noexcept -> bool {
                return fmtCache.QueryMsaaSampleCount(device, msFormat, count);
            };
            UINT selectedCount = 1u;
            if (supportsSampleCount(desc.SampleDesc.Count)) {
                selectedCount = desc.SampleDesc.Count;
            } else {
                for (const UINT candidate : {16u, 8u, 4u, 2u}) {
                    if (candidate < desc.SampleDesc.Count && supportsSampleCount(candidate)) {
                        selectedCount = candidate;
                        break;
                    }
                }
            }
            if (selectedCount > 1u) {
                native.SampleDesc = {selectedCount, 0u};
                native.MipLevels = 1u;
                // Desktop D3D12 forbids ALLOW_UNORDERED_ACCESS on multisampled textures.
                flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            }
        }
    }

    native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    return native;
}

void MarkScarlettClearResource(IUnknown* object)
{
    ComPtr<ID3D12Resource> resource;
    if (object && SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(resource.GetAddressOf())))) {
        const UINT tag = 1;
        resource->SetPrivateData(kScarlettClearRestoreCommon, sizeof(tag), &tag);
    }
}

bool ComputeFastUmaHash64(const void* src, SIZE_T bytes, UINT64& outHash, bool& outHasNonZero) noexcept
{
    outHash = 0ull;
    outHasNonZero = false;
    if (!src || bytes == 0u || !pc_compat::IsUmaRangeReadable(src, bytes)) {
        return false;
    }
    return HashUmaBytesDirect(src, bytes, outHash, outHasNonZero);
}

bool IsWritableCompletionQword(UINT64 resolvedAddress) noexcept
{
    return FastQueryWritableCompletionQword(resolvedAddress);
}

// ---------------------------------------------------------------------------
// COM Proxy Wrapper for Xbox-Specific Device IIDs
// ---------------------------------------------------------------------------

XboxDeviceProxy::XboxDeviceProxy(
    ComPtr<ID3D12Device> desktopDevice,
    const D3D12XBOX_CREATE_DEVICE_PARAMETERS& createParams,
    const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS& vmParams,
    D3D_FEATURE_LEVEL negotiatedLevel,
    bool isWarpFallback) noexcept
    : refCount_(1u)
    , realDevice_(std::move(desktopDevice))
    , createParams_(createParams)
    , vmParams_(vmParams)
    , negotiatedLevel_(negotiatedLevel)
    , isWarpFallback_(isWarpFallback)
{
}

// IUnknown
HRESULT STDMETHODCALLTYPE XboxDeviceProxy::QueryInterface(REFIID riid, void** ppvObject)
{
    if (!ppvObject) {
        return E_POINTER;
    }
    *ppvObject = nullptr;

    if (IsEqualIID(riid, __uuidof(IUnknown)) ||
        IsEqualIID(riid, __uuidof(ID3D12Object)) ||
        IsEqualIID(riid, __uuidof(ID3D12Device)) ||
        IsEqualIID(riid, IID_ID3D12XboxDeviceCompat) ||
        IsEqualIID(riid, IID_ID3D12DeviceX)) {
        *ppvObject = static_cast<ID3D12XboxDeviceCompat*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE XboxDeviceProxy::AddRef()
{
    return refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE XboxDeviceProxy::Release()
{
    const ULONG remaining = refCount_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
        delete this;
    }
    return remaining;
}

// ID3D12Object
HRESULT STDMETHODCALLTYPE XboxDeviceProxy::GetPrivateData(REFGUID guid, UINT* pDataSize, void* pData)
{
    return realDevice_->GetPrivateData(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::SetPrivateData(REFGUID guid, UINT DataSize, const void* pData)
{
    return realDevice_->SetPrivateData(guid, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::SetPrivateDataInterface(REFGUID guid, const IUnknown* pData)
{
    return realDevice_->SetPrivateDataInterface(guid, pData);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::SetName(LPCWSTR Name)
{
    return realDevice_->SetName(Name);
}

// ID3D12Device
UINT STDMETHODCALLTYPE XboxDeviceProxy::GetNodeCount()
{
    return realDevice_->GetNodeCount();
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateCommandQueue(
    const D3D12_COMMAND_QUEUE_DESC* pDesc,
    REFIID riid,
    void** ppCommandQueue)
{
    return realDevice_->CreateCommandQueue(pDesc, riid, ppCommandQueue);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateCommandAllocator(
    D3D12_COMMAND_LIST_TYPE type,
    REFIID riid,
    void** ppCommandAllocator)
{
    return realDevice_->CreateCommandAllocator(type, riid, ppCommandAllocator);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateGraphicsPipelineState(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc,
    REFIID riid,
    void** ppPipelineState)
{
    return realDevice_->CreateGraphicsPipelineState(pDesc, riid, ppPipelineState);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateComputePipelineState(
    const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc,
    REFIID riid,
    void** ppPipelineState)
{
    return realDevice_->CreateComputePipelineState(pDesc, riid, ppPipelineState);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateCommandList(
    UINT nodeMask,
    D3D12_COMMAND_LIST_TYPE type,
    ID3D12CommandAllocator* pCommandAllocator,
    ID3D12PipelineState* pInitialState,
    REFIID riid,
    void** ppCommandList)
{
    return realDevice_->CreateCommandList(
        nodeMask, type, pCommandAllocator, pInitialState, riid, ppCommandList);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CheckFeatureSupport(
    D3D12_FEATURE Feature,
    void* pFeatureSupportData,
    UINT FeatureSupportDataSize)
{
    return realDevice_->CheckFeatureSupport(Feature, pFeatureSupportData, FeatureSupportDataSize);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateDescriptorHeap(
    const D3D12_DESCRIPTOR_HEAP_DESC* pDescriptorHeapDesc,
    REFIID riid,
    void** ppvHeap)
{
    return realDevice_->CreateDescriptorHeap(pDescriptorHeapDesc, riid, ppvHeap);
}

UINT STDMETHODCALLTYPE XboxDeviceProxy::GetDescriptorHandleIncrementSize(
    D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType)
{
    return realDevice_->GetDescriptorHandleIncrementSize(DescriptorHeapType);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateRootSignature(
    UINT nodeMask,
    const void* pBlobWithRootSignature,
    SIZE_T blobLengthInBytes,
    REFIID riid,
    void** ppvRootSignature)
{
    return realDevice_->CreateRootSignature(
        nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature);
}

void STDMETHODCALLTYPE XboxDeviceProxy::CreateConstantBufferView(
    const D3D12_CONSTANT_BUFFER_VIEW_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    realDevice_->CreateConstantBufferView(pDesc, DestDescriptor);
}

void STDMETHODCALLTYPE XboxDeviceProxy::CreateShaderResourceView(
    ID3D12Resource* pResource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    realDevice_->CreateShaderResourceView(pResource, pDesc, DestDescriptor);
}

void STDMETHODCALLTYPE XboxDeviceProxy::CreateUnorderedAccessView(
    ID3D12Resource* pResource,
    ID3D12Resource* pCounterResource,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    realDevice_->CreateUnorderedAccessView(pResource, pCounterResource, pDesc, DestDescriptor);
}

void STDMETHODCALLTYPE XboxDeviceProxy::CreateRenderTargetView(
    ID3D12Resource* pResource,
    const D3D12_RENDER_TARGET_VIEW_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    realDevice_->CreateRenderTargetView(pResource, pDesc, DestDescriptor);
}

void STDMETHODCALLTYPE XboxDeviceProxy::CreateDepthStencilView(
    ID3D12Resource* pResource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    realDevice_->CreateDepthStencilView(pResource, pDesc, DestDescriptor);
}

void STDMETHODCALLTYPE XboxDeviceProxy::CreateSampler(
    const D3D12_SAMPLER_DESC* pDesc,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    realDevice_->CreateSampler(pDesc, DestDescriptor);
}

void STDMETHODCALLTYPE XboxDeviceProxy::CopyDescriptors(
    UINT NumDestDescriptorRanges,
    const D3D12_CPU_DESCRIPTOR_HANDLE* pDestDescriptorRangeStarts,
    const UINT* pDestDescriptorRangeSizes,
    UINT NumSrcDescriptorRanges,
    const D3D12_CPU_DESCRIPTOR_HANDLE* pSrcDescriptorRangeStarts,
    const UINT* pSrcDescriptorRangeSizes,
    D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType)
{
    realDevice_->CopyDescriptors(
        NumDestDescriptorRanges,
        pDestDescriptorRangeStarts,
        pDestDescriptorRangeSizes,
        NumSrcDescriptorRanges,
        pSrcDescriptorRangeStarts,
        pSrcDescriptorRangeSizes,
        DescriptorHeapsType);
}

void STDMETHODCALLTYPE XboxDeviceProxy::CopyDescriptorsSimple(
    UINT NumDescriptors,
    D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart,
    D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart,
    D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType)
{
    realDevice_->CopyDescriptorsSimple(
        NumDescriptors, DestDescriptorRangeStart, SrcDescriptorRangeStart, DescriptorHeapsType);
}

D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE XboxDeviceProxy::GetResourceAllocationInfo(
    UINT visibleMask,
    UINT numResourceDescs,
    const D3D12_RESOURCE_DESC* pResourceDescs)
{
    return realDevice_->GetResourceAllocationInfo(visibleMask, numResourceDescs, pResourceDescs);
}

D3D12_HEAP_PROPERTIES STDMETHODCALLTYPE XboxDeviceProxy::GetCustomHeapProperties(
    UINT nodeMask,
    D3D12_HEAP_TYPE heapType)
{
    return realDevice_->GetCustomHeapProperties(nodeMask, heapType);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateCommittedResource(
    const D3D12_HEAP_PROPERTIES* pHeapProperties,
    D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialResourceState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riidResource,
    void** ppvResource)
{
    return realDevice_->CreateCommittedResource(
        pHeapProperties,
        HeapFlags,
        pDesc,
        InitialResourceState,
        pOptimizedClearValue,
        riidResource,
        ppvResource);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateHeap(
    const D3D12_HEAP_DESC* pDesc,
    REFIID riid,
    void** ppvHeap)
{
    return realDevice_->CreateHeap(pDesc, riid, ppvHeap);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreatePlacedResource(
    ID3D12Heap* pHeap,
    UINT64 HeapOffset,
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riid,
    void** ppvResource)
{
    return realDevice_->CreatePlacedResource(
        pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateReservedResource(
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riid,
    void** ppvResource)
{
    return realDevice_->CreateReservedResource(
        pDesc, InitialState, pOptimizedClearValue, riid, ppvResource);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateSharedHandle(
    ID3D12DeviceChild* pObject,
    const SECURITY_ATTRIBUTES* pAttributes,
    DWORD Access,
    LPCWSTR Name,
    HANDLE* pHandle)
{
    return realDevice_->CreateSharedHandle(pObject, pAttributes, Access, Name, pHandle);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::OpenSharedHandle(
    HANDLE NTHandle,
    REFIID riid,
    void** ppvObj)
{
    return realDevice_->OpenSharedHandle(NTHandle, riid, ppvObj);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::OpenSharedHandleByName(
    LPCWSTR Name,
    DWORD Access,
    HANDLE* pNTHandle)
{
    return realDevice_->OpenSharedHandleByName(Name, Access, pNTHandle);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::MakeResident(
    UINT NumObjects,
    ID3D12Pageable* const* ppObjects)
{
    return realDevice_->MakeResident(NumObjects, ppObjects);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::Evict(
    UINT NumObjects,
    ID3D12Pageable* const* ppObjects)
{
    return realDevice_->Evict(NumObjects, ppObjects);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateFence(
    UINT64 InitialValue,
    D3D12_FENCE_FLAGS Flags,
    REFIID riid,
    void** ppFence)
{
    return realDevice_->CreateFence(InitialValue, Flags, riid, ppFence);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::GetDeviceRemovedReason()
{
    return realDevice_->GetDeviceRemovedReason();
}

void STDMETHODCALLTYPE XboxDeviceProxy::GetCopyableFootprints(
    const D3D12_RESOURCE_DESC* pResourceDesc,
    UINT FirstSubresource,
    UINT NumSubresources,
    UINT64 BaseOffset,
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT* pLayouts,
    UINT* pNumRows,
    UINT64* pRowSizeInBytes,
    UINT64* pTotalBytes)
{
    realDevice_->GetCopyableFootprints(
        pResourceDesc,
        FirstSubresource,
        NumSubresources,
        BaseOffset,
        pLayouts,
        pNumRows,
        pRowSizeInBytes,
        pTotalBytes);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateQueryHeap(
    const D3D12_QUERY_HEAP_DESC* pDesc,
    REFIID riid,
    void** ppvHeap)
{
    return realDevice_->CreateQueryHeap(pDesc, riid, ppvHeap);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::SetStablePowerState(BOOL Enable)
{
    return realDevice_->SetStablePowerState(Enable);
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::CreateCommandSignature(
    const D3D12_COMMAND_SIGNATURE_DESC* pDesc,
    ID3D12RootSignature* pRootSignature,
    REFIID riid,
    void** ppvCommandSignature)
{
    return realDevice_->CreateCommandSignature(pDesc, pRootSignature, riid, ppvCommandSignature);
}

void STDMETHODCALLTYPE XboxDeviceProxy::GetResourceTiling(
    ID3D12Resource* pTiledResource,
    UINT* pNumTilesForEntireResource,
    D3D12_PACKED_MIP_INFO* pPackedMipDesc,
    D3D12_TILE_SHAPE* pStandardTileShapeForNonPackedMips,
    UINT* pNumSubresourceTilings,
    UINT FirstSubresourceTilingToGet,
    D3D12_SUBRESOURCE_TILING* pSubresourceTilingsForNonPackedMips)
{
    realDevice_->GetResourceTiling(
        pTiledResource,
        pNumTilesForEntireResource,
        pPackedMipDesc,
        pStandardTileShapeForNonPackedMips,
        pNumSubresourceTilings,
        FirstSubresourceTilingToGet,
        pSubresourceTilingsForNonPackedMips);
}

LUID STDMETHODCALLTYPE XboxDeviceProxy::GetAdapterLuid()
{
    return realDevice_->GetAdapterLuid();
}

// ID3D12XboxDeviceCompat
HRESULT STDMETHODCALLTYPE XboxDeviceProxy::GetCreateParameters(
    D3D12XBOX_CREATE_DEVICE_PARAMETERS* pOutParams)
{
    if (!pOutParams) {
        return E_POINTER;
    }
    *pOutParams = createParams_;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::GetVirtualMemoryParameters(
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pOutParams)
{
    if (!pOutParams) {
        return E_POINTER;
    }
    *pOutParams = vmParams_;
    return S_OK;
}

BOOL STDMETHODCALLTYPE XboxDeviceProxy::IsWarpFallback()
{
    return isWarpFallback_ ? TRUE : FALSE;
}

D3D_FEATURE_LEVEL STDMETHODCALLTYPE XboxDeviceProxy::GetNegotiatedFeatureLevel()
{
    return negotiatedLevel_;
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::ValidateXboxDxgiFormat(
    DXGI_FORMAT format,
    D3D12XBOX_DXGI_FORMAT_INFO* pOutInfo)
{
    if (!pOutInfo) {
        return E_POINTER;
    }

    PopulateWorkspaceDxgiFormatMetadata(format, *pOutInfo);
    if (pOutInfo->ConcreteDesktopFormat == DXGI_FORMAT_UNKNOWN) {
        return E_INVALIDARG;
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    support.Format = pOutInfo->ConcreteDesktopFormat;
    const HRESULT hr = realDevice_->CheckFeatureSupport(
        D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
    if (SUCCEEDED(hr)) {
        pOutInfo->Support1 = support.Support1;
        pOutInfo->Support2 = support.Support2;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::GetDesktopDevice(REFIID riid, void** ppvDevice)
{
    if (!ppvDevice) {
        return E_POINTER;
    }
    *ppvDevice = nullptr;
    return realDevice_->QueryInterface(riid, ppvDevice);
}

// ---------------------------------------------------------------------------
// ActivePassForensicsStore
// ---------------------------------------------------------------------------

ActivePassForensicsStore& ActivePassForensicsStore::Instance() noexcept
{
    static ActivePassForensicsStore store;
    return store;
}

void ActivePassForensicsStore::RecordStream(const void* titlePso, const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
                                            const void* /*unusedForensics*/) noexcept
{
    if (!titlePso || !stream.pPipelineStateSubobjectStream || stream.SizeInBytes != 0x2B0) {
        return;
    }
    // ActivePassForensicsStore is consumed exclusively by TraceOnBind(), which emits via
    // pc_compat::Trace() for at most 24 PSOs. Skip all stream parsing/SHA-256/mutex work
    // when tracing is disabled or the 24-PSO diagnostic cap has already been filled.
    if (!pc_compat::TraceEnabled() || ActivePassLoggedCount().load(std::memory_order_relaxed) >= 24u) {
        return;
    }
    const auto parsed = pc_compat::ParseScarlettGraphicsPipelineStream(stream);
    if (FAILED(parsed.parseStatus)) {
        return;
    }
    const auto& d = parsed.graphicsDesc;
    const StreamSigKey key{
        d.pRootSignature, d.VS.pShaderBytecode, d.VS.BytecodeLength,
        d.PS.pShaderBytecode, d.PS.BytecodeLength, d.NumRenderTargets,
        d.NumRenderTargets ? static_cast<UINT>(d.RTVFormats[0]) : 0u,
        static_cast<UINT>(d.DSVFormat), d.InputLayout.NumElements};
    try {
        std::shared_ptr<std::vector<std::string>> chunks;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = bySig.find(key);
            if (it != bySig.end()) {
                chunks = it->second;
            }
        }
        if (!chunks) {
            const UINT64 id = seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
            char line[256]{};
            std::snprintf(line, sizeof(line),
                          "seq=%llu root=%p mesh=%u rt=%u rtv0=%u dsv=%u ia=%u",
                          static_cast<unsigned long long>(id), d.pRootSignature,
                          parsed.isMeshShader ? 1u : 0u, d.NumRenderTargets,
                          d.NumRenderTargets ? static_cast<UINT>(d.RTVFormats[0]) : 0u,
                          static_cast<UINT>(d.DSVFormat), d.InputLayout.NumElements);
            chunks = std::make_shared<std::vector<std::string>>(std::vector<std::string>{line});
        }
        std::lock_guard<std::mutex> lock(mutex);
        bySig.emplace(key, chunks);
        byPso[titlePso] = std::move(chunks);
    } catch (...) {
    }
}

void ActivePassForensicsStore::TraceOnBind(const void* titlePso) noexcept
{
    if (!titlePso || !pc_compat::TraceEnabled() || ActivePassLoggedCount().load(std::memory_order_relaxed) >= 24u) {
        return;
    }
    std::shared_ptr<std::vector<std::string>> chunks;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (loggedPsos.size() >= 24u || !loggedPsos.insert(titlePso).second) {
            return;
        }
        ActivePassLoggedCount().store(static_cast<uint32_t>(loggedPsos.size()), std::memory_order_relaxed);
        const auto it = byPso.find(titlePso);
        if (it != byPso.end()) {
            chunks = it->second;
        }
    }
    if (!chunks) {
        pc_compat::Trace("[pc_compat][active_pass] bind pso=%p (no 0x2B0 record)", titlePso);
        return;
    }
    for (const auto& line : *chunks) {
        pc_compat::Trace("[pc_compat][active_pass] bind pso=%p %s", titlePso, line.c_str());
    }
}

// ---------------------------------------------------------------------------
// CachedDeviceFeatures
// ---------------------------------------------------------------------------

namespace {

struct CachedDeviceFeaturesPod {
    LUID adapterLuid{};
    bool depthBoundsSupported = false;
    bool isUma = false;
    bool isCacheCoherentUma = false;
    bool gpuUploadHeapSupported = false;
    UINT64 dedicatedVideoMemoryBytes = 0ull;
    UINT64 sharedSystemMemoryBytes = 0ull;
    D3D12_VARIABLE_SHADING_RATE_TIER vrsTier = D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
    bool vrsAdditionalShadingRates = false;
    bool vrsSumCombinerSupported = false;
    bool valid = false;
};

std::atomic<LONG> g_crashLoggedOnce{0};
std::atomic<LONG> g_inUnhandledCrashFilter{0};
std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_prevUnhandledCrashFilter{nullptr};
std::atomic<ID3D12Device*> g_primaryDesktopDeviceForCrash{nullptr};
std::atomic<uint32_t> g_dredDumpCount{0u};
std::atomic<LONG> g_dredDumpInProgress{0};

void AppendCrashFmt(char* buf, size_t cap, size_t& pos, const char* fmt, ...) noexcept
{
    if (!buf || cap == 0u || pos + 1u >= cap || !fmt) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(buf + pos, cap - pos, fmt, args);
    va_end(args);
    if (n > 0) {
        const size_t avail = cap - 1u - pos;
        const size_t adv = static_cast<size_t>(n);
        pos += (adv < avail) ? adv : avail;
    }
}

__declspec(noinline) bool SafeQueryDeviceRemovedReason(ID3D12Device* dev, HRESULT* outReason) noexcept
{
    if (!dev || !outReason) {
        return false;
    }
    __try {
        *outReason = dev->GetDeviceRemovedReason();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outReason = E_FAIL;
        return false;
    }
}

struct DredReportSink {
    HANDLE fileHandle = INVALID_HANDLE_VALUE;
    char buf[2048]{};
    size_t pos = 0u;

    void Flush() noexcept
    {
        if (pos == 0u) {
            return;
        }
        buf[pos] = '\0';
        if (fileHandle != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fileHandle, buf, static_cast<DWORD>(pos), &written, nullptr);
        }
        OutputDebugStringA(buf);
        pos = 0u;
    }

    void AppendBytes(const char* text, size_t len) noexcept
    {
        if (!text || len == 0u) {
            return;
        }
        if (len >= sizeof(buf) - 1u) {
            Flush();
            if (fileHandle != INVALID_HANDLE_VALUE) {
                DWORD written = 0u;
                WriteFile(fileHandle, text, static_cast<DWORD>(len), &written, nullptr);
            }
            OutputDebugStringA(text);
            return;
        }
        if (pos + len >= sizeof(buf) - 1u) {
            Flush();
        }
        std::memcpy(buf + pos, text, len);
        pos += len;
        buf[pos] = '\0';
    }

    void AppendFmt(const char* fmt, ...) noexcept
    {
        if (!fmt) {
            return;
        }
        char line[1536]{};
        va_list args;
        va_start(args, fmt);
        const int n = std::vsnprintf(line, sizeof(line), fmt, args);
        va_end(args);
        if (n <= 0) {
            return;
        }
        const size_t len = (static_cast<size_t>(n) < sizeof(line) - 1u)
            ? static_cast<size_t>(n)
            : (sizeof(line) - 1u);
        AppendBytes(line, len);
    }
};

const char* DeviceRemovedReasonName(HRESULT hr) noexcept
{
    switch (hr) {
    case S_OK: return "S_OK";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    default: return "OTHER";
    }
}

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
const char* AutoBreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP op) noexcept
{
    switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "CopyTiles";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUnorderedAccessView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BeginSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "EndSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME: return "DecodeFrame";
    case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES: return "ProcessFrames";
    case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT: return "AtomicCopyBufferUINT";
    case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT64: return "AtomicCopyBufferUINT64";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION: return "ResolveSubresourceRegion";
    case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: return "WriteBufferImmediate";
    case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME1: return "DecodeFrame1";
    case D3D12_AUTO_BREADCRUMB_OP_SETPROTECTEDRESOURCESESSION: return "SetProtectedResourceSession";
    case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME2: return "DecodeFrame2";
    case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES1: return "ProcessFrames1";
    case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE: return "BuildRaytracingAS";
    case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO: return "EmitRaytracingASPostbuildInfo";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE: return "CopyRaytracingAS";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS: return "DispatchRays";
    case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND: return "InitializeMetaCommand";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND: return "ExecuteMetaCommand";
    case D3D12_AUTO_BREADCRUMB_OP_ESTIMATEMOTION: return "EstimateMotion";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEMOTIONVECTORHEAP: return "ResolveMotionVectorHeap";
    case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1: return "SetPipelineState1";
    case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEEXTENSIONCOMMAND: return "InitializeExtensionCommand";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEEXTENSIONCOMMAND: return "ExecuteExtensionCommand";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: return "DispatchMesh";
    case D3D12_AUTO_BREADCRUMB_OP_BARRIER: return "Barrier";
    default: return "UnknownOp";
    }
}

const char* DredAllocationTypeName(D3D12_DRED_ALLOCATION_TYPE type) noexcept
{
    switch (type) {
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_QUEUE: return "CommandQueue";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_ALLOCATOR: return "CommandAllocator";
    case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_STATE: return "PipelineState";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_LIST: return "CommandList";
    case D3D12_DRED_ALLOCATION_TYPE_FENCE: return "Fence";
    case D3D12_DRED_ALLOCATION_TYPE_DESCRIPTOR_HEAP: return "DescriptorHeap";
    case D3D12_DRED_ALLOCATION_TYPE_HEAP: return "Heap";
    case D3D12_DRED_ALLOCATION_TYPE_QUERY_HEAP: return "QueryHeap";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_SIGNATURE: return "CommandSignature";
    case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_LIBRARY: return "PipelineLibrary";
    case D3D12_DRED_ALLOCATION_TYPE_VIDEO_DECODER: return "VideoDecoder";
    case D3D12_DRED_ALLOCATION_TYPE_VIDEO_PROCESSOR: return "VideoProcessor";
    case D3D12_DRED_ALLOCATION_TYPE_RESOURCE: return "Resource";
    case D3D12_DRED_ALLOCATION_TYPE_PASS: return "Pass";
    case D3D12_DRED_ALLOCATION_TYPE_CRYPTOSESSION: return "CryptoSession";
    case D3D12_DRED_ALLOCATION_TYPE_CRYPTOSESSIONPOLICY: return "CryptoSessionPolicy";
    case D3D12_DRED_ALLOCATION_TYPE_PROTECTEDRESOURCESESSION: return "ProtectedResourceSession";
    case D3D12_DRED_ALLOCATION_TYPE_VIDEO_DECODER_HEAP: return "VideoDecoderHeap";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_POOL: return "CommandPool";
    case D3D12_DRED_ALLOCATION_TYPE_COMMAND_RECORDER: return "CommandRecorder";
    case D3D12_DRED_ALLOCATION_TYPE_STATE_OBJECT: return "StateObject";
    case D3D12_DRED_ALLOCATION_TYPE_METACOMMAND: return "MetaCommand";
    case D3D12_DRED_ALLOCATION_TYPE_SCHEDULINGGROUP: return "SchedulingGroup";
    case D3D12_DRED_ALLOCATION_TYPE_INVALID: return "Invalid";
    default: return "Unknown";
    }
}

#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
const char* DredDeviceStateName(D3D12_DRED_DEVICE_STATE state) noexcept
{
    switch (state) {
    case D3D12_DRED_DEVICE_STATE_UNKNOWN: return "Unknown";
    case D3D12_DRED_DEVICE_STATE_HUNG: return "Hung";
    case D3D12_DRED_DEVICE_STATE_FAULT: return "Fault";
    case D3D12_DRED_DEVICE_STATE_PAGEFAULT: return "PageFault";
    default: return "Other";
    }
}
#endif
#endif

#if defined(__ID3D12InfoQueue_INTERFACE_DEFINED__)
const char* InfoQueueSeverityName(D3D12_MESSAGE_SEVERITY sev) noexcept
{
    switch (sev) {
    case D3D12_MESSAGE_SEVERITY_CORRUPTION: return "CORRUPTION";
    case D3D12_MESSAGE_SEVERITY_ERROR: return "ERROR";
    case D3D12_MESSAGE_SEVERITY_WARNING: return "WARNING";
    case D3D12_MESSAGE_SEVERITY_INFO: return "INFO";
    case D3D12_MESSAGE_SEVERITY_MESSAGE: return "MESSAGE";
    default: return "UNKNOWN";
    }
}
#endif

__declspec(noinline) void SafeFormatDebugName(
    const char* nameA, const wchar_t* nameW, char* out, size_t outCap) noexcept
{
    if (!out || outCap == 0u) {
        return;
    }
    out[0] = '\0';
    size_t written = 0u;
    __try {
        if (nameA && nameA[0] != '\0') {
            for (size_t i = 0u; i + 1u < outCap && nameA[i] != '\0'; ++i) {
                const unsigned char ch = static_cast<unsigned char>(nameA[i]);
                out[written++] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : '?';
            }
            out[written] = '\0';
        } else if (nameW && nameW[0] != L'\0') {
            for (size_t i = 0u; i + 1u < outCap && nameW[i] != L'\0'; ++i) {
                const wchar_t wc = nameW[i];
                out[written++] = (wc >= 0x20 && wc <= 0x7E) ? static_cast<char>(wc) : '?';
            }
            out[written] = '\0';
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        written = 0u;
        out[0] = '\0';
    }
    if (written == 0u) {
        std::snprintf(out, outCap, "<unnamed>");
    }
}

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
template<class NodeT>
__declspec(noinline) void SafeDumpDredAllocNodeList(
    const char* label,
    const NodeT* head,
    DredReportSink* sink) noexcept
{
    if (!sink || !label) {
        return;
    }
    constexpr uint32_t kMaxAllocNodes = 32u;
    uint32_t count = 0u;
    const NodeT* node = head;
    __try {
        while (node && count < kMaxAllocNodes) {
            char objName[128]{};
            SafeFormatDebugName(node->ObjectNameA, node->ObjectNameW, objName, sizeof(objName));
            if constexpr (requires(const NodeT* n) { n->pObject; }) {
                sink->AppendFmt(
                    "  %s[%u] type=%s(%u) name=\"%s\" obj=0x%p\r\n",
                    label,
                    count,
                    DredAllocationTypeName(node->AllocationType),
                    static_cast<unsigned>(node->AllocationType),
                    objName,
                    static_cast<const void*>(node->pObject));
            } else {
                sink->AppendFmt(
                    "  %s[%u] type=%s(%u) name=\"%s\"\r\n",
                    label,
                    count,
                    DredAllocationTypeName(node->AllocationType),
                    static_cast<unsigned>(node->AllocationType),
                    objName);
            }
            node = node->pNext;
            ++count;
        }
        if (node != nullptr) {
            sink->AppendFmt("  %s truncated after %u nodes\r\n", label, kMaxAllocNodes);
        } else if (count == 0u) {
            sink->AppendFmt("  %s count=0\r\n", label);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sink->AppendFmt("  %s exception after %u nodes\r\n", label, count);
    }
}

template<class BreadcrumbNodeT>
__declspec(noinline) void SafeDumpDredBreadcrumbsList(
    const BreadcrumbNodeT* head,
    DredReportSink* sink) noexcept
{
    if (!sink) {
        return;
    }
    if (!head) {
        sink->AppendFmt("DRED_BREADCRUMB nodes=0\r\n");
        return;
    }
    constexpr uint32_t kMaxBreadcrumbNodes = 16u;
    constexpr uint32_t kMaxBreadcrumbScan = 16384u;
    constexpr UINT32 kBreadcrumbWindowHalf = 6u;
    const BreadcrumbNodeT* selected[kMaxBreadcrumbNodes]{};
    uint32_t selectedCount = 0u;
    uint32_t scanned = 0u;
    const BreadcrumbNodeT* node = head;
    for (; node && scanned < kMaxBreadcrumbScan; node = node->pNext, ++scanned) {
        const UINT32 done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
        if (done > 0u && done < node->BreadcrumbCount && selectedCount < kMaxBreadcrumbNodes) {
            selected[selectedCount++] = node;
        }
    }
    if (selectedCount == 0u) {
        for (node = head; node && selectedCount < kMaxBreadcrumbNodes; node = node->pNext) {
            selected[selectedCount++] = node;
        }
    }
    sink->AppendFmt("DRED_BREADCRUMB scanned=%u selected=%u\r\n", scanned, selectedCount);
    for (uint32_t nodeIndex = 0u; nodeIndex < selectedCount; ++nodeIndex) {
        node = selected[nodeIndex];
        char listName[128]{};
        char queueName[128]{};
        SafeFormatDebugName(
            node->pCommandListDebugNameA, node->pCommandListDebugNameW,
            listName, sizeof(listName));
        SafeFormatDebugName(
            node->pCommandQueueDebugNameA, node->pCommandQueueDebugNameW,
            queueName, sizeof(queueName));
        const UINT32 count = node->BreadcrumbCount;
        const bool hasLast = (node->pLastBreadcrumbValue != nullptr);
        const UINT32 lastVal = hasLast ? *node->pLastBreadcrumbValue : 0u;
        sink->AppendFmt(
            "DRED_BREADCRUMB node[%u] list=\"%s\" (0x%p) queue=\"%s\" (0x%p) count=%u lastVal=%u%s\r\n",
            nodeIndex,
            listName,
            static_cast<const void*>(node->pCommandList),
            queueName,
            static_cast<const void*>(node->pCommandQueue),
            static_cast<unsigned>(count),
            static_cast<unsigned>(lastVal),
            hasLast ? "" : " (null-ptr)");
        const UINT32 pivot = hasLast ? ((lastVal <= count) ? lastVal : count) : 0u;
        const UINT32 winStart = (pivot > kBreadcrumbWindowHalf) ? (pivot - kBreadcrumbWindowHalf) : 0u;
        const UINT32 winEnd = (count - pivot > kBreadcrumbWindowHalf) ? (pivot + kBreadcrumbWindowHalf) : count;
        if (node->pCommandHistory && count > 0u) {
            if (hasLast && pivot < count &&
                node->pCommandHistory[pivot] == D3D12_AUTO_BREADCRUMB_OP_DISPATCH) {
                UINT32 dispatches = 0u;
                UINT32 dispatchOrdinal = 0u;
                UINT32 indirects = 0u;
                for (UINT32 i = 0u; i < count; ++i) {
                    const auto op = node->pCommandHistory[i];
                    if (op == D3D12_AUTO_BREADCRUMB_OP_DISPATCH) {
                        dispatches += 1u;
                        if (i == pivot) {
                            dispatchOrdinal = dispatches;
                        }
                    } else if (op == D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT) {
                        indirects += 1u;
                    }
                }
                sink->AppendFmt("  dispatch ordinal=%u count=%u executeIndirect=%u\r\n",
                                dispatchOrdinal, dispatches, indirects);
            }
            for (UINT32 i = winStart; i < winEnd; ++i) {
                const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
                const char* stateTag = !hasLast ? "OP"
                    : ((i < pivot) ? "DONE" : ((i == pivot) ? "NEXT" : "PEND"));
                sink->AppendFmt(
                    "  op[%u] %s %s(%u)\r\n",
                    static_cast<unsigned>(i),
                    stateTag,
                    AutoBreadcrumbOpName(op),
                    static_cast<unsigned>(op));
            }
        }
        if constexpr (requires(const BreadcrumbNodeT* n) { n->BreadcrumbContextsCount; n->pBreadcrumbContexts; }) {
            if (node->pBreadcrumbContexts && node->BreadcrumbContextsCount > 0u) {
                constexpr UINT32 kMaxContexts = 16u;
                UINT32 emitted = 0u;
                for (UINT32 c = 0u; c < node->BreadcrumbContextsCount && emitted < kMaxContexts; ++c) {
                    const D3D12_DRED_BREADCRUMB_CONTEXT& ctx = node->pBreadcrumbContexts[c];
                    if (ctx.BreadcrumbIndex >= winStart && ctx.BreadcrumbIndex <= winEnd) {
                        char ctxStr[128]{};
                        SafeFormatDebugName(nullptr, ctx.pContextString, ctxStr, sizeof(ctxStr));
                        sink->AppendFmt(
                            "  ctx op[%u] \"%s\"\r\n",
                            static_cast<unsigned>(ctx.BreadcrumbIndex),
                            ctxStr);
                        ++emitted;
                    }
                }
            }
        }
    }
}

__declspec(noinline) void SafeDumpDredData(ID3D12Device* dev, DredReportSink* sink) noexcept
{
    if (!dev || !sink) {
        return;
    }
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
    ID3D12DeviceRemovedExtendedData1* dred1 = nullptr;
#endif
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
    ID3D12DeviceRemovedExtendedData2* dred2 = nullptr;
#endif
    __try {
        HRESULT qiHr = E_NOINTERFACE;
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        qiHr = dev->QueryInterface(
            __uuidof(ID3D12DeviceRemovedExtendedData2),
            reinterpret_cast<void**>(&dred2));
        if (SUCCEEDED(qiHr) && dred2) {
            dred1 = dred2;
            dred = dred2;
        }
#endif
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (!dred) {
            qiHr = dev->QueryInterface(
                __uuidof(ID3D12DeviceRemovedExtendedData1),
                reinterpret_cast<void**>(&dred1));
            if (SUCCEEDED(qiHr) && dred1) {
                dred = dred1;
            }
        }
#endif
        if (!dred) {
            qiHr = dev->QueryInterface(
                __uuidof(ID3D12DeviceRemovedExtendedData),
                reinterpret_cast<void**>(&dred));
        }
        if (FAILED(qiHr) || !dred) {
            sink->AppendFmt("DRED unavailable qiHr=0x%08lX\r\n", static_cast<DWORD>(qiHr));
            return;
        }

#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        if (dred2) {
            const D3D12_DRED_DEVICE_STATE devState = dred2->GetDeviceState();
            sink->AppendFmt(
                "DRED_DEVICE_STATE state=%s(%u)\r\n",
                DredDeviceStateName(devState),
                static_cast<unsigned>(devState));
        }
#endif

        bool abDumped = false;
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (dred1) {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 abOut1{};
            const HRESULT ab1Hr = dred1->GetAutoBreadcrumbsOutput1(&abOut1);
            if (SUCCEEDED(ab1Hr)) {
                SafeDumpDredBreadcrumbsList(abOut1.pHeadAutoBreadcrumbNode, sink);
                abDumped = true;
            }
        }
#endif
        if (!abDumped) {
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT abOut{};
            const HRESULT abHr = dred->GetAutoBreadcrumbsOutput(&abOut);
            if (FAILED(abHr)) {
                sink->AppendFmt("DRED_BREADCRUMB unavailable hr=0x%08lX\r\n", static_cast<DWORD>(abHr));
            } else {
                SafeDumpDredBreadcrumbsList(abOut.pHeadAutoBreadcrumbNode, sink);
            }
        }

        bool pfDumped = false;
#if defined(__ID3D12DeviceRemovedExtendedData2_INTERFACE_DEFINED__)
        if (dred2) {
            D3D12_DRED_PAGE_FAULT_OUTPUT2 pfOut2{};
            const HRESULT pf2Hr = dred2->GetPageFaultAllocationOutput2(&pfOut2);
            if (SUCCEEDED(pf2Hr)) {
                sink->AppendFmt(
                    "DRED_PAGE_FAULT va=0x%016llX flags=0x%X api=v2\r\n",
                    static_cast<unsigned long long>(pfOut2.PageFaultVA),
                    static_cast<unsigned>(pfOut2.PageFaultFlags));
                SafeDumpDredAllocNodeList("existing", pfOut2.pHeadExistingAllocationNode, sink);
                SafeDumpDredAllocNodeList("recentFreed", pfOut2.pHeadRecentFreedAllocationNode, sink);
                pfDumped = true;
            }
        }
#endif
#if defined(__ID3D12DeviceRemovedExtendedData1_INTERFACE_DEFINED__)
        if (!pfDumped && dred1) {
            D3D12_DRED_PAGE_FAULT_OUTPUT1 pfOut1{};
            const HRESULT pf1Hr = dred1->GetPageFaultAllocationOutput1(&pfOut1);
            if (SUCCEEDED(pf1Hr)) {
                sink->AppendFmt(
                    "DRED_PAGE_FAULT va=0x%016llX api=v1\r\n",
                    static_cast<unsigned long long>(pfOut1.PageFaultVA));
                SafeDumpDredAllocNodeList("existing", pfOut1.pHeadExistingAllocationNode, sink);
                SafeDumpDredAllocNodeList("recentFreed", pfOut1.pHeadRecentFreedAllocationNode, sink);
                pfDumped = true;
            }
        }
#endif
        if (!pfDumped) {
            D3D12_DRED_PAGE_FAULT_OUTPUT pfOut{};
            const HRESULT pfHr = dred->GetPageFaultAllocationOutput(&pfOut);
            if (FAILED(pfHr)) {
                sink->AppendFmt("DRED_PAGE_FAULT unavailable hr=0x%08lX\r\n", static_cast<DWORD>(pfHr));
            } else {
                sink->AppendFmt(
                    "DRED_PAGE_FAULT va=0x%016llX api=v0\r\n",
                    static_cast<unsigned long long>(pfOut.PageFaultVA));
                SafeDumpDredAllocNodeList("existing", pfOut.pHeadExistingAllocationNode, sink);
                SafeDumpDredAllocNodeList("recentFreed", pfOut.pHeadRecentFreedAllocationNode, sink);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sink->AppendFmt("DRED exception caught while reading DRED buffers\r\n");
    }
    if (dred) {
        __try {
            dred->Release();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}
#endif

#if defined(__ID3D12InfoQueue_INTERFACE_DEFINED__)
__declspec(noinline) void SafeDumpInfoQueue(ID3D12Device* dev, DredReportSink* sink) noexcept
{
    if (!dev || !sink) {
        return;
    }
    // Guarded by g_dredDumpInProgress so static storage avoids both heap and crash-stack pressure.
    static alignas(D3D12_MESSAGE) unsigned char s_infoQueueMsgBuf[8192]{};
    ID3D12InfoQueue* iq = nullptr;
    __try {
        const HRESULT qiHr = dev->QueryInterface(
            __uuidof(ID3D12InfoQueue),
            reinterpret_cast<void**>(&iq));
        if (FAILED(qiHr) || !iq) {
            sink->AppendFmt("INFO_QUEUE unavailable qiHr=0x%08lX\r\n", static_cast<DWORD>(qiHr));
            return;
        }

        const UINT64 totalStored = iq->GetNumStoredMessages();
        const UINT64 numAllowed = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
        sink->AppendFmt(
            "INFO_QUEUE stored=%llu allowed=%llu\r\n",
            static_cast<unsigned long long>(totalStored),
            static_cast<unsigned long long>(numAllowed));
        constexpr UINT64 kMaxMessages = 64ull;
        const UINT64 startIdx = (numAllowed > kMaxMessages) ? (numAllowed - kMaxMessages) : 0ull;
        for (UINT64 i = startIdx; i < numAllowed; ++i) {
            SIZE_T msgBytes = 0u;
            const HRESULT sizeHr = iq->GetMessage(i, nullptr, &msgBytes);
            if (FAILED(sizeHr) || msgBytes == 0u) {
                sink->AppendFmt(
                    "  msg[%llu] query-size-failed hr=0x%08lX\r\n",
                    static_cast<unsigned long long>(i),
                    static_cast<DWORD>(sizeHr));
                continue;
            }
            if (msgBytes > sizeof(s_infoQueueMsgBuf)) {
                sink->AppendFmt(
                    "  msg[%llu] skipped-oversize bytes=%llu\r\n",
                    static_cast<unsigned long long>(i),
                    static_cast<unsigned long long>(msgBytes));
                continue;
            }
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(s_infoQueueMsgBuf);
            const HRESULT getHr = iq->GetMessage(i, msg, &msgBytes);
            if (FAILED(getHr)) {
                sink->AppendFmt(
                    "  msg[%llu] get-failed hr=0x%08lX\r\n",
                    static_cast<unsigned long long>(i),
                    static_cast<DWORD>(getHr));
                continue;
            }
            char descSanitized[1024]{};
            size_t outPos = 0u;
            if (msg->pDescription) {
                const size_t maxSrc = (msg->DescriptionByteLength > 0u)
                    ? msg->DescriptionByteLength
                    : (sizeof(descSanitized) - 1u);
                for (size_t c = 0u; c < maxSrc && outPos + 1u < sizeof(descSanitized); ++c) {
                    const char ch = msg->pDescription[c];
                    if (ch == '\0') {
                        break;
                    }
                    const unsigned char uch = static_cast<unsigned char>(ch);
                    if (ch == '\r' || ch == '\n' || ch == '\t') {
                        descSanitized[outPos++] = ' ';
                    } else {
                        descSanitized[outPos++] = (uch >= 0x20u && uch <= 0x7Eu) ? ch : '?';
                    }
                }
            }
            descSanitized[outPos] = '\0';
            sink->AppendFmt(
                "  msg[%llu] sev=%s id=%d desc=%s\r\n",
                static_cast<unsigned long long>(i),
                InfoQueueSeverityName(msg->Severity),
                static_cast<int>(msg->ID),
                descSanitized);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sink->AppendFmt("INFO_QUEUE exception caught while reading stored messages\r\n");
    }
    if (iq) {
        __try {
            iq->Release();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}
#endif

__declspec(noinline) void SafeReadCrashBytes(
    UINT_PTR startAddr, size_t count, unsigned char* outBytes, bool* outValid) noexcept
{
    if (!outBytes || !outValid) {
        return;
    }
    for (size_t i = 0u; i < count; ++i) {
        outBytes[i] = 0u;
        outValid[i] = false;
        if (startAddr == 0u || startAddr > (static_cast<UINT_PTR>(~static_cast<UINT_PTR>(0u)) - i)) {
            continue;
        }
        const UINT_PTR addr = startAddr + i;
        if (addr < 0x10000u) {
            continue;
        }
        __try {
            outBytes[i] = *reinterpret_cast<const volatile unsigned char*>(addr);
            outValid[i] = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            outValid[i] = false;
        }
    }
}

__declspec(noinline) size_t CaptureCrashStackFramesFromContext(
    const CONTEXT* srcCtx,
    UINT_PTR exceptionAddr,
    UINT_PTR* outFrames,
    size_t maxFrames,
    bool allowCurrentThreadFallback = true) noexcept
{
    size_t count = 0u;
    if (!outFrames || maxFrames == 0u) {
        return 0u;
    }
#if defined(_M_AMD64)
    if (srcCtx) {
        CONTEXT ctx{};
        __try {
            ctx = *srcCtx;
            if (ctx.Rip != 0ull) {
                outFrames[count++] = static_cast<UINT_PTR>(ctx.Rip);
            } else if (exceptionAddr != 0u) {
                outFrames[count++] = exceptionAddr;
            }
            while (count < maxFrames && ctx.Rip != 0ull) {
                const DWORD64 prevRip = ctx.Rip;
                const DWORD64 prevRsp = ctx.Rsp;
                DWORD64 imageBase = 0ull;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
                if (fn) {
                    PVOID handlerData = nullptr;
                    DWORD64 establisherFrame = 0ull;
                    RtlVirtualUnwind(
                        UNW_FLAG_NHANDLER,
                        imageBase,
                        ctx.Rip,
                        fn,
                        &ctx,
                        &handlerData,
                        &establisherFrame,
                        nullptr);
                } else {
                    if (ctx.Rsp < 0x10000ull || (ctx.Rsp & 7ull) != 0ull) {
                        break;
                    }
                    const DWORD64 retAddr = *reinterpret_cast<const DWORD64*>(static_cast<UINT_PTR>(ctx.Rsp));
                    ctx.Rip = retAddr;
                    ctx.Rsp += 8ull;
                }
                if (ctx.Rip == 0ull || (ctx.Rip == prevRip && ctx.Rsp == prevRsp)) {
                    break;
                }
                outFrames[count++] = static_cast<UINT_PTR>(ctx.Rip);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
#else
    (void)srcCtx;
#endif
    if (count == 0u && exceptionAddr != 0u) {
        outFrames[count++] = exceptionAddr;
    }
    if (allowCurrentThreadFallback && count < 2u && count < maxFrames) {
        void* bt[24]{};
        const ULONG req = static_cast<ULONG>((maxFrames < std::size(bt)) ? maxFrames : std::size(bt));
        const USHORT captured = RtlCaptureStackBackTrace(0u, req, bt, nullptr);
        for (USHORT i = 0u; i < captured && count < maxFrames; ++i) {
            const UINT_PTR pc = reinterpret_cast<UINT_PTR>(bt[i]);
            if (pc != 0u && (count == 0u || outFrames[count - 1u] != pc)) {
                outFrames[count++] = pc;
            }
        }
    }
    return count;
}

HMODULE FormatModuleAddr(void* addr, char* out, size_t outSize) noexcept
{
    HMODULE mod = nullptr;
    if (addr && GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr), &mod) && mod) {
        char path[MAX_PATH]{};
        const DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
        const char* baseName = path;
        if (n > 0u) {
            for (DWORD i = n; i > 0u; --i) {
                if (path[i - 1u] == '\\' || path[i - 1u] == '/') {
                    baseName = path + i;
                    break;
                }
            }
        }
        const UINT64 rva = reinterpret_cast<UINT_PTR>(addr) - reinterpret_cast<UINT_PTR>(mod);
        std::snprintf(out, outSize, "%s+0x%llX (0x%p)", baseName, static_cast<unsigned long long>(rva), addr);
    } else {
        std::snprintf(out, outSize, "<unknown> (0x%p)", addr);
    }
    return mod;
}

__declspec(noinline) size_t CaptureRemoteThreadStackFrames(
    HANDLE hThread, UINT_PTR* outFrames, size_t maxFrames) noexcept
{
    if (!hThread || !outFrames || maxFrames == 0u) {
        return 0u;
    }
    if (SuspendThread(hThread) == static_cast<DWORD>(-1)) {
        return 0u;
    }
    size_t captured = 0u;
    __try {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(hThread, &ctx) != 0) {
#if defined(_M_AMD64)
            const UINT_PTR rip = static_cast<UINT_PTR>(ctx.Rip);
#else
            const UINT_PTR rip = 0u;
#endif
            captured = CaptureCrashStackFramesFromContext(
                &ctx, rip, outFrames, maxFrames, false);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        captured = 0u;
    }
    (void)ResumeThread(hThread);
    return captured;
}

__declspec(noinline) void SafeFlushTelemetryOnCrash() noexcept
{
    __try {
        // Pass isExit=false so crash-time telemetry writes immediately without stopping
        // future periodic flushes or detaching GPU active pools if execution continues.
        FlushInProcessTelemetryNow(false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void DumpOtherThreadsCrashForensics(HANDLE h, DWORD crashingTid) noexcept
{
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    constexpr SIZE_T kScratchBytes = 128u * 1024u;
    char* scratch = static_cast<char*>(
        VirtualAlloc(nullptr, kScratchBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!scratch) {
        return;
    }
    size_t pos = 0u;
    auto flushChunk = [&]() noexcept {
        if (pos > 0u) {
            DWORD written = 0u;
            WriteFile(h, scratch, static_cast<DWORD>(pos), &written, nullptr);
            pos = 0u;
        }
    };

    const DWORD curPid = GetCurrentProcessId();
    HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0u);
    if (hSnap == INVALID_HANDLE_VALUE) {
        AppendCrashFmt(
            scratch, kScratchBytes, pos,
            "OTHER_THREADS snapshot_failed err=%lu\r\n",
            GetLastError());
        flushChunk();
        VirtualFree(scratch, 0u, MEM_RELEASE);
        return;
    }

    constexpr uint32_t kMaxThreads = 96u;
    constexpr size_t kMaxFramesPerThread = 12u;
    constexpr size_t kIdleFramesLimit = 2u;
    constexpr size_t kFlushThreshold = kScratchBytes - 4096u;
    constexpr DWORD kMinOwnerPidSize = static_cast<DWORD>(
        offsetof(THREADENTRY32, th32OwnerProcessID) + sizeof(THREADENTRY32::th32OwnerProcessID));
    uint32_t dumpedThreads = 0u;
    uint32_t totalOtherThreads = 0u;

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(hSnap, &te) != 0) {
        do {
            if (te.dwSize >= kMinOwnerPidSize &&
                te.th32OwnerProcessID == curPid &&
                te.th32ThreadID != crashingTid) {
                ++totalOtherThreads;
                if (dumpedThreads < kMaxThreads) {
                    if (pos >= kFlushThreshold) {
                        flushChunk();
                    }
                    UINT_PTR tFrames[kMaxFramesPerThread]{};
                    size_t tFrameCount = 0u;
                    HANDLE hThread = OpenThread(
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                        FALSE,
                        te.th32ThreadID);
                    if (hThread != nullptr) {
                        tFrameCount = CaptureRemoteThreadStackFrames(
                            hThread, tFrames, kMaxFramesPerThread);
                        CloseHandle(hThread);
                    }

                    char frameText[kMaxFramesPerThread][256]{};
                    const HMODULE mainModule = GetModuleHandleW(nullptr);
                    const HMODULE graphicsModule = GetModuleHandleW(L"d3d12_xs.dll");
                    bool isInteresting = false;
                    for (size_t i = 0u; i < tFrameCount; ++i) {
                        const HMODULE owner = FormatModuleAddr(
                            reinterpret_cast<void*>(tFrames[i]),
                            frameText[i],
                            sizeof(frameText[i]));
                        isInteresting |= owner && (owner == mainModule || owner == graphicsModule);
                    }
                    const size_t printCount = isInteresting
                        ? tFrameCount
                        : ((tFrameCount < kIdleFramesLimit) ? tFrameCount : kIdleFramesLimit);
                    AppendCrashFmt(
                        scratch, kScratchBytes, pos,
                        "THREAD tid=%lu frames=%u\r\n",
                        static_cast<unsigned long>(te.th32ThreadID),
                        static_cast<unsigned>(printCount));
                    for (size_t i = 0u; i < printCount; ++i) {
                        AppendCrashFmt(
                            scratch, kScratchBytes, pos,
                            "  [%u] %s\r\n",
                            static_cast<unsigned>(i),
                            frameText[i]);
                    }
                    ++dumpedThreads;
                }
            }
            te.dwSize = sizeof(te);
        } while (Thread32Next(hSnap, &te) != 0);
    }
    CloseHandle(hSnap);

    if (pos >= kFlushThreshold) {
        flushChunk();
    }
    AppendCrashFmt(
        scratch, kScratchBytes, pos,
        "OTHER_THREADS_SUMMARY dumped=%u total=%u\r\n",
        dumpedThreads,
        totalOtherThreads);
    flushChunk();
    VirtualFree(scratch, 0u, MEM_RELEASE);
}

void WriteCrashForensicsReport(EXCEPTION_POINTERS* ep, const char* sourceTag) noexcept
{
    if (!ep || !ep->ExceptionRecord) {
        return;
    }
    if (g_crashLoggedOnce.exchange(1, std::memory_order_acq_rel) != 0) {
        return;
    }
    wchar_t telPath[1024]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 16u));
    if (len == 0u || len >= std::size(telPath) - 16u) {
        return;
    }
    wchar_t crashPath[1040]{};
    std::swprintf(crashPath, std::size(crashPath), L"%ls.crash.txt", telPath);
    HANDLE h = CreateFileW(crashPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    char buf[8192]{};
    size_t pos = 0u;
    char modStr[256]{};
    FormatModuleAddr(ep->ExceptionRecord->ExceptionAddress, modStr, sizeof(modStr));
    AppendCrashFmt(
        buf, sizeof(buf), pos,
        "CRASH source=%s code=0x%08lX flags=0x%08lX addr=%s tid=%lu dbg=%u\r\n"
        "info0=0x%llX info1=0x%llX\r\n",
        sourceTag ? sourceTag : "unknown",
        code, ep->ExceptionRecord->ExceptionFlags, modStr, GetCurrentThreadId(),
        IsDebuggerPresent() ? 1u : 0u,
        static_cast<unsigned long long>(ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0),
        static_cast<unsigned long long>(ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0));

    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);
    if (GlobalMemoryStatusEx(&memStatus) != 0) {
        constexpr double kMiB = 1024.0 * 1024.0;
        AppendCrashFmt(
            buf, sizeof(buf), pos,
            "MEM availPhys=%.1fMB totalPhys=%.1fMB availPage=%.1fMB totalPage=%.1fMB availVirtual=%.1fMB memLoad=%lu%%\r\n",
            static_cast<double>(memStatus.ullAvailPhys) / kMiB,
            static_cast<double>(memStatus.ullTotalPhys) / kMiB,
            static_cast<double>(memStatus.ullAvailPageFile) / kMiB,
            static_cast<double>(memStatus.ullTotalPageFile) / kMiB,
            static_cast<double>(memStatus.ullAvailVirtual) / kMiB,
            static_cast<unsigned long>(memStatus.dwMemoryLoad));
    } else {
        AppendCrashFmt(buf, sizeof(buf), pos, "MEM unavailable\r\n");
    }

    bool hasVramStats = false;
    pc_compat::ScarlettVramBudget::Stats vramStats{};
    try {
        if (auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            vramStats = budget->SnapshotStats();
            hasVramStats = true;
        }
    } catch (...) {
        hasVramStats = false;
    }
    if (hasVramStats) {
        constexpr double kMiB = 1024.0 * 1024.0;
        AppendCrashFmt(
            buf, sizeof(buf), pos,
            "VRAM dxgiLocal=%.1f/%.1fMB dxgiNonLocal=%.1f/%.1fMB srvTex=%.1fMB umaL1=%.1fMB umaL0=%.1fMB staging=%.1fMB reclaims=%llu\r\n",
            static_cast<double>(vramStats.dxgiLocalUsageBytes) / kMiB,
            static_cast<double>(vramStats.dxgiLocalBudgetBytes) / kMiB,
            static_cast<double>(vramStats.dxgiNonLocalUsageBytes) / kMiB,
            static_cast<double>(vramStats.dxgiNonLocalBudgetBytes) / kMiB,
            static_cast<double>(vramStats.liveSrvTexL1Bytes) / kMiB,
            static_cast<double>(vramStats.liveUmaL1Bytes) / kMiB,
            static_cast<double>(vramStats.liveUmaL0Bytes) / kMiB,
            static_cast<double>(vramStats.liveStagingL0Bytes) / kMiB,
            static_cast<unsigned long long>(vramStats.reclaimTriggers));
    } else {
        AppendCrashFmt(buf, sizeof(buf), pos, "VRAM unavailable\r\n");
    }

    ID3D12Device* primaryDev = g_primaryDesktopDeviceForCrash.load(std::memory_order_acquire);
    HRESULT removedReason = S_OK;
    const bool queriedRemoved = SafeQueryDeviceRemovedReason(primaryDev, &removedReason);
    AppendCrashFmt(
        buf, sizeof(buf), pos,
        "DEVICE ptr=0x%p removedReason=0x%08lX queried=%u\r\n",
        static_cast<void*>(primaryDev),
        static_cast<DWORD>(removedReason),
        queriedRemoved ? 1u : 0u);

    UINT_PTR ripAddr = reinterpret_cast<UINT_PTR>(ep->ExceptionRecord->ExceptionAddress);
#if defined(_M_AMD64)
    if (ep->ContextRecord) {
        const auto& c = *ep->ContextRecord;
        if (c.Rip != 0ull) {
            ripAddr = static_cast<UINT_PTR>(c.Rip);
        }
        AppendCrashFmt(
            buf, sizeof(buf), pos,
            "RIP=0x%llX RSP=0x%llX RBP=0x%llX RAX=0x%llX RBX=0x%llX RCX=0x%llX RDX=0x%llX\r\n"
            "RSI=0x%llX RDI=0x%llX R8=0x%llX R9=0x%llX R10=0x%llX R11=0x%llX R12=0x%llX R13=0x%llX R14=0x%llX R15=0x%llX EFLAGS=0x%08lX\r\n",
            static_cast<unsigned long long>(c.Rip), static_cast<unsigned long long>(c.Rsp),
            static_cast<unsigned long long>(c.Rbp), static_cast<unsigned long long>(c.Rax),
            static_cast<unsigned long long>(c.Rbx), static_cast<unsigned long long>(c.Rcx),
            static_cast<unsigned long long>(c.Rdx), static_cast<unsigned long long>(c.Rsi),
            static_cast<unsigned long long>(c.Rdi), static_cast<unsigned long long>(c.R8),
            static_cast<unsigned long long>(c.R9), static_cast<unsigned long long>(c.R10),
            static_cast<unsigned long long>(c.R11), static_cast<unsigned long long>(c.R12),
            static_cast<unsigned long long>(c.R13), static_cast<unsigned long long>(c.R14),
            static_cast<unsigned long long>(c.R15), static_cast<unsigned long>(c.EFlags));
    }
#endif
    if (ripAddr >= 0x10000u) {
        unsigned char ripBytes[24]{};
        bool ripValid[24]{};
        const UINT_PTR readStart = (ripAddr >= 8u) ? (ripAddr - 8u) : 0u;
        SafeReadCrashBytes(readStart, std::size(ripBytes), ripBytes, ripValid);
        AppendCrashFmt(buf, sizeof(buf), pos, "RIP_BYTES[-8..+7]:");
        for (size_t i = 0u; i < 16u; ++i) {
            if (i == 8u) {
                AppendCrashFmt(buf, sizeof(buf), pos, " |");
            }
            if (ripValid[i]) {
                AppendCrashFmt(buf, sizeof(buf), pos, " %02X", static_cast<unsigned>(ripBytes[i]));
            } else {
                AppendCrashFmt(buf, sizeof(buf), pos, " ??");
            }
        }
        AppendCrashFmt(buf, sizeof(buf), pos, "\r\nRIP_BYTES[+0..+15]:");
        for (size_t i = 8u; i < 24u; ++i) {
            if (ripValid[i]) {
                AppendCrashFmt(buf, sizeof(buf), pos, " %02X", static_cast<unsigned>(ripBytes[i]));
            } else {
                AppendCrashFmt(buf, sizeof(buf), pos, " ??");
            }
        }
        AppendCrashFmt(buf, sizeof(buf), pos, "\r\n");
    }

    UINT_PTR frames[24]{};
    const size_t nFrames = CaptureCrashStackFramesFromContext(
        ep->ContextRecord,
        reinterpret_cast<UINT_PTR>(ep->ExceptionRecord->ExceptionAddress),
        frames,
        std::size(frames));
    for (size_t i = 0u; i < nFrames && pos < sizeof(buf) - 128u; ++i) {
        FormatModuleAddr(reinterpret_cast<void*>(frames[i]), modStr, sizeof(modStr));
        AppendCrashFmt(buf, sizeof(buf), pos, "frame[%u] %s\r\n",
                       static_cast<unsigned>(i), modStr);
    }
    if (pos > 0u) {
        DWORD written = 0u;
        WriteFile(h, buf, static_cast<DWORD>(pos), &written, nullptr);
    }
    DumpOtherThreadsCrashForensics(h, GetCurrentThreadId());
    CloseHandle(h);
    // The SDK layers can raise a validation exception before the device is removed.
    constexpr DWORD kD3D12ValidationException = 0x87Du;
    if ((queriedRemoved && FAILED(removedReason)) ||
        ep->ExceptionRecord->ExceptionCode == kD3D12ValidationException) {
        DumpDeviceRemovedForensics(primaryDev, "crash");
    }
    SafeFlushTelemetryOnCrash();
}

LONG CALLBACK UnhandledCrashContinueHandler(EXCEPTION_POINTERS* ep) noexcept
{
    if (!ep || !ep->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Windows invokes Vectored Continue Handlers even after a VEH (such as
    // ScarlettReadOnlyPageGuard or cpu_isa_compat) handled the fault with
    // EXCEPTION_CONTINUE_EXECUTION. Ignore AV (0xC0000005), illegal instruction
    // (0xC000001D), and guard-page (0x80000001) here; genuinely unhandled faults
    // are still captured by UnhandledCrashExceptionFilter ("uef").
    if (code == 0x406D1388u || code == 0x40010006u || code == 0x4001000Au || code == 0xE06D7363u ||
        code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
        code == EXCEPTION_GUARD_PAGE) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    WriteCrashForensicsReport(ep, "vch");
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG CALLBACK FatalBreakpointVectoredHandler(EXCEPTION_POINTERS* ep) noexcept
{
    if (!ep || !ep->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Only capture fatal non-SEH breakpoint (when no debugger is attached) or fastfail.
    // Never intercept 0xC0000005 AVs here because SafeSehReadAddress and title SEH catch AVs;
    // truly unhandled AVs are captured by UnhandledCrashExceptionFilter.
    const bool isNoDbgBreakpoint = (code == EXCEPTION_BREAKPOINT) && !IsDebuggerPresent();
    const bool isFastFail = (code == 0xC0000409u);
    if (!isNoDbgBreakpoint && !isFastFail) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    WriteCrashForensicsReport(ep, "veh");
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI UnhandledCrashExceptionFilter(EXCEPTION_POINTERS* ep) noexcept
{
    if (g_inUnhandledCrashFilter.exchange(1, std::memory_order_acq_rel) != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (ep && ep->ExceptionRecord) {
        const DWORD code = ep->ExceptionRecord->ExceptionCode;
        if (code != 0x406D1388u && code != 0x40010006u && code != 0x4001000Au) {
            WriteCrashForensicsReport(ep, "uef");
        }
    }
    const LPTOP_LEVEL_EXCEPTION_FILTER prev = g_prevUnhandledCrashFilter.load(std::memory_order_acquire);
    LONG result = EXCEPTION_CONTINUE_SEARCH;
    if (prev && prev != &UnhandledCrashExceptionFilter) {
        result = prev(ep);
    }
    g_inUnhandledCrashFilter.store(0, std::memory_order_release);
    return result;
}

void WriteRuntimeAbortForensics(const char* sourceTag, DWORD syntheticCode) noexcept
{
    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = syntheticCode;
    rec.ExceptionAddress = reinterpret_cast<PVOID>(ctx.Rip);
    EXCEPTION_POINTERS ep{};
    ep.ExceptionRecord = &rec;
    ep.ContextRecord = &ctx;
    WriteCrashForensicsReport(&ep, sourceTag ? sourceTag : "crt_abort");
}

[[noreturn]] void ScarlettTerminateHandler() noexcept
{
    WriteRuntimeAbortForensics("std_terminate", 0xC0000409u);
    std::abort();
}

void ScarlettPurecallHandler() noexcept
{
    WriteRuntimeAbortForensics("purecall", 0xC0000409u);
    std::abort();
}

void ScarlettInvalidParameterHandler(
    const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) noexcept
{
    WriteRuntimeAbortForensics("invalid_param", 0xC0000409u);
    std::abort();
}

void ScarlettSigAbrtHandler(int) noexcept
{
    WriteRuntimeAbortForensics("sigabrt", 0xC0000409u);
}

void EnsureVectoredCrashHandlersInstalled() noexcept
{
    static std::once_flag s_vectoredOnce;
    std::call_once(s_vectoredOnce, []() noexcept {
        std::set_terminate(&ScarlettTerminateHandler);
        (void)_set_purecall_handler(&ScarlettPurecallHandler);
        (void)_set_invalid_parameter_handler(&ScarlettInvalidParameterHandler);
        (void)std::signal(SIGABRT, &ScarlettSigAbrtHandler);
        (void)AddVectoredContinueHandler(1u, &UnhandledCrashContinueHandler);
        (void)AddVectoredExceptionHandler(0u, &FatalBreakpointVectoredHandler);
    });
}

[[maybe_unused]] const bool g_earlyVectoredCrashHandlersInit = []() noexcept {
    EnsureVectoredCrashHandlersInstalled();
    return true;
}();

void EnsureCrashContinueHandlerInstalled() noexcept
{
    EnsureVectoredCrashHandlersInstalled();
    static std::once_flag s_uefOnce;
    std::call_once(s_uefOnce, []() noexcept {
        const LPTOP_LEVEL_EXCEPTION_FILTER prev =
            SetUnhandledExceptionFilter(&UnhandledCrashExceptionFilter);
        if (prev != &UnhandledCrashExceptionFilter) {
            g_prevUnhandledCrashFilter.store(prev, std::memory_order_release);
        }
    });
}

} // namespace

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept
{
    if (!dev) {
        return;
    }
    HRESULT reason = S_OK;
    const bool queriedReason = SafeQueryDeviceRemovedReason(dev, &reason);
    if (!FAILED(reason) && contextTag == nullptr) {
        return;
    }
    if (g_dredDumpInProgress.exchange(1, std::memory_order_acq_rel) != 0) {
        return;
    }

    constexpr uint32_t kMaxDredDumps = 4u;
    uint32_t dumpIndex = g_dredDumpCount.load(std::memory_order_acquire);
    while (dumpIndex < kMaxDredDumps &&
           !g_dredDumpCount.compare_exchange_weak(
               dumpIndex, dumpIndex + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
    if (dumpIndex >= kMaxDredDumps) {
        g_dredDumpInProgress.store(0, std::memory_order_release);
        return;
    }

    DredReportSink sink{};
    wchar_t telPath[1024]{};
    const DWORD telLen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 16u));
    if (telLen > 0u && telLen < std::size(telPath) - 16u) {
        wchar_t dredPath[1040]{};
        std::swprintf(dredPath, std::size(dredPath), L"%ls.dred.txt", telPath);
        const DWORD disposition = (dumpIndex == 0u) ? CREATE_ALWAYS : OPEN_ALWAYS;
        sink.fileHandle = CreateFileW(
            dredPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            disposition, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (sink.fileHandle != INVALID_HANDLE_VALUE && dumpIndex > 0u) {
            LARGE_INTEGER zeroOffset{};
            SetFilePointerEx(sink.fileHandle, zeroOffset, nullptr, FILE_END);
        }
    }

    sink.AppendFmt(
        "=== DRED_FORENSICS dump=%u/%u context=%s tid=%lu dev=0x%p reason=0x%08lX(%s) queried=%u ===\r\n",
        dumpIndex + 1u,
        kMaxDredDumps,
        contextTag ? contextTag : "<none>",
        GetCurrentThreadId(),
        static_cast<void*>(dev),
        static_cast<DWORD>(reason),
        DeviceRemovedReasonName(reason),
        queriedReason ? 1u : 0u);

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
    SafeDumpDredData(dev, &sink);
#else
    sink.AppendFmt("DRED unavailable (SDK headers lack ID3D12DeviceRemovedExtendedData)\r\n");
#endif

#if defined(__ID3D12InfoQueue_INTERFACE_DEFINED__)
    SafeDumpInfoQueue(dev, &sink);
#else
    sink.AppendFmt("INFO_QUEUE unavailable (SDK headers lack ID3D12InfoQueue)\r\n");
#endif

    sink.AppendFmt("=== END DRED_FORENSICS dump=%u ===\r\n", dumpIndex + 1u);
    sink.Flush();
    if (sink.fileHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(sink.fileHandle);
        sink.fileHandle = INVALID_HANDLE_VALUE;
    }
    g_dredDumpInProgress.store(0, std::memory_order_release);
}

void RegisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept
{
    if (device) {
        g_primaryDesktopDeviceForCrash.store(device, std::memory_order_release);
    }
}

void UnregisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    ID3D12Device* expected = device;
    (void)g_primaryDesktopDeviceForCrash.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel);
}

std::atomic<bool> g_lastGpuUploadHeapSupported{false};

CachedDeviceFeatures CachedDeviceFeatures::Query(ID3D12Device* device) noexcept
{
    EnsureCrashContinueHandlerInstalled();
    RegisterPrimaryDesktopDeviceForCrashForensics(device);
    CachedDeviceFeatures out{};
    if (!device) {
        return out;
    }
    const LUID adapterLuid = device->GetAdapterLuid();

    static SRWLOCK s_featLock = SRWLOCK_INIT;
    static std::array<CachedDeviceFeaturesPod, 4u> s_featCache{};
    static size_t s_featCount = 0u;

    CachedDeviceFeaturesPod pod{};
    bool cacheHit = false;
    if (!ShouldBypassEnvVarCache()) {
        AcquireSRWLockShared(&s_featLock);
        for (size_t i = 0u; i < s_featCount; ++i) {
            if (s_featCache[i].valid &&
                s_featCache[i].adapterLuid.LowPart == adapterLuid.LowPart &&
                s_featCache[i].adapterLuid.HighPart == adapterLuid.HighPart) {
                pod = s_featCache[i];
                cacheHit = true;
                break;
            }
        }
        ReleaseSRWLockShared(&s_featLock);
    }

    if (cacheHit) {
        out.depthBoundsSupported = pod.depthBoundsSupported;
        out.isUma = pod.isUma;
        out.isCacheCoherentUma = pod.isCacheCoherentUma;
        out.gpuUploadHeapSupported = pod.gpuUploadHeapSupported;
        out.dedicatedVideoMemoryBytes = pod.dedicatedVideoMemoryBytes;
        out.sharedSystemMemoryBytes = pod.sharedSystemMemoryBytes;
        out.vrsTier = pod.vrsTier;
        out.vrsAdditionalShadingRates = pod.vrsAdditionalShadingRates;
        out.vrsSumCombinerSupported = pod.vrsSumCombinerSupported;
        if (const auto createFactory1 = Runtime().createDxgiFactory1) {
            ComPtr<IDXGIFactory4> factory4;
            ComPtr<IDXGIAdapter1> adapter1;
            if (SUCCEEDED(createFactory1(IID_PPV_ARGS(factory4.GetAddressOf()))) &&
                SUCCEEDED(factory4->EnumAdapterByLuid(adapterLuid, IID_PPV_ARGS(adapter1.GetAddressOf())))) {
                adapter1.As(&out.adapter3);
            }
        }
        out.initialized = true;
        return out;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS2 opt2{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &opt2, sizeof(opt2)))) {
        out.depthBoundsSupported = opt2.DepthBoundsTestSupported != FALSE;
    }
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch1{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch1, sizeof(arch1)))) {
        out.isUma = arch1.UMA != FALSE;
        out.isCacheCoherentUma = out.isUma && (arch1.CacheCoherentUMA != FALSE);
    }
    if (const auto createFactory1 = Runtime().createDxgiFactory1) {
        ComPtr<IDXGIFactory4> factory4;
        if (SUCCEEDED(createFactory1(IID_PPV_ARGS(factory4.GetAddressOf())))) {
            ComPtr<IDXGIAdapter1> adapter1;
            if (SUCCEEDED(factory4->EnumAdapterByLuid(adapterLuid, IID_PPV_ARGS(adapter1.GetAddressOf())))) {
                DXGI_ADAPTER_DESC1 adapterDesc{};
                if (SUCCEEDED(adapter1->GetDesc1(&adapterDesc))) {
                    out.dedicatedVideoMemoryBytes = static_cast<UINT64>(adapterDesc.DedicatedVideoMemory);
                    out.sharedSystemMemoryBytes = static_cast<UINT64>(adapterDesc.SharedSystemMemory);
                }
                adapter1.As(&out.adapter3);
            }
        }
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 opt6{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &opt6, sizeof(opt6)))) {
        out.vrsTier = opt6.VariableShadingRateTier;
        out.vrsAdditionalShadingRates = opt6.AdditionalShadingRatesSupported != FALSE;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS10 opt10{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS10, &opt10, sizeof(opt10)))) {
        out.vrsSumCombinerSupported = opt10.VariableRateShadingSumCombinerSupported != FALSE;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt16{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &opt16, sizeof(opt16)))) {
        out.gpuUploadHeapSupported = opt16.GPUUploadHeapSupported != FALSE;
    }
    g_lastGpuUploadHeapSupported.store(out.gpuUploadHeapSupported, std::memory_order_relaxed);
    if (!ShouldBypassEnvVarCache()) {
        pod.adapterLuid = adapterLuid;
        pod.depthBoundsSupported = out.depthBoundsSupported;
        pod.isUma = out.isUma;
        pod.isCacheCoherentUma = out.isCacheCoherentUma;
        pod.gpuUploadHeapSupported = out.gpuUploadHeapSupported;
        pod.dedicatedVideoMemoryBytes = out.dedicatedVideoMemoryBytes;
        pod.sharedSystemMemoryBytes = out.sharedSystemMemoryBytes;
        pod.vrsTier = out.vrsTier;
        pod.vrsAdditionalShadingRates = out.vrsAdditionalShadingRates;
        pod.vrsSumCombinerSupported = out.vrsSumCombinerSupported;
        pod.valid = true;
        AcquireSRWLockExclusive(&s_featLock);
        bool exists = false;
        for (size_t i = 0u; i < s_featCount; ++i) {
            if (s_featCache[i].adapterLuid.LowPart == adapterLuid.LowPart &&
                s_featCache[i].adapterLuid.HighPart == adapterLuid.HighPart) {
                s_featCache[i] = pod;
                exists = true;
                break;
            }
        }
        if (!exists && s_featCount < s_featCache.size()) {
            s_featCache[s_featCount++] = pod;
        }
        ReleaseSRWLockExclusive(&s_featLock);
    }
    out.initialized = true;
    return out;
}

bool CachedDeviceFeatures::LastQueriedGpuUploadHeapSupported() noexcept
{
    return g_lastGpuUploadHeapSupported.load(std::memory_order_relaxed);
}

} // namespace pc_compat::d3d12_internal
