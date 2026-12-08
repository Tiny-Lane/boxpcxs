#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../scarlett_timestamp_readback.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace pc_compat::gpu_pass_profiler {

enum class PassKind : uint8_t {
    ComputeSha = 0u,
    GfxMeshSha = 1u,
    GfxDrawSha = 2u,
    IndirectClampBatch = 3u,
    IndirectClampSingle = 4u,
    GlobalBarrier = 5u,
    DepthTwinBlit = 6u,
    UmaCopy = 7u,
    Detile = 8u,
    Clear = 9u,
    SlotUpload = 10u,
    Other = 11u,
    Count = 12u,
};

[[nodiscard]] inline const char* PassKindName(PassKind kind) noexcept
{
    static constexpr const char* kNames[static_cast<size_t>(PassKind::Count)] = {
        "compute_sha", "gfx_mesh", "gfx_draw", "clamp_batch", "clamp_single",
        "global_barrier", "depth_twin", "uma_copy", "detile", "clear", "slot_upload", "other"
    };
    const size_t i = static_cast<size_t>(kind);
    return (i < static_cast<size_t>(PassKind::Count)) ? kNames[i] : "other";
}

[[nodiscard]] inline uint64_t ShaPrefix64(const uint8_t* sha32) noexcept
{
    uint64_t out = 0ull;
    if (sha32) {
        std::memcpy(&out, sha32, sizeof(out));
    }
    return out;
}

inline std::atomic<int>& EnabledOverrideStorage() noexcept
{
    // -1 = unset (follow cached startup env), 0 = disabled, 1 = enabled.
    static std::atomic<int> s_override{-1};
    return s_override;
}

inline void SetEnabledOverride(std::optional<bool> enabled) noexcept
{
    EnabledOverrideStorage().store(
        enabled.has_value() ? (*enabled ? 1 : 0) : -1,
        std::memory_order_release);
}

[[nodiscard]] inline bool IsEnabled() noexcept
{
    const int forced = EnabledOverrideStorage().load(std::memory_order_acquire);
    if (forced >= 0) {
        return forced != 0;
    }
    static const bool s_enabled = []() noexcept -> bool {
        wchar_t val[4]{};
        return ::GetEnvironmentVariableW(L"PC_COMPAT_D3D12_GPU_PASS_PROFILE", val, 4u) == 1u &&
               val[0] == L'1';
    }();
    return s_enabled;
}

struct ScopeRecord {
    PassKind kind = PassKind::Other;
    uint16_t beginQuery = 0u;
    uint16_t endQuery = 0u;
    uint32_t calls = 0u;
    uint64_t sha64 = 0ull;
};

struct Aggregator final {
    struct Entry {
        PassKind kind = PassKind::Other;
        uint64_t sha64 = 0ull;
        uint64_t calls = 0ull;
        uint64_t ticksSum = 0ull;
        uint64_t ticksMax = 0ull;
    };

    static constexpr size_t kMaxShaEntries = 4096u;
    static constexpr size_t kHashSlots = 8192u;
    static constexpr uint16_t kEmptyHashSlot = 0xFFFFu;
    static constexpr size_t kCatCount = static_cast<size_t>(PassKind::Count);

    SRWLOCK lock = SRWLOCK_INIT;
    uint64_t freqHz = 0ull;
    uint64_t totalScopeTicks = 0ull;
    uint64_t totalListTicks = 0ull;
    uint64_t totalUnscopedTicks = 0ull;
    uint64_t totalScopes = 0ull;
    uint64_t totalLists = 0ull;
    uint64_t totalTruncScopes = 0ull;
    std::atomic<uint64_t> droppedSlices{0ull};
    std::array<uint64_t, kCatCount> catCalls{};
    std::array<uint64_t, kCatCount> catTicks{};
    std::array<Entry, kMaxShaEntries> entries{};
    std::array<uint16_t, kHashSlots> hashSlots{};
    size_t entryCount = 0u;
    std::atomic<uint64_t> lastFlushMs{0ull};

    Aggregator() noexcept { hashSlots.fill(kEmptyHashSlot); }

    static Aggregator& Instance() noexcept
    {
        static auto* s_agg = new Aggregator();
        return *s_agg;
    }

    void AddListSamples(uint64_t frequencyHz, const ScopeRecord* scopes, uint32_t count,
                        const uint64_t* ticks, uint32_t tickCount,
                        bool hasListSpan, uint16_t listBeginQ, uint16_t listEndQ,
                        uint32_t truncatedScopes) noexcept
    {
        if (!ticks || tickCount == 0u || frequencyHz == 0ull) {
            return;
        }
        const uint64_t sanityMax = frequencyHz * 10ull;
        ::AcquireSRWLockExclusive(&lock);
        freqHz = frequencyHz;
        ++totalLists;
        totalTruncScopes += truncatedScopes;
        uint64_t listScopeSum = 0ull;
        for (uint32_t i = 0u; i < count; ++i) {
            const auto& sc = scopes[i];
            if (sc.beginQuery >= tickCount || sc.endQuery >= tickCount) continue;
            const uint64_t t0 = ticks[sc.beginQuery];
            const uint64_t t1 = ticks[sc.endQuery];
            if (t0 == 0ull || t1 < t0) continue;
            const uint64_t dt = t1 - t0;
            if (dt >= sanityMax) continue;
            const size_t ci = static_cast<size_t>(sc.kind);
            if (ci < kCatCount) {
                catCalls[ci] += sc.calls;
                catTicks[ci] += dt;
            }
            listScopeSum += dt;
            totalScopeTicks += dt;
            ++totalScopes;
            if (sc.sha64 != 0ull) {
                uint64_t h = sc.sha64 ^ (static_cast<uint64_t>(sc.kind) * 0x9E3779B97F4A7C15ull);
                h ^= h >> 30;
                h *= 0xBF58476D1CE4E5B9ull;
                h ^= h >> 27;
                size_t slot = static_cast<size_t>(h) & (kHashSlots - 1u);
                for (size_t probe = 0u; probe < kHashSlots; ++probe) {
                    const uint16_t idx = hashSlots[slot];
                    if (idx == kEmptyHashSlot) {
                        if (entryCount < kMaxShaEntries) {
                            hashSlots[slot] = static_cast<uint16_t>(entryCount);
                            entries[entryCount++] = Entry{sc.kind, sc.sha64, sc.calls, dt, dt};
                        }
                        break;
                    }
                    if (entries[idx].kind == sc.kind && entries[idx].sha64 == sc.sha64) {
                        entries[idx].calls += sc.calls;
                        entries[idx].ticksSum += dt;
                        if (dt > entries[idx].ticksMax) entries[idx].ticksMax = dt;
                        break;
                    }
                    slot = (slot + 1u) & (kHashSlots - 1u);
                }
            }
        }
        if (hasListSpan && listBeginQ < tickCount && listEndQ < tickCount) {
            const uint64_t lt0 = ticks[listBeginQ];
            const uint64_t lt1 = ticks[listEndQ];
            if (lt0 != 0ull && lt1 >= lt0) {
                const uint64_t listDt = lt1 - lt0;
                if (listDt < sanityMax) {
                    totalListTicks += listDt;
                    if (listDt > listScopeSum) {
                        totalUnscopedTicks += (listDt - listScopeSum);
                    }
                }
            }
        } else {
            totalListTicks += listScopeSum;
        }
        ::ReleaseSRWLockExclusive(&lock);

        const uint64_t nowMs = ::GetTickCount64();
        const uint64_t prevMs = lastFlushMs.load(std::memory_order_relaxed);
        if (prevMs == 0ull || (nowMs >= prevMs && (nowMs - prevMs) >= 2000ull)) {
            FlushReport(false);
        }
    }

    void FlushReport(bool force) noexcept
    {
        if (!IsEnabled()) return;
        const uint64_t nowMs = ::GetTickCount64();
        uint64_t snapFreq = 0ull, snapScopeTicks = 0ull, snapListTicks = 0ull;
        uint64_t snapUnscopedTicks = 0ull, snapScopes = 0ull, snapLists = 0ull, snapTrunc = 0ull;
        std::array<uint64_t, kCatCount> snapCatCalls{};
        std::array<uint64_t, kCatCount> snapCatTicks{};
        std::vector<Entry> snapEntries;
        {
            ::AcquireSRWLockExclusive(&lock);
            const uint64_t prevMs = lastFlushMs.load(std::memory_order_relaxed);
            if ((totalScopes == 0ull && totalLists == 0ull) || freqHz == 0ull ||
                (!force && prevMs != 0ull && nowMs >= prevMs && (nowMs - prevMs) < 2000ull)) {
                ::ReleaseSRWLockExclusive(&lock);
                return;
            }
            lastFlushMs.store(nowMs, std::memory_order_relaxed);
            snapFreq = freqHz;
            snapScopeTicks = totalScopeTicks;
            snapListTicks = totalListTicks;
            snapUnscopedTicks = totalUnscopedTicks;
            snapScopes = totalScopes;
            snapLists = totalLists;
            snapTrunc = totalTruncScopes;
            snapCatCalls = catCalls;
            snapCatTicks = catTicks;
            try {
                snapEntries.assign(entries.begin(), entries.begin() + static_cast<ptrdiff_t>(entryCount));
            } catch (...) {}
            ::ReleaseSRWLockExclusive(&lock);
        }

        const uint64_t snapDropped = droppedSlices.load(std::memory_order_relaxed);
        const double msPerTick = 1000.0 / static_cast<double>(snapFreq);
        const double scopedMs = static_cast<double>(snapScopeTicks) * msPerTick;
        const double listTotalMs = static_cast<double>(snapListTicks) * msPerTick;
        const double unscopedMs = static_cast<double>(snapUnscopedTicks) * msPerTick;
        const double denomMs = (listTotalMs > scopedMs) ? listTotalMs : scopedMs;
        const double coveragePct = (denomMs > 0.0) ? (scopedMs * 100.0 / denomMs) : 0.0;
        std::sort(snapEntries.begin(), snapEntries.end(),
            [](const Entry& a, const Entry& b) noexcept { return a.ticksSum > b.ticksSum; });

        std::string report;
        std::wstring outPath;
        try {
            report.reserve(8192u);
            char line[640]{};
            int n = std::snprintf(line, sizeof(line),
                "[pc_compat][gpu_pass_profile] scopes=%llu lists=%llu dropped_slices=%llu trunc_scopes=%llu "
                "total_ms=%.2f list_total_ms=%.2f unscoped_ms=%.2f coverage_pct=%.1f%% "
                "compute=%.2f gfx_mesh=%.2f gfx_draw=%.2f clamp_batch=%.2f clamp_single=%.2f "
                "barrier=%.2f depth_twin=%.2f uma_copy=%.2f detile=%.2f clear=%.2f slot_upload=%.2f other=%.2f\n",
                static_cast<unsigned long long>(snapScopes), static_cast<unsigned long long>(snapLists),
                static_cast<unsigned long long>(snapDropped), static_cast<unsigned long long>(snapTrunc),
                scopedMs, listTotalMs, unscopedMs, coveragePct,
                static_cast<double>(snapCatTicks[0]) * msPerTick,
                static_cast<double>(snapCatTicks[1]) * msPerTick,
                static_cast<double>(snapCatTicks[2]) * msPerTick,
                static_cast<double>(snapCatTicks[3]) * msPerTick,
                static_cast<double>(snapCatTicks[4]) * msPerTick,
                static_cast<double>(snapCatTicks[5]) * msPerTick,
                static_cast<double>(snapCatTicks[6]) * msPerTick,
                static_cast<double>(snapCatTicks[7]) * msPerTick,
                static_cast<double>(snapCatTicks[8]) * msPerTick,
                static_cast<double>(snapCatTicks[9]) * msPerTick,
                static_cast<double>(snapCatTicks[10]) * msPerTick,
                static_cast<double>(snapCatTicks[11]) * msPerTick);
            if (n > 0 && static_cast<size_t>(n) < sizeof(line)) report.append(line, static_cast<size_t>(n));

            n = std::snprintf(line, sizeof(line),
                "[pc_compat][gpu_pass_profile_calls] compute=%llu gfx_mesh=%llu gfx_draw=%llu "
                "clamp_batch=%llu clamp_single=%llu barrier=%llu depth_twin=%llu uma_copy=%llu "
                "detile=%llu clear=%llu slot_upload=%llu other=%llu\n",
                static_cast<unsigned long long>(snapCatCalls[0]), static_cast<unsigned long long>(snapCatCalls[1]),
                static_cast<unsigned long long>(snapCatCalls[2]), static_cast<unsigned long long>(snapCatCalls[3]),
                static_cast<unsigned long long>(snapCatCalls[4]), static_cast<unsigned long long>(snapCatCalls[5]),
                static_cast<unsigned long long>(snapCatCalls[6]), static_cast<unsigned long long>(snapCatCalls[7]),
                static_cast<unsigned long long>(snapCatCalls[8]), static_cast<unsigned long long>(snapCatCalls[9]),
                static_cast<unsigned long long>(snapCatCalls[10]), static_cast<unsigned long long>(snapCatCalls[11]));
            if (n > 0 && static_cast<size_t>(n) < sizeof(line)) report.append(line, static_cast<size_t>(n));

            const size_t topK = (std::min)(snapEntries.size(), size_t{40u});
            for (size_t i = 0u; i < topK; ++i) {
                const auto& e = snapEntries[i];
                const double eMs = static_cast<double>(e.ticksSum) * msPerTick;
                const double avgUs = (e.calls > 0ull) ? (eMs * 1000.0 / static_cast<double>(e.calls)) : 0.0;
                const double maxUs = static_cast<double>(e.ticksMax) * msPerTick * 1000.0;
                const double pct = (denomMs > 0.0) ? (eMs * 100.0 / denomMs) : 0.0;
                n = std::snprintf(line, sizeof(line),
                    "[pc_compat][gpu_pass_top] rank=%zu kind=%s sha64=%016llx calls=%llu "
                    "total_ms=%.2f avg_us=%.1f max_us=%.1f pct=%.1f%%\n",
                    i + 1u, PassKindName(e.kind), static_cast<unsigned long long>(e.sha64),
                    static_cast<unsigned long long>(e.calls), eMs, avgUs, maxUs, pct);
                if (n > 0 && static_cast<size_t>(n) < sizeof(line)) report.append(line, static_cast<size_t>(n));
            }

            const DWORD req = ::GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", nullptr, 0u);
            if (req <= 1u || req > 32700u) return;
            outPath.resize(req);
            const DWORD got = ::GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", outPath.data(), req);
            if (got == 0u || got >= req) return;
            outPath.resize(got);
            outPath.append(L".gpu_pass.txt");
        } catch (...) {
            return;
        }

        HANDLE fh = ::CreateFileW(outPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            static_cast<void>(::WriteFile(fh, report.data(), static_cast<DWORD>(report.size()), &written, nullptr));
            ::CloseHandle(fh);
        }
    }
};

struct DevicePool final {
    // 512 concurrent slices x 512 queries/slice (2 MiB readback, allocated ONLY when profiler is enabled).
    // Shared boundary timestamps give up to 509 distinct shader transitions per command list.
    static constexpr uint32_t kTotalQueries = 262144u;
    static constexpr uint32_t kQueriesPerSlice = 512u;
    static constexpr uint32_t kSliceCount = kTotalQueries / kQueriesPerSlice; // 512 slices
    static constexpr uint32_t kSliceWords = kSliceCount / 64u;                // 8 words

    ID3D12Device* deviceKey = nullptr;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    const unsigned char* mappedReadback = nullptr;
    std::atomic<uint64_t> freqHz{0ull};
    std::atomic<uint64_t> occupied[kSliceWords]{};
    std::atomic<uint32_t> nextWord{0u};
    bool failed = false;

    ~DevicePool()
    {
        if (mappedReadback && readback) {
            const D3D12_RANGE noWrite{0u, 0u};
            readback->Unmap(0u, &noWrite);
            mappedReadback = nullptr;
        }
    }

    uint32_t AllocateSlice() noexcept
    {
        const uint32_t start = nextWord.fetch_add(1u, std::memory_order_relaxed);
        for (uint32_t i = 0u; i < kSliceWords; ++i) {
            const uint32_t w = (start + i) % kSliceWords;
            uint64_t bits = occupied[w].load(std::memory_order_relaxed);
            while (bits != UINT64_MAX) {
                const uint32_t b = static_cast<uint32_t>(std::countr_zero(~bits));
                if (occupied[w].compare_exchange_weak(bits, bits | (uint64_t{1ull} << b),
                        std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    return w * 64u + b;
                }
            }
        }
        return UINT32_MAX;
    }

    void FreeSlice(uint32_t slice) noexcept
    {
        if (slice < kSliceCount) {
            occupied[slice / 64u].fetch_and(~(uint64_t{1ull} << (slice % 64u)), std::memory_order_release);
        }
    }
};

struct PoolRegistry final {
    std::mutex mutex;
    std::vector<std::shared_ptr<DevicePool>> pools;
    std::atomic<bool> shuttingDown{false};

    static PoolRegistry& Instance() noexcept
    {
        static auto* s_reg = new PoolRegistry();
        return *s_reg;
    }

    std::shared_ptr<DevicePool> GetOrCreate(ID3D12Device* device) noexcept
    {
        if (!device || shuttingDown.load(std::memory_order_acquire)) return {};
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& p : pools) {
            if (p && p->deviceKey == device) {
                return p->failed ? std::shared_ptr<DevicePool>{} : p;
            }
        }
        auto created = std::make_shared<DevicePool>();
        created->deviceKey = device;
        const D3D12_QUERY_HEAP_DESC qDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, DevicePool::kTotalQueries, 0u};
        const D3D12_HEAP_PROPERTIES rbHeap{
            D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = UINT64{DevicePool::kTotalQueries} * sizeof(UINT64);
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_RANGE fullRead{0u, static_cast<SIZE_T>(rbDesc.Width)};
        void* mapped = nullptr;
        if (FAILED(device->CreateQueryHeap(&qDesc, IID_PPV_ARGS(created->queryHeap.GetAddressOf()))) ||
            FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(created->readback.GetAddressOf()))) ||
            FAILED(created->readback->Map(0u, &fullRead, &mapped)) || !mapped) {
            created->failed = true;
            try { pools.push_back(created); } catch (...) {}
            return {};
        }
        created->mappedReadback = static_cast<const unsigned char*>(mapped);
        try { pools.push_back(created); } catch (...) { return {}; }
        return created;
    }

    void DetachAllOnExit() noexcept
    {
        shuttingDown.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& p : pools) {
            if (p) {
                p->failed = true;
                p->mappedReadback = nullptr;
                static_cast<void>(p->readback.Detach());
                static_cast<void>(p->queryHeap.Detach());
            }
        }
        pools.clear();
    }
};

struct RecordingLease final : public IUnknown {
    static constexpr uint32_t kMaxScopes = DevicePool::kQueriesPerSlice - 2u;

    std::atomic<ULONG> refs{1u};
    std::shared_ptr<DevicePool> pool;
    uint32_t sliceIndex = UINT32_MAX;
    uint32_t nextQuery = 0u;
    uint32_t scopeCount = 0u;
    uint32_t truncatedScopes = 0u;
    bool hasListBegin = false;
    uint16_t listBeginQuery = 0u;
    uint16_t listEndQuery = 0u;
    bool hasOpen = false;
    PassKind openKind = PassKind::Other;
    uint64_t openSha64 = 0ull;
    uint16_t openBeginQuery = 0u;
    uint32_t openCalls = 0u;
    std::array<ScopeRecord, kMaxScopes> scopes{};
    Microsoft::WRL::ComPtr<ID3D12Fence> retirementFence;
    std::atomic<UINT64> retirementValue{0ull};
    bool resolved = false;

    RecordingLease(const std::shared_ptr<DevicePool>& p, uint32_t s) noexcept : pool(p), sliceIndex(s) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return refs.fetch_add(1u, std::memory_order_relaxed) + 1u; }
    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG rem = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            const UINT64 retireVal = retirementValue.load(std::memory_order_acquire);
            if (resolved && nextQuery > 0u && retirementFence && retireVal != 0ull &&
                pool && !pool->failed && pool->mappedReadback) {
                const UINT64 completed = retirementFence->GetCompletedValue();
                if (completed != UINT64_MAX && completed >= retireVal) {
                    uint64_t freqHz = pool->freqHz.load(std::memory_order_relaxed);
                    if (freqHz == 0ull) {
                        freqHz = pc_compat::GetScarlettGpuTimestampProfile().gpuFrequencyHz.load(
                            std::memory_order_relaxed);
                    }
                    if (freqHz != 0ull) {
                        std::array<uint64_t, DevicePool::kQueriesPerSlice> ticks{};
                        const uint32_t baseQuery = sliceIndex * DevicePool::kQueriesPerSlice;
                        std::memcpy(ticks.data(),
                            pool->mappedReadback + static_cast<size_t>(baseQuery) * sizeof(uint64_t),
                            static_cast<size_t>(nextQuery) * sizeof(uint64_t));
                        Aggregator::Instance().AddListSamples(
                            freqHz, scopes.data(), scopeCount, ticks.data(), nextQuery,
                            hasListBegin, listBeginQuery, listEndQuery, truncatedScopes);
                    }
                }
            }
            if (pool) pool->FreeSlice(sliceIndex);
            delete this;
        }
        return rem;
    }

    void BeginList(ID3D12GraphicsCommandList* cmd) noexcept
    {
        if (!cmd || !pool || pool->failed || !pool->queryHeap || hasListBegin || nextQuery > 0u) return;
        const uint32_t baseQuery = sliceIndex * DevicePool::kQueriesPerSlice;
        listBeginQuery = static_cast<uint16_t>(nextQuery++);
        hasListBegin = true;
        cmd->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + listBeginQuery);
    }

    void EnterScope(ID3D12GraphicsCommandList* cmd, PassKind kind, uint64_t sha64) noexcept
    {
        if (!cmd || !pool || pool->failed || !pool->queryHeap || resolved) return;
        if (hasOpen && openKind == kind && openSha64 == sha64) {
            ++openCalls;
            return;
        }
        const uint32_t baseQuery = sliceIndex * DevicePool::kQueriesPerSlice;
        if (hasOpen) {
            // Share one boundary timestamp to close the previous scope and open the next scope.
            if (nextQuery + 2u > DevicePool::kQueriesPerSlice || scopeCount >= kMaxScopes) {
                ++truncatedScopes;
                return;
            }
            const uint16_t boundaryQ = static_cast<uint16_t>(nextQuery++);
            cmd->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + boundaryQ);
            scopes[scopeCount++] = ScopeRecord{openKind, openBeginQuery, boundaryQ, openCalls, openSha64};
            openKind = kind;
            openSha64 = sha64;
            openBeginQuery = boundaryQ;
            openCalls = 1u;
            return;
        }
        if (nextQuery + 2u > DevicePool::kQueriesPerSlice || scopeCount >= kMaxScopes) {
            ++truncatedScopes;
            return;
        }
        openKind = kind;
        openSha64 = sha64;
        openBeginQuery = static_cast<uint16_t>(nextQuery++);
        openCalls = 1u;
        hasOpen = true;
        cmd->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + openBeginQuery);
    }

    void ResolveAndClose(ID3D12GraphicsCommandList* cmd) noexcept
    {
        if (resolved || !cmd || !pool || pool->failed || !pool->queryHeap || !pool->readback) return;
        const uint32_t baseQuery = sliceIndex * DevicePool::kQueriesPerSlice;
        if (hasOpen) {
            if (nextQuery < DevicePool::kQueriesPerSlice && scopeCount < kMaxScopes) {
                const uint16_t endQ = static_cast<uint16_t>(nextQuery++);
                cmd->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + endQ);
                scopes[scopeCount++] = ScopeRecord{openKind, openBeginQuery, endQ, openCalls, openSha64};
                listEndQuery = endQ;
            }
            hasOpen = false;
            openCalls = 0u;
        } else if (hasListBegin && nextQuery < DevicePool::kQueriesPerSlice) {
            const uint16_t endQ = static_cast<uint16_t>(nextQuery++);
            cmd->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + endQ);
            listEndQuery = endQ;
        }
        if (nextQuery > 0u && (scopeCount > 0u || (hasListBegin && listEndQuery > listBeginQuery))) {
            cmd->ResolveQueryData(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                baseQuery, nextQuery, pool->readback.Get(), static_cast<UINT64>(baseQuery) * sizeof(UINT64));
            resolved = true;
        }
    }
};

inline Microsoft::WRL::ComPtr<IUnknown> AcquireRecordingLease(
    ID3D12Device* device, ID3D12GraphicsCommandList* cmd = nullptr) noexcept
{
    if (!IsEnabled() || !device) return {};
    auto pool = PoolRegistry::Instance().GetOrCreate(device);
    if (!pool) return {};
    const uint32_t slice = pool->AllocateSlice();
    if (slice == UINT32_MAX) {
        Aggregator::Instance().droppedSlices.fetch_add(1ull, std::memory_order_relaxed);
        return {};
    }
    auto* lease = new (std::nothrow) RecordingLease(pool, slice);
    if (!lease) {
        pool->FreeSlice(slice);
        return {};
    }
    if (cmd) {
        lease->BeginList(cmd);
    }
    Microsoft::WRL::ComPtr<IUnknown> out;
    out.Attach(lease);
    return out;
}

inline void NoteScope(IUnknown* leaseUnk, ID3D12GraphicsCommandList* cmd,
                      PassKind kind, uint64_t sha64 = 0ull) noexcept
{
    if (leaseUnk) static_cast<RecordingLease*>(leaseUnk)->EnterScope(cmd, kind, sha64);
}

inline void ResolveLease(IUnknown* leaseUnk, ID3D12GraphicsCommandList* cmd) noexcept
{
    if (leaseUnk) static_cast<RecordingLease*>(leaseUnk)->ResolveAndClose(cmd);
}

inline void NoteQueueTimestampFrequency(IUnknown* leaseUnk, ID3D12CommandQueue* queue) noexcept
{
    if (!leaseUnk || !queue) return;
    auto* lease = static_cast<RecordingLease*>(leaseUnk);
    if (lease->pool && lease->pool->freqHz.load(std::memory_order_relaxed) == 0ull) {
        UINT64 hz = 0ull;
        if (SUCCEEDED(queue->GetTimestampFrequency(&hz)) && hz != 0ull) {
            lease->pool->freqHz.store(hz, std::memory_order_relaxed);
        }
    }
}

inline void StampLeaseFence(IUnknown* leaseUnk, ID3D12Fence* fence, UINT64 value) noexcept
{
    if (!leaseUnk || !fence || value == 0ull) return;
    auto* lease = static_cast<RecordingLease*>(leaseUnk);
    if (lease->resolved) {
        if (lease->retirementFence.Get() != fence) lease->retirementFence = fence;
        lease->retirementValue.store(value, std::memory_order_release);
    }
}

inline void FlushAndMaybeDetach(bool isExit) noexcept
{
    if (IsEnabled()) Aggregator::Instance().FlushReport(isExit);
    if (isExit) PoolRegistry::Instance().DetachAllOnExit();
}

} // namespace pc_compat::gpu_pass_profiler
