#include "xapu_abi.h"
#include "../acphal/audio_trace.h"
#include "pc_compat_audio/audio_decoders.h"
#include "pc_compat_audio/audio_shared_host.h"
#include "pc_compat_audio/audio_mixer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <emmintrin.h>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

static_assert(sizeof(void*) == 8);
static_assert(sizeof(XAPU_CONNECT_CONFIG) == 24);
static_assert(sizeof(XAPU_SHARED_MEMORY) == 16);
static_assert(offsetof(XAPU_SHARED_MEMORY, baseAddress) == 0x00);
static_assert(offsetof(XAPU_SHARED_MEMORY, resultReadyEvent) == 0x08);
static_assert(sizeof(XAPU_COMMAND_HEADER) == 24);
static_assert(offsetof(XAPU_COMMAND_HEADER, opcode) == 0x00);
static_assert(offsetof(XAPU_COMMAND_HEADER, voiceIndex) == 0x04);
static_assert(offsetof(XAPU_COMMAND_HEADER, sequence) == 0x08);
static_assert(offsetof(XAPU_COMMAND_HEADER, options) == 0x0C);
static_assert(offsetof(XAPU_COMMAND_HEADER, context) == 0x10);
static_assert(sizeof(XAPU_ACTIVATE_COMMAND) == 56);
static_assert(offsetof(XAPU_ACTIVATE_COMMAND, channelCount) == 0x18);
static_assert(offsetof(XAPU_ACTIVATE_COMMAND, initializeData) == 0x20);
static_assert(offsetof(XAPU_ACTIVATE_COMMAND, startPitch) == 0x28);
static_assert(offsetof(XAPU_ACTIVATE_COMMAND, processingBufferLength) == 0x2C);
static_assert(offsetof(XAPU_ACTIVATE_COMMAND, processingBuffer) == 0x30);
static_assert(sizeof(XAPU_DECODE_COMMAND) == 64);
static_assert(offsetof(XAPU_DECODE_COMMAND, pitchRampRate) == 0x18);
static_assert(offsetof(XAPU_DECODE_COMMAND, sampleRateOrPitch) == 0x1C);
static_assert(offsetof(XAPU_DECODE_COMMAND, inputPtr) == 0x2C);
static_assert(offsetof(XAPU_DECODE_COMMAND, outputBytes) == 0x34);
static_assert(offsetof(XAPU_DECODE_COMMAND, outputPtr) == 0x38);
static_assert(sizeof(XAPU_RESULT) == 80);
static_assert(offsetof(XAPU_RESULT, opcode) == 0x00);
static_assert(offsetof(XAPU_RESULT, voiceIndex) == 0x04);
static_assert(offsetof(XAPU_RESULT, sequence) == 0x08);
static_assert(offsetof(XAPU_RESULT, options) == 0x0C);
static_assert(offsetof(XAPU_RESULT, context) == 0x10);
static_assert(offsetof(XAPU_RESULT, state) == 0x18);
static_assert(offsetof(XAPU_RESULT, stateData) == 0x1C);
static_assert(offsetof(XAPU_RESULT, totalExecutionTime) == 0x24);
static_assert(offsetof(XAPU_RESULT, errorCode) == 0x2C);
static_assert(offsetof(XAPU_RESULT, outputFrameCount) == 0x30);
static_assert(offsetof(XAPU_RESULT, outputBytes) == 0x34);
static_assert(offsetof(XAPU_RESULT, outputPtr) == 0x38);
static_assert(offsetof(XAPU_RESULT, currentPitch) == 0x40);
static_assert(offsetof(XAPU_RESULT, inputDataLength) == 0x44);
static_assert(offsetof(XAPU_RESULT, inputData) == 0x48);
static_assert(sizeof(XAPU_UTILIZATION) == 8);
static_assert(std::is_same_v<decltype(&XApuConnect), PFN_XApuConnect>);
static_assert(std::is_same_v<decltype(&XApuDisconnect), PFN_XApuDisconnect>);
static_assert(std::is_same_v<decltype(&XApuEnqueueCommand), PFN_XApuEnqueueCommand>);
static_assert(std::is_same_v<decltype(&XApuGetResultCount), PFN_XApuGetResultCount>);
static_assert(std::is_same_v<decltype(&XApuDequeueResult), PFN_XApuDequeueResult>);

namespace {
namespace audio = pc_compat::audio;

constexpr uint32_t opusMaxFrameSamples = 2880u;
constexpr uint32_t opusMaxChannels = 2u;
constexpr size_t   kOpusDecodeScratchFloats = static_cast<size_t>(opusMaxFrameSamples) * opusMaxChannels;
constexpr uint32_t kFastVoiceSlots = 256u;
constexpr size_t   kFastSessionSlots = 16u;
constexpr uint32_t kDecodeWorkers = 4u;
constexpr size_t   kLaneJobQueueCapacity = 128u;
constexpr size_t   kOutputSlotTableSize = 128u;
constexpr uint8_t  kOutputSlotFree = 0xFFu;
static_assert((kDecodeWorkers & (kDecodeWorkers - 1u)) == 0u);
static_assert((kLaneJobQueueCapacity & (kLaneJobQueueCapacity - 1u)) == 0u);
static_assert((kOutputSlotTableSize & (kOutputSlotTableSize - 1u)) == 0u);

constexpr uint8_t kSlotEmpty   = 0u;
constexpr uint8_t kSlotPending = 1u;
constexpr uint8_t kSlotReady   = 2u;

std::atomic<bool> gProcessDetaching{false};
// Software capacity policy: one 500-stream pool per processing type.
// Mono and stereo use the same stream slot budget.
std::array<std::atomic<uint32_t>, 4> gActiveStreams{};

constexpr uint32_t LaneForVoice(uint32_t voiceIndex) noexcept {
    return (voiceIndex ^ (voiceIndex >> 2u) ^ (voiceIndex >> 4u)) & (kDecodeWorkers - 1u);
}

constexpr uint64_t PackVoiceMeta(bool open, uint32_t channels, uint64_t generation) noexcept {
    return (open ? 1ull : 0ull) |
           ((static_cast<uint64_t>(channels) & 0x7ull) << 1u) |
           (generation << 4u);
}

constexpr bool UnpackVoiceOpen(uint64_t meta) noexcept {
    return (meta & 1ull) != 0ull;
}

constexpr uint32_t UnpackVoiceChannels(uint64_t meta) noexcept {
    return static_cast<uint32_t>((meta >> 1u) & 0x7ull);
}

constexpr uint64_t UnpackVoiceGeneration(uint64_t meta) noexcept {
    return meta >> 4u;
}

#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line alignment to avoid cross-core false sharing.
constexpr size_t kNoResultSlot = static_cast<size_t>(-1);
struct alignas(64) ResultSlot {
    XAPU_RESULT result{};
    size_t next = kNoResultSlot;
    uint8_t state = kSlotEmpty; // All accesses are protected by Session::mutex.
};

struct alignas(64) VoiceState {
    std::mutex mutex;
    std::atomic<uint64_t> meta{0u};
    std::atomic<uint32_t> inFlightJobs{0u};
    bool     open              = false;
    bool     monoNeedsReset    = false;
    bool     stereoNeedsReset  = false;
    uint32_t channels          = 1u;
    uint32_t sampleRate        = audio::kDefaultSampleRate;
    uint32_t pendingSkipFrames = 0u;
    uint64_t generation        = 0u;
    uint32_t tapStream         = audio::kInvalidPcmStreamHandle;
    std::unique_ptr<audio::OpusStreamDecoder> monoDecoder;
    uint32_t monoSampleRate    = 0u;
    std::unique_ptr<audio::OpusStreamDecoder> stereoDecoder;
    uint32_t stereoSampleRate  = 0u;
    float* processingBuffer = nullptr;
    uint32_t processingBytes = 0u;
    uint32_t converterInputFrames = 0u;
    uint32_t converterOutputFrames = 0u;
    double converterPosition = 0.0;
    float startPitch = 1.0f;
    float currentPitch = 1.0f;
    std::array<float, 2> previousInput{};
    bool hasPreviousInput = false;
};

struct VoiceHandle {
    VoiceState* ptr = nullptr;
    std::shared_ptr<VoiceState> owner;
    explicit operator bool() const noexcept { return ptr != nullptr; }
};

struct DecodeJob {
    size_t                      resultSlotIdx = 0u;
    uint32_t                    voiceIndex    = 0u;
    XAPU_COMMAND_HEADER         cmdId{};
    uint32_t                    sampleRate    = audio::kDefaultSampleRate;
    uint32_t                    channels      = 2u;
    uint32_t                    outputSlotBit = (std::numeric_limits<uint32_t>::max)();
    uint64_t                    voiceGen      = 0u;
    VoiceState*                 voicePtr      = nullptr;
    std::shared_ptr<VoiceState> voiceOwner;
    XAPU_DECODE_COMMAND         decode{};
    uint8_t                     inputCopy[audio::kXApuInputSlotStride]{};
};

struct alignas(64) DecodeLane {
    std::mutex                   mutex;
    std::condition_variable      jobCv;
    std::condition_variable      drainCv;
    std::unique_ptr<DecodeJob[]> ring;
    std::unique_ptr<float[]>     decodeScratch;
    size_t                       head     = 0u;
    size_t                       count    = 0u;
    bool                         waitingForJob = false;
    bool                         stopping = false;
    uint32_t                     drainWaiters  = 0u;
    std::atomic<uint32_t>        inFlight{0u};
    std::thread                  worker;
};

struct Session;
void WorkerLoop(Session* session, uint32_t laneIdx) noexcept;

struct Session {
    Session(const XAPU_CONNECT_CONFIG& cfg, void* sharedPtr, size_t sharedBytes,
            HANDLE readyEvent, size_t resultCap)
        : config(cfg),
          sharedBuffer(sharedPtr),
          sharedBufferBytes(sharedBytes),
          resultReadyEvent(readyEvent),
          resultSlots(std::make_unique<ResultSlot[]>(resultCap)),
          resultCapacity(resultCap),
          streamCredits(cfg.maxContexts, 0u),
          submitLocks(std::make_unique<std::mutex[]>(cfg.maxContexts)),
          unorderedResults((cfg.flags & XAPU_CONNECT_OPT_DISABLE_FIFO_ORDERING) != 0u),
          fastVoices(std::make_unique<VoiceState[]>(kFastVoiceSlots)) {
        if (unorderedResults) {
            freeResults.reserve(resultCap);
            readyResults.resize(resultCap);
            streamHeads.assign(cfg.maxContexts, kNoResultSlot);
            streamTails.assign(cfg.maxContexts, kNoResultSlot);
            for (size_t i = resultCap; i > 0u; --i) freeResults.push_back(i - 1u);
        }
        for (auto& owner : outputSlotOwner) {
            owner.store(kOutputSlotFree, std::memory_order_relaxed);
        }
    }

    ~Session() {
        ShutdownWorkers();
        gActiveStreams[config.codecOrVersion].fetch_sub(activeVoiceCount.load(std::memory_order_relaxed),
                                                        std::memory_order_relaxed);
        const auto* host = sharedHost.load(std::memory_order_acquire);
        if (!host && !gProcessDetaching.load(std::memory_order_acquire)) {
            host = audio::ResolveProcessSharedAudioHost();
        }
        if (host) {
            if (fastVoices) {
                for (uint32_t i = 0u; i < kFastVoiceSlots; ++i) {
                    auto& v = fastVoices[i];
                    if (v.tapStream != audio::kInvalidPcmStreamHandle && host->DestroyPcmStream) {
                        (void)host->DestroyPcmStream(v.tapStream);
                        v.tapStream = audio::kInvalidPcmStreamHandle;
                    }
                }
            }
            for (auto& kv : overflowVoices) {
                if (kv.second && kv.second->tapStream != audio::kInvalidPcmStreamHandle && host->DestroyPcmStream) {
                    (void)host->DestroyPcmStream(kv.second->tapStream);
                    kv.second->tapStream = audio::kInvalidPcmStreamHandle;
                }
            }
            if (host->ReportSubsystemActivity) {
                host->ReportSubsystemActivity(audio::PcCompatAudioSubsysXApu, 0u, 0u, 0u);
            }
        }
        if (sharedBuffer) {
            VirtualFree(sharedBuffer, 0, MEM_RELEASE);
            sharedBuffer = nullptr;
        }
        if (resultReadyEvent) {
            CloseHandle(resultReadyEvent);
            resultReadyEvent = nullptr;
        }
    }

    bool TryAcquireVoice() noexcept {
        auto& active = gActiveStreams[config.codecOrVersion];
        uint32_t count = active.load(std::memory_order_relaxed);
        while (count < XAPU_MAX_STREAM_COUNT) {
            if (active.compare_exchange_weak(count, count + 1u, std::memory_order_acq_rel)) {
                activeVoiceCount.fetch_add(1u, std::memory_order_relaxed);
                return true;
            }
        }
        return false;
    }

    uint32_t ReleaseVoice() noexcept {
        gActiveStreams[config.codecOrVersion].fetch_sub(1u, std::memory_order_release);
        return activeVoiceCount.fetch_sub(1u, std::memory_order_relaxed) - 1u;
    }

    void SignalResultReadyIfNeeded(uint32_t cmdOptions) noexcept {
        if (resultReadyEvent && (cmdOptions & XAPU_CMD_OPT_SIGNAL_ON_COMPLETION) != 0u) {
            (void)SetEvent(resultReadyEvent);
        }
    }

    void EnsureWorkersStarted() {
        if (workersStarted.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard lk(workersInitMutex);
        if (workersStarted.load(std::memory_order_relaxed)) {
            return;
        }
        try {
            for (auto& lane : lanes) {
                lane.ring = std::make_unique<DecodeJob[]>(kLaneJobQueueCapacity);
                lane.decodeScratch = std::make_unique<float[]>(kOpusDecodeScratchFloats);
            }
            for (uint32_t i = 0u; i < kDecodeWorkers; ++i) {
                lanes[i].worker = std::thread(WorkerLoop, this, i);
            }
        } catch (...) {
            // No job can be published until startup completes. Stop any
            // partially created workers before releasing their storage.
            for (auto& lane : lanes) {
                if (!lane.worker.joinable()) continue;
                {
                    std::lock_guard lock(lane.mutex);
                    lane.stopping = true;
                }
                lane.jobCv.notify_one();
            }
            for (auto& lane : lanes) {
                if (lane.worker.joinable()) lane.worker.join();
                lane.stopping = false;
                lane.ring.reset();
                lane.decodeScratch.reset();
            }
            throw;
        }
        workersStarted.store(true, std::memory_order_release);
    }

    void ShutdownWorkers() noexcept {
        if (!workersStarted.load(std::memory_order_acquire)) {
            return;
        }
        if (gProcessDetaching.load(std::memory_order_acquire)) {
            for (auto& lane : lanes) {
                if (lane.worker.joinable()) {
                    lane.worker.detach();
                }
            }
            workersStarted.store(false, std::memory_order_release);
            return;
        }
        for (auto& lane : lanes) {
            {
                std::lock_guard lk(lane.mutex);
                lane.stopping = true;
            }
            lane.jobCv.notify_one();
        }
        for (auto& lane : lanes) {
            if (lane.worker.joinable()) {
                lane.worker.join();
            }
        }
        workersStarted.store(false, std::memory_order_release);
    }

    void DrainLaneByIndex(uint32_t laneIdx) noexcept {
        auto& lane = lanes[laneIdx];
        if (lane.inFlight.load(std::memory_order_acquire) == 0u) {
            return;
        }
        std::unique_lock lk(lane.mutex);
        if (lane.count == 0u) {
            return;
        }
        ++lane.drainWaiters;
        lane.drainCv.wait(lk, [&]() {
            return lane.count == 0u;
        });
        --lane.drainWaiters;
    }

    void DrainVoiceIfInFlight(const VoiceState& voice, uint32_t voiceIndex) noexcept {
        if (voice.inFlightJobs.load(std::memory_order_acquire) == 0u) {
            return;
        }
        if (!workersStarted.load(std::memory_order_acquire)) {
            return;
        }
        auto& lane = lanes[LaneForVoice(voiceIndex)];
        std::unique_lock lk(lane.mutex);
        if (voice.inFlightJobs.load(std::memory_order_acquire) == 0u) {
            return;
        }
        ++lane.drainWaiters;
        lane.drainCv.wait(lk, [&]() {
            return voice.inFlightJobs.load(std::memory_order_acquire) == 0u;
        });
        --lane.drainWaiters;
    }

    void DrainAllLanes() noexcept {
        if (totalInFlightJobs.load(std::memory_order_acquire) == 0u) {
            return;
        }
        for (uint32_t i = 0u; i < kDecodeWorkers; ++i) {
            DrainLaneByIndex(i);
        }
    }

    VoiceHandle FindVoice(uint32_t voiceIndex) const {
        if (voiceIndex < kFastVoiceSlots) {
            return VoiceHandle{&fastVoices[voiceIndex], nullptr};
        }
        std::shared_lock<std::shared_mutex> lock(voicesMutex);
        const auto it = overflowVoices.find(voiceIndex);
        return (it != overflowVoices.end() && it->second)
            ? VoiceHandle{it->second.get(), it->second}
            : VoiceHandle{};
    }

    VoiceHandle GetOrCreateVoice(uint32_t voiceIndex) {
        if (voiceIndex < kFastVoiceSlots) {
            return VoiceHandle{&fastVoices[voiceIndex], nullptr};
        }
        {
            std::shared_lock<std::shared_mutex> lock(voicesMutex);
            const auto it = overflowVoices.find(voiceIndex);
            if (it != overflowVoices.end() && it->second) {
                return VoiceHandle{it->second.get(), it->second};
            }
        }
        auto created = std::make_shared<VoiceState>();
        std::unique_lock<std::shared_mutex> lock(voicesMutex);
        auto [it, inserted] = overflowVoices.try_emplace(voiceIndex, created);
        (void)inserted;
        return VoiceHandle{it->second.get(), it->second};
    }

    std::shared_ptr<VoiceState> EraseOverflowVoice(uint32_t voiceIndex) {
        if (voiceIndex < kFastVoiceSlots) {
            return nullptr;
        }
        std::unique_lock<std::shared_mutex> lock(voicesMutex);
        const auto it = overflowVoices.find(voiceIndex);
        if (it == overflowVoices.end()) {
            return nullptr;
        }
        auto removed = std::move(it->second);
        overflowVoices.erase(it);
        return removed;
    }

    // Admission happens before any command side effects. A successful command
    // owns one credit until its result has been consumed.
    bool TryAdmitCommand(uint32_t voiceIndex) noexcept {
        std::lock_guard lock(mutex);
        auto& used = streamCredits[voiceIndex];
        if (used >= config.maxChannelsOrSlots) return false;
        ++used;
        return true;
    }

    void ReturnCommandCredit(uint32_t voiceIndex) noexcept {
        std::lock_guard lock(mutex);
        --streamCredits[voiceIndex];
    }

    // FIFO mode publishes the global contiguous prefix. Unordered mode only
    // waits for preceding commands on the same stream, never other streams.
    void AdvanceReadyLocked(uint32_t voiceIndex) noexcept {
        uint32_t options = 0u;
        if (unorderedResults) {
            auto& head = streamHeads[voiceIndex];
            while (head != kNoResultSlot && resultSlots[head].state == kSlotReady) {
                const size_t idx = head;
                head = resultSlots[idx].next;
                readyResults[(resultHead + readyCount) % resultCapacity] = idx;
                ++readyCount;
                options |= resultSlots[idx].result.options;
            }
            if (head == kNoResultSlot) streamTails[voiceIndex] = kNoResultSlot;
        } else {
            while (readyCount < resultLen) {
                const size_t idx = (resultHead + readyCount) % resultCapacity;
                if (resultSlots[idx].state != kSlotReady) break;
                ++readyCount;
                options |= resultSlots[idx].result.options;
            }
        }
        SignalResultReadyIfNeeded(options);
    }

    void PublishResult(size_t index, const XAPU_RESULT& result) noexcept {
        std::lock_guard lock(mutex);
        resultSlots[index].result = result;
        resultSlots[index].state = kSlotReady;
        ++totalResultsProduced;
        AdvanceReadyLocked(result.voiceIndex);
    }

    size_t ReserveResultSlot(const XAPU_RESULT& initialResult, uint8_t initialState) {
        std::lock_guard lock(mutex);
        // Every producer already owns a credit, so there is room.
        size_t slotIdx;
        if (unorderedResults) {
            slotIdx = freeResults.back();
            freeResults.pop_back();
            const uint32_t voice = initialResult.voiceIndex;
            auto& tail = streamTails[voice];
            if (tail == kNoResultSlot) streamHeads[voice] = slotIdx;
            else resultSlots[tail].next = slotIdx;
            tail = slotIdx;
        } else {
            slotIdx = (resultHead + resultLen) % resultCapacity;
        }
        auto& slot = resultSlots[slotIdx];
        slot.next = kNoResultSlot;
        if (initialState != kSlotPending) slot.result = initialResult;
        slot.state = initialState;
        ++resultLen;
        if (initialState == kSlotReady) {
            ++totalResultsProduced;
            AdvanceReadyLocked(initialResult.voiceIndex);
        }
        return slotIdx;
    }

    // Immutable / read-mostly session fields first (keeps std::make_shared control block
    // off the hot Session::mutex cache line).
    XAPU_CONNECT_CONFIG config{};
    void* sharedBuffer = nullptr;
    size_t sharedBufferBytes = 0;
    HANDLE resultReadyEvent = nullptr;
    std::unique_ptr<ResultSlot[]> resultSlots;
    size_t resultCapacity = 0u;
    std::vector<uint32_t> streamCredits;
    std::unique_ptr<std::mutex[]> submitLocks;
    const bool unorderedResults;
    std::vector<size_t> freeResults, readyResults, streamHeads, streamTails;
    std::unique_ptr<VoiceState[]> fastVoices;
    bool opusEnabled = false;
    bool asyncDecodeEnabled = true;
    bool tapOffloadToMixBus = false;
    std::atomic<bool> workersStarted{false};
    std::atomic<const audio::PcCompatAudioSharedHostV1*> sharedHost{nullptr};
    std::atomic<bool> sharedHostBoundPrimary{false};

    // Disconnect excludes new callers and waits for current API calls to leave.
    std::shared_mutex lifecycleMutex;
    bool closed = false;

    // Result ring synchronization (producer + consumer).
    alignas(64) std::mutex mutex;
    size_t resultHead = 0u;
    size_t resultLen  = 0u;
    size_t readyCount = 0u;
    uint64_t totalResultsProduced = 0u;

    // Per-output-slot ownership table (0xFF = free, 0..kDecodeWorkers-1 = owning lane).
    alignas(64) std::array<std::atomic<uint8_t>, kOutputSlotTableSize> outputSlotOwner{};

    // Global in-flight counter isolated from telemetry and result queue.
    alignas(64) std::atomic<uint32_t> totalInFlightJobs{0u};

    // Worker lanes (each cache-line aligned).
    std::array<DecodeLane, kDecodeWorkers> lanes{};

    // Sync-path and overflow-voice cold state.
    mutable std::shared_mutex voicesMutex;
    std::unordered_map<uint32_t, std::shared_ptr<VoiceState>> overflowVoices;
    std::mutex workersInitMutex;
    std::mutex syncScratchMutex;
    std::unique_ptr<float[]> syncDecodeScratch;

    // Telemetry counters on dedicated cache line.
    alignas(64) std::atomic<uint32_t> activeVoiceCount{0u};
    std::atomic<uint64_t> openStreamCalls{0u};
    std::atomic<uint64_t> commandsEnqueued{0u};
    std::atomic<uint64_t> decodeCalls{0u};
    std::atomic<uint64_t> packetsDecodedOk{0u};
    std::atomic<uint64_t> packetsFailed{0u};
    std::atomic<uint64_t> packetsNotImpl{0u};
    std::atomic<uint64_t> nonZeroRmsCount{0u};
    std::atomic<uint64_t> nonZeroStreamParamCount{0u};
    std::atomic<uint32_t> observedRatesMask{0u};
    std::atomic<uint32_t> observedFramesMask{0u};
};
#pragma warning(pop)

struct FastSessionSlot {
    XAPU_HANDLE handle = nullptr;
    std::shared_ptr<Session> session;
};

std::shared_mutex sessionsMutex;
std::array<FastSessionSlot, kFastSessionSlots> fastSessions{};
std::unordered_map<XAPU_HANDLE, std::shared_ptr<Session>> sessions;
uintptr_t nextToken = 1;

std::shared_ptr<Session> FindSession(XAPU_HANDLE handle) {
    if (!handle) {
        return nullptr;
    }
    const std::shared_lock lock(sessionsMutex);
    const uintptr_t raw = reinterpret_cast<uintptr_t>(handle);
    const size_t fastIdx = static_cast<size_t>((raw - 1u) % kFastSessionSlots);
    if (fastSessions[fastIdx].handle == handle) {
        return fastSessions[fastIdx].session;
    }
    const auto entry = sessions.find(handle);
    return (entry != sessions.end()) ? entry->second : nullptr;
}

void RefreshSharedHost(Session& session, bool force) noexcept {
    if (!force) {
        if (session.sharedHostBoundPrimary.load(std::memory_order_acquire)) {
            return;
        }
        const uint64_t opens = session.openStreamCalls.fetch_add(1u, std::memory_order_relaxed);
        if ((opens & 63u) != 0u) {
            return;
        }
    }
    const auto* resolved = audio::ResolveProcessSharedAudioHost();
    const auto* localHost = audio::ProcessSharedAudioHost::LocalInstance().GetAbiTable();
    session.sharedHost.store(resolved, std::memory_order_release);
    if (resolved && resolved != localHost) {
        session.sharedHostBoundPrimary.store(true, std::memory_order_release);
    }
}

pc_compat::audio_rt::AudioHotPerfTracker& XApuPerfTracker() noexcept {
    static pc_compat::audio_rt::AudioHotPerfTracker tracker("xapu.dll", "XApuEnqueue");
    return tracker;
}

// Keep SEH in a leaf with no C++ objects requiring unwinding.
bool copyBytes(void* destination, const void* source, size_t bytes) noexcept {
    if (bytes == 0) return true;
    if (!destination || !source) return false;
    __try {
        std::memmove(destination, source, bytes);
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool zeroBytes(void* destination, size_t bytes) noexcept {
    if (bytes == 0) return true;
    if (!destination) return false;
    __try {
        std::memset(destination, 0, bytes);
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

// Opus decoding is enabled by default unless PC_COMPAT_AUDIO_REAL_DSP is explicitly "0".
bool opusEnabled() noexcept {
    return !pc_compat::audio_rt::EnvVarEqualsZero(L"PC_COMPAT_AUDIO_REAL_DSP");
}

bool asyncDecodeEnabledFromEnv() noexcept {
    return !pc_compat::audio_rt::EnvVarEqualsZero(L"PC_COMPAT_XAPU_ASYNC_DECODE");
}

bool fitsSharedSlot(const Session& session, const void* ptr, size_t bytes,
                    size_t regionBegin, size_t regionEnd, size_t slotBytes) noexcept {
    const auto base = reinterpret_cast<uintptr_t>(session.sharedBuffer);
    const auto address = reinterpret_cast<uintptr_t>(ptr);
    if (!session.sharedBuffer || address < base || bytes == 0u) return false;

    const auto offset = address - base;
    const size_t end = std::min(regionEnd, session.sharedBufferBytes);
    if (offset < regionBegin || offset >= end || bytes > end - offset) return false;
    return bytes <= slotBytes - (offset - regionBegin) % slotBytes;
}

bool TryComputeSingleOutputSlotBit(const Session& session, const void* outputPtr, uint32_t outputBytes,
                                   uint32_t& outBit) noexcept {
    if (!session.sharedBuffer || outputBytes == 0u ||
        session.sharedBufferBytes <= audio::kXApuOutputRegionOffset) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(session.sharedBuffer);
    const auto addr = reinterpret_cast<uintptr_t>(outputPtr);
    if (addr < base + audio::kXApuOutputRegionOffset) {
        return false;
    }
    const size_t rel = addr - (base + audio::kXApuOutputRegionOffset);
    const size_t startSlot = rel / audio::kXApuOutputSlotStride;
    const size_t endSlot = (rel + static_cast<size_t>(outputBytes) - 1u) / audio::kXApuOutputSlotStride;
    if (startSlot != endSlot) {
        return false;
    }
    outBit = static_cast<uint32_t>(startSlot & (kOutputSlotTableSize - 1u));
    return true;
}

void WaitOutputSlotFree(Session& session, uint32_t bit) noexcept {
    for (;;) {
        const uint8_t owner = session.outputSlotOwner[bit].load(std::memory_order_acquire);
        if (owner == kOutputSlotFree) {
            return;
        }
        if (owner < kDecodeWorkers && session.workersStarted.load(std::memory_order_acquire)) {
            auto& lane = session.lanes[owner];
            std::unique_lock lk(lane.mutex);
            if (session.outputSlotOwner[bit].load(std::memory_order_acquire) != owner) {
                continue;
            }
            if (lane.count > 0u) {
                ++lane.drainWaiters;
                lane.drainCv.wait(lk, [&]() {
                    return session.outputSlotOwner[bit].load(std::memory_order_acquire) != owner ||
                           lane.count == 0u;
                });
                --lane.drainWaiters;
                continue;
            }
        }
        SwitchToThread();
    }
}

uint32_t ClaimOutputSlot(Session& session, uint32_t bit, uint32_t laneIdx) noexcept {
    const uint8_t desired = static_cast<uint8_t>(laneIdx);
    for (;;) {
        uint8_t expected = kOutputSlotFree;
        if (session.outputSlotOwner[bit].compare_exchange_strong(
                expected, desired, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return bit;
        }
        if (expected < kDecodeWorkers && session.workersStarted.load(std::memory_order_acquire)) {
            auto& lane = session.lanes[expected];
            std::unique_lock lk(lane.mutex);
            if (session.outputSlotOwner[bit].load(std::memory_order_acquire) != expected) {
                continue;
            }
            if (lane.count > 0u) {
                ++lane.drainWaiters;
                lane.drainCv.wait(lk, [&]() {
                    return session.outputSlotOwner[bit].load(std::memory_order_acquire) != expected ||
                           lane.count == 0u;
                });
                --lane.drainWaiters;
                continue;
            }
        }
        SwitchToThread();
    }
}

void ReleaseOutputSlot(Session& session, uint32_t bit) noexcept {
    if (bit < kOutputSlotTableSize) {
        session.outputSlotOwner[bit].store(kOutputSlotFree, std::memory_order_release);
    }
}

struct OutputSlotGuard {
    Session* session = nullptr;
    uint32_t bit = (std::numeric_limits<uint32_t>::max)();
    void Release() noexcept { session = nullptr; }
    ~OutputSlotGuard() noexcept {
        if (session) {
            ReleaseOutputSlot(*session, bit);
        }
    }
};

bool isValidOpusSampleRate(float rateFloat, uint32_t& outRate) noexcept {
    if (!std::isfinite(rateFloat)) {
        return false;
    }
    if (rateFloat == 8000.0f)  { outRate = 8000u;  return true; }
    if (rateFloat == 12000.0f) { outRate = 12000u; return true; }
    if (rateFloat == 16000.0f) { outRate = 16000u; return true; }
    if (rateFloat == 24000.0f) { outRate = 24000u; return true; }
    if (rateFloat == 48000.0f) { outRate = 48000u; return true; }
    return false;
}

bool isSupportedOpusFrameSamples(uint32_t frameSamples) noexcept {
    switch (frameSamples) {
    case 120u:
    case 160u:
    case 240u:
    case 320u:
    case 480u:
    case 640u:
    case 720u:
    case 960u:
    case 1440u:
    case 1920u:
    case 2880u:
        return true;
    default:
        return false;
    }
}

uint32_t rateMaskBit(float rateFloat) noexcept {
    if (rateFloat == 8000.0f)  return 1u << 0u;
    if (rateFloat == 12000.0f) return 1u << 1u;
    if (rateFloat == 16000.0f) return 1u << 2u;
    if (rateFloat == 24000.0f) return 1u << 3u;
    if (rateFloat == 48000.0f) return 1u << 4u;
    return 1u << 5u;
}

uint32_t frameMaskBit(uint32_t frameSamples) noexcept {
    switch (frameSamples) {
    case 120u:  return 1u << 0u;
    case 240u:  return 1u << 1u;
    case 480u:  return 1u << 2u;
    case 960u:  return 1u << 3u;
    case 1920u: return 1u << 4u;
    case 2880u: return 1u << 5u;
    default:    return 1u << 6u;
    }
}

bool shouldLogDecodeTelemetry(uint64_t count) noexcept {
    return count == 1u || count == 2u || count == 4u || count == 8u ||
           count == 64u || count == 512u || count == 4096u ||
           (count > 4096u && (count & (count - 1u)) == 0u);
}

void recordDecodeTelemetry(Session& session, const XAPU_DECODE_COMMAND& decode, HRESULT status, bool nonZeroRms) noexcept {
    const uint64_t count = session.decodeCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const uint32_t rBit = rateMaskBit(decode.sampleRateOrPitch);
    if ((session.observedRatesMask.load(std::memory_order_relaxed) & rBit) == 0u) {
        session.observedRatesMask.fetch_or(rBit, std::memory_order_relaxed);
    }
    const uint32_t fBit = frameMaskBit(decode.frameSamples);
    if ((session.observedFramesMask.load(std::memory_order_relaxed) & fBit) == 0u) {
        session.observedFramesMask.fetch_or(fBit, std::memory_order_relaxed);
    }
    if (decode.streamParam != 0u) {
        session.nonZeroStreamParamCount.fetch_add(1u, std::memory_order_relaxed);
    }
    if (status == E_NOTIMPL) {
        session.packetsNotImpl.fetch_add(1u, std::memory_order_relaxed);
    } else if (SUCCEEDED(status)) {
        session.packetsDecodedOk.fetch_add(1u, std::memory_order_relaxed);
        if (nonZeroRms) {
            session.nonZeroRmsCount.fetch_add(1u, std::memory_order_relaxed);
        }
    } else {
        session.packetsFailed.fetch_add(1u, std::memory_order_relaxed);
    }
    if (shouldLogDecodeTelemetry(count) && pc_compat::audio_rt::AudioTraceEnabled()) {
        pc_compat::Trace(
            "[pc_compat] AUDIO xapu.dll XApuDecodeTelemetry count=%llu ok=%llu fail=%llu notImpl=%llu "
            "nonZeroRms=%llu streamParamNonZero=%llu ratesMask=0x%X framesMask=0x%X "
            "lastRate=%.1f lastFrames=%u lastStreamParam=0x%X lastHr=0x%08lX\n",
            static_cast<unsigned long long>(count),
            static_cast<unsigned long long>(session.packetsDecodedOk.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(session.packetsFailed.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(session.packetsNotImpl.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(session.nonZeroRmsCount.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(session.nonZeroStreamParamCount.load(std::memory_order_relaxed)),
            session.observedRatesMask.load(std::memory_order_relaxed),
            session.observedFramesMask.load(std::memory_order_relaxed),
            static_cast<double>(decode.sampleRateOrPitch),
            decode.frameSamples,
            decode.streamParam,
            static_cast<unsigned long>(status));
    }
}

// Single-pass SEH-protected SSE2 sanitize + copy + RMS check (halves memory traffic vs in-place sanitize + memmove).
bool SanitizeAndCopyFloatBuffer(void* dstRaw, const float* src, size_t totalSamples, bool& outNonZeroRms) noexcept {
    outNonZeroRms = false;
    if (totalSamples == 0u) {
        return true;
    }
    if (!dstRaw || !src) {
        return false;
    }
    __try {
        auto* const dst = static_cast<float*>(dstRaw);
        const __m128 signMask = _mm_set1_ps(-0.0f);
        const __m128 maxFinite = _mm_set1_ps(3.402823466e+38f);
        const __m128 minNormal = _mm_set1_ps(1e-20f);
        const __m128 clampLo = _mm_set1_ps(-65535.0f);
        const __m128 clampHi = _mm_set1_ps(65535.0f);
        __m128 sumSq4 = _mm_setzero_ps();
        size_t i = 0u;
        for (; i + 4u <= totalSamples; i += 4u) {
            const __m128 v = _mm_loadu_ps(src + i);
            const __m128 av = _mm_andnot_ps(signMask, v);
            const __m128 keep = _mm_and_ps(_mm_cmple_ps(av, maxFinite), _mm_cmpge_ps(av, minNormal));
            const __m128 clean = _mm_min_ps(_mm_max_ps(_mm_and_ps(v, keep), clampLo), clampHi);
            _mm_storeu_ps(dst + i, clean);
            sumSq4 = _mm_add_ps(sumSq4, _mm_mul_ps(clean, clean));
        }
        alignas(16) float lanes[4]{};
        _mm_store_ps(lanes, sumSq4);
        double sumSq = static_cast<double>(lanes[0]) + static_cast<double>(lanes[1]) +
                       static_cast<double>(lanes[2]) + static_cast<double>(lanes[3]);
        for (; i < totalSamples; ++i) {
            float v = src[i];
            if (!std::isfinite(v) || std::fabs(v) < 1e-20f) {
                v = 0.0f;
            } else if (v > 65535.0f) {
                v = 65535.0f;
            } else if (v < -65535.0f) {
                v = -65535.0f;
            }
            dst[i] = v;
            sumSq += static_cast<double>(v) * static_cast<double>(v);
        }
        outNonZeroRms = (sumSq / static_cast<double>(totalSamples)) > 1e-12;
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
        GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

HRESULT executeValidatedOpusDecode(Session& session,
                                   VoiceState& voice,
                                   uint64_t expectedGen,
                                   uint32_t sampleRate,
                                   uint32_t channels,
                                   const uint8_t* inputData,
                                   const XAPU_DECODE_COMMAND& decode,
                                   float* outFloatScratch,
                                   XAPU_RESULT& result,
                                   bool& outNonZeroRms) {
    outNonZeroRms = false;
    result.outputPtr = decode.outputPtr;
    result.outputBytes = decode.outputBytes;
    result.outputFrameCount = 0u;
    result.currentPitch = decode.sampleRateOrPitch;
    result.inputDataLength = decode.inputBytes;
    result.inputData = decode.inputPtr;
    auto failWithSilence = [&](HRESULT hr) noexcept -> HRESULT {
        if (!zeroBytes(decode.outputPtr, decode.outputBytes)) {
            result.outputBytes = 0u;
            return E_INVALIDARG;
        }
        return hr;
    };

    // Verify output pages are writable BEFORE advancing Opus decoder state (exclusive slot ownership is held here).
    if (!pc_compat::audio_rt::ProbeWritablePages(decode.outputPtr, decode.outputBytes)) {
        result.outputBytes = 0u;
        return E_INVALIDARG;
    }

    const std::lock_guard voiceLock(voice.mutex);
    if (!voice.open || voice.generation != expectedGen || voice.channels != channels) {
        return failWithSilence(HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
    }

    auto& decSlot = (channels == 1u) ? voice.monoDecoder : voice.stereoDecoder;
    auto& rateSlot = (channels == 1u) ? voice.monoSampleRate : voice.stereoSampleRate;
    auto& needsReset = (channels == 1u) ? voice.monoNeedsReset : voice.stereoNeedsReset;
    if (!decSlot) {
        decSlot = std::make_unique<audio::OpusStreamDecoder>();
    }
    if (!decSlot->IsInitialized() || rateSlot != sampleRate) {
        const audio::AudioStatus initSt = decSlot->Initialize(sampleRate, channels);
        if (!audio::Succeeded(initSt)) {
            return failWithSilence(initSt == audio::AudioStatus::OutOfMemory ? E_OUTOFMEMORY : E_FAIL);
        }
        rateSlot = sampleRate;
        needsReset = false;
    } else if (needsReset) {
        const audio::AudioStatus resetSt = decSlot->Reset();
        if (!audio::Succeeded(resetSt)) {
            return failWithSilence(E_FAIL);
        }
        needsReset = false;
    }
    voice.sampleRate = sampleRate;

    uint32_t decodedFrames = 0u;
    const audio::AudioStatus decSt = decSlot->DecodeFloat(
        inputData, decode.inputBytes, outFloatScratch, decode.frameSamples, decodedFrames, false);
    if (!audio::Succeeded(decSt)) {
        return failWithSilence(E_INVALIDARG);
    }
    if (decodedFrames != decode.frameSamples) {
        return failWithSilence(E_FAIL);
    }

    // Honor Scarlett XAPU_DECODE_COMMAND.streamParam (Opus pre-skip / seek discard in frames).
    if (decode.streamParam > 0u) {
        const uint64_t sumSkip = static_cast<uint64_t>(voice.pendingSkipFrames) + decode.streamParam;
        voice.pendingSkipFrames = static_cast<uint32_t>(
            (std::min<uint64_t>)(sumSkip, static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())));
    }
    const uint32_t skipFrames = (std::min<uint32_t>)(voice.pendingSkipFrames, decodedFrames);
    voice.pendingSkipFrames -= skipFrames;
    const uint32_t emitFrames = decodedFrames - skipFrames;
    const uint32_t emitBytes = emitFrames * channels * static_cast<uint32_t>(sizeof(float));
    const float* const emitPtr = outFloatScratch + static_cast<size_t>(skipFrames) * channels;

    const size_t emitSamples = static_cast<size_t>(emitFrames) * channels;
    if (emitBytes > 0u && !SanitizeAndCopyFloatBuffer(decode.outputPtr, emitPtr, emitSamples, outNonZeroRms)) {
        result.outputBytes = 0u;
        return E_INVALIDARG;
    }
    if (decode.outputBytes > emitBytes) {
        if (!zeroBytes(static_cast<uint8_t*>(decode.outputPtr) + emitBytes, decode.outputBytes - emitBytes)) {
            result.outputBytes = 0u;
            return E_INVALIDARG;
        }
    }
    result.outputFrameCount = emitFrames;
    result.outputBytes = emitBytes;

    if (const auto* sharedHost = session.sharedHost.load(std::memory_order_acquire)) {
        if (sharedHost->ReportSubsystemActivity) {
            sharedHost->ReportSubsystemActivity(
                audio::PcCompatAudioSubsysXApu,
                emitFrames,
                outNonZeroRms ? emitFrames : 0u,
                session.activeVoiceCount.load(std::memory_order_relaxed));
        }
        if (session.tapOffloadToMixBus && sharedHost->CreatePcmStream && sharedHost->PushPcmStreamFloat) {
            if (voice.tapStream == audio::kInvalidPcmStreamHandle) {
                voice.tapStream = sharedHost->CreatePcmStream(
                    sampleRate, channels, static_cast<uint32_t>(audio::MixBusId::Voice), 48000u, 1.0f);
            }
            if (voice.tapStream != audio::kInvalidPcmStreamHandle && emitFrames > 0u) {
                (void)sharedHost->PushPcmStreamFloat(
                    voice.tapStream, static_cast<const float*>(decode.outputPtr), emitFrames);
            }
        }
    }
    return S_OK;
}

void WorkerLoop(Session* session, uint32_t laneIdx) noexcept {
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    auto& lane = session->lanes[laneIdx];
    float* const decodeScratch = lane.decodeScratch.get();
    bool hasCompletedPrev = false;
    for (;;) {
        DecodeJob* jobPtr = nullptr;
        std::shared_ptr<VoiceState> prevOwnerToDrop;
        {
            std::unique_lock lk(lane.mutex);
            if (hasCompletedPrev) {
                auto& doneJob = lane.ring[lane.head];
                prevOwnerToDrop = std::move(doneJob.voiceOwner);
                VoiceState* const doneVoice = doneJob.voicePtr;
                doneJob.voicePtr = nullptr;
                lane.head = (lane.head + 1u) & (kLaneJobQueueCapacity - 1u);
                --lane.count;
                doneVoice->inFlightJobs.fetch_sub(1u, std::memory_order_acq_rel);
                lane.inFlight.fetch_sub(1u, std::memory_order_acq_rel);
                session->totalInFlightJobs.fetch_sub(1u, std::memory_order_acq_rel);
                if (lane.drainWaiters > 0u) {
                    lane.drainCv.notify_all();
                }
                hasCompletedPrev = false;
            }
            if (lane.count == 0u) {
                if (lane.stopping) {
                    return;
                }
                lane.waitingForJob = true;
                lane.jobCv.wait(lk, [&]() { return lane.stopping || lane.count > 0u; });
                lane.waitingForJob = false;
                if (lane.stopping && lane.count == 0u) {
                    return;
                }
            }
            jobPtr = &lane.ring[lane.head];
        }
        prevOwnerToDrop.reset();

        const DecodeJob& job = *jobPtr;
        XAPU_RESULT completed{};
        completed.opcode = XAPU_CMD_DECODE_PACKET;
        completed.voiceIndex = job.voiceIndex;
        completed.sequence = job.cmdId.sequence;
        completed.options = job.cmdId.options;
        completed.context = job.cmdId.context;
        completed.outputPtr = job.decode.outputPtr;
        completed.outputBytes = job.decode.outputBytes;
        completed.currentPitch = job.decode.sampleRateOrPitch;
        completed.inputDataLength = job.decode.inputBytes;
        completed.inputData = job.decode.inputPtr;
        bool nonZeroRms = false;
        try {
            completed.errorCode = executeValidatedOpusDecode(
                *session, *job.voicePtr, job.voiceGen, job.sampleRate, job.channels,
                job.inputCopy, job.decode, decodeScratch, completed, nonZeroRms);
        } catch (const std::bad_alloc&) {
            (void)zeroBytes(job.decode.outputPtr, job.decode.outputBytes);
            completed.errorCode = E_OUTOFMEMORY;
        }
        recordDecodeTelemetry(*session, job.decode, completed.errorCode, nonZeroRms);

        ReleaseOutputSlot(*session, job.outputSlotBit);

        session->PublishResult(job.resultSlotIdx, completed);

        hasCompletedPrev = true;
    }
}

struct TelemetryPending {
    bool valid = false;
    XAPU_DECODE_COMMAND decode{};
    HRESULT status = S_OK;
    bool nonZeroRms = false;
};

HRESULT enqueueOpusDecode(Session& session,
                          const void* input,
                          const XAPU_DECODE_COMMAND* prefetchedDecode,
                          XAPU_RESULT& result,
                          bool& outPushedResult,
                          TelemetryPending& outTelemetry) {
    XAPU_DECODE_COMMAND decode{};
    if (prefetchedDecode) {
        decode = *prefetchedDecode;
    } else if (!copyBytes(&decode, input, sizeof(decode))) {
        return E_INVALIDARG;
    }

    result.outputPtr = decode.outputPtr;
    result.outputBytes = 0u;
    result.outputFrameCount = 0u;
    result.currentPitch = decode.sampleRateOrPitch;
    result.inputDataLength = decode.inputBytes;
    result.inputData = decode.inputPtr;
    const size_t outputSlotStride = (decode.outputBytes > audio::kXApuOutputSlotStride &&
                                     session.sharedBufferBytes > audio::kXApuOutputRegionOffset)
        ? (session.sharedBufferBytes - audio::kXApuOutputRegionOffset)
        : audio::kXApuOutputSlotStride;
    if (!fitsSharedSlot(session, decode.outputPtr, decode.outputBytes, audio::kXApuOutputRegionOffset,
                        session.sharedBufferBytes, outputSlotStride) ||
        reinterpret_cast<uintptr_t>(decode.outputPtr) % alignof(float) != 0u ||
        decode.outputBytes % sizeof(float) != 0u) {
        result.errorCode = E_INVALIDARG;
        outTelemetry = {true, decode, E_INVALIDARG, false};
        return S_OK;
    }

    result.outputBytes = decode.outputBytes;
    auto failWithSilence = [&](HRESULT hr) noexcept -> HRESULT {
        uint32_t failSlotBit = 0u;
        if (TryComputeSingleOutputSlotBit(session, decode.outputPtr, decode.outputBytes, failSlotBit)) {
            WaitOutputSlotFree(session, failSlotBit);
        } else if (session.totalInFlightJobs.load(std::memory_order_acquire) > 0u) {
            session.DrainAllLanes();
        }
        if (!zeroBytes(decode.outputPtr, decode.outputBytes)) {
            result.outputBytes = 0u;
            hr = E_INVALIDARG;
        }
        result.errorCode = hr;
        outTelemetry = {true, decode, hr, false};
        return S_OK;
    };

    VoiceHandle vh = session.FindVoice(result.voiceIndex);
    if (!vh) {
        return failWithSilence(HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
    }
    const uint64_t meta = vh.ptr->meta.load(std::memory_order_acquire);
    if (!UnpackVoiceOpen(meta)) {
        return failWithSilence(HRESULT_FROM_WIN32(ERROR_INVALID_STATE));
    }
    const uint32_t channels = UnpackVoiceChannels(meta);
    const uint64_t voiceGen = UnpackVoiceGeneration(meta);

    uint32_t sampleRate = 0u;
    if (!isValidOpusSampleRate(decode.sampleRateOrPitch, sampleRate) ||
        !isSupportedOpusFrameSamples(decode.frameSamples)) {
        return failWithSilence(E_NOTIMPL);
    }

    const uint32_t expectedBytes = decode.frameSamples * channels * static_cast<uint32_t>(sizeof(float));
    if (decode.outputBytes < expectedBytes ||
        !fitsSharedSlot(session, decode.inputPtr, decode.inputBytes, 0u, audio::kXApuOutputRegionOffset,
                        audio::kXApuInputSlotStride)) {
        return failWithSilence(E_INVALIDARG);
    }

    uint8_t inputCopy[audio::kXApuInputSlotStride];
    if (!copyBytes(inputCopy, decode.inputPtr, decode.inputBytes)) {
        return failWithSilence(E_INVALIDARG);
    }

    audio::OpusPacketInfo packet{};
    if (!audio::InspectOpusPacket(inputCopy, decode.inputBytes, sampleRate, packet)) {
        return failWithSilence(E_INVALIDARG);
    }
    if (packet.totalSamples != decode.frameSamples) {
        return failWithSilence(E_NOTIMPL);
    }

    uint32_t outSlotBit = (std::numeric_limits<uint32_t>::max)();
    if (session.asyncDecodeEnabled &&
        TryComputeSingleOutputSlotBit(session, decode.outputPtr, decode.outputBytes, outSlotBit)) {
        session.EnsureWorkersStarted();
        const uint32_t laneIdx = LaneForVoice(result.voiceIndex);
        const uint32_t claimedBit = ClaimOutputSlot(session, outSlotBit, laneIdx);
        OutputSlotGuard slotGuard{&session, claimedBit};
        auto& lane = session.lanes[laneIdx];

        const size_t slotIdx = session.ReserveResultSlot(result, kSlotPending);
        bool shouldNotify = false;
        {
            std::unique_lock lk(lane.mutex);
            if (lane.count >= kLaneJobQueueCapacity) {
                ++lane.drainWaiters;
                lane.drainCv.wait(lk, [&]() {
                    return lane.count < kLaneJobQueueCapacity || lane.stopping;
                });
                --lane.drainWaiters;
            }
            const size_t tailIdx = (lane.head + lane.count) & (kLaneJobQueueCapacity - 1u);
            auto& dst = lane.ring[tailIdx];
            dst.resultSlotIdx = slotIdx;
            dst.voiceIndex = result.voiceIndex;
            dst.cmdId.opcode = result.opcode;
            dst.cmdId.voiceIndex = result.voiceIndex;
            dst.cmdId.sequence = result.sequence;
            dst.cmdId.options = result.options;
            dst.cmdId.context = result.context;
            dst.sampleRate = sampleRate;
            dst.channels = channels;
            dst.outputSlotBit = claimedBit;
            dst.voiceGen = voiceGen;
            dst.voicePtr = vh.ptr;
            dst.voiceOwner = std::move(vh.owner);
            dst.decode = decode;
            std::memcpy(dst.inputCopy, inputCopy, decode.inputBytes);
            ++lane.count;
            vh.ptr->inFlightJobs.fetch_add(1u, std::memory_order_acq_rel);
            lane.inFlight.fetch_add(1u, std::memory_order_acq_rel);
            session.totalInFlightJobs.fetch_add(1u, std::memory_order_acq_rel);
            shouldNotify = lane.waitingForJob;
            slotGuard.Release();
        }
        if (shouldNotify) {
            lane.jobCv.notify_one();
        }
        outPushedResult = true;
        return S_OK;
    }

    if (session.totalInFlightJobs.load(std::memory_order_acquire) > 0u) {
        session.DrainAllLanes();
    }
    bool nonZeroRms = false;
    {
        std::lock_guard scratchLock(session.syncScratchMutex);
        if (!session.syncDecodeScratch) {
            session.syncDecodeScratch = std::make_unique<float[]>(kOpusDecodeScratchFloats);
        }
        result.errorCode = executeValidatedOpusDecode(
            session, *vh.ptr, voiceGen, sampleRate, channels, inputCopy, decode,
            session.syncDecodeScratch.get(), result, nonZeroRms);
    }
    outTelemetry = {true, decode, result.errorCode, nonZeroRms};
    return S_OK;
}

// The processing-buffer layout is specified by GDKX: two 960-frame
// input blocks followed by a single maxFrameCountPerOutput output block.
constexpr uint32_t kConvertInputCapacity = 1920u;

bool SharedAlignedRange(const Session& s, const void* ptr, size_t bytes) noexcept {
    if (!ptr || !s.sharedBuffer) return false;
    const auto base = reinterpret_cast<uintptr_t>(s.sharedBuffer);
    const auto p = reinterpret_cast<uintptr_t>(ptr);
    return !(p & 15u) && p >= base && p - base <= s.sharedBufferBytes &&
           bytes <= s.sharedBufferBytes - (p - base);
}

bool Overlaps(const void* a, size_t na, const void* b, size_t nb) noexcept {
    const auto x = reinterpret_cast<uintptr_t>(a);
    const auto y = reinterpret_cast<uintptr_t>(b);
    return na && nb && (x <= y ? y - x < na : x - y < nb);
}

bool ValidPitch(float pitch) noexcept {
    return std::isfinite(pitch) && pitch >= 0.125f && pitch <= 8.0f;
}

void ResetConverter(VoiceState& v) noexcept {
    v.converterInputFrames = 0;
    v.converterOutputFrames = 0;
    v.converterPosition = 0.0;
    v.currentPitch = v.startPitch;
    v.previousInput = {};
    v.hasPreviousInput = false;
}

HRESULT processConvert(Session& s, VoiceState& v, const XAPU_DECODE_COMMAND& cmd,
                       XAPU_RESULT& result) {
    const uint32_t ch = v.channels;
    const uint32_t block = s.config.reserved0;
    const uint32_t outputBytes = block * ch * 4u;
    const bool planarIn = (s.config.flags & XAPU_CONNECT_OPT_DEINTERLEAVED_INPUT) != 0u;
    const bool planarOut = (s.config.flags & XAPU_CONNECT_OPT_DEINTERLEAVED_OUTPUT) != 0u;
    const bool flush = (cmd.options & XAPU_CMD_OPT_FLUSH) != 0u;
    const bool opus = s.config.codecOrVersion == 2u;
    result.inputData = cmd.inputPtr;
    result.inputDataLength = cmd.inputBytes;
    result.outputPtr = cmd.outputPtr;
    result.currentPitch = v.currentPitch;
    if (!ValidPitch(cmd.sampleRateOrPitch) || !std::isfinite(cmd.pitchRampRate) ||
        cmd.pitchRampRate < 0.0f || (cmd.outputBytes & 15u)) return E_INVALIDARG;
    if (cmd.outputBytes < outputBytes) return XAPU_E_BUFFER_TOO_SMALL;
    if (!SharedAlignedRange(s, cmd.outputPtr, cmd.outputBytes) ||
        !pc_compat::audio_rt::ProbeWritablePages(cmd.outputPtr, outputBytes) ||
        !pc_compat::audio_rt::ProbeWritablePages(v.processingBuffer, v.processingBytes) ||
        Overlaps(cmd.outputPtr, outputBytes, v.processingBuffer, v.processingBytes)) return E_INVALIDARG;
    if (cmd.inputBytes && (!SharedAlignedRange(s, cmd.inputPtr, cmd.inputBytes) ||
        Overlaps(cmd.inputPtr, cmd.inputBytes, v.processingBuffer, v.processingBytes) ||
        Overlaps(cmd.inputPtr, cmd.inputBytes, cmd.outputPtr, outputBytes))) return E_INVALIDARG;

    std::array<float, 960u * 2u> scratch{};
    uint32_t frames = 0u;
    uint32_t first = 0u;
    if (cmd.inputBytes) {
        if (opus) {
            std::array<uint8_t, 1280u> packet{};
            audio::OpusPacketInfo info{};
            if (cmd.inputBytes > packet.size() ||
                !copyBytes(packet.data(), cmd.inputPtr, cmd.inputBytes) ||
                !audio::InspectOpusPacket(packet.data(), cmd.inputBytes, audio::kDefaultSampleRate, info) ||
                info.totalSamples > 960u || !info.totalSamples) return XAPU_E_BAD_OPUS_PACKET;
            if (cmd.streamParam > info.totalSamples) return E_INVALIDARG;
            first = cmd.streamParam;
            frames = std::min(info.totalSamples - first, cmd.frameSamples);
            if (frames > kConvertInputCapacity - v.converterInputFrames) return XAPU_E_BUFFER_TOO_SMALL;
            auto& decoder = ch == 1u ? v.monoDecoder : v.stereoDecoder;
            uint32_t decoded = 0;
            if (!decoder || !audio::Succeeded(decoder->DecodeFloat(
                    packet.data(), cmd.inputBytes, scratch.data(), info.totalSamples, decoded)) ||
                decoded != info.totalSamples) return XAPU_E_BAD_OPUS_PACKET;
        } else {
            frames = cmd.frameSamples;
            const uint32_t multiple = ch == 2u && !planarIn ? 8u : 4u;
            if (frames < multiple || frames > 960u || frames % multiple ||
                cmd.streamParam || cmd.inputBytes != frames * ch * 4u) return E_INVALIDARG;
            if (frames > kConvertInputCapacity - v.converterInputFrames) return XAPU_E_BUFFER_TOO_SMALL;
            if (!copyBytes(scratch.data(), cmd.inputPtr, cmd.inputBytes)) return E_INVALIDARG;
        }
    }
    float* input = v.processingBuffer;
    float* output = input + kConvertInputCapacity * ch;
    for (uint32_t f = 0; f < frames; ++f) {
        for (uint32_t c = 0; c < ch; ++c) {
            const size_t index = !opus && planarIn ? size_t(c) * frames + f : size_t(first + f) * ch + c;
            input[size_t(v.converterInputFrames + f) * ch + c] = audio::dsp::Sanitize(scratch[index]);
        }
    }
    v.converterInputFrames += frames;
    auto canProduce = [&]() noexcept {
        const auto i = static_cast<uint32_t>(v.converterPosition);
        return i < v.converterInputFrames &&
            (flush || v.converterPosition == static_cast<double>(i) || i + 2u < v.converterInputFrames);
    };
    while (v.converterOutputFrames < block && canProduce()) {
        const auto i = static_cast<uint32_t>(v.converterPosition);
        const float frac = static_cast<float>(v.converterPosition - i);
        for (uint32_t c = 0; c < ch; ++c) {
            const float y1 = input[size_t(i) * ch + c];
            float value = y1;
            if (frac != 0.0f) {
                const float y0 = i ? input[size_t(i - 1u) * ch + c] :
                    (v.hasPreviousInput ? v.previousInput[c] : y1);
                const float y2 = input[size_t(std::min(i + 1u, v.converterInputFrames - 1u)) * ch + c];
                const float y3 = input[size_t(std::min(i + 2u, v.converterInputFrames - 1u)) * ch + c];
                value = audio::dsp::Hermite4(y0, y1, y2, y3, frac);
            }
            output[size_t(v.converterOutputFrames) * ch + c] = value;
        }
        ++v.converterOutputFrames;
        v.converterPosition += v.currentPitch;
        const float delta = cmd.sampleRateOrPitch - v.currentPitch;
        v.currentPitch += std::clamp(delta, -cmd.pitchRampRate, cmd.pitchRampRate);
    }
    const uint32_t consumed = std::min(static_cast<uint32_t>(v.converterPosition), v.converterInputFrames);
    if (consumed) {
        for (uint32_t c = 0; c < ch; ++c)
            v.previousInput[c] = input[size_t(consumed - 1u) * ch + c];
        v.hasPreviousInput = true;
        v.converterInputFrames -= consumed;
        v.converterPosition -= consumed;
        std::memmove(input, input + size_t(consumed) * ch, size_t(v.converterInputFrames) * ch * sizeof(float));
    }
    if (v.converterOutputFrames == block || (flush && v.converterOutputFrames)) {
        const uint32_t count = v.converterOutputFrames;
        auto* dst = static_cast<float*>(cmd.outputPtr);
        if (planarOut && ch == 2u) {
            for (uint32_t f = 0; f < count; ++f) {
                dst[f] = output[size_t(f) * 2u];
                dst[block + f] = output[size_t(f) * 2u + 1u];
            }
        } else {
            std::memcpy(dst, output, size_t(count) * ch * sizeof(float));
        }
        result.outputFrameCount = count;
        result.outputBytes = count * ch * 4u;
        result.state |= XAPU_STATE_OUTPUT_READY;
        v.converterOutputFrames = 0;
    }
    result.state |= canProduce() ? XAPU_STATE_MORE_OUTPUT_AVAILABLE : XAPU_STATE_NEED_MORE_INPUT;
    if (v.converterInputFrames == kConvertInputCapacity) result.state |= XAPU_STATE_OUTPUT_SATURATION;
    if (opus) {
        result.stateData = uint64_t(v.converterOutputFrames) |
            (uint64_t(consumed) << 16u) | (uint64_t(v.converterInputFrames) << 48u);
    }
    result.currentPitch = v.currentPitch;
    return S_OK;
}

HRESULT enqueueConvert(Session& s, const void* input, XAPU_RESULT& result) {
    if (result.opcode == XAPU_CMD_OPEN_STREAM) {
        XAPU_ACTIVATE_COMMAND cmd{};
        if (!copyBytes(&cmd, input, sizeof(cmd))) return E_INVALIDARG;
        const uint32_t ch = cmd.channelCount;
        if (ch < 1u || ch > 2u || cmd.initializeDataLength || cmd.initializeData ||
            !ValidPitch(cmd.startPitch) || (cmd.processingBufferLength & 15u)) {
            result.errorCode = E_INVALIDARG;
            return S_OK;
        }
        const uint32_t required = (kConvertInputCapacity + s.config.reserved0) * ch * 4u;
        if (cmd.processingBufferLength < required) {
            result.errorCode = XAPU_E_BUFFER_TOO_SMALL;
            return S_OK;
        }
        if (!SharedAlignedRange(s, cmd.processingBuffer, cmd.processingBufferLength) ||
            !pc_compat::audio_rt::ProbeWritablePages(cmd.processingBuffer, required)) {
            result.errorCode = E_INVALIDARG;
            return S_OK;
        }
        auto vh = s.GetOrCreateVoice(result.voiceIndex);
        auto& v = *vh.ptr;
        std::lock_guard lock(v.mutex);
        if (v.open) { result.errorCode = XAPU_E_ALREADY_ACTIVE; return S_OK; }
        if (s.config.codecOrVersion == 2u) {
            auto decoder = std::make_unique<audio::OpusStreamDecoder>();
            const auto st = decoder->Initialize(audio::kDefaultSampleRate, ch);
            if (!audio::Succeeded(st)) {
                result.errorCode = st == audio::AudioStatus::OutOfMemory ? E_OUTOFMEMORY : XAPU_E_PROCESSING_ERROR;
                return S_OK;
            }
            (ch == 1u ? v.monoDecoder : v.stereoDecoder) = std::move(decoder);
        }
        if (!s.TryAcquireVoice()) {
            v.monoDecoder.reset();
            v.stereoDecoder.reset();
            result.errorCode = XAPU_E_NO_DEVICE_RESOURCES;
            return S_OK;
        }
        v.channels = ch;
        v.processingBuffer = static_cast<float*>(cmd.processingBuffer);
        v.processingBytes = required;
        v.startPitch = cmd.startPitch;
        ResetConverter(v);
        v.open = true;
        ++v.generation;
        v.meta.store(PackVoiceMeta(true, ch, v.generation), std::memory_order_release);
        return S_OK;
    }
    if (result.opcode != XAPU_CMD_CLOSE_STREAM && result.opcode != XAPU_CMD_RESET_STREAM &&
        result.opcode != XAPU_CMD_DECODE_PACKET) {
        result.errorCode = XAPU_E_INVALID_COMMAND;
        return S_OK;
    }
    auto vh = s.FindVoice(result.voiceIndex);
    if (!vh) { result.errorCode = HRESULT_FROM_WIN32(ERROR_INVALID_STATE); return S_OK; }
    auto& v = *vh.ptr;
    std::lock_guard lock(v.mutex);
    if (!v.open) { result.errorCode = HRESULT_FROM_WIN32(ERROR_INVALID_STATE); return S_OK; }
    switch (result.opcode) {
    case XAPU_CMD_CLOSE_STREAM:
        v.open = false;
        v.processingBuffer = nullptr;
        v.processingBytes = 0;
        v.monoDecoder.reset();
        v.stereoDecoder.reset();
        ResetConverter(v);
        ++v.generation;
        v.meta.store(PackVoiceMeta(false, 0u, v.generation), std::memory_order_release);
        s.ReleaseVoice();
        break;
    case XAPU_CMD_RESET_STREAM: {
        if (!(result.options & XAPU_CMD_OPT_DECODER) || s.config.codecOrVersion == 3u) ResetConverter(v);
        auto& decoder = v.channels == 1u ? v.monoDecoder : v.stereoDecoder;
        if (decoder && !audio::Succeeded(decoder->Reset())) result.errorCode = XAPU_E_PROCESSING_ERROR;
        break;
    }
    case XAPU_CMD_DECODE_PACKET: {
        XAPU_DECODE_COMMAND cmd{};
        if (!copyBytes(&cmd, input, sizeof(cmd))) return E_INVALIDARG;
        result.errorCode = processConvert(s, v, cmd, result);
        break;
    }
    }
    return S_OK;
}

HRESULT enqueueOpus(Session& session,
                    const void* input,
                    const uint8_t* prefetchedCmd64,
                    XAPU_RESULT& result,
                    bool& outPushedResult,
                    bool& outFastSkipped,
                    TelemetryPending& outTelemetry) {
    switch (result.opcode) {
    case XAPU_CMD_OPEN_STREAM: {
        uint32_t channels = 0;
        if (prefetchedCmd64) {
            std::memcpy(&channels, prefetchedCmd64 + 0x18u, sizeof(channels));
        } else {
            const auto* raw = static_cast<const uint8_t*>(input);
            if (!copyBytes(&channels, raw + 0x18u, sizeof(channels))) return E_INVALIDARG;
        }
        if (session.config.codecOrVersion != 1u || channels < 1u || channels > 2u) {
            result.errorCode = E_NOTIMPL;
            break;
        }
        // Only retry AcpHal discovery if not yet bound to the primary host (zero PEB loader lock on steady-state opens).
        RefreshSharedHost(session, false);

        VoiceHandle vh = session.GetOrCreateVoice(result.voiceIndex);
        auto& voice = *vh.ptr;
        session.DrainVoiceIfInFlight(voice, result.voiceIndex);
        const std::lock_guard vlock(voice.mutex);

        if (voice.tapStream != audio::kInvalidPcmStreamHandle) {
            if (const auto* host = session.sharedHost.load(std::memory_order_acquire);
                host && host->DestroyPcmStream) {
                (void)host->DestroyPcmStream(voice.tapStream);
            }
            voice.tapStream = audio::kInvalidPcmStreamHandle;
        }
        const bool wasOpen = voice.open;
        if (!wasOpen && !session.TryAcquireVoice()) { result.errorCode = XAPU_E_NO_DEVICE_RESOURCES; break; }
        voice.open = true;
        voice.channels = channels;
        voice.sampleRate = audio::kDefaultSampleRate;
        voice.pendingSkipFrames = 0u;
        if (channels == 1u) {
            voice.monoNeedsReset = true;
        } else {
            voice.stereoNeedsReset = true;
        }
        ++voice.generation;
        voice.meta.store(PackVoiceMeta(true, channels, voice.generation), std::memory_order_release);
        result.errorCode = S_OK;
        break;
    }
    case XAPU_CMD_CLOSE_STREAM: {
        bool wasOpen = false;
        if (result.voiceIndex < kFastVoiceSlots) {
            auto& voice = session.fastVoices[result.voiceIndex];
            session.DrainVoiceIfInFlight(voice, result.voiceIndex);
            if (UnpackVoiceOpen(voice.meta.load(std::memory_order_acquire))) {
                const std::lock_guard vlock(voice.mutex);
                wasOpen = voice.open;
                voice.open = false;
                ++voice.generation;
                voice.meta.store(PackVoiceMeta(false, 0u, voice.generation), std::memory_order_release);
                if (voice.tapStream != audio::kInvalidPcmStreamHandle) {
                    if (const auto* host = session.sharedHost.load(std::memory_order_acquire);
                        host && host->DestroyPcmStream) {
                        (void)host->DestroyPcmStream(voice.tapStream);
                    }
                    voice.tapStream = audio::kInvalidPcmStreamHandle;
                }
            }
        } else if (VoiceHandle existing = session.FindVoice(result.voiceIndex)) {
            session.DrainVoiceIfInFlight(*existing.ptr, result.voiceIndex);
            if (auto removed = session.EraseOverflowVoice(result.voiceIndex)) {
                const std::lock_guard vlock(removed->mutex);
                wasOpen = removed->open;
                removed->open = false;
                ++removed->generation;
                removed->meta.store(PackVoiceMeta(false, 0u, removed->generation), std::memory_order_release);
                if (removed->tapStream != audio::kInvalidPcmStreamHandle) {
                    if (const auto* host = session.sharedHost.load(std::memory_order_acquire);
                        host && host->DestroyPcmStream) {
                        (void)host->DestroyPcmStream(removed->tapStream);
                    }
                    removed->tapStream = audio::kInvalidPcmStreamHandle;
                }
            }
        }
        if (wasOpen) {
            const uint32_t rem = session.ReleaseVoice();
            if (const auto* sharedHost = session.sharedHost.load(std::memory_order_acquire);
                sharedHost && sharedHost->ReportSubsystemActivity) {
                sharedHost->ReportSubsystemActivity(audio::PcCompatAudioSubsysXApu, 0u, 0u, rem);
            }
        } else {
            outFastSkipped = true;
        }
        result.errorCode = S_OK;
        break;
    }
    case XAPU_CMD_RESET_STREAM: {
        if (VoiceHandle vh = session.FindVoice(result.voiceIndex)) {
            session.DrainVoiceIfInFlight(*vh.ptr, result.voiceIndex);
            if (UnpackVoiceOpen(vh.ptr->meta.load(std::memory_order_acquire))) {
                const std::lock_guard vlock(vh.ptr->mutex);
                if (vh.ptr->channels == 1u) {
                    vh.ptr->monoNeedsReset = true;
                } else {
                    vh.ptr->stereoNeedsReset = true;
                }
                if (vh.ptr->tapStream != audio::kInvalidPcmStreamHandle) {
                    if (const auto* host = session.sharedHost.load(std::memory_order_acquire);
                        host && host->ClearPcmStream) {
                        (void)host->ClearPcmStream(vh.ptr->tapStream);
                    }
                }
                vh.ptr->pendingSkipFrames = 0u;
            } else {
                outFastSkipped = true;
            }
        } else {
            outFastSkipped = true;
        }
        result.errorCode = S_OK;
        break;
    }
    case XAPU_CMD_DECODE_PACKET: {
        XAPU_DECODE_COMMAND prefetched{};
        const XAPU_DECODE_COMMAND* prefetchedPtr = nullptr;
        if (prefetchedCmd64) {
            std::memcpy(&prefetched, prefetchedCmd64, sizeof(prefetched));
            prefetchedPtr = &prefetched;
        }
        return enqueueOpusDecode(session, input, prefetchedPtr, result, outPushedResult, outTelemetry);
    }
    default:
        result.errorCode = E_NOTIMPL;
        break;
    }
    return S_OK;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
    } else if (reason == DLL_PROCESS_DETACH) {
        gProcessDetaching.store(true, std::memory_order_release);
    }
    return TRUE;
}

HRESULT WINAPI XApuConnect(const XAPU_CONNECT_CONFIG* config,
                           XAPU_SHARED_MEMORY* outSharedMemory,
                           XAPU_HANDLE* outSession) {
    PC_COMPAT_AUDIO_TRACE("xapu.dll", "XApuConnect ordinal=1",
                          "config=%p outSharedMemory=%p outSession=%p",
                          config, outSharedMemory, outSession);
    if (!outSession) return E_INVALIDARG;
    const XAPU_HANDLE empty = nullptr;
    if (!copyBytes(outSession, &empty, sizeof(empty))) return E_INVALIDARG;

    XAPU_SHARED_MEMORY emptyShared{};
    if (outSharedMemory && !copyBytes(outSharedMemory, &emptyShared, sizeof(emptyShared))) {
        return E_INVALIDARG;
    }

    XAPU_CONNECT_CONFIG cfg{};
    if (config) {
        if (!copyBytes(&cfg, config, sizeof(cfg))) return E_INVALIDARG;
    } else {
        cfg.codecOrVersion = 1u;
        cfg.maxContexts = 256u;
        cfg.maxChannelsOrSlots = 2u;
        cfg.sharedMemoryBytes = XAPU_DEFAULT_SHARED_MEM_BYTES;
        cfg.flags = 1u;
    }

    const bool convert = cfg.codecOrVersion == 2u || cfg.codecOrVersion == 3u;
    const bool validOutputFrames = cfg.reserved0 == 256u || cfg.reserved0 == 480u || cfg.reserved0 == 512u ||
                                   cfg.reserved0 == 960u || cfg.reserved0 == 1024u;
    if ((cfg.codecOrVersion != 1u && !convert) || (convert ? !validOutputFrames : cfg.reserved0 != 0u) ||
        (cfg.flags & ~15u) != 0u ||
        cfg.sharedMemoryBytes > XAPU_MAX_SHARED_MEM_BYTES ||
        cfg.maxContexts == 0u || cfg.maxContexts > XAPU_MAX_STREAM_COUNT ||
        cfg.maxChannelsOrSlots == 0u || cfg.maxChannelsOrSlots > XAPU_MAX_QUEUED_COMMANDS_PER_STREAM) {
        return E_INVALIDARG;
    }

    const size_t sharedBytes = cfg.sharedMemoryBytes
        ? static_cast<size_t>(cfg.sharedMemoryBytes)
        : (outSharedMemory ? static_cast<size_t>(XAPU_DEFAULT_SHARED_MEM_BYTES) : 0u);
    const size_t resultCap = static_cast<size_t>(cfg.maxContexts) * cfg.maxChannelsOrSlots;

    void* sharedPtr = nullptr;
    if (sharedBytes > 0u) {
        sharedPtr = VirtualAlloc(nullptr, sharedBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!sharedPtr) {
            return E_OUTOFMEMORY;
        }
    }

    HANDLE readyEvent = nullptr;
    if ((cfg.flags & XAPU_CONNECT_OPT_ENABLE_RESULT_READY_EVENT) != 0u) {
        readyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!readyEvent) {
            const DWORD err = GetLastError();
            if (sharedPtr) VirtualFree(sharedPtr, 0, MEM_RELEASE);
            return err ? HRESULT_FROM_WIN32(err) : E_OUTOFMEMORY;
        }
    }

    try {
        auto session = std::make_shared<Session>(cfg, sharedPtr, sharedBytes, readyEvent, resultCap);
        sharedPtr = nullptr; // owned by session
        readyEvent = nullptr; // owned by session
        if (opusEnabled()) {
            session->opusEnabled = true;
        }
        session->asyncDecodeEnabled = asyncDecodeEnabledFromEnv();
        session->tapOffloadToMixBus = audio::OffloadTapToMixBusEnabledFromEnv();
        RefreshSharedHost(*session, true);

        const std::unique_lock lock(sessionsMutex);
        if (nextToken == std::numeric_limits<uintptr_t>::max()) return E_OUTOFMEMORY;
        const auto token = reinterpret_cast<XAPU_HANDLE>(nextToken);
        const XAPU_SHARED_MEMORY sharedOut{session->sharedBuffer, session->resultReadyEvent};
        const size_t fastIdx = static_cast<size_t>((nextToken - 1u) % kFastSessionSlots);
        const size_t allocatedBytes = session->sharedBufferBytes;
        // Publish the fallible registry insertion before updating the fast cache.
        sessions.emplace(token, session);
        if (fastSessions[fastIdx].handle == nullptr) {
            fastSessions[fastIdx].handle = token;
            fastSessions[fastIdx].session = session;
        }
        ++nextToken;

        if (outSharedMemory && !copyBytes(outSharedMemory, &sharedOut, sizeof(sharedOut))) {
            if (fastSessions[fastIdx].handle == token) {
                fastSessions[fastIdx].handle = nullptr;
                fastSessions[fastIdx].session.reset();
            }
            sessions.erase(token);
            return E_INVALIDARG;
        }
        if (!copyBytes(outSession, &token, sizeof(token))) {
            if (fastSessions[fastIdx].handle == token) {
                fastSessions[fastIdx].handle = nullptr;
                fastSessions[fastIdx].session.reset();
            }
            sessions.erase(token);
            return E_INVALIDARG;
        }
        PC_COMPAT_AUDIO_TRACE("xapu.dll", "XApuConnect ordinal=1 phase=created",
                              "outSession=%p handle=%p sharedBase=%p event=%p sharedBytes=%llu codec=%u maxCtx=%u options=0x%X",
                              outSession, token, sharedOut.baseAddress, sharedOut.resultReadyEvent,
                              static_cast<unsigned long long>(allocatedBytes),
                              cfg.codecOrVersion, cfg.maxContexts, cfg.flags);
        return S_OK;
    } catch (const std::bad_alloc&) {
        if (readyEvent) CloseHandle(readyEvent);
        if (sharedPtr) VirtualFree(sharedPtr, 0, MEM_RELEASE);
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI XApuDisconnect(XAPU_HANDLE handle) {
    PC_COMPAT_AUDIO_TRACE("xapu.dll", "XApuDisconnect ordinal=3", "handle=%p", handle);
    std::shared_ptr<Session> removed;
    {
        const std::unique_lock lock(sessionsMutex);
        const auto entry = sessions.find(handle);
        if (entry == sessions.end()) return E_HANDLE;
        removed = std::move(entry->second);
        sessions.erase(entry);
        for (auto& slot : fastSessions) {
            if (slot.handle == handle) {
                slot.handle = nullptr;
                slot.session.reset();
                break;
            }
        }
    }
    std::unique_lock lifecycle(removed->lifecycleMutex);
    removed->closed = true;
    bool pending;
    {
        std::lock_guard lock(removed->mutex);
        pending = removed->readyCount != removed->resultLen;
    }
    removed->ShutdownWorkers();
    return pending ? XAPU_E_PENDING_RESULTS : S_OK;
}

HRESULT WINAPI XApuEnqueueCommand(XAPU_HANDLE handle, const void* input, uint32_t* totalCommandCount) {
    pc_compat::audio_rt::BoostAudioThreadPriorityOnce();
    PC_COMPAT_AUDIO_TRACE("xapu.dll", "XApuEnqueueCommand ordinal=4",
                          "handle=%p command=%p outTotal=%p", handle, input, totalCommandCount);
    const int64_t tStart = pc_compat::audio_rt::QueryQpcTicks();
    std::shared_ptr<Session> sessionPtr = FindSession(handle);
    if (!sessionPtr) return E_HANDLE;
    auto& session = *sessionPtr;
    std::shared_lock lifecycle(session.lifecycleMutex);
    if (session.closed) return E_HANDLE;

    if (!input) return E_INVALIDARG;
    if (totalCommandCount &&
        !pc_compat::audio_rt::ProbeWritablePages(totalCommandCount, sizeof(*totalCommandCount))) {
        return E_INVALIDARG;
    }
    // Single SEH read of 64 bytes when input does not straddle a 4 KiB page boundary;
    // falls back to 24-byte XApuCommandId (or 12-byte legacy short header) at page edges.
    alignas(8) uint8_t cmdBuf64[sizeof(XAPU_DECODE_COMMAND)];
    const uint8_t* prefetchedCmd64 = nullptr;
    XAPU_COMMAND_HEADER header{};
    const uintptr_t inputAddr = reinterpret_cast<uintptr_t>(input);
    if ((inputAddr & 4095u) <= (4096u - sizeof(XAPU_DECODE_COMMAND))) {
        if (!copyBytes(cmdBuf64, input, sizeof(cmdBuf64))) return E_INVALIDARG;
        std::memcpy(&header, cmdBuf64, sizeof(header));
        prefetchedCmd64 = cmdBuf64;
    } else if (!copyBytes(&header, input, sizeof(header))) {
        header = {};
        if (!copyBytes(&header, input, XAPU_MIN_COMMAND_HEADER_BYTES)) return E_INVALIDARG;
    }

    if (header.voiceIndex >= session.config.maxContexts) return XAPU_E_INVALID_STREAM_INDEX;
    // Serialize admission/dispatch on each stream, without serializing other streams.
    std::lock_guard submitLock(session.submitLocks[header.voiceIndex]);
    if (!session.TryAdmitCommand(header.voiceIndex)) return XAPU_E_QUEUE_FULL;
    struct CommandCredit {
        Session& session;
        uint32_t voiceIndex;
        bool committed = false;
        ~CommandCredit() {
            if (!committed) session.ReturnCommandCredit(voiceIndex);
        }
    } credit{session, header.voiceIndex};

    XAPU_RESULT result{};
    result.opcode = header.opcode;
    result.voiceIndex = header.voiceIndex;
    result.sequence = header.sequence;
    result.options = header.options;
    result.context = header.context;
    result.errorCode = S_OK;

    bool pushedResult = false;
    bool fastSkipped = false;
    TelemetryPending pendingTelemetry{};

    if (session.config.codecOrVersion != 1u) {
        try {
            const HRESULT hr = enqueueConvert(session, input, result);
            if (FAILED(hr)) return hr;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    } else if (session.opusEnabled) {
        try {
            const auto status = enqueueOpus(
                session, input, prefetchedCmd64, result, pushedResult, fastSkipped, pendingTelemetry);
            if (FAILED(status)) return status;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::system_error&) {
            return XAPU_E_NO_DEVICE_RESOURCES;
        }
    } else switch (header.opcode) {
    case XAPU_CMD_OPEN_STREAM: {
        uint32_t channels = 1u;
        if (prefetchedCmd64) {
            std::memcpy(&channels, prefetchedCmd64 + 0x18u, sizeof(channels));
            if (channels == 0u) channels = 1u;
        } else {
            const auto* raw = static_cast<const uint8_t*>(input);
            if (copyBytes(&channels, raw + 0x18u, sizeof(channels)) && channels == 0u) {
                channels = 1u;
            }
        }
        VoiceHandle vh = session.GetOrCreateVoice(header.voiceIndex);
        const std::lock_guard vlock(vh.ptr->mutex);
        const bool wasOpen = vh.ptr->open;
        if (!wasOpen && !session.TryAcquireVoice()) { result.errorCode = XAPU_E_NO_DEVICE_RESOURCES; break; }
        vh.ptr->open = true;
        vh.ptr->channels = channels;
        ++vh.ptr->generation;
        vh.ptr->meta.store(PackVoiceMeta(true, channels, vh.ptr->generation), std::memory_order_release);
        break;
    }
    case XAPU_CMD_CLOSE_STREAM: {
        bool wasOpen = false;
        if (header.voiceIndex < kFastVoiceSlots) {
            auto& voice = session.fastVoices[header.voiceIndex];
            const std::lock_guard vlock(voice.mutex);
            wasOpen = voice.open;
            voice.open = false;
            ++voice.generation;
            voice.meta.store(PackVoiceMeta(false, 0u, voice.generation), std::memory_order_release);
        } else if (auto removed = session.EraseOverflowVoice(header.voiceIndex)) {
            const std::lock_guard vlock(removed->mutex);
            wasOpen = removed->open;
            removed->open = false;
            ++removed->generation;
            removed->meta.store(PackVoiceMeta(false, 0u, removed->generation), std::memory_order_release);
        }
        if (wasOpen) {
            session.ReleaseVoice();
        } else {
            fastSkipped = true;
        }
        break;
    }
    case XAPU_CMD_DECODE_PACKET: {
        XAPU_DECODE_COMMAND decode{};
        if (prefetchedCmd64) {
            std::memcpy(&decode, prefetchedCmd64, sizeof(decode));
        } else if (!copyBytes(&decode, input, sizeof(decode))) {
            return E_INVALIDARG;
        }

        uint32_t outBytes = decode.outputBytes;
        if (decode.outputPtr && outBytes > 0u) {
            size_t clampedBytes = std::min<size_t>(outBytes, XAPU_MAX_OUTPUT_ZERO_BYTES);
            if (session.sharedBuffer && session.sharedBufferBytes > 0u) {
                const auto base = reinterpret_cast<uintptr_t>(session.sharedBuffer);
                const auto end = base + session.sharedBufferBytes;
                const auto dst = reinterpret_cast<uintptr_t>(decode.outputPtr);
                if (dst >= base && dst < end) {
                    clampedBytes = std::min<size_t>(clampedBytes, end - dst);
                }
            }
            if (!zeroBytes(decode.outputPtr, clampedBytes)) {
                return E_INVALIDARG;
            }
            outBytes = static_cast<uint32_t>(clampedBytes);
        }

        VoiceHandle vh = session.GetOrCreateVoice(header.voiceIndex);
        {
            const std::lock_guard vlock(vh.ptr->mutex);
            const bool wasOpen = vh.ptr->open;
            if (!wasOpen && !session.TryAcquireVoice()) { result.errorCode = XAPU_E_NO_DEVICE_RESOURCES; break; }
            vh.ptr->open = true;
            if (!wasOpen) {
                ++vh.ptr->generation;
                vh.ptr->meta.store(PackVoiceMeta(true, vh.ptr->channels, vh.ptr->generation), std::memory_order_release);

            }
        }

        result.outputFrameCount = decode.frameSamples;
        result.outputBytes = outBytes;
        result.outputPtr = decode.outputPtr;
        result.currentPitch = decode.sampleRateOrPitch;
        result.inputDataLength = decode.inputBytes;
        result.inputData = decode.inputPtr;
        pendingTelemetry = {true, decode, S_OK, false};
        break;
    }
    case XAPU_CMD_RESET_STREAM: {
        if (VoiceHandle vh = session.FindVoice(header.voiceIndex)) {
            if (UnpackVoiceOpen(vh.ptr->meta.load(std::memory_order_acquire))) {
                const std::lock_guard vlock(vh.ptr->mutex);
            } else {
                fastSkipped = true;
            }
        } else {
            fastSkipped = true;
        }
        break;
    }
    default:
        PC_COMPAT_AUDIO_TRACE("xapu.dll", "XApuEnqueueCommand ordinal=4 phase=other_opcode",
                              "handle=%p opcode=%u voice=%u options=0x%X",
                              handle, header.opcode, header.voiceIndex, header.options);
        break;
    }

    const uint64_t newTotalCommands = session.commandsEnqueued.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (!pushedResult) {
        (void)session.ReserveResultSlot(result, kSlotReady);
    }
    credit.committed = true;
    if (totalCommandCount) {
        const uint32_t total32 = static_cast<uint32_t>(newTotalCommands);
        (void)copyBytes(totalCommandCount, &total32, sizeof(total32));
    }
    XApuPerfTracker().Record(pc_compat::audio_rt::QueryQpcTicks() - tStart, fastSkipped);
    if (pendingTelemetry.valid) {
        recordDecodeTelemetry(session, pendingTelemetry.decode, pendingTelemetry.status, pendingTelemetry.nonZeroRms);
    }
    return S_OK;
}
HRESULT WINAPI XApuGetUtilization(uint32_t processType, uint32_t channelCount, XAPU_UTILIZATION* utilization) {
    if (processType < 1u || processType > 3u || channelCount < 1u || channelCount > 2u || !utilization)
        return E_INVALIDARG;
    const uint32_t active = gActiveStreams[processType].load(std::memory_order_acquire);
    const XAPU_UTILIZATION value{XAPU_MAX_STREAM_COUNT - active, XAPU_MAX_STREAM_COUNT};
    return copyBytes(utilization, &value, sizeof(value)) ? S_OK : E_INVALIDARG;
}

uint32_t WINAPI XApuGetResultCount(XAPU_HANDLE handle, uint32_t* totalResultCount) {
    PC_COMPAT_AUDIO_TRACE("xapu.dll", "XApuGetResultCount ordinal=5",
                          "handle=%p outTotal=%p", handle, totalResultCount);
    const auto session = FindSession(handle);
    uint32_t total = 0u, ready = 0u;
    if (session) {
        std::shared_lock lifecycle(session->lifecycleMutex);
        if (!session->closed) {
            std::lock_guard lock(session->mutex);
            total = static_cast<uint32_t>(session->totalResultsProduced);
            ready = static_cast<uint32_t>(session->readyCount);
        }
    }
    if (totalResultCount) (void)copyBytes(totalResultCount, &total, sizeof(total));
    return ready;
}

HRESULT WINAPI XApuDequeueResult(XAPU_HANDLE handle, XAPU_RESULT* outResult) {
    PC_COMPAT_AUDIO_TRACE("xapu.dll", "XApuDequeueResult ordinal=2",
                          "handle=%p outResult=%p", handle, outResult);
    const auto session = FindSession(handle);
    if (!session) return E_HANDLE;
    if (!outResult) return E_INVALIDARG;
    std::shared_lock lifecycle(session->lifecycleMutex);
    if (session->closed) return E_HANDLE;
    std::lock_guard lock(session->mutex);
    if (session->readyCount == 0u) return XAPU_E_PENDING_RESULTS;
    const size_t index = session->unorderedResults ? session->readyResults[session->resultHead] : session->resultHead;
    auto& slot = session->resultSlots[index];
    if (!copyBytes(outResult, &slot.result, sizeof(*outResult))) return E_INVALIDARG;
    --session->streamCredits[slot.result.voiceIndex];
    slot.state = kSlotEmpty;
    if (session->unorderedResults) session->freeResults.push_back(index);
    session->resultHead = (session->resultHead + 1u) % session->resultCapacity;
    --session->resultLen;
    --session->readyCount;
    return S_OK;
}
