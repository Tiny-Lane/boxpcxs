#pragma once

#include <cwchar>

namespace pc_compat::descriptor_pool_trace_detail {

constexpr DWORD kTraceBytes = 48u * 1024u * 1024u;
constexpr UINT kCountBits = 29u;
constexpr UINT kCountMask = (1u << kCountBits) - 1u;
constexpr UINT kSaturated = 1u;
constexpr UINT kClosed = 2u;

enum Operation : UINT {
    AllocLow,
    AllocHigh,
    Free,
    FailLow,
    FailHigh,
    InvalidFree,
};

// Little-endian, fixed-width format shared with tools/replay_descriptor_pool.py.
struct Header {
    char magic[8] = {'B', 'P', 'C', 'X', 'P', 'O', 'O', 'L'};
    UINT64 heapId = 0ull;
    UINT version = 1u;
    UINT headerBytes = 64u;
    UINT recordBytes = 8u;
    UINT base = 0u;
    UINT capacity = 0u;
    UINT maxRecords = 0u;
    UINT recordCount = 0u;
    UINT flags = 0u;
    UINT reserved[4]{};
};

struct Record {
    UINT operationAndCount;
    UINT slot;
};

static_assert(sizeof(Header) == 64u && sizeof(Record) == 8u);

} // namespace pc_compat::descriptor_pool_trace_detail

namespace pc_compat {

inline void ScarlettDescriptorBridge::DynamicTablePool::OpenAllocationTrace(UINT64 heapId) noexcept
{
    using namespace descriptor_pool_trace_detail;
    wchar_t path[1024]{};
    const DWORD pathLength = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_POOL_TRACE_PATH", path, static_cast<DWORD>(std::size(path)));
    if (pathLength == 0u || pathLength >= std::size(path)) return;

    wchar_t id[32]{};
    const DWORD idLength = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_POOL_TRACE_HEAP_ID", id, static_cast<DWORD>(std::size(id)));
    wchar_t* idEnd = nullptr;
    const UINT64 selectedHeap = idLength == 0u ? 1ull : std::wcstoull(id, &idEnd, 10);
    if (idLength >= std::size(id) || (idEnd && (idEnd == id || *idEnd != L'\0')) ||
        heapId != selectedHeap) return;

    const auto reportError = [heapId](const char* operation) noexcept {
        std::fprintf(stderr, "[pc_compat][pool_trace] heap=%llu %s failed: %lu\n",
            static_cast<unsigned long long>(heapId), operation, GetLastError());
    };
    const HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        reportError("CreateFileW");
        return;
    }
    const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0u, kTraceBytes, nullptr);
    if (!mapping) reportError("CreateFileMappingW");
    CloseHandle(file);
    if (!mapping) return;

    allocationTrace_ = MapViewOfFile(mapping, FILE_MAP_WRITE, 0u, 0u, kTraceBytes);
    if (!allocationTrace_) reportError("MapViewOfFile");
    CloseHandle(mapping);
    if (!allocationTrace_) return;

    auto& header = *new (allocationTrace_) Header{};
    header.heapId = heapId;
    header.base = base;
    header.capacity = capacity;
    header.maxRecords = (kTraceBytes - header.headerBytes) / header.recordBytes;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::CloseAllocationTrace() noexcept
{
    if (!allocationTrace_) return;
    using namespace descriptor_pool_trace_detail;
    static_cast<Header*>(allocationTrace_)->flags |= kClosed;
    FlushViewOfFile(allocationTrace_, 0u);
    UnmapViewOfFile(allocationTrace_);
    allocationTrace_ = nullptr;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::TraceOperationLocked(
    UINT kind, UINT slot, UINT count) noexcept
{
    using namespace descriptor_pool_trace_detail;
    auto& header = *static_cast<Header*>(allocationTrace_);
    if (header.flags & kSaturated) return;
    if (count > kCountMask) {
        // Stop before losing a record that the fixed-width encoding cannot represent.
        header.flags |= kSaturated;
        return;
    }
    const UINT next = header.recordCount;
    const Record record{(kind << kCountBits) | count, slot};
    auto* const records = static_cast<std::byte*>(allocationTrace_) + sizeof(Header);
    std::memcpy(records + size_t{next} * sizeof(Record), &record, sizeof(record));
    // Publish the record only after its data is visible to a post-mortem reader.
    std::atomic_ref<UINT>(header.recordCount).store(next + 1u, std::memory_order_release);
    if (next + 1u == header.maxRecords) header.flags |= kSaturated;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::TraceAllocationLocked(
    UINT count, bool highEnd, bool allocated, UINT slot) noexcept
{
    using namespace descriptor_pool_trace_detail;
    TraceOperationLocked(allocated ? (highEnd ? AllocHigh : AllocLow)
                                   : (highEnd ? FailHigh : FailLow), slot, count);
}

inline void ScarlettDescriptorBridge::DynamicTablePool::TraceReleaseLocked(
    UINT slot, UINT count, bool released) noexcept
{
    using namespace descriptor_pool_trace_detail;
    TraceOperationLocked(released ? Free : InvalidFree, slot, count);
}

} // namespace pc_compat
