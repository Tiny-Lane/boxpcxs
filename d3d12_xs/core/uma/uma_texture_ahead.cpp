#include "uma_texture_ahead.h"
#include "uma_budget_trim.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../srv_backing/srv_backing_xcrdapi_notify.h"
#include "../../uma_upload/uma_upload_detile.h"
#include "../../uma_upload/uma_upload_layout.h"
#include "../../uma_upload/uma_upload_memory.h"
#include "../../uma_upload/uma_upload_uploader.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

namespace {

constexpr UINT64 kDefaultStagingChunkBytes = 16ull * 1024ull * 1024ull;
constexpr size_t kMaxIdleStagingChunks = 6u;
constexpr UINT64 kStagingAlignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
constexpr UINT kMaxDedupSubresourcesPerTexture = 256u;

// Unique GUID for lifetime-tracking sidecar on ID3D12Resource (prevents pointer-reuse ABA).
constexpr GUID kUmaSubresourceDedupSidecarGuid = {
    0x6e4b8c31u, 0x91a4u, 0x4d7bu, {0x8fu, 0x2cu, 0x51u, 0x7eu, 0xa3u, 0x09u, 0xd4u, 0x18u}
};

std::atomic<UINT64> g_nextAsyncQueueSerial{1ull};

inline bool IsDynamicCpuTextureFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

inline bool IsSafeAsyncTextureDescForDedup(
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const pc_compat::ScarlettTextureLayout& layout) noexcept
{
    if (!IsSubresourceDedupEnvEnabled()) {
        return false;
    }
    if (layout.volume || layout.pattern3d != nullptr) {
        return false;
    }
    if ((nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
        nativeDesc.Dimension != scarlettDesc.Dimension) {
        return false;
    }
    if (nativeDesc.SampleDesc.Count > 1u || scarlettDesc.SampleDesc.Count > 1u) {
        return false;
    }
    constexpr UINT kNativeDisallowedFlags =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    constexpr UINT kScarlettDisallowedFlags =
        kNativeDisallowedFlags |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if ((static_cast<UINT>(nativeDesc.Flags) & kNativeDisallowedFlags) != 0u ||
        (static_cast<UINT>(scarlettDesc.Flags) & kScarlettDisallowedFlags) != 0u) {
        return false;
    }
    if (IsDynamicCpuTextureFormat(scarlettDesc.Format) ||
        IsDynamicCpuTextureFormat(nativeDesc.Format)) {
        return false;
    }
    const UINT nativeMips = static_cast<UINT>(nativeDesc.MipLevels);
    const UINT nativeSlices = static_cast<UINT>(nativeDesc.DepthOrArraySize);
    if (nativeMips == 0u || nativeSlices == 0u ||
        nativeSlices > kMaxDedupSubresourcesPerTexture / nativeMips) {
        return false;
    }
    return true;
}

inline UINT64 AlignUpU64(UINT64 value, UINT64 alignment) noexcept
{
    if (alignment == 0ull) {
        return value;
    }
    const UINT64 mask = alignment - 1ull;
    if (value > (std::numeric_limits<UINT64>::max)() - mask) {
        return (std::numeric_limits<UINT64>::max)();
    }
    return (value + mask) & ~mask;
}

inline void SubtractAtomicU64Saturating(std::atomic<UINT64>& target, UINT64 delta) noexcept
{
    if (delta == 0ull) {
        return;
    }
    UINT64 cur = target.load(std::memory_order_relaxed);
    while (cur > 0ull) {
        const UINT64 next = (cur > delta) ? (cur - delta) : 0ull;
        if (target.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

enum class AheadPreUploadEnvMode : uint8_t {
    DefaultAuto = 0u,
    ForceOff = 1u,
    ForceOn = 2u,
};

AheadPreUploadEnvMode QueryAheadPreUploadEnvMode() noexcept
{
    static const AheadPreUploadEnvMode kMode = []() noexcept -> AheadPreUploadEnvMode {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_AHEAD_PREUPLOAD",
            buf,
            static_cast<DWORD>(std::size(buf)));
        if (len == 1u && buf[0] == L'0') {
            return AheadPreUploadEnvMode::ForceOff;
        }
        if (len == 1u && buf[0] == L'1') {
            return AheadPreUploadEnvMode::ForceOn;
        }
        return AheadPreUploadEnvMode::DefaultAuto;
    }();
    return kMode;
}

bool IsUploadableCopyDestHeap(ID3D12Resource& destTexture) noexcept
{
    D3D12_HEAP_PROPERTIES heapProps{};
    if (FAILED(destTexture.GetHeapProperties(&heapProps, nullptr))) {
        return true;
    }
    return heapProps.Type != D3D12_HEAP_TYPE_UPLOAD &&
           heapProps.Type != D3D12_HEAP_TYPE_READBACK;
}

bool IsSameD3D12Device(ID3D12Device* a, ID3D12Device* b) noexcept
{
    if (!a || !b) {
        return false;
    }
    if (a == b) {
        return true;
    }
    Microsoft::WRL::ComPtr<IUnknown> ua;
    Microsoft::WRL::ComPtr<IUnknown> ub;
    if (FAILED(a->QueryInterface(IID_PPV_ARGS(ua.GetAddressOf()))) ||
        FAILED(b->QueryInterface(IID_PPV_ARGS(ub.GetAddressOf())))) {
        return false;
    }
    return ua.Get() == ub.Get();
}

struct CopySubresourceSpan {
    UINT subresource = 0u;
    UINT level = 0u;
    UINT slice = 0u;
    size_t umaOffsetBytes = 0u;
    size_t umaReadBytes = 0u;
};

// Strictly FULL 128-bit payload hash accumulator (NEVER sparse/sampled).
// Processes every single byte in [data, data + len) using 4 parallel 64-bit lanes.
struct FullDigest128State {
    static constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    static constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    static constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    static constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;

    uint64_t a0 = 0xCBF29CE484222325ull;
    uint64_t a1 = 0x9E3779B97F4A7C15ull;
    uint64_t a2 = 0xBF58476D1CE4E5B9ull;
    uint64_t a3 = 0x94D049BB133111EBull;
    UINT64 totalBytes = 0ull;
    uint64_t nonZeroOr = 0ull;

    void Init(UINT64 expectedTotalBytes) noexcept
    {
        totalBytes = 0ull;
        nonZeroOr = 0ull;
        a0 = 0xCBF29CE484222325ull ^ expectedTotalBytes;
        a1 = 0x9E3779B97F4A7C15ull ^ (expectedTotalBytes * kP0);
        a2 = 0xBF58476D1CE4E5B9ull ^ (expectedTotalBytes * kP1);
        a3 = 0x94D049BB133111EBull ^ (expectedTotalBytes * kP2);
    }

    void UpdateUnchecked(const std::byte* data, UINT64 len) noexcept
    {
        if (!data || len == 0ull) {
            return;
        }
        totalBytes += len;
        UINT64 offset = 0ull;
        while (offset + 32ull <= len) {
            uint64_t v0 = 0ull;
            uint64_t v1 = 0ull;
            uint64_t v2 = 0ull;
            uint64_t v3 = 0ull;
            std::memcpy(&v0, data + offset, sizeof(v0));
            std::memcpy(&v1, data + offset + 8ull, sizeof(v1));
            std::memcpy(&v2, data + offset + 16ull, sizeof(v2));
            std::memcpy(&v3, data + offset + 24ull, sizeof(v3));
            nonZeroOr |= (v0 | v1 | v2 | v3);
            a0 = std::rotl(a0 + v0 * kP0, 31) * kP1;
            a1 = std::rotl(a1 + v1 * kP1, 29) * kP2;
            a2 = std::rotl(a2 + v2 * kP2, 27) * kP3;
            a3 = std::rotl(a3 + v3 * kP3, 25) * kP0;
            offset += 32ull;
        }
        while (offset + 8ull <= len) {
            uint64_t v = 0ull;
            std::memcpy(&v, data + offset, sizeof(v));
            nonZeroOr |= v;
            a0 = std::rotl(a0 ^ (v * kP0), 27) * kP1;
            a1 = std::rotl(a1 + (v ^ kP2), 31) * kP3;
            offset += 8ull;
        }
        if (offset < len) {
            uint64_t tail = 0ull;
            const UINT64 rem = len - offset;
            std::memcpy(&tail, data + offset, static_cast<size_t>(rem));
            nonZeroOr |= tail;
            tail ^= (rem << 56u);
            a2 = std::rotl(a2 ^ (tail * kP1), 23) * kP2;
            a3 = std::rotl(a3 + tail, 25) * kP3;
        }
    }

    bool HasNonZero() const noexcept
    {
        return nonZeroOr != 0ull;
    }

    void Finalize(uint64_t& outLo, uint64_t& outHi) const noexcept
    {
        uint64_t h0 = a0 ^ std::rotl(a2, 35) ^ (totalBytes * kP0);
        uint64_t h1 = a1 ^ std::rotl(a3, 33) ^ (totalBytes * kP1);
        h0 ^= h0 >> 33u;
        h0 *= 0xFF51AFD7ED558CCDull;
        h0 ^= h0 >> 33u;
        h1 ^= h1 >> 30u;
        h1 *= 0xBF58476D1CE4E5B9ull;
        h1 ^= h1 >> 27u;
        outLo = h0 ^ (h1 >> 17u);
        outHi = h1 ^ (h0 << 13u);
    }
};

__declspec(noinline) bool UpdateFullDigestFromUmaGuarded(
    UINT64 cpuAddr,
    UINT64 byteCount,
    FullDigest128State& state) noexcept
{
    if (cpuAddr < 0x10000ull || byteCount == 0ull) {
        return false;
    }
    const UINT64 maxAddr = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (byteCount - 1ull > maxAddr - cpuAddr) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuAddr));
    __try {
        state.UpdateUnchecked(src, byteCount);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

inline bool ComputeSubresourceDigestGuarded(
    UINT64 cpuAddr,
    UINT64 byteCount,
    uint64_t& outLo,
    uint64_t& outHi,
    bool& outHasNonZero) noexcept
{
    outLo = 0ull;
    outHi = 0ull;
    outHasNonZero = false;
    FullDigest128State st{};
    st.Init(byteCount);
    if (!UpdateFullDigestFromUmaGuarded(cpuAddr, byteCount, st)) {
        return false;
    }
    st.Finalize(outLo, outHi);
    outHasNonZero = st.HasNonZero();
    return true;
}

enum class SubresourceQueueKind : uint8_t {
    None = 0u,
    AsyncDetile = 1u,
    AsyncCopy = 2u,
};

struct SubresourceMutationSnapshot {
    UINT64 xmemMapGen = 0ull;
    UINT64 dsEpoch = 0ull;
    UINT64 targetedInvGen = 0ull;
    UINT64 evictionEpoch = 0ull;
};

struct SubresourceQueueContext {
    SubresourceQueueKind targetKind = SubresourceQueueKind::None;
    UINT64 detileSerial = 0ull;
    pc_compat::Rdna2AsyncTextureUploader* detileUploader = nullptr;
    UINT64 copySerial = 0ull;
    UmaTextureAheadUploader* copyUploader = nullptr;
    UINT64 evictionEpoch = 0ull;
};

struct TextureDedupDescKey {
    D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    UINT64 width = 0ull;
    UINT height = 0u;
    UINT16 depthOrArray = 0u;
    UINT16 mipLevels = 0u;
    DXGI_FORMAT nativeFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT scarlettFormat = DXGI_FORMAT_UNKNOWN;
    XG_SWIZZLE_MODE swizzleMode = XG_SWIZZLE_MODE_LINEAR;
    UINT firstTailMip = 0u;
    UINT64 arrayStrideBytes = 0ull;

    bool operator==(const TextureDedupDescKey& o) const noexcept = default;
};

inline TextureDedupDescKey MakeTextureDedupDescKey(
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const pc_compat::ScarlettTextureLayout& layout) noexcept
{
    TextureDedupDescKey k{};
    k.dimension = nativeDesc.Dimension;
    k.width = nativeDesc.Width;
    k.height = nativeDesc.Height;
    k.depthOrArray = nativeDesc.DepthOrArraySize;
    k.mipLevels = nativeDesc.MipLevels;
    k.nativeFormat = nativeDesc.Format;
    k.scarlettFormat = scarlettDesc.Format;
    k.swizzleMode = layout.swizzleMode;
    k.firstTailMip = layout.firstTailMip;
    k.arrayStrideBytes = static_cast<UINT64>(layout.arrayStrideBytes);
    return k;
}

inline SubresourceMutationSnapshot CaptureSubresourceMutationSnapshot(
    ID3D12Resource* tex,
    UINT64 evictionEpoch) noexcept
{
    SubresourceMutationSnapshot snap{};
    auto& xcrd = pc_compat::srv_backing::XcrdapiDirtyRangeTracker::Instance();
    static_cast<void>(xcrd.DrainThrottled(false));
    snap.xmemMapGen = QueryXMemMappingGeneration();
    snap.dsEpoch = xcrd.CurrentEpoch();
    UINT64 ignoredPrio = 0ull;
    QueryTargetedDirtyState(tex, snap.targetedInvGen, ignoredPrio);
    snap.evictionEpoch = evictionEpoch;
    return snap;
}

inline bool IsSpanXcrdapiDirtySince(
    UINT64 origVa,
    UINT64 resolvedVa,
    UINT64 spanBytes,
    UINT64 sinceDsEpoch) noexcept
{
    if (spanBytes == 0ull) {
        return false;
    }
    auto& xcrd = pc_compat::srv_backing::XcrdapiDirtyRangeTracker::Instance();
    if (xcrd.CurrentEpoch() <= sinceDsEpoch) {
        return false;
    }
    if (origVa != 0ull && xcrd.WasRangeWrittenSince(origVa, spanBytes, sinceDsEpoch)) {
        return true;
    }
    if (resolvedVa != 0ull && resolvedVa != origVa &&
        xcrd.WasRangeWrittenSince(resolvedVa, spanBytes, sinceDsEpoch)) {
        return true;
    }
    if (origVa != 0ull) {
        const UINT64 aliasVa = pc_compat::TranslateScarlettUmaAlias(origVa);
        if (aliasVa != 0ull && aliasVa != origVa && aliasVa != resolvedVa &&
            xcrd.WasRangeWrittenSince(aliasVa, spanBytes, sinceDsEpoch)) {
            return true;
        }
    }
    return false;
}

struct DedupSubresourceCandidate {
    UINT subresource = 0u;
    UINT64 spanBytes = 0ull;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    bool hasDigest = false;
};

struct DedupSubresourceCommit {
    UINT subresource = 0u;
    UINT64 spanBytes = 0ull;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    bool validToCommit = false;
};

struct DedupUploadTicket {
    ID3D12Resource* tex = nullptr;
    UINT64 resourceSerial = 0ull;
    UINT64 startUploadSeq = 0ull;
    bool active = false;
    bool concurrentConflict = false;
    UINT64 crossWaitDetileSerial = 0ull;
    UINT64 crossWaitDetileFence = 0ull;
    UINT64 crossWaitCopySerial = 0ull;
    UINT64 crossWaitCopyFence = 0ull;
};

void EraseTrackedSubresourceDedupBySerial(ID3D12Resource* tex, UINT64 serial) noexcept;

// Attached via SetPrivateDataInterface to tracked ID3D12Resource instances so
// resource destruction erases the dedup entry before the pointer can be reused.
class SubresourceDedupSidecar final : public IUnknown {
public:
    SubresourceDedupSidecar(ID3D12Resource* tex, UINT64 serial) noexcept
        : texPtr_(tex), serial_(serial)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown)) {
            *ppvObject = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            delete this;
        }
        return rem;
    }

private:
    ~SubresourceDedupSidecar() noexcept
    {
        EraseTrackedSubresourceDedupBySerial(texPtr_, serial_);
    }

    ID3D12Resource* texPtr_ = nullptr;
    UINT64 serial_ = 0ull;
    std::atomic<ULONG> refs_{1u};
};

class UmaSubresourceDedupCache final {
public:
    static constexpr size_t kShards = 64u;
    static constexpr size_t kMaxEntriesPerShard = 1024u;
    static_assert((kShards & (kShards - 1u)) == 0u);

    static UmaSubresourceDedupCache& Instance() noexcept
    {
        static auto* s_inst = new UmaSubresourceDedupCache();
        return *s_inst;
    }

    bool BeginPlan(
        ID3D12Resource* tex,
        const TextureDedupDescKey& descKey,
        UINT totalNativeSubresources,
        std::span<const DedupSubresourceCandidate> candidates,
        const SubresourceMutationSnapshot& genBefore,
        const SubresourceQueueContext& queueCtx,
        DedupUploadTicket& outTicket,
        std::vector<uint8_t>& outSkipFlags,
        UINT64& outSkippedBytes,
        size_t& outSkippedCount) noexcept
    {
        outTicket = {};
        outSkippedBytes = 0ull;
        outSkippedCount = 0u;
        try {
            outSkipFlags.assign(candidates.size(), 0u);
        } catch (...) {
            return false;
        }
        if (!tex || totalNativeSubresources == 0u ||
            totalNativeSubresources > kMaxDedupSubresourcesPerTexture ||
            candidates.empty() || !IsSubresourceDedupEnvEnabled()) {
            return false;
        }
        if (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
                tex, 0ull, UINT64_MAX)) {
            Invalidate(tex);
            return false;
        }

        // Read live GPU fence progress BEFORE locking the shard mutex.
        ID3D12Fence* detFence =
            queueCtx.detileUploader ? queueCtx.detileUploader->GetFence() : nullptr;
        const UINT64 detCompleted = detFence
            ? detFence->GetCompletedValue()
            : (queueCtx.detileUploader ? queueCtx.detileUploader->GetCompletedFenceValue() : 0ull);
        ID3D12Fence* copyFence =
            queueCtx.copyUploader ? queueCtx.copyUploader->GetCopyFence() : nullptr;
        const UINT64 copyCompleted = copyFence
            ? copyFence->GetCompletedValue()
            : (queueCtx.copyUploader ? queueCtx.copyUploader->GetCompletedFenceValue() : 0ull);
        if ((detFence && detCompleted == UINT64_MAX) ||
            (copyFence && copyCompleted == UINT64_MAX)) {
            Invalidate(tex);
            return false;
        }

        if (!EnsureSidecarTracked(tex, descKey)) {
            return false;
        }

        plansEvaluated_.fetch_add(1ull, std::memory_order_relaxed);
        subresourcesChecked_.fetch_add(
            static_cast<UINT64>(candidates.size()), std::memory_order_relaxed);

        auto& shard = shards_[ShardIndex(tex)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.map.find(tex);
        if (it == shard.map.end() || !it->second.sidecarAttached) {
            return false;
        }
        TextureEntry& entry = it->second;
        if (!(entry.descKey == descKey)) {
            entry.descKey = descKey;
            entry.subresources.clear();
            entry.lastDetileSerial = 0ull;
            entry.lastDetileFence = 0ull;
            entry.lastCopySerial = 0ull;
            entry.lastCopyFence = 0ull;
        }
        entry.activeUploads += 1u;
        entry.uploadSeq += 1ull;
        entry.lastAccessSeq = nextAccess_.fetch_add(1ull, std::memory_order_relaxed);

        outTicket.tex = tex;
        outTicket.resourceSerial = entry.resourceSerial;
        outTicket.startUploadSeq = entry.uploadSeq;
        outTicket.active = true;
        outTicket.concurrentConflict = (entry.activeUploads > 1u);
        outTicket.crossWaitDetileSerial = entry.lastDetileSerial;
        outTicket.crossWaitDetileFence = entry.lastDetileFence;
        outTicket.crossWaitCopySerial = entry.lastCopySerial;
        outTicket.crossWaitCopyFence = entry.lastCopyFence;

        if (outTicket.concurrentConflict || entry.subresources.empty()) {
            return true;
        }

        for (size_t i = 0u; i < candidates.size(); ++i) {
            const auto& c = candidates[i];
            if (!c.hasDigest || c.spanBytes == 0ull ||
                c.subresource >= entry.subresources.size()) {
                continue;
            }
            SubresourceRecord& rec = entry.subresources[c.subresource];
            if (!rec.valid ||
                rec.spanBytes != c.spanBytes ||
                rec.digestLo != c.digestLo ||
                rec.digestHi != c.digestHi ||
                rec.targetedInvGen != genBefore.targetedInvGen ||
                rec.evictionEpoch != queueCtx.evictionEpoch) {
                continue;
            }
            if (!IsRecordQueueVisibleLocked(
                    rec, queueCtx, detFence, detCompleted, copyFence, copyCompleted, outTicket)) {
                continue;
            }
            outSkipFlags[i] = 1u;
            outSkippedBytes += c.spanBytes;
            ++outSkippedCount;
        }
        return true;
    }

    bool VerifyTicketClean(const DedupUploadTicket& ticket) const noexcept
    {
        if (!ticket.active || !ticket.tex || ticket.concurrentConflict) {
            return false;
        }
        const auto& shard = shards_[ShardIndex(ticket.tex)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.map.find(ticket.tex);
        return it != shard.map.end() &&
               it->second.sidecarAttached &&
               it->second.resourceSerial == ticket.resourceSerial &&
               it->second.uploadSeq == ticket.startUploadSeq;
    }

    void CommitUploaded(
        const DedupUploadTicket& ticket,
        SubresourceQueueKind queueKind,
        UINT64 uploaderSerial,
        ID3D12Fence* fenceIdentity,
        UINT64 fenceValue,
        const SubresourceMutationSnapshot& gen,
        UINT totalNativeSubresources,
        std::span<const DedupSubresourceCommit> commits) noexcept
    {
        if (!ticket.active || !ticket.tex) {
            return;
        }
        auto& shard = shards_[ShardIndex(ticket.tex)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.map.find(ticket.tex);
        if (it == shard.map.end() ||
            !it->second.sidecarAttached ||
            it->second.resourceSerial != ticket.resourceSerial) {
            return;
        }
        TextureEntry& entry = it->second;
        if (fenceValue != 0ull && uploaderSerial != 0ull) {
            if (queueKind == SubresourceQueueKind::AsyncDetile) {
                if (entry.lastDetileSerial != uploaderSerial || fenceValue > entry.lastDetileFence) {
                    entry.lastDetileSerial = uploaderSerial;
                    entry.lastDetileFence = fenceValue;
                }
            } else if (queueKind == SubresourceQueueKind::AsyncCopy) {
                if (entry.lastCopySerial != uploaderSerial || fenceValue > entry.lastCopyFence) {
                    entry.lastCopySerial = uploaderSerial;
                    entry.lastCopyFence = fenceValue;
                }
            }
        }

        const bool canCommit =
            !ticket.concurrentConflict &&
            entry.uploadSeq == ticket.startUploadSeq &&
            fenceValue != 0ull &&
            uploaderSerial != 0ull &&
            totalNativeSubresources > 0u &&
            totalNativeSubresources <= kMaxDedupSubresourcesPerTexture;
        if (canCommit && entry.subresources.size() < totalNativeSubresources) {
            try {
                entry.subresources.resize(totalNativeSubresources);
            } catch (...) {
                return;
            }
        }
        for (const auto& c : commits) {
            if (c.subresource >= entry.subresources.size()) {
                continue;
            }
            auto& rec = entry.subresources[c.subresource];
            if (canCommit && c.validToCommit && c.spanBytes > 0ull) {
                rec.spanBytes = c.spanBytes;
                rec.digestLo = c.digestLo;
                rec.digestHi = c.digestHi;
                rec.xmemMapGen = gen.xmemMapGen;
                rec.dsEpoch = gen.dsEpoch;
                rec.targetedInvGen = gen.targetedInvGen;
                rec.evictionEpoch = gen.evictionEpoch;
                rec.uploaderSerial = uploaderSerial;
                rec.fenceValue = fenceValue;
                rec.fenceIdentity = fenceIdentity;
                rec.queueKind = queueKind;
                rec.valid = true;
                rec.completedVerified = false;
            } else {
                rec.valid = false;
                rec.completedVerified = false;
            }
        }
    }

    void RecordPartialFenceAndInvalidate(
        const DedupUploadTicket& ticket,
        SubresourceQueueKind queueKind,
        UINT64 uploaderSerial,
        UINT64 fenceValue) noexcept
    {
        if (!ticket.active || !ticket.tex) {
            return;
        }
        auto& shard = shards_[ShardIndex(ticket.tex)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.map.find(ticket.tex);
        if (it == shard.map.end() || it->second.resourceSerial != ticket.resourceSerial) {
            return;
        }
        TextureEntry& entry = it->second;
        if (fenceValue != 0ull && uploaderSerial != 0ull) {
            if (queueKind == SubresourceQueueKind::AsyncDetile) {
                entry.lastDetileSerial = uploaderSerial;
                entry.lastDetileFence = fenceValue;
            } else if (queueKind == SubresourceQueueKind::AsyncCopy) {
                entry.lastCopySerial = uploaderSerial;
                entry.lastCopyFence = fenceValue;
            }
        }
        for (auto& rec : entry.subresources) {
            rec.valid = false;
            rec.completedVerified = false;
        }
        entry.uploadSeq += 1ull;
    }

    void ReleaseUploadTicket(DedupUploadTicket& ticket) noexcept
    {
        if (!ticket.active || !ticket.tex) {
            ticket.active = false;
            return;
        }
        auto& shard = shards_[ShardIndex(ticket.tex)];
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            const auto it = shard.map.find(ticket.tex);
            if (it != shard.map.end() &&
                it->second.resourceSerial == ticket.resourceSerial &&
                it->second.activeUploads > 0u) {
                it->second.activeUploads -= 1u;
            }
        }
        ticket.active = false;
    }

    void Invalidate(ID3D12Resource* tex) noexcept
    {
        if (!tex) {
            return;
        }
        auto& shard = shards_[ShardIndex(tex)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.map.find(tex);
        if (it != shard.map.end()) {
            for (auto& rec : it->second.subresources) {
                rec.valid = false;
                rec.completedVerified = false;
            }
            it->second.uploadSeq += 1ull;
            invalidations_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    void InvalidateBatch(std::span<ID3D12Resource* const> textures) noexcept
    {
        for (ID3D12Resource* tex : textures) {
            Invalidate(tex);
        }
    }

    void EraseIfSerialMatches(ID3D12Resource* tex, UINT64 serial) noexcept
    {
        if (!tex || serial == 0ull) {
            return;
        }
        auto& shard = shards_[ShardIndex(tex)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.map.find(tex);
        if (it != shard.map.end() && it->second.resourceSerial == serial) {
            shard.map.erase(it);
            SubtractAtomicU64Saturating(trackedTextures_, 1ull);
        }
    }

    void ClearAll() noexcept
    {
        for (auto& shard : shards_) {
            std::lock_guard<std::mutex> lock(shard.mutex);
            const size_t n = shard.map.size();
            shard.map.clear();
            if (n > 0u) {
                SubtractAtomicU64Saturating(trackedTextures_, static_cast<UINT64>(n));
            }
        }
    }

    void NoteSkipped(UINT64 skippedSubs, UINT64 skippedBytes, bool wholeTexture) noexcept
    {
        subresourcesSkipped_.fetch_add(skippedSubs, std::memory_order_relaxed);
        bytesSkipped_.fetch_add(skippedBytes, std::memory_order_relaxed);
        if (wholeTexture) {
            wholeTexturesSkipped_.fetch_add(1ull, std::memory_order_relaxed);
        } else if (skippedSubs > 0ull) {
            partialTexturesTrimmed_.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    void NoteUploaded(UINT64 uploadedSubs) noexcept
    {
        subresourcesUploaded_.fetch_add(uploadedSubs, std::memory_order_relaxed);
    }

    void NoteCrossQueueWait() noexcept
    {
        queueWaitCrossLinks_.fetch_add(1ull, std::memory_order_relaxed);
    }

    void NoteGuardAbort() noexcept
    {
        guardAbortsMidFlight_.fetch_add(1ull, std::memory_order_relaxed);
    }

    SubresourceDedupStats SnapshotStats() const noexcept
    {
        SubresourceDedupStats s{};
        s.plansEvaluated = plansEvaluated_.load(std::memory_order_relaxed);
        s.subresourcesChecked = subresourcesChecked_.load(std::memory_order_relaxed);
        s.subresourcesSkipped = subresourcesSkipped_.load(std::memory_order_relaxed);
        s.subresourcesUploaded = subresourcesUploaded_.load(std::memory_order_relaxed);
        s.bytesSkipped = bytesSkipped_.load(std::memory_order_relaxed);
        s.wholeTexturesSkipped = wholeTexturesSkipped_.load(std::memory_order_relaxed);
        s.partialTexturesTrimmed = partialTexturesTrimmed_.load(std::memory_order_relaxed);
        s.queueWaitCrossLinks = queueWaitCrossLinks_.load(std::memory_order_relaxed);
        s.guardAbortsMidFlight = guardAbortsMidFlight_.load(std::memory_order_relaxed);
        s.invalidations = invalidations_.load(std::memory_order_relaxed);
        s.trackedTextures = trackedTextures_.load(std::memory_order_relaxed);
        return s;
    }

private:
    struct SubresourceRecord {
        UINT64 spanBytes = 0ull;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        UINT64 xmemMapGen = 0ull;
        UINT64 dsEpoch = 0ull;
        UINT64 targetedInvGen = 0ull;
        UINT64 evictionEpoch = 0ull;
        UINT64 uploaderSerial = 0ull;
        UINT64 fenceValue = 0ull;
        ID3D12Fence* fenceIdentity = nullptr;
        SubresourceQueueKind queueKind = SubresourceQueueKind::None;
        bool valid = false;
        bool completedVerified = false;
    };

    struct TextureEntry {
        UINT64 resourceSerial = 0ull;
        bool sidecarAttached = false;
        TextureDedupDescKey descKey{};
        UINT64 uploadSeq = 0ull;
        UINT32 activeUploads = 0u;
        UINT64 lastAccessSeq = 0ull;
        UINT64 lastDetileSerial = 0ull;
        UINT64 lastDetileFence = 0ull;
        UINT64 lastCopySerial = 0ull;
        UINT64 lastCopyFence = 0ull;
        std::vector<SubresourceRecord> subresources;
    };

    struct Shard {
        mutable std::mutex mutex;
        std::unordered_map<ID3D12Resource*, TextureEntry> map;
        uint64_t cacheLinePad[4]{};
    };

    UmaSubresourceDedupCache() noexcept = default;

    static size_t ShardIndex(ID3D12Resource* tex) noexcept
    {
        return static_cast<size_t>(SplitMix64(reinterpret_cast<uintptr_t>(tex)) & (kShards - 1u));
    }

    bool EnsureSidecarTracked(ID3D12Resource* tex, const TextureDedupDescKey& descKey) noexcept
    {
        UINT64 needAttachSerial = 0ull;
        auto& shard = shards_[ShardIndex(tex)];
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            const auto it = shard.map.find(tex);
            if (it != shard.map.end()) {
                return it->second.sidecarAttached;
            }
            if (shard.map.size() >= kMaxEntriesPerShard) {
                auto victim = shard.map.end();
                UINT64 oldestAccess = UINT64_MAX;
                for (auto cand = shard.map.begin(); cand != shard.map.end(); ++cand) {
                    if (cand->second.activeUploads == 0u && cand->second.sidecarAttached &&
                        cand->second.lastAccessSeq < oldestAccess) {
                        oldestAccess = cand->second.lastAccessSeq;
                        victim = cand;
                    }
                }
                if (victim == shard.map.end()) {
                    return false;
                }
                shard.map.erase(victim);
                SubtractAtomicU64Saturating(trackedTextures_, 1ull);
            }
            needAttachSerial = nextSerial_.fetch_add(1ull, std::memory_order_relaxed);
            try {
                TextureEntry fresh{};
                fresh.resourceSerial = needAttachSerial;
                fresh.sidecarAttached = false;
                fresh.descKey = descKey;
                fresh.lastAccessSeq = nextAccess_.fetch_add(1ull, std::memory_order_relaxed);
                shard.map.emplace(tex, std::move(fresh));
                trackedTextures_.fetch_add(1ull, std::memory_order_relaxed);
            } catch (...) {
                return false;
            }
        }

        // Attach lifetime sidecar OUTSIDE shard mutex.
        SubresourceDedupSidecar* sidecar = new (std::nothrow) SubresourceDedupSidecar(tex, needAttachSerial);
        HRESULT privHr = E_OUTOFMEMORY;
        if (sidecar) {
            privHr = tex->SetPrivateDataInterface(kUmaSubresourceDedupSidecarGuid, sidecar);
            sidecar->Release();
        }

        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.map.find(tex);
        if (it == shard.map.end() || it->second.resourceSerial != needAttachSerial) {
            return false;
        }
        if (FAILED(privHr)) {
            shard.map.erase(it);
            SubtractAtomicU64Saturating(trackedTextures_, 1ull);
            return false;
        }
        it->second.sidecarAttached = true;
        return true;
    }

    static bool IsRecordQueueVisibleLocked(
        SubresourceRecord& rec,
        const SubresourceQueueContext& queueCtx,
        ID3D12Fence* detFence,
        UINT64 detCompleted,
        ID3D12Fence* copyFence,
        UINT64 copyCompleted,
        DedupUploadTicket& ioTicket) noexcept
    {
        if (rec.fenceValue == 0ull) {
            return false;
        }
        if (rec.completedVerified) {
            return true;
        }
        if (rec.queueKind == SubresourceQueueKind::AsyncDetile) {
            if (queueCtx.detileUploader != nullptr &&
                queueCtx.detileSerial != 0ull &&
                rec.uploaderSerial == queueCtx.detileSerial &&
                (rec.fenceIdentity == nullptr || rec.fenceIdentity == detFence)) {
                if (detCompleted >= rec.fenceValue) {
                    rec.completedVerified = true;
                    return true;
                }
                if (queueCtx.targetKind == SubresourceQueueKind::AsyncDetile) {
                    return true;
                }
                if (queueCtx.targetKind == SubresourceQueueKind::AsyncCopy) {
                    if (ioTicket.crossWaitDetileSerial != rec.uploaderSerial ||
                        rec.fenceValue > ioTicket.crossWaitDetileFence) {
                        ioTicket.crossWaitDetileSerial = rec.uploaderSerial;
                        ioTicket.crossWaitDetileFence = rec.fenceValue;
                    }
                    return true;
                }
            }
            return false;
        }
        if (rec.queueKind == SubresourceQueueKind::AsyncCopy) {
            if (queueCtx.copyUploader != nullptr &&
                queueCtx.copySerial != 0ull &&
                rec.uploaderSerial == queueCtx.copySerial &&
                (rec.fenceIdentity == nullptr || rec.fenceIdentity == copyFence)) {
                if (copyCompleted >= rec.fenceValue) {
                    rec.completedVerified = true;
                    return true;
                }
                if (queueCtx.targetKind == SubresourceQueueKind::AsyncCopy) {
                    return true;
                }
                if (queueCtx.targetKind == SubresourceQueueKind::AsyncDetile) {
                    if (ioTicket.crossWaitCopySerial != rec.uploaderSerial ||
                        rec.fenceValue > ioTicket.crossWaitCopyFence) {
                        ioTicket.crossWaitCopySerial = rec.uploaderSerial;
                        ioTicket.crossWaitCopyFence = rec.fenceValue;
                    }
                    return true;
                }
            }
            return false;
        }
        return false;
    }

    std::array<Shard, kShards> shards_{};
    std::atomic<UINT64> nextSerial_{1ull};
    std::atomic<UINT64> nextAccess_{1ull};
    std::atomic<UINT64> plansEvaluated_{0ull};
    std::atomic<UINT64> subresourcesChecked_{0ull};
    std::atomic<UINT64> subresourcesSkipped_{0ull};
    std::atomic<UINT64> subresourcesUploaded_{0ull};
    std::atomic<UINT64> bytesSkipped_{0ull};
    std::atomic<UINT64> wholeTexturesSkipped_{0ull};
    std::atomic<UINT64> partialTexturesTrimmed_{0ull};
    std::atomic<UINT64> queueWaitCrossLinks_{0ull};
    std::atomic<UINT64> guardAbortsMidFlight_{0ull};
    std::atomic<UINT64> invalidations_{0ull};
    std::atomic<UINT64> trackedTextures_{0ull};
};

void EraseTrackedSubresourceDedupBySerial(ID3D12Resource* tex, UINT64 serial) noexcept
{
    UmaSubresourceDedupCache::Instance().EraseIfSerialMatches(tex, serial);
}

class ScopedDedupTicket final {
public:
    explicit ScopedDedupTicket(DedupUploadTicket& ticket) noexcept : ticket_(&ticket) {}
    ~ScopedDedupTicket() noexcept
    {
        if (ticket_ && ticket_->active) {
            UmaSubresourceDedupCache::Instance().ReleaseUploadTicket(*ticket_);
        }
    }
    ScopedDedupTicket(const ScopedDedupTicket&) = delete;
    ScopedDedupTicket& operator=(const ScopedDedupTicket&) = delete;

private:
    DedupUploadTicket* ticket_ = nullptr;
};

inline size_t BgHashShardIndex(ID3D12Resource* tex) noexcept
{
    return static_cast<size_t>(SplitMix64(reinterpret_cast<uintptr_t>(tex)) &
                               (UmaTextureBackgroundHasher::kShards - 1u));
}

inline size_t BgHashAtomicSlotIndex(ID3D12Resource* tex) noexcept
{
    return static_cast<size_t>(SplitMix64(reinterpret_cast<uintptr_t>(tex)) &
                               (UmaTextureBackgroundHasher::kAtomicCacheSlots - 1u));
}

inline UINT64 PackBgHashStateGen(BackgroundTexHashState st, bool hasCommitted, UINT64 gen) noexcept
{
    const UINT64 flags = (static_cast<UINT64>(st) & 0x7ull) | (hasCommitted ? 0x8ull : 0ull);
    return (gen << 4u) | flags;
}

inline void UnpackBgHashStateGen(
    UINT64 packed,
    BackgroundTexHashState& outSt,
    bool& outHasCommitted,
    UINT64& outGen) noexcept
{
    outSt = static_cast<BackgroundTexHashState>(packed & 0x7ull);
    outHasCommitted = ((packed & 0x8ull) != 0ull);
    outGen = packed >> 4u;
}

class LoadUnpacedController final {
public:
    static constexpr UINT32 kSteadyMultiplierPermille = 1000u;
    static constexpr UINT32 kMaxUnpacedMultiplierPermille = 4000u;
    static constexpr UINT64 kSteady3dDrawThreshold = 64ull;
    static constexpr UINT32 kMinSteady3dFrames = 15u;
    static constexpr UINT64 kWindowMs = 500ull;
    static constexpr UINT64 kHighDStorageBytesPerWindow = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kHighDStorageRangesPerWindow = 24ull;
    static constexpr UINT64 kUnpacedHoldMs = 1500ull;
    static constexpr UINT64 kRampDownMs = 2000ull;

    static LoadUnpacedController& Instance() noexcept
    {
        static auto* s_ctrl = new LoadUnpacedController();
        return *s_ctrl;
    }

    LoadUnpacedState Evaluate(const ActivePassSharedState* shared, bool isWarmupFrame) noexcept
    {
        LoadUnpacedState out{};
        out.budgetMultiplierPermille = kSteadyMultiplierPermille;
        if (!IsLoadUnpacedEnvEnabled()) {
            return out;
        }

        const UINT64 nowMs = ::GetTickCount64();

        // Sample DirectStorage (XCRDAPI) streaming burst activity on a sliding 500 ms window.
        auto& xcrd = pc_compat::srv_backing::XcrdapiDirtyRangeTracker::Instance();
        static_cast<void>(xcrd.DrainThrottled(false));
        const auto dsStats = xcrd.SnapshotStats();

        UINT64 recentDsBytes = recentDsBytes_.load(std::memory_order_relaxed);
        UINT64 recentDsRanges = recentDsRanges_.load(std::memory_order_relaxed);
        UINT64 prevSampleMs = windowStartMs_.load(std::memory_order_relaxed);
        if (prevSampleMs == 0ull || nowMs >= prevSampleMs + kWindowMs) {
            if (windowStartMs_.compare_exchange_strong(
                    prevSampleMs,
                    nowMs,
                    std::memory_order_acq_rel,
                    std::memory_order_relaxed)) {
                const UINT64 prevBytes = windowBaseDsBytes_.exchange(
                    dsStats.drainedBytes, std::memory_order_relaxed);
                const UINT64 prevRanges = windowBaseDsRanges_.exchange(
                    dsStats.drainedRanges, std::memory_order_relaxed);
                recentDsBytes = (dsStats.drainedBytes >= prevBytes)
                    ? (dsStats.drainedBytes - prevBytes)
                    : 0ull;
                recentDsRanges = (dsStats.drainedRanges >= prevRanges)
                    ? (dsStats.drainedRanges - prevRanges)
                    : 0ull;
                recentDsBytes_.store(recentDsBytes, std::memory_order_relaxed);
                recentDsRanges_.store(recentDsRanges, std::memory_order_relaxed);
            }
        }

        UINT64 cur3dDraws = last3dDraws_.load(std::memory_order_relaxed);
        bool scene3dActive = lastScene3dActive_.load(std::memory_order_relaxed);
        bool earlyScene3d = false;
        if (shared) {
            scene3dActive = shared->IsScene3DActive();
            cur3dDraws = shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed);
            const uint32_t presented3d = shared->scene3dFramesPresented.load(std::memory_order_relaxed);
            earlyScene3d = (presented3d < kMinSteady3dFrames);
            last3dDraws_.store(cur3dDraws, std::memory_order_relaxed);
            lastScene3dActive_.store(scene3dActive, std::memory_order_relaxed);
        }

        const bool highDirectStorage =
            (recentDsBytes >= kHighDStorageBytesPerWindow) ||
            (recentDsRanges >= kHighDStorageRangesPerWindow);
        const bool low3dOrLoading =
            isWarmupFrame ||
            earlyScene3d ||
            !scene3dActive ||
            (cur3dDraws < kSteady3dDrawThreshold);

        const bool triggerNow = highDirectStorage || low3dOrLoading;
        if (triggerNow) {
            AtomicMaxU64Release(lastTriggerMs_, nowMs);
        }
        const UINT64 lastTrig = lastTriggerMs_.load(std::memory_order_acquire);

        // Never lift upload pacing when local VRAM is already under pressure.
        bool vramPressure = false;
        if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            vramPressure = budget->IsL1UnderPressure();
        }

        out.recentDStorageBytes = recentDsBytes;
        out.recentDStorageRanges = recentDsRanges;
        out.recent3dDraws = cur3dDraws;
        if (vramPressure || lastTrig == 0ull || nowMs < lastTrig) {
            out.unpacedActive = false;
            out.budgetMultiplierPermille = kSteadyMultiplierPermille;
            return out;
        }

        const UINT64 elapsedSinceTrig = nowMs - lastTrig;
        if (elapsedSinceTrig <= kUnpacedHoldMs) {
            out.unpacedActive = true;
            out.budgetMultiplierPermille = kMaxUnpacedMultiplierPermille;
            return out;
        }
        if (elapsedSinceTrig < kUnpacedHoldMs + kRampDownMs) {
            // Smooth linear ramp from 4.0x down to 1.0x as steady-state 3D settles.
            const UINT64 rampElapsed = elapsedSinceTrig - kUnpacedHoldMs;
            const UINT64 remain = kRampDownMs - rampElapsed;
            const UINT64 extra =
                (static_cast<UINT64>(kMaxUnpacedMultiplierPermille - kSteadyMultiplierPermille) * remain) /
                kRampDownMs;
            out.unpacedActive = false;
            out.budgetMultiplierPermille =
                kSteadyMultiplierPermille + static_cast<UINT32>(extra);
            return out;
        }

        out.unpacedActive = false;
        out.budgetMultiplierPermille = kSteadyMultiplierPermille;
        return out;
    }

private:
    LoadUnpacedController() noexcept = default;

    std::atomic<UINT64> windowStartMs_{0ull};
    std::atomic<UINT64> windowBaseDsBytes_{0ull};
    std::atomic<UINT64> windowBaseDsRanges_{0ull};
    std::atomic<UINT64> recentDsBytes_{0ull};
    std::atomic<UINT64> recentDsRanges_{0ull};
    std::atomic<UINT64> last3dDraws_{0ull};
    std::atomic<bool> lastScene3dActive_{false};
    std::atomic<UINT64> lastTriggerMs_{0ull};
};

} // namespace

bool ResolveReadableUmaMipRange(UINT64 titleAddr, SIZE_T bytes, UINT64& outCpuAddr) noexcept
{
    outCpuAddr = 0ull;
    if (titleAddr < 0x10000ull || bytes == 0u ||
        titleAddr > (std::numeric_limits<UINT64>::max)() - static_cast<UINT64>(bytes)) {
        return false;
    }
    uint64_t cpuVa = 0ull;
    if (pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
            titleAddr, static_cast<size_t>(bytes), &cpuVa) &&
        cpuVa >= 0x10000ull) {
        outCpuAddr = cpuVa;
        return true;
    }
    const UINT64 aliasAddr = pc_compat::TranslateScarlettUmaAlias(titleAddr);
    if (aliasAddr != titleAddr &&
        aliasAddr >= 0x10000ull &&
        pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
            aliasAddr, static_cast<size_t>(bytes), &cpuVa) &&
        cpuVa == aliasAddr) {
        outCpuAddr = cpuVa;
        return true;
    }
    return false;
}

bool ProbeUmaMipAcrossAllSlices(
    const pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry& umaSource,
    const pc_compat::ScarlettTextureLayout& texLayout,
    UINT level,
    bool isLargeMip0,
    bool allowZeroTail,
    bool requireExistingSyntheticBase,
    UINT64& ioSyntheticBase,
    UINT64& outAllSlicesBytes,
    bool& outHasNonZero,
    bool& outSawZeroTailRejection) noexcept
{
    outAllSlicesBytes = 0ull;
    outHasNonZero = false;
    const UINT slices = texLayout.volume ? 1u : texLayout.slices;
    if (level >= texLayout.mipLevels || slices == 0u) {
        return false;
    }
    const UINT64 mOff = static_cast<UINT64>(texLayout.mips[level].offsetBytes);
    const UINT64 sliceBytes = ComputeUmaMipSliceReadBytes(texLayout, level);
    const UINT64 totalBytes = ComputeUmaMipAllSlicesBytes(texLayout, level);
    if (sliceBytes == 0ull || totalBytes == 0ull || totalBytes > pc_compat::kMaxSingleUploadBytes) {
        return false;
    }
    const UINT64 arrayStride = static_cast<UINT64>(texLayout.arrayStrideBytes);
    if (slices > 1u && arrayStride == 0ull) {
        return false;
    }
    UINT64 syntheticBase = ioSyntheticBase;
    bool anyNonZero = false;
    for (UINT s = 0u; s < slices; ++s) {
        if (s > 0u && arrayStride > (std::numeric_limits<UINT64>::max)() / static_cast<UINT64>(s)) {
            return false;
        }
        const UINT64 sliceBaseOff = static_cast<UINT64>(s) * arrayStride;
        if (mOff > umaSource.backingBytes || sliceBaseOff > umaSource.backingBytes - mOff) {
            return false;
        }
        const UINT64 fullOff = sliceBaseOff + mOff;
        if (sliceBytes > umaSource.backingBytes - fullOff) {
            return false;
        }
        const UINT64 sliceTitleAddr = umaSource.baseAddress + fullOff;
        UINT64 sliceCpuAddr = 0ull;
        if (!ResolveReadableUmaMipRange(sliceTitleAddr, static_cast<SIZE_T>(sliceBytes), sliceCpuAddr)) {
            return false;
        }
        if (s == 0u && !requireExistingSyntheticBase) {
            if (sliceCpuAddr < fullOff || sliceCpuAddr - fullOff < 0x10000ull) {
                return false;
            }
            syntheticBase = sliceCpuAddr - fullOff;
        } else if (sliceCpuAddr != syntheticBase + fullOff) {
            uint64_t directCpuVa = 0ull;
            if (!pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
                    syntheticBase + fullOff, static_cast<size_t>(sliceBytes), &directCpuVa) ||
                directCpuVa != syntheticBase + fullOff) {
                return false;
            }
            sliceCpuAddr = directCpuVa;
        }
        if (!anyNonZero) {
            bool sliceReady = false;
            const bool pagesValid =
                (sliceCpuAddr == sliceTitleAddr) || (s > 0u) || requireExistingSyntheticBase;
            if (isLargeMip0) {
                if (!ValidateUmaMipDataReady(
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(sliceCpuAddr)),
                        static_cast<SIZE_T>(sliceBytes), true, allowZeroTail, sliceReady,
                        /*pagesAlreadyValidated=*/pagesValid)) {
                    return false;
                }
                if (!sliceReady && !allowZeroTail) {
                    bool probeBodyNz = false;
                    const SIZE_T headBytes =
                        (std::min)(static_cast<SIZE_T>(4096u), static_cast<SIZE_T>(sliceBytes));
                    if (HasAnyNonZeroU64(
                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(sliceCpuAddr)),
                            headBytes, probeBodyNz) &&
                        probeBodyNz) {
                        outSawZeroTailRejection = true;
                    }
                }
            } else {
                if (!HasAnyNonZeroU64(
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(sliceCpuAddr)),
                        static_cast<SIZE_T>(sliceBytes), sliceReady)) {
                    return false;
                }
            }
            if (sliceReady) {
                anyNonZero = true;
            }
        }
    }
    ioSyntheticBase = syntheticBase;
    outAllSlicesBytes = totalBytes;
    outHasNonZero = anyNonZero;
    return true;
}

bool IsAsyncDetileEnvEnabled() noexcept
{
    static const bool kEnabled = []() noexcept -> bool {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_ASYNC_DETILE",
            buf,
            static_cast<DWORD>(std::size(buf)));
        if (len == 1u && buf[0] == L'0') {
            return false;
        }
        return true;
    }();
    return kEnabled;
}

UINT64 DefaultAsyncDetileMinBytes() noexcept
{
    static const UINT64 kMinBytes = []() noexcept -> UINT64 {
        constexpr UINT64 kDefault = 16ull * 1024ull;
        const UINT64 floorBytes = pc_compat::Rdna2DetileCs::DefaultMinGpuDetileBytes();
        wchar_t buf[32]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_ASYNC_DETILE_MIN_BYTES",
            buf,
            static_cast<DWORD>(std::size(buf)));
        if (len > 0u && len < std::size(buf)) {
            wchar_t* end = nullptr;
            const unsigned long long parsed = std::wcstoull(buf, &end, 10);
            if (end && end != buf && *end == L'\0') {
                return (std::max)(floorBytes, static_cast<UINT64>(parsed));
            }
        }
        return (std::max)(floorBytes, kDefault);
    }();
    return kMinBytes;
}

bool IsAheadPreUploadEnvEnabled() noexcept
{
    return QueryAheadPreUploadEnvMode() != AheadPreUploadEnvMode::ForceOff;
}

bool IsTextureHashBehindEnvEnabled() noexcept
{
    static const bool kEnabled = []() noexcept -> bool {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_TEXTURE_HASH_BEHIND",
            buf,
            static_cast<DWORD>(std::size(buf)));
        if (len == 1u && buf[0] == L'0') {
            return false;
        }
        return true;
    }();
    return kEnabled;
}

bool IsSubresourceDedupEnvEnabled() noexcept
{
    const auto queryNow = []() noexcept -> bool {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_TEXTURE_SUBRESOURCE_DEDUP",
            buf,
            static_cast<DWORD>(std::size(buf)));
        if (len == 1u && buf[0] == L'0') {
            return false;
        }
        return true;
    };
    if (ShouldBypassEnvVarCache()) {
        return queryNow();
    }
    static const bool kEnabled = queryNow();
    return kEnabled;
}

bool IsLoadUnpacedEnvEnabled() noexcept
{
    static const bool kEnabled = []() noexcept -> bool {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_LOAD_UNPACED",
            buf,
            static_cast<DWORD>(std::size(buf)));
        if (len == 1u && buf[0] == L'0') {
            return false;
        }
        return true;
    }();
    return kEnabled;
}

SubresourceDedupStats SnapshotSubresourceDedupStats() noexcept
{
    return UmaSubresourceDedupCache::Instance().SnapshotStats();
}

void InvalidateSubresourceDedupTexture(ID3D12Resource* tex) noexcept
{
    UmaSubresourceDedupCache::Instance().Invalidate(tex);
}

void InvalidateSubresourceDedupBatch(std::span<ID3D12Resource* const> textures) noexcept
{
    UmaSubresourceDedupCache::Instance().InvalidateBatch(textures);
}

LoadUnpacedState QueryLoadUnpacedState(
    const ActivePassSharedState* shared,
    bool isWarmupFrame) noexcept
{
    return LoadUnpacedController::Instance().Evaluate(shared, isWarmupFrame);
}

// ---------------------------------------------------------------------------
// UmaTextureBackgroundHasher implementation (TEXTURE_HASH_BEHIND)
// ---------------------------------------------------------------------------

UmaTextureBackgroundHasher& UmaTextureBackgroundHasher::Instance() noexcept
{
    static auto* s_inst = new UmaTextureBackgroundHasher();
    return *s_inst;
}

UmaTextureBackgroundHasher::~UmaTextureBackgroundHasher() noexcept
{
    Shutdown();
}

void UmaTextureBackgroundHasher::PublishAtomicSlot(
    ID3D12Resource* tex,
    const HashEntry& entry) noexcept
{
    if (!tex) {
        return;
    }
    auto& slot = atomicCache_[BgHashAtomicSlotIndex(tex)];
    const UINT64 s = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store((s | 1ull), std::memory_order_release);
    slot.texKey.store(reinterpret_cast<uintptr_t>(tex), std::memory_order_relaxed);
    slot.packedStateGen.store(
        PackBgHashStateGen(entry.state, entry.hasCommittedDigest, entry.generation),
        std::memory_order_relaxed);
    slot.verifiedEpoch.store(entry.verifiedEpoch, std::memory_order_relaxed);
    slot.dsEpoch.store(entry.dsEpoch, std::memory_order_relaxed);
    slot.baseAddr.store(entry.baseAddr, std::memory_order_relaxed);
    slot.totalBytes.store(entry.totalBytes, std::memory_order_relaxed);
    const uint64_t outLo = entry.hasCommittedDigest ? entry.committedLo : entry.latestLo;
    const uint64_t outHi = entry.hasCommittedDigest ? entry.committedHi : entry.latestHi;
    slot.digestLo.store(outLo, std::memory_order_relaxed);
    slot.digestHi.store(outHi, std::memory_order_relaxed);
    slot.seq.store(((s | 1ull) + 1ull), std::memory_order_release);
}

void UmaTextureBackgroundHasher::InvalidateAtomicSlot(ID3D12Resource* tex) noexcept
{
    if (!tex) {
        return;
    }
    auto& slot = atomicCache_[BgHashAtomicSlotIndex(tex)];
    if (slot.texKey.load(std::memory_order_relaxed) != reinterpret_cast<uintptr_t>(tex)) {
        return;
    }
    const UINT64 s = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store((s | 1ull), std::memory_order_release);
    slot.texKey.store(0u, std::memory_order_relaxed);
    slot.packedStateGen.store(0ull, std::memory_order_relaxed);
    slot.seq.store(((s | 1ull) + 1ull), std::memory_order_release);
}

bool UmaTextureBackgroundHasher::QueryAtomic(
    ID3D12Resource* tex,
    UINT64 baseAddr,
    UINT64 totalBytes,
    BackgroundTexHashSnapshot& outSnap) const noexcept
{
    outSnap = {};
    if (!tex) {
        return false;
    }
    const auto& slot = atomicCache_[BgHashAtomicSlotIndex(tex)];
    const UINT64 s0 = slot.seq.load(std::memory_order_acquire);
    if ((s0 & 1ull) != 0ull) {
        return false;
    }
    const uintptr_t key = slot.texKey.load(std::memory_order_relaxed);
    if (key != reinterpret_cast<uintptr_t>(tex)) {
        return false;
    }
    const UINT64 packed = slot.packedStateGen.load(std::memory_order_relaxed);
    const UINT64 verifiedEpoch = slot.verifiedEpoch.load(std::memory_order_relaxed);
    const UINT64 dsEpoch = slot.dsEpoch.load(std::memory_order_relaxed);
    const UINT64 slotBase = slot.baseAddr.load(std::memory_order_relaxed);
    const UINT64 slotBytes = slot.totalBytes.load(std::memory_order_relaxed);
    const uint64_t dLo = slot.digestLo.load(std::memory_order_relaxed);
    const uint64_t dHi = slot.digestHi.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    const UINT64 s1 = slot.seq.load(std::memory_order_acquire);
    if (s0 != s1) {
        return false;
    }
    if ((baseAddr != 0ull && slotBase != baseAddr) ||
        (totalBytes != 0ull && slotBytes != totalBytes)) {
        return false;
    }
    UnpackBgHashStateGen(packed, outSnap.state, outSnap.hasCommittedDigest, outSnap.generation);
    outSnap.verifiedEpoch = verifiedEpoch;
    outSnap.dsEpoch = dsEpoch;
    outSnap.baseAddr = slotBase;
    outSnap.totalBytes = slotBytes;
    outSnap.digestLo = dLo;
    outSnap.digestHi = dHi;
    atomicFastHits_.fetch_add(1ull, std::memory_order_relaxed);
    return outSnap.state != BackgroundTexHashState::Unseen;
}

bool UmaTextureBackgroundHasher::QueryFull(
    ID3D12Resource* tex,
    BackgroundTexHashSnapshot& outSnap) const noexcept
{
    outSnap = {};
    if (!tex) {
        return false;
    }
    if (QueryAtomic(tex, 0ull, 0ull, outSnap)) {
        return true;
    }
    auto& shard = shards_[BgHashShardIndex(tex)];
    std::lock_guard<std::mutex> lock(shard.mutex);
    const auto it = shard.map.find(tex);
    if (it == shard.map.end()) {
        return false;
    }
    const auto& e = it->second;
    outSnap.state = e.state;
    outSnap.generation = e.generation;
    outSnap.verifiedEpoch = e.verifiedEpoch;
    outSnap.dsEpoch = e.dsEpoch;
    outSnap.baseAddr = e.baseAddr;
    outSnap.totalBytes = e.totalBytes;
    outSnap.digestLo = e.hasCommittedDigest ? e.committedLo : e.latestLo;
    outSnap.digestHi = e.hasCommittedDigest ? e.committedHi : e.latestHi;
    outSnap.hasCommittedDigest = e.hasCommittedDigest;
    return e.state != BackgroundTexHashState::Unseen;
}

void UmaTextureBackgroundHasher::EnsureWorkerStartedLocked() noexcept
{
    if (workerStarted_ || shutdownRequested_.load(std::memory_order_acquire) || IsDllShutdownInProgress()) {
        return;
    }
    try {
        worker_ = std::thread([this]() noexcept { WorkerLoop(); });
        workerStarted_ = true;
    } catch (...) {
        workerStarted_ = false;
    }
}

bool UmaTextureBackgroundHasher::EnqueueFullHashCheck(
    ID3D12Resource* tex,
    UINT64 baseAddr,
    UINT64 totalBytes,
    std::span<const BackgroundTexHashSpan> spans,
    UINT64 curEpoch,
    UINT64 curDsEpoch,
    bool commitAsBaseline) noexcept
{
    if (!IsTextureHashBehindEnvEnabled() ||
        shutdownRequested_.load(std::memory_order_acquire) ||
        IsDllShutdownInProgress() ||
        !tex || totalBytes == 0ull || spans.empty()) {
        return false;
    }
    QueuedHashJob job{};
    job.tex = tex;
    job.baseAddr = baseAddr;
    job.totalBytes = totalBytes;
    job.epoch = curEpoch;
    job.dsEpoch = curDsEpoch;
    job.commitAsBaseline = commitAsBaseline;
    try {
        job.spans.assign(spans.begin(), spans.end());
    } catch (...) {
        return false;
    }

    bool hadPriorEntry = false;
    HashEntry priorEntry{};
    UINT64 queuedGen = 0ull;
    {
        auto& shard = shards_[BgHashShardIndex(tex)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        if (shard.map.size() >= kMaxEntriesPerShard && shard.map.find(tex) == shard.map.end()) {
            for (auto it = shard.map.begin(); it != shard.map.end(); ) {
                if (it->second.state != BackgroundTexHashState::Pending) {
                    InvalidateAtomicSlot(it->first);
                    it = shard.map.erase(it);
                    if (shard.map.size() < kMaxEntriesPerShard) {
                        break;
                    }
                } else {
                    ++it;
                }
            }
            if (shard.map.size() >= kMaxEntriesPerShard) {
                return false;
            }
        }
        auto existingIt = shard.map.find(tex);
        if (existingIt != shard.map.end()) {
            hadPriorEntry = true;
            priorEntry = existingIt->second;
        }
        HashEntry* entryPtr = nullptr;
        if (existingIt != shard.map.end()) {
            entryPtr = &existingIt->second;
        } else {
            try {
                auto [insIt, inserted] = shard.map.emplace(tex, HashEntry{});
                static_cast<void>(inserted);
                entryPtr = &insIt->second;
            } catch (...) {
                return false;
            }
        }
        HashEntry& entry = *entryPtr;
        if (entry.state == BackgroundTexHashState::Pending &&
            entry.baseAddr == baseAddr &&
            entry.totalBytes == totalBytes &&
            entry.queuedEpoch == curEpoch &&
            !commitAsBaseline) {
            return false;
        }
        entry.baseAddr = baseAddr;
        entry.totalBytes = totalBytes;
        entry.queuedEpoch = curEpoch;
        entry.state = BackgroundTexHashState::Pending;
        queuedGen = nextGeneration_.fetch_add(1ull, std::memory_order_acq_rel);
        entry.generation = queuedGen;
        PublishAtomicSlot(tex, entry);
    }

    bool pushed = false;
    QueuedHashJob droppedOld{};
    {
        std::lock_guard<std::mutex> qlock(queueMutex_);
        if (!shutdownRequested_.load(std::memory_order_acquire) && !IsDllShutdownInProgress()) {
            EnsureWorkerStartedLocked();
            if (workerStarted_) {
                if (pendingJobs_.size() >= kMaxQueuedJobs) {
                    droppedOld = std::move(pendingJobs_.front());
                    pendingJobs_.pop_front();
                }
                try {
                    pendingJobs_.push_back(std::move(job));
                    pushed = true;
                } catch (...) {
                    pushed = false;
                }
            }
        }
    }
    if (droppedOld.tex) {
        ID3D12Resource* oldTex = droppedOld.tex.Get();
        auto& oldShard = shards_[BgHashShardIndex(oldTex)];
        std::lock_guard<std::mutex> lock(oldShard.mutex);
        const auto it = oldShard.map.find(oldTex);
        if (it != oldShard.map.end() &&
            it->second.state == BackgroundTexHashState::Pending &&
            it->second.baseAddr == droppedOld.baseAddr &&
            it->second.totalBytes == droppedOld.totalBytes &&
            it->second.queuedEpoch == droppedOld.epoch) {
            if (it->second.hasCommittedDigest) {
                it->second.state = BackgroundTexHashState::Dirty;
                it->second.generation = nextGeneration_.fetch_add(1ull, std::memory_order_acq_rel);
                PublishAtomicSlot(oldTex, it->second);
            } else {
                oldShard.map.erase(it);
                InvalidateAtomicSlot(oldTex);
            }
        }
    }
    if (!pushed) {
        auto& shard = shards_[BgHashShardIndex(tex)];
        std::lock_guard<std::mutex> lock(shard.mutex);
        const auto it = shard.map.find(tex);
        if (it != shard.map.end() && it->second.generation == queuedGen) {
            if (hadPriorEntry) {
                it->second = priorEntry;
                PublishAtomicSlot(tex, it->second);
            } else {
                shard.map.erase(it);
                InvalidateAtomicSlot(tex);
            }
        }
        return false;
    }
    jobsEnqueued_.fetch_add(1ull, std::memory_order_relaxed);
    queueCv_.notify_one();
    return true;
}

UINT64 UmaTextureBackgroundHasher::CommitFullDigest(
    ID3D12Resource* tex,
    UINT64 baseAddr,
    UINT64 totalBytes,
    uint64_t digestLo,
    uint64_t digestHi,
    UINT64 curEpoch,
    UINT64 curDsEpoch) noexcept
{
    if (!tex || totalBytes == 0ull) {
        return 0ull;
    }
    auto& shard = shards_[BgHashShardIndex(tex)];
    std::lock_guard<std::mutex> lock(shard.mutex);
    if (shard.map.size() >= kMaxEntriesPerShard && shard.map.find(tex) == shard.map.end()) {
        auto it = shard.map.begin();
        if (it != shard.map.end()) {
            InvalidateAtomicSlot(it->first);
            shard.map.erase(it);
        }
    }
    HashEntry* entryPtr = nullptr;
    try {
        auto [insIt, inserted] = shard.map.emplace(tex, HashEntry{});
        static_cast<void>(inserted);
        entryPtr = &insIt->second;
    } catch (...) {
        return 0ull;
    }
    HashEntry& entry = *entryPtr;
    entry.state = BackgroundTexHashState::Clean;
    entry.generation = nextGeneration_.fetch_add(1ull, std::memory_order_acq_rel);
    entry.verifiedEpoch = curEpoch;
    entry.dsEpoch = curDsEpoch;
    entry.queuedEpoch = curEpoch;
    entry.baseAddr = baseAddr;
    entry.totalBytes = totalBytes;
    entry.committedLo = digestLo;
    entry.committedHi = digestHi;
    entry.latestLo = digestLo;
    entry.latestHi = digestHi;
    entry.hasCommittedDigest = true;
    PublishAtomicSlot(tex, entry);
    return entry.generation;
}

void UmaTextureBackgroundHasher::NoteDedupSkippedUpload() noexcept
{
    dedupSkippedUploads_.fetch_add(1ull, std::memory_order_relaxed);
}

void UmaTextureBackgroundHasher::Invalidate(ID3D12Resource* tex) noexcept
{
    if (!tex) {
        return;
    }
    UmaSubresourceDedupCache::Instance().Invalidate(tex);
    auto& shard = shards_[BgHashShardIndex(tex)];
    std::lock_guard<std::mutex> lock(shard.mutex);
    shard.map.erase(tex);
    InvalidateAtomicSlot(tex);
}

void UmaTextureBackgroundHasher::InvalidateBatch(std::span<ID3D12Resource* const> textures) noexcept
{
    for (ID3D12Resource* tex : textures) {
        Invalidate(tex);
    }
}

void UmaTextureBackgroundHasher::DrainAndClear() noexcept
{
    UmaSubresourceDedupCache::Instance().ClearAll();
    std::deque<QueuedHashJob> dropped;
    {
        std::lock_guard<std::mutex> qlock(queueMutex_);
        dropped.swap(pendingJobs_);
    }
    dropped.clear();
    for (size_t shardIdx = 0u; shardIdx < kShards; ++shardIdx) {
        auto& shard = shards_[shardIdx];
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.map.clear();
        for (size_t slotIdx = shardIdx; slotIdx < kAtomicCacheSlots; slotIdx += kShards) {
            auto& slot = atomicCache_[slotIdx];
            const UINT64 s = slot.seq.load(std::memory_order_relaxed);
            slot.seq.store((s | 1ull), std::memory_order_release);
            slot.texKey.store(0u, std::memory_order_relaxed);
            slot.packedStateGen.store(0ull, std::memory_order_relaxed);
            slot.seq.store(((s | 1ull) + 1ull), std::memory_order_release);
        }
    }
}

void UmaTextureBackgroundHasher::Shutdown() noexcept
{
    shutdownRequested_.store(true, std::memory_order_release);
    std::deque<QueuedHashJob> dropped;
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> qlock(queueMutex_);
        dropped.swap(pendingJobs_);
        if (workerStarted_ && worker_.joinable()) {
            toJoin = std::move(worker_);
        }
        workerStarted_ = false;
    }
    queueCv_.notify_all();
    dropped.clear();
    if (toJoin.joinable()) {
        try {
            if (IsDllShutdownInProgress() || toJoin.get_id() == std::this_thread::get_id()) {
                toJoin.detach();
            } else {
                toJoin.join();
            }
        } catch (...) {
            if (toJoin.joinable()) {
                try {
                    toJoin.detach();
                } catch (...) {
                }
            }
        }
    }
    DrainAndClear();
}

BackgroundTexHashStats UmaTextureBackgroundHasher::SnapshotStats() const noexcept
{
    BackgroundTexHashStats s{};
    s.jobsEnqueued = jobsEnqueued_.load(std::memory_order_relaxed);
    s.jobsCompleted = jobsCompleted_.load(std::memory_order_relaxed);
    s.cleanHits = cleanHits_.load(std::memory_order_relaxed);
    s.dirtyDetections = dirtyDetections_.load(std::memory_order_relaxed);
    s.unreadableSkips = unreadableSkips_.load(std::memory_order_relaxed);
    s.totalHashedBytes = totalHashedBytes_.load(std::memory_order_relaxed);
    s.atomicFastHits = atomicFastHits_.load(std::memory_order_relaxed);
    s.dedupSkippedUploads = dedupSkippedUploads_.load(std::memory_order_relaxed);
    return s;
}

void UmaTextureBackgroundHasher::WorkerLoop() noexcept
{
    while (!shutdownRequested_.load(std::memory_order_acquire) && !IsDllShutdownInProgress()) {
        QueuedHashJob job{};
        {
            std::unique_lock<std::mutex> qlock(queueMutex_);
            queueCv_.wait_for(qlock, std::chrono::milliseconds(250), [this]() noexcept {
                return shutdownRequested_.load(std::memory_order_acquire) ||
                       IsDllShutdownInProgress() ||
                       !pendingJobs_.empty();
            });
            if (shutdownRequested_.load(std::memory_order_acquire) || IsDllShutdownInProgress()) {
                break;
            }
            if (pendingJobs_.empty()) {
                continue;
            }
            job = std::move(pendingJobs_.front());
            pendingJobs_.pop_front();
        }
        if (!job.tex || job.spans.empty()) {
            continue;
        }

        // Strictly FULL byte-by-byte 128-bit hash across every subresource span.
        FullDigest128State hasher{};
        hasher.Init(job.totalBytes);
        bool readable = true;
        for (const auto& sp : job.spans) {
            if (shutdownRequested_.load(std::memory_order_acquire) || IsDllShutdownInProgress()) {
                readable = false;
                break;
            }
            if (sp.byteCount == 0ull) {
                continue;
            }
            if (!UpdateFullDigestFromUmaGuarded(sp.cpuAddr, sp.byteCount, hasher)) {
                readable = false;
                break;
            }
        }

        uint64_t dLo = 0ull;
        uint64_t dHi = 0ull;
        if (readable) {
            hasher.Finalize(dLo, dHi);
            totalHashedBytes_.fetch_add(hasher.totalBytes, std::memory_order_relaxed);
        }

        ID3D12Resource* rawTex = job.tex.Get();
        {
            auto& shard = shards_[BgHashShardIndex(rawTex)];
            std::lock_guard<std::mutex> lock(shard.mutex);
            auto it = shard.map.find(rawTex);
            if (it != shard.map.end()) {
                auto& entry = it->second;
                if (entry.baseAddr == job.baseAddr && entry.totalBytes == job.totalBytes) {
                    if (!readable) {
                        entry.state = BackgroundTexHashState::Unreadable;
                        entry.verifiedEpoch = job.epoch;
                        entry.dsEpoch = job.dsEpoch;
                        entry.generation = nextGeneration_.fetch_add(1ull, std::memory_order_acq_rel);
                        unreadableSkips_.fetch_add(1ull, std::memory_order_relaxed);
                    } else if (job.commitAsBaseline) {
                        entry.committedLo = dLo;
                        entry.committedHi = dHi;
                        entry.latestLo = dLo;
                        entry.latestHi = dHi;
                        entry.hasCommittedDigest = true;
                        entry.verifiedEpoch = job.epoch;
                        entry.dsEpoch = job.dsEpoch;
                        entry.state = BackgroundTexHashState::Clean;
                        entry.generation = nextGeneration_.fetch_add(1ull, std::memory_order_acq_rel);
                        cleanHits_.fetch_add(1ull, std::memory_order_relaxed);
                    } else if (entry.hasCommittedDigest &&
                               entry.committedLo == dLo &&
                               entry.committedHi == dHi) {
                        entry.latestLo = dLo;
                        entry.latestHi = dHi;
                        entry.verifiedEpoch = job.epoch;
                        entry.dsEpoch = job.dsEpoch;
                        entry.state = BackgroundTexHashState::Clean;
                        entry.generation = nextGeneration_.fetch_add(1ull, std::memory_order_acq_rel);
                        cleanHits_.fetch_add(1ull, std::memory_order_relaxed);
                    } else {
                        entry.latestLo = dLo;
                        entry.latestHi = dHi;
                        entry.verifiedEpoch = job.epoch;
                        entry.dsEpoch = job.dsEpoch;
                        entry.state = BackgroundTexHashState::Dirty;
                        entry.generation = nextGeneration_.fetch_add(1ull, std::memory_order_acq_rel);
                        dirtyDetections_.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    PublishAtomicSlot(rawTex, entry);
                }
            }
        }
        jobsCompleted_.fetch_add(1ull, std::memory_order_relaxed);
    }
}

pc_compat::Rdna2DetileCs* GetOrInitGpuDetiler(
    UmaUpgradeState* state,
    ID3D12GraphicsCommandList* desktopList) noexcept
{
    if (!state || !desktopList || !pc_compat::Rdna2DetileCs::IsEnvEnabled()) {
        return nullptr;
    }
    if (auto* fast = state->gpuDetilerFast.load(std::memory_order_acquire)) {
        return fast;
    }
    if (state->gpuDetilerAttempted.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(state->gpuDetilerMutex);
    if (auto* fast = state->gpuDetilerFast.load(std::memory_order_relaxed)) {
        return fast;
    }
    if (state->gpuDetilerAttempted.load(std::memory_order_relaxed)) {
        return nullptr;
    }
    ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(desktopList->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
        auto created = pc_compat::Rdna2DetileCs::Create(dev.Get());
        if (created && created->IsReady()) {
            state->gpuDetiler = std::move(created);
            state->gpuDetilerFast.store(state->gpuDetiler.get(), std::memory_order_release);
        }
        static_cast<void>(GetOrInitMemoryDomains(state, dev.Get()));
    }
    state->gpuDetilerAttempted.store(true, std::memory_order_release);
    return state->gpuDetilerFast.load(std::memory_order_acquire);
}

namespace {

} // namespace

void PollAsyncAndAheadCompletions(UmaUpgradeState* state, bool forcePoll) noexcept
{
    if (!state) {
        return;
    }
    if (forcePoll || state->asyncComputeInFlight.load(std::memory_order_acquire) != 0ull) {
        if (auto* uploader = state->asyncUploaderFast.load(std::memory_order_acquire)) {
            if (forcePoll) {
                static_cast<void>(uploader->PollCompleted());
            } else if (!state->asyncComputePollBusy.exchange(true, std::memory_order_acquire)) {
                static_cast<void>(uploader->PollCompleted());
                state->asyncComputePollBusy.store(false, std::memory_order_release);
            }
        }
    }
    if (auto* ahead = state->aheadUploaderFast.load(std::memory_order_acquire)) {
        const bool hasWork =
            forcePoll ||
            state->asyncCopyInFlight.load(std::memory_order_acquire) != 0ull ||
            (ahead->GetLastSubmittedFenceValue() > ahead->GetCompletedFenceValue());
        if (hasWork) {
            if (forcePoll) {
                static_cast<void>(ahead->PollCompleted());
            } else if (!state->asyncCopyPollBusy.exchange(true, std::memory_order_acquire)) {
                static_cast<void>(ahead->PollCompleted());
                state->asyncCopyPollBusy.store(false, std::memory_order_release);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// UmaTextureAheadUploader implementation
// ---------------------------------------------------------------------------

UmaTextureAheadUploader::MappedUploadChunk::~MappedUploadChunk() noexcept
{
    if (resource && data) {
        resource->Unmap(0u, nullptr);
        data = nullptr;
    }
    resource.Reset();
    if (trackedInBudget) {
        if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            budget->RecordStagingFree(capacityBytes);
        }
        trackedInBudget = false;
    }
}

std::shared_ptr<UmaTextureAheadUploader> UmaTextureAheadUploader::Create(
    ID3D12Device* device) noexcept
{
    if (!device) {
        return nullptr;
    }
    std::shared_ptr<UmaTextureAheadUploader> up;
    try {
        up = std::make_shared<UmaTextureAheadUploader>();
    } catch (...) {
        return nullptr;
    }
    if (FAILED(up->Initialize(device))) {
        return nullptr;
    }
    return up;
}

UmaTextureAheadUploader::~UmaTextureAheadUploader() noexcept
{
    Shutdown();
}

HRESULT UmaTextureAheadUploader::Initialize(ID3D12Device* device) noexcept
{
    if (!device) {
        return E_POINTER;
    }
    const D3D12_COMMAND_QUEUE_DESC qDesc{
        D3D12_COMMAND_LIST_TYPE_COPY,
        D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        D3D12_COMMAND_QUEUE_FLAG_NONE,
        0u,
    };
    ComPtr<ID3D12CommandQueue> queue;
    HRESULT hr = device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()));
    if (FAILED(hr) || !queue) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    ComPtr<ID3D12Fence> fence;
    hr = device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    if (FAILED(hr) || !fence) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    {
        std::lock_guard<std::mutex> lock(ringMutex_);
        device_ = device;
        queue_ = std::move(queue);
        fence_ = std::move(fence);
        ringWaitEvent_ = ev;
        nextSlotCursor_ = 0u;
        nextFenceValue_ = 1ull;
        lastSubmittedFence_.store(0ull, std::memory_order_release);
        lastCompletedFence_.store(0ull, std::memory_order_release);
        uploaderSerial_.store(
            g_nextAsyncQueueSerial.fetch_add(1ull, std::memory_order_relaxed),
            std::memory_order_release);
        ready_.store(true, std::memory_order_release);
    }
    return S_OK;
}

UINT64 UmaTextureAheadUploader::GetCompletedFenceValue() const noexcept
{
    return lastCompletedFence_.load(std::memory_order_acquire);
}

UINT64 UmaTextureAheadUploader::GetLastSubmittedFenceValue() const noexcept
{
    return lastSubmittedFence_.load(std::memory_order_acquire);
}

HRESULT UmaTextureAheadUploader::AcquireStagingSlice(
    UINT64 bytes,
    std::shared_ptr<MappedUploadChunk>& outChunk,
    std::byte*& outData,
    UINT64& outOffset) noexcept
{
    outChunk.reset();
    outData = nullptr;
    outOffset = 0ull;
    if (bytes == 0ull || bytes > pc_compat::kMaxSingleUploadBytes) {
        return E_INVALIDARG;
    }
    const UINT64 alignedBytes = AlignUpU64(bytes, kStagingAlignment);
    if (alignedBytes == (std::numeric_limits<UINT64>::max)()) {
        return E_INVALIDARG;
    }
    if (!device_) {
        return E_UNEXPECTED;
    }

    std::lock_guard<std::mutex> lock(stagingMutex_);
    if (activeStagingChunk_) {
        const UINT64 alignedOff = AlignUpU64(activeStagingOffset_, kStagingAlignment);
        if (alignedOff <= activeStagingChunk_->capacityBytes &&
            alignedBytes <= activeStagingChunk_->capacityBytes - alignedOff) {
            outChunk = activeStagingChunk_;
            outData = activeStagingChunk_->data + alignedOff;
            outOffset = alignedOff;
            activeStagingOffset_ = alignedOff + alignedBytes;
            return S_OK;
        }
        if (activeStagingChunk_.use_count() == 1 &&
            activeStagingChunk_->capacityBytes >= alignedBytes) {
            outChunk = activeStagingChunk_;
            outData = activeStagingChunk_->data;
            outOffset = 0ull;
            activeStagingOffset_ = alignedBytes;
            return S_OK;
        }
        if (activeStagingChunk_->capacityBytes <= kDefaultStagingChunkBytes * 2ull) {
            if (idleStagingChunks_.size() >= kMaxIdleStagingChunks) {
                for (auto it = idleStagingChunks_.begin(); it != idleStagingChunks_.end(); ++it) {
                    if (it->use_count() == 1) {
                        idleStagingChunks_.erase(it);
                        break;
                    }
                }
            }
            if (idleStagingChunks_.size() < kMaxIdleStagingChunks) {
                try {
                    idleStagingChunks_.push_back(std::move(activeStagingChunk_));
                } catch (...) {
                    activeStagingChunk_.reset();
                }
            } else {
                activeStagingChunk_.reset();
            }
        } else {
            activeStagingChunk_.reset();
        }
        activeStagingOffset_ = 0ull;
    }

    // Recycle an idle staging chunk whose GPU copies have completed (use_count == 1).
    size_t bestIdx = idleStagingChunks_.size();
    UINT64 bestCap = (std::numeric_limits<UINT64>::max)();
    for (size_t i = 0u; i < idleStagingChunks_.size(); ++i) {
        const auto& c = idleStagingChunks_[i];
        if (c && c.use_count() == 1 &&
            c->capacityBytes >= alignedBytes &&
            c->capacityBytes < bestCap) {
            bestCap = c->capacityBytes;
            bestIdx = i;
        }
    }
    if (bestIdx < idleStagingChunks_.size()) {
        auto recycled = std::move(idleStagingChunks_[bestIdx]);
        idleStagingChunks_.erase(idleStagingChunks_.begin() + static_cast<ptrdiff_t>(bestIdx));
        outChunk = recycled;
        outData = recycled->data;
        outOffset = 0ull;
        if (recycled->capacityBytes <= kDefaultStagingChunkBytes * 2ull) {
            activeStagingChunk_ = std::move(recycled);
            activeStagingOffset_ = alignedBytes;
        }
        return S_OK;
    }

    const UINT64 allocCap = (alignedBytes <= kDefaultStagingChunkBytes)
        ? kDefaultStagingChunkBytes
        : alignedBytes;
    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Alignment = 0ull;
    bufDesc.Width = allocCap;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufDesc.SampleDesc.Count = 1u;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bufDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> res;
    HRESULT hr = device_->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_NONE,
        &bufDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(res.GetAddressOf()));
    if (FAILED(hr) || !res) {
        return FAILED(hr) ? hr : E_OUTOFMEMORY;
    }

    const D3D12_RANGE readRange{0u, 0u};
    void* mapped = nullptr;
    hr = res->Map(0u, &readRange, &mapped);
    if (FAILED(hr) || !mapped) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    std::shared_ptr<MappedUploadChunk> chunk;
    try {
        chunk = std::make_shared<MappedUploadChunk>();
    } catch (...) {
        res->Unmap(0u, nullptr);
        return E_OUTOFMEMORY;
    }
    chunk->resource = std::move(res);
    chunk->data = static_cast<std::byte*>(mapped);
    chunk->capacityBytes = allocCap;
    if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
        budget->RecordStagingAlloc(allocCap);
        chunk->trackedInBudget = true;
    }

    outChunk = chunk;
    outData = chunk->data;
    outOffset = 0ull;
    if (allocCap <= kDefaultStagingChunkBytes * 2ull) {
        activeStagingChunk_ = std::move(chunk);
        activeStagingOffset_ = alignedBytes;
    }
    return S_OK;
}

HRESULT UmaTextureAheadUploader::DetileAndRecordSingleCopyJob(
    ID3D12GraphicsCommandList& copyList,
    const CopyJob& job,
    std::vector<std::shared_ptr<MappedUploadChunk>>& retainedChunks) noexcept
{
    if (!device_ || !job.destTexture || !job.scarlettDesc || !job.cpuSrc) {
        return E_INVALIDARG;
    }
    const D3D12_RESOURCE_DESC& scarlettDesc = *job.scarlettDesc;
    const D3D12_RESOURCE_DESC nativeDesc =
        job.nativeDesc ? *job.nativeDesc : job.destTexture->GetDesc();

    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (nativeDesc.Dimension != scarlettDesc.Dimension ||
        nativeDesc.SampleDesc.Count > 1u ||
        scarlettDesc.SampleDesc.Count > 1u ||
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u ||
        (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u ||
        (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u ||
        pc_compat::uma_upload_detail::IsDepthOrMultiPlaneFormat(nativeDesc.Format) ||
        pc_compat::uma_upload_detail::IsDepthOrMultiPlaneFormat(scarlettDesc.Format) ||
        pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
            job.destTexture, 0ull, UINT64_MAX) ||
        !IsUploadableCopyDestHeap(*job.destTexture)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (nativeDesc.Width != scarlettDesc.Width ||
        nativeDesc.Height != scarlettDesc.Height ||
        nativeDesc.DepthOrArraySize != scarlettDesc.DepthOrArraySize) {
        return E_INVALIDARG;
    }

    const bool expandB4G4R4A4 =
        pc_compat::uma_upload_detail::IsB4G4R4A4Expansion(scarlettDesc.Format, nativeDesc.Format);
    const auto srcFmt = rdna2::describe(scarlettDesc.Format);
    const auto dstFmt = rdna2::describe(nativeDesc.Format);
    if (srcFmt.bytes == 0u || dstFmt.bytes == 0u) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!expandB4G4R4A4 && (srcFmt.bytes != dstFmt.bytes || srcFmt.texels != dstFmt.texels)) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    pc_compat::ScarlettTextureLayout computedLayout{};
    const pc_compat::ScarlettTextureLayout* layoutPtr = job.precomputedLayout;
    if (!layoutPtr) {
        const HRESULT layHr = pc_compat::ComputeScarlettTextureLayout(scarlettDesc, computedLayout);
        if (FAILED(layHr)) {
            return layHr;
        }
        layoutPtr = &computedLayout;
    }
    const pc_compat::ScarlettTextureLayout& layout = *layoutPtr;

    const UINT nativeMips = static_cast<UINT>(nativeDesc.MipLevels);
    const UINT nativeSlices = layout.volume ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
    if (nativeMips == 0u || nativeSlices == 0u) {
        return E_INVALIDARG;
    }
    const UINT totalNativeSubresources = nativeMips * nativeSlices;
    if (job.firstSubresource >= totalNativeSubresources) {
        return E_INVALIDARG;
    }
    const UINT count = (job.subresourceCount == UINT_MAX)
        ? (totalNativeSubresources - job.firstSubresource)
        : job.subresourceCount;
    if (count == 0u || count > totalNativeSubresources - job.firstSubresource) {
        return E_INVALIDARG;
    }

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> numRows;
    std::vector<UINT64> rowSizesInBytes;
    std::vector<CopySubresourceSpan> spans;
    try {
        footprints.resize(count);
        numRows.resize(count);
        rowSizesInBytes.resize(count);
        spans.resize(count);
    } catch (...) {
        return E_OUTOFMEMORY;
    }

    UINT64 totalStagingBytes = 0ull;
    device_->GetCopyableFootprints(
        &nativeDesc, job.firstSubresource, count, 0ull,
        footprints.data(), numRows.data(), rowSizesInBytes.data(), &totalStagingBytes);
    if (totalStagingBytes == 0ull || totalStagingBytes == UINT64_MAX ||
        totalStagingBytes > pc_compat::kMaxSingleUploadBytes || totalStagingBytes > SIZE_MAX) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    UINT64 totalUmaReadBytes = 0ull;
    for (UINT i = 0u; i < count; ++i) {
        const UINT sub = job.firstSubresource + i;
        const UINT level = sub % nativeMips;
        const UINT slice = layout.volume ? 0u : (sub / nativeMips);
        if (level >= layout.mipLevels || level >= std::size(layout.mips) || slice >= layout.slices) {
            return E_INVALIDARG;
        }
        const auto& mip = layout.mips[level];
        const UINT expectedDepth = layout.volume ? mip.realDepth : 1u;
        if (mip.widthElements == 0u || mip.heightElements == 0u || expectedDepth == 0u) {
            return E_INVALIDARG;
        }
        const UINT64 expectedRowBytes =
            static_cast<UINT64>(mip.widthElements) * static_cast<UINT64>(dstFmt.bytes);
        if (numRows[i] != mip.heightElements ||
            rowSizesInBytes[i] != expectedRowBytes ||
            footprints[i].Footprint.Depth != expectedDepth ||
            footprints[i].Footprint.RowPitch < expectedRowBytes) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (slice > 0u && layout.arrayStrideBytes > SIZE_MAX / static_cast<size_t>(slice)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        const size_t sliceOffset = static_cast<size_t>(slice) * layout.arrayStrideBytes;
        if (mip.offsetBytes > SIZE_MAX - sliceOffset) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        const size_t umaOffset = mip.offsetBytes + sliceOffset;
        size_t umaBytes = 0u;
        if (!layout.pattern2d && !layout.pattern3d) {
            const size_t srcRowBytes = static_cast<size_t>(mip.widthElements) * static_cast<size_t>(srcFmt.bytes);
            const UINT64 depthSpan = static_cast<UINT64>(expectedDepth - 1u) * static_cast<UINT64>(mip.slice2DSizeBytes);
            const UINT64 rowSpan = static_cast<UINT64>(mip.heightElements - 1u) * static_cast<UINT64>(mip.rowPitchBytes);
            if (expectedDepth > 1u &&
                mip.slice2DSizeBytes > (std::numeric_limits<UINT64>::max)() / static_cast<UINT64>(expectedDepth - 1u)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (depthSpan > SIZE_MAX || rowSpan > SIZE_MAX - depthSpan ||
                srcRowBytes > SIZE_MAX - static_cast<size_t>(depthSpan + rowSpan)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            umaBytes = static_cast<size_t>(depthSpan + rowSpan) + srcRowBytes;
        } else {
            if (layout.volume && mip.paddedDepth > 0u &&
                mip.slice2DSizeBytes > SIZE_MAX / static_cast<size_t>(mip.paddedDepth)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            umaBytes = layout.volume
                ? (mip.slice2DSizeBytes * static_cast<size_t>(mip.paddedDepth))
                : mip.slice2DSizeBytes;
        }
        if (umaBytes == 0u || umaBytes > pc_compat::kMaxSingleUploadBytes ||
            totalUmaReadBytes > pc_compat::kMaxSingleUploadBytes - umaBytes) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        totalUmaReadBytes += umaBytes;
        spans[i] = CopySubresourceSpan{sub, level, slice, umaOffset, umaBytes};
    }

    const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(job.cpuSrc);
    for (const auto& span : spans) {
        if (span.umaOffsetBytes > UINTPTR_MAX - srcBaseAddr ||
            span.umaReadBytes > UINTPTR_MAX - (srcBaseAddr + span.umaOffsetBytes)) {
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
    }

    const bool isLinearLayout = (!layout.pattern2d && !layout.pattern3d);
    static thread_local std::vector<std::byte> tlUmaScratch;

    std::shared_ptr<MappedUploadChunk> chunk;
    std::byte* stagingData = nullptr;
    UINT64 stagingOffset = 0ull;
    const HRESULT stgHr = AcquireStagingSlice(totalStagingBytes, chunk, stagingData, stagingOffset);
    if (FAILED(stgHr) || !chunk || !stagingData) {
        return FAILED(stgHr) ? stgHr : E_OUTOFMEMORY;
    }

    bool ok = true;
    bool unreadable = false;
    const bool emitPerSubDigests = (job.outSubresourceDigests != nullptr);
    std::vector<SubresourceDigestResult> localSubDigests;
    if (emitPerSubDigests) {
        try {
            localSubDigests.reserve(count);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }
    for (UINT i = 0u; i < count; ++i) {
        const auto& span = spans[i];
        const void* spanPtr = reinterpret_cast<const void*>(srcBaseAddr + span.umaOffsetBytes);
        const UINT64 subDstOff = footprints[i].Offset;
        if (subDstOff > totalStagingBytes) {
            ok = false;
            break;
        }
        const size_t subDstCap = static_cast<size_t>(totalStagingBytes - subDstOff);
        if (isLinearLayout && !emitPerSubDigests) {
            // Linear textures copy row-by-row directly from title UMA memory into mapped
            // write-combined upload staging under SEH protection, avoiding tlUmaScratch double-copy.
            if (!pc_compat::uma_upload_detail::CopyLinearSubresourceFromUmaGuarded(
                    layout,
                    span.level,
                    static_cast<const std::byte*>(spanPtr),
                    span.umaReadBytes,
                    stagingData + subDstOff,
                    subDstCap,
                    footprints[i].Footprint.RowPitch,
                    numRows[i],
                    footprints[i].Footprint.Depth,
                    dstFmt.bytes,
                    expandB4G4R4A4,
                    unreadable)) {
                if (unreadable) {
                    pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                        static_cast<uint64_t>(srcBaseAddr + span.umaOffsetBytes));
                }
                ok = false;
                break;
            }
            continue;
        }

        try {
            if (tlUmaScratch.size() < span.umaReadBytes) {
                tlUmaScratch.resize(span.umaReadBytes);
            }
        } catch (...) {
            ok = false;
            break;
        }
        if (!pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
                spanPtr, tlUmaScratch.data(), span.umaReadBytes)) {
            pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                static_cast<uint64_t>(srcBaseAddr + span.umaOffsetBytes));
            ok = false;
            unreadable = true;
            break;
        }
        if (emitPerSubDigests) {
            FullDigest128State subHash{};
            subHash.Init(static_cast<UINT64>(span.umaReadBytes));
            subHash.UpdateUnchecked(tlUmaScratch.data(), static_cast<UINT64>(span.umaReadBytes));
            uint64_t dLo = 0ull;
            uint64_t dHi = 0ull;
            subHash.Finalize(dLo, dHi);
            try {
                localSubDigests.push_back(SubresourceDigestResult{
                    span.subresource,
                    static_cast<UINT64>(span.umaReadBytes),
                    dLo,
                    dHi});
            } catch (...) {
                ok = false;
                break;
            }
        }
        if (!pc_compat::uma_upload_detail::DetileSubresourceToStaging(
                layout,
                span.level,
                tlUmaScratch.data(),
                span.umaReadBytes,
                stagingData + subDstOff,
                subDstCap,
                footprints[i].Footprint.RowPitch,
                numRows[i],
                footprints[i].Footprint.Depth,
                dstFmt.bytes,
                expandB4G4R4A4)) {
            ok = false;
            break;
        }
    }
    if (tlUmaScratch.capacity() > 16ull * 1024ull * 1024ull) {
        std::vector<std::byte>().swap(tlUmaScratch);
    }
    if (!ok) {
        return unreadable ? HRESULT_FROM_WIN32(ERROR_NOACCESS) : E_FAIL;
    }
    if (emitPerSubDigests) {
        try {
            job.outSubresourceDigests->insert(
                job.outSubresourceDigests->end(),
                localSubDigests.begin(),
                localSubDigests.end());
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    // Install the staging keepalive before adding any commands to the list.
    if (std::find(retainedChunks.begin(), retainedChunks.end(), chunk) == retainedChunks.end()) {
        try {
            retainedChunks.push_back(chunk);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    // Record pure DMA CopyTextureRegion commands with zero barriers: destination textures
    // implicitly promote COMMON -> COPY_DEST and decay back to COMMON when ExecuteCommandLists
    // finishes on the Copy Queue.
    for (UINT i = 0u; i < count; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = job.destTexture;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = job.firstSubresource + i;

        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = chunk->resource.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = footprints[i];
        srcLoc.PlacedFootprint.Offset += stagingOffset;

        copyList.CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
    }

    return S_OK;
}

HRESULT UmaTextureAheadUploader::QueueGpuWait(
    ID3D12CommandQueue* consumerQueue,
    UINT64 targetFenceValue) noexcept
{
    if (!consumerQueue) {
        return E_POINTER;
    }
    if (!IsReady() || !fence_ || !queue_) {
        return S_FALSE;
    }
    if (consumerQueue == queue_.Get()) {
        return S_OK;
    }
    const UINT64 waitVal = (targetFenceValue != 0ull)
        ? targetFenceValue
        : lastSubmittedFence_.load(std::memory_order_acquire);
    if (waitVal == 0ull) {
        return S_OK;
    }
    const UINT64 completed = fence_->GetCompletedValue();
    if (completed == UINT64_MAX) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (completed >= waitVal) {
        return S_OK;
    }
    if (device_) {
        ComPtr<ID3D12Device> consumerDev;
        if (FAILED(consumerQueue->GetDevice(IID_PPV_ARGS(consumerDev.GetAddressOf()))) ||
            !IsSameD3D12Device(device_.Get(), consumerDev.Get())) {
            return E_INVALIDARG;
        }
    }
    return consumerQueue->Wait(fence_.Get(), waitVal);
}

HRESULT UmaTextureAheadUploader::SubmitCopyBatch(
    std::span<const CopyJob> jobs,
    CompletionCallback completionCallback,
    UINT64* outFenceValue,
    std::vector<HRESULT>* outJobResults) noexcept
{
    if (outFenceValue) {
        *outFenceValue = 0ull;
    }
    if (outJobResults) {
        outJobResults->clear();
    }
    if (!IsReady() || jobs.empty()) {
        return E_UNEXPECTED;
    }

    // Phase 1: Acquire an idle COPY ring slot under brief lock.
    size_t claimedIdx = kRingSize;
    std::vector<CompletedItem> readyCallbacks;
    ComPtr<ID3D12Device> localDevice;
    {
        std::lock_guard<std::mutex> lock(ringMutex_);
        if (!ready_.load(std::memory_order_relaxed) || !fence_ || !queue_ || !device_) {
            return E_UNEXPECTED;
        }
        localDevice = device_;
        const UINT64 rawCompleted = fence_->GetCompletedValue();
        const bool deviceRemoved = (rawCompleted == UINT64_MAX);
        CollectCompletedLocked(deviceRemoved ? 0ull : rawCompleted, deviceRemoved, readyCallbacks);
        if (deviceRemoved) {
            ready_.store(false, std::memory_order_release);
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        for (size_t probe = 0u; probe < kRingSize; ++probe) {
            const size_t idx = (nextSlotCursor_ + probe) % kRingSize;
            if (!ring_[idx].inFlight && !ring_[idx].recording) {
                ring_[idx].recording = true;
                nextSlotCursor_ = (idx + 1u) % kRingSize;
                claimedIdx = idx;
                break;
            }
        }
        if (claimedIdx == kRingSize) {
            size_t oldestIdx = kRingSize;
            UINT64 oldestFence = UINT64_MAX;
            for (size_t i = 0u; i < kRingSize; ++i) {
                if (ring_[i].inFlight && !ring_[i].recording && ring_[i].fenceValue < oldestFence) {
                    oldestFence = ring_[i].fenceValue;
                    oldestIdx = i;
                }
            }
            if (oldestIdx == kRingSize) {
                return E_PENDING;
            }
            if (fence_->GetCompletedValue() < oldestFence) {
                if (ringWaitEvent_ &&
                    SUCCEEDED(fence_->SetEventOnCompletion(oldestFence, ringWaitEvent_))) {
                    static_cast<void>(WaitForSingleObject(ringWaitEvent_, 5000u));
                }
            }
            const UINT64 afterWait = fence_->GetCompletedValue();
            const bool devRem = (afterWait == UINT64_MAX);
            CollectCompletedLocked(devRem ? 0ull : afterWait, devRem, readyCallbacks);
            if (devRem || ring_[oldestIdx].inFlight || ring_[oldestIdx].recording) {
                return devRem ? DXGI_ERROR_DEVICE_REMOVED : E_PENDING;
            }
            ring_[oldestIdx].recording = true;
            claimedIdx = oldestIdx;
        }
    }
    DispatchCallbacks(readyCallbacks);

    // Phase 2: CPU detile + record CopyTextureRegion onto claimed COPY list OUTSIDE ringMutex_.
    RingSlot& slot = ring_[claimedIdx];
    auto releaseRecordingSlot = [&]() noexcept {
        {
            std::lock_guard<std::mutex> lock(ringMutex_);
            slot.recording = false;
        }
        ringCv_.notify_all();
    };
    HRESULT prepHr = S_OK;
    if (!slot.allocator || !slot.list) {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        prepHr = localDevice->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(alloc.GetAddressOf()));
        if (SUCCEEDED(prepHr) && alloc) {
            prepHr = localDevice->CreateCommandList(
                0u, D3D12_COMMAND_LIST_TYPE_COPY, alloc.Get(), nullptr,
                IID_PPV_ARGS(list.GetAddressOf()));
        }
        if (SUCCEEDED(prepHr) && list) {
            prepHr = list->Close();
        }
        if (SUCCEEDED(prepHr) && alloc && list) {
            slot.allocator = std::move(alloc);
            slot.list = std::move(list);
        } else {
            releaseRecordingSlot();
            return FAILED(prepHr) ? prepHr : E_FAIL;
        }
    }

    slot.retainedResources.clear();
    slot.retainedChunks.clear();
    std::vector<HRESULT> jobHrs;
    try {
        jobHrs.assign(jobs.size(), E_FAIL);
        slot.retainedResources.reserve(jobs.size());
        if (outJobResults) {
            outJobResults->reserve(jobs.size());
        }
    } catch (...) {
        releaseRecordingSlot();
        return E_OUTOFMEMORY;
    }

    prepHr = slot.allocator->Reset();
    if (SUCCEEDED(prepHr)) {
        prepHr = slot.list->Reset(slot.allocator.Get(), nullptr);
    }
    if (FAILED(prepHr)) {
        releaseRecordingSlot();
        return prepHr;
    }

    size_t succeeded = 0u;
    size_t unchanged = 0u;
    for (size_t j = 0u; j < jobs.size(); ++j) {
        const HRESULT recHr =
            DetileAndRecordSingleCopyJob(*slot.list.Get(), jobs[j], slot.retainedChunks);
        jobHrs[j] = recHr;
        if (recHr == S_OK) {
            try {
                slot.retainedResources.emplace_back(jobs[j].destTexture);
            } catch (...) {
                jobHrs[j] = E_OUTOFMEMORY;
                continue;
            }
            ++succeeded;
        } else if (recHr == S_FALSE) {
            ++unchanged;
        }
    }

    const HRESULT closeHr = slot.list->Close();
    if (FAILED(closeHr) || succeeded == 0u) {
        slot.retainedResources.clear();
        slot.retainedChunks.clear();
        if (outJobResults) {
            *outJobResults = std::move(jobHrs);
        }
        releaseRecordingSlot();
        if (SUCCEEDED(closeHr) && unchanged > 0u) {
            return S_FALSE;
        }
        return FAILED(closeHr) ? closeHr : E_FAIL;
    }

    // Phase 3: Submit to Copy Queue and signal fence under brief lock.
    UINT64 targetFence = 0ull;
    {
        std::lock_guard<std::mutex> lock(ringMutex_);
        if (!ready_.load(std::memory_order_relaxed) || !queue_ || !fence_) {
            slot.retainedResources.clear();
            slot.retainedChunks.clear();
            slot.recording = false;
            ringCv_.notify_all();
            return E_UNEXPECTED;
        }
        ID3D12CommandList* lists[] = {slot.list.Get()};
        queue_->ExecuteCommandLists(1u, lists);
        targetFence = nextFenceValue_++;
        const HRESULT sigHr = queue_->Signal(fence_.Get(), targetFence);
        if (FAILED(sigHr)) {
            slot.retainedResources.clear();
            slot.retainedChunks.clear();
            slot.recording = false;
            ringCv_.notify_all();
            return sigHr;
        }
        slot.fenceValue = targetFence;
        slot.inFlight = true;
        slot.recording = false;
        slot.callback = std::move(completionCallback);
        if (outJobResults) {
            try {
                outJobResults->assign(jobHrs.begin(), jobHrs.end());
            } catch (...) {
            }
        }
        slot.jobResults = std::move(jobHrs);
        lastSubmittedFence_.store(targetFence, std::memory_order_release);
    }
    ringCv_.notify_all();
    if (outFenceValue) {
        *outFenceValue = targetFence;
    }
    return S_OK;
}

size_t UmaTextureAheadUploader::PollCompleted() noexcept
{
    std::vector<CompletedItem> readyCallbacks;
    {
        std::lock_guard<std::mutex> lock(ringMutex_);
        if (!fence_) {
            return 0u;
        }
        const UINT64 rawCompleted = fence_->GetCompletedValue();
        const bool deviceRemoved = (rawCompleted == UINT64_MAX);
        CollectCompletedLocked(deviceRemoved ? 0ull : rawCompleted, deviceRemoved, readyCallbacks);
    }
    const size_t count = readyCallbacks.size();
    DispatchCallbacks(readyCallbacks);
    return count;
}

UINT64 UmaTextureAheadUploader::TrimIdleStaging() noexcept
{
    std::vector<std::shared_ptr<MappedUploadChunk>> toDrop;
    UINT64 freedBytes = 0ull;
    {
        std::lock_guard<std::mutex> lock(stagingMutex_);
        for (auto it = idleStagingChunks_.begin(); it != idleStagingChunks_.end(); ) {
            if (!(*it) || it->use_count() == 1) {
                if (*it) {
                    freedBytes += (*it)->capacityBytes;
                    try {
                        toDrop.push_back(std::move(*it));
                    } catch (...) {
                    }
                }
                it = idleStagingChunks_.erase(it);
            } else {
                ++it;
            }
        }
        if (activeStagingChunk_ && activeStagingChunk_.use_count() == 1) {
            freedBytes += activeStagingChunk_->capacityBytes;
            try {
                toDrop.push_back(std::move(activeStagingChunk_));
            } catch (...) {
                activeStagingChunk_.reset();
            }
            activeStagingOffset_ = 0ull;
        }
    }
    toDrop.clear();
    return freedBytes;
}

void UmaTextureAheadUploader::InvalidateTargeted(std::span<ID3D12Resource* const> textures) noexcept
{
    if (textures.empty()) {
        return;
    }
    UmaTextureBackgroundHasher::Instance().InvalidateBatch(textures);
    UmaSubresourceDedupCache::Instance().InvalidateBatch(textures);
}

void UmaTextureAheadUploader::Shutdown() noexcept
{
    ready_.store(false, std::memory_order_release);
    uploaderSerial_.store(0ull, std::memory_order_release);

    const bool dllShuttingDown = IsDllShutdownInProgress();

    std::vector<CompletedItem> remaining;
    {
        std::unique_lock<std::mutex> lock(ringMutex_);
        if (!dllShuttingDown) {
            ringCv_.wait_for(lock, std::chrono::milliseconds(5000), [this]() noexcept {
                for (const auto& s : ring_) {
                    if (s.recording) {
                        return false;
                    }
                }
                return true;
            });
        }
        const UINT64 target = lastSubmittedFence_.load(std::memory_order_acquire);
        if (!dllShuttingDown && fence_ && target > 0ull) {
            const UINT64 completed = fence_->GetCompletedValue();
            if (completed != UINT64_MAX && completed < target) {
                if (ringWaitEvent_ &&
                    SUCCEEDED(fence_->SetEventOnCompletion(target, ringWaitEvent_))) {
                    static_cast<void>(WaitForSingleObject(ringWaitEvent_, 5000u));
                } else {
                    static_cast<void>(fence_->SetEventOnCompletion(target, nullptr));
                }
            }
        }
        const UINT64 finalCompleted = fence_ ? fence_->GetCompletedValue() : 0ull;
        const bool devRem = (finalCompleted == UINT64_MAX) || dllShuttingDown;
        CollectCompletedLocked(devRem ? 0ull : finalCompleted, devRem, remaining);
        bool anyStillRecording = false;
        for (auto& s : ring_) {
            if (s.recording) {
                anyStillRecording = true;
                continue;
            }
            s.list.Reset();
            s.allocator.Reset();
            s.retainedResources.clear();
            s.retainedChunks.clear();
            s.callback = {};
            s.jobResults.clear();
            s.fenceValue = 0ull;
            s.inFlight = false;
            s.recording = false;
        }
        if (ringWaitEvent_) {
            CloseHandle(ringWaitEvent_);
            ringWaitEvent_ = nullptr;
        }
        fence_.Reset();
        queue_.Reset();
        if (!anyStillRecording) {
            device_.Reset();
        }
    }
    DispatchCallbacks(remaining);
    static_cast<void>(TrimIdleStaging());
}

void UmaTextureAheadUploader::CollectCompletedLocked(
    UINT64 completedFence,
    bool deviceRemoved,
    std::vector<CompletedItem>& outCallbacks) noexcept
{
    if (!deviceRemoved && completedFence > lastCompletedFence_.load(std::memory_order_relaxed)) {
        lastCompletedFence_.store(completedFence, std::memory_order_release);
    }
    for (auto& s : ring_) {
        if (!s.inFlight || s.recording) {
            continue;
        }
        if (deviceRemoved || s.fenceValue <= completedFence) {
            if (s.callback) {
                CompletedItem item{};
                item.fenceValue = s.fenceValue;
                item.callback = std::move(s.callback);
                item.completion.fenceValue = s.fenceValue;
                item.completion.batchResult = deviceRemoved ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
                item.completion.jobResults = std::move(s.jobResults);
                try {
                    outCallbacks.push_back(std::move(item));
                } catch (...) {
                }
            }
            s.retainedResources.clear();
            s.retainedChunks.clear();
            s.callback = {};
            s.jobResults.clear();
            s.fenceValue = 0ull;
            s.inFlight = false;
        }
    }
    if (outCallbacks.size() > 1u) {
        std::sort(
            outCallbacks.begin(), outCallbacks.end(),
            [](const CompletedItem& a, const CompletedItem& b) noexcept {
                return a.fenceValue < b.fenceValue;
            });
    }
}

void UmaTextureAheadUploader::DispatchCallbacks(std::vector<CompletedItem>& items) noexcept
{
    for (auto& item : items) {
        if (item.callback) {
            try {
                item.callback(item.completion);
            } catch (...) {
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Shared async compute / copy sub-batch submission helpers
// ---------------------------------------------------------------------------

namespace {

struct TranslatedUploaderSlot {
    std::mutex initMutex;
    std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> asyncDetiler;
    std::atomic<pc_compat::Rdna2AsyncTextureUploader*> asyncDetilerFast{nullptr};
    std::atomic<bool> asyncDetilerAttempted{false};
    std::atomic<UINT64> asyncDetilerSerial{0ull};

    std::shared_ptr<UmaTextureAheadUploader> aheadCopy;
    std::atomic<UmaTextureAheadUploader*> aheadCopyFast{nullptr};
    std::atomic<bool> aheadCopyAttempted{false};
    std::atomic<UINT64> aheadCopySerial{0ull};
};

class TranslatedAsyncUploadManager final {
public:
    static TranslatedAsyncUploadManager& Instance() noexcept
    {
        static TranslatedAsyncUploadManager* s_mgr = new TranslatedAsyncUploadManager();
        return *s_mgr;
    }

    std::shared_ptr<TranslatedUploaderSlot> GetOrCreateSlot(
        const pc_compat::ScarlettUmaUploader* owner) noexcept
    {
        if (!owner) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = slots_.find(owner);
        if (it != slots_.end()) {
            return it->second;
        }
        try {
            auto slot = std::make_shared<TranslatedUploaderSlot>();
            slots_.emplace(owner, slot);
            activeCount_.store(static_cast<uint32_t>(slots_.size()), std::memory_order_release);
            return slot;
        } catch (...) {
            return nullptr;
        }
    }

    void ReleaseOwner(const pc_compat::ScarlettUmaUploader* owner) noexcept
    {
        if (!owner) {
            return;
        }
        std::shared_ptr<TranslatedUploaderSlot> removed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = slots_.find(owner);
            if (it == slots_.end()) {
                return;
            }
            removed = std::move(it->second);
            slots_.erase(it);
            activeCount_.store(static_cast<uint32_t>(slots_.size()), std::memory_order_release);
        }
        if (removed && !IsDllShutdownInProgress()) {
            std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> det;
            std::shared_ptr<UmaTextureAheadUploader> copy;
            {
                std::lock_guard<std::mutex> ilock(removed->initMutex);
                removed->asyncDetilerFast.store(nullptr, std::memory_order_release);
                removed->aheadCopyFast.store(nullptr, std::memory_order_release);
                removed->asyncDetilerSerial.store(0ull, std::memory_order_release);
                removed->aheadCopySerial.store(0ull, std::memory_order_release);
                det = std::move(removed->asyncDetiler);
                copy = std::move(removed->aheadCopy);
            }
            if (det) {
                det->Shutdown();
            }
            if (copy) {
                copy->Shutdown();
            }
            if (activeCount_.load(std::memory_order_acquire) == 0u) {
                UmaTextureBackgroundHasher::Instance().DrainAndClear();
            }
        }
    }

    void SnapshotSlots(
        std::array<std::shared_ptr<TranslatedUploaderSlot>, 4u>& inlineSlots,
        size_t& outInlineCount,
        std::vector<std::shared_ptr<TranslatedUploaderSlot>>& overflowSlots) noexcept
    {
        outInlineCount = 0u;
        overflowSlots.clear();
        if (activeCount_.load(std::memory_order_acquire) == 0u) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& kv : slots_) {
            if (!kv.second) {
                continue;
            }
            if (outInlineCount < inlineSlots.size()) {
                inlineSlots[outInlineCount++] = kv.second;
            } else {
                try {
                    overflowSlots.push_back(kv.second);
                } catch (...) {
                }
            }
        }
    }

    void ShutdownAll() noexcept
    {
        std::vector<std::shared_ptr<TranslatedUploaderSlot>> all;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            try {
                all.reserve(slots_.size());
                for (auto& kv : slots_) {
                    if (kv.second) {
                        all.push_back(std::move(kv.second));
                    }
                }
            } catch (...) {
            }
            slots_.clear();
            activeCount_.store(0u, std::memory_order_release);
        }
        if (IsDllShutdownInProgress()) {
            return;
        }
        for (auto& slot : all) {
            std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> det;
            std::shared_ptr<UmaTextureAheadUploader> copy;
            {
                std::lock_guard<std::mutex> ilock(slot->initMutex);
                slot->asyncDetilerFast.store(nullptr, std::memory_order_release);
                slot->aheadCopyFast.store(nullptr, std::memory_order_release);
                slot->asyncDetilerSerial.store(0ull, std::memory_order_release);
                slot->aheadCopySerial.store(0ull, std::memory_order_release);
                det = std::move(slot->asyncDetiler);
                copy = std::move(slot->aheadCopy);
            }
            if (det) {
                det->Shutdown();
            }
            if (copy) {
                copy->Shutdown();
            }
        }
    }

private:
    TranslatedAsyncUploadManager() noexcept = default;

    std::mutex mutex_;
    std::unordered_map<const pc_compat::ScarlettUmaUploader*, std::shared_ptr<TranslatedUploaderSlot>> slots_;
    std::atomic<uint32_t> activeCount_{0u};
};

struct TranslatedSubresourceRun {
    UINT firstSubresource = 0u;
    UINT subresourceCount = 0u;
    UINT64 syntheticBaseVa = 0ull;
    UINT64 totalBytes = 0ull;
};

struct ScannedTranslatedSubresource {
    UINT subresource = 0u;
    UINT mip = 0u;
    UINT slice = 0u;
    UINT64 origSpanVa = 0ull;
    UINT64 resolvedSpanVa = 0ull;
    UINT64 syntheticBaseVa = 0ull;
    UINT64 spanBytes = 0ull;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    bool hasDigest = false;
};

struct DeclinedTranslatedScanCache {
    bool valid = false;
    const pc_compat::ScarlettUmaUploader* owner = nullptr;
    ID3D12Resource* destTexture = nullptr;
    const void* cpuSrc = nullptr;
    bool skipIfAllZero = false;
    TextureDedupDescKey descKey{};
    SubresourceMutationSnapshot genBefore{};
    std::vector<ScannedTranslatedSubresource> scanned;
    UINT64 totalBytes = 0ull;
    UINT totalNativeSubresources = 0u;
};

thread_local DeclinedTranslatedScanCache g_tlDeclinedTranslatedScan{};

bool BuildRunsFromScannedSubresources(
    std::span<const ScannedTranslatedSubresource> scanned,
    std::span<const uint8_t> skipFlags,
    std::vector<TranslatedSubresourceRun>& outRuns,
    UINT64& outTotalBytes,
    UINT& outIncludedCount) noexcept
{
    outRuns.clear();
    outTotalBytes = 0ull;
    outIncludedCount = 0u;
    for (size_t i = 0u; i < scanned.size(); ++i) {
        if (i < skipFlags.size() && skipFlags[i] != 0u) {
            continue;
        }
        const auto& s = scanned[i];
        if (s.spanBytes == 0ull || outTotalBytes > pc_compat::kMaxSingleUploadBytes - s.spanBytes) {
            return false;
        }
        outTotalBytes += s.spanBytes;
        ++outIncludedCount;
        try {
            if (!outRuns.empty() &&
                outRuns.back().firstSubresource + outRuns.back().subresourceCount == s.subresource &&
                outRuns.back().syntheticBaseVa == s.syntheticBaseVa) {
                outRuns.back().subresourceCount += 1u;
                outRuns.back().totalBytes += s.spanBytes;
            } else {
                outRuns.push_back(TranslatedSubresourceRun{
                    s.subresource, 1u, s.syntheticBaseVa, s.spanBytes});
            }
        } catch (...) {
            return false;
        }
    }
    return true;
}

bool EnsureCrossQueueOrderingBeforeSubmit(
    const DedupUploadTicket& ticket,
    SubresourceQueueKind targetKind,
    pc_compat::Rdna2AsyncTextureUploader* detiler,
    UINT64 detilerSerial,
    UmaTextureAheadUploader* copyUploader,
    UINT64 copySerial) noexcept
{
    if (!ticket.active) {
        return true;
    }
    if (targetKind == SubresourceQueueKind::AsyncDetile) {
        if (ticket.crossWaitCopySerial != 0ull &&
            ticket.crossWaitCopySerial == copySerial &&
            ticket.crossWaitCopyFence != 0ull &&
            copyUploader != nullptr &&
            detiler != nullptr) {
            ID3D12Fence* copyFence = copyUploader->GetCopyFence();
            const UINT64 copyCompleted = copyFence
                ? copyFence->GetCompletedValue()
                : copyUploader->GetCompletedFenceValue();
            if (copyFence && copyCompleted == UINT64_MAX) {
                return false;
            }
            if (copyCompleted < ticket.crossWaitCopyFence) {
                ID3D12CommandQueue* detQueue = detiler->GetCommandQueue();
                if (!detQueue || FAILED(copyUploader->QueueGpuWait(detQueue, ticket.crossWaitCopyFence))) {
                    return false;
                }
                UmaSubresourceDedupCache::Instance().NoteCrossQueueWait();
            }
        }
        return true;
    }
    if (targetKind == SubresourceQueueKind::AsyncCopy) {
        if (ticket.crossWaitDetileSerial != 0ull &&
            ticket.crossWaitDetileSerial == detilerSerial &&
            ticket.crossWaitDetileFence != 0ull &&
            detiler != nullptr &&
            copyUploader != nullptr) {
            ID3D12Fence* detFence = detiler->GetFence();
            const UINT64 detCompleted = detFence
                ? detFence->GetCompletedValue()
                : detiler->GetCompletedFenceValue();
            if (detFence && detCompleted == UINT64_MAX) {
                return false;
            }
            if (detCompleted < ticket.crossWaitDetileFence) {
                ID3D12CommandQueue* copyQueue = copyUploader->GetCopyQueue();
                if (!copyQueue || FAILED(detiler->QueueGpuWait(copyQueue, ticket.crossWaitDetileFence))) {
                    return false;
                }
                UmaSubresourceDedupCache::Instance().NoteCrossQueueWait();
            }
        }
        return true;
    }
    return true;
}

bool VerifySpanMappingUnchanged(const ScannedTranslatedSubresource& s) noexcept
{
    if (s.spanBytes == 0ull || s.resolvedSpanVa < 0x10000ull) {
        return false;
    }
    const auto checkVa = [&](UINT64 candidateVa) noexcept -> bool {
        if (candidateVa < 0x10000ull || s.spanBytes > UINT64_MAX - candidateVa) {
            return false;
        }
        const auto p = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
            candidateVa, static_cast<size_t>(s.spanBytes));
        if (!p.readable) {
            return false;
        }
        const UINT64 curResolved = p.cpuVa ? p.cpuVa : candidateVa;
        return curResolved == s.resolvedSpanVa;
    };
    if (s.origSpanVa != 0ull && checkVa(s.origSpanVa)) {
        return true;
    }
    if (s.origSpanVa != 0ull) {
        const UINT64 aliasSpanVa = pc_compat::TranslateScarlettUmaAlias(s.origSpanVa);
        if (aliasSpanVa != 0ull && aliasSpanVa != s.origSpanVa && checkVa(aliasSpanVa)) {
            return true;
        }
        uint64_t poolAPage = 0ull;
        uint64_t poolBPage = 0ull;
        if (pc_compat::ResolveStreamingPoolPeerPages(s.origSpanVa, poolAPage, poolBPage)) {
            const UINT64 inPageOff = s.origSpanVa & 0xFFFFull;
            if (poolBPage != 0ull && (poolBPage + inPageOff) != s.origSpanVa &&
                checkVa(poolBPage + inPageOff)) {
                return true;
            }
            if (poolAPage != 0ull && (poolAPage + inPageOff) != s.origSpanVa &&
                checkVa(poolAPage + inPageOff)) {
                return true;
            }
        }
    }
    return false;
}

bool VerifySkippedSubresourcesClean(
    ID3D12Resource* tex,
    const DedupUploadTicket& ticket,
    const SubresourceMutationSnapshot& genBefore,
    std::span<const ScannedTranslatedSubresource> scanned,
    std::span<const uint8_t> skipFlags) noexcept
{
    if (!tex || !ticket.active || ticket.concurrentConflict) {
        return false;
    }
    if (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(tex, 0ull, UINT64_MAX)) {
        return false;
    }
    if (!UmaSubresourceDedupCache::Instance().VerifyTicketClean(ticket)) {
        return false;
    }
    const SubresourceMutationSnapshot genAfter =
        CaptureSubresourceMutationSnapshot(tex, genBefore.evictionEpoch);
    if (genAfter.targetedInvGen != genBefore.targetedInvGen) {
        return false;
    }
    if (genAfter.xmemMapGen != genBefore.xmemMapGen) {
        for (size_t i = 0u; i < scanned.size(); ++i) {
            if (i < skipFlags.size() && skipFlags[i] != 0u) {
                if (!VerifySpanMappingUnchanged(scanned[i])) {
                    return false;
                }
            }
        }
    }
    if (genAfter.dsEpoch != genBefore.dsEpoch) {
        for (size_t i = 0u; i < scanned.size(); ++i) {
            if (i < skipFlags.size() && skipFlags[i] != 0u) {
                const auto& s = scanned[i];
                if (IsSpanXcrdapiDirtySince(
                        s.origSpanVa, s.resolvedSpanVa, s.spanBytes, genBefore.dsEpoch)) {
                    return false;
                }
            }
        }
    }
    return true;
}

std::optional<HRESULT> CheckTranslatedUploadSkips(
    ID3D12Resource& texture,
    const DedupUploadTicket& ticket,
    const SubresourceMutationSnapshot& genBefore,
    std::span<const ScannedTranslatedSubresource> scanned,
    std::span<const uint8_t> skipFlags,
    size_t skippedCount,
    UINT64 skippedBytes,
    bool allSkipped) noexcept
{
    if (skippedCount == 0u) {
        return std::nullopt;
    }

    auto& dedup = UmaSubresourceDedupCache::Instance();
    if (!VerifySkippedSubresourcesClean(&texture, ticket, genBefore, scanned, skipFlags)) {
        dedup.NoteGuardAbort();
        dedup.Invalidate(&texture);
        if (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
                &texture, 0ull, UINT64_MAX)) {
            return S_FALSE;
        }
        // Let the fallback resolve the current mappings before rebuilding its upload plan.
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (allSkipped) {
        dedup.NoteSkipped(static_cast<UINT64>(skippedCount), skippedBytes, /*wholeTexture=*/true);
        UmaTextureBackgroundHasher::Instance().NoteDedupSkippedUpload();
        return S_OK;
    }
    return std::nullopt;
}

void EnqueueTranslatedBackgroundFullHash(
    ID3D12Resource& destTexture,
    const pc_compat::ScarlettTextureLayout& layout,
    const D3D12_RESOURCE_DESC& nativeDesc,
    const void* origCpuSrc,
    std::span<const TranslatedSubresourceRun> runs,
    UINT64 totalSubBytes) noexcept
{
    if (!IsTextureHashBehindEnvEnabled() || runs.empty() || totalSubBytes == 0ull || !origCpuSrc) {
        return;
    }
    const UINT nativeMips = (std::max)(UINT{1u}, static_cast<UINT>(nativeDesc.MipLevels));
    std::array<BackgroundTexHashSpan, 16u> inlineSpans{};
    std::vector<BackgroundTexHashSpan> heapSpans;
    size_t spanCount = 0u;
    for (const auto& run : runs) {
        for (UINT i = 0u; i < run.subresourceCount; ++i) {
            const UINT sub = run.firstSubresource + i;
            const UINT mip = sub % nativeMips;
            const UINT slice = layout.volume ? 0u : (sub / nativeMips);
            if (mip >= layout.mipLevels || mip >= std::size(layout.mips)) {
                continue;
            }
            const UINT64 spanBytes = ComputeUmaMipSliceReadBytes(layout, mip);
            if (spanBytes == 0ull) {
                continue;
            }
            if (slice > 0u &&
                static_cast<UINT64>(layout.arrayStrideBytes) > UINT64_MAX / static_cast<UINT64>(slice)) {
                continue;
            }
            const UINT64 sliceOff =
                static_cast<UINT64>(slice) * static_cast<UINT64>(layout.arrayStrideBytes);
            const UINT64 mipOff = static_cast<UINT64>(layout.mips[mip].offsetBytes);
            if (mipOff > UINT64_MAX - sliceOff) {
                continue;
            }
            const UINT64 off = sliceOff + mipOff;
            if (off > UINT64_MAX - run.syntheticBaseVa) {
                continue;
            }
            const UINT64 cpuAddr = run.syntheticBaseVa + off;
            if (spanCount < inlineSpans.size() && heapSpans.empty()) {
                inlineSpans[spanCount++] = BackgroundTexHashSpan{cpuAddr, spanBytes};
            } else {
                try {
                    if (heapSpans.empty()) {
                        heapSpans.assign(inlineSpans.begin(), inlineSpans.begin() + spanCount);
                    }
                    heapSpans.push_back(BackgroundTexHashSpan{cpuAddr, spanBytes});
                } catch (...) {
                    return;
                }
            }
        }
    }
    const auto spanView = heapSpans.empty()
        ? std::span<const BackgroundTexHashSpan>(inlineSpans.data(), spanCount)
        : std::span<const BackgroundTexHashSpan>(heapSpans.data(), heapSpans.size());
    if (spanView.empty()) {
        return;
    }
    const UINT64 origBaseVa = static_cast<UINT64>(reinterpret_cast<uintptr_t>(origCpuSrc));
    const UINT64 dsEpoch =
        pc_compat::srv_backing::XcrdapiDirtyRangeTracker::Instance().CurrentEpoch();
    const UINT64 xmemGen = QueryXMemMappingGeneration();
    static_cast<void>(UmaTextureBackgroundHasher::Instance().EnqueueFullHashCheck(
        &destTexture, origBaseVa, totalSubBytes, spanView,
        xmemGen + dsEpoch, dsEpoch, /*commitAsBaseline=*/true));
}

HRESULT ValidateAndScanTranslatedSubresources(
    const pc_compat::ScarlettTextureLayout& layout,
    const D3D12_RESOURCE_DESC& nativeDesc,
    const void* cpuSrc,
    bool skipIfAllZero,
    bool computeSubresourceDigests,
    std::vector<ScannedTranslatedSubresource>& outScanned,
    UINT64& outTotalBytes,
    UINT& outTotalNativeSubresources) noexcept
{
    outScanned.clear();
    outTotalBytes = 0ull;
    outTotalNativeSubresources = 0u;
    if (!cpuSrc) {
        return E_POINTER;
    }
    const UINT nativeMips = static_cast<UINT>(nativeDesc.MipLevels);
    const UINT nativeSlices = layout.volume ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
    if (nativeMips == 0u || nativeSlices == 0u ||
        nativeMips > layout.mipLevels || nativeSlices > layout.slices) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (nativeSlices > UINT_MAX / nativeMips) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const UINT totalNativeSubresources = nativeMips * nativeSlices;
    outTotalNativeSubresources = totalNativeSubresources;

    const UINT64 origBaseVa = static_cast<UINT64>(reinterpret_cast<uintptr_t>(cpuSrc));
    UINT64 activeBaseVa = origBaseVa;
    bool anyNonZero = !skipIfAllZero;
    UINT64 totalBytes = 0ull;

    const auto tryProbeCandidate = [](UINT64 candidateVa, UINT64 spanBytes,
                                      pc_compat::uma_upload::UmaRangeProbeResult& outProbe,
                                      UINT64& outUsedVa) noexcept -> bool {
        if (candidateVa < 0x10000ull || spanBytes > UINT64_MAX - candidateVa) {
            return false;
        }
        const auto p = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
            candidateVa, static_cast<size_t>(spanBytes));
        if (p.readable) {
            outProbe = p;
            outUsedVa = candidateVa;
            return true;
        }
        return false;
    };

    for (UINT slice = 0u; slice < nativeSlices; ++slice) {
        if (slice > 0u && layout.arrayStrideBytes > SIZE_MAX / static_cast<size_t>(slice)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        const size_t sliceOff = static_cast<size_t>(slice) * layout.arrayStrideBytes;
        for (UINT mip = 0u; mip < nativeMips; ++mip) {
            const auto& m = layout.mips[mip];
            if (m.offsetBytes > SIZE_MAX - sliceOff) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            const UINT64 off = static_cast<UINT64>(m.offsetBytes + sliceOff);
            const UINT64 spanBytes = ComputeUmaMipSliceReadBytes(layout, mip);
            if (spanBytes == 0ull || spanBytes > pc_compat::kMaxSingleUploadBytes) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (off > UINT64_MAX - origBaseVa) {
                continue;
            }
            const UINT64 origSpanVa = origBaseVa + off;
            pc_compat::uma_upload::UmaRangeProbeResult probe{};
            UINT64 usedSpanVa = 0ull;
            bool readable = false;

            // Fast path: try current active base first, then original VA.
            if (activeBaseVa != origBaseVa && off <= UINT64_MAX - activeBaseVa) {
                readable = tryProbeCandidate(activeBaseVa + off, spanBytes, probe, usedSpanVa);
            }
            if (!readable) {
                readable = tryProbeCandidate(origSpanVa, spanBytes, probe, usedSpanVa);
            }
            // Per-subresource UMA alias lookup (handles resident tail mips when mip 0 is unmapped).
            if (!readable) {
                const UINT64 aliasSpanVa = pc_compat::TranslateScarlettUmaAlias(origSpanVa);
                if (aliasSpanVa != 0ull && aliasSpanVa != origSpanVa) {
                    readable = tryProbeCandidate(aliasSpanVa, spanBytes, probe, usedSpanVa);
                }
            }
            // Streaming Pool A / Pool B peer lookup (e.g. GpuOnly subresources mapped in Pool B).
            if (!readable) {
                uint64_t poolAPage = 0ull;
                uint64_t poolBPage = 0ull;
                if (pc_compat::ResolveStreamingPoolPeerPages(origSpanVa, poolAPage, poolBPage)) {
                    const UINT64 inPageOff = origSpanVa & 0xFFFFull;
                    if (poolBPage != 0ull && (poolBPage + inPageOff) != origSpanVa) {
                        readable = tryProbeCandidate(poolBPage + inPageOff, spanBytes, probe, usedSpanVa);
                    }
                    if (!readable && poolAPage != 0ull && (poolAPage + inPageOff) != origSpanVa) {
                        readable = tryProbeCandidate(poolAPage + inPageOff, spanBytes, probe, usedSpanVa);
                    }
                }
            }
            if (!readable) {
                continue;
            }
            const UINT64 resolvedSpanVa = probe.cpuVa ? probe.cpuVa : usedSpanVa;
            if (resolvedSpanVa < off) {
                continue;
            }
            const UINT64 subSyntheticBase = resolvedSpanVa - off;
            activeBaseVa = subSyntheticBase;
            uint64_t digestLo = 0ull;
            uint64_t digestHi = 0ull;
            bool hasDigest = false;
            if (computeSubresourceDigests) {
                bool spanNonZero = false;
                if (!ComputeSubresourceDigestGuarded(
                        resolvedSpanVa, spanBytes, digestLo, digestHi, spanNonZero)) {
                    continue;
                }
                hasDigest = true;
                if (spanNonZero) {
                    anyNonZero = true;
                }
            } else if (!anyNonZero) {
                bool spanNonZero = false;
                if (!pc_compat::uma_upload_detail::ScanUmaBytesGuarded(
                        reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(resolvedSpanVa)),
                        static_cast<SIZE_T>(spanBytes),
                        spanNonZero)) {
                    continue;
                }
                if (spanNonZero) {
                    anyNonZero = true;
                }
            }
            if (totalBytes > pc_compat::kMaxSingleUploadBytes - spanBytes) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            totalBytes += spanBytes;
            const UINT sub = slice * nativeMips + mip;
            try {
                outScanned.push_back(ScannedTranslatedSubresource{
                    sub, mip, slice, origSpanVa, resolvedSpanVa, subSyntheticBase,
                    spanBytes, digestLo, digestHi, hasDigest});
            } catch (...) {
                return E_OUTOFMEMORY;
            }
        }
    }

    if (outScanned.empty()) {
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }
    if (skipIfAllZero && !anyNonZero) {
        return S_FALSE;
    }
    outTotalBytes = totalBytes;
    return S_OK;
}

std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> GetOrCreateTranslatedAsyncDetiler(
    TranslatedUploaderSlot& slot,
    ID3D12Device* device) noexcept
{
    if (!device) {
        return nullptr;
    }
    if (!slot.asyncDetilerFast.load(std::memory_order_acquire) &&
        slot.asyncDetilerAttempted.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(slot.initMutex);
    if (slot.asyncDetiler) {
        return slot.asyncDetiler;
    }
    if (slot.asyncDetilerAttempted.load(std::memory_order_relaxed)) {
        return nullptr;
    }
    pc_compat::Rdna2AsyncTextureUploader::Options opts{};
    opts.preferredQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    opts.allowDirectFallback = true;
    opts.ringSize = pc_compat::Rdna2AsyncTextureUploader::kMaxRingSize;
    opts.queuePriority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    opts.coalesceWindowUs = 0u;
    auto created = pc_compat::Rdna2AsyncTextureUploader::Create(device, opts);
    if (created && created->IsReady()) {
        slot.asyncDetiler = std::move(created);
        slot.asyncDetilerFast.store(slot.asyncDetiler.get(), std::memory_order_release);
        slot.asyncDetilerSerial.store(
            g_nextAsyncQueueSerial.fetch_add(1ull, std::memory_order_relaxed),
            std::memory_order_release);
    }
    slot.asyncDetilerAttempted.store(true, std::memory_order_release);
    return slot.asyncDetiler;
}

std::shared_ptr<UmaTextureAheadUploader> GetOrCreateTranslatedAheadCopy(
    TranslatedUploaderSlot& slot,
    ID3D12Device* device) noexcept
{
    if (!device) {
        return nullptr;
    }
    if (!slot.aheadCopyFast.load(std::memory_order_acquire) &&
        slot.aheadCopyAttempted.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(slot.initMutex);
    if (slot.aheadCopy) {
        return slot.aheadCopy;
    }
    if (slot.aheadCopyAttempted.load(std::memory_order_relaxed)) {
        return nullptr;
    }
    auto created = UmaTextureAheadUploader::Create(device);
    if (created && created->IsReady()) {
        slot.aheadCopy = std::move(created);
        slot.aheadCopyFast.store(slot.aheadCopy.get(), std::memory_order_release);
        slot.aheadCopySerial.store(
            slot.aheadCopy->GetUploaderSerial(),
            std::memory_order_release);
    }
    slot.aheadCopyAttempted.store(true, std::memory_order_release);
    return slot.aheadCopy;
}

bool IsTranslatedTextureAsyncUploadSafe(
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_RESOURCE_DESC& scarlettDesc) noexcept
{
    if (nativeDesc.SampleDesc.Count > 1u || scarlettDesc.SampleDesc.Count > 1u) {
        return false;
    }
    constexpr UINT kNativeDisallowedFlags =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    constexpr UINT kScarlettDisallowedFlags =
        kNativeDisallowedFlags |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if ((static_cast<UINT>(nativeDesc.Flags) & kNativeDisallowedFlags) != 0u ||
        (static_cast<UINT>(scarlettDesc.Flags) & kScarlettDisallowedFlags) != 0u) {
        return false;
    }
    return true;
}

HRESULT TranslatedTrySubmitAsyncGpuDetile(
    const pc_compat::ScarlettUmaUploader* owner,
    ID3D12Device* device,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const pc_compat::ScarlettTextureLayout& layout,
    const void* cpuSrc,
    bool skipIfAllZero,
    UINT64* outBytesUploaded) noexcept
{
    g_tlDeclinedTranslatedScan.valid = false;
    if (outBytesUploaded) {
        *outBytesUploaded = 0ull;
    }
    if (!owner || !device || !IsAsyncDetileEnvEnabled() || !pc_compat::Rdna2DetileCs::IsEnvEnabled()) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    // Never clobber textures already written by GPU work (RTV/DSV/UAV/CopyDest).
    if (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
            &destTexture, 0ull, UINT64_MAX)) {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return S_FALSE;
    }
    if ((!layout.volume && !layout.pattern2d) || (layout.volume && !layout.pattern3d)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const D3D12_RESOURCE_DESC nativeDesc = destTexture.GetDesc();
    if (!IsTranslatedTextureAsyncUploadSafe(nativeDesc, scarlettDesc)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool canDedup = IsSafeAsyncTextureDescForDedup(nativeDesc, scarlettDesc, layout);
    const TextureDedupDescKey descKey = MakeTextureDedupDescKey(nativeDesc, scarlettDesc, layout);
    const SubresourceMutationSnapshot genBefore = canDedup
        ? CaptureSubresourceMutationSnapshot(&destTexture, 0ull)
        : SubresourceMutationSnapshot{};

    std::vector<ScannedTranslatedSubresource> scanned;
    UINT64 totalSubBytes = 0ull;
    UINT totalNativeSubresources = 0u;
    const HRESULT scanHr = ValidateAndScanTranslatedSubresources(
        layout, nativeDesc, cpuSrc, skipIfAllZero, canDedup,
        scanned, totalSubBytes, totalNativeSubresources);
    if (scanHr != S_OK) {
        return scanHr;
    }

    const auto stashScanForCopyFallback = [&]() noexcept {
        if (!canDedup || scanned.empty()) {
            return;
        }
        try {
            g_tlDeclinedTranslatedScan.valid = true;
            g_tlDeclinedTranslatedScan.owner = owner;
            g_tlDeclinedTranslatedScan.destTexture = &destTexture;
            g_tlDeclinedTranslatedScan.cpuSrc = cpuSrc;
            g_tlDeclinedTranslatedScan.skipIfAllZero = skipIfAllZero;
            g_tlDeclinedTranslatedScan.descKey = descKey;
            g_tlDeclinedTranslatedScan.genBefore = genBefore;
            g_tlDeclinedTranslatedScan.scanned = std::move(scanned);
            g_tlDeclinedTranslatedScan.totalBytes = totalSubBytes;
            g_tlDeclinedTranslatedScan.totalNativeSubresources = totalNativeSubresources;
        } catch (...) {
            g_tlDeclinedTranslatedScan.valid = false;
        }
    };

    const UINT64 minGpuBytes = pc_compat::Rdna2DetileCs::DefaultMinGpuDetileBytes();
    if (totalSubBytes < minGpuBytes) {
        stashScanForCopyFallback();
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto slot = TranslatedAsyncUploadManager::Instance().GetOrCreateSlot(owner);
    if (!slot) {
        stashScanForCopyFallback();
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto asyncDetiler = GetOrCreateTranslatedAsyncDetiler(*slot, device);
    if (!asyncDetiler || !asyncDetiler->IsReady()) {
        stashScanForCopyFallback();
        return DXGI_ERROR_UNSUPPORTED;
    }
    const UINT64 detileSerial = slot->asyncDetilerSerial.load(std::memory_order_acquire);
    std::shared_ptr<UmaTextureAheadUploader> peerCopy;
    UINT64 peerCopySerial = 0ull;
    if (slot->aheadCopyFast.load(std::memory_order_acquire) != nullptr) {
        std::lock_guard<std::mutex> ilock(slot->initMutex);
        peerCopy = slot->aheadCopy;
        peerCopySerial = slot->aheadCopySerial.load(std::memory_order_acquire);
    }

    DedupUploadTicket ticket{};
    ScopedDedupTicket ticketGuard(ticket);
    std::vector<uint8_t> skipFlags;
    UINT64 skippedBytes = 0ull;
    size_t skippedCount = 0u;
    if (canDedup) {
        std::vector<DedupSubresourceCandidate> candidates;
        try {
            candidates.reserve(scanned.size());
            for (const auto& s : scanned) {
                candidates.push_back(DedupSubresourceCandidate{
                    s.subresource, s.spanBytes, s.digestLo, s.digestHi, s.hasDigest});
            }
        } catch (...) {
            candidates.clear();
        }
        if (!candidates.empty()) {
            SubresourceQueueContext qCtx{};
            qCtx.targetKind = SubresourceQueueKind::AsyncDetile;
            qCtx.detileSerial = detileSerial;
            qCtx.detileUploader = asyncDetiler.get();
            qCtx.copySerial = peerCopySerial;
            qCtx.copyUploader = peerCopy.get();
            qCtx.evictionEpoch = 0ull;
            static_cast<void>(UmaSubresourceDedupCache::Instance().BeginPlan(
                &destTexture, descKey, totalNativeSubresources,
                candidates, genBefore, qCtx,
                ticket, skipFlags, skippedBytes, skippedCount));
        }
    }

    std::vector<TranslatedSubresourceRun> dirtyRuns;
    UINT64 dirtyBytes = 0ull;
    UINT dirtySubCount = 0u;
    if (!BuildRunsFromScannedSubresources(scanned, skipFlags, dirtyRuns, dirtyBytes, dirtySubCount)) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (const auto result = CheckTranslatedUploadSkips(
            destTexture, ticket, genBefore, scanned, skipFlags,
            skippedCount, skippedBytes, dirtyRuns.empty())) {
        return *result;
    }

    if (dirtyBytes < minGpuBytes) {
        UmaSubresourceDedupCache::Instance().ReleaseUploadTicket(ticket);
        stashScanForCopyFallback();
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (ticket.active &&
        !EnsureCrossQueueOrderingBeforeSubmit(
            ticket, SubresourceQueueKind::AsyncDetile,
            asyncDetiler.get(), detileSerial, peerCopy.get(), peerCopySerial)) {
        UmaSubresourceDedupCache::Instance().NoteGuardAbort();
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return DXGI_ERROR_UNSUPPORTED;
    }

    const bool submitWhole = (dirtySubCount == totalNativeSubresources && dirtyRuns.size() == 1u);

    std::vector<pc_compat::Rdna2AsyncTextureUploader::TextureUploadJob> jobs;
    try {
        jobs.reserve(dirtyRuns.size());
        for (const auto& run : dirtyRuns) {
            pc_compat::Rdna2AsyncTextureUploader::TextureUploadJob job{};
            job.destTexture = &destTexture;
            job.scarlettDesc = &scarlettDesc;
            job.cpuSrc = reinterpret_cast<const void*>(static_cast<uintptr_t>(run.syntheticBaseVa));
            job.currentState = D3D12_RESOURCE_STATE_COMMON;
            job.firstSubresource = submitWhole ? 0u : run.firstSubresource;
            job.subresourceCount = submitWhole ? UINT_MAX : run.subresourceCount;
            job.skipRangeValidation = true;
            job.precomputedLayout = &layout;
            job.minBytesThreshold = submitWhole ? minGpuBytes : 1ull;
            job.precomputedNativeDesc = &nativeDesc;
            jobs.push_back(job);
        }
    } catch (...) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    UINT64 fenceVal = 0ull;
    std::vector<HRESULT> jobHrs;
    const LoadUnpacedState loadState = QueryLoadUnpacedState(nullptr, false);
    asyncDetiler->SetUnpacedLoadingMode(loadState.unpacedActive);
    const HRESULT submitHr = asyncDetiler->SubmitBatch(
        std::span<const pc_compat::Rdna2AsyncTextureUploader::TextureUploadJob>(jobs.data(), jobs.size()),
        [](const pc_compat::Rdna2AsyncTextureUploader::BatchCompletion& comp) noexcept {
            if (SUCCEEDED(comp.batchResult) && comp.succeededJobs > 0u) {
                GlobalUmaMaterialTelemetry().asyncDetileCompleted.fetch_add(
                    1ull, std::memory_order_relaxed);
            }
        },
        &fenceVal,
        &jobHrs);
    bool allJobsOk = SUCCEEDED(submitHr) && fenceVal != 0ull && jobHrs.size() == jobs.size();
    if (allJobsOk) {
        for (HRESULT hr : jobHrs) {
            if (hr != S_OK) {
                allJobsOk = false;
                break;
            }
        }
    }
    if (allJobsOk) {
        GlobalUmaMaterialTelemetry().asyncDetileSubmitted.fetch_add(1ull, std::memory_order_relaxed);
        GlobalUmaDetileTelemetry().gpuHits.fetch_add(1ull, std::memory_order_relaxed);
        static_cast<void>(asyncDetiler->PollCompleted());
        if (canDedup && ticket.active) {
            const SubresourceMutationSnapshot genAfter =
                CaptureSubresourceMutationSnapshot(&destTexture, 0ull);
            const bool gpuWrittenAfter =
                pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
                    &destTexture, 0ull, UINT64_MAX);
            if (gpuWrittenAfter || genAfter.targetedInvGen != genBefore.targetedInvGen) {
                UmaSubresourceDedupCache::Instance().NoteGuardAbort();
                UmaSubresourceDedupCache::Instance().RecordPartialFenceAndInvalidate(
                    ticket, SubresourceQueueKind::AsyncDetile, detileSerial, fenceVal);
            } else {
                const bool globalMapUnchanged = (genAfter.xmemMapGen == genBefore.xmemMapGen);
                std::vector<DedupSubresourceCommit> commits;
                try {
                    commits.reserve(dirtySubCount);
                    for (size_t i = 0u; i < scanned.size(); ++i) {
                        if (i < skipFlags.size() && skipFlags[i] != 0u) {
                            continue;
                        }
                        const auto& s = scanned[i];
                        const bool dsDirty =
                            (genAfter.dsEpoch != genBefore.dsEpoch) &&
                            IsSpanXcrdapiDirtySince(
                                s.origSpanVa, s.resolvedSpanVa, s.spanBytes, genBefore.dsEpoch);
                        const bool spanMapStable =
                            globalMapUnchanged || VerifySpanMappingUnchanged(s);
                        const bool subClean = spanMapStable && s.hasDigest && !dsDirty;
                        if (!subClean) {
                            UmaSubresourceDedupCache::Instance().NoteGuardAbort();
                        }
                        commits.push_back(DedupSubresourceCommit{
                            s.subresource, s.spanBytes, s.digestLo, s.digestHi, subClean});
                    }
                } catch (...) {
                    commits.clear();
                }
                if (!commits.empty()) {
                    UmaSubresourceDedupCache::Instance().CommitUploaded(
                        ticket, SubresourceQueueKind::AsyncDetile, detileSerial,
                        asyncDetiler->GetFence(), fenceVal, genBefore,
                        totalNativeSubresources, commits);
                } else {
                    UmaSubresourceDedupCache::Instance().RecordPartialFenceAndInvalidate(
                        ticket, SubresourceQueueKind::AsyncDetile, detileSerial, fenceVal);
                }
                UmaSubresourceDedupCache::Instance().NoteUploaded(dirtySubCount);
                if (skippedCount > 0u) {
                    UmaSubresourceDedupCache::Instance().NoteSkipped(
                        static_cast<UINT64>(skippedCount), skippedBytes, /*wholeTexture=*/false);
                }
            }
        } else {
            EnqueueTranslatedBackgroundFullHash(
                destTexture, layout, nativeDesc, cpuSrc, dirtyRuns, dirtyBytes);
        }
        if (outBytesUploaded) {
            *outBytesUploaded = dirtyBytes;
        }
        return S_OK;
    }
    if (canDedup && ticket.active && SUCCEEDED(submitHr) && fenceVal != 0ull) {
        UmaSubresourceDedupCache::Instance().RecordPartialFenceAndInvalidate(
            ticket, SubresourceQueueKind::AsyncDetile, detileSerial, fenceVal);
    }
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT TranslatedTrySubmitAsyncCopy(
    const pc_compat::ScarlettUmaUploader* owner,
    ID3D12Device* device,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const pc_compat::ScarlettTextureLayout& layout,
    const void* cpuSrc,
    bool skipIfAllZero,
    UINT64* outBytesUploaded) noexcept
{
    if (outBytesUploaded) {
        *outBytesUploaded = 0ull;
    }
    // Always consume any stashed scan from an immediately preceding declined GPU detile call.
    DeclinedTranslatedScanCache stashed{};
    if (g_tlDeclinedTranslatedScan.valid) {
        stashed = std::move(g_tlDeclinedTranslatedScan);
        g_tlDeclinedTranslatedScan.valid = false;
        g_tlDeclinedTranslatedScan.scanned.clear();
    }
    if (!owner || !device || (!IsAheadPreUploadEnvEnabled() && !IsAsyncDetileEnvEnabled())) {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return DXGI_ERROR_UNSUPPORTED;
    }
    // Never clobber textures already written by GPU work (RTV/DSV/UAV/CopyDest).
    if (pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
            &destTexture, 0ull, UINT64_MAX)) {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return S_FALSE;
    }
    const D3D12_RESOURCE_DESC nativeDesc = destTexture.GetDesc();
    if (!IsTranslatedTextureAsyncUploadSafe(nativeDesc, scarlettDesc)) {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool canDedup = IsSafeAsyncTextureDescForDedup(nativeDesc, scarlettDesc, layout);
    const TextureDedupDescKey descKey = MakeTextureDedupDescKey(nativeDesc, scarlettDesc, layout);
    SubresourceMutationSnapshot genBefore{};
    std::vector<ScannedTranslatedSubresource> scanned;
    UINT64 totalSubBytes = 0ull;
    UINT totalNativeSubresources = 0u;
    bool reusedStashedScan = false;
    if (canDedup &&
        stashed.valid &&
        stashed.owner == owner &&
        stashed.destTexture == &destTexture &&
        stashed.cpuSrc == cpuSrc &&
        stashed.skipIfAllZero == skipIfAllZero &&
        stashed.descKey == descKey &&
        !stashed.scanned.empty()) {
        const SubresourceMutationSnapshot curSnap =
            CaptureSubresourceMutationSnapshot(&destTexture, 0ull);
        bool stashedMappingsStable = (curSnap.xmemMapGen == stashed.genBefore.xmemMapGen);
        if (!stashedMappingsStable &&
            curSnap.targetedInvGen == stashed.genBefore.targetedInvGen &&
            curSnap.dsEpoch == stashed.genBefore.dsEpoch) {
            stashedMappingsStable = true;
            for (const auto& s : stashed.scanned) {
                if (!VerifySpanMappingUnchanged(s)) {
                    stashedMappingsStable = false;
                    break;
                }
            }
        }
        if (stashedMappingsStable &&
            curSnap.targetedInvGen == stashed.genBefore.targetedInvGen &&
            curSnap.dsEpoch == stashed.genBefore.dsEpoch) {
            genBefore = stashed.genBefore;
            scanned = std::move(stashed.scanned);
            totalSubBytes = stashed.totalBytes;
            totalNativeSubresources = stashed.totalNativeSubresources;
            reusedStashedScan = true;
        }
    }
    if (!reusedStashedScan) {
        if (canDedup) {
            genBefore = CaptureSubresourceMutationSnapshot(&destTexture, 0ull);
        }
        const HRESULT scanHr = ValidateAndScanTranslatedSubresources(
            layout, nativeDesc, cpuSrc, skipIfAllZero, canDedup,
            scanned, totalSubBytes, totalNativeSubresources);
        if (scanHr != S_OK) {
            if (scanHr != S_FALSE) {
                UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
            }
            return scanHr;
        }
    }
    auto slot = TranslatedAsyncUploadManager::Instance().GetOrCreateSlot(owner);
    if (!slot) {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto aheadCopy = GetOrCreateTranslatedAheadCopy(*slot, device);
    if (!aheadCopy || !aheadCopy->IsReady()) {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const UINT64 copySerial = slot->aheadCopySerial.load(std::memory_order_acquire);
    std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> peerDetiler;
    UINT64 peerDetileSerial = 0ull;
    if (slot->asyncDetilerFast.load(std::memory_order_acquire) != nullptr) {
        std::lock_guard<std::mutex> ilock(slot->initMutex);
        peerDetiler = slot->asyncDetiler;
        peerDetileSerial = slot->asyncDetilerSerial.load(std::memory_order_acquire);
    }

    DedupUploadTicket ticket{};
    ScopedDedupTicket ticketGuard(ticket);
    std::vector<uint8_t> skipFlags;
    UINT64 skippedBytes = 0ull;
    size_t skippedCount = 0u;
    if (canDedup) {
        std::vector<DedupSubresourceCandidate> candidates;
        try {
            candidates.reserve(scanned.size());
            for (const auto& s : scanned) {
                candidates.push_back(DedupSubresourceCandidate{
                    s.subresource, s.spanBytes, s.digestLo, s.digestHi, s.hasDigest});
            }
        } catch (...) {
            candidates.clear();
        }
        if (!candidates.empty()) {
            SubresourceQueueContext qCtx{};
            qCtx.targetKind = SubresourceQueueKind::AsyncCopy;
            qCtx.detileSerial = peerDetileSerial;
            qCtx.detileUploader = peerDetiler.get();
            qCtx.copySerial = copySerial;
            qCtx.copyUploader = aheadCopy.get();
            qCtx.evictionEpoch = 0ull;
            static_cast<void>(UmaSubresourceDedupCache::Instance().BeginPlan(
                &destTexture, descKey, totalNativeSubresources,
                candidates, genBefore, qCtx,
                ticket, skipFlags, skippedBytes, skippedCount));
        }
    }

    std::vector<TranslatedSubresourceRun> dirtyRuns;
    UINT64 dirtyBytes = 0ull;
    UINT dirtySubCount = 0u;
    if (!BuildRunsFromScannedSubresources(scanned, skipFlags, dirtyRuns, dirtyBytes, dirtySubCount)) {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (const auto result = CheckTranslatedUploadSkips(
            destTexture, ticket, genBefore, scanned, skipFlags,
            skippedCount, skippedBytes, dirtyRuns.empty())) {
        return *result;
    }

    if (ticket.active &&
        !EnsureCrossQueueOrderingBeforeSubmit(
            ticket, SubresourceQueueKind::AsyncCopy,
            peerDetiler.get(), peerDetileSerial, aheadCopy.get(), copySerial)) {
        UmaSubresourceDedupCache::Instance().NoteGuardAbort();
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return DXGI_ERROR_UNSUPPORTED;
    }

    const bool submitWhole = (dirtySubCount == totalNativeSubresources && dirtyRuns.size() == 1u);
    const bool captureExactCopyDigests = (canDedup && ticket.active);
    std::vector<UmaTextureAheadUploader::SubresourceDigestResult> actualCopyDigests;

    std::vector<UmaTextureAheadUploader::CopyJob> jobs;
    try {
        if (captureExactCopyDigests) {
            actualCopyDigests.reserve(dirtySubCount);
        }
        jobs.reserve(dirtyRuns.size());
        for (const auto& run : dirtyRuns) {
            UmaTextureAheadUploader::CopyJob job{};
            job.destTexture = &destTexture;
            job.scarlettDesc = &scarlettDesc;
            job.nativeDesc = &nativeDesc;
            job.cpuSrc = reinterpret_cast<const void*>(static_cast<uintptr_t>(run.syntheticBaseVa));
            job.firstSubresource = submitWhole ? 0u : run.firstSubresource;
            job.subresourceCount = submitWhole ? UINT_MAX : run.subresourceCount;
            job.precomputedLayout = &layout;
            job.outSubresourceDigests = captureExactCopyDigests ? &actualCopyDigests : nullptr;
            jobs.push_back(job);
        }
    } catch (...) {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
        return DXGI_ERROR_UNSUPPORTED;
    }

    UINT64 fenceVal = 0ull;
    std::vector<HRESULT> jobHrs;
    const HRESULT submitHr = aheadCopy->SubmitCopyBatch(
        std::span<const UmaTextureAheadUploader::CopyJob>(jobs.data(), jobs.size()),
        [](const UmaTextureAheadUploader::BatchCompletion& comp) noexcept {
            if (SUCCEEDED(comp.batchResult)) {
                bool anyOk = false;
                for (HRESULT hr : comp.jobResults) {
                    if (hr == S_OK) {
                        anyOk = true;
                        break;
                    }
                }
                if (anyOk) {
                    GlobalUmaMaterialTelemetry().asyncCopyCompleted.fetch_add(
                        1ull, std::memory_order_relaxed);
                }
            }
        },
        &fenceVal,
        &jobHrs);
    bool allJobsOk = SUCCEEDED(submitHr) && fenceVal != 0ull && jobHrs.size() == jobs.size();
    if (allJobsOk) {
        for (HRESULT hr : jobHrs) {
            if (hr != S_OK) {
                allJobsOk = false;
                break;
            }
        }
    }
    if (allJobsOk) {
        GlobalUmaMaterialTelemetry().asyncCopySubmitted.fetch_add(1ull, std::memory_order_relaxed);
        const UINT64 minGpuBytes = pc_compat::Rdna2DetileCs::DefaultMinGpuDetileBytes();
        if (dirtyBytes < minGpuBytes) {
            GlobalUmaDetileTelemetry().cpuFallbackSmall.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            GlobalUmaDetileTelemetry().cpuFallbackOther.fetch_add(1ull, std::memory_order_relaxed);
        }
        static_cast<void>(aheadCopy->PollCompleted());
        if (captureExactCopyDigests) {
            const SubresourceMutationSnapshot genAfter =
                CaptureSubresourceMutationSnapshot(&destTexture, 0ull);
            const bool gpuWrittenAfter =
                pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
                    &destTexture, 0ull, UINT64_MAX);
            if (gpuWrittenAfter || genAfter.targetedInvGen != genBefore.targetedInvGen) {
                UmaSubresourceDedupCache::Instance().NoteGuardAbort();
                UmaSubresourceDedupCache::Instance().RecordPartialFenceAndInvalidate(
                    ticket, SubresourceQueueKind::AsyncCopy, copySerial, fenceVal);
            } else {
                // actualCopyDigests were hashed from the exact tlUmaScratch snapshot copied into
                // staging inside DetileAndRecordSingleCopyJob (zero TOCTOU between hash and copy).
                std::vector<DedupSubresourceCommit> commits;
                try {
                    commits.reserve(actualCopyDigests.size());
                    for (const auto& d : actualCopyDigests) {
                        commits.push_back(DedupSubresourceCommit{
                            d.subresource, d.spanBytes, d.digestLo, d.digestHi, true});
                    }
                } catch (...) {
                    commits.clear();
                }
                if (commits.size() == static_cast<size_t>(dirtySubCount) && !commits.empty()) {
                    UmaSubresourceDedupCache::Instance().CommitUploaded(
                        ticket, SubresourceQueueKind::AsyncCopy, copySerial,
                        aheadCopy->GetCopyFence(), fenceVal, genAfter,
                        totalNativeSubresources, commits);
                } else {
                    UmaSubresourceDedupCache::Instance().RecordPartialFenceAndInvalidate(
                        ticket, SubresourceQueueKind::AsyncCopy, copySerial, fenceVal);
                }
                UmaSubresourceDedupCache::Instance().NoteUploaded(dirtySubCount);
                if (skippedCount > 0u) {
                    UmaSubresourceDedupCache::Instance().NoteSkipped(
                        static_cast<UINT64>(skippedCount), skippedBytes, /*wholeTexture=*/false);
                }
            }
        } else {
            EnqueueTranslatedBackgroundFullHash(
                destTexture, layout, nativeDesc, cpuSrc, dirtyRuns, dirtyBytes);
        }
        if (outBytesUploaded) {
            *outBytesUploaded = dirtyBytes;
        }
        return S_OK;
    }
    if (canDedup && ticket.active && SUCCEEDED(submitHr) && fenceVal != 0ull) {
        UmaSubresourceDedupCache::Instance().RecordPartialFenceAndInvalidate(
            ticket, SubresourceQueueKind::AsyncCopy, copySerial, fenceVal);
    } else {
        UmaSubresourceDedupCache::Instance().Invalidate(&destTexture);
    }
    return DXGI_ERROR_UNSUPPORTED;
}

void TranslatedWaitPendingOnQueue(ID3D12CommandQueue* consumerQueue) noexcept
{
    if (!consumerQueue || IsDllShutdownInProgress()) {
        return;
    }
    std::array<std::shared_ptr<TranslatedUploaderSlot>, 4u> inlineSlots{};
    size_t inlineCount = 0u;
    std::vector<std::shared_ptr<TranslatedUploaderSlot>> overflowSlots;
    TranslatedAsyncUploadManager::Instance().SnapshotSlots(inlineSlots, inlineCount, overflowSlots);
    const auto syncSlot = [&](const std::shared_ptr<TranslatedUploaderSlot>& slot) noexcept {
        if (!slot) {
            return;
        }
        if (!slot->asyncDetilerFast.load(std::memory_order_acquire) &&
            !slot->aheadCopyFast.load(std::memory_order_acquire)) {
            return;
        }
        std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> det;
        std::shared_ptr<UmaTextureAheadUploader> copy;
        {
            std::lock_guard<std::mutex> ilock(slot->initMutex);
            det = slot->asyncDetiler;
            copy = slot->aheadCopy;
        }
        if (det) {
            static_cast<void>(det->QueueGpuWait(consumerQueue));
            static_cast<void>(det->PollCompleted());
        }
        if (copy) {
            static_cast<void>(copy->QueueGpuWait(consumerQueue));
            static_cast<void>(copy->PollCompleted());
        }
    };
    for (size_t i = 0u; i < inlineCount; ++i) {
        syncSlot(inlineSlots[i]);
    }
    for (const auto& s : overflowSlots) {
        syncSlot(s);
    }
}

void TranslatedPollCompleted(const pc_compat::ScarlettUmaUploader* owner) noexcept
{
    static_cast<void>(owner);
    PollTranslatedAsyncUploads();
}

void TranslatedReleaseForUploader(const pc_compat::ScarlettUmaUploader* owner) noexcept
{
    TranslatedAsyncUploadManager::Instance().ReleaseOwner(owner);
}

struct TranslatedAsyncUploadAutoRegistrar {
    TranslatedAsyncUploadAutoRegistrar() noexcept
    {
        EnsureTranslatedAsyncUploadBridgeRegistered();
    }
};

TranslatedAsyncUploadAutoRegistrar g_translatedAsyncUploadAutoRegistrar{};

} // namespace

void EnsureTranslatedAsyncUploadBridgeRegistered() noexcept
{
    pc_compat::uma_upload::TranslatedAsyncUploadHooks hooks{};
    hooks.trySubmitAsyncGpuDetile = &TranslatedTrySubmitAsyncGpuDetile;
    hooks.trySubmitAsyncCopy = &TranslatedTrySubmitAsyncCopy;
    hooks.waitPendingOnQueue = &TranslatedWaitPendingOnQueue;
    hooks.pollCompleted = &TranslatedPollCompleted;
    hooks.releaseForUploader = &TranslatedReleaseForUploader;
    hooks.invalidateSubresourceDedup = &InvalidateSubresourceDedupTexture;
    pc_compat::uma_upload::RegisterTranslatedAsyncUploadHooks(hooks);
}

void PollTranslatedAsyncUploads() noexcept
{
    if (IsDllShutdownInProgress()) {
        return;
    }
    std::array<std::shared_ptr<TranslatedUploaderSlot>, 4u> inlineSlots{};
    size_t inlineCount = 0u;
    std::vector<std::shared_ptr<TranslatedUploaderSlot>> overflowSlots;
    TranslatedAsyncUploadManager::Instance().SnapshotSlots(inlineSlots, inlineCount, overflowSlots);
    const auto pollSlot = [](const std::shared_ptr<TranslatedUploaderSlot>& slot) noexcept {
        if (!slot) {
            return;
        }
        if (!slot->asyncDetilerFast.load(std::memory_order_acquire) &&
            !slot->aheadCopyFast.load(std::memory_order_acquire)) {
            return;
        }
        std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> det;
        std::shared_ptr<UmaTextureAheadUploader> copy;
        {
            std::lock_guard<std::mutex> ilock(slot->initMutex);
            det = slot->asyncDetiler;
            copy = slot->aheadCopy;
        }
        if (det) {
            static_cast<void>(det->PollCompleted());
        }
        if (copy) {
            static_cast<void>(copy->PollCompleted());
        }
    };
    for (size_t i = 0u; i < inlineCount; ++i) {
        pollSlot(inlineSlots[i]);
    }
    for (const auto& s : overflowSlots) {
        pollSlot(s);
    }
}

UINT64 TrimIdleTranslatedAsyncStaging() noexcept
{
    if (IsDllShutdownInProgress()) {
        return 0ull;
    }
    std::array<std::shared_ptr<TranslatedUploaderSlot>, 4u> inlineSlots{};
    size_t inlineCount = 0u;
    std::vector<std::shared_ptr<TranslatedUploaderSlot>> overflowSlots;
    TranslatedAsyncUploadManager::Instance().SnapshotSlots(inlineSlots, inlineCount, overflowSlots);
    UINT64 trimmed = 0ull;
    const auto trimSlot = [&](const std::shared_ptr<TranslatedUploaderSlot>& slot) noexcept {
        if (!slot || slot->aheadCopyFast.load(std::memory_order_acquire) == nullptr) {
            return;
        }
        std::shared_ptr<UmaTextureAheadUploader> copy;
        {
            std::lock_guard<std::mutex> ilock(slot->initMutex);
            copy = slot->aheadCopy;
        }
        if (copy) {
            trimmed += copy->TrimIdleStaging();
        }
    };
    for (size_t i = 0u; i < inlineCount; ++i) {
        trimSlot(inlineSlots[i]);
    }
    for (const auto& s : overflowSlots) {
        trimSlot(s);
    }
    return trimmed;
}

void ShutdownTranslatedAsyncUploadBridge() noexcept
{
    pc_compat::uma_upload::RegisterTranslatedAsyncUploadHooks({});
    UmaTextureBackgroundHasher::Instance().Shutdown();
    TranslatedAsyncUploadManager::Instance().ShutdownAll();
}

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
