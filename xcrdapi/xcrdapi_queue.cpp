#include "xcrdapi_internal.h"
#include "../debug_trace.h"

#include <chrono>
#include <cstdio>
#include <cstring>

namespace xcrdapi_internal {

// =============================================================================
// StorageQueue::QueueEntry
// =============================================================================

void StorageQueue::QueueEntry::ReleaseRefs() noexcept {
    if (file) {
        file->Release();
        file = nullptr;
    }
    if (statusArray) {
        statusArray->Release();
        statusArray = nullptr;
    }
    if (fence) {
        fence->Release();
        fence = nullptr;
    }
    if (eventHandle) {
        CloseHandle(eventHandle);
        eventHandle = nullptr;
    }
}

// =============================================================================
// StorageQueue (IDStorageQueueX / X1 / X2)
// =============================================================================

StorageQueue::StorageQueue(StorageFactory* factory, const DSTORAGE_QUEUE_DESC1& desc, HANDLE errorEvent)
    : m_factory(factory)
    , m_hasQueueSession(factory ? factory->AcquireQueueSession() : false)
    , m_continuousPool(ContinuousWorkerPool::Acquire(factory ? factory->CpuAffinity() : 0ULL))
    , m_nameStorage(desc.Name ? desc.Name : "")
    , m_desc(desc)
    , m_errorEvent(errorEvent) {
    m_desc.Name = m_nameStorage.empty() ? nullptr : m_nameStorage.c_str();
    m_channel.queue = this;
    m_channel.priority = m_desc.Priority;
    m_unfinishedReqs.reserve(128u);
    m_dispatchScratch.reserve(128u);
    m_commitScratch.reserve(64u);
    ResetErrorRecordLocked();
    m_worker = std::thread(&StorageQueue::WorkerLoop, this);
}

StorageQueue::~StorageQueue() {
    Close();
    if (m_errorEvent) {
        CloseHandle(m_errorEvent);
        m_errorEvent = nullptr;
    }
}

HRESULT STDMETHODCALLTYPE StorageQueue::QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown)) {
        *ppv = static_cast<IUnknown*>(static_cast<IDStorageQueueX2*>(this));
        AddRef();
        return S_OK;
    }
    if (IsEqualIID(riid, __uuidof(IDStorageQueueX)) || IsEqualIID(riid, kLegacyPcStorageQueueXIid)) {
        *ppv = static_cast<IDStorageQueueX*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualIID(riid, __uuidof(IDStorageQueueX1)) || IsEqualIID(riid, kLegacyPcStorageQueueX1Iid)) {
        *ppv = static_cast<IDStorageQueueX1*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualIID(riid, __uuidof(IDStorageQueueX2)) || IsEqualIID(riid, kLegacyPcStorageQueueX2Iid)) {
        *ppv = static_cast<IDStorageQueueX2*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE StorageQueue::AddRef() {
    return m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE StorageQueue::Release() {
    const ULONG remaining = m_refCount.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
        delete this;
    }
    return remaining;
}

HANDLE STDMETHODCALLTYPE StorageQueue::GetErrorEvent() {
    if (!m_errorEvent) {
        return nullptr;
    }
    HANDLE dup = nullptr;
    if (!DuplicateHandle(
            GetCurrentProcess(),
            m_errorEvent,
            GetCurrentProcess(),
            &dup,
            0u,
            FALSE,
            DUPLICATE_SAME_ACCESS)) {
        return nullptr;
    }
    return dup;
}

void STDMETHODCALLTYPE StorageQueue::RetrieveErrorRecord(_Out_ DSTORAGE_ERROR_RECORD* record) {
    if (!record) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_errorMutex);
    *record = m_errorRecord;
    {
        static std::atomic<UINT64> s_errRecCount{0};
        const UINT64 idx = s_errRecCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (idx <= 32u || (idx & (idx - 1u)) == 0u) {
            pc_compat::Trace("[pc_compat][xcrdapi] RetrieveErrorRecord #%llu q=%p fails=%u firstHr=0x%08lX",
                             static_cast<unsigned long long>(idx), static_cast<const void*>(this),
                             m_errorRecord.FailureCount,
                             static_cast<unsigned long>(m_errorRecord.FirstFailure.HResult));
        }
    }
    ResetErrorRecordLocked();
    if (m_errorEvent) {
        ResetEvent(m_errorEvent);
    }
}

void STDMETHODCALLTYPE StorageQueue::Query(_Out_ DSTORAGE_QUEUE_INFO* info) {
    if (!info) {
        return;
    }
    DSTORAGE_QUEUE_INFO1 info1{};
    Query1(&info1);
    info->Desc.SourceType             = info1.Desc.SourceType;
    info->Desc.Capacity               = info1.Desc.Capacity;
    info->Desc.Priority               = info1.Desc.Priority;
    info->Desc.Name                   = info1.Desc.Name;
    info->EmptySlotCount              = info1.EmptySlotCount;
    info->RequestCountUntilAutoSubmit = info1.RequestCountUntilAutoSubmit;
}

void STDMETHODCALLTYPE StorageQueue::Query1(_Out_ DSTORAGE_QUEUE_INFO1* info) {
    if (!info) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    info->Desc = m_desc;
    const size_t usable = static_cast<size_t>(m_desc.Capacity - 1u);
    const size_t occupied = m_staged.size() + m_submitted.size() + m_activeCount;
    info->EmptySlotCount = (occupied < usable)
        ? static_cast<UINT16>(usable - occupied)
        : 0u;
    if (m_desc.Options.AutoSubmitDisabled != 0u) {
        info->RequestCountUntilAutoSubmit = 0u;
    } else {
        const size_t halfCap = static_cast<size_t>(m_desc.Capacity / 2u);
        info->RequestCountUntilAutoSubmit = (m_staged.size() < halfCap)
            ? static_cast<UINT16>(halfCap - m_staged.size())
            : 0u;
    }
}

void StorageQueue::ResetErrorRecordLocked() noexcept {
    std::memset(&m_errorRecord, 0, sizeof(m_errorRecord));
    m_errorRecord.FailureCount = 0u;
    m_errorRecord.FirstFailure.HResult = S_OK;
    m_errorRecord.FirstFailure.CommandType = DSTORAGE_COMMAND_TYPE_NONE;
}

void StorageQueue::RecordRequestFailure(const QueueEntry& entry, HRESULT hr, const char* detail) noexcept {
    {
        std::lock_guard<std::mutex> lock(m_errorMutex);
        ++m_errorRecord.FailureCount;
        if (m_errorRecord.FailureCount == 1u) {
            m_errorRecord.FirstFailure.HResult     = hr;
            m_errorRecord.FirstFailure.CommandType = DSTORAGE_COMMAND_TYPE_REQUEST;
            auto& req = m_errorRecord.FirstFailure.Request;
            std::memset(&req, 0, sizeof(req));
            req.Options         = entry.options;
            req.Destination     = entry.destination;
            req.DestinationSize = entry.destinationSize;
            CopyTruncatedWide(req.Filename, ARRAYSIZE(req.Filename),
                              entry.file ? entry.file->Path() : entry.filenameSnapshot);
            req.FileOffset      = entry.fileOffset;
            req.Source          = entry.source;
            req.SourceSize      = entry.sourceSize;
            req.CancellationTag = entry.cancellationTag;
            CopyTruncatedNarrow(req.Name, ARRAYSIZE(req.Name), entry.name);
        }
        if (m_errorEvent) {
            SetEvent(m_errorEvent);
        }
    }
    {
        static std::atomic<UINT64> s_failTraceCount{0};
        static std::atomic<UINT64> s_nonBcPackFailTraceCount{0};
        const UINT64 idx = s_failTraceCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const bool isBcPackUnsupported = (hr == E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC);
        const UINT64 otherIdx = isBcPackUnsupported ? 0u : (s_nonBcPackFailTraceCount.fetch_add(1u, std::memory_order_relaxed) + 1u);
        if (idx <= 32u || (idx & (idx - 1u)) == 0u || (!isBcPackUnsupported && (otherIdx <= 32u || (otherIdx & (otherIdx - 1u)) == 0u))) {
            char traceMsg[640]{};
            const std::wstring& fname = entry.file ? entry.file->Path() : entry.filenameSnapshot;
            std::snprintf(
                traceMsg,
                sizeof(traceMsg),
                "[pc_compat][xcrdapi] req_fail #%llu q=%p hr=0x%08lX file=%ls off=0x%llX src=0x%X dst=0x%X "
                "z=%u bc=%u swz=%u phys=%u/%u detail=%s\n",
                static_cast<unsigned long long>(idx),
                static_cast<const void*>(this),
                static_cast<unsigned long>(hr),
                fname.empty() ? L"<mem>" : FileBasename(fname),
                static_cast<unsigned long long>(entry.fileOffset),
                entry.sourceSize,
                entry.destinationSize,
                static_cast<unsigned>(entry.options.ZlibDecompress),
                static_cast<unsigned>(entry.options.BcpackMode),
                static_cast<unsigned>(entry.options.SwizzleMode),
                static_cast<unsigned>(entry.options.SourceIsPhysicalPages),
                static_cast<unsigned>(entry.options.DestinationIsPhysicalPages),
                detail ? detail : "<none>");
            OutputDebugStringA(traceMsg);
        }
    }
    if (m_factory && detail) {
        char msg[512]{};
        std::snprintf(
            msg,
            sizeof(msg),
            "[XCRDAPI] Request failed (hr=0x%08lX, name=%s, tag=0x%llX): %s",
            static_cast<unsigned long>(hr),
            entry.name[0] ? entry.name : "<unnamed>",
            static_cast<unsigned long long>(entry.cancellationTag),
            detail);
        m_factory->DebugLog(msg);
    }
}

void StorageQueue::RecordStatusFailure(IDStorageStatusArrayX* rawPtr, UINT32 index, HRESULT hr) noexcept {
    {
        std::lock_guard<std::mutex> lock(m_errorMutex);
        ++m_errorRecord.FailureCount;
        if (m_errorRecord.FailureCount == 1u) {
            m_errorRecord.FirstFailure.HResult            = hr;
            m_errorRecord.FirstFailure.CommandType        = DSTORAGE_COMMAND_TYPE_STATUS;
            m_errorRecord.FirstFailure.Status.StatusArray = rawPtr;
            m_errorRecord.FirstFailure.Status.Index       = index;
        }
        if (m_errorEvent) {
            SetEvent(m_errorEvent);
        }
    }
    if (m_factory) {
        m_factory->OnNonRequestError();
    }
}

void StorageQueue::RecordSignalFailure(ID3D12Fence* fence, UINT64 value, HRESULT hr) noexcept {
    {
        std::lock_guard<std::mutex> lock(m_errorMutex);
        ++m_errorRecord.FailureCount;
        if (m_errorRecord.FailureCount == 1u) {
            m_errorRecord.FirstFailure.HResult      = hr;
            m_errorRecord.FirstFailure.CommandType  = DSTORAGE_COMMAND_TYPE_SIGNAL;
            m_errorRecord.FirstFailure.Signal.Fence = fence;
            m_errorRecord.FirstFailure.Signal.Value = value;
        }
        if (m_errorEvent) {
            SetEvent(m_errorEvent);
        }
    }
    if (m_factory) {
        m_factory->OnNonRequestError();
    }
}

bool StorageQueue::HasDeferredPhysicalLocked() const noexcept {
    for (const QueueEntry& queued : m_staged) {
        if (!queued.cancelled && SUCCEEDED(queued.preError) &&
            (queued.deferredDestPages || queued.deferredSrcPages)) {
            return true;
        }
    }
    return false;
}

bool StorageQueue::SubmitReadyPrefixLocked() noexcept {
    bool movedAny = false;
    while (!m_staged.empty()) {
        auto& entry = m_staged.front();
        const ULONG_PTR* savedDestPages = entry.deferredDestPages;
        if (entry.deferredDestPages && !entry.cancelled && SUCCEEDED(entry.preError)) {
            const HRESULT result = SnapshotPhysicalPages(entry.deferredDestPages, entry.destPageOffset,
                                                         entry.destinationSize, entry.destPageArray);
            if (result == HRESULT_FROM_WIN32(ERROR_NOT_READY)) {
                entry.destPageArray.clear();
                break;
            }
            entry.preError = result;
        }
        if (entry.deferredSrcPages && !entry.cancelled && SUCCEEDED(entry.preError)) {
            const HRESULT result = SnapshotPhysicalPages(entry.deferredSrcPages, entry.srcPageOffset,
                                                         entry.sourceSize, entry.srcPageArray);
            if (result == HRESULT_FROM_WIN32(ERROR_NOT_READY)) {
                entry.srcPageArray.clear();
                if (savedDestPages) {
                    entry.destPageArray.clear();
                    entry.deferredDestPages = savedDestPages;
                }
                break;
            }
            entry.preError = result;
        }
        entry.deferredDestPages = nullptr;
        entry.deferredSrcPages = nullptr;
        m_submitted.push_back(std::move(entry));
        m_staged.pop_front();
        movedAny = true;
    }
    if (movedAny) {
        m_workCv.notify_one();
    }
    return movedAny;
}

void StorageQueue::SubmitLocked() noexcept {
    if (m_staged.empty()) {
        return;
    }
    while (!m_staged.empty()) {
        auto& entry = m_staged.front();
        if (entry.deferredDestPages && !entry.cancelled && SUCCEEDED(entry.preError)) {
            // The caller populates/updates destination PFNs before Submit().
            // Snapshot here on the submitting thread after FlushPageMapQueue(), before the worker starts.
            const HRESULT result = SnapshotPhysicalPages(entry.deferredDestPages, entry.destPageOffset,
                                                         entry.destinationSize, entry.destPageArray);
            entry.preError = result == HRESULT_FROM_WIN32(ERROR_NOT_READY)
                ? E_DSTORAGE_ACCESS_VIOLATION : result;
            static std::atomic<uint64_t> resolved{0};
            static std::atomic<uint64_t> failed{0};
            auto& counter = SUCCEEDED(result) ? resolved : failed;
            if (pc_compat::ShouldSampleHotTrace(counter)) {
                const uint64_t pfn0 = entry.destPageArray.empty()
                    ? 0ull : static_cast<uint64_t>(entry.destPageArray[0]);
                const std::wstring& fname = entry.file ? entry.file->Path() : entry.filenameSnapshot;
                pc_compat::Trace("[pc_compat][xcrdapi] submit physical dest #%llu file=%ls off=0x%llX pages=%zu pfn0=0x%llX hr=0x%08lX",
                                 static_cast<unsigned long long>(counter.load(std::memory_order_relaxed)),
                                 fname.empty() ? L"<mem>" : FileBasename(fname),
                                 static_cast<unsigned long long>(entry.fileOffset),
                                 entry.destPageArray.size(),
                                 static_cast<unsigned long long>(pfn0),
                                 static_cast<unsigned long>(entry.preError));
            }
        }
        entry.deferredDestPages = nullptr;
        if (entry.deferredSrcPages && !entry.cancelled && SUCCEEDED(entry.preError)) {
            const HRESULT result = SnapshotPhysicalPages(entry.deferredSrcPages, entry.srcPageOffset,
                                                         entry.sourceSize, entry.srcPageArray);
            entry.preError = result == HRESULT_FROM_WIN32(ERROR_NOT_READY)
                ? E_DSTORAGE_ACCESS_VIOLATION : result;
        }
        entry.deferredSrcPages = nullptr;
        m_submitted.push_back(std::move(entry));
        m_staged.pop_front();
    }
    m_workCv.notify_one();
}

void StorageQueue::EnqueueInternal(QueueEntry&& entry) {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_closing || m_closed) {
        lock.unlock();
        if (entry.kind == EntryKind::Status && entry.statusArray) {
            entry.statusArray->Complete(entry.statusIndex, E_DSTORAGE_QUEUE_CLOSED);
            RecordStatusFailure(entry.rawStatusPtr, entry.statusIndex, E_DSTORAGE_QUEUE_CLOSED);
        } else if (entry.kind == EntryKind::Request) {
            RecordRequestFailure(entry, E_DSTORAGE_QUEUE_CLOSED, "queue is closed");
        } else if (entry.kind == EntryKind::Signal) {
            RecordSignalFailure(entry.fence, entry.fenceValue, E_DSTORAGE_QUEUE_CLOSED);
        }
        entry.ReleaseRefs();
        return;
    }

    const size_t usable = static_cast<size_t>(m_desc.Capacity - 1u);
    const size_t halfCap = static_cast<size_t>(m_desc.Capacity / 2u);

    while ((m_staged.size() + m_submitted.size() + m_activeCount) >= usable) {
        if (m_desc.Options.AutoSubmitDisabled == 0u && !m_staged.empty()) {
            if (!HasDeferredPhysicalLocked()) {
                SubmitLocked();
            } else if ((m_submitted.size() + m_activeCount) == 0u) {
                // All slots are staged and at least one entry awaits deferred PFN mapping.
                // Submit any ready leading entries first; if the head itself is still NOT_READY,
                // briefly yield/wait for FlushPageMapQueue() or an external Submit()/Close()
                // before falling back to SubmitLocked() to prevent deadlock.
                if (!SubmitReadyPrefixLocked()) {
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
                    while (!m_closing && !m_closed &&
                           (m_staged.size() + m_submitted.size() + m_activeCount) >= usable &&
                           (m_submitted.size() + m_activeCount) == 0u &&
                           !m_staged.empty()) {
                        if (SubmitReadyPrefixLocked()) {
                            break;
                        }
                        if (std::chrono::steady_clock::now() >= deadline) {
                            SubmitLocked();
                            break;
                        }
                        m_slotCv.wait_for(lock, std::chrono::milliseconds(1), [this, usable]() {
                            return m_closing || m_closed ||
                                   ((m_staged.size() + m_submitted.size() + m_activeCount) < usable);
                        });
                    }
                }
            }
        }
        if (m_closing || m_closed) {
            lock.unlock();
            if (entry.kind == EntryKind::Status && entry.statusArray) {
                entry.statusArray->Complete(entry.statusIndex, E_DSTORAGE_QUEUE_CLOSED);
                RecordStatusFailure(entry.rawStatusPtr, entry.statusIndex, E_DSTORAGE_QUEUE_CLOSED);
            } else if (entry.kind == EntryKind::Request) {
                RecordRequestFailure(entry, E_DSTORAGE_QUEUE_CLOSED, "queue closed while waiting for slot");
            } else if (entry.kind == EntryKind::Signal) {
                RecordSignalFailure(entry.fence, entry.fenceValue, E_DSTORAGE_QUEUE_CLOSED);
            }
            entry.ReleaseRefs();
            return;
        }
        if ((m_staged.size() + m_submitted.size() + m_activeCount) < usable) {
            break;
        }
        m_slotCv.wait(lock, [this, usable]() {
            return m_closing || m_closed ||
                   ((m_staged.size() + m_submitted.size() + m_activeCount) < usable);
        });
        if (m_closing || m_closed) {
            lock.unlock();
            if (entry.kind == EntryKind::Status && entry.statusArray) {
                entry.statusArray->Complete(entry.statusIndex, E_DSTORAGE_QUEUE_CLOSED);
                RecordStatusFailure(entry.rawStatusPtr, entry.statusIndex, E_DSTORAGE_QUEUE_CLOSED);
            } else if (entry.kind == EntryKind::Request) {
                RecordRequestFailure(entry, E_DSTORAGE_QUEUE_CLOSED, "queue closed while waiting for slot");
            } else if (entry.kind == EntryKind::Signal) {
                RecordSignalFailure(entry.fence, entry.fenceValue, E_DSTORAGE_QUEUE_CLOSED);
            }
            entry.ReleaseRefs();
            return;
        }
    }

    if (entry.file && GetReadTraceFilter().filename[0] && GetReadTraceFilter().Matches(
            FileBasename(entry.file->Path()), entry.fileOffset, entry.sourceSize)) {
        entry.traceId = g_nextReadTraceId.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    m_staged.push_back(std::move(entry));

    if (m_desc.Options.AutoSubmitDisabled == 0u && m_staged.size() >= halfCap && !HasDeferredPhysicalLocked()) {
        SubmitLocked();
    }
}

void STDMETHODCALLTYPE StorageQueue::EnqueueRequest(_In_ const DSTORAGE_REQUEST* request) {
    QueueEntry entry{};
    entry.kind = EntryKind::Request;

    if (!request) {
        entry.preError = E_INVALIDARG;
        EnqueueInternal(std::move(entry));
        return;
    }

    entry.options          = request->Options;
    entry.destination      = request->Destination;
    entry.destinationSize  = request->DestinationSize;
    entry.sourceSize       = request->SourceSize;
    entry.intermediateSize = request->IntermediateSize;
    entry.cancellationTag  = request->CancellationTag;
    CopyTruncatedNarrow(entry.name, ARRAYSIZE(entry.name), request->Name);

    if (request->Options.DestinationIsPhysicalPages != 0u) {
        entry.destPageOffset = request->DestinationPageOffset;
        if (request->DestinationSize > 0u) {
            if (!request->DestinationPageArray) {
                entry.preError = E_DSTORAGE_ACCESS_VIOLATION;
            } else {
                // Always defer PFN snapshot until Submit() so that FlushPageMapQueue()
                // updates reused VA slots before reading PFNs (unmap never zeroes old PFNs).
                entry.deferredDestPages = request->DestinationPageArray;
            }
        }
    }

    if (request->Options.SourceType == DSTORAGE_REQUEST_SOURCE_FILE) {
        entry.fileOffset = request->FileOffset;
        if (request->File) {
            void* internalPtr = nullptr;
            if (SUCCEEDED(request->File->QueryInterface(kIID_InternalStorageFile, &internalPtr)) && internalPtr) {
                entry.file = static_cast<StorageFile*>(internalPtr);
            } else {
                entry.preError = E_DSTORAGE_INVALID_FILE_HANDLE;
            }
        } else {
            entry.preError = E_DSTORAGE_INVALID_FILE_HANDLE;
        }
    } else {
        entry.source = request->Source;
        if (request->Options.SourceIsPhysicalPages != 0u) {
            entry.srcPageOffset = request->SourcePageOffset;
            if (request->SourceSize > 0u && SUCCEEDED(entry.preError)) {
                if (!request->SourcePageArray) {
                    entry.preError = E_DSTORAGE_ACCESS_VIOLATION;
                } else {
                    entry.deferredSrcPages = request->SourcePageArray;
                }
            }
        }
    }

    if (SUCCEEDED(entry.preError)) {
        if (request->Options.Reserved != 0ULL) {
            entry.preError = E_DSTORAGE_RESERVED_FIELDS;
        } else if (request->Options.SourceType != m_desc.SourceType) {
            entry.preError = E_DSTORAGE_INVALID_SOURCE_TYPE;
        }
    }

    EnqueueInternal(std::move(entry));
}

void STDMETHODCALLTYPE StorageQueue::EnqueueStatus(_In_ IDStorageStatusArrayX* statusArray, UINT32 index) {
    QueueEntry entry{};
    entry.kind         = EntryKind::Status;
    entry.rawStatusPtr = statusArray;
    entry.statusIndex  = index;

    if (!statusArray) {
        entry.preError = E_DSTORAGE_INVALID_STATUS_ARRAY;
        EnqueueInternal(std::move(entry));
        return;
    }

    void* internalPtr = nullptr;
    if (FAILED(statusArray->QueryInterface(kIID_InternalStorageStatusArray, &internalPtr)) || !internalPtr) {
        entry.preError = E_DSTORAGE_INVALID_STATUS_ARRAY;
        EnqueueInternal(std::move(entry));
        return;
    }

    entry.statusArray = static_cast<StorageStatusArray*>(internalPtr);
    if (!entry.statusArray->MarkPending(index)) {
        entry.preError = E_DSTORAGE_INDEX_BOUND;
    }

    EnqueueInternal(std::move(entry));
}

void STDMETHODCALLTYPE StorageQueue::EnqueueSignal(_In_ ID3D12Fence* fence, UINT64 value) {
    QueueEntry entry{};
    entry.kind       = EntryKind::Signal;
    entry.fence      = fence;
    entry.fenceValue = value;

    if (!fence) {
        entry.preError = E_DSTORAGE_INVALID_FENCE;
    } else {
        fence->AddRef();
    }

    EnqueueInternal(std::move(entry));
}

void STDMETHODCALLTYPE StorageQueue::EnqueueSetEvent(HANDLE handle) {
    QueueEntry entry{};
    entry.kind = EntryKind::SetEvent;

    if (!handle || handle == INVALID_HANDLE_VALUE) {
        entry.preError = E_INVALIDARG;
    } else {
        HANDLE dup = nullptr;
        if (!DuplicateHandle(
                GetCurrentProcess(),
                handle,
                GetCurrentProcess(),
                &dup,
                0u,
                FALSE,
                DUPLICATE_SAME_ACCESS)) {
            entry.preError = LastWin32ErrorAsHResult(ERROR_INVALID_HANDLE);
        } else {
            entry.eventHandle = dup;
        }
    }

    EnqueueInternal(std::move(entry));
}

void STDMETHODCALLTYPE StorageQueue::Submit() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closing || m_closed) {
        return;
    }
    SubmitLocked();
}

void STDMETHODCALLTYPE StorageQueue::CancelRequestsWithTag(UINT64 mask, UINT64 value) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto cancelIn = [mask, value](std::deque<QueueEntry>& q) {
        for (QueueEntry& e : q) {
            if (e.kind == EntryKind::Request && ((e.cancellationTag & mask) == value)) {
                e.cancelled = true;
            }
        }
    };
    cancelIn(m_staged);
    cancelIn(m_submitted);
    bool cancelledPendingInFlight = false;
    for (auto& slotPtr : m_inFlight) {
        if (slotPtr && slotPtr->entry.kind == EntryKind::Request &&
            ((slotPtr->entry.cancellationTag & mask) == value)) {
            slotPtr->entry.cancelled = true;
            slotPtr->cancelFlag.store(true, std::memory_order_release);
            if (slotPtr->state == SlotState::Pending) {
                cancelledPendingInFlight = true;
            }
        }
    }
    if (cancelledPendingInFlight) {
        m_workCv.notify_one();
    }
}

void STDMETHODCALLTYPE StorageQueue::Close() {
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_closing) {
            m_drainCv.wait(lock, [this]() { return m_closed; });
            return;
        }
        m_closing = true;
        // Retire unsubmitted entries as E_DSTORAGE_QUEUE_CLOSED.
        while (!m_staged.empty()) {
            QueueEntry e = std::move(m_staged.front());
            m_staged.pop_front();
            e.deferredDestPages = nullptr;
            e.deferredSrcPages = nullptr;
            if (SUCCEEDED(e.preError)) {
                e.preError = E_DSTORAGE_QUEUE_CLOSED;
            }
            m_submitted.push_back(std::move(e));
        }
        m_workCv.notify_all();
        m_slotCv.notify_all();

        m_drainCv.wait(lock, [this]() {
            return m_submitted.empty() && m_activeCount == 0u;
        });

        m_stopWorker = true;
        m_workCv.notify_all();
    }

    if (m_worker.joinable() && m_worker.get_id() != std::this_thread::get_id()) {
        m_worker.join();
    }
    if (m_continuousPool) {
        m_continuousPool->UnregisterChannel(&m_channel);
        ContinuousWorkerPool* cp = m_continuousPool;
        m_continuousPool = nullptr;
        ContinuousWorkerPool::Release(cp);
    }
    if (m_hasQueueSession && m_factory) {
        m_hasQueueSession = false;
        m_factory->ReleaseQueueSession();
    }
    if (m_factory) {
        m_factory->OnQueueClosed(m_desc.Priority);
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    m_closed = true;
    m_drainCv.notify_all();
}

} // namespace xcrdapi_internal
