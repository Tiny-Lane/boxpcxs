#include "device_internal.h"
#include "../../material/scarlett_stream_parser.h"
#include "../../scarlett_sha256.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../translated/translated_ambient_pass.h"

#include <climits>
#include <cstdio>
#include <stdexcept>

namespace pc_compat::d3d12_internal {

namespace {

uint8_t ComputeScarlettPsoRenderFlags(
    const D3D12_BLEND_DESC& blend,
    const D3D12_RASTERIZER_DESC& rasterizer,
    D3D12_DEPTH_WRITE_MASK depthWriteMask) noexcept
{
    uint8_t flags = 0u;
    if (blend.AlphaToCoverageEnable != FALSE) {
        flags |= pc_compat::kScarlettPsoFlagAlphaToCoverage;
    }
    if (blend.RenderTarget[0].BlendEnable != FALSE) {
        flags |= pc_compat::kScarlettPsoFlagRt0BlendEnable;
    }
    if (rasterizer.CullMode == D3D12_CULL_MODE_NONE) {
        flags |= pc_compat::kScarlettPsoFlagCullNone;
    } else if (rasterizer.CullMode == D3D12_CULL_MODE_FRONT) {
        flags |= pc_compat::kScarlettPsoFlagCullFront;
    }
    if (rasterizer.FrontCounterClockwise == FALSE) {
        flags |= pc_compat::kScarlettPsoFlagFrontClockwise;
    }
    if (depthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO) {
        flags |= pc_compat::kScarlettPsoFlagDepthWriteZero;
    }
    return flags;
}

uint8_t ComputeScarlettPsoRenderFlags(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    return ComputeScarlettPsoRenderFlags(
        desc.BlendState, desc.RasterizerState, desc.DepthStencilState.DepthWriteMask);
}

// Safely extracts render-state flags from the verified 0x2B0 Scarlett graphics pipeline stream:
//   0x088 tag=BLEND(8),          payload at 0x08C: D3D12_BLEND_DESC (0x148 B)
//   0x1E0 tag=RASTERIZER(10),    payload at 0x1E4: D3D12_RASTERIZER_DESC (0x2C B)
//   0x210 tag=DEPTH_STENCIL1(21) or DEPTH_STENCIL(11), payload at 0x214: DepthWriteMask
uint8_t ExtractScarlett2B0StreamRenderFlags(const D3D12_PIPELINE_STATE_STREAM_DESC& stream) noexcept
{
    constexpr SIZE_T kScarlett2B0Size = 0x2B0u;
    constexpr SIZE_T kOffBlendTag = 0x088u;
    constexpr SIZE_T kOffBlendDesc = 0x08Cu;
    constexpr SIZE_T kOffRasterizerTag = 0x1E0u;
    constexpr SIZE_T kOffRasterizerDesc = 0x1E4u;
    constexpr SIZE_T kOffDepthStencilTag = 0x210u;
    constexpr SIZE_T kOffDepthStencilDesc = 0x214u;
    static_assert(kOffBlendDesc + sizeof(D3D12_BLEND_DESC) <= kScarlett2B0Size);
    static_assert(kOffRasterizerDesc + sizeof(D3D12_RASTERIZER_DESC) <= kScarlett2B0Size);
    static_assert(kOffDepthStencilDesc + sizeof(D3D12_DEPTH_STENCIL_DESC1) <= kScarlett2B0Size);

    if (!stream.pPipelineStateSubobjectStream || stream.SizeInBytes < kScarlett2B0Size) {
        return 0u;
    }
    std::array<unsigned char, kScarlett2B0Size> copy{};
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            copy.data(), stream.pPipelineStateSubobjectStream, kScarlett2B0Size)) {
        return 0u;
    }

    uint8_t flags = 0u;
    UINT tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffBlendTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
        D3D12_BLEND_DESC blend{};
        std::memcpy(&blend, copy.data() + kOffBlendDesc, sizeof(blend));
        if (blend.AlphaToCoverageEnable != FALSE) {
            flags |= pc_compat::kScarlettPsoFlagAlphaToCoverage;
        }
        if (blend.RenderTarget[0].BlendEnable != FALSE) {
            flags |= pc_compat::kScarlettPsoFlagRt0BlendEnable;
        }
    }

    tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffRasterizerTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
        D3D12_RASTERIZER_DESC rasterizer{};
        std::memcpy(&rasterizer, copy.data() + kOffRasterizerDesc, sizeof(rasterizer));
        if (rasterizer.CullMode == D3D12_CULL_MODE_NONE) {
            flags |= pc_compat::kScarlettPsoFlagCullNone;
        } else if (rasterizer.CullMode == D3D12_CULL_MODE_FRONT) {
            flags |= pc_compat::kScarlettPsoFlagCullFront;
        }
        if (rasterizer.FrontCounterClockwise == FALSE) {
            flags |= pc_compat::kScarlettPsoFlagFrontClockwise;
        }
    }

    tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffDepthStencilTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
        tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL) {
        D3D12_DEPTH_STENCIL_DESC ds{};
        std::memcpy(&ds, copy.data() + kOffDepthStencilDesc, sizeof(ds));
        if (ds.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO) {
            flags |= pc_compat::kScarlettPsoFlagDepthWriteZero;
        }
    }
    return flags;
}

using pc_compat::translated_shader_cache::PackCache;

PackCache& ObservedTranslatedPack() noexcept
{
    auto& pack = PackCache::DefaultInstance();
    static const bool announced = [&pack]() noexcept {
        if (pack.IsLoaded()) {
            pc_compat::Trace("[pc_compat][translated-pack] startup %s", pack.FormatTelemetryLine().data());
        }
        return pack.IsLoaded();
    }();
    (void)announced;
    return pack;
}

void TraceTranslatedPack(const char* slot, const char* outcome, HRESULT hr,
                         std::atomic<uint64_t>& counter) noexcept
{
    if (pc_compat::ShouldSampleHotTrace(counter)) {
        pc_compat::Trace("[pc_compat][translated-pack] slot=%s result=%s hr=0x%08lX %s",
            slot, outcome, static_cast<DWORD>(hr), ObservedTranslatedPack().FormatTelemetryLine().data());
    }
}

// GDKX 261000 extended PSO descriptors contain a UINT tag followed by
// a 4-byte-aligned union. Only the active union member is inspected.
struct ScarlettComputePsoExtension {
    UINT type;
    UINT limits[6];
};
struct ScarlettGraphicsPsoExtension {
    UINT type;
    UINT payload[15];
};
static_assert(sizeof(ScarlettComputePsoExtension) == 28);
static_assert(sizeof(ScarlettGraphicsPsoExtension) == 64);

HRESULT ValidateComputePsoExtensions(UINT count, const void* descriptors) noexcept
{
    if (!count) return S_OK;
    if (!descriptors) return E_POINTER;
    if (count != 1u) return E_INVALIDARG;
    ScarlettComputePsoExtension ext{};
    std::memcpy(&ext, descriptors, sizeof(ext));
    if (ext.type != 0u) return E_INVALIDARG;
    // All six SDK default shader limits are zero (unrestricted/default).
    for (UINT limit : ext.limits) {
        if (limit != 0u) return E_NOTIMPL;
    }
    return S_OK;
}

HRESULT ValidateGraphicsPsoExtensions(UINT count, const void* descriptors) noexcept
{
    if (!count) return S_OK;
    if (!descriptors) return E_POINTER;
    if (count > 4u) return E_INVALIDARG;
    const auto* bytes = static_cast<const unsigned char*>(descriptors);
    UINT seen = 0u;
    for (UINT i = 0; i < count; ++i) {
        ScarlettGraphicsPsoExtension ext{};
        std::memcpy(&ext, bytes + i * sizeof(ext), sizeof(ext));
        if (ext.type > 3u || (seen & (1u << ext.type))) return E_INVALIDARG;
        seen |= 1u << ext.type;
        // Depth/stencil options include explicit back-face masks and
        // reference values; they are not equivalent to a zeroed base PSO.
        if (ext.type == 1u) return E_NOTIMPL;
        const UINT activeWords = ext.type == 0u ? 8u : ext.type == 2u ? 15u : 3u;
        for (UINT word = 0; word < activeWords; ++word) {
            const UINT expected = ext.type == 2u && word == 0u ? 0xffffffffu : 0u;
            if (ext.payload[word] != expected) return E_NOTIMPL;
        }
    }
    return S_OK;
}

// Private marker IID for identifying our GDKX-aligned compute PSO proxy.
// {9E7B4F2A-3D61-4C8E-A512-7B904E2C11D4}
constexpr GUID kScarlettComputePsoProxyIid = {
    0x9e7b4f2au, 0x3d61u, 0x4c8eu, {0xa5u, 0x12u, 0x7bu, 0x90u, 0x4eu, 0x2cu, 0x11u, 0xd4u}};

// Unique COM identity returned immediately on cold-miss async compute PSO compilation.
// computeRegistry maps this distinct pointer to the real translated PSO once background compile lands.
// Must be 16-byte aligned with a 0x20-byte readable cache block at +0x10..+0x2F
// because the title's inlined GDKX SetPipelineState executes aligned vmovaps
// loads from [pPipelineState + 0x10] and [pPipelineState + 0x20].
// The original title bytecode may point into a temporary deserialize buffer.
// Intern immutable copies by content so repeated title PSOs do not retain
// thousands of duplicate shader blobs. Weak entries never keep bytecode alive.
std::shared_ptr<const std::vector<uint8_t>> RetainPsoBytes(const void* data, size_t size)
{
    if (!size) return {};
    if (!data) throw std::invalid_argument("null PSO bytes");
    std::array<uint8_t, 32> digest{};
    pc_compat::ComputeSha256(data, size, digest.data());
    const std::string key(reinterpret_cast<const char*>(digest.data()), digest.size());
    static std::mutex mutex;
    static std::unordered_map<std::string, std::weak_ptr<const std::vector<uint8_t>>> cache;
    std::lock_guard lock(mutex);
    if (const auto it = cache.find(key); it != cache.end()) {
        if (auto held = it->second.lock()) return held;
    }
    if (cache.size() >= 16384u) {
        for (auto it = cache.begin(); it != cache.end();) {
            if (it->second.expired()) it = cache.erase(it); else ++it;
        }
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    auto held = std::make_shared<const std::vector<uint8_t>>(bytes, bytes + size);
    cache.insert_or_assign(key, held);
    return held;
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
class alignas(16) AsyncComputePsoIdentity final : public ID3D12PipelineState {
public:
    explicit AsyncComputePsoIdentity(
        ID3D12PipelineState* native, ID3D12Device* device = nullptr,
        std::weak_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> registry = {},
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* original = nullptr) noexcept
        : native_(native), desktopDevice_(device), registry_(std::move(registry))
    {
        if (!original) return;
        try {
            originalShader_ = RetainPsoBytes(original->CS.pShaderBytecode, original->CS.BytecodeLength);
            originalCache_ = RetainPsoBytes(original->CachedPSO.pCachedBlob, original->CachedPSO.CachedBlobSizeInBytes);
            originalRoot_ = original->pRootSignature;
            originalDesc_ = *original;
            originalDesc_.CS.pShaderBytecode = originalShader_ ? originalShader_->data() : nullptr;
            originalDesc_.CachedPSO.pCachedBlob = originalCache_ ? originalCache_->data() : nullptr;
            originalDescStatus_ = S_OK;
        } catch (const std::bad_alloc&) {
            originalDescStatus_ = E_OUTOFMEMORY;
        } catch (...) {
            originalDescStatus_ = E_INVALIDARG;
        }
    }

    [[nodiscard]] ID3D12PipelineState* NativePipeline() const noexcept
    {
        return native_.Get();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (IsEqualIID(riid, kScarlettComputePsoProxyIid)) {
            AddRef();
            *ppv = this;
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(riid, __uuidof(ID3D12DeviceChild)) || IsEqualIID(riid, __uuidof(ID3D12Pageable)) ||
            IsEqualIID(riid, __uuidof(ID3D12PipelineState))) {
            AddRef();
            *ppv = static_cast<ID3D12PipelineState*>(this);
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
        const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().Unregister(
                static_cast<const void*>(this));
            if (const auto registry = registry_.lock()) {
                registry->Unregister(this);
            }
            delete this;
        }
        return rem;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* dataSize, void* data) override
    {
        return native_ ? native_->GetPrivateData(guid, dataSize, data) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT dataSize, const void* data) override
    {
        return native_ ? native_->SetPrivateData(guid, dataSize, data) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* data) override
    {
        return native_ ? native_->SetPrivateDataInterface(guid, data) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override
    {
        return native_ ? native_->SetName(name) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppvDevice) override
    {
        if (!ppvDevice) {
            return E_POINTER;
        }
        *ppvDevice = nullptr;
        return native_ ? native_->GetDevice(riid, ppvDevice)
                       : desktopDevice_->QueryInterface(riid, ppvDevice);
    }
    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** ppBlob) override
    {
        if (!ppBlob) {
            return E_POINTER;
        }
        *ppBlob = nullptr;
        return native_ ? native_->GetCachedBlob(ppBlob) : DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }

    // GDKX 261000 ID3D12PipelineState Xbox extension slots (+0x48..+0x68):
    //   +0x48 GetGraphicsDesc
    //   +0x50 GetComputeDesc
    //   +0x58 GetInformationX
    //   +0x60 SetOptionX
    //   +0x68 PatchShadersX
    virtual HRESULT STDMETHODCALLTYPE GetGraphicsDesc(
        D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, void*, UINT, void*, void*) noexcept
    {
        if (!desc) return E_POINTER;
        TraceUnsupportedExtension("GetGraphicsDesc");
        return E_NOTIMPL;
    }

    virtual HRESULT STDMETHODCALLTYPE GetComputeDesc(
        D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, void* extended, UINT count) noexcept
    {
        if (!desc || (count && !extended)) return E_POINTER;
        if (FAILED(originalDescStatus_)) return originalDescStatus_;
        if (count > 1u) return E_INVALIDARG;
        if (count) {
            UINT type = 0u;
            std::memcpy(&type, extended, sizeof(type));
            if (type != 0u) return E_INVALIDARG;
            // The only accepted extended compute descriptor is the SDK default.
            const ScarlettComputePsoExtension defaults{};
            std::memcpy(extended, &defaults, sizeof(defaults));
        }
        // Borrowed pointers remain valid for the lifetime of this PSO.
        *desc = originalDesc_;
        return S_OK;
    }

    virtual HRESULT STDMETHODCALLTYPE GetInformationX(
        UINT type, UINT64 flags, ID3DBlob** ppBlob) noexcept
    {
        if (!ppBlob) return E_POINTER;
        *ppBlob = nullptr;
        TraceUnsupportedExtension("GetInformationX", type, flags);
        return type <= 1u ? E_NOTIMPL : E_INVALIDARG;
    }

    virtual HRESULT STDMETHODCALLTYPE SetOptionX(
        UINT type, UINT64 flags, UINT size, const void* data) noexcept
    {
        if (type > 3u) return E_INVALIDARG;
        if (size && !data) return E_POINTER;
        // Desktop PSOs are immutable. In particular, LDS and private scratch
        // changes cannot be acknowledged without changing the translated shader.
        TraceUnsupportedExtension("SetOptionX", type, flags, size);
        return E_NOTIMPL;
    }

    virtual HRESULT STDMETHODCALLTYPE PatchShadersX(
        const void*, const void*, const void*, const void*,
        const void*, const void*, const void*, const void*) noexcept
    {
        // GDKX 261000 takes exactly eight optional shader pointers, no flags.
        TraceUnsupportedExtension("PatchShadersX");
        return E_NOTIMPL;
    }

private:
    static void TraceUnsupportedExtension(const char* name, UINT type = 0u,
                                          UINT64 flags = 0u, UINT size = 0u) noexcept
    {
        static std::atomic<UINT64> calls{0};
        if (pc_compat::ShouldSampleHotTrace(calls)) {
            pc_compat::Trace("[pc_compat] Scarlett PSO %s unsupported type=%u flags=0x%llX size=%u",
                             name, type, static_cast<unsigned long long>(flags), size);
        }
    }

    std::atomic<ULONG> refs_{1u};
    alignas(16) const std::array<std::byte, 0x20> cacheStorage_{};
    ComPtr<ID3D12PipelineState> native_;
    ComPtr<ID3D12Device> desktopDevice_;
    std::weak_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> registry_;
    D3D12_COMPUTE_PIPELINE_STATE_DESC originalDesc_{};
    HRESULT originalDescStatus_ = E_NOTIMPL;
    ComPtr<ID3D12RootSignature> originalRoot_;
    std::shared_ptr<const std::vector<uint8_t>> originalShader_, originalCache_;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif
static_assert(alignof(AsyncComputePsoIdentity) >= 16u);
static_assert(sizeof(AsyncComputePsoIdentity) >= 0x38u);

HRESULT WrapNativeComputePipelineForTitle(
    ID3D12PipelineState* nativePso,
    REFIID iid,
    void** out, const D3D12_COMPUTE_PIPELINE_STATE_DESC* original,
    std::weak_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> registry) noexcept
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!nativePso) {
        return E_INVALIDARG;
    }
    auto* proxy = new (std::nothrow) AsyncComputePsoIdentity(nativePso, nullptr, std::move(registry), original);
    if (!proxy) {
        return E_OUTOFMEMORY;
    }
    const HRESULT hr = proxy->QueryInterface(iid, out);
    proxy->Release();
    return hr;
}

bool AsyncTranslatedPsoEnabled() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_ASYNC_TRANSLATED_PSO", value, 2u);
        return !(len == 1u && value[0] == L'0');
    }();
    return enabled;
}

uint32_t EffectiveTranslatedRejectFeatureMask(ScarlettDevice* self) noexcept
{
    uint32_t mask = pc_compat::translated_shader_cache::kRejectFeatureMaskWithStrides &
        ~pc_compat::translated_shader_cache::kFeatHalfViews;
    if ((pc_compat::translated_shader_cache::SlotMemoryOptInEnabledByEnv() ||
         IsTranslatedBvhRaytracingEnabled()) && self && self->desktop) {
        device_detail::DeviceFastState* fast = device_detail::GetOrCreateDeviceFastState(self);
        if (fast && fast->IsTranslatedSlotMemoryReadyForPsoGate(self)) {
            mask &= ~pc_compat::translated_shader_cache::kFeatSlotMemory;
        } else {
            static std::atomic<bool> s_loggedGated{false};
            if (!s_loggedGated.exchange(true, std::memory_order_relaxed)) {
                pc_compat::Trace(
                    "[pc_compat][slot-memory] PC_COMPAT_D3D12_SLOT_MEMORY=1 ignored: "
                    "page directory runtime wiring not ready (refusing empty/unwired activation)");
            }
        }
    }
    if (pc_compat::translated_shader_cache::RootIndexedViewsOptInEnabledByEnv()) {
        mask &= ~pc_compat::translated_shader_cache::kFeatRootIndexedViews;
    }
    return mask;
}

// PSO creation validates and compiles bytecode. The recorder separately
// checks slot-memory backing before submitting work that uses the page directory.
uint32_t TranslatedComputeCreationRejectMask(ScarlettDevice* self) noexcept
{
    return EffectiveTranslatedRejectFeatureMask(self) &
        ~pc_compat::translated_shader_cache::kFeatSlotMemory;
}

void TraceTranslatedShaderAudit(
    const char* slotTag,
    const pc_compat::translated_shader_cache::ShaderAuditEntry& audit) noexcept
{
    if (!pc_compat::TraceEnabled()) {
        return;
    }
    if (audit.hitCount != 1u && (audit.hitCount & (audit.hitCount - 1u)) != 0u) {
        return;
    }
    static std::atomic<uint64_t> s_logged{0ull};
    const uint64_t seq = s_logged.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (seq > 128u && (seq & (seq - 1ull)) != 0ull) {
        return;
    }
    char sha16[17]{};
    for (size_t i = 0u; i < 8u; ++i) {
        std::snprintf(sha16 + i * 2u, 3u, "%02x", static_cast<unsigned>(audit.sourceSha256[i]));
    }
    pc_compat::Trace(
        "[pc_compat][translated-pack-audit] slot=%s stage=%u inPack=%u sha=%s feat=0x%03X rej=0x%03X hits=%u",
        slotTag ? slotTag : "?",
        static_cast<unsigned>(audit.stage),
        audit.foundInPack ? 1u : 0u,
        sha16,
        static_cast<unsigned>(audit.featureMask),
        static_cast<unsigned>(audit.rejectedFeatureBits),
        static_cast<unsigned>(audit.hitCount));
}

HRESULT TryCreateAsyncTranslatedCompute(
    ScarlettDevice* self,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
    UINT sourceSlot,
    REFIID iid,
    void** out,
    const pc_compat::ComputeShaderInspection* preInspection = nullptr) noexcept
try
{
    if (!self || !self->desktop || !self->computeRegistry || !desc.pRootSignature ||
        !AsyncTranslatedPsoEnabled() || !IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
        return S_FALSE;
    }
    const pc_compat::ComputeShaderInspection inspection = preInspection
        ? *preInspection
        : pc_compat::InspectComputeShader(desc.CS);
    // Compile by bytecode identity, never by a shader-family exclusion list.
    // BVH availability is resolved by the runtime bindings, not a dummy PSO.
    auto& pack = ObservedTranslatedPack();
    if (!pack.IsLoaded()) {
        return S_FALSE;
    }
    pc_compat::translated_shader_cache::ShaderAuditEntry audit{};
    const auto* entry = pack.FindMatchingEntry(
        pc_compat::translated_shader_cache::Stage::Compute,
        desc.CS,
        TranslatedComputeCreationRejectMask(self),
        &audit);
    if (!entry) {
        TraceTranslatedShaderAudit(sourceSlot == 0x218u ? "0x218" : "0x1F0", audit);
        return S_FALSE;
    }
    device_detail::DeviceFastState* fast = device_detail::GetOrCreateDeviceFastState(self);
    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> lib;
    auto compiler = fast ? fast->EnsureTranslatedCompiler(self->desktop.Get(), &lib) : nullptr;
    if (!compiler || !lib) {
        return S_FALSE;
    }

    // Defer DXIL disk read, root signature synthesis, and native compute PSO
    // creation until first bind/dispatch via LazyComputePsoRegistry.
    auto* proxy = new (std::nothrow) AsyncComputePsoIdentity(
        nullptr, self->desktop.Get(), self->computeRegistry, &desc);
    if (!proxy) {
        return E_OUTOFMEMORY;
    }
    const void* titlePsoKey = static_cast<const void*>(proxy);
    pc_compat::translated_shader_cache::LazyComputeDescriptor lazyDesc{
        entry, self->desktop, &pack, lib, compiler};
    if (!pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().RegisterLazy(
            titlePsoKey, std::move(lazyDesc))) {
        proxy->Release();
        return S_FALSE;
    }
    const HRESULT registered = ScarlettDevice::RegisterComputePipelineObject(
        self, proxy, desc.pRootSignature, true, false, &inspection, sourceSlot);
    if (FAILED(registered)) {
        proxy->Release();
        return registered;
    }
    *out = static_cast<ID3D12PipelineState*>(proxy);
    return S_OK;
}
catch (...) {
    return S_FALSE;
}

void TranslateScarlettGraphicsPsoFormats(
    ScarlettDevice* self,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    const UINT clampedRts = (std::min)(
        desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    desc.NumRenderTargets = clampedRts;
    device_detail::DeviceFastState* fast = self ? device_detail::GetOrCreateDeviceFastState(self) : nullptr;
    auto supportsRtFormat = [&](DXGI_FORMAT candidate) noexcept -> bool {
        if (!self || !self->desktop || candidate == DXGI_FORMAT_UNKNOWN) {
            return false;
        }
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        const bool ok = fast
            ? fast->QueryFormatSupportCached(self->desktop.Get(), candidate, support)
            : (support.Format = candidate,
               SUCCEEDED(self->desktop->CheckFeatureSupport(
                   D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))));
        return ok && ((support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0);
    };
    auto resolveConcreteRtvFormat = [](DXGI_FORMAT fmt) noexcept -> DXGI_FORMAT {
        switch (fmt) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R32G32B32_TYPELESS:    return DXGI_FORMAT_R32G32B32_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R8G8_TYPELESS:         return DXGI_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_FLOAT;
        case DXGI_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
            return DXGI_FORMAT_R8_UINT;
        default:
            return fmt;
        }
    };
    for (UINT i = 0u; i < clampedRts; ++i) {
        DXGI_FORMAT fmt = TranslateScarlettFormatToDesktop(
            desc.RTVFormats[i], ScarlettFormatUse::RenderTarget);
        fmt = resolveConcreteRtvFormat(fmt);
        if (fmt == DXGI_FORMAT_B4G4R4A4_UNORM || fmt == DXGI_FORMAT_B5G5R5A1_UNORM) {
            if (self && self->desktop && !supportsRtFormat(fmt)) {
                fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        } else if (fmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
            if (!self || !self->desktop || !supportsRtFormat(fmt)) {
                fmt = DXGI_FORMAT_R11G11B10_FLOAT;
            }
        }
        desc.RTVFormats[i] = fmt;
    }
    for (UINT i = clampedRts; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        desc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
    }
    if (desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
        if (static_cast<UINT>(desc.DSVFormat) == pc_compat::kScarlettDxgiFormatR16_UNORM_X8_TYPELESS) {
            desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        } else {
            DXGI_FORMAT dsvFmt = TranslateScarlettFormatToDesktop(
                desc.DSVFormat, ScarlettFormatUse::DepthStencil);
            switch (dsvFmt) {
            case DXGI_FORMAT_R32G8X24_TYPELESS:
            case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
                dsvFmt = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
                break;
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
                dsvFmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
                break;
            case DXGI_FORMAT_R32_TYPELESS:
            case DXGI_FORMAT_R32_FLOAT:
                dsvFmt = DXGI_FORMAT_D32_FLOAT;
                break;
            case DXGI_FORMAT_R16_TYPELESS:
            case DXGI_FORMAT_R16_UNORM:
                dsvFmt = DXGI_FORMAT_D16_UNORM;
                break;
            default:
                break;
            }
            desc.DSVFormat = dsvFmt;
        }
    }
}

void ClampScarlettGraphicsPsoSampleDesc(
    ScarlettDevice* self,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    const UINT requestedCount = desc.SampleDesc.Count;
    if (requestedCount <= 1u) {
        desc.SampleDesc = {1u, 0u};
        return;
    }
    if (!self || !self->desktop) {
        desc.SampleDesc = {requestedCount, 0u};
        return;
    }
    device_detail::DeviceFastState* fast = device_detail::GetOrCreateDeviceFastState(self);
    auto supportsAllActiveTargets = [&](UINT count) noexcept -> bool {
        bool anyTarget = false;
        for (UINT i = 0u; i < desc.NumRenderTargets && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            const DXGI_FORMAT rtFmt = desc.RTVFormats[i];
            if (rtFmt == DXGI_FORMAT_UNKNOWN) {
                continue;
            }
            anyTarget = true;
            const bool ok = fast
                ? fast->QueryMsaaSampleCountCached(self->desktop.Get(), rtFmt, count)
                : false;
            if (!ok) {
                return false;
            }
        }
        if (desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
            anyTarget = true;
            const bool ok = fast
                ? fast->QueryMsaaSampleCountCached(self->desktop.Get(), desc.DSVFormat, count)
                : false;
            if (!ok) {
                return false;
            }
        }
        if (!anyTarget) {
            return fast
                ? fast->QueryMsaaSampleCountCached(self->desktop.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, count)
                : false;
        }
        return true;
    };
    UINT selectedCount = 1u;
    if (supportsAllActiveTargets(requestedCount)) {
        selectedCount = requestedCount;
    } else {
        for (const UINT candidate : {16u, 8u, 4u, 2u}) {
            if (candidate < requestedCount && supportsAllActiveTargets(candidate)) {
                selectedCount = candidate;
                break;
            }
        }
    }
    desc.SampleDesc = {selectedCount, 0u};
}

HRESULT ScheduleTranslatedGraphicsOverlayFromEntries(
    ScarlettDevice* self,
    const pc_compat::translated_shader_cache::PackIndexEntry* primaryEntry,
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry,
    bool isMesh,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& graphicsDesc,
    const D3D12_DEPTH_STENCIL_DESC1& depthStencil1,
    bool requestedDepthBounds,
    const void* titlePsoKey) noexcept
try
{
    if (!self || !self->desktop || !self->pipelineRegistry || !primaryEntry || !titlePsoKey) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto& pack = ObservedTranslatedPack();
    const bool hasPs = (psEntry != nullptr);

    device_detail::DeviceFastState* fast = device_detail::GetOrCreateDeviceFastState(self);
    if (isMesh) {
        const bool meshSupported = fast
            ? fast->QueryMeshShaderSupportedCached(self->desktop.Get())
            : false;
        if (!meshSupported) {
            pack.NoteGfxSchedRejectStage();
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    const bool depthBoundsSupported = requestedDepthBounds
        ? (fast ? fast->QueryDepthBoundsTestSupportedCached(self->desktop.Get()) : false)
        : false;
    const bool useDepthStencil1 = requestedDepthBounds && depthBoundsSupported;
    if (requestedDepthBounds && !depthBoundsSupported) {
        // Adapter lacks DepthBoundsTestSupported; clear DepthBoundsTestEnable and still compile.
        pack.NoteGfxSchedRejectDepthBounds();
    }

    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> lib;
    auto compiler = fast ? fast->EnsureTranslatedCompiler(self->desktop.Get(), &lib) : nullptr;
    if (!compiler || !lib) {
        pack.NoteGfxSchedRejectPrep();
        return DXGI_ERROR_UNSUPPORTED;
    }

    using pc_compat::translated_shader_cache::AsyncPsoCompiler;
    using pc_compat::translated_shader_cache::TranslatedPipelineLibrary;
    using LazyGfxSpec = pc_compat::translated_gfx::LazyGraphicsPsoSpec;
    using LazyGfxMaterializer = pc_compat::translated_gfx::LazyGraphicsPsoMaterializer;
    using Registry = pc_compat::scarlett_pipeline::GraphicsPipelineRegistry;

    auto spec = std::make_shared<LazyGfxSpec>();
    spec->desc = graphicsDesc;
    spec->desc.pRootSignature = nullptr;
    spec->desc.VS = {};
    spec->desc.PS = {};
    spec->desc.DS = {};
    spec->desc.HS = {};
    spec->desc.GS = {};
    spec->desc.StreamOutput = {};
    spec->desc.CachedPSO = {};
    spec->depthStencil1 = depthStencil1;
    spec->depthStencil1.DepthBoundsTestEnable = useDepthStencil1 ? TRUE : FALSE;
    spec->primaryEntry = primaryEntry;
    spec->psEntry = psEntry;
    spec->isMesh = isMesh;
    spec->useDepthStencil1 = useDepthStencil1;
    spec->isRectList = !isMesh &&
        pc_compat::translated_gfx::IsXboxRectListTopologyType(graphicsDesc.PrimitiveTopologyType);
    TranslateScarlettGraphicsPsoFormats(self, spec->desc);
    ClampScarlettGraphicsPsoSampleDesc(self, spec->desc);
    pc_compat::translated_shader_cache::detail::SanitizeIntegerRtBlend(spec->desc);
    if (!isMesh) {
        spec->desc.PrimitiveTopologyType =
            pc_compat::translated_shader_cache::detail::SanitizeGraphicsPrimitiveTopologyType(
                spec->desc.PrimitiveTopologyType);
    }
    if (!isMesh && spec->desc.InputLayout.NumElements > 0u && spec->desc.InputLayout.pInputElementDescs) {
        const UINT n = (std::min)(spec->desc.InputLayout.NumElements, 32u);
        spec->inputElements.resize(n);
        spec->semanticNames.resize(n);
        for (UINT i = 0u; i < n; ++i) {
            spec->inputElements[i] = spec->desc.InputLayout.pInputElementDescs[i];
            if (spec->inputElements[i].SemanticName) {
                char nameBuf[64]{};
                if (pc_compat::detail::SehCopyCurrentProcessMemory(
                        nameBuf, spec->inputElements[i].SemanticName, sizeof(nameBuf) - 1u)) {
                    nameBuf[sizeof(nameBuf) - 1u] = '\0';
                    spec->semanticNames[i] = nameBuf;
                }
            }
        }
    }
    spec->FixupInputLayoutPointers();
    const std::shared_ptr<const LazyGfxSpec> constSpec = std::move(spec);

    const auto binding = self->pipelineRegistry->Find(titlePsoKey);
    if (!binding || !binding->translatedOverlay.Slot()) {
        pack.NoteGfxSchedRejectPrep();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const auto& slot = binding->translatedOverlay.Slot();
    slot->SetScreenPassPriority(pc_compat::translated_gfx::IsScreenPassPriorityDesc(
        constSpec->isMesh, constSpec->inputElements.size(), constSpec->desc));
    const auto materializer = fast ? fast->lazyGfxMaterializer : nullptr;

    if (hasPs && constSpec->desc.NumRenderTargets == 1u &&
        Registry::AlternateRtvColorSpace(constSpec->desc.RTVFormats[0]) != DXGI_FORMAT_UNKNOWN &&
        materializer) {
        slot->SetColorSpaceFactory(
            [constSpec, desktop = self->desktop,
             weakMat = std::weak_ptr<LazyGfxMaterializer>(materializer),
             weakLibrary = std::weak_ptr<TranslatedPipelineLibrary>(lib)]
            (const Registry::TranslatedOverlay& base, DXGI_FORMAT format)
                -> std::shared_ptr<const Registry::TranslatedOverlay> {
                const auto mat = weakMat.lock();
                if (!mat || !base.root || !base.plan) {
                    return {};
                }
                const auto library = weakLibrary.lock();
                pc_compat::translated_gfx::MaterializedGraphicsPso variant{};
                const auto onFatal = [desktop](const char* tag, HRESULT hr) {
                    if (device_detail::IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                        device_detail::LogDeviceFatalFailureSlow(desktop.Get(), nullptr, tag, hr, nullptr, false);
                    }
                };
                const HRESULT hr = mat->MaterializeColorSpaceVariant(
                    desktop.Get(), ObservedTranslatedPack(), library, constSpec,
                    base.root.Get(), *base.plan, format, variant, onFatal);
                if (FAILED(hr) || !variant.pipeline || !variant.rootSignature || !variant.plan) {
                    return {};
                }
                return std::make_shared<Registry::TranslatedOverlay>(
                    Registry::TranslatedOverlay{
                        std::move(variant.pipeline),
                        std::move(variant.rootSignature),
                        std::move(variant.plan),
                        variant.isRectListVariant,
                        variant.rectListGsSignatureHash});
            });
    }
    if (materializer) {
        slot->SetTargetVariantFactory(
            [constSpec, desktop = self->desktop,
             weakMat = std::weak_ptr<LazyGfxMaterializer>(materializer),
             weakLibrary = std::weak_ptr<TranslatedPipelineLibrary>(lib)]
            (const Registry::TranslatedOverlay& base, const Registry::GraphicsTargetSignature& sig)
                -> std::shared_ptr<const Registry::TranslatedOverlay> {
                const auto mat = weakMat.lock();
                if (!mat || !base.root || !base.plan) {
                    return {};
                }
                const auto library = weakLibrary.lock();
                pc_compat::translated_gfx::GraphicsTargetSignature gfxSig{};
                gfxSig.numRtvs = sig.numRtvs;
                for (UINT i = 0u; i < 8u; ++i) {
                    gfxSig.rtvFormats[i] = sig.rtvFormats[i];
                }
                gfxSig.dsvFormat = sig.dsvFormat;
                gfxSig.sampleCount = sig.sampleCount;
                pc_compat::translated_gfx::MaterializedGraphicsPso variant{};
                const auto onFatal = [desktop](const char* tag, HRESULT hr) {
                    if (device_detail::IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                        device_detail::LogDeviceFatalFailureSlow(desktop.Get(), nullptr, tag, hr, nullptr, false);
                    }
                };
                const HRESULT hr = mat->MaterializeTargetVariant(
                    desktop.Get(), ObservedTranslatedPack(), library, constSpec,
                    base.root.Get(), *base.plan, gfxSig, variant, onFatal);
                if (FAILED(hr) || !variant.pipeline || !variant.rootSignature || !variant.plan) {
                    return {};
                }
                return std::make_shared<Registry::TranslatedOverlay>(
                    Registry::TranslatedOverlay{
                        std::move(variant.pipeline),
                        std::move(variant.rootSignature),
                        std::move(variant.plan),
                        variant.isRectListVariant,
                        variant.rectListGsSignatureHash});
            });
    }
    if (!isMesh && materializer) {
        slot->SetRectListVariantFactory(
            [constSpec, desktop = self->desktop,
             weakMat = std::weak_ptr<LazyGfxMaterializer>(materializer),
             weakLibrary = std::weak_ptr<TranslatedPipelineLibrary>(lib)]
            (const Registry::TranslatedOverlay& base, const Registry::GraphicsTargetSignature* sig)
                -> std::shared_ptr<const Registry::TranslatedOverlay> {
                const auto mat = weakMat.lock();
                if (!mat || !base.root || !base.plan) {
                    return {};
                }
                const auto library = weakLibrary.lock();
                pc_compat::translated_gfx::GraphicsTargetSignature gfxSig{};
                const pc_compat::translated_gfx::GraphicsTargetSignature* gfxSigPtr = nullptr;
                if (sig) {
                    gfxSig.numRtvs = sig->numRtvs;
                    for (UINT i = 0u; i < 8u; ++i) {
                        gfxSig.rtvFormats[i] = sig->rtvFormats[i];
                    }
                    gfxSig.dsvFormat = sig->dsvFormat;
                    gfxSig.sampleCount = sig->sampleCount;
                    gfxSigPtr = &gfxSig;
                }
                pc_compat::translated_gfx::MaterializedGraphicsPso variant{};
                const auto onFatal = [desktop](const char* tag, HRESULT hr) {
                    if (device_detail::IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                        device_detail::LogDeviceFatalFailureSlow(desktop.Get(), nullptr, tag, hr, nullptr, false);
                    }
                };
                const HRESULT hr = mat->MaterializeRectListVariant(
                    desktop.Get(), ObservedTranslatedPack(), library, constSpec,
                    base.root.Get(), *base.plan, gfxSigPtr, variant, onFatal);
                if (FAILED(hr) || !variant.pipeline || !variant.rootSignature || !variant.plan) {
                    return {};
                }
                return std::make_shared<Registry::TranslatedOverlay>(
                    Registry::TranslatedOverlay{
                        std::move(variant.pipeline),
                        std::move(variant.rootSignature),
                        std::move(variant.plan),
                        variant.isRectListVariant,
                        variant.rectListGsSignatureHash});
            });
    }

    if (!materializer) {
        pack.NoteGfxSchedRejectPrep();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const std::weak_ptr<LazyGfxMaterializer> weakMat = materializer;
    const std::weak_ptr<TranslatedPipelineLibrary> weakLib = lib;
    const std::weak_ptr<AsyncPsoCompiler> weakCompiler = compiler;
    const std::weak_ptr<Registry::TranslatedOverlaySlot> weakSlot = slot;
    ComPtr<ID3D12Device> desktopKeep = self->desktop;
    if (!self->pipelineRegistry->AttachTranslatedLazyCompile(
            titlePsoKey,
            [weakMat, weakLib, weakCompiler, weakSlot, desktopKeep = std::move(desktopKeep),
             constSpec, titlePsoKey](uint64_t attempt) mutable -> HRESULT {
                if (pc_compat::TraceEnabled()) {
                    char primaryHex[65]{}, psHex[65]{};
                    device_detail::FormatSha256HexLower(constSpec->primaryEntry->sourceSha256.data(), primaryHex);
                    if (constSpec->psEntry) {
                        device_detail::FormatSha256HexLower(constSpec->psEntry->sourceSha256.data(), psHex);
                    }
                    const auto traceSlot = weakSlot.lock();
                    pc_compat::Trace(
                        "[pc_compat][gfx-demand] pso=%p overlay=%p attempt=%llu primary=%s ps=%s mesh=%u nRt=%u rtv0=%u dsv=%u topo=%u inputs=%zu",
                        titlePsoKey, traceSlot.get(), static_cast<unsigned long long>(attempt),
                        primaryHex, constSpec->psEntry ? psHex : "none", constSpec->isMesh ? 1u : 0u,
                        constSpec->desc.NumRenderTargets, static_cast<UINT>(constSpec->desc.RTVFormats[0]),
                        static_cast<UINT>(constSpec->desc.DSVFormat),
                        static_cast<UINT>(constSpec->desc.PrimitiveTopologyType),
                        constSpec->inputElements.size());
                }
                const auto mat = weakMat.lock();
                if (!mat) {
                    return E_FAIL;
                }
                const auto libRef = weakLib.lock();
                const auto compRef = weakCompiler.lock();
                const auto onFatal = [desktopKeep](const char* tag, HRESULT hr) {
                    if (device_detail::IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                        device_detail::LogDeviceFatalFailureSlow(desktopKeep.Get(), nullptr, tag, hr, nullptr, false);
                    }
                };
                return mat->MaterializeOnFirstBind(
                    desktopKeep.Get(),
                    ObservedTranslatedPack(),
                    libRef,
                    compRef,
                    constSpec,
                    [weakSlot, constSpec, attempt](HRESULT hr, pc_compat::translated_gfx::MaterializedGraphicsPso built) {
                        if (SUCCEEDED(hr) && built.pipeline && built.rootSignature && built.plan) {
                            if (const auto targetSlot = weakSlot.lock()) {
                                targetSlot->PublishLazyOverlay(attempt, Registry::TranslatedOverlay{
                                    std::move(built.pipeline),
                                    std::move(built.rootSignature),
                                    std::move(built.plan),
                                    built.isRectListVariant,
                                    built.rectListGsSignatureHash});
                            }
                            return;
                        }
                        if (const auto targetSlot = weakSlot.lock()) {
                            targetSlot->FinishLazyCompileFailure(attempt, hr, device_detail::IsFatalDeviceFailureHr(hr));
                        }
                        static std::atomic<uint64_t> s_failLogCount{0ull};
                        if (pc_compat::TraceEnabled() && pc_compat::ShouldSampleHotTrace(s_failLogCount)) {
                            pc_compat::Trace(
                                "[pc_compat][translated-gfx-compile-fail] isMesh=%u hasPs=%u ds1=%u nRt=%u rtv0=%u dsv=%u topo=%u hr=0x%08lX",
                                constSpec->isMesh ? 1u : 0u, constSpec->psEntry ? 1u : 0u,
                                constSpec->useDepthStencil1 ? 1u : 0u,
                                constSpec->desc.NumRenderTargets, static_cast<UINT>(constSpec->desc.RTVFormats[0]),
                                static_cast<UINT>(constSpec->desc.DSVFormat),
                                static_cast<UINT>(constSpec->desc.PrimitiveTopologyType),
                                static_cast<DWORD>(hr));
                        }
                    },
                    pc_compat::translated_shader_cache::LazyTranslatedPsoSyncOnFirstBind(),
                    onFatal,
                    [weakSlot, weakCompiler, attempt](const std::wstring& key) {
                        if (const auto target = weakSlot.lock()) {
                            const auto jobKey = pc_compat::translated_shader_cache::detail::Fnv1a64Update(
                                14695981039346656037ull, key.data(), key.size() * sizeof(wchar_t));
                            pc_compat::sync_diag::Note(pc_compat::sync_diag::GfxPendingKey,
                                pc_compat::sync_diag::Ptr(target.get()), jobKey, attempt);
                            return target->BindPendingPromotion(attempt, [weakCompiler, key] {
                                if (const auto worker = weakCompiler.lock()) {
                                    (void)worker->PriorityPromote(key, true);
                                }
                            });
                        }
                        return false;
                    });
            },
            slot.get())) {
        pack.NoteGfxSchedRejectPrep();
        return DXGI_ERROR_UNSUPPORTED;
    }
    pack.NoteLazyRegistered();
    lib->NoteLazyRegistered();
    return S_OK;
}
catch (...) {
    return E_FAIL;
}

HRESULT ScheduleTranslatedGraphicsOverlay0x2B0(
    ScarlettDevice* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    const void* titlePsoKey) noexcept
try
{
    if (!self || !self->desktop || !self->pipelineRegistry || !titlePsoKey ||
        !AsyncTranslatedPsoEnabled()) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto& pack = ObservedTranslatedPack();
    if (!pack.IsLoaded() || stream.SizeInBytes != 0x2B0u || !stream.pPipelineStateSubobjectStream) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const auto* raw = static_cast<const unsigned char*>(stream.pPipelineStateSubobjectStream);
    UINT vsTag = UINT_MAX, psTag = UINT_MAX;
    D3D12_SHADER_BYTECODE vsBc{}, psBc{};
    std::memcpy(&vsTag, raw + 0x10u, sizeof(vsTag));
    std::memcpy(&vsBc, raw + 0x18u, sizeof(vsBc));
    std::memcpy(&psTag, raw + 0x28u, sizeof(psTag));
    std::memcpy(&psBc, raw + 0x30u, sizeof(psBc));
    const bool isMesh = (vsTag == kScarlettGraphicsStreamMeshTag);
    const bool isVs = (vsTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS);
    if (isMesh) {
        pack.NoteMsSchedAttempt();
    }
    if ((!isMesh && !isVs) || !vsBc.pShaderBytecode || vsBc.BytecodeLength < 32u) {
        pack.NoteGfxSchedRejectStage();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const uint32_t rejectMask = EffectiveTranslatedRejectFeatureMask(self);
    pc_compat::translated_shader_cache::ShaderAuditEntry audit{};
    if (psBc.BytecodeLength != 0u &&
        (psTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ||
         !psBc.pShaderBytecode || psBc.BytecodeLength < 32u)) {
        pack.NoteGfxSchedRejectStage();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool hasPs = (psTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS &&
                        psBc.pShaderBytecode != nullptr && psBc.BytecodeLength >= 32u);
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry = nullptr;
    static const bool auditMissingPair = Enabled(L"PC_COMPAT_D3D12_SHADER_AUDIT");
    const PackCache::LinkedMeshLookup linked{
        hasPs ? psBc : D3D12_SHADER_BYTECODE{}, psEntry, auditMissingPair};
    const auto* primaryEntry = pack.FindMatchingEntry(
        isMesh ? pc_compat::translated_shader_cache::Stage::Mesh
               : pc_compat::translated_shader_cache::Stage::Vertex,
        vsBc, rejectMask, &audit, isMesh ? &linked : nullptr);
    if (!primaryEntry) {
        TraceTranslatedShaderAudit(isMesh ? "0x2B0-MS" : "0x2B0-VS", audit);
        pack.NoteGfxSchedRejectPackMiss();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (hasPs && !psEntry) {
        psEntry = pack.FindMatchingEntry(
            pc_compat::translated_shader_cache::Stage::Pixel,
            psBc,
            rejectMask,
            &audit);
        if (!psEntry) {
            TraceTranslatedShaderAudit("0x2B0-PS", audit);
            pack.NoteGfxSchedRejectPackMiss();
            return DXGI_ERROR_UNSUPPORTED;
        }
    }

    const auto parsed = pc_compat::ParseScarlettGraphicsPipelineStream(stream);
    if (FAILED(parsed.parseStatus)) {
        pack.NoteGfxSchedRejectParse();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (parsed.isAmplificationShader && parsed.graphicsDesc.HS.BytecodeLength != 0u) {
        pack.NoteGfxSchedRejectAs();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (parsed.graphicsDesc.GS.BytecodeLength != 0u || parsed.graphicsDesc.HS.BytecodeLength != 0u ||
        parsed.graphicsDesc.DS.BytecodeLength != 0u || parsed.graphicsDesc.StreamOutput.NumEntries != 0u) {
        pack.NoteGfxSchedRejectStage();
        return DXGI_ERROR_UNSUPPORTED;
    }

    return ScheduleTranslatedGraphicsOverlayFromEntries(
        self, primaryEntry, psEntry, isMesh, parsed.graphicsDesc, parsed.depthStencil1,
        parsed.depthBoundsTestEnable, titlePsoKey);
}
catch (...) {
    return E_FAIL;
}

bool TryExtractDeserializedComputeDxbc(
    const void* desc,
    std::vector<unsigned char>& outDxbc,
    pc_compat::ComputeShaderInspection& outInspection,
    UINT64& outQ1,
    UINT64& outQ2) noexcept
{
    outDxbc.clear();
    outInspection = {};
    outQ1 = 0ull;
    outQ2 = 0ull;
    if (!desc) {
        return false;
    }

    std::array<UINT64, 6> q{};
    size_t readQwords = 0u;
    if (FastSehCopyCurrentProcessMemory(q.data(), desc, sizeof(q))) {
        readQwords = 6u;
    } else if (FastSehCopyCurrentProcessMemory(q.data(), desc, 3u * sizeof(UINT64))) {
        readQwords = 3u;
    } else {
        return false;
    }
    outQ1 = q[1];
    outQ2 = q[2];

    struct CandidateSlice {
        UINT64 ptr;
        UINT64 size;
    };
    std::array<CandidateSlice, 3> candidates{};
    size_t candidateCount = 0u;
    candidates[candidateCount++] = {q[1], q[2]};
    if (readQwords >= 6u) {
        candidates[candidateCount++] = {q[4], q[5]};
    }
    candidates[candidateCount++] = {q[2], q[1]};

    constexpr UINT64 kMinPtr = 0x10000ull;
    constexpr UINT64 kMaxBlobBytes = 16ull * 1024ull * 1024ull;
    constexpr size_t kHeaderScanWindow = 4096u;

    try {
        std::array<unsigned char, kHeaderScanWindow + 32u> probe{};
        for (size_t c = 0u; c < candidateCount; ++c) {
            const UINT64 ptrVal = candidates[c].ptr;
            const UINT64 sizeVal = candidates[c].size;
            if (ptrVal < kMinPtr || sizeVal < 32ull || sizeVal > kMaxBlobBytes) {
                continue;
            }
            const size_t probeLen = static_cast<size_t>((std::min)(
                sizeVal, static_cast<UINT64>(kHeaderScanWindow + 32u)));
            if (!FastSehCopyCurrentProcessMemory(
                    probe.data(), reinterpret_cast<const void*>(static_cast<UINT_PTR>(ptrVal)), probeLen)) {
                continue;
            }
            const size_t maxOff = (std::min)(probeLen - 32u, kHeaderScanWindow);
            for (size_t off = 0u; off <= maxOff; off += 4u) {
                if (std::memcmp(probe.data() + off, "DXBC", 4u) != 0) {
                    continue;
                }
                UINT32 version = 0u;
                UINT32 totalSize = 0u;
                UINT32 chunkCount = 0u;
                std::memcpy(&version, probe.data() + off + 20u, sizeof(version));
                std::memcpy(&totalSize, probe.data() + off + 24u, sizeof(totalSize));
                std::memcpy(&chunkCount, probe.data() + off + 28u, sizeof(chunkCount));
                if (version != 1u || totalSize < 32u ||
                    static_cast<UINT64>(off) + static_cast<UINT64>(totalSize) > sizeVal ||
                    chunkCount == 0u || chunkCount > 64u) {
                    continue;
                }
                std::vector<unsigned char> fullDxbc(totalSize);
                if (off + totalSize <= probeLen) {
                    std::memcpy(fullDxbc.data(), probe.data() + off, totalSize);
                } else if (!FastSehCopyCurrentProcessMemory(
                               fullDxbc.data(),
                               reinterpret_cast<const void*>(static_cast<UINT_PTR>(ptrVal + off)),
                               totalSize)) {
                    continue;
                }
                size_t foundOff = 0u;
                size_t foundSize = 0u;
                pc_compat::ComputeShaderInspection info{};
                if (pc_compat::FindEmbeddedDxbcComputeContainer(fullDxbc, foundOff, foundSize, info) &&
                    foundOff == 0u && foundSize == totalSize) {
                    // Also scan prefix/suffix of the serialized PSO wrapper if the shader name
                    // is stored outside the inner DXBC container.
                    if (info.ambientRole == pc_compat::translated_shader_cache::AmbientPassRole::None ||
                        info.leftOutFamily == pc_compat::translated_shader_cache::LeftOutComputeFamily::None) {
                        if (info.ambientRole == pc_compat::translated_shader_cache::AmbientPassRole::None) {
                            info.ambientRole = pc_compat::translated_shader_cache::DetectAmbientPassRoleFromBytes(
                                probe.data(), probeLen);
                        }
                        if (info.leftOutFamily == pc_compat::translated_shader_cache::LeftOutComputeFamily::None) {
                            info.leftOutFamily = pc_compat::translated_shader_cache::DetectLeftOutComputeFamilyFromBytes(
                                probe.data(), probeLen);
                        }
                        const UINT64 tailOff = static_cast<UINT64>(off) + static_cast<UINT64>(totalSize);
                        if (tailOff < sizeVal &&
                            (info.ambientRole == pc_compat::translated_shader_cache::AmbientPassRole::None ||
                             info.leftOutFamily == pc_compat::translated_shader_cache::LeftOutComputeFamily::None)) {
                            const size_t tailBytes = static_cast<size_t>((std::min)(
                                sizeVal - tailOff, UINT64{4096u}));
                            std::array<unsigned char, 4096u> tailBuf{};
                            if (FastSehCopyCurrentProcessMemory(
                                    tailBuf.data(),
                                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(ptrVal + tailOff)),
                                    tailBytes)) {
                                if (info.ambientRole == pc_compat::translated_shader_cache::AmbientPassRole::None) {
                                    info.ambientRole = pc_compat::translated_shader_cache::DetectAmbientPassRoleFromBytes(
                                        tailBuf.data(), tailBytes);
                                }
                                if (info.leftOutFamily == pc_compat::translated_shader_cache::LeftOutComputeFamily::None) {
                                    info.leftOutFamily = pc_compat::translated_shader_cache::DetectLeftOutComputeFamilyFromBytes(
                                        tailBuf.data(), tailBytes);
                                }
                            }
                        }
                    }
                    outDxbc = std::move(fullDxbc);
                    outInspection = std::move(info);
                    return true;
                }
            }
        }
    } catch (...) {
        outDxbc.clear();
        outInspection = {};
    }
    return false;
}

static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS) == 0x18u);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) == 0x19u);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) == 0x1Au);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) == 0x1Bu);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) == 0x1Cu);

struct TranslatedScarlettSubobjectStream {
    std::vector<uint8_t> desktopBytes;
    ID3D12RootSignature* rootSignature = nullptr;
    D3D12_SHADER_BYTECODE primaryShader{};
    D3D12_SHADER_BYTECODE ps{};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsDesc{};
    D3D12_DEPTH_STENCIL_DESC1 depthStencil1{};
    DXGI_FORMAT rtvFormats[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    UINT numRenderTargets = 0u;
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT originalDsvFormat = DXGI_FORMAT_UNKNOWN;
    uint8_t renderFlags = 0u;
    bool hasPrimaryShader = false;
    bool isMesh = false;
    bool hasAmplificationShader = false;
    bool hasUnsupportedStages = false;
    bool depthBoundsTestEnable = false;
    bool hasComputeShader = false;
    bool hasAnyShader = false;
    bool allShadersDesktopBytecode = true;
};

// GDKX 261000 gen9/d3d12_xs.h:12699-12711
struct ScarlettDepthStencilOptionsDesc {
    BOOL BackFaceDisable;
    BOOL DepthBoundsDisable;
    BOOL ColorWritesOnDepthFailEnable;
    BOOL ColorWritesOnDepthPassDisable;
    UINT8 StencilReadMaskBack;
    UINT8 StencilWriteMaskBack;
    UINT8 StencilTestRefValueFront;
    UINT8 StencilTestRefValueBack;
    UINT8 StencilOpRefValueFront;
    UINT8 StencilOpRefValueBack;
};
static_assert(sizeof(ScarlettDepthStencilOptionsDesc) == 24u);
static_assert(alignof(ScarlettDepthStencilOptionsDesc) == 4u);

bool IsDesktopDxbcOrDxilBytecode(const D3D12_SHADER_BYTECODE& bc) noexcept
{
    if (bc.BytecodeLength == 0u) {
        return bc.pShaderBytecode == nullptr;
    }
    if (!bc.pShaderBytecode) {
        return false;
    }
    // DXBC also wraps stripped Scarlett shaders. Only desktop program chunks
    // with desktop-compatible bitcode can be sent to the host PSO compiler.
    const auto info = pc_compat::InspectShaderBytecode(bc);
    if (info.container == pc_compat::BytecodeContainerKind::Dxbc) {
        return true;
    }
    return info.container == pc_compat::BytecodeContainerKind::Dxil &&
        pc_compat::InspectComputeShader(bc).disposition ==
            pc_compat::ComputeTranslationDisposition::NativeDesktopPassthrough;
}

bool TranslateScarlettPipelineStateStream(
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    TranslatedScarlettSubobjectStream& out) noexcept
{
    out = {};
    // GDKX 261000 gen9/d3dx12_xs.h defaults: CD3DX12_RASTERIZER_DESC(CD3DX12_DEFAULT),
    // CD3DX12_DEPTH_STENCIL_DESC1(CD3DX12_DEFAULT) (DepthEnable=TRUE),
    // CD3DX12_BLEND_DESC(CD3DX12_DEFAULT).
    out.graphicsDesc.SampleMask = UINT_MAX;
    out.graphicsDesc.SampleDesc = {1u, 0u};
    out.graphicsDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    out.graphicsDesc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    out.graphicsDesc.RasterizerState.FrontCounterClockwise = FALSE;
    out.graphicsDesc.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
    out.graphicsDesc.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
    out.graphicsDesc.RasterizerState.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
    out.graphicsDesc.RasterizerState.DepthClipEnable = TRUE;
    out.graphicsDesc.RasterizerState.MultisampleEnable = FALSE;
    out.graphicsDesc.RasterizerState.AntialiasedLineEnable = FALSE;
    out.graphicsDesc.RasterizerState.ForcedSampleCount = 0u;
    out.graphicsDesc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    constexpr D3D12_DEPTH_STENCILOP_DESC kDefaultStencilOp = {
        D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP,
        D3D12_COMPARISON_FUNC_ALWAYS};
    out.graphicsDesc.DepthStencilState.DepthEnable = TRUE;
    out.graphicsDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    out.graphicsDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    out.graphicsDesc.DepthStencilState.StencilEnable = FALSE;
    out.graphicsDesc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    out.graphicsDesc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    out.graphicsDesc.DepthStencilState.FrontFace = kDefaultStencilOp;
    out.graphicsDesc.DepthStencilState.BackFace = kDefaultStencilOp;
    std::memcpy(&out.depthStencil1, &out.graphicsDesc.DepthStencilState,
                sizeof(D3D12_DEPTH_STENCIL_DESC));
    out.depthStencil1.DepthBoundsTestEnable = FALSE;
    out.graphicsDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    out.graphicsDesc.BlendState.AlphaToCoverageEnable = FALSE;
    out.graphicsDesc.BlendState.IndependentBlendEnable = FALSE;
    for (auto& rt : out.graphicsDesc.BlendState.RenderTarget) {
        rt.BlendEnable = FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_ZERO;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    constexpr SIZE_T kMaxStreamBytes = 64u * 1024u;
    if (!stream.pPipelineStateSubobjectStream || stream.SizeInBytes < sizeof(UINT) ||
        stream.SizeInBytes > kMaxStreamBytes) {
        return false;
    }
    std::vector<uint8_t> srcBytes;
    try {
        srcBytes.resize(stream.SizeInBytes);
        out.desktopBytes.reserve(stream.SizeInBytes);
    } catch (...) {
        return false;
    }
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            srcBytes.data(), stream.pPipelineStateSubobjectStream, stream.SizeInBytes)) {
        return false;
    }

    const auto alignUp = [](size_t v, size_t a) noexcept -> size_t {
        return (v + (a - 1u)) & ~(a - 1u);
    };
    const auto appendDesktop = [&](UINT desktopTag, const void* payload, size_t payloadSize, size_t payloadAlign) noexcept -> bool {
        const size_t base = out.desktopBytes.size();
        const size_t payloadOff = alignUp(sizeof(UINT), payloadAlign);
        const size_t totalSize = alignUp(payloadOff + payloadSize, sizeof(void*));
        try {
            out.desktopBytes.resize(base + totalSize, 0u);
        } catch (...) {
            return false;
        }
        std::memcpy(out.desktopBytes.data() + base, &desktopTag, sizeof(desktopTag));
        std::memcpy(out.desktopBytes.data() + base + payloadOff, payload, payloadSize);
        return true;
    };

    size_t offset = 0u;
    bool hasDepthStencilSubobject = false;
    bool hasDsOptions = false;
    ScarlettDepthStencilOptionsDesc dsOptions{};
    UINT desktopDsTag = UINT_MAX;
    size_t desktopDsPayloadOffset = 0u;
    while (offset < srcBytes.size()) {
        if (offset + sizeof(UINT) > srcBytes.size()) {
            return false;
        }
        UINT rawTag = UINT_MAX;
        std::memcpy(&rawTag, srcBytes.data() + offset, sizeof(rawTag));

        size_t payloadAlign = 4u;
        size_t payloadSize = 0u;
        UINT desktopTag = rawTag;
        bool skipSubobject = false;

        switch (rawTag) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            payloadAlign = alignof(ID3D12RootSignature*);
            payloadSize = sizeof(ID3D12RootSignature*);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
            payloadAlign = alignof(D3D12_SHADER_BYTECODE);
            payloadSize = sizeof(D3D12_SHADER_BYTECODE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
            payloadAlign = alignof(D3D12_STREAM_OUTPUT_DESC);
            payloadSize = sizeof(D3D12_STREAM_OUTPUT_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
            payloadAlign = alignof(D3D12_BLEND_DESC);
            payloadSize = sizeof(D3D12_BLEND_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
            payloadAlign = alignof(UINT);
            payloadSize = sizeof(UINT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
            payloadAlign = alignof(D3D12_RASTERIZER_DESC);
            payloadSize = sizeof(D3D12_RASTERIZER_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            payloadAlign = alignof(D3D12_DEPTH_STENCIL_DESC);
            payloadSize = sizeof(D3D12_DEPTH_STENCIL_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
            payloadAlign = alignof(D3D12_INPUT_LAYOUT_DESC);
            payloadSize = sizeof(D3D12_INPUT_LAYOUT_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
            payloadAlign = alignof(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
            payloadSize = sizeof(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            payloadAlign = alignof(D3D12_PRIMITIVE_TOPOLOGY_TYPE);
            payloadSize = sizeof(D3D12_PRIMITIVE_TOPOLOGY_TYPE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
            payloadAlign = alignof(D3D12_RT_FORMAT_ARRAY);
            payloadSize = sizeof(D3D12_RT_FORMAT_ARRAY);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
            payloadAlign = alignof(DXGI_FORMAT);
            payloadSize = sizeof(DXGI_FORMAT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
            payloadAlign = alignof(DXGI_SAMPLE_DESC);
            payloadSize = sizeof(DXGI_SAMPLE_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
            payloadAlign = alignof(UINT);
            payloadSize = sizeof(UINT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            payloadAlign = alignof(D3D12_CACHED_PIPELINE_STATE);
            payloadSize = sizeof(D3D12_CACHED_PIPELINE_STATE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
            payloadAlign = alignof(D3D12_PIPELINE_STATE_FLAGS);
            payloadSize = sizeof(D3D12_PIPELINE_STATE_FLAGS);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
            payloadAlign = alignof(D3D12_DEPTH_STENCIL_DESC1);
            payloadSize = sizeof(D3D12_DEPTH_STENCIL_DESC1);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
            payloadAlign = alignof(D3D12_VIEW_INSTANCING_DESC);
            payloadSize = sizeof(D3D12_VIEW_INSTANCING_DESC);
            break;
        // GDKX 261000 gen9/d3d12_xs.h:14222-14237 Xbox-shifted & Xbox-only subobjects:
        case 0x17u: // Xbox AS (23) -> Desktop AS (24 / 0x18)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS);
            payloadAlign = alignof(D3D12_SHADER_BYTECODE);
            payloadSize = sizeof(D3D12_SHADER_BYTECODE);
            break;
        case 0x18u: // Xbox MS (24) -> Desktop MS (25 / 0x19)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS);
            payloadAlign = alignof(D3D12_SHADER_BYTECODE);
            payloadSize = sizeof(D3D12_SHADER_BYTECODE);
            break;
        case 0x19u: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_PIXEL_SHADER_OPTIONS (8x enum = 32B)
            payloadAlign = 4u;
            payloadSize = 32u;
            skipSubobject = true;
            break;
        case 0x1Au: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_OPTIONS (4 BOOL + 6 UINT8 + 2B pad = 24B)
            payloadAlign = 4u;
            payloadSize = 24u;
            skipSubobject = true;
            break;
        case 0x1Bu: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_GRAPHICS_SHADER_LIMITS (15 UINT = 60B)
            payloadAlign = 4u;
            payloadSize = 60u;
            skipSubobject = true;
            break;
        case 0x1Cu: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_TESSELLATION_PARAMETERS (3x 4B = 12B)
            payloadAlign = 4u;
            payloadSize = 12u;
            skipSubobject = true;
            break;
        case 0x1Du: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_COMPUTE_SHADER_LIMITS (6x 4B = 24B)
            payloadAlign = 4u;
            payloadSize = 24u;
            skipSubobject = true;
            break;
        case 0x64u: // Xbox DEPTH_STENCIL2 (100) -> Desktop DEPTH_STENCIL2 (26 / 0x1A)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2);
            payloadAlign = alignof(D3D12_DEPTH_STENCIL_DESC2);
            payloadSize = sizeof(D3D12_DEPTH_STENCIL_DESC2);
            break;
        case 0x65u: // Xbox RASTERIZER1 (101) -> Desktop RASTERIZER1 (27 / 0x1B)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1);
            payloadAlign = alignof(D3D12_RASTERIZER_DESC1);
            payloadSize = sizeof(D3D12_RASTERIZER_DESC1);
            break;
        case 0x66u: // Xbox RASTERIZER2 (102) -> Desktop RASTERIZER2 (28 / 0x1C)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2);
            payloadAlign = alignof(D3D12_RASTERIZER_DESC2);
            payloadSize = sizeof(D3D12_RASTERIZER_DESC2);
            break;
        default:
            return false;
        }

        const size_t payloadOff = offset + alignUp(sizeof(UINT), payloadAlign);
        if (payloadOff + payloadSize > srcBytes.size()) {
            return false;
        }
        const uint8_t* const payloadPtr = srcBytes.data() + payloadOff;
        const size_t nextOff = offset + alignUp(alignUp(sizeof(UINT), payloadAlign) + payloadSize, sizeof(void*));
        if (nextOff > srcBytes.size() && payloadOff + payloadSize != srcBytes.size()) {
            return false;
        }

        if (!skipSubobject) {
            if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                std::memcpy(&out.rootSignature, payloadPtr, sizeof(out.rootSignature));
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS ||
                       rawTag == 0x17u || rawTag == 0x18u) {
                D3D12_SHADER_BYTECODE bc{};
                std::memcpy(&bc, payloadPtr, sizeof(bc));
                if (bc.BytecodeLength > 0u) {
                    out.hasAnyShader = true;
                    if (!IsDesktopDxbcOrDxilBytecode(bc)) {
                        out.allShadersDesktopBytecode = false;
                    }
                }
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) {
                    out.ps = bc;
                    out.graphicsDesc.PS = bc;
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS &&
                           bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.primaryShader = bc;
                    out.hasPrimaryShader = true;
                    out.isMesh = false;
                    out.graphicsDesc.VS = bc;
                } else if (rawTag == 0x18u && bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.primaryShader = bc;
                    out.hasPrimaryShader = true;
                    out.isMesh = true;
                    out.graphicsDesc.VS = bc;
                } else if (rawTag == 0x17u && bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.hasAmplificationShader = true;
                } else if ((rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
                            rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                            rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) &&
                           bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.hasUnsupportedStages = true;
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS &&
                           bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.hasComputeShader = true;
                }
                if (!appendDesktop(desktopTag, &bc, sizeof(bc), payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
                D3D12_BLEND_DESC blend{};
                std::memcpy(&blend, payloadPtr, sizeof(blend));
                out.graphicsDesc.BlendState = blend;
                if (!appendDesktop(desktopTag, &blend, sizeof(blend), payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER ||
                       rawTag == 0x65u || rawTag == 0x66u) {
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
                    D3D12_RASTERIZER_DESC rs{};
                    std::memcpy(&rs, payloadPtr, sizeof(rs));
                    out.graphicsDesc.RasterizerState = rs;
                } else if (rawTag == 0x65u) {
                    D3D12_RASTERIZER_DESC1 rs1{};
                    std::memcpy(&rs1, payloadPtr, sizeof(rs1));
                    out.graphicsDesc.RasterizerState.FillMode = rs1.FillMode;
                    out.graphicsDesc.RasterizerState.CullMode = rs1.CullMode;
                    out.graphicsDesc.RasterizerState.FrontCounterClockwise = rs1.FrontCounterClockwise;
                    out.graphicsDesc.RasterizerState.DepthBias = static_cast<INT>(rs1.DepthBias);
                    out.graphicsDesc.RasterizerState.DepthBiasClamp = rs1.DepthBiasClamp;
                    out.graphicsDesc.RasterizerState.SlopeScaledDepthBias = rs1.SlopeScaledDepthBias;
                    out.graphicsDesc.RasterizerState.DepthClipEnable = rs1.DepthClipEnable;
                    out.graphicsDesc.RasterizerState.MultisampleEnable = rs1.MultisampleEnable;
                    out.graphicsDesc.RasterizerState.AntialiasedLineEnable = rs1.AntialiasedLineEnable;
                    out.graphicsDesc.RasterizerState.ForcedSampleCount = rs1.ForcedSampleCount;
                    out.graphicsDesc.RasterizerState.ConservativeRaster = rs1.ConservativeRaster;
                } else {
                    D3D12_RASTERIZER_DESC2 rs2{};
                    std::memcpy(&rs2, payloadPtr, sizeof(rs2));
                    out.graphicsDesc.RasterizerState.FillMode = rs2.FillMode;
                    out.graphicsDesc.RasterizerState.CullMode = rs2.CullMode;
                    out.graphicsDesc.RasterizerState.FrontCounterClockwise = rs2.FrontCounterClockwise;
                    out.graphicsDesc.RasterizerState.DepthBias = static_cast<INT>(rs2.DepthBias);
                    out.graphicsDesc.RasterizerState.DepthBiasClamp = rs2.DepthBiasClamp;
                    out.graphicsDesc.RasterizerState.SlopeScaledDepthBias = rs2.SlopeScaledDepthBias;
                    out.graphicsDesc.RasterizerState.DepthClipEnable = rs2.DepthClipEnable;
                    out.graphicsDesc.RasterizerState.MultisampleEnable =
                        (rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE ||
                         rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW)
                            ? TRUE : FALSE;
                    out.graphicsDesc.RasterizerState.AntialiasedLineEnable =
                        (rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED)
                            ? TRUE : FALSE;
                    out.graphicsDesc.RasterizerState.ForcedSampleCount = rs2.ForcedSampleCount;
                    out.graphicsDesc.RasterizerState.ConservativeRaster = rs2.ConservativeRaster;
                }
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
                       rawTag == 0x64u) {
                hasDepthStencilSubobject = true;
                if (rawTag == 0x64u) {
                    D3D12_DEPTH_STENCIL_DESC2 ds2{};
                    std::memcpy(&ds2, payloadPtr, sizeof(ds2));
                    out.graphicsDesc.DepthStencilState.DepthEnable = ds2.DepthEnable;
                    out.graphicsDesc.DepthStencilState.DepthWriteMask = ds2.DepthWriteMask;
                    out.graphicsDesc.DepthStencilState.DepthFunc = ds2.DepthFunc;
                    out.graphicsDesc.DepthStencilState.StencilEnable = ds2.StencilEnable;
                    out.graphicsDesc.DepthStencilState.StencilReadMask = ds2.FrontFace.StencilReadMask;
                    out.graphicsDesc.DepthStencilState.StencilWriteMask = ds2.FrontFace.StencilWriteMask;
                    out.graphicsDesc.DepthStencilState.FrontFace = {
                        ds2.FrontFace.StencilFailOp, ds2.FrontFace.StencilDepthFailOp,
                        ds2.FrontFace.StencilPassOp, ds2.FrontFace.StencilFunc};
                    out.graphicsDesc.DepthStencilState.BackFace = {
                        ds2.BackFace.StencilFailOp, ds2.BackFace.StencilDepthFailOp,
                        ds2.BackFace.StencilPassOp, ds2.BackFace.StencilFunc};
                    std::memcpy(&out.depthStencil1, &out.graphicsDesc.DepthStencilState,
                                sizeof(D3D12_DEPTH_STENCIL_DESC));
                    out.depthStencil1.DepthBoundsTestEnable = ds2.DepthBoundsTestEnable;
                    out.depthBoundsTestEnable = (ds2.DepthBoundsTestEnable != FALSE);
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
                    D3D12_DEPTH_STENCIL_DESC1 ds1{};
                    std::memcpy(&ds1, payloadPtr, sizeof(ds1));
                    out.depthStencil1 = ds1;
                    out.depthBoundsTestEnable = (ds1.DepthBoundsTestEnable != FALSE);
                    std::memcpy(&out.graphicsDesc.DepthStencilState, &ds1, sizeof(D3D12_DEPTH_STENCIL_DESC));
                } else {
                    D3D12_DEPTH_STENCIL_DESC ds{};
                    std::memcpy(&ds, payloadPtr, sizeof(ds));
                    out.graphicsDesc.DepthStencilState = ds;
                    std::memcpy(&out.depthStencil1, &ds, sizeof(D3D12_DEPTH_STENCIL_DESC));
                    out.depthStencil1.DepthBoundsTestEnable = FALSE;
                    out.depthBoundsTestEnable = false;
                }
                desktopDsTag = desktopTag;
                desktopDsPayloadOffset = out.desktopBytes.size() + alignUp(sizeof(UINT), payloadAlign);
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
                D3D12_RT_FORMAT_ARRAY rts{};
                std::memcpy(&rts, payloadPtr, sizeof(rts));
                if (rts.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
                    return false;
                }
                out.numRenderTargets = rts.NumRenderTargets;
                out.graphicsDesc.NumRenderTargets = rts.NumRenderTargets;
                for (UINT i = 0u; i < rts.NumRenderTargets; ++i) {
                    rts.RTFormats[i] = pc_compat::TranslateScarlettFormatToDesktop(
                        rts.RTFormats[i], pc_compat::ScarlettFormatUse::RenderTarget);
                    out.rtvFormats[i] = rts.RTFormats[i];
                    out.graphicsDesc.RTVFormats[i] = rts.RTFormats[i];
                }
                if (!appendDesktop(desktopTag, &rts, sizeof(rts), payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
                DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
                std::memcpy(&dsv, payloadPtr, sizeof(dsv));
                out.originalDsvFormat = dsv;
                dsv = pc_compat::TranslateScarlettFormatToDesktop(
                    dsv, pc_compat::ScarlettFormatUse::DepthStencil);
                out.dsvFormat = dsv;
                out.graphicsDesc.DSVFormat = dsv;
                if (!appendDesktop(desktopTag, &dsv, sizeof(dsv), payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS) {
                D3D12_PIPELINE_STATE_FLAGS psoFlags = D3D12_PIPELINE_STATE_FLAG_NONE;
                std::memcpy(&psoFlags, payloadPtr, sizeof(psoFlags));
                psoFlags = device_detail::TranslateScarlettPipelineStateFlags(psoFlags);
                out.graphicsDesc.Flags = psoFlags;
                if (!appendDesktop(desktopTag, &psoFlags, sizeof(psoFlags), payloadAlign)) {
                    return false;
                }
            } else {
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK) {
                    std::memcpy(&out.graphicsDesc.SampleMask, payloadPtr, sizeof(out.graphicsDesc.SampleMask));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
                    std::memcpy(&out.graphicsDesc.InputLayout, payloadPtr, sizeof(out.graphicsDesc.InputLayout));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE) {
                    std::memcpy(&out.graphicsDesc.IBStripCutValue, payloadPtr, sizeof(out.graphicsDesc.IBStripCutValue));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
                    std::memcpy(&out.graphicsDesc.PrimitiveTopologyType, payloadPtr, sizeof(out.graphicsDesc.PrimitiveTopologyType));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC) {
                    std::memcpy(&out.graphicsDesc.SampleDesc, payloadPtr, sizeof(out.graphicsDesc.SampleDesc));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK) {
                    std::memcpy(&out.graphicsDesc.NodeMask, payloadPtr, sizeof(out.graphicsDesc.NodeMask));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT) {
                    D3D12_STREAM_OUTPUT_DESC so{};
                    std::memcpy(&so, payloadPtr, sizeof(so));
                    if (so.NumEntries != 0u) {
                        out.hasUnsupportedStages = true;
                    }
                }
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) {
                    return false;
                }
            }
        } else if (rawTag == 0x1Au) {
            std::memcpy(&dsOptions, payloadPtr, sizeof(dsOptions));
            hasDsOptions = true;
        }
        offset = (nextOff <= srcBytes.size()) ? nextOff : srcBytes.size();
    }
    if (!hasDepthStencilSubobject && out.graphicsDesc.DSVFormat == DXGI_FORMAT_UNKNOWN) {
        // D3D12 spec: omitted depth-stencil state defaults to DepthEnable=TRUE only when a DSV
        // format is present; when DSVFormat is UNKNOWN, depth testing/writing is disabled.
        out.graphicsDesc.DepthStencilState.DepthEnable = FALSE;
        out.graphicsDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        out.depthStencil1.DepthEnable = FALSE;
        out.depthStencil1.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    }
    out.renderFlags = ComputeScarlettPsoRenderFlags(out.graphicsDesc);
    if (hasDsOptions) {
        if (dsOptions.DepthBoundsDisable != FALSE) {
            out.depthBoundsTestEnable = false;
            out.depthStencil1.DepthBoundsTestEnable = FALSE;
            if (desktopDsTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 &&
                desktopDsPayloadOffset + sizeof(D3D12_DEPTH_STENCIL_DESC1) <= out.desktopBytes.size()) {
                constexpr BOOL kFalseVal = FALSE;
                std::memcpy(
                    out.desktopBytes.data() + desktopDsPayloadOffset +
                        offsetof(D3D12_DEPTH_STENCIL_DESC1, DepthBoundsTestEnable),
                    &kFalseVal, sizeof(kFalseVal));
            } else if (desktopDsTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2 &&
                       desktopDsPayloadOffset + sizeof(D3D12_DEPTH_STENCIL_DESC2) <= out.desktopBytes.size()) {
                constexpr BOOL kFalseVal = FALSE;
                std::memcpy(
                    out.desktopBytes.data() + desktopDsPayloadOffset +
                        offsetof(D3D12_DEPTH_STENCIL_DESC2, DepthBoundsTestEnable),
                    &kFalseVal, sizeof(kFalseVal));
            }
        }
        const bool hasUnmappedDsOptions =
            (dsOptions.BackFaceDisable != FALSE) ||
            (dsOptions.ColorWritesOnDepthFailEnable != FALSE) ||
            (dsOptions.ColorWritesOnDepthPassDisable != FALSE) ||
            (dsOptions.StencilReadMaskBack != 0u) ||
            (dsOptions.StencilWriteMaskBack != 0u) ||
            (dsOptions.StencilTestRefValueFront != 0u) ||
            (dsOptions.StencilTestRefValueBack != 0u) ||
            (dsOptions.StencilOpRefValueFront != 1u) ||
            (dsOptions.StencilOpRefValueBack != 1u);
        if (hasUnmappedDsOptions && pc_compat::TraceEnabled()) {
            static std::atomic<UINT> s_unmappedDsOptTraces{0};
            const UINT sample = s_unmappedDsOptTraces.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (sample <= 8u) {
                pc_compat::Trace(
                    "[pc_compat] 0x1A DEPTH_STENCIL_OPTIONS unmapped fields: backDisable=%d "
                    "cwDepthFail=%d cwDepthPassDisable=%d sReadBack=0x%X sWriteBack=0x%X "
                    "testRef=(%u,%u) opRef=(%u,%u) (sample %u/8)",
                    dsOptions.BackFaceDisable, dsOptions.ColorWritesOnDepthFailEnable,
                    dsOptions.ColorWritesOnDepthPassDisable,
                    static_cast<UINT>(dsOptions.StencilReadMaskBack),
                    static_cast<UINT>(dsOptions.StencilWriteMaskBack),
                    static_cast<UINT>(dsOptions.StencilTestRefValueFront),
                    static_cast<UINT>(dsOptions.StencilTestRefValueBack),
                    static_cast<UINT>(dsOptions.StencilOpRefValueFront),
                    static_cast<UINT>(dsOptions.StencilOpRefValueBack),
                    sample);
            }
        }
    }
    return !out.desktopBytes.empty();
}

HRESULT CreateGenericTranslatedGraphicsStream(
    ScarlettDevice* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    bool forceDesktopPassthrough,
    void* callerAddr,
    REFIID iid,
    void** out)
{
    TranslatedScarlettSubobjectStream translated{};
    if (!TranslateScarlettPipelineStateStream(stream, translated)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (forceDesktopPassthrough || (translated.hasAnyShader && translated.allShadersDesktopBytecode)) {
        ComPtr<ID3D12Device2> dev2;
        if (SUCCEEDED(self->desktop.As(&dev2)) && dev2) {
            D3D12_PIPELINE_STATE_STREAM_DESC desktopStream{};
            desktopStream.SizeInBytes = translated.desktopBytes.size();
            desktopStream.pPipelineStateSubobjectStream = translated.desktopBytes.data();
            ComPtr<ID3D12PipelineState> nativePso;
            const bool wrapGraphics = !translated.hasComputeShader && self->pipelineRegistry != nullptr;
            auto** nativeOut = wrapGraphics ? reinterpret_cast<void**>(nativePso.GetAddressOf()) : out;
            HRESULT hr = device_detail::CreateWithOomRetry(
                self, "CreateGraphicsStreamX(translated_stream)", callerAddr,
                [&]() {
                    nativePso.Reset();
                    if (!wrapGraphics && out) {
                        *out = nullptr;
                    }
                    return dev2->CreatePipelineState(
                        &desktopStream,
                        wrapGraphics ? __uuidof(ID3D12PipelineState) : iid,
                        nativeOut);
                });
            if (SUCCEEDED(hr)) {
                if (wrapGraphics) {
                    hr = pipeline_binding::GraphicsPipelineView::Create(
                        *self->pipelineRegistry, nativePso.Get(),
                        translated.rootSignature, translated.rootSignature,
                        iid, out,
                        translated.renderFlags);
                }
                return hr;
            }
            if (forceDesktopPassthrough || device_detail::IsFatalDeviceFailureHr(hr) || hr == E_OUTOFMEMORY) {
                return hr;
            }
        } else if (forceDesktopPassthrough) {
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    if (!self->pipelineRegistry || translated.hasComputeShader || !AsyncTranslatedPsoEnabled()) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto& pack = ObservedTranslatedPack();
    if (!pack.IsLoaded()) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (translated.isMesh) {
        pack.NoteMsSchedAttempt();
    }
    if (translated.hasAmplificationShader) {
        pack.NoteGfxSchedRejectAs();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (translated.hasUnsupportedStages || !translated.hasPrimaryShader ||
        !translated.primaryShader.pShaderBytecode || translated.primaryShader.BytecodeLength < 32u) {
        pack.NoteGfxSchedRejectStage();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool hasPs = translated.ps.BytecodeLength != 0u;
    if (hasPs && (!translated.ps.pShaderBytecode || translated.ps.BytecodeLength < 32u)) {
        pack.NoteGfxSchedRejectStage();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const uint32_t rejectMask = EffectiveTranslatedRejectFeatureMask(self);
    pc_compat::translated_shader_cache::ShaderAuditEntry audit{};
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry = nullptr;
    static const bool auditMissingPair = Enabled(L"PC_COMPAT_D3D12_SHADER_AUDIT");
    const PackCache::LinkedMeshLookup linked{translated.ps, psEntry, auditMissingPair};
    const auto* primaryEntry = pack.FindMatchingEntry(
        translated.isMesh ? pc_compat::translated_shader_cache::Stage::Mesh
                          : pc_compat::translated_shader_cache::Stage::Vertex,
        translated.primaryShader, rejectMask, &audit, translated.isMesh ? &linked : nullptr);
    if (!primaryEntry) {
        TraceTranslatedShaderAudit(translated.isMesh ? "generic-MS" : "generic-VS", audit);
        pack.NoteGfxSchedRejectPackMiss();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (hasPs && !psEntry) {
        psEntry = pack.FindMatchingEntry(
            pc_compat::translated_shader_cache::Stage::Pixel, translated.ps, rejectMask, &audit);
        if (!psEntry) {
            TraceTranslatedShaderAudit("generic-PS", audit);
            pack.NoteGfxSchedRejectPackMiss();
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    if (!translated.depthBoundsTestEnable) {
        std::memcpy(&translated.depthStencil1, &translated.graphicsDesc.DepthStencilState,
                    sizeof(D3D12_DEPTH_STENCIL_DESC));
        translated.depthStencil1.DepthBoundsTestEnable = FALSE;
    }
    HRESULT hr = pipeline_binding::GraphicsPipelineView::CreatePending(
        *self->pipelineRegistry, translated.rootSignature, translated.rootSignature,
        iid, out, translated.renderFlags);
    if (SUCCEEDED(hr)) {
        hr = ScheduleTranslatedGraphicsOverlayFromEntries(
            self, primaryEntry, psEntry, translated.isMesh,
            translated.graphicsDesc, translated.depthStencil1,
            translated.depthBoundsTestEnable, *out);
        if (FAILED(hr)) {
            static_cast<IUnknown*>(*out)->Release();
            *out = nullptr;
        }
    }
    return hr;
}

} // namespace

void ScarlettDevice::FormatComputeHashHex(bool hasHash, const std::array<unsigned char, 16>& hash, char (&out)[33]) noexcept
{
    if (!hasHash) {
        std::memcpy(out, "none", 5u);
        return;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 16u; ++i) {
        out[i * 2u] = kHex[(hash[i] >> 4u) & 0xFu];
        out[i * 2u + 1u] = kHex[hash[i] & 0xFu];
    }
    out[32] = '\0';
}

HRESULT ScarlettDevice::RegisterComputePipelineObject(
    ScarlettDevice* self,
    void* createdObj,
    ID3D12RootSignature* root,
    bool pendingTranslation,
    bool hasSynthesizedRoot,
    const pc_compat::ComputeShaderInspection* inspection,
    UINT creationSlot,
    ID3D12RootSignature* translatedRoot,
    std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedComputePlan> translatedPlan,
    ID3D12PipelineState* nativePipelineOverride,
    bool unavailableTranslation) noexcept
{
    if (!self || !self->computeRegistry || !createdObj) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12PipelineState> pso;
    if (nativePipelineOverride) {
        pso = nativePipelineOverride;
    } else {
        if (FAILED(static_cast<IUnknown*>(createdObj)->QueryInterface(IID_PPV_ARGS(pso.GetAddressOf()))) || !pso) {
            return E_NOINTERFACE;
        }
        pso = UnwrapComputePipelineProxy(pso.Get());
    }
    try {
        auto entry = std::make_shared<pc_compat::scarlett_compute::ComputePipelineRegistry::Entry>();
        entry->pipeline = std::move(pso);
        entry->root = root;
        entry->translatedRoot = translatedRoot;
        entry->translatedPlan = std::move(translatedPlan);
        entry->pendingTranslation = pendingTranslation;
        entry->unavailableTranslation = unavailableTranslation;
        entry->dropOnly = unavailableTranslation;
        entry->hasSynthesizedRoot = hasSynthesizedRoot;
        entry->creationSlot = creationSlot;
        if (inspection) {
            entry->hasHash = inspection->hasHashChunk;
            entry->shaderHash = inspection->shaderHash;
            entry->format = inspection->format;
            entry->disposition = inspection->disposition;
            entry->ambientRole = inspection->ambientRole;
            entry->leftOutFamily = inspection->leftOutFamily;
        }
        if (entry->ambientRole == pc_compat::translated_shader_cache::AmbientPassRole::None &&
            entry->translatedPlan) {
            entry->ambientRole = entry->translatedPlan->ambientRole;
        }
        if (entry->ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None) {
            pc_compat::ScarlettTranslatedAmbientPass::NoteMatchedPso(entry->ambientRole);
        }
        return self->computeRegistry->Register(createdObj, std::move(entry));
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

ID3D12PipelineState* ScarlettDevice::UnwrapComputePipelineProxy(ID3D12PipelineState* pipeline) noexcept
{
    if (!pipeline) {
        return nullptr;
    }
    void* rawProxy = nullptr;
    if (SUCCEEDED(pipeline->QueryInterface(kScarlettComputePsoProxyIid, &rawProxy)) && rawProxy) {
        auto* proxy = static_cast<AsyncComputePsoIdentity*>(rawProxy);
        ID3D12PipelineState* native = proxy->NativePipeline();
        proxy->Release();
        return native;
    }
    return pipeline;
}

bool ScarlettDevice::TryUnwrapComputePageable(
    ID3D12Pageable* object, ID3D12Pageable*& outNative) noexcept
{
    void* rawProxy = nullptr;
    if (!object || FAILED(object->QueryInterface(kScarlettComputePsoProxyIid, &rawProxy)) || !rawProxy) {
        return false;
    }
    auto* proxy = static_cast<AsyncComputePsoIdentity*>(rawProxy);
    outNative = proxy->NativePipeline();
    proxy->Release();
    return true;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateComputePipelineState(
    ScarlettDevice* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC sanitized{};
    const D3D12_COMPUTE_PIPELINE_STATE_DESC* effectiveDesc = desc;
    if (desc) {
        const D3D12_PIPELINE_STATE_FLAGS desktopFlags = device_detail::TranslateScarlettPipelineStateFlags(desc->Flags);
        if (desktopFlags != desc->Flags) {
            sanitized = *desc;
            sanitized.Flags = desktopFlags;
            effectiveDesc = &sanitized;
        }
    }
    ComPtr<ID3D12PipelineState> nativePso;
    HRESULT hr = device_detail::CreateWithOomRetry(
        self, "CreateComputePipelineState", _ReturnAddress(),
        [&]() {
            nativePso.Reset();
            return self->desktop->CreateComputePipelineState(
                effectiveDesc, IID_PPV_ARGS(nativePso.GetAddressOf()));
        });
    if (SUCCEEDED(hr) && nativePso) {
        hr = WrapNativeComputePipelineForTitle(nativePso.Get(), iid, out, desc, self->computeRegistry);
    } else if (out) {
        *out = nullptr;
    }
    if (SUCCEEDED(hr) && out && *out) {
        pc_compat::ComputeShaderInspection inspection{};
        if (desc && desc->CS.pShaderBytecode && desc->CS.BytecodeLength) {
            inspection = pc_compat::InspectComputeShader(desc->CS);
        }
        hr = RegisterComputePipelineObject(
            self, *out, desc ? desc->pRootSignature : nullptr, false, false, &inspection, 0x58u,
            nullptr, {}, nativePso.Get());
        if (FAILED(hr)) {
            static_cast<IUnknown*>(*out)->Release();
            *out = nullptr;
            return hr;
        }
        static std::atomic<UINT> s_create58Traces{0};
        const UINT seq = s_create58Traces.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (seq <= 256u && pc_compat::TraceEnabled()) {
            char hashHex[33]{};
            FormatComputeHashHex(inspection.hasHashChunk, inspection.shaderHash, hashHex);
            pc_compat::Trace(
                "[pc_compat] Scarlett compute pipeline 0x58 pso=%p root=%p size=%zu fmt=%u hash=%s -> 0x%08lX",
                *out, desc ? desc->pRootSignature : nullptr,
                desc ? desc->CS.BytecodeLength : 0u,
                static_cast<UINT>(inspection.format), hashHex, static_cast<DWORD>(hr));
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateComputePipelineStateX(
    ScarlettDevice* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
    UINT numExtendedDescs, const void* extendedDescs, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || !desc->CS.pShaderBytecode || !desc->CS.BytecodeLength) {
        return E_INVALIDARG;
    }
    const HRESULT extensionHr = ValidateComputePsoExtensions(numExtendedDescs, extendedDescs);
    if (FAILED(extensionHr)) return extensionHr;
    void* const callerAddr = _ReturnAddress();
    const uint64_t callerRva = static_cast<uint64_t>(ResolveCallerRva(callerAddr));
    const bool translatedPackLoaded = ObservedTranslatedPack().IsLoaded();
    {
        if (translatedPackLoaded) {
            const HRESULT asyncHr = TryCreateAsyncTranslatedCompute(self, *desc, 0x1F0u, iid, out);
            if (asyncHr != S_FALSE) {
                return asyncHr;
            }
        }
        pc_compat::ComputeTranslationOptions options{};
        std::shared_ptr<const device_detail::RootSigFastRecord> fastRootStorage;
        std::vector<uint8_t> rootBlobStorage;
        std::array<uint8_t, 32> rootSha256Storage{};
        device_detail::PopulateComputeTranslationOptions(
            self, desc->pRootSignature, desc->CS, callerRva,
            options, fastRootStorage, rootBlobStorage, rootSha256Storage);
        options.rejectFeatureMask = TranslatedComputeCreationRejectMask(self);
        pc_compat::ComputeTranslationResult tr{};
        ComPtr<ID3D12PipelineState> nativePso;
        HRESULT hr = device_detail::CreateWithOomRetry(
            self, "CreateComputePipelineStateX(translated)", callerAddr,
            [&]() {
                nativePso.Reset();
                tr = {};
                return pc_compat::CreateTranslatedComputePipelineState(
                    self->desktop.Get(), *desc, options, IID_PPV_ARGS(nativePso.GetAddressOf()), &tr);
            });
        // A missing translation is not an executable PSO. Preserve the
        // original failure instead of manufacturing a drop-only identity.
        if (SUCCEEDED(hr) && nativePso) {
            hr = WrapNativeComputePipelineForTitle(nativePso.Get(), iid, out, desc, self->computeRegistry);
        }
        if (SUCCEEDED(hr) && *out) {
            hr = RegisterComputePipelineObject(
                self, *out, desc->pRootSignature, false,
                tr.synthesizedRootSignature, &tr.inspection, 0x1F0u,
                tr.translatedRootSignature.Get(), tr.translatedComputePlan, nativePso.Get());
            if (FAILED(hr)) {
                static_cast<IUnknown*>(*out)->Release();
                *out = nullptr;
            }
        }
        if (translatedPackLoaded) {
            static std::atomic<uint64_t> packHits{0};
            static std::atomic<uint64_t> packFallbacks{0};
            TraceTranslatedPack("0x1F0", tr.usedTranslatedShaderCache ? "hit" : "fallback",
                hr, tr.usedTranslatedShaderCache ? packHits : packFallbacks);
        }
        if (pc_compat::TraceEnabled()) {
            char hashHex[33]{};
            FormatComputeHashHex(tr.inspection.hasHashChunk, tr.inspection.shaderHash, hashHex);
            pc_compat::Trace(
                "[pc_compat] Scarlett compute translation pso=%p root=%p size=%zu fmt=%u disp=%u "
                "repl=%u rs=%u rsBlob=%zu hash=%s -> 0x%08lX",
                *out, desc->pRootSignature,
                desc->CS.BytecodeLength,
                static_cast<UINT>(tr.inspection.format),
                static_cast<UINT>(tr.inspection.disposition),
                tr.usedTranslatedShaderCache ? 1u : 0u,
                tr.synthesizedRootSignature ? 1u : 0u,
                options.serializedRootSignatureSize,
                hashHex,
                static_cast<DWORD>(hr));
        }
        return hr;
    }

}

HRESULT STDMETHODCALLTYPE ScarlettDevice::DeserializeComputePipelineStateX(
    ScarlettDevice* self, ID3D12RootSignature* const* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || !*desc) {
        return E_INVALIDARG;
    }
    const bool translatedPackLoaded = ObservedTranslatedPack().IsLoaded();
    void* const callerAddr = _ReturnAddress();
    const uint64_t callerRva = static_cast<uint64_t>(ResolveCallerRva(callerAddr));
    UINT64 probedQ1 = 0ull;
    UINT64 probedQ2 = 0ull;
    {
        std::vector<unsigned char> extractedDxbc;
        pc_compat::ComputeShaderInspection extractedInfo{};
        if (TryExtractDeserializedComputeDxbc(desc, extractedDxbc, extractedInfo, probedQ1, probedQ2)) {
            const bool desktopPassthrough =
                extractedInfo.disposition == pc_compat::ComputeTranslationDisposition::NativeDesktopPassthrough;
            if (desktopPassthrough || translatedPackLoaded) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC translatedDesc{};
                translatedDesc.pRootSignature = *desc;
                translatedDesc.CS = {extractedDxbc.data(), extractedDxbc.size()};
                if (!desktopPassthrough && translatedPackLoaded) {
                    const HRESULT asyncHr =
                        TryCreateAsyncTranslatedCompute(self, translatedDesc, 0x218u, iid, out, &extractedInfo);
                    if (asyncHr != S_FALSE) {
                        return asyncHr;
                    }
                }
                pc_compat::ComputeTranslationOptions options{};
                std::shared_ptr<const device_detail::RootSigFastRecord> fastRootStorage;
                std::vector<uint8_t> rootBlobStorage;
                std::array<uint8_t, 32> rootSha256Storage{};
                device_detail::PopulateComputeTranslationOptions(
                    self, *desc, translatedDesc.CS, callerRva,
                    options, fastRootStorage, rootBlobStorage, rootSha256Storage);
                options.rejectFeatureMask = TranslatedComputeCreationRejectMask(self);
                pc_compat::ComputeTranslationResult tr{};
                ComPtr<ID3D12PipelineState> nativePso;
                HRESULT trHr = device_detail::CreateWithOomRetry(
                    self, "DeserializeComputePipelineStateX(translated)", callerAddr,
                    [&]() {
                        nativePso.Reset();
                        tr = {};
                        return pc_compat::CreateTranslatedComputePipelineState(
                            self->desktop.Get(), translatedDesc, options,
                            IID_PPV_ARGS(nativePso.GetAddressOf()), &tr);
                    });
                // Do not turn an unavailable shader translation into success.
                if (SUCCEEDED(trHr) && nativePso) {
                    trHr = WrapNativeComputePipelineForTitle(nativePso.Get(), iid, out, &translatedDesc, self->computeRegistry);
                }
                if (SUCCEEDED(trHr) && *out) {
                    trHr = RegisterComputePipelineObject(
                        self, *out, *desc, false, tr.synthesizedRootSignature, &tr.inspection, 0x218u,
                        tr.translatedRootSignature.Get(), tr.translatedComputePlan, nativePso.Get());
                    if (FAILED(trHr)) {
                        static_cast<IUnknown*>(*out)->Release();
                        *out = nullptr;
                        return trHr;
                    }
                    if (translatedPackLoaded) {
                        static std::atomic<uint64_t> packHits{0};
                        static std::atomic<uint64_t> packFallbacks{0};
                        TraceTranslatedPack("0x218", tr.usedTranslatedShaderCache ? "hit" : "replacement",
                            trHr, tr.usedTranslatedShaderCache ? packHits : packFallbacks);
                    }
                    static std::atomic<UINT> s_deser218CatalogHits{0};
                    const UINT hitSeq = s_deser218CatalogHits.fetch_add(1u, std::memory_order_relaxed) + 1u;
                    if (hitSeq <= 256u && pc_compat::TraceEnabled()) {
                        char hashHex[33]{};
                        FormatComputeHashHex(tr.inspection.hasHashChunk, tr.inspection.shaderHash, hashHex);
                        pc_compat::Trace(
                            "[pc_compat] Scarlett compute deserialize 0x218 pso=%p root=%p mock=0 repl=%u "
                            "hash=%s -> 0x%08lX (hit=%u)",
                            *out, *desc, tr.usedTranslatedShaderCache ? 1u : 0u,
                            hashHex,
                            static_cast<DWORD>(trHr), hitSeq);
                    }
                    return trHr;
                }
                // Return E_NOTIMPL on miss so the title falls back to 0x1F0 container creation.
                return E_NOTIMPL;
            }
        }
    }
    return E_NOTIMPL;
}

// Derived graphics pipeline lookup with a base PSO and state override span.
// Returning S_OK with a null output signals a cache miss so the caller falls
// back to complete pipeline state stream construction.
HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateDerivedGraphicsPipelineX(
    ScarlettDevice*, const void* base, UINT count, const void* overrides, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
        return E_NOINTERFACE;
    }
    if (!base || (count != 0 && !overrides)) {
        return E_INVALIDARG;
    }
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateGraphicsStreamX(
    ScarlettDevice* self, const D3D12_PIPELINE_STATE_STREAM_DESC* stream, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!stream || !stream->pPipelineStateSubobjectStream) {
        return E_INVALIDARG;
    }
    void* const callerAddr = _ReturnAddress();
    if (self->pipelineRegistry && !IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
        return E_NOINTERFACE;
    }
    if (stream->SizeInBytes != 0x2B0u) {
        return CreateGenericTranslatedGraphicsStream(
            self, *stream, false, callerAddr, iid, out);
    }
    const auto bytes = static_cast<const unsigned char*>(stream->pPipelineStateSubobjectStream);
    const auto read = [bytes]<typename T>(size_t offset, T& value) {
        std::memcpy(&value, bytes + offset, sizeof(value));
    };
    UINT rootTag = UINT_MAX, formatsTag = UINT_MAX, depthTag = UINT_MAX;
    read(0, rootTag);
    read(0x280, formatsTag);
    read(0x2A8, depthTag);
    if (rootTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE ||
        formatsTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS ||
        depthTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
        return CreateGenericTranslatedGraphicsStream(
            self, *stream, false, callerAddr, iid, out);
    }
    D3D12_SHADER_BYTECODE vs{}, ps{};
    read(0x18, vs);
    read(0x30, ps);
    if (IsDesktopDxbcOrDxilBytecode(vs) &&
        (ps.BytecodeLength == 0u || IsDesktopDxbcOrDxilBytecode(ps))) {
        const HRESULT nativeHr = CreateGenericTranslatedGraphicsStream(
            self, *stream, true, callerAddr, iid, out);
        if (SUCCEEDED(nativeHr) || device_detail::IsFatalDeviceFailureHr(nativeHr) || nativeHr == E_OUTOFMEMORY) {
            return nativeHr;
        }
    }
    if (!self->pipelineRegistry) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    ID3D12RootSignature* titleRoot = nullptr;
    read(8, titleRoot);
    HRESULT hr = pipeline_binding::GraphicsPipelineView::CreatePending(
        *self->pipelineRegistry, titleRoot, titleRoot, iid, out,
        ExtractScarlett2B0StreamRenderFlags(*stream));
    if (SUCCEEDED(hr)) {
        hr = ScheduleTranslatedGraphicsOverlay0x2B0(self, *stream, *out);
        if (FAILED(hr)) {
            static_cast<IUnknown*>(*out)->Release();
            *out = nullptr;
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::DeserializeGraphicsPipelineStateX(
    ScarlettDevice*, const void* desc, REFIID, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    // Ask the title for the full stream so the translated pack lookup has shader bytecode.
    return desc ? E_NOTIMPL : E_INVALIDARG;
}

namespace device_detail {

HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineStateWithOomRecovery(
    ScarlettDevice* self,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc,
    REFIID riid,
    void** ppPipelineState)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC sanitizedDesc{};
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* effectiveDesc = pDesc;
    if (pDesc) {
        bool needsSanitize = false;
        const D3D12_PIPELINE_STATE_FLAGS desktopFlags = TranslateScarlettPipelineStateFlags(pDesc->Flags);
        if (desktopFlags != pDesc->Flags) {
            needsSanitize = true;
        }
        const UINT rtCount = (std::min)(pDesc->NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        for (UINT i = 0u; !needsSanitize && i < rtCount; ++i) {
            if (pc_compat::translated_shader_cache::detail::IsIntegerDxgiFormat(pDesc->RTVFormats[i])) {
                const UINT blendIdx = (pDesc->BlendState.IndependentBlendEnable != FALSE) ? i : 0u;
                if (pDesc->BlendState.RenderTarget[blendIdx].BlendEnable != FALSE) {
                    needsSanitize = true;
                }
            }
        }
        if (needsSanitize) {
            sanitizedDesc = *pDesc;
            sanitizedDesc.Flags = desktopFlags;
            pc_compat::translated_shader_cache::detail::SanitizeIntegerRtBlend(sanitizedDesc);
            effectiveDesc = &sanitizedDesc;
        }
    }
    return CreateWithOomRetry(
        self, "CreateGraphicsPipelineState", _ReturnAddress(),
        [&]() {
            if (ppPipelineState) {
                *ppPipelineState = nullptr;
            }
            return self->desktop->CreateGraphicsPipelineState(effectiveDesc, riid, ppPipelineState);
        });
}

// Scarlett slot 0x1E0 (ID3D12Device::CreateGraphicsPipelineStateX):
// Xbox extended graphics PSO creation; validate extension semantics before the native builder.
HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineStateX0x1E0(
    ScarlettDevice* self,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* baseDesc,
    UINT numExtendedDescs,
    const void* extendedDescs,
    REFIID iid,
    void** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!baseDesc) return E_INVALIDARG;
    const HRESULT extensionHr = ValidateGraphicsPsoExtensions(numExtendedDescs, extendedDescs);
    if (FAILED(extensionHr)) return extensionHr;
    return CreateGraphicsPipelineStateWithOomRecovery(self, baseDesc, iid, out);
}

} // namespace device_detail

} // namespace pc_compat::d3d12_internal
