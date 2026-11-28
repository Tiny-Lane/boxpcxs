#include "acphal_internal.h"

#include <chrono>

namespace pc_compat::acphal_internal {

AcpHalImpl::~AcpHalImpl()
{
    Disconnect();
    if (messageEvent_) {
        CloseHandle(messageEvent_);
    }
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::QueryInterface(REFIID riid, void** ppvObject)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::QueryInterface slot=0 offset=0x00",
                          "this=%p riid=%p out=%p", static_cast<IAcpHal*>(this), &riid, ppvObject);
    if (!ppvObject) {
        return E_POINTER;
    }
    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IAcpHal)) {
        *ppvObject = static_cast<IAcpHal*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE AcpHalImpl::AddRef()
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::AddRef slot=1 offset=0x08",
                          "this=%p", static_cast<IAcpHal*>(this));
    return refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE AcpHalImpl::Release()
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::Release slot=2 offset=0x10",
                          "this=%p", static_cast<IAcpHal*>(this));
    const ULONG remaining = refCount_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
        delete this;
    }
    return remaining;
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::Connect(UINT32 commandQueueLength, UINT32 messageQueueLength)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::Connect slot=3 offset=0x18",
                          "this=%p commandQueueLength=%u messageQueueLength=%u",
                          static_cast<IAcpHal*>(this), commandQueueLength, messageQueueLength);
    if (commandQueueLength == 0u || commandQueueLength > ACP_MAX_QUEUE_LENGTH ||
        messageQueueLength == 0u || messageQueueLength > ACP_MAX_QUEUE_LENGTH) {
        return E_INVALIDARG;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (connected_) {
        return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
    }

    commandRing_.assign(commandQueueLength, CommandEntry{});
    messageRing_.assign(messageQueueLength, ACP_MESSAGE{});
    cmdHead_ = 0u;
    cmdTail_ = 0u;
    cmdCount_ = 0u;
    msgHead_ = 0u;
    msgTail_ = 0u;
    msgCount_ = 0u;
    nextSequence_ = 1u;
    totalCommandsSubmitted_ = 0u;
    totalCommandsCompleted_ = 0u;
    totalMessagesPosted_ = 0u;
    totalMessagesConsumed_ = 0u;
    flowgraphs_.clear();
    loadedFirmware_.clear();
    connected_ = true;

    if (messageEvent_) {
        ResetEvent(messageEvent_);
    }
    AudioHostController::Instance().OnSessionConnected();
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::Disconnect()
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::Disconnect slot=4 offset=0x20",
                          "this=%p", static_cast<IAcpHal*>(this));
    bool wasConnected = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wasConnected = connected_;
        connected_ = false;
        commandRing_.clear();
        messageRing_.clear();
        cmdHead_ = 0u;
        cmdTail_ = 0u;
        cmdCount_ = 0u;
        msgHead_ = 0u;
        msgTail_ = 0u;
        msgCount_ = 0u;
        flowgraphs_.clear();
        loadedFirmware_.clear();
        if (messageEvent_) {
            ResetEvent(messageEvent_);
        }
    }
    messageCv_.notify_all();
    if (wasConnected) {
        AudioHostController::Instance().OnSessionDisconnected();
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::SubmitCommand(
    ACP_COMMAND_TYPE commandType,
    ACP_COMMAND_ID commandId,
    UINT32 commandFlags,
    const void* commandData)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::SubmitCommand slot=5 offset=0x28",
                          "this=%p commandType=%u commandId=%u flags=0x%X data=%p",
                          static_cast<IAcpHal*>(this), static_cast<UINT32>(commandType),
                          static_cast<UINT32>(commandId), commandFlags, commandData);
    if (static_cast<UINT32>(commandType) >= static_cast<UINT32>(ACP_COMMAND_TYPE_MAX)) {
        return E_INVALIDARG;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    if (!connected_) {
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }
    if (cmdCount_ >= commandRing_.size()) {
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    }

    const bool postCompletion = (commandFlags & ACP_COMMAND_FLAG_SUPPRESS_COMPLETION) == 0u;
    if (postCompletion && msgCount_ >= messageRing_.size()) {
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    }

    // Validate required payload pointers synchronously before queuing.
    if (commandType == ACP_COMMAND_TYPE_DMA && !commandData) {
        return E_INVALIDARG;
    }

    // Push into command ring buffer.
    commandRing_[cmdTail_] = CommandEntry{commandType, commandId, commandFlags};
    cmdTail_ = (cmdTail_ + 1u) % static_cast<UINT32>(commandRing_.size());
    ++cmdCount_;
    ++totalCommandsSubmitted_;

    // Execute command semantics.
    HRESULT cmdResult = S_OK;
    UINT32 bytesTransferred = 0u;
    UINT32 contextIndex = 0u;
    UINT32 flowgraphId = 0u;

    switch (commandType) {
    case ACP_COMMAND_TYPE_NOOP:
    case ACP_COMMAND_TYPE_SYNC:
        cmdResult = S_OK;
        break;

    case ACP_COMMAND_TYPE_DMA: {
        const auto* dma = static_cast<const ACP_DMA_COMMAND_DATA*>(commandData);
        cmdResult = ApuHeapManager::Instance().CopyApuMemory(
            dma->apuSourceAddress, dma->apuDestAddress, dma->sizeInBytes);
        if (SUCCEEDED(cmdResult)) {
            bytesTransferred = dma->sizeInBytes;
        }
        break;
    }

    case ACP_COMMAND_TYPE_FLOWGRAPH_SUBMIT: {
        if (commandData) {
            const auto* fg = static_cast<const ACP_FLOWGRAPH_COMMAND_DATA*>(commandData);
            flowgraphId = fg->flowgraphId;
            if (fg->apuFlowgraphAddress != APU_INVALID_ADDRESS) {
                const bool valid =
                    (fg->sizeInBytes > 0u)
                        ? ApuHeapManager::Instance().IsApuRangeValid(fg->apuFlowgraphAddress,
                                                                     fg->sizeInBytes)
                        : (ApuHeapManager::Instance().MapApu(fg->apuFlowgraphAddress) != nullptr);
                if (!valid) {
                    cmdResult = E_INVALIDARG;
                }
            }
            if (SUCCEEDED(cmdResult)) {
                flowgraphs_[fg->flowgraphId] = FlowgraphState::Running;
            }
        }
        break;
    }

    case ACP_COMMAND_TYPE_FLOWGRAPH_SUSPEND: {
        if (commandData) {
            const auto* fg = static_cast<const ACP_FLOWGRAPH_COMMAND_DATA*>(commandData);
            flowgraphId = fg->flowgraphId;
            const auto it = flowgraphs_.find(fg->flowgraphId);
            if (it == flowgraphs_.end()) {
                cmdResult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            } else {
                it->second = FlowgraphState::Suspended;
            }
        }
        break;
    }

    case ACP_COMMAND_TYPE_FLOWGRAPH_RESUME: {
        if (commandData) {
            const auto* fg = static_cast<const ACP_FLOWGRAPH_COMMAND_DATA*>(commandData);
            flowgraphId = fg->flowgraphId;
            const auto it = flowgraphs_.find(fg->flowgraphId);
            if (it == flowgraphs_.end()) {
                cmdResult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            } else {
                it->second = FlowgraphState::Running;
            }
        }
        break;
    }

    case ACP_COMMAND_TYPE_FLOWGRAPH_TERMINATE: {
        if (commandData) {
            const auto* fg = static_cast<const ACP_FLOWGRAPH_COMMAND_DATA*>(commandData);
            flowgraphId = fg->flowgraphId;
            const auto it = flowgraphs_.find(fg->flowgraphId);
            if (it == flowgraphs_.end()) {
                cmdResult = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            } else {
                flowgraphs_.erase(it);
            }
        }
        break;
    }

    case ACP_COMMAND_TYPE_CONFIGURE_SHAPE_CONTEXTS:
    case ACP_COMMAND_TYPE_SHAPE_PROCESS: {
        const bool process = commandType == ACP_COMMAND_TYPE_SHAPE_PROCESS;
        if (commandData) {
            ACP_SHAPE_COMMAND_DATA shape{};
            if (!SafeCopyBytes(&shape, commandData, sizeof(shape))) {
                cmdResult = E_INVALIDARG;
                break;
            }
            contextIndex = shape.contextIndex;
            cmdResult = ShapeContextManager::Instance().Submit(shape, process, bytesTransferred);
        } else if (process) {
            cmdResult = E_INVALIDARG;
        } else if (!ShapeContextManager::Instance().IsAllocated()) {
            cmdResult = HRESULT_FROM_WIN32(ERROR_NOT_READY);
        }
        break;
    }

    case ACP_COMMAND_TYPE_LOAD_FIRMWARE: {
        if (commandData) {
            const auto* fw = static_cast<const ACP_FIRMWARE_COMMAND_DATA*>(commandData);
            if (fw->apuBufferAddress != APU_INVALID_ADDRESS) {
                const bool valid =
                    (fw->sizeInBytes > 0u)
                        ? ApuHeapManager::Instance().IsApuRangeValid(fw->apuBufferAddress,
                                                                     fw->sizeInBytes)
                        : (ApuHeapManager::Instance().MapApu(fw->apuBufferAddress) != nullptr);
                if (!valid) {
                    cmdResult = E_INVALIDARG;
                }
            }
            if (SUCCEEDED(cmdResult)) {
                loadedFirmware_[fw->firmwareId] = true;
            }
        }
        break;
    }

    case ACP_COMMAND_TYPE_UNLOAD_FIRMWARE: {
        if (commandData) {
            const auto* fw = static_cast<const ACP_FIRMWARE_COMMAND_DATA*>(commandData);
            loadedFirmware_.erase(fw->firmwareId);
        }
        break;
    }

    case ACP_COMMAND_TYPE_SEND_FIRMWARE_MESSAGE: {
        if (commandData) {
            const auto* fw = static_cast<const ACP_FIRMWARE_COMMAND_DATA*>(commandData);
            if (fw->apuBufferAddress != APU_INVALID_ADDRESS &&
                ApuHeapManager::Instance().MapApu(fw->apuBufferAddress) == nullptr) {
                cmdResult = E_INVALIDARG;
            }
        }
        break;
    }

    case ACP_COMMAND_TYPE_MAX:
    default:
        cmdResult = E_INVALIDARG;
        break;
    }

    // Retire command from command ring buffer.
    cmdHead_ = (cmdHead_ + 1u) % static_cast<UINT32>(commandRing_.size());
    --cmdCount_;
    ++totalCommandsCompleted_;

    if (postCompletion) {
        ACP_MESSAGE msg{};
        msg.type = ACP_MESSAGE_TYPE_COMMAND_COMPLETED;
        msg.sequenceNumber = nextSequence_++;
        msg.timestampQpc = QueryTimestampQpc();
        msg.commandCompleted.commandId = commandId;
        msg.commandCompleted.commandType = commandType;
        msg.commandCompleted.result = cmdResult;
        msg.commandCompleted.bytesTransferred = bytesTransferred;
        msg.commandCompleted.contextIndex = contextIndex;
        msg.commandCompleted.flowgraphId = flowgraphId;

        messageRing_[msgTail_] = msg;
        msgTail_ = (msgTail_ + 1u) % static_cast<UINT32>(messageRing_.size());
        ++msgCount_;
        ++totalMessagesPosted_;

        if (messageEvent_) {
            SetEvent(messageEvent_);
        }
        lock.unlock();
        messageCv_.notify_one();
    }

    return S_OK;
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::GetMessage(ACP_MESSAGE* message, BOOL wait)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::GetMessage slot=6 offset=0x30",
                          "this=%p message=%p wait=%d", static_cast<IAcpHal*>(this), message, wait);
    if (!message) {
        return E_POINTER;
    }
    *message = {};

    std::unique_lock<std::mutex> lock(mutex_);
    if (!connected_) {
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }

    if (msgCount_ == 0u) {
        if (!wait) {
            return S_FALSE;
        }
        messageCv_.wait(lock, [this]() { return !connected_ || msgCount_ > 0u; });
        if (!connected_) {
            return HRESULT_FROM_WIN32(ERROR_NOT_READY);
        }
    }

    *message = messageRing_[msgHead_];
    msgHead_ = (msgHead_ + 1u) % static_cast<UINT32>(messageRing_.size());
    --msgCount_;
    ++totalMessagesConsumed_;

    if (msgCount_ == 0u && messageEvent_) {
        ResetEvent(messageEvent_);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::WaitForMessage(UINT32 timeoutMilliseconds)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::WaitForMessage slot=7 offset=0x38",
                          "this=%p timeoutMs=%u", static_cast<IAcpHal*>(this), timeoutMilliseconds);
    std::unique_lock<std::mutex> lock(mutex_);
    if (!connected_) {
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }
    if (msgCount_ > 0u) {
        return S_OK;
    }
    if (timeoutMilliseconds == 0u) {
        return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    }

    if (timeoutMilliseconds == INFINITE) {
        messageCv_.wait(lock, [this]() { return !connected_ || msgCount_ > 0u; });
    } else {
        messageCv_.wait_for(
            lock,
            std::chrono::milliseconds(timeoutMilliseconds),
            [this]() { return !connected_ || msgCount_ > 0u; });
    }

    if (!connected_) {
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }
    return (msgCount_ > 0u) ? S_OK : HRESULT_FROM_WIN32(WAIT_TIMEOUT);
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::GetQueueStatus(ACP_QUEUE_STATUS* status)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::GetQueueStatus slot=8 offset=0x40",
                          "this=%p status=%p", static_cast<IAcpHal*>(this), status);
    if (!status) {
        return E_POINTER;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    status->connected = connected_ ? TRUE : FALSE;
    status->commandQueueCapacity = static_cast<UINT32>(commandRing_.size());
    status->commandQueueDepth = cmdCount_;
    status->messageQueueCapacity = static_cast<UINT32>(messageRing_.size());
    status->messageQueueDepth = msgCount_;
    status->activeFlowgraphs = static_cast<UINT32>(flowgraphs_.size());
    status->totalCommandsSubmitted = totalCommandsSubmitted_;
    status->totalCommandsCompleted = totalCommandsCompleted_;
    status->totalMessagesPosted = totalMessagesPosted_;
    status->totalMessagesConsumed = totalMessagesConsumed_;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::FlushCommands()
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::FlushCommands slot=9 offset=0x48",
                          "this=%p", static_cast<IAcpHal*>(this));
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_) {
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }
    cmdHead_ = 0u;
    cmdTail_ = 0u;
    cmdCount_ = 0u;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::FlushMessages()
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::FlushMessages slot=10 offset=0x50",
                          "this=%p", static_cast<IAcpHal*>(this));
    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_) {
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }
    msgHead_ = 0u;
    msgTail_ = 0u;
    msgCount_ = 0u;
    if (messageEvent_) {
        ResetEvent(messageEvent_);
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE AcpHalImpl::SetMessageEvent(HANDLE eventHandle)
{
    PC_COMPAT_AUDIO_TRACE("AcpHal.dll", "IAcpHal::SetMessageEvent slot=11 offset=0x58",
                          "this=%p event=%p", static_cast<IAcpHal*>(this), eventHandle);
    HANDLE duplicated = nullptr;
    if (eventHandle) {
        if (!DuplicateHandle(GetCurrentProcess(),
                             eventHandle,
                             GetCurrentProcess(),
                             &duplicated,
                             EVENT_MODIFY_STATE,
                             FALSE,
                             0u)) {
            const DWORD err = GetLastError();
            return HRESULT_FROM_WIN32(err == ERROR_SUCCESS ? ERROR_INVALID_HANDLE : err);
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (messageEvent_) {
        CloseHandle(messageEvent_);
    }
    messageEvent_ = duplicated;
    if (messageEvent_) {
        if (connected_ && msgCount_ > 0u) {
            SetEvent(messageEvent_);
        } else {
            ResetEvent(messageEvent_);
        }
    }
    return S_OK;
}

} // namespace pc_compat::acphal_internal
