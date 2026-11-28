#include "acphal_internal.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <vector>

namespace pc_compat::acphal_internal {

namespace {

// Leaf SEH helper: updates hardware XMA context control words in one guarded frame
// instead of 10 separate SafeCopyBytes calls per submission.
bool PatchScarlettHwContextWords(uint32_t* rawWords,
                                 uint32_t loopCount,
                                 uint32_t writeBlock,
                                 bool clearIn0Valid,
                                 bool clearIn1Valid,
                                 uint32_t subframeSkip,
                                 bool outBufValid,
                                 uint32_t activeBitOff,
                                 uint32_t activeInputSlot,
                                 uint32_t readBlock) noexcept
{
    __try {
        uint32_t curW0 = rawWords[0];
        uint32_t curW1 = rawWords[1];
        uint32_t curW2 = rawWords[2];
        uint32_t curW4 = rawWords[4];
        uint32_t curW9 = rawWords[9];

        curW0 = (curW0 & 0x07F00FFFu) | ((loopCount & 0xFFu) << 12u) | ((writeBlock & 0x1Fu) << 27u);
        if (clearIn0Valid) {
            curW0 &= ~(1u << 20u);
        }
        if (clearIn1Valid) {
            curW0 &= ~(1u << 21u);
        }
        curW1 = (curW1 & 0xF8FFFFFFu) | ((subframeSkip & 7u) << 24u);
        if (outBufValid) {
            curW1 |= 0x80000000u;
        } else {
            curW1 &= 0x7FFFFFFFu;
        }
        curW2 = (curW2 & 0xFC000000u) | (activeBitOff & 0x03FFFFFFu);
        curW4 = (curW4 & 0x7FFFFFFFu) | ((activeInputSlot & 1u) << 31u);
        curW9 = (curW9 & ~0x1Fu) | (readBlock & 0x1Fu);

        std::atomic_thread_fence(std::memory_order_release);
        rawWords[0] = curW0;
        rawWords[1] = curW1;
        rawWords[2] = curW2;
        rawWords[4] = curW4;
        rawWords[9] = curW9;
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

} // namespace

ShapeContextManager& ShapeContextManager::Instance() noexcept
{
    static ShapeContextManager manager;
    return manager;
}

template <typename T>
HRESULT ShapeContextManager::AllocContextArray(UINT32 count, T** outArray)
{
    *outArray = nullptr;
    if (count == 0u) {
        return S_OK;
    }

    const UINT32 totalBytes = count * static_cast<UINT32>(sizeof(T));
    void* mem = nullptr;
    APU_ADDRESS apuAddr = APU_INVALID_ADDRESS;
    const HRESULT hr = ApuHeapManager::Instance().Alloc(
        &mem, &apuAddr, totalBytes, APU_CACHE_LINE_ALIGNMENT, APU_ALLOC_NONCACHED, true);
    if (FAILED(hr)) {
        return hr;
    }
    *outArray = static_cast<T*>(mem);
    return S_OK;
}

template <typename T>
void ShapeContextManager::FreeIfNonNull(T*& ptr) noexcept
{
    if (ptr) {
        ApuHeapManager::Instance().Free(ptr, true);
        ptr = nullptr;
    }
}

template <typename T>
HRESULT ShapeContextManager::SubmitTyped(T* array, UINT32 count, void* context, UINT32 index, bool process,
                                         const ApuHeapManager::PinnedRanges& pinned, UINT32& outputBytes)
{
    if (index >= count || context != &array[index]) {
        return E_INVALIDARG;
    }
    if (!process) {
        // Configuration lives in the caller's mapped descriptor.
        return S_OK;
    }
    const HRESULT hr = ShapeResult(AudioHostController::Instance().EnsureBackendShapeContexts());
    if (FAILED(hr)) {
        return hr;
    }
    return Process(array[index], AudioHostController::Instance().AcpShape(), pinned, outputBytes);
}

HRESULT ShapeContextManager::Allocate(ACP_SHAPE_CONTEXTS* contextData)
{
    if (!contextData) {
        return E_INVALIDARG;
    }

    contextData->aSrcContexts  = nullptr;
    contextData->aEqContexts   = nullptr;
    contextData->aFiltContexts = nullptr;
    contextData->aDmaContexts  = nullptr;
    contextData->aPcmContexts  = nullptr;
    contextData->aXmaContexts  = nullptr;

    if (contextData->numSrcContexts  > ACP_MAX_SHAPE_CONTEXTS_PER_TYPE ||
        contextData->numEqContexts   > ACP_MAX_SHAPE_CONTEXTS_PER_TYPE ||
        contextData->numFiltContexts > ACP_MAX_SHAPE_CONTEXTS_PER_TYPE ||
        contextData->numDmaContexts  > ACP_MAX_SHAPE_CONTEXTS_PER_TYPE ||
        contextData->numPcmContexts  > ACP_MAX_SHAPE_CONTEXTS_PER_TYPE ||
        contextData->numXmaContexts  > ACP_MAX_SHAPE_CONTEXTS_PER_TYPE) {
        return E_INVALIDARG;
    }

    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (allocated_) {
        return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    }

    ACP_SHAPE_CONTEXTS staged = *contextData;
    auto cleanup = [&staged]() noexcept {
        FreeIfNonNull(staged.aSrcContexts);
        FreeIfNonNull(staged.aEqContexts);
        FreeIfNonNull(staged.aFiltContexts);
        FreeIfNonNull(staged.aDmaContexts);
        FreeIfNonNull(staged.aPcmContexts);
        FreeIfNonNull(staged.aXmaContexts);
    };

    HRESULT hr = AllocContextArray(staged.numSrcContexts, &staged.aSrcContexts);
    if (SUCCEEDED(hr)) {
        hr = AllocContextArray(staged.numEqContexts, &staged.aEqContexts);
    }
    if (SUCCEEDED(hr)) {
        hr = AllocContextArray(staged.numFiltContexts, &staged.aFiltContexts);
    }
    if (SUCCEEDED(hr)) {
        hr = AllocContextArray(staged.numDmaContexts, &staged.aDmaContexts);
    }
    if (SUCCEEDED(hr)) {
        hr = AllocContextArray(staged.numPcmContexts, &staged.aPcmContexts);
    }
    if (SUCCEEDED(hr)) {
        hr = AllocContextArray(staged.numXmaContexts, &staged.aXmaContexts);
    }

    if (FAILED(hr)) {
        cleanup();
        return hr;
    }

    std::shared_ptr<ScarlettVoicePool> pool;
    try {
        pool = std::make_shared<ScarlettVoicePool>();
    } catch (const std::bad_alloc&) {
        cleanup();
        return E_OUTOFMEMORY;
    }

    active_ = staged;
    voicePool_ = std::move(pool);
    activeScarlettVoiceCount_.store(0u, std::memory_order_relaxed);
    allocated_ = true;
    *contextData = staged;
    return S_OK;
}

HRESULT ShapeContextManager::Release()
{
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!allocated_) {
        return S_OK;
    }

    FreeIfNonNull(active_.aSrcContexts);
    FreeIfNonNull(active_.aEqContexts);
    FreeIfNonNull(active_.aFiltContexts);
    FreeIfNonNull(active_.aDmaContexts);
    FreeIfNonNull(active_.aPcmContexts);
    FreeIfNonNull(active_.aXmaContexts);

    voicePool_.reset();
    activeScarlettVoiceCount_.store(0u, std::memory_order_relaxed);
    active_ = {};
    allocated_ = false;
    return S_OK;
}

bool ShapeContextManager::IsAllocated() const noexcept
{
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return allocated_;
}

HRESULT ShapeContextManager::Submit(const ACP_SHAPE_COMMAND_DATA& command, bool process, UINT32& outputBytes)
{
    const auto type = static_cast<audio::AcpShapeContextType>(command.contextType);
    if (type != audio::AcpShapeContextType::Dma &&
        type != audio::AcpShapeContextType::Pcm &&
        type != audio::AcpShapeContextType::Xma) {
        return E_NOTIMPL;
    }
    if (command.flags != 0u) {
        return E_INVALIDARG;
    }

    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!allocated_) {
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }

    ApuHeapManager::PinnedRanges pinned(ApuHeapManager::Instance());
    const AllocRecord* record = pinned.Find(command.apuContextAddress, APU_CACHE_LINE_ALIGNMENT);
    if (!record || !record->shapeContext) {
        return E_INVALIDARG;
    }
    void* const context = reinterpret_cast<void*>(
        record->virtStart + (command.apuContextAddress - record->apuStart));
    const UINT32 index = command.contextIndex;
    try {
        switch (type) {
        case audio::AcpShapeContextType::Dma:
            return SubmitTyped(active_.aDmaContexts, active_.numDmaContexts,
                               context, index, process, pinned, outputBytes);
        case audio::AcpShapeContextType::Pcm:
            return SubmitTyped(active_.aPcmContexts, active_.numPcmContexts,
                               context, index, process, pinned, outputBytes);
        case audio::AcpShapeContextType::Xma:
            return SubmitTyped(active_.aXmaContexts, active_.numXmaContexts,
                               context, index, process, pinned, outputBytes);
        default:
            return E_NOTIMPL;
        }
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

bool ShapeContextManager::HandleScarlettXmaCommand(UINT32 opcode, UINT32 voiceIdx, UINT32 consumedBytes)
{
    if (voiceIdx >= kMaxScarlettXmaVoices) {
        return false;
    }

    if (opcode == 7u) {
        std::shared_ptr<ScarlettVoicePool> pool;
        {
            std::shared_lock<std::shared_mutex> lock(mutex_);
            pool = voicePool_;
        }
        bool wasActive = false;
        uint32_t remaining = activeScarlettVoiceCount_.load(std::memory_order_relaxed);
        if (pool) {
            auto& vbuf = pool->voices[voiceIdx];
            std::lock_guard<std::mutex> voiceLock(vbuf.mutex);
            wasActive = vbuf.active;
            if (wasActive) {
                vbuf.active = false;
                remaining = activeScarlettVoiceCount_.fetch_sub(1u, std::memory_order_relaxed) - 1u;
            }
            // Keep decoder and scratch vector capacities warm across stop/restart cycles.
            vbuf.pendingPcm.clear();
            vbuf.pendingOffset = 0u;
            vbuf.lastIn0Addr = APU_INVALID_ADDRESS;
            vbuf.lastIn0Bytes = 0u;
            vbuf.in0ConsumedPackets = 0u;
            vbuf.in0BitOffset = 0u;
            vbuf.in0Exhausted = false;
            vbuf.lastIn1Addr = APU_INVALID_ADDRESS;
            vbuf.lastIn1Bytes = 0u;
            vbuf.in1ConsumedPackets = 0u;
            vbuf.in1BitOffset = 0u;
            vbuf.in1Exhausted = false;
            vbuf.activeInputSlot = 0u;
            vbuf.subframeSkip = 0u;
            vbuf.loopCount = 0u;
            vbuf.lastIn0Header.fill(0u);
            vbuf.lastIn1Header.fill(0u);
            vbuf.decodedOnce = false;
        }
        AudioHostController::Instance().ReleaseTapVoice(voiceIdx);
        if (wasActive) {
            AudioHostController::Instance().ReportAcpHalActivity(0u, 0u, remaining);
        }
        return !wasActive;
    }

    // Snapshot context pointers and voice pool under a brief shared lock,
    // then release ShapeContextManager::mutex_ before any XMA2 decoding runs.
    ACP_SHAPE_CONTEXTS snapshot{};
    std::shared_ptr<ScarlettVoicePool> pool;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        if (!allocated_ || !voicePool_) {
            return false;
        }
        snapshot = active_;
        pool = voicePool_;
    }

    auto& vbuf = pool->voices[voiceIdx];
    std::unique_lock<std::mutex> voiceLock(vbuf.mutex);
    if (!vbuf.active) {
        vbuf.active = true;
        activeScarlettVoiceCount_.fetch_add(1u, std::memory_order_relaxed);
    }

    // Scarlett titles may pass hardware XMA contexts (e.g. 350) in slot 4
    // (+0x10 count / +0x38 pointer, mapped to numPcmContexts/aPcmContexts in our ACP_SHAPE_CONTEXTS),
    // whereas standalone synthetic tests populate slot 5 (+0x14 / +0x40, numXmaContexts/aXmaContexts).
    const bool useHardwareBitfieldLayout =
        (snapshot.numXmaContexts == 0u && snapshot.aPcmContexts != nullptr && voiceIdx < snapshot.numPcmContexts);

    if (useHardwareBitfieldLayout) {
        auto* const rawWords = reinterpret_cast<uint32_t*>(&snapshot.aPcmContexts[voiceIdx]);
        uint32_t w[16]{};
        if (!SafeCopyBytes(w, rawWords, sizeof(w))) {
            return false;
        }

        const uint32_t in0Packets   = w[0] & 0xFFFu;
        const uint32_t ctxLoopCount = (w[0] >> 12u) & 0xFFu;
        const bool     in0Valid     = ((w[0] >> 20u) & 1u) != 0u;
        const bool     in1Valid     = ((w[0] >> 21u) & 1u) != 0u;
        const uint32_t outBufBlocks = (w[0] >> 22u) & 0x1Fu;
        uint32_t       writeBlock   = (w[0] >> 27u) & 0x1Fu;

        const uint32_t in1Packets   = w[1] & 0xFFFu;
        const uint32_t loopSfEnd    = (w[1] >> 12u) & 3u;
        const uint32_t loopSfSkip   = (w[1] >> 17u) & 7u;
        const uint32_t ctxSfSkip    = (w[1] >> 24u) & 7u;
        const uint32_t srCode       = (w[1] >> 27u) & 3u;
        const uint32_t channels     = ((w[1] >> 29u) & 1u) ? 2u : 1u;
        bool           outBufValid  = ((w[1] >> 31u) & 1u) != 0u;

        constexpr uint32_t kRates[4] = {24000u, 32000u, 44100u, 48000u};
        const uint32_t sampleRate   = kRates[srCode];
        const uint32_t ctxReadBit   = w[2] & 0x03FFFFFFu;
        const uint32_t loopStartBit = w[3] & 0x03FFFFFFu;
        const uint32_t loopEndBit   = w[4] & 0x03FFFFFFu;
        const uint32_t ctxCurBuf    = (w[4] >> 31u) & 1u;
        const APU_ADDRESS apuIn0    = w[5];
        const APU_ADDRESS apuIn1    = w[6];
        const APU_ADDRESS apuOut    = w[7];
        const APU_ADDRESS apuOverlap = w[8];
        uint32_t       readBlock    = w[9] & 0x1Fu;

        const uint32_t in0Bytes     = in0Packets * 2048u;
        const uint32_t in1Bytes     = in1Packets * 2048u;
        const uint32_t ringSize     = outBufBlocks * 256u;

        const bool wantCtxTrace = (apuIn0 != 0u || apuOut != 0u || in0Valid || opcode == 5u);
        const uint32_t initialWriteBlock = writeBlock;
        const uint32_t initialReadBlock = readBlock;
        const bool initialOutBufValid = outBufValid;
        auto emitCtxTraceUnlocked = [&]() noexcept {
            if (wantCtxTrace) {
                PC_COMPAT_AUDIO_TRACE(
                    "AcpHal.dll", "ScarlettXmaHwContext",
                    "op=0x%X voice=%u in0=0x%08X/%u(v=%d) in1=0x%08X/%u(v=%d) out=0x%08X/%uB wBlk=%u rBlk=%u outV=%d sr=%u ch=%u rBit=0x%X sfSkip=%u loop=%u(0x%X..0x%X) curB=%u",
                    opcode, voiceIdx,
                    apuIn0, in0Bytes, in0Valid ? 1 : 0,
                    apuIn1, in1Bytes, in1Valid ? 1 : 0,
                    apuOut, ringSize, initialWriteBlock, initialReadBlock, initialOutBufValid ? 1 : 0,
                    sampleRate, channels,
                    ctxReadBit, ctxSfSkip, ctxLoopCount, loopStartBit, loopEndBit, ctxCurBuf);
            }
        };

        if (apuOut == APU_INVALID_ADDRESS || outBufBlocks == 0u) {
            voiceLock.unlock();
            emitCtxTraceUnlocked();
            return false;
        }

        writeBlock %= outBufBlocks;
        readBlock %= outBufBlocks;

        bool stateDirty = false;
        if (opcode == 0x12u && consumedBytes > 0u) {
            const uint32_t consumedBlocks = consumedBytes >> 8u;
            if (consumedBlocks > 0u) {
                readBlock = (readBlock + consumedBlocks) % outBufBlocks;
                outBufValid = true;
                stateDirty = true;
            }
        }

        uint32_t freeBlocks = 0u;
        if (writeBlock == readBlock) {
            freeBlocks = outBufValid ? outBufBlocks : 0u;
        } else {
            const uint32_t occupied = (writeBlock > readBlock)
                ? (writeBlock - readBlock)
                : (outBufBlocks - readBlock + writeBlock);
            freeBlocks = outBufBlocks - occupied;
        }
        const size_t targetPendingBytes = static_cast<size_t>(freeBlocks) * 256u;

        const bool useBuf0 = in0Valid && apuIn0 != APU_INVALID_ADDRESS && in0Bytes >= 2048u;
        const bool useBuf1 = in1Valid && apuIn1 != APU_INVALID_ADDRESS && in1Bytes >= 2048u;

        // Fast-skip when a consume notification leaves zero free ring blocks (or has no pending PCM and no valid input).
        if (opcode == 0x12u && !stateDirty &&
            (freeBlocks == 0u || (!useBuf0 && !useBuf1 && vbuf.pendingOffset >= vbuf.pendingPcm.size()))) {
            voiceLock.unlock();
            emitCtxTraceUnlocked();
            return true;
        }

        if (vbuf.pendingPcm.capacity() < 16384u) {
            vbuf.pendingPcm.reserve(16384u);
        }
        if (vbuf.decodeScratch.capacity() < 4096u) {
            vbuf.decodeScratch.reserve(4096u);
        }

        if (opcode == 5u) {
            vbuf.pendingPcm.clear();
            vbuf.pendingOffset = 0u;
            vbuf.lastIn0Addr = APU_INVALID_ADDRESS;
            vbuf.lastIn0Bytes = 0u;
            vbuf.in0ConsumedPackets = 0u;
            vbuf.in0BitOffset = (ctxCurBuf == 0u) ? ctxReadBit : 0u;
            vbuf.in0Exhausted = false;
            vbuf.lastIn1Addr = APU_INVALID_ADDRESS;
            vbuf.lastIn1Bytes = 0u;
            vbuf.in1ConsumedPackets = 0u;
            vbuf.in1BitOffset = (ctxCurBuf == 1u) ? ctxReadBit : 0u;
            vbuf.in1Exhausted = false;
            vbuf.lastIn0Header.fill(0u);
            vbuf.lastIn1Header.fill(0u);
            vbuf.decodedOnce = false;
            if (vbuf.decoder.IsInitialized() && vbuf.sampleRate == sampleRate && vbuf.channels == channels) {
                (void)vbuf.decoder.Reset();
            } else {
                (void)vbuf.decoder.Initialize(sampleRate, channels);
            }
            vbuf.channels = channels;
            vbuf.sampleRate = sampleRate;
            vbuf.subframeSkip = ctxSfSkip;
            vbuf.loopCount = ctxLoopCount;
            if (ctxCurBuf == 0u && in0Valid) {
                vbuf.activeInputSlot = 0u;
            } else if (ctxCurBuf == 1u && in1Valid) {
                vbuf.activeInputSlot = 1u;
            } else {
                vbuf.activeInputSlot = in0Valid ? 0u : 1u;
                if (vbuf.activeInputSlot == 0u) {
                    vbuf.in0BitOffset = ctxReadBit;
                } else {
                    vbuf.in1BitOffset = ctxReadBit;
                }
            }
        } else if (!vbuf.decoder.IsInitialized() || vbuf.sampleRate != sampleRate || vbuf.channels != channels) {
            (void)vbuf.decoder.Initialize(sampleRate, channels);
            vbuf.channels = channels;
            vbuf.sampleRate = sampleRate;
            vbuf.subframeSkip = ctxSfSkip;
            vbuf.loopCount = ctxLoopCount;
        } else {
            // Keep loopCount synced if caller updated it externally.
            vbuf.loopCount = ctxLoopCount;
        }

        if (vbuf.pendingOffset >= vbuf.pendingPcm.size()) {
            vbuf.pendingPcm.clear();
            vbuf.pendingOffset = 0u;
        } else if (vbuf.pendingOffset >= 4096u) {
            const size_t rem = vbuf.pendingPcm.size() - vbuf.pendingOffset;
            std::memmove(vbuf.pendingPcm.data(), vbuf.pendingPcm.data() + vbuf.pendingOffset, rem);
            vbuf.pendingPcm.resize(rem);
            vbuf.pendingOffset = 0u;
        }

        bool clearIn0Valid = false;
        bool clearIn1Valid = false;
        bool in0Done = !useBuf0;
        bool in1Done = !useBuf1;

        const bool tapEnabled = AudioHostController::Instance().IsTapOffloadEnabled();
        if (tapEnabled) {
            vbuf.tapScratch.clear();
        }

        uint64_t decodedFramesTotal = 0u;
        bool anyNonZero = false;
        bool logDecoded = false;
        uint32_t logWrote = 0u;
        size_t logRemBytes = 0u;
        uint32_t logSampleRate = vbuf.sampleRate;
        uint32_t logChannels = vbuf.channels;
        bool outValidRange = false;

        // Pin output, overlap, and input APU ranges ONCE under a single shared heap lock and decode
        // zero-copy directly from pinned APU virtual addresses (no megabyte scratch allocations/copies).
        {
            ApuHeapManager::PinnedRanges pinned(ApuHeapManager::Instance());
            const AllocRecord* const outRec = pinned.Find(apuOut, ringSize);
            if (outRec && !outRec->shapeContext) {
                outValidRange = true;
                auto* const outVirt = reinterpret_cast<uint8_t*>(
                    outRec->virtStart + (apuOut - outRec->apuStart));

                uint8_t* ovVirt = nullptr;
                if (apuOverlap != APU_INVALID_ADDRESS) {
                    const AllocRecord* const ovRec = pinned.Find(apuOverlap, 512u);
                    if (ovRec && !ovRec->shapeContext) {
                        ovVirt = reinterpret_cast<uint8_t*>(
                            ovRec->virtStart + (apuOverlap - ovRec->apuStart));
                    }
                }

                // Restore w[8] overlap-add only on mid-stream resume/handoff (not fresh starts at packet 0 bit 0x20).
                if (opcode == 5u && (ctxReadBit > 0x20u || ctxCurBuf != 0u) &&
                    ovVirt && vbuf.decoder.IsInitialized()) {
                    uint8_t ovBuf[512]{};
                    if (SafeCopyBytes(ovBuf, ovVirt, sizeof(ovBuf))) {
                        (void)vbuf.decoder.RestoreOverlapBuffer512(ovBuf);
                    }
                }

                const uint8_t* in0Virt = nullptr;
                if (useBuf0) {
                    const AllocRecord* const in0Rec = pinned.Find(apuIn0, in0Bytes);
                    if (!in0Rec || in0Rec->shapeContext) {
                        in0Done = true;
                    } else {
                        const auto* const candidate0 = reinterpret_cast<const uint8_t*>(
                            in0Rec->virtStart + (apuIn0 - in0Rec->apuStart));
                        std::array<uint8_t, 16> hdr0{};
                        if (SafeCopyBytes(hdr0.data(), candidate0, hdr0.size())) {
                            in0Virt = candidate0;
                            if (!vbuf.decodedOnce || vbuf.lastIn0Addr != apuIn0 ||
                                vbuf.lastIn0Bytes != in0Bytes || vbuf.lastIn0Header != hdr0 ||
                                vbuf.in0Exhausted) {
                                vbuf.lastIn0Addr = apuIn0;
                                vbuf.lastIn0Bytes = in0Bytes;
                                vbuf.lastIn0Header = hdr0;
                                vbuf.in0ConsumedPackets = 0u;
                                vbuf.in0Exhausted = false;
                                if (opcode != 5u) {
                                    vbuf.in0BitOffset = (ctxCurBuf == 0u && ctxReadBit < in0Bytes * 8u) ? ctxReadBit : 0u;
                                }
                            }
                        } else {
                            in0Done = true;
                        }
                    }
                }

                const uint8_t* in1Virt = nullptr;
                if (useBuf1) {
                    const AllocRecord* const in1Rec = pinned.Find(apuIn1, in1Bytes);
                    if (!in1Rec || in1Rec->shapeContext) {
                        in1Done = true;
                    } else {
                        const auto* const candidate1 = reinterpret_cast<const uint8_t*>(
                            in1Rec->virtStart + (apuIn1 - in1Rec->apuStart));
                        std::array<uint8_t, 16> hdr1{};
                        if (SafeCopyBytes(hdr1.data(), candidate1, hdr1.size())) {
                            in1Virt = candidate1;
                            if (!vbuf.decodedOnce || vbuf.lastIn1Addr != apuIn1 ||
                                vbuf.lastIn1Bytes != in1Bytes || vbuf.lastIn1Header != hdr1 ||
                                vbuf.in1Exhausted) {
                                vbuf.lastIn1Addr = apuIn1;
                                vbuf.lastIn1Bytes = in1Bytes;
                                vbuf.lastIn1Header = hdr1;
                                vbuf.in1ConsumedPackets = 0u;
                                vbuf.in1Exhausted = false;
                                if (opcode != 5u) {
                                    vbuf.in1BitOffset = (ctxCurBuf == 1u && ctxReadBit < in1Bytes * 8u) ? ctxReadBit : 0u;
                                }
                            }
                        } else {
                            in1Done = true;
                        }
                    }
                }

                in0Done = in0Done || vbuf.in0Exhausted || (in0Virt == nullptr);
                in1Done = in1Done || vbuf.in1Exhausted || (in1Virt == nullptr);

                if ((!in0Done || !in1Done) && vbuf.decoder.IsInitialized()) {
                    std::vector<int16_t>& pcm = vbuf.decodeScratch;
                    const uint32_t frameBytes = static_cast<uint32_t>(sizeof(int16_t) * (std::max)(1u, channels));

                    while ((vbuf.pendingPcm.size() - vbuf.pendingOffset) < targetPendingBytes && (!in0Done || !in1Done)) {
                        uint32_t curSlot = vbuf.activeInputSlot;
                        if (curSlot == 0u) {
                            if (in0Done) {
                                if (!in1Done) {
                                    curSlot = 1u;
                                    vbuf.activeInputSlot = 1u;
                                } else {
                                    break;
                                }
                            }
                        } else {
                            if (in1Done) {
                                if (!in0Done) {
                                    curSlot = 0u;
                                    vbuf.activeInputSlot = 0u;
                                } else {
                                    break;
                                }
                            }
                        }

                        const uint8_t* const slotPtr = (curSlot == 0u) ? in0Virt : in1Virt;
                        const size_t slotBytes = (curSlot == 0u) ? static_cast<size_t>(in0Bytes) : static_cast<size_t>(in1Bytes);
                        if (!slotPtr || slotBytes < 2048u) {
                            if (curSlot == 0u) {
                                in0Done = true;
                                vbuf.in0Exhausted = true;
                            } else {
                                in1Done = true;
                                vbuf.in1Exhausted = true;
                            }
                            continue;
                        }

                        const size_t haveBytes = vbuf.pendingPcm.size() - vbuf.pendingOffset;
                        const size_t needBytes = (targetPendingBytes > haveBytes) ? (targetPendingBytes - haveBytes) : 0u;
                        const uint32_t needFrames = static_cast<uint32_t>((needBytes + frameBytes - 1u) / frameBytes);

                        audio::Xma2HardwareDecodeCursor cursor{};
                        cursor.bitOffset        = (curSlot == 0u) ? vbuf.in0BitOffset : vbuf.in1BitOffset;
                        cursor.subframeSkip     = vbuf.subframeSkip;
                        cursor.loopCount        = vbuf.loopCount;
                        cursor.loopStartBit     = loopStartBit;
                        cursor.loopEndBit       = loopEndBit;
                        cursor.loopSubframeSkip = loopSfSkip;
                        cursor.loopSubframeEnd  = loopSfEnd;

                        audio::DecodeResult dr{};
                        const audio::AudioStatus decSt = vbuf.decoder.DecodeHardwareBuffer(
                            slotPtr, slotBytes, cursor, (std::max)(1u, needFrames), pcm, &dr);
                        vbuf.decodedOnce = true;
                        vbuf.subframeSkip = cursor.subframeSkip;
                        vbuf.loopCount = cursor.loopCount;
                        stateDirty = true;

                        if (curSlot == 0u) {
                            vbuf.in0BitOffset = cursor.bitOffset;
                            vbuf.in0ConsumedPackets = cursor.bitOffset / 16384u;
                            if (cursor.reachedEnd || !audio::Succeeded(decSt)) {
                                clearIn0Valid = true;
                                vbuf.in0ConsumedPackets = 0u;
                                vbuf.in0BitOffset = 0u;
                                vbuf.in0Exhausted = true;
                                in0Done = true;
                                vbuf.activeInputSlot = 1u;
                            }
                        } else {
                            vbuf.in1BitOffset = cursor.bitOffset;
                            vbuf.in1ConsumedPackets = cursor.bitOffset / 16384u;
                            if (cursor.reachedEnd || !audio::Succeeded(decSt)) {
                                clearIn1Valid = true;
                                vbuf.in1ConsumedPackets = 0u;
                                vbuf.in1BitOffset = 0u;
                                vbuf.in1Exhausted = true;
                                in1Done = true;
                                vbuf.activeInputSlot = 0u;
                            }
                        }

                        if (audio::Succeeded(decSt) && !pcm.empty()) {
                            if (!anyNonZero) {
                                for (int16_t s : pcm) {
                                    if (s != 0) {
                                        anyNonZero = true;
                                        break;
                                    }
                                }
                            }
                            const size_t rawBytes = pcm.size() * sizeof(int16_t);
                            const size_t prevSize = vbuf.pendingPcm.size();
                            vbuf.pendingPcm.resize(prevSize + rawBytes);
                            std::memcpy(vbuf.pendingPcm.data() + prevSize, pcm.data(), rawBytes);
                            decodedFramesTotal += static_cast<uint64_t>(pcm.size() / channels);
                            if (tapEnabled) {
                                vbuf.tapScratch.insert(vbuf.tapScratch.end(), pcm.begin(), pcm.end());
                            }
                        } else if (!cursor.reachedEnd) {
                            // Avoid spinning if decoder made no progress on malformed input.
                            break;
                        }
                    }

                    if (decodedFramesTotal > 0u && ovVirt) {
                        uint8_t ovBuf[512]{};
                        if (vbuf.decoder.SaveOverlapBuffer512(ovBuf)) {
                            (void)SafeCopyBytes(ovVirt, ovBuf, sizeof(ovBuf));
                        }
                    }
                }

                const bool moreInputAvailable = (!in0Done || !in1Done);
                if (vbuf.pendingOffset < vbuf.pendingPcm.size()) {
                    const size_t remBytes = vbuf.pendingPcm.size() - vbuf.pendingOffset;
                    uint32_t availBlocks = static_cast<uint32_t>(remBytes / 256u);
                    if (!moreInputAvailable && (remBytes % 256u) != 0u && freeBlocks > availBlocks) {
                        const size_t padBytes = 256u - (remBytes % 256u);
                        vbuf.pendingPcm.resize(vbuf.pendingPcm.size() + padBytes, 0u);
                        ++availBlocks;
                    }
                    const uint32_t blocksToWrite = (std::min)(freeBlocks, availBlocks);
                    if (blocksToWrite > 0u) {
                        const uint32_t toWrite = blocksToWrite * 256u;
                        const uint32_t writeOff = writeBlock * 256u;
                        const uint32_t firstChunk = (std::min)(toWrite, ringSize - writeOff);
                        const uint32_t secondChunk = toWrite - firstChunk;
                        if (SafeCopyBytes(outVirt + writeOff, vbuf.pendingPcm.data() + vbuf.pendingOffset, firstChunk) &&
                            (secondChunk == 0u ||
                             SafeCopyBytes(outVirt, vbuf.pendingPcm.data() + vbuf.pendingOffset + firstChunk, secondChunk))) {
                            writeBlock = (writeBlock + blocksToWrite) % outBufBlocks;
                            vbuf.pendingOffset += toWrite;
                            outBufValid = (writeBlock != readBlock);
                            stateDirty = true;
                            logDecoded = true;
                            logWrote = toWrite;
                            logRemBytes = vbuf.pendingPcm.size() - vbuf.pendingOffset;
                            logSampleRate = vbuf.sampleRate;
                            logChannels = vbuf.channels;
                        }
                    }
                }

                if (clearIn0Valid || clearIn1Valid) {
                    stateDirty = true;
                }

                if (stateDirty) {
                    const uint32_t activeBitOff = (vbuf.activeInputSlot == 0u) ? vbuf.in0BitOffset : vbuf.in1BitOffset;
                    (void)PatchScarlettHwContextWords(
                        rawWords, vbuf.loopCount, writeBlock, clearIn0Valid, clearIn1Valid,
                        vbuf.subframeSkip, outBufValid, activeBitOff, vbuf.activeInputSlot, readBlock);
                }
            }
        }

        std::vector<int16_t> tapOut;
        if (tapEnabled && !vbuf.tapScratch.empty()) {
            tapOut.swap(vbuf.tapScratch);
        }
        voiceLock.unlock();

        if (outValidRange && decodedFramesTotal > 0u) {
            if (!tapOut.empty()) {
                AudioHostController::Instance().TapDecodedInt16IfEnabled(
                    voiceIdx, tapOut.data(), static_cast<uint32_t>(tapOut.size() / channels), sampleRate, channels);
            }
            AudioHostController::Instance().ReportAcpHalActivity(
                decodedFramesTotal,
                anyNonZero ? decodedFramesTotal : 0u,
                activeScarlettVoiceCount_.load(std::memory_order_relaxed));
        }
        emitCtxTraceUnlocked();
        if (logDecoded) {
            PC_COMPAT_AUDIO_TRACE(
                "AcpHal.dll", "ScarlettXmaHwDecoded",
                "op=0x%X voice=%u sr=%u ch=%u wrote=%uB wBlk=%u rBlk=%u outV=%d remBytes=%zu",
                opcode, voiceIdx, logSampleRate, logChannels, logWrote,
                writeBlock, readBlock, outBufValid ? 1 : 0, logRemBytes);
        }
        return false;
    }

    if (!snapshot.aXmaContexts || voiceIdx >= snapshot.numXmaContexts) {
        return false;
    }

    SHAPE_XMA_CONTEXT* const ctxPtr = &snapshot.aXmaContexts[voiceIdx];
    SHAPE_XMA_CONTEXT ctx{};
    if (!SafeCopyBytes(&ctx, ctxPtr, sizeof(ctx))) {
        return false;
    }

    const bool wantSynthTrace = (ctx.apuInputBuffer0 != 0u || ctx.apuOutputBuffer != 0u || ctx.validFlags != 0u || opcode == 5u);
    const SHAPE_XMA_CONTEXT initialCtx = ctx;
    auto emitSynthTraceUnlocked = [&]() noexcept {
        if (wantSynthTrace) {
            PC_COMPAT_AUDIO_TRACE(
                "AcpHal.dll", "ScarlettXmaContext",
                "op=0x%X voice=%u in0=0x%08X/%u in1=0x%08X/%u out=0x%08X/%u r0=%u r1=%u wOff=%u rOff=%u flags=0x%X srCh=0x%08X err=0x%X",
                opcode, voiceIdx,
                initialCtx.apuInputBuffer0, initialCtx.inputBuffer0Bytes,
                initialCtx.apuInputBuffer1, initialCtx.inputBuffer1Bytes,
                initialCtx.apuOutputBuffer, initialCtx.outputBufferBytes,
                initialCtx.inputBuffer0ReadOffsetBits, initialCtx.inputBuffer1ReadOffsetBits,
                initialCtx.outputBufferWriteOffsetBytes, initialCtx.outputBufferReadOffsetBytes,
                initialCtx.validFlags, initialCtx.sampleRateAndChannels, initialCtx.errorStatus);
        }
    };

    if (ctx.apuOutputBuffer == APU_INVALID_ADDRESS || ctx.outputBufferBytes == 0u) {
        voiceLock.unlock();
        emitSynthTraceUnlocked();
        return false;
    }

    uint64_t synthDecodedFrames = 0u;
    bool synthAnyNonZero = false;
    bool logSynthDecoded = false;
    UINT32 logSynthWrote = 0u;
    UINT32 logSynthWriteOff = 0u;
    UINT32 logSynthReadOff = 0u;
    size_t logSynthRemBytes = 0u;
    UINT32 logSynthSr = 32000u;
    UINT32 logSynthCh = 1u;

    {
        ApuHeapManager::PinnedRanges pinned(ApuHeapManager::Instance());
        const AllocRecord* const outRec = pinned.Find(ctx.apuOutputBuffer, ctx.outputBufferBytes);
        if (outRec && !outRec->shapeContext) {
            auto* const outVirt = reinterpret_cast<uint8_t*>(
                outRec->virtStart + (ctx.apuOutputBuffer - outRec->apuStart));
            if (IsWritableBuffer(outVirt, ctx.outputBufferBytes)) {
                if (opcode == 0x12u && consumedBytes > 0u) {
                    const UINT32 newReadOff = (ctx.outputBufferReadOffsetBytes + consumedBytes) % ctx.outputBufferBytes;
                    ctx.outputBufferReadOffsetBytes = newReadOff;
                    (void)SafeCopyBytes(&ctxPtr->outputBufferReadOffsetBytes, &newReadOff, sizeof(newReadOff));
                }

                UINT32 channels = (ctx.sampleRateAndChannels >> 24u) & 0x0Fu;
                if (channels == 0u || channels > 2u) {
                    channels = 1u;
                }
                UINT32 sampleRate = ctx.sampleRateAndChannels & 0x00FFFFFFu;
                if (sampleRate < 8000u || sampleRate > 192000u) {
                    sampleRate = 32000u;
                }
                if (vbuf.pendingPcm.capacity() < 16384u) {
                    vbuf.pendingPcm.reserve(16384u);
                }
                if (vbuf.decodeScratch.capacity() < 4096u) {
                    vbuf.decodeScratch.reserve(4096u);
                }
                if (opcode == 5u) {
                    vbuf.pendingPcm.clear();
                    vbuf.pendingOffset = 0u;
                    vbuf.lastIn0Addr = APU_INVALID_ADDRESS;
                    vbuf.lastIn0Bytes = 0u;
                    vbuf.in0ConsumedPackets = 0u;
                    vbuf.lastIn1Addr = APU_INVALID_ADDRESS;
                    vbuf.lastIn1Bytes = 0u;
                    vbuf.in1ConsumedPackets = 0u;
                    vbuf.lastIn0Header.fill(0u);
                    vbuf.lastIn1Header.fill(0u);
                    vbuf.decodedOnce = false;
                    if (vbuf.decoder.IsInitialized() && vbuf.sampleRate == sampleRate && vbuf.channels == channels) {
                        (void)vbuf.decoder.Reset();
                    } else {
                        (void)vbuf.decoder.Initialize(sampleRate, channels);
                    }
                    vbuf.channels = channels;
                    vbuf.sampleRate = sampleRate;
                    vbuf.activeInputSlot = 0u;
                } else if (!vbuf.decoder.IsInitialized() || vbuf.sampleRate != sampleRate || vbuf.channels != channels) {
                    (void)vbuf.decoder.Initialize(sampleRate, channels);
                    vbuf.channels = channels;
                    vbuf.sampleRate = sampleRate;
                }

                if (vbuf.pendingOffset >= vbuf.pendingPcm.size()) {
                    vbuf.pendingPcm.clear();
                    vbuf.pendingOffset = 0u;
                } else if (vbuf.pendingOffset >= 4096u) {
                    const size_t rem = vbuf.pendingPcm.size() - vbuf.pendingOffset;
                    std::memmove(vbuf.pendingPcm.data(), vbuf.pendingPcm.data() + vbuf.pendingOffset, rem);
                    vbuf.pendingPcm.resize(rem);
                    vbuf.pendingOffset = 0u;
                }

                const UINT32 ringSize = ctx.outputBufferBytes;
                const UINT32 frameBytes = static_cast<UINT32>(sizeof(int16_t) * (std::max)(1u, vbuf.channels));
                const UINT32 readOff = ctx.outputBufferReadOffsetBytes % ringSize;
                UINT32 writeOff = ctx.outputBufferWriteOffsetBytes % ringSize;
                const UINT32 occupied = (writeOff >= readOff) ? (writeOff - readOff) : (ringSize - readOff + writeOff);
                const UINT32 guardBytes = (ringSize > 256u) ? 256u : ((ringSize > frameBytes) ? frameBytes : 0u);
                const UINT32 maxOccupied = (ringSize > guardBytes) ? (ringSize - guardBytes) : ringSize;
                const UINT32 freeSpace = (maxOccupied > occupied) ? (maxOccupied - occupied) : 0u;

                const bool useBuf0 = (ctx.apuInputBuffer0 != APU_INVALID_ADDRESS && ctx.inputBuffer0Bytes >= 2048u) &&
                                     ((ctx.validFlags == 0u) || ((ctx.validFlags & 1u) != 0u));
                const bool useBuf1 = (ctx.apuInputBuffer1 != APU_INVALID_ADDRESS && ctx.inputBuffer1Bytes >= 2048u) &&
                                     ((ctx.validFlags & 2u) != 0u);

                auto resolveSyntheticSlot = [&](APU_ADDRESS addr, UINT32 totalBytes) -> const uint8_t* {
                    const AllocRecord* const inRec = pinned.Find(addr, totalBytes);
                    if (!inRec || inRec->shapeContext) {
                        return nullptr;
                    }
                    const auto* const inVirt = reinterpret_cast<const uint8_t*>(inRec->virtStart + (addr - inRec->apuStart));
                    return IsReadableBuffer(inVirt, totalBytes) ? inVirt : nullptr;
                };

                const uint8_t* const in0Virt = useBuf0 ? resolveSyntheticSlot(ctx.apuInputBuffer0, ctx.inputBuffer0Bytes) : nullptr;
                const uint8_t* const in1Virt = useBuf1 ? resolveSyntheticSlot(ctx.apuInputBuffer1, ctx.inputBuffer1Bytes) : nullptr;
                const UINT32 in0Packets = ctx.inputBuffer0Bytes / 2048u;
                const UINT32 in1Packets = ctx.inputBuffer1Bytes / 2048u;

                if (in0Virt) {
                    const UINT32 startPkt = (std::min)(in0Packets, (ctx.inputBuffer0ReadOffsetBits / 8u) / 2048u);
                    std::array<uint8_t, 16> hdr0{};
                    if (startPkt < in0Packets && SafeCopyBytes(hdr0.data(), in0Virt + static_cast<size_t>(startPkt) * 2048u, hdr0.size())) {
                        if (!vbuf.decodedOnce || vbuf.lastIn0Addr != ctx.apuInputBuffer0 ||
                            vbuf.lastIn0Bytes != ctx.inputBuffer0Bytes || vbuf.lastIn0Header != hdr0) {
                            vbuf.lastIn0Addr = ctx.apuInputBuffer0;
                            vbuf.lastIn0Bytes = ctx.inputBuffer0Bytes;
                            vbuf.lastIn0Header = hdr0;
                            vbuf.in0ConsumedPackets = startPkt;
                        }
                    }
                }
                if (in1Virt) {
                    const UINT32 startPkt = (std::min)(in1Packets, (ctx.inputBuffer1ReadOffsetBits / 8u) / 2048u);
                    std::array<uint8_t, 16> hdr1{};
                    if (startPkt < in1Packets && SafeCopyBytes(hdr1.data(), in1Virt + static_cast<size_t>(startPkt) * 2048u, hdr1.size())) {
                        if (!vbuf.decodedOnce || vbuf.lastIn1Addr != ctx.apuInputBuffer1 ||
                            vbuf.lastIn1Bytes != ctx.inputBuffer1Bytes || vbuf.lastIn1Header != hdr1) {
                            vbuf.lastIn1Addr = ctx.apuInputBuffer1;
                            vbuf.lastIn1Bytes = ctx.inputBuffer1Bytes;
                            vbuf.lastIn1Header = hdr1;
                            vbuf.in1ConsumedPackets = startPkt;
                        }
                    }
                }

                bool in0Done = (in0Virt == nullptr) || (vbuf.in0ConsumedPackets >= in0Packets);
                bool in1Done = (in1Virt == nullptr) || (vbuf.in1ConsumedPackets >= in1Packets);

                if ((!in0Done || !in1Done) && vbuf.decoder.IsInitialized()) {
                    std::array<uint8_t, 2048> pktBuf{};
                    std::vector<int16_t>& pcm = vbuf.decodeScratch;

                    while ((vbuf.pendingPcm.size() - vbuf.pendingOffset) < static_cast<size_t>(freeSpace) && (!in0Done || !in1Done)) {
                        const uint32_t curSlot = (!in0Done) ? 0u : 1u;
                        const uint8_t* const srcBase = (curSlot == 0u) ? in0Virt : in1Virt;
                        const UINT32 pktIdx = (curSlot == 0u) ? vbuf.in0ConsumedPackets : vbuf.in1ConsumedPackets;
                        if (!srcBase || !SafeCopyBytes(pktBuf.data(), srcBase + static_cast<size_t>(pktIdx) * 2048u, 2048u)) {
                            if (curSlot == 0u) in0Done = true; else in1Done = true;
                            continue;
                        }
                        if (curSlot == 0u) {
                            ++vbuf.in0ConsumedPackets;
                            if (vbuf.in0ConsumedPackets >= in0Packets) in0Done = true;
                        } else {
                            ++vbuf.in1ConsumedPackets;
                            if (vbuf.in1ConsumedPackets >= in1Packets) in1Done = true;
                        }
                        audio::DecodeResult dr{};
                        const audio::AudioStatus decSt = vbuf.decoder.DecodePackets(pktBuf.data(), 1u, pcm, &dr);
                        vbuf.decodedOnce = true;
                        if (audio::Succeeded(decSt) && !pcm.empty()) {
                            if (!synthAnyNonZero) {
                                for (int16_t s : pcm) {
                                    if (s != 0) {
                                        synthAnyNonZero = true;
                                        break;
                                    }
                                }
                            }
                            const size_t rawBytes = pcm.size() * sizeof(int16_t);
                            const size_t prevSize = vbuf.pendingPcm.size();
                            vbuf.pendingPcm.resize(prevSize + rawBytes);
                            std::memcpy(vbuf.pendingPcm.data() + prevSize, pcm.data(), rawBytes);
                            synthDecodedFrames += static_cast<uint64_t>(pcm.size() / channels);
                        }
                    }
                }

                if (vbuf.pendingOffset < vbuf.pendingPcm.size()) {
                    const size_t availPcm = vbuf.pendingPcm.size() - vbuf.pendingOffset;
                    UINT32 toWrite = static_cast<UINT32>((std::min)(static_cast<size_t>(freeSpace), availPcm));
                    toWrite -= (toWrite % frameBytes);

                    if (toWrite > 0u) {
                        const UINT32 firstChunk = (std::min)(toWrite, ringSize - writeOff);
                        const UINT32 secondChunk = toWrite - firstChunk;
                        if (SafeCopyBytes(outVirt + writeOff, vbuf.pendingPcm.data() + vbuf.pendingOffset, firstChunk) &&
                            (secondChunk == 0u ||
                             SafeCopyBytes(outVirt, vbuf.pendingPcm.data() + vbuf.pendingOffset + firstChunk, secondChunk))) {
                            writeOff = (writeOff + toWrite) % ringSize;
                            vbuf.pendingOffset += toWrite;
                            const UINT32 errZero = 0u;
                            std::atomic_thread_fence(std::memory_order_release);
                            (void)SafeCopyBytes(&ctxPtr->outputBufferWriteOffsetBytes, &writeOff, sizeof(writeOff));
                            (void)SafeCopyBytes(&ctxPtr->errorStatus, &errZero, sizeof(errZero));
                            logSynthDecoded = true;
                            logSynthWrote = toWrite;
                            logSynthWriteOff = writeOff;
                            logSynthReadOff = readOff;
                            logSynthRemBytes = vbuf.pendingPcm.size() - vbuf.pendingOffset;
                            logSynthSr = vbuf.sampleRate;
                            logSynthCh = vbuf.channels;
                        }
                    }
                }
            }
        }
    }

    voiceLock.unlock();
    if (synthDecodedFrames > 0u) {
        AudioHostController::Instance().ReportAcpHalActivity(
            synthDecodedFrames,
            synthAnyNonZero ? synthDecodedFrames : 0u,
            activeScarlettVoiceCount_.load(std::memory_order_relaxed));
    }
    emitSynthTraceUnlocked();
    if (logSynthDecoded) {
        PC_COMPAT_AUDIO_TRACE(
            "AcpHal.dll", "ScarlettXmaDecoded",
            "op=0x%X voice=%u sr=%u ch=%u wrote=%u wOff=%u rOff=%u remBytes=%zu",
            opcode, voiceIdx, logSynthSr, logSynthCh, logSynthWrote,
            logSynthWriteOff, logSynthReadOff, logSynthRemBytes);
    }
    return false;
}

HRESULT ShapeContextManager::Process(SHAPE_DMA_CONTEXT& context, audio::AcpShapeBackend& backend,
                                     const ApuHeapManager::PinnedRanges& pinned, UINT32& outputBytes)
{
    if (context.flags != 0u) {
        return E_NOTIMPL;
    }
    audio::ShapeDmaContext& staged = *backend.GetDmaContext(0u);
    staged = {.transferSizeInBytes = context.transferSizeInBytes};
    if (staged.transferSizeInBytes != 0u) {
        const AllocRecord* srcRec = pinned.Find(context.apuSourceAddress, staged.transferSizeInBytes);
        const AllocRecord* dstRec = pinned.Find(context.apuDestAddress, staged.transferSizeInBytes);
        if (!srcRec || srcRec->shapeContext || !dstRec || dstRec->shapeContext) {
            return E_INVALIDARG;
        }
        staged.apuSourceAddress = context.apuSourceAddress;
        staged.apuDestAddress = context.apuDestAddress;
    }
    const HRESULT hr = ShapeResult(backend.ProcessShapeContext(audio::AcpShapeContextType::Dma, 0u,
                                                               &outputBytes));
    context.bytesTransferred = staged.bytesTransferred;
    context.status = staged.status;
    return hr;
}

HRESULT ShapeContextManager::Process(SHAPE_PCM_CONTEXT& context, audio::AcpShapeBackend& backend,
                                     const ApuHeapManager::PinnedRanges& pinned, UINT32& outputBytes)
{
    if (context.sampleFormat > 1u || context.flags != 0u || context.loopCount != 0u) {
        return E_NOTIMPL;
    }
    if (context.channelCount > audio::kMaxMixChannels) {
        return E_INVALIDARG;
    }
    const UINT32 sampleBytes = context.sampleFormat == 0u ? sizeof(int16_t) : sizeof(float);
    const UINT32 frameBytes = sampleBytes * (std::max)(1u, context.channelCount);
    if (context.readOffsetBytes > context.inputBufferBytes || context.readOffsetBytes % frameBytes ||
        context.inputBufferBytes % frameBytes || context.outputBufferBytes % frameBytes ||
        context.outputBufferBytes == 0u) {
        return E_INVALIDARG;
    }
    const uint64_t inputEnd = uint64_t{context.apuInputBuffer} + context.inputBufferBytes;
    const uint64_t outputEnd = uint64_t{context.apuOutputBuffer} + context.outputBufferBytes;
    if (context.apuOutputBuffer < inputEnd && context.apuInputBuffer < outputEnd) {
        return E_INVALIDARG;
    }
    const AllocRecord* inRec = pinned.Find(context.apuInputBuffer, context.inputBufferBytes);
    const AllocRecord* outRec = pinned.Find(context.apuOutputBuffer, context.outputBufferBytes);
    if (!inRec || inRec->shapeContext || !outRec || outRec->shapeContext) {
        return E_INVALIDARG;
    }
    audio::ShapePcmContext& staged = *backend.GetPcmContext(0u);
    staged = {
        .apuInputBuffer = context.apuInputBuffer, .apuOutputBuffer = context.apuOutputBuffer,
        .inputBufferBytes = context.inputBufferBytes, .outputBufferBytes = context.outputBufferBytes,
        .sampleFormat = context.sampleFormat, .channelCount = context.channelCount,
        .readOffsetBytes = context.readOffsetBytes, .writeOffsetBytes = context.writeOffsetBytes
    };
    const HRESULT hr = ShapeResult(backend.ProcessShapeContext(audio::AcpShapeContextType::Pcm, 0u, &outputBytes));
    context.readOffsetBytes = staged.readOffsetBytes;
    context.writeOffsetBytes = staged.writeOffsetBytes;
    context.status = staged.status;
    return hr;
}

HRESULT ShapeContextManager::Process(SHAPE_XMA_CONTEXT& context, audio::AcpShapeBackend& backend,
                                     const ApuHeapManager::PinnedRanges& pinned, UINT32& outputBytes)
{
    if (context.validFlags > 1u || context.inputBuffer0ReadOffsetBits != 0u ||
        context.inputBuffer1ReadOffsetBits != 0u || context.outputBufferReadOffsetBytes != 0u ||
        context.outputBufferWriteOffsetBytes != 0u || context.loopCount != 0u) {
        return E_NOTIMPL;
    }
    const UINT32 channels = (context.sampleRateAndChannels >> 24u) & 0x0fu;
    const UINT32 rate = context.sampleRateAndChannels & 0x00ffffffu;
    if ((context.sampleRateAndChannels >> 28u) != 0u || channels > 2u ||
        (rate != 0u && rate != 32000u && rate != 44100u && rate != 48000u)) {
        return E_NOTIMPL;
    }
    if (context.inputBuffer0Bytes == 0u || context.inputBuffer0Bytes % APU_XMA_BUFFER_ALIGNMENT ||
        context.outputBufferBytes == 0u ||
        context.outputBufferBytes % (sizeof(int16_t) * (std::max)(1u, channels))) {
        return E_INVALIDARG;
    }
    const AllocRecord* inRec = pinned.Find(context.apuInputBuffer0, context.inputBuffer0Bytes);
    const AllocRecord* outRec = pinned.Find(context.apuOutputBuffer, context.outputBufferBytes);
    if (!inRec || inRec->shapeContext || !outRec || outRec->shapeContext) {
        return E_INVALIDARG;
    }
    audio::ShapeXmaContext& staged = *backend.GetXmaContext(0u);
    staged = {
        .apuInputBuffer0 = context.apuInputBuffer0,
        .inputBuffer0Bytes = context.inputBuffer0Bytes, .outputBufferBytes = context.outputBufferBytes,
        .validFlags = context.validFlags, .sampleRateAndChannels = context.sampleRateAndChannels
    };
    staged.apuOutputBuffer = context.apuOutputBuffer;
    const HRESULT hr = ShapeResult(backend.ProcessShapeContext(audio::AcpShapeContextType::Xma, 0u, &outputBytes));
    context.outputBufferWriteOffsetBytes = staged.outputBufferWriteOffsetBytes;
    context.errorStatus = staged.errorStatus;
    return hr;
}

} // namespace pc_compat::acphal_internal
