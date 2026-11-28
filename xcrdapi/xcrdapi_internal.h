#pragma once

#include "dstorage_xs_abi.h"
#include "xcrdapi_write_notify.h"
#include "../page_audit_ring.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" pc_compat::XcrdapiAuditRing g_xcrdapiAuditRing;

namespace xcrdapi_internal {

inline constexpr UINT32 kTraceSampleSize = 16u;
extern std::atomic<UINT64> g_nextReadTraceId;

// Internal private IIDs used exclusively for safe in-process downcasts from
// caller-supplied COM interface pointers without trusting foreign vtables.
// {2F6A9A61-3F8A-4D7E-A71F-81B09E2C1B01}
inline constexpr GUID kIID_InternalStorageFile = {
    0x2f6a9a61u, 0x3f8au, 0x4d7eu, {0xa7u, 0x1fu, 0x81u, 0xb0u, 0x9eu, 0x2cu, 0x1bu, 0x01u}
};
// {2F6A9A61-3F8A-4D7E-A71F-81B09E2C1B02}
inline constexpr GUID kIID_InternalStorageStatusArray = {
    0x2f6a9a61u, 0x3f8au, 0x4d7eu, {0xa7u, 0x1fu, 0x81u, 0xb0u, 0x9eu, 0x2cu, 0x1bu, 0x02u}
};

struct ReadTraceFilter {
    wchar_t filename[MAX_PATH]{};
    UINT64 offsets[2]{};
    unsigned count = 0;

    bool Matches(const wchar_t* basename, UINT64 offset, UINT32 size) const noexcept {
        if (!filename[0] || size == 0 || _wcsicmp(filename, basename) != 0) return false;
        for (unsigned i = 0; i < count; ++i) {
            const UINT64 target = offsets[i];
            if (target >= offset ? target - offset < size : offset - target < kTraceSampleSize) return true;
        }
        return count == 0;
    }
};

const ReadTraceFilter& GetReadTraceFilter() noexcept;
const wchar_t* FileBasename(const std::wstring& path) noexcept;
void TraceReadSample(const void* queue, UINT64 request, UINT64 fileOffset,
                     const uint8_t* address, UINT32 size) noexcept;

inline HRESULT LastWin32ErrorAsHResult(DWORD fallback = ERROR_GEN_FAILURE) noexcept {
    const DWORD err = GetLastError();
    return HRESULT_FROM_WIN32(err == ERROR_SUCCESS ? fallback : err);
}

inline bool IsValidPriority(DSTORAGE_PRIORITY p) noexcept {
    return p == DSTORAGE_PRIORITY_LOW ||
           p == DSTORAGE_PRIORITY_NORMAL ||
           p == DSTORAGE_PRIORITY_HIGH ||
           p == DSTORAGE_PRIORITY_REALTIME;
}

inline bool IsValidSourceType(DSTORAGE_REQUEST_SOURCE_TYPE s) noexcept {
    return s == DSTORAGE_REQUEST_SOURCE_FILE ||
           s == DSTORAGE_REQUEST_SOURCE_MEMORY;
}

inline DSTORAGE_PRIORITY_STATS& SelectPriorityStats(DSTORAGE_STATS& stats, DSTORAGE_PRIORITY p) noexcept {
    switch (p) {
    case DSTORAGE_PRIORITY_LOW:      return stats.LowPriorityStats;
    case DSTORAGE_PRIORITY_NORMAL:   return stats.NormalPriorityStats;
    case DSTORAGE_PRIORITY_HIGH:     return stats.HighPriorityStats;
    case DSTORAGE_PRIORITY_REALTIME: return stats.RealtimePriorityStats;
    default:                         return stats.NormalPriorityStats;
    }
}

inline void CopyTruncatedNarrow(char* dst, size_t dstCap, const char* src) noexcept {
    if (!dst || dstCap == 0u) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    size_t i = 0u;
    for (; i + 1u < dstCap && src[i] != '\0'; ++i) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

inline void CopyTruncatedWide(wchar_t* dst, size_t dstCap, const std::wstring& src) noexcept {
    if (!dst || dstCap == 0u) {
        return;
    }
    dst[0] = L'\0';
    const size_t n = (std::min)(src.size(), dstCap - 1u);
    if (n > 0u) {
        std::wmemcpy(dst, src.data(), n);
    }
    dst[n] = L'\0';
}

struct XMemPhysicalBridge {
    using QuerySpanFn = BOOL(WINAPI*)(const ULONG_PTR*, UINT16, SIZE_T, SIZE_T*);
    using WritePagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
    using ReadPagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
    using TranslateAliasFn = UINT64(WINAPI*)(UINT64);
    QuerySpanFn querySpan = nullptr;
    WritePagesFn writePages = nullptr;
    ReadPagesFn readPages = nullptr;
    TranslateAliasFn translateAlias = nullptr;

    bool Available() const noexcept {
        return querySpan && writePages && readPages;
    }
};

XMemPhysicalBridge ResolveXMemPhysicalBridge() noexcept;
bool TrySafeMemcpyToDest(void* dst, const void* src, size_t size, DWORD* outExceptionCode) noexcept;
bool TrySafeMemmove(void* dst, const void* src, size_t size, DWORD* outExceptionCode) noexcept;
HRESULT SnapshotPhysicalPages(const ULONG_PTR* pageArray, UINT16 offset, UINT32 size,
                              std::vector<ULONG_PTR>& pages) noexcept;

// Zero-overhead when no consumer has registered a callback or drained ranges.
void NotifyCompletedWriteRange(void* destVa, uint64_t byteSize) noexcept;

struct WorkerScratch {
    HANDLE ioEvent = nullptr;

    WorkerScratch() noexcept;
    ~WorkerScratch();

    WorkerScratch(const WorkerScratch&) = delete;
    WorkerScratch& operator=(const WorkerScratch&) = delete;
};

WorkerScratch& GetThreadLocalScratch() noexcept;

// Store byte service in 1/1000-byte units to retain precision at all weights.
class PriorityByteScheduler {
public:
    void Activate(size_t tier) noexcept {
        m_service[tier] = (std::max)(m_service[tier], m_virtualTime);
    }

    size_t Select(const std::array<bool, DSTORAGE_PRIORITY_COUNT>& available) const noexcept {
        size_t selected = available.size();
        for (size_t tier = available.size(); tier-- > 0;) {
            if (available[tier] && (selected == available.size() || m_service[tier] < m_service[selected])) {
                selected = tier;
            }
        }
        return selected;
    }

    void Charge(size_t tier, UINT32 bytes) noexcept {
        constexpr std::array<UINT64, DSTORAGE_PRIORITY_COUNT> cost{1000u, 100u, 10u, 1u};
        m_virtualTime = m_service[tier];
        m_service[tier] += (std::max)(1u, bytes) * cost[tier];
    }

private:
    std::array<UINT64, DSTORAGE_PRIORITY_COUNT> m_service{};
    UINT64 m_virtualTime = 0u;
};

class SharedWorkerPool {
public:
    struct WaveJob {
        using WorkFn = void(*)(void* ctx, size_t index) noexcept;

        WorkFn fn = nullptr;
        void* ctx = nullptr;
        size_t count = 0u;
        const UINT32* sourceBytes = nullptr;
        DSTORAGE_PRIORITY priority = DSTORAGE_PRIORITY_NORMAL;
        size_t nextIdx = 0u;
        std::mutex doneMutex;
        std::condition_variable doneCv;
        size_t remaining = 0u;
    };

    explicit SharedWorkerPool(UINT32 threadCount, UINT64 cpuAffinity) noexcept;
    ~SharedWorkerPool();

    SharedWorkerPool(const SharedWorkerPool&) = delete;
    SharedWorkerPool& operator=(const SharedWorkerPool&) = delete;

    void RunWave(WaveJob& job) noexcept;
    UINT32 ThreadCount() const noexcept { return static_cast<UINT32>(m_threads.size()); }

private:
    void WorkerMain(UINT64 cpuAffinity) noexcept;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::array<std::list<WaveJob*>, DSTORAGE_PRIORITY_COUNT> m_jobs;
    PriorityByteScheduler m_scheduler;
    size_t m_pendingJobs = 0u;
    bool m_stop = false;
    std::vector<std::thread> m_threads;
};

int ResolveWorkerThreadPriority() noexcept;

class StorageFactory;
class ContinuousWorkerPool;

enum class FileIoMode : uint8_t { Handles, Overlapped, Direct, One };

// =============================================================================
// StorageFile (IDStorageFileX)
// =============================================================================

class StorageFile final : public IDStorageFileX {
public:
    StorageFile(StorageFactory* factory, std::wstring path, HANDLE handle) noexcept;
    ~StorageFile();

    StorageFile(const StorageFile&) = delete;
    StorageFile& operator=(const StorageFile&) = delete;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    void STDMETHODCALLTYPE Close() override;
    HANDLE STDMETHODCALLTYPE GetHandle() override;

    const std::wstring& Path() const noexcept;
    HRESULT QueryFileInformation(_Out_ BY_HANDLE_FILE_INFORMATION* info) noexcept;
    HRESULT ReadRange(UINT64 offset, UINT32 size, uint8_t* dst, HANDLE overlapEvent,
                      UINT32& totalRead) noexcept;

private:
    static constexpr uint64_t kClosedBit  = (1ULL << 63u);
    static constexpr uint64_t kActiveMask = kClosedBit - 1ULL;

    bool TryBeginIo() noexcept;
    void EndIo() noexcept;
    HANDLE SelectReadHandle(bool& synchronous, bool& direct) noexcept;

    struct ReadHandleSlot {
        std::atomic<DWORD> threadId{0u};
        std::atomic<HANDLE> handle{INVALID_HANDLE_VALUE};
    };

    std::atomic<ULONG> m_refCount{1u};
    StorageFactory* m_factory = nullptr;
    std::wstring m_path;
    std::atomic<uint64_t> m_ioState{0ULL};
    mutable std::mutex m_closeMutex;
    std::condition_variable m_ioDoneCv;
    HANDLE m_handle = INVALID_HANDLE_VALUE;
    FileIoMode m_ioMode;
    std::atomic<HANDLE> m_overlappedHandle{INVALID_HANDLE_VALUE};
    std::array<ReadHandleSlot, 64> m_readHandles{};
    UINT64 m_cachedFileSize = 0ULL;
    bool m_hasCachedFileSize = false;
    bool m_closedDone = false;
};

void TraceFileIoSummary() noexcept;
void TraceCodecSummary() noexcept;

class StagingBudget {
public:
    void SetLimit(UINT32 limit) noexcept;
    bool Acquire(UINT64 bytes) noexcept;
    void Release(UINT64 bytes) noexcept;
    UINT32 Peak() const noexcept;
    UINT64 ConcurrentLimit() const noexcept;

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_available;
    UINT64 m_singleRequestLimit = DSTORAGE_STAGING_BUFFER_SIZE_32MB;
    UINT64 m_concurrentLimit = 256ULL * 1024ULL * 1024ULL;
    UINT64 m_used = 0u;
    UINT64 m_peak = 0u;
    UINT64 m_nextTicket = 0u;
    UINT64 m_servingTicket = 0u;
};

// =============================================================================
// StorageStatusArray (IDStorageStatusArrayX)
// =============================================================================

class StorageStatusArray final : public IDStorageStatusArrayX {
public:
    StorageStatusArray(UINT32 capacity, const char* name);
    ~StorageStatusArray() = default;

    StorageStatusArray(const StorageStatusArray&) = delete;
    StorageStatusArray& operator=(const StorageStatusArray&) = delete;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    bool STDMETHODCALLTYPE IsComplete(UINT32 index) override;
    HRESULT STDMETHODCALLTYPE GetHResult(UINT32 index) override;

    bool MarkPending(UINT32 index) noexcept;
    bool Complete(UINT32 index, HRESULT hr) noexcept;
    UINT32 Capacity() const noexcept;

private:
    std::atomic<ULONG> m_refCount{1u};
    UINT32 m_capacity = 0u;
    std::string m_name;
    std::unique_ptr<std::atomic<LONG>[]> m_slots;
};

// =============================================================================
// StorageQueue (IDStorageQueueX / X1 / X2)
// =============================================================================

class StorageQueue final : public IDStorageQueueX2 {
public:
    StorageQueue(StorageFactory* factory, const DSTORAGE_QUEUE_DESC1& desc, HANDLE errorEvent);
    ~StorageQueue();

    StorageQueue(const StorageQueue&) = delete;
    StorageQueue& operator=(const StorageQueue&) = delete;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    void STDMETHODCALLTYPE EnqueueRequest(_In_ const DSTORAGE_REQUEST* request) override;
    void STDMETHODCALLTYPE EnqueueStatus(_In_ IDStorageStatusArrayX* statusArray, UINT32 index) override;
    void STDMETHODCALLTYPE EnqueueSignal(_In_ ID3D12Fence* fence, UINT64 value) override;
    void STDMETHODCALLTYPE Submit() override;
    void STDMETHODCALLTYPE CancelRequestsWithTag(UINT64 mask, UINT64 value) override;
    void STDMETHODCALLTYPE Close() override;
    HANDLE STDMETHODCALLTYPE GetErrorEvent() override;
    void STDMETHODCALLTYPE RetrieveErrorRecord(_Out_ DSTORAGE_ERROR_RECORD* record) override;
    void STDMETHODCALLTYPE Query(_Out_ DSTORAGE_QUEUE_INFO* info) override;
    void STDMETHODCALLTYPE EnqueueSetEvent(HANDLE handle) override;
    void STDMETHODCALLTYPE Query1(_Out_ DSTORAGE_QUEUE_INFO1* info) override;

private:
    friend class ContinuousWorkerPool;

    enum class EntryKind {
        Request,
        Status,
        Signal,
        SetEvent
    };

    struct RequestExecOutcome {
        HRESULT hr = S_OK;
        bool isDecompErr = false;
        std::string detail;
    };

    struct QueueEntry {
        EntryKind kind = EntryKind::Request;
        bool cancelled = false;
        HRESULT preError = S_OK;
        UINT64 traceId = 0;

        // Request payload (copied so caller may reuse DSTORAGE_REQUEST immediately)
        DSTORAGE_REQUEST_OPTIONS options{};
        void* destination = nullptr;
        std::vector<ULONG_PTR> destPageArray;
        const ULONG_PTR* deferredDestPages = nullptr;
        UINT16 destPageOffset = 0u;
        UINT32 destinationSize = 0u;
        StorageFile* file = nullptr;
        std::wstring filenameSnapshot;
        UINT64 fileOffset = 0u;
        void* source = nullptr;
        std::vector<ULONG_PTR> srcPageArray;
        const ULONG_PTR* deferredSrcPages = nullptr;
        UINT16 srcPageOffset = 0u;
        UINT32 sourceSize = 0u;
        UINT32 intermediateSize = 0u;
        UINT64 cancellationTag = 0u;
        char name[DSTORAGE_REQUEST_MAX_NAME]{};

        // Status payload
        StorageStatusArray* statusArray = nullptr;
        IDStorageStatusArrayX* rawStatusPtr = nullptr;
        UINT32 statusIndex = 0u;

        // Fence signal payload
        ID3D12Fence* fence = nullptr;
        UINT64 fenceValue = 0u;

        // Win32 event payload
        HANDLE eventHandle = nullptr;

        void ReleaseRefs() noexcept;
    };

    enum class SlotState : uint8_t {
        Pending,
        Running,
        Done
    };

    struct InFlightSlot {
        uint64_t seq = 0u;
        SlotState state = SlotState::Pending;
        std::atomic<bool> cancelFlag{false};
        bool skippedCancelled = false;
        bool cancelledTraced = false;
        RequestExecOutcome outcome{};
        StorageQueue* queue = nullptr;
        QueueEntry entry{};
    };

    struct QueueChannel {
        StorageQueue* queue = nullptr;
        DSTORAGE_PRIORITY priority = DSTORAGE_PRIORITY_NORMAL;
        std::deque<InFlightSlot*> readySlots;
        bool queuedInPool = false;
        QueueChannel* prev = nullptr;
        QueueChannel* next = nullptr;
    };

    void ResetErrorRecordLocked() noexcept;
    void RecordRequestFailure(const QueueEntry& entry, HRESULT hr, const char* detail = nullptr) noexcept;
    void RecordStatusFailure(IDStorageStatusArrayX* rawPtr, UINT32 index, HRESULT hr) noexcept;
    void RecordSignalFailure(ID3D12Fence* fence, UINT64 value, HRESULT hr) noexcept;

    void EnqueueInternal(QueueEntry&& entry);
    bool HasDeferredPhysicalLocked() const noexcept;
    bool SubmitReadyPrefixLocked() noexcept;
    void SubmitLocked() noexcept;
    std::unique_ptr<InFlightSlot> AcquireSlotLocked(QueueEntry&& e);
    void RecycleSlotLocked(std::unique_ptr<InFlightSlot> slot) noexcept;
    bool HasContinuousPoolLocked() const noexcept;
    bool CanDispatchFromSubmittedLocked() const noexcept;
    void DispatchPendingLocked(bool fromPoolWorker) noexcept;
    bool TryRunInlineSmallBatchLocked(std::unique_lock<std::mutex>& lock) noexcept;
    void CommitDoneRequestsLocked(std::unique_lock<std::mutex>& lock) noexcept;
    void CommitBarrierLocked(std::unique_lock<std::mutex>& lock) noexcept;
    void RunSlot(InFlightSlot* slot) noexcept;
    void OnSlotCompleted(InFlightSlot* slot) noexcept;
    void WorkerLoop();
    void TraceRead(const QueueEntry& entry, const char* phase, const void* writeAddress,
                   UINT32 written, HRESULT result) const noexcept;
    void ExecuteRequest(const QueueEntry& entry, WorkerScratch& scratch,
                        const std::atomic<bool>& cancelledFlag,
                        RequestExecOutcome& outOutcome);

    static constexpr size_t kMaxUnfinishedWindow = 128u;
    static constexpr size_t kMaxInFlightEntries = 1024u;

    std::atomic<ULONG> m_refCount{1u};
    StorageFactory* m_factory = nullptr;
    SharedWorkerPool* m_workerPool = nullptr;
    ContinuousWorkerPool* m_continuousPool = nullptr;
    QueueChannel m_channel{};
    std::string m_nameStorage;
    DSTORAGE_QUEUE_DESC1 m_desc{};

    HANDLE m_errorEvent = nullptr;

    std::mutex m_mutex;
    std::condition_variable m_workCv;
    std::condition_variable m_slotCv;
    std::condition_variable m_drainCv;
    std::deque<QueueEntry> m_staged;
    std::deque<QueueEntry> m_submitted;
    std::deque<std::unique_ptr<InFlightSlot>> m_inFlight;
    std::vector<InFlightSlot*> m_unfinishedReqs;
    std::vector<std::unique_ptr<InFlightSlot>> m_slotFreeList;
    std::vector<InFlightSlot*> m_dispatchScratch;
    std::vector<std::unique_ptr<InFlightSlot>> m_commitScratch;
    size_t m_pendingReqCount = 0u;
    size_t m_committingCount = 0u;
    uint64_t m_nextSeq = 0u;
    size_t m_activeCount = 0u;
    bool m_closing = false;
    bool m_closed = false;
    bool m_stopWorker = false;

    // Worker-thread-only accumulator for the current status interval
    HRESULT m_batchFirstFailure = S_OK;
    UINT32 m_batchReqCount = 0u;
    UINT32 m_batchBcPackFailCount = 0u;
    UINT32 m_batchOtherFailCount = 0u;
    UINT32 m_batchNonBcPackReqCount = 0u;
    std::wstring m_batchFirstFailFile;
    std::wstring m_batchLastNonBcPackFile;
    std::wstring m_batchLastReqFile;

    std::mutex m_errorMutex;
    DSTORAGE_ERROR_RECORD m_errorRecord{};

    std::thread m_worker;
};

class ContinuousWorkerPool final {
public:
    static ContinuousWorkerPool* Acquire(UINT64 cpuAffinity) noexcept;
    static void Release(ContinuousWorkerPool* pool) noexcept;

    UINT32 ThreadCount() const noexcept {
        return static_cast<UINT32>(m_threads.size());
    }

    bool Enqueue(StorageQueue::QueueChannel* channel,
                 StorageQueue::InFlightSlot* const* slots,
                 size_t count,
                 bool fromPoolWorker) noexcept;
    void UnregisterChannel(StorageQueue::QueueChannel* channel) noexcept;

private:
    explicit ContinuousWorkerPool(UINT32 threadCount, UINT64 cpuAffinity) noexcept;
    ~ContinuousWorkerPool();

    ContinuousWorkerPool(const ContinuousWorkerPool&) = delete;
    ContinuousWorkerPool& operator=(const ContinuousWorkerPool&) = delete;

    void PushBackChannelLocked(size_t tier, StorageQueue::QueueChannel* ch) noexcept;
    StorageQueue::QueueChannel* PopFrontChannelLocked(size_t tier) noexcept;
    void RemoveChannelLocked(size_t tier, StorageQueue::QueueChannel* ch) noexcept;
    void WorkerMain(UINT64 cpuAffinity) noexcept;

    struct TierList {
        StorageQueue::QueueChannel* head = nullptr;
        StorageQueue::QueueChannel* tail = nullptr;
        bool empty() const noexcept { return head == nullptr; }
    };

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::array<TierList, DSTORAGE_PRIORITY_COUNT> m_tiers{};
    PriorityByteScheduler m_scheduler;
    size_t m_pendingItems = 0u;
    bool m_stop = false;
    std::vector<std::thread> m_threads;
};

// =============================================================================
// StorageFactory (IDStorageFactoryX / X1 / X2 singleton)
// =============================================================================

class StorageFactory final : public IDStorageFactoryX2 {
public:
    StorageFactory() noexcept;
    ~StorageFactory() = default;

    StorageFactory(const StorageFactory&) = delete;
    StorageFactory& operator=(const StorageFactory&) = delete;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    HRESULT STDMETHODCALLTYPE CreateQueue(
        _In_ const DSTORAGE_QUEUE_DESC* desc,
        REFIID riid,
        _COM_Outptr_ void** ppv) override;
    HRESULT STDMETHODCALLTYPE OpenFile(
        _In_z_ const WCHAR* path,
        REFIID riid,
        _COM_Outptr_ void** ppv) override;
    HRESULT STDMETHODCALLTYPE CreateStatusArray(
        UINT32 capacity,
        _In_opt_ PCSTR name,
        REFIID riid,
        _COM_Outptr_ void** ppv) override;
    HRESULT STDMETHODCALLTYPE SetCpuAffinity(UINT64 affinity) override;
    void STDMETHODCALLTYPE SetDebugFlags(UINT32 flags) override;
    HRESULT STDMETHODCALLTYPE SetStagingBufferSize(UINT32 size) override;
    void STDMETHODCALLTYPE GetStats(_Out_ DSTORAGE_STATS* stats) override;
    HRESULT STDMETHODCALLTYPE CreateQueue1(
        _In_ const DSTORAGE_QUEUE_DESC1* desc,
        REFIID riid,
        _COM_Outptr_ void** ppv) override;

    UINT32 DebugFlags() const noexcept;
    UINT64 CpuAffinity() const noexcept;
    void DebugLog(const char* message) const noexcept;
    SharedWorkerPool* AcquireWorkerPool() noexcept;
    void ReleaseWorkerPool() noexcept;
    StagingBudget& GetStagingBudget() noexcept { return m_stagingBudget; }

    void OnFileOpened() noexcept;
    void OnFileClosed() noexcept;
    void OnQueueOpened(DSTORAGE_PRIORITY p) noexcept;
    void OnQueueClosed(DSTORAGE_PRIORITY p) noexcept;
    void OnRequestStart(DSTORAGE_PRIORITY p, bool isFileSource, bool isCompressed, UINT32 srcSize, UINT32 dstSize) noexcept;
    void OnRequestFinish(DSTORAGE_PRIORITY p, bool isFileSource, bool isCompressed, HRESULT hr, bool decompressionFailed) noexcept;
    void OnStatusCompleted(DSTORAGE_PRIORITY p) noexcept;
    void OnFenceSignaled(DSTORAGE_PRIORITY p) noexcept;
    void OnNonRequestError() noexcept;

private:
    std::atomic<ULONG> m_refCount{1u};
    std::atomic<UINT32> m_debugFlags{DSTORAGE_DEBUG_NONE};
    std::atomic<UINT64> m_cpuAffinity{0ULL};
    StagingBudget m_stagingBudget;
    mutable std::mutex m_statsMutex;
    DSTORAGE_STATS m_stats{};
    std::mutex m_poolMutex;
    SharedWorkerPool* m_workerPool = nullptr;
    UINT32 m_workerPoolRefs = 0u;
};

StorageFactory* GetFactorySingleton() noexcept;

} // namespace xcrdapi_internal
