#include "xcrdapi_internal.h"
#include "../debug_trace.h"

#include <algorithm>
#include <cstring>

namespace xcrdapi_internal {

namespace {

constexpr DWORD kDirectAlignment = 4096u;
constexpr DWORD kBounceBytes = 64u * 1024u;
constexpr std::array kIoNames{"handles", "overlapped", "direct", "one"};

struct FileIoCounters {
    std::atomic<UINT64> reads{0};
    std::atomic<UINT64> bytes{0};
    std::atomic<UINT64> bounced{0};
    std::atomic<UINT64> bufferedFallbacks{0};
};
std::array<FileIoCounters, kIoNames.size()> g_fileIoCounters{};

FileIoMode ResolveIoMode() noexcept {
    char name[24]{};
    const DWORD length = GetEnvironmentVariableA("PC_COMPAT_XCRDAPI_IO", name, sizeof(name));
    if (length < sizeof(name)) {
        for (size_t i = 0; i < kIoNames.size(); ++i) {
            if (_stricmp(name, kIoNames[i]) == 0) {
                return static_cast<FileIoMode>(i);
            }
        }
    }
    return FileIoMode::Handles;
}

HRESULT ReadAt(HANDLE handle, HANDLE event, UINT64 offset, DWORD bytes,
               uint8_t* dst, DWORD& received) noexcept {
    OVERLAPPED io{};
    io.Offset = static_cast<DWORD>(offset);
    io.OffsetHigh = static_cast<DWORD>(offset >> 32u);
    io.hEvent = event;
    if (event) ResetEvent(event);
    if (ReadFile(handle, dst, bytes, &received, &io)) return S_OK;
    DWORD error = GetLastError();
    if (event && error == ERROR_IO_PENDING) {
        if (GetOverlappedResult(handle, &io, &received, TRUE)) return S_OK;
        error = GetLastError();
    }
    return error == ERROR_HANDLE_EOF ? E_DSTORAGE_END_OF_FILE : HRESULT_FROM_WIN32(error);
}

struct DirectBounce {
    uint8_t* data = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kBounceBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    ~DirectBounce() { if (data) VirtualFree(data, 0u, MEM_RELEASE); }
};

} // namespace

void TraceFileIoSummary() noexcept {
    for (size_t i = 0; i < kIoNames.size(); ++i) {
        auto& counts = g_fileIoCounters[i];
        const UINT64 reads = counts.reads.load(std::memory_order_relaxed);
        if (reads) {
            pc_compat::Trace("[pc_compat][xcrdapi] io mode=%s reads=%llu bytes=%llu bounced=%llu bufferedFallbacks=%llu",
                kIoNames[i], reads, counts.bytes.load(std::memory_order_relaxed),
                counts.bounced.load(std::memory_order_relaxed),
                counts.bufferedFallbacks.load(std::memory_order_relaxed));
        }
    }
}

// =============================================================================
// StorageFile (IDStorageFileX)
// =============================================================================

StorageFile::StorageFile(StorageFactory* factory, std::wstring path, HANDLE handle) noexcept
    : m_factory(factory)
    , m_path(std::move(path))
    , m_handle(handle)
    , m_ioMode(ResolveIoMode()) {
    if (m_handle != INVALID_HANDLE_VALUE) {
        // The archive is opened with read-only sharing; its identity and size are stable until Close.
        if (GetFileInformationByHandle(m_handle, &m_fileInfo)) {
            m_fileInfoStatus = S_OK;
            m_cachedFileSize = (static_cast<UINT64>(m_fileInfo.nFileSizeHigh) << 32u) | m_fileInfo.nFileSizeLow;
            m_hasCachedFileSize = true;
        } else {
            m_fileInfoStatus = LastWin32ErrorAsHResult();
            LARGE_INTEGER fileSize{};
            if (GetFileSizeEx(m_handle, &fileSize) && fileSize.QuadPart >= 0) {
                m_cachedFileSize = static_cast<UINT64>(fileSize.QuadPart);
                m_hasCachedFileSize = true;
            }
        }
    }
}

StorageFile::~StorageFile() {
    Close();
}

HRESULT STDMETHODCALLTYPE StorageFile::QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDStorageFileX))) {
        *ppv = static_cast<IDStorageFileX*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualIID(riid, kIID_InternalStorageFile)) {
        *ppv = this;
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE StorageFile::AddRef() {
    return m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE StorageFile::Release() {
    const ULONG remaining = m_refCount.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
        delete this;
    }
    return remaining;
}

bool StorageFile::TryBeginIo() noexcept {
    const uint64_t prev = m_ioState.fetch_add(1ULL, std::memory_order_acquire);
    if ((prev & kClosedBit) != 0ULL) {
        EndIo();
        return false;
    }
    return true;
}

void StorageFile::EndIo() noexcept {
    const uint64_t prev = m_ioState.fetch_sub(1ULL, std::memory_order_acq_rel);
    if ((prev & kClosedBit) != 0ULL && (prev & kActiveMask) == 1ULL) {
        std::lock_guard<std::mutex> lock(m_closeMutex);
        m_ioDoneCv.notify_all();
    }
}

void STDMETHODCALLTYPE StorageFile::Close() {
    bool notifyFactory = false;
    {
        std::unique_lock<std::mutex> lock(m_closeMutex);
        const uint64_t prev = m_ioState.fetch_or(kClosedBit, std::memory_order_acq_rel);
        if ((prev & kClosedBit) == 0ULL) {
            m_ioDoneCv.wait(lock, [this]() {
                return (m_ioState.load(std::memory_order_acquire) & kActiveMask) == 0ULL;
            });
            const HANDLE overlapped = m_overlappedHandle.load(std::memory_order_relaxed);
            if (overlapped && overlapped != INVALID_HANDLE_VALUE) CloseHandle(overlapped);
            for (const auto& slot : m_readHandles) {
                const HANDLE handle = slot.handle.load(std::memory_order_relaxed);
                if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            }
            if (m_handle != INVALID_HANDLE_VALUE) {
                CloseHandle(m_handle);
                m_handle = INVALID_HANDLE_VALUE;
            }
            m_closedDone = true;
            notifyFactory = true;
            m_ioDoneCv.notify_all();
        } else {
            m_ioDoneCv.wait(lock, [this]() { return m_closedDone; });
        }
    }
    if (notifyFactory && m_factory) {
        m_factory->OnFileClosed();
    }
}

HANDLE STDMETHODCALLTYPE StorageFile::GetHandle() {
    if (!TryBeginIo()) {
        return INVALID_HANDLE_VALUE;
    }
    struct IoGuard {
        StorageFile* self;
        ~IoGuard() { self->EndIo(); }
    } guard{this};

    if (m_handle == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }
    HANDLE reopened = ReOpenFile(m_handle, GENERIC_READ, FILE_SHARE_READ, 0u);
    if (reopened != INVALID_HANDLE_VALUE) {
        return reopened;
    }
    return CreateFileW(
        m_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
}

const std::wstring& StorageFile::Path() const noexcept {
    return m_path;
}

HRESULT StorageFile::QueryFileInformation(_Out_ BY_HANDLE_FILE_INFORMATION* info) const noexcept {
    if (!info) {
        return E_INVALIDARG;
    }
    *info = {};
    if ((m_ioState.load(std::memory_order_acquire) & kClosedBit) != 0ULL) {
        return E_DSTORAGE_FILE_NOT_OPEN;
    }
    if (SUCCEEDED(m_fileInfoStatus)) {
        *info = m_fileInfo;
    }
    return m_fileInfoStatus;
}

HANDLE StorageFile::SelectReadHandle(bool& synchronous, bool& direct) noexcept {
    if (m_ioMode == FileIoMode::One) return m_handle;
    if (m_ioMode == FileIoMode::Overlapped) {
        HANDLE handle = m_overlappedHandle.load(std::memory_order_acquire);
        if (handle == INVALID_HANDLE_VALUE) {
            const HANDLE reopened = ReOpenFile(m_handle, GENERIC_READ, FILE_SHARE_READ, FILE_FLAG_OVERLAPPED);
            handle = reopened == INVALID_HANDLE_VALUE ? nullptr : reopened;
            HANDLE expected = INVALID_HANDLE_VALUE;
            if (!m_overlappedHandle.compare_exchange_strong(expected, handle)) {
                if (handle) CloseHandle(handle);
                handle = expected;
            }
        }
        return handle ? handle : m_handle;
    }

    const DWORD threadId = GetCurrentThreadId();
    const bool unbuffered = m_ioMode == FileIoMode::Direct;
    const DWORD flags = unbuffered ? FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING : 0u;
    for (size_t i = 0; i < m_readHandles.size(); ++i) {
        auto& slot = m_readHandles[(threadId / 4u + i) % m_readHandles.size()];
        DWORD owner = slot.threadId.load(std::memory_order_relaxed);
        if (owner == 0u && slot.threadId.compare_exchange_strong(owner, threadId)) {
            slot.handle.store(ReOpenFile(m_handle, GENERIC_READ, FILE_SHARE_READ, flags),
                              std::memory_order_release);
            owner = threadId;
        }
        if (owner == threadId) {
            const HANDLE handle = slot.handle.load(std::memory_order_acquire);
            if (handle == INVALID_HANDLE_VALUE) return m_handle;
            synchronous = !unbuffered;
            direct = unbuffered;
            return handle;
        }
    }
    return m_handle;
}

HRESULT StorageFile::ReadRange(UINT64 offset, UINT32 size, uint8_t* dst, HANDLE overlapEvent,
                               UINT32& totalRead) noexcept {
    totalRead = 0u;
    if (!TryBeginIo()) {
        return E_DSTORAGE_FILE_NOT_OPEN;
    }

    struct ActiveReadGuard {
        StorageFile* self;
        ~ActiveReadGuard() { self->EndIo(); }
    } guard{this};

    if (m_handle == INVALID_HANDLE_VALUE) {
        return E_DSTORAGE_FILE_NOT_OPEN;
    }

    UINT64 totalBytes = m_cachedFileSize;
    if (!m_hasCachedFileSize) {
        LARGE_INTEGER fileSize{};
        if (!GetFileSizeEx(m_handle, &fileSize) || fileSize.QuadPart < 0) {
            return LastWin32ErrorAsHResult();
        }
        totalBytes = static_cast<UINT64>(fileSize.QuadPart);
    }

    if (offset > totalBytes || static_cast<UINT64>(size) > (totalBytes - offset)) {
        return E_DSTORAGE_END_OF_FILE;
    }
    if (size == 0u) {
        return S_OK;
    }
    if (!dst) {
        return E_DSTORAGE_ACCESS_VIOLATION;
    }

    bool synchronous = false;
    bool direct = false;
    HANDLE handle = SelectReadHandle(synchronous, direct);
    if (!synchronous && !overlapEvent) {
        overlapEvent = GetThreadLocalScratch().ioEvent;
        if (!overlapEvent) {
            return E_OUTOFMEMORY;
        }
    }

    auto& counts = g_fileIoCounters[static_cast<size_t>(m_ioMode)];
    bool bounced = false;
    bool fallback = m_ioMode != FileIoMode::One && handle == m_handle;
    const auto transfer = [&]() noexcept -> HRESULT {
        while (totalRead < size) {
            const UINT64 curOffset = offset + totalRead;
            const DWORD toRead = static_cast<DWORD>((std::min<UINT32>)(size - totalRead, 0x40000000u));
            uint8_t* target = dst + totalRead;
            UINT64 readOffset = curOffset;
            DWORD requested = toRead;
            DWORD skip = 0u;
            DWORD payload = toRead;
            if (direct && ((curOffset | toRead | reinterpret_cast<uintptr_t>(target)) &
                           (kDirectAlignment - 1u)) != 0u) {
                thread_local DirectBounce bounce;
                if (!bounce.data) return E_OUTOFMEMORY;
                skip = static_cast<DWORD>(curOffset % kDirectAlignment);
                readOffset -= skip;
                payload = (std::min)(toRead, kBounceBytes - skip);
                requested = (payload + skip + kDirectAlignment - 1u) & ~(kDirectAlignment - 1u);
                target = bounce.data;
                bounced = true;
            }
            DWORD bytesRead = 0u;
            const HRESULT hr = ReadAt(handle, synchronous ? nullptr : overlapEvent,
                                      readOffset, requested, target, bytesRead);
            if (direct && (hr == HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER) ||
                           hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) ||
                           hr == E_DSTORAGE_END_OF_FILE || (SUCCEEDED(hr) && bytesRead <= skip))) {
                // Some volumes reject unbuffered I/O, including reads in a partial final sector.
                handle = m_handle;
                direct = false;
                fallback = true;
                continue;
            }
            if (FAILED(hr)) return hr;
            if (bytesRead <= skip) return E_DSTORAGE_END_OF_FILE;
            const DWORD copied = (std::min)(payload, bytesRead - skip);
            if (target != dst + totalRead &&
                !TrySafeMemcpyToDest(dst + totalRead, target + skip, copied, nullptr)) {
                return E_DSTORAGE_ACCESS_VIOLATION;
            }
            totalRead += copied;
        }
        return S_OK;
    };
    const HRESULT result = transfer();
    counts.reads.fetch_add(1u, std::memory_order_relaxed);
    counts.bytes.fetch_add(totalRead, std::memory_order_relaxed);
    if (bounced) counts.bounced.fetch_add(1u, std::memory_order_relaxed);
    if (fallback) counts.bufferedFallbacks.fetch_add(1u, std::memory_order_relaxed);
    return result;
}

// =============================================================================
// StorageStatusArray (IDStorageStatusArrayX)
// =============================================================================

StorageStatusArray::StorageStatusArray(UINT32 capacity, const char* name)
    : m_capacity(capacity)
    , m_name(name ? name : "")
    , m_slots(std::make_unique<std::atomic<LONG>[]>(capacity)) {
    for (UINT32 i = 0u; i < capacity; ++i) {
        m_slots[i].store(static_cast<LONG>(S_OK), std::memory_order_relaxed);
    }
}

HRESULT STDMETHODCALLTYPE StorageStatusArray::QueryInterface(REFIID riid, _COM_Outptr_ void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IDStorageStatusArrayX))) {
        *ppv = static_cast<IDStorageStatusArrayX*>(this);
        AddRef();
        return S_OK;
    }
    if (IsEqualIID(riid, kIID_InternalStorageStatusArray)) {
        *ppv = this;
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE StorageStatusArray::AddRef() {
    return m_refCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE StorageStatusArray::Release() {
    const ULONG remaining = m_refCount.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
        delete this;
    }
    return remaining;
}

bool STDMETHODCALLTYPE StorageStatusArray::IsComplete(UINT32 index) {
    if (index >= m_capacity) {
        return true;
    }
    return static_cast<HRESULT>(m_slots[index].load(std::memory_order_acquire)) != E_PENDING;
}

HRESULT STDMETHODCALLTYPE StorageStatusArray::GetHResult(UINT32 index) {
    if (index >= m_capacity) {
        return E_DSTORAGE_INDEX_BOUND;
    }
    const HRESULT hr = static_cast<HRESULT>(m_slots[index].load(std::memory_order_acquire));
    if (FAILED(hr) && hr != E_PENDING) {
        static std::atomic<UINT64> s_getHrFailCount{0};
        const UINT64 idx = s_getHrFailCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (idx <= 32u || (idx & (idx - 1u)) == 0u) {
            pc_compat::Trace("[pc_compat][xcrdapi] StatusArray::GetHResult #%llu arr=%p idx=%u hr=0x%08lX",
                             static_cast<unsigned long long>(idx), static_cast<const void*>(this),
                             index, static_cast<unsigned long>(hr));
        }
    }
    return hr;
}

bool StorageStatusArray::MarkPending(UINT32 index) noexcept {
    if (index >= m_capacity) {
        return false;
    }
    m_slots[index].store(static_cast<LONG>(E_PENDING), std::memory_order_release);
    return true;
}

bool StorageStatusArray::Complete(UINT32 index, HRESULT hr) noexcept {
    if (index >= m_capacity) {
        return false;
    }
    m_slots[index].store(static_cast<LONG>(hr), std::memory_order_release);
    return true;
}

UINT32 StorageStatusArray::Capacity() const noexcept {
    return m_capacity;
}

} // namespace xcrdapi_internal
