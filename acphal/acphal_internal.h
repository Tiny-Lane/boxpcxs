#pragma once

#include "acphal_abi.h"
#include "audio_trace.h"
#include "pc_compat_audio/audio_backend.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace pc_compat::acphal_internal {

namespace audio = ::pc_compat::audio;

static_assert(ACP_SHAPE_CONTEXT_TYPE_DMA == static_cast<UINT32>(audio::AcpShapeContextType::Dma));
static_assert(ACP_SHAPE_CONTEXT_TYPE_PCM == static_cast<UINT32>(audio::AcpShapeContextType::Pcm));
static_assert(ACP_SHAPE_CONTEXT_TYPE_XMA == static_cast<UINT32>(audio::AcpShapeContextType::Xma));

inline constexpr size_t kDefaultCachedHeapBytes    = 64u * 1024u * 1024u;
inline constexpr size_t kDefaultNonCachedHeapBytes = 16u * 1024u * 1024u;
inline constexpr size_t kGrowthSegmentBytes        = 16u * 1024u * 1024u;
inline constexpr uint32_t kMaxSingleAllocBytes     = 1024u * 1024u * 1024u;
inline constexpr uint32_t kMaxAlignmentBytes       = 64u * 1024u * 1024u;

constexpr bool IsPowerOfTwo(uint32_t value) noexcept
{
    return value != 0u && (value & (value - 1u)) == 0u;
}

constexpr bool AlignUpSize(size_t value, size_t alignment, size_t* out) noexcept
{
    const size_t mask = alignment - 1u;
    if (value > (std::numeric_limits<size_t>::max)() - mask) {
        return false;
    }
    *out = (value + mask) & ~mask;
    return true;
}

constexpr size_t AlignDownSize(size_t value, size_t alignment) noexcept
{
    return value & ~(alignment - 1u);
}

constexpr bool AlignUpU64(uint64_t value, uint64_t alignment, uint64_t* out) noexcept
{
    const uint64_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint64_t>::max)() - mask) {
        return false;
    }
    *out = (value + mask) & ~mask;
    return true;
}

// ---------------------------------------------------------------------------
// Shared Runtime Utilities (defined in acphal.cpp)
// ---------------------------------------------------------------------------

uint64_t QueryTimestampQpc() noexcept;
uint32_t QueryTimestampUsec() noexcept;
bool RealDspEnabled() noexcept;
bool HeadlessAudioRequested() noexcept;
bool OwnWasapiRequested() noexcept;
bool IsReadableBuffer(const void* source, size_t bytes) noexcept;
bool IsWritableBuffer(void* destination, size_t bytes) noexcept;
HRESULT ShapeResult(audio::AudioStatus status) noexcept;
bool SafeCopyBytes(void* destination, const void* source, size_t bytes) noexcept;

// ---------------------------------------------------------------------------
// Audio Backend Host Controller (defined in acphal.cpp)
// ---------------------------------------------------------------------------

class AudioHostController
{
public:
    static AudioHostController& Instance() noexcept;

    audio::AcpShapeBackend& AcpShape();
    const audio::PcCompatAudioSharedHostV1* GetSharedHostAbi(uint32_t requestedAbiVersion);
    bool IsTapOffloadEnabled() const noexcept { return tapOffloadEnabled_.load(std::memory_order_relaxed); }
    void ReportAcpHalActivity(uint64_t framesDecoded, uint64_t nonZeroFrames, uint32_t activeVoices) noexcept;
    void TapDecodedInt16IfEnabled(uint32_t voiceIdx, const int16_t* pcm, uint32_t frameCount,
                                  uint32_t sampleRate, uint32_t channels);
    void ReleaseTapVoice(uint32_t voiceIdx);
    void RegisterApuMapping(void* virtualBase, APU_ADDRESS apuBase, UINT32 sizeInBytes, UINT32 flags);
    void UnregisterApuMapping(void* virtualBase);
    audio::AudioStatus EnsureBackendShapeContexts();
    void OnSessionConnected();
    void OnSessionDisconnected();
    void ShutdownOnDllDetach() noexcept;

private:
    AudioHostController() : sharedHost_(true) {}
    ~AudioHostController() = default;

    std::mutex mutex_;
    audio::ProcessSharedAudioHost sharedHost_;
    std::atomic<audio::AcpShapeBackend*> cachedAcpShape_{nullptr};
    uint32_t activeSessions_ = 0u;
    std::atomic<bool> tapOffloadEnabled_{false};
    std::atomic<uint32_t> tapStreamCount_{0u};
    std::unordered_map<uint32_t, audio::PcmStreamHandle> tapStreams_;
};

// ---------------------------------------------------------------------------
// Thread-Safe APU Shared Heap & Bidirectional Interval Translator (acphal_heap.cpp)
// ---------------------------------------------------------------------------

enum class PoolKind : uint8_t
{
    Cached = 0,
    NonCached = 1,
};

struct FreeRange
{
    size_t offset = 0;
    size_t size   = 0;
};

struct HeapSegment
{
    PoolKind               pool     = PoolKind::Cached;
    uint8_t*               virtBase = nullptr;
    APU_ADDRESS            apuBase  = APU_INVALID_ADDRESS;
    size_t                 capacity = 0;
    std::vector<FreeRange> freeList;
};

struct AllocRecord
{
    uintptr_t   virtStart       = 0;
    APU_ADDRESS apuStart        = APU_INVALID_ADDRESS;
    size_t      size            = 0;
    size_t      segmentIndex    = 0;
    size_t      offsetInSegment = 0;
    PoolKind    pool            = PoolKind::Cached;
    bool        shapeContext    = false;
};

class ApuHeapManager
{
public:
    static ApuHeapManager& Instance() noexcept;

    HRESULT CreateHeap(UINT32 cachedSizeInBytes, UINT32 nonCachedSizeInBytes);
    HRESULT Alloc(void** virtualAddress,
                  APU_ADDRESS* apuAddress,
                  UINT32 sizeInBytes,
                  UINT32 alignmentInBytes,
                  UINT32 flags,
                  bool shapeContext = false);
    HRESULT Free(void* virtualAddress, bool shapeContext = false);
    APU_ADDRESS MapVirtual(const void* virtualAddress) const noexcept;
    void* MapApu(APU_ADDRESS apuAddress) const noexcept;
    bool IsVirtualValid(const void* virtualAddress, UINT32 physicalAlignmentInBytes) const noexcept;
    bool IsApuRangeValid(APU_ADDRESS apuAddress, size_t sizeInBytes) const noexcept;
    HRESULT CopyApuMemory(APU_ADDRESS srcApu, APU_ADDRESS dstApu, size_t sizeInBytes) const noexcept;

    // Keep mappings alive under a shared reader lock without blocking concurrent MapVirtual/MapApu queries.
    class PinnedRanges
    {
    public:
        explicit PinnedRanges(ApuHeapManager& heap);
        const AllocRecord* Find(APU_ADDRESS address, UINT32 size) const noexcept;

    private:
        ApuHeapManager& heap_;
        std::shared_lock<std::shared_mutex> lock_;
    };

    void Shutdown() noexcept;

private:
    ApuHeapManager() = default;
    ~ApuHeapManager() = default;

    void EnsureSystemGranularityLocked() noexcept;
    HRESULT LazyInitLocked();
    void RollbackSegmentsLocked(size_t savedSegCount, APU_ADDRESS savedNextApu) noexcept;
    HRESULT CreateSegmentLocked(PoolKind pool, size_t capacityBytes, uint32_t requiredAlignment);
    HRESULT TryAllocFromSegmentLocked(size_t segIndex,
                                      uint32_t sizeInBytes,
                                      uint32_t effectiveAlign,
                                      void** outVirt,
                                      APU_ADDRESS* outApu,
                                      bool shapeContext);
    static void ReturnRangeToSegmentLocked(HeapSegment& seg, size_t offset, size_t size);
    const AllocRecord* FindApuRangeLocked(APU_ADDRESS apuAddress, size_t sizeInBytes) const noexcept;
    bool ResolveApuRangeLocked(APU_ADDRESS apuAddress, size_t sizeInBytes, void** outVirt) const noexcept;

    mutable std::shared_mutex          mutex_;
    std::vector<HeapSegment>           segments_;
    std::vector<AllocRecord>           virtSorted_;
    std::vector<AllocRecord>           apuSorted_;
    APU_ADDRESS                        nextApuAddress_     = APU_ADDRESS_BASE_DEFAULT;
    size_t                             pageSize_           = APU_PAGE_SIZE;
    size_t                             allocGranularity_   = 64u * 1024u;
    bool                               granularityQueried_ = false;
    bool                               initialized_        = false;
};

// ---------------------------------------------------------------------------
// SHAPE Hardware Context Pool Manager (acphal_shape.cpp)
// ---------------------------------------------------------------------------

class ShapeContextManager
{
public:
    static ShapeContextManager& Instance() noexcept;

    HRESULT Allocate(ACP_SHAPE_CONTEXTS* contextData);
    HRESULT Release();
    bool IsAllocated() const noexcept;
    HRESULT Submit(const ACP_SHAPE_COMMAND_DATA& command, bool process, UINT32& outputBytes);
    bool HandleScarlettXmaCommand(UINT32 opcode, UINT32 voiceIdx, UINT32 consumedBytes);

private:
    ShapeContextManager() = default;
    ~ShapeContextManager() = default;

    template <typename T>
    HRESULT SubmitTyped(T* array, UINT32 count, void* context, UINT32 index, bool process,
                        const ApuHeapManager::PinnedRanges& pinned, UINT32& outputBytes);

    HRESULT Process(SHAPE_DMA_CONTEXT& context, audio::AcpShapeBackend& backend,
                    const ApuHeapManager::PinnedRanges& pinned, UINT32& outputBytes);
    HRESULT Process(SHAPE_PCM_CONTEXT& context, audio::AcpShapeBackend& backend,
                    const ApuHeapManager::PinnedRanges& pinned, UINT32& outputBytes);
    HRESULT Process(SHAPE_XMA_CONTEXT& context, audio::AcpShapeBackend& backend,
                    const ApuHeapManager::PinnedRanges& pinned, UINT32& outputBytes);

    template <typename T>
    static HRESULT AllocContextArray(UINT32 count, T** outArray);

    template <typename T>
    static void FreeIfNonNull(T*& ptr) noexcept;

    struct ScarlettXmaVoiceBuffer
    {
        std::mutex              mutex;
        audio::Xma2StreamDecoder decoder;
        std::vector<uint8_t>    pendingPcm;
        std::vector<int16_t>    decodeScratch;
        std::vector<int16_t>    tapScratch;
        size_t                  pendingOffset      = 0u;
        bool                    active             = false;
        UINT32                  channels           = 1u;
        UINT32                  sampleRate         = 32000u;
        APU_ADDRESS             lastIn0Addr        = APU_INVALID_ADDRESS;
        UINT32                  lastIn0Bytes       = 0u;
        UINT32                  in0ConsumedPackets = 0u;
        UINT32                  in0BitOffset       = 0u;
        bool                    in0Exhausted       = false;
        APU_ADDRESS             lastIn1Addr        = APU_INVALID_ADDRESS;
        UINT32                  lastIn1Bytes       = 0u;
        UINT32                  in1ConsumedPackets = 0u;
        UINT32                  in1BitOffset       = 0u;
        bool                    in1Exhausted       = false;
        uint32_t                activeInputSlot    = 0u;
        uint32_t                subframeSkip       = 0u;
        uint32_t                loopCount          = 0u;
        std::array<uint8_t, 16> lastIn0Header{};
        std::array<uint8_t, 16> lastIn1Header{};
        bool                    decodedOnce        = false;
    };

    static constexpr UINT32 kMaxScarlettXmaVoices = 350u;
    struct ScarlettVoicePool
    {
        std::array<ScarlettXmaVoiceBuffer, kMaxScarlettXmaVoices> voices{};
    };

    mutable std::shared_mutex             mutex_;
    ACP_SHAPE_CONTEXTS                    active_{};
    bool                                  allocated_ = false;
    std::shared_ptr<ScarlettVoicePool>    voicePool_;
    std::atomic<uint32_t>                 activeScarlettVoiceCount_{0u};
};

// ---------------------------------------------------------------------------
// IAcpHal COM Implementation with Thread-Safe Ring Buffers (acphal_queue.cpp)
// ---------------------------------------------------------------------------

class AcpHalImpl final : public IAcpHal
{
public:
    AcpHalImpl() = default;
    ~AcpHalImpl();

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IAcpHal
    HRESULT STDMETHODCALLTYPE Connect(UINT32 commandQueueLength, UINT32 messageQueueLength) override;
    HRESULT STDMETHODCALLTYPE Disconnect() override;
    HRESULT STDMETHODCALLTYPE SubmitCommand(ACP_COMMAND_TYPE commandType,
                                            ACP_COMMAND_ID commandId,
                                            UINT32 commandFlags,
                                            const void* commandData) override;
    HRESULT STDMETHODCALLTYPE GetMessage(ACP_MESSAGE* message, BOOL wait) override;
    HRESULT STDMETHODCALLTYPE WaitForMessage(UINT32 timeoutMilliseconds) override;
    HRESULT STDMETHODCALLTYPE GetQueueStatus(ACP_QUEUE_STATUS* status) override;
    HRESULT STDMETHODCALLTYPE FlushCommands() override;
    HRESULT STDMETHODCALLTYPE FlushMessages() override;
    HRESULT STDMETHODCALLTYPE SetMessageEvent(HANDLE eventHandle) override;

private:
    struct CommandEntry
    {
        ACP_COMMAND_TYPE type  = ACP_COMMAND_TYPE_NOOP;
        ACP_COMMAND_ID   id    = 0u;
        UINT32           flags = 0u;
    };

    enum class FlowgraphState : uint8_t
    {
        Running = 0,
        Suspended = 1,
    };

    std::atomic<ULONG>                         refCount_{1u};
    std::mutex                                 mutex_;
    std::condition_variable                    messageCv_;
    bool                                       connected_              = false;
    std::vector<CommandEntry>                  commandRing_;
    std::vector<ACP_MESSAGE>                   messageRing_;
    UINT32                                     cmdHead_                = 0u;
    UINT32                                     cmdTail_                = 0u;
    UINT32                                     cmdCount_               = 0u;
    UINT32                                     msgHead_                = 0u;
    UINT32                                     msgTail_                = 0u;
    UINT32                                     msgCount_               = 0u;
    UINT32                                     nextSequence_           = 1u;
    UINT64                                     totalCommandsSubmitted_ = 0u;
    UINT64                                     totalCommandsCompleted_ = 0u;
    UINT64                                     totalMessagesPosted_    = 0u;
    UINT64                                     totalMessagesConsumed_  = 0u;
    std::unordered_map<UINT32, FlowgraphState> flowgraphs_;
    std::unordered_map<UINT32, bool>           loadedFirmware_;
    HANDLE                                     messageEvent_           = nullptr;
};

// ---------------------------------------------------------------------------
// Scarlett Factory Object (acphal_scarlett.cpp)
// ---------------------------------------------------------------------------

#ifndef PC_ACPHAL_DESKTOP_TEST
bool IsStandaloneShapeCommand(UINT32 opcode, UINT32 arg3) noexcept;

struct ScarlettAcpHalImpl final : ScarlettAcpHal
{
    struct VoiceState
    {
        bool   active               = false;
        UINT32 lastOpcode           = 0u;
        UINT32 activateCount        = 0u;
        UINT32 stopCount            = 0u;
        UINT32 consumeCount         = 0u;
        UINT64 consumedBlocksDiv256 = 0u;
    };

    ScarlettAcpHalImpl();

    static HRESULT STDMETHODCALLTYPE Connect(ScarlettAcpHal* object, UINT32 commandQueueLength,
                                             UINT32 messageQueueLength);
    static HRESULT STDMETHODCALLTYPE Disconnect(ScarlettAcpHal* object);
    static HRESULT STDMETHODCALLTYPE SubmitCommand(ScarlettAcpHal* object, UINT32 opcode,
                                                   UINT64 commandId, UINT32 audioFrame,
                                                   const void* payload, APU_ADDRESS notification);
    static bool STDMETHODCALLTYPE PopMessage(ScarlettAcpHal* object, SCARLETT_ACP_MESSAGE* outMessage);
    static UINT32 STDMETHODCALLTYPE GetNumMessages(ScarlettAcpHal* object);
    static void STDMETHODCALLTYPE Destroy(ScarlettAcpHal* object);

    template <UINT32 Slot>
    static HRESULT STDMETHODCALLTYPE ReservedSlotProbe(ScarlettAcpHal* object, UINT64 a1,
                                                       UINT64 a2, UINT64 a3, UINT64 a4);

    static const ScarlettAcpHalVtable table;

    std::mutex                             stateMutex;
    bool                                   connected             = false;
    bool                                   usingBackend          = false;
    std::atomic<bool>                      connectedAtomic{false};
    std::atomic<bool>                      usingBackendAtomic{false};
    std::atomic<UINT32>                    registeredMessageMaskAtomic{0u};
    UINT32                                 commandQueueCapacity  = 0u;
    UINT32                                 messageQueueCapacity  = 0u;
    UINT32                                 startupConfigWord     = 0u;
    UINT32                                 registeredMessageMask = 0u;
    std::vector<SCARLETT_ACP_MESSAGE>      msgRing;
    UINT32                                 msgHead               = 0u;
    UINT32                                 msgTail               = 0u;
    UINT32                                 msgCount              = 0u;
    UINT32                                 droppedMessages       = 0u;
    UINT64                                 totalSubmitted        = 0u;
    UINT64                                 totalCompleted        = 0u;
    UINT64                                 totalMessagesPosted   = 0u;
    UINT64                                 totalMessagesConsumed = 0u;
    std::unordered_map<UINT32, VoiceState> voices;
};
#endif

} // namespace pc_compat::acphal_internal
