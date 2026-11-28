#include "queue_state/queue_state_internal.h"

namespace pc_compat::d3d12_internal {

namespace queue_state_detail {

namespace {

constexpr size_t kLifecycleShardCount = 16u;
static_assert((kLifecycleShardCount & (kLifecycleShardCount - 1u)) == 0u);

#pragma warning(push)
#pragma warning(disable : 4324)
struct alignas(64) LifecycleRegistryShard {
    SRWLOCK lock = SRWLOCK_INIT;
    std::atomic<uint32_t> count{0u};
    std::vector<ResourceLifecycleState*> states;
};
#pragma warning(pop)

struct LifecycleRegistry {
    std::array<LifecycleRegistryShard, kLifecycleShardCount> shards{};
    std::atomic<uint32_t> primaryShardHint{0u};

    static size_t ShardIndex(const ResourceLifecycleState* state) noexcept
    {
        uintptr_t v = reinterpret_cast<uintptr_t>(state) >> 4u;
        v = (v ^ (v >> 30u)) * uintptr_t{0xBF58476D1CE4E5B9ull};
        v ^= v >> 27u;
        return static_cast<size_t>(v) & (kLifecycleShardCount - 1u);
    }

    void Register(ResourceLifecycleState* state) noexcept
    {
        if (!state) {
            return;
        }
        const size_t idx = ShardIndex(state);
        auto& shard = shards[idx];
        AcquireSRWLockExclusive(&shard.lock);
        try {
            shard.states.push_back(state);
            shard.count.store(static_cast<uint32_t>(shard.states.size()), std::memory_order_release);
            primaryShardHint.store(static_cast<uint32_t>(idx), std::memory_order_relaxed);
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

    void Unregister(ResourceLifecycleState* state) noexcept
    {
        if (!state) {
            return;
        }
        const size_t idx = ShardIndex(state);
        auto& shard = shards[idx];
        AcquireSRWLockExclusive(&shard.lock);
        std::erase(shard.states, state);
        shard.count.store(static_cast<uint32_t>(shard.states.size()), std::memory_order_release);
        ReleaseSRWLockExclusive(&shard.lock);
    }

    std::shared_ptr<pc_compat::ScarlettVramBudget> LookupForSharedState(
        const ActivePassSharedState* shared) noexcept
    {
        const size_t startShard =
            static_cast<size_t>(primaryShardHint.load(std::memory_order_relaxed)) & (kLifecycleShardCount - 1u);
        std::shared_ptr<pc_compat::ScarlettVramBudget> fallback;
        for (size_t offset = 0u; offset < kLifecycleShardCount; ++offset) {
            const size_t idx = (startShard + offset) & (kLifecycleShardCount - 1u);
            auto& shard = shards[idx];
            if (shard.count.load(std::memory_order_acquire) == 0u) {
                continue;
            }
            AcquireSRWLockShared(&shard.lock);
            std::shared_ptr<pc_compat::ScarlettVramBudget> exactMatch;
            for (auto* state : shard.states) {
                if (!state) {
                    continue;
                }
                auto budget = state->vramBudget.lock();
                if (!budget) {
                    continue;
                }
                if (shared != nullptr) {
                    auto stateShared = state->activePassShared.lock();
                    if (stateShared.get() == shared) {
                        exactMatch = std::move(budget);
                        break;
                    }
                }
                fallback = std::move(budget);
            }
            ReleaseSRWLockShared(&shard.lock);
            if (exactMatch) {
                if (idx != startShard) {
                    primaryShardHint.store(static_cast<uint32_t>(idx), std::memory_order_relaxed);
                }
                return exactMatch;
            }
        }
        return fallback;
    }
};

LifecycleRegistry& GetLifecycleRegistry() noexcept
{
    static auto* registry = new LifecycleRegistry();
    return *registry;
}

} // namespace

std::shared_ptr<pc_compat::ScarlettVramBudget> LookupVramBudgetForSharedState(
    const ActivePassSharedState* shared) noexcept
{
    return GetLifecycleRegistry().LookupForSharedState(shared);
}

} // namespace queue_state_detail

using namespace queue_state_detail;

ResourceLifecycleState::ResourceLifecycleState() noexcept
{
    GetLifecycleRegistry().Register(this);
}

ResourceLifecycleState::~ResourceLifecycleState() noexcept
{
    GetLifecycleRegistry().Unregister(this);
}

// ---------------------------------------------------------------------------
// 2. ActivePassSharedState
// ---------------------------------------------------------------------------

ActivePassSharedState::~ActivePassSharedState() noexcept
{
}

void ActivePassSharedState::RecordDsvClearDepth(ID3D12Resource* dsv, float depth) noexcept
{
    if (!dsv) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    dsvLastClearDepth[dsv] = depth;
}

float ActivePassSharedState::GetDsvClearDepth(ID3D12Resource* dsv, float fallback) noexcept
{
    if (!dsv) {
        return fallback;
    }
    std::lock_guard<std::mutex> lock(mutex);
    const auto it = dsvLastClearDepth.find(dsv);
    return (it != dsvLastClearDepth.end()) ? it->second : fallback;
}

void ActivePassSharedState::NoteGBufferGeometryDraw() noexcept
{
    gbufferGeometryDrawsThisFrame.fetch_add(1u, std::memory_order_relaxed);
}

bool ActivePassSharedState::HasGBufferGeometryThisFrame() const noexcept
{
    return gbufferGeometryDrawsThisFrame.load(std::memory_order_relaxed) > 0u;
}

void ActivePassSharedState::MarkDeferredPassThisFrame() noexcept
{
    deferredPassThisFrame.store(true, std::memory_order_relaxed);
    scene3dExecTraceActive.store(true, std::memory_order_relaxed);
}

void ActivePassSharedState::ResetFrameCounters() noexcept
{
    const uint64_t currentFrame = frameIndex.fetch_add(1u, std::memory_order_relaxed) + 1u;
    pc_compat::srv_backing::UmaTextureRecencyTracker::Instance().UpdateCurrentFrame(currentFrame + 1ull);
    frameUmaTexMaterializations.store(0u, std::memory_order_relaxed);
    gbufferGeometryDrawsThisFrame.store(0u, std::memory_order_relaxed);
    uiDrawsThisFrame.store(0u, std::memory_order_relaxed);
    translatedDrawsThisFrame.store(0u, std::memory_order_relaxed);
    translatedMeshDrawsThisFrame.store(0u, std::memory_order_relaxed);
    translated3dDrawsThisFrame.store(0u, std::memory_order_relaxed);
    deferredPassThisFrame.store(false, std::memory_order_relaxed);
    externalUpscaleActiveThisFrame.store(false, std::memory_order_relaxed);
}

void ActivePassSharedState::RegisterGlobalFrameBuffer(const void* scarlettRes, UINT64 titleAddr,
                                                      UINT64 widthBytes) noexcept
{
    if (!scarlettRes || !titleAddr || widthBytes < (64ull << 20)) {
        return;
    }
    constexpr UINT64 kPrimaryFrameBufBytes = 182452224ull;
    std::lock_guard<std::mutex> lock(mutex);
    if (globalFrameBufBytes == kPrimaryFrameBufBytes && widthBytes != kPrimaryFrameBufBytes) {
        return;
    }
    if (globalFrameBufRes != 0 && widthBytes < globalFrameBufBytes && widthBytes != kPrimaryFrameBufBytes) {
        return;
    }
    globalFrameBufRes = reinterpret_cast<UINT64>(scarlettRes);
    globalFrameBufCpu = pc_compat::TranslateScarlettUmaAlias(titleAddr);
    globalFrameBufBytes = widthBytes;
    globalFrameBufResAtomic.store(globalFrameBufRes, std::memory_order_release);
    globalFrameBufCpuAtomic.store(globalFrameBufCpu, std::memory_order_release);
    globalFrameBufBytesAtomic.store(globalFrameBufBytes, std::memory_order_release);
}

void ActivePassSharedState::RegisterBindlessHeap(UINT64 cpuStart, UINT numDescriptors) noexcept
{
    if (!cpuStart || numDescriptors < 65536u) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (numDescriptors >= bindlessHeapCount) {
        bindlessHeapBase = cpuStart;
        bindlessHeapCount = numDescriptors;
    }
}

bool ActivePassSharedState::IsScene3DActiveLocked() const noexcept
{
    return deferredPassThisFrame.load(std::memory_order_relaxed) ||
        gbufferGeometryDrawsThisFrame.load(std::memory_order_relaxed) > 0u ||
        translatedMeshDrawsThisFrame.load(std::memory_order_relaxed) > 0u ||
        translated3dDrawsThisFrame.load(std::memory_order_relaxed) > 0u ||
        lastHdrSceneRt != nullptr ||
        lastGBufferRt0 != nullptr;
}

bool ActivePassSharedState::IsScene3DActive() const noexcept
{
    if (deferredPassThisFrame.load(std::memory_order_relaxed) ||
        gbufferGeometryDrawsThisFrame.load(std::memory_order_relaxed) > 0u ||
        translatedMeshDrawsThisFrame.load(std::memory_order_relaxed) > 0u ||
        translated3dDrawsThisFrame.load(std::memory_order_relaxed) > 0u) {
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex);
    return lastHdrSceneRt != nullptr || lastGBufferRt0 != nullptr;
}

void ActivePassSharedState::RecordScaleformWorldRttLocked(const ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return;
    }
    try {
        if (scaleformWorldRtts_.find(resource) != scaleformWorldRtts_.end()) {
            return;
        }
        while (scaleformWorldRtts_.size() >= kMaxScaleformWorldRtts && !scaleformWorldRttOrder_.empty()) {
            const ID3D12Resource* oldest = scaleformWorldRttOrder_.front();
            scaleformWorldRttOrder_.pop_front();
            scaleformWorldRtts_.erase(oldest);
        }
        scaleformWorldRtts_.insert(resource);
        scaleformWorldRttOrder_.push_back(resource);
    } catch (...) {
    }
}

void ActivePassSharedState::RecordScaleformWorldRtt(const ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    RecordScaleformWorldRttLocked(resource);
}

bool ActivePassSharedState::IsScaleformWorldRtt(const ID3D12Resource* resource) const noexcept
{
    if (!resource) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    return scaleformWorldRtts_.find(resource) != scaleformWorldRtts_.end();
}

void ActivePassSharedState::RecordOffscreenTarget(ID3D12Resource* resource, DXGI_FORMAT format, bool hasDepth) noexcept
{
    if (!resource) {
        return;
    }
    if (format == DXGI_FORMAT_A8_UNORM || format == DXGI_FORMAT_R8_UNORM) {
        return;
    }
    const auto desc = resource->GetDesc();
    const bool isFullRes = (desc.Width >= 1920u && desc.Height >= 1080u);
    const bool is4kRes = (desc.Width >= 3840u && desc.Height >= 2160u);
    std::lock_guard<std::mutex> lock(mutex);
    if (resource == lastGBufferRt0.Get() ||
        resource == lastGBufferRt1.Get() ||
        resource == lastGBufferRt2.Get() ||
        resource == lastHdrSceneRt.Get()) {
        return;
    }
    const bool scene3DActive = IsScene3DActiveLocked();
    const bool alreadyHasFullRes = hasFullResOffscreenRt_ ||
        (lastOffscreenRt != nullptr &&
         lastOffscreenRt->GetDesc().Width >= 1920u &&
         lastOffscreenRt->GetDesc().Height >= 1080u);
    const bool alreadyHas4k = has4kOffscreenRt_ ||
        (lastOffscreenRt != nullptr &&
         lastOffscreenRt->GetDesc().Width >= 3840u &&
         lastOffscreenRt->GetDesc().Height >= 2160u);
    const bool rejectSmall = !isFullRes && (alreadyHasFullRes || scene3DActive);
    const bool rejectNoDepthIn3D = !hasDepth && scene3DActive;
    if (rejectSmall || rejectNoDepthIn3D) {
        RecordScaleformWorldRttLocked(resource);
        return;
    }
    // Once a 4K UI offscreen RT has been recorded in 3D mode, never let 1440p 3D G-buffer/postprocess
    // RTs clobber the 3840x2160 main UI RT.
    if (scene3DActive && alreadyHas4k && !is4kRes) {
        return;
    }
    lastOffscreenRt = resource;
    lastOffscreenFormat = format;
    if (isFullRes) {
        hasFullResOffscreenRt_ = true;
    }
    if (is4kRes) {
        has4kOffscreenRt_ = true;
    }
}

ComPtr<ID3D12Resource> ActivePassSharedState::SnapshotOffscreenTarget(DXGI_FORMAT* outFormat) noexcept
{
    std::lock_guard<std::mutex> lock(mutex);
    if (outFormat) {
        *outFormat = lastOffscreenFormat;
    }
    return lastOffscreenRt;
}

void ActivePassSharedState::RecordHdrSceneTarget(ID3D12Resource* resource, DXGI_FORMAT format) noexcept
{
    if (!resource) {
        return;
    }
    const auto desc = resource->GetDesc();
    std::lock_guard<std::mutex> lock(mutex);
    if (lastHdrSceneRt && desc.Width < 1920u && lastHdrSceneRt->GetDesc().Width >= 1920u) {
        return;
    }
    lastHdrSceneRt = resource;
    lastHdrSceneFormat = format;
}

ComPtr<ID3D12Resource> ActivePassSharedState::SnapshotHdrSceneTarget(DXGI_FORMAT* outFormat) noexcept
{
    std::lock_guard<std::mutex> lock(mutex);
    if (outFormat) {
        *outFormat = lastHdrSceneFormat;
    }
    return lastHdrSceneRt;
}

void ActivePassSharedState::RecordLdrTonemapTarget(ID3D12Resource* resource, DXGI_FORMAT format) noexcept
{
    if (!resource) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    lastLdrTonemapRt = resource;
    lastLdrTonemapFormat = format;
}

ComPtr<ID3D12Resource> ActivePassSharedState::SnapshotLdrTonemapTarget(DXGI_FORMAT* outFormat) noexcept
{
    std::lock_guard<std::mutex> lock(mutex);
    if (outFormat) {
        *outFormat = lastLdrTonemapFormat;
    }
    return lastLdrTonemapRt;
}

void ActivePassSharedState::RecordExternalUpscaleOutput(
    ID3D12Resource* colorIn,
    ID3D12Resource* outputOut,
    DXGI_FORMAT outputFmt,
    UINT outW,
    UINT outH) noexcept
{
    if (!outputOut) {
        return;
    }
    if (Enabled(L"PC_COMPAT_D3D12_GPU_PROBE")) {
        std::lock_guard<std::mutex> lock(mutex);
        probeUpscaleInput = colorIn;
        probeUpscaleOutput = outputOut;
    }
    const bool isHdr =
        outputFmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
        outputFmt == DXGI_FORMAT_R11G11B10_FLOAT;
    if (isHdr) {
        if (outW >= 1920u && outH >= 1080u) {
            std::lock_guard<std::mutex> lock(mutex);
            lastHdrSceneRt = outputOut;
            lastHdrSceneFormat = outputFmt;
        } else {
            RecordHdrSceneTarget(outputOut, outputFmt);
        }
        return;
    }
    RecordLdrTonemapTarget(outputOut, outputFmt);
    externalUpscaleActiveThisFrame.store(true, std::memory_order_release);
}

void ActivePassSharedState::SnapshotUpscaleProbeTargets(
    ComPtr<ID3D12Resource>& input, ComPtr<ID3D12Resource>& output) noexcept
{
    std::lock_guard<std::mutex> lock(mutex);
    input = probeUpscaleInput;
    output = probeUpscaleOutput;
}

void ActivePassSharedState::RecordGBufferTargets(ID3D12Resource* rt0, DXGI_FORMAT fmt0,
                                                 ID3D12Resource* rt1, DXGI_FORMAT fmt1,
                                                 ID3D12Resource* rt2, DXGI_FORMAT fmt2,
                                                 ID3D12Resource* dsv, DXGI_FORMAT dsvFmt,
                                                 UINT numRts) noexcept
{
    if (!rt0 || !dsv) {
        return;
    }
    if (numRts < 6u && rt0->GetDesc().Width < 1920u) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    // Never let a smaller/auxiliary 3-RT pass overwrite an active 6-MRT G-Buffer with a different RT0/DSV.
    if (lastGBufferNumRts >= 6u && numRts < 6u &&
        (rt0 != lastGBufferRt0.Get() || dsv != lastGBufferDsv.Get())) {
        return;
    }
    lastGBufferRt0 = rt0;
    lastGBufferFmt0 = fmt0;
    lastGBufferRt1 = rt1;
    lastGBufferFmt1 = fmt1;
    lastGBufferRt2 = rt2;
    lastGBufferFmt2 = fmt2;
    lastGBufferDsv = dsv;
    lastGBufferDsvFmt = dsvFmt;
    lastGBufferNumRts = numRts;
}

void ActivePassSharedState::SnapshotGBufferTargets(ComPtr<ID3D12Resource>& rt0, DXGI_FORMAT& fmt0,
                                                   ComPtr<ID3D12Resource>& rt1, DXGI_FORMAT& fmt1,
                                                   ComPtr<ID3D12Resource>& rt2, DXGI_FORMAT& fmt2,
                                                   ComPtr<ID3D12Resource>& dsv, DXGI_FORMAT& dsvFmt) noexcept
{
    std::lock_guard<std::mutex> lock(mutex);
    rt0 = lastGBufferRt0;
    fmt0 = lastGBufferFmt0;
    rt1 = lastGBufferRt1;
    fmt1 = lastGBufferFmt1;
    rt2 = lastGBufferRt2;
    fmt2 = lastGBufferFmt2;
    dsv = lastGBufferDsv;
    dsvFmt = lastGBufferDsvFmt;
}

void ActivePassSharedState::Clear() noexcept
{
    {
        std::lock_guard<std::mutex> lock(mutex);
        lastOffscreenRt.Reset();
        lastOffscreenFormat = DXGI_FORMAT_UNKNOWN;
        hasFullResOffscreenRt_ = false;
        has4kOffscreenRt_ = false;
        scaleformWorldRtts_.clear();
        scaleformWorldRttOrder_.clear();
        lastHdrSceneRt.Reset();
        lastHdrSceneFormat = DXGI_FORMAT_UNKNOWN;
        lastLdrTonemapRt.Reset();
        lastLdrTonemapFormat = DXGI_FORMAT_UNKNOWN;
        probeUpscaleInput.Reset();
        probeUpscaleOutput.Reset();
        lastGBufferRt0.Reset();
        lastGBufferFmt0 = DXGI_FORMAT_UNKNOWN;
        lastGBufferRt1.Reset();
        lastGBufferFmt1 = DXGI_FORMAT_UNKNOWN;
        lastGBufferRt2.Reset();
        lastGBufferFmt2 = DXGI_FORMAT_UNKNOWN;
        lastGBufferDsv.Reset();
        lastGBufferDsvFmt = DXGI_FORMAT_UNKNOWN;
        lastGBufferNumRts = 0;
        globalFrameBufRes = 0;
        globalFrameBufCpu = 0;
        globalFrameBufBytes = 0;
        globalFrameBufResAtomic.store(0u, std::memory_order_release);
        globalFrameBufCpuAtomic.store(0u, std::memory_order_release);
        globalFrameBufBytesAtomic.store(0u, std::memory_order_release);
        syncedUmaTextures.clear();
        dsvLastClearDepth.clear();
        gbufferUmaUploadedMip.clear();
        gbufferUmaUploadedCount.clear();
        gbufferUmaUploadedEpoch.clear();
        gbufferUmaZeroRetryFrame.clear();
        gbufferUmaVaRanges.clear();
    }
    deferredPassThisFrame.store(false, std::memory_order_relaxed);
    externalUpscaleActiveThisFrame.store(false, std::memory_order_relaxed);
    translatedDrawsThisFrame.store(0u, std::memory_order_relaxed);
    translatedMeshDrawsThisFrame.store(0u, std::memory_order_relaxed);
    translated3dDrawsThisFrame.store(0u, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// 3. ScarlettDescriptorHeap
// ---------------------------------------------------------------------------

HRESULT STDMETHODCALLTYPE ScarlettDescriptorHeap::QueryInterface(ScarlettDescriptorHeap* self, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!IsEqualIID(iid, __uuidof(ID3D12DescriptorHeap)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Pageable)) &&
        !IsEqualIID(iid, __uuidof(ID3D12DeviceChild)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Object)) &&
        !IsEqualIID(iid, __uuidof(IUnknown))) {
        return E_NOINTERFACE;
    }
    AddRef(self);
    *out = self;
    return S_OK;
}

ULONG STDMETHODCALLTYPE ScarlettDescriptorHeap::AddRef(ScarlettDescriptorHeap* self)
{
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE ScarlettDescriptorHeap::Release(ScarlettDescriptorHeap* self)
{
    const ULONG remaining = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (!remaining) {
        delete self;
    }
    return remaining;
}

HRESULT STDMETHODCALLTYPE ScarlettDescriptorHeap::GetPrivateData(
    ScarlettDescriptorHeap* self, REFGUID guid, UINT* pDataSize, void* pData)
{
    if (!self) {
        return E_POINTER;
    }
    if (auto* native = self->NativeHeap()) {
        return native->GetPrivateData(guid, pDataSize, pData);
    }
    if (!pDataSize) {
        return E_POINTER;
    }
    *pDataSize = 0u;
    return DXGI_ERROR_NOT_FOUND;
}

HRESULT STDMETHODCALLTYPE ScarlettDescriptorHeap::SetPrivateData(
    ScarlettDescriptorHeap* self, REFGUID guid, UINT dataSize, const void* pData)
{
    if (!self) {
        return E_POINTER;
    }
    if (auto* native = self->NativeHeap()) {
        return native->SetPrivateData(guid, dataSize, pData);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ScarlettDescriptorHeap::SetPrivateDataInterface(
    ScarlettDescriptorHeap* self, REFGUID guid, const IUnknown* pData)
{
    if (!self) {
        return E_POINTER;
    }
    if (auto* native = self->NativeHeap()) {
        return native->SetPrivateDataInterface(guid, pData);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ScarlettDescriptorHeap::SetName(
    ScarlettDescriptorHeap* self, LPCWSTR name)
{
    if (!self) {
        return E_POINTER;
    }
    if (auto* native = self->NativeHeap()) {
        return native->SetName(name);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ScarlettDescriptorHeap::GetDevice(
    ScarlettDescriptorHeap* self, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!self) {
        return E_POINTER;
    }
    if (auto* native = self->NativeHeap()) {
        return native->GetDevice(iid, out);
    }
    return E_NOINTERFACE;
}

D3D12_DESCRIPTOR_HEAP_DESC* STDMETHODCALLTYPE ScarlettDescriptorHeap::GetDesc(
    ScarlettDescriptorHeap* self, D3D12_DESCRIPTOR_HEAP_DESC* outDesc)
{
    if (!outDesc) {
        return nullptr;
    }
    *outDesc = {};
    if (!self) {
        return outDesc;
    }
    if (self->desktop) {
        *outDesc = self->desktop->GetDesc();
        return outDesc;
    }
    if (self->translated) {
        if (auto* visible = self->translated->NativeVisibleHeap()) {
            D3D12_DESCRIPTOR_HEAP_DESC desc = visible->GetDesc();
            desc.NumDescriptors = self->translated->LogicalCount();
            desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            *outDesc = desc;
            return outDesc;
        }
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        desc.NumDescriptors = self->translated->LogicalCount();
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        desc.NodeMask = 1u;
        if (self->bridge) {
            const SIZE_T start = self->translated->CpuStart();
            D3D12_CPU_DESCRIPTOR_HANDLE resolved{};
            constexpr std::array<D3D12_DESCRIPTOR_HEAP_TYPE, 4> kTypes{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                D3D12_DESCRIPTOR_HEAP_TYPE_DSV};
            for (const auto type : kTypes) {
                if (SUCCEEDED(self->bridge->ResolveCpu(type, start, 1u, resolved))) {
                    desc.Type = type;
                    break;
                }
            }
        }
        *outDesc = desc;
    }
    return outDesc;
}

SIZE_T STDMETHODCALLTYPE ScarlettDescriptorHeap::CpuStart(ScarlettDescriptorHeap* self)
{
    if (self->translated) {
        return self->translated->CpuStart();
    }
    return self->mockCpuStart ? self->mockCpuStart : self->desktop->GetCPUDescriptorHandleForHeapStart().ptr;
}

UINT64 STDMETHODCALLTYPE ScarlettDescriptorHeap::GpuStart(ScarlettDescriptorHeap* self)
{
    if (self->translated) {
        return self->translated->GpuStart();
    }
    return self->mockCpuStart ? self->mockCpuStart : self->desktop->GetGPUDescriptorHandleForHeapStart().ptr;
}

UINT STDMETHODCALLTYPE ScarlettDescriptorHeap::GetSamplerBorderColorTableX(
    ScarlettDescriptorHeap* self) noexcept
{
    static_cast<void>(self);
    return 0u;
}

namespace {

const auto kScarlettDescriptorHeapVTable = [] {
    std::array<FARPROC, 12> table{};
    table[0] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::QueryInterface);
    table[1] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::AddRef);
    table[2] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::Release);
    table[3] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::GetPrivateData);
    table[4] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::SetPrivateData);
    table[5] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::SetPrivateDataInterface);
    table[6] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::SetName);
    table[7] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::GetDevice);
    table[8] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::GetDesc);
    table[9] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::CpuStart);
    table[10] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::GpuStart);
    table[11] = std::bit_cast<FARPROC>(&ScarlettDescriptorHeap::GetSamplerBorderColorTableX);
    return table;
}();

} // namespace

const FARPROC* GetScarlettDescriptorHeapVTable() noexcept
{
    return kScarlettDescriptorHeapVTable.data();
}

} // namespace pc_compat::d3d12_internal
