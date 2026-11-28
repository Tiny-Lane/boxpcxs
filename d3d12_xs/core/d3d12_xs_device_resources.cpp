#include "d3d12_xs_internal.h"
#include "uma/uma_buffer_refresh.h"
#include "../memory/scarlett_memory_domains.h"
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
#include <shared_mutex>

namespace pc_compat::d3d12_internal {

namespace {

bool IsLocalL1Heap(const D3D12_HEAP_PROPERTIES& heap) noexcept
{
    if (heap.Type == D3D12_HEAP_TYPE_DEFAULT ||
        heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
        return true;
    }
    return heap.Type == D3D12_HEAP_TYPE_CUSTOM &&
           heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L1;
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
    bool isDefaultHeap = true;
    bool isUmaDevice = false;
    bool hasScarlettTexLayout = false;
    UINT64 scarlettTexLayoutTotalBytes = 0ull;
    UINT64 backingBytes = 0ull;
};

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

    if (budget) {
        const bool isBuffer = (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        const bool isCpuUploadHeap = (!ctx->isDefaultHeap && heap.Type == D3D12_HEAP_TYPE_UPLOAD);
        const auto decision = budget->DecideUmaResourcePlacement(
            estBytes, isRtOrDs, isBuffer, isCpuUploadHeap);
        if (decision.shouldReclaimL1) {
            budget->TriggerReclaimIfNeeded(estBytes);
        }
        if (ctx->isDefaultHeap && heap.Type == D3D12_HEAP_TYPE_DEFAULT) {
            heap = pc_compat::ScarlettVramBudget::MakeHeapProperties(decision.heap);
            initialState = D3D12_RESOURCE_STATE_COMMON;
        } else if (isCpuUploadHeap &&
                   decision.heap == pc_compat::ScarlettVramBudget::PlacementHeap::UmaCacheCoherentL0) {
            heap = pc_compat::ScarlettVramBudget::MakeHeapProperties(decision.heap);
            initialState = D3D12_RESOURCE_STATE_COMMON;
        }
    }

    ComPtr<ID3D12Resource> created;
    bool reclaimedForOom = false;
    const auto createWithOomFallback = [&](const D3D12_RESOURCE_DESC& descAttempt,
                                           D3D12_RESOURCE_STATES stateAttempt,
                                           const D3D12_CLEAR_VALUE* clearAttempt) noexcept -> HRESULT {
        created.Reset();
        HRESULT createHr = ctx->desktopDevice->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &descAttempt, stateAttempt, clearAttempt,
            IID_PPV_ARGS(created.GetAddressOf()));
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
                createHr = ctx->desktopDevice->CreateCommittedResource(
                    &heap, D3D12_HEAP_FLAG_NONE, &descAttempt, stateAttempt, clearAttempt,
                    IID_PPV_ARGS(created.GetAddressOf()));
            }
            if (createHr == E_OUTOFMEMORY && !ctx->isUmaDevice) {
                heap = pc_compat::ScarlettVramBudget::MakeHeapProperties(
                    pc_compat::ScarlettVramBudget::PlacementHeap::SharedL0);
                initialState = D3D12_RESOURCE_STATE_COMMON;
                created.Reset();
                createHr = ctx->desktopDevice->CreateCommittedResource(
                    &heap, D3D12_HEAP_FLAG_NONE, &descAttempt, initialState, clearAttempt,
                    IID_PPV_ARGS(created.GetAddressOf()));
            }
        }
        return createHr;
    };

    D3D12_CLEAR_VALUE synthesizedClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = self.PlannedClearValue();
    if (!effectiveClear) {
        effectiveClear = ResolveEffectiveScarlettClearValue(
            native, &ctx->scarlettDesc, nullptr, synthesizedClear);
    }
    HRESULT hr = createWithOomFallback(native, initialState, effectiveClear);
    if (FAILED(hr) && (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(native.Flags) & ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        const D3D12_CLEAR_VALUE* retryClear = ResolveEffectiveScarlettClearValue(
            native, &ctx->scarlettDesc, effectiveClear, synthesizedClear);
        hr = createWithOomFallback(native, D3D12_RESOURCE_STATE_COMMON, retryClear);
    }
    if (FAILED(hr) && native.SampleDesc.Count > 1u) {
        native.SampleDesc = {1u, 0u};
        const D3D12_CLEAR_VALUE* retryClear = ResolveEffectiveScarlettClearValue(
            native, &ctx->scarlettDesc, effectiveClear, synthesizedClear);
        hr = createWithOomFallback(native, D3D12_RESOURCE_STATE_COMMON, retryClear);
    }
    if (FAILED(hr) && native.Flags != D3D12_RESOURCE_FLAG_NONE) {
        native.Flags = D3D12_RESOURCE_FLAG_NONE;
        hr = createWithOomFallback(native, D3D12_RESOURCE_STATE_COMMON, nullptr);
    }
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
    if (budget) {
        const UINT64 deferredBytes = self.LazyDeferredBytes();
        if (deferredBytes > 0ull) {
            budget->RecordLazyUmaFree(deferredBytes);
        }
        budget->RecordUmaAlloc(actualBytes, placedInL1);
    }

    if (const UINT64 titleVa = self.TitleAddress();
        titleVa != 0ull && ctx->isDefaultHeap &&
        (actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
         (ctx->scarlettDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                     D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) == 0) &&
        (actualDesc.Flags == D3D12_RESOURCE_FLAG_NONE ||
         actualDesc.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
        actualDesc.SampleDesc.Count == 1u) {
        if (auto uploader = ctx->umaUploader.lock()) {
            const void* titlePtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleVa));
            HRESULT upload = S_FALSE;
            if (actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                actualDesc.Width <= pc_compat::ScarlettUmaUploader::kMaxSingleUploadBytes) {
                upload = uploader->UploadBufferNow(*created.Get(), titlePtr, actualDesc.Width);
            } else if (actualDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (ctx->hasScarlettTexLayout && ctx->scarlettTexLayoutTotalBytes <= ctx->backingBytes) {
                    upload = uploader->UploadTextureNow(*created.Get(), ctx->scarlettDesc, titlePtr);
                }
            }
            if (upload == S_OK) {
                self.MarkGpuSynced(self.CpuGeneration());
            }
        }
    }

    outNative = std::move(created);
    outAccountedBytes = actualBytes;
    outIsL1 = placedInL1;
    if (actualDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        g_srvWriteBufInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
    } else {
        g_srvWriteTexInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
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

bool UnwrapPageableIfMaterialized(ID3D12Pageable* object, ID3D12Pageable*& outItem) noexcept
{
    outItem = nullptr;
    if (!object) {
        return true;
    }
    ComPtr<ID3D12Resource> asRes;
    if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(asRes.GetAddressOf()))) && asRes) {
        ID3D12Resource* native = pc_compat::ScarlettResource::UnwrapIfMaterialized(asRes.Get());
        if (!native) {
            // Unmaterialized lazy ScarlettResource: skip without forcing VRAM allocation.
            return false;
        }
        outItem = native;
        return true;
    }
    void* allocView = nullptr;
    if (SUCCEEDED(object->QueryInterface(__uuidof(pc_compat::ScarlettCommandAllocator), &allocView)) && allocView) {
        auto* alloc = static_cast<pc_compat::ScarlettCommandAllocator*>(allocView);
        outItem = pc_compat::ScarlettCommandAllocator::Unwrap(alloc);
        alloc->Release();
        return outItem != nullptr;
    }
    if (ID3D12PipelineState* nativePso = ScarlettDevice::TryUnwrapComputePageable(object)) {
        outItem = nativePso;
        return true;
    }
    outItem = object;
    return true;
}

inline UINT64 MixHash64(UINT64 h) noexcept
{
    h ^= h >> 30u;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27u;
    h *= 0x94D049BB133111EBull;
    h ^= h >> 31u;
    return h;
}

inline UINT64 HashWords64(const UINT64* words, size_t count, UINT64 seed) noexcept
{
    UINT64 h = seed ^ 0xCBF29CE484222325ull;
    for (size_t i = 0u; i < count; ++i) {
        h ^= words[i];
        h *= 0x100000001B3ull;
    }
    return MixHash64(h);
}

inline UINT64 HashBytes64(const void* data, size_t len, UINT64 seed) noexcept
{
    UINT64 h = seed ^ 0xCBF29CE484222325ull;
    const auto* p = static_cast<const uint8_t*>(data);
    size_t i = 0u;
    for (; i + 8u <= len; i += 8u) {
        UINT64 w = 0ull;
        std::memcpy(&w, p + i, sizeof(w));
        h ^= w;
        h *= 0x100000001B3ull;
    }
    for (; i < len; ++i) {
        h ^= static_cast<UINT64>(p[i]);
        h *= 0x100000001B3ull;
    }
    return MixHash64(h);
}

inline bool IsNonZeroBytes(const uint8_t* p, UINT len) noexcept
{
    UINT i = 0u;
    UINT64 acc = 0ull;
    for (; i + 8u <= len; i += 8u) {
        UINT64 w = 0ull;
        std::memcpy(&w, p + i, sizeof(w));
        acc |= w;
    }
    for (; i < len; ++i) {
        acc |= p[i];
    }
    return acc != 0ull;
}

inline UINT32 ReadLeU32(const uint8_t* p, size_t off) noexcept
{
    UINT32 v = 0u;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

inline UINT64 ReadLeU64(const uint8_t* p, size_t off) noexcept
{
    UINT64 v = 0ull;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

// Single-SEH-frame input snapshot for WriteShaderResourceViewX.
// Fast path copies 56B of resourceInfo + 48B of viewInfo inside ONE __try block
// (falling back to 24B resourceInfo + 48B viewInfo on short buffer prefixes).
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
        std::memcpy(dstView64, srcView, 48u);
        std::memset(static_cast<uint8_t*>(dstView64) + 48u, 0, 16u);
        outResRead = 56u;
        outViewRead = 48u;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    __try {
        std::memcpy(dstRes56, srcRes, 24u);
        std::memcpy(dstView64, srcView, 48u);
        std::memset(static_cast<uint8_t*>(dstRes56) + 24u, 0, 32u);
        std::memset(static_cast<uint8_t*>(dstView64) + 48u, 0, 16u);
        outResRead = 24u;
        outViewRead = 48u;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    __try {
        std::memcpy(dstRes56, srcRes, 24u);
        std::memcpy(dstView64, srcView, 32u);
        std::memset(static_cast<uint8_t*>(dstRes56) + 24u, 0, 32u);
        std::memset(static_cast<uint8_t*>(dstView64) + 32u, 0, 32u);
        outResRead = 24u;
        outViewRead = 32u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// Thread-local batched allocator for globally unique synthetic descriptor token IDs.
// Claims 256 IDs per atomic fetch_add from g_nextSyntheticTokenId to eliminate
// cross-core cache-line bouncing on transient buffer SRV misses.
inline uint64_t AllocateSyntheticTokenIdFast() noexcept
{
    struct Batch {
        uint64_t nextId = 0ull;
        uint32_t remaining = 0u;
    };
    static thread_local Batch tlBatch{};
    constexpr uint32_t kBatchSize = 256u;
    if (tlBatch.remaining == 0u) {
        uint64_t base = pc_compat::synthetic_descriptor::g_nextSyntheticTokenId.fetch_add(
            static_cast<uint64_t>(kBatchSize), std::memory_order_relaxed);
        if (base == 0ull) {
            base = pc_compat::synthetic_descriptor::g_nextSyntheticTokenId.fetch_add(
                static_cast<uint64_t>(kBatchSize), std::memory_order_relaxed);
        }
        tlBatch.nextId = base;
        tlBatch.remaining = kBatchSize;
    }
    uint64_t id = tlBatch.nextId++;
    --tlBatch.remaining;
    if (id == 0ull) {
        return AllocateSyntheticTokenIdFast();
    }
    return id;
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

// Padding-free canonical key capturing ONLY the fields read by ScarlettSrvBackingResolver::Decode.
// Buffer SRVs pack into 6 u64 words (48B); Texture SRVs pack into 13 u64 words (104B).
// Excludes struct padding (res+0x04, res+0x34, view+0x0C, buf view+0x24) and unused view+0x30..0x3F.
struct CanonicalSrvInputKey {
    static constexpr size_t kBufferWordCount = 6u;
    static constexpr size_t kTextureWordCount = 13u;

    std::array<UINT64, kTextureWordCount> words{};
    uint8_t isBuffer = 0u;
};

inline bool BuildCanonicalSrvInputKey(
    const uint8_t* resBuf, uint8_t resRead,
    const uint8_t* viewBuf, uint8_t viewRead,
    CanonicalSrvInputKey& outKey, UINT64& outHash) noexcept
{
    if (resRead < 24u || viewRead < 48u) {
        return false;
    }
    const UINT32 viewDim = ReadLeU32(viewBuf, 0x04u);
    const UINT32 resDim = ReadLeU32(resBuf, 0x00u);
    if (viewDim == static_cast<UINT32>(D3D12_SRV_DIMENSION_BUFFER)) {
        if (resDim != static_cast<UINT32>(D3D12_RESOURCE_DIMENSION_BUFFER)) {
            return false;
        }
        const UINT64 titleAddr = ReadLeU64(viewBuf, 0x28u);
        outKey.isBuffer = 1u;
        outKey.words[0] = (titleAddr != 0ull) ? ReadLeU64(resBuf, 0x10u) : 0ull;
        outKey.words[1] = titleAddr;
        outKey.words[2] = (titleAddr != 0ull) ? ReadLeU64(viewBuf, 0x10u) : 0ull;
        outKey.words[3] = static_cast<UINT64>(ReadLeU32(viewBuf, 0x00u)) |
                          (static_cast<UINT64>(viewDim) << 32u);
        outKey.words[4] = static_cast<UINT64>(ReadLeU32(viewBuf, 0x08u)) |
                          (static_cast<UINT64>(ReadLeU32(viewBuf, 0x18u)) << 32u);
        outKey.words[5] = static_cast<UINT64>(ReadLeU32(viewBuf, 0x1Cu)) |
                          (static_cast<UINT64>(ReadLeU32(viewBuf, 0x20u)) << 32u);
        outHash = HashWords64(outKey.words.data(), CanonicalSrvInputKey::kBufferWordCount, 0xD6E8FEB86659FD93ull);
        return true;
    }
    if (viewDim >= static_cast<UINT32>(D3D12_SRV_DIMENSION_TEXTURE1D) &&
        viewDim <= static_cast<UINT32>(D3D12_SRV_DIMENSION_TEXTURECUBEARRAY)) {
        outKey.isBuffer = 0u;
        outKey.words[0] = static_cast<UINT64>(resDim) | (static_cast<UINT64>(resRead) << 32u);
        outKey.words[1] = ReadLeU64(resBuf, 0x08u);
        outKey.words[2] = ReadLeU64(resBuf, 0x10u);
        if (resRead >= 56u) {
            outKey.words[3] = ReadLeU64(resBuf, 0x18u);
            outKey.words[4] = ReadLeU64(resBuf, 0x20u);
            outKey.words[5] = ReadLeU64(resBuf, 0x28u);
            outKey.words[6] = static_cast<UINT64>(ReadLeU32(resBuf, 0x30u));
        } else {
            outKey.words[3] = 0ull;
            outKey.words[4] = 0ull;
            outKey.words[5] = 0ull;
            outKey.words[6] = 0ull;
        }
        outKey.words[7] = ReadLeU64(viewBuf, 0x00u);
        outKey.words[8] = static_cast<UINT64>(ReadLeU32(viewBuf, 0x08u));
        outKey.words[9] = ReadLeU64(viewBuf, 0x10u);
        outKey.words[10] = ReadLeU64(viewBuf, 0x18u);
        outKey.words[11] = ReadLeU64(viewBuf, 0x20u);
        outKey.words[12] = ReadLeU64(viewBuf, 0x28u);
        outHash = HashWords64(outKey.words.data(), CanonicalSrvInputKey::kTextureWordCount, 0xA0761D6478BD642Full);
        return true;
    }
    return false;
}

inline bool CanonicalSrvKeysEqual(const CanonicalSrvInputKey& a, const CanonicalSrvInputKey& b) noexcept
{
    if (a.isBuffer != b.isBuffer) {
        return false;
    }
    const size_t n = a.isBuffer ? CanonicalSrvInputKey::kBufferWordCount
                                : CanonicalSrvInputKey::kTextureWordCount;
    for (size_t i = 0u; i < n; ++i) {
        if (a.words[i] != b.words[i]) {
            return false;
        }
    }
    return true;
}

inline UINT64 CurRevMapEpochForKind(
    const pc_compat::ScarlettDescriptorReverseMap* revMap, uint8_t epKind) noexcept
{
    if (!revMap) {
        return 0ull;
    }
    using EpochKind = pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind;
    switch (static_cast<EpochKind>(epKind)) {
    case EpochKind::Texture:
        return revMap->TextureEvictionEpoch();
    case EpochKind::Buffer:
        return revMap->BufferEvictionEpoch();
    case EpochKind::Transient:
        return revMap->TransientEvictionEpoch();
    case EpochKind::Uav:
        return revMap->UavEvictionEpoch();
    case EpochKind::Global:
    default:
        return revMap->EvictionEpoch();
    }
}

// Checks ONLY the resource/UMA invalidation epochs relevant to cacheClass (1-3 atomics instead of 11).
inline bool AreSrvResourceEpochsValid(
    const ScarlettDevice* self, uint8_t cacheClass,
    UINT64 evictEp, UINT64 unmapEp, UINT64 invEp) noexcept
{
    switch (cacheClass) {
    case 1u: // tagged buffer SRV
    case 3u: // non-tagged registered buffer SRV
        // Registered/tagged buffer SRVs depend only on buffer create/materialize/destroy,
        // not on FlushGpuPageTableX umaUnmapEpoch.
        return invEp == g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire);
    case 2u: { // deferred UMA texture SRV (holds NO materialized GPU texture resource!)
        const UINT64 curUnmap = self->activePassShared
            ? self->activePassShared->umaUnmapEpoch.load(std::memory_order_acquire)
            : 0ull;
        return invEp == g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire) &&
               unmapEp == curUnmap;
    }
    default: { // eager/materialized texture SRV
        const UINT64 curUnmap = self->activePassShared
            ? self->activePassShared->umaUnmapEpoch.load(std::memory_order_acquire)
            : 0ull;
        return invEp == g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire) &&
               evictEp == (self->activePassShared
                               ? self->activePassShared->umaEvictionEpoch.load(std::memory_order_acquire)
                               : 0ull) &&
               unmapEp == curUnmap;
    }
    }
}

// Zero-lock fast check with O(1) epoch refresh for deferred UMA texture SRVs (cacheClass == 2)
// so unrelated page unmaps (FlushGpuPageTableX) or unrelated texture creates/destroys never
// wipe out cached deferred world texture descriptors.
inline bool VerifyOrRefreshSrvResourceEpochs(
    const ScarlettDevice* self, uint8_t cacheClass,
    const CanonicalSrvInputKey& key,
    UINT64& evictEp, UINT64& unmapEp, UINT64& invEp) noexcept
{
    if (AreSrvResourceEpochsValid(self, cacheClass, evictEp, unmapEp, invEp)) {
        return true;
    }
    if (cacheClass != 2u || key.isBuffer != 0u) {
        return false;
    }
    const UINT64 texTitleAddr = key.words[12];
    if (texTitleAddr == 0ull) {
        return false;
    }
    const UINT64 curTexInv = g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire);
    if (invEp != curTexInv) {
        if (self->resourceRegistry) {
            const auto viewDim = static_cast<D3D12_SRV_DIMENSION>(static_cast<UINT32>(key.words[7] >> 32u));
            const D3D12_RESOURCE_DIMENSION expectedDim = pc_compat::srv_backing::ExpectedResourceDim(viewDim);
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
            if (self->resourceRegistry->TryPeekAnyMetadata(texTitleAddr, meta, expectedDim) &&
                meta.exactBase && meta.desc.Dimension == expectedDim) {
                return false;
            }
        }
        invEp = curTexInv;
    }
    const UINT64 curUnmap = self->activePassShared
        ? self->activePassShared->umaUnmapEpoch.load(std::memory_order_acquire)
        : 0ull;
    if (unmapEp != curUnmap) {
        auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(texTitleAddr, 1u);
        bool resident = probe.readable || probe.state == MEM_RESERVE;
        if (!resident) {
            const UINT64 aliased = pc_compat::TranslateScarlettUmaAlias(texTitleAddr);
            if (aliased != texTitleAddr) {
                auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliased, 1u);
                resident = aliasProbe.readable || aliasProbe.state == MEM_RESERVE;
            }
        }
        if (!resident) {
            return false;
        }
        unmapEp = curUnmap;
    }
    return true;
}

// Zero-lock fast check when reverse-map tier epoch is unchanged; on unrelated eviction drift,
// verifies presence in the sharded reverse map (read-only shared_lock) and refreshes stampedEp
// so a single tier eviction never wipes out the entire slot/input cache.
inline bool VerifyOrRefreshRevMapEpoch(
    const pc_compat::ScarlettDescriptorReverseMap* revMap,
    uint8_t epKind,
    UINT64& stampedEp,
    const uint8_t* descBytes,
    UINT trackedBytes,
    pc_compat::DescriptorProvenanceKind expectedKind) noexcept
{
    const UINT64 curEp = CurRevMapEpochForKind(revMap, epKind);
    if (stampedEp == curEp) {
        return true;
    }
    if (!revMap || !descBytes || trackedBytes == 0u) {
        return false;
    }
    if (revMap->HasBytes(descBytes, trackedBytes, expectedKind)) {
        stampedEp = curEp;
        return true;
    }
    return false;
}

using pc_compat::descriptor_bridge_detail::LoadSrvSlotInvGen;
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

UINT64 RegistryEpoch(const ScarlettDevice* self) noexcept
{
    return self->resourceRegistry ? self->resourceRegistry->MutationEpoch() : 0u;
}

struct RawDescriptorWriteInput {
    const void* resource;
    const void* view;
    size_t resourceBytes;
    size_t viewBytes;
};

struct RawDescriptorWriteKey {
    std::array<uint8_t, 56> resource{};
    std::array<uint8_t, 64> view{};
    uint8_t resourceBytes = 0u;
    uint8_t viewBytes = 0u;

    void Store(RawDescriptorWriteInput input) noexcept
    {
        resourceBytes = static_cast<uint8_t>(input.resourceBytes);
        viewBytes = static_cast<uint8_t>(input.viewBytes);
        std::memcpy(resource.data(), input.resource, resourceBytes);
        std::memcpy(view.data(), input.view, viewBytes);
    }

    bool Matches(RawDescriptorWriteInput input) const noexcept
    {
        return resourceBytes == input.resourceBytes && viewBytes == input.viewBytes &&
            std::memcmp(resource.data(), input.resource, resourceBytes) == 0 &&
            std::memcmp(view.data(), input.view, viewBytes) == 0;
    }
};

struct DescriptorWriteMemoStamp {
    const void* registry;
    UINT64 registryEpoch;
    UINT64 heapEpoch;

    static DescriptorWriteMemoStamp Capture(const ScarlettDevice* self) noexcept
    {
        return {self->resourceRegistry.get(), RegistryEpoch(self), pc_compat::descriptor_bridge_detail::HeapGeneration()};
    }

    bool Matches(DescriptorWriteMemoStamp current) const noexcept
    {
        return registry == current.registry && (registryEpoch & 1u) == 0u &&
            registryEpoch == current.registryEpoch &&
            heapEpoch == current.heapEpoch;
    }
};

inline bool CanSkipSyntheticRewriteIfSlotMatches(
    SIZE_T destination, const uint8_t* expectedBytes, UINT trackedBytes,
    uint32_t slotInvGen) noexcept
{
    if (slotInvGen != 0u) {
        return false;
    }
    uint8_t curDestBytes[pc_compat::kMaxTrackedDescriptorBytes];
    return FastSehCopyCurrentProcessMemory(
               curDestBytes, reinterpret_cast<const void*>(destination), trackedBytes) &&
           std::memcmp(curDestBytes, expectedBytes, trackedBytes) == 0;
}

// Verifies in a single SEH frame that destination still holds the exact globally-unique
// synthetic token (expectedWord0, expectedTokenId) previously written via WriteSyntheticDescriptor
// (so heap.mirrorXboxCpu_==true, initialized_==kSlotStateSynthetic, HasMetaBit==false),
// and swaps in newTokenBytes directly without acquiring descriptors->mutex_ or FindCpu.
__declspec(noinline) bool TrySwapSyntheticTokenInPlaceSeh(
    SIZE_T destination,
    uint64_t expectedWord0,
    uint64_t expectedTokenId,
    const void* newTokenBytes,
    UINT trackedBytes) noexcept
{
    if (destination == 0u || !newTokenBytes ||
        trackedBytes < pc_compat::synthetic_descriptor::kMinSyntheticBytes ||
        trackedBytes > pc_compat::kMaxTrackedDescriptorBytes) {
        return false;
    }
    __try {
        uint64_t curWords[2]{};
        auto* const dstPtr = reinterpret_cast<uint8_t*>(destination);
        std::memcpy(curWords, dstPtr, sizeof(curWords));
        if (curWords[0] != expectedWord0 || curWords[1] != expectedTokenId) {
            return false;
        }
        uint64_t newWords[2]{};
        std::memcpy(newWords, newTokenBytes, sizeof(newWords));
        if (curWords[0] != newWords[0] || curWords[1] != newWords[1]) {
            std::memcpy(dstPtr, newTokenBytes, trackedBytes);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct LargeBufRangeHint {
    const void* registryPtr = nullptr;
    UINT64 mutationEpoch = 0ull;
    UINT64 baseAddress = 0ull;
    UINT64 endAddress = 0ull;
};
constexpr size_t kLargeBufRangeHintCount = 8u;

struct SyntheticMirrorSlotEntry {
    const ScarlettDevice* device = nullptr;
    const void* descriptorsPtr = nullptr;
    SIZE_T destination = 0u;
    uint64_t lastWord0 = 0ull;
    uint64_t lastTokenId = 0ull;
    uint32_t slotInvGen = 0u;
    UINT encodedStride = 0u;
    uint8_t stride = 0u;
    uint8_t valid = 0u;
};
constexpr size_t kSynthReadySlotCount = 8192u;

inline bool IsFastGuaranteedTypedBufferSrvFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
}

// Zero-AddRef metadata fast path for synthetic-eligible Buffer SRVs.
// Uses ScarlettResourceAddressRegistry::TryPeekAnyMetadata to avoid COM AddRef/Release
// contention across worker threads while preserving TransientFrameBufSrv tier isolation.
// For known >=64 MiB transient ring buffers (tracked via epoch-validated TLS range hints),
// goes directly to ResolveAny(titleAddr) in ONE stripe lock instead of TryPeek + ResolveAny.
inline std::array<LargeBufRangeHint, kLargeBufRangeHintCount>& GetLargeBufRangeHints() noexcept
{
    static thread_local std::array<LargeBufRangeHint, kLargeBufRangeHintCount> tlHints{};
    return tlHints;
}

inline bool MatchesKnownLargeBufHint(
    const pc_compat::ScarlettResourceAddressRegistry* reg, UINT64 titleAddr) noexcept
{
    if (!reg) {
        return false;
    }
    auto& tlHints = GetLargeBufRangeHints();
    const UINT64 curEp = reg->MutationEpoch();
    if ((curEp & 1ull) != 0ull) {
        return false;
    }
    for (const auto& h : tlHints) {
        if (h.registryPtr == reg && h.mutationEpoch == curEp &&
            titleAddr >= h.baseAddress && titleAddr < h.endAddress) {
            return true;
        }
    }
    return false;
}

inline void RecordKnownLargeBufHint(
    const pc_compat::ScarlettResourceAddressRegistry* reg,
    UINT64 baseAddress, UINT64 spanBytes) noexcept
{
    if (!reg || baseAddress == 0ull || spanBytes == 0ull || baseAddress > UINT64_MAX - spanBytes) {
        return;
    }
    auto& tlHints = GetLargeBufRangeHints();
    static thread_local uint32_t tlNext = 0u;
    const UINT64 curEp = reg->MutationEpoch();
    if ((curEp & 1ull) != 0ull) {
        return;
    }
    const UINT64 endAddress = baseAddress + spanBytes;
    for (auto& h : tlHints) {
        if (h.registryPtr == reg && h.baseAddress == baseAddress && h.endAddress == endAddress) {
            h.mutationEpoch = curEp;
            return;
        }
    }
    auto& dst = tlHints[tlNext++ & (kLargeBufRangeHintCount - 1u)];
    dst.registryPtr = reg;
    dst.mutationEpoch = curEp;
    dst.baseAddress = baseAddress;
    dst.endAddress = endAddress;
}

inline bool TryFastDecodeSyntheticBufferSrv(
    ScarlettDevice* self,
    const uint8_t* resBuf,
    uint8_t resRead,
    const uint8_t* viewBuf,
    pc_compat::ScarlettDescriptorBridge::NativeSrv& outView,
    pc_compat::ScarlettSrvBackingResolver::DecodedBufferMeta& outMeta,
    UINT& outKnownNativeWidth) noexcept
{
    outKnownNativeWidth = 0u;
    if (!self || !self->resourceRegistry || !self->srvBacking || resRead < 24u) {
        return false;
    }
    if (ReadLeU32(resBuf, 0x00u) != static_cast<UINT32>(D3D12_RESOURCE_DIMENSION_BUFFER) ||
        ReadLeU32(viewBuf, 0x04u) != static_cast<UINT32>(D3D12_SRV_DIMENSION_BUFFER)) {
        return false;
    }
    const UINT64 titleAddr = ReadLeU64(viewBuf, 0x28u);
    const UINT numElements = ReadLeU32(viewBuf, 0x18u);
    if (titleAddr == 0ull || numElements == 0u) {
        return false;
    }
    const UINT64 resByteSize = ReadLeU64(resBuf, 0x10u);
    const auto rawViewFmt = static_cast<DXGI_FORMAT>(ReadLeU32(viewBuf, 0x00u));
    const UINT mapping = SanitizeSrvComponentMapping(ReadLeU32(viewBuf, 0x08u));
    const UINT64 firstElement = ReadLeU64(viewBuf, 0x10u);
    const UINT stride = ReadLeU32(viewBuf, 0x1Cu);
    const auto flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(ReadLeU32(viewBuf, 0x20u));

    DXGI_FORMAT viewFmt = pc_compat::srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    UINT elemBytes = 0u;
    UINT effectiveStride = 0u;
    D3D12_BUFFER_SRV_FLAGS effectiveFlags = D3D12_BUFFER_SRV_FLAG_NONE;
    if ((flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) {
        if (viewFmt != DXGI_FORMAT_R32_TYPELESS || stride != 0u) {
            return false;
        }
        elemBytes = 4u;
        effectiveStride = 0u;
        effectiveFlags = D3D12_BUFFER_SRV_FLAG_RAW;
    } else if (viewFmt == DXGI_FORMAT_UNKNOWN) {
        if (!stride || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
            return false;
        }
        elemBytes = stride;
        effectiveStride = stride;
        effectiveFlags = D3D12_BUFFER_SRV_FLAG_NONE;
    } else {
        if (stride != 0u) {
            return false;
        }
        if (pc_compat::srv_backing::IsTypelessFormat(viewFmt)) {
            viewFmt = pc_compat::srv_backing::DefaultTypedSrvForTypeless(viewFmt);
        }
        elemBytes = pc_compat::srv_backing::TypedBufferElementBytes(viewFmt);
        if (!elemBytes || !IsFastGuaranteedTypedBufferSrvFormat(viewFmt)) {
            return false;
        }
        effectiveStride = 0u;
        effectiveFlags = D3D12_BUFFER_SRV_FLAG_NONE;
    }

    if (firstElement > UINT64_MAX - static_cast<UINT64>(numElements)) {
        return false;
    }
    const UINT64 endElement = firstElement + static_cast<UINT64>(numElements);
    if (endElement > UINT64_MAX / elemBytes) {
        return false;
    }
    const UINT64 viewRequiredBytes = endElement * static_cast<UINT64>(elemBytes);
    constexpr UINT64 kTransientFrameBufMinBytes = 64ull * 1024ull * 1024ull;

    // Single-lock fast path for dynamic sub-views inside known >=64 MiB frame ring buffers:
    // skips TryPeekAnyMetadata (stripe lock #1 + largeSpans_ scan) and goes directly to
    // ResolveAny(titleAddr) (1 stripe lock total, exact bucketTable_ + largeSpans_ priority).
    if (resByteSize < kTransientFrameBufMinBytes &&
        effectiveStride != 48u &&
        MatchesKnownLargeBufHint(self->resourceRegistry.get(), titleAddr)) {
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        pc_compat::ScarlettResourceAddressRegistry::ResolveOptions resolveOpts{};
        resolveOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        resolveOpts.includeProxy = false;
        resolveOpts.includeNative = true;
        if (self->resourceRegistry->ResolveAny(titleAddr, resolved, resolveOpts) &&
            resolved.native &&
            resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            !(resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
            (resolved.offset % elemBytes) == 0ull &&
            resolved.offset <= resolved.desc.Width &&
            viewRequiredBytes <= resolved.desc.Width - resolved.offset) {
            const bool keepNative = (resolved.desc.Width >= kTransientFrameBufMinBytes);
            if (keepNative) {
                outView.resource = std::move(resolved.native);
            } else {
                outView.resource.Reset();
            }
            outView.useDefaultDesc = false;
            outView.desc.Format = viewFmt;
            outView.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            outView.desc.Shader4ComponentMapping = mapping;
            outView.desc.Buffer = {
                firstElement + (resolved.offset / elemBytes),
                numElements,
                effectiveStride,
                effectiveFlags,
            };
            outMeta = {
                titleAddr,
                resByteSize,
                firstElement,
                numElements,
                effectiveStride,
                static_cast<UINT>(effectiveFlags),
                resolved.offset,
                !keepNative,
            };
            outKnownNativeWidth = static_cast<UINT>(
                (std::min)(resolved.desc.Width, static_cast<UINT64>(UINT_MAX)));
            return true;
        }
    }

    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
    const bool metaFound = self->resourceRegistry->TryPeekAnyMetadata(
        titleAddr, meta, D3D12_RESOURCE_DIMENSION_BUFFER);
    if (metaFound && meta.hasNative &&
        meta.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        !(meta.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
        (meta.offset % elemBytes) == 0ull &&
        meta.offset <= meta.desc.Width &&
        viewRequiredBytes <= meta.desc.Width - meta.offset) {
        if (meta.desc.Width >= kTransientFrameBufMinBytes && meta.baseAddress != 0ull) {
            RecordKnownLargeBufHint(self->resourceRegistry.get(), meta.baseAddress, meta.desc.Width);
        }
        const bool needNativeForTransientTier =
            (meta.desc.Width >= kTransientFrameBufMinBytes &&
             resByteSize < kTransientFrameBufMinBytes &&
             effectiveStride != 48u);
        if (needNativeForTransientTier) {
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions resolveOpts{};
            resolveOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            resolveOpts.includeProxy = false;
            resolveOpts.includeNative = true;
            // Probe resourceRegistry by meta.baseAddress first so per-frame dynamic offsets
            // inside a >=64 MiB ring buffer hit resourceRegistry's TLS addrSets cache in O(1)
            // instead of scanning largeSpans_ on every unique titleAddr.
            bool resolvedOk = false;
            UINT64 resolvedOffset = meta.offset;
            if (meta.baseAddress != 0ull &&
                self->resourceRegistry->ResolveAny(meta.baseAddress, resolved, resolveOpts) &&
                resolved.native &&
                resolved.exactBase &&
                resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                resolved.desc.Width == meta.desc.Width &&
                (resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) {
                resolvedOk = true;
            } else if (self->resourceRegistry->ResolveAny(titleAddr, resolved, resolveOpts) &&
                       resolved.native &&
                       resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                       (resolved.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
                       (resolved.offset % elemBytes) == 0ull &&
                       resolved.offset <= resolved.desc.Width &&
                       viewRequiredBytes <= resolved.desc.Width - resolved.offset) {
                resolvedOffset = resolved.offset;
                resolvedOk = true;
            }
            if (!resolvedOk) {
                return false;
            }
            outView.resource = std::move(resolved.native);
            outView.useDefaultDesc = false;
            outView.desc.Format = viewFmt;
            outView.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            outView.desc.Shader4ComponentMapping = mapping;
            outView.desc.Buffer = {
                firstElement + (resolvedOffset / elemBytes),
                numElements,
                effectiveStride,
                effectiveFlags,
            };
            outMeta = {
                titleAddr,
                resByteSize,
                firstElement,
                numElements,
                effectiveStride,
                static_cast<UINT>(effectiveFlags),
                resolvedOffset,
                false,
            };
            outKnownNativeWidth = static_cast<UINT>(
                (std::min)(resolved.desc.Width, static_cast<UINT64>(UINT_MAX)));
            return true;
        }
        outView.resource.Reset();
        outView.useDefaultDesc = false;
        outView.desc.Format = viewFmt;
        outView.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        outView.desc.Shader4ComponentMapping = mapping;
        outView.desc.Buffer = {
            firstElement + (meta.offset / elemBytes),
            numElements,
            effectiveStride,
            effectiveFlags,
        };
        outMeta = {
            titleAddr,
            resByteSize,
            firstElement,
            numElements,
            effectiveStride,
            static_cast<UINT>(effectiveFlags),
            meta.offset,
            true,
        };
        outKnownNativeWidth = static_cast<UINT>(
            (std::min)(meta.desc.Width, static_cast<UINT64>(UINT_MAX)));
        return true;
    }

    if ((!metaFound ||
         (!meta.hasNative && meta.hasProxy && meta.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) &&
        self->srvBacking->LazyBufferSrvs()) {
        outView.resource.Reset();
        outView.useDefaultDesc = false;
        outView.desc.Format = viewFmt;
        outView.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        outView.desc.Shader4ComponentMapping = mapping;
        outView.desc.Buffer = {firstElement, numElements, effectiveStride, effectiveFlags};
        outMeta = {
            titleAddr,
            resByteSize,
            firstElement,
            numElements,
            effectiveStride,
            static_cast<UINT>(effectiveFlags),
            0ull,
            true,
        };
        outKnownNativeWidth = static_cast<UINT>(
            (std::min)(resByteSize, static_cast<UINT64>(UINT_MAX)));
        return true;
    }
    return false;
}

constexpr size_t kSrvInputSetCount = 4096u;
constexpr size_t kSrvInputWays = 2u;
constexpr size_t kSrvRevCacheSize = 2048u;

struct SrvInputMemoEntry {
    DescriptorWriteMemoStamp stamp{};
    const ScarlettDevice* device = nullptr;
    const void* desktopPtr = nullptr;
    const void* descriptorsPtr = nullptr;
    const void* srvBackingPtr = nullptr;
    const void* revMapPtr = nullptr;
    ID3D12Resource* tagResource = nullptr;
    SIZE_T lastNativeCpu = 0u;
    UINT64 keyHash = 0ull;
    UINT64 tagCreationEpoch = 0ull;
    UINT64 evictionEpoch = 0ull;
    UINT64 unmapEpoch = 0ull;
    UINT64 srvInvEpoch = 0ull;
    UINT64 revMapEvictEp = 0ull;
    D3D12_SHADER_RESOURCE_VIEW_DESC nativeSrvDesc{};
    UINT encodedStride = 0u;
    CanonicalSrvInputKey key{};
    std::array<uint8_t, pc_compat::kMaxTrackedDescriptorBytes> descBytes{};
    uint8_t descLen = 0u;
    uint8_t valid = 0u;
    uint8_t cacheClass = 0u; // 0=eagerTex, 1=taggedBuf, 2=deferredTex, 3=nonTaggedBuf
    uint8_t revMapEpochKind = 0u;
    uint8_t isSynthetic = 0u;
    uint8_t isUmaTexture = 0u;
    uint16_t umaEffectiveMips = 0u;
    UINT umaCreateFormat = 0u;
    UINT umaScarlettFormat = 0u;
    UINT umaLayout = 0u;
};

struct SrvInputMemoSet {
    std::array<SrvInputMemoEntry, kSrvInputWays> ways{};
    uint8_t nextVictim = 0u;
};

struct SrvRevMapMemoEntry {
    const void* revMapPtr = nullptr;
    UINT64 evictionEpoch = 0ull;
    UINT64 unmapEpoch = 0ull;
    UINT64 srvInvEpoch = 0ull;
    UINT64 revMapEvictEp = 0ull;
    UINT64 provSig = 0ull;
    const ID3D12Resource* resourcePtr = nullptr;
    UINT64 addr = 0ull;
    UINT64 firstElem = 0ull;
    UINT numElems = 0u;
    UINT stride = 0u;
    UINT compMapping = 0u;
    uint32_t minLodBits = 0u;
    uint8_t descLen = 0u;
    uint8_t flagsByte = 0u;
    uint8_t cacheClass = 0u;
    uint8_t revMapEpochKind = 0u;
    uint16_t fmtDim = 0u;
    std::array<uint8_t, pc_compat::kMaxTrackedDescriptorBytes> descBytes{};
};

// L2 cross-thread lock-sharded content cache for synthetic SRV tokens (classes 1, 2, 3).
// Holds ZERO raw ID3D12Resource* pointers (zero UAF risk, zero VRAM retention).
struct SharedSrvContentEntry {
    DescriptorWriteMemoStamp stamp{};
    const ScarlettDevice* device = nullptr;
    const void* desktopPtr = nullptr;
    const void* descriptorsPtr = nullptr;
    const void* srvBackingPtr = nullptr;
    const void* revMapPtr = nullptr;
    UINT64 keyHash = 0ull;
    UINT64 evictionEpoch = 0ull;
    UINT64 unmapEpoch = 0ull;
    UINT64 srvInvEpoch = 0ull;
    UINT64 revMapEvictEp = 0ull;
    CanonicalSrvInputKey key{};
    UINT encodedStride = 0u;
    std::array<uint8_t, pc_compat::kMaxTrackedDescriptorBytes> descBytes{};
    uint8_t descLen = 0u;
    uint8_t valid = 0u;
    uint8_t cacheClass = 0u;
    uint8_t revMapEpochKind = 0u;
};

class SharedSrvContentCache {
public:
    static constexpr size_t kShardCount = 128u;
    static constexpr size_t kSetsPerShard = 128u;
    static constexpr size_t kWays = 2u;

    struct SrwSharedGuard {
        SRWLOCK& lock;
        explicit SrwSharedGuard(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockShared(&lock); }
        ~SrwSharedGuard() noexcept { ReleaseSRWLockShared(&lock); }
        SrwSharedGuard(const SrwSharedGuard&) = delete;
        SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
    };

    struct SrwExclusiveGuard {
        SRWLOCK& lock;
        explicit SrwExclusiveGuard(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockExclusive(&lock); }
        ~SrwExclusiveGuard() noexcept { ReleaseSRWLockExclusive(&lock); }
        SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
        SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
    };

    struct Set {
        std::array<SharedSrvContentEntry, kWays> ways{};
        uint8_t nextVictim = 0u;
    };

#pragma warning(push)
#pragma warning(disable : 4324)
    struct alignas(64) Shard {
        mutable SRWLOCK mutex = SRWLOCK_INIT;
        // Lock-free per-set 16-bit tag pair (way0 | (way1 << 16)): eliminates >99.99% of
        // SRWLOCK acquisitions on transient buffer SRV misses (vs saturated 64-bit shard bloom).
        std::array<std::atomic<uint32_t>, kSetsPerShard> setTags{};
        std::array<Set, kSetsPerShard> sets{};
    };
#pragma warning(pop)

    static uint16_t MakeTag16(UINT64 keyHash) noexcept
    {
        const uint16_t t = static_cast<uint16_t>((keyHash >> 20u) ^ (keyHash >> 36u));
        return (t != 0u) ? t : 1u;
    }

    static SharedSrvContentCache* Instance() noexcept
    {
        static std::atomic<SharedSrvContentCache*> s_inst{nullptr};
        SharedSrvContentCache* p = s_inst.load(std::memory_order_acquire);
        if (p) {
            return p;
        }
        auto* created = new (std::nothrow) SharedSrvContentCache();
        if (!created) {
            return nullptr;
        }
        SharedSrvContentCache* expected = nullptr;
        if (!s_inst.compare_exchange_strong(expected, created, std::memory_order_acq_rel)) {
            delete created;
            return expected;
        }
        return created;
    }

    bool Lookup(const ScarlettDevice* self,
                UINT64 keyHash,
                const CanonicalSrvInputKey& key,
                UINT trackedBytes,
                SharedSrvContentEntry& outHit) const noexcept
    {
        if (totalInserted_.load(std::memory_order_relaxed) == 0ull) {
            return false;
        }
        const size_t shardIdx = static_cast<size_t>(keyHash) & (kShardCount - 1u);
        const size_t setIdx = static_cast<size_t>(keyHash >> 7u) & (kSetsPerShard - 1u);
        const Shard& shard = shards_[shardIdx];
        const uint16_t wantTag = MakeTag16(keyHash);
        const uint32_t tagPair = shard.setTags[setIdx].load(std::memory_order_acquire);
        if (static_cast<uint16_t>(tagPair & 0xFFFFu) != wantTag &&
            static_cast<uint16_t>(tagPair >> 16u) != wantTag) {
            return false;
        }
        struct LocalSrwSharedGuard {
            SRWLOCK& l;
            explicit LocalSrwSharedGuard(SRWLOCK& lk) noexcept : l(lk) { AcquireSRWLockShared(&l); }
            ~LocalSrwSharedGuard() noexcept { ReleaseSRWLockShared(&l); }
            LocalSrwSharedGuard(const LocalSrwSharedGuard&) = delete;
            LocalSrwSharedGuard& operator=(const LocalSrwSharedGuard&) = delete;
        } lock(shard.mutex);
        const Set& set = shard.sets[setIdx];
        const void* const desktopPtr = self->desktop.Get();
        const void* const descPtr = self->descriptors.get();
        const void* const backingPtr = self->srvBacking.get();
        const void* const revPtr = self->descriptorReverseMap.get();
        for (size_t w = 0u; w < kWays; ++w) {
            const auto& e = set.ways[w];
            if (e.valid != 0u &&
                e.keyHash == keyHash &&
                e.device == self &&
                e.desktopPtr == desktopPtr &&
                e.descriptorsPtr == descPtr &&
                e.srvBackingPtr == backingPtr &&
                e.revMapPtr == revPtr &&
                e.descLen == static_cast<uint8_t>(trackedBytes) &&
                CanonicalSrvKeysEqual(e.key, key)) {
                outHit = e;
                return true;
            }
        }
        return false;
    }

    void Insert(const SharedSrvContentEntry& entry) noexcept
    {
        const size_t shardIdx = static_cast<size_t>(entry.keyHash) & (kShardCount - 1u);
        const size_t setIdx = static_cast<size_t>(entry.keyHash >> 7u) & (kSetsPerShard - 1u);
        Shard& shard = shards_[shardIdx];
        const uint16_t tag = MakeTag16(entry.keyHash);
        struct LocalSrwExclusiveGuard {
            SRWLOCK& l;
            explicit LocalSrwExclusiveGuard(SRWLOCK& lk) noexcept : l(lk) { AcquireSRWLockExclusive(&l); }
            ~LocalSrwExclusiveGuard() noexcept { ReleaseSRWLockExclusive(&l); }
            LocalSrwExclusiveGuard(const LocalSrwExclusiveGuard&) = delete;
            LocalSrwExclusiveGuard& operator=(const LocalSrwExclusiveGuard&) = delete;
        } lock(shard.mutex);
        Set& set = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            auto& e = set.ways[w];
            if (e.valid == 0u ||
                (e.keyHash == entry.keyHash &&
                 e.device == entry.device &&
                 e.revMapPtr == entry.revMapPtr &&
                 CanonicalSrvKeysEqual(e.key, entry.key))) {
                e = entry;
                const uint32_t oldPair = shard.setTags[setIdx].load(std::memory_order_relaxed);
                const uint32_t newPair = (w == 0u)
                    ? ((oldPair & 0xFFFF0000u) | static_cast<uint32_t>(tag))
                    : ((oldPair & 0x0000FFFFu) | (static_cast<uint32_t>(tag) << 16u));
                shard.setTags[setIdx].store(newPair, std::memory_order_release);
                totalInserted_.fetch_add(1ull, std::memory_order_relaxed);
                return;
            }
        }
        const size_t victim = static_cast<size_t>(set.nextVictim) & (kWays - 1u);
        set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
        set.ways[victim] = entry;
        const uint32_t oldPair = shard.setTags[setIdx].load(std::memory_order_relaxed);
        const uint32_t newPair = (victim == 0u)
            ? ((oldPair & 0xFFFF0000u) | static_cast<uint32_t>(tag))
            : ((oldPair & 0x0000FFFFu) | (static_cast<uint32_t>(tag) << 16u));
        shard.setTags[setIdx].store(newPair, std::memory_order_release);
        totalInserted_.fetch_add(1ull, std::memory_order_relaxed);
    }

private:
    std::atomic<uint64_t> totalInserted_{0ull};
    std::array<Shard, kShardCount> shards_{};
};

// Thread-local pointer-only width cache for registered native buffer resources so
// WriteShaderResourceViewX avoids redundant COM ID3D12Resource::GetDesc() calls on
// every bufInterval sub-range write. Cached pointer is NEVER dereferenced.
struct BufWidthMemoEntry {
    const ID3D12Resource* ptr = nullptr;
    UINT64 bufInvEpoch = 0ull;
    UINT width = 0u;
};
constexpr size_t kBufWidthCacheSize = 64u;

// Thread-local pointer-only texture desc cache keyed by (ID3D12Resource*, texInvEpoch) so
// WriteShaderResourceViewX / WriteUnorderedAccessViewX skip repeated COM GetDesc() calls.
// Cached pointer is NEVER dereferenced.
struct TexDescMemoEntry {
    const ID3D12Resource* ptr = nullptr;
    UINT64 texInvEpoch = 0ull;
    D3D12_RESOURCE_DESC desc{};
};
constexpr size_t kTexDescCacheSize = 128u;

// Thread-local advisory hint for 64 KiB descriptor pages that recently returned S_FALSE
// from WriteSyntheticDescriptor (non-mirrored CPU staging heaps). Skips global synthetic
// token atomic increment and redundant descriptors->mutex_ lookup for 255 calls before
// re-probing. Falling back to native CreateShaderResourceView is always 100% safe.
struct NonMirroredPageHint {
    const void* descriptorsPtr = nullptr;
    UINT64 page64K = 0ull;
    uint16_t skipCountdown = 0u;
};
constexpr size_t kNonMirroredHintSize = 16u;

constexpr size_t kTranslatedSrvL1SetCount = 512u;
constexpr size_t kTranslatedSrvL1Ways = 2u;

enum class TranslatedSrvMemoKind : uint8_t {
    None = 0u,
    DeferredUmaTex = 1u,
    ImmutableUmaBcTex = 2u,
    RegisteredNativeTex = 3u,
    RegisteredNativeBuf = 4u,
    UmaBuf = 5u,
    NullSrv = 6u,
};

struct TranslatedSrvMemoEntry {
    const ScarlettDevice* device = nullptr;
    const void* desktopPtr = nullptr;
    const void* descriptorsPtr = nullptr;
    const void* srvBackingPtr = nullptr;
    UINT64 keyHash = 0ull;
    UINT64 heapEpoch = 0ull;
    UINT64 invEpoch = 0ull;
    UINT64 evictionEpoch = 0ull;
    UINT64 mappingEpoch = 0ull;
    UINT64 unmapEpoch = 0ull;
    UINT64 umaCpuAddr = 0ull;
    UINT64 umaCopyBytes = 0ull;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    uint64_t slabOwnerEpoch = 0ull;
    uint64_t slabGen = 0ull;
    uint32_t slabIdx = 0u;
    uint8_t slabIsDynamic = 0u;
    uint8_t isSlab = 0u;
    uint8_t bypassedRegisteredDefault = 0u;
    uint8_t descLen = 0u;
    uint8_t isMirrorToken = 0u;
    uint8_t kind = 0u;
    uint8_t valid = 0u;
    CanonicalSrvInputKey key{};
    std::array<uint8_t, pc_compat::kMaxTrackedDescriptorBytes> destBytes{};
    pc_compat::ScarlettDescriptorBridge::DeferredUmaTexMirrorDesc deferredDesc{};
    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrvDesc{};
};

struct TranslatedSrvMemoSet {
    std::array<TranslatedSrvMemoEntry, kTranslatedSrvL1Ways> ways{};
    uint8_t nextVictim = 0u;
};

// Cross-thread 64-way SRWLOCK-sharded content-keyed SRV cache for TranslatedOnlyMode.
// Stores zero ComPtr<ID3D12Resource> references (validates liveness via CpuMirrorToken
// InspectCpuMirrorSrv, slab generation, or O(1) epoch refresh) so eviction/reclaim is never blocked.
class SharedTranslatedSrvCache final {
public:
    static constexpr size_t kShardCount = 64u;
    static constexpr size_t kSetsPerShard = 32u;
    static constexpr size_t kWays = 2u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);
    static_assert((kSetsPerShard & (kSetsPerShard - 1u)) == 0u);

    struct Set {
        std::array<TranslatedSrvMemoEntry, kWays> ways{};
        uint8_t nextVictim = 0u;
    };

#pragma warning(push)
#pragma warning(disable : 4324)
    struct alignas(64) Shard {
        mutable SRWLOCK mutex = SRWLOCK_INIT;
        std::array<std::atomic<uint32_t>, kSetsPerShard> setTags{};
        std::array<Set, kSetsPerShard> sets{};
    };
#pragma warning(pop)

    static uint16_t MakeTag16(UINT64 keyHash) noexcept
    {
        const uint16_t t = static_cast<uint16_t>((keyHash >> 20u) ^ (keyHash >> 36u));
        return (t != 0u) ? t : 1u;
    }

    static SharedTranslatedSrvCache* Instance() noexcept
    {
        static std::atomic<SharedTranslatedSrvCache*> s_inst{nullptr};
        SharedTranslatedSrvCache* p = s_inst.load(std::memory_order_acquire);
        if (p) {
            return p;
        }
        auto* created = new (std::nothrow) SharedTranslatedSrvCache();
        if (!created) {
            return nullptr;
        }
        SharedTranslatedSrvCache* expected = nullptr;
        if (!s_inst.compare_exchange_strong(expected, created, std::memory_order_acq_rel)) {
            delete created;
            return expected;
        }
        return created;
    }

    bool Lookup(const ScarlettDevice* self,
                UINT64 keyHash,
                const CanonicalSrvInputKey& key,
                UINT trackedBytes,
                TranslatedSrvMemoEntry& outHit) const noexcept
    {
        if (totalInserted_.load(std::memory_order_relaxed) == 0ull) {
            return false;
        }
        const size_t shardIdx = static_cast<size_t>(keyHash) & (kShardCount - 1u);
        const size_t setIdx = static_cast<size_t>(keyHash >> 6u) & (kSetsPerShard - 1u);
        const Shard& shard = shards_[shardIdx];
        const uint16_t wantTag = MakeTag16(keyHash);
        const uint32_t tagPair = shard.setTags[setIdx].load(std::memory_order_acquire);
        if (static_cast<uint16_t>(tagPair & 0xFFFFu) != wantTag &&
            static_cast<uint16_t>(tagPair >> 16u) != wantTag) {
            return false;
        }
        struct LocalSrwSharedGuard {
            SRWLOCK& l;
            explicit LocalSrwSharedGuard(SRWLOCK& lk) noexcept : l(lk) { AcquireSRWLockShared(&l); }
            ~LocalSrwSharedGuard() noexcept { ReleaseSRWLockShared(&l); }
            LocalSrwSharedGuard(const LocalSrwSharedGuard&) = delete;
            LocalSrwSharedGuard& operator=(const LocalSrwSharedGuard&) = delete;
        } lock(shard.mutex);
        const Set& set = shard.sets[setIdx];
        const void* const desktopPtr = self->desktop.Get();
        const void* const descPtr = self->descriptors.get();
        const void* const backingPtr = self->srvBacking.get();
        for (size_t w = 0u; w < kWays; ++w) {
            const auto& e = set.ways[w];
            if (e.valid != 0u &&
                e.keyHash == keyHash &&
                e.device == self &&
                e.desktopPtr == desktopPtr &&
                e.descriptorsPtr == descPtr &&
                e.srvBackingPtr == backingPtr &&
                e.descLen == static_cast<uint8_t>(trackedBytes) &&
                CanonicalSrvKeysEqual(e.key, key)) {
                outHit = e;
                return true;
            }
        }
        return false;
    }

    void Insert(const TranslatedSrvMemoEntry& entry) noexcept
    {
        const size_t shardIdx = static_cast<size_t>(entry.keyHash) & (kShardCount - 1u);
        const size_t setIdx = static_cast<size_t>(entry.keyHash >> 6u) & (kSetsPerShard - 1u);
        Shard& shard = shards_[shardIdx];
        const uint16_t tag = MakeTag16(entry.keyHash);
        struct LocalSrwExclusiveGuard {
            SRWLOCK& l;
            explicit LocalSrwExclusiveGuard(SRWLOCK& lk) noexcept : l(lk) { AcquireSRWLockExclusive(&l); }
            ~LocalSrwExclusiveGuard() noexcept { ReleaseSRWLockExclusive(&l); }
            LocalSrwExclusiveGuard(const LocalSrwExclusiveGuard&) = delete;
            LocalSrwExclusiveGuard& operator=(const LocalSrwExclusiveGuard&) = delete;
        } lock(shard.mutex);
        Set& set = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            auto& e = set.ways[w];
            if (e.valid == 0u ||
                (e.keyHash == entry.keyHash &&
                 e.device == entry.device &&
                 CanonicalSrvKeysEqual(e.key, entry.key))) {
                e = entry;
                const uint32_t oldPair = shard.setTags[setIdx].load(std::memory_order_relaxed);
                const uint32_t newPair = (w == 0u)
                    ? ((oldPair & 0xFFFF0000u) | static_cast<uint32_t>(tag))
                    : ((oldPair & 0x0000FFFFu) | (static_cast<uint32_t>(tag) << 16u));
                shard.setTags[setIdx].store(newPair, std::memory_order_release);
                totalInserted_.fetch_add(1ull, std::memory_order_relaxed);
                return;
            }
        }
        const size_t victim = static_cast<size_t>(set.nextVictim) & (kWays - 1u);
        set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
        set.ways[victim] = entry;
        const uint32_t oldPair = shard.setTags[setIdx].load(std::memory_order_relaxed);
        const uint32_t newPair = (victim == 0u)
            ? ((oldPair & 0xFFFF0000u) | static_cast<uint32_t>(tag))
            : ((oldPair & 0x0000FFFFu) | (static_cast<uint32_t>(tag) << 16u));
        shard.setTags[setIdx].store(newPair, std::memory_order_release);
        totalInserted_.fetch_add(1ull, std::memory_order_relaxed);
    }

private:
    std::array<Shard, kShardCount> shards_{};
    std::atomic<UINT64> totalInserted_{0ull};
};

inline bool IsEligibleTranslatedOnlyBcSrvInput(
    const uint8_t* resBuf, uint8_t resRead,
    const uint8_t* viewBuf, uint8_t viewRead) noexcept
{
    if (!resBuf || !viewBuf || resRead < 56u || viewRead < 48u) {
        return false;
    }
    const UINT32 resDim = ReadLeU32(resBuf, 0x00u);
    if (resDim != static_cast<UINT32>(D3D12_RESOURCE_DIMENSION_TEXTURE2D) &&
        resDim != static_cast<UINT32>(D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
        return false;
    }
    const UINT32 viewDim = ReadLeU32(viewBuf, 0x04u);
    if (viewDim < static_cast<UINT32>(D3D12_SRV_DIMENSION_TEXTURE2D) ||
        viewDim > static_cast<UINT32>(D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) ||
        viewDim == static_cast<UINT32>(D3D12_SRV_DIMENSION_TEXTURE2DMS) ||
        viewDim == static_cast<UINT32>(D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY)) {
        return false;
    }
    if (ReadLeU64(viewBuf, 0x28u) == 0ull) {
        return false;
    }
    const DXGI_FORMAT viewFmt = pc_compat::srv_backing::TranslateScarlettSrvFormat(
        static_cast<DXGI_FORMAT>(ReadLeU32(viewBuf, 0x00u)));
    const DXGI_FORMAT resFmt = pc_compat::srv_backing::TranslateScarlettSrvFormat(
        static_cast<DXGI_FORMAT>(ReadLeU32(resBuf, 0x20u)));
    if (viewFmt == DXGI_FORMAT_UNKNOWN && resFmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    if (viewFmt != DXGI_FORMAT_UNKNOWN && !pc_compat::srv_backing::IsBlockCompressedFormat(viewFmt)) {
        return false;
    }
    if (resFmt != DXGI_FORMAT_UNKNOWN && !pc_compat::srv_backing::IsBlockCompressedFormat(resFmt)) {
        return false;
    }
    return true;
}

struct SrvThreadLocalCaches {
    std::unique_ptr<std::array<SrvInputMemoSet, kSrvInputSetCount>> inputCache;
    std::unique_ptr<std::array<SrvRevMapMemoEntry, kSrvRevCacheSize>> revCache;
    std::unique_ptr<std::array<SyntheticMirrorSlotEntry, kSynthReadySlotCount>> synthReadySlots;
    std::unique_ptr<std::array<TranslatedSrvMemoSet, kTranslatedSrvL1SetCount>> translatedSrvCache;
    std::array<BufWidthMemoEntry, kBufWidthCacheSize> bufWidthCache{};
    std::array<TexDescMemoEntry, kTexDescCacheSize> texDescCache{};
    std::array<NonMirroredPageHint, kNonMirroredHintSize> nonMirroredHints{};
    const ID3D12Device* cbvSrvIncDesktop = nullptr;
    UINT cachedCbvSrvInc = 0u;
};

inline SrvThreadLocalCaches& GetSrvThreadLocalCaches() noexcept
{
    static thread_local SrvThreadLocalCaches tl{};
    return tl;
}

inline UINT GetCachedCbvSrvDescriptorBytes(
    SrvThreadLocalCaches& tl, const ScarlettDevice* self) noexcept
{
    if (!self) {
        return 0u;
    }
    if (self->descriptorReverseMap) {
        return self->descriptorReverseMap->DescriptorBytes();
    }
    const ID3D12Device* const dev = self->desktop.Get();
    if (!dev) {
        return 0u;
    }
    if (tl.cbvSrvIncDesktop == dev && tl.cachedCbvSrvInc != 0u) {
        return tl.cachedCbvSrvInc;
    }
    const UINT inc = self->desktop->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    tl.cbvSrvIncDesktop = dev;
    tl.cachedCbvSrvInc = inc;
    return inc;
}

inline UINT GetCachedNativeBufferWidth(
    SrvThreadLocalCaches& tl, ID3D12Resource* res, UINT64 curBufInvEpoch) noexcept
{
    if (!res) {
        return 0u;
    }
    const size_t idx =
        static_cast<size_t>((reinterpret_cast<uintptr_t>(res) >> 6u) ^ (reinterpret_cast<uintptr_t>(res) >> 13u)) &
        (kBufWidthCacheSize - 1u);
    auto& e = tl.bufWidthCache[idx];
    if (e.ptr == res && e.bufInvEpoch == curBufInvEpoch) {
        return e.width;
    }
    const D3D12_RESOURCE_DESC rdesc = res->GetDesc();
    const UINT w = static_cast<UINT>((std::min)(rdesc.Width, static_cast<UINT64>(UINT_MAX)));
    e.ptr = res;
    e.bufInvEpoch = curBufInvEpoch;
    e.width = w;
    return w;
}

inline D3D12_RESOURCE_DESC GetCachedNativeTextureDesc(
    SrvThreadLocalCaches& tl, ID3D12Resource* res, UINT64 curTexInvEpoch) noexcept
{
    if (!res) {
        return D3D12_RESOURCE_DESC{};
    }
    const size_t idx =
        static_cast<size_t>((reinterpret_cast<uintptr_t>(res) >> 6u) ^ (reinterpret_cast<uintptr_t>(res) >> 13u)) &
        (kTexDescCacheSize - 1u);
    auto& e = tl.texDescCache[idx];
    if (e.ptr == res && e.texInvEpoch == curTexInvEpoch) {
        return e.desc;
    }
    const D3D12_RESOURCE_DESC rdesc = res->GetDesc();
    e.ptr = res;
    e.texInvEpoch = curTexInvEpoch;
    e.desc = rdesc;
    return rdesc;
}

inline bool ShouldSkipSyntheticProbeForDest(
    SrvThreadLocalCaches& tl, const void* descriptorsPtr, SIZE_T destination) noexcept
{
    const UINT64 page = static_cast<UINT64>(destination) >> 16u;
    const size_t idx = static_cast<size_t>(page ^ (page >> 4u)) & (kNonMirroredHintSize - 1u);
    auto& h = tl.nonMirroredHints[idx];
    if (h.descriptorsPtr == descriptorsPtr && h.page64K == page && h.skipCountdown > 0u) {
        --h.skipCountdown;
        return true;
    }
    return false;
}

inline void RecordNonMirroredDestHint(
    SrvThreadLocalCaches& tl, const void* descriptorsPtr, SIZE_T destination) noexcept
{
    const UINT64 page = static_cast<UINT64>(destination) >> 16u;
    const size_t idx = static_cast<size_t>(page ^ (page >> 4u)) & (kNonMirroredHintSize - 1u);
    auto& h = tl.nonMirroredHints[idx];
    h.descriptorsPtr = descriptorsPtr;
    h.page64K = page;
    h.skipCountdown = 255u;
}

inline std::array<SyntheticMirrorSlotEntry, kSynthReadySlotCount>* EnsureSynthReadySlots(
    SrvThreadLocalCaches& tl) noexcept
{
    if (!tl.synthReadySlots) {
        tl.synthReadySlots.reset(new (std::nothrow) std::array<SyntheticMirrorSlotEntry, kSynthReadySlotCount>{});
    }
    return tl.synthReadySlots.get();
}

inline size_t SynthReadySlotIndex(SIZE_T destination) noexcept
{
    const UINT64 x = static_cast<UINT64>(destination) >> 5u;
    return static_cast<size_t>((x ^ (x >> 13u)) & (kSynthReadySlotCount - 1u));
}

inline void InvalidateSynthReadySlot(SrvThreadLocalCaches& tl, SIZE_T destination) noexcept
{
    if (!tl.synthReadySlots || destination == 0u) {
        return;
    }
    auto& e = (*tl.synthReadySlots)[SynthReadySlotIndex(destination)];
    if (e.valid != 0u && e.destination == destination) {
        e.valid = 0u;
    }
}

// Lock-free synthetic token write when destination is already known to be a mirrored
// kSlotStateSynthetic slot on this thread; falls back to descriptors->WriteSyntheticDescriptor.
inline HRESULT TryWriteSyntheticTokenFast(
    SrvThreadLocalCaches& tl,
    const ScarlettDevice* self,
    SIZE_T destination,
    const void* tokenBytes,
    UINT trackedBytes,
    uint32_t curSlotInvGen,
    D3D12_CPU_DESCRIPTOR_HANDLE* outNativeCpu,
    bool* outMirrored,
    UINT encodedStride) noexcept
{
    if (outNativeCpu) {
        *outNativeCpu = {};
    }
    if (outMirrored) {
        *outMirrored = false;
    }
    if (!self || !self->descriptors || destination == 0u || !tokenBytes ||
        trackedBytes < pc_compat::synthetic_descriptor::kMinSyntheticBytes ||
        trackedBytes > pc_compat::kMaxTrackedDescriptorBytes) {
        return E_INVALIDARG;
    }
    uint64_t newWords[2]{};
    std::memcpy(newWords, tokenBytes, sizeof(newWords));
    auto* slots = EnsureSynthReadySlots(tl);
    SyntheticMirrorSlotEntry* entry = slots ? &(*slots)[SynthReadySlotIndex(destination)] : nullptr;
    if (entry &&
        entry->valid != 0u &&
        entry->destination == destination &&
        entry->device == self &&
        entry->descriptorsPtr == self->descriptors.get() &&
        entry->stride == static_cast<uint8_t>(trackedBytes) &&
        entry->encodedStride == encodedStride &&
        entry->slotInvGen == curSlotInvGen &&
        TrySwapSyntheticTokenInPlaceSeh(
            destination, entry->lastWord0, entry->lastTokenId, tokenBytes, trackedBytes)) {
        entry->lastWord0 = newWords[0];
        entry->lastTokenId = newWords[1];
        if (outMirrored) {
            *outMirrored = true;
        }
        return S_OK;
    }
    bool mirrored = false;
    const HRESULT hr = self->descriptors->WriteSyntheticDescriptor(
        destination, tokenBytes, trackedBytes, outNativeCpu, &mirrored, encodedStride);
    if (outMirrored) {
        *outMirrored = mirrored;
    }
    if (hr == S_OK && mirrored && entry) {
        entry->device = self;
        entry->descriptorsPtr = self->descriptors.get();
        entry->destination = destination;
        entry->lastWord0 = newWords[0];
        entry->lastTokenId = newWords[1];
        entry->slotInvGen = curSlotInvGen;
        entry->stride = static_cast<uint8_t>(trackedBytes);
        entry->encodedStride = encodedStride;
        entry->valid = 1u;
    }
    return hr;
}

inline std::array<SrvInputMemoSet, kSrvInputSetCount>* EnsureInputCache(SrvThreadLocalCaches& tl) noexcept
{
    if (!tl.inputCache) {
        tl.inputCache.reset(new (std::nothrow) std::array<SrvInputMemoSet, kSrvInputSetCount>{});
    }
    return tl.inputCache.get();
}

inline std::array<SrvRevMapMemoEntry, kSrvRevCacheSize>* EnsureRevCache(SrvThreadLocalCaches& tl) noexcept
{
    if (!tl.revCache) {
        tl.revCache.reset(new (std::nothrow) std::array<SrvRevMapMemoEntry, kSrvRevCacheSize>{});
    }
    return tl.revCache.get();
}

inline std::array<TranslatedSrvMemoSet, kTranslatedSrvL1SetCount>* EnsureTranslatedSrvCache(
    SrvThreadLocalCaches& tl) noexcept
{
    if (!tl.translatedSrvCache) {
        tl.translatedSrvCache.reset(
            new (std::nothrow) std::array<TranslatedSrvMemoSet, kTranslatedSrvL1SetCount>{});
    }
    return tl.translatedSrvCache.get();
}

inline void StoreTranslatedSrvL1(
    std::array<TranslatedSrvMemoSet, kTranslatedSrvL1SetCount>* l1Cache,
    const TranslatedSrvMemoEntry& entry) noexcept
{
    if (!l1Cache) {
        return;
    }
    auto& set = (*l1Cache)[static_cast<size_t>(entry.keyHash) & (kTranslatedSrvL1SetCount - 1u)];
    TranslatedSrvMemoEntry* dst = nullptr;
    for (size_t w = 0u; w < kTranslatedSrvL1Ways; ++w) {
        auto& e = set.ways[w];
        if (e.valid == 0u ||
            (e.keyHash == entry.keyHash && e.device == entry.device &&
             CanonicalSrvKeysEqual(e.key, entry.key))) {
            dst = &e;
            break;
        }
    }
    if (!dst) {
        const size_t victim = static_cast<size_t>(set.nextVictim) & (kTranslatedSrvL1Ways - 1u);
        set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
        dst = &set.ways[victim];
    }
    *dst = entry;
}

inline bool TryApplyTranslatedSrvMemoHit(
    ScarlettDevice* self,
    SIZE_T destination,
    UINT trackedBytes,
    TranslatedSrvMemoEntry& e) noexcept
{
    const UINT64 curHeapEpoch = pc_compat::descriptor_bridge_detail::HeapGeneration();
    if (e.heapEpoch != curHeapEpoch) {
        return false;
    }

    const auto kind = static_cast<TranslatedSrvMemoKind>(e.kind);
    const bool cpuMirrorOn = self->descriptors->CpuCopyMirrorEnabled();
    D3D12_SHADER_RESOURCE_VIEW_DESC liveDesc{};
    ComPtr<ID3D12Resource> liveRes;
    bool hasLiveMirrorSrv = false;

    auto refreshTexInvForUma = [&]() noexcept -> bool {
        const UINT64 curTexInv = g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire);
        if (e.invEpoch == curTexInv) {
            return true;
        }
        const UINT64 texTitleAddr = e.key.words[12];
        if (texTitleAddr == 0ull) {
            return false;
        }
        if (self->resourceRegistry) {
            const auto viewDim = static_cast<D3D12_SRV_DIMENSION>(static_cast<UINT32>(e.key.words[7] >> 32u));
            const D3D12_RESOURCE_DIMENSION expectedDim = pc_compat::srv_backing::ExpectedResourceDim(viewDim);
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
            if (self->resourceRegistry->TryPeekAnyMetadata(texTitleAddr, meta, expectedDim) &&
                meta.exactBase && meta.desc.Dimension == expectedDim) {
                return false;
            }
        }
        e.invEpoch = curTexInv;
        return true;
    };

    auto refreshUnmapForUmaTex = [&]() noexcept -> bool {
        if (!self->activePassShared) {
            return true;
        }
        const UINT64 curUnmap = self->activePassShared->umaUnmapEpoch.load(std::memory_order_acquire);
        if (e.unmapEpoch == curUnmap) {
            return true;
        }
        const UINT64 texTitleAddr = e.key.words[12];
        if (texTitleAddr == 0ull) {
            return false;
        }
        auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(texTitleAddr, 1u);
        bool resident = probe.readable || probe.state == MEM_RESERVE;
        if (!resident) {
            const UINT64 aliased = pc_compat::TranslateScarlettUmaAlias(texTitleAddr);
            if (aliased != 0ull && aliased != texTitleAddr) {
                auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(aliased, 1u);
                resident = aliasProbe.readable || aliasProbe.state == MEM_RESERVE;
            }
        }
        if (!resident) {
            return false;
        }
        e.unmapEpoch = curUnmap;
        return true;
    };

    switch (kind) {
    case TranslatedSrvMemoKind::DeferredUmaTex: {
        if (!refreshTexInvForUma() || !refreshUnmapForUmaTex()) {
            return false;
        }
        if (e.deferredDesc.minResidentMip > 0u && self->activePassShared &&
            e.mappingEpoch != self->activePassShared->umaMappingEpoch.load(std::memory_order_acquire)) {
            return false;
        }
        break;
    }
    case TranslatedSrvMemoKind::ImmutableUmaBcTex: {
        if (!refreshTexInvForUma() || !refreshUnmapForUmaTex()) {
            return false;
        }
        if (e.isMirrorToken == 1u) {
            if (!cpuMirrorOn || trackedBytes < sizeof(pc_compat::ScarlettDescriptorBridge::CpuMirrorToken)) {
                return false;
            }
            pc_compat::ScarlettDescriptorBridge::CpuMirrorToken tok{};
            std::memcpy(&tok, e.destBytes.data(), sizeof(tok));
            self->descriptors->InspectCpuMirrorSrv(tok, liveDesc, liveRes);
            if (!liveRes) {
                return false;
            }
            if (self->activePassShared) {
                const UINT64 curEvict = self->activePassShared->umaEvictionEpoch.load(std::memory_order_acquire);
                if (e.evictionEpoch != curEvict) {
                    pc_compat::srv_backing::UmaTextureCoherencyEntry cohEntry{};
                    if (!pc_compat::srv_backing::UmaTextureCoherencyCache::Instance().Lookup(
                            liveRes.Get(), cohEntry) ||
                        !cohEntry.uploaded || cohEntry.minUploadedMip != 0u) {
                        return false;
                    }
                    e.evictionEpoch = curEvict;
                }
            }
            hasLiveMirrorSrv = true;
        } else if (self->activePassShared &&
                   e.evictionEpoch != self->activePassShared->umaEvictionEpoch.load(std::memory_order_acquire)) {
            return false;
        }
        break;
    }
    case TranslatedSrvMemoKind::RegisteredNativeTex: {
        if (e.invEpoch != g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire)) {
            return false;
        }
        if (e.isMirrorToken == 1u) {
            if (!cpuMirrorOn || trackedBytes < sizeof(pc_compat::ScarlettDescriptorBridge::CpuMirrorToken)) {
                return false;
            }
            pc_compat::ScarlettDescriptorBridge::CpuMirrorToken tok{};
            std::memcpy(&tok, e.destBytes.data(), sizeof(tok));
            self->descriptors->InspectCpuMirrorSrv(tok, liveDesc, liveRes);
            if (!liveRes) {
                return false;
            }
            hasLiveMirrorSrv = true;
        }
        break;
    }
    case TranslatedSrvMemoKind::RegisteredNativeBuf: {
        if (e.invEpoch != g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire)) {
            return false;
        }
        if (e.isMirrorToken == 1u) {
            if (!cpuMirrorOn || trackedBytes < sizeof(pc_compat::ScarlettDescriptorBridge::CpuMirrorToken)) {
                return false;
            }
            pc_compat::ScarlettDescriptorBridge::CpuMirrorToken tok{};
            std::memcpy(&tok, e.destBytes.data(), sizeof(tok));
            self->descriptors->InspectCpuMirrorSrv(tok, liveDesc, liveRes);
            if (!liveRes) {
                return false;
            }
            hasLiveMirrorSrv = true;
        }
        break;
    }
    case TranslatedSrvMemoKind::UmaBuf: {
        const UINT64 curBufInv = g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire);
        if (e.invEpoch != curBufInv) {
            if (e.bypassedRegisteredDefault != 0u) {
                return false;
            }
            const UINT64 bufTitleAddr = e.key.words[1];
            if (bufTitleAddr != 0ull && self->resourceRegistry) {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
                if (self->resourceRegistry->TryPeekAnyMetadata(
                        bufTitleAddr, meta, D3D12_RESOURCE_DIMENSION_BUFFER)) {
                    return false;
                }
            }
            e.invEpoch = curBufInv;
        }
        if (e.isSlab != 0u) {
            if (!pc_compat::srv_backing::UmaBufferSlabPool::Instance().IsLiveGeneration(
                    self->srvBacking.get(), self->desktop.Get(), e.slabOwnerEpoch,
                    e.slabIsDynamic != 0u, e.slabIdx, e.slabGen)) {
                return false;
            }
        }
        if (e.isMirrorToken == 1u) {
            if (!cpuMirrorOn || trackedBytes < sizeof(pc_compat::ScarlettDescriptorBridge::CpuMirrorToken)) {
                return false;
            }
            pc_compat::ScarlettDescriptorBridge::CpuMirrorToken tok{};
            std::memcpy(&tok, e.destBytes.data(), sizeof(tok));
            self->descriptors->InspectCpuMirrorSrv(tok, liveDesc, liveRes);
            if (!liveRes) {
                return false;
            }
            hasLiveMirrorSrv = true;
        }
        if (e.umaCpuAddr == 0ull || e.umaCopyBytes == 0ull) {
            return false;
        }
        constexpr UINT64 kFullDigestMaxBytes = 64ull * 1024ull;
        uint64_t curLo = 0ull;
        uint64_t curHi = 0ull;
        if (!pc_compat::srv_backing::SafeHashUmaBytes128(
                e.umaCpuAddr, e.umaCopyBytes, e.umaCopyBytes <= kFullDigestMaxBytes, curLo, curHi) ||
            curLo != e.digestLo || curHi != e.digestHi) {
            return false;
        }
        break;
    }
    case TranslatedSrvMemoKind::NullSrv: {
        if (e.isMirrorToken == 1u) {
            if (!cpuMirrorOn || trackedBytes < sizeof(pc_compat::ScarlettDescriptorBridge::CpuMirrorToken)) {
                return false;
            }
            pc_compat::ScarlettDescriptorBridge::CpuMirrorToken tok{};
            std::memcpy(&tok, e.destBytes.data(), sizeof(tok));
            self->descriptors->InspectCpuMirrorSrv(tok, liveDesc, liveRes);
            if (liveDesc.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN) {
                return false;
            }
            hasLiveMirrorSrv = true;
        }
        break;
    }
    default:
        return false;
    }

    // Fast path 1: destination slot already holds the exact live descriptor/token bytes.
    const uint32_t slotInvGen = LoadSrvSlotInvGen(destination);
    uint8_t curDestBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
    if (FastSehCopyCurrentProcessMemory(
            curDestBytes, reinterpret_cast<const void*>(destination), trackedBytes) &&
        std::memcmp(curDestBytes, e.destBytes.data(), trackedBytes) == 0) {
        bool sameSlotOk = false;
        if (e.isMirrorToken == 2u) {
            sameSlotOk = cpuMirrorOn;
        } else if (e.isMirrorToken == 1u) {
            sameSlotOk = hasLiveMirrorSrv && cpuMirrorOn;
        } else {
            sameSlotOk = self->descriptors->TryReuseIdenticalSrvSlot(
                destination, e.destBytes.data(), trackedBytes);
        }
        if (sameSlotOk &&
            pc_compat::descriptor_bridge_detail::CanReuseSrvWriteSlot(
                destination, slotInvGen, curHeapEpoch)) {
            CountSrvWriteDedupHit();
            return true;
        }
    }

    // Fast path 2: cross-slot content hit (rolling ring buffer / different bindless slot).
    // Skip DecodeTextureSrv / DecodeBufferSrv / UmaBufferSlabPool / GetOrCreateUploadBuffer
    // completely and publish the validated descriptor straight into destination.
    if (kind == TranslatedSrvMemoKind::DeferredUmaTex && e.isMirrorToken == 2u && cpuMirrorOn) {
        const HRESULT hr = self->descriptors->RecordDeferredUmaTextureSrv(
            e.deferredDesc, {destination}, nullptr, nullptr, 0u, nullptr, nullptr);
        if (hr == S_OK) {
            CountSrvWriteDedupHit();
            return true;
        }
        return false;
    }
    if (hasLiveMirrorSrv && e.isMirrorToken == 1u && cpuMirrorOn) {
        const bool skipReconcile =
            (liveRes != nullptr && liveDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER);
        const HRESULT hr = self->descriptors->CreateShaderResourceViewWithNativeCpu(
            liveRes.Get(), &liveDesc, {destination}, nullptr, nullptr, 0u, nullptr, nullptr, skipReconcile);
        if (hr == S_OK) {
            CountSrvWriteDedupHit();
            return true;
        }
        return false;
    }
    if (kind == TranslatedSrvMemoKind::NullSrv &&
        e.nullSrvDesc.ViewDimension != D3D12_SRV_DIMENSION_UNKNOWN) {
        const HRESULT hr = self->descriptors->CreateShaderResourceViewWithNativeCpu(
            nullptr, &e.nullSrvDesc, {destination}, nullptr, nullptr, 0u, nullptr, nullptr, false);
        if (hr == S_OK) {
            CountSrvWriteDedupHit();
            return true;
        }
        return false;
    }
    return false;
}

inline void StoreInputMemo(
    SrvInputMemoSet* inputSet,
    const ScarlettDevice* self,
    DescriptorWriteMemoStamp stamp,
    UINT64 keyHash,
    const CanonicalSrvInputKey& key,
    ID3D12Resource* tagResource,
    SIZE_T lastNativeCpu,
    UINT64 tagCreationEpoch,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* nativeSrvDesc,
    UINT64 evictEp,
    UINT64 unmapEp,
    UINT64 invEp,
    UINT64 revMapEvictEp,
    uint8_t cacheClass,
    uint8_t revMapEpochKind,
    uint8_t isSynthetic,
    const uint8_t* descBytes,
    UINT trackedBytes,
    UINT encodedStride,
    uint8_t isUmaTexture = 0u,
    uint16_t umaEffectiveMips = 0u,
    UINT umaCreateFormat = 0u,
    UINT umaScarlettFormat = 0u,
    UINT umaLayout = 0u) noexcept
{
    if (!inputSet) {
        return;
    }
    SrvInputMemoEntry* dst = nullptr;
    for (size_t w = 0u; w < kSrvInputWays; ++w) {
        auto& e = inputSet->ways[w];
        if (e.valid == 0u ||
            (e.keyHash == keyHash && e.device == self && CanonicalSrvKeysEqual(e.key, key))) {
            dst = &e;
            break;
        }
    }
    if (!dst) {
        const size_t victim = static_cast<size_t>(inputSet->nextVictim) & (kSrvInputWays - 1u);
        inputSet->nextVictim = static_cast<uint8_t>(victim ^ 1u);
        dst = &inputSet->ways[victim];
    }
    dst->stamp = stamp;
    dst->device = self;
    dst->desktopPtr = self->desktop.Get();
    dst->descriptorsPtr = self->descriptors.get();
    dst->srvBackingPtr = self->srvBacking.get();
    dst->revMapPtr = self->descriptorReverseMap.get();
    dst->tagResource = tagResource;
    dst->lastNativeCpu = lastNativeCpu;
    dst->keyHash = keyHash;
    dst->tagCreationEpoch = tagCreationEpoch;
    dst->evictionEpoch = evictEp;
    dst->unmapEpoch = unmapEp;
    dst->srvInvEpoch = invEp;
    dst->revMapEvictEp = revMapEvictEp;
    if (nativeSrvDesc) {
        dst->nativeSrvDesc = *nativeSrvDesc;
    } else {
        dst->nativeSrvDesc = {};
    }
    dst->key = key;
    dst->descLen = static_cast<uint8_t>(trackedBytes);
    dst->cacheClass = cacheClass;
    dst->revMapEpochKind = revMapEpochKind;
    dst->isSynthetic = isSynthetic;
    dst->encodedStride = encodedStride;
    dst->isUmaTexture = isUmaTexture;
    dst->umaEffectiveMips = umaEffectiveMips;
    dst->umaCreateFormat = umaCreateFormat;
    dst->umaScarlettFormat = umaScarlettFormat;
    dst->umaLayout = umaLayout;
    std::memcpy(dst->descBytes.data(), descBytes, trackedBytes);
    dst->valid = 1u;
}

// Padding-free canonical key capturing ONLY the fields read by WriteUnorderedAccessViewX.
struct CanonicalUavInputKey {
    static constexpr size_t kWordCount = 6u;
    std::array<UINT64, kWordCount> words{};
    uint8_t isBuffer = 0u;
};

inline bool BuildCanonicalUavInputKey(
    const std::byte* resBuf, SIZE_T resRead,
    const std::byte* viewBuf, SIZE_T viewRead,
    CanonicalUavInputKey& outKey, UINT64& outHash) noexcept
{
    if (resRead < 24u || viewRead < sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC)) {
        return false;
    }
    const auto* rb = reinterpret_cast<const uint8_t*>(resBuf);
    const auto* vb = reinterpret_cast<const uint8_t*>(viewBuf);
    const UINT32 resDim = ReadLeU32(rb, 0x00u);
    const UINT64 resByteSize = ReadLeU64(rb, 0x10u);
    const UINT32 rawResFmt = (resRead >= 0x24u) ? ReadLeU32(rb, 0x20u) : 0u;
    const UINT32 rawViewFmt = ReadLeU32(vb, 0x00u);
    const UINT32 uavDim = ReadLeU32(vb, 0x04u);
    const UINT64 titleAddr = (viewRead >= 0x30u) ? ReadLeU64(vb, 0x28u) : 0ull;

    outKey.words[0] = static_cast<UINT64>(resDim) | (static_cast<UINT64>(rawResFmt) << 32u);
    outKey.words[1] = resByteSize;
    outKey.words[2] = static_cast<UINT64>(rawViewFmt) | (static_cast<UINT64>(uavDim) << 32u);
    outKey.words[3] = titleAddr;
    if (uavDim == static_cast<UINT32>(D3D12_UAV_DIMENSION_BUFFER)) {
        outKey.isBuffer = 1u;
        outKey.words[4] = ReadLeU64(vb, 0x08u); // FirstElement
        // rawResFmt is unused for buffer UAVs; pack Buffer.Flags into upper 32 bits of words[0].
        outKey.words[0] = static_cast<UINT64>(resDim) | (static_cast<UINT64>(ReadLeU32(vb, 0x20u)) << 32u);
        outKey.words[5] = static_cast<UINT64>(ReadLeU32(vb, 0x10u)) |
                          (static_cast<UINT64>(ReadLeU32(vb, 0x14u)) << 32u);
        outHash = HashWords64(outKey.words.data(), CanonicalUavInputKey::kWordCount, 0x9E3779B97F4A7C15ull);
        return true;
    }
    if (uavDim >= static_cast<UINT32>(D3D12_UAV_DIMENSION_TEXTURE1D) &&
        uavDim <= static_cast<UINT32>(D3D12_UAV_DIMENSION_TEXTURE3D)) {
        outKey.isBuffer = 0u;
        outKey.words[4] = ReadLeU64(vb, 0x08u); // MipSlice + FirstArraySlice/PlaneSlice/FirstWSlice
        outKey.words[5] = ReadLeU64(vb, 0x10u); // ArraySize/WSize + PlaneSlice
        outHash = HashWords64(outKey.words.data(), CanonicalUavInputKey::kWordCount, 0xD6E8FEB86659FD93ull);
        return true;
    }
    return false;
}

inline bool CanonicalUavKeysEqual(const CanonicalUavInputKey& a, const CanonicalUavInputKey& b) noexcept
{
    if (a.isBuffer != b.isBuffer) {
        return false;
    }
    for (size_t i = 0u; i < CanonicalUavInputKey::kWordCount; ++i) {
        if (a.words[i] != b.words[i]) {
            return false;
        }
    }
    return true;
}

struct UavSlotMemoEntry {
    DescriptorWriteMemoStamp stamp{};
    RawDescriptorWriteKey rawKey{};
    const ScarlettDevice* device = nullptr;
    const void* desktopPtr = nullptr;
    const void* descriptorsPtr = nullptr;
    const void* revMapPtr = nullptr;
    SIZE_T destination = 0u;
    UINT64 invEpoch = 0ull;
    UINT64 uavRevMapEp = 0ull;
    uint32_t slotInvGen = 0u;
    uint8_t descLen = 0u;
    uint8_t isBuffer = 0u;
    uint8_t valid = 0u;
    std::array<uint8_t, pc_compat::kMaxTrackedDescriptorBytes> descBytes{};
};

constexpr size_t kUavSlotSetCount = 512u;
constexpr size_t kUavSlotWays = 2u;
constexpr size_t kUavInputSetCount = 256u;
constexpr size_t kUavInputWays = 2u;

struct UavSlotMemoSet {
    std::array<UavSlotMemoEntry, kUavSlotWays> ways{};
    uint8_t nextVictim = 0u;
};

struct UavInputMemoEntry {
    DescriptorWriteMemoStamp stamp{};
    const ScarlettDevice* device = nullptr;
    const void* desktopPtr = nullptr;
    const void* descriptorsPtr = nullptr;
    const void* revMapPtr = nullptr;
    SIZE_T lastNativeCpu = 0u;
    UINT64 keyHash = 0ull;
    UINT64 invEpoch = 0ull;
    UINT64 uavRevMapEp = 0ull;
    uint8_t descLen = 0u;
    uint8_t isBuffer = 0u;
    uint8_t valid = 0u;
    CanonicalUavInputKey key{};
    std::array<uint8_t, pc_compat::kMaxTrackedDescriptorBytes> descBytes{};
};

struct UavInputMemoSet {
    std::array<UavInputMemoEntry, kUavInputWays> ways{};
    uint8_t nextVictim = 0u;
};

struct UavThreadLocalCaches {
    std::unique_ptr<std::array<UavSlotMemoSet, kUavSlotSetCount>> slotCache;
    std::unique_ptr<std::array<UavInputMemoSet, kUavInputSetCount>> inputCache;
};

inline UavThreadLocalCaches& GetUavThreadLocalCaches() noexcept
{
    static thread_local UavThreadLocalCaches tl{};
    return tl;
}

inline std::array<UavSlotMemoSet, kUavSlotSetCount>* EnsureUavSlotCache(UavThreadLocalCaches& tl) noexcept
{
    if (!tl.slotCache) {
        tl.slotCache.reset(new (std::nothrow) std::array<UavSlotMemoSet, kUavSlotSetCount>{});
    }
    return tl.slotCache.get();
}

inline std::array<UavInputMemoSet, kUavInputSetCount>* EnsureUavInputCache(UavThreadLocalCaches& tl) noexcept
{
    if (!tl.inputCache) {
        tl.inputCache.reset(new (std::nothrow) std::array<UavInputMemoSet, kUavInputSetCount>{});
    }
    return tl.inputCache.get();
}

inline UINT ResolveConcreteSliceCount(UINT firstSlice, UINT requestedCount, UINT totalSlices) noexcept
{
    const UINT safeTotal = totalSlices ? totalSlices : 1u;
    const UINT clampedFirst = (firstSlice < safeTotal) ? firstSlice : (safeTotal - 1u);
    const UINT remaining = safeTotal - clampedFirst;
    if (requestedCount == 0u || requestedCount == UINT_MAX) {
        return remaining;
    }
    return (std::min)(requestedCount, remaining);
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
        if (inserted) {
            g_srvWriteBufInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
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
    g_srvWriteTexInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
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

UINT ExtractUavPlaneSliceLocal(const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc) noexcept
{
    if (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) {
        return uavDesc.Texture2D.PlaneSlice;
    }
    if (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
        return uavDesc.Texture2DArray.PlaneSlice;
    }
    return 0u;
}

bool IsStencilBearingFormatLocal(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return true;
    default:
        return false;
    }
}

DXGI_FORMAT MapShadowUavViewFormatLocal(
    ID3D12Device& device,
    DXGI_FORMAT viewFormat,
    UINT planeSlice = 0u,
    DXGI_FORMAT sourceFormat = DXGI_FORMAT_UNKNOWN) noexcept
{
    if (planeSlice == 1u && IsStencilBearingFormatLocal(sourceFormat)) {
        return DXGI_FORMAT_R8_UINT;
    }
    switch (viewFormat) {
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return DXGI_FORMAT_R8_UINT;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return pc_compat::view_reconcile_detail::SupportsTypedUavStore(device, DXGI_FORMAT_R11G11B10_FLOAT)
            ? DXGI_FORMAT_R11G11B10_FLOAT
            : DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return viewFormat;
    }
}

DXGI_FORMAT MapShadowUavResourceFormatLocal(
    ID3D12Device& device,
    DXGI_FORMAT format,
    DXGI_FORMAT requestedViewFormat,
    UINT planeSlice = 0u) noexcept
{
    const bool wantsStencil =
        requestedViewFormat == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
        requestedViewFormat == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ||
        requestedViewFormat == DXGI_FORMAT_R8_UINT ||
        planeSlice == 1u;
    auto is16BitUavFmt = [](DXGI_FORMAT f) noexcept -> bool {
        switch (f) {
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            return true;
        default:
            return false;
        }
    };
    switch (format) {
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        if (wantsStencil && format != DXGI_FORMAT_D32_FLOAT) {
            return DXGI_FORMAT_R8_TYPELESS;
        }
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
        if (wantsStencil) {
            return DXGI_FORMAT_R8_TYPELESS;
        }
        return is16BitUavFmt(requestedViewFormat)
            ? DXGI_FORMAT_R16_TYPELESS
            : DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return pc_compat::view_reconcile_detail::SupportsTypedUavStore(device, DXGI_FORMAT_R11G11B10_FLOAT)
            ? DXGI_FORMAT_R11G11B10_FLOAT
            : DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        break;
    }
    if (pc_compat::view_reconcile_detail::IsTypelessResourceFormat(format)) {
        if (pc_compat::view_reconcile_detail::FallbackUavFormatInFamily(
                device, format, DXGI_FORMAT_UNKNOWN) != DXGI_FORMAT_UNKNOWN) {
            return format;
        }
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    if (format == DXGI_FORMAT_UNKNOWN ||
        pc_compat::view_reconcile_detail::IsSrgbDxgiFormat(format) ||
        !pc_compat::view_reconcile_detail::SupportsTypedUavStore(device, format)) {
        const DXGI_FORMAT family = pc_compat::view_reconcile_detail::GetTypelessFamily(format);
        if (family != DXGI_FORMAT_UNKNOWN &&
            pc_compat::view_reconcile_detail::FallbackUavFormatInFamily(
                device, family, DXGI_FORMAT_UNKNOWN) != DXGI_FORMAT_UNKNOWN) {
            return family;
        }
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    return format;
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
        const DXGI_FORMAT createFmt = MapShadowUavResourceFormatLocal(
            *self->desktop.Get(), baseFmt, uavDesc.Format, ExtractUavPlaneSliceLocal(uavDesc));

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

__declspec(noinline) void WriteShaderResourceViewXSlow(
    ScarlettDevice* self,
    const void* resourceInfo,
    const void* viewInfo,
    SIZE_T destination,
    bool canMemoBytes,
    UINT trackedBytes,
    bool hasInputSnap,
    const uint8_t* inputResBuf,
    uint8_t inputResRead,
    const uint8_t* inputViewBuf,
    uint8_t inputViewRead,
    bool hasCanonicalKey,
    UINT64 keyHash,
    const CanonicalSrvInputKey& canonicalKey,
    const DescriptorWriteMemoStamp& stamp,
    SrvInputMemoSet* inputSet) noexcept
{
    UINT64 curEvictionEpoch = 0ull;
    UINT64 curUnmapEpoch = 0ull;
    UINT64 curBufInvEpoch = 0ull;
    UINT64 curTexInvEpoch = 0ull;
    UINT64 curMappingEpoch = 0ull;
    UINT64 curTagBufEpoch = 0ull;
    UINT64 curDefTexTagEpoch = 0ull;
    if (canMemoBytes) {
        if (hasCanonicalKey && canonicalKey.isBuffer != 0u) {
            curBufInvEpoch = g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire);
            if (self->activePassShared) {
                curUnmapEpoch = self->activePassShared->umaUnmapEpoch.load(std::memory_order_acquire);
            }
        } else {
            curTexInvEpoch = g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire);
            if (self->activePassShared) {
                curEvictionEpoch = self->activePassShared->umaEvictionEpoch.load(std::memory_order_acquire);
                curMappingEpoch = self->activePassShared->umaMappingEpoch.load(std::memory_order_acquire);
                curUnmapEpoch = self->activePassShared->umaUnmapEpoch.load(std::memory_order_acquire);
            }
        }
    }

    HRESULT hr = E_NOTIMPL;
    pc_compat::ScarlettDescriptorBridge::NativeSrv decodedView{};
    pc_compat::ScarlettSrvBackingResolver::DecodedBufferMeta bufMeta{};
    pc_compat::ScarlettSrvBackingResolver::DeferredUmaTextureDesc deferredTex{};
    bool decodedOk = false;
    bool usedSyntheticWrite = false;
    D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
    uint8_t writtenNativeBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
    UINT writtenNativeBytesLen = 0u;
    const bool allowSyntheticTagged =
        !TranslatedOnlyModeEnabled() &&
        ScarlettGraphicsMockEnabled() &&
        self->descriptorReverseMap != nullptr &&
        trackedBytes >= pc_compat::synthetic_descriptor::kMinSyntheticBytes &&
        trackedBytes <= pc_compat::kMaxTrackedDescriptorBytes;
    auto& tlCaches = GetSrvThreadLocalCaches();
    const bool skipSyntheticProbe =
        allowSyntheticTagged &&
        ShouldSkipSyntheticProbeForDest(tlCaches, self->descriptors.get(), destination);
    const bool decodeAllowSyntheticTagged = allowSyntheticTagged && !skipSyntheticProbe;
    const bool decodeAllowUmaBufferSlab = TranslatedOnlyModeEnabled();
    const UINT64 curHeapEpochForTranslated =
        decodeAllowUmaBufferSlab ? pc_compat::descriptor_bridge_detail::HeapGeneration() : 0ull;
    pc_compat::srv_backing::DecodedBufferSourceInfo bufSourceInfo{};
    UINT knownNativeBufWidth = 0u;
    if (self->srvBacking) {
        if (hasCanonicalKey &&
            canonicalKey.isBuffer != 0u &&
            decodeAllowSyntheticTagged &&
            TryFastDecodeSyntheticBufferSrv(
                self, inputResBuf, inputResRead, inputViewBuf,
                decodedView, bufMeta, knownNativeBufWidth)) {
            hr = S_OK;
        } else if (hasInputSnap) {
            // inputViewBuf has bytes 48..63 zeroed so passing 64u skips Decode's internal copy.
            hr = pc_compat::srv_backing::DecodeWithTrustedOption(
                *self->srvBacking,
                inputResBuf, inputResRead,
                inputViewBuf, 64u,
                decodedView, &bufMeta, &deferredTex,
                /*trustedLocalBuffer=*/true,
                decodeAllowSyntheticTagged,
                decodeAllowUmaBufferSlab,
                decodeAllowUmaBufferSlab ? &bufSourceInfo : nullptr);
        } else {
            hr = pc_compat::srv_backing::DecodeWithTrustedOption(
                *self->srvBacking,
                resourceInfo, 0u,
                viewInfo, 0u,
                decodedView, &bufMeta, &deferredTex,
                /*trustedLocalBuffer=*/false,
                decodeAllowSyntheticTagged,
                decodeAllowUmaBufferSlab,
                decodeAllowUmaBufferSlab ? &bufSourceInfo : nullptr);
        }
        if (hr == S_OK) {
            decodedOk = true;
            const bool isTaggedBuf =
                !deferredTex.isDeferred &&
                decodedView.desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                bufMeta.isTaggedFallback;
            // In mock mode on Xbox-CPU-mirrored heaps, all non-null buffer SRVs (including
            // registered bufInterval / bufExact / bufUmaUpload) and deferred UMA textures are
            // consumed exclusively via descriptorReverseMap; stamping a synthetic token avoids
            // ID3D12Device::CreateShaderResourceView, ReconcileDesktopSrvDesc, QI, and Publish.
            const bool isSyntheticEligibleBuf =
                !deferredTex.isDeferred &&
                decodedView.desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                (isTaggedBuf || bufMeta.titleAddr != 0ull);
            if (decodeAllowSyntheticTagged && (isSyntheticEligibleBuf || deferredTex.isDeferred)) {
                const uint8_t synthKind = deferredTex.isDeferred
                    ? pc_compat::synthetic_descriptor::kKindDeferredTexSrv
                    : pc_compat::synthetic_descriptor::kKindBufferSrv;
                const uint64_t synthId = AllocateSyntheticTokenIdFast();
                pc_compat::synthetic_descriptor::BuildTokenBytes(
                    writtenNativeBytes, trackedBytes, synthKind, synthId);
                const HRESULT synthHr = TryWriteSyntheticTokenFast(
                    tlCaches, self, destination, writtenNativeBytes, trackedBytes,
                    LoadSrvSlotInvGen(destination), &nativeCpu, nullptr,
                    isSyntheticEligibleBuf
                        ? pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                              decodedView.desc.Format, bufMeta.stride,
                              (bufMeta.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u)
                        : 0u);
                if (synthHr == S_OK) {
                    writtenNativeBytesLen = trackedBytes;
                    usedSyntheticWrite = true;
                    hr = S_OK;
                } else if (synthHr == S_FALSE) {
                    RecordNonMirroredDestHint(tlCaches, self->descriptors.get(), destination);
                    // Heap is not Xbox-CPU-mirrored or stride is unsupported; fall back to native path.
                    if (isTaggedBuf && !decodedView.resource) {
                        decodedView = {};
                        bufMeta = {};
                        hr = hasInputSnap
                            ? pc_compat::srv_backing::DecodeWithTrustedOption(
                                  *self->srvBacking,
                                  inputResBuf, inputResRead,
                                  inputViewBuf, 64u,
                                  decodedView, &bufMeta, &deferredTex,
                                  /*trustedLocalBuffer=*/true,
                                  /*allowSyntheticTaggedBuffer=*/false)
                            : self->srvBacking->Decode(
                                  resourceInfo, viewInfo, decodedView, &bufMeta, &deferredTex);
                    }
                } else {
                    hr = synthHr;
                }
            }
            if (hr == S_OK && !usedSyntheticWrite) {
                if (TranslatedOnlyModeEnabled() && deferredTex.isDeferred) {
                    pc_compat::ScarlettDescriptorBridge::DeferredUmaTexMirrorDesc mirrorDesc{};
                    mirrorDesc.titleAddr = deferredTex.titleAddr;
                    mirrorDesc.backingBytes = deferredTex.backingBytes;
                    mirrorDesc.scarlettDesc = deferredTex.scarlettDesc;
                    mirrorDesc.createFmt = deferredTex.createFmt;
                    mirrorDesc.viewFmt = deferredTex.viewFmt;
                    mirrorDesc.expectedDim = deferredTex.expectedDim;
                    mirrorDesc.viewDim = deferredTex.viewDim;
                    mirrorDesc.width = deferredTex.width;
                    mirrorDesc.height = deferredTex.height;
                    mirrorDesc.depthOrArray = deferredTex.depthOrArray;
                    mirrorDesc.mipLevels = deferredTex.mipLevels;
                    mirrorDesc.mostDetailedMip = deferredTex.mostDetailedMip;
                    mirrorDesc.srvMipLevels = deferredTex.srvMipLevels;
                    mirrorDesc.minResidentMip = deferredTex.minResidentMip;
                    mirrorDesc.minLodClamp = deferredTex.minLodClamp;
                    mirrorDesc.shader4ComponentMapping = deferredTex.shader4ComponentMapping;
                    hr = self->descriptors->RecordDeferredUmaTextureSrv(
                        mirrorDesc,
                        {destination},
                        &nativeCpu,
                        writtenNativeBytes,
                        static_cast<UINT>(sizeof(writtenNativeBytes)),
                        &writtenNativeBytesLen,
                        nullptr);
                    if (hr == DXGI_ERROR_UNSUPPORTED) {
                        ComPtr<ID3D12Resource> matRes;
                        D3D12_SHADER_RESOURCE_VIEW_DESC matSrvDesc{};
                        hr = self->srvBacking->MaterializeDeferredUmaTextureAndUpload(deferredTex, matRes);
                        if (SUCCEEDED(hr) && matRes &&
                            self->srvBacking->BuildSrvDescForDeferredUmaTexture(deferredTex, matRes.Get(), matSrvDesc)) {
                            hr = self->descriptors->CreateShaderResourceViewWithNativeCpu(
                                matRes.Get(),
                                &matSrvDesc,
                                {destination},
                                &nativeCpu,
                                writtenNativeBytes,
                                static_cast<UINT>(sizeof(writtenNativeBytes)),
                                &writtenNativeBytesLen,
                                nullptr,
                                false);
                        } else if (SUCCEEDED(hr)) {
                            hr = E_FAIL;
                        }
                    }
                } else {
                    // DecodeBufferSrv already validates format/stride/bounds and unwraps native resource.
                    const bool skipReconcileForTrustedBuffer =
                        !decodedView.useDefaultDesc &&
                        decodedView.resource != nullptr &&
                        (deferredTex.isDeferred ||
                         decodedView.desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER);
                    hr = self->descriptors->CreateShaderResourceViewWithNativeCpu(
                        decodedView.resource.Get(),
                        decodedView.useDefaultDesc ? nullptr : &decodedView.desc,
                        {destination},
                        &nativeCpu,
                        writtenNativeBytes,
                        static_cast<UINT>(sizeof(writtenNativeBytes)),
                        &writtenNativeBytesLen,
                        nullptr,
                        skipReconcileForTrustedBuffer);
                }
            }
        }
        if (hr != S_OK) {
            NoteSrvSlotInvalidated(destination);
            InvalidateSynthReadySlot(tlCaches, destination);
            self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        }
    } else {
        pc_compat::scarlett_srv::BufferResolver resolver{
            &pc_compat::ScarlettResourceAddressRegistry::ResolveBufferCallback,
            self->resourceRegistry.get()};
        hr = self->descriptors->WriteShaderResourceViewX(
            resourceInfo, viewInfo, destination, &pc_compat::scarlett_srv::DecodeArgument, &resolver);
    }

    if (hr == S_OK && decodedOk && !TranslatedOnlyModeEnabled() && self->descriptorReverseMap) {
        ID3D12Resource* const decodedTagResourceRaw = decodedView.resource.Get();
        if (usedSyntheticWrite || nativeCpu.ptr != 0u) {
            const bool isTaggedFallbackBuffer =
                !deferredTex.isDeferred &&
                decodedView.desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                bufMeta.isTaggedFallback;
            uint8_t nativeBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
            bool hasNativeBytes = false;
            if (trackedBytes > 0u && trackedBytes <= pc_compat::kMaxTrackedDescriptorBytes) {
                if (writtenNativeBytesLen >= trackedBytes) {
                    std::memcpy(nativeBytes, writtenNativeBytes, trackedBytes);
                    hasNativeBytes = usedSyntheticWrite ? true : IsNonZeroBytes(nativeBytes, trackedBytes);
                } else if (nativeCpu.ptr != 0u &&
                           FastSehCopyCurrentProcessMemory(
                               nativeBytes,
                               reinterpret_cast<const void*>(nativeCpu.ptr),
                               trackedBytes) &&
                           IsNonZeroBytes(nativeBytes, trackedBytes)) {
                    hasNativeBytes = true;
                }
            }

            pc_compat::DescriptorProvenance prov{};
            prov.kind = pc_compat::DescriptorProvenanceKind::Srv;
            prov.titleDestCpuHandle = static_cast<UINT64>(destination);
            prov.nativeStagingCpuHandle = usedSyntheticWrite ? 0ull : static_cast<UINT64>(nativeCpu.ptr);
            if (deferredTex.isDeferred) {
                prov.srvIsDeferredUmaTexture = true;
                prov.srvIsTaggedFallback = true;
                prov.srvResource.Reset(); // Do NOT hold the tag buffer as srvResource!
                prov.srvDimension = deferredTex.viewDim;
                prov.srvWidth = deferredTex.width;
                prov.srvHeight = deferredTex.height;
                const UINT defDepthOrArray = deferredTex.depthOrArray
                    ? static_cast<UINT>(deferredTex.depthOrArray)
                    : static_cast<UINT>(deferredTex.scarlettDesc.DepthOrArraySize
                                            ? deferredTex.scarlettDesc.DepthOrArraySize
                                            : 1u);
                prov.uavDepth = defDepthOrArray;
                prov.srvFormat = deferredTex.viewFmt;
                prov.srvMostDetailedMip = deferredTex.mostDetailedMip;
                prov.srvMipLevels = deferredTex.srvMipLevels;
                prov.srvMinLodClamp = deferredTex.minLodClamp;
                prov.srvDeferredTitleAddr = deferredTex.titleAddr;
                prov.srvDeferredBackingBytes = deferredTex.backingBytes;
                prov.srvDeferredScarlettDesc = deferredTex.scarlettDesc;
                prov.srvDeferredCreateFmt = deferredTex.createFmt;
                prov.srvDeferredViewFmt = deferredTex.viewFmt;
                prov.srvDeferredExpectedDim = deferredTex.expectedDim;
                prov.srvComponentMapping = SanitizeSrvComponentMapping(deferredTex.shader4ComponentMapping);
                switch (deferredTex.viewDim) {
                case D3D12_SRV_DIMENSION_TEXTURE1D:
                case D3D12_SRV_DIMENSION_TEXTURE2D:
                case D3D12_SRV_DIMENSION_TEXTURE2DMS:
                    prov.uavFirstWSlice = 0u;
                    prov.uavWSize = 1u;
                    break;
                case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
                case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
                    const UINT reqFirst = hasInputSnap ? ReadLeU32(inputViewBuf, 0x18u) : 0u;
                    const UINT reqSize = hasInputSnap ? ReadLeU32(inputViewBuf, 0x1Cu) : defDepthOrArray;
                    prov.uavFirstWSlice = (reqFirst < defDepthOrArray) ? reqFirst : (defDepthOrArray - 1u);
                    prov.uavWSize = ResolveConcreteSliceCount(prov.uavFirstWSlice, reqSize, defDepthOrArray);
                    break;
                }
                case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
                    const UINT reqFirst = hasInputSnap ? ReadLeU32(inputViewBuf, 0x10u) : 0u;
                    const UINT reqSize = hasInputSnap ? ReadLeU32(inputViewBuf, 0x14u) : defDepthOrArray;
                    prov.uavFirstWSlice = (reqFirst < defDepthOrArray) ? reqFirst : (defDepthOrArray - 1u);
                    prov.uavWSize = ResolveConcreteSliceCount(prov.uavFirstWSlice, reqSize, defDepthOrArray);
                    break;
                }
                case D3D12_SRV_DIMENSION_TEXTURE3D:
                    prov.uavFirstWSlice = 0u;
                    prov.uavWSize = defDepthOrArray;
                    break;
                case D3D12_SRV_DIMENSION_TEXTURECUBE:
                    prov.uavFirstWSlice = 0u;
                    prov.uavWSize = (std::min)(6u, defDepthOrArray);
                    break;
                case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
                    const UINT reqFirstFace = hasInputSnap ? ReadLeU32(inputViewBuf, 0x18u) : 0u;
                    const UINT reqNumCubes = hasInputSnap ? ReadLeU32(inputViewBuf, 0x1Cu) : (defDepthOrArray / 6u);
                    prov.uavFirstWSlice = (reqFirstFace < defDepthOrArray) ? reqFirstFace : 0u;
                    const UINT remFaces = defDepthOrArray - prov.uavFirstWSlice;
                    const UINT reqFaces = (reqNumCubes == 0u || reqNumCubes == UINT_MAX || reqNumCubes > remFaces / 6u)
                        ? (remFaces - (remFaces % 6u))
                        : (reqNumCubes * 6u);
                    prov.uavWSize = reqFaces ? reqFaces : (std::min)(6u, defDepthOrArray);
                    break;
                }
                default:
                    break;
                }
            } else if (isTaggedFallbackBuffer) {
                // Skip redundant ComPtr AddRef/Release + GetDesc() on shared tagBuffer_!
                prov.srvDimension = D3D12_SRV_DIMENSION_BUFFER;
                prov.srvFormat = decodedView.desc.Format;
                prov.srvComponentMapping = decodedView.useDefaultDesc
                    ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                    : SanitizeSrvComponentMapping(decodedView.desc.Shader4ComponentMapping);
                prov.srvTitleAddr = bufMeta.titleAddr;
                prov.srvTitleByteSize = bufMeta.resByteSize;
                prov.srvTitleFirstElement = bufMeta.firstElement;
                prov.srvTitleNumElements = bufMeta.numElements;
                prov.srvTitleStride = bufMeta.stride;
                prov.srvBufferFlags = bufMeta.flags;
                prov.srvResolvedOffsetBytes = bufMeta.resolvedOffset;
                prov.srvIsTaggedFallback = true;
                prov.srvWidth = (knownNativeBufWidth != 0u)
                    ? knownNativeBufWidth
                    : static_cast<UINT>((std::min)(bufMeta.resByteSize, static_cast<UINT64>(UINT_MAX)));
                prov.srvHeight = 1u;
            } else {
                prov.srvResource = std::move(decodedView.resource);
                prov.srvDimension = decodedView.desc.ViewDimension;
                prov.srvComponentMapping = decodedView.useDefaultDesc
                    ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                    : SanitizeSrvComponentMapping(decodedView.desc.Shader4ComponentMapping);
                D3D12_RESOURCE_DESC rdesc{};
                const bool hasResource = (prov.srvResource != nullptr);
                if (hasResource &&
                    !decodedView.useDefaultDesc &&
                    decodedView.desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                    // Fast path for buffer SRVs: avoid COM ID3D12Resource::GetDesc() on every call.
                    if (knownNativeBufWidth != 0u) {
                        prov.srvWidth = knownNativeBufWidth;
                    } else {
                        const UINT64 widthEpoch = canMemoBytes
                            ? curBufInvEpoch
                            : g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire);
                        prov.srvWidth = GetCachedNativeBufferWidth(tlCaches, prov.srvResource.Get(), widthEpoch);
                    }
                    prov.srvHeight = 1u;
                    prov.srvFormat = decodedView.desc.Format;
                } else if (hasResource) {
                    const UINT64 texDescEpoch = (canMemoBytes && curTexInvEpoch != 0ull)
                        ? curTexInvEpoch
                        : g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire);
                    rdesc = GetCachedNativeTextureDesc(tlCaches, prov.srvResource.Get(), texDescEpoch);
                    prov.srvWidth = static_cast<UINT>((std::min)(rdesc.Width, static_cast<UINT64>(UINT_MAX)));
                    prov.srvHeight = rdesc.Height;
                    prov.uavDepth = static_cast<UINT>(rdesc.DepthOrArraySize ? rdesc.DepthOrArraySize : 1u);
                    prov.srvFormat = decodedView.useDefaultDesc ? rdesc.Format : decodedView.desc.Format;
                    prov.srvCachedRtDsUavFlags =
                        pc_compat::ScarlettDescriptorReverseMap::CachedRtDsUavFlagFromDesc(rdesc, prov.srvFormat);
                    if (decodedView.useDefaultDesc && prov.srvDimension == D3D12_SRV_DIMENSION_UNKNOWN) {
                        switch (rdesc.Dimension) {
                        case D3D12_RESOURCE_DIMENSION_BUFFER:
                            prov.srvDimension = D3D12_SRV_DIMENSION_BUFFER;
                            break;
                        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
                            prov.srvDimension = (rdesc.DepthOrArraySize > 1u)
                                ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
                                : D3D12_SRV_DIMENSION_TEXTURE1D;
                            break;
                        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
                            if (rdesc.SampleDesc.Count > 1u) {
                                prov.srvDimension = (rdesc.DepthOrArraySize > 1u)
                                    ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY
                                    : D3D12_SRV_DIMENSION_TEXTURE2DMS;
                            } else {
                                prov.srvDimension = (rdesc.DepthOrArraySize > 1u)
                                    ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                                    : D3D12_SRV_DIMENSION_TEXTURE2D;
                            }
                            break;
                        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
                            prov.srvDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                            break;
                        default:
                            prov.srvDimension = D3D12_SRV_DIMENSION_UNKNOWN;
                            break;
                        }
                    }
                    if (decodedView.useDefaultDesc && rdesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                        prov.srvMostDetailedMip = 0u;
                        prov.srvMipLevels = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
                        prov.uavFirstWSlice = 0u;
                        prov.uavWSize = prov.uavDepth;
                    }
                } else {
                    prov.srvFormat = decodedView.desc.Format;
                }
                if (decodedView.desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                    prov.srvTitleAddr = bufMeta.titleAddr;
                    prov.srvTitleByteSize = bufMeta.resByteSize;
                    prov.srvTitleFirstElement = bufMeta.firstElement;
                    prov.srvTitleNumElements = bufMeta.numElements;
                    prov.srvTitleStride = bufMeta.stride;
                    prov.srvBufferFlags = bufMeta.flags;
                    prov.srvResolvedOffsetBytes = bufMeta.resolvedOffset;
                    prov.srvIsTaggedFallback = bufMeta.isTaggedFallback;
                } else if (!decodedView.useDefaultDesc) {
                    const auto populateTextureMip = [&](UINT mostDetailedMip, UINT mipLevels, float minLodClamp) noexcept {
                        if (hasResource && rdesc.MipLevels > 0u) {
                            const UINT maxMip = static_cast<UINT>(rdesc.MipLevels) - 1u;
                            prov.srvMostDetailedMip = (std::min)(mostDetailedMip, maxMip);
                            const UINT remMips = static_cast<UINT>(rdesc.MipLevels) - prov.srvMostDetailedMip;
                            prov.srvMipLevels = (mipLevels == 0u || mipLevels == UINT_MAX)
                                ? remMips
                                : (std::min)(mipLevels, remMips);
                        } else {
                            prov.srvMostDetailedMip = mostDetailedMip;
                            prov.srvMipLevels = mipLevels;
                        }
                        prov.srvMinLodClamp = (std::isfinite(minLodClamp) && minLodClamp > 0.0f)
                            ? minLodClamp
                            : 0.0f;
                    };
                    const UINT totalDepthOrArray = prov.uavDepth ? prov.uavDepth : 1u;
                    switch (decodedView.desc.ViewDimension) {
                    case D3D12_SRV_DIMENSION_TEXTURE1D:
                        populateTextureMip(decodedView.desc.Texture1D.MostDetailedMip,
                                           decodedView.desc.Texture1D.MipLevels,
                                           decodedView.desc.Texture1D.ResourceMinLODClamp);
                        prov.uavFirstWSlice = 0u;
                        prov.uavWSize = 1u;
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
                        populateTextureMip(decodedView.desc.Texture1DArray.MostDetailedMip,
                                           decodedView.desc.Texture1DArray.MipLevels,
                                           decodedView.desc.Texture1DArray.ResourceMinLODClamp);
                        prov.uavFirstWSlice = (decodedView.desc.Texture1DArray.FirstArraySlice < totalDepthOrArray)
                            ? decodedView.desc.Texture1DArray.FirstArraySlice
                            : (totalDepthOrArray - 1u);
                        prov.uavWSize = ResolveConcreteSliceCount(
                            prov.uavFirstWSlice, decodedView.desc.Texture1DArray.ArraySize, totalDepthOrArray);
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURE2D:
                        populateTextureMip(decodedView.desc.Texture2D.MostDetailedMip,
                                           decodedView.desc.Texture2D.MipLevels,
                                           decodedView.desc.Texture2D.ResourceMinLODClamp);
                        prov.uavFirstWSlice = 0u;
                        prov.uavWSize = 1u;
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                        populateTextureMip(decodedView.desc.Texture2DArray.MostDetailedMip,
                                           decodedView.desc.Texture2DArray.MipLevels,
                                           decodedView.desc.Texture2DArray.ResourceMinLODClamp);
                        prov.uavFirstWSlice = (decodedView.desc.Texture2DArray.FirstArraySlice < totalDepthOrArray)
                            ? decodedView.desc.Texture2DArray.FirstArraySlice
                            : (totalDepthOrArray - 1u);
                        prov.uavWSize = ResolveConcreteSliceCount(
                            prov.uavFirstWSlice, decodedView.desc.Texture2DArray.ArraySize, totalDepthOrArray);
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
                        prov.srvMostDetailedMip = 0u;
                        prov.srvMipLevels = 1u;
                        prov.uavFirstWSlice = 0u;
                        prov.uavWSize = 1u;
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
                        prov.srvMostDetailedMip = 0u;
                        prov.srvMipLevels = 1u;
                        prov.uavFirstWSlice = (decodedView.desc.Texture2DMSArray.FirstArraySlice < totalDepthOrArray)
                            ? decodedView.desc.Texture2DMSArray.FirstArraySlice
                            : (totalDepthOrArray - 1u);
                        prov.uavWSize = ResolveConcreteSliceCount(
                            prov.uavFirstWSlice, decodedView.desc.Texture2DMSArray.ArraySize, totalDepthOrArray);
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURE3D:
                        populateTextureMip(decodedView.desc.Texture3D.MostDetailedMip,
                                           decodedView.desc.Texture3D.MipLevels,
                                           decodedView.desc.Texture3D.ResourceMinLODClamp);
                        prov.uavFirstWSlice = 0u;
                        prov.uavWSize = totalDepthOrArray;
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURECUBE:
                        populateTextureMip(decodedView.desc.TextureCube.MostDetailedMip,
                                           decodedView.desc.TextureCube.MipLevels,
                                           decodedView.desc.TextureCube.ResourceMinLODClamp);
                        prov.uavFirstWSlice = 0u;
                        prov.uavWSize = (std::min)(6u, totalDepthOrArray);
                        break;
                    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                        populateTextureMip(decodedView.desc.TextureCubeArray.MostDetailedMip,
                                           decodedView.desc.TextureCubeArray.MipLevels,
                                           decodedView.desc.TextureCubeArray.ResourceMinLODClamp);
                        prov.uavFirstWSlice = (decodedView.desc.TextureCubeArray.First2DArrayFace < totalDepthOrArray)
                            ? decodedView.desc.TextureCubeArray.First2DArrayFace
                            : 0u;
                        {
                            const UINT remFaces = totalDepthOrArray - prov.uavFirstWSlice;
                            const UINT reqCubes = decodedView.desc.TextureCubeArray.NumCubes;
                            const UINT reqFaces = (reqCubes == 0u || reqCubes == UINT_MAX || reqCubes > remFaces / 6u)
                                ? (remFaces - (remFaces % 6u))
                                : (reqCubes * 6u);
                            prov.uavWSize = reqFaces ? reqFaces : (std::min)(6u, totalDepthOrArray);
                        }
                        break;
                    default:
                        break;
                    }
                }
            }
            if (prov.srvComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) {
                static std::atomic<uint32_t> s_swizzleLogCount{0u};
                if (s_swizzleLogCount.load(std::memory_order_relaxed) < 16u) {
                    const uint32_t idx = s_swizzleLogCount.fetch_add(1u, std::memory_order_relaxed);
                    if (idx < 16u) {
                        char swizzleBuf[256]{};
                        const UINT m = prov.srvComponentMapping;
                        std::snprintf(
                            swizzleBuf, sizeof(swizzleBuf),
                            "[pc_compat][srv_swizzle] #%u/16 deferred=%u fmt=%u dim=%u size=%ux%u "
                            "mapping=0x%04X (R=%u,G=%u,B=%u,A=%u) dest=0x%llX\n",
                            idx + 1u,
                            deferredTex.isDeferred ? 1u : 0u,
                            static_cast<UINT>(prov.srvFormat),
                            static_cast<UINT>(prov.srvDimension),
                            prov.srvWidth,
                            prov.srvHeight,
                            m,
                            D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(0, m),
                            D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(1, m),
                            D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(2, m),
                            D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(3, m),
                            static_cast<unsigned long long>(destination));
                        OutputDebugStringA(swizzleBuf);
                    }
                }
            }

            const uint8_t resultCacheClass = deferredTex.isDeferred
                ? 2u
                : (prov.srvDimension == D3D12_SRV_DIMENSION_BUFFER
                       ? (isTaggedFallbackBuffer ? 1u : 3u)
                       : 0u);
            if (canMemoBytes) {
                if (resultCacheClass == 1u || resultCacheClass == 3u) {
                    if (curBufInvEpoch == 0ull) {
                        curBufInvEpoch = g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire);
                    }
                    if (resultCacheClass == 3u && curUnmapEpoch == 0ull && self->activePassShared) {
                        curUnmapEpoch = self->activePassShared->umaUnmapEpoch.load(std::memory_order_acquire);
                    }
                } else {
                    if (curTexInvEpoch == 0ull) {
                        curTexInvEpoch = g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire);
                    }
                    if (self->activePassShared) {
                        if (curEvictionEpoch == 0ull) {
                            curEvictionEpoch = self->activePassShared->umaEvictionEpoch.load(std::memory_order_acquire);
                        }
                        if (curUnmapEpoch == 0ull) {
                            curUnmapEpoch = self->activePassShared->umaUnmapEpoch.load(std::memory_order_acquire);
                        }
                    }
                }
            }
            const UINT64 resultInvEpoch =
                (resultCacheClass == 1u || resultCacheClass == 3u) ? curBufInvEpoch : curTexInvEpoch;

            bool skipReverseMapWrite = false;
            SrvRevMapMemoEntry* revSlot = nullptr;
            UINT64 provSig = 0ull;
            const UINT64 provAddr = deferredTex.isDeferred ? prov.srvDeferredTitleAddr : prov.srvTitleAddr;
            uint8_t flagsByte = 0u;
            uint16_t fmtDim = 0u;
            uint32_t minLodBits = 0u;
            uint8_t resultRevMapEpochKind = 0u;
            UINT64 stampedRevMapEvictEp = 0ull;

            // Brand-new synthetic tokens are globally unique, so skip tlRevCache and the extra
            // EpochKindForProvenance() call (which would invoke prov.srvResource->GetDesc() again);
            // RecordFromBytes outputs postRecordRevMapEp and postRecordEpochKind directly.
            // For non-synthetic writes, also skip EpochKindForProvenance() completely: on a tlRevCache
            // hit revSlot already carries the verified revMapEpochKind (all DetermineTier inputs match);
            // on a miss RecordFromBytes returns postRecordEpochKind directly.
            if (!usedSyntheticWrite && canMemoBytes && hasNativeBytes) {
                flagsByte =
                    (prov.srvIsDeferredUmaTexture ? 1u : 0u) |
                    (prov.srvIsTaggedFallback ? 2u : 0u);
                fmtDim = static_cast<uint16_t>(
                    (static_cast<UINT>(prov.srvFormat) & 0x0FFFu) |
                    ((static_cast<UINT>(prov.srvDimension) & 0x0Fu) << 12u));
                minLodBits = std::bit_cast<uint32_t>(prov.srvMinLodClamp);
                auto* tlRevCache = EnsureRevCache(tlCaches);
                if (tlRevCache) {
                    const UINT64 nbHash = HashBytes64(
                        nativeBytes, trackedBytes,
                        reinterpret_cast<UINT64>(self->descriptorReverseMap.get()));
                    provSig = HashBytes64(&minLodBits, sizeof(minLodBits),
                        HashBytes64(&prov.srvWidth, sizeof(prov.srvWidth),
                            (static_cast<UINT64>(prov.srvHeight) << 32u) ^
                            (static_cast<UINT64>(prov.srvMostDetailedMip) << 16u) ^
                            static_cast<UINT64>(prov.srvMipLevels) ^
                            (static_cast<UINT64>(prov.srvBufferFlags) << 24u) ^
                            (static_cast<UINT64>(prov.uavDepth) << 40u) ^
                            (static_cast<UINT64>(prov.uavFirstWSlice) << 12u) ^
                            (static_cast<UINT64>(prov.uavWSize) << 4u) ^
                            prov.srvResolvedOffsetBytes ^
                            prov.srvDeferredBackingBytes));
                    revSlot = &(*tlRevCache)[static_cast<size_t>(nbHash) & (kSrvRevCacheSize - 1u)];
                    if (revSlot->revMapPtr == self->descriptorReverseMap.get() &&
                        revSlot->cacheClass == resultCacheClass &&
                        AreSrvResourceEpochsValid(self, revSlot->cacheClass, revSlot->evictionEpoch,
                                                  revSlot->unmapEpoch, revSlot->srvInvEpoch) &&
                        revSlot->descLen == static_cast<uint8_t>(trackedBytes) &&
                        revSlot->flagsByte == flagsByte &&
                        revSlot->fmtDim == fmtDim &&
                        revSlot->resourcePtr == prov.srvResource.Get() &&
                        revSlot->addr == provAddr &&
                        revSlot->firstElem == prov.srvTitleFirstElement &&
                        revSlot->numElems == prov.srvTitleNumElements &&
                        revSlot->stride == prov.srvTitleStride &&
                        revSlot->compMapping == prov.srvComponentMapping &&
                        revSlot->minLodBits == minLodBits &&
                        revSlot->provSig == provSig &&
                        std::memcmp(revSlot->descBytes.data(), nativeBytes, trackedBytes) == 0 &&
                        VerifyOrRefreshRevMapEpoch(self->descriptorReverseMap.get(),
                                                   revSlot->revMapEpochKind,
                                                   revSlot->revMapEvictEp,
                                                   nativeBytes,
                                                   trackedBytes,
                                                   pc_compat::DescriptorProvenanceKind::Srv)) {
                        resultRevMapEpochKind = revSlot->revMapEpochKind;
                        stampedRevMapEvictEp = revSlot->revMapEvictEp;
                        skipReverseMapWrite = true;
                    }
                }
            }

            bool revMapOk = skipReverseMapWrite;
            if (!skipReverseMapWrite) {
                UINT64 postRecordRevMapEp = 0ull;
                auto postRecordEpochKind = pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind::Global;
                const SIZE_T revNativeCpuPtr = usedSyntheticWrite ? 0u : nativeCpu.ptr;
                const bool recorded = hasNativeBytes
                    ? self->descriptorReverseMap->RecordFromBytes(
                          nativeBytes, trackedBytes, revNativeCpuPtr, prov,
                          &postRecordRevMapEp, &postRecordEpochKind)
                    : self->descriptorReverseMap->RecordFromCpuSlotWithEpoch(
                          nativeCpu.ptr, prov, &postRecordRevMapEp, &postRecordEpochKind);
                revMapOk = recorded;
                if (recorded) {
                    resultRevMapEpochKind = static_cast<uint8_t>(postRecordEpochKind);
                    stampedRevMapEvictEp = postRecordRevMapEp;
                }
                if (recorded && revSlot) {
                    revSlot->revMapPtr = self->descriptorReverseMap.get();
                    revSlot->evictionEpoch = curEvictionEpoch;
                    revSlot->unmapEpoch = curUnmapEpoch;
                    revSlot->srvInvEpoch = resultInvEpoch;
                    revSlot->revMapEvictEp = stampedRevMapEvictEp;
                    revSlot->cacheClass = resultCacheClass;
                    revSlot->revMapEpochKind = resultRevMapEpochKind;
                    revSlot->provSig = provSig;
                    revSlot->resourcePtr = prov.srvResource.Get();
                    revSlot->addr = provAddr;
                    revSlot->firstElem = prov.srvTitleFirstElement;
                    revSlot->numElems = prov.srvTitleNumElements;
                    revSlot->stride = prov.srvTitleStride;
                    revSlot->compMapping = prov.srvComponentMapping;
                    revSlot->minLodBits = minLodBits;
                    revSlot->descLen = static_cast<uint8_t>(trackedBytes);
                    revSlot->flagsByte = flagsByte;
                    revSlot->fmtDim = fmtDim;
                    std::memcpy(revSlot->descBytes.data(), nativeBytes, trackedBytes);
                }
            }

            bool isPlaceholderMismatch = false;
            if (!deferredTex.isDeferred &&
                prov.srvResource != nullptr &&
                prov.srvDimension != D3D12_SRV_DIMENSION_BUFFER &&
                prov.srvWidth <= 1u && prov.srvHeight <= 1u &&
                hasInputSnap && inputResRead >= 0x1Cu) {
                const UINT64 reqW = ReadLeU64(inputResBuf, 0x10u);
                const UINT reqH = ReadLeU32(inputResBuf, 0x18u);
                if (reqW > 1ull || reqH > 1u) {
                    isPlaceholderMismatch = true;
                }
            }
            const bool isTransientTier =
                (resultRevMapEpochKind ==
                 static_cast<uint8_t>(pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind::Transient));
            const bool nonSynthImmortalTag =
                !usedSyntheticWrite &&
                (resultCacheClass == 1u || resultCacheClass == 2u) &&
                decodedTagResourceRaw != nullptr && !decodedView.useDefaultDesc;
            const bool nonSynthCopyable =
                !usedSyntheticWrite &&
                !nonSynthImmortalTag &&
                (resultCacheClass == 3u || resultCacheClass == 0u) &&
                nativeCpu.ptr != 0u;
            const bool eligibleForInputMemo =
                !isTransientTier &&
                hasCanonicalKey && hasNativeBytes && revMapOk && !isPlaceholderMismatch &&
                ((usedSyntheticWrite &&
                  (resultCacheClass == 1u || resultCacheClass == 2u || resultCacheClass == 3u)) ||
                 nonSynthImmortalTag ||
                 nonSynthCopyable);
            if (eligibleForInputMemo) {
                if (nonSynthImmortalTag) {
                    if (resultCacheClass == 2u) {
                        curDefTexTagEpoch = pc_compat::srv_backing::g_deferredTexTagCreationEpoch.load(std::memory_order_acquire);
                    } else {
                        curTagBufEpoch = pc_compat::srv_backing::g_tagBufCreationEpoch.load(std::memory_order_acquire);
                    }
                }
                const UINT encodedStride = usedSyntheticWrite &&
                    decodedView.desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER
                    ? pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                          decodedView.desc.Format, bufMeta.stride,
                          (bufMeta.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u)
                    : 0u;
                if (inputSet) {
                    StoreInputMemo(
                        inputSet, self, stamp, keyHash, canonicalKey,
                        nonSynthImmortalTag ? decodedTagResourceRaw : nullptr,
                        nonSynthCopyable ? nativeCpu.ptr : 0u,
                        nonSynthImmortalTag
                            ? ((resultCacheClass == 2u) ? curDefTexTagEpoch : curTagBufEpoch)
                            : 0ull,
                        nonSynthImmortalTag ? &decodedView.desc : nullptr,
                        curEvictionEpoch, curUnmapEpoch, resultInvEpoch, stampedRevMapEvictEp,
                        resultCacheClass, resultRevMapEpochKind,
                        usedSyntheticWrite ? 1u : 0u, nativeBytes, trackedBytes, encodedStride);
                }
                if (usedSyntheticWrite) {
                    if (auto* sharedCache = SharedSrvContentCache::Instance()) {
                        SharedSrvContentEntry sharedEntry{};
                        sharedEntry.stamp = stamp;
                        sharedEntry.device = self;
                        sharedEntry.desktopPtr = self->desktop.Get();
                        sharedEntry.descriptorsPtr = self->descriptors.get();
                        sharedEntry.srvBackingPtr = self->srvBacking.get();
                        sharedEntry.revMapPtr = self->descriptorReverseMap.get();
                        sharedEntry.keyHash = keyHash;
                        sharedEntry.evictionEpoch = curEvictionEpoch;
                        sharedEntry.unmapEpoch = curUnmapEpoch;
                        sharedEntry.srvInvEpoch = resultInvEpoch;
                        sharedEntry.revMapEvictEp = stampedRevMapEvictEp;
                        sharedEntry.key = canonicalKey;
                        sharedEntry.encodedStride = encodedStride;
                        sharedEntry.descLen = static_cast<uint8_t>(trackedBytes);
                        sharedEntry.cacheClass = resultCacheClass;
                        sharedEntry.revMapEpochKind = resultRevMapEpochKind;
                        std::memcpy(sharedEntry.descBytes.data(), nativeBytes, trackedBytes);
                        sharedEntry.valid = 1u;
                        sharedCache->Insert(sharedEntry);
                    }
                }
            }
        }
    }
    if (hr == S_OK && decodedOk &&
        TranslatedOnlyModeEnabled() &&
        !usedSyntheticWrite &&
        canMemoBytes &&
        hasCanonicalKey &&
        hasInputSnap &&
        pc_compat::descriptor_bridge_detail::HeapGeneration() == curHeapEpochForTranslated) {
        TranslatedSrvMemoEntry newEntry{};
        auto memoKind = TranslatedSrvMemoKind::None;
        bool epochsStable = false;

        if (canonicalKey.isBuffer == 0u) {
            if (deferredTex.isDeferred) {
                memoKind = TranslatedSrvMemoKind::DeferredUmaTex;
                newEntry.deferredDesc.titleAddr = deferredTex.titleAddr;
                newEntry.deferredDesc.backingBytes = deferredTex.backingBytes;
                newEntry.deferredDesc.scarlettDesc = deferredTex.scarlettDesc;
                newEntry.deferredDesc.createFmt = deferredTex.createFmt;
                newEntry.deferredDesc.viewFmt = deferredTex.viewFmt;
                newEntry.deferredDesc.expectedDim = deferredTex.expectedDim;
                newEntry.deferredDesc.viewDim = deferredTex.viewDim;
                newEntry.deferredDesc.width = deferredTex.width;
                newEntry.deferredDesc.height = deferredTex.height;
                newEntry.deferredDesc.depthOrArray = deferredTex.depthOrArray;
                newEntry.deferredDesc.mipLevels = deferredTex.mipLevels;
                newEntry.deferredDesc.mostDetailedMip = deferredTex.mostDetailedMip;
                newEntry.deferredDesc.srvMipLevels = deferredTex.srvMipLevels;
                newEntry.deferredDesc.minResidentMip = deferredTex.minResidentMip;
                newEntry.deferredDesc.minLodClamp = deferredTex.minLodClamp;
                newEntry.deferredDesc.shader4ComponentMapping = deferredTex.shader4ComponentMapping;
                epochsStable = true;
            } else if (canonicalKey.words[12] == 0ull && !decodedView.resource && !decodedView.useDefaultDesc) {
                memoKind = TranslatedSrvMemoKind::NullSrv;
                newEntry.nullSrvDesc = decodedView.desc;
                epochsStable = true;
            } else if (decodedView.resource != nullptr) {
                pc_compat::srv_backing::UmaTextureCoherencyEntry cohEntry{};
                const bool inCoh = pc_compat::srv_backing::UmaTextureCoherencyCache::Instance().Lookup(
                    decodedView.resource.Get(), cohEntry);
                if (inCoh) {
                    if (IsEligibleTranslatedOnlyBcSrvInput(inputResBuf, inputResRead, inputViewBuf, inputViewRead) &&
                        pc_compat::srv_backing::IsBlockCompressedFormat(decodedView.desc.Format) &&
                        cohEntry.uploaded && cohEntry.minUploadedMip == 0u) {
                        const D3D12_RESOURCE_DESC rdesc =
                            GetCachedNativeTextureDesc(tlCaches, decodedView.resource.Get(), curTexInvEpoch);
                        const UINT64 reqW = ReadLeU64(inputResBuf, 0x10u);
                        const UINT reqH = ReadLeU32(inputResBuf, 0x18u);
                        constexpr D3D12_RESOURCE_FLAGS kDynamicTexFlags =
                            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                        if (rdesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                            rdesc.Width >= 4ull && rdesc.Height >= 4u &&
                            rdesc.Width == reqW && rdesc.Height == reqH &&
                            (rdesc.Flags & kDynamicTexFlags) == 0 &&
                            pc_compat::srv_backing::IsBlockCompressedFormat(rdesc.Format)) {
                            memoKind = TranslatedSrvMemoKind::ImmutableUmaBcTex;
                            epochsStable = (!self->activePassShared ||
                                            self->activePassShared->umaEvictionEpoch.load(std::memory_order_acquire) == curEvictionEpoch);
                        }
                    }
                } else if (canonicalKey.words[12] != 0ull && self->resourceRegistry) {
                    const auto viewDim = static_cast<D3D12_SRV_DIMENSION>(static_cast<UINT32>(canonicalKey.words[7] >> 32u));
                    const D3D12_RESOURCE_DIMENSION expectedDim = pc_compat::srv_backing::ExpectedResourceDim(viewDim);
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
                    if (self->resourceRegistry->TryPeekAnyMetadata(canonicalKey.words[12], meta, expectedDim) &&
                        meta.exactBase && meta.desc.Dimension == expectedDim) {
                        memoKind = TranslatedSrvMemoKind::RegisteredNativeTex;
                        epochsStable = (g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire) == curTexInvEpoch);
                    }
                }
            }
        } else {
            using Src = pc_compat::srv_backing::DecodedBufferSource;
            if (bufSourceInfo.source == Src::Null) {
                memoKind = TranslatedSrvMemoKind::NullSrv;
                if (!decodedView.resource && !decodedView.useDefaultDesc) {
                    newEntry.nullSrvDesc = decodedView.desc;
                }
                epochsStable = true;
            } else if (bufSourceInfo.source == Src::RegisteredUpload ||
                       bufSourceInfo.source == Src::RegisteredGpuOnly) {
                memoKind = TranslatedSrvMemoKind::RegisteredNativeBuf;
                epochsStable = (g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire) == curBufInvEpoch);
            } else if (bufSourceInfo.source == Src::UmaSlab ||
                       bufSourceInfo.source == Src::UmaUpload) {
                bool hasDigest = bufSourceInfo.hasDigest;
                uint64_t dLo = bufSourceInfo.digestLo;
                uint64_t dHi = bufSourceInfo.digestHi;
                if (!hasDigest && bufSourceInfo.umaCpuAddr != 0ull && bufSourceInfo.umaCopyBytes > 0ull) {
                    constexpr UINT64 kFullDigestMaxBytes = 64ull * 1024ull;
                    hasDigest = pc_compat::srv_backing::SafeHashUmaBytes128(
                        bufSourceInfo.umaCpuAddr, bufSourceInfo.umaCopyBytes,
                        bufSourceInfo.umaCopyBytes <= kFullDigestMaxBytes, dLo, dHi);
                }
                if (hasDigest && bufSourceInfo.umaCpuAddr != 0ull && bufSourceInfo.umaCopyBytes > 0ull) {
                    memoKind = TranslatedSrvMemoKind::UmaBuf;
                    newEntry.umaCpuAddr = bufSourceInfo.umaCpuAddr;
                    newEntry.umaCopyBytes = bufSourceInfo.umaCopyBytes;
                    newEntry.digestLo = dLo;
                    newEntry.digestHi = dHi;
                    newEntry.isSlab = (bufSourceInfo.source == Src::UmaSlab) ? 1u : 0u;
                    newEntry.slabIsDynamic = bufSourceInfo.slabIsDynamic ? 1u : 0u;
                    newEntry.slabIdx = bufSourceInfo.slabIdx;
                    newEntry.slabGen = bufSourceInfo.slabGen;
                    newEntry.slabOwnerEpoch = bufSourceInfo.slabOwnerEpoch;
                    newEntry.bypassedRegisteredDefault = bufSourceInfo.bypassedRegisteredDefault ? 1u : 0u;
                    epochsStable = (g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire) == curBufInvEpoch);
                }
            }
        }

        if (memoKind != TranslatedSrvMemoKind::None && epochsStable) {
            uint8_t destBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
            const uint32_t postSlotInvGen = LoadSrvSlotInvGen(destination);
            if (FastSehCopyCurrentProcessMemory(
                    destBytes, reinterpret_cast<const void*>(destination), trackedBytes) &&
                LoadSrvSlotInvGen(destination) == postSlotInvGen) {
                bool validToMemo = false;
                uint8_t isMirrorTok = 0u;
                if (trackedBytes >= sizeof(pc_compat::ScarlettDescriptorBridge::CpuMirrorToken) &&
                    self->descriptors->CpuCopyMirrorEnabled()) {
                    pc_compat::ScarlettDescriptorBridge::CpuMirrorToken tok{};
                    std::memcpy(&tok, destBytes, sizeof(tok));
                    const uint32_t tokKind = tok.kindAndGen & 0xFu;
                    if (tok.magic == pc_compat::ScarlettDescriptorBridge::kCpuMirrorTokenMagic) {
                        if (memoKind == TranslatedSrvMemoKind::DeferredUmaTex &&
                            tokKind == static_cast<uint32_t>(
                                pc_compat::ScarlettDescriptorBridge::kCpuMirrorKindDeferredUmaTex)) {
                            validToMemo = true;
                            isMirrorTok = 2u;
                        } else if (memoKind != TranslatedSrvMemoKind::DeferredUmaTex &&
                                   tokKind == static_cast<uint32_t>(
                                       pc_compat::ScarlettDescriptorBridge::kCpuMirrorKindSrv)) {
                            validToMemo = true;
                            isMirrorTok = 1u;
                        }
                    }
                }
                if (!validToMemo && memoKind != TranslatedSrvMemoKind::DeferredUmaTex &&
                    self->descriptors->TryReuseIdenticalSrvSlot(destination, destBytes, trackedBytes)) {
                    validToMemo = true;
                    isMirrorTok = 0u;
                }
                if (validToMemo) {
                    newEntry.device = self;
                    newEntry.desktopPtr = self->desktop.Get();
                    newEntry.descriptorsPtr = self->descriptors.get();
                    newEntry.srvBackingPtr = self->srvBacking.get();
                    newEntry.keyHash = keyHash;
                    newEntry.heapEpoch = curHeapEpochForTranslated;
                    newEntry.invEpoch = (canonicalKey.isBuffer != 0u) ? curBufInvEpoch : curTexInvEpoch;
                    newEntry.evictionEpoch = curEvictionEpoch;
                    newEntry.mappingEpoch = curMappingEpoch;
                    newEntry.unmapEpoch = curUnmapEpoch;
                    newEntry.descLen = static_cast<uint8_t>(trackedBytes);
                    newEntry.isMirrorToken = isMirrorTok;
                    newEntry.kind = static_cast<uint8_t>(memoKind);
                    newEntry.valid = 1u;
                    newEntry.key = canonicalKey;
                    std::memcpy(newEntry.destBytes.data(), destBytes, trackedBytes);
                    StoreTranslatedSrvL1(EnsureTranslatedSrvCache(tlCaches), newEntry);
                    if (auto* sharedTranslated = SharedTranslatedSrvCache::Instance()) {
                        sharedTranslated->Insert(newEntry);
                    }
                }
            }
        }
    }

    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> srvTotal{0};
        static std::atomic<UINT64> srvOk{0};
        static std::atomic<UINT64> srvFail{0};
        const UINT64 total = srvTotal.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const UINT64 ok = (hr == S_OK)
            ? (srvOk.fetch_add(1u, std::memory_order_relaxed) + 1u)
            : srvOk.load(std::memory_order_relaxed);
        const UINT64 fail = (hr != S_OK)
            ? (srvFail.fetch_add(1u, std::memory_order_relaxed) + 1u)
            : srvFail.load(std::memory_order_relaxed);
        if (total <= 16u || (total & (total - 1u)) == 0u) {
            const auto st = self->srvBacking
                ? self->srvBacking->SnapshotStats()
                : pc_compat::ScarlettSrvBackingResolver::Stats{};
            pc_compat::Trace("[pc_compat] Scarlett slot 0x230 SRV dest=0x%llX hr=0x%08lX total=%llu ok=%llu fail=%llu "
                             "buf=%llu/%llu/%llu/%llu tex=%llu/%llu/%llu umaKB=%llu umaTex=%llu umaTexMB=%llu evict=%llu ph=%llu defTex=%llu",
                             static_cast<unsigned long long>(destination), static_cast<DWORD>(hr),
                             static_cast<unsigned long long>(total), static_cast<unsigned long long>(ok),
                             static_cast<unsigned long long>(fail),
                             static_cast<unsigned long long>(st.bufExact),
                             static_cast<unsigned long long>(st.bufInterval),
                             static_cast<unsigned long long>(st.bufUmaUpload),
                             static_cast<unsigned long long>(st.bufFallback),
                             static_cast<unsigned long long>(st.texExact),
                             static_cast<unsigned long long>(st.texUmaUploaded),
                             static_cast<unsigned long long>(st.texPlaceholder),
                             static_cast<unsigned long long>(st.umaUploadBytes / 1024ull),
                             static_cast<unsigned long long>(st.umaTextureCount),
                             static_cast<unsigned long long>(st.umaTextureBytes / (1024ull * 1024ull)),
                             static_cast<unsigned long long>(st.umaTextureEvictions),
                             static_cast<unsigned long long>(st.placeholderCount),
                             static_cast<unsigned long long>(st.texUmaDeferred));
        }
    }

    if (hr != S_OK && pc_compat::TraceEnabled()) {
        auto readSnapshot = [](const void* src, UINT32 (&words)[16], SIZE_T& outBytes) noexcept {
            outBytes = 0;
            if (!src) {
                return;
            }
            const HANDLE proc = GetCurrentProcess();
            SIZE_T got = 0;
            if (ReadProcessMemory(proc, src, words, sizeof(words), &got) && got > 0) {
                outBytes = got;
                return;
            }
            if (ReadProcessMemory(proc, src, words, 24, &got) && got > 0) {
                outBytes = got;
            }
        };
        UINT32 resWords[16]{};
        UINT32 viewWords[16]{};
        SIZE_T resRead = 0;
        SIZE_T viewRead = 0;
        readSnapshot(resourceInfo, resWords, resRead);
        readSnapshot(viewInfo, viewWords, viewRead);

        auto readU64 = [](const UINT32 (&words)[16], size_t byteOffset) noexcept -> UINT64 {
            const size_t idx = byteOffset / 4u;
            return static_cast<UINT64>(words[idx]) | (static_cast<UINT64>(words[idx + 1u]) << 32u);
        };
        const UINT32 resDim = resRead >= 4u ? resWords[0] : 0xFFFFFFFFu;
        const UINT32 viewFmt = viewRead >= 4u ? viewWords[0] : 0xFFFFFFFFu;
        const UINT32 viewDim = viewRead >= 8u ? viewWords[1] : 0xFFFFFFFFu;
        D3D12_RESOURCE_DIMENSION prefDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        if (resDim >= D3D12_RESOURCE_DIMENSION_BUFFER && resDim <= D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            prefDim = static_cast<D3D12_RESOURCE_DIMENSION>(resDim);
        }

        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata hit{};
        UINT32 hitSourceTag = 0u;
        bool hasHit = false;
        auto probeVa = [&](UINT64 va, UINT32 tag) noexcept {
            if (hasHit || !self->resourceRegistry || va < 0x100000000ull || va >= 0x800000000000ull) {
                return;
            }
            if (self->resourceRegistry->TryPeekAnyMetadata(va, hit, prefDim)) {
                hasHit = true;
                hitSourceTag = tag;
            }
        };
        if (viewRead >= 0x30u) {
            probeVa(readU64(viewWords, 0x28u), 0x128u);
        }
        if (!hasHit && viewRead >= 0x40u) {
            for (UINT32 off : {0x30u, 0x38u, 0x20u, 0x18u, 0x10u, 0x08u, 0x00u}) {
                probeVa(readU64(viewWords, off), 0x100u + off);
            }
        }
        if (!hasHit && resRead >= 0x40u) {
            for (UINT32 off : {0x38u, 0x30u, 0x28u, 0x20u, 0x18u, 0x10u, 0x08u, 0x00u}) {
                probeVa(readU64(resWords, off), 0x200u + off);
            }
        }

        struct SrvShapeKey {
            HRESULT hr;
            UINT32 resDim;
            UINT32 viewDim;
            UINT32 viewFmt;
            UINT32 hitTag;
            UINT32 hitExact;
        };
        static std::mutex shapeMutex;
        static std::array<SrvShapeKey, 32> seenShapes{};
        static size_t seenCount = 0;
        const SrvShapeKey key{hr, resDim, viewDim, viewFmt, hitSourceTag, hasHit && hit.exactBase ? 1u : 0u};
        size_t shapeIndex = 0;
        bool isNewShape = false;
        {
            std::lock_guard<std::mutex> lock(shapeMutex);
            bool found = false;
            for (size_t i = 0; i < seenCount; ++i) {
                const auto& s = seenShapes[i];
                if (s.hr == key.hr && s.resDim == key.resDim && s.viewDim == key.viewDim &&
                    s.viewFmt == key.viewFmt && s.hitTag == key.hitTag && s.hitExact == key.hitExact) {
                    found = true;
                    break;
                }
            }
            if (!found && seenCount < seenShapes.size()) {
                shapeIndex = seenCount + 1u;
                seenShapes[seenCount++] = key;
                isNewShape = true;
            }
        }
        if (isNewShape) {
            const UINT64 viewVa28 = viewRead >= 0x30u ? readU64(viewWords, 0x28u) : 0ull;
            MEMORY_BASIC_INFORMATION mbi{};
            const bool vqOk = viewVa28 != 0ull &&
                VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(viewVa28)), &mbi, sizeof(mbi)) != 0;
            pc_compat::Trace("[pc_compat] Scarlett 0x230 shape#%zu hr=0x%08lX res=%p(%zu) view=%p(%zu) "
                             "resW=%08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X",
                             shapeIndex, static_cast<DWORD>(hr), resourceInfo, resRead, viewInfo, viewRead,
                             resWords[0], resWords[1], resWords[2], resWords[3], resWords[4], resWords[5],
                             resWords[6], resWords[7], resWords[8], resWords[9], resWords[10], resWords[11],
                             resWords[12], resWords[13]);
            pc_compat::Trace("[pc_compat] Scarlett 0x230 shape#%zu viewW=%08X %08X %08X %08X %08X %08X %08X %08X "
                             "%08X %08X %08X %08X %08X %08X %08X %08X",
                             shapeIndex, viewWords[0], viewWords[1], viewWords[2], viewWords[3], viewWords[4],
                             viewWords[5], viewWords[6], viewWords[7], viewWords[8], viewWords[9], viewWords[10],
                             viewWords[11], viewWords[12], viewWords[13], viewWords[14], viewWords[15]);
            if (hasHit) {
                pc_compat::Trace("[pc_compat] Scarlett 0x230 shape#%zu regHit tag=0x%X exact=%u delta=0x%llX "
                                 "base=0x%llX nativeDim=%u w=%llu h=%u d=%u mips=%u fmt=%u flags=0x%X",
                                 shapeIndex, hitSourceTag, hit.exactBase ? 1u : 0u,
                                 static_cast<unsigned long long>(hit.offset),
                                 static_cast<unsigned long long>(hit.baseAddress),
                                 static_cast<UINT>(hit.desc.Dimension),
                                 static_cast<unsigned long long>(hit.desc.Width),
                                 hit.desc.Height, static_cast<UINT>(hit.desc.DepthOrArraySize),
                                 static_cast<UINT>(hit.desc.MipLevels), static_cast<UINT>(hit.desc.Format),
                                 static_cast<UINT>(hit.desc.Flags));
            } else {
                pc_compat::Trace("[pc_compat] Scarlett 0x230 shape#%zu regHit=none va28=0x%llX vq=%u state=0x%lX prot=0x%lX",
                                 shapeIndex, static_cast<unsigned long long>(viewVa28), vqOk ? 1u : 0u,
                                 vqOk ? mbi.State : 0ul, vqOk ? mbi.Protect : 0ul);
            }
        }
    }
}

void WriteShaderResourceViewXImmediate(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination) noexcept;
void WriteUnorderedAccessViewXImmediate(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination) noexcept;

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
        if (!FastSehCopyCurrentProcessMemory(
                staging.data(),
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleStartAddr)),
                static_cast<SIZE_T>(spanBytes))) {
            const UINT64 aliased = pc_compat::TranslateScarlettUmaAlias(titleStartAddr);
            if (aliased == 0ull || aliased == titleStartAddr ||
                !FastSehCopyCurrentProcessMemory(
                    staging.data(),
                    reinterpret_cast<const void*>(static_cast<UINT_PTR>(aliased)),
                    static_cast<SIZE_T>(spanBytes))) {
                return false;
            }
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
            if (it != entries_.end() && it->second.resource && it->second.mapped) {
                it->second.lastUse = ++clock_;
                if (it->second.contentHash != contentHash || it->second.validBytes != spanBytes) {
                    std::memcpy(it->second.mapped, staging.data(), static_cast<size_t>(spanBytes));
                    it->second.contentHash = contentHash;
                    it->second.validBytes = spanBytes;
                }
                outResource = it->second.resource;
                return true;
            }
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
                it->second.lastUse = ++clock_;
                if (it->second.contentHash != contentHash || it->second.validBytes != spanBytes) {
                    std::memcpy(it->second.mapped, staging.data(), static_cast<size_t>(spanBytes));
                    it->second.contentHash = contentHash;
                    it->second.validBytes = spanBytes;
                }
                outResource = it->second.resource;
                created->Unmap(0u, nullptr);
                return true;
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

// When a StructuredBuffer SRV targets a sub-allocation inside a registered native GPU-written
// buffer whose offset is 16B-aligned but not a multiple of StructureByteStride (e.g. stride=44/48
// at offset%stride!=0), DecodeBufferSrv skips the registered native buffer and would fall back
// to a stale CPU UPLOAD slab. Resolve it directly as a Desktop R32_TYPELESS RAW SRV while
// preserving the original structured stride for translated shaders.
bool TryDecodeUnalignedGpuStructuredBufferSrv(
    ScarlettDevice* self,
    const pc_compat::ScarlettDescriptorBridge::PendingRawWriteRequest& req,
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult& outResult) noexcept
{
    if (!self || !self->resourceRegistry || !TranslatedOnlyModeEnabled() ||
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
    const auto rawViewFmt = static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(viewPtr, 0x00u));
    const DXGI_FORMAT viewFmt = pc_compat::srv_backing::TranslateScarlettSrvFormat(rawViewFmt);
    const UINT64 firstElement = pc_compat::srv_backing::ReadU64(viewPtr, 0x10u);
    const UINT numElements = pc_compat::srv_backing::ReadU32(viewPtr, 0x18u);
    const UINT stride = pc_compat::srv_backing::ReadU32(viewPtr, 0x1Cu);
    const auto flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(pc_compat::srv_backing::ReadU32(viewPtr, 0x20u));
    const UINT64 titleAddr = pc_compat::srv_backing::ReadU64(viewPtr, 0x28u);
    if (titleAddr < 0x10000ull || titleAddr >= 0x800000000000ull ||
        (flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u ||
        viewFmt != DXGI_FORMAT_UNKNOWN ||
        stride == 0u || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES ||
        numElements == 0u) {
        return false;
    }
    if (firstElement > UINT64_MAX - static_cast<UINT64>(numElements)) {
        return false;
    }
    const UINT64 endElem = firstElement + static_cast<UINT64>(numElements);
    const UINT64 stride64 = static_cast<UINT64>(stride);
    if (endElem > UINT64_MAX / stride64) {
        return false;
    }
    const UINT64 viewRequiredBytes = endElem * stride64;
    const UINT64 viewSpanBytes = static_cast<UINT64>(numElements) * stride64;
    if ((viewSpanBytes & 3ull) != 0ull || viewSpanBytes == 0ull ||
        (viewSpanBytes / 4ull) > static_cast<UINT64>(UINT_MAX)) {
        return false;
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
        peekMeta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (peekMeta.offset % stride64) == 0ull) {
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
        (resolved.offset % stride64) == 0ull ||
        resolved.offset > resolved.desc.Width ||
        viewRequiredBytes > resolved.desc.Width - resolved.offset) {
        return false;
    }
    const UINT64 totalStartBytes = resolved.offset + firstElement * stride64;
    const D3D12_GPU_VIRTUAL_ADDRESS nativeGpuVa = resolved.native->GetGPUVirtualAddress();
    const bool isGpuBuffer =
        ((resolved.scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) ||
        (nativeGpuVa != 0ull && resolved.baseAddress == nativeGpuVa) ||
        pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
            resolved.native.Get(), totalStartBytes, viewSpanBytes);
    if (!isGpuBuffer) {
        return false;
    }

    const UINT rawMapping = pc_compat::srv_backing::ReadU32(viewPtr, 0x08u);
    const UINT sanitizedMapping = pc_compat::srv_backing::SanitizeComponentMapping(rawMapping);
    if ((totalStartBytes & 15ull) != 0ull) {
        ComPtr<ID3D12Resource> shadowRes;
        if (!self->descriptors ||
            !self->descriptors->AcquireUnalignedRawBufferShadow(
                resolved.native.Get(), totalStartBytes, viewSpanBytes, false, shadowRes)) {
            return false;
        }
        outResult.ok = true;
        outResult.isNull = false;
        outResult.useDefaultDesc = false;
        outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
            shadowRes, resolved.native.Get(), totalStartBytes, viewSpanBytes, true);
        outResult.resource = std::move(shadowRes);
        outResult.srvDesc = pc_compat::MakeOffsetZeroRawSrvDesc(viewSpanBytes, sanitizedMapping);
        outResult.skipReconcileForTrustedBuffer = true;
        outResult.encodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
            DXGI_FORMAT_UNKNOWN, stride, false);
        return true;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
    rawDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    rawDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    rawDesc.Shader4ComponentMapping = sanitizedMapping;
    rawDesc.Buffer.FirstElement = totalStartBytes / 4ull;
    rawDesc.Buffer.NumElements = static_cast<UINT>(viewSpanBytes / 4ull);
    rawDesc.Buffer.StructureByteStride = 0u;
    rawDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

    outResult.ok = true;
    outResult.isNull = false;
    outResult.useDefaultDesc = false;
    outResult.resource = std::move(resolved.native);
    outResult.srvDesc = rawDesc;
    outResult.skipReconcileForTrustedBuffer = true;
    outResult.encodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
        DXGI_FORMAT_UNKNOWN, stride, false);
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
    const bool allowUmaBufferSlab = TranslatedOnlyModeEnabled();
    const HRESULT hr = pc_compat::srv_backing::DecodeWithTrustedOption(
        *self->srvBacking,
        req.resBytes, req.resLen,
        req.viewBytes, 64u,
        decodedView, &bufMeta, &deferredTex,
        /*trustedLocalBuffer=*/true,
        /*allowSyntheticTaggedBuffer=*/false,
        allowUmaBufferSlab,
        nullptr);
    if (hr != S_OK) {
        return false;
    }
    if (allowUmaBufferSlab && deferredTex.isDeferred) {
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
        if (TranslatedOnlyModeEnabled() && outResult.resource != nullptr) {
            if (!pc_compat::TryConvertStructuredBufferSrvToRaw(outResult.srvDesc)) {
                UINT64 rawStartBytes = 0ull;
                UINT64 rawSpanBytes = 0ull;
                bool needsOffsetZeroShadow = false;
                if (pc_compat::TryComputeRawBufferSrvRange(
                        outResult.srvDesc, rawStartBytes, rawSpanBytes, needsOffsetZeroShadow) &&
                    needsOffsetZeroShadow) {
                    D3D12_HEAP_PROPERTIES resHeap{};
                    D3D12_HEAP_FLAGS resHeapFlags = D3D12_HEAP_FLAG_NONE;
                    const bool isUploadHeap =
                        SUCCEEDED(outResult.resource->GetHeapProperties(&resHeap, &resHeapFlags)) &&
                        resHeap.Type == D3D12_HEAP_TYPE_UPLOAD;
                    const UINT64 elemBytes = (bufMeta.stride > 0u)
                        ? static_cast<UINT64>(bufMeta.stride)
                        : (((bufMeta.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) ? 4ull : 0ull);
                    const UINT64 titleStartAddr = (bufMeta.titleAddr != 0ull && elemBytes != 0ull)
                        ? (bufMeta.titleAddr + bufMeta.firstElement * elemBytes)
                        : 0ull;
                    ComPtr<ID3D12Resource> shadowRes;
                    // Prefer a live GPU buffer-range shadow for DEFAULT-heap resources so later
                    // UMA buffer refreshes and compute writes stay coherent on every draw/dispatch.
                    if (!isUploadHeap && self->descriptors &&
                        self->descriptors->AcquireUnalignedRawBufferShadow(
                            outResult.resource.Get(), rawStartBytes, rawSpanBytes, false, shadowRes)) {
                        outResult.uavShadow = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                            shadowRes, outResult.resource.Get(), rawStartBytes, rawSpanBytes, true);
                        outResult.resource = std::move(shadowRes);
                        outResult.srvDesc = pc_compat::MakeOffsetZeroRawSrvDesc(
                            rawSpanBytes, outResult.srvDesc.Shader4ComponentMapping);
                    } else if (titleStartAddr != 0ull &&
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
    const UINT reqPlaneSlice = ExtractUavPlaneSliceLocal(requestedUavDesc);
    D3D12_RESOURCE_DESC shadowDesc = sourceDesc;
    shadowDesc.Alignment = 0ull;
    shadowDesc.SampleDesc = {1u, 0u};
    shadowDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        shadowDesc.Format = DXGI_FORMAT_UNKNOWN;
        shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    } else {
        shadowDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        shadowDesc.Format = MapShadowUavResourceFormatLocal(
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
        shadowInputDesc.Format = MapShadowUavViewFormatLocal(
            *self->desktop.Get(), requestedUavDesc.Format, reqPlaneSlice, sourceDesc.Format);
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
    UINT bufEffectiveStride = 0u;
    D3D12_BUFFER_UAV_FLAGS bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
    UINT64 bufViewRequiredBytes = 0ull;

    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (resDimRaw != D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }
        bufFirstElement = pc_compat::srv_backing::ReadU64(viewPtr, 0x08u);
        bufNumElements = pc_compat::srv_backing::ReadU32(viewPtr, 0x10u);
        const UINT rawStride = pc_compat::srv_backing::ReadU32(viewPtr, 0x14u);
        const auto rawFlags = static_cast<D3D12_BUFFER_UAV_FLAGS>(
            pc_compat::srv_backing::ReadU32(viewPtr, 0x20u));
        if (bufNumElements == 0u) {
            return false;
        }
        DXGI_FORMAT viewFmt = pc_compat::view_reconcile_detail::StripSrgbDxgiFormat(
            pc_compat::TranslateScarlettFormatToDesktop(rawViewFmt, pc_compat::ScarlettFormatUse::UnorderedAccess));
        if ((rawFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u) {
            if (viewFmt != DXGI_FORMAT_R32_TYPELESS || rawStride != 0u) {
                return false;
            }
            bufElemBytes = 4u;
            bufEffectiveStride = 0u;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_RAW;
            uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        } else if (viewFmt == DXGI_FORMAT_UNKNOWN) {
            if (rawStride == 0u || rawStride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
                return false;
            }
            bufElemBytes = rawStride;
            bufEffectiveStride = rawStride;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
            uavDesc.Format = DXGI_FORMAT_UNKNOWN;
        } else {
            if (rawStride != 0u) {
                return false;
            }
            if (pc_compat::view_reconcile_detail::IsTypelessResourceFormat(viewFmt)) {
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
        if (bufFirstElement > UINT64_MAX - static_cast<UINT64>(bufNumElements)) {
            return false;
        }
        const UINT64 endElem = bufFirstElement + static_cast<UINT64>(bufNumElements);
        if (endElem > UINT64_MAX / static_cast<UINT64>(bufElemBytes)) {
            return false;
        }
        bufViewRequiredBytes = endElem * static_cast<UINT64>(bufElemBytes);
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
            if (uavDesc.Format == DXGI_FORMAT_UNKNOWN ||
                (bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u ||
                !pc_compat::view_reconcile_detail::SupportsTypedUavStore(*self->desktop.Get(), uavDesc.Format)) {
                return false;
            }
            uavDesc.Buffer = {0ull, (std::max)(1u, bufNumElements), 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        } else {
            if (pc_compat::view_reconcile_detail::IsTypelessResourceFormat(uavDesc.Format)) {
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
    if (!peekHit && TranslatedOnlyModeEnabled() && uavDim == D3D12_UAV_DIMENSION_BUFFER) {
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
        if (peekMeta.hasNative &&
            (peekMeta.offset > peekMeta.desc.Width ||
             bufViewRequiredBytes > peekMeta.desc.Width - peekMeta.offset)) {
            return false;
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
                if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
                    outResult.encodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                        uavDesc.Format,
                        bufEffectiveStride,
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
              bufEffectiveStride,
              (bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u)
        : 0u;
    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (resolved.offset > resolved.desc.Width ||
            bufViewRequiredBytes > resolved.desc.Width - resolved.offset) {
            return false;
        }
        const UINT64 totalOffBytes =
            resolved.offset + bufFirstElement * static_cast<UINT64>(bufElemBytes);
        const UINT64 viewSpanBytes =
            static_cast<UINT64>(bufNumElements) * static_cast<UINT64>(bufElemBytes);
        const bool isStructuredOrRaw =
            (bufEffectiveStride > 0u) || ((bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u);
        if (TranslatedOnlyModeEnabled() && isStructuredOrRaw &&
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
            if (TranslatedOnlyModeEnabled() && bufEffectiveStride > 0u) {
                (void)pc_compat::TryConvertStructuredBufferUavToRaw(uavDesc);
            }
        } else {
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
    if (commitToDestination && !TranslatedOnlyModeEnabled() && req.destination != 0u) {
        if (req.isUav) {
            WriteUnorderedAccessViewXImmediate(self, req.resBytes, req.viewBytes, req.destination);
        } else {
            WriteShaderResourceViewXImmediate(self, req.resBytes, req.viewBytes, req.destination);
        }
        outResult = {};
        outResult.ok = true;
        outResult.isUav = req.isUav;
        outResult.wroteDirect = true;
        return true;
    }
    return req.isUav
        ? DecodePendingRawUavSnapshot(self, req, outResult)
        : DecodePendingRawSrvSnapshot(self, req, outResult);
}

bool ResolvePendingRawForReverseMapCallback(
    void* rawCtx,
    const void* tokenBytes,
    UINT byteCount,
    pc_compat::DescriptorProvenance& outProv) noexcept
{
    auto* self = static_cast<ScarlettDevice*>(rawCtx);
    if (!self || !self->descriptors || !self->descriptorReverseMap ||
        !tokenBytes || byteCount < sizeof(pc_compat::ScarlettDescriptorBridge::CpuMirrorToken)) {
        return false;
    }
    pc_compat::ScarlettDescriptorBridge::CpuMirrorToken tok{};
    std::memcpy(&tok, tokenBytes, sizeof(tok));
    pc_compat::ScarlettDescriptorBridge::CpuMirrorToken realTok{};
    pc_compat::ScarlettDescriptorBridge::PendingRawMaterializeResult matRes{};
    if (!self->descriptors->ResolvePendingRawTokenForExternal(tok, realTok, &matRes) || !matRes.ok) {
        return false;
    }
    pc_compat::DescriptorProvenance prov{};
    prov.kind = matRes.isUav ? pc_compat::DescriptorProvenanceKind::Uav
                             : pc_compat::DescriptorProvenanceKind::Srv;
    if (matRes.isDeferredUmaTex) {
        prov.srvIsDeferredUmaTexture = true;
        prov.srvIsTaggedFallback = true;
        prov.srvDimension = matRes.deferredUmaTex.viewDim;
        prov.srvWidth = matRes.deferredUmaTex.width;
        prov.srvHeight = matRes.deferredUmaTex.height;
        prov.uavDepth = matRes.deferredUmaTex.depthOrArray ? matRes.deferredUmaTex.depthOrArray : 1u;
        prov.srvFormat = matRes.deferredUmaTex.viewFmt;
        prov.srvMostDetailedMip = matRes.deferredUmaTex.mostDetailedMip;
        prov.srvMipLevels = matRes.deferredUmaTex.srvMipLevels;
        prov.srvMinLodClamp = matRes.deferredUmaTex.minLodClamp;
        prov.srvDeferredTitleAddr = matRes.deferredUmaTex.titleAddr;
        prov.srvDeferredBackingBytes = matRes.deferredUmaTex.backingBytes;
        prov.srvDeferredScarlettDesc = matRes.deferredUmaTex.scarlettDesc;
        prov.srvDeferredCreateFmt = matRes.deferredUmaTex.createFmt;
        prov.srvDeferredViewFmt = matRes.deferredUmaTex.viewFmt;
        prov.srvDeferredExpectedDim = matRes.deferredUmaTex.expectedDim;
        prov.srvComponentMapping = SanitizeSrvComponentMapping(matRes.deferredUmaTex.shader4ComponentMapping);
    } else if (matRes.isUav) {
        prov.srvResource = matRes.resource;
        prov.srvFormat = matRes.uavDesc.Format;
        prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(matRes.uavDesc.ViewDimension);
        if (matRes.hasNativeResourceDesc) {
            prov.srvWidth = static_cast<UINT>((std::min)(matRes.nativeResourceDesc.Width, UINT64{UINT_MAX}));
            prov.srvHeight = matRes.nativeResourceDesc.Height;
            prov.uavDepth = matRes.nativeResourceDesc.DepthOrArraySize ? matRes.nativeResourceDesc.DepthOrArraySize : 1u;
        }
        if (matRes.uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            prov.srvTitleFirstElement = matRes.uavDesc.Buffer.FirstElement;
            prov.srvTitleNumElements = matRes.uavDesc.Buffer.NumElements;
            prov.srvTitleStride = matRes.uavDesc.Buffer.StructureByteStride;
            prov.srvBufferFlags = static_cast<UINT>(matRes.uavDesc.Buffer.Flags);
        }
    } else {
        prov.srvResource = matRes.resource;
        prov.srvDimension = matRes.srvDesc.ViewDimension;
        prov.srvFormat = matRes.srvDesc.Format;
        prov.srvComponentMapping = matRes.useDefaultDesc
            ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
            : SanitizeSrvComponentMapping(matRes.srvDesc.Shader4ComponentMapping);
        if (prov.srvResource) {
            const D3D12_RESOURCE_DESC rdesc = prov.srvResource->GetDesc();
            prov.srvWidth = static_cast<UINT>((std::min)(rdesc.Width, UINT64{UINT_MAX}));
            prov.srvHeight = rdesc.Height;
            prov.uavDepth = rdesc.DepthOrArraySize ? rdesc.DepthOrArraySize : 1u;
            if (matRes.useDefaultDesc) {
                prov.srvFormat = rdesc.Format;
            }
            prov.srvCachedRtDsUavFlags =
                pc_compat::ScarlettDescriptorReverseMap::CachedRtDsUavFlagFromDesc(rdesc, prov.srvFormat);
        }
        if (!matRes.useDefaultDesc && matRes.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            prov.srvTitleFirstElement = matRes.srvDesc.Buffer.FirstElement;
            prov.srvTitleNumElements = matRes.srvDesc.Buffer.NumElements;
            prov.srvTitleStride = matRes.srvDesc.Buffer.StructureByteStride;
            prov.srvBufferFlags = static_cast<UINT>(matRes.srvDesc.Buffer.Flags);
        }
    }
    (void)self->descriptorReverseMap->RecordFromBytes(tokenBytes, byteCount, 0u, prov);
    outProv = std::move(prov);
    return true;
}

inline void EnsurePendingRawCallbacksRegistered(ScarlettDevice* self) noexcept
{
    if (!self || !self->descriptors) {
        return;
    }
    if (!self->descriptors->HasPendingRawMaterializeCallback()) {
        self->descriptors->SetPendingRawMaterializeCallback(&MaterializePendingRawDescriptorCallback, self);
    }
    if (self->descriptorReverseMap && !self->descriptorReverseMap->HasPendingRawResolveCallback()) {
        self->descriptorReverseMap->SetPendingRawResolveCallback(&ResolvePendingRawForReverseMapCallback, self);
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
        InvalidateSynthReadySlot(GetSrvThreadLocalCaches(), destination);
    }
}

uint32_t LoadSrvSlotInvGenShared(SIZE_T destination) noexcept
{
    return (destination != 0u) ? LoadSrvSlotInvGen(destination) : 0u;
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
    void* ctx, ID3D12Resource* nativeRes, UINT64 accountedBytes, bool isL1) noexcept
{
    if (!ctx) {
        return;
    }
    auto* state = static_cast<ResourceLifecycleState*>(ctx);
    if (auto budget = state->vramBudget.lock()) {
        budget->RecordUmaFree(accountedBytes, isL1);
    }
    if (nativeRes) {
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(nativeRes);
        ShadowUavTwinPool::Instance().EraseForSource(nativeRes);
        const D3D12_RESOURCE_DESC destroyedDesc = nativeRes->GetDesc();
        if (destroyedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            ForgetUmaRefreshedBuffer(nativeRes);
            g_srvWriteBufInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
        } else {
            g_srvWriteTexInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
        }
        if (auto revMap = state->descriptorReverseMap.lock()) {
            revMap->PurgeResource(nativeRes);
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
    const HRESULT wrapHr = pc_compat::ScarlettResource::Wrap(
        native, reinterpret_cast<UINT64>(titleAddress), backingBytes, isDefaultHeap, iid, out,
        self ? self->resourceRegistry : nullptr, scarlettDesc, std::move(destroyHook));
    if (wrapHr == E_NOINTERFACE) {
        return native->QueryInterface(iid, out);
    }
    if (SUCCEEDED(wrapHr) && outWrapped) {
        *outWrapped = true;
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
    if (!ScarlettGraphicsMockEnabled()) {
        return E_NOTIMPL;
    }
    if (!desc || !desc->Width) {
        return E_INVALIDARG;
    }
    const auto self = static_cast<ScarlettDevice*>(device);
    D3D12_RESOURCE_DESC native = SanitizeMockResourceDesc(*self->desktop.Get(), *desc);
    if (native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        native = pc_compat::SanitizeScarlettResourceDesc(*self->desktop.Get(), *desc);
    }
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_RESOURCE_STATES initialState{};
    bool isDefaultHeap = true;
    pc_compat::TranslateScarlettHeapProperties(properties, native, heap, initialState, isDefaultHeap);
    if (TranslatedOnlyModeEnabled() &&
        native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        isDefaultHeap &&
        heap.Type != D3D12_HEAP_TYPE_UPLOAD &&
        heap.Type != D3D12_HEAP_TYPE_READBACK) {
        // Xbox Scarlett allows binding DEFAULT buffers as UAVs without an explicit flag.
        native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(native.Flags) |
            static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    } else if (TranslatedOnlyModeEnabled() &&
               native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
               isDefaultHeap &&
               heap.Type != D3D12_HEAP_TYPE_UPLOAD &&
               heap.Type != D3D12_HEAP_TYPE_READBACK &&
               native.SampleDesc.Count <= 1u &&
               !(native.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
               !(native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
               !pc_compat::view_reconcile_detail::IsBlockCompressedDxgiFormat(native.Format) &&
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

    const bool isRtOrDs =
        (native.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                         D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    UINT64 estBytes = 0ull;
    if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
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
    const bool isBuffer = (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool isCpuUploadHeap = (!isDefaultHeap && heap.Type == D3D12_HEAP_TYPE_UPLOAD);
    const bool isReadbackHeap = (!isDefaultHeap && heap.Type == D3D12_HEAP_TYPE_READBACK);
    const bool explicitTitleUav =
        (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    const bool isGpuWritten = isRtOrDs || explicitTitleUav;

    // Hume zero-copy in-place heap path for eligible private committed 64 KiB-aligned
    // 0x428 buffers. Strictly skips MEM_MAPPED Pool A/B placeholder views, textures,
    // RT/DSV targets, and explicit UAV targets, falling back cleanly on any failure.
    if (titleAddress != nullptr && isBuffer && !isRtOrDs && !explicitTitleUav &&
        native.Width >= pc_compat::ScarlettInPlaceHeap::kAlignmentBytes &&
        native.Width <= (512ull * 1024ull * 1024ull) &&
        pc_compat::QueryScarlettInPlaceHeapMode() != pc_compat::ScarlettInPlaceHeapMode::Disabled &&
        pc_compat::SupportsInPlaceZeroCopyHeap(self->desktop.Get(), isReadbackHeap)) {
        const auto uploadDecision = pc_compat::SelectDynamicBufferUploadPath(
            self->desktop.Get(),
            native.Width,
            /*hasExistingCpuBacking=*/true,
            /*cpuReadbackNeeded=*/isReadbackHeap,
            /*isLongLivedPool=*/(native.Width >= 256ull * 1024ull),
            self->vramBudget.get());
        const bool policyWantsInPlace =
            (uploadDecision.path == pc_compat::ScarlettUploadPath::InPlaceZeroCopyHeap) ||
            (pc_compat::QueryScarlettInPlaceHeapMode() == pc_compat::ScarlettInPlaceHeapMode::ForceOn);
        auto isEligiblePrivateCommitted64KBuffer =
            [](const void* addr, UINT64 byteSize, bool forbidWriteCombine) noexcept -> bool {
                const auto start = reinterpret_cast<std::uintptr_t>(addr);
                if ((start % pc_compat::ScarlettInPlaceHeap::kAlignmentBytes) != 0u ||
                    (byteSize % pc_compat::ScarlettInPlaceHeap::kAlignmentBytes) != 0ull ||
                    byteSize > static_cast<UINT64>(static_cast<SIZE_T>(-1) - start)) {
                    return false;
                }
                const std::uintptr_t end = start + static_cast<SIZE_T>(byteSize);
                for (std::uintptr_t cursor = start; cursor < end;) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi))) {
                        return false;
                    }
                    if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE) {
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
            };
        if (policyWantsInPlace &&
            isEligiblePrivateCommitted64KBuffer(titleAddress, native.Width, isReadbackHeap)) {
            struct InPlaceResourceOwner {
                std::shared_ptr<ResourceLifecycleState> lifecycleState;
                pc_compat::ScarlettZeroCopyBufferBinding binding;
                bool isInPlace = true;
            };
            struct ScarlettInPlaceResourceMeta {
                UINT32 isInPlace = 1u;
                UINT32 reserved = 0u;
                UINT64 heapBytes = 0ull;
                UINT64 titleAddress = 0ull;
            };
            // {4B53A1E9-72C4-4F90-9E2B-8D6C31A0F452}
            static constexpr GUID kScarlettInPlaceResourceMetaGuid = {
                0x4b53a1e9u, 0x72c4u, 0x4f90u, {0x9eu, 0x2bu, 0x8du, 0x6cu, 0x31u, 0xa0u, 0xf4u, 0x52u}};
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
                    isReadbackHeap,
                    self->vramBudget,
                    L"Scarlett 0x428 in-place buffer");
                ID3D12Resource* inPlaceRes = inPlaceOwner->binding.Resource();
                if (SUCCEEDED(inPlaceHr) && inPlaceOwner->binding.isInPlace &&
                    inPlaceRes != nullptr && inPlaceOwner->binding.byteOffsetInResource == 0u) {
                    // Keep the backing ID3D12Heap alive as long as any in-flight command list
                    // or descriptor table lease retains inPlaceRes after ScarlettResource release.
                    // {7E2D90A4-5F3B-48C1-A219-6C38E9B7D104}
                    static constexpr GUID kScarlettInPlaceHeapKeepAliveGuid = {
                        0x7e2d90a4u, 0x5f3bu, 0x48c1u,
                        {0xa2u, 0x19u, 0x6cu, 0x38u, 0xe9u, 0xb7u, 0xd1u, 0x04u}};
                    if (ID3D12Heap* inPlaceHeap = inPlaceOwner->binding.InPlaceHeapObject()) {
                        static_cast<void>(inPlaceRes->SetPrivateDataInterface(
                            kScarlettInPlaceHeapKeepAliveGuid, inPlaceHeap));
                    }
                    const ScarlettInPlaceResourceMeta meta{
                        1u,
                        0u,
                        inPlaceOwner->binding.accountedInPlaceBytes,
                        reinterpret_cast<UINT64>(titleAddress)};
                    static_cast<void>(inPlaceRes->SetPrivateData(
                        kScarlettInPlaceResourceMetaGuid, sizeof(meta), &meta));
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
                        g_srvWriteBufInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
                        if (IsEqualIID(iid, __uuidof(ID3D12Resource))) {
                            if (const auto proxy = pc_compat::ScarlettResource::AcquireFromResource(
                                    static_cast<ID3D12Resource*>(*out))) {
                                proxy->MarkGpuSynced(proxy->CpuGeneration());
                            }
                        }
                        if (native.Width >= (64ull << 20)) {
                            pc_compat::Scarlett3DFrameCapture::Instance().RegisterLargeFrameBuffer(
                                *out, reinterpret_cast<UINT64>(titleAddress), native.Width);
                            if (self->activePassShared) {
                                self->activePassShared->RegisterGlobalFrameBuffer(
                                    *out, reinterpret_cast<UINT64>(titleAddress), native.Width);
                            }
                        }
                        static std::atomic<uint64_t> s_inPlaceUmaTrace{0};
                        if (pc_compat::ShouldSampleHotTrace(s_inPlaceUmaTrace, false)) {
                            pc_compat::Trace(
                                "[pc_compat] Scarlett UMA resource dimension=%u width=%llu height=%u format=%u "
                                "flags=0x%X samples=%u,%u src=%s titleAddr=%p pool=INPLACE backing=%llu -> 0x%08lX",
                                static_cast<UINT>(native.Dimension), static_cast<unsigned long long>(native.Width),
                                native.Height, static_cast<UINT>(native.Format), static_cast<UINT>(native.Flags),
                                native.SampleDesc.Count, native.SampleDesc.Quality, sourceTag, titleAddress,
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
    }

    // F1: 0x428 (CreateResourceFromAddressX, titleAddress != nullptr) uses lazy
    // desktop VRAM allocation so unreferenced UMA aliased RTs/DSs/buffers/textures
    // commit 0 bytes of desktop VRAM until first real GPU use (EnsureNative).
    // 0x3F8 (titleAddress == nullptr) stays eager as before.
    if (titleAddress != nullptr) {
        D3D12_HEAP_PROPERTIES plannedHeap = heap;
        D3D12_RESOURCE_STATES plannedInitialState = initialState;
        if (self->vramBudget) {
            const auto decision = self->vramBudget->DecideUmaResourcePlacement(
                estBytes, isRtOrDs, isBuffer, isCpuUploadHeap);
            if (isDefaultHeap && plannedHeap.Type == D3D12_HEAP_TYPE_DEFAULT) {
                plannedHeap = pc_compat::ScarlettVramBudget::MakeHeapProperties(decision.heap);
                plannedInitialState = D3D12_RESOURCE_STATE_COMMON;
            } else if (isCpuUploadHeap &&
                       decision.heap == pc_compat::ScarlettVramBudget::PlacementHeap::UmaCacheCoherentL0) {
                plannedHeap = pc_compat::ScarlettVramBudget::MakeHeapProperties(decision.heap);
                plannedInitialState = D3D12_RESOURCE_STATE_COMMON;
            }
        }

        D3D12_CLEAR_VALUE nativeClear{};
        const D3D12_CLEAR_VALUE* sanitizedClear =
            ResolveEffectiveScarlettClearValue(native, desc, clear, nativeClear);

        UINT64 backingBytes = pc_compat::ComputeScarlettBackingBytes(*self->desktop.Get(), *desc, native);
        pc_compat::ScarlettTextureLayout scarlettTexLayout{};
        const bool hasScarlettTexLayout =
            native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            pc_compat::ComputeScarlettTextureLayout(*desc, scarlettTexLayout) == S_OK;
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
        spec.plannedHeap = plannedHeap;
        if (sanitizedClear) {
            spec.plannedClear = *sanitizedClear;
            spec.hasPlannedClear = true;
        }
        spec.estBytes = estBytes;
        spec.initialState = plannedInitialState;
        spec.registry = self->resourceRegistry;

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
                if (isRtOrDs ||
                    explicitTitleUav ||
                    (titleAddress != nullptr && native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)) {
                    if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                        g_srvWriteBufInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
                    } else {
                        InvalidateUmaTextureCacheForVa(
                            self,
                            reinterpret_cast<UINT64>(titleAddress),
                            (std::max)(backingBytes, estBytes));
                    }
                }
                if (*out && native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    native.Width >= (64ull << 20)) {
                    pc_compat::Scarlett3DFrameCapture::Instance().RegisterLargeFrameBuffer(
                        *out, reinterpret_cast<UINT64>(titleAddress), native.Width);
                    if (self->activePassShared) {
                        self->activePassShared->RegisterGlobalFrameBuffer(
                            *out, reinterpret_cast<UINT64>(titleAddress), native.Width);
                    }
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

    if (self->vramBudget) {
        const auto decision = self->vramBudget->DecideUmaResourcePlacement(
            estBytes, isRtOrDs, isBuffer, isCpuUploadHeap);
        if (decision.shouldReclaimL1) {
            self->vramBudget->TriggerReclaimIfNeeded(estBytes);
        }
        if (isDefaultHeap && heap.Type == D3D12_HEAP_TYPE_DEFAULT) {
            heap = pc_compat::ScarlettVramBudget::MakeHeapProperties(decision.heap);
            initialState = D3D12_RESOURCE_STATE_COMMON;
        } else if (isCpuUploadHeap &&
                   decision.heap == pc_compat::ScarlettVramBudget::PlacementHeap::UmaCacheCoherentL0) {
            // On CacheCoherentUMA Windows iGPUs, WRITE_BACK L0 supports direct CPU Map() + GPU reads.
            heap = pc_compat::ScarlettVramBudget::MakeHeapProperties(decision.heap);
            initialState = D3D12_RESOURCE_STATE_COMMON;
        }
    }
    if (isCpuUploadHeap && !self->cachedFeatures.isUma) {
        pc_compat::MemoryArchitecture arch{};
        if (self->cachedFeatures.initialized) {
            arch.uma = self->cachedFeatures.isUma;
            arch.cacheCoherentUma = self->cachedFeatures.isCacheCoherentUma;
            arch.nodeIndex = 0u;
            arch.gpuUploadHeapSupported = self->cachedFeatures.gpuUploadHeapSupported;
        } else {
            arch = pc_compat::QueryMemoryArchitecture(self->desktop.Get(), 0u);
        }
        const auto uploadHeadroom = pc_compat::QueryDynamicGpuUploadHeadroom(
            self->desktop.Get(), self->vramBudget.get());
        pc_compat::ScarlettResourcePlacementRequest placeReq{};
        placeReq.dimension = native.Dimension;
        placeReq.flags = native.Flags;
        placeReq.byteSize = estBytes;
        placeReq.hasTitleAddress = (titleAddress != nullptr);
        placeReq.cpuWriteFrequent = true;
        placeReq.cpuReadback = isReadbackHeap;
        placeReq.gpuWrite = isGpuWritten;
        placeReq.localVramUnderPressure = uploadHeadroom.localVramUnderPressure;
        if (uploadHeadroom.hasBudget) {
            placeReq.availableLocalUploadHeadroomBytes =
                uploadHeadroom.availableLocalUploadHeadroomBytes;
        }
        const auto domainPlan =
            pc_compat::PlanScarlettResourceMemory(placeReq, arch, uploadHeadroom.hardwareSupported);
        if (domainPlan.primary && domainPlan.primary->Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
            heap = *domainPlan.primary;
            initialState = D3D12_RESOURCE_STATE_COMMON;
        }
    }

    ComPtr<ID3D12Resource> nativeResource;
    D3D12_CLEAR_VALUE nativeClear{};
    bool reclaimedForOom = false;
    const auto createWithOomFallback = [&](const D3D12_RESOURCE_DESC& descAttempt,
                                           D3D12_RESOURCE_STATES stateAttempt,
                                           const D3D12_CLEAR_VALUE* clearAttempt) -> HRESULT {
        HRESULT createHr = self->desktop->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &descAttempt, stateAttempt, clearAttempt,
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
            createHr = self->desktop->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &descAttempt, initialState, clearAttempt,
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
                createHr = self->desktop->CreateCommittedResource(
                    &heap, D3D12_HEAP_FLAG_NONE, &descAttempt, stateAttempt, clearAttempt,
                    IID_PPV_ARGS(nativeResource.GetAddressOf()));
            }
            if (createHr == E_OUTOFMEMORY && !self->cachedFeatures.isUma) {
                heap = pc_compat::ScarlettVramBudget::MakeHeapProperties(
                    pc_compat::ScarlettVramBudget::PlacementHeap::SharedL0);
                initialState = D3D12_RESOURCE_STATE_COMMON;
                nativeResource.Reset();
                createHr = self->desktop->CreateCommittedResource(
                    &heap, D3D12_HEAP_FLAG_NONE, &descAttempt, initialState, clearAttempt,
                    IID_PPV_ARGS(nativeResource.GetAddressOf()));
            }
        }
        return createHr;
    };

    const D3D12_CLEAR_VALUE* effectiveClear =
        ResolveEffectiveScarlettClearValue(native, desc, clear, nativeClear);
    HRESULT hr = createWithOomFallback(native, initialState, effectiveClear);
    if (FAILED(hr) && (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(native.Flags) & ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        D3D12_CLEAR_VALUE retryClearBuf{};
        const D3D12_CLEAR_VALUE* retryClear =
            ResolveEffectiveScarlettClearValue(native, desc, effectiveClear, retryClearBuf);
        hr = createWithOomFallback(native, D3D12_RESOURCE_STATE_COMMON, retryClear);
    }
    if (FAILED(hr) && native.SampleDesc.Count > 1u) {
        native.SampleDesc = {1u, 0u};
        D3D12_CLEAR_VALUE retryClearBuf{};
        const D3D12_CLEAR_VALUE* retryClear =
            ResolveEffectiveScarlettClearValue(native, desc, effectiveClear, retryClearBuf);
        hr = createWithOomFallback(native, D3D12_RESOURCE_STATE_COMMON, retryClear);
    }
    if (FAILED(hr) && native.Flags != D3D12_RESOURCE_FLAG_NONE) {
        native.Flags = D3D12_RESOURCE_FLAG_NONE;
        hr = createWithOomFallback(native, D3D12_RESOURCE_STATE_COMMON, nullptr);
    }
    UINT64 backingBytes = 0;
    if (SUCCEEDED(hr)) {
        NameScarlettDebugResource(nativeResource.Get(), native, L"UMA");
        backingBytes = pc_compat::ComputeScarlettBackingBytes(*self->desktop.Get(), *desc, native);
        pc_compat::ScarlettTextureLayout scarlettTexLayout{};
        const bool hasScarlettTexLayout =
            native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            pc_compat::ComputeScarlettTextureLayout(*desc, scarlettTexLayout) == S_OK;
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
        bool wasWrapped = false;
        hr = WrapScarlettResource(self, nativeResource.Get(), titleAddress, backingBytes,
                                  iid, out, desc, isDefaultHeap, std::move(destroyHook), &wasWrapped);
        if (SUCCEEDED(hr) && wasWrapped && self->vramBudget) {
            self->vramBudget->RecordUmaAlloc(actualBytes, placedInL1);
        }
        if (SUCCEEDED(hr) && titleAddress != nullptr) {
            if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                g_srvWriteBufInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
            } else {
                if (isRtOrDs || (native.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u) {
                    InvalidateUmaTextureCacheForVa(
                        self,
                        reinterpret_cast<UINT64>(titleAddress),
                        (std::max)(backingBytes, estBytes));
                } else {
                    g_srvWriteTexInvalidateEpoch.fetch_add(1ull, std::memory_order_release);
                }
            }
        }
        if (SUCCEEDED(hr) && *out && titleAddress &&
            native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && native.Width >= (64ull << 20)) {
            pc_compat::Scarlett3DFrameCapture::Instance().RegisterLargeFrameBuffer(
                *out, reinterpret_cast<UINT64>(titleAddress), native.Width);
            if (self->activePassShared) {
                self->activePassShared->RegisterGlobalFrameBuffer(
                    *out, reinterpret_cast<UINT64>(titleAddress), native.Width);
            }
        }
        if (SUCCEEDED(hr) && titleAddress && self->umaUploader && isDefaultHeap &&
            (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
             (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                             D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) == 0) &&
            (native.Flags == D3D12_RESOURCE_FLAG_NONE ||
             native.Flags == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
            native.SampleDesc.Count == 1u) {
            HRESULT upload = S_FALSE;
            if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                native.Width <= pc_compat::ScarlettUmaUploader::kMaxSingleUploadBytes) {
                upload = self->umaUploader->UploadBufferNow(*nativeResource.Get(), titleAddress, native.Width);
            } else if (native.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (hasScarlettTexLayout && scarlettTexLayout.totalSizeBytes <= backingBytes) {
                    upload = self->umaUploader->UploadTextureNow(*nativeResource.Get(), *desc, titleAddress);
                }
            }
            if (upload == S_OK && IsEqualIID(iid, __uuidof(ID3D12Resource))) {
                if (const auto proxy = pc_compat::ScarlettResource::AcquireFromResource(
                        static_cast<ID3D12Resource*>(*out))) {
                    proxy->MarkGpuSynced(proxy->CpuGeneration());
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
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateResourceFromAddressX(
    void* device, const void* titleAddress, const D3D12_RESOURCE_DESC* desc, UINT, const void* clearValue,
    REFIID iid, void** out)
{
    return CreateUmaResource(device, titleAddress, desc, iid, out, "0x428", nullptr,
                             static_cast<const D3D12_CLEAR_VALUE*>(clearValue));
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommittedResourceX(
    void* device, const D3D12_HEAP_PROPERTIES* properties, UINT flags, const D3D12_RESOURCE_DESC* desc,
    UINT state, const D3D12_CLEAR_VALUE* clear, const void* extra1, UINT extraCount, const void* extra2,
    REFIID iid, void** out)
{
    if (flags == 8 && desc && desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        const auto self = static_cast<ScarlettDevice*>(device);
        const HRESULT translated = pc_compat::CreateScarlettStartupRenderTarget(
            *self->desktop.Get(), properties, flags, desc, state, clear, extra1, extraCount, extra2,
            iid, out, &pc_compat::ReserveScarlettDisplayMemory);
        pc_compat::Trace("[pc_compat] Scarlett startup target state=%u format=%u flags=0x%X layout=%u align=%llu extra=%u -> 0x%08lX",
                         state, static_cast<UINT>(desc->Format), static_cast<UINT>(desc->Flags),
                         static_cast<UINT>(desc->Layout), desc->Alignment, extraCount, static_cast<DWORD>(translated));
        pc_compat::TraceWords("Scarlett startup target heap properties", properties);
        if (translated != DXGI_ERROR_UNSUPPORTED || !ScarlettGraphicsMockEnabled()) {
            if (SUCCEEDED(translated)) {
                MarkScarlettClearResource(static_cast<IUnknown*>(*out));
                if (ScarlettGraphicsMockEnabled()) {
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
                        bool wasWrapped = false;
                        if (SUCCEEDED(WrapScarlettResource(self, nativeRes.Get(), nullptr, backingBytes,
                                                           iid, &wrapped, desc, true,
                                                           std::move(destroyHook), &wasWrapped))) {
                            if (wasWrapped && self->vramBudget) {
                                self->vramBudget->RecordUmaAlloc(accountedBytes, placedInL1);
                            }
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
        const HRESULT reserveStatus = pc_compat::ReserveScarlettDisplayMemory(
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
            bool wasWrapped = false;
            finalStatus = WrapScarlettResource(self, resource.Get(), titleMemory, info.SizeInBytes,
                                               iid, out, desc, true, std::move(destroyHook), &wasWrapped);
            if (SUCCEEDED(finalStatus) && wasWrapped && self->vramBudget) {
                self->vramBudget->RecordUmaAlloc(info.SizeInBytes, true);
            }
        }
        pc_compat::Trace("[pc_compat] Scarlett display allocation bytes=%llu address=%p -> 0x%08lX",
                         static_cast<unsigned long long>(info.SizeInBytes), titleMemory,
                         static_cast<DWORD>(finalStatus));
        return finalStatus;
    }
    const D3D12_BARRIER_LAYOUT normalizedLayout =
        pc_compat::TranslateScarlettBarrierLayoutToDesktop(static_cast<D3D12_BARRIER_LAYOUT>(state));
    const D3D12_RESOURCE_STATES legacyState =
        BarrierLayoutToLegacyResourceState(static_cast<D3D12_BARRIER_LAYOUT>(state));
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
    const HRESULT umaHr = CreateUmaResource(device, nullptr, effectiveDesc, iid, out, "0x3F8", properties, clear);
    if (SUCCEEDED(umaHr) && out && *out) {
        if (auto* sr = pc_compat::ScarlettResource::TryFromResource(static_cast<ID3D12Resource*>(*out))) {
            sr->SetInitialBarrierLayout(normalizedLayout);
            sr->SetInitialLayoutLegacyState(legacyState);
        }
    }
    return umaHr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateSharedHandle(
    ScarlettDevice* self, ID3D12DeviceChild* object, const SECURITY_ATTRIBUTES* attributes,
    DWORD access, LPCWSTR name, HANDLE* handle)
{
    return self->desktop->CreateSharedHandle(
        pc_compat::ScarlettResource::UnwrapDeviceChild(object), attributes, access, name, handle);
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::MakeResident(
    ScarlettDevice* self, UINT count, ID3D12Pageable* const* objects)
{
    if (!objects || count == 0u) {
        return self->desktop->MakeResident(count, objects);
    }
    std::vector<ID3D12Pageable*> unwrapped;
    unwrapped.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        ID3D12Pageable* item = nullptr;
        if (!UnwrapPageableIfMaterialized(objects[i], item)) {
            continue;
        }
        unwrapped.push_back(item);
    }
    if (unwrapped.empty()) {
        return S_OK;
    }
    return self->desktop->MakeResident(static_cast<UINT>(unwrapped.size()), unwrapped.data());
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::Evict(
    ScarlettDevice* self, UINT count, ID3D12Pageable* const* objects)
{
    if (!objects || count == 0u) {
        return self->desktop->Evict(count, objects);
    }
    std::vector<ID3D12Pageable*> unwrapped;
    unwrapped.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        ID3D12Pageable* item = nullptr;
        if (!UnwrapPageableIfMaterialized(objects[i], item)) {
            continue;
        }
        unwrapped.push_back(item);
    }
    if (unwrapped.empty()) {
        return S_OK;
    }
    g_srvWriteBufInvalidateEpoch.fetch_add(1u, std::memory_order_release);
    g_srvWriteTexInvalidateEpoch.fetch_add(1u, std::memory_order_release);
    return self->desktop->Evict(static_cast<UINT>(unwrapped.size()), unwrapped.data());
}

namespace {

void WriteShaderResourceViewXImmediate(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination) noexcept
{
    const bool translatedOnly = TranslatedOnlyModeEnabled();
    const bool canUseSrvWriteMemo =
        !translatedOnly &&
        self->srvBacking != nullptr &&
        self->descriptorReverseMap != nullptr &&
        resourceInfo != nullptr &&
        viewInfo != nullptr &&
        destination != 0u;
    const bool canUseTranslatedBcMemo =
        translatedOnly &&
        self->srvBacking != nullptr &&
        resourceInfo != nullptr &&
        viewInfo != nullptr &&
        destination != 0u;
    auto& tl = GetSrvThreadLocalCaches();
    const UINT trackedBytes = canUseSrvWriteMemo
        ? self->descriptorReverseMap->DescriptorBytes()
        : (canUseTranslatedBcMemo ? GetCachedCbvSrvDescriptorBytes(tl, self) : 0u);
    const bool canMemoBytes =
        (canUseSrvWriteMemo || canUseTranslatedBcMemo) &&
        trackedBytes > 0u &&
        trackedBytes <= pc_compat::kMaxTrackedDescriptorBytes;

    alignas(8) uint8_t inputResBuf[56];
    alignas(8) uint8_t inputViewBuf[64];
    uint8_t inputResRead = 0u;
    uint8_t inputViewRead = 0u;
    const bool hasInputSnap = canMemoBytes && ReadSrvInputsSeh(
        inputResBuf, inputResRead, inputViewBuf, inputViewRead, resourceInfo, viewInfo);
    UINT64 keyHash = 0ull;
    CanonicalSrvInputKey canonicalKey{};
    const bool hasCanonicalKey = hasInputSnap && BuildCanonicalSrvInputKey(
        inputResBuf, inputResRead, inputViewBuf, inputViewRead, canonicalKey, keyHash);
    SrvInputMemoSet* inputSet = nullptr;
    DescriptorWriteMemoStamp stamp{};

    if (hasCanonicalKey && canUseSrvWriteMemo) {
        stamp = DescriptorWriteMemoStamp::Capture(self);
        const void* const desktopPtr = self->desktop.Get();
        const void* const descPtr = self->descriptors.get();
        const void* const backingPtr = self->srvBacking.get();
        const void* const revPtr = self->descriptorReverseMap.get();

        if (auto* tlInputCache = EnsureInputCache(tl)) {
            inputSet = &(*tlInputCache)[static_cast<size_t>(keyHash) & (kSrvInputSetCount - 1u)];
            for (size_t w = 0u; w < kSrvInputWays; ++w) {
                auto& e = inputSet->ways[w];
                if (e.valid == 0u || !e.stamp.Matches(stamp) ||
                    e.keyHash != keyHash ||
                    e.device != self ||
                    e.desktopPtr != desktopPtr ||
                    e.descriptorsPtr != descPtr ||
                    e.srvBackingPtr != backingPtr ||
                    e.revMapPtr != revPtr ||
                    e.descLen != static_cast<uint8_t>(trackedBytes) ||
                    !CanonicalSrvKeysEqual(e.key, canonicalKey)) {
                    continue;
                }
                const bool usesImmortalTag = (e.isSynthetic == 0u && e.tagResource != nullptr);
                const bool tagBindingValid = (!usesImmortalTag)
                    ? true
                    : (e.tagCreationEpoch ==
                           ((e.cacheClass == 2u)
                                ? pc_compat::srv_backing::g_deferredTexTagCreationEpoch.load(std::memory_order_acquire)
                                : pc_compat::srv_backing::g_tagBufCreationEpoch.load(std::memory_order_acquire)));
                if (!tagBindingValid ||
                    !VerifyOrRefreshSrvResourceEpochs(
                        self, e.cacheClass, canonicalKey, e.evictionEpoch, e.unmapEpoch, e.srvInvEpoch) ||
                    !VerifyOrRefreshRevMapEpoch(
                        self->descriptorReverseMap.get(), e.revMapEpochKind, e.revMapEvictEp,
                        e.descBytes.data(), trackedBytes, pc_compat::DescriptorProvenanceKind::Srv)) {
                    break;
                }
                if (e.isSynthetic != 0u) {
                    const uint32_t slotInvGen = LoadSrvSlotInvGen(destination);
                    if (CanSkipSyntheticRewriteIfSlotMatches(
                            destination, e.descBytes.data(), trackedBytes, slotInvGen)) {
                        CountSrvWriteDedupHit();
                        return;
                    }
                    if (TryWriteSyntheticTokenFast(
                            tl, self, destination, e.descBytes.data(), trackedBytes, slotInvGen,
                            nullptr, nullptr, e.encodedStride) == S_OK) {
                        return;
                    }
                } else if (self->descriptors->TryReuseIdenticalSrvSlot(
                        destination, e.descBytes.data(), trackedBytes)) {
                    CountSrvWriteDedupHit();
                    return;
                } else if (usesImmortalTag) {
                    uint8_t fastWrittenBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                    UINT fastWrittenLen = 0u;
                    const HRESULT fastHr = self->descriptors->CreateShaderResourceViewWithNativeCpu(
                        e.tagResource,
                        &e.nativeSrvDesc,
                        {destination},
                        nullptr,
                        fastWrittenBytes,
                        static_cast<UINT>(sizeof(fastWrittenBytes)),
                        &fastWrittenLen,
                        nullptr,
                        /*skipReconcileForTrustedBuffer=*/true);
                    if (fastHr == S_OK && fastWrittenLen >= trackedBytes &&
                        std::memcmp(fastWrittenBytes, e.descBytes.data(), trackedBytes) == 0) {
                        return;
                    }
                } else if (e.lastNativeCpu != 0u && e.lastNativeCpu != destination) {
                    if (self->descriptors->TryStageIdenticalView(
                            destination, e.lastNativeCpu, e.descBytes.data(), trackedBytes)) {
                        return;
                    }
                    uint8_t srcBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                    if (FastSehCopyCurrentProcessMemory(
                            srcBytes, reinterpret_cast<const void*>(e.lastNativeCpu), trackedBytes) &&
                        std::memcmp(srcBytes, e.descBytes.data(), trackedBytes) == 0 &&
                        self->descriptors->CopyDescriptorsSimple(
                            1u, {destination}, {e.lastNativeCpu},
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) == S_OK) {
                        uint8_t dstBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                        if (FastSehCopyCurrentProcessMemory(
                                dstBytes, reinterpret_cast<const void*>(destination), trackedBytes) &&
                            std::memcmp(dstBytes, e.descBytes.data(), trackedBytes) == 0) {
                            e.lastNativeCpu = destination;
                            return;
                        }
                    }
                }
                break;
            }
        }

        if (!TranslatedOnlyModeEnabled() &&
            ScarlettGraphicsMockEnabled() &&
            trackedBytes >= pc_compat::synthetic_descriptor::kMinSyntheticBytes) {
            if (auto* sharedCache = SharedSrvContentCache::Instance()) {
                SharedSrvContentEntry hit{};
                if (sharedCache->Lookup(self, keyHash, canonicalKey, trackedBytes, hit) && hit.stamp.Matches(stamp) &&
                    VerifyOrRefreshSrvResourceEpochs(
                        self, hit.cacheClass, canonicalKey, hit.evictionEpoch, hit.unmapEpoch, hit.srvInvEpoch) &&
                    VerifyOrRefreshRevMapEpoch(
                        self->descriptorReverseMap.get(), hit.revMapEpochKind, hit.revMapEvictEp,
                        hit.descBytes.data(), trackedBytes, pc_compat::DescriptorProvenanceKind::Srv)) {
                    const uint32_t slotInvGen = LoadSrvSlotInvGen(destination);
                    const bool reusedSlot = CanSkipSyntheticRewriteIfSlotMatches(
                        destination, hit.descBytes.data(), trackedBytes, slotInvGen);
                    if (reusedSlot || TryWriteSyntheticTokenFast(
                            tl, self, destination, hit.descBytes.data(), trackedBytes, slotInvGen,
                            nullptr, nullptr, hit.encodedStride) == S_OK) {
                        if (reusedSlot) {
                            CountSrvWriteDedupHit();
                        }
                        StoreInputMemo(
                            inputSet, self, stamp, keyHash, canonicalKey,
                            nullptr, 0u, 0ull, nullptr,
                            hit.evictionEpoch, hit.unmapEpoch, hit.srvInvEpoch, hit.revMapEvictEp,
                            hit.cacheClass, hit.revMapEpochKind, 1u,
                            hit.descBytes.data(), trackedBytes, hit.encodedStride);
                        return;
                    }
                }
            }
        }
    } else if (hasCanonicalKey && canUseTranslatedBcMemo) {
        const void* const desktopPtr = self->desktop.Get();
        const void* const descPtr = self->descriptors.get();
        const void* const backingPtr = self->srvBacking.get();
        auto* l1Cache = EnsureTranslatedSrvCache(tl);
        if (l1Cache) {
            auto& l1Set = (*l1Cache)[static_cast<size_t>(keyHash) & (kTranslatedSrvL1SetCount - 1u)];
            for (size_t w = 0u; w < kTranslatedSrvL1Ways; ++w) {
                auto& e = l1Set.ways[w];
                if (e.valid == 0u ||
                    e.keyHash != keyHash ||
                    e.device != self ||
                    e.desktopPtr != desktopPtr ||
                    e.descriptorsPtr != descPtr ||
                    e.srvBackingPtr != backingPtr ||
                    e.descLen != static_cast<uint8_t>(trackedBytes) ||
                    !CanonicalSrvKeysEqual(e.key, canonicalKey)) {
                    continue;
                }
                if (TryApplyTranslatedSrvMemoHit(self, destination, trackedBytes, e)) {
                    return;
                }
                e.valid = 0u;
                break;
            }
        }
        if (auto* sharedTranslated = SharedTranslatedSrvCache::Instance()) {
            TranslatedSrvMemoEntry hit{};
            if (sharedTranslated->Lookup(self, keyHash, canonicalKey, trackedBytes, hit) &&
                TryApplyTranslatedSrvMemoHit(self, destination, trackedBytes, hit)) {
                StoreTranslatedSrvL1(l1Cache, hit);
                return;
            }
        }
    }

    WriteShaderResourceViewXSlow(
        self, resourceInfo, viewInfo, destination,
        canMemoBytes, trackedBytes,
        hasInputSnap, inputResBuf, inputResRead, inputViewBuf, inputViewRead,
        hasCanonicalKey, keyHash, canonicalKey, stamp, inputSet);
}

} // namespace

void STDMETHODCALLTYPE ScarlettDevice::WriteShaderResourceViewX(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination)
{
    auto& phase = GetPhaseProfileCounters();
    ScopedPhaseTimer srvTimer(phase.srvWriteTicks, &phase.srvWriteCount);
    if (!self || !self->descriptors) {
        if (ScarlettGraphicsMockEnabled()) {
            static std::atomic<UINT64> srvFallbackCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(srvFallbackCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett device slot 0x230 mock SRV destination=0x%llX (sample=%llu)",
                                 static_cast<unsigned long long>(destination),
                                 static_cast<unsigned long long>(sample));
            }
        }
        return;
    }

    if (pc_compat::ScarlettDescriptorBridge::LazyRawWriteEnabled() &&
        self->desktop && self->srvBacking &&
        resourceInfo && viewInfo && destination != 0u) {
        EnsurePendingRawCallbacksRegistered(self);
        alignas(8) uint8_t rawRes[56];
        alignas(8) uint8_t rawView[64];
        uint8_t rawResRead = 0u;
        uint8_t rawViewRead = 0u;
        if (ReadSrvInputsSeh(rawRes, rawResRead, rawView, rawViewRead, resourceInfo, viewInfo) &&
            rawResRead >= 24u && rawViewRead >= 32u) {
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
            // If destination is outside every registered CBV_SRV_UAV heap (E_INVALIDARG) or
            // not writable (E_ACCESSDENIED), immediate decode would fail the exact same lookup
            // after paying full texture/buffer decode cost.
            if (stageHr == E_INVALIDARG || stageHr == E_ACCESSDENIED) {
                return;
            }
        }
    }

    WriteShaderResourceViewXImmediate(self, resourceInfo, viewInfo, destination);
}

namespace {

void WriteUnorderedAccessViewXImmediate(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination) noexcept
{
    if (!self || !ScarlettGraphicsMockEnabled()) {
        return;
    }
    if (!self->descriptors) {
        return;
    }

    const bool traceOn = pc_compat::TraceEnabled();
    static std::atomic<UINT64> s_uavTotal{0};
    static std::atomic<UINT64> s_uavOk{0};
    static std::atomic<UINT64> s_uavRevOk{0};
    static std::atomic<UINT64> s_uavTex2d{0};
    static std::atomic<UINT64> s_uavTex3d{0};
    static std::atomic<UINT64> s_uavTexOther{0};
    static std::atomic<UINT64> s_uavBuf{0};
    static std::atomic<UINT64> s_uavNull{0};
    static std::atomic<UINT64> s_uavFallbackNoRes{0};
    static std::atomic<UINT64> s_uavFallbackNonUav{0};

    const UINT64 total = traceOn
        ? (s_uavTotal.fetch_add(1ull, std::memory_order_relaxed) + 1ull)
        : 0ull;

    UavSlotMemoSet* uavSlotSet = nullptr;
    UavInputMemoSet* uavInputSet = nullptr;
    UINT64 uavKeyHash = 0ull;
    CanonicalUavInputKey uavCanonicalKey{};
    bool hasUavCanonicalKey = false;
    const auto stamp = DescriptorWriteMemoStamp::Capture(self);
    const uint32_t preWriteUavSlotInvGen = LoadSrvSlotInvGenShared(destination);
    auto invalidateSlot = [&]() noexcept {
        NoteSrvSlotInvalidated(destination);
        InvalidateSynthReadySlot(GetSrvThreadLocalCaches(), destination);
        self->descriptors->Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1);
        if (uavSlotSet) {
            for (size_t w = 0u; w < kUavSlotWays; ++w) {
                if (uavSlotSet->ways[w].valid != 0u &&
                    uavSlotSet->ways[w].destination == destination &&
                    uavSlotSet->ways[w].device == self) {
                    uavSlotSet->ways[w].valid = 0u;
                }
            }
        }
    };

    auto logSummaryIfSampled = [&]() noexcept {
        if (!traceOn) {
            return;
        }
        if (total <= 16ull || (total & (total - 1ull)) == 0ull) {
            pc_compat::Trace(
                "[pc_compat][uav_write] total=%llu recordedOk=%llu revOk=%llu tex2d=%llu tex3d=%llu "
                "texOther=%llu buf=%llu null=%llu fallbackNoRes=%llu fallbackNonUav=%llu",
                static_cast<unsigned long long>(total),
                static_cast<unsigned long long>(s_uavOk.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_uavRevOk.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_uavTex2d.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_uavTex3d.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_uavTexOther.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_uavBuf.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_uavNull.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_uavFallbackNoRes.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(s_uavFallbackNonUav.load(std::memory_order_relaxed)));
        }
    };

    std::array<std::byte, 56> resBuf{};
    std::array<std::byte, 64> viewBuf{};
    SIZE_T resRead = 0u;
    SIZE_T viewRead = 0u;
    UINT32 resDimRaw = 0u;
    DXGI_FORMAT rawViewFmt = DXGI_FORMAT_UNKNOWN;
    D3D12_UAV_DIMENSION uavDim = D3D12_UAV_DIMENSION_UNKNOWN;
    UINT64 titleAddr = 0ull;
    D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;

    auto logUnmappedShape = [&](const char* reasonTag) noexcept {
        if (!traceOn) {
            return;
        }
        struct UavShapeKey {
            UINT32 resDim;
            UINT32 uavDimRaw;
            UINT32 viewFmt;
            UINT32 reasonHash;
        };
        static std::mutex s_shapeMutex;
        static std::array<UavShapeKey, 16> s_seenShapes{};
        static size_t s_seenCount = 0u;
        UINT32 rHash = 0u;
        for (const char* p = reasonTag; p && *p; ++p) {
            rHash = rHash * 131u + static_cast<UINT32>(static_cast<unsigned char>(*p));
        }
        const UavShapeKey key{resDimRaw, static_cast<UINT32>(uavDim), static_cast<UINT32>(rawViewFmt), rHash};
        size_t shapeIdx = 0u;
        bool isNew = false;
        {
            std::lock_guard<std::mutex> lock(s_shapeMutex);
            bool found = false;
            for (size_t i = 0u; i < s_seenCount; ++i) {
                const auto& s = s_seenShapes[i];
                if (s.resDim == key.resDim && s.uavDimRaw == key.uavDimRaw &&
                    s.viewFmt == key.viewFmt && s.reasonHash == key.reasonHash) {
                    found = true;
                    break;
                }
            }
            if (!found && s_seenCount < s_seenShapes.size()) {
                shapeIdx = ++s_seenCount;
                s_seenShapes[shapeIdx - 1u] = key;
                isNew = true;
            }
        }
        if (isNew) {
            UINT32 rw[14]{};
            UINT32 vw[16]{};
            std::memcpy(rw, resBuf.data(), (std::min)(resRead, sizeof(rw)));
            std::memcpy(vw, viewBuf.data(), (std::min)(viewRead, sizeof(vw)));
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            UINT32 regProbeTag = 0u;
            if (self->resourceRegistry) {
                for (const UINT32 off : {0x28u, 0x30u, 0x38u, 0x20u, 0x18u}) {
                    if (off + 8u <= viewRead) {
                        const UINT64 candVa = pc_compat::srv_backing::ReadU64(viewBuf.data(), off);
                        if (candVa >= 0x10000ull && candVa < 0x800000000000ull) {
                            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata probeHit{};
                            if (self->resourceRegistry->TryPeekAnyMetadata(candVa, probeHit, expectedDim)) {
                                regProbeTag = 0x100u + off;
                                break;
                            }
                        }
                    }
                }
            }
            pc_compat::Trace(
                "[pc_compat] Scarlett 0x238 shape#%zu reason=%s rva=0x%llX dest=0x%llX va28=0x%llX "
                "regProbe=0x%X res(%zu)=%08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X",
                shapeIdx, reasonTag ? reasonTag : "unknown",
                static_cast<unsigned long long>(rva),
                static_cast<unsigned long long>(destination),
                static_cast<unsigned long long>(titleAddr),
                regProbeTag, resRead,
                rw[0], rw[1], rw[2], rw[3], rw[4], rw[5], rw[6],
                rw[7], rw[8], rw[9], rw[10], rw[11], rw[12], rw[13]);
            pc_compat::Trace(
                "[pc_compat] Scarlett 0x238 shape#%zu view(%zu)=%08X %08X %08X %08X %08X %08X %08X %08X "
                "%08X %08X %08X %08X %08X %08X %08X %08X",
                shapeIdx, viewRead,
                vw[0], vw[1], vw[2], vw[3], vw[4], vw[5], vw[6], vw[7],
                vw[8], vw[9], vw[10], vw[11], vw[12], vw[13], vw[14], vw[15]);
        }
    };

    if (!resourceInfo || !viewInfo || destination == 0u || !self->desktop) {
        if (destination != 0u) {
            invalidateSlot();
        }
        if (traceOn) {
            s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("null-arg-or-no-desktop");
        logSummaryIfSampled();
        return;
    }

    if (!ReadUavInputsSeh(resBuf.data(), resRead, viewBuf.data(), viewRead, resourceInfo, viewInfo) ||
        resRead < 24u || viewRead < sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC)) {
        invalidateSlot();
        if (traceOn) {
            s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("unreadable-desc");
        logSummaryIfSampled();
        return;
    }

    const UINT uavTrackedBytes = self->descriptorReverseMap ? self->descriptorReverseMap->DescriptorBytes() : 0u;
    const bool canUseUavMemo =
        self->descriptorReverseMap != nullptr &&
        uavTrackedBytes > 0u &&
        uavTrackedBytes <= pc_compat::kMaxTrackedDescriptorBytes;
    const RawDescriptorWriteInput uavRawInput{resBuf.data(), viewBuf.data(), resRead, viewRead};
    if (canUseUavMemo) {
        auto& uavTl = GetUavThreadLocalCaches();
        const void* const desktopPtr = self->desktop.Get();
        const void* const descPtr = self->descriptors.get();
        const void* const revPtr = self->descriptorReverseMap.get();
        if (auto* uavCache = EnsureUavSlotCache(uavTl)) {
            const UINT64 uavSlotHash = MixHash64(
                static_cast<UINT64>(destination) ^ (reinterpret_cast<UINT64>(self) * 0x9E3779B97F4A7C15ull));
            uavSlotSet = &(*uavCache)[static_cast<size_t>(uavSlotHash) & (kUavSlotSetCount - 1u)];
            for (size_t w = 0u; w < kUavSlotWays; ++w) {
                auto& e = uavSlotSet->ways[w];
                if (e.valid != 0u &&
                    e.destination == destination &&
                    e.slotInvGen == preWriteUavSlotInvGen &&
                    e.stamp.Matches(stamp) &&
                    e.device == self &&
                    e.desktopPtr == desktopPtr &&
                    e.descriptorsPtr == descPtr &&
                    e.revMapPtr == revPtr &&
                    e.descLen == static_cast<uint8_t>(uavTrackedBytes) &&
                    e.rawKey.Matches(uavRawInput)) {
                    const UINT64 curInvEp = (e.isBuffer != 0u)
                        ? g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire)
                        : g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire);
                    uint8_t curDestBytes[pc_compat::kMaxTrackedDescriptorBytes];
                    if (e.invEpoch == curInvEp &&
                        FastSehCopyCurrentProcessMemory(
                            curDestBytes, reinterpret_cast<const void*>(destination), uavTrackedBytes) &&
                        std::memcmp(curDestBytes, e.descBytes.data(), uavTrackedBytes) == 0 &&
                        VerifyOrRefreshRevMapEpoch(
                            self->descriptorReverseMap.get(),
                            static_cast<uint8_t>(pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind::Uav),
                            e.uavRevMapEp,
                            e.descBytes.data(),
                            uavTrackedBytes,
                            pc_compat::DescriptorProvenanceKind::Uav) &&
                        pc_compat::descriptor_bridge_detail::CanReuseSrvWriteSlot(
                            destination, preWriteUavSlotInvGen, stamp.heapEpoch) &&
                        stamp.Matches(DescriptorWriteMemoStamp::Capture(self))) {
                        CountSrvWriteDedupHit();
                        if (traceOn) {
                            s_uavOk.fetch_add(1ull, std::memory_order_relaxed);
                            s_uavRevOk.fetch_add(1ull, std::memory_order_relaxed);
                            logSummaryIfSampled();
                        }
                        return;
                    }
                    break;
                }
            }
        }
    }
    if (canUseUavMemo) {
        hasUavCanonicalKey = BuildCanonicalUavInputKey(
            resBuf.data(), resRead, viewBuf.data(), viewRead, uavCanonicalKey, uavKeyHash);
    }
    if (hasUavCanonicalKey) {
        auto& uavTl = GetUavThreadLocalCaches();
        const void* const desktopPtr = self->desktop.Get();
        const void* const descPtr = self->descriptors.get();
        const void* const revPtr = self->descriptorReverseMap.get();
        // L1b UAV cross-slot memo: skip ResolveAny + ReconcileDesktopUavDesc + native CreateUAV
        // when the destination slot already matches OR can copy from lastNativeCpu via CopyDescriptorsSimple.
        if (auto* uavInputCache = EnsureUavInputCache(uavTl)) {
            uavInputSet = &(*uavInputCache)[static_cast<size_t>(uavKeyHash) & (kUavInputSetCount - 1u)];
            for (size_t w = 0u; w < kUavInputWays; ++w) {
                auto& e = uavInputSet->ways[w];
                if (e.valid == 0u || !e.stamp.Matches(stamp) ||
                    e.keyHash != uavKeyHash ||
                    e.device != self ||
                    e.desktopPtr != desktopPtr ||
                    e.descriptorsPtr != descPtr ||
                    e.revMapPtr != revPtr ||
                    e.descLen != static_cast<uint8_t>(uavTrackedBytes) ||
                    !CanonicalUavKeysEqual(e.key, uavCanonicalKey)) {
                    continue;
                }
                const UINT64 curInvEp = (e.isBuffer != 0u)
                    ? g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire)
                    : g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire);
                D3D12_CPU_DESCRIPTOR_HANDLE fastNativeCpu{};
                bool fastMirrored = false;
                if (e.invEpoch == curInvEp &&
                    VerifyOrRefreshRevMapEpoch(
                        self->descriptorReverseMap.get(),
                        static_cast<uint8_t>(pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind::Uav),
                        e.uavRevMapEp,
                        e.descBytes.data(),
                        uavTrackedBytes,
                        pc_compat::DescriptorProvenanceKind::Uav)) {
                    bool uavCopiedOk = false;
                    if (self->descriptors->TryReuseIdenticalSrvSlot(
                            destination, e.descBytes.data(), uavTrackedBytes, &fastNativeCpu, &fastMirrored)) {
                        uavCopiedOk = true;
                    } else if (e.lastNativeCpu != 0u && e.lastNativeCpu != destination) {
                        if (self->descriptors->TryStageIdenticalView(
                                destination, e.lastNativeCpu, e.descBytes.data(), uavTrackedBytes)) {
                            fastMirrored = true;
                            uavCopiedOk = true;
                        } else {
                            uint8_t srcBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                            if (FastSehCopyCurrentProcessMemory(
                                    srcBytes, reinterpret_cast<const void*>(e.lastNativeCpu), uavTrackedBytes) &&
                                std::memcmp(srcBytes, e.descBytes.data(), uavTrackedBytes) == 0 &&
                                self->descriptors->CopyDescriptorsSimple(
                                    1u, {destination}, {e.lastNativeCpu},
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) == S_OK) {
                                uint8_t dstBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                                if (FastSehCopyCurrentProcessMemory(
                                        dstBytes, reinterpret_cast<const void*>(destination), uavTrackedBytes) &&
                                    std::memcmp(dstBytes, e.descBytes.data(), uavTrackedBytes) == 0) {
                                    e.lastNativeCpu = destination;
                                    fastMirrored = true;
                                    uavCopiedOk = true;
                                }
                            }
                        }
                    }
                    if (uavCopiedOk) {
                    InvalidateSynthReadySlot(GetSrvThreadLocalCaches(), destination);
                    if (uavSlotSet && fastMirrored) {
                        UavSlotMemoEntry* dst = nullptr;
                        for (size_t sw = 0u; sw < kUavSlotWays; ++sw) {
                            auto& se = uavSlotSet->ways[sw];
                            if (se.valid == 0u || (se.destination == destination && se.device == self)) {
                                dst = &se;
                                break;
                            }
                        }
                        if (!dst) {
                            const size_t victim = static_cast<size_t>(uavSlotSet->nextVictim) & (kUavSlotWays - 1u);
                            uavSlotSet->nextVictim = static_cast<uint8_t>(victim ^ 1u);
                            dst = &uavSlotSet->ways[victim];
                        }
                        dst->device = self;
                        dst->desktopPtr = desktopPtr;
                        dst->descriptorsPtr = descPtr;
                        dst->revMapPtr = revPtr;
                        dst->destination = destination;
                        dst->invEpoch = e.invEpoch;
                        dst->uavRevMapEp = e.uavRevMapEp;
                        dst->stamp = stamp;
                        dst->rawKey.Store(uavRawInput);
                        dst->slotInvGen = preWriteUavSlotInvGen;
                        dst->descLen = e.descLen;
                        dst->isBuffer = e.isBuffer;
                        std::memcpy(dst->descBytes.data(), e.descBytes.data(), uavTrackedBytes);
                        dst->valid = 1u;
                    }
                    if (traceOn) {
                        s_uavOk.fetch_add(1ull, std::memory_order_relaxed);
                        s_uavRevOk.fetch_add(1ull, std::memory_order_relaxed);
                        logSummaryIfSampled();
                    }
                    return;
                    }
                }
                break;
            }
        }
    }

    resDimRaw = pc_compat::srv_backing::ReadU32(resBuf.data(), 0x00u);
    const UINT64 resByteSize = pc_compat::srv_backing::ReadU64(resBuf.data(), 0x10u);
    const DXGI_FORMAT rawResFmt = (resRead >= 0x24u)
        ? static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(resBuf.data(), 0x20u))
        : DXGI_FORMAT_UNKNOWN;

    rawViewFmt = static_cast<DXGI_FORMAT>(pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x00u));
    uavDim = static_cast<D3D12_UAV_DIMENSION>(pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x04u));
    titleAddr = (viewRead >= 0x30u)
        ? pc_compat::srv_backing::ReadU64(viewBuf.data(), 0x28u)
        : 0ull;

    auto expectedDimForUav = [](D3D12_UAV_DIMENSION dim) noexcept -> D3D12_RESOURCE_DIMENSION {
        switch (dim) {
        case D3D12_UAV_DIMENSION_BUFFER:
            return D3D12_RESOURCE_DIMENSION_BUFFER;
        case D3D12_UAV_DIMENSION_TEXTURE1D:
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            return D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            return D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        case D3D12_UAV_DIMENSION_TEXTURE3D:
            return D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        default:
            return D3D12_RESOURCE_DIMENSION_UNKNOWN;
        }
    };
    expectedDim = expectedDimForUav(uavDim);
    if (expectedDim == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
        invalidateSlot();
        if (traceOn) {
            s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("unknown-uav-dim");
        logSummaryIfSampled();
        return;
    }

    // Decode view parameters from standard x64 D3D12_UNORDERED_ACCESS_VIEW_DESC.
    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.ViewDimension = uavDim;

    UINT64 bufFirstElement = 0ull;
    UINT bufNumElements = 0u;
    UINT bufElemBytes = 0u;
    UINT bufEffectiveStride = 0u;
    D3D12_BUFFER_UAV_FLAGS bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
    UINT64 bufViewRequiredBytes = 0ull;

    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (resDimRaw != D3D12_RESOURCE_DIMENSION_BUFFER) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("buf-resdim-mismatch");
            logSummaryIfSampled();
            return;
        }
        bufFirstElement = pc_compat::srv_backing::ReadU64(viewBuf.data(), 0x08u);
        bufNumElements = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x10u);
        const UINT rawStride = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x14u);
        const auto rawFlags = static_cast<D3D12_BUFFER_UAV_FLAGS>(
            pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x20u));
        if (bufNumElements == 0u) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("buf-zero-elements");
            logSummaryIfSampled();
            return;
        }
        DXGI_FORMAT viewFmt = pc_compat::view_reconcile_detail::StripSrgbDxgiFormat(
            pc_compat::TranslateScarlettFormatToDesktop(rawViewFmt, pc_compat::ScarlettFormatUse::UnorderedAccess));
        if ((rawFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u) {
            if (viewFmt != DXGI_FORMAT_R32_TYPELESS || rawStride != 0u) {
                invalidateSlot();
                if (traceOn) {
                    s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
                }
                logUnmappedShape("buf-invalid-raw");
                logSummaryIfSampled();
                return;
            }
            bufElemBytes = 4u;
            bufEffectiveStride = 0u;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_RAW;
            uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
        } else if (viewFmt == DXGI_FORMAT_UNKNOWN) {
            if (rawStride == 0u || rawStride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
                invalidateSlot();
                if (traceOn) {
                    s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
                }
                logUnmappedShape("buf-invalid-stride");
                logSummaryIfSampled();
                return;
            }
            bufElemBytes = rawStride;
            bufEffectiveStride = rawStride;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
            uavDesc.Format = DXGI_FORMAT_UNKNOWN;
        } else {
            if (rawStride != 0u) {
                invalidateSlot();
                if (traceOn) {
                    s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
                }
                logUnmappedShape("buf-typed-nonzero-stride");
                logSummaryIfSampled();
                return;
            }
            if (pc_compat::view_reconcile_detail::IsTypelessResourceFormat(viewFmt)) {
                viewFmt = pc_compat::view_reconcile_detail::DefaultUavFormatForTypeless(viewFmt);
            }
            bufElemBytes = pc_compat::srv_backing::TypedBufferElementBytes(viewFmt);
            if (bufElemBytes == 0u) {
                invalidateSlot();
                if (traceOn) {
                    s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
                }
                logUnmappedShape("buf-unsupported-typed-fmt");
                logSummaryIfSampled();
                return;
            }
            bufEffectiveStride = 0u;
            bufEffectiveFlags = D3D12_BUFFER_UAV_FLAG_NONE;
            uavDesc.Format = viewFmt;
        }
        if (bufFirstElement > UINT64_MAX - static_cast<UINT64>(bufNumElements)) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("buf-elem-overflow");
            logSummaryIfSampled();
            return;
        }
        const UINT64 endElem = bufFirstElement + static_cast<UINT64>(bufNumElements);
        if (endElem > UINT64_MAX / static_cast<UINT64>(bufElemBytes)) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("buf-bytes-overflow");
            logSummaryIfSampled();
            return;
        }
        bufViewRequiredBytes = endElem * static_cast<UINT64>(bufElemBytes);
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
            uavDesc.Texture1D.MipSlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x08u);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            uavDesc.Texture1DArray.MipSlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x08u);
            uavDesc.Texture1DArray.FirstArraySlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x0Cu);
            uavDesc.Texture1DArray.ArraySize = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x10u);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2D:
            uavDesc.Texture2D.MipSlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x08u);
            uavDesc.Texture2D.PlaneSlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x0Cu);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            uavDesc.Texture2DArray.MipSlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x08u);
            uavDesc.Texture2DArray.FirstArraySlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x0Cu);
            uavDesc.Texture2DArray.ArraySize = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x10u);
            uavDesc.Texture2DArray.PlaneSlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x14u);
            break;
        case D3D12_UAV_DIMENSION_TEXTURE3D:
            uavDesc.Texture3D.MipSlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x08u);
            uavDesc.Texture3D.FirstWSlice = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x0Cu);
            uavDesc.Texture3D.WSize = pc_compat::srv_backing::ReadU32(viewBuf.data(), 0x10u);
            break;
        default:
            break;
        }
    }

    if (titleAddr == 0ull) {
        // Explicit NULL UAV descriptor when 64B extended viewInfo reports address == 0.
        if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
            if (uavDesc.Format == DXGI_FORMAT_UNKNOWN ||
                (bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u ||
                !pc_compat::view_reconcile_detail::SupportsTypedUavStore(*self->desktop.Get(), uavDesc.Format)) {
                invalidateSlot();
                if (traceOn) {
                    s_uavNull.fetch_add(1ull, std::memory_order_relaxed);
                }
                logSummaryIfSampled();
                return;
            }
            uavDesc.Buffer = {0ull, (std::max)(1u, bufNumElements), 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        } else {
            if (pc_compat::view_reconcile_detail::IsTypelessResourceFormat(uavDesc.Format)) {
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
        const HRESULT nullHr = self->descriptors->CreateUnorderedAccessView(
            nullptr, nullptr, &uavDesc, {destination});
        if (FAILED(nullHr)) {
            invalidateSlot();
        }
        if (traceOn) {
            s_uavNull.fetch_add(1ull, std::memory_order_relaxed);
        }
        logSummaryIfSampled();
        return;
    }

    if (!self->resourceRegistry || titleAddr < 0x10000ull || titleAddr >= 0x800000000000ull) {
        invalidateSlot();
        if (traceOn) {
            s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("invalid-va-or-no-reg");
        logSummaryIfSampled();
        return;
    }

    const UINT64 curUavInvEpoch = (uavDim == D3D12_UAV_DIMENSION_BUFFER)
        ? g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire)
        : g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire);

    // Zero-AddRef pre-validation via TryPeekAnyMetadata rejects misses, wrong dimensions,
    // out-of-bounds buffer offsets, and non-UAV native resources without COM refcount churn.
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
    if (!peekHit && TranslatedOnlyModeEnabled() && uavDim == D3D12_UAV_DIMENSION_BUFFER) {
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
                self, titleAddr, expectedDim, resBuf.data(), resRead, uavDesc)) {
            lookupAddr = titleAddr;
            peekHit = self->resourceRegistry->TryPeekAnyMetadata(lookupAddr, peekMeta, expectedDim);
        }
    }
    if (!peekHit) {
        invalidateSlot();
        if (traceOn) {
            s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("reg-miss");
        logSummaryIfSampled();
        return;
    }
    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (peekMeta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("buf-reg-not-buffer");
            logSummaryIfSampled();
            return;
        }
        if (peekMeta.hasNative &&
            (peekMeta.offset > peekMeta.desc.Width ||
             bufViewRequiredBytes > peekMeta.desc.Width - peekMeta.offset)) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("buf-offset-or-bounds");
            logSummaryIfSampled();
            return;
        }
        if (peekMeta.hasNative &&
            (peekMeta.offset % static_cast<UINT64>(bufElemBytes)) != 0ull) {
            // Structured buffers inside enclosing Scarlett ring buffers can start on a 16B/32B
            // address that is not a multiple of StructureByteStride (e.g. stride=44 at offset%44=32).
            // Allow DWORD-aligned ranges through so we can emit a valid RAW desktop UAV while
            // preserving exact structured-buffer provenance for compute ABI adapters.
            const UINT64 peekTotalOff =
                peekMeta.offset + bufFirstElement * static_cast<UINT64>(bufElemBytes);
            const UINT64 peekViewSpan =
                static_cast<UINT64>(bufNumElements) * static_cast<UINT64>(bufElemBytes);
            const bool allowUnalignedShadow = TranslatedOnlyModeEnabled() &&
                ((bufEffectiveStride > 0u) || ((bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u));
            const bool canUseRawAlias =
                ((bufEffectiveStride > 0u) || allowUnalignedShadow) &&
                (((peekTotalOff & 15ull) == 0ull) || allowUnalignedShadow) &&
                ((peekViewSpan & 3ull) == 0ull) &&
                peekViewSpan > 0ull;
            if (!canUseRawAlias) {
                invalidateSlot();
                if (traceOn) {
                    s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
                }
                logUnmappedShape("buf-offset-or-bounds");
                logSummaryIfSampled();
                return;
            }
        }
    } else {
        if (!peekMeta.exactBase || peekMeta.desc.Dimension != expectedDim) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("tex-reg-not-exact-dim");
            logSummaryIfSampled();
            return;
        }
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
        invalidateSlot();
        if (traceOn) {
            s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("reg-miss");
        logSummaryIfSampled();
        return;
    }

    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("buf-reg-not-buffer");
            logSummaryIfSampled();
            return;
        }
    } else {
        if (!resolved.exactBase || resolved.desc.Dimension != expectedDim) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("tex-reg-not-exact-dim");
            logSummaryIfSampled();
            return;
        }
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
                // Non-UAV lazy resource (e.g., aliased RT/DS): preserve lazy deferral in bridge.
                D3D12_CPU_DESCRIPTOR_HANDLE lazyNativeCpu{};
                const HRESULT lazyHr = self->descriptors->CreateUnorderedAccessViewWithNativeCpu(
                    resolved.proxy.Get(), nullptr, &uavDesc, {destination}, &lazyNativeCpu);
                if (FAILED(lazyHr)) {
                    invalidateSlot();
                }
                if (traceOn) {
                    s_uavFallbackNonUav.fetch_add(1ull, std::memory_order_relaxed);
                }
                logSummaryIfSampled();
                return;
            }
        }
    }

    if (!resolved.native) {
        invalidateSlot();
        if (traceOn) {
            s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("lazy-materialize-failed");
        logSummaryIfSampled();
        return;
    }

    ComPtr<ID3D12Resource> unalignedBufShadowRes;
    pc_compat::ScarlettDescriptorBridge::UavShadowEntry unalignedBufShadowEntry{};
    UINT unalignedBufEncodedStride = 0u;
    if (uavDim == D3D12_UAV_DIMENSION_BUFFER) {
        if (resolved.offset > resolved.desc.Width ||
            bufViewRequiredBytes > resolved.desc.Width - resolved.offset) {
            invalidateSlot();
            if (traceOn) {
                s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
            }
            logUnmappedShape("buf-offset-or-bounds");
            logSummaryIfSampled();
            return;
        }
        const UINT64 totalOffBytes =
            resolved.offset + bufFirstElement * static_cast<UINT64>(bufElemBytes);
        const UINT64 viewSpanBytes =
            static_cast<UINT64>(bufNumElements) * static_cast<UINT64>(bufElemBytes);
        const bool isStructuredOrRaw =
            (bufEffectiveStride > 0u) || ((bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u);
        if (TranslatedOnlyModeEnabled() && isStructuredOrRaw &&
            ((totalOffBytes & 15ull) != 0ull) &&
            ((viewSpanBytes & 3ull) == 0ull) &&
            viewSpanBytes > 0ull &&
            (viewSpanBytes / 4ull) <= static_cast<UINT64>(UINT_MAX) &&
            self->descriptors->AcquireUnalignedRawBufferShadow(
                resolved.native.Get(), totalOffBytes, viewSpanBytes, true, unalignedBufShadowRes)) {
            unalignedBufEncodedStride = pc_compat::ScarlettDescriptorBridge::EncodeBufferStride(
                uavDesc.Format,
                bufEffectiveStride,
                (bufEffectiveFlags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u);
            unalignedBufShadowEntry = pc_compat::ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
                unalignedBufShadowRes, resolved.native.Get(), totalOffBytes, viewSpanBytes, false);
            uavDesc = pc_compat::MakeOffsetZeroRawUavDesc(viewSpanBytes);
        } else if ((resolved.offset % static_cast<UINT64>(bufElemBytes)) == 0ull) {
            uavDesc.Buffer.FirstElement = bufFirstElement + (resolved.offset / static_cast<UINT64>(bufElemBytes));
            uavDesc.Buffer.NumElements = bufNumElements;
            uavDesc.Buffer.StructureByteStride = bufEffectiveStride;
            uavDesc.Buffer.CounterOffsetInBytes = 0ull;
            uavDesc.Buffer.Flags = bufEffectiveFlags;
        } else {
            const bool canUseRawAlias =
                (bufEffectiveStride > 0u) &&
                ((totalOffBytes & 15ull) == 0ull) &&
                ((viewSpanBytes & 3ull) == 0ull) &&
                viewSpanBytes > 0ull &&
                (viewSpanBytes / 4ull) <= static_cast<UINT64>(UINT_MAX);
            if (!canUseRawAlias) {
                invalidateSlot();
                if (traceOn) {
                    s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
                }
                logUnmappedShape("buf-offset-or-bounds");
                logSummaryIfSampled();
                return;
            }
            // Emit a valid Desktop R32_TYPELESS RAW UAV covering the exact byte slice while
            // keeping bufEffectiveStride / bufNumElements intact for DescriptorProvenance.
            uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            uavDesc.Buffer.FirstElement = totalOffBytes / 4ull;
            uavDesc.Buffer.NumElements = static_cast<UINT>(viewSpanBytes / 4ull);
            uavDesc.Buffer.StructureByteStride = 0u;
            uavDesc.Buffer.CounterOffsetInBytes = 0ull;
            uavDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        }
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
    pc_compat::ScarlettViewReconcileResult uavDiag{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = pc_compat::ReconcileDesktopUavDesc(
        *self->desktop.Get(), resolved.native.Get(), &uavDesc, reconciled, rawResFmt, &uavDiag);
    if (uavDiag.descReadFailed) {
        invalidateSlot();
        if (traceOn) {
            s_uavFallbackNoRes.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("reconcile-desc-read-failed");
        logSummaryIfSampled();
        return;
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

    // Route non-UAV / depth-stencil / MSAA / slice-overflow targets through
    // ScarlettDescriptorBridge's uavShadowSlots_ colour-twin path and record into descriptorReverseMap.
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& bridgeUavDesc =
        (willUseShadow && uavDim != D3D12_UAV_DIMENSION_BUFFER) ? uavDesc : finalDesc;
    D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
    const HRESULT hr = unalignedBufShadowRes
        ? self->descriptors->WriteShadowedUnorderedAccessView(
              {destination}, std::move(unalignedBufShadowEntry), nullptr, &uavDesc,
              &nativeCpu, unalignedBufEncodedStride)
        : self->descriptors->CreateUnorderedAccessViewWithNativeCpu(
              resolved.native.Get(), nullptr, &bridgeUavDesc, {destination}, &nativeCpu, &resolved.desc);
    if (FAILED(hr)) {
        invalidateSlot();
        if (traceOn) {
            s_uavFallbackNonUav.fetch_add(1ull, std::memory_order_relaxed);
        }
        logUnmappedShape("bridge-uav-failed");
        logSummaryIfSampled();
        return;
    }
    if (resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && resolved.native) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
            resolved.native.Get(), 0ull, UINT64_MAX);
    }
    InvalidateSynthReadySlot(GetSrvThreadLocalCaches(), destination);

    if (traceOn) {
        s_uavOk.fetch_add(1ull, std::memory_order_relaxed);
    }

    if (nativeCpu.ptr != 0u && self->descriptorReverseMap) {
        pc_compat::DescriptorProvenance prov{};
        prov.kind = pc_compat::DescriptorProvenanceKind::Uav;
        prov.titleDestCpuHandle = static_cast<UINT64>(destination);
        prov.nativeStagingCpuHandle = static_cast<UINT64>(nativeCpu.ptr);
        prov.srvResource = resolved.native;
        prov.srvTitleAddr = titleAddr;
        prov.srvFormat = (finalDesc.Format != DXGI_FORMAT_UNKNOWN)
            ? finalDesc.Format
            : resolved.desc.Format;
        if (willUseShadow && uavDim != D3D12_UAV_DIMENSION_BUFFER) {
            const DXGI_FORMAT shadowFmt = MapShadowUavViewFormatLocal(
                *self->desktop.Get(), uavDesc.Format, ExtractUavPlaneSliceLocal(uavDesc), resolved.desc.Format);
            if (shadowFmt != DXGI_FORMAT_UNKNOWN) {
                prov.srvFormat = shadowFmt;
            }
        }
        prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(finalDesc.ViewDimension);

        if (finalDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            // Preserve true structured-buffer format (DXGI_FORMAT_UNKNOWN) even when desktop view
            // used an R32_TYPELESS RAW alias for non-stride-aligned ring buffer offsets.
            if (bufEffectiveStride > 0u) {
                prov.srvFormat = DXGI_FORMAT_UNKNOWN;
            }
            const UINT64 totalOffsetBytes =
                resolved.offset + bufFirstElement * static_cast<UINT64>(bufElemBytes);
            const UINT64 viewByteSpan =
                static_cast<UINT64>(bufNumElements) * static_cast<UINT64>(bufElemBytes);
            prov.srvResolvedOffsetBytes = totalOffsetBytes;
            prov.srvTitleByteSize = (viewByteSpan > 0ull) ? viewByteSpan : resByteSize;
            prov.srvTitleFirstElement = bufFirstElement;
            prov.srvTitleNumElements = bufNumElements;
            prov.srvTitleStride = bufEffectiveStride;
            prov.srvBufferFlags = static_cast<UINT>(bufEffectiveFlags);
            prov.srvWidth = static_cast<UINT>((std::min)(resolved.desc.Width, static_cast<UINT64>(UINT_MAX)));
            prov.srvHeight = 1u;
            prov.uavDepth = 1u;
            prov.uavFirstWSlice = 0u;
            prov.uavWSize = 1u;
            if (traceOn) {
                s_uavBuf.fetch_add(1ull, std::memory_order_relaxed);
            }
        } else {
            prov.srvWidth = static_cast<UINT>((std::min)(resolved.desc.Width, static_cast<UINT64>(UINT_MAX)));
            prov.srvHeight = resolved.desc.Height;
            prov.uavDepth = static_cast<UINT>(resolved.desc.DepthOrArraySize ? resolved.desc.DepthOrArraySize : 1u);
            prov.srvMipLevels = 1u;
            switch (finalDesc.ViewDimension) {
            case D3D12_UAV_DIMENSION_TEXTURE1D:
                prov.srvMostDetailedMip = finalDesc.Texture1D.MipSlice;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                if (traceOn) {
                    s_uavTexOther.fetch_add(1ull, std::memory_order_relaxed);
                }
                break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
                prov.srvMostDetailedMip = finalDesc.Texture1DArray.MipSlice;
                prov.uavFirstWSlice = finalDesc.Texture1DArray.FirstArraySlice;
                prov.uavWSize = finalDesc.Texture1DArray.ArraySize;
                if (traceOn) {
                    s_uavTexOther.fetch_add(1ull, std::memory_order_relaxed);
                }
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2D:
                prov.srvMostDetailedMip = finalDesc.Texture2D.MipSlice;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                if (traceOn) {
                    s_uavTex2d.fetch_add(1ull, std::memory_order_relaxed);
                }
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                prov.srvMostDetailedMip = finalDesc.Texture2DArray.MipSlice;
                prov.uavFirstWSlice = finalDesc.Texture2DArray.FirstArraySlice;
                prov.uavWSize = finalDesc.Texture2DArray.ArraySize;
                if (traceOn) {
                    s_uavTexOther.fetch_add(1ull, std::memory_order_relaxed);
                }
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D:
                prov.srvMostDetailedMip = finalDesc.Texture3D.MipSlice;
                prov.uavFirstWSlice = finalDesc.Texture3D.FirstWSlice;
                prov.uavWSize = finalDesc.Texture3D.WSize;
                if (traceOn) {
                    s_uavTex3d.fetch_add(1ull, std::memory_order_relaxed);
                }
                break;
            default:
                break;
            }
        }

        const UINT trackedBytes = self->descriptorReverseMap->DescriptorBytes();
        uint8_t nativeBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
        bool recorded = false;
        bool hasNativeUavBytes = false;
        UINT64 postUavRevEp = 0ull;
        if (trackedBytes > 0u && trackedBytes <= pc_compat::kMaxTrackedDescriptorBytes &&
            FastSehCopyCurrentProcessMemory(
                nativeBytes, reinterpret_cast<const void*>(nativeCpu.ptr), trackedBytes)) {
            hasNativeUavBytes = true;
            recorded = self->descriptorReverseMap->RecordFromBytes(
                nativeBytes, trackedBytes, nativeCpu.ptr, prov, &postUavRevEp);
        } else {
            recorded = self->descriptorReverseMap->RecordFromCpuSlotWithEpoch(
                nativeCpu.ptr, prov, &postUavRevEp);
        }
        if (recorded) {
            if (traceOn) {
                s_uavRevOk.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (hasNativeUavBytes && !willUseShadow) {
                if (uavInputSet) {
                    UavInputMemoEntry* idst = nullptr;
                    for (size_t w = 0u; w < kUavInputWays; ++w) {
                        auto& ie = uavInputSet->ways[w];
                        if (ie.valid == 0u ||
                            (ie.keyHash == uavKeyHash && ie.device == self &&
                             CanonicalUavKeysEqual(ie.key, uavCanonicalKey))) {
                            idst = &ie;
                            break;
                        }
                    }
                    if (!idst) {
                        const size_t victim = static_cast<size_t>(uavInputSet->nextVictim) & (kUavInputWays - 1u);
                        uavInputSet->nextVictim = static_cast<uint8_t>(victim ^ 1u);
                        idst = &uavInputSet->ways[victim];
                    }
                    idst->device = self;
                    idst->desktopPtr = self->desktop.Get();
                    idst->descriptorsPtr = self->descriptors.get();
                    idst->revMapPtr = self->descriptorReverseMap.get();
                    idst->stamp = stamp;
                    idst->lastNativeCpu = nativeCpu.ptr;
                    idst->keyHash = uavKeyHash;
                    idst->invEpoch = curUavInvEpoch;
                    idst->uavRevMapEp = postUavRevEp;
                    idst->descLen = static_cast<uint8_t>(trackedBytes);
                    idst->isBuffer = (uavDim == D3D12_UAV_DIMENSION_BUFFER) ? 1u : 0u;
                    idst->key = uavCanonicalKey;
                    std::memcpy(idst->descBytes.data(), nativeBytes, trackedBytes);
                    idst->valid = 1u;
                }
                if (uavSlotSet) {
                    uint8_t mirroredBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                    if (FastSehCopyCurrentProcessMemory(
                            mirroredBytes, reinterpret_cast<const void*>(destination), trackedBytes) &&
                        std::memcmp(mirroredBytes, nativeBytes, trackedBytes) == 0) {
                        UavSlotMemoEntry* dst = nullptr;
                        for (size_t w = 0u; w < kUavSlotWays; ++w) {
                            auto& se = uavSlotSet->ways[w];
                            if (se.valid == 0u || (se.destination == destination && se.device == self)) {
                                dst = &se;
                                break;
                            }
                        }
                        if (!dst) {
                            const size_t victim = static_cast<size_t>(uavSlotSet->nextVictim) & (kUavSlotWays - 1u);
                            uavSlotSet->nextVictim = static_cast<uint8_t>(victim ^ 1u);
                            dst = &uavSlotSet->ways[victim];
                        }
                        dst->device = self;
                        dst->desktopPtr = self->desktop.Get();
                        dst->descriptorsPtr = self->descriptors.get();
                        dst->revMapPtr = self->descriptorReverseMap.get();
                        dst->destination = destination;
                        dst->invEpoch = curUavInvEpoch;
                        dst->uavRevMapEp = postUavRevEp;
                        dst->stamp = stamp;
                        dst->rawKey.Store(uavRawInput);
                        dst->slotInvGen = preWriteUavSlotInvGen;
                        dst->descLen = static_cast<uint8_t>(trackedBytes);
                        dst->isBuffer = (uavDim == D3D12_UAV_DIMENSION_BUFFER) ? 1u : 0u;
                        std::memcpy(dst->descBytes.data(), nativeBytes, trackedBytes);
                        dst->valid = 1u;
                    }
                }
            }
        }
    }

    logSummaryIfSampled();
}

} // namespace

void STDMETHODCALLTYPE ScarlettDevice::WriteUnorderedAccessViewX(
    ScarlettDevice* self, const void* resourceInfo, const void* viewInfo, SIZE_T destination)
{
    if (!self || !ScarlettGraphicsMockEnabled() || !self->descriptors) {
        return;
    }
    if (pc_compat::ScarlettDescriptorBridge::LazyRawWriteEnabled() &&
        self->desktop && resourceInfo && viewInfo && destination != 0u) {
        EnsurePendingRawCallbacksRegistered(self);
        alignas(8) uint8_t rawRes[56];
        alignas(8) uint8_t rawView[64];
        SIZE_T rawResRead = 0u;
        SIZE_T rawViewRead = 0u;
        if (ReadUavInputsSeh(rawRes, rawResRead, rawView, rawViewRead, resourceInfo, viewInfo) &&
            rawResRead >= 24u && rawViewRead >= sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) &&
            rawResRead <= 56u && rawViewRead <= 64u) {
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
        }
    }
    WriteUnorderedAccessViewXImmediate(self, resourceInfo, viewInfo, destination);
}

namespace {

// Clean-room decoder for the 0x54-byte expanded Scarlett sampler record.
// Word layout:
//   [1]=mag, [2]=min, [3]=mip (0=none,1=point,2=linear), [5]=reduction (0=std,1=min,2=max),
//   [6..8]=AddressU/V/W (1..5, else CLAMP), [9]=MinLOD, [10]=MaxLOD, [11]=MipLODBias,
//   [13]=MaxAnisotropy, [16]=ComparisonFunc, [17..20]=BorderColor[0..3].
HRESULT DecodeScarlettSamplerArgument(void*, const void* input, D3D12_SAMPLER_DESC& out) noexcept
{
    out = {};
    if (!input) {
        return E_POINTER;
    }
    constexpr size_t kSamplerWords = 21u;
    std::array<UINT32, kSamplerWords> words{};
    if (!FastSehCopyCurrentProcessMemory(words.data(), input, sizeof(words))) {
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }
    auto readFloat = [&words](size_t idx) noexcept -> float {
        float v = 0.0f;
        std::memcpy(&v, &words[idx], sizeof(v));
        return v;
    };
    auto sanitizeLod = [](float v, float fallback) noexcept -> float {
        if (std::isnan(v)) {
            return fallback;
        }
        return std::clamp<float>(v, -D3D12_FLOAT32_MAX, D3D12_FLOAT32_MAX);
    };
    auto decodeAddress = [](UINT32 mode) noexcept -> D3D12_TEXTURE_ADDRESS_MODE {
        if (mode >= static_cast<UINT32>(D3D12_TEXTURE_ADDRESS_MODE_WRAP) &&
            mode <= static_cast<UINT32>(D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE)) {
            return static_cast<D3D12_TEXTURE_ADDRESS_MODE>(mode);
        }
        return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    };

    const UINT32 magWord = words[1];
    const UINT32 minWord = words[2];
    const UINT32 mipWord = words[3];
    const UINT32 modeWord = words[5];
    const UINT32 anisoMax = words[13];
    const UINT32 compWord = words[16];

    const bool isAniso = (magWord >= 2u || minWord >= 2u);
    const bool hasCompareOp =
        (compWord >= static_cast<UINT32>(D3D12_COMPARISON_FUNC_LESS) &&
         compWord <= static_cast<UINT32>(D3D12_COMPARISON_FUNC_GREATER_EQUAL));
    UINT32 reduction = static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    if (modeWord == 1u) {
        reduction = static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_MINIMUM);
    } else if (modeWord == 2u) {
        reduction = static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_MAXIMUM);
    } else if (hasCompareOp) {
        reduction = static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_COMPARISON);
    }

    D3D12_SAMPLER_DESC native{};
    if (isAniso) {
        native.Filter = static_cast<D3D12_FILTER>((reduction << 7u) | 0x55u);
    } else {
        const D3D12_FILTER_TYPE minF =
            (minWord == 1u || minWord == 3u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const D3D12_FILTER_TYPE magF =
            (magWord == 1u || magWord == 3u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const D3D12_FILTER_TYPE mipF =
            (mipWord == 2u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        native.Filter = static_cast<D3D12_FILTER>(
            D3D12_ENCODE_BASIC_FILTER(
                minF, magF, mipF, static_cast<D3D12_FILTER_REDUCTION_TYPE>(reduction)));
    }
    native.AddressU = decodeAddress(words[6]);
    native.AddressV = decodeAddress(words[7]);
    native.AddressW = decodeAddress(words[8]);

    const float rawBias = readFloat(11u);
    native.MipLODBias = std::isnan(rawBias)
        ? 0.0f
        : std::clamp<float>(
              rawBias,
              static_cast<float>(D3D12_MIP_LOD_BIAS_MIN),
              static_cast<float>(D3D12_MIP_LOD_BIAS_MAX));
    native.MaxAnisotropy = isAniso
        ? std::clamp<UINT>(anisoMax, 1u, static_cast<UINT>(D3D12_DEFAULT_MAX_ANISOTROPY))
        : 1u;
    native.ComparisonFunc =
        (reduction == static_cast<UINT32>(D3D12_FILTER_REDUCTION_TYPE_COMPARISON))
            ? static_cast<D3D12_COMPARISON_FUNC>(compWord)
            : D3D12_COMPARISON_FUNC_NEVER;

    const float minLod = sanitizeLod(readFloat(9u), 0.0f);
    const float maxLod = (mipWord == 0u)
        ? minLod
        : (std::max)(minLod, sanitizeLod(readFloat(10u), minLod));
    native.MinLOD = minLod;
    native.MaxLOD = maxLod;

    for (size_t i = 0u; i < 4u; ++i) {
        const float ch = readFloat(17u + i);
        native.BorderColor[i] = std::isfinite(ch) ? ch : 0.0f;
    }
    out = native;
    return S_OK;
}

} // namespace

void STDMETHODCALLTYPE ScarlettDevice::WriteSamplerX(ScarlettDevice* self, const void* sampler, SIZE_T destination)
{
    if (!self->descriptors) {
        return;
    }
    const HRESULT hr = self->descriptors->WriteSamplerX(sampler, destination, &DecodeScarlettSamplerArgument);
    static std::atomic<uint64_t> s_samplerTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_samplerTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett sampler destination=0x%llX -> 0x%08lX",
                         static_cast<unsigned long long>(destination), static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE ScarlettDevice::FlushDescriptorWritesX(ScarlettDevice* self, UINT count, SIZE_T destination,
                                                              UINT64 source, UINT type)
{
    if (self->descriptors) {
        // Registered sources use the bridge's native copy for initialized slots.
        // External UMA addresses can supply raw bytes for the title mirror only.
        HRESULT hr = self->descriptors->CopyDescriptorsX(count, destination, source, type, true);
        if (hr == E_INVALIDARG && count > 0u &&
            type < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES && source != 0ull) {
            const auto heapType = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type);
            const UINT inc = self->desktop->GetDescriptorHandleIncrementSize(heapType);
            const UINT64 bytes = UINT64{inc} * count;
            if (bytes > 0ull && bytes <= (std::numeric_limits<UINT64>::max)() - source) {
                bool validExternalSource = false;
                if (self->addressRanges && self->addressRanges->Contains(source, bytes)) {
                    validExternalSource = true;
                } else if (self->resourceRegistry) {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata hit{};
                    if (self->resourceRegistry->TryPeekAnyMetadata(source, hit)) {
                        const UINT64 hitEnd = hit.baseAddress + hit.backingBytes;
                        validExternalSource = (source >= hit.baseAddress && source + bytes <= hitEnd);
                    }
                }
                if (validExternalSource) {
                    hr = self->descriptors->CopyFromExternalRaw(count, destination, source, heapType);
                }
            }
        }
        if (FAILED(hr)) {
            static std::atomic<UINT64> copyFailCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(copyFailCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett descriptor copy 0xC0 count=%u dest=0x%llX src=0x%llX type=%u -> 0x%08lX (sample=%llu)",
                                 count, static_cast<unsigned long long>(destination),
                                 static_cast<unsigned long long>(source), type, static_cast<DWORD>(hr),
                                 static_cast<unsigned long long>(sample));
            }
        } else {
            static std::atomic<UINT64> copyOkCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(copyOkCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett descriptor copy 0xC0 ok count=%u dest=0x%llX src=0x%llX type=%u (sample=%llu)",
                                 count, static_cast<unsigned long long>(destination),
                                 static_cast<unsigned long long>(source), type,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::RegisterAddressRangeX(void* device, const void* address, UINT pages, UINT64* out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = 0;
    if (!address || !pages) {
        return E_INVALIDARG;
    }
    pc_compat::ScarlettAddressRange range{};
    const HRESULT hr = pc_compat::ValidateScarlettAddressRange(address, pages, &range);
    if (!ScarlettGraphicsMockEnabled()) {
        return FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
    }
    const auto self = static_cast<ScarlettDevice*>(device);
    const HRESULT registered = self->addressRanges->Register(address, pages, range);
    if (FAILED(registered)) {
        return registered;
    }
    *out = reinterpret_cast<UINT64>(address);
    static std::atomic<uint64_t> s_addrRangeTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_addrRangeTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett address range address=%p pages=%u validation=0x%08lX",
                         address, pages, static_cast<DWORD>(hr));
    }
    return S_OK;
}

} // namespace pc_compat::d3d12_internal
