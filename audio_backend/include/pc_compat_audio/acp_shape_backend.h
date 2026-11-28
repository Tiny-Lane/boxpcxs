#pragma once

#include "audio_mixer.h"
#include "audio_types.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace pc_compat::audio {

struct ShapeContextCounts {
    uint32_t numSrcContexts  = 0u;
    uint32_t numEqContexts   = 0u;
    uint32_t numFiltContexts = 0u;
    uint32_t numDmaContexts  = 0u;
    uint32_t numPcmContexts  = 0u;
    uint32_t numXmaContexts  = 0u;
};

struct AcpShapeStats {
    uint64_t mappedRegions        = 0u;
    uint64_t totalMappedBytes     = 0u;
    uint64_t commandsSubmitted    = 0u;
    uint64_t commandsCompleted    = 0u;
    uint64_t dmaBytesTransferred  = 0u;
    uint64_t pcmFramesProcessed   = 0u;
    uint64_t xmaFramesDecoded     = 0u;
    uint64_t srcFramesProcessed   = 0u;
    uint64_t eqFramesProcessed    = 0u;
    uint64_t filtFramesProcessed  = 0u;
    uint32_t startupConfigWord    = 0u;
    uint32_t activeScarlettVoices = 0u;
};

class AcpShapeBackend {
public:
    AcpShapeBackend();
    ~AcpShapeBackend();

    AcpShapeBackend(const AcpShapeBackend&) = delete;
    AcpShapeBackend& operator=(const AcpShapeBackend&) = delete;

    void AttachMixBus(AudioMixBus* mixBus, bool tapAudioToBus = false) noexcept;

    AudioStatus CreateHeap(uint32_t cachedSizeBytes, uint32_t nonCachedSizeBytes);
    AudioStatus ApuAlloc(
        void**      outVirtualAddress,
        ApuAddress* outApuAddress,
        uint32_t    sizeInBytes,
        uint32_t    alignmentInBytes = kApuCacheLineAlignment,
        uint32_t    flags = kApuAllocNonCached);
    AudioStatus ApuFree(void* virtualAddress);

    AudioStatus RegisterExternalMapping(
        void*      virtualBase,
        ApuAddress apuBase,
        uint32_t   sizeInBytes,
        uint32_t   flags = kApuAllocNonCached);
    AudioStatus UnregisterExternalMapping(void* virtualBase);

    ApuAddress MapVirtualAddress(const void* virtualAddress) const noexcept;
    void*      MapApuAddress(ApuAddress apuAddress) const noexcept;
    bool       IsVirtualAddressValid(const void* virtualAddress) const noexcept;
    bool       ResolveApuRange(ApuAddress apuAddress, uint32_t sizeInBytes, void** outVirtualAddress) const noexcept;

    AudioStatus AllocateShapeContexts(const ShapeContextCounts& counts);
    void        ReleaseShapeContexts();

    ShapeContextCounts GetShapeContextCounts() const noexcept;
    ShapeSrcContext*   GetSrcContext(uint32_t index) noexcept;
    ShapeEqContext*    GetEqContext(uint32_t index) noexcept;
    ShapeFiltContext*  GetFiltContext(uint32_t index) noexcept;
    ShapeDmaContext*   GetDmaContext(uint32_t index) noexcept;
    ShapePcmContext*   GetPcmContext(uint32_t index) noexcept;
    ShapeXmaContext*   GetXmaContext(uint32_t index) noexcept;
    ApuAddress         GetShapeContextApuAddress(AcpShapeContextType type, uint32_t index) const noexcept;

    AudioStatus ProcessShapeContext(AcpShapeContextType type, uint32_t index, uint32_t* outBytesProcessed = nullptr);

    AudioStatus Connect(uint32_t commandQueueLength, uint32_t messageQueueLength);
    void        Disconnect();
    bool        IsConnected() const noexcept;

    AudioStatus SubmitScarlettCommand(
        uint32_t    opcode,
        uint32_t    commandId,
        uint32_t    arg3,
        const void* payload,
        uint32_t    arg5);

    AudioStatus SubmitDesktopCommand(
        AcpCommandType commandType,
        AcpCommandId   commandId,
        uint32_t       commandFlags,
        const void*    commandData);

    AudioStatus PopMessage(AcpMessage& outMessage);
    AudioStatus GetQueueStatus(AcpQueueStatus& outStatus) const;

    AcpShapeStats GetStats() const;

private:
    struct MappingEntry {
        uintptr_t  virtStart = 0u;
        uintptr_t  virtEnd   = 0u;
        ApuAddress apuStart  = 0u;
        ApuAddress apuEnd    = 0u;
        uint32_t   flags     = 0u;
        bool       owned     = false;
    };

    struct OwnedAlloc {
        void*      rawBase   = nullptr;
        void*      aligned   = nullptr;
        ApuAddress apuBase   = 0u;
        uint32_t   sizeBytes = 0u;
        uint32_t   flags     = 0u;
    };

    struct ScarlettVoiceTrack {
        bool            active               = false;
        uint32_t        lastOpcode           = 0u;
        uint32_t        activateCount        = 0u;
        uint32_t        stopCount            = 0u;
        uint32_t        consumeCount         = 0u;
        uint64_t        consumedBlocksDiv256 = 0u;
        PcmStreamHandle busStream            = kInvalidPcmStreamHandle;
    };

    void PostMessageLocked(const AcpMessage& msg);
    void FeedVoiceToBus(uint32_t voiceKey, const float* samples, uint32_t frameCount, uint32_t sampleRate, uint32_t channels);

    mutable std::shared_mutex          mapMutex_;
    std::map<uintptr_t, MappingEntry>  virtToMap_;
    std::map<ApuAddress, MappingEntry> apuToMap_;
    ApuAddress                         nextApuAddr_         = kApuAddressBaseDefault;
    uint32_t                           cachedHeapBudget_    = 0u;
    uint32_t                           nonCachedHeapBudget_ = 0u;
    uint32_t                           cachedHeapUsed_      = 0u;
    uint32_t                           nonCachedHeapUsed_   = 0u;
    std::unordered_map<void*, OwnedAlloc> ownedAllocs_;

    mutable std::mutex shapeMutex_;
    ShapeContextCounts shapeCounts_{};
    ShapeSrcContext*   srcContexts_  = nullptr;
    ShapeEqContext*    eqContexts_   = nullptr;
    ShapeFiltContext*  filtContexts_ = nullptr;
    ShapeDmaContext*   dmaContexts_  = nullptr;
    ShapePcmContext*   pcmContexts_  = nullptr;
    ShapeXmaContext*   xmaContexts_  = nullptr;

    mutable std::mutex      queueMutex_;
    bool                    connected_             = false;
    uint32_t                cmdQueueCapacity_      = 0u;
    uint32_t                msgQueueCapacity_      = 0u;
    std::vector<AcpMessage> msgRing_;
    uint32_t                msgHead_               = 0u;
    uint32_t                msgTail_               = 0u;
    uint32_t                msgCount_              = 0u;
    uint32_t                nextSequence_          = 1u;
    uint64_t                totalSubmitted_        = 0u;
    uint64_t                totalCompleted_        = 0u;
    uint64_t                totalMessagesPosted_   = 0u;
    uint64_t                totalMessagesConsumed_ = 0u;
    uint32_t                startupConfigWord_     = 0u;
    std::unordered_map<uint32_t, ScarlettVoiceTrack> scarlettVoices_;

    AudioMixBus*          mixBus_        = nullptr;
    bool                  tapAudioToBus_ = false;
    std::atomic<uint64_t> dmaBytesTransferred_{0u};
    std::atomic<uint64_t> pcmFramesProcessed_{0u};
    std::atomic<uint64_t> xmaFramesDecoded_{0u};
    std::atomic<uint64_t> srcFramesProcessed_{0u};
    std::atomic<uint64_t> eqFramesProcessed_{0u};
    std::atomic<uint64_t> filtFramesProcessed_{0u};
};

} // namespace pc_compat::audio
