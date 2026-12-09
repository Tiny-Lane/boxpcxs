#include "../scarlett_descriptor_bridge.h"
#include "../view_reconcile/packed_hdr_backing.h"
#include "../core/translated_gfx/direct_bindless_shadow_sync.h"

namespace pc_compat {
namespace {

// Buffer UAV ownership is deferred until command-list submission (AFTER the
// submitting batch's UMA prologue) so recording-time materialization never
// prematurely carves out CPU pre-dispatch initialization on another batch.
// Texture UAVs bypass UMA buffer refresh and remain marked immediately here.
inline void MarkNonBufferUavWrittenImmediate(
    ID3D12Resource* res,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) noexcept
{
    if (!res) {
        return;
    }
    if (desc != nullptr) {
        if (desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            return;
        }
        if (desc->ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN &&
            res->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return;
        }
    } else if (res->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return;
    }
    GpuWrittenResourceTracker::Instance().MarkUavWritten(res, desc);
}

void LogUnalignedRawSrvNullDiag(
    bool fromHistory,
    const ScarlettDescriptorBridge::PendingRawWriteRequest& req,
    const ScarlettDescriptorBridge::PendingRawMaterializeResult& matRes) noexcept
{
    static std::atomic<uint64_t> s_count{0ull};
    const uint64_t n = s_count.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (n > 16ull && (n & (n - 1ull)) != 0ull) {
        return;
    }
    const UINT origFmt = (req.viewLen >= 0x04u)
        ? srv_backing::ReadU32(reinterpret_cast<const std::byte*>(req.viewBytes), 0x00u)
        : 0u;
    const UINT origFlags = (req.viewLen >= 0x24u)
        ? srv_backing::ReadU32(reinterpret_cast<const std::byte*>(req.viewBytes), 0x20u)
        : 0u;
    char buf[384]{};
    std::snprintf(
        buf, sizeof(buf),
        "[pc_compat] pending_raw_unaligned_srv_null count=%llu history=%u firstElem=%llu numElems=%u "
        "origFmt=%u origFlags=0x%X projTok=%llu titleVa=0x%llX\r\n",
        static_cast<unsigned long long>(n),
        fromHistory ? 1u : 0u,
        static_cast<unsigned long long>(matRes.srvDesc.Buffer.FirstElement),
        matRes.srvDesc.Buffer.NumElements,
        origFmt,
        origFlags,
        static_cast<unsigned long long>(matRes.projectionToken),
        static_cast<unsigned long long>(matRes.knownTitleVa));
    ::OutputDebugStringA(buf);
    wchar_t path[1024]{};
    constexpr wchar_t kSuffix[] = L".descriptors.txt";
    constexpr DWORD kCap = static_cast<DWORD>(std::size(path) - std::size(kSuffix));
    const DWORD len = ::GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, kCap);
    if (len > 0u && len < kCap) {
        std::memcpy(path + len, kSuffix, sizeof(kSuffix));
        HANDLE file = ::CreateFileW(
            path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            ::WriteFile(file, buf, static_cast<DWORD>(std::strlen(buf)), &written, nullptr);
            ::CloseHandle(file);
        }
    }
}

template <typename AttachShadowFn>
void FinalizeDecodedPendingRawBufferSrv(
    ID3D12Device* device,
    const ScarlettDescriptorBridge::PendingRawWriteRequest& req,
    ScarlettDescriptorBridge::PendingRawMaterializeResult& matRes,
    bool fromHistory,
    AttachShadowFn&& attachShadow) noexcept
{
    // Preserve true typed buffer SRVs (e.g. 12-byte R32G32B32_FLOAT vertex/deform
    // streams or R16G16B16A16_UINT/SINT d16 buffers at 16-byte-aligned ring offsets)
    // that Decode() carried across as 4-byte-aligned R32_TYPELESS|RAW: D3D12 typed
    // dx.op.bufferLoad requires a typed SRV (Format != R32_TYPELESS, Flags == NONE)
    // and exact typed EncodeBufferStride (preserving VIEW_INTEGER/VIEW_SIGNED).
    if (matRes.ok && !matRes.isUav && !matRes.isNull && !matRes.useDefaultDesc &&
        !matRes.isDeferredUmaTex && matRes.resource != nullptr &&
        matRes.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
        matRes.srvDesc.Format == DXGI_FORMAT_R32_TYPELESS &&
        (matRes.srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u &&
        !req.isUav && req.viewLen >= 0x24u &&
        srv_backing::ReadU32(reinterpret_cast<const std::byte*>(req.viewBytes), 0x04u) ==
            static_cast<UINT>(D3D12_SRV_DIMENSION_BUFFER)) {
        const auto* const viewBytePtr = reinterpret_cast<const std::byte*>(req.viewBytes);
        const auto origRawFmt = static_cast<DXGI_FORMAT>(srv_backing::ReadU32(viewBytePtr, 0x00u));
        const UINT origStride = srv_backing::ReadU32(viewBytePtr, 0x1Cu);
        const UINT origFlags = srv_backing::ReadU32(viewBytePtr, 0x20u);
        constexpr UINT kStridedTypedFlag = 0x2u;
        if ((origFlags & static_cast<UINT>(D3D12_BUFFER_SRV_FLAG_RAW)) == 0u) {
            DXGI_FORMAT origFmt = srv_backing::TranslateScarlettSrvFormat(origRawFmt);
            if (origFmt != DXGI_FORMAT_UNKNOWN) {
                if (srv_backing::IsTypelessFormat(origFmt)) {
                    origFmt = srv_backing::DefaultTypedSrvForTypeless(origFmt);
                }
                const UINT origElemBytes = srv_backing::TypedBufferElementBytes(origFmt);
                const bool strideMatchesTyped =
                    (origStride == 0u) ||
                    (((origFlags & kStridedTypedFlag) != 0u) && origStride == origElemBytes);
                D3D12_FEATURE_DATA_FORMAT_SUPPORT typedFmtSupport{};
                const bool typedBufSupported = device != nullptr &&
                    view_reconcile_detail::QueryFormatSupport(*device, origFmt, typedFmtSupport) &&
                    (typedFmtSupport.Support1 &
                        (D3D12_FORMAT_SUPPORT1_BUFFER | D3D12_FORMAT_SUPPORT1_SHADER_LOAD)) ==
                        (D3D12_FORMAT_SUPPORT1_BUFFER | D3D12_FORMAT_SUPPORT1_SHADER_LOAD);
                if (origElemBytes > 0u && strideMatchesTyped && typedBufSupported) {
                    const auto applyTypedView = [&](UINT64 firstElem, UINT64 spanBytes) noexcept {
                        const UINT64 elemCount64 = spanBytes / static_cast<UINT64>(origElemBytes);
                        if (elemCount64 == 0ull || elemCount64 > static_cast<UINT64>(UINT_MAX)) {
                            return;
                        }
                        matRes.srvDesc.Format = origFmt;
                        matRes.srvDesc.Buffer.FirstElement = firstElem;
                        matRes.srvDesc.Buffer.NumElements = static_cast<UINT>(elemCount64);
                        matRes.srvDesc.Buffer.StructureByteStride = 0u;
                        matRes.srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
                        matRes.encodedStride = ScarlettDescriptorBridge::EncodeBufferStride(origFmt, 0u, false);
                    };
                    if (matRes.uavShadow.shadowResource != nullptr) {
                        const UINT64 spanBytes = matRes.uavShadow.copyByteSize;
                        if (spanBytes > 0ull && (spanBytes % static_cast<UINT64>(origElemBytes)) == 0ull) {
                            applyTypedView(0ull, spanBytes);
                        }
                    } else if (matRes.srvDesc.Buffer.FirstElement <= (UINT64_MAX / 4ull)) {
                        const UINT64 startBytes = matRes.srvDesc.Buffer.FirstElement * 4ull;
                        const UINT64 spanBytes = static_cast<UINT64>(matRes.srvDesc.Buffer.NumElements) * 4ull;
                        if (spanBytes > 0ull && (spanBytes % static_cast<UINT64>(origElemBytes)) == 0ull) {
                            if ((startBytes % static_cast<UINT64>(origElemBytes)) == 0ull) {
                                applyTypedView(startBytes / static_cast<UINT64>(origElemBytes), spanBytes);
                            } else {
                                ID3D12Resource* srcRes = matRes.resource.Get();
                                if (!matRes.resourceIsNativeUnwrapped) {
                                    srcRes = ScarlettResource::UnwrapIfMaterialized(srcRes);
                                }
                                if (attachShadow(srcRes, startBytes, spanBytes)) {
                                    applyTypedView(0ull, spanBytes);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // If an unaligned RAW view remains after typed restoration (e.g. a 4/8/12-byte-shifted
    // ByteAddressBuffer resolved via history or decode), acquire an offset-0 live shadow
    // instead of silently nulling the descriptor.
    if (matRes.ok && !matRes.isUav && !matRes.useDefaultDesc && matRes.resource &&
        RawBufferSrvRequiresShadow(matRes.srvDesc)) {
        UINT64 rawStartBytes = 0ull;
        UINT64 rawSpanBytes = 0ull;
        bool needsShadow = false;
        bool shadowed = false;
        if (TryComputeRawBufferSrvRange(matRes.srvDesc, rawStartBytes, rawSpanBytes, needsShadow) &&
            needsShadow && rawSpanBytes > 0ull) {
            ID3D12Resource* srcRes = matRes.resource.Get();
            if (!matRes.resourceIsNativeUnwrapped) {
                srcRes = ScarlettResource::UnwrapIfMaterialized(srcRes);
            }
            if (attachShadow(srcRes, rawStartBytes, rawSpanBytes)) {
                matRes.srvDesc = MakeOffsetZeroRawSrvDesc(
                    rawSpanBytes, matRes.srvDesc.Shader4ComponentMapping);
                shadowed = true;
            }
        }
        if (!shadowed) {
            LogUnalignedRawSrvNullDiag(fromHistory, req, matRes);
            matRes.ok = false;
        }
    }
}

} // namespace

bool ScarlettDescriptorBridge::WriteCpuMirrorSlotToken(
    const Heap& heap, UINT slot, const CpuMirrorToken& token) noexcept
{
    const auto& alias = heap.cpuRanges_[0];
    if (!heap.mirrorXboxCpu_ || alias.base == 0ull ||
        alias.increment < sizeof(token) || slot >= alias.count) {
        return false;
    }
    const auto address = static_cast<SIZE_T>(alias.At(slot));
    auto* dest = reinterpret_cast<uint8_t*>(address);
    const SIZE_T padding = alias.increment - sizeof(token);
    if (heap.mirrorRangeValidated_ && (address & 4095u) + alias.increment <= 4096u) {
        std::memcpy(dest, &token, sizeof(token));
        if (padding) {
            std::memset(dest + sizeof(token), 0, padding);
        }
        return true;
    }
    return descriptor_bridge_detail::SehCopyMemory(dest, &token, sizeof(token)) &&
        (!padding || descriptor_bridge_detail::SehZeroMemory(dest + sizeof(token), padding));
}

bool ScarlettDescriptorBridge::ReadCpuMirrorSlotToken(
    const Heap& heap, UINT slot, CpuMirrorToken& token) noexcept
{
    const auto& alias = heap.cpuRanges_[0];
    if (!heap.mirrorXboxCpu_ || alias.base == 0ull ||
        alias.increment < sizeof(token) || slot >= alias.count) {
        return false;
    }
    const auto address = static_cast<SIZE_T>(alias.At(slot));
    const auto* source = reinterpret_cast<const void*>(address);
    if (heap.mirrorRangeValidated_ && (address & 4095u) + sizeof(token) <= 4096u) {
        std::memcpy(&token, source, sizeof(token));
        return true;
    }
    return descriptor_bridge_detail::SehCopyMemory(&token, source, sizeof(token));
}

bool ScarlettDescriptorBridge::ReadCpuMirrorTokenRange(
    const Heap& heap, UINT first, UINT count, CpuMirrorToken* tokens) noexcept
{
    const auto& alias = heap.cpuRanges_[0];
    if (!tokens || !heap.mirrorXboxCpu_ || !alias.Valid() ||
        alias.increment < sizeof(CpuMirrorToken) || first >= alias.count ||
        count == 0u || count > alias.count - first) {
        return false;
    }
    if (alias.increment == sizeof(CpuMirrorToken)) {
        const auto* source = reinterpret_cast<const void*>(static_cast<SIZE_T>(alias.At(first)));
        const SIZE_T bytes = SIZE_T{count} * sizeof(CpuMirrorToken);
        if (heap.mirrorRangeValidated_) {
            std::memcpy(tokens, source, bytes);
            return true;
        }
        return descriptor_bridge_detail::SehCopyMemory(tokens, source, bytes);
    }
    for (UINT i = 0u; i < count; ++i) {
        if (!ReadCpuMirrorSlotToken(heap, first + i, tokens[i])) {
            return false;
        }
    }
    return true;
}

bool ScarlettDescriptorBridge::ReadPendingRawSlotSignature(
    const Heap& heap, UINT slot, uint64_t expectedSeq, uint64_t& signature, bool* replaced) noexcept
{
    signature = 0ull;
    if (replaced) {
        *replaced = false;
    }
    if (!heap.mirrorXboxCpu_ || heap.cpuRanges_[0].increment < sizeof(CpuMirrorToken)) {
        return true;
    }
    CpuMirrorToken token{};
    // A title CPU copy can replace the destination token without changing its
    // pending-write record. Only publish a descriptor for the write we decoded.
    if (!ReadCpuMirrorSlotToken(heap, slot, token)) {
        return false;
    }
    if (!IsPendingRawToken(token) ||
        token.view.reserved != expectedSeq ||
        token.view.recordId != (kPendingRawRecordFlag | slot) ||
        token.view.encodedStride != static_cast<uint32_t>(heap.heapId_)) {
        if (replaced) {
            *replaced = true;
        }
        return false;
    }
    signature = ComputeCpuMirrorTokenSig(token);
    return true;
}

HRESULT ScarlettDescriptorBridge::StagePendingRawWrite(SIZE_T destination,
    bool isUav,
    const void* resBytes,
    uint8_t resLen,
    const void* viewBytes,
    uint8_t viewLen,
    uint64_t* outSeq,
    bool* outDeduplicated) noexcept
{
    if (outSeq) {
        *outSeq = 0ull;
    }
    if (outDeduplicated) {
        *outDeduplicated = false;
    }
    if (!destination || !resBytes || !viewBytes || resLen == 0u || resLen > 56u ||
        viewLen == 0u || viewLen > 64u) {
        return E_INVALIDARG;
    }
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, destination, 1u);
    if (!span.heap) {
        // Xbox Scarlett WriteShaderResourceViewX / WriteUnorderedAccessViewX accept any
        // writable CPU address (stack/struct/staging buffer outside registered heaps);
        // the title later raw-memcpy's those 32 bytes into a shader-visible heap.
        if (!IsLooseWritableMirrorDestLocked(destination)) {
            return E_INVALIDARG;
        }
        const uint64_t contentHash = HashPendingRawBytes(isUav, resBytes, resLen, viewBytes, viewLen);
        const uint32_t contentId = pendingRawHistory_.InternContent(
            isUav, resBytes, resLen, viewBytes, viewLen, contentHash);
        if (contentId == 0u) {
            return E_OUTOFMEMORY;
        }
        const uint32_t localSeq = AllocatePendingRawLocalSeq();
        const uint64_t seq = (uint64_t{contentId} << 32u) | uint64_t{localSeq};
        const CpuMirrorToken pendingTok = BuildPendingRawMirrorToken(0ull, 0u, seq, isUav, contentHash);
        if (!descriptor_bridge_detail::SehCopyMemory(
                reinterpret_cast<void*>(destination), &pendingTok, sizeof(pendingTok))) {
            return E_INVALIDARG;
        }
        if (!isUav) {
            descriptor_bridge_detail::CountRawDescriptorWork(
                descriptor_bridge_detail::RawDescriptorWork::SrvStaged);
        }
        if (PhaseProfileRuntimeEnabled()) {
            cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (outSeq) {
            *outSeq = seq;
        }
        return S_OK;
    }
    Heap& heap = *span.heap;
    if (!heap.pendingRawPages_ || !heap.pendingRawDirtyBits_ || !heap.pendingRawStripes_) {
        return E_NOTIMPL;
    }
    const bool mirrorToken =
        heap.mirrorXboxCpu_ &&
        heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
    if (!mirrorToken && !CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    if (Heap::PendingRawSlot* existing = heap.GetPendingRawSlot(span.index)) {
        std::shared_lock stripeLock(heap.PendingRawStripe(span.index).lock);
        const uint8_t uavFlag = isUav ? 1u : 0u;
        if (existing->state != Heap::kPendingStateEmpty &&
            existing->isUav == uavFlag &&
            existing->resLen == resLen &&
            existing->viewLen == viewLen &&
            std::memcmp(existing->resBytes, resBytes, resLen) == 0 &&
            std::memcmp(existing->viewBytes, viewBytes, viewLen) == 0) {
            const PendingRawEpochStamp existingStamp = existing->MakeEpochStamp();
            bool stateReusable = false;
            if (existing->state == Heap::kPendingStatePending) {
                stateReusable = heap.IsPendingRawDirty(span.index);
            } else if (existing->state == Heap::kPendingStateMaterializedOk) {
                const bool slotStillNative =
                    heap.initialized_[span.index].load(std::memory_order_acquire) == Heap::kSlotStateNative;
                stateReusable = IsPendingRawSlotEpochCurrent(*existing) &&
                                slotStillNative &&
                                (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire) ||
                                 IsCpuMirrorTokenLive(existing->cachedMirrorToken));
            } else if (existing->state == Heap::kPendingStateMaterializedNull) {
                stateReusable = IsPendingRawSlotEpochCurrent(*existing);
            }
            if (stateReusable && mirrorToken) {
                uint64_t mirrorSig = 0ull;
                stateReusable = ReadPendingRawSlotSignature(heap, span.index, existing->seq, mirrorSig);
            }
            if (!isUav) {
                descriptor_bridge_detail::CountRawDescriptorWork(stateReusable
                    ? descriptor_bridge_detail::RawDescriptorWork::SrvStageDedup
                    : descriptor_bridge_detail::RawDescriptorWork::SrvSameBytesMiss);
            }
            if (stateReusable && (existing->state == Heap::kPendingStatePending ||
                    IsPendingRawGuardCurrent(existingStamp.guardShard, existingStamp.epoch))) {
                const uint64_t existingSeq = existing->seq;
                stripeLock.unlock();
                if (outSeq) {
                    *outSeq = existingSeq;
                }
                if (outDeduplicated) {
                    *outDeduplicated = true;
                }
                return S_OK;
            }
        }
    }
    Heap::PendingRawSlot* slot = heap.EnsurePendingRawSlot(span.index);
    if (!slot) {
        return E_OUTOFMEMORY;
    }
    const uint32_t localSeq = AllocatePendingRawLocalSeq();
    const uint64_t contentHash = mirrorToken
        ? HashPendingRawBytes(isUav, resBytes, resLen, viewBytes, viewLen)
        : 0ull;
    const uint32_t contentId = mirrorToken
        ? pendingRawHistory_.InternContent(isUav, resBytes, resLen, viewBytes, viewLen, contentHash)
        : 0u;
    // A mirrored token must remain resolvable even after its source slot is overwritten.
    if (mirrorToken && contentId == 0u) {
        return E_OUTOFMEMORY;
    }
    const uint64_t seq = (uint64_t{contentId} << 32u) | uint64_t{localSeq};
    CpuMirrorToken pendingTok{};
    if (mirrorToken) {
        pendingTok = BuildPendingRawMirrorToken(
            heap.heapId_, span.index, seq, isUav, contentHash);
    }
    {
        // Prevent an old lazy upgrade or native commit from racing the replacement.
        std::lock_guard viewLock(heap.ViewStripe(span.index).mutex);
        std::unique_lock stripeLock(heap.PendingRawStripe(span.index).lock);
        if (mirrorToken && !WriteCpuMirrorSlotToken(heap, span.index, pendingTok)) {
            return E_ACCESSDENIED;
        }
        std::memcpy(slot->resBytes, resBytes, resLen);
        if (resLen < sizeof(slot->resBytes)) {
            std::memset(slot->resBytes + resLen, 0, sizeof(slot->resBytes) - resLen);
        }
        std::memcpy(slot->viewBytes, viewBytes, viewLen);
        if (viewLen < sizeof(slot->viewBytes)) {
            std::memset(slot->viewBytes + viewLen, 0, sizeof(slot->viewBytes) - viewLen);
        }
        slot->resLen = resLen;
        slot->viewLen = viewLen;
        slot->isUav = isUav ? 1u : 0u;
        slot->state = Heap::kPendingStatePending;
        slot->SetMaterializedEpoch(0ull);
        std::atomic_ref<uint64_t>(slot->seq).store(seq, std::memory_order_release);
        slot->cachedMirrorToken = CpuMirrorToken{};
        heap.ClearDeferredTexPending(span.index);
        heap.initialized_[span.index].store(Heap::kSlotStatePendingRaw, std::memory_order_release);
        heap.slotQuickKeys_[span.index].store(0ull, std::memory_order_release);
        heap.InvalidateWriteMemo(span.index);
        heap.SetPendingRawDirty(span.index);
        stripeLock.unlock();
        heap.ClearSlotViewMetadata(span.index);
    }
    if (heap.IsShaderVisible()) {
        cpuMirrorStats_.RecordStagedSlot(span.index, heap.DirectVisibleCount());
    }
    if (!isUav) {
        descriptor_bridge_detail::CountRawDescriptorWork(
            descriptor_bridge_detail::RawDescriptorWork::SrvStaged);
    }
    if (outSeq) {
        *outSeq = seq;
    }
    return S_OK;
}

bool ScarlettDescriptorBridge::MaterializePendingRawSlotLocked(Heap& heap, UINT slotIndex, bool commitNativeSlot,
    CpuMirrorToken* outRealToken,
    PendingRawMaterializeResult* outResult,
    bool allowDeferredTexCreate,
    bool* outAttemptedDeferredCreate,
    uint64_t expectedSourceSeq,
    bool* outVisited,
    bool tryClaimOnly,
    bool* outWasContended) const noexcept
{
    if (outVisited) {
        *outVisited = false;
    }
    if (outAttemptedDeferredCreate) {
        *outAttemptedDeferredCreate = false;
    }
    if (outWasContended) {
        *outWasContended = false;
    }
    if (outRealToken) {
        *outRealToken = {};
    }
    if (slotIndex >= heap.LogicalCount()) {
        return false;
    }
    Heap::PendingRawSlot* entry = heap.GetPendingRawSlot(slotIndex);
    if (!entry) {
        // No slot was published at the time of this lookup. Do not retire
        // a dirty bit that a concurrent first writer could just have set.
        return false;
    }
    // Serialize native decode/publication for this slot. A waiter must see
    // the published descriptor or take over the still-dirty slot. The claim
    // never modifies the dirty bit, and writers do not take the claim.
    struct NativeCommitClaim {
        static constexpr uint8_t Unlocked() noexcept { return 0u; }
        static constexpr uint8_t Locked() noexcept { return 1u; }
        static constexpr uint8_t Contended() noexcept { return 2u; }

        uint8_t* state = nullptr;
        ~NativeCommitClaim() noexcept
        {
            if (state) {
                std::atomic_ref<uint8_t> claim(*state);
                if (claim.exchange(Unlocked(), std::memory_order_release) == Contended()) {
                    claim.notify_all();
                }
            }
        }
    } claimGuard;
    if (commitNativeSlot) {
        if (!heap.IsPendingRawDirty(slotIndex)) {
            return false;
        }
        std::atomic_ref<uint8_t> claim(entry->nativeCommitClaim);
        uint8_t idle = NativeCommitClaim::Unlocked();
        if (!claim.compare_exchange_strong(idle, NativeCommitClaim::Locked(), std::memory_order_acquire)) {
            if (tryClaimOnly) {
                if (outWasContended) {
                    *outWasContended = true;
                }
                return false;
            }
            // Spin briefly before entering kernel WaitOnAddress/WakeByAddressAll so ~2 us
            // descriptor decodes do not trigger OS wait storms across 12 recording threads.
            bool claimed = false;
            for (UINT spin = 0u; spin < 32u; ++spin) {
                if (!heap.IsPendingRawDirty(slotIndex)) {
                    return false;
                }
                if (claim.load(std::memory_order_relaxed) == NativeCommitClaim::Unlocked()) {
                    idle = NativeCommitClaim::Unlocked();
                    if (claim.compare_exchange_weak(idle, NativeCommitClaim::Locked(), std::memory_order_acquire)) {
                        claimed = true;
                        break;
                    }
                }
                ::YieldProcessor();
            }
            if (!claimed) {
                while (heap.IsPendingRawDirty(slotIndex)) {
                    if (claim.exchange(NativeCommitClaim::Contended(), std::memory_order_acquire) ==
                        NativeCommitClaim::Unlocked()) {
                        claimed = true;
                        break;
                    }
                    claim.wait(NativeCommitClaim::Contended(), std::memory_order_relaxed);
                }
                if (!claimed) {
                    return false;
                }
            }
        }
        claimGuard.state = &entry->nativeCommitClaim;
        if (!heap.IsPendingRawDirty(slotIndex)) {
            return false;
        }
    }

    uint64_t snapSeq = 0ull;
    uint8_t state = Heap::kPendingStatePending;
    CpuMirrorToken cachedTok{};
    PendingRawEpochStamp localStamp{};
    PendingRawWriteRequest req{};
    bool hasSnapReq = false;
    {
        std::shared_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
        if ((expectedSourceSeq != 0ull && entry->seq != expectedSourceSeq) ||
            (commitNativeSlot && !heap.IsPendingRawDirty(slotIndex))) {
            return false;
        }
        if (entry->state == Heap::kPendingStateEmpty) {
            return false;
        }
        snapSeq = entry->seq;
        if (IsPendingRawSlotEpochCurrent(*entry)) {
            state = entry->state;
            cachedTok = entry->cachedMirrorToken;
            localStamp = entry->MakeEpochStamp();
        } else {
            // Fuse raw payload copy into the initial shared lock on pending misses
            // to eliminate a second stripe shared_lock before decode.
            std::memcpy(req.resBytes, entry->resBytes, entry->resLen);
            std::memcpy(req.viewBytes, entry->viewBytes, entry->viewLen);
            req.resLen = entry->resLen;
            req.viewLen = entry->viewLen;
            req.isUav = entry->isUav != 0u;
            req.destination = static_cast<SIZE_T>(
                heap.mirrorXboxCpu_ ? heap.cpuRanges_[0].At(slotIndex) : heap.cpuRanges_[1].At(slotIndex));
            hasSnapReq = true;
        }
    }

    if (outVisited) {
        *outVisited = true;
    }
    const bool mirror = cpuCopyMirrorEnabled_.load(std::memory_order_acquire);
    const auto reuseReady = [&](const CpuMirrorToken& token, const PendingRawEpochStamp& stamp,
                                CachedCommitStatus& outStatus) noexcept {
        outStatus = CachedCommitStatus::Committed;
        if (!IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch)) {
            outStatus = CachedCommitStatus::EpochChanged;
            return false;
        }
        if (commitNativeSlot) {
            CachedCommitStatus commitStatus = CachedCommitStatus::Committed;
            const bool ok = CommitCachedMirrorTokenToNativeSlot(
                heap, slotIndex, snapSeq, token, stamp.epoch,
                allowDeferredTexCreate, outAttemptedDeferredCreate, stamp.guardShard, &commitStatus);
            outStatus = commitStatus;
            if (!ok) {
                return false;
            }
            if (commitStatus == CachedCommitStatus::AlreadyRetiredOrReplaced) {
                return true;
            }
        }
        if (!IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch)) {
            outStatus = CachedCommitStatus::EpochChanged;
            return false;
        }
        if (outRealToken) {
            *outRealToken = token;
        }
        return true;
    };
    const auto slotConcurrentlyCompletedOrReplaced = [&]() noexcept -> bool {
        std::shared_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
        return entry->seq != snapSeq ||
            (commitNativeSlot && !heap.IsPendingRawDirty(slotIndex));
    };
    if (state == Heap::kPendingStateMaterializedNull) {
        if (commitNativeSlot) {
            CommitPendingResultToNativeSlot(
                heap, slotIndex, snapSeq, {}, {}, localStamp.epoch, true, nullptr, localStamp.guardShard);
        }
        return false;
    }
    if (!outResult && mirror) {
        const bool localReady = state == Heap::kPendingStateMaterializedOk &&
            IsCpuMirrorTokenLive(cachedTok);
        bool skipHistoryProbe = false;
        if (localReady) {
            CachedCommitStatus localStatus = CachedCommitStatus::Committed;
            if (reuseReady(cachedTok, localStamp, localStatus)) {
                return localStatus != CachedCommitStatus::AlreadyRetiredOrReplaced;
            }
            if (localStatus == CachedCommitStatus::AlreadyRetiredOrReplaced ||
                localStatus == CachedCommitStatus::Failed ||
                slotConcurrentlyCompletedOrReplaced()) {
                return false;
            }
            if (localStatus == CachedCommitStatus::EpochChanged) {
                skipHistoryProbe = true;
            }
        }
        CpuMirrorToken histTok{};
        uint8_t histState = Heap::kPendingStatePending;
        PendingRawEpochStamp histStamp{};
        if (!skipHistoryProbe &&
            pendingRawHistory_.TryLookupMaterializedState(snapSeq, *this, histState, histTok, &histStamp)) {
            if (histState == Heap::kPendingStateMaterializedNull) {
                if (commitNativeSlot) {
                    CommitPendingResultToNativeSlot(
                        heap, slotIndex, snapSeq, {}, {}, histStamp.epoch, true, nullptr, histStamp.guardShard);
                }
                return false;
            }
            if ((!localReady || std::memcmp(&cachedTok, &histTok, sizeof(histTok)) != 0) &&
                IsCpuMirrorTokenLive(histTok)) {
                bool histEpochCurrent = false;
                {
                    std::unique_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
                    if (entry->seq != snapSeq ||
                        (commitNativeSlot && !heap.IsPendingRawDirty(slotIndex))) {
                        return false;
                    }
                    histEpochCurrent = IsPendingRawGuardCurrent(histStamp.guardShard, histStamp.epoch);
                    if (histEpochCurrent) {
                        // Publish the cached state before the commit can
                        // enqueue a follow-up deferred-texture drain.
                        entry->cachedMirrorToken = histTok;
                        entry->SetMaterializedEpoch(
                            histStamp.epoch, histStamp.epochMode, histStamp.vaShard, histStamp.nullRetryBucket);
                        entry->state = Heap::kPendingStateMaterializedOk;
                    }
                }
                if (histEpochCurrent) {
                    CachedCommitStatus histStatus = CachedCommitStatus::Committed;
                    if (reuseReady(histTok, histStamp, histStatus)) {
                        if (histStatus == CachedCommitStatus::AlreadyRetiredOrReplaced) {
                            return false;
                        }
                        descriptor_bridge_detail::CountRawDescriptorWork(
                            descriptor_bridge_detail::RawDescriptorWork::MatHistoryHit);
                        return true;
                    }
                    if (histStatus == CachedCommitStatus::AlreadyRetiredOrReplaced ||
                        histStatus == CachedCommitStatus::Failed ||
                        slotConcurrentlyCompletedOrReplaced()) {
                        return false;
                    }
                }
            }
        }
    }
    if (!hasSnapReq) {
        std::shared_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
        if (entry->seq != snapSeq ||
            (commitNativeSlot && !heap.IsPendingRawDirty(slotIndex))) {
            return false;
        }
        std::memcpy(req.resBytes, entry->resBytes, entry->resLen);
        std::memcpy(req.viewBytes, entry->viewBytes, entry->viewLen);
        req.resLen = entry->resLen;
        req.viewLen = entry->viewLen;
        req.isUav = entry->isUav != 0u;
        req.destination = static_cast<SIZE_T>(
            heap.mirrorXboxCpu_ ? heap.cpuRanges_[0].At(slotIndex) : heap.cpuRanges_[1].At(slotIndex));
    }
    // Re-snapshot per-VA-shard epoch right before registering the VA point and invoking decode so
    // unrelated resource creations during the earlier cache probe cannot abort this decode.
    const UINT64 reqVa = ExtractPendingRawTitleVa(req.viewBytes, req.viewLen);
    const uint16_t reqVaShardTag = PendingRawVaShardTagForVa(reqVa);
    const uint64_t decodeTopologyEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
    const uint64_t decodeVaEpoch = ReadPendingRawVaEpoch(reqVaShardTag);
    PendingRawMaterializeFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::shared_lock cbLock(pendingRawMatLock_);
        fn = pendingRawMatFn_.load(std::memory_order_relaxed);
        ctx = pendingRawMatCtx_;
    }
    if (!fn) {
        // The dirty bit is retained until native publication; no requeue needed.
        return false;
    }
    PendingRawMaterializeResult matRes{};
    descriptor_bridge_detail::CountRawDescriptorWork(
        descriptor_bridge_detail::RawDescriptorWork::MatDecode);
    const bool xrayOn = PhaseProfileRuntimeEnabled();
    LARGE_INTEGER tXr0{}, tXr1{}, tXr2{}, tXr3{}, tXr4{};
    if (xrayOn) ::QueryPerformanceCounter(&tXr0);
    // Register the raw descriptor's VA point BEFORE invoking the decode callback so
    // any racing registry mutation at this VA (or its physical alias) bumps this shard's epoch.
    const UINT64 trackedReqVa = TrackConcretePendingRawVa(req, reqVaShardTag, decodeVaEpoch);
    if (xrayOn) ::QueryPerformanceCounter(&tXr1);
    // The callback decodes a snapshot. All writes happen in the guarded commit below.
    (void)fn(ctx, req, false, matRes);
    const auto attachShadow = [&](ID3D12Resource* srcRes, UINT64 startBytes, UINT64 spanBytes) noexcept -> bool {
        D3D12_HEAP_PROPERTIES hp{};
        if (!srcRes ||
            FAILED(GetBufferBackingHeapProperties(*srcRes, &hp, nullptr)) ||
            hp.Type == D3D12_HEAP_TYPE_READBACK) {
            return false;
        }
        ComPtr<ID3D12Resource> shadowRes;
        if (!AcquireUnalignedRawBufferShadow(srcRes, startBytes, spanBytes, false, shadowRes) || !shadowRes) {
            return false;
        }
        matRes.uavShadow = BuildBufferRangeShadowEntry(
            shadowRes, srcRes, startBytes, spanBytes, true, matRes.Projection());
        d3d12_internal::translated_gfx_detail::NoteDirectBindlessShadowHeapMaterialized();
        matRes.resource = std::move(shadowRes);
        matRes.resourceIsNativeUnwrapped = true;
        return true;
    };
    FinalizeDecodedPendingRawBufferSrv(device_.Get(), req, matRes, /*fromHistory=*/false, attachShadow);
    if (xrayOn) {
        ::QueryPerformanceCounter(&tXr2);
        cpuMirrorStats_.xrayPendDecCnt.fetch_add(1ull, std::memory_order_relaxed);
        if (!matRes.ok) {
            cpuMirrorStats_.xrayPendDecNullCnt.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    CpuMirrorToken realTok{};
    if (matRes.ok && mirror) {
        (void)InternTokenFromPendingResult(matRes, realTok);
    }
    if (xrayOn) ::QueryPerformanceCounter(&tXr3);
    // Register before publishing so a subsequent VA notification can find both
    // the local slot and its history, even if the slot has been overwritten.
    if (matRes.ok && matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
        TrackDeferredVaSlot(matRes.deferredUmaTex.titleAddr, heap.heapId_, slotIndex, snapSeq);
    } else if (matRes.ok && matRes.umaFallbackBufTitleVa != 0ull &&
               deferredVaSlotCount_.load(std::memory_order_relaxed) < 32768ull) {
        const bool trackLocalSlot = (slotIndex < heap.DirectVisibleCount());
        TrackDeferredVaSlot(matRes.umaFallbackBufTitleVa,
                            trackLocalSlot ? heap.heapId_ : 0ull,
                            trackLocalSlot ? slotIndex : 0u,
                            snapSeq);
    }
    if (xrayOn) {
        ::QueryPerformanceCounter(&tXr4);
        cpuMirrorStats_.xrayPendTrackTicks.fetch_add(
            static_cast<UINT64>((tXr1.QuadPart - tXr0.QuadPart) + (tXr4.QuadPart - tXr3.QuadPart)),
            std::memory_order_relaxed);
        cpuMirrorStats_.xrayPendDecTicks.fetch_add(
            static_cast<UINT64>(tXr2.QuadPart - tXr1.QuadPart), std::memory_order_relaxed);
        cpuMirrorStats_.xrayPendInternTicks.fetch_add(
            static_cast<UINT64>(tXr3.QuadPart - tXr2.QuadPart), std::memory_order_relaxed);
    }
    const PendingRawEpochStamp stamp = BuildPendingRawEpochStamp(
        trackedReqVa, matRes.ok, realTok, decodeVaEpoch, decodeTopologyEpoch);
    if (matRes.ok && matRes.isDeferredUmaTex &&
        matRes.deferredUmaTex.titleAddr != 0ull &&
        matRes.deferredUmaTex.titleAddr != trackedReqVa) {
        TrackPendingRawVaAddress(matRes.deferredUmaTex.titleAddr, stamp.guardShard, stamp.epoch);
    }
    const auto classifyFastPending = [](const PendingRawMaterializeResult& r) noexcept -> uint8_t {
        if (!r.ok) return PendingRawHistoryStore::kFastClassNull;
        if (r.isDeferredUmaTex || r.isUav) return PendingRawHistoryStore::kFastClassNotBuffer;
        if (r.useDefaultDesc) return PendingRawHistoryStore::kFastClassUnknown;
        return (r.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER)
            ? PendingRawHistoryStore::kFastClassBufferSrv
            : PendingRawHistoryStore::kFastClassNotBuffer;
    };
    const bool historyPublished = IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch) &&
        pendingRawHistory_.UpdateMaterialized(
            snapSeq, matRes.ok, realTok, *this, stamp, classifyFastPending(matRes));
    bool seqMatched = false;
    {
        std::unique_lock stripeLock(heap.PendingRawStripe(slotIndex).lock);
        if (!historyPublished || !IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch)) {
            return false;
        }
        if (entry->seq == snapSeq) {
            seqMatched = true;
            entry->cachedMirrorToken = realTok;
            entry->SetMaterializedEpoch(stamp.epoch, stamp.epochMode, stamp.vaShard, stamp.nullRetryBucket);
            entry->state = matRes.ok ? Heap::kPendingStateMaterializedOk
                                     : Heap::kPendingStateMaterializedNull;
            // Decoded history is not native publication. The commit path retires
            // dirty only after native bytes and metadata are both installed.
        }
    }
    if (seqMatched && commitNativeSlot) {
        CommitPendingResultToNativeSlot(
            heap, slotIndex, snapSeq, matRes, realTok, stamp.epoch,
            allowDeferredTexCreate, outAttemptedDeferredCreate, stamp.guardShard);
    }
    if (!IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch)) {
        return false;
    }
    if (outRealToken) {
        *outRealToken = realTok;
    }
    if (outResult) {
        *outResult = std::move(matRes);
        return outResult->ok;
    }
    return matRes.ok;
}

void ScarlettDescriptorBridge::CommitPendingResultToNativeSlot(Heap& heap, UINT slot, uint64_t expectedSeq,
    const PendingRawMaterializeResult& res,
    const CpuMirrorToken& realTok,
    uint64_t expectedGuardEpoch,
    bool allowDeferredTexCreate,
    bool* outAttemptedDeferredCreate,
    uint16_t guardVaShard) const noexcept
{
    if (outAttemptedDeferredCreate) {
        *outAttemptedDeferredCreate = false;
    }
    if (!device_ || slot >= heap.LogicalCount()) {
        return;
    }
    ComPtr<ID3D12Resource> deferredMatRes;
    D3D12_SHADER_RESOURCE_VIEW_DESC deferredMatSrv{};
    HRESULT deferredMatHr = S_OK;
    bool hasDeferredMat = false;
    uint64_t deferredEvictEpoch = 0ull;
    if (res.ok && res.isDeferredUmaTex &&
        realTok.magic == kCpuMirrorTokenMagic) {
        deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        hasDeferredMat = PreMaterializeDeferredUmaTexToken(
            realTok, deferredMatRes, deferredMatSrv, nullptr, /*allowCreate=*/false, &deferredMatHr);
        if (!hasDeferredMat && allowDeferredTexCreate) {
            if (outAttemptedDeferredCreate) {
                *outAttemptedDeferredCreate = true;
            }
            hasDeferredMat = PreMaterializeDeferredUmaTexToken(
                realTok, deferredMatRes, deferredMatSrv, nullptr, /*allowCreate=*/true, &deferredMatHr);
        }
        if (hasDeferredMat &&
            deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch) {
            deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
            hasDeferredMat = PreMaterializeDeferredUmaTexToken(
                realTok, deferredMatRes, deferredMatSrv, nullptr, /*allowCreate=*/false);
        }
    }
    std::shared_ptr<const NativeView> displacedView;
    {
        std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
        if (Heap::PendingRawSlot* cur = heap.GetPendingRawSlot(slot)) {
            if (std::atomic_ref<uint64_t>(cur->seq).load(std::memory_order_acquire) != expectedSeq) {
                return;
            }
        }
        if (!IsPendingRawGuardCurrent(guardVaShard, expectedGuardEpoch)) {
            return;
        }
        if (hasDeferredMat &&
            deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch) {
            return;
        }
        uint64_t mirrorSig = 0ull;
        if (!heap.IsPendingRawDirty(slot)) {
            return; // A competing materializer already completed this sequence.
        }
        bool replaced = false;
        if (!ReadPendingRawSlotSignature(heap, slot, expectedSeq, mirrorSig, &replaced)) {
            if (replaced) {
                // Mirror sync owns the title's replacement. An unreadable
                // token remains retryable.
                FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedGuardEpoch, guardVaShard);
            }
            return;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
        const bool copyVisible = (slot < heap.DirectVisibleCount());
        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
            ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
            : D3D12_CPU_DESCRIPTOR_HANDLE{};
        heap.InvalidateWriteMemo(slot);
        ID3D12Resource* const nativeUav = (res.ok && res.isUav && res.resource)
            ? ScarlettResource::UnwrapIfMaterialized(res.resource.Get()) : nullptr;
        if (!res.ok || res.umaBacking.IsRetired() || (res.isUav && !nativeUav && !res.isNull)) {
            if (heap.nullDescriptor_.ptr != 0u) {
                device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                }
            }
            if (heap.HasRawTwinStaging()) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
            }
            if (copyVisible && heap.HasRawTwinSlot(slot)) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
            }
            UpdateSlotShadowLocked(heap, slot, UavShadowEntry{});
            displacedView = ResetNativeViewLocked(heap, slot);
            heap.SetEncodedStride(slot, 0u);
            heap.initialized_[slot].store(
                heap.nullDescriptor_.ptr ? Heap::kSlotStateNative : Heap::kSlotStateUninitialized,
                std::memory_order_release);
            PublishPendingMirrorSigLocked(heap, slot, mirrorSig, false);
            heap.ClearDeferredTexPending(slot);
        } else if (res.isDeferredUmaTex) {
            UpdateSlotShadowLocked(heap, slot, UavShadowEntry{});
            bool noAccessDeferredRetry = false;
            if (hasDeferredMat && deferredMatRes) {
                WriteDeferredSrvToSlotLocked(heap, slot, deferredMatRes.Get(), deferredMatSrv);
                displacedView = InstallResolvedSlotViewLocked(
                    heap, slot, deferredMatRes.Get(), nullptr, false, &deferredMatSrv,
                    nullptr, {}, 0ull, 0u, 0ull, nullptr, {},
                    UmaBackingSpan::FromBytes(res.deferredUmaTex.titleAddr, res.deferredUmaTex.backingBytes));
                PublishPendingMirrorSigLocked(heap, slot, mirrorSig, true);
                heap.ClearDeferredTexPending(slot);
            } else {
                const D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv = MakeNullDeferredTexSrvDesc(res.deferredUmaTex);
                ID3D12Resource* const neutralRes = ResolveNeutralDeferredTexResource(nullSrv.ViewDimension, nullSrv.Format);
                WriteDeferredSrvToSlotLocked(heap, slot, neutralRes, nullSrv);
                displacedView = ResetNativeViewLocked(heap, slot);
                if (!allowDeferredTexCreate) {
                    // Budgeted background work will upgrade this exact placeholder.
                    if (copyVisible) {
                        QueuePublishedDeferredPlaceholderLocked(heap, slot, mirrorSig);
                    }
                } else {
                    PublishPendingMirrorSigLocked(heap, slot, mirrorSig, false);
                    heap.ClearDeferredTexPending(slot);
                    if (copyVisible &&
                        deferredMatHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) &&
                        res.deferredUmaTex.titleAddr != 0ull) {
                        heap.SetDeferredTexNoAccess(slot);
                        noAccessDeferredRetry = true;
                    }
                }
            }
            heap.SetEncodedStride(slot, 0u);
            heap.initialized_[slot].store(
                (!hasDeferredMat && (!allowDeferredTexCreate || noAccessDeferredRetry))
                    ? Heap::kSlotStateDeferredPlaceholder : Heap::kSlotStateNative,
                std::memory_order_release);
        } else if (res.isUav) {
            ID3D12Resource* const natRes = nativeUav;
            ID3D12Resource* natCounter = res.counter.Get();
            if (natCounter) {
                natCounter = ScarlettResource::UnwrapIfMaterialized(natCounter);
            }
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavPtr = res.useDefaultDesc ? nullptr : &res.uavDesc;
            device_->CreateUnorderedAccessView(natRes, natCounter, uavPtr, dstStaging);
            if (copyVisible) {
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
            }
            UavShadowEntry slotShadow = res.uavShadow;
            UavShadowEntry rawTwinShadow{};
            if (heap.HasRawTwinStaging() || (copyVisible && heap.HasRawTwinSlot(slot))) {
                WriteRawTwinUavToHandles(
                    heap, natRes, uavPtr,
                    heap.RawTwinStagingCpuAt(slot),
                    copyVisible ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{},
                    nullptr, &rawTwinShadow);
            }
            if (natRes) {
                GpuWrittenResourceTracker::Instance().MarkUavWritten(natRes, uavPtr);
            }
            if (natCounter) {
                GpuWrittenResourceTracker::Instance().MarkWritten(natCounter, 0ull, UINT64_MAX);
            }
            const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(uavPtr);
            SetRawTwinShadowProjection(rawTwinShadow, slotShadow, res.Projection());
            displacedView = InstallResolvedSlotViewLocked(
                heap, slot, natRes, natCounter, true, nullptr, uavPtr, {}, 0ull, 0u, 0ull, &slotShadow,
                res.Projection());
            heap.SetEncodedStride(slot, stride);
            UpdateSlotShadowLocked(heap, slot, std::move(slotShadow), std::move(rawTwinShadow));
            heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            PublishPendingMirrorSigLocked(heap, slot, mirrorSig, true);
            heap.ClearDeferredTexPending(slot);
        } else {
            ID3D12Resource* natRes = res.resource.Get();
            if (natRes && !res.resourceIsNativeUnwrapped) {
                natRes = ScarlettResource::UnwrapIfMaterialized(natRes);
            }
            const D3D12_SHADER_RESOURCE_VIEW_DESC* srvPtr = res.useDefaultDesc ? nullptr : &res.srvDesc;
            device_->CreateShaderResourceView(natRes, srvPtr, dstStaging);
            if (copyVisible) {
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, heap.type_);
            }
            UavShadowEntry slotShadow = res.uavShadow;
            UavShadowEntry rawTwinShadow{};
            if (heap.HasRawTwinStaging() || (copyVisible && heap.HasRawTwinSlot(slot))) {
                WriteRawTwinSrvToHandles(
                    heap, natRes, srvPtr,
                    heap.RawTwinStagingCpuAt(slot),
                    copyVisible ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{},
                    nullptr, &rawTwinShadow);
            }
            const UINT stride = res.encodedStride ? res.encodedStride : ViewStride(srvPtr);
            SetRawTwinShadowProjection(rawTwinShadow, slotShadow, res.Projection());
            displacedView = InstallResolvedSlotViewLocked(
                heap, slot, natRes, nullptr, false, srvPtr, nullptr, {}, 0ull, 0u, 0ull, &slotShadow,
                res.Projection(), res.UmaBackingForPublish());
            heap.SetEncodedStride(slot, stride);
            UpdateSlotShadowLocked(heap, slot, std::move(slotShadow), std::move(rawTwinShadow));
            heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            PublishPendingMirrorSigLocked(heap, slot, mirrorSig, natRes != nullptr || res.isNull);
            heap.ClearDeferredTexPending(slot);
        }
        FinishPendingRawNativeSlotLocked(heap, slot, expectedSeq, expectedGuardEpoch, guardVaShard);
    }
    displacedView.reset();
}

void ScarlettDescriptorBridge::TryReviveEvictedDirectOriginSlot(
    const CpuMirrorToken& pendingTok, const CpuMirrorToken& resolvedTok) const noexcept
{
    if (resolvedTok.magic != kCpuMirrorTokenMagic || IsPendingRawToken(resolvedTok)) {
        return;
    }
    const uint8_t readyKind = UnpackKind(resolvedTok.kindAndGen);
    if (readyKind == kCpuMirrorKindDeferredUmaTex ||
        (readyKind != kCpuMirrorKindSrv && readyKind != kCpuMirrorKindUav &&
         readyKind != kCpuMirrorKindLazySrv && readyKind != kCpuMirrorKindLazyUav)) {
        return;
    }
    const uint32_t srcHeapIdLow = pendingTok.view.encodedStride;
    if (srcHeapIdLow == 0u) {
        return;
    }
    const UINT srcSlot = pendingTok.view.recordId & ~kPendingRawRecordFlag;
    if (!HasEvictedDirectOriginSlotHint(srcSlot)) {
        return;
    }
    BridgeSharedLockGuard lock(*this);
    Heap* const srcHeap = FindHeapByLowIdLocked(srcHeapIdLow);
    if (!srcHeap || !srcHeap->mirrorXboxCpu_ || srcSlot >= srcHeap->DirectVisibleCount()) {
        return;
    }
    auto* const sigs = srcHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    if (!sigs || srcSlot >= srcHeap->lastSyncedTokenSigCount_) {
        return;
    }
    const uint64_t expectedEvicted = ComputeEvictedTokenSig(ComputeCpuMirrorTokenSig(pendingTok));
    if (expectedEvicted == 0ull ||
        sigs[srcSlot].load(std::memory_order_acquire) != expectedEvicted) {
        return;
    }
    if (srcHeap->EnqueueVaRebindDirtySlot(srcSlot) && srcSlot < kEvictedDirectBufHintSlots) {
        size_t directCoveringHeaps = 0u;
        for (const Heap* h : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
            if (h && h->mirrorXboxCpu_ && srcSlot < h->DirectVisibleCount()) {
                ++directCoveringHeaps;
            }
        }
        if (directCoveringHeaps <= 1u) {
            ClearEvictedDirectBufSlotHint(srcSlot);
        }
    }
}

bool ScarlettDescriptorBridge::ResolvePendingRawToken(const CpuMirrorToken& tok,
    bool allowMaterialize,
    CpuMirrorToken& outRealToken,
    PendingRawMaterializeResult* outResult,
    std::shared_ptr<const MirrorViewRecord>* outRecord,
    PendingRawEpochStamp* outStamp,
    bool allowReviveOrigin) const noexcept
{
    outRealToken = {};
    if (outRecord) {
        outRecord->reset();
    }
    if (outStamp) {
        *outStamp = {};
    }
    if (!IsPendingRawToken(tok) || tok.view.reserved == 0ull) {
        return false;
    }
    const uint64_t seq = tok.view.reserved;
    const uint32_t contentId = static_cast<uint32_t>(seq >> 32u);
    const auto reuseReady = [&](const CpuMirrorToken& ready, const PendingRawEpochStamp& stamp) noexcept {
        if (!outResult && !outRecord) {
            if (ready.magic != kCpuMirrorTokenMagic || IsPendingRawToken(ready)) {
                return false;
            }
            const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
            if (!store || !store->IsRecordLiveWithKind(
                    ready.view.recordId, UnpackGen(ready.kindAndGen), UnpackKind(ready.kindAndGen))) {
                return false;
            }
            if (!IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch)) {
                return false;
            }
            outRealToken = ready;
            if (outStamp) {
                *outStamp = stamp;
            }
            return true;
        }
        auto record = LookupCpuMirrorViewRecord(ready);
        if (!record || !IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch) ||
            (outResult && (record->kind != kCpuMirrorKindDeferredUmaTex || !record->deferredUmaTex))) {
            return false;
        }
        if (outResult) {
            *outResult = {};
            outResult->ok = true;
            outResult->isDeferredUmaTex = true;
            outResult->deferredUmaTex = *record->deferredUmaTex;
        }
        if (outRecord) {
            *outRecord = std::move(record);
        }
        outRealToken = ready;
        if (outStamp) {
            *outStamp = stamp;
        }
        return true;
    };

    // The history key identifies immutable raw bytes, independent of the
    // source heap and slot lifetime. Hot lookups need only the two stores.
    const bool xrayOn = PhaseProfileRuntimeEnabled();
    LARGE_INTEGER tHist0{}, tHist1{};
    if (xrayOn) ::QueryPerformanceCounter(&tHist0);
    CpuMirrorToken historyToken{};
    uint8_t historyState = Heap::kPendingStatePending;
    PendingRawEpochStamp histStamp{};
    if (pendingRawHistory_.TryLookupMaterializedState(seq, *this, historyState, historyToken, &histStamp)) {
        if (xrayOn) {
            ::QueryPerformanceCounter(&tHist1);
            cpuMirrorStats_.xrayPendHistTicks.fetch_add(
                static_cast<UINT64>(tHist1.QuadPart - tHist0.QuadPart), std::memory_order_relaxed);
        }
        if (historyState == Heap::kPendingStateMaterializedNull) {
            if (outStamp) {
                *outStamp = histStamp;
            }
            return false;
        }
        if (reuseReady(historyToken, histStamp)) {
            descriptor_bridge_detail::CountRawDescriptorWork(
                descriptor_bridge_detail::RawDescriptorWork::MatHistoryHit);
            if (allowReviveOrigin) {
                TryReviveEvictedDirectOriginSlot(tok, outRealToken);
            }
            return true;
        }
    } else if (xrayOn) {
        ::QueryPerformanceCounter(&tHist1);
        cpuMirrorStats_.xrayPendHistTicks.fetch_add(
            static_cast<UINT64>(tHist1.QuadPart - tHist0.QuadPart), std::memory_order_relaxed);
    }

    // Legacy fallback ONLY when seq has no contentId (non-history token).
    // All mirrored tokens carry contentId != 0 and decode single-flight directly
    // from PendingRawHistoryStore without acquiring BridgeSharedLockGuard or double-decoding.
    if (contentId == 0u) {
        BridgeSharedLockGuard lock(*this);
        const UINT srcSlot = tok.view.recordId & ~kPendingRawRecordFlag;
        if (Heap* srcHeap = FindHeapByLowIdLocked(tok.view.encodedStride)) {
            if (Heap::PendingRawSlot* entry =
                    srcSlot < srcHeap->LogicalCount() ? srcHeap->GetPendingRawSlot(srcSlot) : nullptr) {
                uint8_t state = Heap::kPendingStateEmpty;
                CpuMirrorToken cached{};
                PendingRawEpochStamp slotStamp{};
                {
                    std::shared_lock stripeLock(srcHeap->PendingRawStripe(srcSlot).lock);
                    if (entry->seq == seq) {
                        state = Heap::kPendingStatePending;
                        if (IsPendingRawSlotEpochCurrent(*entry)) {
                            state = entry->state;
                            cached = entry->cachedMirrorToken;
                            slotStamp = entry->MakeEpochStamp();
                        }
                    }
                }
                if (state == Heap::kPendingStateMaterializedOk && reuseReady(cached, slotStamp)) {
                    return true;
                }
                if (state == Heap::kPendingStateMaterializedNull) {
                    if (outStamp) {
                        *outStamp = slotStamp;
                    }
                    return false;
                }
                if (state != Heap::kPendingStateEmpty && allowMaterialize &&
                    MaterializePendingRawSlotLocked(*srcHeap, srcSlot, false, &outRealToken,
                                                    outResult, true, nullptr, seq)) {
                    if (outRecord) {
                        *outRecord = LookupCpuMirrorViewRecord(outRealToken);
                    }
                    return outResult != nullptr || outRealToken.magic == kCpuMirrorTokenMagic;
                }
            }
        }
        return false;
    }

    if (!allowMaterialize) {
        return false;
    }

    // Per-slot single-flight claim on PendingRawHistoryStore::nativeCommitClaim (otherwise unused
    // on history entries) so 12 concurrent recording workers never thundering-herd decode the same
    // contentId on a cache miss. Strict leaf-outermost claim: no bridge/stripe locks are held.
    struct HistoryDecodeClaim {
        enum : uint8_t {
            Unlocked = 0u,
            Locked = 1u,
            Contended = 2u,
        };

        uint8_t* state = nullptr;
        bool waited = false;

        void Acquire(uint8_t* ptr) noexcept
        {
            if (!ptr) {
                return;
            }
            std::atomic_ref<uint8_t> claim(*ptr);
            uint8_t expected = Unlocked;
            if (claim.compare_exchange_strong(
                    expected, Locked, std::memory_order_acquire, std::memory_order_relaxed)) {
                state = ptr;
                return;
            }
            waited = true;
            for (UINT spin = 0u; spin < 32u; ++spin) {
                if (claim.load(std::memory_order_relaxed) == Unlocked) {
                    expected = Unlocked;
                    if (claim.compare_exchange_weak(
                            expected, Locked, std::memory_order_acquire, std::memory_order_relaxed)) {
                        state = ptr;
                        return;
                    }
                }
                ::YieldProcessor();
            }
            for (;;) {
                if (claim.exchange(Contended, std::memory_order_acquire) == Unlocked) {
                    state = ptr;
                    return;
                }
                claim.wait(Contended, std::memory_order_relaxed);
            }
        }

        ~HistoryDecodeClaim() noexcept
        {
            if (state) {
                std::atomic_ref<uint8_t> claim(*state);
                if (claim.exchange(Unlocked, std::memory_order_release) == Contended) {
                    claim.notify_all();
                }
            }
        }
    } decodeClaim;
    decodeClaim.Acquire(pendingRawHistory_.AcquireDecodeClaimPtr(seq));

    if (decodeClaim.waited) {
        CpuMirrorToken postTok{};
        uint8_t postState = Heap::kPendingStatePending;
        PendingRawEpochStamp postStamp{};
        if (pendingRawHistory_.TryLookupMaterializedState(seq, *this, postState, postTok, &postStamp)) {
            if (xrayOn) {
                cpuMirrorStats_.xrayPendFlockHits.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (postState == Heap::kPendingStateMaterializedNull) {
                if (outStamp) {
                    *outStamp = postStamp;
                }
                return false;
            }
            if (reuseReady(postTok, postStamp)) {
                descriptor_bridge_detail::CountRawDescriptorWork(
                    descriptor_bridge_detail::RawDescriptorWork::MatHistoryHit);
                return true;
            }
        }
    }

    Heap::PendingRawSlot hist{};
    if (!pendingRawHistory_.Lookup(seq, hist)) {
        return false;
    }
    if (IsPendingRawSlotEpochCurrent(hist)) {
        const PendingRawEpochStamp curStamp = hist.MakeEpochStamp();
        if (hist.state == Heap::kPendingStateMaterializedOk && reuseReady(hist.cachedMirrorToken, curStamp)) {
            descriptor_bridge_detail::CountRawDescriptorWork(
                descriptor_bridge_detail::RawDescriptorWork::MatHistoryHit);
            return true;
        }
        if (hist.state == Heap::kPendingStateMaterializedNull) {
            if (outStamp) {
                *outStamp = curStamp;
            }
            return false;
        }
    }
    PendingRawMaterializeFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::shared_lock cbLock(pendingRawMatLock_);
        fn = pendingRawMatFn_.load(std::memory_order_relaxed);
        ctx = pendingRawMatCtx_;
    }
    if (!fn) {
        return false;
    }
    PendingRawWriteRequest req{};
    std::memcpy(req.resBytes, hist.resBytes, hist.resLen);
    std::memcpy(req.viewBytes, hist.viewBytes, hist.viewLen);
    req.resLen = hist.resLen;
    req.viewLen = hist.viewLen;
    req.isUav = (hist.isUav != 0u);
    req.destination = 0u;
    const UINT64 reqVa = ExtractPendingRawTitleVa(req.viewBytes, req.viewLen);
    const uint16_t reqVaShardTag = PendingRawVaShardTagForVa(reqVa);
    const uint64_t histTopologyEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
    const uint64_t histVaEpoch = ReadPendingRawVaEpoch(reqVaShardTag);
    PendingRawMaterializeResult matRes{};
    descriptor_bridge_detail::CountRawDescriptorWork(
        descriptor_bridge_detail::RawDescriptorWork::MatDecode);
    LARGE_INTEGER tXr0{}, tXr1{}, tXr2{}, tXr3{}, tXr4{};
    if (xrayOn) ::QueryPerformanceCounter(&tXr0);
    const UINT64 trackedReqVa = TrackConcretePendingRawVa(req, reqVaShardTag, histVaEpoch);
    if (xrayOn) ::QueryPerformanceCounter(&tXr1);
    (void)fn(ctx, req, false, matRes);
    const auto attachHistoryShadow = [&](ID3D12Resource* srcRes, UINT64 startBytes, UINT64 spanBytes) noexcept -> bool {
        D3D12_HEAP_PROPERTIES hp{};
        if (!srcRes ||
            FAILED(GetBufferBackingHeapProperties(*srcRes, &hp, nullptr)) ||
            hp.Type == D3D12_HEAP_TYPE_READBACK) {
            return false;
        }
        ComPtr<ID3D12Resource> shadowRes;
        if (!AcquireUnalignedRawBufferShadow(srcRes, startBytes, spanBytes, false, shadowRes) || !shadowRes) {
            return false;
        }
        matRes.uavShadow = BuildBufferRangeShadowEntry(
            shadowRes, srcRes, startBytes, spanBytes, true, matRes.Projection());
        d3d12_internal::translated_gfx_detail::NoteDirectBindlessShadowHeapMaterialized();
        matRes.resource = std::move(shadowRes);
        matRes.resourceIsNativeUnwrapped = true;
        return true;
    };
    FinalizeDecodedPendingRawBufferSrv(device_.Get(), req, matRes, /*fromHistory=*/true, attachHistoryShadow);
    if (xrayOn) {
        ::QueryPerformanceCounter(&tXr2);
        cpuMirrorStats_.xrayPendDecCnt.fetch_add(1ull, std::memory_order_relaxed);
        if (!matRes.ok) {
            cpuMirrorStats_.xrayPendDecNullCnt.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    CpuMirrorToken realTok{};
    if (matRes.ok && cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
        (void)InternTokenFromPendingResult(matRes, realTok);
    }
    if (xrayOn) ::QueryPerformanceCounter(&tXr3);
    if (matRes.ok && matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
        TrackDeferredVaSlot(matRes.deferredUmaTex.titleAddr, 0ull, 0u, seq);
    } else if (matRes.ok && matRes.umaFallbackBufTitleVa != 0ull &&
               deferredVaSlotCount_.load(std::memory_order_relaxed) < 32768ull) {
        TrackDeferredVaSlot(matRes.umaFallbackBufTitleVa, 0ull, 0u, seq);
    }
    if (xrayOn) {
        ::QueryPerformanceCounter(&tXr4);
        cpuMirrorStats_.xrayPendTrackTicks.fetch_add(
            static_cast<UINT64>((tXr1.QuadPart - tXr0.QuadPart) + (tXr4.QuadPart - tXr3.QuadPart)),
            std::memory_order_relaxed);
        cpuMirrorStats_.xrayPendDecTicks.fetch_add(
            static_cast<UINT64>(tXr2.QuadPart - tXr1.QuadPart), std::memory_order_relaxed);
        cpuMirrorStats_.xrayPendInternTicks.fetch_add(
            static_cast<UINT64>(tXr3.QuadPart - tXr2.QuadPart), std::memory_order_relaxed);
    }
    const PendingRawEpochStamp stamp = BuildPendingRawEpochStamp(
        trackedReqVa, matRes.ok, realTok, histVaEpoch, histTopologyEpoch);
    if (matRes.ok && matRes.isDeferredUmaTex &&
        matRes.deferredUmaTex.titleAddr != 0ull &&
        matRes.deferredUmaTex.titleAddr != trackedReqVa) {
        TrackPendingRawVaAddress(matRes.deferredUmaTex.titleAddr, stamp.guardShard, stamp.epoch);
    }
    const auto classifyFastPending = [](const PendingRawMaterializeResult& r) noexcept -> uint8_t {
        if (!r.ok) return PendingRawHistoryStore::kFastClassNull;
        if (r.isDeferredUmaTex || r.isUav) return PendingRawHistoryStore::kFastClassNotBuffer;
        if (r.useDefaultDesc) return PendingRawHistoryStore::kFastClassUnknown;
        return (r.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER)
            ? PendingRawHistoryStore::kFastClassBufferSrv
            : PendingRawHistoryStore::kFastClassNotBuffer;
    };
    if (!IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch) ||
        !pendingRawHistory_.UpdateMaterialized(
            seq, matRes.ok, realTok, *this, stamp, classifyFastPending(matRes)) ||
        !IsPendingRawGuardCurrent(stamp.guardShard, stamp.epoch)) {
        return false;
    }
    if (outStamp) {
        *outStamp = stamp;
    }
    if (!matRes.ok) {
        return false;
    }
    outRealToken = realTok;
    if (outRecord) {
        *outRecord = LookupCpuMirrorViewRecord(realTok);
    }
    if (allowReviveOrigin && outRealToken.magic == kCpuMirrorTokenMagic) {
        TryReviveEvictedDirectOriginSlot(tok, outRealToken);
    }
    if (outResult) {
        *outResult = std::move(matRes);
        return outResult->ok;
    }
    return outRealToken.magic == kCpuMirrorTokenMagic;
}

UINT ScarlettDescriptorBridge::UpgradeMaterializedLazySlotsInRange(Heap& heap, UINT index, UINT count) const noexcept
{
    if (!heap.metaBits_ || count == 0u || index >= heap.LogicalCount()) {
        return 0u;
    }
    if (heap.lazySrvCount_.load(std::memory_order_acquire) == 0u &&
        heap.lazyUavCount_.load(std::memory_order_acquire) == 0u) {
        return 0u;
    }
    const UINT clampedCount = (std::min)(count, heap.LogicalCount() - index);
    const UINT last = index + clampedCount - 1u;
    const UINT firstWord = index >> 6u;
    const UINT lastWord = last >> 6u;
    if (lastWord >= heap.metaWordCount_) {
        return 0u;
    }
    const bool isFullDirectScan = (index == 0u && clampedCount == heap.DirectVisibleCount());
    const auto readLazyMatCount = []() noexcept -> uint64_t {
        const uint64_t c = ScarlettResource::SnapshotStats().lazyResourcesMaterialized;
        std::atomic_thread_fence(std::memory_order_acquire);
        return c;
    };
    const uint64_t startLazySlotEpoch = heap.lazySlotMutEpoch_.load(std::memory_order_acquire);
    const uint64_t startLazyMat = isFullDirectScan ? readLazyMatCount() : 0ull;
    if (isFullDirectScan &&
        startLazySlotEpoch == heap.lastCheckedLazySlotEpoch_.load(std::memory_order_acquire) &&
        startLazyMat == heap.lastCheckedLazyMatCount_.load(std::memory_order_acquire)) {
        return 0u;
    }
    struct PendingLazySlot {
        UINT slot = 0u;
        bool isUav = false;
        LazySrvSlot srv{};
        LazyUavSlot uav{};
    };
    std::vector<PendingLazySlot> pending;
    try {
        std::shared_lock heapLock(heap.heapMutex_);
        const bool checkSrv = !heap.lazySrvSlots_.empty();
        const bool checkUav = !heap.lazyUavSlots_.empty();
        if (!checkSrv && !checkUav) {
            return 0u;
        }
        const size_t lazyTotal = heap.lazySrvSlots_.size() + heap.lazyUavSlots_.size();
        const size_t wordSpan = static_cast<size_t>(lastWord - firstWord) + 1u;
        if (lazyTotal <= 256u || lazyTotal <= wordSpan) {
            pending.reserve(lazyTotal);
            if (checkSrv) {
                for (const auto& kv : heap.lazySrvSlots_) {
                    if (kv.first < index || kv.first > last) continue;
                    PendingLazySlot entry{};
                    entry.slot = kv.first;
                    entry.isUav = false;
                    entry.srv = kv.second;
                    pending.push_back(std::move(entry));
                }
            }
            if (checkUav) {
                for (const auto& kv : heap.lazyUavSlots_) {
                    if (kv.first < index || kv.first > last) continue;
                    if (checkSrv && heap.lazySrvSlots_.find(kv.first) != heap.lazySrvSlots_.end()) {
                        continue;
                    }
                    PendingLazySlot entry{};
                    entry.slot = kv.first;
                    entry.isUav = true;
                    entry.uav = kv.second;
                    pending.push_back(std::move(entry));
                }
            }
        } else {
            for (UINT word = firstWord; word <= lastWord; ++word) {
                uint64_t bits = heap.metaBits_[word].load(std::memory_order_acquire);
                while (bits) {
                    const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(bits));
                    bits &= bits - 1u;
                    if (slot < index || slot > last) {
                        continue;
                    }
                    if (checkSrv) {
                        const auto it = heap.lazySrvSlots_.find(slot);
                        if (it != heap.lazySrvSlots_.end()) {
                            PendingLazySlot entry{};
                            entry.slot = slot;
                            entry.isUav = false;
                            entry.srv = it->second;
                            pending.push_back(std::move(entry));
                            continue;
                        }
                    }
                    if (checkUav) {
                        const auto it = heap.lazyUavSlots_.find(slot);
                        if (it != heap.lazyUavSlots_.end()) {
                            PendingLazySlot entry{};
                            entry.slot = slot;
                            entry.isUav = true;
                            entry.uav = it->second;
                            pending.push_back(std::move(entry));
                        }
                    }
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return 0u;
    }
    UINT upgraded = 0u;
    for (const auto& cand : pending) {
        const Span span{&heap, cand.slot, 1u};
        if (!CanMirror(span)) {
            continue;
        }
        if (!cand.isUav) {
            if (!cand.srv.resourceHandle) {
                continue;
            }
            ComPtr<ScarlettResource> sr = cand.srv.resourceHandle->AcquireStrong();
            if (!sr) continue;
            const auto binding = sr->SnapshotNativeBufferBinding();
            auto* const nativeRes = binding.native.Get();
            if (!nativeRes) {
                continue;
            }
            const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc =
                cand.srv.hasRawDesc ? &cand.srv.rawDesc : nullptr;
            PendingRawMaterializeResult projectedView{};
            const HRESULT projectionHr = PrepareProjectedSrv(binding, rawDesc, projectedView);
            if (FAILED(projectionHr)) continue;
            const bool projected = projectionHr == S_OK;
            const auto projection = projectedView.Projection();
            D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
            ScarlettViewReconcileResult srvDiag{};
            const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc = projected ? &projectedView.srvDesc :
                ReconcileDesktopSrvDesc(*device_.Get(), sr.Get(), rawDesc, reconciled, DXGI_FORMAT_UNKNOWN,
                    &srvDiag, /*allowCrossFormatSrvBacking=*/true);
            if (srvDiag.descReadFailed || srvDiag.unsupportedOnDevice) {
                continue;
            }
            const UINT encodedStride = projected ? projectedView.encodedStride : ViewStride(effDesc);
            ID3D12Resource* boundRes = projected ? projectedView.resource.Get() : nativeRes;
            ComPtr<ID3D12Resource> packedHdrTwin;
            UavShadowEntry unalignedShadowEntry = std::move(projectedView.uavShadow);
            if (projected && unalignedShadowEntry.shadowResource) unalignedShadowEntry.projection = projection;
            if (srvDiag.requiresCrossFormatSrvBacking) {
                // Publish a typed null if the packed HDR twin cannot be created.
                bool usedDirectCast = false;
                boundRes = view_reconcile_detail::TryResolvePackedHdrSrvBacking(
                    *device_.Get(), nativeRes, reconciled.Format, packedHdrTwin, usedDirectCast) ? packedHdrTwin.Get() : nullptr;
            } else if (!projected && !PrepareRawBufferView(boundRes, effDesc, reconciled, unalignedShadowEntry)) {
                continue;
            }
            std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
            std::unique_lock heapLock(heap.heapMutex_);
            const auto it = heap.lazySrvSlots_.find(cand.slot);
            if (it == heap.lazySrvSlots_.end() || !it->second.Matches(cand.srv)) {
                continue;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(cand.slot);
            device_->CreateShaderResourceView(boundRes, effDesc, nativeSlot);
            UavShadowEntry rawTwinShadow{};
            const bool directRawTwin =
                cand.slot < heap.DirectVisibleCount() && heap.HasRawTwinSlot(cand.slot);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinSrvToHandles(
                    heap, boundRes, effDesc, heap.RawTwinStagingCpuAt(cand.slot), {},
                    nullptr, &rawTwinShadow);
            } else if (directRawTwin) {
                WriteRawTwinSrvToHandles(
                    heap, boundRes, effDesc, {}, heap.RawTwinVisibleCpuAt(cand.slot),
                    nullptr, &rawTwinShadow);
            }
            SetRawTwinShadowProjection(rawTwinShadow, unalignedShadowEntry, projection);
            if (!unalignedShadowEntry.shadowResource && rawTwinShadow.shadowResource) {
                unalignedShadowEntry = std::move(rawTwinShadow);
                rawTwinShadow = {};
            }
            if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
                CpuMirrorToken mirrorTok{};
                const bool hasTok = InternSrvMirrorToken(boundRes, effDesc, encodedStride, mirrorTok,
                    unalignedShadowEntry.shadowResource ? &unalignedShadowEntry : nullptr,
                    SrvMirrorTokenUsage::Title, 0ull, projection.titleVa, projection.token);
                if (!Publish(span, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                    continue;
                }
            } else {
                if (!Publish(span)) {
                    continue;
                }
            }
            heap.SetEncodedStride(cand.slot, encodedStride);
            UavShadowEntry viewShadow;
            if (boundRes == unalignedShadowEntry.shadowResource.Get()) {
                viewShadow = unalignedShadowEntry;
            }
            if (unalignedShadowEntry.shadowResource) {
                try {
                    heap.SetUavShadowLocked(cand.slot, std::move(unalignedShadowEntry));
                    if (rawTwinShadow.shadowResource) {
                        heap.SetRawTwinShadowLocked(cand.slot, std::move(rawTwinShadow));
                    }
                    heap.SetMetaBit(cand.slot);
                } catch (const std::bad_alloc&) {
                }
            }
            try {
                auto view = std::make_shared<NativeView>();
                view->resource = boundRes;
                view->unordered = false;
                view->projection = projection;
                SetNativeViewShadowSource(*view, viewShadow);
                if (effDesc) {
                    std::memcpy(&view->srv, effDesc, sizeof(*effDesc));
                }
                const UINT byteCount = heap.cpuRanges_[1].increment;
                if (effDesc && byteCount <= 64u &&
                    descriptor_bridge_detail::SehCopyMemory(
                        view->bytes.data(), reinterpret_cast<const void*>(nativeSlot.ptr), byteCount)) {
                    view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                }
                const uint64_t quickKey = view->key ? view->key : 1u;
                (void)StoreNativeViewLocked(heap, cand.slot, std::move(view));
                heap.SetDirty(cand.slot, false);
                heap.slotQuickKeys_[cand.slot].store(quickKey, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                (void)ResetNativeViewLocked(heap, cand.slot);
            }
            heap.lazySrvSlots_.erase(it);
            heap.SyncLazySlotCountsLocked(false);
            const bool stillHasMeta =
                heap.HasAnyUavShadowAtLocked(cand.slot) ||
                (!heap.lazyUavSlots_.empty() &&
                 heap.lazyUavSlots_.find(cand.slot) != heap.lazyUavSlots_.end());
            if (!stillHasMeta) {
                heap.ClearMetaBit(cand.slot);
            }
            heap.InvalidateWriteMemo(cand.slot);
            ++upgraded;
            continue;
        }

        if (!cand.uav.resourceHandle) {
            continue;
        }
        ComPtr<ScarlettResource> sr = cand.uav.resourceHandle->AcquireStrong();
        if (!sr) continue;
        const auto binding = sr->SnapshotNativeBufferBinding();
        auto* const nativeRes = binding.native.Get();
        if (!nativeRes) {
            continue;
        }
        const auto counterSr = cand.uav.counterHandle ? cand.uav.counterHandle->AcquireStrong() :
            ScarlettResource::AcquireFromResource(cand.uav.eagerCounter.Get());
        if (cand.uav.counterHandle && !counterSr) continue;
        const auto counterBinding = counterSr ? counterSr->SnapshotNativeBufferBinding() :
            ScarlettResource::NativeBufferBinding{cand.uav.eagerCounter};
        auto* counterNative = counterBinding.native.Get();
        if ((cand.uav.counterHandle || cand.uav.eagerCounter) && !counterNative) continue;
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc =
            cand.uav.hasRawDesc ? &cand.uav.rawDesc : nullptr;
        PendingRawMaterializeResult projectedView{};
        const HRESULT projectionHr = PrepareProjectedUav(binding, counterBinding, rawDesc, projectedView);
        if (FAILED(projectionHr)) continue;
        const bool projected = projectionHr == S_OK;
        const auto projection = projectedView.Projection();
        if (projected) counterNative = projectedView.counter.Get();
        const D3D12_RESOURCE_DESC resDesc = nativeRes->GetDesc();
        const bool deferRawBufferAlignment =
            !counterNative && resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            (resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
        D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult uavDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = projected ? &projectedView.uavDesc :
            ReconcileDesktopUavDesc(*device_.Get(), sr.Get(), rawDesc, reconciled, DXGI_FORMAT_UNKNOWN,
                &uavDiag, deferRawBufferAlignment);
        if (uavDiag.descReadFailed) {
            continue;
        }
        const bool needsShadow = !projected && NeedsUavShadow(resDesc, effDesc, uavDiag);
        if (!needsShadow) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* finalDesc = projected ? effDesc :
                ClampUavDescToResource(resDesc, effDesc, clampedDesc);
            const UINT encodedStride = projected ? projectedView.encodedStride : ViewStride(finalDesc);
            ID3D12Resource* boundRes = projected ? projectedView.resource.Get() : nativeRes;
            UavShadowEntry unalignedShadowEntry = std::move(projectedView.uavShadow);
            if (projected && unalignedShadowEntry.shadowResource) unalignedShadowEntry.projection = projection;
            if (!projected && !counterNative &&
                !PrepareRawBufferView(boundRes, finalDesc, clampedDesc, unalignedShadowEntry)) {
                continue;
            }
            std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
            std::unique_lock heapLock(heap.heapMutex_);
            const auto it = heap.lazyUavSlots_.find(cand.slot);
            if (it == heap.lazyUavSlots_.end() || !it->second.Matches(cand.uav)) {
                continue;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = heap.CpuAt(cand.slot);
            device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, nativeSlot);
            if (boundRes) {
                GpuWrittenResourceTracker::Instance().MarkUavWritten(boundRes, finalDesc);
            }
            if (counterNative) {
                GpuWrittenResourceTracker::Instance().MarkWritten(counterNative, 0ull, UINT64_MAX);
            }
            UavShadowEntry rawTwinShadow{};
            const bool directRawTwin =
                cand.slot < heap.DirectVisibleCount() && heap.HasRawTwinSlot(cand.slot);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinUavToHandles(
                    heap, boundRes, finalDesc, heap.RawTwinStagingCpuAt(cand.slot), {},
                    nullptr, &rawTwinShadow);
            } else if (directRawTwin) {
                WriteRawTwinUavToHandles(
                    heap, boundRes, finalDesc, {}, heap.RawTwinVisibleCpuAt(cand.slot),
                    nullptr, &rawTwinShadow);
            }
            SetRawTwinShadowProjection(rawTwinShadow, unalignedShadowEntry, projection);
            if (!unalignedShadowEntry.shadowResource && rawTwinShadow.shadowResource) {
                unalignedShadowEntry = std::move(rawTwinShadow);
                rawTwinShadow = {};
            }
            if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_) {
                CpuMirrorToken mirrorTok{};
                const bool hasTok = InternUavMirrorToken(
                    boundRes, counterNative, finalDesc, encodedStride, mirrorTok,
                    unalignedShadowEntry.shadowResource ? &unalignedShadowEntry : nullptr,
                    false, projection.titleVa, projection.token, projection.counterToken);
                if (!Publish(span, hasTok ? &mirrorTok : nullptr, !hasTok)) {
                    continue;
                }
            } else {
                if (!Publish(span)) {
                    continue;
                }
            }
            heap.SetEncodedStride(cand.slot, encodedStride);
            UavShadowEntry viewShadow;
            if (boundRes == unalignedShadowEntry.shadowResource.Get()) {
                viewShadow = unalignedShadowEntry;
            }
            if (unalignedShadowEntry.shadowResource) {
                try {
                    heap.SetUavShadowLocked(cand.slot, std::move(unalignedShadowEntry));
                    if (rawTwinShadow.shadowResource) {
                        heap.SetRawTwinShadowLocked(cand.slot, std::move(rawTwinShadow));
                    }
                    heap.SetMetaBit(cand.slot);
                } catch (const std::bad_alloc&) {
                }
            }
            try {
                auto view = std::make_shared<NativeView>();
                view->resource = boundRes;
                view->counter = counterNative;
                view->unordered = true;
                view->projection = projection;
                SetNativeViewShadowSource(*view, viewShadow);
                if (finalDesc) {
                    std::memcpy(&view->uav, finalDesc, sizeof(*finalDesc));
                }
                const UINT byteCount = heap.cpuRanges_[1].increment;
                if (finalDesc && byteCount <= 64u &&
                    descriptor_bridge_detail::SehCopyMemory(
                        view->bytes.data(), reinterpret_cast<const void*>(nativeSlot.ptr), byteCount)) {
                    view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                }
                const uint64_t quickKey = view->key ? view->key : 1u;
                (void)StoreNativeViewLocked(heap, cand.slot, std::move(view));
                heap.SetDirty(cand.slot, false);
                heap.slotQuickKeys_[cand.slot].store(quickKey, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                (void)ResetNativeViewLocked(heap, cand.slot);
            }
            heap.lazyUavSlots_.erase(it);
            heap.SyncLazySlotCountsLocked(false);
            const bool stillHasMeta =
                heap.HasAnyUavShadowAtLocked(cand.slot) ||
                (!heap.lazySrvSlots_.empty() &&
                 heap.lazySrvSlots_.find(cand.slot) != heap.lazySrvSlots_.end());
            if (!stillHasMeta) {
                heap.ClearMetaBit(cand.slot);
            }
            heap.InvalidateWriteMemo(cand.slot);
            ++upgraded;
            continue;
        }

        ComPtr<ID3D12Resource> shadowResource;
        D3D12_UNORDERED_ACCESS_VIEW_DESC shadowStorage{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = nullptr;
        ID3D12Resource* effectiveCounter = counterNative;
        UINT encodedStride = 0u;
        bool reinterpretedHalf = false;
        if (!PrepareUavShadow(nativeRes, resDesc, rawDesc, effDesc, effectiveCounter, shadowResource,
                              shadowStorage, shadowUavDesc, encodedStride, false, reinterpretedHalf)) {
            continue;
        }
        UavShadowEntry shadowEntry = BuildUavShadowEntry(
            std::move(shadowResource), nativeRes, resDesc,
            cand.uav.hasRawDesc ? &cand.uav.rawDesc : effDesc, shadowUavDesc);
        std::shared_ptr<const NativeView> displacedView;
        std::lock_guard viewLock(heap.ViewStripe(cand.slot).mutex);
        std::unique_lock heapLock(heap.heapMutex_);
        const auto it = heap.lazyUavSlots_.find(cand.slot);
        if (it == heap.lazyUavSlots_.end() || !it->second.Matches(cand.uav)) {
            continue;
        }
        if (SUCCEEDED(PublishShadowUavSlotLocked(
                span, std::move(shadowEntry), effectiveCounter, shadowUavDesc, encodedStride, /*retryLazy=*/true, displacedView))) {
            ++upgraded;
        }
    }
    if (isFullDirectScan && upgraded == 0u &&
        heap.lazySlotMutEpoch_.load(std::memory_order_acquire) == startLazySlotEpoch &&
        readLazyMatCount() == startLazyMat) {
        heap.lastCheckedLazyMatCount_.store(startLazyMat, std::memory_order_release);
        heap.lastCheckedLazySlotEpoch_.store(startLazySlotEpoch, std::memory_order_release);
    }
    return upgraded;
}

bool ScarlettDescriptorBridge::MaterializeCpuMirrorTokenIntoSlot(const CpuMirrorToken& tok,
    D3D12_CPU_DESCRIPTOR_HANDLE dstVis,
    D3D12_CPU_DESCRIPTOR_HANDLE dstStaging,
    ComPtr<ID3D12Resource>& outRetainedRes,
    ComPtr<ID3D12Resource>& outRetainedCounter,
    uint32_t& outEncodedStride,
    UavShadowEntry* outShadowEntry,
    D3D12_SHADER_RESOURCE_VIEW_DESC* outSrvDesc,
    bool halfViewOverride,
    const Heap* rawTwinHeap,
    D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
    D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
    ComPtr<ID3D12Resource>* outExtraShadowRes,
    CbvSnapshotPtr* outCbvSnapshot,
    uint64_t* outTitleVa,
    UavShadowEntry* outRawTwinShadowEntry,
    OverflowMatMeta* outOverflowMeta,
    D3D12_UNORDERED_ACCESS_VIEW_DESC* outUavDesc,
    BufferViewProjection* outProjection,
    bool deferBufferUavMark) const noexcept
{
    const auto markMaterializedUavWritten = [&](
        ID3D12Resource* res, ID3D12Resource* counter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) noexcept {
        if (deferBufferUavMark) {
            MarkNonBufferUavWrittenImmediate(res, desc);
        } else {
            if (res) {
                GpuWrittenResourceTracker::Instance().MarkUavWritten(res, desc);
            }
            if (counter) {
                GpuWrittenResourceTracker::Instance().MarkWritten(counter, 0ull, UINT64_MAX);
            }
        }
    };
    if (outOverflowMeta) *outOverflowMeta = {};
    if (outCbvSnapshot) outCbvSnapshot->reset();
    if (outTitleVa) *outTitleVa = 0ull;
    if (outProjection) *outProjection = {};
    outRetainedRes.Reset();
    outRetainedCounter.Reset();
    outEncodedStride = 0u;
    if (outExtraShadowRes) {
        outExtraShadowRes->Reset();
    }
    const auto computeUavWrittenRange = [](const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                           uint64_t& outBegin, uint64_t& outEnd) noexcept -> bool {
        if (!desc || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
            outBegin = 0ull;
            outEnd = UINT64_MAX;
            return true;
        }
        UINT64 elemBytes = 0ull;
        if ((desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0) {
            elemBytes = 4ull;
        } else if (desc->Buffer.StructureByteStride > 0u) {
            elemBytes = static_cast<UINT64>(desc->Buffer.StructureByteStride);
        } else {
            elemBytes = static_cast<UINT64>(srv_backing::TypedBufferElementBytes(desc->Format));
        }
        if (elemBytes == 0ull || desc->Buffer.NumElements == 0u ||
            desc->Buffer.FirstElement > UINT64_MAX / elemBytes) {
            return false;
        }
        const UINT64 begin = desc->Buffer.FirstElement * elemBytes;
        const UINT64 numElements = static_cast<UINT64>(desc->Buffer.NumElements);
        const UINT64 span = (numElements > UINT64_MAX / elemBytes)
            ? UINT64_MAX : (numElements * elemBytes);
        constexpr UINT64 kMaxBoundedBufferUavSpanBytes = 64ull * 1024ull * 1024ull;
        if (span >= kMaxBoundedBufferUavSpanBytes) {
            return false;
        }
        outBegin = begin;
        outEnd = (span > UINT64_MAX - begin) ? UINT64_MAX : (begin + span);
        return true;
    };
    const bool writeRawTwin = (rawTwinHeap != nullptr) && (dstRawVis.ptr != 0u || dstRawStaging.ptr != 0u);
    if (outShadowEntry) {
        *outShadowEntry = {};
    }
    if (outRawTwinShadowEntry) {
        *outRawTwinShadowEntry = {};
    }
    const auto rawTwinEntryTarget = [&]() noexcept -> UavShadowEntry* {
        if (outShadowEntry && !outShadowEntry->shadowResource) {
            return outShadowEntry;
        }
        return outRawTwinShadowEntry;
    };
    if (outSrvDesc) {
        *outSrvDesc = {};
    }
    if (outUavDesc) {
        *outUavDesc = {};
    }
    if (tok.magic != kCpuMirrorTokenMagic) {
        return false;
    }
    static const bool s_matProf = []() noexcept -> bool {
        char buf[16]{};
        const DWORD len = ::GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_PHASE_PROFILE", buf, static_cast<DWORD>(sizeof(buf)));
        return (len > 0u && buf[0] != '0');
    }();
    CpuMirrorToken effectiveTok = tok;
    std::shared_ptr<const MirrorViewRecord> preloadedRec;
    if (IsPendingRawToken(tok)) {
        LARGE_INTEGER tPend0{};
        if (s_matProf) {
            ::QueryPerformanceCounter(&tPend0);
        }
        CpuMirrorToken resolved{};
        PendingRawEpochStamp pendingStamp{};
        const bool resolvedOk = ResolvePendingRawToken(
            tok, true, resolved, nullptr, &preloadedRec, &pendingStamp);
        if (s_matProf) {
            LARGE_INTEGER tPend1{};
            ::QueryPerformanceCounter(&tPend1);
            const UINT64 dt = static_cast<UINT64>(tPend1.QuadPart - tPend0.QuadPart);
            if (dt != 0ull) {
                cpuMirrorStats_.profUdSyncPendTicks.fetch_add(dt, std::memory_order_relaxed);
            }
        }
        if (outOverflowMeta && pendingStamp.epoch != 0ull) {
            outOverflowMeta->hasPendingVaEpoch = true;
            outOverflowMeta->pendingVaShard = pendingStamp.guardShard;
            outOverflowMeta->pendingVaEpoch = pendingStamp.epoch;
            outOverflowMeta->pendingVaEpochMode = pendingStamp.epochMode;
        }
        if (!resolvedOk) {
            return false;
        }
        effectiveTok = resolved;
        if (effectiveTok.magic != kCpuMirrorTokenMagic) {
            return false;
        }
    }
    const uint8_t kind = UnpackKind(effectiveTok.kindAndGen);
    const uint32_t gen = UnpackGen(effectiveTok.kindAndGen);
    if (gen == 0u) {
        if (outOverflowMeta) outOverflowMeta->recordFailure.stage = "zero-record-generation";
        return false;
    }
    if (kind == kCpuMirrorKindCbv) {
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{effectiveTok.cbv.gpuVa, effectiveTok.cbv.alignedSize};
        if (!IsValidCbvMirrorToken(effectiveTok) ||
            (!IsValidCbvDesc(cbvDesc) && !IsStageableUnalignedCbvDesc(cbvDesc))) {
            return false;
        }
        const bool titleBacked = effectiveTok.cbv.titleAddr != 0ull && effectiveTok.cbv.titleSize != 0u;
        if (titleBacked || !IsValidCbvDesc(cbvDesc)) {
            const UINT64 srcAddr = titleBacked ? effectiveTok.cbv.titleAddr : cbvDesc.BufferLocation;
            const UINT srcSize = titleBacked ? effectiveTok.cbv.titleSize : cbvDesc.SizeInBytes;
            if (!outCbvSnapshot || FAILED(RestageCbv(srcAddr, srcSize, cbvDesc, *outCbvSnapshot))) {
                return false;
            }
        }
        if (dstStaging.ptr != 0u) {
            device_->CreateConstantBufferView(&cbvDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateConstantBufferView(&cbvDesc, dstVis);
        }
        if (writeRawTwin) {
            WriteRawTwinCbvToHandles(*rawTwinHeap, &cbvDesc, dstRawStaging, dstRawVis);
        }
        cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    std::shared_ptr<const MirrorViewRecord> rec = std::move(preloadedRec);
    if (!rec) {
        CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) {
            if (outOverflowMeta) outOverflowMeta->recordFailure.stage = "no-record-store";
            return false;
        }
        rec = store->Lookup(effectiveTok.view.recordId, gen,
            outOverflowMeta ? &outOverflowMeta->recordFailure : nullptr);
    }
    if (!rec) return false;
    if (rec->kind != kind) {
        if (outOverflowMeta) {
            outOverflowMeta->recordFailure = {"record-kind-mismatch", rec->generation};
        }
        return false;
    }
    if (rec->umaBacking.IsRetired()) return false;
    if (outProjection) *outProjection = rec->projection;
    if (outOverflowMeta) outOverflowMeta->recordLifetime = rec;
    const bool isEphemeralRawShadow =
        (kind == kCpuMirrorKindSrv) &&
        !rec->uavShadow.shadowResource &&
        rec->uavShadow.readOnly && !rec->uavShadow.rawTwin &&
        rec->uavShadow.sourceNativeResource != nullptr &&
        rec->uavShadow.copyByteSize > 0ull;
    const auto rememberPendingPublication = [&](const auto* desc, auto computeRawRange) noexcept {
        if (!outOverflowMeta || !outOverflowMeta->hasPendingVaEpoch ||
            outOverflowMeta->pendingVaEpochMode != kPendingRawEpochModeShardOk ||
            !rec->resource || rec->counter || rec->projection.counterToken ||
            rec->uavShadow.shadowResource || isEphemeralRawShadow || halfViewOverride ||
            rec->umaFallbackBufTitleVa.load(std::memory_order_acquire) != 0ull) {
            return;
        }
        if (writeRawTwin && desc) {
            UINT64 offset = 0ull, bytes = 0ull;
            bool needsShadow = false;
            if (computeRawRange(*desc, offset, bytes, needsShadow) && needsShadow) return;
        }
        outOverflowMeta->pendingPublicationRecordId = effectiveTok.view.recordId;
        outOverflowMeta->pendingPublicationKindAndGen = effectiveTok.kindAndGen;
    };
    const auto resolveCachedRecordTitleVa = [&](
        ID3D12Resource* res, bool unordered,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* srvDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavDesc) noexcept -> uint64_t {
        if (rec->projection.token) return rec->projection.titleVa;
        const auto* reg = resourceRegistry_.get();
        if (reg) {
            const uint64_t cached = rec->cachedTitleVa.load(std::memory_order_acquire);
            if (cached != 0ull) {
                return (cached == UINT64_MAX) ? 0ull : cached;
            }
        }
        const UavShadowEntry& shadow = rec->uavShadow;
        const bool usesShadow =
            shadow.sourceNativeResource != nullptr &&
            (isEphemeralRawShadow || (res && res == shadow.shadowResource.Get()));
        ID3D12Resource* const source = usesShadow ? shadow.sourceNativeResource.Get() : res;
        const uint64_t va = usesShadow && shadow.copyByteSize != 0ull
            ? ComputeBufferRangeTitleVa(source, shadow.srcByteOffset, reg)
            : ComputeResourceViewTitleVa(source, unordered, srvDesc, uavDesc, reg);
        if (reg) {
            const uint64_t encoded = (va == 0ull || va == UINT64_MAX) ? UINT64_MAX : va;
            rec->cachedTitleVa.store(encoded, std::memory_order_release);
        }
        return va;
    };
    if (kind == kCpuMirrorKindSrv) {
        LARGE_INTEGER tSrv0{}, tRt0{}, tRt1{}, tSrv1{};
        if (s_matProf) ::QueryPerformanceCounter(&tSrv0);
        ComPtr<ID3D12Resource> ephemShadowRes;
        UavShadowEntry ephemShadowEntry{};
        ID3D12Resource* effectiveRes = rec->resource.Get();
        const UavShadowEntry* effectiveShadow = rec->uavShadow.shadowResource ? &rec->uavShadow : nullptr;
        if (isEphemeralRawShadow) {
            if (!AcquireUnalignedRawBufferShadow(
                    rec->uavShadow.sourceNativeResource.Get(),
                    rec->uavShadow.srcByteOffset,
                    rec->uavShadow.copyByteSize,
                    false, ephemShadowRes) || !ephemShadowRes) {
                return false;
            }
            ephemShadowEntry = rec->uavShadow;
            ephemShadowEntry.shadowResource = ephemShadowRes;
            effectiveRes = ephemShadowRes.Get();
            effectiveShadow = &ephemShadowEntry;
        }
        const D3D12_SHADER_RESOURCE_VIEW_DESC* srvDesc = rec->useDefaultDesc ? nullptr : &rec->srv;
        D3D12_SHADER_RESOURCE_VIEW_DESC halfTwinSrv{};
        HalfViewReinterpretInfo halfInfo{};
        bool reinterpretedHalf = false;
        if (halfViewOverride && srvDesc != nullptr) {
            halfTwinSrv = *srvDesc;
            reinterpretedHalf = TryReinterpretBufferSrvForHalfView(halfTwinSrv, &halfInfo);
            if (reinterpretedHalf) {
                srvDesc = &halfTwinSrv;
            }
        }
        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
            device_->CreateShaderResourceView(effectiveRes, srvDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateShaderResourceView(effectiveRes, srvDesc, dstVis);
        }
        if (outShadowEntry && effectiveShadow) {
            *outShadowEntry = *effectiveShadow;
        }
        bool hasRawTwinShadow = false;
        if (writeRawTwin) {
            if (s_matProf) ::QueryPerformanceCounter(&tRt0);
            auto* const rawShadow = rawTwinEntryTarget();
            WriteRawTwinSrvToHandles(
                *rawTwinHeap, effectiveRes, srvDesc,
                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                dstRawVis, outExtraShadowRes, rawShadow);
            if (rawShadow) {
                SetRawTwinShadowProjection(*rawShadow, effectiveShadow ? *effectiveShadow : rec->uavShadow, rec->projection);
                if (rawShadow->shadowResource != nullptr) hasRawTwinShadow = true;
            }
            if (outExtraShadowRes && *outExtraShadowRes) hasRawTwinShadow = true;
            if (s_matProf) {
                ::QueryPerformanceCounter(&tRt1);
                cpuMirrorStats_.xrayMatRawTwinTicks.fetch_add(
                    static_cast<UINT64>(tRt1.QuadPart - tRt0.QuadPart), std::memory_order_relaxed);
            }
        }
        if (outSrvDesc && srvDesc) {
            *outSrvDesc = *srvDesc;
        }
        if (outTitleVa) {
            *outTitleVa = resolveCachedRecordTitleVa(
                effectiveRes, false, rec->useDefaultDesc ? nullptr : &rec->srv, nullptr);
        }
        outRetainedRes = effectiveRes;
        outEncodedStride = reinterpretedHalf ? halfInfo.encodedStride : rec->encodedStride;
        rememberPendingPublication(srvDesc, TryComputeRawTwinBufferSrvRange);
        if (outOverflowMeta) {
            outOverflowMeta->resolvedKind = kCpuMirrorKindSrv;
            outOverflowMeta->resolvedRecordId = effectiveTok.view.recordId;
            outOverflowMeta->resolvedKindAndGen = effectiveTok.kindAndGen;
            outOverflowMeta->umaFallbackTitleVa = rec->umaFallbackBufTitleVa.load(std::memory_order_acquire);
            outOverflowMeta->umaBacking = rec->umaBacking;
            // Never pin transient unaligned raw buffer shadows in the 65K-slot
            // OverflowDescriptorCache; UnalignedRawBufferShadowPool already caches active
            // shadows in O(1) and recycles them immediately once GPU leases retire.
            if (effectiveShadow != nullptr || hasRawTwinShadow ||
                (rec->umaBacking.begin != 0ull && !rec->umaBacking.retired)) {
                outOverflowMeta->suppressOverflowCache = true;
            }
        }
        cpuMirrorStats_.srvMirrored.fetch_add(1ull, std::memory_order_relaxed);
        if (s_matProf) {
            ::QueryPerformanceCounter(&tSrv1);
            cpuMirrorStats_.xrayMatSrvTicks.fetch_add(
                static_cast<UINT64>(tSrv1.QuadPart - tSrv0.QuadPart), std::memory_order_relaxed);
        }
        return true;
    }
    if (kind == kCpuMirrorKindUav) {
        LARGE_INTEGER tUav0{}, tRt0{}, tRt1{}, tUav1{};
        if (s_matProf) ::QueryPerformanceCounter(&tUav0);
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavDesc = rec->useDefaultDesc ? nullptr : &rec->uav;
        D3D12_UNORDERED_ACCESS_VIEW_DESC halfTwinUav{};
        HalfViewReinterpretInfo halfInfo{};
        bool reinterpretedHalf = false;
        if (halfViewOverride && uavDesc != nullptr) {
            halfTwinUav = *uavDesc;
            reinterpretedHalf = TryReinterpretBufferUavForHalfView(halfTwinUav, &halfInfo);
            if (reinterpretedHalf) {
                uavDesc = &halfTwinUav;
            }
        }
        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
            device_->CreateUnorderedAccessView(rec->resource.Get(), rec->counter.Get(), uavDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateUnorderedAccessView(rec->resource.Get(), rec->counter.Get(), uavDesc, dstVis);
        }
        if (outShadowEntry && rec->uavShadow.shadowResource) {
            *outShadowEntry = rec->uavShadow;
        }
        if (writeRawTwin) {
            if (s_matProf) ::QueryPerformanceCounter(&tRt0);
            auto* const rawShadow = rawTwinEntryTarget();
            WriteRawTwinUavToHandles(
                *rawTwinHeap, rec->resource.Get(), uavDesc,
                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                dstRawVis, outExtraShadowRes, rawShadow);
            if (rawShadow) SetRawTwinShadowProjection(*rawShadow, rec->uavShadow, rec->projection);
            if (s_matProf) {
                ::QueryPerformanceCounter(&tRt1);
                cpuMirrorStats_.xrayMatRawTwinTicks.fetch_add(
                    static_cast<UINT64>(tRt1.QuadPart - tRt0.QuadPart), std::memory_order_relaxed);
            }
        }
        markMaterializedUavWritten(rec->resource.Get(), rec->counter.Get(), uavDesc);
        if (outUavDesc && uavDesc) {
            *outUavDesc = *uavDesc;
        }
        if (outTitleVa) {
            *outTitleVa = resolveCachedRecordTitleVa(
                rec->resource.Get(), true, nullptr, rec->useDefaultDesc ? nullptr : &rec->uav);
        }
        outRetainedRes = rec->resource;
        outRetainedCounter = rec->counter;
        outEncodedStride = reinterpretedHalf ? halfInfo.encodedStride : rec->encodedStride;
        // A default UAV has no exact view bounds in the lease's writer metadata.
        if (uavDesc) rememberPendingPublication(uavDesc, TryComputeRawTwinBufferUavRange);
        if (outOverflowMeta) {
            outOverflowMeta->resolvedKind = kCpuMirrorKindUav;
            if (rec->resource) {
                outOverflowMeta->hasUavWrittenRange = computeUavWrittenRange(
                    uavDesc, outOverflowMeta->uavMarkBegin, outOverflowMeta->uavMarkEnd);
            }
        }
        cpuMirrorStats_.uavMirrored.fetch_add(1ull, std::memory_order_relaxed);
        if (s_matProf) {
            ::QueryPerformanceCounter(&tUav1);
            cpuMirrorStats_.xrayMatUavTicks.fetch_add(
                static_cast<UINT64>(tUav1.QuadPart - tUav0.QuadPart), std::memory_order_relaxed);
        }
        return true;
    }
    if (kind == kCpuMirrorKindLazySrv) {
        struct LazyTickGuard {
            std::atomic<UINT64>* dstTotal = nullptr;
            std::atomic<UINT64>* dstKind = nullptr;
            LARGE_INTEGER t0{};
            LazyTickGuard(std::atomic<UINT64>* total, std::atomic<UINT64>* kindDst) noexcept
                : dstTotal(total), dstKind(kindDst)
            {
                if (dstTotal) ::QueryPerformanceCounter(&t0);
            }
            ~LazyTickGuard() noexcept
            {
                if (dstTotal) {
                    LARGE_INTEGER t1{};
                    ::QueryPerformanceCounter(&t1);
                    const UINT64 dt = static_cast<UINT64>(t1.QuadPart - t0.QuadPart);
                    dstTotal->fetch_add(dt, std::memory_order_relaxed);
                    if (dstKind) dstKind->fetch_add(dt, std::memory_order_relaxed);
                }
            }
        } lazyTickGuard(
            s_matProf ? &cpuMirrorStats_.xrayMatLazyTicks : nullptr,
            s_matProf ? &cpuMirrorStats_.xrayMatLazySrvTicks : nullptr);
        if (s_matProf) {
            cpuMirrorStats_.xrayMatLazySrvCnt.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (!rec->lazyHandle) {
            return false;
        }
        ComPtr<ScarlettResource> sr = rec->lazyHandle->AcquireStrong();
        if (!sr) {
            return false;
        }
        auto binding = sr->SnapshotNativeBufferBinding();
        const auto tryEmitCachedLazySrv = [&](ID3D12Resource* cachedNative) noexcept -> bool {
            // A cached native descriptor has no title-window identity.
            if (!cachedNative || binding.origin ||
                rec->resolvedLazySrvState.load(std::memory_order_acquire) != 2u ||
                rec->resolvedLazySrvExpectedNative != cachedNative ||
                rec->resolvedLazySrvNeedsUnalignedShadow) {
                return false;
            }
            const D3D12_SHADER_RESOURCE_VIEW_DESC* cachedDesc =
                rec->resolvedLazySrvUseDefault ? nullptr : &rec->resolvedLazySrvDesc;
            D3D12_SHADER_RESOURCE_VIEW_DESC halfTwinSrv{};
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && cachedDesc != nullptr) {
                halfTwinSrv = *cachedDesc;
                reinterpretedHalf = TryReinterpretBufferSrvForHalfView(halfTwinSrv, &halfInfo);
                if (reinterpretedHalf) {
                    cachedDesc = &halfTwinSrv;
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateShaderResourceView(cachedNative, cachedDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateShaderResourceView(cachedNative, cachedDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinSrvToHandles(
                    *rawTwinHeap, cachedNative, cachedDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, rawTwinEntryTarget());
            }
            if (outSrvDesc && cachedDesc) {
                *outSrvDesc = *cachedDesc;
            }
            if (outTitleVa) {
                *outTitleVa = resolveCachedRecordTitleVa(
                    cachedNative, false,
                    rec->resolvedLazySrvUseDefault ? nullptr : &rec->resolvedLazySrvDesc, nullptr);
            }
            outRetainedRes = cachedNative;
            outEncodedStride =
                reinterpretedHalf ? halfInfo.encodedStride : rec->resolvedLazySrvEncodedStride;
            cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        };

        // Fast path: check once-resolved cache + texture-only registry epoch BEFORE
        // any ResolvePlacedGpuAliasTargetForSrv lookup (buffer churn never invalidates).
        const auto* const lazyReg = resourceRegistry_.get();
        const uint64_t curAliasEpoch = lazyReg
            ? lazyReg->TextureMutationEpoch()
            : vaTopologyEpoch_.load(std::memory_order_acquire);
        const bool curAliasEpochQuiescent = !lazyReg || ((curAliasEpoch & 1ull) == 0ull);
        ID3D12Resource* const materializedSelf = binding.native.Get();
        if (materializedSelf != nullptr &&
            rec->resolvedLazySrvState.load(std::memory_order_acquire) == 2u) {
            const uint64_t cachedAliasEpoch =
                rec->resolvedLazySrvTopologyEpoch.load(std::memory_order_acquire);
            if ((cachedAliasEpoch == UINT64_MAX ||
                 (curAliasEpochQuiescent && cachedAliasEpoch != 0ull && cachedAliasEpoch == curAliasEpoch)) &&
                tryEmitCachedLazySrv(materializedSelf)) {
                if (outOverflowMeta) {
                    outOverflowMeta->resolvedKind = kCpuMirrorKindLazySrv;
                    outOverflowMeta->isLazyAliasCandidate = (cachedAliasEpoch != UINT64_MAX);
                }
                return true;
            }
        }

        const D3D12_RESOURCE_DESC& srDesc = sr->ScarlettDesc();
        constexpr D3D12_RESOURCE_FLAGS kAliasIneligibleFlags =
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const bool aliasCandidate =
            sr->TitleAddress() != 0ull &&
            srDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            srDesc.Dimension != D3D12_RESOURCE_DIMENSION_UNKNOWN &&
            srDesc.SampleDesc.Count <= 1u &&
            (srDesc.Flags & kAliasIneligibleFlags) == 0;

        ComPtr<ScarlettResource> gpuAliasProxy;
        ComPtr<ID3D12Resource> gpuAliasNative;
        ID3D12Resource* reconcileRes = sr.Get();
        ID3D12Resource* nativeRes = nullptr;
        bool redirectedAlias = false;
        bool hasCoLocatedTexture = false;
        DXGI_FORMAT aliasTargetFmt = DXGI_FORMAT_UNKNOWN;
        const D3D12_SHADER_RESOURCE_VIEW_DESC* lazySrvInputDesc =
            rec->useDefaultDesc ? nullptr : &rec->srv;
        D3D12_SHADER_RESOURCE_VIEW_DESC aliasSrvScratch{};
        if (aliasCandidate) {
            LARGE_INTEGER tAlias0{};
            if (s_matProf) ::QueryPerformanceCounter(&tAlias0);
            const bool aliasMatched = ResolvePlacedGpuAliasTargetForSrv(
                sr.Get(), lazySrvInputDesc,
                gpuAliasProxy, gpuAliasNative, &hasCoLocatedTexture, &aliasTargetFmt);
            if (s_matProf) {
                LARGE_INTEGER tAlias1{};
                ::QueryPerformanceCounter(&tAlias1);
                cpuMirrorStats_.xrayMatLazyAliasTicks.fetch_add(
                    static_cast<UINT64>(tAlias1.QuadPart - tAlias0.QuadPart), std::memory_order_relaxed);
            }
            if (aliasMatched) {
                nativeRes = gpuAliasNative.Get();
                if (!nativeRes && gpuAliasProxy) {
                    LARGE_INTEGER tEns0{};
                    if (s_matProf) ::QueryPerformanceCounter(&tEns0);
                    nativeRes = gpuAliasProxy->EnsureNative();
                    if (s_matProf) {
                        LARGE_INTEGER tEns1{};
                        ::QueryPerformanceCounter(&tEns1);
                        cpuMirrorStats_.xrayMatLazyEnsureTicks.fetch_add(
                            static_cast<UINT64>(tEns1.QuadPart - tEns0.QuadPart), std::memory_order_relaxed);
                        cpuMirrorStats_.xrayMatLazyEnsureCnt.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                if (nativeRes) {
                    if (s_matProf) {
                        cpuMirrorStats_.xrayMatLazyRedirCnt.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    // Fast path for repeated redirected placed-alias binds onto the same target:
                    // skip ReconcileDesktopSrvDesc and ComputeResourceViewTitleVa.
                    if (aliasTargetFmt != DXGI_FORMAT_UNKNOWN &&
                        rec->resolvedRedirectSrvState.load(std::memory_order_acquire) == 2u &&
                        rec->resolvedRedirectExpectedNative == nativeRes &&
                        rec->resolvedRedirectTargetFormat == aliasTargetFmt) {
                        const D3D12_SHADER_RESOURCE_VIEW_DESC* cachedDesc =
                            rec->resolvedRedirectSrvUseDefault ? nullptr : &rec->resolvedRedirectSrvDesc;
                        D3D12_SHADER_RESOURCE_VIEW_DESC halfTwinSrv{};
                        HalfViewReinterpretInfo halfInfo{};
                        bool reinterpretedHalf = false;
                        if (halfViewOverride && cachedDesc != nullptr) {
                            halfTwinSrv = *cachedDesc;
                            reinterpretedHalf = TryReinterpretBufferSrvForHalfView(halfTwinSrv, &halfInfo);
                            if (reinterpretedHalf) {
                                cachedDesc = &halfTwinSrv;
                            }
                        }
                        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                            device_->CreateShaderResourceView(nativeRes, cachedDesc, dstStaging);
                            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        } else {
                            device_->CreateShaderResourceView(nativeRes, cachedDesc, dstVis);
                        }
                        if (writeRawTwin) {
                            WriteRawTwinSrvToHandles(
                                *rawTwinHeap, nativeRes, cachedDesc,
                                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                                dstRawVis, outExtraShadowRes, rawTwinEntryTarget());
                        }
                        if (outSrvDesc && cachedDesc) {
                            *outSrvDesc = *cachedDesc;
                        }
                        if (outTitleVa) {
                            *outTitleVa = 0ull;
                        }
                        outRetainedRes = nativeRes;
                        outEncodedStride =
                            reinterpretedHalf ? halfInfo.encodedStride : rec->resolvedRedirectEncodedStride;
                        if (outOverflowMeta) {
                            outOverflowMeta->resolvedKind = kCpuMirrorKindLazySrv;
                            outOverflowMeta->isLazyAliasCandidate = true;
                            outOverflowMeta->suppressOverflowCache = true;
                        }
                        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                        return true;
                    }
                    lazySrvInputDesc = PreservePlacedAliasSrvDesc(
                        srDesc, lazySrvInputDesc, aliasSrvScratch);
                    reconcileRes = gpuAliasProxy
                        ? static_cast<ID3D12Resource*>(gpuAliasProxy.Get())
                        : nativeRes;
                    redirectedAlias = true;
                }
            }
        }
        if (!nativeRes) {
            if (materializedSelf) {
                nativeRes = materializedSelf;
            } else {
                LARGE_INTEGER tEns0{};
                if (s_matProf) ::QueryPerformanceCounter(&tEns0);
                binding = sr->AcquireNativeBufferBinding();
                nativeRes = binding.native.Get();
                if (s_matProf) {
                    LARGE_INTEGER tEns1{};
                    ::QueryPerformanceCounter(&tEns1);
                    cpuMirrorStats_.xrayMatLazyEnsureTicks.fetch_add(
                        static_cast<UINT64>(tEns1.QuadPart - tEns0.QuadPart), std::memory_order_relaxed);
                    cpuMirrorStats_.xrayMatLazyEnsureCnt.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
        if (!nativeRes) {
            return false;
        }
        const uint64_t nextCachedAliasEpoch = !aliasCandidate
            ? UINT64_MAX
            : ((!hasCoLocatedTexture && curAliasEpochQuiescent) ? curAliasEpoch : 0ull);
        if (!redirectedAlias &&
            rec->resolvedLazySrvState.load(std::memory_order_acquire) == 2u) {
            rec->resolvedLazySrvTopologyEpoch.store(nextCachedAliasEpoch, std::memory_order_release);
            if (tryEmitCachedLazySrv(nativeRes)) {
                if (outOverflowMeta) {
                    outOverflowMeta->resolvedKind = kCpuMirrorKindLazySrv;
                    outOverflowMeta->isLazyAliasCandidate = aliasCandidate;
                    outOverflowMeta->suppressOverflowCache = hasCoLocatedTexture;
                }
                return true;
            }
        }
        PendingRawMaterializeResult projectedView{};
        const HRESULT projectionHr = redirectedAlias ? S_FALSE :
            PrepareProjectedSrv(binding, lazySrvInputDesc, projectedView);
        if (FAILED(projectionHr)) return false;
        const bool projected = projectionHr == S_OK;
        const BufferViewProjection projection = projected ? projectedView.Projection() : rec->projection;
        D3D12_SHADER_RESOURCE_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult srvDiag{};
        const D3D12_SHADER_RESOURCE_VIEW_DESC* effDesc = projected ? &projectedView.srvDesc :
            ReconcileDesktopSrvDesc(*device_.Get(), reconcileRes, lazySrvInputDesc, reconciled,
                DXGI_FORMAT_UNKNOWN, &srvDiag, /*allowCrossFormatSrvBacking=*/true);
        if (srvDiag.descReadFailed || srvDiag.unsupportedOnDevice) {
            return false;
        }
        const uint64_t lazyTitleVa = outTitleVa && projected ? projection.titleVa : outTitleVa
            ? (redirectedAlias
                   ? ((!effDesc ||
                       effDesc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
                       effDesc->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
                          ? ComputeResourceViewTitleVa(
                                nativeRes, false, effDesc, nullptr,
                                resourceRegistry_.get())
                          : 0ull)
                   : resolveCachedRecordTitleVa(nativeRes, false, effDesc, nullptr))
            : 0ull;
        UINT encodedStride = projected ? projectedView.encodedStride : ViewStride(effDesc);
        HalfViewReinterpretInfo halfInfo{};
        bool reinterpretedHalf = false;
        if (halfViewOverride && effDesc != nullptr) {
            if (effDesc != &reconciled) {
                reconciled = *effDesc;
            }
            reinterpretedHalf = TryReinterpretBufferSrvForHalfView(reconciled, &halfInfo);
            if (reinterpretedHalf) {
                effDesc = &reconciled;
                encodedStride = halfInfo.encodedStride;
            }
        }
        ID3D12Resource* boundRes = projected ? projectedView.resource.Get() : nativeRes;
        ComPtr<ID3D12Resource> packedHdrTwin;
        UavShadowEntry unalignedShadow = std::move(projectedView.uavShadow);
        if (projected && unalignedShadow.shadowResource) unalignedShadow.projection = projection;
        bool usedDirectCast = false;
        if (srvDiag.requiresCrossFormatSrvBacking) {
            boundRes = view_reconcile_detail::TryResolvePackedHdrSrvBacking(
                *device_.Get(), nativeRes, reconciled.Format, packedHdrTwin, usedDirectCast) ? packedHdrTwin.Get() : nullptr;
        } else if (!projected && !PrepareRawBufferView(boundRes, effDesc, reconciled, unalignedShadow)) {
            return false;
        }
        const bool usedUnalignedShadow = unalignedShadow.shadowResource != nullptr;
        if (usedUnalignedShadow && outShadowEntry) {
            *outShadowEntry = unalignedShadow;
        }
        // The descriptor cache binds nativeRes. Packed HDR views require their twin.
        if (!projected && !redirectedAlias && (!srvDiag.requiresCrossFormatSrvBacking || usedDirectCast) &&
            !usedUnalignedShadow && !reinterpretedHalf &&
            rec->resolvedLazySrvState.load(std::memory_order_relaxed) == 0u) {
            uint8_t expected = 0u;
            if (rec->resolvedLazySrvState.compare_exchange_strong(
                    expected, 1u, std::memory_order_acq_rel)) {
                rec->resolvedLazySrvExpectedNative = nativeRes;
                rec->resolvedLazySrvUseDefault = (effDesc == nullptr);
                if (effDesc != nullptr) {
                    rec->resolvedLazySrvDesc = *effDesc;
                }
                rec->resolvedLazySrvNeedsUnalignedShadow = false;
                rec->resolvedLazySrvEncodedStride = encodedStride;
                rec->resolvedLazySrvTopologyEpoch.store(nextCachedAliasEpoch, std::memory_order_release);
                rec->resolvedLazySrvState.store(2u, std::memory_order_release);
            }
        } else if (redirectedAlias && boundRes == nativeRes &&
                   aliasTargetFmt != DXGI_FORMAT_UNKNOWN &&
                   (!srvDiag.requiresCrossFormatSrvBacking || usedDirectCast) &&
                   !usedUnalignedShadow && !reinterpretedHalf &&
                   rec->resolvedRedirectSrvState.load(std::memory_order_relaxed) == 0u) {
            uint8_t expected = 0u;
            if (rec->resolvedRedirectSrvState.compare_exchange_strong(
                    expected, 1u, std::memory_order_acq_rel)) {
                rec->resolvedRedirectExpectedNative = nativeRes;
                rec->resolvedRedirectTargetFormat = aliasTargetFmt;
                rec->resolvedRedirectSrvUseDefault = (effDesc == nullptr);
                if (effDesc != nullptr) {
                    rec->resolvedRedirectSrvDesc = *effDesc;
                }
                rec->resolvedRedirectEncodedStride = encodedStride;
                rec->resolvedRedirectSrvState.store(2u, std::memory_order_release);
            }
        }
        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
            device_->CreateShaderResourceView(boundRes, effDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateShaderResourceView(boundRes, effDesc, dstVis);
        }
        if (writeRawTwin) {
            auto* const rawShadow = rawTwinEntryTarget();
            WriteRawTwinSrvToHandles(
                *rawTwinHeap, boundRes, effDesc,
                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                dstRawVis, outExtraShadowRes, rawShadow);
            if (rawShadow) SetRawTwinShadowProjection(*rawShadow, unalignedShadow, projection);
        }
        if (outSrvDesc && effDesc) {
            *outSrvDesc = *effDesc;
        }
        if (outTitleVa) {
            *outTitleVa = lazyTitleVa;
        }
        if (outProjection) *outProjection = projection;
        outRetainedRes = boundRes;
        outEncodedStride = encodedStride;
        if (outOverflowMeta) {
            outOverflowMeta->resolvedKind = kCpuMirrorKindLazySrv;
            outOverflowMeta->isLazyAliasCandidate = aliasCandidate;
            outOverflowMeta->suppressOverflowCache = projected || redirectedAlias || hasCoLocatedTexture;
        }
        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    if (kind == kCpuMirrorKindLazyUav) {
        struct LazyUavTickGuard {
            std::atomic<UINT64>* dstTotal = nullptr;
            std::atomic<UINT64>* dstKind = nullptr;
            LARGE_INTEGER t0{};
            LazyUavTickGuard(std::atomic<UINT64>* total, std::atomic<UINT64>* kindDst) noexcept
                : dstTotal(total), dstKind(kindDst)
            {
                if (dstTotal) ::QueryPerformanceCounter(&t0);
            }
            ~LazyUavTickGuard() noexcept
            {
                if (dstTotal) {
                    LARGE_INTEGER t1{};
                    ::QueryPerformanceCounter(&t1);
                    const UINT64 dt = static_cast<UINT64>(t1.QuadPart - t0.QuadPart);
                    dstTotal->fetch_add(dt, std::memory_order_relaxed);
                    if (dstKind) dstKind->fetch_add(dt, std::memory_order_relaxed);
                }
            }
        } lazyUavTickGuard(
            s_matProf ? &cpuMirrorStats_.xrayMatLazyTicks : nullptr,
            s_matProf ? &cpuMirrorStats_.xrayMatLazyUavTicks : nullptr);
        if (s_matProf) {
            cpuMirrorStats_.xrayMatLazyUavCnt.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (!rec->lazyHandle) {
            return false;
        }
        ComPtr<ScarlettResource> sr = rec->lazyHandle->AcquireStrong();
        if (!sr) {
            return false;
        }
        auto binding = sr->SnapshotNativeBufferBinding();
        if (!binding.native) {
            LARGE_INTEGER tEns0{};
            if (s_matProf) ::QueryPerformanceCounter(&tEns0);
            binding = sr->AcquireNativeBufferBinding();
            if (s_matProf) {
                LARGE_INTEGER tEns1{};
                ::QueryPerformanceCounter(&tEns1);
                cpuMirrorStats_.xrayMatLazyEnsureTicks.fetch_add(
                    static_cast<UINT64>(tEns1.QuadPart - tEns0.QuadPart), std::memory_order_relaxed);
                cpuMirrorStats_.xrayMatLazyEnsureCnt.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        auto* const nativeRes = binding.native.Get();
        if (!nativeRes) {
            return false;
        }
        const auto counterSr = rec->counterLazyHandle ? rec->counterLazyHandle->AcquireStrong() :
            ScarlettResource::AcquireFromResource(rec->counter.Get());
        if (rec->counterLazyHandle && !counterSr) return false;
        const auto counterBinding = counterSr ? counterSr->AcquireNativeBufferBinding() :
            ScarlettResource::NativeBufferBinding{rec->counter};
        auto* counterNative = counterBinding.native.Get();
        if ((rec->counterLazyHandle || rec->counter) && !counterNative) return false;
        const auto tryEmitCachedLazyUav = [&](
            ID3D12Resource* cachedNative, ID3D12Resource* cachedCounter) noexcept -> bool {
            if (!cachedNative ||
                rec->resolvedLazyUavState.load(std::memory_order_acquire) != 2u ||
                rec->resolvedLazyUavExpectedNative != cachedNative ||
                rec->resolvedLazyUavExpectedCounter != cachedCounter) {
                return false;
            }
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* cachedDesc =
                rec->resolvedLazyUavUseDefault ? nullptr : &rec->resolvedLazyUavDesc;
            D3D12_UNORDERED_ACCESS_VIEW_DESC halfTwinUav{};
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && cachedDesc != nullptr) {
                halfTwinUav = *cachedDesc;
                reinterpretedHalf = TryReinterpretBufferUavForHalfView(halfTwinUav, &halfInfo);
                if (reinterpretedHalf) {
                    cachedDesc = &halfTwinUav;
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateUnorderedAccessView(cachedNative, cachedCounter, cachedDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateUnorderedAccessView(cachedNative, cachedCounter, cachedDesc, dstVis);
            }
            if (writeRawTwin) {
                WriteRawTwinUavToHandles(
                    *rawTwinHeap, cachedNative, cachedDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, rawTwinEntryTarget());
            }
            if (s_matProf) {
                LARGE_INTEGER tMk0{}, tMk1{};
                ::QueryPerformanceCounter(&tMk0);
                markMaterializedUavWritten(cachedNative, cachedCounter, cachedDesc);
                ::QueryPerformanceCounter(&tMk1);
                cpuMirrorStats_.xrayMatLazyUavMarkTicks.fetch_add(
                    static_cast<UINT64>(tMk1.QuadPart - tMk0.QuadPart), std::memory_order_relaxed);
            } else {
                markMaterializedUavWritten(cachedNative, cachedCounter, cachedDesc);
            }
            if (outUavDesc && cachedDesc) {
                *outUavDesc = *cachedDesc;
            }
            if (outTitleVa) {
                *outTitleVa = resolveCachedRecordTitleVa(
                    cachedNative, true, nullptr,
                    rec->resolvedLazyUavUseDefault ? nullptr : &rec->resolvedLazyUavDesc);
            }
            outRetainedRes = cachedNative;
            outRetainedCounter = cachedCounter;
            outEncodedStride =
                reinterpretedHalf ? halfInfo.encodedStride : rec->resolvedLazyUavEncodedStride;
            if (outOverflowMeta) {
                outOverflowMeta->resolvedKind = kCpuMirrorKindLazyUav;
                outOverflowMeta->hasUavWrittenRange = computeUavWrittenRange(
                    cachedDesc, outOverflowMeta->uavMarkBegin, outOverflowMeta->uavMarkEnd);
            }
            cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        };
        if (!binding.origin && !counterBinding.origin &&
            tryEmitCachedLazyUav(nativeRes, counterNative)) {
            return true;
        }
        const auto* const rawDesc = rec->useDefaultDesc ? nullptr : &rec->uav;
        PendingRawMaterializeResult projectedView{};
        const HRESULT projectionHr = PrepareProjectedUav(binding, counterBinding, rawDesc, projectedView);
        if (FAILED(projectionHr)) return false;
        const bool projected = projectionHr == S_OK;
        const BufferViewProjection projection = projected ? projectedView.Projection() : rec->projection;
        if (projected) counterNative = projectedView.counter.Get();
        const D3D12_RESOURCE_DESC resDesc = nativeRes->GetDesc();
        const bool deferRawBufferAlignment =
            !counterNative && resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            (resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
        D3D12_UNORDERED_ACCESS_VIEW_DESC reconciled{};
        ScarlettViewReconcileResult uavDiag{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effDesc = projected ? &projectedView.uavDesc :
            ReconcileDesktopUavDesc(*device_.Get(), sr.Get(), rawDesc, reconciled, DXGI_FORMAT_UNKNOWN,
                &uavDiag, deferRawBufferAlignment);
        if (uavDiag.descReadFailed) {
            return false;
        }
        const uint64_t lazyUavTitleVa = outTitleVa
            ? (projection.token ? projection.titleVa : resolveCachedRecordTitleVa(nativeRes, true, nullptr, effDesc))
            : 0ull;
        const bool needsShadow = !projected && NeedsUavShadow(resDesc, effDesc, uavDiag);
        if (!needsShadow) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC clampedDesc{};
            const D3D12_UNORDERED_ACCESS_VIEW_DESC* finalDesc = projected ? effDesc :
                ClampUavDescToResource(resDesc, effDesc, clampedDesc);
            UINT encodedStride = projected ? projectedView.encodedStride : ViewStride(finalDesc);
            HalfViewReinterpretInfo halfInfo{};
            bool reinterpretedHalf = false;
            if (halfViewOverride && finalDesc != nullptr) {
                if (finalDesc != &clampedDesc) {
                    clampedDesc = *finalDesc;
                }
                reinterpretedHalf = TryReinterpretBufferUavForHalfView(clampedDesc, &halfInfo);
                if (reinterpretedHalf) {
                    finalDesc = &clampedDesc;
                    encodedStride = halfInfo.encodedStride;
                }
            }
            ID3D12Resource* boundRes = projected ? projectedView.resource.Get() : nativeRes;
            UavShadowEntry unalignedShadow = std::move(projectedView.uavShadow);
            if (projected && unalignedShadow.shadowResource) unalignedShadow.projection = projection;
            if (!projected && !counterNative &&
                !PrepareRawBufferView(boundRes, finalDesc, clampedDesc, unalignedShadow)) {
                return false;
            }
            const bool usedUnalignedShadow = unalignedShadow.shadowResource != nullptr;
            if (usedUnalignedShadow && outShadowEntry) {
                *outShadowEntry = unalignedShadow;
            }
            if (!projected && !usedUnalignedShadow && !reinterpretedHalf &&
                rec->resolvedLazyUavState.load(std::memory_order_relaxed) == 0u) {
                uint8_t expected = 0u;
                if (rec->resolvedLazyUavState.compare_exchange_strong(
                        expected, 1u, std::memory_order_acq_rel)) {
                    rec->resolvedLazyUavExpectedNative = nativeRes;
                    rec->resolvedLazyUavExpectedCounter = counterNative;
                    rec->resolvedLazyUavUseDefault = (finalDesc == nullptr);
                    if (finalDesc != nullptr) {
                        rec->resolvedLazyUavDesc = *finalDesc;
                    }
                    rec->resolvedLazyUavEncodedStride = encodedStride;
                    rec->resolvedLazyUavState.store(2u, std::memory_order_release);
                }
            }
            if (!reinterpretedHalf && dstStaging.ptr != 0u) {
                device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateUnorderedAccessView(boundRes, counterNative, finalDesc, dstVis);
            }
            if (writeRawTwin) {
                auto* const rawShadow = rawTwinEntryTarget();
                WriteRawTwinUavToHandles(
                    *rawTwinHeap, boundRes, finalDesc,
                    reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                    dstRawVis, outExtraShadowRes, rawShadow);
                if (rawShadow) SetRawTwinShadowProjection(*rawShadow, unalignedShadow, projection);
            }
            if (s_matProf) {
                LARGE_INTEGER tMk0{}, tMk1{};
                ::QueryPerformanceCounter(&tMk0);
                markMaterializedUavWritten(boundRes, counterNative, finalDesc);
                ::QueryPerformanceCounter(&tMk1);
                cpuMirrorStats_.xrayMatLazyUavMarkTicks.fetch_add(
                    static_cast<UINT64>(tMk1.QuadPart - tMk0.QuadPart), std::memory_order_relaxed);
            } else {
                markMaterializedUavWritten(boundRes, counterNative, finalDesc);
            }
            if (outUavDesc && finalDesc) {
                *outUavDesc = *finalDesc;
            }
            if (outTitleVa) {
                *outTitleVa = lazyUavTitleVa;
            }
            if (outProjection) *outProjection = projection;
            outRetainedRes = boundRes;
            outRetainedCounter = counterNative;
            outEncodedStride = encodedStride;
            if (outOverflowMeta) {
                outOverflowMeta->resolvedKind = kCpuMirrorKindLazyUav;
                outOverflowMeta->suppressOverflowCache = projected;
                if (boundRes) {
                    outOverflowMeta->hasUavWrittenRange = computeUavWrittenRange(
                        finalDesc, outOverflowMeta->uavMarkBegin, outOverflowMeta->uavMarkEnd);
                }
            }
            cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
            return true;
        }
        ComPtr<ID3D12Resource> shadowResource;
        D3D12_UNORDERED_ACCESS_VIEW_DESC shadowStorage{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc = nullptr;
        ID3D12Resource* effectiveCounter = counterNative;
        UINT encodedStride = 0u;
        bool reinterpretedHalf = false;
        if (!PrepareUavShadow(nativeRes, resDesc, rawDesc, effDesc,
                              effectiveCounter, shadowResource, shadowStorage, shadowUavDesc,
                              encodedStride, halfViewOverride, reinterpretedHalf)) {
            return false;
        }
        if (!reinterpretedHalf && dstStaging.ptr != 0u) {
            device_->CreateUnorderedAccessView(shadowResource.Get(), effectiveCounter, shadowUavDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateUnorderedAccessView(shadowResource.Get(), effectiveCounter, shadowUavDesc, dstVis);
        }
        if (outShadowEntry) {
            *outShadowEntry = BuildUavShadowEntry(
                shadowResource, nativeRes, resDesc,
                rec->useDefaultDesc ? effDesc : &rec->uav, shadowUavDesc);
        }
        if (writeRawTwin) {
            WriteRawTwinUavToHandles(
                *rawTwinHeap, shadowResource.Get(), shadowUavDesc,
                reinterpretedHalf ? D3D12_CPU_DESCRIPTOR_HANDLE{} : dstRawStaging,
                dstRawVis, outExtraShadowRes, rawTwinEntryTarget());
        }
        if (outUavDesc && shadowUavDesc) {
            *outUavDesc = *shadowUavDesc;
        }
        if (outTitleVa) {
            *outTitleVa = lazyUavTitleVa;
        }
        outRetainedRes = std::move(shadowResource);
        outRetainedCounter = effectiveCounter;
        outEncodedStride = encodedStride;
        if (outOverflowMeta) {
            outOverflowMeta->resolvedKind = kCpuMirrorKindLazyUav;
        }
        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    if (kind == kCpuMirrorKindDeferredUmaTex) {
        if (!rec->deferredUmaTex) {
            return false;
        }
        LARGE_INTEGER tDef0{};
        if (s_matProf) {
            ::QueryPerformanceCounter(&tDef0);
        }
        const UINT64 defTitleAddr = rec->deferredUmaTex->titleAddr;
        uint16_t defVaShard = PendingRawVaShardTagForVa(defTitleAddr);
        uint64_t defVaEpoch = ReadPendingRawVaEpoch(defVaShard);
        if (defTitleAddr != 0ull) {
            if (outOverflowMeta && outOverflowMeta->hasPendingVaEpoch) {
                TrackPendingRawVaAddress(
                    defTitleAddr, outOverflowMeta->pendingVaShard, outOverflowMeta->pendingVaEpoch);
            } else {
                TrackPendingRawVaAddress(defTitleAddr, defVaShard, defVaEpoch);
            }
        }
        DeferredUmaTexMaterializeFn fn = nullptr;
        void* ctx = nullptr;
        if (deferredTexMatFn_.load(std::memory_order_acquire) != nullptr) {
            std::shared_lock texLock(deferredTexMatLock_);
            fn = deferredTexMatFn_.load(std::memory_order_relaxed);
            ctx = deferredTexMatCtx_;
        }
        if (!fn) {
            return false;
        }
        ComPtr<ID3D12Resource> res;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        const bool matOk = SUCCEEDED(fn(ctx, *rec->deferredUmaTex, true, res, srvDesc)) && res;
        if (s_matProf) {
            LARGE_INTEGER tDef1{};
            ::QueryPerformanceCounter(&tDef1);
            const UINT64 dt = static_cast<UINT64>(tDef1.QuadPart - tDef0.QuadPart);
            if (dt != 0ull) {
                cpuMirrorStats_.profUdSyncDefTexTicks.fetch_add(dt, std::memory_order_relaxed);
            }
        }
        if (!matOk) {
            // Root-table / overflow-cache deferred texture materialization failed transiently
            // (e.g. uncommitted pages or VRAM pressure): bind the neutral mid-gray placeholder
            // instead of returning false -> nullDescriptor_ (0,0,0,0 -> bright YCbCr green),
            // while suppressing OverflowDescriptorCache caching so future draws upgrade it.
            const D3D12_SHADER_RESOURCE_VIEW_DESC neutralSrv =
                MakeNullDeferredTexSrvDesc(*rec->deferredUmaTex);
            ID3D12Resource* const neutralRes =
                ResolveNeutralDeferredTexResource(neutralSrv.ViewDimension, neutralSrv.Format);
            if (neutralRes) {
                if (dstStaging.ptr != 0u) {
                    device_->CreateShaderResourceView(neutralRes, &neutralSrv, dstStaging);
                    device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device_->CreateShaderResourceView(neutralRes, &neutralSrv, dstVis);
                }
                if (writeRawTwin) {
                    CopyNullRawTwinToHandle(*rawTwinHeap, dstRawStaging);
                    CopyNullRawTwinToHandle(*rawTwinHeap, dstRawVis);
                }
                if (outSrvDesc) {
                    *outSrvDesc = neutralSrv;
                }
                if (outTitleVa) {
                    *outTitleVa = defTitleAddr;
                }
                outRetainedRes = neutralRes;
                outEncodedStride = 0u;
                if (outOverflowMeta) {
                    outOverflowMeta->resolvedKind = kCpuMirrorKindDeferredUmaTex;
                    outOverflowMeta->isDeferredUmaTex = true;
                    outOverflowMeta->suppressOverflowCache = true;
                }
                return true;
            }
            return false;
        }
        if (dstStaging.ptr != 0u) {
            device_->CreateShaderResourceView(res.Get(), &srvDesc, dstStaging);
            device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            device_->CreateShaderResourceView(res.Get(), &srvDesc, dstVis);
        }
        if (writeRawTwin) {
            CopyNullRawTwinToHandle(*rawTwinHeap, dstRawStaging);
            CopyNullRawTwinToHandle(*rawTwinHeap, dstRawVis);
        }
        if (outSrvDesc) {
            *outSrvDesc = srvDesc;
        }
        if (outTitleVa) {
            *outTitleVa = defTitleAddr;
        }
        outRetainedRes = std::move(res);
        outEncodedStride = 0u;
        if (outOverflowMeta) {
            outOverflowMeta->resolvedKind = kCpuMirrorKindDeferredUmaTex;
            outOverflowMeta->isDeferredUmaTex = true;
            if (!outOverflowMeta->hasPendingVaEpoch) {
                outOverflowMeta->hasPendingVaEpoch = true;
                outOverflowMeta->pendingVaShard = defVaShard;
                outOverflowMeta->pendingVaEpoch = defVaEpoch;
                outOverflowMeta->pendingVaEpochMode = (defVaShard < kPendingRawVaShardCount)
                    ? kPendingRawEpochModeShardOk : kPendingRawEpochModeZeroVa;
            }
        }
        cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool ScarlettDescriptorBridge::SyncDirectMirroredSlot(Heap& heap, UINT slot, const CpuMirrorToken& tok,
    uint64_t sigOverride,
    uint64_t pendingSeq,
    bool rematerializeIfUninit,
    bool allowDeferredTexCreate,
    uint64_t resolvedGuardEpoch,
    uint16_t resolvedGuardShard) const noexcept
{
    if (slot >= heap.LogicalCount() || heap.type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        return false;
    }
    const bool copyVisible = (slot < heap.DirectVisibleCount());
    const uint64_t sig = (sigOverride != 0ull)
        ? sigOverride
        : ((tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull);
    std::atomic<uint64_t>* sigs = heap.EnsureLastSyncedTokenSigs();
    if (sigs && slot < heap.lastSyncedTokenSigCount_) {
        const bool slotStillNative =
            !rematerializeIfUninit || (sig == 0ull) ||
            heap.initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
        if (slotStillNative) {
            const uint64_t curSig = sigs[slot].load(std::memory_order_acquire);
            if (IsTokenSigMatched(tok, sig, curSig)) {
                return false;
            }
        }
    } else if (sig == 0ull) {
        return false;
    }
    PendingRawEpochStamp syncStamp{};
    if (resolvedGuardEpoch != 0ull) {
        syncStamp.epoch = resolvedGuardEpoch;
        syncStamp.guardShard = resolvedGuardShard;
        syncStamp.vaShard = (resolvedGuardShard < kPendingRawVaShardCount)
            ? static_cast<uint8_t>(resolvedGuardShard) : 0u;
        syncStamp.epochMode = (resolvedGuardShard < kPendingRawVaShardCount)
            ? kPendingRawEpochModeShardOk
            : (resolvedGuardShard == kPendingRawVaShardZeroVa
                   ? kPendingRawEpochModeZeroVa
                   : (resolvedGuardShard == kPendingRawVaShardGlobal
                          ? kPendingRawEpochModeGlobalInv
                          : kPendingRawEpochModeTopology));
    }
    CpuMirrorToken effectiveTok = tok;
    const uint64_t effectivePendingSeq =
        (pendingSeq != 0ull) ? pendingSeq : (IsPendingRawToken(tok) ? tok.view.reserved : 0ull);
    if (IsPendingRawToken(tok)) {
        static const bool s_syncProf = []() noexcept -> bool {
            char buf[16]{};
            const DWORD len = ::GetEnvironmentVariableA(
                "PC_COMPAT_D3D12_PHASE_PROFILE", buf, static_cast<DWORD>(sizeof(buf)));
            return (len > 0u && buf[0] != '0');
        }();
        LARGE_INTEGER t0{};
        if (s_syncProf) {
            ::QueryPerformanceCounter(&t0);
        }
        CpuMirrorToken resolved{};
        // Resolve copied raw descriptors even during a texture-budgeted pass.
        // Only the deferred texture creation below is gated by that budget.
        const bool resolvedOk = ResolvePendingRawToken(
            tok, /*allowMaterialize=*/true, resolved, nullptr, nullptr, &syncStamp,
            /*allowReviveOrigin=*/false);
        if (s_syncProf) {
            LARGE_INTEGER t1{};
            ::QueryPerformanceCounter(&t1);
            const UINT64 dt = static_cast<UINT64>(t1.QuadPart - t0.QuadPart);
            if (dt != 0ull) {
                cpuMirrorStats_.profUdSyncPendTicks.fetch_add(dt, std::memory_order_relaxed);
            }
        }
        if (resolvedOk) {
            effectiveTok = resolved;
        } else if (!allowDeferredTexCreate) {
            // Keep an unresolved speculative write eligible for the existing retry.
            return false;
        } else {
            effectiveTok = CpuMirrorToken{};
        }
    }
    const bool effectiveValid = (effectiveTok.magic == kCpuMirrorTokenMagic);
    // Pre-materialize deferred UMA textures AND lazy SRV/UAV resources OUTSIDE
    // heap.ViewStripe(slot).mutex so any proactive VRAM eviction callback
    // (-> ForgetMirroredResource -> PurgeNativeViewResource) never contends on
    // or re-enters the stripe lock during resource allocation.
    const uint8_t effKind = effectiveValid ? UnpackKind(effectiveTok.kindAndGen) : 0u;
    const uint32_t effGen = effectiveValid ? UnpackGen(effectiveTok.kindAndGen) : 0u;
    const bool isDeferredUmaTex = (effectiveValid && effKind == kCpuMirrorKindDeferredUmaTex);
    ComPtr<ID3D12Resource> preMatDeferredRes;
    D3D12_SHADER_RESOURCE_VIEW_DESC preMatDeferredSrv{};
    DeferredUmaTexMirrorDesc deferredDescCopy{};
    bool hasDeferredDesc = false;
    UINT64 deferredTitleAddr = 0ull;
    HRESULT preMatDeferredHr = S_OK;
    bool preMatDeferredOk = false;
    uint64_t deferredEvictEpoch = 0ull;
    if (isDeferredUmaTex) {
        static const bool s_defTexProf = []() noexcept -> bool {
            char buf[16]{};
            const DWORD len = ::GetEnvironmentVariableA(
                "PC_COMPAT_D3D12_PHASE_PROFILE", buf, static_cast<DWORD>(sizeof(buf)));
            return (len > 0u && buf[0] != '0');
        }();
        LARGE_INTEGER tDef0{};
        if (s_defTexProf) {
            ::QueryPerformanceCounter(&tDef0);
        }
        if (const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            if (const auto rec = store->Lookup(effectiveTok.view.recordId, effGen);
                rec && rec->kind == kCpuMirrorKindDeferredUmaTex && rec->deferredUmaTex) {
                deferredDescCopy = *rec->deferredUmaTex;
                hasDeferredDesc = true;
                if (deferredDescCopy.titleAddr != 0ull) {
                    if (syncStamp.epoch == 0ull) {
                        syncStamp.guardShard = PendingRawVaShardTagForVa(deferredDescCopy.titleAddr);
                        syncStamp.epoch = ReadPendingRawVaEpoch(syncStamp.guardShard);
                        syncStamp.vaShard = (syncStamp.guardShard < kPendingRawVaShardCount)
                            ? static_cast<uint8_t>(syncStamp.guardShard) : 0u;
                        syncStamp.epochMode = (syncStamp.guardShard < kPendingRawVaShardCount)
                            ? kPendingRawEpochModeShardOk : kPendingRawEpochModeZeroVa;
                    }
                    TrackPendingRawVaAddress(deferredDescCopy.titleAddr, syncStamp.guardShard, syncStamp.epoch);
                }
            }
        }
        deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
            effectiveTok, preMatDeferredRes, preMatDeferredSrv,
            &deferredTitleAddr, allowDeferredTexCreate, &preMatDeferredHr);
        if (preMatDeferredOk &&
            deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch) {
            deferredEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
            preMatDeferredOk = PreMaterializeDeferredUmaTexToken(
                effectiveTok, preMatDeferredRes, preMatDeferredSrv,
                &deferredTitleAddr, /*allowCreate=*/false);
        }
        if (!preMatDeferredOk && !allowDeferredTexCreate) {
            // Never leave an unmaterialized bindless deferred texture slot as raw NULL
            // (0,0,0,0) or a stale reused descriptor, and ALWAYS enqueue the slot into
            // deferredTexPendingBits_ (unless cold-evicted) so DrainDeferredTexPendingLocked
            // upgrades it to real streamed pixels on the next allowed Present frame.
            if (copyVisible && hasDeferredDesc) {
                std::shared_ptr<const NativeView> displacedPlaceholderView;
                {
                    std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
                    const uint8_t lockedState = heap.initialized_[slot].load(std::memory_order_acquire);
                    CpuMirrorToken curTok{};
                    if (ReadCpuMirrorSlotToken(heap, slot, curTok) &&
                        (curTok.magic == kCpuMirrorTokenMagic ? ComputeCpuMirrorTokenSig(curTok) : 0ull) == sig) {
                        const uint64_t lockedSig = (sigs && slot < heap.lastSyncedTokenSigCount_)
                            ? sigs[slot].load(std::memory_order_acquire)
                            : 0ull;
                        const bool keepEvictedSig =
                            (sig != 0ull && lockedSig == ComputeEvictedTokenSig(sig));
                        const bool alreadyMatchedNative =
                            (lockedState == Heap::kSlotStateNative && IsTokenSigMatched(tok, sig, lockedSig));
                        if (!alreadyMatchedNative) {
                            const bool alreadyPublishedPlaceholder =
                                lockedState == Heap::kSlotStateDeferredPlaceholder &&
                                lockedSig == ComputeDeferredPlaceholderTokenSig(sig);
                            if (!alreadyPublishedPlaceholder) {
                                const D3D12_SHADER_RESOURCE_VIEW_DESC neutralSrv =
                                    MakeNullDeferredTexSrvDesc(deferredDescCopy);
                                ID3D12Resource* const neutralRes =
                                    ResolveNeutralDeferredTexResource(neutralSrv.ViewDimension, neutralSrv.Format);
                                WriteDeferredSrvToSlotLocked(heap, slot, neutralRes, neutralSrv);
                                UpdateSlotShadowLocked(heap, slot, {});
                                displacedPlaceholderView = ResetNativeViewLocked(heap, slot);
                                heap.SetEncodedStride(slot, 0u);
                                heap.initialized_[slot].store(
                                    Heap::kSlotStateDeferredPlaceholder, std::memory_order_release);
                            }
                            if (!keepEvictedSig) {
                                if (alreadyPublishedPlaceholder) heap.SetDeferredTexPending(slot);
                                else QueuePublishedDeferredPlaceholderLocked(heap, slot, sig);
                            }
                        }
                    }
                }
                displacedPlaceholderView.reset();
            }
            return false;
        }
        if (deferredTitleAddr != 0ull) {
            TrackDeferredVaSlot(deferredTitleAddr, heap.heapId_, slot, effectivePendingSeq, sig);
        }
        if (s_defTexProf) {
            LARGE_INTEGER tDef1{};
            ::QueryPerformanceCounter(&tDef1);
            const UINT64 dt = static_cast<UINT64>(tDef1.QuadPart - tDef0.QuadPart);
            if (dt != 0ull) {
                cpuMirrorStats_.profUdSyncDefTexTicks.fetch_add(dt, std::memory_order_relaxed);
            }
        }
    } else if (effectivePendingSeq != 0ull && effectiveValid && effGen != 0u &&
               effKind == kCpuMirrorKindSrv &&
               deferredVaSlotCount_.load(std::memory_order_relaxed) < 32768ull) {
        if (const CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            if (const auto rec = store->Lookup(effectiveTok.view.recordId, effGen);
                rec && rec->kind == kCpuMirrorKindSrv) {
                const uint64_t fallbackBufVa =
                    rec->umaFallbackBufTitleVa.load(std::memory_order_acquire);
                if (fallbackBufVa != 0ull) {
                    TrackDeferredVaSlot(fallbackBufVa, heap.heapId_, slot, effectivePendingSeq, sig);
                }
            }
        }
    }
    ComPtr<ScarlettResource> preMatLazyKeep;
    ComPtr<ScarlettResource> preMatLazyCounterKeep;
    if (effectiveValid && effGen != 0u &&
        (effKind == kCpuMirrorKindLazySrv || effKind == kCpuMirrorKindLazyUav)) {
        if (CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
            if (const auto rec = store->Lookup(effectiveTok.view.recordId, effGen);
                rec && rec->kind == effKind) {
                if (rec->lazyHandle) {
                    preMatLazyKeep = rec->lazyHandle->AcquireStrong();
                    if (preMatLazyKeep && !preMatLazyKeep->NativeResourceIfMaterialized()) {
                        (void)preMatLazyKeep->EnsureNative();
                    }
                }
                if (effKind == kCpuMirrorKindLazyUav && rec->counterLazyHandle) {
                    preMatLazyCounterKeep = rec->counterLazyHandle->AcquireStrong();
                    if (preMatLazyCounterKeep && !preMatLazyCounterKeep->NativeResourceIfMaterialized()) {
                        (void)preMatLazyCounterKeep->EnsureNative();
                    }
                }
            }
        }
    }
    if (syncStamp.epoch == 0ull) {
        syncStamp.guardShard = effectiveValid ? kPendingRawVaShardGlobal : kPendingRawVaShardTopology;
        syncStamp.epoch = ReadPendingRawVaEpoch(syncStamp.guardShard);
        syncStamp.epochMode = effectiveValid ? kPendingRawEpochModeGlobalInv : kPendingRawEpochModeTopology;
    }
    std::shared_ptr<const NativeView> displacedView;
    bool synced = true;
    {
        std::lock_guard viewLock(heap.ViewStripe(slot).mutex);
        CpuMirrorToken currentToken{};
        if (!ReadCpuMirrorSlotToken(heap, slot, currentToken) ||
            (currentToken.magic == kCpuMirrorTokenMagic
                ? ComputeCpuMirrorTokenSig(currentToken) : 0ull) != sig) {
            return false;
        }
        const bool syncEpochChanged = !IsPendingRawGuardCurrent(syncStamp.guardShard, syncStamp.epoch);
        const bool deferredEvictedDuringPreMat =
            isDeferredUmaTex && preMatDeferredOk &&
            deferredTexEvictEpoch_.load(std::memory_order_acquire) != deferredEvictEpoch;
        if (((isDeferredUmaTex || effectivePendingSeq != 0ull) && syncEpochChanged) ||
            deferredEvictedDuringPreMat) {
            if (copyVisible) {
                heap.EnqueueVaRebindDirtySlot(slot);
            }
            return false;
        }
        const uint64_t lockedSig = sigs && slot < heap.lastSyncedTokenSigCount_
            ? sigs[slot].load(std::memory_order_acquire) : 0ull;
        const bool wasEvicted = sig != 0ull && lockedSig == ComputeEvictedTokenSig(sig);
        if (sigs && slot < heap.lastSyncedTokenSigCount_) {
            const bool slotStillNativeLocked =
                !rematerializeIfUninit || (sig == 0ull) ||
                heap.initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
            if (slotStillNativeLocked) {
                if (IsTokenSigMatched(tok, sig, lockedSig)) {
                    return false;
                }
            }
        }
        if (wasEvicted && (!effectiveValid || (isDeferredUmaTex && !preMatDeferredOk))) {
            // The cold slot is already evicted. Keep its retry marker until an
            // actual resource is available, but ensure evicted deferred textures
            // hold neutral mid-gray instead of raw NULL (0,0,0,0 -> YCbCr green).
            if (copyVisible && isDeferredUmaTex && hasDeferredDesc &&
                heap.initialized_[slot].load(std::memory_order_acquire) != Heap::kSlotStateDeferredPlaceholder) {
                const D3D12_SHADER_RESOURCE_VIEW_DESC neutralSrv =
                    MakeNullDeferredTexSrvDesc(deferredDescCopy);
                ID3D12Resource* const neutralRes =
                    ResolveNeutralDeferredTexResource(neutralSrv.ViewDimension, neutralSrv.Format);
                if (neutralRes) {
                    heap.InvalidateWriteMemo(slot);
                    WriteDeferredSrvToSlotLocked(heap, slot, neutralRes, neutralSrv);
                    UpdateSlotShadowLocked(heap, slot, {});
                    displacedView = ResetNativeViewLocked(heap, slot);
                    heap.SetEncodedStride(slot, 0u);
                    heap.initialized_[slot].store(
                        Heap::kSlotStateDeferredPlaceholder, std::memory_order_release);
                }
            }
            if (!isDeferredUmaTex && heap.mirrorXboxCpu_ && slot < heap.DirectVisibleCount()) {
                SetEvictedDirectOriginSlotHint(slot);
            }
            return false;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(slot);
        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis = copyVisible
            ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))}
            : D3D12_CPU_DESCRIPTOR_HANDLE{};
        heap.InvalidateWriteMemo(slot);
        if (!effectiveValid) {
            if (heap.nullDescriptor_.ptr != 0u) {
                device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                if (copyVisible) {
                    device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                }
            }
            if (heap.HasRawTwinStaging()) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
            }
            if (copyVisible && heap.HasRawTwinSlot(slot)) {
                CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
            }
            UpdateSlotShadowLocked(heap, slot, {});
            displacedView = ResetNativeViewLocked(heap, slot);
            heap.SetEncodedStride(slot, 0u);
            heap.initialized_[slot].store(Heap::kSlotStateUninitialized, std::memory_order_release);
            // A nonempty token that failed resolution is not a successful null write.
            heap.StoreLastSyncedTokenSig(slot, sig == 0ull ? 0ull : ComputeFailedTokenSig(sig));
            heap.ClearDeferredTexPending(slot);
            cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            ComPtr<ID3D12Resource> retainedRes;
            ComPtr<ID3D12Resource> retainedCounter;
            uint32_t encodedStride = 0u;
            UavShadowEntry shadowEntry{};
            UavShadowEntry rawTwinShadowEntry{};
            D3D12_SHADER_RESOURCE_VIEW_DESC materializedSrvDesc{};
            D3D12_UNORDERED_ACCESS_VIEW_DESC materializedUavDesc{};
            CbvSnapshotPtr cbvSnapshot;
            BufferViewProjection projection{};
            OverflowMatMeta syncMatMeta{};
            bool materializedOk = false;
            if (isDeferredUmaTex) {
                if (preMatDeferredOk && preMatDeferredRes) {
                    WriteDeferredSrvToSlotLocked(heap, slot, preMatDeferredRes.Get(), preMatDeferredSrv);
                    retainedRes = std::move(preMatDeferredRes);
                    encodedStride = 0u;
                    cpuMirrorStats_.lazyMirrored.fetch_add(1ull, std::memory_order_relaxed);
                    materializedOk = true;
                }
            } else {
                const D3D12_CPU_DESCRIPTOR_HANDLE matPrimary = copyVisible ? dstVis : dstStaging;
                const D3D12_CPU_DESCRIPTOR_HANDLE matStaging =
                    copyVisible ? dstStaging : D3D12_CPU_DESCRIPTOR_HANDLE{};
                const D3D12_CPU_DESCRIPTOR_HANDLE rawPrimary = copyVisible
                    ? heap.RawTwinVisibleCpuAt(slot)
                    : heap.RawTwinStagingCpuAt(slot);
                const D3D12_CPU_DESCRIPTOR_HANDLE rawStaging =
                    copyVisible ? heap.RawTwinStagingCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
                const Heap* rawHeap =
                    (rawPrimary.ptr != 0u || rawStaging.ptr != 0u) ? &heap : nullptr;
                if (matPrimary.ptr != 0u) {
                    materializedOk = MaterializeCpuMirrorTokenIntoSlot(
                        effectiveTok, matPrimary, matStaging,
                        retainedRes, retainedCounter, encodedStride, &shadowEntry,
                        &materializedSrvDesc, false, rawHeap, rawPrimary, rawStaging, nullptr, &cbvSnapshot,
                        nullptr, &rawTwinShadowEntry, &syncMatMeta, &materializedUavDesc, &projection);
                }
            }
            if (materializedOk) {
                const bool unordered = effKind == kCpuMirrorKindUav || effKind == kCpuMirrorKindLazyUav;
                const auto* srv = isDeferredUmaTex ? &preMatDeferredSrv : &materializedSrvDesc;
                UINT64 cbvTrackAddr = 0ull;
                UINT cbvTrackSize = 0u;
                uint64_t cbvTrackHash = 0ull;
                if (cbvSnapshot && effKind == kCpuMirrorKindCbv) {
                    const bool tb = effectiveTok.cbv.titleAddr != 0ull && effectiveTok.cbv.titleSize != 0u;
                    cbvTrackAddr = tb ? effectiveTok.cbv.titleAddr : effectiveTok.cbv.gpuVa;
                    cbvTrackSize = tb ? effectiveTok.cbv.titleSize : effectiveTok.cbv.alignedSize;
                    cbvTrackHash = HashCbvTitleBytes(cbvTrackAddr, cbvTrackSize);
                }
                const UmaBackingSpan umaBacking = isDeferredUmaTex
                    ? UmaBackingSpan::FromBytes(deferredDescCopy.titleAddr, deferredDescCopy.backingBytes)
                    : (unordered ? UmaBackingSpan{} : syncMatMeta.umaBacking);
                displacedView = InstallResolvedSlotViewLocked(
                    heap, slot, retainedRes.Get(), retainedCounter.Get(), unordered,
                    unordered ? nullptr : srv, unordered ? &materializedUavDesc : nullptr,
                    cbvSnapshot, cbvTrackAddr, cbvTrackSize, cbvTrackHash, &shadowEntry, projection,
                    umaBacking);
                UpdateSlotShadowLocked(heap, slot, std::move(shadowEntry), std::move(rawTwinShadowEntry));
                if (cbvSnapshot) {
                    const auto& views = heap.ViewStripe(slot).views;
                    const auto it = views.find(slot);
                    materializedOk = it != views.end() && it->second && it->second->cbvSnapshot == cbvSnapshot;
                }
            }
            if (materializedOk) {
                heap.SetEncodedStride(slot, encodedStride);
                if (encodedStride != 0u && heap.liveStrideMapped_.load(std::memory_order_acquire) == nullptr) {
                    (void)heap.AcquireLiveStrideBuffer(device_.Get());
                }
                heap.initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
                heap.StoreLastSyncedTokenSig(slot, sig);
                heap.ClearDeferredTexPending(slot);
                // A direct table/mirror sync can publish the local pending write
                // before the bindless dirty sweep reaches it. Retire that exact
                // write here, never a copied token's source slot or a newer write.
                if (effectivePendingSeq != 0ull &&
                    IsPendingRawToken(currentToken) &&
                    currentToken.view.recordId == (kPendingRawRecordFlag | slot) &&
                    currentToken.view.encodedStride == static_cast<uint32_t>(heap.heapId_) &&
                    currentToken.view.reserved == effectivePendingSeq) {
                    FinishPendingRawNativeSlotLocked(
                        heap, slot, effectivePendingSeq, syncStamp.epoch,
                        syncStamp.guardShard, &effectiveTok, &syncStamp);
                }
            } else {
                if (isDeferredUmaTex && hasDeferredDesc) {
                    const D3D12_SHADER_RESOURCE_VIEW_DESC neutralSrv =
                        MakeNullDeferredTexSrvDesc(deferredDescCopy);
                    ID3D12Resource* const neutralRes =
                        ResolveNeutralDeferredTexResource(neutralSrv.ViewDimension, neutralSrv.Format);
                    WriteDeferredSrvToSlotLocked(heap, slot, neutralRes, neutralSrv);
                } else {
                    if (heap.nullDescriptor_.ptr != 0u) {
                        device_->CopyDescriptorsSimple(1u, dstStaging, heap.nullDescriptor_, heap.type_);
                        if (copyVisible) {
                            device_->CopyDescriptorsSimple(1u, dstVis, heap.nullDescriptor_, heap.type_);
                        }
                    }
                    if (heap.HasRawTwinStaging()) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
                    }
                    if (copyVisible && heap.HasRawTwinSlot(slot)) {
                        CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
                    }
                }
                UpdateSlotShadowLocked(heap, slot, {});
                displacedView = ResetNativeViewLocked(heap, slot);
                heap.SetEncodedStride(slot, 0u);
                const bool noAccessDeferredRetry =
                    copyVisible && isDeferredUmaTex && hasDeferredDesc && allowDeferredTexCreate &&
                    !wasEvicted && preMatDeferredHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) &&
                    deferredTitleAddr != 0ull;
                heap.initialized_[slot].store(
                    noAccessDeferredRetry ? Heap::kSlotStateDeferredPlaceholder : Heap::kSlotStateUninitialized,
                    std::memory_order_release);
                // Preserve a cold marker across a failed on-demand upload. A
                // rolling scan must not turn it into an eager topology retry.
                heap.StoreLastSyncedTokenSig(slot, wasEvicted ? lockedSig : ComputeFailedTokenSig(sig));
                heap.ClearDeferredTexPending(slot);
                if (noAccessDeferredRetry) {
                    heap.SetDeferredTexNoAccess(slot);
                }
                cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }
    if (displacedView && displacedView->cbvSnapshot) {
        heap.RetireCbvSnapshot(displacedView->cbvSnapshot);
    }
    displacedView.reset();
    return synced;
}

} // namespace pc_compat
