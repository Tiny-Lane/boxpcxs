#include "device_internal.h"
#include "../../compute/compute_internal.h"
#include "../../translated/native_atomic.h"
#include "../../translated/native_program.h"
#include "../../translated/native_compile_cache.h"
#include "../../translated/startup_prewarm.h"
#include "../../translated/translated_rectlist.h"
#include "../../translated/translated_root_signature_cache.h"
#include "../binding/native_view_access.h"
#include "../queue_state/queue_async_sync.h"
#include "../../../common/pc_compat_config.h"
#include "../../../common/pc_compat_hash.h"
#include "../../scarlett_object_private_data.h"
#include "../../scarlett_resource_format_policy.h"
#include "../../../common/sha256.h"
#include "../../../third_party/libdeflate/include/libdeflate.h"
#include "../../scarlett_sync_diagnostics.h"

#include <array>
#include <chrono>
#include <climits>
#include <condition_variable>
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

using ComputeRegistry = scarlett_compute::ComputePipelineRegistry;

// The title can query the original descriptor as soon as preparation succeeds.
// Calls requiring a real native PSO wait for the same result as Dispatch.
// Must be 16-byte aligned with a 0x20-byte readable cache block at +0x10..+0x2F
// because the title's inlined GDKX SetPipelineState executes aligned vmovaps
// loads from [pPipelineState + 0x10] and [pPipelineState + 0x20].
// The original title bytecode may point into a temporary deserialize buffer.
// Intern immutable copies by content so repeated title PSOs do not retain
// thousands of duplicate shader blobs. Weak entries never keep bytecode alive.
using PsoDigest = std::array<uint8_t, 32>;
constexpr size_t kPsoInternPruneInterval = 1024u;

std::shared_ptr<const std::vector<uint8_t>> RetainPsoBytes(
    const void* data, size_t size)
{
    if (!size) return {};
    if (!data) throw std::invalid_argument("null PSO bytes");
    const PsoDigest digest = pc_compat::ComputeSha256Array(data, size);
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
        if (held->size() == size && std::memcmp(held->data(), data, size) == 0) {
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
        const std::shared_ptr<ComputeRegistry>& registry, ID3D12Device* device,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* original, ComputeRegistry::Entry& entry)
        : native_(entry.pipeline), registry_(registry), device_(device)
    {
        entry.registration = registration_;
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
        if (!pending_) return native_.Get();
        return SUCCEEDED(pending_->Wait()) ? pending_->ready->pipeline.Get() : nullptr;
    }

    void SetPending(const std::shared_ptr<ComputeRegistry::Pending>& job) noexcept { pending_ = job; }

    HRESULT DescriptorStatus() const noexcept { return originalDescStatus_; }

    template<typename Call>
    HRESULT WithNative(Call call) const noexcept
    {
        if (!pending_) return call(native_.Get());
        const HRESULT hr = pending_->Wait();
        return FAILED(hr) ? hr : call(pending_->ready->pipeline.Get());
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
            if (const auto registry = registry_.lock()) registry->Unregister(this);
            delete this;
        }
        return rem;
    }

    // Multiple identities can share the same compiled PSO. Keep guest data
    // and names local even after publication, and never promote work merely
    // to set a name. Host reflection remains private to the compiled PSO.
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* sz, void* d) override
    {
        return privateData_.GetPrivateData(g, sz, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT sz, const void* d) override
    {
        return privateData_.SetPrivateData(g, sz, d);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* d) override
    {
        return privateData_.SetPrivateDataInterface(g, d);
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR n) override
    {
        return privateData_.SetName(n);
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppvDevice) override
    {
        if (!ppvDevice) return E_POINTER;
        *ppvDevice = nullptr;
        return device_->QueryInterface(riid, ppvDevice);
    }
    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** ppBlob) override
    {
        if (!ppBlob) return E_POINTER;
        *ppBlob = nullptr;
        return WithNative([&](auto* pso) { return pso->GetCachedBlob(ppBlob); });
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
    std::weak_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> registry_;
    std::shared_ptr<ComputeRegistry::Pending> pending_;
    ComPtr<ID3D12Device> device_;
    const std::shared_ptr<const void> registration_ = std::make_shared<char>();
    D3D12_COMPUTE_PIPELINE_STATE_DESC originalDesc_{};
    HRESULT originalDescStatus_ = E_NOTIMPL;
    ComPtr<ID3D12RootSignature> originalRoot_;
    std::shared_ptr<const std::vector<uint8_t>> originalShader_, originalCache_;
    ScarlettObjectPrivateData privateData_;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif
static_assert(alignof(AsyncComputePsoIdentity) >= 16u);
static_assert(sizeof(AsyncComputePsoIdentity) >= 0x38u);

// Large guest programs expand into highly repetitive HLSL. Keep only
// transient compressed bytes while queued. The identity always hashes
// the exact source consumed by DXC, independent of its storage format.
struct ComputeBuild {
    static inline std::mutex budgetMutex;
    static inline std::condition_variable spaceAvailable;
    static inline size_t retained = 0;
    static constexpr size_t limit = 512ull << 20;
    size_t bytes = 0, unpacked = 0;
    compute_detail::NativeComputeOutput output;
    const PsoDigest sourceDigest;

    ComputeBuild(compute_detail::NativeComputeOutput&& input,
                 const translated_shader_cache::AsyncPsoCompiler& compiler)
        : output(std::move(input)),
          sourceDigest(ComputeSha256Array(output.source.data(), output.source.size()))
    {
        auto& text = output.source;
        if (text.size() >= 32u * 1024u) {
            std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)>
                encoder(libdeflate_alloc_compressor(1), libdeflate_free_compressor);
            if (!encoder) throw std::bad_alloc();
            std::string compressed(text.size() / 2, '\0');
            const size_t n = libdeflate_deflate_compress(encoder.get(), text.data(), text.size(),
                                                        compressed.data(), compressed.size());
            if (n) {
                unpacked = text.size();
                text = std::string(compressed.data(), n);
            }
        }
        // A paused background queue cannot free space until a consumer
        // promotes work. Do not block that same producer indefinitely.
        bytes = text.capacity();
        if (bytes > limit) throw std::bad_alloc();
        std::unique_lock lock(budgetMutex);
        while (retained > limit - bytes) {
            if (spaceAvailable.wait_for(lock, std::chrono::milliseconds(250)) != std::cv_status::timeout)
                continue;
            // A scheduler callback can release a build under its own
            // lock. Never acquire the scheduler lock under budgetMutex.
            lock.unlock();
            const bool paused = compiler.WorkerPoolTelemetry().commitPressure;
            lock.lock();
            if (paused && retained > limit - bytes) throw std::bad_alloc();
        }
        retained += bytes;
    }
    ComputeBuild(const ComputeBuild&) = delete;
    ~ComputeBuild() {
        {
            std::lock_guard lock(budgetMutex);
            retained -= bytes;
        }
        spaceAvailable.notify_all();
    }

    HRESULT Compile()
    {
        if (unpacked) {
            std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>
                decoder(libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
            if (!decoder) return E_OUTOFMEMORY;
            std::string text(unpacked, '\0');
            size_t consumed = 0;
            if (libdeflate_deflate_decompress_ex(decoder.get(), output.source.data(), output.source.size(),
                text.data(), text.size(), &consumed, nullptr) != LIBDEFLATE_SUCCESS ||
                consumed != output.source.size() || ComputeSha256Array(text.data(), text.size()) != sourceDigest)
                return E_FAIL;
            output.source = std::move(text);
        }
        return compute_detail::CompileNativeCompute(output);
    }
};

HRESULT QueueComputePipeline(
    const std::shared_ptr<translated_shader_cache::AsyncPsoCompiler>& compiler,
    const std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary>& history,
    const std::shared_ptr<ComputeBuild>& build,
    const std::shared_ptr<ComputeRegistry::Entry>& entry,
    ComPtr<ID3D12Device> device, std::weak_ptr<ResourceLifecycleState> owner, ComputeTranslationResult tr)
{
    using namespace translated_shader_cache;
    const auto& input = build->output;
    // Coalesce only identical generated source, compiler profile, reflection
    // features and serialized host root. The persistent key still uses DXIL.
    const auto& root = *input.rootBytes;
    char hex[129]{};
    FormatHexLower(build->sourceDigest, hex);
    FormatHexLower(ComputeSha256Array(root.data(), root.size()), hex + 64);
    std::wstring key = input.plan ? L"indexed_cs_" : L"direct_cs_";
    key += std::to_wstring(input.plan ? input.plan->cs.featureMask : 0u);
    key.append(hex, hex + 128);

    auto pending = std::make_shared<ComputeRegistry::Pending>();
    pending->promote = [owner = std::weak_ptr(compiler), key]() noexcept {
        if (auto pool = owner.lock())
            (void)pool->PriorityPromoteAtLeast(key, PsoCompilePriority::High);
    };
    // This snapshot is independent of the proxy and never points back at
    // pending. Each follower retains its own guest root and binding layout.
    auto ready = std::make_shared<ComputeRegistry::Entry>(*entry);
    // A driver hit may finish before recording even starts. Record its
    // first dispatch too, without retaining the library or the source.
    if (history && history->CanPersistToDisk()) {
        ready->firstDispatch = std::make_shared<ComputeRegistry::FirstDispatch>();
        ready->firstDispatch->note = [owner = std::weak_ptr(history), key]() noexcept {
            if (auto library = owner.lock()) library->NoteDemand(key);
        };
    }
    entry->pending = pending;
    entry->pendingTranslation = true;
    PsoBuildPhaseCallbacks phases;
    phases.compileAndStore = [device = std::move(device), owner, build, ready, tr](
        TranslatedPipelineLibrary* library, ComPtr<ID3D12PipelineState>& result) mutable -> HRESULT {
        auto& output = build->output;
        const HRESULT hr = build->Compile();
        if (FAILED(hr)) return hr;
        tr.inspection.psv0 = output.psv0;
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = output.root ? output.root.Get() : ready->root.Get();
        desc.CS = {output.code.data(), output.code.size()};
        queue_sync_detail::ScopedNativePsoCompileActivity activity;
        return pso_internal::CreateAsyncPipeline([&] {
            return CreateTranslatedComputePipelineState(device.Get(), desc, *output.rootBytes,
                IID_PPV_ARGS(result.ReleaseAndGetAddressOf()), tr, library, output.code);
        }, [&] { return device_detail::TryReclaimVramOnOom(owner); });
    };
    phases.publish = [pending, ready, build](HRESULT hr, ComPtr<ID3D12PipelineState> pso, bool, bool) noexcept {
        auto& output = build->output;
        if (SUCCEEDED(hr) && !pso) hr = E_FAIL;
        // Coalesced submissions did not run their own DXC. Recover the
        // validated host reflection from the PSO produced by the leader.
        if (SUCCEEDED(hr) && !output.psv0.parsed) {
            UINT size = sizeof(output.psv0);
            hr = pso->GetPrivateData(kScarlettComputePsv0PrivateDataGuid, &size, &output.psv0);
            if (SUCCEEDED(hr) && (size != sizeof(output.psv0) || !output.psv0.parsed ||
                output.psv0.threadGroupDimensions != output.group)) hr = DXGI_ERROR_UNSUPPORTED;
        }
        if (SUCCEEDED(hr)) {
            ready->pipeline = std::move(pso);
            ready->psv0 = output.psv0;
            if (output.plan) output.plan->cs.psv0 = output.psv0;
            ready->translatedPlan = std::move(output.plan);
            pending->ready = ready;
        }
        pending->status = hr;
        pending->done.store(true, std::memory_order_release);
        pending->done.notify_all();
    };
    // A creation alone is speculative. First use of any coalesced proxy
    // promotes the shared job by key. Shutdown may cancel only unclaimed
    // queued prewarms, publishing the cancellation to all their waiters.
    PsoBuildExecutionOptions options{};
    options.priority = PsoCompilePriority::BackgroundPrewarm;
    // Two PSOs with distinct roots can share a DXC owner. Leave the
    // second one queued instead of occupying a worker waiting on it.
    options.shaderKeys.push_back(build->sourceDigest);
    // A large register program can occupy DXC and the driver for minutes.
    // Classify by original HLSL size, never compressed storage size. The
    // shared scheduler limits speculative DXC work even on a warm library,
    // but dispatch promotion still bypasses that limit.
    constexpr size_t largeSourceBytes = 2u * 1024u * 1024u;
    options.nativeSourceBytes = build->unpacked ? build->unpacked : input.source.size();
    options.isHeavyOrSlow = options.nativeSourceBytes >= largeSourceBytes;
    return compiler->SubmitPhased(std::move(key), std::move(phases), options);
}

HRESULT WrapComputePipeline(
    ScarlettDevice* self, ID3D12PipelineState* nativePso, REFIID iid, void** out,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC* original, const ComputeShaderInspection& inspection,
    UINT slot, compute_detail::NativeComputeOutput* translated = nullptr,
    const std::shared_ptr<translated_shader_cache::AsyncPsoCompiler>& compiler = {},
    const std::shared_ptr<ComputeBuild>& build = {}, bool synthesizedRoot = false,
    const std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary>& history = {}) noexcept
try {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!self->computeRegistry || (!nativePso && !build)) return E_INVALIDARG;
    auto entry = std::make_shared<ComputeRegistry::Entry>();
    entry->root = original ? original->pRootSignature : nullptr;
    entry->pipeline = nativePso;
    entry->hasHash = inspection.hasHashChunk;
    entry->shaderHash = inspection.shaderHash;
    entry->format = inspection.format;
    entry->disposition = inspection.disposition;
    entry->guestThreadGroupDimensions = inspection.guestThreadGroupDimensions;
    entry->creationSlot = slot;
    entry->hasSynthesizedRoot = synthesizedRoot;
    if (translated) {
        entry->translatedRoot = translated->root;
        entry->translatedPlan = std::move(translated->plan);
        entry->psv0 = translated->psv0;
    }
    ComPtr<AsyncComputePsoIdentity> proxy;
    proxy.Attach(new AsyncComputePsoIdentity(self->computeRegistry, self->desktop.Get(), original, *entry));
    if (original && FAILED(proxy->DescriptorStatus())) return proxy->DescriptorStatus();
    ComPtr<IUnknown> requested;
    const HRESULT query = proxy->QueryInterface(iid, reinterpret_cast<void**>(requested.GetAddressOf()));
    if (FAILED(query)) return query;
    if (build) {
        entry->translatedRoot = build->output.root;
        const HRESULT queued = QueueComputePipeline(compiler, history, build, entry, self->desktop, self->lifecycleState,
                                                    {inspection, synthesizedRoot});
        if (FAILED(queued)) return queued;
        proxy->SetPending(entry->pending);
    }
    const HRESULT hr = self->computeRegistry->Register(proxy.Get(), entry);
    if (FAILED(hr)) return hr;
    *out = requested.Detach();
    return S_OK;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
} catch (...) {
    return E_FAIL;
}

// Shared host PSO creation for extended, deserialized and native compute inputs.
HRESULT TryCreateNativeComputeX(
    ScarlettDevice* self,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
    UINT sourceSlot,
    const char* oomTag,
    void* callerAddr,
    REFIID iid,
    void** out,
    pc_compat::ComputeTranslationResult& outTr,
    size_t* outRootBlobSize = nullptr,
    const ComputeShaderInspection* inspected = nullptr,
    compute_detail::NativeRejection* rejection = nullptr)
{
    outTr = {};
    if (outRootBlobSize) {
        *outRootBlobSize = 0u;
    }
    // Classify once, before taking the root-cache lock or entering native
    // compile accounting. An unsupported guest program has no host PSO.
    try {
        outTr.inspection = inspected ? *inspected : pc_compat::InspectComputeShader(desc.CS);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    const bool native = outTr.inspection.format == ComputeBytecodeFormat::ScarlettNativeProgram;
    if (!native && outTr.inspection.disposition != ComputeTranslationDisposition::NativeDesktopPassthrough)
        return DXGI_ERROR_UNSUPPORTED;

    const auto record = self->rootSignatureCatalog
        ? self->rootSignatureCatalog->Find(desc.pRootSignature) : nullptr;
    const auto root = record ? std::span<const uint8_t>(record->bytes) : std::span<const uint8_t>{};
    if (outRootBlobSize) *outRootBlobSize = root.size();
    // Own the host bytecode across all driver attempts. The proxy below
    // must still return the guest descriptor to the application.
    auto hostDesc = desc;
    compute_detail::NativeComputeOutput translated{};
    std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary> library;
    if (native) {
        try {
            auto status = compute_detail::PrepareNativeCompute(
                self->desktop.Get(), {static_cast<const uint8_t*>(desc.CS.pShaderBytecode),
                                      desc.CS.BytecodeLength}, root, outTr.inspection, translated);
            if (FAILED(status)) {
                if (rejection) *rejection = translated.rejection;
                return status;
            }
            const auto fast = device_detail::GetOrCreateDeviceFastStateShared(self);
            hostDesc.Flags = device_detail::TranslateScarlettPipelineStateFlags(desc.Flags);
            // On a single-node device the explicit first node and the
            // implicit device node name the same host pipeline. Preserve
            // the original mask in GetComputeDesc and all multi-node masks.
            if (hostDesc.NodeMask == 1u && self->desktop->GetNodeCount() == 1u)
                hostDesc.NodeMask = 0u;
            if (fast && fast->psoState && sourceSlot == 0x1F0u && !hostDesc.NodeMask && !hostDesc.Flags) {
                auto compiler = fast->psoState->EnsureTranslatedCompiler(self->desktop.Get(), &library);
                if (compiler) {
                    outTr.synthesizedRootSignature = bool(translated.root);
                    auto build = std::make_shared<ComputeBuild>(std::move(translated), *compiler);
                    return WrapComputePipeline(self, nullptr, iid, out, &desc, outTr.inspection,
                        sourceSlot, nullptr, compiler, build, outTr.synthesizedRootSignature, library);
                }
            }
            status = compute_detail::CompileNativeCompute(translated);
            if (FAILED(status)) {
                if (rejection) *rejection = translated.rejection;
                return status;
            }
            if (translated.root) hostDesc.pRootSignature = translated.root.Get();
            hostDesc.CS = {translated.code.data(), translated.code.size()};
            if (fast && fast->psoState) library = fast->psoState->EnsureLibrary(self->desktop.Get());
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }
    // Validate the exact serialized root sent to the driver. The registry
    // separately retains the caller root to verify it at recording time.
    const auto hostRoot = translated.rootBytes ? std::span<const uint8_t>(*translated.rootBytes) : root;
    if (native) outTr.inspection.psv0 = translated.psv0;
    else pc_compat::ParseComputeShaderPsv0Counts(hostDesc.CS, outTr.inspection.psv0);

    ComPtr<ID3D12PipelineState> nativePso;
    HRESULT hr = device_detail::CreateWithOomRetry(
        self, oomTag, callerAddr,
        [&]() {
            queue_sync_detail::ScopedNativePsoCompileActivity psoActivity;
            nativePso.Reset();
            return pc_compat::CreateTranslatedComputePipelineState(
                self->desktop.Get(), hostDesc, hostRoot,
                IID_PPV_ARGS(nativePso.GetAddressOf()), outTr, library.get(), translated.code);
        });
    if (FAILED(hr)) return hr;
    if (!nativePso) return E_FAIL;

    if (translated.root) outTr.synthesizedRootSignature = true;
    return WrapComputePipeline(self, nativePso.Get(), iid, out, &desc, outTr.inspection,
                               sourceSlot, &translated, {}, {}, outTr.synthesizedRootSignature);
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

HRESULT TranslateScarlettGraphicsPsoFormats(
    ScarlettDevice* self,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    // Reject instead of truncating: targets past the array bound cannot be
    // represented, and silently dropping them would change the PSO state.
    // This matches the stream path's rejection of NumRenderTargets > 8.
    if (desc.NumRenderTargets > static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)) {
        return E_INVALIDARG;
    }
    const UINT activeRts = desc.NumRenderTargets;
    ID3D12Device* desktop = self ? self->desktop.Get() : nullptr;
    for (UINT i = 0u; i < activeRts; ++i) {
        desc.RTVFormats[i] = TranslateScarlettPsoRtvFormat(desktop, desc.RTVFormats[i]);
    }
    for (UINT i = activeRts; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        desc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
    }
    desc.DSVFormat = TranslateScarlettPsoDsvFormat(desc.DSVFormat);
    return S_OK;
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

bool TryExtractDeserializedComputeDxbc(
    const void* desc,
    std::vector<unsigned char>& outDxbc) noexcept
{
    outDxbc.clear();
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
                if (std::memcmp(fullDxbc.data() + 24u, &totalSize, sizeof(totalSize)) != 0) {
                    continue;
                }
                if (pc_compat::InspectComputeShaderContainer(
                        {fullDxbc.data(), fullDxbc.size()}).hasValidDxbcHeader) {
                    outDxbc = std::move(fullDxbc);
                    return true;
                }
            }
        }
    } catch (...) {
        outDxbc.clear();
    }
    return false;
}

static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS) == 0x18u);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) == 0x19u);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) == 0x1Au);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) == 0x1Bu);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) == 0x1Cu);

// Both the descriptor and stream paths borrow host bytecode from this
// request. Keep it alive through every driver attempt, including OOM retry.
struct GraphicsStages {
    ComPtr<ID3D12RootSignature> hostRoot;
    std::shared_ptr<const std::vector<uint8_t>> hostRootBytes;
    struct Stage {
        native_shader::GraphicsStageBucket::Hit prepared;
        native_shader::HostCode code;
        size_t offset = SIZE_MAX;
        explicit operator bool() const noexcept { return bool(prepared); }

        HRESULT Resolve() noexcept {
            return !prepared || code ? S_OK : prepared->Resolve(code);
        }
        D3D12_SHADER_BYTECODE Bytecode() const noexcept {
            return {code->data(),code->size()};
        }
    };
    Stage vertex, pixel, amplification;
    native_shader::GraphicsSignature vertexIO, pixelIO, amplificationIO;
    std::shared_ptr<const translated_shader_cache::TranslatedGraphicsPlan> plan;
    UINT samples=1, sampleMask=UINT_MAX;
    bool mesh=false;
    UINT vsRows = UINT_MAX, psRows = UINT_MAX;
    bool desktop = false;
    // Set only when the MS stage itself took the native desktop passthrough
    // in Prepare. Mixed translated/desktop stage sets are rejected in
    // Prepare, and CreateHostPipeline re-checks all three conditions before
    // recording this provenance on the created binding.
    bool desktopMesh = false;
    translated_shader_cache::PrimitiveExpansion expansion{};
    std::shared_ptr<const translated_gfx::RectListGsBlob> rectangle;

    bool Translated() const noexcept { return vertex || pixel || amplification; }

    HRESULT ResolveCode() noexcept
    {
        for (Stage* stage : {&pixel,&vertex,&amplification}) {
            const HRESULT hr=stage->Resolve();
            if (FAILED(hr)) return hr;
        }
        return S_OK;
    }

    void SetDigests(translated_shader_cache::TranslatedGraphicsPlan& p) const noexcept
    {
        p.primarySha256=ComputeSha256Array(vertex.code->data(),vertex.code->size());
        if (pixel) p.psSha256=ComputeSha256Array(pixel.code->data(),pixel.code->size());
    }

    HRESULT LowerTopology(D3D12_PRIMITIVE_TOPOLOGY_TYPE& topology) noexcept
    {
        using translated_shader_cache::PrimitiveExpansion;
        const UINT raw = static_cast<UINT>(topology);
        if (raw >= D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT &&
            raw <= D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH) return S_OK;
        // GDKX gen9 PSO types differ from IA topology values (IA 19
        // means QUADLIST). Both paths need a translated recording plan.
        constexpr UINT rectType = 19u, quadType = 32u;
        if (raw != rectType && raw != quadType) return E_INVALIDARG;
        if (!vertex || mesh || amplification || desktop) return DXGI_ERROR_UNSUPPORTED;
        if (raw == rectType) {
            const HRESULT hr=ResolveCode();
            if (FAILED(hr)) return hr;
            const std::span<const uint8_t> ps = pixel ? std::span<const uint8_t>(*pixel.code) :
                                                      std::span<const uint8_t>{};
            rectangle = translated_gfx::AcquireGlobalRectListGsCache().GetOrSynthesize(*vertex.code, ps);
            if (!rectangle || !rectangle->Valid()) return DXGI_ERROR_UNSUPPORTED;
            expansion = PrimitiveExpansion::Rectangle;
        } else {
            expansion = PrimitiveExpansion::Quad;
        }
        topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        return S_OK;
    }

    HRESULT Prepare(UINT tag, D3D12_SHADER_BYTECODE& bc, size_t offset=SIZE_MAX) noexcept
    {
        if (!bc.BytecodeLength) return S_OK;
        if (!bc.pShaderBytecode) return E_INVALIDARG;
        // DXBC can contain desktop code, Scarlett machine code or an
        // unsupported console program. Only the first may pass unchanged.
        ComputeShaderInspection info{};
        try {
            info = InspectComputeShader(bc);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (info.disposition == ComputeTranslationDisposition::NativeDesktopPassthrough) {
            if (Translated()) return DXGI_ERROR_UNSUPPORTED;
            desktop = true;
            if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) desktopMesh = true;
            return S_OK;
        }
        const bool ms = tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
        const bool task = tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS;
        const bool producer = ms || tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS;
        if (desktop || info.format != ComputeBytecodeFormat::ScarlettNativeProgram ||
            (!producer && !task && tag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS)) return DXGI_ERROR_UNSUPPORTED;
        auto& host = task ? amplification : producer ? vertex : pixel;
        const auto stage = task ? native_shader::Stage::Amplification : ms ? native_shader::Stage::Mesh :
                           producer ? native_shader::Stage::Vertex : native_shader::Stage::Pixel;
        if (host) return DXGI_ERROR_UNSUPPORTED;
        host.prepared=native_shader::PrepareGraphics(bc,stage,producer ? pixelIO.flatRows : 0u);
        if (!host) return DXGI_ERROR_UNSUPPORTED;
        host.offset=offset;
        try {
            (task ? amplificationIO : producer ? vertexIO : pixelIO)=host.prepared->signature;
        } catch (...) { return E_OUTOFMEMORY; }
        if (!task) (producer ? vsRows : psRows)=host.prepared->rows;
        if (producer) mesh=ms;
        // Stream offsets remain valid across reallocations. The ordinary
        // desktop descriptor path must have compiled bytes on return.
        if (offset!=SIZE_MAX) return S_OK;
        const HRESULT hr=host.Resolve();
        if (FAILED(hr)) return hr;
        bc=host.Bytecode();
        return S_OK;
    }

    // An IA root can publish one range per class while both stages use
    // a wider physical table. Require the same complete dictionary and
    // an unchanged root-constant anchor. Never infer holes from PSV.
    struct PhysicalTable {
        using Catalog=scarlett_compute::RootSignatureCatalog;
        UINT slot=UINT_MAX;
        bool stageLocal=false;
        std::vector<Catalog::DescriptorRangeInfo> ranges;
        std::vector<UINT> origins;
    };
    bool HasPixelDeclarations() const noexcept
    {
        return pixel && std::any_of(pixelIO.registers.begin(),pixelIO.registers.end(),
            [](const auto& r){ return r.declarationOnly; });
    }

    PhysicalTable ProjectTable(const PhysicalTable::Catalog::Entry& root) const
    {
        const auto& dict=pixelIO.dictionary;
        // Projection requires a consumed IA table. A VA or a declaration
        // with no proven read cannot establish a physical descriptor span.
        if (mesh || !pixel || dict.keys.empty() || dict!=vertexIO.dictionary ||
            !(dict.flags&D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) ||
            HasPixelDeclarations()) return {};
        PhysicalTable table;
        if (root.params.size()==1 && root.AcceptsDescriptorTable(0) && root.params[0].ranges.size()==1) {
            // A shared IA root may expose just the CBV run. Both stages
            // must independently prove the same widened table, including
            // the full sampler records, even when the VS uses no resources.
            if (dict.keys.size()<2 || dict.samplerRecords.empty() || pixelIO.staticSamplers.empty() ||
                !vertexIO.staticSamplers.empty()) return {};
            const auto& original=root.params[0].ranges.front();
            if (original.rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_CBV || original.numDescriptors!=1) return {};
            table.stageLocal=true;
        }
        UINT anchorCount=0, next=0;
        for (const auto& key:dict.keys) {
            if (key.rootSrv || key.slot>=root.params.size()) return {};
            const auto& p=root.params[key.slot];
            if (key.constants) {
                if (p.type!=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ||
                    p.shaderRegister!=key.reg || p.registerSpace!=key.space ||
                    p.num32BitValues!=key.constants) return {};
                ++anchorCount;
                continue;
            }
            if (table.slot==UINT_MAX) table.slot=key.slot;
            if (key.slot!=table.slot || !root.AcceptsDescriptorTable(key.slot) ||
                (key.type!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV && key.type!=D3D12_DESCRIPTOR_RANGE_TYPE_CBV))
                return {};
            if (table.ranges.empty() || table.ranges.back().rangeType!=key.type) ++next;
            const UINT origin=table.stageLocal ? 0u : next-1;
            if (origin>=p.ranges.size()) return {};
            const auto& from=p.ranges[origin];
            const auto offset=from.offsetInDescriptorsFromTableStart;
            if (from.numDescriptors!=1 || (!table.stageLocal && from.rangeType!=key.type) ||
                from.registerSpace!=key.space ||
                (offset!=D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND && offset!=origin)) return {};
            table.origins.push_back(origin);
            table.ranges.push_back({key.type,1,key.reg,key.space,UINT(table.ranges.size())});
        }
        if (next!=2 || anchorCount+1!=root.params.size()) return {};
        if (!table.stageLocal && (!anchorCount || next!=root.params[table.slot].ranges.size())) return {};
        if (!table.stageLocal && table.ranges.size()==next) {
            // A non-expanded table can retain the texture name while
            // relocating its single CBV. Require a second, independently
            // consumed anchor in the root constants. The two stages must
            // agree on the full dictionary, including both user SGPRs.
            const auto& declared=root.params[table.slot].ranges;
            if (table.ranges[0].rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
                table.ranges[1].rangeType!=D3D12_DESCRIPTOR_RANGE_TYPE_CBV ||
                table.ranges[0].baseShaderRegister!=declared[0].baseShaderRegister ||
                table.ranges[1].baseShaderRegister==declared[1].baseShaderRegister ||
                anchorCount!=1 || !dict.samplerRecords.empty() ||
                (vertexIO.layout.constants.empty() && pixelIO.layout.constants.empty()) ||
                vertexIO.layout.views.empty() || pixelIO.layout.views.empty()) return {};
        }
        // Do not expand past the consumed span. Every physical descriptor
        // must also pass live validation during direct and indirect draws.
        for (const auto& range:table.ranges) {
            const auto consumed=[&](const auto& io) {
                return std::any_of(io.layout.views.begin(),io.layout.views.end(),[&](const auto& v) {
                    return v.table==table.slot && v.ordinal==range.offsetInDescriptorsFromTableStart;
                });
            };
            if (!consumed(vertexIO) && !consumed(pixelIO)) return {};
        }
        return table;
    }

    // A root SRV is just a VA. Preserve the original parameters, ranges,
    // flags and samplers, then append lengths only for dynamically indexed
    // roots. Never let an application CBV alias these host-only constants.
    bool ExtendRoot(ScarlettDevice* device, const PhysicalTable& table,
                    std::vector<translated_shader_cache::NativeRootSrv>& roots,
                    translated_shader_cache::TranslatedGraphicsPlan& graphics)
    {
        const bool direct=translated_shader_cache::UsesDirectResourceHeap(graphics.featureMask);
        if ((vertexIO.meshExportFaults && !mesh) || (vertexIO.vertexFaults && mesh)) return false;
        const bool dynamicSampler=pixelIO.dynamicSampler;
        const bool producerFault=vertexIO.meshExportFaults || vertexIO.vertexFaults;
        const bool fault=producerFault || dynamicSampler;
        const bool extendRoot=direct || fault || !table.ranges.empty() ||
            std::any_of(roots.begin(),roots.end(),[](auto& r){return r.variableAddress;});
        const bool pixelDeclarations=HasPixelDeclarations();
        if (!extendRoot && !pixelDeclarations && vertexIO.staticSamplers.empty() && pixelIO.staticSamplers.empty())
            return true;
        const auto& rt=Runtime();
        ComPtr<ID3D12VersionedRootSignatureDeserializer> decoder;
        if (!hostRootBytes || !rt.createVersionedRootSignatureDeserializer || !rt.serializeRootSignature ||
            FAILED(rt.createVersionedRootSignatureDeserializer(hostRootBytes->data(),hostRootBytes->size(),
                                                               IID_PPV_ARGS(&decoder)))) return false;
        auto desc=*decoder->GetUnconvertedRootSignatureDesc();
        const auto extend=[&](auto& original) {
            if (pixelDeclarations && (pixelIO.dictionary.keys.empty() ||
                UINT(original.Flags)!=pixelIO.dictionary.flags || !table.ranges.empty())) return false;
            using Sampler=std::remove_cvref_t<decltype(original.pStaticSamplers[0])>;
            std::vector<Sampler> samplers;
            if (table.stageLocal && !original.NumStaticSamplers) {
                // ResolveCompactSamplers verified the entire PRIV suffix
                // against FSSM, including unused ordinals. Emit only states
                // actually selected by a reflected pixel instruction.
                for (const auto& use:pixelIO.staticSamplers) {
                    if (use.inlineState || !use.referenced) return false;
                    const auto& s=use.spec;
                    Sampler sampler{};
                    sampler.Filter=D3D12_FILTER(s.filter);
                    sampler.AddressU=D3D12_TEXTURE_ADDRESS_MODE(s.address[0]);
                    sampler.AddressV=D3D12_TEXTURE_ADDRESS_MODE(s.address[1]);
                    sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE(s.address[2]);
                    sampler.MipLODBias=s.mipLodBias;
                    sampler.MaxAnisotropy=s.maxAnisotropy;
                    sampler.ComparisonFunc=D3D12_COMPARISON_FUNC(s.comparison);
                    sampler.BorderColor=D3D12_STATIC_BORDER_COLOR(s.border);
                    sampler.MinLOD=s.minLod;
                    sampler.MaxLOD=s.maxLod;
                    sampler.ShaderRegister=use.reg;
                    sampler.RegisterSpace=use.space;
                    sampler.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
                    samplers.push_back(sampler);
                }
                original.NumStaticSamplers=UINT(samplers.size());
                original.pStaticSamplers=samplers.data();
            }
            // PRIV describes the compiled stage. The same bytecode can be
            // paired with a different guest root on a later PSO request.
            const auto matches=[&](const auto& bindings,D3D12_SHADER_VISIBILITY visibility) {
                for (const auto& use:bindings) {
                    // A complete graphics dictionary can contain unconsumed
                    // static declarations. Verify them against the actual
                    // creation root too, including every sampler field.
                    if (use.inlineState || (!use.referenced && visibility!=D3D12_SHADER_VISIBILITY_MESH &&
                        !(visibility==D3D12_SHADER_VISIBILITY_PIXEL && pixelDeclarations)))
                        return false;
                    const auto& spec=use.spec;
                    bool found=false;
                    for (UINT i=0;i<original.NumStaticSamplers;++i) {
                        const auto& s=original.pStaticSamplers[i];
                        if (s.ShaderRegister!=use.reg || s.RegisterSpace!=use.space ||
                            (s.ShaderVisibility!=D3D12_SHADER_VISIBILITY_ALL &&
                             s.ShaderVisibility!=visibility)) continue;
                        if constexpr (requires { s.Flags; }) if (s.Flags!=0) return false;
                        if (found || UINT(s.Filter)!=spec.filter || UINT(s.AddressU)!=spec.address[0] ||
                            UINT(s.AddressV)!=spec.address[1] || UINT(s.AddressW)!=spec.address[2] ||
                            s.MipLODBias!=spec.mipLodBias || s.MaxAnisotropy!=spec.maxAnisotropy ||
                            UINT(s.BorderColor)!=spec.border || s.MinLOD!=spec.minLod || s.MaxLOD!=spec.maxLod ||
                            ((!use.referenced || (spec.filter&0x180u)==0x80u) &&
                             UINT(s.ComparisonFunc)!=spec.comparison)) return false;
                        found=true;
                    }
                    if (!found) return false;
                }
                return true;
            };
            if (!matches(vertexIO.staticSamplers,mesh ? D3D12_SHADER_VISIBILITY_MESH :
                         D3D12_SHADER_VISIBILITY_VERTEX) ||
                !matches(pixelIO.staticSamplers,D3D12_SHADER_VISIBILITY_PIXEL)) return false;
            if (!extendRoot) return true;
            using Param=std::remove_cvref_t<decltype(original.pParameters[0])>;
            std::vector<Param> params;
            if (original.NumParameters) {
                if (!original.pParameters) return false;
                params.assign(original.pParameters,original.pParameters+original.NumParameters);
            }
            using Range=std::remove_cvref_t<decltype(params[0].DescriptorTable.pDescriptorRanges[0])>;
            std::vector<Range> physical;
            if (!table.ranges.empty()) {
                if (UINT(original.Flags)!=vertexIO.dictionary.flags || table.slot>=params.size()) return false;
                auto& target=params[table.slot].DescriptorTable;
                for (size_t i=0;i<table.ranges.size();++i) {
                    if (table.origins[i]>=target.NumDescriptorRanges) return false;
                    // Preserve per-class volatility, visibility and root slot.
                    auto range=target.pDescriptorRanges[table.origins[i]];
                    range.RangeType=table.ranges[i].rangeType;
                    range.BaseShaderRegister=table.ranges[i].baseShaderRegister;
                    range.OffsetInDescriptorsFromTableStart=UINT(i);
                    physical.push_back(range);
                }
                target={UINT(physical.size()),physical.data()};
            }
            UINT64 cost=0;
            constexpr UINT space=translated_shader_cache::kNativeRootBoundSpace;
            constexpr UINT metadata=translated_shader_cache::kSlotStridesRegister;
            constexpr UINT classes=translated_shader_cache::kSamplerClassesSrv;
            if (dynamicSampler && !(original.Flags&D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED))
                return false;
            if (direct && !(original.Flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED))
                return false;
            for (const auto& p:params) {
                const auto type=p.ParameterType;
                // Test the entire range, including unbounded guest tables.
                const auto overlaps=[&](D3D12_ROOT_PARAMETER_TYPE rootType,
                                        D3D12_DESCRIPTOR_RANGE_TYPE rangeType,UINT reg) {
                    if (type==rootType) return p.Descriptor.RegisterSpace==space &&
                                               p.Descriptor.ShaderRegister==reg;
                    if (type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) return false;
                    for (UINT i=0;i<p.DescriptorTable.NumDescriptorRanges;++i) {
                        const auto& r=p.DescriptorTable.pDescriptorRanges[i];
                        if (r.RangeType==rangeType && r.RegisterSpace==space && reg>=r.BaseShaderRegister &&
                            reg-r.BaseShaderRegister<r.NumDescriptors) return true;
                    }
                    return false;
                };
                if ((direct && overlaps(D3D12_ROOT_PARAMETER_TYPE_SRV,D3D12_DESCRIPTOR_RANGE_TYPE_SRV,metadata)) ||
                    (dynamicSampler && overlaps(D3D12_ROOT_PARAMETER_TYPE_SRV,D3D12_DESCRIPTOR_RANGE_TYPE_SRV,classes)) ||
                    (fault && overlaps(D3D12_ROOT_PARAMETER_TYPE_UAV,D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
                                       translated_shader_cache::kRegisterFaultUav))) return false;
                cost+=type==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ? 1u :
                      type==D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? p.Constants.Num32BitValues : 2u;
                for (const auto& srv:roots) if (srv.variableAddress) {
                    if (type==D3D12_ROOT_PARAMETER_TYPE_CBV && p.Descriptor.RegisterSpace==space &&
                        p.Descriptor.ShaderRegister==srv.slot) return false;
                    if (type==D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && p.Constants.RegisterSpace==space &&
                        p.Constants.ShaderRegister==srv.slot) return false;
                    if (type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
                    for (UINT i=0;i<p.DescriptorTable.NumDescriptorRanges;++i) {
                        const auto& r=p.DescriptorTable.pDescriptorRanges[i];
                        if (r.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_CBV && r.RegisterSpace==space &&
                            srv.slot>=r.BaseShaderRegister && srv.slot-r.BaseShaderRegister<r.NumDescriptors)
                            return false;
                    }
                }
            }
            for (auto& srv:roots) if (srv.variableAddress) {
                if (++cost>64) return false;
                srv.boundParameter=static_cast<UINT>(params.size());
                Param param{};
                param.ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                param.Constants={srv.slot,space,1};
                params.push_back(param);
            }
            if (direct) {
                if (cost>62) return false;
                cost+=2;
                graphics.strides.slotStridesParamIndex=static_cast<UINT>(params.size());
                Param param{};
                param.ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
                param.Descriptor.ShaderRegister=metadata;
                param.Descriptor.RegisterSpace=space;
                params.push_back(param);
            }
            if (dynamicSampler) {
                if (cost>62) return false;
                cost+=2;
                graphics.samplerClassesParam=static_cast<UINT>(params.size());
                Param param{};
                param.ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
                param.Descriptor.ShaderRegister=classes;
                param.Descriptor.RegisterSpace=space;
                param.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
                params.push_back(param);
            }
            if (fault) {
                if (cost>62) return false;
                graphics.shaderFaultParam=static_cast<UINT>(params.size());
                Param param{};
                param.ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;
                param.Descriptor.ShaderRegister=translated_shader_cache::kRegisterFaultUav;
                param.Descriptor.RegisterSpace=space;
                param.ShaderVisibility=dynamicSampler ? (producerFault ?
                    D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_PIXEL) :
                    (mesh ? D3D12_SHADER_VISIBILITY_MESH : D3D12_SHADER_VISIBILITY_VERTEX);
                params.push_back(param);
            }
            original.NumParameters=static_cast<UINT>(params.size());
            original.pParameters=params.data();
            // Retain the exact extended root through stream lookup and creation.
            const HRESULT internHr = translated_shader_cache::InternTranslatedRootSignature(
                device->desktop.Get(), desc, hostRoot, hostRootBytes);
            return SUCCEEDED(internHr) && hostRoot != nullptr;
        };
        switch (desc.Version) {
        case D3D_ROOT_SIGNATURE_VERSION_1_0: return extend(desc.Desc_1_0);
        case D3D_ROOT_SIGNATURE_VERSION_1_1: return extend(desc.Desc_1_1);
        case D3D_ROOT_SIGNATURE_VERSION_1_2: return extend(desc.Desc_1_2);
        default: return false;
        }
    }

    // The C++ frontend uses the application's root signature. Publish
    // physical tables and original registers together so direct and
    // indirect recording can resolve them through the same lease path.
    bool Plan(ScarlettDevice* device, ID3D12RootSignature* root, D3D12_INPUT_LAYOUT_DESC inputs,
              UINT count, const DXGI_FORMAT* targets, DXGI_FORMAT depth, const D3D12_BLEND_DESC& blend,
              const D3D12_DEPTH_STENCIL_DESC& ds) noexcept
    try {
        namespace cache=translated_shader_cache;
        if (!Linked(root,inputs.NumElements,count,targets,depth,blend,ds)) return false;
        if (!Translated()) return true;
        if (!samples || inputs.NumElements>D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT ||
            (inputs.NumElements && !inputs.pInputElementDescs)) return false;
        auto p=std::make_shared<cache::TranslatedGraphicsPlan>();
        auto layout=std::make_shared<cache::NativeGraphicsLayout>();
        layout->expansion=expansion;
        const auto entry=device->rootSignatureCatalog ? device->rootSignatureCatalog->Find(root) : nullptr;
        const auto physical=entry ? ProjectTable(*entry) : PhysicalTable{};
        p->hasMs=mesh;
        p->hasPs=bool(pixel);
        p->numRenderTargets=count;
        p->sampleCount=samples;
        p->sampleMask=sampleMask;
        p->dsvFormat=depth;
        std::copy_n(targets,count,p->rtvFormats.begin());
        for (UINT i=0;i<inputs.NumElements;++i) {
            const auto& v=inputs.pInputElementDescs[i];
            if (v.InputSlot>=D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) return false;
            p->inputElements.push_back({v.InputSlot,v.AlignedByteOffset,v.Format,v.InputSlotClass});
        }
        bool hasTableUav=false, needsAtomic64=false;
        const auto include=[&](const auto& io, cache::TranslatedStagePlan& stage, cache::Stage kind) {
            stage.stage=kind;
            const auto& src=io.layout;
            const auto visible=[&](UINT slot) {
                // The same register and space may occur in disjoint stage tables.
                const auto vis=entry->params[slot].visibility;
                return vis==D3D12_SHADER_VISIBILITY_ALL ||
                       (kind==cache::Stage::Vertex && vis==D3D12_SHADER_VISIBILITY_VERTEX) ||
                       (kind==cache::Stage::Pixel && vis==D3D12_SHADER_VISIBILITY_PIXEL) ||
                       (kind==cache::Stage::Mesh && vis==D3D12_SHADER_VISIBILITY_MESH);
            };
            if (src.views.size()!=io.registers.size()) return false;
            for (size_t i=0;i<src.views.size();++i) {
                const auto& v=src.views[i];
                const auto [reg,space,declaredType,declarationOnly]=io.registers[i];
                if (!binding_detail::ValidNativeAtomicView(v)) return false;
                needsAtomic64|=v.atomic64;
                if (v.kind==cache::NativeView::Kind::RootSrv) {
                    // A root VA has no heap ordinal. Merge only after checking
                    // register identity and visibility for each consuming stage.
                    if (declarationOnly || declaredType!=D3D12_DESCRIPTOR_RANGE_TYPE_SRV ||
                        !entry || !entry->AcceptsRootSrv(v.table) || !visible(v.table) ||
                        v.ordinal || v.stride!=1 || (!v.bytes && !v.variableAddress)) return false;
                    const auto& param=entry->params[v.table];
                    if (param.shaderRegister!=reg || param.registerSpace!=space) return false;
                    auto& roots=layout->rootSrvs;
                    auto it=std::find_if(roots.begin(),roots.end(),[&](auto& r){return r.slot==v.table;});
                    if (it==roots.end()) {
                        roots.push_back({v.table,reg,space,v.bytes,v.variableAddress});
                        p->rootDescriptors.push_back({v.table,v.table,D3D12_ROOT_PARAMETER_TYPE_SRV,false});
                    } else {
                        it->bytes=(std::max)(it->bytes,v.bytes);
                        it->variableAddress|=v.variableAddress;
                    }
                    continue;
                }
                if (!entry || !entry->AcceptsDescriptorTable(v.table) || !visible(v.table)) return false;
                // Original graphics roots have no compute-only view selector.
                // Every physical ordinal must match its single declared type.
                // Unused DWORD bindings never specialize to typed or raw.
                // Check only the SRV class here and publish no live view.
                using Kind=cache::NativeView::Kind;
                const auto [type,access]=binding_detail::ClassifyNativeTableView(
                    declarationOnly && v.kind==Kind::DwordSrv ? Kind::UintSrv : v.kind);
                if (!access || v.alternateUav || type!=declaredType) return false;
                const bool cbv=type==D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
                hasTableUav|=type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                UINT64 end=0;
                bool found=false;
                const auto& ranges=v.table==physical.slot ? physical.ranges : entry->params[v.table].ranges;
                for (const auto& range:ranges) {
                    const auto offset=range.offsetInDescriptorsFromTableStart;
                    const UINT64 start=offset==D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND ? end : offset;
                    end=start+range.numDescriptors;
                    if (v.ordinal<start || v.ordinal>=end) continue;
                    if (found || range.rangeType!=type || range.registerSpace!=space ||
                        range.baseShaderRegister+UINT64{v.ordinal}-start!=reg) return false;
                    found=true;
                }
                if (!found) return false;
                // Keep the original slot, visibility, range and register
                // checks above even for a binding proven absent from SMEM.
                if (declarationOnly) {
                    const bool srv=type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                    if (!(kind==cache::Stage::Mesh && srv) &&
                        !(kind==cache::Stage::Pixel && (srv || cbv) && !io.dictionary.keys.empty())) return false;
                    continue;
                }
                layout->views.push_back(v);
                auto& spans=stage.tableSpans;
                auto it=std::find_if(spans.begin(),spans.end(),[&](auto& span){return span.slot==v.table;});
                if (it==spans.end()) {
                    spans.push_back({v.table,false,0,kShaderTableAccessClassified});
                    it=spans.end()-1;
                }
                it->hasCbv|=cbv;
                it->descriptors=(std::max)(it->descriptors,UINT(v.ordinal)+1);
                it->accessFlags|=access;
                auto& tables=p->rootDescriptors;
                if (std::none_of(tables.begin(),tables.end(),[&](auto& t){return t.titleSlot==v.table;}))
                    tables.push_back({v.table,v.table,D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,true});
            }
            for (const auto& block:src.constants) {
                if (!entry || !entry->Accepts32BitConstants(block.slot,block.count,0) ||
                    !visible(block.slot)) return false;
                const auto& param=entry->params[block.slot];
                if (param.num32BitValues!=block.count || param.shaderRegister!=block.reg ||
                    param.registerSpace!=block.space) return false;
                if (std::none_of(layout->constants.begin(),layout->constants.end(),
                    [&](auto& b){return b.slot==block.slot;})) layout->constants.push_back(block);
            }
            layout->samplers.insert(layout->samplers.end(),src.samplers.begin(),src.samplers.end());
            if (io.directBufferRead || io.directTextureRead)
                stage.featureMask|=cache::kFeatSlotStrides | cache::kFeatDirectHeap |
                    cache::kFeatPreciseDirectHeapClass | cache::kFeatDirectResourceHeapRead;
            if (io.directBufferRead) stage.featureMask|=cache::kFeatDirectResourceHeapBufferRead;
            if (io.directTextureRead) stage.featureMask|=cache::kFeatDirectResourceHeapTextureRead;
            if (!src.samplers.empty() || io.dynamicSampler) stage.featureMask|=cache::kFeatDirectHeap|
                cache::kFeatDirectSamplerHeap|cache::kFeatPreciseDirectHeapClass;
            p->featureMask|=stage.featureMask;
            return true;
        };
        if (!include(vertexIO,mesh ? p->ms : p->vs,mesh ? cache::Stage::Mesh : cache::Stage::Vertex) ||
            (pixel && !include(pixelIO,p->ps,cache::Stage::Pixel))) return false;
        // These views are root-table registers, not ResourceDescriptorHeap
        // lookups. Only heap-indexed atomics additionally require OPTIONS11.
        if (needsAtomic64 && !native_shader::SupportsTypedAtomic64(device->desktop.Get(),false)) return false;
        if (pixel && pixelIO.pixelProfile==native_shader::PixelProfile::HelperWaves &&
            !native_shader::SupportsPixelHelperWaves(device->desktop.Get())) return false;
        if (hasTableUav) {
            if (FAILED(ResolveCode())) return false;
            // Classify both stages from the validated host programs. A read-only
            // UAV declaration does not prove a write, and an unparsed companion
            // stage would make every writer opaque to the alias tracker.
            const auto inspect=[](auto& stage,const auto& code) {
                return cache::ParseShaderPsv0Counts(*code,stage.psv0) &&
                       stage.psv0.dxilOpsParsed && !stage.psv0.dxilOpsInvalid;
            };
            if (!inspect(mesh ? p->ms : p->vs,vertex.code) || (pixel && !inspect(p->ps,pixel.code))) return false;
        }
        if (vertex.code) SetDigests(*p);
        // Keep exactly the generation whose parameters were validated.
        // Extending the root replaces this alias with the host serialization.
        if (entry && !entry->bytes.empty()) hostRootBytes={entry,&entry->bytes};
        if (!ExtendRoot(device,physical,layout->rootSrvs,*p)) return false;
        p->nativeLayout=std::move(layout);
        plan=std::move(p);
        return true;
    } catch (...) {
        return false;
    }

    bool Linked(ID3D12RootSignature* root, UINT inputs, UINT count,
                const DXGI_FORMAT* targets, DXGI_FORMAT depth, const D3D12_BLEND_DESC& blend,
                const D3D12_DEPTH_STENCIL_DESC& ds) const noexcept
    {
        if (!Translated()) return true;
        // A fetch maps ISG1 semantics to desktop IA inputs. The driver
        // checks their formats and names against the original input layout.
        // The current task frontend exposes a group payload only. Its ABI
        // must match the mesh stage regardless of stream subobject order.
        if (amplification && (!mesh || !amplificationIO.payloadBytes || !amplificationIO.layout.views.empty() ||
            !amplificationIO.layout.samplers.empty() || !amplificationIO.layout.constants.empty())) return false;
        if (vertexIO.payloadBytes!=amplificationIO.payloadBytes) return false;
        if (!vertex || !root || inputs < vertexIO.inputElements || (!vertexIO.inputElements && inputs))
            return false;
        if (psRows!=UINT_MAX) {
            // DXC assigns registers in declaration order. An unconsumed
            // suffix (including a clip distance) cannot move any PS input.
            // A hole or an extra row before the last input can, so compare
            // the complete prefix, including its unused row positions.
            if (!psRows || vsRows==UINT_MAX) return false;
            if (pixelIO.clipRows && vertexIO.compactClip!=pixelIO.compactClip) return false;
            const UINT changed=(vsRows^psRows) | (vertexIO.halfRows^pixelIO.halfRows) |
                               (vertexIO.clipRows^pixelIO.clipRows) | (vertexIO.cullRows^pixelIO.cullRows);
            UINT remaining=psRows;
            for (UINT row=0;remaining;++row,remaining>>=1)
                if ((changed&(1u<<row)) || vertexIO.varyingMasks[row]!=pixelIO.varyingMasks[row])
                    return false;
        }
        if (count > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
            (pixelIO.writesDepth && depth == DXGI_FORMAT_UNKNOWN)) return false;
        // Dual-source blending consumes SV_Target1 as a factor for RT0.
        // The PS keeps both outputs and the binding plan still describes
        // exactly one attachment. Inactive blend fields cannot justify a
        // second export or change the linkage of an ordinary MRT shader.
        const auto usesSecond=[](D3D12_BLEND factor) {
            return factor==D3D12_BLEND_SRC1_COLOR || factor==D3D12_BLEND_INV_SRC1_COLOR ||
                   factor==D3D12_BLEND_SRC1_ALPHA || factor==D3D12_BLEND_INV_SRC1_ALPHA;
        };
        const auto& rt=blend.RenderTarget[0];
        if (rt.BlendEnable && (usesSecond(rt.SrcBlend) || usesSecond(rt.DestBlend) ||
                               usesSecond(rt.SrcBlendAlpha) || usesSecond(rt.DestBlendAlpha))) {
            return pixel && count==1 && !rt.LogicOpEnable && pixelIO.colorTargets==3 &&
                   !pixelIO.uintTargets && !pixelIO.intTargets && AcceptsTarget(targets[0],false,false);
        }
        // Depth/stencil passes can keep fully masked RTVs with no PS, or
        // reuse a color-exporting PS with no RTVs. Keep the actual PS (kill,
        // depth exports and UAV effects), DSV and all declared attachments.
        // Never infer a missing MRT from this rule on a normal color pass.
        if ((!pixel && count) || (pixel && !count && pixelIO.colorTargets)) {
            if (!IsDepthStencilDxgiFormat(depth) || (!ds.DepthEnable && !ds.StencilEnable) ||
                blend.AlphaToCoverageEnable) return false;
            if (ds.StencilEnable && depth!=DXGI_FORMAT_D24_UNORM_S8_UINT &&
                depth!=DXGI_FORMAT_D32_FLOAT_S8X24_UINT) return false;
            for (UINT i=0;i<D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;++i) {
                if (i>=count && !(pixelIO.colorTargets & (1u<<i))) continue;
                const auto& slot=blend.RenderTarget[blend.IndependentBlendEnable ? i : 0];
                if (slot.RenderTargetWriteMask || slot.BlendEnable || slot.LogicOpEnable) return false;
            }
            return true;
        }
        if (!pixel) return depth != DXGI_FORMAT_UNKNOWN;
        if (pixelIO.colorTargets >> count) return false;
        for (UINT i=0; i<count; ++i) {
            const UINT bit=1u<<i;
            if (!(pixelIO.colorTargets & bit)) continue;
            if (!AcceptsTarget(targets[i], (pixelIO.uintTargets & bit)!=0, (pixelIO.intTargets & bit)!=0))
                return false;
        }
        return true;
    }

    static bool AcceptsTarget(DXGI_FORMAT format, bool unsignedOutput, bool signedOutput) noexcept
    {
        switch (format) {
        case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT:
            return unsignedOutput;
        case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
            return signedOutput;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_B5G6R5_UNORM:
        // Translation keeps these optional packed formats only when the
        // adapter supports RTV use; otherwise it supplies a UNORM stand-in.
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_A8_UNORM:
            return !unsignedOutput && !signedOutput;
        default: return false;
        }
    }
};

struct TranslatedScarlettSubobjectStream {
    std::vector<uint8_t> desktopBytes;
    GraphicsStages stages;
    ID3D12RootSignature* rootSignature = nullptr;
    uint8_t renderFlags = 0u;
    bool hasComputeShader = false;
    bool hasAnyShader = false;
    bool borrowsLayout = false;

    HRESULT ResolveStages() noexcept
    try {
        if (!stages.Translated()) return S_OK;
        const HRESULT hr=stages.ResolveCode();
        if (FAILED(hr)) return hr;
        for (auto* stage : {&stages.vertex,&stages.pixel,&stages.amplification}) {
            if (!*stage) continue;
            const auto code=stage->Bytecode();
            if (stage->offset>desktopBytes.size() || desktopBytes.size()-stage->offset<sizeof(code))
                return E_INVALIDARG;
            std::memcpy(desktopBytes.data()+stage->offset,&code,sizeof(code));
        }
        // The plan visible at bind time is immutable. Only the overlay
        // consumed by a draw owns the validated DXIL identities.
        auto plan=std::make_shared<translated_shader_cache::TranslatedGraphicsPlan>(*stages.plan);
        stages.SetDigests(*plan);
        stages.plan=std::move(plan);
        return S_OK;
    } catch (...) { return E_OUTOFMEMORY; }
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

HRESULT TranslateScarlettPipelineStateStream(
    ScarlettDevice* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    TranslatedScarlettSubobjectStream& out) noexcept
{
    out = {};
    // GDKX 261000 gen9/d3dx12_xs.h defaults (DepthEnable=TRUE, BackFace/FrontFace KEEP/ALWAYS).
    constexpr D3D12_DEPTH_STENCILOP_DESC kDefaultStencilOp{
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    D3D12_BLEND_DESC blend{};
    D3D12_RT_FORMAT_ARRAY rts{};
    D3D12_INPUT_LAYOUT_DESC inputs{};
    D3D12_CACHED_PIPELINE_STATE cache{};
    bool hasCache = false;
    bool hasBlend = false;
    D3D12_RASTERIZER_DESC rasterizer{
        D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE,
        D3D12_DEFAULT_DEPTH_BIAS, D3D12_DEFAULT_DEPTH_BIAS_CLAMP, D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS,
        TRUE, FALSE, FALSE, 0u, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
    D3D12_DEPTH_STENCIL_DESC depthStencilDesc{
        TRUE, D3D12_DEPTH_WRITE_MASK_ALL, D3D12_COMPARISON_FUNC_LESS, FALSE,
        D3D12_DEFAULT_STENCIL_READ_MASK, D3D12_DEFAULT_STENCIL_WRITE_MASK,
        kDefaultStencilOp, kDefaultStencilOp};
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    pc_compat::translated_gfx::GraphicsDepthStencilState depthStencil;
    constexpr SIZE_T kMaxStreamBytes = 64u * 1024u;
    if (!stream.pPipelineStateSubobjectStream || stream.SizeInBytes < sizeof(UINT) ||
        stream.SizeInBytes > kMaxStreamBytes) {
        return E_INVALIDARG;
    }
    std::vector<uint8_t> srcBytes;
    try {
        srcBytes.resize(stream.SizeInBytes);
        out.desktopBytes.reserve(stream.SizeInBytes);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            srcBytes.data(), stream.pPipelineStateSubobjectStream, stream.SizeInBytes)) {
        return E_INVALIDARG;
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
        auto& dst = rasterizer;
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
    size_t rootOffset=SIZE_MAX;
    size_t cullOffset=SIZE_MAX;
    size_t topologyOffset=SIZE_MAX, gsOffset=SIZE_MAX;
    size_t producerOffset=SIZE_MAX;
    UINT producerTag=0;
    uint64_t seenSubobjects=0;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology{};
    bool hasDepthStencilSubobject = false;
    bool hasDsOptions = false;
    ScarlettDepthStencilOptionsDesc dsOptions{};
    device_detail::DeviceFastState* fast = device_detail::GetOrCreateDeviceFastState(self);
    while (offset < srcBytes.size()) {
        if (offset + sizeof(UINT) > srcBytes.size()) return E_INVALIDARG;
        UINT rawTag = UINT_MAX;
        std::memcpy(&rawTag, srcBytes.data() + offset, sizeof(rawTag));

        SubobjectLayout layout{};
        if (!resolveLayout(rawTag, layout)) return E_INVALIDARG;
        const size_t payloadAlign = layout.align;
        const size_t payloadSize = layout.size;
        const UINT desktopTag = layout.desktopTag;
        const size_t payloadOff = offset + alignUp(sizeof(UINT), payloadAlign);
        if (payloadOff + payloadSize > srcBytes.size()) return E_INVALIDARG;
        const uint8_t* const payloadPtr = srcBytes.data() + payloadOff;
        const size_t nextOff = offset + alignUp(alignUp(sizeof(UINT), payloadAlign) + payloadSize, sizeof(void*));
        if (nextOff > srcBytes.size() && payloadOff + payloadSize != srcBytes.size()) return E_INVALIDARG;

        if (!layout.skip) {
            // A duplicate is invalid even when one shader is empty. A
            // queued stream must reject it before handing out a proxy.
            if (desktopTag>=64 || (seenSubobjects&(1ull<<desktopTag))) return E_INVALIDARG;
            seenSubobjects|=1ull<<desktopTag;
            if (rawTag==D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT ||
                rawTag==D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING) out.borrowsLayout=true;
            if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                rootOffset=out.desktopBytes.size()+alignUp(sizeof(UINT),payloadAlign);
                std::memcpy(&out.rootSignature, payloadPtr, sizeof(out.rootSignature));
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
                topologyOffset=out.desktopBytes.size()+alignUp(sizeof(UINT),payloadAlign);
                std::memcpy(&topology,payloadPtr,sizeof(topology));
                if (!appendDesktop(desktopTag,payloadPtr,payloadSize,payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS ||
                       rawTag == 0x17u || rawTag == 0x18u) {
                D3D12_SHADER_BYTECODE bc{};
                std::memcpy(&bc, payloadPtr, sizeof(bc));
                // Retain the original subobject order for ordinary streams.
                // A zero-length GS placeholder can be filled after VS and PS
                // have both been translated. A real guest GS fails Prepare.
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) {
                    gsOffset=out.desktopBytes.size()+alignUp(sizeof(UINT),payloadAlign);
                }
                if (bc.BytecodeLength > 0u) {
                    // A PS can follow its producer in the guest stream.
                    // Defer the producer until its interpolation contract
                    // is known. Store an offset across vector reallocations.
                    if (desktopTag==D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS ||
                        desktopTag==D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) {
                        if (producerOffset!=SIZE_MAX) return E_INVALIDARG;
                        producerOffset=out.desktopBytes.size()+alignUp(sizeof(UINT),payloadAlign);
                        producerTag=desktopTag;
                    } else {
                        const HRESULT prepareHr = out.stages.Prepare(desktopTag, bc,
                            out.desktopBytes.size()+alignUp(sizeof(UINT),payloadAlign));
                        if (FAILED(prepareHr)) return prepareHr;
                    }
                    out.hasAnyShader = true;
                    if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) {
                        out.hasComputeShader = true;
                    }
                }
                if (!appendDesktop(desktopTag, &bc, sizeof(bc), payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
                std::memcpy(&inputs, payloadPtr, sizeof(inputs));
                if (inputs.pInputElementDescs) out.borrowsLayout=true;
                if (!appendDesktop(desktopTag, &inputs, sizeof(inputs), payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK) {
                auto& field=rawTag==D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC ?
                    out.stages.samples : out.stages.sampleMask;
                std::memcpy(&field,payloadPtr,sizeof(field));
                if (!appendDesktop(desktopTag,payloadPtr,payloadSize,payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) {
                hasCache = true;
                std::memcpy(&cache, payloadPtr, sizeof(cache));
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER ||
                       rawTag == 0x65u || rawTag == 0x66u) {
                // Retain the original rasterizer version, including float
                // bias and line mode. Only culling changes for rectangles.
                static_assert(offsetof(D3D12_RASTERIZER_DESC,CullMode) == offsetof(D3D12_RASTERIZER_DESC1,CullMode) &&
                              offsetof(D3D12_RASTERIZER_DESC,CullMode) == offsetof(D3D12_RASTERIZER_DESC2,CullMode));
                if (cullOffset!=SIZE_MAX) return E_INVALIDARG;
                cullOffset=out.desktopBytes.size()+alignUp(sizeof(UINT),payloadAlign)+
                           offsetof(D3D12_RASTERIZER_DESC,CullMode);
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
                    std::memcpy(&rasterizer, payloadPtr, sizeof(D3D12_RASTERIZER_DESC));
                } else if (rawTag == 0x65u) {
                    D3D12_RASTERIZER_DESC1 rs1{};
                    std::memcpy(&rs1, payloadPtr, sizeof(rs1));
                    copyRasterCommon(rs1);
                    rasterizer.MultisampleEnable = rs1.MultisampleEnable;
                    rasterizer.AntialiasedLineEnable = rs1.AntialiasedLineEnable;
                } else {
                    D3D12_RASTERIZER_DESC2 rs2{};
                    std::memcpy(&rs2, payloadPtr, sizeof(rs2));
                    copyRasterCommon(rs2);
                    rasterizer.MultisampleEnable =
                        (rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE ||
                         rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW)
                            ? TRUE : FALSE;
                    rasterizer.AntialiasedLineEnable =
                        (rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED)
                            ? TRUE : FALSE;
                }
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
                       rawTag == 0x64u) {
                if (hasDepthStencilSubobject) return E_INVALIDARG;
                hasDepthStencilSubobject = true;
                if (rawTag == 0x64u) {
                    D3D12_DEPTH_STENCIL_DESC2 ds2{};
                    std::memcpy(&ds2, payloadPtr, sizeof(ds2));
                    depthStencilDesc = {
                        ds2.DepthEnable, ds2.DepthWriteMask, ds2.DepthFunc, ds2.StencilEnable,
                        ds2.FrontFace.StencilReadMask, ds2.FrontFace.StencilWriteMask,
                        {ds2.FrontFace.StencilFailOp, ds2.FrontFace.StencilDepthFailOp,
                         ds2.FrontFace.StencilPassOp, ds2.FrontFace.StencilFunc},
                        {ds2.BackFace.StencilFailOp, ds2.BackFace.StencilDepthFailOp,
                         ds2.BackFace.StencilPassOp, ds2.BackFace.StencilFunc}};
                    depthStencil.depthBounds = ds2.DepthBoundsTestEnable != FALSE;
                    if (ds2.StencilEnable != FALSE &&
                        (ds2.FrontFace.StencilReadMask != ds2.BackFace.StencilReadMask ||
                         ds2.FrontFace.StencilWriteMask != ds2.BackFace.StencilWriteMask)) {
                        depthStencil.backFaceMasks = {
                            ds2.BackFace.StencilReadMask, ds2.BackFace.StencilWriteMask};
                    }
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
                    D3D12_DEPTH_STENCIL_DESC1 ds1{};
                    std::memcpy(&ds1, payloadPtr, sizeof(ds1));
                    depthStencil.depthBounds = ds1.DepthBoundsTestEnable != FALSE;
                    std::memcpy(&depthStencilDesc, &ds1, sizeof(D3D12_DEPTH_STENCIL_DESC));
                } else {
                    std::memcpy(&depthStencilDesc, payloadPtr, sizeof(D3D12_DEPTH_STENCIL_DESC));
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
                std::memcpy(&rts, payloadPtr, sizeof(rts));
                if (rts.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) return E_INVALIDARG;
                for (UINT i = 0u; i < rts.NumRenderTargets; ++i) {
                    rts.RTFormats[i] = TranslateScarlettPsoRtvFormat(self->desktop.Get(), rts.RTFormats[i]);
                }
                for (UINT i = rts.NumRenderTargets; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                    rts.RTFormats[i] = DXGI_FORMAT_UNKNOWN;
                }
                if (!appendDesktop(desktopTag, &rts, sizeof(rts), payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
                DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
                std::memcpy(&dsv, payloadPtr, sizeof(dsv));
                dsv = TranslateScarlettPsoDsvFormat(dsv);
                dsvFormat = dsv;
                if (!appendDesktop(desktopTag, &dsv, sizeof(dsv), payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS) {
                D3D12_PIPELINE_STATE_FLAGS psoFlags = D3D12_PIPELINE_STATE_FLAG_NONE;
                std::memcpy(&psoFlags, payloadPtr, sizeof(psoFlags));
                psoFlags = device_detail::TranslateScarlettPipelineStateFlags(psoFlags);
                if (!appendDesktop(desktopTag, &psoFlags, sizeof(psoFlags), payloadAlign)) return E_OUTOFMEMORY;
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
                // Formats may follow the blend subobject. Keep the guest state
                // until the complete target array is known, in either order.
                hasBlend = true;
                std::memcpy(&blend, payloadPtr, sizeof(blend));
            } else {
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) return E_OUTOFMEMORY;
            }
        } else if (rawTag == 0x1Au) {
            if (hasDsOptions) return E_INVALIDARG;
            std::memcpy(&dsOptions, payloadPtr, sizeof(dsOptions));
            hasDsOptions = true;
        } else {
            // Skipped Xbox layouts (0x19 pixel options, 0x1B graphics limits,
            // 0x1C tessellation parameters, 0x1D compute limits) may only be
            // dropped when they carry SDK defaults. Reuse the extension
            // validators so the default judgement has a single definition:
            // 0x19 -> graphics type 0, 0x1B -> type 2, 0x1C -> type 3,
            // 0x1D -> the compute extension (type 0).
            HRESULT validationHr;
            if (rawTag == 0x1Du) {
                ScarlettComputePsoExtension ext{};
                ext.type = 0u;
                std::memcpy(ext.limits, payloadPtr, payloadSize);
                validationHr = ValidateComputePsoExtensions(1u, &ext);
            } else {
                ScarlettGraphicsPsoExtension ext{};
                ext.type = rawTag == 0x19u ? 0u : rawTag == 0x1Bu ? 2u : 3u;
                std::memcpy(ext.payload, payloadPtr, payloadSize);
                validationHr = ValidateGraphicsPsoExtensions(1u, &ext);
            }
            if (FAILED(validationHr)) return validationHr;
        }
        offset = (nextOff <= srcBytes.size()) ? nextOff : srcBytes.size();
    }
    if (producerOffset!=SIZE_MAX) {
        D3D12_SHADER_BYTECODE producer{};
        std::memcpy(&producer,out.desktopBytes.data()+producerOffset,sizeof(producer));
        const HRESULT prepareHr=out.stages.Prepare(producerTag,producer,producerOffset);
        if (FAILED(prepareHr)) return prepareHr;
        std::memcpy(out.desktopBytes.data()+producerOffset,&producer,sizeof(producer));
    }
    if (topologyOffset!=SIZE_MAX) {
        const HRESULT topologyHr=out.stages.LowerTopology(topology);
        if (FAILED(topologyHr)) return topologyHr;
        std::memcpy(out.desktopBytes.data()+topologyOffset,&topology,sizeof(topology));
        if (out.stages.rectangle) {
            const auto gs=out.stages.rectangle->Bytecode();
            if (gsOffset!=SIZE_MAX) {
                std::memcpy(out.desktopBytes.data()+gsOffset,&gs,sizeof(gs));
            } else if (!appendDesktop(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS,&gs,sizeof(gs),alignof(decltype(gs)))) {
                return E_OUTOFMEMORY;
            }
            rasterizer.CullMode=D3D12_CULL_MODE_NONE;
            if (cullOffset!=SIZE_MAX) {
                std::memcpy(out.desktopBytes.data()+cullOffset,&rasterizer.CullMode,sizeof(rasterizer.CullMode));
            } else if (!appendDesktop(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER,
                                      &rasterizer,sizeof(rasterizer),alignof(decltype(rasterizer)))) {
                return E_OUTOFMEMORY;
            }
        }
    }
    if (!hasDepthStencilSubobject && dsvFormat == DXGI_FORMAT_UNKNOWN) {
        // D3D12 spec: omitted depth-stencil state defaults to DepthEnable=TRUE only when a DSV
        // format is present; when DSVFormat is UNKNOWN, depth testing/writing is disabled.
        depthStencilDesc.DepthEnable = FALSE;
        depthStencilDesc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    }
    if (hasBlend) {
        pc_compat::translated_shader_cache::detail::SanitizeIntegerRtBlend(
            blend, rts.RTFormats, rts.NumRenderTargets);
        if (!appendDesktop(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, &blend,
                           sizeof(blend), alignof(D3D12_BLEND_DESC))) return E_OUTOFMEMORY;
    } else {
        // An omitted blend subobject uses RT0 with all channels writable.
        // A zero-initialized mask would falsely identify a depth-only pass.
        blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    out.renderFlags = ComputeScarlettPsoRenderFlags(blend, rasterizer, depthStencilDesc.DepthWriteMask);
    if (hasDsOptions) {
        if (dsOptions.DepthBoundsDisable != FALSE) {
            depthStencil.depthBounds = false;
        }
        // Back-face masks are mappable into the same state the DESC2 path
        // above fills: install them only when stencil is enabled and they
        // differ from the front masks (zero here is the SDK default meaning
        // "no separate back masks"). Equal-to-front masks need no state.
        if ((dsOptions.StencilReadMaskBack != 0u || dsOptions.StencilWriteMaskBack != 0u) &&
            depthStencilDesc.StencilEnable != FALSE &&
            (depthStencilDesc.StencilReadMask != dsOptions.StencilReadMaskBack ||
             depthStencilDesc.StencilWriteMask != dsOptions.StencilWriteMaskBack)) {
            depthStencil.backFaceMasks = {
                dsOptions.StencilReadMaskBack, dsOptions.StencilWriteMaskBack};
        }
        // Every remaining field has no desktop equivalent. Reject any
        // non-default value instead of discarding it, matching the
        // extension validators' E_NOTIMPL for unsupported options.
        const bool hasUnmappedDsOptions =
            (dsOptions.BackFaceDisable != FALSE) ||
            (dsOptions.ColorWritesOnDepthFailEnable != FALSE) ||
            (dsOptions.ColorWritesOnDepthPassDisable != FALSE) ||
            (dsOptions.StencilTestRefValueFront != 0u) ||
            (dsOptions.StencilTestRefValueBack != 0u) ||
            (dsOptions.StencilOpRefValueFront != 1u) ||
            (dsOptions.StencilOpRefValueBack != 1u);
        if (hasUnmappedDsOptions) return E_NOTIMPL;
    }
    if (hasDepthStencilSubobject) {
        // Emit after the Xbox options have been read, so order cannot affect depth bounds.
        // Gate the native request after all Scarlett options have been applied.
        GateGraphicsDepthStencilState(self->desktop.Get(), fast, depthStencil);
        if (!depthStencil.AppendSubobject(depthStencilDesc,
                [&]<class T>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE tag, const T& state) {
                    return appendDesktop(tag, &state, sizeof(T), alignof(T));
                })) {
            return E_OUTOFMEMORY;
        }
    }
    // A caller's cached blob describes the original stages. Only retain
    // it if the driver is receiving the same desktop bytecode.
    if (hasCache && !out.stages.Translated() &&
        !appendDesktop(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO,
                       &cache, sizeof(cache), alignof(D3D12_CACHED_PIPELINE_STATE))) return E_OUTOFMEMORY;
    if (out.desktopBytes.empty() || !out.stages.Plan(
        self,out.rootSignature,inputs,rts.NumRenderTargets,rts.RTFormats,dsvFormat,blend,depthStencilDesc)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (auto* host=out.stages.hostRoot.Get()) {
        if (rootOffset==SIZE_MAX) return DXGI_ERROR_UNSUPPORTED;
        std::memcpy(out.desktopBytes.data()+rootOffset,&host,sizeof(host));
    }
    return S_OK;
}

// Preserve desktop descriptor callers' native COM identity. Guest graphics
// and graphics streams need a title view carrying the root and render flags.
template<class Create>
HRESULT CreateHostPipeline(ScarlettDevice* self, const char* method, void* callerAddr,
                           REFIID iid, void** out, bool titleGraphics,
                           ID3D12RootSignature* root, uint8_t renderFlags, const GraphicsStages& stages,
                           Create&& create)
{
    // A null output on the standard entry requests driver validation only.
    const bool wrap = titleGraphics && out && self->pipelineRegistry;
    if (out) *out = nullptr;
    if (wrap && !IsEqualIID(iid, __uuidof(ID3D12PipelineState))) return E_NOINTERFACE;
    ComPtr<ID3D12PipelineState> native;
    const auto hr = device_detail::CreateWithOomRetry(self, method, callerAddr, [&]() {
        queue_sync_detail::ScopedNativePsoCompileActivity psoActivity;
        if (wrap) return create(IID_PPV_ARGS(native.ReleaseAndGetAddressOf()));
        if (out) *out = nullptr;
        return create(iid, out);
    });
    if (FAILED(hr)) {
        if (out) *out = nullptr;
        return hr;
    }
    if (!wrap) return hr;
    // Recorded only after the native pipeline was created successfully, and
    // only for a fully passthrough stage set: Prepare rejects any mixture of
    // translated and desktop stages, so desktopMesh/desktop/!Translated()
    // together prove the MS stage reached the driver unchanged.
    return pipeline_binding::GraphicsPipelineView::Create(
        *self->pipelineRegistry, native.Get(), root, stages.hostRoot ? stages.hostRoot.Get() : root,
        iid, out, renderFlags,stages.plan,
        stages.desktopMesh && stages.desktop && !stages.Translated());
}

struct GraphicsStreamIdentity {
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
    bool samplers = false;

    std::wstring Key(const D3D12_PIPELINE_STATE_STREAM_DESC& desc, uint64_t& fingerprint) const noexcept
    {
        if (!bytes) return {};
        return translated_shader_cache::TranslatedPipelineLibrary::GraphicsStreamKey(
            desc,root.Get(),*bytes,samplers,fingerprint);
    }
};

GraphicsStreamIdentity StreamIdentity(const TranslatedScarlettSubobjectStream& stream) noexcept
{
    // A root with unprimed static samplers is process-scoped even if no
    // translated stage references the sampler. Inspect the full host root.
    const auto& stages = stream.stages;
    auto* root = stages.hostRoot ? stages.hostRoot.Get() : stream.rootSignature;
    const auto& bytes=stages.hostRootBytes;
    const auto deserialize = Runtime().createVersionedRootSignatureDeserializer;
    ComPtr<ID3D12VersionedRootSignatureDeserializer> decoder;
    if (!bytes || bytes->empty() || !deserialize || FAILED(deserialize(bytes->data(), bytes->size(), IID_PPV_ARGS(&decoder))) ||
        !decoder) return {};
    const auto* layout = decoder->GetUnconvertedRootSignatureDesc();
    if (!layout) return {};
    UINT samplers;
    switch (layout->Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0: samplers = layout->Desc_1_0.NumStaticSamplers; break;
    case D3D_ROOT_SIGNATURE_VERSION_1_1: samplers = layout->Desc_1_1.NumStaticSamplers; break;
    case D3D_ROOT_SIGNATURE_VERSION_1_2: samplers = layout->Desc_1_2.NumStaticSamplers; break;
    default: return {};
    }
    return {root,bytes,samplers!=0};
}

// Capture the validated stream and the two root identities, never a
// ScarlettDevice pointer. The job may outlive the title-facing proxy.
HRESULT QueueGraphicsStream(ScarlettDevice* self, ComPtr<ID3D12Device2> device,
    const std::shared_ptr<translated_shader_cache::AsyncPsoCompiler>& compiler,
    TranslatedScarlettSubobjectStream&& stream, GraphicsStreamIdentity identity,
    std::wstring key, REFIID iid, void** out) noexcept
try {
    using namespace translated_shader_cache;
    using Registry=pipeline_binding::GraphicsPipelineRegistry;
    *out=nullptr;
    auto build=std::make_shared<TranslatedScarlettSubobjectStream>(std::move(stream));
    // The submission key contains the complete guest stage bytes, the
    // serialized host root and canonical fixed state. Only the final
    // descriptor assembled from validated DXIL can enter the disk library.
    key.insert(0,L"native_graphics_");
    PsoBuildExecutionOptions options{};
    options.priority=PsoCompilePriority::BackgroundPrewarm;
    for (auto* stage : {&build->stages.vertex,&build->stages.pixel,&build->stages.amplification}) {
        if (!*stage) continue;
        D3D12_SHADER_BYTECODE guest{};
        std::memcpy(&guest,build->desktopBytes.data()+stage->offset,sizeof(guest));
        options.shaderKeys.push_back(ComputeSha256Array(guest.pShaderBytecode,guest.BytecodeLength));
        options.nativeSourceBytes+=stage->prepared->sourceBytes;
        std::memset(build->desktopBytes.data()+stage->offset,0,sizeof(guest));
    }
    options.isHeavyOrSlow=options.nativeSourceBytes>=2u*1024u*1024u;
    std::shared_ptr<Registry::TranslatedOverlaySlot> slot;
    ComPtr<ID3D12PipelineState> proxy;
    HRESULT hr=pipeline_binding::GraphicsPipelineView::CreatePending(*self->pipelineRegistry,
        build->rootSignature,identity.root.Get(),iid,reinterpret_cast<void**>(proxy.GetAddressOf()),
        build->renderFlags,build->stages.plan,&slot);
    if (FAILED(hr)) return hr;
    build->rootSignature=nullptr;
    const auto attempt=slot->BeginPrewarm([owner=std::weak_ptr(compiler),key]() noexcept {
        if (auto pool=owner.lock()) (void)pool->PriorityPromoteAtLeast(key,PsoCompilePriority::High);
    });
    if (!attempt) return E_FAIL;
    PsoBuildPhaseCallbacks phases;
    phases.compileAndStore=[device,build,identity,owner=std::weak_ptr(self->lifecycleState)](TranslatedPipelineLibrary* library,
        ComPtr<ID3D12PipelineState>& pipeline) -> HRESULT {
        const auto ready=build->ResolveStages();
        if (FAILED(ready)) return ready;
        D3D12_PIPELINE_STATE_STREAM_DESC desc{build->desktopBytes.size(),build->desktopBytes.data()};
        uint64_t fingerprint=0;
        const auto name=identity.Key(desc,fingerprint);
        if (!library || name.empty()) return E_FAIL;
        queue_sync_detail::ScopedNativePsoCompileActivity activity;
        return pso_internal::CreateAsyncPipeline([&] {
            return library->CreateGraphicsStream(device.Get(),desc,name,fingerprint,pipeline);
        }, [&] { return device_detail::TryReclaimVramOnOom(owner); });
    };
    phases.publish=[weak=std::weak_ptr(slot),attempt,build,root=identity.root](
        HRESULT result, ComPtr<ID3D12PipelineState> pipeline,bool,bool) noexcept {
        const auto target=weak.lock();
        if (!target) return;
        // Only the leader executed compileAndStore. Followers share the
        // validated stages but keep their own guest layout and root.
        if (SUCCEEDED(result) && !pipeline) result=E_FAIL;
        if (SUCCEEDED(result) && !build->stages.vertex.code) result=build->ResolveStages();
        if (FAILED(result)) target->FinishLazyCompileFailure(attempt,result,true);
        else target->PublishLazyOverlay(attempt,{std::move(pipeline),root,build->stages.plan});
    };
    hr=compiler->SubmitPhased(std::move(key),std::move(phases),options);
    if (FAILED(hr)) return hr;
    *out=proxy.Detach();
    return S_OK;
} catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

HRESULT CreateNativeScarlettPipelineStream(
    ScarlettDevice* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    void* callerAddr,
    REFIID iid,
    void** out)
{
    translated_shader_cache::StartupPrewarm::StreamScope submitting(translated_shader_cache::startupPrewarm);
    TranslatedScarlettSubobjectStream translated{};
    const HRESULT translateHr = TranslateScarlettPipelineStateStream(self, stream, translated);
    if (FAILED(translateHr)) return translateHr;
    if (!translated.hasAnyShader) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    ComPtr<ID3D12Device2> dev2;
    if (FAILED(self->desktop.As(&dev2)) || !dev2) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    const D3D12_PIPELINE_STATE_STREAM_DESC desktopStream{
        translated.desktopBytes.size(), translated.desktopBytes.data()};
    // Only a translated title view can isolate private data from a shared
    // driver PSO. Every request still owns its validated plan and root.
    std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary> library;
    GraphicsStreamIdentity identity;
    uint64_t fingerprint = 0;
    if (self->pipelineRegistry && translated.stages.Translated() && !translated.hasComputeShader &&
        dev2->GetNodeCount() == 1u) {
        const auto fast = device_detail::GetOrCreateDeviceFastStateShared(self);
        if (fast && fast->psoState) {
            identity=StreamIdentity(translated);
            // Stream output, IA semantics and view instancing can contain
            // application pointers. Finish those within the caller's lifetime.
            // Table UAV reflection and rectangle GS synthesis already need DXIL.
            if (out && !translated.borrowsLayout && !translated.stages.vertex.code && identity.bytes) {
                auto key=identity.Key(desktopStream,fingerprint);
                if (!key.empty()) {
                    auto compiler=fast->psoState->EnsureTranslatedCompiler(dev2.Get(),&library);
                    if (compiler && library)
                        return QueueGraphicsStream(self,dev2,compiler,std::move(translated),
                            std::move(identity),std::move(key),iid,out);
                }
            }
            library = fast->psoState->EnsureLibrary(dev2.Get());
        }
    }
    const auto resolved=translated.ResolveStages();
    if (FAILED(resolved)) return resolved;
    const auto key=library ? identity.Key(desktopStream,fingerprint) : std::wstring{};
    return CreateHostPipeline(self, "CreateGraphicsStreamX(translated_stream)", callerAddr,
        iid, out, !translated.hasComputeShader, translated.rootSignature, translated.renderFlags,translated.stages,
        [&](REFIID id, void** result) {
            if (key.empty()) return dev2->CreatePipelineState(&desktopStream, id, result);
            ComPtr<ID3D12PipelineState> pipeline;
            const HRESULT hr = library->CreateGraphicsStream(
                dev2.Get(), desktopStream, key, fingerprint, pipeline);
            if (SUCCEEDED(hr)) *result = pipeline.Detach();
            return hr;
        });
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

HRESULT ScarlettDevice::TryUnwrapComputePageable(
    ID3D12Pageable* object, ID3D12Pageable*& outNative) noexcept
{
    outNative = nullptr;
    void* rawProxy = nullptr;
    if (!object || FAILED(object->QueryInterface(kScarlettComputePsoProxyIid, &rawProxy)) || !rawProxy) {
        return S_FALSE;
    }
    auto* proxy = static_cast<AsyncComputePsoIdentity*>(rawProxy);
    const HRESULT hr = proxy->WithNative([&](ID3D12PipelineState* native) noexcept {
        outNative = native;
        return native ? S_OK : E_UNEXPECTED;
    });
    proxy->Release();
    return hr;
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
    pc_compat::ComputeShaderInspection inspection{};
    if (effectiveDesc && effectiveDesc->CS.pShaderBytecode && effectiveDesc->CS.BytecodeLength) {
        try {
            inspection = pc_compat::InspectComputeShader(effectiveDesc->CS);
        } catch (const std::bad_alloc&) {
            if (out) *out = nullptr;
            return E_OUTOFMEMORY;
        }
        if (inspection.format == ComputeBytecodeFormat::ScarlettNativeProgram) {
            if (!out) return E_POINTER;
            *out = nullptr;
            ComputeTranslationResult result{};
            return TryCreateNativeComputeX(self, *effectiveDesc, 0x58u, "CreateComputePipelineState",
                _ReturnAddress(), iid, out, result, nullptr, &inspection);
        }
        if (inspection.disposition != pc_compat::ComputeTranslationDisposition::NativeDesktopPassthrough) {
            if (out) *out = nullptr;
            return DXGI_ERROR_UNSUPPORTED;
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
        hr = WrapComputePipeline(self, nativePso.Get(), iid, out, desc, inspection, 0x58u);
    } else {
        if (out) *out = nullptr;
        if (SUCCEEDED(hr)) return E_FAIL;
    }
    if (SUCCEEDED(hr) && out && *out) {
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
    pc_compat::ComputeTranslationResult tr{};
    size_t rootBlobSize = 0u;
    compute_detail::NativeRejection rejection{};
    const HRESULT hr = TryCreateNativeComputeX(
        self, *desc, 0x1F0u, "CreateComputePipelineStateX",
        callerAddr, iid, out, tr, &rootBlobSize, nullptr, &rejection);
    if (pc_compat::TraceEnabled()) {
        char hashHex[33]{};
        FormatComputeHashHex(tr.inspection.hasHashChunk, tr.inspection.shaderHash, hashHex);
        // A null result has no COM identity. Log the destination alongside
        // its hash so concurrent creations can be matched to the caller.
        pc_compat::Trace(
            "[pc_compat] Scarlett compute pipeline 0x1F0 pso=%p root=%p size=%zu fmt=%u disp=%u "
            "rs=%u rsBlob=%zu node=%u flags=0x%X out=%p reject=%s word=%zd op=%08X hash=%s -> 0x%08lX",
            *out, desc->pRootSignature, desc->CS.BytecodeLength,
            static_cast<UINT>(tr.inspection.format),
            static_cast<UINT>(tr.inspection.disposition),
            tr.synthesizedRootSignature ? 1u : 0u, rootBlobSize,
            desc->NodeMask, UINT(desc->Flags), out, rejection.stage, static_cast<ptrdiff_t>(rejection.word), rejection.op,
            hashHex, static_cast<DWORD>(hr));
    }
    return hr;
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
    std::vector<unsigned char> extractedDxbc;
    if (!TryExtractDeserializedComputeDxbc(desc, extractedDxbc)) {
        return E_NOTIMPL;
    }
    void* const callerAddr = _ReturnAddress();
    D3D12_COMPUTE_PIPELINE_STATE_DESC nativeDesc{};
    nativeDesc.pRootSignature = *desc;
    nativeDesc.CS = {extractedDxbc.data(), extractedDxbc.size()};
    pc_compat::ComputeTranslationResult tr{};
    const HRESULT hr = TryCreateNativeComputeX(
        self, nativeDesc, 0x218u, "DeserializeComputePipelineStateX",
        callerAddr, iid, out, tr);
    // Preserve the guest fallback to slot 0x1F0, not a synthetic identity.
    if (hr == DXGI_ERROR_UNSUPPORTED &&
        tr.inspection.disposition != pc_compat::ComputeTranslationDisposition::NativeDesktopPassthrough) {
        return E_NOTIMPL;
    }
    if (SUCCEEDED(hr) && pc_compat::TraceEnabled()) {
        static std::atomic<UINT> s_deser218NativeHits{0};
        const UINT hitSeq = s_deser218NativeHits.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (hitSeq <= 256u) {
            char hashHex[33]{};
            FormatComputeHashHex(tr.inspection.hasHashChunk, tr.inspection.shaderHash, hashHex);
            pc_compat::Trace(
                "[pc_compat] Scarlett compute deserialize 0x218 native pso=%p root=%p "
                "hash=%s -> 0x%08lX (hit=%u)",
                *out, *desc, hashHex, static_cast<DWORD>(hr), hitSeq);
        }
    }
    return hr;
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
    return CreateNativeScarlettPipelineStream(self, *stream, callerAddr, iid, out);
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::DeserializeGraphicsPipelineStateX(
    ScarlettDevice*, const void* desc, REFIID, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    // The serialized Scarlett graphics PSO has no supported native representation.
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
    GraphicsStages stages;
    uint8_t renderFlags = 0;
    if (pDesc) {
        sanitizedDesc = *pDesc;
        if (ppPipelineState) *ppPipelineState = nullptr;
        sanitizedDesc.Flags = TranslateScarlettPipelineStateFlags(pDesc->Flags);
        // X validates its extension list before entering here. Process
        // each populated stage once, before driver retries, on our copy.
        HRESULT hr = stages.Prepare(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, sanitizedDesc.PS);
        if (SUCCEEDED(hr)) hr = stages.Prepare(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, sanitizedDesc.VS);
        if (SUCCEEDED(hr)) hr = stages.Prepare(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS, sanitizedDesc.DS);
        if (SUCCEEDED(hr)) hr = stages.Prepare(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS, sanitizedDesc.HS);
        if (SUCCEEDED(hr)) hr = stages.Prepare(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, sanitizedDesc.GS);
        if (SUCCEEDED(hr)) hr = stages.LowerTopology(sanitizedDesc.PrimitiveTopologyType);
        if (FAILED(hr)) return hr;
        if (stages.rectangle) translated_gfx::ApplyRectListPsoFixedState(sanitizedDesc, stages.rectangle->Bytecode());
        {
            const HRESULT formatsHr = TranslateScarlettGraphicsPsoFormats(self, sanitizedDesc);
            if (FAILED(formatsHr)) return formatsHr;
        }
        stages.samples=sanitizedDesc.SampleDesc.Count;
        stages.sampleMask=sanitizedDesc.SampleMask;
        pc_compat::translated_shader_cache::detail::SanitizeIntegerRtBlend(
            sanitizedDesc.BlendState, sanitizedDesc.RTVFormats, sanitizedDesc.NumRenderTargets);
        if (!stages.Plan(self,sanitizedDesc.pRootSignature, sanitizedDesc.InputLayout,
                           sanitizedDesc.NumRenderTargets, sanitizedDesc.RTVFormats, sanitizedDesc.DSVFormat,
                           sanitizedDesc.BlendState, sanitizedDesc.DepthStencilState)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (stages.Translated()) {
            if (stages.hostRoot) sanitizedDesc.pRootSignature=stages.hostRoot.Get();
            sanitizedDesc.CachedPSO = {};
            renderFlags = ComputeScarlettPsoRenderFlags(sanitizedDesc.BlendState,
                sanitizedDesc.RasterizerState, sanitizedDesc.DepthStencilState.DepthWriteMask);
        }
    }
    return CreateHostPipeline(self, "CreateGraphicsPipelineState", _ReturnAddress(),
        riid, ppPipelineState, stages.Translated(), pDesc ? pDesc->pRootSignature : nullptr, renderFlags,stages,
        [&](REFIID id, void** result) {
            return self->desktop->CreateGraphicsPipelineState(pDesc ? &sanitizedDesc : nullptr, id, result);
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
