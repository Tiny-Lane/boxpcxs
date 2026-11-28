#include "xcrdapi_internal.h"
#include "xcrdapi_bcpack_cache.h"
#include "../debug_trace.h"

#include <cstdlib>
#include <cstring>
#include <new>

namespace xcrdapi_internal {

namespace {

struct AtomicPriorityStats {
    std::atomic<UINT64> currentQueueCount{0ULL};
    std::atomic<UINT64> maxQueueCount{0ULL};
    std::atomic<UINT64> cumulativeQueueCount{0ULL};
    std::atomic<UINT64> totalStatusCount{0ULL};
    std::atomic<UINT64> totalFenceCount{0ULL};
    std::atomic<UINT64> pendingRequestCount{0ULL};
    std::atomic<UINT64> totalRequestCount{0ULL};
    std::atomic<UINT64> totalRequestSourceByteCount{0ULL};
    std::atomic<UINT64> totalRequestDestinationByteCount{0ULL};

    void Reset() noexcept {
        currentQueueCount.store(0ULL, std::memory_order_relaxed);
        maxQueueCount.store(0ULL, std::memory_order_relaxed);
        cumulativeQueueCount.store(0ULL, std::memory_order_relaxed);
        totalStatusCount.store(0ULL, std::memory_order_relaxed);
        totalFenceCount.store(0ULL, std::memory_order_relaxed);
        pendingRequestCount.store(0ULL, std::memory_order_relaxed);
        totalRequestCount.store(0ULL, std::memory_order_relaxed);
        totalRequestSourceByteCount.store(0ULL, std::memory_order_relaxed);
        totalRequestDestinationByteCount.store(0ULL, std::memory_order_relaxed);
    }

    void SnapshotInto(DSTORAGE_PRIORITY_STATS& out) const noexcept {
        out.CurrentQueueCount                = static_cast<UINT32>(currentQueueCount.load(std::memory_order_relaxed));
        out.MaxQueueCount                    = static_cast<UINT32>(maxQueueCount.load(std::memory_order_relaxed));
        out.CumulativeQueueCount             = static_cast<UINT32>(cumulativeQueueCount.load(std::memory_order_relaxed));
        out.TotalStatusCount                 = static_cast<UINT32>(totalStatusCount.load(std::memory_order_relaxed));
        out.TotalFenceCount                  = static_cast<UINT32>(totalFenceCount.load(std::memory_order_relaxed));
        out.PendingRequestCount              = static_cast<UINT32>(pendingRequestCount.load(std::memory_order_relaxed));
        out.TotalRequestCount                = static_cast<UINT32>(totalRequestCount.load(std::memory_order_relaxed));
        out.TotalRequestSourceByteCount      = totalRequestSourceByteCount.load(std::memory_order_relaxed);
        out.TotalRequestDestinationByteCount = totalRequestDestinationByteCount.load(std::memory_order_relaxed);
    }
};

struct AtomicFactoryStats {
    AtomicPriorityStats low;
    AtomicPriorityStats normal;
    AtomicPriorityStats high;
    AtomicPriorityStats realtime;
    std::atomic<UINT64> pendingStorageRequestCount{0ULL};
    std::atomic<UINT64> totalStorageRequestCount{0ULL};
    std::atomic<UINT64> storageErrors{0ULL};
    std::atomic<UINT64> pendingDecompressionRequestCount{0ULL};
    std::atomic<UINT64> totalDecompressionRequestCount{0ULL};
    std::atomic<UINT64> decompressionErrors{0ULL};
    std::atomic<UINT64> currentOpenFileCount{0ULL};
    std::atomic<UINT64> maxOpenFileCount{0ULL};
    std::atomic<UINT64> cumulativeOpenFileCount{0ULL};
    std::atomic<UINT64> errorCount{0ULL};

    void Reset() noexcept {
        low.Reset();
        normal.Reset();
        high.Reset();
        realtime.Reset();
        pendingStorageRequestCount.store(0ULL, std::memory_order_relaxed);
        totalStorageRequestCount.store(0ULL, std::memory_order_relaxed);
        storageErrors.store(0ULL, std::memory_order_relaxed);
        pendingDecompressionRequestCount.store(0ULL, std::memory_order_relaxed);
        totalDecompressionRequestCount.store(0ULL, std::memory_order_relaxed);
        decompressionErrors.store(0ULL, std::memory_order_relaxed);
        currentOpenFileCount.store(0ULL, std::memory_order_relaxed);
        maxOpenFileCount.store(0ULL, std::memory_order_relaxed);
        cumulativeOpenFileCount.store(0ULL, std::memory_order_relaxed);
        errorCount.store(0ULL, std::memory_order_relaxed);
    }

    AtomicPriorityStats& Select(DSTORAGE_PRIORITY p) noexcept {
        switch (p) {
        case DSTORAGE_PRIORITY_LOW:      return low;
        case DSTORAGE_PRIORITY_NORMAL:   return normal;
        case DSTORAGE_PRIORITY_HIGH:     return high;
        case DSTORAGE_PRIORITY_REALTIME: return realtime;
        default:                         return normal;
        }
    }

    void SnapshotInto(DSTORAGE_STATS& out) const noexcept {
        std::memset(&out, 0, sizeof(out));
        low.SnapshotInto(out.LowPriorityStats);
        normal.SnapshotInto(out.NormalPriorityStats);
        high.SnapshotInto(out.HighPriorityStats);
        realtime.SnapshotInto(out.RealtimePriorityStats);
        out.PendingStorageRequestCount       = static_cast<UINT32>(pendingStorageRequestCount.load(std::memory_order_relaxed));
        out.TotalStorageRequestCount         = static_cast<UINT32>(totalStorageRequestCount.load(std::memory_order_relaxed));
        out.StorageErrors                    = static_cast<UINT32>(storageErrors.load(std::memory_order_relaxed));
        out.PendingDecompressionRequestCount = static_cast<UINT32>(pendingDecompressionRequestCount.load(std::memory_order_relaxed));
        out.TotalDecompressionRequestCount   = static_cast<UINT32>(totalDecompressionRequestCount.load(std::memory_order_relaxed));
        out.DecompressionErrors              = static_cast<UINT32>(decompressionErrors.load(std::memory_order_relaxed));
        out.CurrentOpenFileCount             = static_cast<UINT32>(currentOpenFileCount.load(std::memory_order_relaxed));
        out.MaxOpenFileCount                 = static_cast<UINT32>(maxOpenFileCount.load(std::memory_order_relaxed));
        out.CumulativeOpenFileCount          = static_cast<UINT32>(cumulativeOpenFileCount.load(std::memory_order_relaxed));
        out.ErrorCount                       = static_cast<UINT32>(errorCount.load(std::memory_order_relaxed));
    }
};

AtomicFactoryStats g_atomicStats{};

inline void AtomicUpdateMax(std::atomic<UINT64>& target, UINT64 val) noexcept {
    UINT64 prev = target.load(std::memory_order_relaxed);
    while (val > prev && !target.compare_exchange_weak(prev, val, std::memory_order_relaxed)) {
    }
}

inline void AtomicDecSaturating(std::atomic<UINT64>& target) noexcept {
    UINT64 prev = target.load(std::memory_order_relaxed);
    while (prev > 0ULL && !target.compare_exchange_weak(prev, prev - 1ULL, std::memory_order_relaxed)) {
    }
}

} // namespace

// =============================================================================
// SharedWorkerPool (bounded multi-core I/O & decompression pool)
// =============================================================================

int ResolveWorkerThreadPriority() noexcept {
    static const int s_priority = []() noexcept -> int {
        char buf[64]{};
        const DWORD len = GetEnvironmentVariableA("PC_COMPAT_XCRDAPI_WORKER_PRIORITY", buf, static_cast<DWORD>(sizeof(buf)));
        if (len == 0u || len >= sizeof(buf)) {
            return THREAD_PRIORITY_NORMAL;
        }
        if (_stricmp(buf, "idle") == 0) {
            return THREAD_PRIORITY_IDLE;
        }
        if (_stricmp(buf, "lowest") == 0) {
            return THREAD_PRIORITY_LOWEST;
        }
        if (_stricmp(buf, "below_normal") == 0 || _stricmp(buf, "belownormal") == 0) {
            return THREAD_PRIORITY_BELOW_NORMAL;
        }
        if (_stricmp(buf, "normal") == 0) {
            return THREAD_PRIORITY_NORMAL;
        }
        if (_stricmp(buf, "above_normal") == 0 || _stricmp(buf, "abovenormal") == 0) {
            return THREAD_PRIORITY_ABOVE_NORMAL;
        }
        char* endPtr = nullptr;
        const long parsed = std::strtol(buf, &endPtr, 10);
        if (endPtr != buf && *endPtr == '\0') {
            if (parsed <= THREAD_PRIORITY_IDLE) return THREAD_PRIORITY_IDLE;
            if (parsed <= THREAD_PRIORITY_LOWEST) return THREAD_PRIORITY_LOWEST;
            if (parsed == THREAD_PRIORITY_BELOW_NORMAL) return THREAD_PRIORITY_BELOW_NORMAL;
            if (parsed == THREAD_PRIORITY_NORMAL) return THREAD_PRIORITY_NORMAL;
            if (parsed >= THREAD_PRIORITY_ABOVE_NORMAL) return THREAD_PRIORITY_ABOVE_NORMAL;
        }
        return THREAD_PRIORITY_NORMAL;
    }();
    return s_priority;
}

UINT32 ResolveWorkerPoolThreadCount() noexcept {
    const unsigned hw = std::thread::hardware_concurrency();
    const UINT32 defaultCount = static_cast<UINT32>((std::clamp)(hw > 0u ? hw : 4u, 4u, 12u));
    char buf[32]{};
    const DWORD len = GetEnvironmentVariableA(
        "PC_COMPAT_XCRDAPI_WORKERS", buf, static_cast<DWORD>(sizeof(buf)));
    if (len == 0u || len >= sizeof(buf)) {
        return defaultCount;
    }
    char* endPtr = nullptr;
    const long parsed = std::strtol(buf, &endPtr, 10);
    if (endPtr != buf && *endPtr == '\0' && parsed > 0L) {
        return static_cast<UINT32>((std::clamp<long>)(parsed, 1L, 32L));
    }
    return defaultCount;
}

SharedWorkerPool::SharedWorkerPool(UINT32 threadCount, UINT64 cpuAffinity) noexcept {
    try {
        m_threads.reserve(threadCount);
        for (UINT32 i = 0u; i < threadCount; ++i) {
            m_threads.emplace_back(&SharedWorkerPool::WorkerMain, this, cpuAffinity);
        }
    } catch (...) {
        // Keep the helpers already started. With zero helpers the caller runs the wave.
    }
}

SharedWorkerPool::~SharedWorkerPool() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
    }
    m_cv.notify_all();
    for (auto& t : m_threads) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void SharedWorkerPool::RunWave(WaveJob& job) noexcept {
    if (job.count == 0u) {
        return;
    }
    bool queued = false;
    if (!m_threads.empty()) {
        try {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto tier = static_cast<size_t>(job.priority - DSTORAGE_PRIORITY_LOW);
            auto& queue = m_jobs[tier];
            const bool activate = queue.empty();
            queue.push_back(&job);
            if (activate) m_scheduler.Activate(tier);
            job.remaining = job.count;
            ++m_pendingJobs;
            queued = true;
        } catch (const std::bad_alloc&) {
            // The coordinator can still run the wave if allocating a node failed.
        }
    }
    if (!queued) {
        for (size_t i = 0; i < job.count; ++i) job.fn(job.ctx, i);
        return;
    }

    const size_t wakeCount = (std::min)(job.count, m_threads.size());
    if (wakeCount == m_threads.size()) {
        m_cv.notify_all();
    } else {
        for (size_t i = 0; i < wakeCount; ++i) m_cv.notify_one();
    }

    std::unique_lock<std::mutex> doneLock(job.doneMutex);
    job.doneCv.wait(doneLock, [&job]() { return job.remaining == 0u; });
}

void SharedWorkerPool::WorkerMain(UINT64 cpuAffinity) noexcept {
    SetThreadPriority(GetCurrentThread(), ResolveWorkerThreadPriority());
    if (cpuAffinity != 0ULL) {
        SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(cpuAffinity));
    }
    for (;;) {
        WaveJob* job;
        size_t index;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() { return m_stop || m_pendingJobs != 0; });
            if (m_pendingJobs == 0) break;

            std::array<bool, DSTORAGE_PRIORITY_COUNT> available{};
            for (size_t tier = 0; tier < available.size(); ++tier) {
                available[tier] = !m_jobs[tier].empty();
            }
            const size_t tier = m_scheduler.Select(available);
            auto& queue = m_jobs[tier];
            job = queue.front();
            index = job->nextIdx++;
            m_scheduler.Charge(tier, job->sourceBytes[index]);
            if (job->nextIdx == job->count) {
                queue.pop_front();
                --m_pendingJobs;
            } else {
                queue.splice(queue.end(), queue, queue.begin());
            }
        }

        job->fn(job->ctx, index);
        {
            std::lock_guard<std::mutex> doneLock(job->doneMutex);
            if (--job->remaining == 0) job->doneCv.notify_one();
        }
    }
}

namespace {

UINT64 ResolveStagingConcurrencyFloorBytes() noexcept {
    static const UINT64 s_floor = []() noexcept -> UINT64 {
        constexpr UINT64 kMiB = 1024ULL * 1024ULL;
        constexpr UINT64 kDefaultMb = 256ULL;
        char buf[32]{};
        const DWORD len = GetEnvironmentVariableA(
            "PC_COMPAT_XCRDAPI_STAGING_MB", buf, static_cast<DWORD>(sizeof(buf)));
        if (len == 0u || len >= sizeof(buf)) {
            return kDefaultMb * kMiB;
        }
        char* endPtr = nullptr;
        const unsigned long parsed = std::strtoul(buf, &endPtr, 10);
        if (endPtr != buf && *endPtr == '\0') {
            if (parsed == 0UL) {
                return 0ULL;
            }
            return static_cast<UINT64>((std::clamp<unsigned long>)(parsed, 32UL, 1024UL)) * kMiB;
        }
        return kDefaultMb * kMiB;
    }();
    return s_floor;
}

UINT64 ComputeEffectiveConcurrentLimit(UINT64 singleRequestLimit) noexcept {
    constexpr UINT64 kExpandThreshold = 16ULL * 1024ULL * 1024ULL;
    const UINT64 floorBytes = ResolveStagingConcurrencyFloorBytes();
    if (floorBytes > 0ULL && singleRequestLimit >= kExpandThreshold) {
        return (std::max)(singleRequestLimit, floorBytes);
    }
    return singleRequestLimit;
}

} // namespace

void StagingBudget::SetLimit(UINT32 limit) noexcept {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_singleRequestLimit = static_cast<UINT64>(limit);
    m_concurrentLimit = ComputeEffectiveConcurrentLimit(m_singleRequestLimit);
    m_peak = m_used;
    m_available.notify_all();
}

bool StagingBudget::Acquire(UINT64 bytes) noexcept {
    if (bytes == 0) return true;
    std::unique_lock<std::mutex> lock(m_mutex);
    if (bytes > m_singleRequestLimit) return false;
    const UINT64 ticket = m_nextTicket++;
    m_available.wait(lock, [&]() {
        return ticket == m_servingTicket &&
               (bytes > m_singleRequestLimit ||
                (m_used <= m_concurrentLimit && bytes <= m_concurrentLimit - m_used));
    });
    ++m_servingTicket;
    const bool fits = bytes <= m_singleRequestLimit && bytes <= m_concurrentLimit;
    if (fits) {
        m_used += bytes;
        m_peak = (std::max)(m_peak, m_used);
    }
    if (m_nextTicket != m_servingTicket) m_available.notify_all();
    return fits;
}

void StagingBudget::Release(UINT64 bytes) noexcept {
    if (bytes == 0) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_used = (m_used >= bytes) ? (m_used - bytes) : 0ULL;
    if (m_nextTicket != m_servingTicket) m_available.notify_all();
}

UINT32 StagingBudget::Peak() const noexcept {
    std::lock_guard<std::mutex> lock(m_mutex);
    return static_cast<UINT32>((std::min<UINT64>)(m_peak, UINT32_MAX));
}

UINT64 StagingBudget::ConcurrentLimit() const noexcept {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_concurrentLimit;
}

// =============================================================================
// StorageFactory (IDStorageFactoryX / X1 / X2 singleton)
// =============================================================================

StorageFactory::StorageFactory() noexcept {
    std::memset(&m_stats, 0, sizeof(m_stats));
    g_atomicStats.Reset();
}

HRESULT STDMETHODCALLTYPE StorageFactory::QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown)) {
        *ppv = static_cast<IUnknown*>(static_cast<IDStorageFactoryX2*>(this));
        AddRef();
        return S_OK;
    }
    if (IsEqualIID(riid, __uuidof(IDStorageFactoryX)) || IsEqualIID(riid, kLegacyPcStorageFactoryXIid)) {
        *ppv = static_cast<IDStorageFactoryX*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualIID(riid, __uuidof(IDStorageFactoryX1)) || IsEqualIID(riid, kLegacyPcStorageFactoryX1Iid)) {
        *ppv = static_cast<IDStorageFactoryX1*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualIID(riid, __uuidof(IDStorageFactoryX2))) {
        *ppv = static_cast<IDStorageFactoryX2*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE StorageFactory::AddRef() {
    return m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE StorageFactory::Release() {
    // Static singleton: track reference count safely without deleting static storage.
    ULONG prev = m_refCount.load(std::memory_order_relaxed);
    while (prev > 1u && !m_refCount.compare_exchange_weak(prev, prev - 1u, std::memory_order_acq_rel)) {
    }
    return prev > 1u ? (prev - 1u) : 1u;
}

HRESULT STDMETHODCALLTYPE StorageFactory::CreateQueue(
    _In_ const DSTORAGE_QUEUE_DESC* desc,
    REFIID riid,
    _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (!desc) {
        return E_INVALIDARG;
    }
    DSTORAGE_QUEUE_DESC1 desc1{};
    desc1.SourceType       = desc->SourceType;
    desc1.Capacity         = desc->Capacity;
    desc1.Priority         = desc->Priority;
    desc1.Name             = desc->Name;
    desc1.Options.AsUINT64 = 0ULL;
    return CreateQueue1(&desc1, riid, ppv);
}

HRESULT STDMETHODCALLTYPE StorageFactory::OpenFile(
    _In_z_ const WCHAR* path,
    REFIID riid,
    _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (!path || path[0] == L'\0') {
        return E_INVALIDARG;
    }

    const HANDLE handle = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const HRESULT hr = LastWin32ErrorAsHResult(ERROR_FILE_NOT_FOUND);
        pc_compat::Trace("[pc_compat] IDStorageFactoryX::OpenFile path=%ls Win32 open -> 0x%08lX",
                         path, static_cast<DWORD>(hr));
        return hr;
    }

    StorageFile* file = new (std::nothrow) StorageFile(this, std::wstring(path), handle);
    if (!file) {
        CloseHandle(handle);
        return E_OUTOFMEMORY;
    }

    OnFileOpened();
    const HRESULT hr = file->QueryInterface(riid, ppv);
    file->Release();
    pc_compat::Trace("[pc_compat] IDStorageFactoryX::OpenFile path=%ls IID.Data1=%08lX -> 0x%08lX file=%p",
                     path, riid.Data1, static_cast<DWORD>(hr), *ppv);
    return hr;
}

HRESULT STDMETHODCALLTYPE StorageFactory::CreateStatusArray(
    UINT32 capacity,
    _In_opt_ PCSTR name,
    REFIID riid,
    _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (capacity == 0u) {
        return E_INVALIDARG;
    }

    StorageStatusArray* arr = new (std::nothrow) StorageStatusArray(capacity, name);
    if (!arr) {
        return E_OUTOFMEMORY;
    }
    const HRESULT hr = arr->QueryInterface(riid, ppv);
    arr->Release();
    return hr;
}

void STDMETHODCALLTYPE StorageFactory::SetDebugFlags(UINT32 flags) {
    m_debugFlags.store(flags, std::memory_order_release);
}

HRESULT STDMETHODCALLTYPE StorageFactory::SetStagingBufferSize(UINT32 size) {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    const UINT64 openQueues =
        g_atomicStats.low.currentQueueCount.load(std::memory_order_relaxed) +
        g_atomicStats.normal.currentQueueCount.load(std::memory_order_relaxed) +
        g_atomicStats.high.currentQueueCount.load(std::memory_order_relaxed) +
        g_atomicStats.realtime.currentQueueCount.load(std::memory_order_relaxed);
    if (openQueues > 0ULL || g_atomicStats.currentOpenFileCount.load(std::memory_order_relaxed) > 0ULL) {
        return E_DSTORAGE_STAGING_BUFFER_LOCKED;
    }
    constexpr UINT32 kOneMiB = 1024u * 1024u;
    constexpr UINT32 kMaxMiB = 256u * kOneMiB;
    if (size != 0u && ((size < kOneMiB) || (size > kMaxMiB) || ((size % kOneMiB) != 0u))) {
        return E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE;
    }
    m_stagingBudget.SetLimit(size);
    pc_compat::Trace("[pc_compat] IDStorageFactoryX::SetStagingBufferSize bytes=%u -> S_OK", size);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE StorageFactory::SetCpuAffinity(UINT64 affinity) {
    if (affinity != 0ULL) {
        DWORD_PTR processMask = 0u;
        DWORD_PTR systemMask = 0u;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask)) {
            return LastWin32ErrorAsHResult();
        }
        if ((static_cast<DWORD_PTR>(affinity) & processMask) == 0u) {
            return E_INVALIDARG;
        }
    }
    m_cpuAffinity.store(affinity, std::memory_order_release);
    return S_OK;
}

void STDMETHODCALLTYPE StorageFactory::GetStats(_Out_ DSTORAGE_STATS* stats) {
    if (!stats) {
        return;
    }
    g_atomicStats.SnapshotInto(*stats);
}

HRESULT STDMETHODCALLTYPE StorageFactory::CreateQueue1(
    _In_ const DSTORAGE_QUEUE_DESC1* desc,
    REFIID riid,
    _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (!desc) {
        return E_INVALIDARG;
    }
    if (desc->Options.Reserved != 0ULL) {
        return E_DSTORAGE_RESERVED_FIELDS;
    }
    if (!IsValidSourceType(desc->SourceType)) {
        return E_DSTORAGE_INVALID_SOURCE_TYPE;
    }
    if (desc->Capacity < DSTORAGE_MIN_QUEUE_CAPACITY || desc->Capacity > DSTORAGE_MAX_QUEUE_CAPACITY) {
        return E_DSTORAGE_INVALID_QUEUE_CAPACITY;
    }
    if (!IsValidPriority(desc->Priority)) {
        return E_DSTORAGE_INVALID_QUEUE_PRIORITY;
    }
    if (desc->SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY && desc->Priority != DSTORAGE_PRIORITY_REALTIME) {
        return E_DSTORAGE_INVALID_MEMORY_QUEUE_PRIORITY;
    }

    const HANDLE errorEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!errorEvent) {
        return LastWin32ErrorAsHResult();
    }

    StorageQueue* queue = new (std::nothrow) StorageQueue(this, *desc, errorEvent);
    if (!queue) {
        CloseHandle(errorEvent);
        return E_OUTOFMEMORY;
    }

    OnQueueOpened(desc->Priority);
    const HRESULT hr = queue->QueryInterface(riid, ppv);
    queue->Release();
    pc_compat::Trace("[pc_compat][xcrdapi] CreateQueue1 q=%p prio=%u srcType=%u cap=%u name=%s -> 0x%08lX",
                     *ppv, static_cast<unsigned>(desc->Priority),
                     static_cast<unsigned>(desc->SourceType),
                     static_cast<unsigned>(desc->Capacity),
                     (desc->Name && desc->Name[0]) ? desc->Name : "<unnamed>", static_cast<DWORD>(hr));
    return hr;
}

UINT32 StorageFactory::DebugFlags() const noexcept {
    return m_debugFlags.load(std::memory_order_acquire);
}

UINT64 StorageFactory::CpuAffinity() const noexcept {
    return m_cpuAffinity.load(std::memory_order_acquire);
}

void StorageFactory::DebugLog(const char* message) const noexcept {
    const UINT32 flags = DebugFlags();
    if ((flags & DSTORAGE_DEBUG_SHOW_ERRORS) != 0u && message) {
        OutputDebugStringA(message);
        OutputDebugStringA("\n");
    }
    if ((flags & DSTORAGE_DEBUG_BREAK_ON_ERROR) != 0u && IsDebuggerPresent()) {
        DebugBreak();
    }
}

SharedWorkerPool* StorageFactory::AcquireWorkerPool() noexcept {
    SharedWorkerPool* pool = nullptr;
    bool acquired = false;
    {
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (!m_workerPool) {
            const UINT32 threadCount = ResolveWorkerPoolThreadCount();
            const UINT64 affinity = CpuAffinity();
            m_workerPool = new (std::nothrow) SharedWorkerPool(threadCount, affinity);
            pc_compat::Trace("[pc_compat][xcrdapi] SharedWorkerPool started threads=%u prio=%d affinity=0x%llX",
                             static_cast<unsigned>(m_workerPool ? m_workerPool->ThreadCount() : 0u),
                             ResolveWorkerThreadPriority(),
                             static_cast<unsigned long long>(affinity));
        }
        if (m_workerPool) {
            ++m_workerPoolRefs;
            pool = m_workerPool;
            acquired = true;
        }
    }
    if (acquired) {
        BcPackDiskCache::Get().OnPoolAcquire();
    }
    return pool;
}

void StorageFactory::ReleaseWorkerPool() noexcept {
    SharedWorkerPool* toDelete = nullptr;
    bool released = false;
    {
        std::lock_guard<std::mutex> lock(m_poolMutex);
        if (m_workerPoolRefs > 0u) {
            --m_workerPoolRefs;
            released = true;
            if (m_workerPoolRefs == 0u && m_workerPool) {
                toDelete = m_workerPool;
                m_workerPool = nullptr;
            }
        }
    }
    delete toDelete;
    if (toDelete) {
        TraceFileIoSummary();
        TraceCodecSummary();
        pc_compat::Trace("[pc_compat][xcrdapi] compressed staging peakBytes=%u", m_stagingBudget.Peak());
    }
    if (released) {
        BcPackDiskCache::Get().OnPoolRelease();
    }
}

void StorageFactory::OnFileOpened() noexcept {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    const UINT64 cur = g_atomicStats.currentOpenFileCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
    g_atomicStats.cumulativeOpenFileCount.fetch_add(1ULL, std::memory_order_relaxed);
    AtomicUpdateMax(g_atomicStats.maxOpenFileCount, cur);
}

void StorageFactory::OnFileClosed() noexcept {
    AtomicDecSaturating(g_atomicStats.currentOpenFileCount);
}

void StorageFactory::OnQueueOpened(DSTORAGE_PRIORITY p) noexcept {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    AtomicPriorityStats& ps = g_atomicStats.Select(p);
    const UINT64 cur = ps.currentQueueCount.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
    ps.cumulativeQueueCount.fetch_add(1ULL, std::memory_order_relaxed);
    AtomicUpdateMax(ps.maxQueueCount, cur);
}

void StorageFactory::OnQueueClosed(DSTORAGE_PRIORITY p) noexcept {
    AtomicDecSaturating(g_atomicStats.Select(p).currentQueueCount);
}

void StorageFactory::OnRequestStart(DSTORAGE_PRIORITY p, bool isFileSource, bool isCompressed, UINT32 srcSize, UINT32 dstSize) noexcept {
    AtomicPriorityStats& ps = g_atomicStats.Select(p);
    ps.pendingRequestCount.fetch_add(1ULL, std::memory_order_relaxed);
    ps.totalRequestCount.fetch_add(1ULL, std::memory_order_relaxed);
    ps.totalRequestSourceByteCount.fetch_add(srcSize, std::memory_order_relaxed);
    ps.totalRequestDestinationByteCount.fetch_add(dstSize, std::memory_order_relaxed);
    if (isFileSource) {
        g_atomicStats.pendingStorageRequestCount.fetch_add(1ULL, std::memory_order_relaxed);
        g_atomicStats.totalStorageRequestCount.fetch_add(1ULL, std::memory_order_relaxed);
    }
    if (isCompressed) {
        g_atomicStats.pendingDecompressionRequestCount.fetch_add(1ULL, std::memory_order_relaxed);
        g_atomicStats.totalDecompressionRequestCount.fetch_add(1ULL, std::memory_order_relaxed);
    }
}

void StorageFactory::OnRequestFinish(DSTORAGE_PRIORITY p, bool isFileSource, bool isCompressed, HRESULT hr, bool decompressionFailed) noexcept {
    AtomicPriorityStats& ps = g_atomicStats.Select(p);
    // Every finish follows its own start. A single RMW avoids CAS retries under load.
    ps.pendingRequestCount.fetch_sub(1ULL, std::memory_order_relaxed);
    if (isFileSource) {
        g_atomicStats.pendingStorageRequestCount.fetch_sub(1ULL, std::memory_order_relaxed);
    }
    if (isCompressed) {
        g_atomicStats.pendingDecompressionRequestCount.fetch_sub(1ULL, std::memory_order_relaxed);
    }
    if (FAILED(hr)) {
        g_atomicStats.errorCount.fetch_add(1ULL, std::memory_order_relaxed);
        if (decompressionFailed) {
            g_atomicStats.decompressionErrors.fetch_add(1ULL, std::memory_order_relaxed);
        } else if (isFileSource) {
            g_atomicStats.storageErrors.fetch_add(1ULL, std::memory_order_relaxed);
        }
    }
}

void StorageFactory::OnStatusCompleted(DSTORAGE_PRIORITY p) noexcept {
    g_atomicStats.Select(p).totalStatusCount.fetch_add(1ULL, std::memory_order_relaxed);
}

void StorageFactory::OnFenceSignaled(DSTORAGE_PRIORITY p) noexcept {
    g_atomicStats.Select(p).totalFenceCount.fetch_add(1ULL, std::memory_order_relaxed);
}

void StorageFactory::OnNonRequestError() noexcept {
    g_atomicStats.errorCount.fetch_add(1ULL, std::memory_order_relaxed);
}

StorageFactory* GetFactorySingleton() noexcept {
    static StorageFactory singleton;
    return &singleton;
}

} // namespace xcrdapi_internal
