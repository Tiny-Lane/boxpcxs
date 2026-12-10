#include "device_internal.h"
#include "../queue_state/queue_async_sync.h"
#include "../../../common/pc_compat_config.h"
#include "../../../common/pc_compat_hash.h"
#include "../../material/scarlett_stream_parser.h"
#include "../../scarlett_resource_format_policy.h"
#include "../../../common/sha256.h"
#include "../../scarlett_sync_diagnostics.h"

#include <array>
#include <climits>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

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

    // Initialize absent subobjects to neutral values that set zero flags in
    // ComputeScarlettPsoRenderFlags (CullMode=BACK, FrontCounterClockwise=TRUE,
    // DepthWriteMask=ALL).
    D3D12_BLEND_DESC blend{};
    D3D12_RASTERIZER_DESC rasterizer{};
    rasterizer.CullMode = D3D12_CULL_MODE_BACK;
    rasterizer.FrontCounterClockwise = TRUE;
    D3D12_DEPTH_WRITE_MASK depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;

    UINT tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffBlendTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
        std::memcpy(&blend, copy.data() + kOffBlendDesc, sizeof(blend));
    }

    tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffRasterizerTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
        std::memcpy(&rasterizer, copy.data() + kOffRasterizerDesc, sizeof(rasterizer));
    }

    tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffDepthStencilTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
        tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL) {
        D3D12_DEPTH_STENCIL_DESC ds{};
        std::memcpy(&ds, copy.data() + kOffDepthStencilDesc, sizeof(ds));
        depthWriteMask = ds.DepthWriteMask;
    }
    return ComputeScarlettPsoRenderFlags(blend, rasterizer, depthWriteMask);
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
using PsoDigest = std::array<uint8_t, 32>;
constexpr size_t kPsoInternPruneInterval = 1024u;

std::shared_ptr<const std::vector<uint8_t>> RetainPsoBytes(
    const void* data, size_t size, const PsoDigest* matchedDigest = nullptr)
{
    if (!size) return {};
    if (!data) throw std::invalid_argument("null PSO bytes");
    const PsoDigest digest = matchedDigest ? *matchedDigest : pc_compat::ComputeSha256Array(data, size);
    struct DigestHash {
        size_t operator()(const PsoDigest& key) const noexcept
        {
            size_t value = 0;
            std::memcpy(&value, key.data(), sizeof(value));
            return value;
        }
    };
    struct Shard {
        std::mutex mutex;
        std::unordered_multimap<PsoDigest, std::weak_ptr<const std::vector<uint8_t>>, DigestHash> entries;
        size_t nextPrune = kPsoInternPruneInterval;
    };
    static std::array<Shard, 16> shards;
    auto& shard = shards[digest.back() % shards.size()];
    std::lock_guard lock(shard.mutex);
    const auto [begin, end] = shard.entries.equal_range(digest);
    for (auto it = begin; it != end;) {
        auto held = it->second.lock();
        if (!held) {
            it = shard.entries.erase(it);
            continue;
        }
        // A pack match may hash just the DXBC container. GetComputeDesc
        // returns all original bytes, including any padding after it.
        if (held->size() == size && (!matchedDigest || std::memcmp(held->data(), data, size) == 0)) {
            return held;
        }
        ++it;
    }
    if (shard.entries.size() >= shard.nextPrune) {
        std::erase_if(shard.entries, [](const auto& entry) { return entry.second.expired(); });
        shard.nextPrune = shard.entries.size() + kPsoInternPruneInterval;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    auto held = std::make_shared<const std::vector<uint8_t>>(bytes, bytes + size);
    shard.entries.emplace(digest, held);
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
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* original = nullptr,
        const PsoDigest* matchedShaderDigest = nullptr) noexcept
        : native_(native), desktopDevice_(device), registry_(std::move(registry))
    {
        if (!original) return;
        try {
            originalShader_ = RetainPsoBytes(original->CS.pShaderBytecode, original->CS.BytecodeLength,
                                             matchedShaderDigest);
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
        if (!ppv) return E_POINTER;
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

    ULONG STDMETHODCALLTYPE AddRef() override { return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u; }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().Unregister(
                static_cast<const void*>(this));
            if (const auto registry = registry_.lock()) registry->Unregister(this);
            delete this;
        }
        return rem;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* sz, void* d) override
    {
        return native_ ? native_->GetPrivateData(g, sz, d) : privateData_.GetPrivateData(g, sz, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT sz, const void* d) override
    {
        return native_ ? native_->SetPrivateData(g, sz, d) : privateData_.SetPrivateData(g, sz, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* d) override
    {
        return native_ ? native_->SetPrivateDataInterface(g, d) : privateData_.SetPrivateDataInterface(g, d);
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR n) override
    {
        return native_ ? native_->SetName(n) : privateData_.SetName(n);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppvDevice) override
    {
        if (!ppvDevice) return E_POINTER;
        *ppvDevice = nullptr;
        return native_ ? native_->GetDevice(riid, ppvDevice) : desktopDevice_->QueryInterface(riid, ppvDevice);
    }
    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** ppBlob) override
    {
        if (!ppBlob) return E_POINTER;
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
    // Lazy materialization publishes a shared PSO through the registry. The
    // title object's metadata remains local even after that publication.
    ScarlettObjectPrivateData privateData_;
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
    static const bool enabled =
        pc_compat::ReadEnvBoolFlag(L"PC_COMPAT_D3D12_ASYNC_TRANSLATED_PSO", true);
    return enabled;
}

uint32_t EffectiveTranslatedGraphicsRejectFeatureMask(ScarlettDevice* self) noexcept
{
    uint32_t mask = pc_compat::translated_shader_cache::kRejectFeatureMaskWithStrides &
        ~pc_compat::translated_shader_cache::kFeatHalfViews;
    if (self && self->desktop) {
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
    if (pc_compat::translated_shader_cache::GraphicsRootIndexedViewsEnabled()) {
        mask &= ~pc_compat::translated_shader_cache::kFeatRootIndexedViews;
    }
    return mask;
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
        pc_compat::translated_shader_cache::kTranslatedComputeCreationRejectMask,
        &audit);
    if (!entry) {
        TraceTranslatedShaderAudit(sourceSlot == 0x218u ? "0x218" : "0x1F0", audit);
        return S_FALSE;
    }
    device_detail::DeviceFastState* fast = device_detail::GetOrCreateDeviceFastState(self);
    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> lib;
    auto compiler = fast ? fast->psoState->EnsureTranslatedCompiler(self->desktop.Get(), &lib) : nullptr;
    if (!compiler || !lib) {
        return S_FALSE;
    }

    // Defer DXIL disk read, root signature synthesis, and native compute PSO
    // creation until first bind/dispatch via LazyComputePsoRegistry.
    auto* proxy = new (std::nothrow) AsyncComputePsoIdentity(
        nullptr, self->desktop.Get(), self->computeRegistry, &desc, &entry->sourceSha256);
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

// Shared synchronous translated compute fallback used by both
// CreateComputePipelineStateX (0x1F0) and DeserializeComputePipelineStateX (0x218).
HRESULT TryCreateTranslatedComputeFallback(
    ScarlettDevice* self,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
    UINT sourceSlot,
    const char* oomTag,
    void* callerAddr,
    uint64_t callerRva,
    REFIID iid,
    void** out,
    pc_compat::ComputeTranslationResult& outTr,
    size_t* outRootBlobSize = nullptr,
    bool* outRegistrationFailed = nullptr)
{
    outTr = {};
    if (outRootBlobSize) {
        *outRootBlobSize = 0u;
    }
    if (outRegistrationFailed) {
        *outRegistrationFailed = false;
    }
    pc_compat::ComputeTranslationOptions options{};
    std::shared_ptr<const device_detail::RootSigFastRecord> fastRootStorage;
    std::vector<uint8_t> rootBlobStorage;
    std::array<uint8_t, 32> rootSha256Storage{};
    device_detail::PopulateComputeTranslationOptions(
        self, desc.pRootSignature, desc.CS, callerRva,
        options, fastRootStorage, rootBlobStorage, rootSha256Storage);
    options.rejectFeatureMask = pc_compat::translated_shader_cache::kTranslatedComputeCreationRejectMask;
    if (outRootBlobSize) {
        *outRootBlobSize = options.serializedRootSignatureSize;
    }

    ComPtr<ID3D12PipelineState> nativePso;
    HRESULT hr = device_detail::CreateWithOomRetry(
        self, oomTag, callerAddr,
        [&]() {
            queue_sync_detail::ScopedNativePsoCompileActivity psoActivity;
            nativePso.Reset();
            outTr = {};
            return pc_compat::CreateTranslatedComputePipelineState(
                self->desktop.Get(), desc, options,
                IID_PPV_ARGS(nativePso.GetAddressOf()), &outTr);
        });
    // A missing translation is not an executable PSO. Preserve the
    // original failure instead of manufacturing a drop-only identity.
    if (SUCCEEDED(hr) && nativePso) {
        hr = WrapNativeComputePipelineForTitle(
            nativePso.Get(), iid, out, &desc, self->computeRegistry);
    }
    if (SUCCEEDED(hr) && *out) {
        hr = ScarlettDevice::RegisterComputePipelineObject(
            self, *out, desc.pRootSignature, false,
            outTr.synthesizedRootSignature, &outTr.inspection, sourceSlot,
            outTr.translatedRootSignature.Get(), outTr.translatedComputePlan, nativePso.Get());
        if (FAILED(hr)) {
            static_cast<IUnknown*>(*out)->Release();
            *out = nullptr;
            if (outRegistrationFailed) {
                *outRegistrationFailed = true;
            }
        }
    }
    return hr;
}

bool SupportsPsoRenderTargetFormat(
    ID3D12Device* device, DXGI_FORMAT format) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    return device != nullptr &&
           pc_compat::scarlett_format_policy_detail::QueryFormatSupport(*device, format, support) &&
           (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
}

DXGI_FORMAT ResolveRgb9E5PsoFormat(
    ID3D12Device* device) noexcept
{
    if (device && SupportsPsoRenderTargetFormat(device, DXGI_FORMAT_R9G9B9E5_SHAREDEXP)) {
        return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    }
    // Match SanitizeScarlettResourceDesc: prefer FP16 (exact near 1.0, e.g.
    // 257/256) when it supports render targets, then R11G11B10_FLOAT, with
    // FP16 as the last-resort fallback. Diverging here would pair an FP16
    // PSO format with an R11 backing resource (or vice versa).
    if (!device || SupportsPsoRenderTargetFormat(device, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
    if (SupportsPsoRenderTargetFormat(device, DXGI_FORMAT_R11G11B10_FLOAT)) {
        return DXGI_FORMAT_R11G11B10_FLOAT;
    }
    return DXGI_FORMAT_R16G16B16A16_FLOAT;
}

DXGI_FORMAT TranslateScarlettPsoRtvFormat(
    ID3D12Device* desktop,
    DXGI_FORMAT rawFmt) noexcept
{
    DXGI_FORMAT fmt = TranslateScarlettFormatToDesktop(
        rawFmt, ScarlettFormatUse::RenderTarget);
    if (fmt == DXGI_FORMAT_R32G8X24_TYPELESS || fmt == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
        fmt == DXGI_FORMAT_R24G8_TYPELESS || fmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS) {
        fmt = DXGI_FORMAT_R32_FLOAT;
    } else if (pc_compat::IsStencilSrvViewFormat(fmt)) {
        fmt = DXGI_FORMAT_R8_UINT;
    } else if (!pc_compat::IsBlockCompressedDxgiFormat(fmt)) {
        if (const DXGI_FORMAT typed = pc_compat::DefaultTypedFormatForTypeless(fmt);
            typed != DXGI_FORMAT_UNKNOWN) {
            fmt = typed;
        }
    }
    if ((fmt == DXGI_FORMAT_B4G4R4A4_UNORM || fmt == DXGI_FORMAT_B5G5R5A1_UNORM) &&
        desktop && !SupportsPsoRenderTargetFormat(desktop, fmt)) {
        fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    } else if (fmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
        fmt = ResolveRgb9E5PsoFormat(desktop);
    }
    return fmt;
}

DXGI_FORMAT TranslateScarlettPsoDsvFormat(
    DXGI_FORMAT rawFmt) noexcept
{
    if (rawFmt == DXGI_FORMAT_UNKNOWN) {
        return DXGI_FORMAT_UNKNOWN;
    }
    if (static_cast<UINT>(rawFmt) == pc_compat::kScarlettDxgiFormatR16_UNORM_X8_TYPELESS) {
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    }
    DXGI_FORMAT dsvFmt = TranslateScarlettFormatToDesktop(
        rawFmt, ScarlettFormatUse::DepthStencil);
    const DXGI_FORMAT familyOrSelf = pc_compat::IsDepthStencilSrvViewFormat(dsvFmt)
        ? pc_compat::GetDxgiTypelessFamily(dsvFmt)
        : dsvFmt;
    if (const DXGI_FORMAT mapped = pc_compat::DefaultDsvFormatForTypeless(familyOrSelf);
        mapped != DXGI_FORMAT_UNKNOWN) {
        dsvFmt = mapped;
    } else if (dsvFmt == DXGI_FORMAT_R32_FLOAT) {
        dsvFmt = DXGI_FORMAT_D32_FLOAT;
    } else if (dsvFmt == DXGI_FORMAT_R16_UNORM) {
        dsvFmt = DXGI_FORMAT_D16_UNORM;
    }
    return dsvFmt;
}

void TranslateScarlettGraphicsPsoFormats(
    ScarlettDevice* self,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    const UINT clampedRts = (std::min)(
        desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    desc.NumRenderTargets = clampedRts;
    ID3D12Device* desktop = self ? self->desktop.Get() : nullptr;
    for (UINT i = 0u; i < clampedRts; ++i) {
        desc.RTVFormats[i] = TranslateScarlettPsoRtvFormat(desktop, desc.RTVFormats[i]);
    }
    for (UINT i = clampedRts; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        desc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
    }
    desc.DSVFormat = TranslateScarlettPsoDsvFormat(desc.DSVFormat);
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
    auto supportsFormat = [&](DXGI_FORMAT fmt, UINT count) noexcept -> bool {
        return fast && fast->QueryMsaaSampleCountCached(self->desktop.Get(), fmt, count);
    };
    auto supportsAllActiveTargets = [&](UINT count) noexcept -> bool {
        bool anyTarget = false;
        for (UINT i = 0u; i < desc.NumRenderTargets && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (desc.RTVFormats[i] == DXGI_FORMAT_UNKNOWN) continue;
            anyTarget = true;
            if (!supportsFormat(desc.RTVFormats[i], count)) return false;
        }
        if (desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
            anyTarget = true;
            if (!supportsFormat(desc.DSVFormat, count)) return false;
        }
        return anyTarget || supportsFormat(DXGI_FORMAT_R8G8B8A8_UNORM, count);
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
    UINT selectedQuality = 0u;
    if (selectedCount == requestedCount && desc.SampleDesc.Quality != 0u) {
        // Keep the requested quality pattern only when every active target
        // offers that level at the selected count (mirrors resource desc
        // sanitization); a clamped count resets the pattern to 0.
        const UINT requestedQuality = desc.SampleDesc.Quality;
        UINT allowedLevels = UINT_MAX;
        const auto considerFormat = [&](DXGI_FORMAT fmt) noexcept {
            if (fmt == DXGI_FORMAT_UNKNOWN) {
                return;
            }
            D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{};
            levels.Format = fmt;
            levels.SampleCount = selectedCount;
            const UINT count = SUCCEEDED(self->desktop->CheckFeatureSupport(
                    D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)))
                ? levels.NumQualityLevels : 0u;
            allowedLevels = (std::min)(allowedLevels, count);
        };
        bool anyTarget = false;
        for (UINT i = 0u; i < desc.NumRenderTargets && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (desc.RTVFormats[i] != DXGI_FORMAT_UNKNOWN) {
                anyTarget = true;
                considerFormat(desc.RTVFormats[i]);
            }
        }
        considerFormat(desc.DSVFormat);
        if (desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
            anyTarget = true;
        }
        if (!anyTarget) {
            considerFormat(DXGI_FORMAT_R8G8B8A8_UNORM);
        }
        // Predefined pattern constants are valid at any level count.
        selectedQuality = (requestedQuality == D3D12_STANDARD_MULTISAMPLE_PATTERN ||
                           requestedQuality == D3D12_CENTER_MULTISAMPLE_PATTERN ||
                           requestedQuality < allowedLevels)
            ? requestedQuality : 0u;
    }
    desc.SampleDesc = {selectedCount, selectedQuality};
}

void GateGraphicsDepthStencilState(
    ID3D12Device* desktop, device_detail::DeviceFastState* fast,
    pc_compat::translated_gfx::GraphicsDepthStencilState& state) noexcept
{
    if (state.depthBounds && (!fast || !fast->QueryDepthBoundsTestSupportedCached(desktop))) {
        state.depthBounds = false;
    }
    if (state.backFaceMasks &&
        !(fast ? fast->QueryIndependentStencilMasksSupportedCached(desktop)
               : pc_compat::translated_gfx::SupportsIndependentStencilMasks(desktop))) {
        // Older adapters use the front masks for both faces.
        state.backFaceMasks.reset();
    }
}

auto MakeDeviceFatalHrCallback(ComPtr<ID3D12Device> desktop)
{
    return [dev = std::move(desktop)](const char* tag, HRESULT hr) {
        if (device_detail::IsFatalDeviceFailureHr(hr)) [[unlikely]] {
            device_detail::LogDeviceFatalFailureSlow(dev.Get(), nullptr, tag, hr, nullptr, false);
        }
    };
}

pc_compat::translated_gfx::GraphicsTargetSignature ToGfxTargetSignature(
    const pc_compat::scarlett_pipeline::GraphicsPipelineRegistry::GraphicsTargetSignature& sig) noexcept
{
    pc_compat::translated_gfx::GraphicsTargetSignature gfxSig{};
    gfxSig.numRtvs = sig.numRtvs;
    for (UINT i = 0u; i < 8u; ++i) {
        gfxSig.rtvFormats[i] = sig.rtvFormats[i];
    }
    gfxSig.dsvFormat = sig.dsvFormat;
    gfxSig.sampleCount = sig.sampleCount;
    gfxSig.sampleMaskOverride = sig.sampleMaskOverride;
    return gfxSig;
}

pc_compat::scarlett_pipeline::GraphicsPipelineRegistry::TranslatedOverlay ToTranslatedOverlay(
    pc_compat::translated_gfx::MaterializedGraphicsPso&& variant) noexcept
{
    return pc_compat::scarlett_pipeline::GraphicsPipelineRegistry::TranslatedOverlay{
        std::move(variant.pipeline),
        std::move(variant.rootSignature),
        std::move(variant.plan),
        variant.isRectListVariant,
        variant.rectListGsSignatureHash};
}

HRESULT ScheduleTranslatedGraphicsOverlayFromEntries(
    ScarlettDevice* self,
    const pc_compat::translated_shader_cache::PackIndexEntry* primaryEntry,
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry,
    bool isMesh,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& graphicsDesc,
    pc_compat::translated_gfx::GraphicsDepthStencilState depthStencil,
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
    const bool requestedDepthBounds = depthStencil.depthBounds;
    GateGraphicsDepthStencilState(self->desktop.Get(), fast, depthStencil);
    if (requestedDepthBounds && !depthStencil.depthBounds) {
        pack.NoteGfxSchedRejectDepthBounds();
    }

    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> lib;
    auto compiler = fast ? fast->psoState->EnsureTranslatedCompiler(self->desktop.Get(), &lib) : nullptr;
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
    spec->depthStencil = depthStencil;
    spec->primaryEntry = primaryEntry;
    spec->psEntry = psEntry;
    spec->isMesh = isMesh;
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
    const auto materializer = fast ? fast->psoState->lazyGfxMaterializer : nullptr;

    if (materializer) {
        const auto makeVariantFactory = [&](auto invoke) {
            return [constSpec, desktop = self->desktop,
                    weakMat = std::weak_ptr<LazyGfxMaterializer>(materializer),
                    weakLibrary = std::weak_ptr<TranslatedPipelineLibrary>(lib),
                    invoke = std::move(invoke)]
                (const Registry::TranslatedOverlay& base, const auto& arg)
                    -> std::shared_ptr<const Registry::TranslatedOverlay> {
                const auto mat = weakMat.lock();
                if (!mat || !base.root || !base.plan) return {};
                pc_compat::translated_gfx::MaterializedGraphicsPso variant{};
                const HRESULT hr = invoke(
                    *mat, desktop.Get(), ObservedTranslatedPack(), weakLibrary.lock(),
                    constSpec, base.root.Get(), *base.plan, arg, variant,
                    MakeDeviceFatalHrCallback(desktop));
                if (FAILED(hr) || !variant.pipeline || !variant.rootSignature || !variant.plan) return {};
                return std::make_shared<Registry::TranslatedOverlay>(
                    ToTranslatedOverlay(std::move(variant)));
            };
        };
        if (hasPs && constSpec->desc.NumRenderTargets == 1u &&
            Registry::AlternateRtvColorSpace(constSpec->desc.RTVFormats[0]) != DXGI_FORMAT_UNKNOWN) {
            slot->SetColorSpaceFactory(makeVariantFactory(
                [](LazyGfxMaterializer& mat, ID3D12Device* dev, PackCache& pk,
                   const std::shared_ptr<TranslatedPipelineLibrary>& library,
                   const std::shared_ptr<const LazyGfxSpec>& sp, ID3D12RootSignature* root,
                   const auto& plan, DXGI_FORMAT fmt, auto& var, auto&& onFatal) {
                    return mat.MaterializeColorSpaceVariant(
                        dev, pk, library, sp, root, plan, fmt, var, onFatal);
                }));
        }
        slot->SetTargetVariantFactory(makeVariantFactory(
            [](LazyGfxMaterializer& mat, ID3D12Device* dev, PackCache& pk,
               const std::shared_ptr<TranslatedPipelineLibrary>& library,
               const std::shared_ptr<const LazyGfxSpec>& sp, ID3D12RootSignature* root,
               const auto& plan, const Registry::GraphicsTargetSignature& sig, auto& var, auto&& onFatal) {
                return mat.MaterializeTargetVariant(
                    dev, pk, library, sp, root, plan, ToGfxTargetSignature(sig), var, onFatal);
            }));
        if (!isMesh) {
            slot->SetRectListVariantFactory(makeVariantFactory(
                [](LazyGfxMaterializer& mat, ID3D12Device* dev, PackCache& pk,
                   const std::shared_ptr<TranslatedPipelineLibrary>& library,
                   const std::shared_ptr<const LazyGfxSpec>& sp, ID3D12RootSignature* root,
                   const auto& plan, const Registry::GraphicsTargetSignature* sig, auto& var, auto&& onFatal) {
                    pc_compat::translated_gfx::GraphicsTargetSignature gfxSig{};
                    const auto* ptr = sig ? &(gfxSig = ToGfxTargetSignature(*sig)) : nullptr;
                    return mat.MaterializeRectListVariant(
                        dev, pk, library, sp, root, plan, ptr, var, onFatal);
                }));
        }
    }

    if (!materializer) {
        pack.NoteGfxSchedRejectPrep();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (self->pipelineRegistry->MarkIdleTrimHookRegistered()) {
        std::weak_ptr<Registry> weakReg = self->pipelineRegistry;
        std::weak_ptr<LazyGfxMaterializer> weakMatHook = materializer;
        lib->RegisterIdleTrimHook(
            self->pipelineRegistry.get(),
            [weakReg, weakMatHook](uint64_t nowMs, bool force) {
                if (!force && !pc_compat::translated_shader_cache::ColdPsoLruEvictionEnabled()) {
                    return;
                }
                const uint64_t idleMs = force
                    ? 0ull
                    : pc_compat::translated_shader_cache::ColdPsoLruIdleThresholdMs();
                const size_t minResident = force
                    ? 0u
                    : pc_compat::translated_shader_cache::ColdPsoLruMinResidentSlots();
                const size_t maxEvict = force ? 0u : 128u;
                if (const auto reg = weakReg.lock()) {
                    const auto stats = reg->EvictColdOverlays(nowMs, idleMs, minResident, maxEvict);
                    if (stats.evictedSlots > 0u && pc_compat::TraceEnabled()) {
                        pc_compat::Trace(
                            "[pc_compat][pso-lru-evict] residentBefore=%zu evictedSlots=%zu "
                            "evictedPipelines=%zu idleMs=%llu minResident=%zu",
                            stats.residentBefore, stats.evictedSlots, stats.evictedPipelines,
                            static_cast<unsigned long long>(idleMs), minResident);
                    }
                }
                if (const auto mat = weakMatHook.lock()) {
                    mat->TrimIdleTemplateCache(nowMs, force);
                }
            });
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
                const auto onFatal = MakeDeviceFatalHrCallback(desktopKeep);
                return mat->MaterializeOnFirstBind(
                    desktopKeep.Get(),
                    ObservedTranslatedPack(),
                    libRef,
                    compRef,
                    constSpec,
                    [weakSlot, constSpec, attempt](HRESULT hr, pc_compat::translated_gfx::MaterializedGraphicsPso built) {
                        if (SUCCEEDED(hr) && built.pipeline && built.rootSignature && built.plan) {
                            if (const auto targetSlot = weakSlot.lock()) {
                                targetSlot->PublishLazyOverlay(attempt, ToTranslatedOverlay(std::move(built)));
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
                                constSpec->depthStencil.depthBounds ? 1u : 0u,
                                constSpec->desc.NumRenderTargets, static_cast<UINT>(constSpec->desc.RTVFormats[0]),
                                static_cast<UINT>(constSpec->desc.DSVFormat),
                                static_cast<UINT>(constSpec->desc.PrimitiveTopologyType),
                                static_cast<DWORD>(hr));
                        }
                    },
                    onFatal,
                    [weakSlot, weakCompiler, attempt](const std::wstring& key) {
                        if (const auto target = weakSlot.lock()) {
                            const auto jobKey = pc_compat::hash::Fnv1a64Bytes(
                                key.data(), key.size() * sizeof(wchar_t));
                            pc_compat::sync_diag::Note(pc_compat::sync_diag::GfxPendingKey,
                                pc_compat::sync_diag::Ptr(target.get()), jobKey, attempt);
                            return target->BindPendingPromotion(attempt, [weakCompiler, key] {
                                if (const auto worker = weakCompiler.lock()) {
                                    (void)worker->PriorityPromoteAtLeast(
                                        key, pc_compat::translated_shader_cache::PsoCompilePriority::High);
                                    worker->BoostExecutingWorker(key, true);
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
    return S_OK;
}
catch (...) {
    return E_FAIL;
}

// Unified pack lookup, audit tracing, and rejection accounting shared by both
// the fixed 0x2B0 stream fast path and generic subobject streams.
HRESULT ResolveTranslatedGraphicsPackEntries(
    ScarlettDevice* self,
    bool isMesh,
    const D3D12_SHADER_BYTECODE& primaryShader,
    const D3D12_SHADER_BYTECODE& psShader,
    bool psTagValid,
    bool hasAmplificationShader,
    bool hasUnsupportedStages,
    const char* msAuditTag,
    const char* vsAuditTag,
    const char* psAuditTag,
    const pc_compat::translated_shader_cache::PackIndexEntry*& outPrimaryEntry,
    const pc_compat::translated_shader_cache::PackIndexEntry*& outPsEntry) noexcept
{
    outPrimaryEntry = nullptr;
    outPsEntry = nullptr;
    auto& pack = ObservedTranslatedPack();
    if (!pack.IsLoaded()) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (isMesh) {
        pack.NoteMsSchedAttempt();
    }
    if (hasAmplificationShader) {
        pack.NoteGfxSchedRejectAs();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (hasUnsupportedStages || !primaryShader.pShaderBytecode || primaryShader.BytecodeLength < 32u) {
        pack.NoteGfxSchedRejectStage();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool hasPs = (psShader.BytecodeLength != 0u);
    if (hasPs && (!psTagValid || !psShader.pShaderBytecode || psShader.BytecodeLength < 32u)) {
        pack.NoteGfxSchedRejectStage();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const uint32_t rejectMask = EffectiveTranslatedGraphicsRejectFeatureMask(self);
    pc_compat::translated_shader_cache::ShaderAuditEntry audit{};
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry = nullptr;
    static const bool auditMissingPair = Enabled(L"PC_COMPAT_D3D12_SHADER_AUDIT");
    const PackCache::LinkedMeshLookup linked{
        hasPs ? psShader : D3D12_SHADER_BYTECODE{}, psEntry, auditMissingPair};
    const auto* primaryEntry = pack.FindMatchingEntry(
        isMesh ? pc_compat::translated_shader_cache::Stage::Mesh
               : pc_compat::translated_shader_cache::Stage::Vertex,
        primaryShader, rejectMask, &audit, isMesh ? &linked : nullptr);
    if (!primaryEntry) {
        TraceTranslatedShaderAudit(isMesh ? msAuditTag : vsAuditTag, audit);
        pack.NoteGfxSchedRejectPackMiss();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (hasPs && !psEntry) {
        psEntry = pack.FindMatchingEntry(
            pc_compat::translated_shader_cache::Stage::Pixel,
            psShader,
            rejectMask,
            &audit);
        if (!psEntry) {
            TraceTranslatedShaderAudit(psAuditTag, audit);
            pack.NoteGfxSchedRejectPackMiss();
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    outPrimaryEntry = primaryEntry;
    outPsEntry = psEntry;
    return S_OK;
}

// Allocates a pending graphics pipeline view and attaches its lazy translated
// overlay, rolling back the allocation if scheduling fails.
HRESULT CreateAndSchedulePendingTranslatedGraphicsPso(
    ScarlettDevice* self,
    ID3D12RootSignature* titleRoot,
    uint8_t renderFlags,
    const pc_compat::translated_shader_cache::PackIndexEntry* primaryEntry,
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry,
    bool isMesh,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& graphicsDesc,
    pc_compat::translated_gfx::GraphicsDepthStencilState depthStencil,
    REFIID iid,
    void** out) noexcept
{
    HRESULT hr = pipeline_binding::GraphicsPipelineView::CreatePending(
        *self->pipelineRegistry, titleRoot, titleRoot, iid, out, renderFlags);
    if (SUCCEEDED(hr)) {
        hr = ScheduleTranslatedGraphicsOverlayFromEntries(
            self, primaryEntry, psEntry, isMesh, graphicsDesc, depthStencil, *out);
        if (FAILED(hr)) {
            static_cast<IUnknown*>(*out)->Release();
            *out = nullptr;
        }
    }
    return hr;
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
    pc_compat::translated_gfx::GraphicsDepthStencilState depthStencil;
    uint8_t renderFlags = 0u;
    bool hasPrimaryShader = false;
    bool isMesh = false;
    bool hasAmplificationShader = false;
    bool hasUnsupportedStages = false;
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

struct SubobjectLayout {
    UINT desktopTag;
    uint16_t size;
    uint8_t align;
    bool skip;

    template <typename T>
    static constexpr SubobjectLayout Of(UINT dt) noexcept
    {
        return {dt, static_cast<uint16_t>(sizeof(T)), static_cast<uint8_t>(alignof(T)), false};
    }
};

bool TranslateScarlettPipelineStateStream(
    ScarlettDevice* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    TranslatedScarlettSubobjectStream& out) noexcept
{
    out = {};
    // GDKX 261000 gen9/d3dx12_xs.h defaults (DepthEnable=TRUE, BackFace/FrontFace KEEP/ALWAYS).
    constexpr D3D12_DEPTH_STENCILOP_DESC kDefaultStencilOp{
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    constexpr D3D12_RENDER_TARGET_BLEND_DESC kDefaultRtBlend{
        FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    out.graphicsDesc.SampleMask = UINT_MAX;
    out.graphicsDesc.SampleDesc = {1u, 0u};
    out.graphicsDesc.RasterizerState = {
        D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE,
        D3D12_DEFAULT_DEPTH_BIAS, D3D12_DEFAULT_DEPTH_BIAS_CLAMP, D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS,
        TRUE, FALSE, FALSE, 0u, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
    out.graphicsDesc.DepthStencilState = {
        TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS, FALSE,
        D3D12_DEFAULT_STENCIL_READ_MASK, D3D12_DEFAULT_STENCIL_WRITE_MASK,
        kDefaultStencilOp, kDefaultStencilOp};
    out.graphicsDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    for (auto& rt : out.graphicsDesc.BlendState.RenderTarget) rt = kDefaultRtBlend;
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

    const auto resolveLayout = [](UINT tag, SubobjectLayout& outLayout) noexcept -> bool {
        auto set = [&](SubobjectLayout l) noexcept { outLayout = l; return true; };
        switch (tag) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:        return set(SubobjectLayout::Of<ID3D12RootSignature*>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:                    return set(SubobjectLayout::Of<D3D12_SHADER_BYTECODE>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:         return set(SubobjectLayout::Of<D3D12_STREAM_OUTPUT_DESC>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:                 return set(SubobjectLayout::Of<D3D12_BLEND_DESC>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:             return set(SubobjectLayout::Of<UINT>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:            return set(SubobjectLayout::Of<D3D12_RASTERIZER_DESC>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:         return set(SubobjectLayout::Of<D3D12_DEPTH_STENCIL_DESC>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:          return set(SubobjectLayout::Of<D3D12_INPUT_LAYOUT_DESC>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:    return set(SubobjectLayout::Of<D3D12_INDEX_BUFFER_STRIP_CUT_VALUE>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:    return set(SubobjectLayout::Of<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return set(SubobjectLayout::Of<D3D12_RT_FORMAT_ARRAY>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:  return set(SubobjectLayout::Of<DXGI_FORMAT>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:           return set(SubobjectLayout::Of<DXGI_SAMPLE_DESC>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:            return set(SubobjectLayout::Of<D3D12_CACHED_PIPELINE_STATE>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:                 return set(SubobjectLayout::Of<D3D12_PIPELINE_STATE_FLAGS>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:        return set(SubobjectLayout::Of<D3D12_DEPTH_STENCIL_DESC1>(tag));
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:       return set(SubobjectLayout::Of<D3D12_VIEW_INSTANCING_DESC>(tag));
        // GDKX 261000 gen9/d3d12_xs.h:14222-14237 Xbox-shifted & Xbox-only subobjects:
        case 0x17u: return set(SubobjectLayout::Of<D3D12_SHADER_BYTECODE>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS));
        case 0x18u: return set(SubobjectLayout::Of<D3D12_SHADER_BYTECODE>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS));
        case 0x19u: return set({tag, 32u, 4u, true}); // PIXEL_SHADER_OPTIONS
        case 0x1Au: return set({tag, 24u, 4u, true}); // DEPTH_STENCIL_OPTIONS
        case 0x1Bu: return set({tag, 60u, 4u, true}); // GRAPHICS_SHADER_LIMITS
        case 0x1Cu: return set({tag, 12u, 4u, true}); // TESSELLATION_PARAMETERS
        case 0x1Du: return set({tag, 24u, 4u, true}); // COMPUTE_SHADER_LIMITS
        case 0x64u: return set(SubobjectLayout::Of<D3D12_DEPTH_STENCIL_DESC2>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2));
        case 0x65u: return set(SubobjectLayout::Of<D3D12_RASTERIZER_DESC1>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1));
        case 0x66u: return set(SubobjectLayout::Of<D3D12_RASTERIZER_DESC2>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2));
        default: return false;
        }
    };
    const auto copyRasterCommon = [&](const auto& rs) noexcept {
        auto& dst = out.graphicsDesc.RasterizerState;
        dst.FillMode = rs.FillMode;
        dst.CullMode = rs.CullMode;
        dst.FrontCounterClockwise = rs.FrontCounterClockwise;
        dst.DepthBias = static_cast<INT>(rs.DepthBias);
        dst.DepthBiasClamp = rs.DepthBiasClamp;
        dst.SlopeScaledDepthBias = rs.SlopeScaledDepthBias;
        dst.DepthClipEnable = rs.DepthClipEnable;
        dst.ForcedSampleCount = rs.ForcedSampleCount;
        dst.ConservativeRaster = rs.ConservativeRaster;
    };

    size_t offset = 0u;
    bool hasDepthStencilSubobject = false;
    bool hasDsOptions = false;
    ScarlettDepthStencilOptionsDesc dsOptions{};
    device_detail::DeviceFastState* fast = device_detail::GetOrCreateDeviceFastState(self);
    while (offset < srcBytes.size()) {
        if (offset + sizeof(UINT) > srcBytes.size()) return false;
        UINT rawTag = UINT_MAX;
        std::memcpy(&rawTag, srcBytes.data() + offset, sizeof(rawTag));

        SubobjectLayout layout{};
        if (!resolveLayout(rawTag, layout)) return false;
        const size_t payloadAlign = layout.align;
        const size_t payloadSize = layout.size;
        const UINT desktopTag = layout.desktopTag;
        const size_t payloadOff = offset + alignUp(sizeof(UINT), payloadAlign);
        if (payloadOff + payloadSize > srcBytes.size()) return false;
        const uint8_t* const payloadPtr = srcBytes.data() + payloadOff;
        const size_t nextOff = offset + alignUp(alignUp(sizeof(UINT), payloadAlign) + payloadSize, sizeof(void*));
        if (nextOff > srcBytes.size() && payloadOff + payloadSize != srcBytes.size()) return false;

        if (!layout.skip) {
            if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                std::memcpy(&out.rootSignature, payloadPtr, sizeof(out.rootSignature));
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) return false;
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
                    if (!IsDesktopDxbcOrDxilBytecode(bc)) out.allShadersDesktopBytecode = false;
                }
                const bool nonEmpty = bc.pShaderBytecode && bc.BytecodeLength > 0u;
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) {
                    out.ps = bc;
                    out.graphicsDesc.PS = bc;
                } else if ((rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS || rawTag == 0x18u) && nonEmpty) {
                    out.primaryShader = bc;
                    out.hasPrimaryShader = true;
                    out.isMesh = (rawTag == 0x18u);
                    out.graphicsDesc.VS = bc;
                } else if (rawTag == 0x17u && nonEmpty) {
                    out.hasAmplificationShader = true;
                } else if ((rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
                            rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                            rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) && nonEmpty) {
                    out.hasUnsupportedStages = true;
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && nonEmpty) {
                    out.hasComputeShader = true;
                }
                if (!appendDesktop(desktopTag, &bc, sizeof(bc), payloadAlign)) return false;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER ||
                       rawTag == 0x65u || rawTag == 0x66u) {
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
                    std::memcpy(&out.graphicsDesc.RasterizerState, payloadPtr, sizeof(D3D12_RASTERIZER_DESC));
                } else if (rawTag == 0x65u) {
                    D3D12_RASTERIZER_DESC1 rs1{};
                    std::memcpy(&rs1, payloadPtr, sizeof(rs1));
                    copyRasterCommon(rs1);
                    out.graphicsDesc.RasterizerState.MultisampleEnable = rs1.MultisampleEnable;
                    out.graphicsDesc.RasterizerState.AntialiasedLineEnable = rs1.AntialiasedLineEnable;
                } else {
                    D3D12_RASTERIZER_DESC2 rs2{};
                    std::memcpy(&rs2, payloadPtr, sizeof(rs2));
                    copyRasterCommon(rs2);
                    out.graphicsDesc.RasterizerState.MultisampleEnable =
                        (rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE ||
                         rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW)
                            ? TRUE : FALSE;
                    out.graphicsDesc.RasterizerState.AntialiasedLineEnable =
                        (rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED)
                            ? TRUE : FALSE;
                }
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) return false;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
                       rawTag == 0x64u) {
                if (hasDepthStencilSubobject) return false;
                hasDepthStencilSubobject = true;
                if (rawTag == 0x64u) {
                    D3D12_DEPTH_STENCIL_DESC2 ds2{};
                    std::memcpy(&ds2, payloadPtr, sizeof(ds2));
                    out.graphicsDesc.DepthStencilState = {
                        ds2.DepthEnable, ds2.DepthWriteMask, ds2.DepthFunc, ds2.StencilEnable,
                        ds2.FrontFace.StencilReadMask, ds2.FrontFace.StencilWriteMask,
                        {ds2.FrontFace.StencilFailOp, ds2.FrontFace.StencilDepthFailOp,
                         ds2.FrontFace.StencilPassOp, ds2.FrontFace.StencilFunc},
                        {ds2.BackFace.StencilFailOp, ds2.BackFace.StencilDepthFailOp,
                         ds2.BackFace.StencilPassOp, ds2.BackFace.StencilFunc}};
                    out.depthStencil.depthBounds = ds2.DepthBoundsTestEnable != FALSE;
                    if (ds2.StencilEnable != FALSE &&
                        (ds2.FrontFace.StencilReadMask != ds2.BackFace.StencilReadMask ||
                         ds2.FrontFace.StencilWriteMask != ds2.BackFace.StencilWriteMask)) {
                        out.depthStencil.backFaceMasks = {
                            ds2.BackFace.StencilReadMask, ds2.BackFace.StencilWriteMask};
                    }
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
                    D3D12_DEPTH_STENCIL_DESC1 ds1{};
                    std::memcpy(&ds1, payloadPtr, sizeof(ds1));
                    out.depthStencil.depthBounds = ds1.DepthBoundsTestEnable != FALSE;
                    std::memcpy(&out.graphicsDesc.DepthStencilState, &ds1, sizeof(D3D12_DEPTH_STENCIL_DESC));
                } else {
                    std::memcpy(&out.graphicsDesc.DepthStencilState, payloadPtr, sizeof(D3D12_DEPTH_STENCIL_DESC));
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
                D3D12_RT_FORMAT_ARRAY rts{};
                std::memcpy(&rts, payloadPtr, sizeof(rts));
                if (rts.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) return false;
                out.graphicsDesc.NumRenderTargets = rts.NumRenderTargets;
                for (UINT i = 0u; i < rts.NumRenderTargets; ++i) {
                    rts.RTFormats[i] = TranslateScarlettPsoRtvFormat(self->desktop.Get(), rts.RTFormats[i]);
                    out.graphicsDesc.RTVFormats[i] = rts.RTFormats[i];
                }
                for (UINT i = rts.NumRenderTargets; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                    rts.RTFormats[i] = DXGI_FORMAT_UNKNOWN;
                    out.graphicsDesc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
                }
                if (!appendDesktop(desktopTag, &rts, sizeof(rts), payloadAlign)) return false;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
                DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
                std::memcpy(&dsv, payloadPtr, sizeof(dsv));
                dsv = TranslateScarlettPsoDsvFormat(dsv);
                out.graphicsDesc.DSVFormat = dsv;
                if (!appendDesktop(desktopTag, &dsv, sizeof(dsv), payloadAlign)) return false;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS) {
                D3D12_PIPELINE_STATE_FLAGS psoFlags = D3D12_PIPELINE_STATE_FLAG_NONE;
                std::memcpy(&psoFlags, payloadPtr, sizeof(psoFlags));
                psoFlags = device_detail::TranslateScarlettPipelineStateFlags(psoFlags);
                out.graphicsDesc.Flags = psoFlags;
                if (!appendDesktop(desktopTag, &psoFlags, sizeof(psoFlags), payloadAlign)) return false;
            } else {
                switch (rawTag) {
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
                    std::memcpy(&out.graphicsDesc.BlendState, payloadPtr, sizeof(out.graphicsDesc.BlendState)); break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
                    std::memcpy(&out.graphicsDesc.SampleMask, payloadPtr, sizeof(out.graphicsDesc.SampleMask)); break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
                    std::memcpy(&out.graphicsDesc.InputLayout, payloadPtr, sizeof(out.graphicsDesc.InputLayout)); break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
                    std::memcpy(&out.graphicsDesc.IBStripCutValue, payloadPtr, sizeof(out.graphicsDesc.IBStripCutValue)); break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
                    std::memcpy(&out.graphicsDesc.PrimitiveTopologyType, payloadPtr, sizeof(out.graphicsDesc.PrimitiveTopologyType)); break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
                    std::memcpy(&out.graphicsDesc.SampleDesc, payloadPtr, sizeof(out.graphicsDesc.SampleDesc)); break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
                    std::memcpy(&out.graphicsDesc.NodeMask, payloadPtr, sizeof(out.graphicsDesc.NodeMask)); break;
                case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
                    D3D12_STREAM_OUTPUT_DESC so{};
                    std::memcpy(&so, payloadPtr, sizeof(so));
                    if (so.NumEntries != 0u) out.hasUnsupportedStages = true;
                    break;
                }
                default: break;
                }
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) return false;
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
    }
    out.renderFlags = ComputeScarlettPsoRenderFlags(out.graphicsDesc);
    if (hasDsOptions) {
        if (dsOptions.DepthBoundsDisable != FALSE) {
            out.depthStencil.depthBounds = false;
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
    if (hasDepthStencilSubobject) {
        // Emit after the Xbox options have been read, so order cannot affect depth bounds.
        // Keep the request for the translated path, which gates its own effective PSO state.
        auto nativeDepthStencil = out.depthStencil;
        GateGraphicsDepthStencilState(self->desktop.Get(), fast, nativeDepthStencil);
        if (!nativeDepthStencil.AppendSubobject(out.graphicsDesc.DepthStencilState,
                [&]<class T>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE tag, const T& state) {
                    return appendDesktop(tag, &state, sizeof(T), alignof(T));
                })) {
            return false;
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
    if (!TranslateScarlettPipelineStateStream(self, stream, translated)) {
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
                    queue_sync_detail::ScopedNativePsoCompileActivity psoActivity;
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
    const pc_compat::translated_shader_cache::PackIndexEntry* primaryEntry = nullptr;
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry = nullptr;
    const HRESULT packHr = ResolveTranslatedGraphicsPackEntries(
        self,
        translated.isMesh,
        translated.hasPrimaryShader ? translated.primaryShader : D3D12_SHADER_BYTECODE{},
        translated.ps,
        /*psTagValid=*/true,
        translated.hasAmplificationShader,
        translated.hasUnsupportedStages,
        "generic-MS", "generic-VS", "generic-PS",
        primaryEntry,
        psEntry);
    if (FAILED(packHr)) {
        return packHr;
    }
    return CreateAndSchedulePendingTranslatedGraphicsPso(
        self, translated.rootSignature, translated.renderFlags,
        primaryEntry, psEntry, translated.isMesh,
        translated.graphicsDesc, translated.depthStencil, iid, out);
}

} // namespace

void ScarlettDevice::FormatComputeHashHex(bool hasHash, const std::array<unsigned char, 16>& hash, char (&out)[33]) noexcept
{
    if (!hasHash) {
        std::memcpy(out, "none", 5u);
        return;
    }
    pc_compat::FormatHexLower(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(hash.data()), hash.size()), out);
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
            queue_sync_detail::ScopedNativePsoCompileActivity psoActivity;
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
        pc_compat::ComputeTranslationResult tr{};
        size_t rootBlobSize = 0u;
        const HRESULT hr = TryCreateTranslatedComputeFallback(
            self, *desc, 0x1F0u, "CreateComputePipelineStateX(translated)",
            callerAddr, callerRva, iid, out, tr, &rootBlobSize);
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
                rootBlobSize,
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
                pc_compat::ComputeTranslationResult tr{};
                bool regFailed = false;
                const HRESULT trHr = TryCreateTranslatedComputeFallback(
                    self, translatedDesc, 0x218u, "DeserializeComputePipelineStateX(translated)",
                    callerAddr, callerRva, iid, out, tr, nullptr, &regFailed);
                if (regFailed) {
                    return trHr;
                }
                if (SUCCEEDED(trHr) && *out) {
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

// The Xbox entry creates a derived PSO from a source and state overrides.
// The shim has no implementation for these overrides and reports unsupported.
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
    UINT depthStateTag = UINT_MAX;
    read(0, rootTag);
    read(0x210, depthStateTag);
    read(0x280, formatsTag);
    read(0x2A8, depthTag);
    if (rootTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE ||
        (depthStateTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL &&
         depthStateTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) ||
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
    if (!self->pipelineRegistry || !AsyncTranslatedPsoEnabled()) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    ID3D12RootSignature* titleRoot = nullptr;
    UINT vsTag = UINT_MAX;
    UINT psTag = UINT_MAX;
    read(8, titleRoot);
    read(0x10u, vsTag);
    read(0x28u, psTag);
    const bool isMesh = (vsTag == kScarlettGraphicsStreamMeshTag);
    const bool isVs = (vsTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS);
    const pc_compat::translated_shader_cache::PackIndexEntry* primaryEntry = nullptr;
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry = nullptr;
    const HRESULT packHr = ResolveTranslatedGraphicsPackEntries(
        self,
        isMesh,
        vs,
        ps,
        /*psTagValid=*/(psTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS),
        /*hasAmplificationShader=*/false,
        /*hasUnsupportedStages=*/(!isMesh && !isVs),
        "0x2B0-MS", "0x2B0-VS", "0x2B0-PS",
        primaryEntry,
        psEntry);
    if (FAILED(packHr)) {
        return packHr;
    }
    auto& pack = ObservedTranslatedPack();
    const auto parsed = pc_compat::ParseScarlettGraphicsPipelineStream(*stream);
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
    return CreateAndSchedulePendingTranslatedGraphicsPso(
        self, titleRoot, ExtractScarlett2B0StreamRenderFlags(*stream),
        primaryEntry, psEntry, isMesh, parsed.graphicsDesc,
        {parsed.depthBoundsTestEnable, std::nullopt}, iid, out);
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
        const D3D12_PIPELINE_STATE_FLAGS desktopFlags = TranslateScarlettPipelineStateFlags(pDesc->Flags);
        sanitizedDesc = *pDesc;
        sanitizedDesc.Flags = desktopFlags;
        TranslateScarlettGraphicsPsoFormats(self, sanitizedDesc);
        const bool formatsChanged =
            sanitizedDesc.NumRenderTargets != pDesc->NumRenderTargets ||
            sanitizedDesc.DSVFormat != pDesc->DSVFormat ||
            std::memcmp(sanitizedDesc.RTVFormats, pDesc->RTVFormats, sizeof(pDesc->RTVFormats)) != 0;
        const bool blendChanged =
            pc_compat::translated_shader_cache::detail::NeedsIntegerRtBlendSanitize(sanitizedDesc);
        if (desktopFlags != pDesc->Flags || formatsChanged || blendChanged) {
            if (blendChanged) {
                pc_compat::translated_shader_cache::detail::SanitizeIntegerRtBlend(sanitizedDesc);
            }
            effectiveDesc = &sanitizedDesc;
        }
    }
    return CreateWithOomRetry(
        self, "CreateGraphicsPipelineState", _ReturnAddress(),
        [&]() {
            queue_sync_detail::ScopedNativePsoCompileActivity psoActivity;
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
