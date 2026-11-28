#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pc_compat_audio/xapu_queue_backend.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace pc_compat::audio {

namespace {
constexpr size_t kMaxOutputBytesPerPacket = 1u * 1024u * 1024u;
} // namespace

XApuQueueBackend::~XApuQueueBackend() {
    Disconnect();
}

void XApuQueueBackend::AttachMixBus(AudioMixBus* mixBus, bool tapDecodedAudioToBus) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    mixBus_ = mixBus;
    tapAudioToBus_ = tapDecodedAudioToBus;
}

AudioStatus XApuQueueBackend::Connect(const XApuConnectConfig* config, XApuSharedMemory* outSharedMemory) {
    if (outSharedMemory) {
        *outSharedMemory = {};
    }

    XApuConnectConfig cfg{};
    if (config) {
        cfg = *config;
    }
    if (cfg.sharedMemoryBytes > kXApuMaxSharedMemBytes || cfg.maxContexts > kXApuMaxQueueCapacity) {
        return AudioStatus::InvalidArg;
    }

    const size_t sharedBytes = cfg.sharedMemoryBytes ? static_cast<size_t>(cfg.sharedMemoryBytes)
                                                     : static_cast<size_t>(kXApuDefaultSharedMemBytes);
    const size_t resultCap = std::clamp<size_t>(
        cfg.maxContexts ? static_cast<size_t>(cfg.maxContexts) * 4u : kXApuDefaultQueueCapacity,
        kXApuDefaultQueueCapacity,
        kXApuMaxQueueCapacity);

    void* sharedPtr = VirtualAlloc(nullptr, sharedBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!sharedPtr) {
        return AudioStatus::OutOfMemory;
    }

    Disconnect();

    std::lock_guard<std::mutex> lock(mutex_);
    config_ = cfg;
    sharedBuffer_ = sharedPtr;
    sharedBufferBytes_ = sharedBytes;
    resultRing_.assign(resultCap, XApuResult{});
    ringHead_ = 0u;
    ringCount_ = 0u;
    commandsEnqueued_ = 0u;
    resultsDequeued_ = 0u;
    packetsDecodedOk_ = 0u;
    packetsFailed_ = 0u;
    totalDecodedFrames_ = 0u;
    connected_ = true;

    if (outSharedMemory) {
        outSharedMemory->baseAddress = sharedBuffer_;
        outSharedMemory->sizeBytes = static_cast<uint64_t>(sharedBufferBytes_);
    }
    return AudioStatus::Ok;
}

AudioStatus XApuQueueBackend::Disconnect() {
    void* toFree = nullptr;
    AudioMixBus* bus = nullptr;
    std::vector<PcmStreamHandle> streamsToDestroy;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!connected_ && !sharedBuffer_) {
            return AudioStatus::Ok;
        }
        bus = mixBus_;
        for (const auto& kv : voices_) {
            if (kv.second && kv.second->busStream != kInvalidPcmStreamHandle) {
                streamsToDestroy.push_back(kv.second->busStream);
            }
        }
        voices_.clear();
        resultRing_.clear();
        ringHead_ = 0u;
        ringCount_ = 0u;
        toFree = sharedBuffer_;
        sharedBuffer_ = nullptr;
        sharedBufferBytes_ = 0u;
        connected_ = false;
    }

    if (bus) {
        for (PcmStreamHandle h : streamsToDestroy) {
            bus->DestroyPcmStream(h);
        }
    }
    if (toFree) {
        VirtualFree(toFree, 0u, MEM_RELEASE);
    }
    return AudioStatus::Ok;
}

bool XApuQueueBackend::IsConnected() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_;
}

XApuSharedMemory XApuQueueBackend::GetSharedMemory() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return XApuSharedMemory{sharedBuffer_, static_cast<uint64_t>(sharedBufferBytes_)};
}

void XApuQueueBackend::PushResultLocked(const XApuResult& result) {
    if (resultRing_.empty()) {
        return;
    }
    if (ringCount_ == resultRing_.size()) {
        ringHead_ = (ringHead_ + 1u) % resultRing_.size();
        --ringCount_;
    }
    const size_t tail = (ringHead_ + ringCount_) % resultRing_.size();
    resultRing_[tail] = result;
    ++ringCount_;
}

AudioStatus XApuQueueBackend::OpenStream(uint32_t voiceIndex, uint32_t channels, uint32_t flags) {
    uint8_t cmdBuf[0x38]{};
    const uint32_t op = XApuCmdOpenStream;
    const uint32_t ch = std::clamp(channels ? channels : 1u, 1u, 2u);
    std::memcpy(cmdBuf + 0x00u, &op, sizeof(op));
    std::memcpy(cmdBuf + 0x04u, &voiceIndex, sizeof(voiceIndex));
    std::memcpy(cmdBuf + 0x18u, &ch, sizeof(ch));
    return EnqueueCommand(cmdBuf, sizeof(cmdBuf), flags);
}

AudioStatus XApuQueueBackend::CloseStream(uint32_t voiceIndex, uint32_t flags) {
    XApuCommandHeader hdr{XApuCmdCloseStream, voiceIndex, 0u};
    return EnqueueCommand(&hdr, sizeof(hdr), flags);
}

AudioStatus XApuQueueBackend::DecodePacket(const XApuDecodeCommand& cmd, uint32_t flags) {
    return EnqueueCommand(&cmd, sizeof(cmd), flags);
}

AudioStatus XApuQueueBackend::ResetStream(uint32_t voiceIndex, uint32_t flags) {
    XApuCommandHeader hdr{XApuCmdResetStream, voiceIndex, 0u};
    return EnqueueCommand(&hdr, sizeof(hdr), flags);
}

AudioStatus XApuQueueBackend::EnqueueCommand(const void* command, size_t commandBytes, uint32_t flags) {
    if (!command || commandBytes < sizeof(XApuCommandHeader)) {
        return AudioStatus::InvalidArg;
    }

    XApuCommandHeader hdr{};
    std::memcpy(&hdr, command, sizeof(hdr));

    AudioMixBus* busForDestroy = nullptr;
    PcmStreamHandle streamToDestroy = kInvalidPcmStreamHandle;
    AudioMixBus* busForClear = nullptr;
    PcmStreamHandle streamToClear = kInvalidPcmStreamHandle;
    AudioMixBus* busForPush = nullptr;
    PcmStreamHandle streamToPush = kInvalidPcmStreamHandle;
    std::vector<float> pushBuffer;
    uint32_t pushFrames = 0u;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!connected_) {
            return AudioStatus::NotReady;
        }

        XApuResult res{};
        res.opcode = hdr.opcode;
        res.voiceIndex = hdr.voiceIndex;
        res.status = 0; // S_OK
        res.flags = flags;

        switch (hdr.opcode) {
            case XApuCmdOpenStream: {
                uint32_t channels = 1u;
                if (commandBytes >= 0x1Cu) {
                    const auto* raw = static_cast<const uint8_t*>(command);
                    std::memcpy(&channels, raw + 0x18u, sizeof(channels));
                }
                channels = std::clamp(channels ? channels : 1u, 1u, 2u);

                auto itOld = voices_.find(hdr.voiceIndex);
                if (itOld != voices_.end() && itOld->second && itOld->second->busStream != kInvalidPcmStreamHandle) {
                    busForDestroy = mixBus_;
                    streamToDestroy = itOld->second->busStream;
                }

                auto slot = std::make_unique<VoiceSlot>();
                slot->open = true;
                slot->channels = channels;
                const AudioStatus initSt = slot->decoder.Initialize(kDefaultSampleRate, channels);
                if (!Succeeded(initSt)) {
                    res.status = static_cast<int32_t>(E_FAIL);
                } else if (mixBus_ && tapAudioToBus_) {
                    VoiceParams vp{};
                    vp.bus = MixBusId::Voice;
                    slot->busStream = mixBus_->CreatePcmStream(kDefaultSampleRate, channels, 48000u, vp);
                }
                voices_[hdr.voiceIndex] = std::move(slot);
                break;
            }

            case XApuCmdCloseStream: {
                const auto it = voices_.find(hdr.voiceIndex);
                if (it != voices_.end()) {
                    if (it->second && it->second->busStream != kInvalidPcmStreamHandle) {
                        busForDestroy = mixBus_;
                        streamToDestroy = it->second->busStream;
                    }
                    voices_.erase(it);
                }
                break;
            }

            case XApuCmdDecodePacket: {
                if (commandBytes < sizeof(XApuDecodeCommand)) {
                    return AudioStatus::InvalidArg;
                }
                XApuDecodeCommand decCmd{};
                std::memcpy(&decCmd, command, sizeof(decCmd));

                // Clamp output buffer bounds against shared memory region when inside sharedBuffer_.
                size_t clampedOutBytes = std::min<size_t>(decCmd.outputBytes, kMaxOutputBytesPerPacket);
                if (decCmd.outputPtr && sharedBuffer_ && sharedBufferBytes_ > 0u) {
                    const auto base = reinterpret_cast<uintptr_t>(sharedBuffer_);
                    const auto end = base + sharedBufferBytes_;
                    const auto dst = reinterpret_cast<uintptr_t>(decCmd.outputPtr);
                    if (dst >= base && dst < end) {
                        clampedOutBytes = std::min<size_t>(clampedOutBytes, end - dst);
                    }
                }

                // Auto-create voice slot if caller submitted DECODE without prior OPEN_STREAM.
                auto& slotPtr = voices_[hdr.voiceIndex];
                if (!slotPtr) {
                    slotPtr = std::make_unique<VoiceSlot>();
                    const uint32_t frameHint = decCmd.frameSamples ? decCmd.frameSamples : 960u;
                    const uint32_t inferredCh = (frameHint > 0u && decCmd.outputBytes >= frameHint * 2u * sizeof(float)) ? 2u : 1u;
                    slotPtr->open = true;
                    slotPtr->channels = inferredCh;
                    slotPtr->decoder.Initialize(kDefaultSampleRate, inferredCh);
                    if (mixBus_ && tapAudioToBus_) {
                        VoiceParams vp{};
                        vp.bus = MixBusId::Voice;
                        slotPtr->busStream = mixBus_->CreatePcmStream(kDefaultSampleRate, inferredCh, 48000u, vp);
                    }
                }

                auto& slot = *slotPtr;
                const uint32_t ch = slot.channels;
                const uint32_t maxOutFrames = std::max<uint32_t>(
                    decCmd.frameSamples ? decCmd.frameSamples : 960u,
                    static_cast<uint32_t>(clampedOutBytes / (static_cast<size_t>(ch) * sizeof(float))));
                const uint32_t decodeCapFrames = std::clamp<uint32_t>(maxOutFrames, 960u, 5760u);

                std::vector<float> decodedTmp(static_cast<size_t>(decodeCapFrames) * ch, 0.0f);
                uint32_t framesDecoded = 0u;
                AudioStatus decSt = AudioStatus::MalformedData;

                if (decCmd.inputPtr && decCmd.inputBytes > 0u && slot.decoder.IsInitialized()) {
                    decSt = slot.decoder.DecodeFloat(
                        static_cast<const uint8_t*>(decCmd.inputPtr),
                        decCmd.inputBytes,
                        decodedTmp.data(),
                        decodeCapFrames,
                        framesDecoded,
                        false);
                }

                uint32_t writtenBytes = 0u;
                if (Succeeded(decSt) && framesDecoded > 0u) {
                    ++packetsDecodedOk_;
                    totalDecodedFrames_ += framesDecoded;
                    slot.decodedFrames += framesDecoded;
                    slot.totalInputBytes += decCmd.inputBytes;

                    const size_t decodedBytes = static_cast<size_t>(framesDecoded) * ch * sizeof(float);
                    if (decCmd.outputPtr && clampedOutBytes > 0u) {
                        const size_t copyBytes = std::min(decodedBytes, clampedOutBytes);
                        std::memcpy(decCmd.outputPtr, decodedTmp.data(), copyBytes);
                        if (clampedOutBytes > copyBytes) {
                            std::memset(static_cast<uint8_t*>(decCmd.outputPtr) + copyBytes, 0, clampedOutBytes - copyBytes);
                        }
                        writtenBytes = static_cast<uint32_t>(copyBytes);
                    }
                    slot.totalOutputBytes += writtenBytes;

                    if (mixBus_ && tapAudioToBus_ && slot.busStream != kInvalidPcmStreamHandle) {
                        busForPush = mixBus_;
                        streamToPush = slot.busStream;
                        pushFrames = framesDecoded;
                        pushBuffer.assign(
                            decodedTmp.begin(),
                            decodedTmp.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(framesDecoded) * ch));
                    }
                } else {
                    ++packetsFailed_;
                    res.status = static_cast<int32_t>(E_INVALIDARG);
                    if (decCmd.outputPtr && clampedOutBytes > 0u) {
                        std::memset(decCmd.outputPtr, 0, clampedOutBytes);
                        writtenBytes = static_cast<uint32_t>(clampedOutBytes);
                    }
                }

                res.outputBytes = writtenBytes;
                res.outputPtr = decCmd.outputPtr;
                break;
            }

            case XApuCmdResetStream: {
                const auto it = voices_.find(hdr.voiceIndex);
                if (it != voices_.end() && it->second) {
                    it->second->decoder.Reset();
                    it->second->decodedFrames = 0u;
                    it->second->totalInputBytes = 0u;
                    it->second->totalOutputBytes = 0u;
                    if (mixBus_ && it->second->busStream != kInvalidPcmStreamHandle) {
                        busForClear = mixBus_;
                        streamToClear = it->second->busStream;
                    }
                }
                break;
            }

            default:
                break;
        }

        ++commandsEnqueued_;
        PushResultLocked(res);
    }

    if (busForDestroy && streamToDestroy != kInvalidPcmStreamHandle) {
        busForDestroy->DestroyPcmStream(streamToDestroy);
    }
    if (busForClear && streamToClear != kInvalidPcmStreamHandle) {
        busForClear->ClearPcmStream(streamToClear);
    }
    if (busForPush && streamToPush != kInvalidPcmStreamHandle && pushFrames > 0u) {
        busForPush->PushPcmStreamFloat(streamToPush, pushBuffer.data(), pushFrames);
    }

    return AudioStatus::Ok;
}

uint32_t XApuQueueBackend::GetResultCount(uint32_t flags) const {
    (void)flags;
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_ ? static_cast<uint32_t>(ringCount_) : 0u;
}

AudioStatus XApuQueueBackend::DequeueResult(XApuResult& outResult) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_) {
        return AudioStatus::NotReady;
    }
    if (ringCount_ == 0u) {
        return AudioStatus::Pending;
    }
    outResult = resultRing_[ringHead_];
    ringHead_ = (ringHead_ + 1u) % resultRing_.size();
    --ringCount_;
    ++resultsDequeued_;
    return AudioStatus::Ok;
}

XApuBackendStats XApuQueueBackend::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    XApuBackendStats st{};
    st.commandsEnqueued   = commandsEnqueued_;
    st.resultsDequeued    = resultsDequeued_;
    st.packetsDecodedOk   = packetsDecodedOk_;
    st.packetsFailed      = packetsFailed_;
    st.totalDecodedFrames = totalDecodedFrames_;
    st.activeVoices       = static_cast<uint32_t>(voices_.size());
    st.pendingResults     = static_cast<uint32_t>(ringCount_);
    return st;
}

} // namespace pc_compat::audio
