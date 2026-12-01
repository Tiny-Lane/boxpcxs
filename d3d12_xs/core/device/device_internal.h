#pragma once

#include "../d3d12_xs_internal.h"
#include "../../compute/rdna2_detile_cs.h"
#include "../../scarlett_compute_translation.h"
#include "../../translated/translated_pipeline_library.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pc_compat::d3d12_internal::device_detail {

// ---------------------------------------------------------------------------
// Per-Device Lock-Free / Sharded Fast Caches (Format Support, Descriptor
// Increments, Root Signature Metadata, Shader SHA-256, Generic Compute PSO)
// ---------------------------------------------------------------------------

struct RootSigFastRecord {
    std::vector<uint8_t> bytes;
    std::array<uint8_t, 32> sha256{};
};

struct ShaderBytecodeKey {
    const void* ptr = nullptr;
    SIZE_T length = 0u;
    uint64_t head0 = 0ull;
    uint64_t head1 = 0ull;
    uint64_t head2 = 0ull;
    uint64_t mid0 = 0ull;
    uint64_t tail0 = 0ull;

    bool operator==(const ShaderBytecodeKey& o) const noexcept = default;
};

struct ShaderBytecodeKeyHash {
    size_t operator()(const ShaderBytecodeKey& k) const noexcept
    {
        uint64_t h = 14695981039346656037ull;
        auto mix = [&h](uint64_t v) noexcept {
            h ^= v;
            h *= 1099511628211ull;
        };
        mix(static_cast<uint64_t>(reinterpret_cast<UINT_PTR>(k.ptr)));
        mix(static_cast<uint64_t>(k.length));
        mix(k.head0);
        mix(k.head1);
        mix(k.head2);
        mix(k.mid0);
        mix(k.tail0);
        return static_cast<size_t>(h);
    }
};

struct ShaderPairKey {
    ShaderBytecodeKey vs{};
    ShaderBytecodeKey ps{};

    bool operator==(const ShaderPairKey& o) const noexcept = default;
};

struct ShaderPairKeyHash {
    size_t operator()(const ShaderPairKey& k) const noexcept
    {
        const ShaderBytecodeKeyHash kh{};
        uint64_t h = static_cast<uint64_t>(kh(k.vs));
        h ^= static_cast<uint64_t>(kh(k.ps)) + 0x9e3779b97f4a7c15ull + (h << 6u) + (h >> 2u);
        return static_cast<size_t>(h);
    }
};

struct FormatSupportCacheSlot {
    std::atomic<uint8_t> state{0u}; // 0=empty, 1=populating, 2=ready
    bool supportedOk = false;
    D3D12_FORMAT_SUPPORT1 support1 = D3D12_FORMAT_SUPPORT1_NONE;
    D3D12_FORMAT_SUPPORT2 support2 = D3D12_FORMAT_SUPPORT2_NONE;
};

struct DeviceFastState : std::enable_shared_from_this<DeviceFastState> {
    static constexpr size_t kFormatCacheSize = 256u;
    static constexpr size_t kMaxRootSigEntries = 4096u;
    static constexpr size_t kMaxShaderSha256Entries = 16384u;
    static constexpr size_t kMaxNonBinkPairEntries = 16384u;
    static constexpr size_t kMaxSingleCpuMirrorBytes = 16u * 1024u * 1024u;
    static constexpr size_t kMaxTotalCpuMirrorBytes = 64u * 1024u * 1024u;

    std::array<std::atomic<UINT>, 4u> descriptorIncrements{};
    std::array<FormatSupportCacheSlot, kFormatCacheSize> formatSupport{};
    std::array<std::atomic<uint8_t>, kFormatCacheSize> msaaSupportBits{};

    std::atomic<bool> detileWarmupTriggered{false};
    pc_compat::Rdna2DetilePsoWarmup detilePsoWarmup{};

    std::mutex cpuMirrorMutex;
    std::vector<void*> cpuMirrorAllocations;
    size_t cpuMirrorTotalBytes = 0u;

    mutable std::shared_mutex rootSigMutex;
    std::unordered_map<const void*, std::shared_ptr<const RootSigFastRecord>> rootSigCache;

    mutable std::shared_mutex shaderSha256Mutex;
    std::unordered_map<ShaderBytecodeKey, std::array<uint8_t, 32>, ShaderBytecodeKeyHash> shaderSha256Cache;

    mutable std::shared_mutex nonBinkMutex;
    std::unordered_set<ShaderPairKey, ShaderPairKeyHash> nonBinkPairCache;
    std::unordered_set<const void*> knownBinkRoots;
    std::atomic<bool> anyBinkRegistered{false};

    std::mutex translatedCompilerMutex;
    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> translatedLib;
    std::shared_ptr<pc_compat::translated_shader_cache::AsyncPsoCompiler> asyncPsoCompiler;
    std::shared_ptr<pc_compat::translated_gfx::LazyGraphicsPsoMaterializer> lazyGfxMaterializer =
        std::make_shared<pc_compat::translated_gfx::LazyGraphicsPsoMaterializer>();
    ID3D12Device* translatedCompilerDevice = nullptr;
    bool translatedCompilerInitAttempted = false;

    std::mutex indirectClampMutex;
    std::shared_ptr<pc_compat::ScarlettIndirectClampPass> indirectClampPass;

    std::mutex translatedPageDirectoryMutex;
    std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory> translatedPageDirectory;
    bool translatedPageDirectoryAttempted = false;

    // Tri-state cached device capability checks: 0=unqueried, 1=unsupported, 2=supported.
    std::atomic<uint8_t> depthBoundsTestSupport{0u};
    std::atomic<uint8_t> independentStencilMaskSupport{0u};
    std::atomic<uint8_t> meshShaderSupport{0u};

    std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory>
    EnsureTranslatedPageDirectory(ScarlettDevice* self) noexcept;

    std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory>
    GetTranslatedPageDirectory() noexcept;

    std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedPageDirectoryResources>
    GetPopulatedTranslatedPageDirectoryResources() noexcept;

    bool IsTranslatedSlotMemoryReadyForPsoGate(ScarlettDevice* self) noexcept;

    bool QueryDepthBoundsTestSupportedCached(ID3D12Device* desktop) noexcept;
    bool QueryIndependentStencilMasksSupportedCached(ID3D12Device* desktop) noexcept;
    bool QueryMeshShaderSupportedCached(ID3D12Device* desktop) noexcept;

    std::shared_ptr<pc_compat::translated_shader_cache::AsyncPsoCompiler> EnsureTranslatedCompiler(
        ID3D12Device* desktop,
        std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary>* outLib = nullptr) noexcept;

    std::shared_ptr<pc_compat::ScarlettIndirectClampPass> EnsureIndirectClampPass(ID3D12Device* desktop) noexcept;

    bool QueryFormatSupportCached(
        ID3D12Device* desktop,
        DXGI_FORMAT fmt,
        D3D12_FEATURE_DATA_FORMAT_SUPPORT& outSupport) noexcept;

    bool QueryMsaaSampleCountCached(
        ID3D12Device* desktop,
        DXGI_FORMAT fmt,
        UINT sampleCount) noexcept;

    void OnRootSignatureDestroyed(const void* rawPtr, const void* canonicalPtr) noexcept;

    bool IsKnownNonBinkPair(
        const ShaderBytecodeKey& vsKey,
        const ShaderBytecodeKey& psKey,
        const void* rootPtr) const noexcept;

    bool IsKnownBinkRoot(const void* rootPtr) const noexcept;
    void MarkBinkObserved(const void* rootPtr) noexcept;
    void RecordNonBinkPair(const ShaderBytecodeKey& vsKey, const ShaderBytecodeKey& psKey) noexcept;

    void EnsureDetilePsoWarmupStarted(ID3D12Device* desktop) noexcept;

    void* AllocateCpuStagingMirror(size_t bytes) noexcept;
    void ReleaseCpuStagingMirror(void* ptr, size_t bytes) noexcept;

    void Shutdown() noexcept;
};

// Caller must hold a live reference to self (true for all COM device methods).
DeviceFastState* GetOrCreateDeviceFastState(const ScarlettDevice* self) noexcept;
std::shared_ptr<DeviceFastState> GetOrCreateDeviceFastStateShared(const ScarlettDevice* self) noexcept;
void DestroyDeviceFastState(const ScarlettDevice* self) noexcept;

bool BuildShaderBytecodeKey(const void* ptr, SIZE_T length, ShaderBytecodeKey& outKey) noexcept;
bool GetOrComputeShaderSha256(
    DeviceFastState* state,
    const void* ptr,
    SIZE_T length,
    std::array<uint8_t, 32>& outDigest,
    ShaderBytecodeKey* outKey = nullptr) noexcept;
void FormatSha256HexLower(const uint8_t digest[32], char (&out)[65]) noexcept;

// ---------------------------------------------------------------------------
// Root-Signature Fast Record & Compute Root Context Helpers
// ---------------------------------------------------------------------------

void StoreRootSignatureFastRecord(
    const ScarlettDevice* self,
    ID3D12RootSignature* root,
    const void* blob,
    SIZE_T blobBytes) noexcept;

std::shared_ptr<const RootSigFastRecord> LookupRootSignatureFastRecord(
    const ScarlettDevice* self,
    ID3D12RootSignature* root) noexcept;

bool TryExtractEmbeddedRts0Chunk(
    const D3D12_SHADER_BYTECODE& cs,
    std::vector<uint8_t>& outBlob) noexcept;

bool ResolveComputeRootSignatureContext(
    const ScarlettDevice* self,
    ID3D12RootSignature* rootSig,
    const D3D12_SHADER_BYTECODE& cs,
    std::shared_ptr<const RootSigFastRecord>& outFastRecord,
    std::vector<uint8_t>& outFallbackBlob,
    std::array<uint8_t, 32>& outSha256) noexcept;

void PopulateComputeTranslationOptions(
    const ScarlettDevice* self,
    ID3D12RootSignature* rootSig,
    const D3D12_SHADER_BYTECODE& cs,
    uint64_t callerRva,
    pc_compat::ComputeTranslationOptions& outOptions,
    std::shared_ptr<const RootSigFastRecord>& outFastRecordStorage,
    std::vector<uint8_t>& outRootBlobStorage,
    std::array<uint8_t, 32>& outRootSha256Storage) noexcept;

// ---------------------------------------------------------------------------
// Device OOM Recovery & Fatal Failure Diagnostics
// ---------------------------------------------------------------------------

bool TryReclaimVramOnOom(ScarlettDevice* self) noexcept;

inline bool IsFatalDeviceFailureHr(HRESULT hr) noexcept
{
    return hr == E_OUTOFMEMORY ||
           hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

__declspec(noinline) void LogDeviceFatalFailureSlow(
    ID3D12Device* desktopDevice,
    const pc_compat::ScarlettVramBudget* vramBudget,
    const char* methodName,
    HRESULT hr,
    void* callerReturnAddr,
    bool retriedAfterOom) noexcept;

inline void MaybeLogDeviceFatalFailure(
    ScarlettDevice* self,
    const char* methodName,
    HRESULT hr,
    void* callerReturnAddr,
    bool retriedAfterOom = false) noexcept
{
    if (FAILED(hr) && IsFatalDeviceFailureHr(hr)) [[unlikely]] {
        LogDeviceFatalFailureSlow(
            self ? self->desktop.Get() : nullptr,
            self ? self->vramBudget.get() : nullptr,
            methodName, hr, callerReturnAddr, retriedAfterOom);
    }
}

template<typename CreateFn>
HRESULT CreateWithOomRetry(
    ScarlettDevice* self,
    const char* methodName,
    void* callerReturnAddr,
    CreateFn&& createFn,
    bool logOnFatal = true)
{
    HRESULT hr = createFn();
    bool retried = false;
    if (hr == E_OUTOFMEMORY && TryReclaimVramOnOom(self)) [[unlikely]] {
        retried = true;
        hr = createFn();
    }
    if (logOnFatal) {
        MaybeLogDeviceFatalFailure(self, methodName, hr, callerReturnAddr, retried);
    }
    return hr;
}

// ---------------------------------------------------------------------------
// Shared Scarlett ABI Flag/Enum Translation Helpers
// ---------------------------------------------------------------------------

inline constexpr UINT kScarlettFenceFlagDstorageDebugUseAfterFree = 0x80u;
inline constexpr UINT kScarlettDescriptorHeapTypeSamplerUnbounded = 4u;
inline constexpr UINT kScarlettCommandListTypeDma = 16u;
inline constexpr UINT kScarlettCommandQueueFlagPriorityMask = 0x0F000000u;
inline constexpr UINT kScarlettPipelineStateFlagToolDebug = 0x80000000u;
inline constexpr UINT kScarlettPipelineStateXboxOnlyFlagsMask =
    0x00008000u | // D3D12XBOX_PIPELINE_STATE_FLAG_DISABLE_RB_PLUS
    0x00100000u | // D3D12XBOX_PIPELINE_STATE_FLAG_VS_NGG
    0x00200000u | // D3D12XBOX_PIPELINE_STATE_FLAG_DISABLE_AUTO_DPBB
    0x00400000u;  // D3D12XBOX_PIPELINE_STATE_FLAG_DELETE_UNUSED_PARAMS
inline constexpr UINT kScarlettBufferSrvFlagStridedTyped = 0x2u;
inline constexpr UINT kScarlettBufferUavFlagStridedTyped = 0x2u;

inline constexpr D3D12_DESCRIPTOR_HEAP_TYPE TranslateScarlettDescriptorHeapType(
    D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    return (static_cast<UINT>(type) == kScarlettDescriptorHeapTypeSamplerUnbounded)
        ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
        : type;
}

inline constexpr D3D12_COMMAND_LIST_TYPE TranslateScarlettCommandListType(
    D3D12_COMMAND_LIST_TYPE type) noexcept
{
    return (static_cast<UINT>(type) == kScarlettCommandListTypeDma)
        ? D3D12_COMMAND_LIST_TYPE_COPY
        : type;
}

inline constexpr D3D12_COMMAND_QUEUE_FLAGS SanitizeScarlettCommandQueueFlags(
    D3D12_COMMAND_QUEUE_FLAGS flags) noexcept
{
    return static_cast<D3D12_COMMAND_QUEUE_FLAGS>(
        static_cast<UINT>(flags) & ~kScarlettCommandQueueFlagPriorityMask);
}

inline constexpr D3D12_PIPELINE_STATE_FLAGS TranslateScarlettPipelineStateFlags(
    D3D12_PIPELINE_STATE_FLAGS flags) noexcept
{
    const UINT raw = static_cast<UINT>(flags);
    UINT desktop = raw & ~(kScarlettPipelineStateFlagToolDebug | kScarlettPipelineStateXboxOnlyFlagsMask);
    if ((raw & kScarlettPipelineStateFlagToolDebug) != 0u) {
        desktop |= static_cast<UINT>(D3D12_PIPELINE_STATE_FLAG_TOOL_DEBUG);
    }
    return static_cast<D3D12_PIPELINE_STATE_FLAGS>(desktop);
}

inline constexpr D3D12_QUERY_HEAP_TYPE TranslateScarlettQueryHeapType(
    D3D12_QUERY_HEAP_TYPE type) noexcept
{
    switch (static_cast<UINT>(type)) {
    case 7u:  // D3D12XBOX_QUERY_HEAP_TYPE_DMA_TIMESTAMP
    case 10u: // D3D12XBOX_QUERY_HEAP_TYPE_TIMESTAMP_NO_SYNC
    case 11u: // D3D12XBOX_QUERY_HEAP_TYPE_DMA_TIMESTAMP_NO_SYNC
        return D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    case 9u:  // D3D12XBOX_QUERY_HEAP_TYPE_OCCLUSION_NO_SYNC
        return D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    default:
        return type;
    }
}

// ---------------------------------------------------------------------------
// Fast Descriptor View VTable Entrypoints (defined in device_fast_state.cpp)
// ---------------------------------------------------------------------------

void STDMETHODCALLTYPE CreateShaderResourceViewFast(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest);

void STDMETHODCALLTYPE CreateUnorderedAccessViewFast(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest);

void STDMETHODCALLTYPE CreateRenderTargetViewSafe(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_RENDER_TARGET_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest);

void STDMETHODCALLTYPE CreateDepthStencilViewSafe(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest);

// ---------------------------------------------------------------------------
// Graphics PSO VTable Entrypoints (defined in device_pso_creation.cpp)
// ---------------------------------------------------------------------------

HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineStateWithOomRecovery(
    ScarlettDevice* self,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc,
    REFIID riid,
    void** ppPipelineState);

HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineStateX0x1E0(
    ScarlettDevice* self,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* baseDesc,
    UINT numExtendedDescs,
    const void* extendedDescs,
    REFIID iid,
    void** out);

} // namespace pc_compat::d3d12_internal::device_detail
