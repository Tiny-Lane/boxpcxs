#include "acphal_internal.h"

#ifndef PC_ACPHAL_DESKTOP_TEST

#include <atomic>
#include <new>

namespace pc_compat::acphal_internal {

namespace {
pc_compat::audio_rt::AudioHotPerfTracker& ScarlettSubmitPerfTracker() noexcept
{
    static pc_compat::audio_rt::AudioHotPerfTracker tracker("AcpHal.dll", "ScarlettSubmit");
    return tracker;
}

void PostScarlettMessageLocked(ScarlettAcpHalImpl* self, SCARLETT_ACP_MESSAGE msg) noexcept
{
    if (self->msgRing.empty()) {
        return;
    }
    if (self->msgCount >= self->msgRing.size()) {
        // Drop oldest when caller does not drain PopMessage; track drop count per GDKX ACP_MESSAGE.
        self->msgHead = (self->msgHead + 1u) % static_cast<UINT32>(self->msgRing.size());
        --self->msgCount;
        ++self->droppedMessages;
    }
    msg.droppedMessageCount = self->droppedMessages;
    self->droppedMessages = 0u;
    self->msgRing[self->msgTail] = msg;
    self->msgTail = (self->msgTail + 1u) % static_cast<UINT32>(self->msgRing.size());
    ++self->msgCount;
    ++self->totalMessagesPosted;
}

void PostCommandCompletedLocked(ScarlettAcpHalImpl* self,
                                UINT32 opcode,
                                UINT64 commandId,
                                UINT32 audioFrame,
                                bool forcePost) noexcept
{
    if (self->msgRing.empty()) {
        return;
    }
    if (!forcePost) {
        if (commandId == 0u ||
            (self->registeredMessageMask & SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED) == 0u) {
            return;
        }
    }
    SCARLETT_ACP_MESSAGE msg{};
    msg.type = SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED;
    msg.usec = QueryTimestampUsec();
    msg.commandCompleted.commandType = opcode;
    msg.commandCompleted.commandId = commandId;
    msg.commandCompleted.audioFrame = audioFrame;
    PostScarlettMessageLocked(self, msg);
}

void SignalCompletionNotification(APU_ADDRESS notification) noexcept
{
    if (notification == APU_INVALID_ADDRESS) {
        return;
    }
    ApuHeapManager::PinnedRanges pinned(ApuHeapManager::Instance());
    if (const AllocRecord* const rec = pinned.Find(notification, sizeof(UINT32))) {
        if (!rec->shapeContext) {
            auto* const notifyPtr = reinterpret_cast<uint8_t*>(
                rec->virtStart + (notification - rec->apuStart));
            const UINT32 completedValue = 1u;
            std::atomic_thread_fence(std::memory_order_release);
            (void)SafeCopyBytes(notifyPtr, &completedValue, sizeof(completedValue));
        }
    }
}
} // namespace

bool IsStandaloneShapeCommand(UINT32 opcode, UINT32 arg3) noexcept
{
    if (arg3 != PC_ACPHAL_SHAPE_COMMAND_TAG ||
        (opcode != ACP_COMMAND_TYPE_CONFIGURE_SHAPE_CONTEXTS && opcode != ACP_COMMAND_TYPE_SHAPE_PROCESS)) {
        return false;
    }
    if (!RealDspEnabled()) {
        return false;
    }
    const DWORD savedLastError = GetLastError();
    wchar_t value[4]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_ACPHAL_SHAPE", value, ARRAYSIZE(value));
    SetLastError(savedLastError);
    if (len > 0u) {
        return len == 1u && value[0] == L'1';
    }
    return true;
}

ScarlettAcpHalImpl::ScarlettAcpHalImpl()
    : ScarlettAcpHal{&table}
{
}

HRESULT STDMETHODCALLTYPE ScarlettAcpHalImpl::Connect(ScarlettAcpHal* object, UINT32 commandQueueLength,
                                                      UINT32 messageQueueLength)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::Connect slot=0 offset=0x00",
                          "this=%p commandQueueLength=%u messageQueueLength=%u",
                          object, commandQueueLength, messageQueueLength);
    if (!object) {
        return E_POINTER;
    }
    if (commandQueueLength == 0u || commandQueueLength > ACP_MAX_QUEUE_LENGTH ||
        messageQueueLength > ACP_MAX_QUEUE_LENGTH) {
        return E_INVALIDARG;
    }
    try {
        auto* self = static_cast<ScarlettAcpHalImpl*>(object);
        {
            std::lock_guard<std::mutex> lock(self->stateMutex);
            if (self->connected) {
                return ACP_E_ALREADY_CONNECTED;
            }
        }
        const bool useBackend = RealDspEnabled();
        if (useBackend) {
            AudioHostController::Instance().OnSessionConnected();
            const UINT32 backendMsgCap = (messageQueueLength > 0u) ? messageQueueLength : 1u;
            const audio::AudioStatus st =
                AudioHostController::Instance().AcpShape().Connect(commandQueueLength, backendMsgCap);
            if (!audio::Succeeded(st)) {
                AudioHostController::Instance().OnSessionDisconnected();
                return ShapeResult(st);
            }
        }
        std::lock_guard<std::mutex> lock(self->stateMutex);
        if (self->connected) {
            if (useBackend) {
                AudioHostController::Instance().OnSessionDisconnected();
            }
            return ACP_E_ALREADY_CONNECTED;
        }
        self->connected = true;
        self->usingBackend = useBackend;
        self->connectedAtomic.store(true, std::memory_order_release);
        self->usingBackendAtomic.store(useBackend, std::memory_order_release);
        self->commandQueueCapacity = commandQueueLength;
        self->messageQueueCapacity = messageQueueLength;
        self->startupConfigWord = 0u;
        self->registeredMessageMask = 0u;
        self->registeredMessageMaskAtomic.store(0u, std::memory_order_release);
        if (messageQueueLength > 0u) {
            self->msgRing.assign(messageQueueLength, SCARLETT_ACP_MESSAGE{});
        } else {
            self->msgRing.clear();
        }
        self->msgHead = 0u;
        self->msgTail = 0u;
        self->msgCount = 0u;
        self->droppedMessages = 0u;
        self->totalSubmitted = 0u;
        self->totalCompleted = 0u;
        self->totalMessagesPosted = 0u;
        self->totalMessagesConsumed = 0u;
        self->voices.clear();
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT STDMETHODCALLTYPE ScarlettAcpHalImpl::Disconnect(ScarlettAcpHal* object)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::Disconnect slot=1 offset=0x08",
                          "this=%p", object);
    if (!object) {
        return E_POINTER;
    }
    auto* self = static_cast<ScarlettAcpHalImpl*>(object);
    bool wasConnected = false;
    bool usedBackend = false;
    {
        std::lock_guard<std::mutex> lock(self->stateMutex);
        wasConnected = self->connected;
        usedBackend = self->usingBackend;
        if (!wasConnected) {
            return ACP_E_NOT_CONNECTED;
        }
        const UINT32 savedRegMask = self->registeredMessageMask;
        const UINT32 savedMsgCap = self->messageQueueCapacity;
        self->connected = false;
        self->usingBackend = false;
        self->connectedAtomic.store(false, std::memory_order_release);
        self->usingBackendAtomic.store(false, std::memory_order_release);
        self->registeredMessageMask = 0u;
        self->registeredMessageMaskAtomic.store(0u, std::memory_order_release);
        self->msgRing.clear();
        self->msgHead = 0u;
        self->msgTail = 0u;
        self->msgCount = 0u;
        self->droppedMessages = 0u;
        self->voices.clear();
        // Per GDKX acphal.h: if a message queue was created during Connect() and
        // ACP_MESSAGE_TYPE_DISCONNECTED was registered, post it as the last message.
        if (savedMsgCap > 0u &&
            (savedRegMask & SCARLETT_ACP_MESSAGE_TYPE_DISCONNECTED) != 0u) {
            try {
                self->msgRing.assign(1u, SCARLETT_ACP_MESSAGE{});
                SCARLETT_ACP_MESSAGE disc{};
                disc.type = SCARLETT_ACP_MESSAGE_TYPE_DISCONNECTED;
                disc.usec = QueryTimestampUsec();
                PostScarlettMessageLocked(self, disc);
            } catch (const std::bad_alloc&) {
                self->msgRing.clear();
            }
        }
    }
    if (wasConnected && usedBackend) {
        AudioHostController::Instance().AcpShape().Disconnect();
        AudioHostController::Instance().OnSessionDisconnected();
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ScarlettAcpHalImpl::SubmitCommand(ScarlettAcpHal* object, UINT32 opcode,
                                                            UINT64 commandId, UINT32 audioFrame,
                                                            const void* payload, APU_ADDRESS notification)
{
    pc_compat::audio_rt::BoostAudioThreadPriorityOnce();
    const DWORD savedLastError = GetLastError();
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::SubmitCommand slot=2 offset=0x10",
                          "this=%p opcode=%u commandId=0x%llX audioFrame=0x%X payload=%p notification=0x%X",
                          object, opcode, static_cast<unsigned long long>(commandId),
                          audioFrame, payload, notification);
    const int64_t tStart = pc_compat::audio_rt::QueryQpcTicks();
    if (!object) {
        SetLastError(savedLastError);
        return E_POINTER;
    }

    auto* self = static_cast<ScarlettAcpHalImpl*>(object);
    HRESULT hr = S_OK;
    UINT32 bytesTransferred = 0u;

    {
        const bool isConnected = self->connectedAtomic.load(std::memory_order_acquire);
        const bool isUsingBackend = self->usingBackendAtomic.load(std::memory_order_acquire);
        if (!isConnected) {
            SetLastError(savedLastError);
            return ACP_E_NOT_CONNECTED;
        }

        if (IsStandaloneShapeCommand(opcode, audioFrame)) {
            ACP_SHAPE_COMMAND_DATA shape{};
            if (notification == sizeof(shape) && SafeCopyBytes(&shape, payload, sizeof(shape))) {
                hr = ShapeContextManager::Instance().Submit(
                    shape, opcode == ACP_COMMAND_TYPE_SHAPE_PROCESS, bytesTransferred);
                if (SUCCEEDED(hr)) {
                    std::lock_guard<std::mutex> lock(self->stateMutex);
                    if (self->connected) {
                        ++self->totalSubmitted;
                        ++self->totalCompleted;
                        PostCommandCompletedLocked(self, opcode, commandId, audioFrame, true);
                    }
                }
            } else {
                hr = E_INVALIDARG;
            }
            SetLastError(savedLastError);
            return hr;
        } else if (isUsingBackend) {
            auto& backend = AudioHostController::Instance().AcpShape();
            bool fastSkipped = false;
            const uint32_t backendCmdId = static_cast<uint32_t>(commandId);
            switch (opcode) {
            case 2u: {
                UINT32 word = 0u;
                const bool readable = SafeCopyBytes(&word, payload, sizeof(word));
                hr = readable ? S_OK : E_INVALIDARG;
                if (commandId == 0xf0f0f0f0ull && audioFrame == 0xffffffffu &&
                    notification == 0u && pc_compat::audio_rt::AudioTraceEnabled()) {
                    static std::atomic<unsigned> samples{0};
                    constexpr unsigned sampleLimit = 8u;
                    if (samples.load(std::memory_order_relaxed) < sampleLimit &&
                        samples.fetch_add(1u, std::memory_order_relaxed) < sampleLimit) {
                        if (readable) {
                            pc_compat::Trace("[pc_compat] AUDIO AcpHal.dll ScarlettAcpHal::SubmitCommand slot=2 "
                                             "phase=startup_payload this=%p payload=%p word=0x%08X hr=0x%08lX\n",
                                             object, payload, word, static_cast<unsigned long>(hr));
                        } else {
                            pc_compat::Trace("[pc_compat] AUDIO AcpHal.dll ScarlettAcpHal::SubmitCommand slot=2 "
                                             "phase=startup_payload this=%p payload=%p read=%s hr=0x%08lX\n",
                                             object, payload, payload ? "unreadable" : "null",
                                             static_cast<unsigned long>(hr));
                        }
                    }
                }
                if (readable) {
                    {
                        std::lock_guard<std::mutex> lock(self->stateMutex);
                        self->startupConfigWord = word;
                        self->registeredMessageMask |= (word & SCARLETT_ACP_MESSAGE_TYPE_MASK);
                        self->registeredMessageMaskAtomic.store(
                            self->registeredMessageMask, std::memory_order_release);
                    }
                    hr = ShapeResult(backend.SubmitScarlettCommand(
                        opcode, backendCmdId, audioFrame, &word, notification));
                }
                break;
            }
            case 3u: {
                UINT32 word = 0u;
                if (!SafeCopyBytes(&word, payload, sizeof(word))) {
                    hr = E_INVALIDARG;
                    break;
                }
                {
                    std::lock_guard<std::mutex> lock(self->stateMutex);
                    self->registeredMessageMask &= ~(word & SCARLETT_ACP_MESSAGE_TYPE_MASK);
                    self->registeredMessageMaskAtomic.store(
                        self->registeredMessageMask, std::memory_order_release);
                }
                hr = ShapeResult(backend.SubmitScarlettCommand(
                    opcode, backendCmdId, audioFrame, nullptr, notification));
                break;
            }
            case 5u:
            case 7u: {
                UINT32 voiceIdx = 0u;
                if (!SafeCopyBytes(&voiceIdx, payload, sizeof(voiceIdx))) {
                    hr = E_INVALIDARG;
                    break;
                }
                hr = ShapeResult(backend.SubmitScarlettCommand(
                    opcode, backendCmdId, audioFrame, &voiceIdx, notification));
                if (SUCCEEDED(hr)) {
                    fastSkipped = ShapeContextManager::Instance().HandleScarlettXmaCommand(opcode, voiceIdx, 0u);
                }
                break;
            }
            case 0x12u: {
                SCARLETT_ACP_XMA_CONSUME_PAYLOAD consume{};
                if (!SafeCopyBytes(&consume, payload, sizeof(consume))) {
                    hr = E_INVALIDARG;
                    break;
                }
                hr = ShapeResult(backend.SubmitScarlettCommand(
                    opcode, backendCmdId, audioFrame, &consume, notification));
                if (SUCCEEDED(hr)) {
                    fastSkipped = ShapeContextManager::Instance().HandleScarlettXmaCommand(
                        opcode, consume.voiceIndex, consume.consumedBlocksDiv256 << 8u);
                }
                break;
            }
            default: {
                UINT32 word0 = 0u;
                const bool readable = payload && SafeCopyBytes(&word0, payload, sizeof(word0));
                PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::SubmitCommand slot=2 phase=other_opcode",
                                      "this=%p opcode=%u commandId=0x%llX audioFrame=0x%X payload=%p readable=%d word0=0x%08X notification=0x%X",
                                      object, opcode, static_cast<unsigned long long>(commandId),
                                      audioFrame, payload, readable ? 1 : 0, word0, notification);
                hr = ShapeResult(backend.SubmitScarlettCommand(
                    opcode, backendCmdId, audioFrame, nullptr, notification));
                break;
            }
            }
            if (SUCCEEDED(hr)) {
                SignalCompletionNotification(notification);
                if (commandId != 0u &&
                    (self->registeredMessageMaskAtomic.load(std::memory_order_acquire) &
                     SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED) != 0u) {
                    std::lock_guard<std::mutex> lock(self->stateMutex);
                    if (self->connected) {
                        ++self->totalSubmitted;
                        ++self->totalCompleted;
                        PostCommandCompletedLocked(self, opcode, commandId, audioFrame, false);
                    }
                }
            }
            ScarlettSubmitPerfTracker().Record(pc_compat::audio_rt::QueryQpcTicks() - tStart, fastSkipped);
            SetLastError(savedLastError);
            return hr;
        }

        {
            std::lock_guard<std::mutex> lock(self->stateMutex);
            if (!self->connected) {
                SetLastError(savedLastError);
                return ACP_E_NOT_CONNECTED;
            }
            switch (opcode) {
            case 2u: {
                // ACP_COMMAND_TYPE_REGISTER_MESSAGE (typically 0xC0 = ERROR|DISCONNECTED).
                UINT32 word = 0u;
                const bool readable = SafeCopyBytes(&word, payload, sizeof(word));
                hr = readable ? S_OK : E_INVALIDARG;
                if (readable) {
                    self->startupConfigWord = word;
                    self->registeredMessageMask |= (word & SCARLETT_ACP_MESSAGE_TYPE_MASK);
                    self->registeredMessageMaskAtomic.store(
                        self->registeredMessageMask, std::memory_order_release);
                }
                if (commandId == 0xf0f0f0f0ull && audioFrame == 0xffffffffu &&
                    notification == 0u && pc_compat::audio_rt::AudioTraceEnabled()) {
                    static std::atomic<unsigned> samples{0};
                    constexpr unsigned sampleLimit = 8u;
                    if (samples.load(std::memory_order_relaxed) < sampleLimit &&
                        samples.fetch_add(1u, std::memory_order_relaxed) < sampleLimit) {
                        if (readable) {
                            pc_compat::Trace("[pc_compat] AUDIO AcpHal.dll ScarlettAcpHal::SubmitCommand slot=2 "
                                             "phase=startup_payload this=%p payload=%p word=0x%08X hr=0x%08lX\n",
                                             object, payload, word, static_cast<unsigned long>(hr));
                        } else {
                            pc_compat::Trace("[pc_compat] AUDIO AcpHal.dll ScarlettAcpHal::SubmitCommand slot=2 "
                                             "phase=startup_payload this=%p payload=%p read=%s hr=0x%08lX\n",
                                             object, payload, payload ? "unreadable" : "null",
                                             static_cast<unsigned long>(hr));
                        }
                    }
                }
                break;
            }
            case 3u: {
                UINT32 word = 0u;
                if (!SafeCopyBytes(&word, payload, sizeof(word))) {
                    hr = E_INVALIDARG;
                    break;
                }
                self->registeredMessageMask &= ~(word & SCARLETT_ACP_MESSAGE_TYPE_MASK);
                self->registeredMessageMaskAtomic.store(
                    self->registeredMessageMask, std::memory_order_release);
                break;
            }
            case 5u: {
                // Enable/activate voice (commandId=0xF6F6F6F6, payload=&voiceIdx).
                UINT32 voiceIdx = 0u;
                if (!SafeCopyBytes(&voiceIdx, payload, sizeof(voiceIdx))) {
                    hr = E_INVALIDARG;
                    break;
                }
                auto& voice = self->voices[voiceIdx];
                voice.active = true;
                voice.lastOpcode = opcode;
                ++voice.activateCount;
                break;
            }
            case 7u: {
                // Stop/reset voice (commandId=voiceIdx+1, payload=&voiceIdx).
                UINT32 voiceIdx = 0u;
                if (!SafeCopyBytes(&voiceIdx, payload, sizeof(voiceIdx))) {
                    hr = E_INVALIDARG;
                    break;
                }
                auto& voice = self->voices[voiceIdx];
                voice.active = false;
                voice.lastOpcode = opcode;
                voice.consumedBlocksDiv256 = 0u;
                ++voice.stopCount;
                break;
            }
            case 0x12u: {
                // XMA output consume (commandId=0xF1F1F1F1, payload=&{voiceIdx, bytes>>8}).
                SCARLETT_ACP_XMA_CONSUME_PAYLOAD consume{};
                if (!SafeCopyBytes(&consume, payload, sizeof(consume))) {
                    hr = E_INVALIDARG;
                    break;
                }
                auto& voice = self->voices[consume.voiceIndex];
                voice.active = true;
                voice.lastOpcode = opcode;
                voice.consumedBlocksDiv256 += consume.consumedBlocksDiv256;
                ++voice.consumeCount;
                break;
            }
            default: {
                UINT32 word0 = 0u;
                const bool readable = payload && SafeCopyBytes(&word0, payload, sizeof(word0));
                PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::SubmitCommand slot=2 phase=other_opcode",
                                      "this=%p opcode=%u commandId=0x%llX audioFrame=0x%X payload=%p readable=%d word0=0x%08X notification=0x%X",
                                      object, opcode, static_cast<unsigned long long>(commandId),
                                      audioFrame, payload, readable ? 1 : 0, word0, notification);
                hr = S_OK;
                break;
            }
            }

            if (SUCCEEDED(hr)) {
                ++self->totalSubmitted;
                ++self->totalCompleted;
                PostCommandCompletedLocked(self, opcode, commandId, audioFrame, false);
            }
        }

        if (SUCCEEDED(hr)) {
            SignalCompletionNotification(notification);
        }
    }

    ScarlettSubmitPerfTracker().Record(pc_compat::audio_rt::QueryQpcTicks() - tStart, false);
    SetLastError(savedLastError);
    return hr;
}

bool STDMETHODCALLTYPE ScarlettAcpHalImpl::PopMessage(ScarlettAcpHal* object,
                                                      SCARLETT_ACP_MESSAGE* outMessage)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::PopMessage slot=3 offset=0x18",
                          "this=%p outMessage=%p", object, outMessage);
    if (!object || !outMessage) {
        return false;
    }
    auto* self = static_cast<ScarlettAcpHalImpl*>(object);
    std::lock_guard<std::mutex> lock(self->stateMutex);
    if (self->msgCount == 0u || self->msgRing.empty()) {
        return false;
    }
    const SCARLETT_ACP_MESSAGE msg = self->msgRing[self->msgHead];
    if (!SafeCopyBytes(outMessage, &msg, sizeof(msg))) {
        return false;
    }
    self->msgHead = (self->msgHead + 1u) % static_cast<UINT32>(self->msgRing.size());
    --self->msgCount;
    ++self->totalMessagesConsumed;
    return true;
}

UINT32 STDMETHODCALLTYPE ScarlettAcpHalImpl::GetNumMessages(ScarlettAcpHal* object)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::GetNumMessages slot=4 offset=0x20",
                          "this=%p", object);
    if (!object) {
        return 0u;
    }
    auto* self = static_cast<ScarlettAcpHalImpl*>(object);
    std::lock_guard<std::mutex> lock(self->stateMutex);
    return self->msgCount;
}

void STDMETHODCALLTYPE ScarlettAcpHalImpl::Destroy(ScarlettAcpHal* object)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::Destroy slot=5 offset=0x28",
                          "this=%p", object);
    (void)Disconnect(object);
    delete static_cast<ScarlettAcpHalImpl*>(object);
}

template <UINT32 Slot>
HRESULT STDMETHODCALLTYPE ScarlettAcpHalImpl::ReservedSlotProbe(ScarlettAcpHal* object, UINT64 a1,
                                                                UINT64 a2, UINT64 a3, UINT64 a4)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "ScarlettAcpHal::ReservedSlotProbe",
                          "slot=%u offset=0x%02X this=%p a1=0x%llX a2=0x%llX a3=0x%llX a4=0x%llX",
                          Slot, Slot * 8u, object,
                          static_cast<unsigned long long>(a1),
                          static_cast<unsigned long long>(a2),
                          static_cast<unsigned long long>(a3),
                          static_cast<unsigned long long>(a4));
    return S_OK;
}

const ScarlettAcpHalVtable ScarlettAcpHalImpl::table{
    Connect,
    Disconnect,
    SubmitCommand,
    PopMessage,
    GetNumMessages,
    Destroy,
    ReservedSlotProbe<6u>,
    ReservedSlotProbe<7u>,
    ReservedSlotProbe<8u>,
    ReservedSlotProbe<9u>,
    ReservedSlotProbe<10u>,
    ReservedSlotProbe<11u>,
};

} // namespace pc_compat::acphal_internal

#endif // !PC_ACPHAL_DESKTOP_TEST
