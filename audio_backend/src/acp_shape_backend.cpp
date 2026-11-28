#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pc_compat_audio/acp_shape_backend.h"
#include "pc_compat_audio/audio_decoders.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace pc_compat::audio {

namespace {

inline bool IsPowerOfTwo(uint32_t v) noexcept {
    return v != 0u && (v & (v - 1u)) == 0u;
}

inline uint64_t AlignUpU64(uint64_t value, uint64_t alignment) noexcept {
    return (value + (alignment - 1u)) & ~(alignment - 1u);
}

inline uint64_t QueryQpcNow() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

inline float DbToLinear(float db) noexcept {
    const float clamped = std::clamp(dsp::Sanitize(db), -48.0f, 24.0f);
    return std::pow(10.0f, clamped / 20.0f);
}

} // namespace

AcpShapeBackend::AcpShapeBackend() = default;

AcpShapeBackend::~AcpShapeBackend() {
    Disconnect();
    ReleaseShapeContexts();

    std::unique_lock<std::shared_mutex> lock(mapMutex_);
    for (auto& kv : ownedAllocs_) {
        if (kv.second.rawBase) {
            VirtualFree(kv.second.rawBase, 0u, MEM_RELEASE);
        }
    }
    ownedAllocs_.clear();
    virtToMap_.clear();
    apuToMap_.clear();
}

void AcpShapeBackend::AttachMixBus(AudioMixBus* mixBus, bool tapAudioToBus) noexcept {
    std::lock_guard<std::mutex> lock(queueMutex_);
    mixBus_ = mixBus;
    tapAudioToBus_ = tapAudioToBus;
}

AudioStatus AcpShapeBackend::CreateHeap(uint32_t cachedSizeBytes, uint32_t nonCachedSizeBytes) {
    if (cachedSizeBytes == 0u && nonCachedSizeBytes == 0u) {
        return AudioStatus::InvalidArg;
    }
    std::unique_lock<std::shared_mutex> lock(mapMutex_);
    cachedHeapBudget_ = cachedSizeBytes;
    nonCachedHeapBudget_ = nonCachedSizeBytes;
    return AudioStatus::Ok;
}

AudioStatus AcpShapeBackend::ApuAlloc(
    void**      outVirtualAddress,
    ApuAddress* outApuAddress,
    uint32_t    sizeInBytes,
    uint32_t    alignmentInBytes,
    uint32_t    flags)
{
    if (!outVirtualAddress || sizeInBytes == 0u) {
        return AudioStatus::InvalidArg;
    }
    *outVirtualAddress = nullptr;
    if (outApuAddress) {
        *outApuAddress = kApuInvalidAddress;
    }

    const uint32_t alignment = (alignmentInBytes == 0u) ? kApuMinAlignment : alignmentInBytes;
    if (!IsPowerOfTwo(alignment) || alignment > (16u * 1024u * 1024u)) {
        return AudioStatus::InvalidArg;
    }

    const bool nonCached = (flags & kApuAllocNonCached) != 0u;
    const size_t extraAlign = (alignment > 65536u) ? static_cast<size_t>(alignment) : 0u;
    const size_t allocBytes = static_cast<size_t>(sizeInBytes) + extraAlign;

    void* rawPtr = VirtualAlloc(nullptr, allocBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!rawPtr) {
        return AudioStatus::OutOfMemory;
    }

    const uintptr_t alignedAddr = static_cast<uintptr_t>(
        AlignUpU64(reinterpret_cast<uintptr_t>(rawPtr), alignment));
    void* alignedPtr = reinterpret_cast<void*>(alignedAddr);

    std::unique_lock<std::shared_mutex> lock(mapMutex_);

    const uint64_t apuAligned = AlignUpU64(nextApuAddr_, std::max<uint32_t>(alignment, kApuMinAlignment));
    const uint64_t apuEnd64 = apuAligned + static_cast<uint64_t>(sizeInBytes);
    if (apuAligned < kApuAddressBaseDefault || apuEnd64 > kApuAddressMaxLimit) {
        VirtualFree(rawPtr, 0u, MEM_RELEASE);
        return AudioStatus::OutOfMemory;
    }

    const ApuAddress apuBase = static_cast<ApuAddress>(apuAligned);
    const ApuAddress apuEnd = static_cast<ApuAddress>(apuEnd64);
    nextApuAddr_ = static_cast<ApuAddress>(AlignUpU64(apuEnd64, kApuCacheLineAlignment));

    MappingEntry entry{};
    entry.virtStart = alignedAddr;
    entry.virtEnd   = alignedAddr + static_cast<uintptr_t>(sizeInBytes);
    entry.apuStart  = apuBase;
    entry.apuEnd    = apuEnd;
    entry.flags     = flags;
    entry.owned     = true;

    virtToMap_[entry.virtStart] = entry;
    apuToMap_[entry.apuStart] = entry;
    ownedAllocs_[alignedPtr] = OwnedAlloc{rawPtr, alignedPtr, apuBase, sizeInBytes, flags};

    if (nonCached) {
        nonCachedHeapUsed_ += sizeInBytes;
    } else {
        cachedHeapUsed_ += sizeInBytes;
    }

    *outVirtualAddress = alignedPtr;
    if (outApuAddress) {
        *outApuAddress = apuBase;
    }
    return AudioStatus::Ok;
}

AudioStatus AcpShapeBackend::ApuFree(void* virtualAddress) {
    if (!virtualAddress) {
        return AudioStatus::InvalidArg;
    }
    void* rawToFree = nullptr;
    {
        std::unique_lock<std::shared_mutex> lock(mapMutex_);
        const auto it = ownedAllocs_.find(virtualAddress);
        if (it == ownedAllocs_.end()) {
            return AudioStatus::NotFound;
        }
        const OwnedAlloc alloc = it->second;
        ownedAllocs_.erase(it);

        virtToMap_.erase(reinterpret_cast<uintptr_t>(alloc.aligned));
        apuToMap_.erase(alloc.apuBase);

        if ((alloc.flags & kApuAllocNonCached) != 0u) {
            nonCachedHeapUsed_ = (nonCachedHeapUsed_ >= alloc.sizeBytes) ? (nonCachedHeapUsed_ - alloc.sizeBytes) : 0u;
        } else {
            cachedHeapUsed_ = (cachedHeapUsed_ >= alloc.sizeBytes) ? (cachedHeapUsed_ - alloc.sizeBytes) : 0u;
        }
        rawToFree = alloc.rawBase;
    }

    if (rawToFree) {
        VirtualFree(rawToFree, 0u, MEM_RELEASE);
    }
    return AudioStatus::Ok;
}

AudioStatus AcpShapeBackend::RegisterExternalMapping(
    void*      virtualBase,
    ApuAddress apuBase,
    uint32_t   sizeInBytes,
    uint32_t   flags)
{
    if (!virtualBase || apuBase == kApuInvalidAddress || sizeInBytes == 0u) {
        return AudioStatus::InvalidArg;
    }
    const uintptr_t vStart = reinterpret_cast<uintptr_t>(virtualBase);
    const uintptr_t vEnd = vStart + static_cast<uintptr_t>(sizeInBytes);
    const uint64_t aEnd64 = static_cast<uint64_t>(apuBase) + static_cast<uint64_t>(sizeInBytes);
    if (vEnd < vStart || aEnd64 > 0xFFFFFFFFULL) {
        return AudioStatus::InvalidArg;
    }

    std::unique_lock<std::shared_mutex> lock(mapMutex_);
    auto checkOverlapVirt = [&]() -> bool {
        auto it = virtToMap_.upper_bound(vStart);
        if (it != virtToMap_.begin()) {
            const auto prev = std::prev(it);
            if (prev->second.virtEnd > vStart) return true;
        }
        if (it != virtToMap_.end() && it->second.virtStart < vEnd) return true;
        return false;
    };
    auto checkOverlapApu = [&]() -> bool {
        auto it = apuToMap_.upper_bound(apuBase);
        if (it != apuToMap_.begin()) {
            const auto prev = std::prev(it);
            if (prev->second.apuEnd > apuBase) return true;
        }
        if (it != apuToMap_.end() && it->second.apuStart < static_cast<ApuAddress>(aEnd64)) return true;
        return false;
    };

    if (checkOverlapVirt() || checkOverlapApu()) {
        return AudioStatus::InvalidArg;
    }

    MappingEntry entry{};
    entry.virtStart = vStart;
    entry.virtEnd   = vEnd;
    entry.apuStart  = apuBase;
    entry.apuEnd    = static_cast<ApuAddress>(aEnd64);
    entry.flags     = flags;
    entry.owned     = false;

    virtToMap_[entry.virtStart] = entry;
    apuToMap_[entry.apuStart] = entry;
    if (entry.apuEnd > nextApuAddr_ && entry.apuEnd < kApuAddressMaxLimit) {
        nextApuAddr_ = static_cast<ApuAddress>(AlignUpU64(entry.apuEnd, kApuCacheLineAlignment));
    }
    return AudioStatus::Ok;
}

AudioStatus AcpShapeBackend::UnregisterExternalMapping(void* virtualBase) {
    if (!virtualBase) {
        return AudioStatus::InvalidArg;
    }
    const uintptr_t vStart = reinterpret_cast<uintptr_t>(virtualBase);
    std::unique_lock<std::shared_mutex> lock(mapMutex_);
    const auto it = virtToMap_.find(vStart);
    if (it == virtToMap_.end() || it->second.owned) {
        return AudioStatus::NotFound;
    }
    const ApuAddress apuStart = it->second.apuStart;
    virtToMap_.erase(it);
    apuToMap_.erase(apuStart);
    return AudioStatus::Ok;
}

ApuAddress AcpShapeBackend::MapVirtualAddress(const void* virtualAddress) const noexcept {
    if (!virtualAddress) {
        return kApuInvalidAddress;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(virtualAddress);
    std::shared_lock<std::shared_mutex> lock(mapMutex_);
    auto it = virtToMap_.upper_bound(addr);
    if (it == virtToMap_.begin()) {
        return kApuInvalidAddress;
    }
    --it;
    if (addr >= it->second.virtStart && addr < it->second.virtEnd) {
        const uintptr_t offset = addr - it->second.virtStart;
        return it->second.apuStart + static_cast<ApuAddress>(offset);
    }
    return kApuInvalidAddress;
}

void* AcpShapeBackend::MapApuAddress(ApuAddress apuAddress) const noexcept {
    if (apuAddress == kApuInvalidAddress) {
        return nullptr;
    }
    std::shared_lock<std::shared_mutex> lock(mapMutex_);
    auto it = apuToMap_.upper_bound(apuAddress);
    if (it == apuToMap_.begin()) {
        return nullptr;
    }
    --it;
    if (apuAddress >= it->second.apuStart && apuAddress < it->second.apuEnd) {
        const uint32_t offset = apuAddress - it->second.apuStart;
        return reinterpret_cast<void*>(it->second.virtStart + static_cast<uintptr_t>(offset));
    }
    return nullptr;
}

bool AcpShapeBackend::IsVirtualAddressValid(const void* virtualAddress) const noexcept {
    return MapVirtualAddress(virtualAddress) != kApuInvalidAddress;
}

bool AcpShapeBackend::ResolveApuRange(ApuAddress apuAddress, uint32_t sizeInBytes, void** outVirtualAddress) const noexcept {
    if (outVirtualAddress) {
        *outVirtualAddress = nullptr;
    }
    if (apuAddress == kApuInvalidAddress || sizeInBytes == 0u) {
        return false;
    }
    const uint64_t reqEnd = static_cast<uint64_t>(apuAddress) + static_cast<uint64_t>(sizeInBytes);
    std::shared_lock<std::shared_mutex> lock(mapMutex_);
    auto it = apuToMap_.upper_bound(apuAddress);
    if (it == apuToMap_.begin()) {
        return false;
    }
    --it;
    if (apuAddress >= it->second.apuStart && reqEnd <= static_cast<uint64_t>(it->second.apuEnd)) {
        const uint32_t offset = apuAddress - it->second.apuStart;
        if (outVirtualAddress) {
            *outVirtualAddress = reinterpret_cast<void*>(it->second.virtStart + static_cast<uintptr_t>(offset));
        }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// SHAPE Context Pool
// ---------------------------------------------------------------------------

AudioStatus AcpShapeBackend::AllocateShapeContexts(const ShapeContextCounts& counts) {
    if (counts.numSrcContexts  > kAcpMaxShapeContextsType ||
        counts.numEqContexts   > kAcpMaxShapeContextsType ||
        counts.numFiltContexts > kAcpMaxShapeContextsType ||
        counts.numDmaContexts  > kAcpMaxShapeContextsType ||
        counts.numPcmContexts  > kAcpMaxShapeContextsType ||
        counts.numXmaContexts  > kAcpMaxShapeContextsType) {
        return AudioStatus::InvalidArg;
    }

    ReleaseShapeContexts();

    auto allocPool = [this](uint32_t count, size_t elemSize, void** outPtr) -> AudioStatus {
        *outPtr = nullptr;
        if (count == 0u) {
            return AudioStatus::Ok;
        }
        ApuAddress apu = kApuInvalidAddress;
        const AudioStatus st = ApuAlloc(
            outPtr, &apu, static_cast<uint32_t>(count * elemSize), kApuCacheLineAlignment, kApuAllocNonCached);
        if (Succeeded(st) && *outPtr) {
            std::memset(*outPtr, 0, count * elemSize);
        }
        return st;
    };

    void* pSrc = nullptr;
    void* pEq = nullptr;
    void* pFilt = nullptr;
    void* pDma = nullptr;
    void* pPcm = nullptr;
    void* pXma = nullptr;

    AudioStatus st = allocPool(counts.numSrcContexts, sizeof(ShapeSrcContext), &pSrc);
    if (Succeeded(st)) st = allocPool(counts.numEqContexts, sizeof(ShapeEqContext), &pEq);
    if (Succeeded(st)) st = allocPool(counts.numFiltContexts, sizeof(ShapeFiltContext), &pFilt);
    if (Succeeded(st)) st = allocPool(counts.numDmaContexts, sizeof(ShapeDmaContext), &pDma);
    if (Succeeded(st)) st = allocPool(counts.numPcmContexts, sizeof(ShapePcmContext), &pPcm);
    if (Succeeded(st)) st = allocPool(counts.numXmaContexts, sizeof(ShapeXmaContext), &pXma);

    if (!Succeeded(st)) {
        if (pSrc)  ApuFree(pSrc);
        if (pEq)   ApuFree(pEq);
        if (pFilt) ApuFree(pFilt);
        if (pDma)  ApuFree(pDma);
        if (pPcm)  ApuFree(pPcm);
        if (pXma)  ApuFree(pXma);
        return st;
    }

    std::lock_guard<std::mutex> lock(shapeMutex_);
    shapeCounts_  = counts;
    srcContexts_  = static_cast<ShapeSrcContext*>(pSrc);
    eqContexts_   = static_cast<ShapeEqContext*>(pEq);
    filtContexts_ = static_cast<ShapeFiltContext*>(pFilt);
    dmaContexts_  = static_cast<ShapeDmaContext*>(pDma);
    pcmContexts_  = static_cast<ShapePcmContext*>(pPcm);
    xmaContexts_  = static_cast<ShapeXmaContext*>(pXma);
    return AudioStatus::Ok;
}

void AcpShapeBackend::ReleaseShapeContexts() {
    void* pSrc = nullptr;
    void* pEq = nullptr;
    void* pFilt = nullptr;
    void* pDma = nullptr;
    void* pPcm = nullptr;
    void* pXma = nullptr;

    {
        std::lock_guard<std::mutex> lock(shapeMutex_);
        pSrc  = srcContexts_;  srcContexts_  = nullptr;
        pEq   = eqContexts_;   eqContexts_   = nullptr;
        pFilt = filtContexts_; filtContexts_ = nullptr;
        pDma  = dmaContexts_;  dmaContexts_  = nullptr;
        pPcm  = pcmContexts_;  pcmContexts_  = nullptr;
        pXma  = xmaContexts_;  xmaContexts_  = nullptr;
        shapeCounts_ = {};
    }

    if (pSrc)  ApuFree(pSrc);
    if (pEq)   ApuFree(pEq);
    if (pFilt) ApuFree(pFilt);
    if (pDma)  ApuFree(pDma);
    if (pPcm)  ApuFree(pPcm);
    if (pXma)  ApuFree(pXma);
}

ShapeContextCounts AcpShapeBackend::GetShapeContextCounts() const noexcept {
    std::lock_guard<std::mutex> lock(shapeMutex_);
    return shapeCounts_;
}

ShapeSrcContext* AcpShapeBackend::GetSrcContext(uint32_t index) noexcept {
    std::lock_guard<std::mutex> lock(shapeMutex_);
    return (srcContexts_ && index < shapeCounts_.numSrcContexts) ? &srcContexts_[index] : nullptr;
}

ShapeEqContext* AcpShapeBackend::GetEqContext(uint32_t index) noexcept {
    std::lock_guard<std::mutex> lock(shapeMutex_);
    return (eqContexts_ && index < shapeCounts_.numEqContexts) ? &eqContexts_[index] : nullptr;
}

ShapeFiltContext* AcpShapeBackend::GetFiltContext(uint32_t index) noexcept {
    std::lock_guard<std::mutex> lock(shapeMutex_);
    return (filtContexts_ && index < shapeCounts_.numFiltContexts) ? &filtContexts_[index] : nullptr;
}

ShapeDmaContext* AcpShapeBackend::GetDmaContext(uint32_t index) noexcept {
    std::lock_guard<std::mutex> lock(shapeMutex_);
    return (dmaContexts_ && index < shapeCounts_.numDmaContexts) ? &dmaContexts_[index] : nullptr;
}

ShapePcmContext* AcpShapeBackend::GetPcmContext(uint32_t index) noexcept {
    std::lock_guard<std::mutex> lock(shapeMutex_);
    return (pcmContexts_ && index < shapeCounts_.numPcmContexts) ? &pcmContexts_[index] : nullptr;
}

ShapeXmaContext* AcpShapeBackend::GetXmaContext(uint32_t index) noexcept {
    std::lock_guard<std::mutex> lock(shapeMutex_);
    return (xmaContexts_ && index < shapeCounts_.numXmaContexts) ? &xmaContexts_[index] : nullptr;
}

ApuAddress AcpShapeBackend::GetShapeContextApuAddress(AcpShapeContextType type, uint32_t index) const noexcept {
    const void* ptr = nullptr;
    {
        std::lock_guard<std::mutex> lock(shapeMutex_);
        switch (type) {
            case AcpShapeContextType::Src:
                if (srcContexts_ && index < shapeCounts_.numSrcContexts) ptr = &srcContexts_[index];
                break;
            case AcpShapeContextType::Eq:
                if (eqContexts_ && index < shapeCounts_.numEqContexts) ptr = &eqContexts_[index];
                break;
            case AcpShapeContextType::Filt:
                if (filtContexts_ && index < shapeCounts_.numFiltContexts) ptr = &filtContexts_[index];
                break;
            case AcpShapeContextType::Dma:
                if (dmaContexts_ && index < shapeCounts_.numDmaContexts) ptr = &dmaContexts_[index];
                break;
            case AcpShapeContextType::Pcm:
                if (pcmContexts_ && index < shapeCounts_.numPcmContexts) ptr = &pcmContexts_[index];
                break;
            case AcpShapeContextType::Xma:
                if (xmaContexts_ && index < shapeCounts_.numXmaContexts) ptr = &xmaContexts_[index];
                break;
            default:
                break;
        }
    }
    return MapVirtualAddress(ptr);
}

void AcpShapeBackend::FeedVoiceToBus(
    uint32_t     voiceKey,
    const float* samples,
    uint32_t     frameCount,
    uint32_t     sampleRate,
    uint32_t     channels)
{
    if (!samples || frameCount == 0u || channels == 0u) {
        return;
    }
    AudioMixBus* bus = nullptr;
    PcmStreamHandle streamHandle = kInvalidPcmStreamHandle;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (!mixBus_ || !tapAudioToBus_) {
            return;
        }
        bus = mixBus_;
        auto& track = scarlettVoices_[voiceKey];
        if (track.busStream == kInvalidPcmStreamHandle) {
            VoiceParams vp{};
            vp.bus = MixBusId::Sfx;
            track.busStream = bus->CreatePcmStream(sampleRate ? sampleRate : kDefaultSampleRate, channels, 48000u, vp);
        }
        streamHandle = track.busStream;
    }
    if (bus && streamHandle != kInvalidPcmStreamHandle) {
        bus->PushPcmStreamFloat(streamHandle, samples, frameCount);
    }
}

AudioStatus AcpShapeBackend::ProcessShapeContext(
    AcpShapeContextType type,
    uint32_t            index,
    uint32_t*           outBytesProcessed)
{
    if (outBytesProcessed) {
        *outBytesProcessed = 0u;
    }

    switch (type) {
        case AcpShapeContextType::Dma: {
            ShapeDmaContext* ctx = GetDmaContext(index);
            if (!ctx) return AudioStatus::NotFound;
            if (ctx->transferSizeInBytes == 0u) {
                ctx->bytesTransferred = 0u;
                ctx->status = 0u;
                return AudioStatus::Ok;
            }
            void* src = nullptr;
            void* dst = nullptr;
            if (!ResolveApuRange(ctx->apuSourceAddress, ctx->transferSizeInBytes, &src) ||
                !ResolveApuRange(ctx->apuDestAddress, ctx->transferSizeInBytes, &dst)) {
                ctx->status = 1u;
                return AudioStatus::InvalidArg;
            }
            std::memmove(dst, src, ctx->transferSizeInBytes);
            ctx->bytesTransferred = ctx->transferSizeInBytes;
            ctx->status = 0u;
            dmaBytesTransferred_.fetch_add(ctx->transferSizeInBytes, std::memory_order_relaxed);
            if (outBytesProcessed) *outBytesProcessed = ctx->transferSizeInBytes;
            return AudioStatus::Ok;
        }

        case AcpShapeContextType::Pcm: {
            ShapePcmContext* ctx = GetPcmContext(index);
            if (!ctx) return AudioStatus::NotFound;
            const uint32_t channels = std::clamp(ctx->channelCount ? ctx->channelCount : 1u, 1u, kMaxMixChannels);
            void* inPtr = nullptr;
            if (!ResolveApuRange(ctx->apuInputBuffer, ctx->inputBufferBytes, &inPtr)) {
                ctx->status = 1u;
                return AudioStatus::InvalidArg;
            }
            const uint32_t startOff = std::min(ctx->readOffsetBytes, ctx->inputBufferBytes);
            const uint32_t availBytes = ctx->inputBufferBytes - startOff;
            if (availBytes == 0u) {
                ctx->status = 0u;
                return AudioStatus::Ok;
            }

            const uint8_t* srcBytes = static_cast<const uint8_t*>(inPtr) + startOff;
            std::vector<float> floatBuf;
            const CodecId fmtCodec = (ctx->sampleFormat == 1u) ? CodecId::PcmFloat32 : CodecId::Pcm16;
            DecodeResult dr{};
            const AudioStatus dst = DecodeUnifiedToFloat(
                fmtCodec, srcBytes, availBytes, kDefaultSampleRate, channels, 0u, floatBuf, &dr);
            if (!Succeeded(dst)) {
                ctx->status = 2u;
                return dst;
            }

            uint32_t bytesCopied = availBytes;
            if (ctx->apuOutputBuffer != kApuInvalidAddress && ctx->outputBufferBytes > 0u) {
                void* outPtr = nullptr;
                if (!ResolveApuRange(ctx->apuOutputBuffer, ctx->outputBufferBytes, &outPtr)) {
                    ctx->status = 1u;
                    return AudioStatus::InvalidArg;
                }
                bytesCopied = std::min(availBytes, ctx->outputBufferBytes);
                std::memcpy(outPtr, srcBytes, bytesCopied);
                ctx->writeOffsetBytes = bytesCopied;
            }

            ctx->readOffsetBytes = startOff + bytesCopied;
            ctx->status = 0u;
            pcmFramesProcessed_.fetch_add(dr.framesDecoded, std::memory_order_relaxed);
            FeedVoiceToBus(0x10000u + index, floatBuf.data(), dr.framesDecoded, kDefaultSampleRate, channels);
            if (outBytesProcessed) *outBytesProcessed = bytesCopied;
            return AudioStatus::Ok;
        }

        case AcpShapeContextType::Xma: {
            ShapeXmaContext* ctx = GetXmaContext(index);
            if (!ctx) return AudioStatus::NotFound;

            std::vector<uint8_t> combinedInput;
            const bool useBuf0 = (ctx->apuInputBuffer0 != kApuInvalidAddress && ctx->inputBuffer0Bytes > 0u) &&
                                 ((ctx->validFlags == 0u) || ((ctx->validFlags & 1u) != 0u));
            const bool useBuf1 = (ctx->apuInputBuffer1 != kApuInvalidAddress && ctx->inputBuffer1Bytes > 0u) &&
                                 ((ctx->validFlags & 2u) != 0u);

            if (useBuf0) {
                void* p0 = nullptr;
                if (!ResolveApuRange(ctx->apuInputBuffer0, ctx->inputBuffer0Bytes, &p0)) {
                    ctx->errorStatus = 1u;
                    return AudioStatus::InvalidArg;
                }
                const auto* b0 = static_cast<const uint8_t*>(p0);
                combinedInput.insert(combinedInput.end(), b0, b0 + ctx->inputBuffer0Bytes);
            }
            if (useBuf1) {
                void* p1 = nullptr;
                if (!ResolveApuRange(ctx->apuInputBuffer1, ctx->inputBuffer1Bytes, &p1)) {
                    ctx->errorStatus = 1u;
                    return AudioStatus::InvalidArg;
                }
                const auto* b1 = static_cast<const uint8_t*>(p1);
                combinedInput.insert(combinedInput.end(), b1, b1 + ctx->inputBuffer1Bytes);
            }
            if (combinedInput.empty()) {
                ctx->errorStatus = 2u;
                return AudioStatus::MalformedData;
            }

            const uint32_t sampleRate = (ctx->sampleRateAndChannels & 0x00FFFFFFu)
                ? (ctx->sampleRateAndChannels & 0x00FFFFFFu)
                : 32000u;
            const uint32_t channels = ((ctx->sampleRateAndChannels >> 24u) & 0x0Fu)
                ? std::clamp((ctx->sampleRateAndChannels >> 24u) & 0x0Fu, 1u, 2u)
                : 1u;

            std::vector<int16_t> pcm;
            DecodeResult dr{};
            const AudioStatus decSt = DecodeXma2ToInt16(
                combinedInput.data(), combinedInput.size(), sampleRate, channels, 0u, pcm, &dr);
            if (!Succeeded(decSt)) {
                ctx->errorStatus = 3u;
                return decSt;
            }

            uint32_t bytesWritten = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
            if (ctx->apuOutputBuffer != kApuInvalidAddress && ctx->outputBufferBytes > 0u) {
                void* outPtr = nullptr;
                if (!ResolveApuRange(ctx->apuOutputBuffer, ctx->outputBufferBytes, &outPtr)) {
                    ctx->errorStatus = 1u;
                    return AudioStatus::InvalidArg;
                }
                bytesWritten = std::min(bytesWritten, ctx->outputBufferBytes);
                std::memcpy(outPtr, pcm.data(), bytesWritten);
                ctx->outputBufferWriteOffsetBytes = bytesWritten;
            }

            ctx->errorStatus = 0u;
            xmaFramesDecoded_.fetch_add(dr.framesDecoded, std::memory_order_relaxed);

            std::vector<float> flt(pcm.size());
            constexpr float kScale = 1.0f / 32768.0f;
            for (size_t i = 0; i < pcm.size(); ++i) {
                flt[i] = static_cast<float>(pcm[i]) * kScale;
            }
            FeedVoiceToBus(index, flt.data(), dr.framesDecoded, sampleRate, channels);
            if (outBytesProcessed) *outBytesProcessed = bytesWritten;
            return AudioStatus::Ok;
        }

        case AcpShapeContextType::Src: {
            ShapeSrcContext* ctx = GetSrcContext(index);
            if (!ctx) return AudioStatus::NotFound;
            const uint32_t inRate = ctx->inputSampleRate ? ctx->inputSampleRate : kDefaultSampleRate;
            const uint32_t outRate = ctx->outputSampleRate ? ctx->outputSampleRate : kDefaultSampleRate;
            const uint32_t channels = std::clamp(ctx->channelCount ? ctx->channelCount : 1u, 1u, kMaxMixChannels);
            void* inPtr = nullptr;
            void* outPtr = nullptr;
            if (!ResolveApuRange(ctx->apuInputBuffer, ctx->inputBufferBytes, &inPtr) ||
                !ResolveApuRange(ctx->apuOutputBuffer, ctx->outputBufferBytes, &outPtr)) {
                ctx->status = 1u;
                return AudioStatus::InvalidArg;
            }

            const uint32_t inFrames = ctx->inputBufferBytes / (channels * sizeof(float));
            const uint32_t maxOutFrames = ctx->outputBufferBytes / (channels * sizeof(float));
            if (inFrames == 0u || maxOutFrames == 0u) {
                ctx->status = 0u;
                return AudioStatus::Ok;
            }

            const auto* inF = static_cast<const float*>(inPtr);
            auto* outF = static_cast<float*>(outPtr);
            const double ratio = static_cast<double>(inRate) / static_cast<double>(outRate);
            const uint32_t outFrames = std::min<uint32_t>(
                maxOutFrames,
                std::max<uint32_t>(1u, static_cast<uint32_t>(std::floor(static_cast<double>(inFrames) / ratio))));

            for (uint32_t o = 0u; o < outFrames; ++o) {
                const double pos = static_cast<double>(o) * ratio;
                const int64_t i1 = static_cast<int64_t>(std::floor(pos));
                const float t = static_cast<float>(pos - static_cast<double>(i1));
                auto clampIdx = [inFrames](int64_t idx) noexcept -> uint32_t {
                    if (idx < 0) return 0u;
                    if (idx >= static_cast<int64_t>(inFrames)) return inFrames - 1u;
                    return static_cast<uint32_t>(idx);
                };
                for (uint32_t c = 0u; c < channels; ++c) {
                    const float y0 = inF[static_cast<size_t>(clampIdx(i1 - 1)) * channels + c];
                    const float y1 = inF[static_cast<size_t>(clampIdx(i1))     * channels + c];
                    const float y2 = inF[static_cast<size_t>(clampIdx(i1 + 1)) * channels + c];
                    const float y3 = inF[static_cast<size_t>(clampIdx(i1 + 2)) * channels + c];
                    outF[static_cast<size_t>(o) * channels + c] = dsp::Hermite4(y0, y1, y2, y3, t);
                }
            }

            ctx->phaseStep = static_cast<uint32_t>(ratio * 65536.0);
            ctx->phaseAccumulator += outFrames;
            ctx->status = 0u;
            srcFramesProcessed_.fetch_add(outFrames, std::memory_order_relaxed);
            if (outBytesProcessed) *outBytesProcessed = outFrames * channels * static_cast<uint32_t>(sizeof(float));
            return AudioStatus::Ok;
        }

        case AcpShapeContextType::Filt: {
            ShapeFiltContext* ctx = GetFiltContext(index);
            if (!ctx) return AudioStatus::NotFound;
            // Optional APU float buffer descriptor stored in reserved[0]=apuBuf, reserved[1]=byteSize.
            const ApuAddress bufAddr = ctx->reserved[0];
            const uint32_t bufBytes = ctx->reserved[1];
            uint32_t framesProcessed = 0u;
            if (bufAddr != kApuInvalidAddress && bufBytes >= sizeof(float)) {
                void* ptr = nullptr;
                if (!ResolveApuRange(bufAddr, bufBytes, &ptr)) {
                    ctx->status = 1u;
                    return AudioStatus::InvalidArg;
                }
                auto* samples = static_cast<float*>(ptr);
                const uint32_t count = bufBytes / sizeof(float);
                float z1 = dsp::Sanitize(ctx->z1);
                float z2 = dsp::Sanitize(ctx->z2);
                for (uint32_t i = 0u; i < count; ++i) {
                    const float x = dsp::Sanitize(samples[i]);
                    const float y = ctx->b0 * x + z1;
                    z1 = ctx->b1 * x - ctx->a1 * y + z2;
                    z2 = ctx->b2 * x - ctx->a2 * y;
                    samples[i] = dsp::FlushDenormal(y);
                }
                ctx->z1 = dsp::FlushDenormal(z1);
                ctx->z2 = dsp::FlushDenormal(z2);
                framesProcessed = count;
                if (outBytesProcessed) *outBytesProcessed = count * static_cast<uint32_t>(sizeof(float));
            }
            ctx->status = 0u;
            filtFramesProcessed_.fetch_add(framesProcessed, std::memory_order_relaxed);
            return AudioStatus::Ok;
        }

        case AcpShapeContextType::Eq: {
            ShapeEqContext* ctx = GetEqContext(index);
            if (!ctx) return AudioStatus::NotFound;
            // Optional in-place float buffer in apuStateBuffer with byteSize in reserved[0].
            const uint32_t bufBytes = ctx->reserved[0];
            uint32_t framesProcessed = 0u;
            if (ctx->apuStateBuffer != kApuInvalidAddress && bufBytes >= sizeof(float)) {
                void* ptr = nullptr;
                if (!ResolveApuRange(ctx->apuStateBuffer, bufBytes, &ptr)) {
                    ctx->status = 1u;
                    return AudioStatus::InvalidArg;
                }
                auto* samples = static_cast<float*>(ptr);
                const uint32_t count = bufBytes / sizeof(float);
                const float gLow  = ((ctx->bandEnableMask & 1u) != 0u) ? DbToLinear(ctx->lowGainDb) : 1.0f;
                const float gMid  = ((ctx->bandEnableMask & 2u) != 0u) ? DbToLinear(ctx->midGainDb) : 1.0f;
                const float gHigh = ((ctx->bandEnableMask & 4u) != 0u) ? DbToLinear(ctx->highGainDb) : 1.0f;
                const float lowCut  = std::clamp(ctx->lowFreqHz > 0.0f ? ctx->lowFreqHz : 250.0f, 20.0f, 4000.0f);
                const float highCut = std::clamp(ctx->highFreqHz > lowCut ? ctx->highFreqHz : 4000.0f, lowCut + 100.0f, 20000.0f);
                constexpr float kTwoPiOverFs = 6.2831853071795864769f / static_cast<float>(kDefaultSampleRate);
                const float aLow  = std::clamp(1.0f - std::exp(-kTwoPiOverFs * lowCut), 0.001f, 0.999f);
                const float aHigh = std::clamp(1.0f - std::exp(-kTwoPiOverFs * highCut), 0.001f, 0.999f);

                float lpLow = 0.0f;
                float lpHigh = 0.0f;
                for (uint32_t i = 0u; i < count; ++i) {
                    const float x = dsp::Sanitize(samples[i]);
                    lpLow += aLow * (x - lpLow);
                    lpHigh += aHigh * (x - lpHigh);
                    const float lowBand  = lpLow;
                    const float midBand  = lpHigh - lpLow;
                    const float highBand = x - lpHigh;
                    samples[i] = dsp::FlushDenormal(lowBand * gLow + midBand * gMid + highBand * gHigh);
                }
                framesProcessed = count;
                if (outBytesProcessed) *outBytesProcessed = count * static_cast<uint32_t>(sizeof(float));
            }
            ctx->status = 0u;
            eqFramesProcessed_.fetch_add(framesProcessed, std::memory_order_relaxed);
            return AudioStatus::Ok;
        }

        default:
            return AudioStatus::InvalidArg;
    }
}

// ---------------------------------------------------------------------------
// Queue & Command Ring Processor
// ---------------------------------------------------------------------------

AudioStatus AcpShapeBackend::Connect(uint32_t commandQueueLength, uint32_t messageQueueLength) {
    if (commandQueueLength == 0u || commandQueueLength > kAcpMaxQueueLength ||
        messageQueueLength == 0u || messageQueueLength > kAcpMaxQueueLength) {
        return AudioStatus::InvalidArg;
    }

    std::lock_guard<std::mutex> lock(queueMutex_);
    connected_ = true;
    cmdQueueCapacity_ = commandQueueLength;
    msgQueueCapacity_ = messageQueueLength;
    msgRing_.assign(messageQueueLength, AcpMessage{});
    msgHead_ = 0u;
    msgTail_ = 0u;
    msgCount_ = 0u;
    nextSequence_ = 1u;
    totalSubmitted_ = 0u;
    totalCompleted_ = 0u;
    totalMessagesPosted_ = 0u;
    totalMessagesConsumed_ = 0u;
    startupConfigWord_ = 0u;
    scarlettVoices_.clear();
    return AudioStatus::Ok;
}

void AcpShapeBackend::Disconnect() {
    AudioMixBus* bus = nullptr;
    std::vector<PcmStreamHandle> streamsToDestroy;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        connected_ = false;
        msgRing_.clear();
        msgHead_ = 0u;
        msgTail_ = 0u;
        msgCount_ = 0u;
        bus = mixBus_;
        for (const auto& kv : scarlettVoices_) {
            if (kv.second.busStream != kInvalidPcmStreamHandle) {
                streamsToDestroy.push_back(kv.second.busStream);
            }
        }
        scarlettVoices_.clear();
    }
    if (bus) {
        for (PcmStreamHandle h : streamsToDestroy) {
            bus->DestroyPcmStream(h);
        }
    }
}

bool AcpShapeBackend::IsConnected() const noexcept {
    std::lock_guard<std::mutex> lock(queueMutex_);
    return connected_;
}

void AcpShapeBackend::PostMessageLocked(const AcpMessage& msg) {
    if (msgRing_.empty()) {
        return;
    }
    if (msgCount_ >= msgRing_.size()) {
        // Drop oldest when caller does not drain PopMessage (observed Scarlett title pattern).
        msgHead_ = (msgHead_ + 1u) % static_cast<uint32_t>(msgRing_.size());
        --msgCount_;
    }
    msgRing_[msgTail_] = msg;
    msgTail_ = (msgTail_ + 1u) % static_cast<uint32_t>(msgRing_.size());
    ++msgCount_;
    ++totalMessagesPosted_;
}

AudioStatus AcpShapeBackend::SubmitScarlettCommand(
    uint32_t    opcode,
    uint32_t    commandId,
    uint32_t    arg3,
    const void* payload,
    uint32_t    arg5)
{
    (void)arg3;
    (void)arg5;

    uint32_t contextIndex = 0u;
    uint32_t flowgraphId = 0u;
    uint32_t bytesTransferred = 0u;
    AudioStatus st = AudioStatus::Ok;
    PcmStreamHandle streamToClear = kInvalidPcmStreamHandle;
    AudioMixBus* bus = nullptr;

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (!connected_) {
            return AudioStatus::NotReady;
        }
        bus = mixBus_;

        switch (opcode) {
            case 2u: {
                // Observed startup config word (e.g. commandId=0xF0F0F0F0, payload=&0xC0).
                if (!payload) {
                    return AudioStatus::InvalidArg;
                }
                uint32_t word = 0u;
                std::memcpy(&word, payload, sizeof(word));
                startupConfigWord_ = word;
                flowgraphId = word;
                break;
            }
            case 5u: {
                // Activate/enable voice.
                if (!payload) {
                    return AudioStatus::InvalidArg;
                }
                uint32_t voiceIdx = 0u;
                std::memcpy(&voiceIdx, payload, sizeof(voiceIdx));
                auto& voice = scarlettVoices_[voiceIdx];
                voice.active = true;
                voice.lastOpcode = opcode;
                ++voice.activateCount;
                contextIndex = voiceIdx;
                break;
            }
            case 7u: {
                // Stop/reset voice.
                if (!payload) {
                    return AudioStatus::InvalidArg;
                }
                uint32_t voiceIdx = 0u;
                std::memcpy(&voiceIdx, payload, sizeof(voiceIdx));
                auto& voice = scarlettVoices_[voiceIdx];
                voice.active = false;
                voice.lastOpcode = opcode;
                voice.consumedBlocksDiv256 = 0u;
                ++voice.stopCount;
                streamToClear = voice.busStream;
                contextIndex = voiceIdx;
                break;
            }
            case 0x12u: {
                // XMA output consume notification ({voiceIndex, consumedBlocksDiv256}).
                if (!payload) {
                    return AudioStatus::InvalidArg;
                }
                ScarlettXmaConsumePayload consume{};
                std::memcpy(&consume, payload, sizeof(consume));
                auto& voice = scarlettVoices_[consume.voiceIndex];
                voice.active = true;
                voice.lastOpcode = opcode;
                voice.consumedBlocksDiv256 += consume.consumedBlocksDiv256;
                ++voice.consumeCount;
                contextIndex = consume.voiceIndex;
                bytesTransferred = consume.consumedBlocksDiv256 << 8u;
                break;
            }
            default:
                break;
        }

        ++totalSubmitted_;
        ++totalCompleted_;

        AcpMessage msg{};
        msg.type = AcpMsgCommandCompleted;
        msg.sequenceNumber = nextSequence_++;
        msg.timestampQpc = QueryQpcNow();
        msg.commandCompleted.commandId = commandId;
        msg.commandCompleted.commandType = static_cast<AcpCommandType>(opcode);
        msg.commandCompleted.resultHr = 0;
        msg.commandCompleted.bytesTransferred = bytesTransferred;
        msg.commandCompleted.contextIndex = contextIndex;
        msg.commandCompleted.flowgraphId = flowgraphId;
        PostMessageLocked(msg);
    }

    if (opcode == 0x12u) {
        if (ShapeXmaContext* xma = GetXmaContext(contextIndex)) {
            if (xma->outputBufferBytes > 0u) {
                xma->outputBufferReadOffsetBytes =
                    (xma->outputBufferReadOffsetBytes + bytesTransferred) % xma->outputBufferBytes;
            } else {
                xma->outputBufferReadOffsetBytes += bytesTransferred;
            }
        }
    }
    if (bus && streamToClear != kInvalidPcmStreamHandle) {
        bus->ClearPcmStream(streamToClear);
    }

    return st;
}

AudioStatus AcpShapeBackend::SubmitDesktopCommand(
    AcpCommandType commandType,
    AcpCommandId   commandId,
    uint32_t       commandFlags,
    const void*    commandData)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (!connected_) {
            return AudioStatus::NotReady;
        }
    }

    AudioStatus execStatus = AudioStatus::Ok;
    uint32_t bytesTransferred = 0u;
    uint32_t contextIndex = 0u;
    uint32_t flowgraphId = 0u;

    switch (commandType) {
        case AcpCmdNoop:
        case AcpCmdSync:
        case AcpCmdConfigureShapeContexts:
        case AcpCmdLoadFirmware:
        case AcpCmdUnloadFirmware:
        case AcpCmdSendFirmwareMessage:
            break;

        case AcpCmdDma: {
            if (!commandData) return AudioStatus::InvalidArg;
            AcpDmaCommandData dma{};
            std::memcpy(&dma, commandData, sizeof(dma));
            if (dma.sizeInBytes > 0u) {
                void* src = nullptr;
                void* dst = nullptr;
                if (!ResolveApuRange(dma.apuSourceAddress, dma.sizeInBytes, &src) ||
                    !ResolveApuRange(dma.apuDestAddress, dma.sizeInBytes, &dst)) {
                    return AudioStatus::InvalidArg;
                }
                std::memmove(dst, src, dma.sizeInBytes);
                bytesTransferred = dma.sizeInBytes;
                dmaBytesTransferred_.fetch_add(dma.sizeInBytes, std::memory_order_relaxed);
            }
            break;
        }

        case AcpCmdShapeProcess: {
            if (!commandData) return AudioStatus::InvalidArg;
            AcpShapeCommandData shapeCmd{};
            std::memcpy(&shapeCmd, commandData, sizeof(shapeCmd));
            contextIndex = shapeCmd.contextIndex;
            execStatus = ProcessShapeContext(
                static_cast<AcpShapeContextType>(shapeCmd.contextType),
                shapeCmd.contextIndex,
                &bytesTransferred);
            break;
        }

        case AcpCmdFlowgraphSubmit:
        case AcpCmdFlowgraphTerminate:
        case AcpCmdFlowgraphSuspend:
        case AcpCmdFlowgraphResume: {
            if (commandData) {
                std::memcpy(&flowgraphId, commandData, sizeof(flowgraphId));
            }
            break;
        }

        default:
            return AudioStatus::InvalidArg;
    }

    std::lock_guard<std::mutex> lock(queueMutex_);
    ++totalSubmitted_;
    ++totalCompleted_;

    const bool suppressCompletion = (commandFlags & 1u) != 0u;
    if (!suppressCompletion) {
        AcpMessage msg{};
        msg.type = Succeeded(execStatus) ? AcpMsgCommandCompleted : AcpMsgError;
        msg.sequenceNumber = nextSequence_++;
        msg.timestampQpc = QueryQpcNow();
        msg.commandCompleted.commandId = commandId;
        msg.commandCompleted.commandType = commandType;
        msg.commandCompleted.resultHr = Succeeded(execStatus) ? 0 : static_cast<int32_t>(E_FAIL);
        msg.commandCompleted.bytesTransferred = bytesTransferred;
        msg.commandCompleted.contextIndex = contextIndex;
        msg.commandCompleted.flowgraphId = flowgraphId;
        PostMessageLocked(msg);
    }

    return execStatus;
}

AudioStatus AcpShapeBackend::PopMessage(AcpMessage& outMessage) {
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (!connected_) {
        return AudioStatus::NotReady;
    }
    if (msgCount_ == 0u) {
        return AudioStatus::Pending;
    }
    outMessage = msgRing_[msgHead_];
    msgHead_ = (msgHead_ + 1u) % static_cast<uint32_t>(msgRing_.size());
    --msgCount_;
    ++totalMessagesConsumed_;
    return AudioStatus::Ok;
}

AudioStatus AcpShapeBackend::GetQueueStatus(AcpQueueStatus& outStatus) const {
    std::lock_guard<std::mutex> lock(queueMutex_);
    outStatus = {};
    outStatus.connected = connected_ ? 1 : 0;
    outStatus.commandQueueCapacity = cmdQueueCapacity_;
    outStatus.commandQueueDepth = 0u;
    outStatus.messageQueueCapacity = msgQueueCapacity_;
    outStatus.messageQueueDepth = msgCount_;
    uint32_t activeVoices = 0u;
    for (const auto& kv : scarlettVoices_) {
        if (kv.second.active) ++activeVoices;
    }
    outStatus.activeFlowgraphs = activeVoices;
    outStatus.totalCommandsSubmitted = totalSubmitted_;
    outStatus.totalCommandsCompleted = totalCompleted_;
    outStatus.totalMessagesPosted = totalMessagesPosted_;
    outStatus.totalMessagesConsumed = totalMessagesConsumed_;
    return AudioStatus::Ok;
}

AcpShapeStats AcpShapeBackend::GetStats() const {
    AcpShapeStats s{};
    {
        std::shared_lock<std::shared_mutex> lock(mapMutex_);
        s.mappedRegions = virtToMap_.size();
        for (const auto& kv : virtToMap_) {
            s.totalMappedBytes += static_cast<uint64_t>(kv.second.virtEnd - kv.second.virtStart);
        }
    }
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        s.commandsSubmitted = totalSubmitted_;
        s.commandsCompleted = totalCompleted_;
        s.startupConfigWord = startupConfigWord_;
        for (const auto& kv : scarlettVoices_) {
            if (kv.second.active) ++s.activeScarlettVoices;
        }
    }
    s.dmaBytesTransferred = dmaBytesTransferred_.load(std::memory_order_relaxed);
    s.pcmFramesProcessed  = pcmFramesProcessed_.load(std::memory_order_relaxed);
    s.xmaFramesDecoded    = xmaFramesDecoded_.load(std::memory_order_relaxed);
    s.srcFramesProcessed  = srcFramesProcessed_.load(std::memory_order_relaxed);
    s.eqFramesProcessed   = eqFramesProcessed_.load(std::memory_order_relaxed);
    s.filtFramesProcessed = filtFramesProcessed_.load(std::memory_order_relaxed);
    return s;
}

} // namespace pc_compat::audio
