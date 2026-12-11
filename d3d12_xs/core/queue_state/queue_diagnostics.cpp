#include "queue_state_internal.h"
#include "../dred_dump_common.h"

#include <cstdarg>

namespace pc_compat::d3d12_internal {

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;
void GetTranslatedGraphicsTelemetrySnapshot(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& skipped, UINT64& noOverlay) noexcept;
void GetClearUavTelemetrySnapshot(
    UINT64& outUint, UINT64& outFloat, UINT64& outFloatRaw, UINT64& outSkipped) noexcept;

} // namespace pc_compat::d3d12_internal

namespace pc_compat::d3d12_internal::queue_state_detail {
namespace {

HANDLE OpenDeviceFailFile() noexcept
{
    wchar_t telPath[1024]{};
    const DWORD tlen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 24u));
    if (tlen == 0u || tlen >= std::size(telPath) - 24u) {
        return INVALID_HANDLE_VALUE;
    }
    wchar_t failPath[1056]{};
    std::swprintf(failPath, std::size(failPath), L"%ls.device_fail.txt", telPath);
    return CreateFileW(
        failPath,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr);
}

void AppendToDeviceFailFile(const char* data, size_t len) noexcept
{
    if (!data || len == 0u) {
        return;
    }
    HANDLE fh = OpenDeviceFailFile();
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD written = 0u;
        WriteFile(fh, data, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(fh);
    }
}

const char* RecentOpKindName(UINT8 kind) noexcept
{
    switch (kind) {
    case 1u: return "CS_DISP";
    case 2u: return "CS_IND";
    case 3u: return "GFX_DRAW";
    case 4u: return "GFX_IND";
    case 5u: return "GFX_MESH";
    case 6u: return "CLR_UAV";
    default: return "OP";
    }
}

struct TrapTextBuffer {
    char* data = nullptr;
    size_t cap = 0u;
    size_t pos = 0u;

    void AppendFmt(const char* fmt, ...) noexcept
    {
        if (!data || cap == 0u || pos >= cap - 1u) {
            return;
        }
        va_list args;
        va_start(args, fmt);
        const int n = std::vsnprintf(data + pos, cap - pos, fmt, args);
        va_end(args);
        if (n > 0) {
            const size_t avail = (cap - 1u) - pos;
            pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        }
    }
};

void WriteDeviceRemovedTrapFile(const char* data, size_t len) noexcept
{
    if (!data || len == 0u) {
        return;
    }
    wchar_t telPath[1024]{};
    const DWORD tlen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 32u));
    if (tlen == 0u || tlen >= std::size(telPath) - 32u) {
        return;
    }
    wchar_t trapPath[1088]{};
    const wchar_t* lastSlash = nullptr;
    for (DWORD i = 0u; i < tlen; ++i) {
        if (telPath[i] == L'\\' || telPath[i] == L'/') {
            lastSlash = &telPath[i];
        }
    }
    if (lastSlash) {
        const size_t dirLen = static_cast<size_t>(lastSlash - telPath) + 1u;
        if (dirLen + 24u >= std::size(trapPath)) {
            return;
        }
        std::memcpy(trapPath, telPath, dirLen * sizeof(wchar_t));
        std::swprintf(trapPath + dirLen, std::size(trapPath) - dirLen, L"device_removed_trap.txt");
    } else {
        std::swprintf(trapPath, std::size(trapPath), L"device_removed_trap.txt");
    }
    HANDLE fh = CreateFileW(
        trapPath,
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
        nullptr);
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD written = 0u;
        WriteFile(fh, data, static_cast<DWORD>(len), &written, nullptr);
        CloseHandle(fh);
    }
}

const char* CommandListTypeTag(UINT listType) noexcept
{
    switch (listType) {
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_DIRECT): return "Direct";
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_COMPUTE): return "Compute";
    case static_cast<UINT>(D3D12_COMMAND_LIST_TYPE_COPY): return "Copy";
    default: return "Other";
    }
}

constexpr size_t kDirectSubmitHistoryCapacity = 6u;
constexpr size_t kDirectSubmitHistoryMaxLists = 32u;
constexpr size_t kDirectSubmitHistoryMaxOps = 128u;
constexpr size_t kComputeSubmitHistoryCapacity = 8u;
constexpr size_t kComputeSubmitHistoryMaxLists = 16u;
constexpr size_t kComputeSubmitHistoryMaxOps = 96u;

static_assert(std::is_trivially_copyable_v<ScarlettCommandList::RecentOpTrace>,
              "RecentOpTrace must stay trivially copyable for fast history ring snapshots");

template<size_t kMaxOps>
struct SubmitListSnapshot {
    const void* listPtr = nullptr;
    const void* nativePtr = nullptr;
    UINT listType = 99u;
    UINT64 recGen = 0ull;
    size_t leasesCount = 0u;
    bool lastCs = false;
    UINT32 recentOpTotal = 0u;
    UINT32 capturedOps = 0u;
    std::array<ScarlettCommandList::RecentOpTrace, kMaxOps> ops{};
};

template<size_t kMaxLists, size_t kMaxOps>
struct SubmitRecord {
    uint64_t submitSeq = 0ull;
    DWORD tid = 0u;
    UINT64 tickMs = 0ull;
    const void* queueWrapperPtr = nullptr;
    const void* queueNativePtr = nullptr;
    UINT queueType = 99u;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    UINT totalLists = 0u;
    UINT capturedLists = 0u;
    std::array<SubmitListSnapshot<kMaxOps>, kMaxLists> lists{};
};

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
struct SubmitHistoryRing {
    std::mutex mutex;
    uint64_t totalSubmits = 0ull;
    size_t writeIndex = 0u;
    size_t count = 0u;
    std::array<SubmitRecord<kMaxLists, kMaxOps>, kCapacity> slots{};
};

std::atomic<bool> g_submissionHistoryDumped{false};

template<typename RingT>
RingT* GetSubmitHistoryRing(bool createIfMissing) noexcept
{
    static std::atomic<RingT*> s_ring{nullptr};
    static SRWLOCK s_initLock = SRWLOCK_INIT;
    RingT* ring = s_ring.load(std::memory_order_acquire);
    if (ring || !createIfMissing) {
        return ring;
    }
    AcquireSRWLockExclusive(&s_initLock);
    ring = s_ring.load(std::memory_order_relaxed);
    if (!ring) {
        // Keep the ring immortal across DLL teardown to avoid loader-lock dtor hazards.
        ring = new (std::nothrow) RingT();
        if (ring) {
            s_ring.store(ring, std::memory_order_release);
        }
    }
    ReleaseSRWLockExclusive(&s_initLock);
    return ring;
}

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
void RecordQueueSubmissionImpl(
    const ScarlettCommandQueue* self,
    D3D12_COMMAND_LIST_TYPE queueType,
    UINT count,
    void* const* lists,
    UINT64 frameToken,
    UINT flags) noexcept
{
    using RingT = SubmitHistoryRing<kCapacity, kMaxLists, kMaxOps>;
    RingT* ring = GetSubmitHistoryRing<RingT>(/*createIfMissing=*/true);
    if (!ring) {
        return;
    }
    std::lock_guard<std::mutex> lock(ring->mutex);
    auto& rec = ring->slots[ring->writeIndex];
    ring->writeIndex = (ring->writeIndex + 1u) % kCapacity;
    if (ring->count < kCapacity) {
        ++ring->count;
    }
    rec.submitSeq = ++ring->totalSubmits;
    rec.tid = GetCurrentThreadId();
    rec.tickMs = ::GetTickCount64();
    rec.queueWrapperPtr = static_cast<const void*>(self);
    rec.queueNativePtr = (self && self->desktop) ? static_cast<const void*>(self->desktop.Get()) : nullptr;
    rec.queueType = static_cast<UINT>(queueType);
    rec.frameToken = frameToken;
    rec.flags = flags;
    rec.totalLists = count;
    const UINT capLists = (count < static_cast<UINT>(kMaxLists))
        ? count
        : static_cast<UINT>(kMaxLists);
    rec.capturedLists = capLists;
    for (UINT i = 0u; i < capLists; ++i) {
        auto& snap = rec.lists[i];
        void* raw = lists ? lists[i] : nullptr;
        snap.listPtr = raw;
        snap.nativePtr = nullptr;
        snap.listType = 99u;
        snap.recGen = 0ull;
        snap.leasesCount = 0u;
        snap.lastCs = false;
        snap.recentOpTotal = 0u;
        snap.capturedOps = 0u;
        const void* vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
        if (!raw || !IsScarlettCommandListVTable(vtable)) {
            continue;
        }
        const auto* list = static_cast<const ScarlettCommandList*>(raw);
        snap.nativePtr = static_cast<const void*>(list->desktop.Get());
        snap.listType = list->desktop ? static_cast<UINT>(list->desktop->GetType()) : 99u;
        snap.recGen = list->recordingGeneration;
        snap.leasesCount = list->dynamicTableLeases.size();
        snap.lastCs = list->lastPipelineWasCompute;
        snap.recentOpTotal = list->recentOpTotal;
        if (list->recentOpTotal > 0u) {
            constexpr UINT32 kListCap = static_cast<UINT32>(ScarlettCommandList::kRecentOpTraceCapacity);
            const UINT32 availOps = (list->recentOpTotal < kListCap) ? list->recentOpTotal : kListCap;
            const UINT32 keep = (availOps < static_cast<UINT32>(kMaxOps))
                ? availOps
                : static_cast<UINT32>(kMaxOps);
            if (availOps > keep && keep >= 4u) {
                // Preserve both oldest available ops (head of the ring, often where early DRED
                // breadcrumbs hang) and newest ops (tail of the ring).
                const UINT32 headKeep = keep / 2u;
                const UINT32 tailKeep = keep - headKeep;
                const UINT32 oldestSeq = list->recentOpTotal - availOps;
                for (UINT32 oi = 0u; oi < headKeep; ++oi) {
                    snap.ops[oi] = list->recentOps[(oldestSeq + oi) % kListCap];
                }
                const UINT32 tailStartSeq = list->recentOpTotal - tailKeep;
                for (UINT32 oi = 0u; oi < tailKeep; ++oi) {
                    snap.ops[headKeep + oi] = list->recentOps[(tailStartSeq + oi) % kListCap];
                }
            } else {
                const UINT32 startSeq = list->recentOpTotal - keep;
                const UINT32 startIdx = startSeq % kListCap;
                const UINT32 firstPart = (std::min)(keep, kListCap - startIdx);
                std::memcpy(
                    snap.ops.data(),
                    &list->recentOps[startIdx],
                    static_cast<size_t>(firstPart) * sizeof(ScarlettCommandList::RecentOpTrace));
                if (firstPart < keep) {
                    std::memcpy(
                        snap.ops.data() + firstPart,
                        list->recentOps.data(),
                        static_cast<size_t>(keep - firstPart) * sizeof(ScarlettCommandList::RecentOpTrace));
                }
            }
            snap.capturedOps = keep;
        }
    }
}

class DeviceFailChunkWriter final {
public:
    DeviceFailChunkWriter() noexcept
        : fileHandle_(OpenDeviceFailFile())
    {
    }

    ~DeviceFailChunkWriter() noexcept
    {
        Flush();
        if (fileHandle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(fileHandle_);
            fileHandle_ = INVALID_HANDLE_VALUE;
        }
    }

    void Flush() noexcept
    {
        if (pos_ == 0u) {
            return;
        }
        buf_[pos_] = '\0';
        if (fileHandle_ != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fileHandle_, buf_, static_cast<DWORD>(pos_), &written, nullptr);
        }
        OutputDebugStringA(buf_);
        pos_ = 0u;
    }

    void AppendFmt(const char* fmt, auto... args) noexcept
    {
        char line[512]{};
        const int n = std::snprintf(line, sizeof(line), fmt, args...);
        if (n <= 0) {
            return;
        }
        const size_t lineLen = (static_cast<size_t>(n) < sizeof(line) - 1u)
            ? static_cast<size_t>(n)
            : (sizeof(line) - 1u);
        if (pos_ + lineLen >= sizeof(buf_)) {
            Flush();
        }
        const size_t copyLen = (lineLen < sizeof(buf_) - 1u) ? lineLen : (sizeof(buf_) - 1u);
        std::memcpy(buf_ + pos_, line, copyLen);
        pos_ += copyLen;
    }

private:
    HANDLE fileHandle_ = INVALID_HANDLE_VALUE;
    size_t pos_ = 0u;
    char buf_[4096]{};
};

template<size_t kMaxLists, size_t kMaxOps>
void FormatSingleSubmitRecord(
    DeviceFailChunkWriter& writer,
    size_t submitIndex,
    const SubmitRecord<kMaxLists, kMaxOps>& rec) noexcept
{
    writer.AppendFmt(
        "  submit[%zu] seq=%llu tid=%lu tickMs=%llu queue=%p queueWrap=%p qType=%u token=%llu flags=0x%X lists=%u/%u\r\n",
        submitIndex,
        static_cast<unsigned long long>(rec.submitSeq),
        static_cast<unsigned long>(rec.tid),
        static_cast<unsigned long long>(rec.tickMs),
        rec.queueNativePtr,
        rec.queueWrapperPtr,
        rec.queueType,
        static_cast<unsigned long long>(rec.frameToken),
        rec.flags,
        rec.capturedLists,
        rec.totalLists);
    for (UINT li = 0u; li < rec.capturedLists; ++li) {
        const auto& snap = rec.lists[li];
        writer.AppendFmt(
            "    list[%u]=%p native=%p dredName=ScarlettList_%s_%p type=%u recGen=%llu leases=%zu lastCs=%u recentOps=%u captured=%u\r\n",
            li,
            snap.listPtr,
            snap.nativePtr,
            CommandListTypeTag(snap.listType),
            snap.listPtr,
            snap.listType,
            static_cast<unsigned long long>(snap.recGen),
            snap.leasesCount,
            snap.lastCs ? 1u : 0u,
            snap.recentOpTotal,
            snap.capturedOps);
        for (UINT32 oi = 0u; oi < snap.capturedOps; ++oi) {
            const auto& op = snap.ops[oi];
            writer.AppendFmt(
                "      op[%u] %s sha=%02x%02x%02x%02x%02x%02x%02x%02x args=(%u,%u,%u) det=0x%llX\r\n",
                op.seq,
                RecentOpKindName(op.kind),
                static_cast<unsigned>(op.shaPrefix[0]), static_cast<unsigned>(op.shaPrefix[1]),
                static_cast<unsigned>(op.shaPrefix[2]), static_cast<unsigned>(op.shaPrefix[3]),
                static_cast<unsigned>(op.shaPrefix[4]), static_cast<unsigned>(op.shaPrefix[5]),
                static_cast<unsigned>(op.shaPrefix[6]), static_cast<unsigned>(op.shaPrefix[7]),
                op.x, op.y, op.z,
                static_cast<unsigned long long>(op.detail));
        }
    }
}

template<size_t kCapacity, size_t kMaxLists, size_t kMaxOps>
void DumpSingleSubmitHistoryRing(DeviceFailChunkWriter& writer, const char* sectionTag) noexcept
{
    using RingT = SubmitHistoryRing<kCapacity, kMaxLists, kMaxOps>;
    using RecordT = SubmitRecord<kMaxLists, kMaxOps>;
    RingT* ring = GetSubmitHistoryRing<RingT>(/*createIfMissing=*/false);
    if (!ring) {
        writer.AppendFmt(
            "[pc_compat][%s] totalSubmits=0 saved=0 capacity=%zu\r\n",
            sectionTag,
            kCapacity);
        return;
    }
    uint64_t totalSubmits = 0ull;
    size_t savedCount = 0u;
    std::unique_ptr<RecordT[]> copyBuf;
    {
        std::lock_guard<std::mutex> lock(ring->mutex);
        totalSubmits = ring->totalSubmits;
        savedCount = ring->count;
        if (savedCount > 0u) {
            copyBuf.reset(new (std::nothrow) RecordT[savedCount]);
            const size_t oldestIdx = (ring->count == kCapacity) ? ring->writeIndex : 0u;
            if (copyBuf) {
                for (size_t i = 0u; i < savedCount; ++i) {
                    copyBuf[i] = ring->slots[(oldestIdx + i) % kCapacity];
                }
            } else {
                // Fallback if heap allocation fails under OOM: stream directly while locked.
                writer.AppendFmt(
                    "[pc_compat][%s] totalSubmits=%llu saved=%zu capacity=%zu\r\n",
                    sectionTag,
                    static_cast<unsigned long long>(totalSubmits),
                    savedCount,
                    kCapacity);
                for (size_t i = 0u; i < savedCount; ++i) {
                    const auto& rec = ring->slots[(oldestIdx + i) % kCapacity];
                    FormatSingleSubmitRecord(writer, i, rec);
                }
                return;
            }
        }
    }
    writer.AppendFmt(
        "[pc_compat][%s] totalSubmits=%llu saved=%zu capacity=%zu\r\n",
        sectionTag,
        static_cast<unsigned long long>(totalSubmits),
        savedCount,
        kCapacity);
    for (size_t i = 0u; i < savedCount; ++i) {
        FormatSingleSubmitRecord(writer, i, copyBuf[i]);
    }
}

constexpr size_t kAlwaysOnSubmitRingCapacity = 32u;

struct AlwaysOnSubmitRing {
    std::mutex mutex;
    uint64_t totalSubmits = 0ull;
    size_t writeIndex = 0u;
    size_t count = 0u;
    std::array<AlwaysOnSubmitEntry, kAlwaysOnSubmitRingCapacity> slots{};
};

struct AlwaysOnSubmitRings {
    AlwaysOnSubmitRing directRing;
    AlwaysOnSubmitRing computeRing;
    AlwaysOnSubmitRing copyRing;
    AlwaysOnSubmitRing otherRing;

    AlwaysOnSubmitRing& Select(D3D12_COMMAND_LIST_TYPE type) noexcept
    {
        switch (type) {
        case D3D12_COMMAND_LIST_TYPE_DIRECT: return directRing;
        case D3D12_COMMAND_LIST_TYPE_COMPUTE: return computeRing;
        case D3D12_COMMAND_LIST_TYPE_COPY: return copyRing;
        default: return otherRing;
        }
    }
};

AlwaysOnSubmitRings& GetAlwaysOnSubmitRings() noexcept
{
    static AlwaysOnSubmitRings* const s_rings = new AlwaysOnSubmitRings();
    return *s_rings;
}

void AppendDiagFlagsAndTdrText(std::string& out) noexcept
{
    try {
        const TdrRegistrySnapshot tdr = QueryTdrRegistrySettings();
        char line[384]{};
        const int n = std::snprintf(
            line, sizeof(line),
            "[pc_compat][c01_diag_flags] dred_env=%u dred_settings_active=%u dred_enabled=%u "
            "sync_diag_enabled=%u tdr(queried=%u TdrLevel=%s:%lu TdrDelay=%s:%lu TdrDdiDelay=%s:%lu)\r\n",
            DredDiagnosticsEnabled() ? 1u : 0u,
            IsDredSettingsActive() ? 1u : 0u,
            IsEffectiveDredEnabled() ? 1u : 0u,
            IsEffectiveSyncDiagEnabled() ? 1u : 0u,
            tdr.queried ? 1u : 0u,
            tdr.hasTdrLevel ? "reg" : "default", static_cast<unsigned long>(tdr.tdrLevel),
            tdr.hasTdrDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDelay),
            tdr.hasTdrDdiDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDdiDelay));
        if (n > 0) {
            out.append(line, (std::min<size_t>)(static_cast<size_t>(n), sizeof(line) - 1u));
        }
    } catch (...) {
    }
}

void DumpSubmissionHistoryOnce() noexcept
{
    if (g_submissionHistoryDumped.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    DeviceFailChunkWriter writer;
    try {
        std::string alwaysOnText;
        alwaysOnText.reserve(4096u);
        AppendDiagFlagsAndTdrText(alwaysOnText);
        FormatAlwaysOnSubmitAndFenceForensics(nullptr, alwaysOnText);
        size_t offset = 0u;
        while (offset < alwaysOnText.size()) {
            const size_t nl = alwaysOnText.find('\n', offset);
            const size_t end = (nl == std::string::npos) ? alwaysOnText.size() : (nl + 1u);
            const size_t len = end - offset;
            if (len > 0u) {
                writer.AppendFmt("%.*s", static_cast<int>((std::min<size_t>)(len, 480u)),
                                 alwaysOnText.data() + offset);
            }
            offset = end;
        }
    } catch (...) {
    }
    DumpSingleSubmitHistoryRing<
        kDirectSubmitHistoryCapacity, kDirectSubmitHistoryMaxLists, kDirectSubmitHistoryMaxOps>(
        writer, "exec_device_removed_direct_history");
    DumpSingleSubmitHistoryRing<
        kComputeSubmitHistoryCapacity, kComputeSubmitHistoryMaxLists, kComputeSubmitHistoryMaxOps>(
        writer, "exec_device_removed_compute_history");
}

} // namespace

void RecordQueueSubmission(
    const ScarlettCommandQueue* queue, D3D12_COMMAND_LIST_TYPE type,
    UINT count, void* const* lists, UINT64 frameToken, UINT flags) noexcept
{
    if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        RecordQueueSubmissionImpl<
            kDirectSubmitHistoryCapacity, kDirectSubmitHistoryMaxLists, kDirectSubmitHistoryMaxOps>(
            queue, type, count, lists, frameToken, flags);
    } else if (type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        RecordQueueSubmissionImpl<
            kComputeSubmitHistoryCapacity, kComputeSubmitHistoryMaxLists, kComputeSubmitHistoryMaxOps>(
            queue, type, count, lists, frameToken, flags);
    }
}

void LogFirstExecuteDeviceRemovedTrap(
    ScarlettCommandQueue* self,
    ID3D12Device* queueDesktopDevice,
    HRESULT submitHr,
    HRESULT removedReason,
    UINT count,
    void* const* lists,
    UINT64 frameToken) noexcept
{
    ComPtr<ID3D12Device> fallbackDev;
    ID3D12Device* effectiveDev = queueDesktopDevice;
    if (!effectiveDev && self && self->desktop) {
        if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf()))) && fallbackDev) {
            effectiveDev = fallbackDev.Get();
            if (SUCCEEDED(removedReason)) {
                removedReason = effectiveDev->GetDeviceRemovedReason();
            }
        }
    }
    if (FAILED(removedReason)) {
        MarkDeviceRemovedObserved(removedReason);
    } else if (IsDeviceRemovedHResult(submitHr)) {
        MarkDeviceRemovedObserved(submitHr);
    }
    const uint64_t framesPresented = (self && self->activePassShared)
        ? static_cast<uint64_t>(self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed))
        : 0ull;
    const uint64_t frameCounter = (self && self->activePassShared)
        ? static_cast<uint64_t>(self->activePassShared->frameCounter.load(std::memory_order_relaxed))
        : 0ull;
    UINT64 gfxIdx = 0ull, gfxInst = 0ull, gfxMesh = 0ull, gfxSkip = 0ull, gfxNoOv = 0ull;
    GetTranslatedGraphicsTelemetrySnapshot(gfxIdx, gfxInst, gfxMesh, gfxSkip, gfxNoOv);
    UINT64 indDraw = 0ull, indIdx = 0ull, indDisp = 0ull, indMesh = 0ull, indSkip = 0ull;
    GetTranslatedIndirectTelemetrySnapshot(indDraw, indIdx, indDisp, indMesh, indSkip);
    const auto& csCounters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
    const UINT64 csRec = csCounters.recorded.load(std::memory_order_relaxed);
    const UINT64 csSkip = csCounters.skipped.load(std::memory_order_relaxed);
    UINT64 clrUavUint = 0ull, clrUavFloat = 0ull, clrUavFloatRaw = 0ull, clrUavSkip = 0ull;
    GetClearUavTelemetrySnapshot(clrUavUint, clrUavFloat, clrUavFloatRaw, clrUavSkip);

    char buf[32768]{};
    size_t pos = 0u;
    auto appendFmt = [&](const char* fmt, auto... args) noexcept {
        if (pos >= sizeof(buf) - 1u) {
            return;
        }
        const int n = std::snprintf(buf + pos, sizeof(buf) - pos, fmt, args...);
        if (n > 0) {
            const size_t avail = (sizeof(buf) - 1u) - pos;
            pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        }
    };

    const TdrRegistrySnapshot tdr = QueryTdrRegistrySettings();
    appendFmt(
        "[pc_compat][exec_device_removed_trap] tid=%lu queue=%p dev=%p submitHr=0x%08lX "
        "removedReason=0x%08lX(%s) token=%llu count=%u frames3d=%llu presents=%llu "
        "diag(dredEnv=%u dredActive=%u dredEff=%u syncDiag=%u) "
        "tdr(q=%u lvl=%s:%lu del=%s:%lu ddi=%s:%lu) "
        "gfx(idx=%llu inst=%llu mesh=%llu skip=%llu noOv=%llu) "
        "ind(draw=%llu idx=%llu disp=%llu mesh=%llu skip=%llu) "
        "cs(rec=%llu skip=%llu) clearUav(u=%llu f=%llu fRaw=%llu skip=%llu)\r\n",
        static_cast<unsigned long>(GetCurrentThreadId()),
        static_cast<void*>(self ? self->desktop.Get() : nullptr),
        static_cast<void*>(effectiveDev),
        static_cast<DWORD>(submitHr),
        static_cast<DWORD>(removedReason),
        dred_dump::DeviceRemovedReasonName(removedReason),
        static_cast<unsigned long long>(frameToken),
        count,
        static_cast<unsigned long long>(framesPresented),
        static_cast<unsigned long long>(frameCounter),
        DredDiagnosticsEnabled() ? 1u : 0u,
        IsDredSettingsActive() ? 1u : 0u,
        IsEffectiveDredEnabled() ? 1u : 0u,
        IsEffectiveSyncDiagEnabled() ? 1u : 0u,
        tdr.queried ? 1u : 0u,
        tdr.hasTdrLevel ? "reg" : "default", static_cast<unsigned long>(tdr.tdrLevel),
        tdr.hasTdrDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDelay),
        tdr.hasTdrDdiDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDdiDelay),
        static_cast<unsigned long long>(gfxIdx),
        static_cast<unsigned long long>(gfxInst),
        static_cast<unsigned long long>(gfxMesh),
        static_cast<unsigned long long>(gfxSkip),
        static_cast<unsigned long long>(gfxNoOv),
        static_cast<unsigned long long>(indDraw),
        static_cast<unsigned long long>(indIdx),
        static_cast<unsigned long long>(indDisp),
        static_cast<unsigned long long>(indMesh),
        static_cast<unsigned long long>(indSkip),
        static_cast<unsigned long long>(csRec),
        static_cast<unsigned long long>(csSkip),
        static_cast<unsigned long long>(clrUavUint),
        static_cast<unsigned long long>(clrUavFloat),
        static_cast<unsigned long long>(clrUavFloatRaw),
        static_cast<unsigned long long>(clrUavSkip));

    {
        std::vector<pc_compat::ActiveQueueFenceSnapshot> qSnaps;
        pc_compat::ScarlettCommandSubmission::SnapshotActiveQueueFences(effectiveDev, qSnaps);
        for (size_t qi = 0u; qi < qSnaps.size(); ++qi) {
            const auto& qs = qSnaps[qi];
            const UINT64 lag = (!qs.isDeviceRemoved && qs.lastSubmittedFence > qs.completedFence)
                ? (qs.lastSubmittedFence - qs.completedFence) : 0ull;
            appendFmt(
                "  queue_fence[%zu] type=%s queue=%p fence=%p lastSubmitted=%llu completed=%llu lag=%llu pending=%llu removed=%u\r\n",
                qi,
                CommandListTypeTag(static_cast<UINT>(qs.queueType)),
                static_cast<const void*>(qs.queue),
                static_cast<const void*>(qs.fence.Get()),
                static_cast<unsigned long long>(qs.lastSubmittedFence),
                static_cast<unsigned long long>(qs.completedFence),
                static_cast<unsigned long long>(lag),
                static_cast<unsigned long long>(qs.pendingBatches),
                qs.isDeviceRemoved ? 1u : 0u);
        }
    }

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
    {
        TrapTextBuffer dredBuf{buf, sizeof(buf), pos};
        dred_dump::DredDumpOptions trapOpts{};
        trapOpts.maxSelectedNodes = 8u;
        trapOpts.maxFallbackNodes = 4u;
        trapOpts.breadcrumbWindowHalf = 8u;
        trapOpts.maxAllocNodes = 16u;
        trapOpts.emitPivotSummary = false;
        trapOpts.emitBreadcrumbContexts = false;
        trapOpts.includeAllocObjectPtr = false;
        trapOpts.reportTruncation = false;
        dred_dump::SafeDumpDredData(effectiveDev, &dredBuf, trapOpts);
        pos = dredBuf.pos;
    }
#endif

    const UINT dumpCount = (count < 16u) ? count : 16u;
    for (UINT i = 0u; i < dumpCount; ++i) {
        void* raw = lists ? lists[i] : nullptr;
        const void* vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
        if (raw && IsScarlettCommandListVTable(vtable)) {
            const auto* list = static_cast<const ScarlettCommandList*>(raw);
            const UINT listType = list->desktop ? static_cast<UINT>(list->desktop->GetType()) : 99u;
            appendFmt(
                "  list[%u]=%p native=%p dredName=ScarlettList_%s_%p type=%u recGen=%llu leases=%zu lastCs=%u recentOps=%u\r\n",
                i,
                static_cast<const void*>(list),
                static_cast<const void*>(list->desktop.Get()),
                CommandListTypeTag(listType),
                static_cast<const void*>(list),
                listType,
                static_cast<unsigned long long>(list->recordingGeneration),
                list->dynamicTableLeases.size(),
                list->lastPipelineWasCompute ? 1u : 0u,
                list->recentOpTotal);
            const UINT32 totalOps = RecentOpTraceEnabled() ? list->recentOpTotal : 0u;
            const UINT32 keep = (totalOps < ScarlettCommandList::kRecentOpTraceCapacity)
                ? totalOps
                : static_cast<UINT32>(ScarlettCommandList::kRecentOpTraceCapacity);
            const UINT32 startSeq = totalOps - keep;
            for (UINT32 oi = 0u; oi < keep; ++oi) {
                const auto& op = list->recentOps[(startSeq + oi) % ScarlettCommandList::kRecentOpTraceCapacity];
                appendFmt(
                    "    op[%u] %s sha=%02x%02x%02x%02x%02x%02x%02x%02x args=(%u,%u,%u) det=0x%llX\r\n",
                    op.seq, RecentOpKindName(op.kind),
                    unsigned(op.shaPrefix[0]), unsigned(op.shaPrefix[1]),
                    unsigned(op.shaPrefix[2]), unsigned(op.shaPrefix[3]),
                    unsigned(op.shaPrefix[4]), unsigned(op.shaPrefix[5]),
                    unsigned(op.shaPrefix[6]), unsigned(op.shaPrefix[7]),
                    op.x, op.y, op.z,
                    static_cast<unsigned long long>(op.detail));
            }
        } else {
            appendFmt("  list[%u]=%p non-scarlett\r\n", i, raw);
        }
    }

    WriteDeviceRemovedTrapFile(buf, pos);
    AppendToDeviceFailFile(buf, pos);
    OutputDebugStringA(buf);
    DumpSubmissionHistoryOnce();
    DumpDeviceRemovedForensics(effectiveDev, "execute_command_lists");
}

void LogDeviceRemovedOnce(
    ScarlettCommandQueue* self,
    const char* op,
    HRESULT opHr,
    UINT count,
    const char* valueField,
    UINT64 value) noexcept
{
    if (!self || !self->desktop) {
        return;
    }
    static std::atomic<bool> s_logged{false};
    if (s_logged.load(std::memory_order_acquire)) {
        return;
    }
    HRESULT reason = S_OK;
    ComPtr<ID3D12Device> dev;
    if (SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev) {
        reason = dev->GetDeviceRemovedReason();
    }
    const bool isDeviceRemoved =
        FAILED(reason) ||
        opHr == DXGI_ERROR_DEVICE_REMOVED ||
        opHr == DXGI_ERROR_DEVICE_HUNG ||
        opHr == DXGI_ERROR_DEVICE_RESET ||
        opHr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    if (!isDeviceRemoved) {
        return;
    }
    MarkDeviceRemovedObserved(FAILED(reason) ? reason : opHr);
    if (s_logged.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const uint64_t framesPresented = self->activePassShared
        ? static_cast<uint64_t>(self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed))
        : 0ull;
    const uint64_t frameCounter = self->activePassShared
        ? static_cast<uint64_t>(self->activePassShared->frameCounter.load(std::memory_order_relaxed))
        : 0ull;
    const TdrRegistrySnapshot tdr = QueryTdrRegistrySettings();
    char msg[2048]{};
    size_t pos = 0u;
    auto appendMsg = [&](const char* fmt, auto... args) noexcept {
        if (pos >= sizeof(msg) - 1u) {
            return;
        }
        const int n = std::snprintf(msg + pos, sizeof(msg) - pos, fmt, args...);
        if (n > 0) {
            const size_t avail = (sizeof(msg) - 1u) - pos;
            pos += (static_cast<size_t>(n) < avail) ? static_cast<size_t>(n) : avail;
        }
    };
    appendMsg(
        "[pc_compat][device_removed] op=%s hr=0x%08lX reason=0x%08lX(%s) queue=%p count=%u",
        op ? op : "unknown",
        static_cast<DWORD>(opHr),
        static_cast<DWORD>(reason),
        dred_dump::DeviceRemovedReasonName(reason),
        static_cast<void*>(self->desktop.Get()),
        count);
    // Title fence values and submission frame tokens belong to separate timelines.
    if (valueField) appendMsg(" %s=%llu", valueField, static_cast<unsigned long long>(value));
    appendMsg(
        " frames3d=%llu presents=%llu diag(dredEnv=%u dredActive=%u dredEff=%u syncDiag=%u) "
        "tdr(q=%u lvl=%s:%lu del=%s:%lu ddi=%s:%lu)\r\n",
        static_cast<unsigned long long>(framesPresented),
        static_cast<unsigned long long>(frameCounter),
        DredDiagnosticsEnabled() ? 1u : 0u,
        IsDredSettingsActive() ? 1u : 0u,
        IsEffectiveDredEnabled() ? 1u : 0u,
        IsEffectiveSyncDiagEnabled() ? 1u : 0u,
        tdr.queried ? 1u : 0u,
        tdr.hasTdrLevel ? "reg" : "default", static_cast<unsigned long>(tdr.tdrLevel),
        tdr.hasTdrDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDelay),
        tdr.hasTdrDdiDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDdiDelay));
    {
        std::vector<pc_compat::ActiveQueueFenceSnapshot> qSnaps;
        pc_compat::ScarlettCommandSubmission::SnapshotActiveQueueFences(dev.Get(), qSnaps);
        for (size_t qi = 0u; qi < qSnaps.size(); ++qi) {
            const auto& qs = qSnaps[qi];
            const UINT64 lag = (!qs.isDeviceRemoved && qs.lastSubmittedFence > qs.completedFence)
                ? (qs.lastSubmittedFence - qs.completedFence) : 0ull;
            appendMsg(
                "  queue_fence[%zu] type=%s queue=%p fence=%p lastSubmitted=%llu completed=%llu lag=%llu pending=%llu removed=%u\r\n",
                qi,
                CommandListTypeTag(static_cast<UINT>(qs.queueType)),
                static_cast<const void*>(qs.queue),
                static_cast<const void*>(qs.fence.Get()),
                static_cast<unsigned long long>(qs.lastSubmittedFence),
                static_cast<unsigned long long>(qs.completedFence),
                static_cast<unsigned long long>(lag),
                static_cast<unsigned long long>(qs.pendingBatches),
                qs.isDeviceRemoved ? 1u : 0u);
        }
    }
    pc_compat::Trace("%s", msg);
    if (!pc_compat::TraceEnabled()) {
        OutputDebugStringA(msg);
    }
    const bool isExecOp = (op && std::strcmp(op, "ExecuteCommandListsX") == 0);
    if (!isExecOp) {
        if (!g_firstExecDeviceRemovedTrapped.exchange(true, std::memory_order_acq_rel)) {
            WriteDeviceRemovedTrapFile(msg, pos);
        }
        AppendToDeviceFailFile(msg, pos);
        DumpSubmissionHistoryOnce();
        if (dev) {
            DumpDeviceRemovedForensics(dev.Get(), op ? op : "queue_device_removed");
        }
    }
}

} // namespace pc_compat::d3d12_internal::queue_state_detail

namespace pc_compat::d3d12_internal {

void RecordAlwaysOnQueueSubmit(
    const void* queueWrapperPtr,
    const void* queueNativePtr,
    D3D12_COMMAND_LIST_TYPE queueType,
    UINT64 lastSubmittedFence,
    UINT64 completedFenceAtSubmit,
    UINT count,
    ID3D12CommandList* const* nativeLists,
    const UINT64* recordingGenerations,
    UINT64 frameToken,
    UINT flags) noexcept
{
    auto& ring = queue_state_detail::GetAlwaysOnSubmitRings().Select(queueType);
    std::lock_guard<std::mutex> lock(ring.mutex);
    auto& slot = ring.slots[ring.writeIndex];
    ring.writeIndex = (ring.writeIndex + 1u) % queue_state_detail::kAlwaysOnSubmitRingCapacity;
    if (ring.count < queue_state_detail::kAlwaysOnSubmitRingCapacity) {
        ++ring.count;
    }
    slot.submitSeq = ++ring.totalSubmits;
    slot.tid = ::GetCurrentThreadId();
    slot.tickMs = ::GetTickCount64();
    slot.queueWrapperPtr = queueWrapperPtr;
    slot.queueNativePtr = queueNativePtr;
    slot.queueType = static_cast<UINT>(queueType);
    slot.lastSubmittedFence = lastSubmittedFence;
    slot.completedFenceAtSubmit = completedFenceAtSubmit;
    slot.frameToken = frameToken;
    slot.flags = flags;
    slot.totalLists = count;
    const UINT cap = (count < static_cast<UINT>(AlwaysOnSubmitEntry::kMaxCapturedLists))
        ? count
        : static_cast<UINT>(AlwaysOnSubmitEntry::kMaxCapturedLists);
    slot.capturedLists = cap;
    for (UINT i = 0u; i < cap; ++i) {
        slot.nativeListPtrs[i] = nativeLists ? static_cast<const void*>(nativeLists[i]) : nullptr;
        slot.recordingGenerations[i] = recordingGenerations ? recordingGenerations[i] : 0ull;
    }
}

AlwaysOnSubmitQueueTotals SnapshotAlwaysOnSubmitTotals() noexcept
{
    auto& rings = queue_state_detail::GetAlwaysOnSubmitRings();
    AlwaysOnSubmitQueueTotals totals{};
    {
        std::lock_guard<std::mutex> lock(rings.directRing.mutex);
        totals.directSubmits = rings.directRing.totalSubmits;
    }
    {
        std::lock_guard<std::mutex> lock(rings.computeRing.mutex);
        totals.computeSubmits = rings.computeRing.totalSubmits;
    }
    {
        std::lock_guard<std::mutex> lock(rings.copyRing.mutex);
        totals.copySubmits = rings.copyRing.totalSubmits;
    }
    {
        std::lock_guard<std::mutex> lock(rings.otherRing.mutex);
        totals.otherSubmits = rings.otherRing.totalSubmits;
    }
    return totals;
}

size_t CopyRecentAlwaysOnSubmits(
    D3D12_COMMAND_LIST_TYPE queueType,
    AlwaysOnSubmitEntry* outEntries,
    size_t maxEntries,
    uint64_t* outTotalForType) noexcept
{
    auto& ring = queue_state_detail::GetAlwaysOnSubmitRings().Select(queueType);
    std::lock_guard<std::mutex> lock(ring.mutex);
    if (outTotalForType) {
        *outTotalForType = ring.totalSubmits;
    }
    if (!outEntries || maxEntries == 0u || ring.count == 0u) {
        return 0u;
    }
    const size_t copyCount = (std::min)(ring.count, maxEntries);
    const size_t oldestIdx =
        (ring.count == queue_state_detail::kAlwaysOnSubmitRingCapacity) ? ring.writeIndex : 0u;
    const size_t skip = ring.count - copyCount;
    for (size_t i = 0u; i < copyCount; ++i) {
        outEntries[i] = ring.slots[(oldestIdx + skip + i) % queue_state_detail::kAlwaysOnSubmitRingCapacity];
    }
    return copyCount;
}

void FormatAlwaysOnSubmitAndFenceForensics(ID3D12Device* filterDevice, std::string& out) noexcept
{
    try {
        char line[512]{};
        auto appendLine = [&](int n) {
            if (n > 0) {
                out.append(line, (std::min<size_t>)(static_cast<size_t>(n), sizeof(line) - 1u));
            }
        };

        std::vector<pc_compat::ActiveQueueFenceSnapshot> snaps;
        pc_compat::ScarlettCommandSubmission::SnapshotActiveQueueFences(filterDevice, snaps);
        appendLine(std::snprintf(
            line, sizeof(line),
            "[pc_compat][queue_fences] liveQueues=%zu\r\n", snaps.size()));
        for (size_t i = 0u; i < snaps.size(); ++i) {
            const auto& s = snaps[i];
            const UINT64 lag = (!s.isDeviceRemoved && s.lastSubmittedFence > s.completedFence)
                ? (s.lastSubmittedFence - s.completedFence) : 0ull;
            appendLine(std::snprintf(
                line, sizeof(line),
                "  queue[%zu] type=%s queue=%p fence=%p lastSubmitted=%llu completed=%llu lag=%llu pending=%llu removed=%u\r\n",
                i,
                queue_state_detail::CommandListTypeTag(static_cast<UINT>(s.queueType)),
                static_cast<const void*>(s.queue),
                static_cast<const void*>(s.fence.Get()),
                static_cast<unsigned long long>(s.lastSubmittedFence),
                static_cast<unsigned long long>(s.completedFence),
                static_cast<unsigned long long>(lag),
                static_cast<unsigned long long>(s.pendingBatches),
                s.isDeviceRemoved ? 1u : 0u));
        }

        const AlwaysOnSubmitQueueTotals totals = SnapshotAlwaysOnSubmitTotals();
        appendLine(std::snprintf(
            line, sizeof(line),
            "[pc_compat][always_on_submit_ring] totalSubmits=%llu direct=%llu compute=%llu copy=%llu other=%llu\r\n",
            static_cast<unsigned long long>(
                totals.directSubmits + totals.computeSubmits + totals.copySubmits + totals.otherSubmits),
            static_cast<unsigned long long>(totals.directSubmits),
            static_cast<unsigned long long>(totals.computeSubmits),
            static_cast<unsigned long long>(totals.copySubmits),
            static_cast<unsigned long long>(totals.otherSubmits)));

        const D3D12_COMMAND_LIST_TYPE kTypes[3]{
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            D3D12_COMMAND_LIST_TYPE_COMPUTE,
            D3D12_COMMAND_LIST_TYPE_COPY
        };
        std::array<AlwaysOnSubmitEntry, 8u> recent{};
        for (D3D12_COMMAND_LIST_TYPE qType : kTypes) {
            uint64_t totalForType = 0ull;
            const size_t n = CopyRecentAlwaysOnSubmits(qType, recent.data(), recent.size(), &totalForType);
            appendLine(std::snprintf(
                line, sizeof(line),
                "[pc_compat][always_on_%s_submits] totalSubmits=%llu recent=%zu\r\n",
                queue_state_detail::CommandListTypeTag(static_cast<UINT>(qType)),
                static_cast<unsigned long long>(totalForType), n));
            for (size_t i = 0u; i < n; ++i) {
                const auto& e = recent[i];
                appendLine(std::snprintf(
                    line, sizeof(line),
                    "  submit[%zu] seq=%llu tid=%lu tickMs=%llu queue=%p wrap=%p fence=%llu/%llu token=%llu flags=0x%X lists=%u/%u firstNative=%p(gen=%llu)\r\n",
                    i,
                    static_cast<unsigned long long>(e.submitSeq),
                    static_cast<unsigned long>(e.tid),
                    static_cast<unsigned long long>(e.tickMs),
                    e.queueNativePtr,
                    e.queueWrapperPtr,
                    static_cast<unsigned long long>(e.lastSubmittedFence),
                    static_cast<unsigned long long>(e.completedFenceAtSubmit),
                    static_cast<unsigned long long>(e.frameToken),
                    e.flags,
                    e.capturedLists,
                    e.totalLists,
                    e.capturedLists > 0u ? e.nativeListPtrs[0] : nullptr,
                    static_cast<unsigned long long>(e.capturedLists > 0u ? e.recordingGenerations[0] : 0ull)));
            }
        }
    } catch (...) {
    }
}

} // namespace pc_compat::d3d12_internal
