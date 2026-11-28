#pragma once

#include "pso_cache_store.h"

#include <d3d12.h>
#include <dxgi1_6.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <vector>

namespace pc_compat {

// ---------------------------------------------------------------------------
// Per-Device Low-Frequency PSO Trace Aggregator + Bounded Failure Sampler
// ---------------------------------------------------------------------------
// Replaces ~145,000 per-call hot trace lines across 0x1B8, 0x1C8, and 0x2B0 with:
//   - Low-frequency periodic summaries (first event per op, 64, 512, 4096, then
//     every 16384 total events, plus final flush on device release).
//   - Bounded unique failure samples (max 16 unique tuples; duplicates counted).
//   - Bounded invalid descriptor heap type reporting for #646.

enum class DiagnosticPsoOp : uint8_t {
    Stream2B0 = 0,
    Cache1C8 = 1,
    Derive1B8 = 2,
};

inline const char* DiagnosticPsoOpName(DiagnosticPsoOp op) noexcept
{
    switch (op) {
    case DiagnosticPsoOp::Stream2B0:
        return "0x2B0";
    case DiagnosticPsoOp::Cache1C8:
        return "0x1C8";
    case DiagnosticPsoOp::Derive1B8:
        return "0x1B8";
    default:
        return "unknown";
    }
}

class ScarlettDiagnosticPsoTraceSummary {
public:
    using EmitFn = void (*)(const char* line, void* context) noexcept;

    static constexpr size_t kMaxUniqueFailureSamples = 16u;
    static constexpr size_t kMaxUniqueInvalidHeapTypes = 8u;

    struct FailureSample {
        DiagnosticPsoOp op = DiagnosticPsoOp::Stream2B0;
        HRESULT hr = S_OK;
        HRESULT auxHr = S_OK;
        UINT numRenderTargets = 0;
        DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
        uint64_t count = 0;
    };

    struct InvalidHeapTypeSample {
        UINT rawType = 0;
        uint64_t count = 0;
    };

    struct Snapshot {
        uint64_t stream2B0Calls = 0;
        uint64_t stream2B0Succeeded = 0;
        uint64_t stream2B0Failed = 0;
        uint64_t stream2B0CacheHits = 0;
        uint64_t stream2B0CacheMisses = 0;
        uint64_t stream2B0DsvNormalized = 0;

        uint64_t cache1C8Calls = 0;
        uint64_t cache1C8Succeeded = 0;
        uint64_t cache1C8Failed = 0;
        uint64_t cache1C8CacheHits = 0;
        uint64_t cache1C8CacheMisses = 0;

        uint64_t derive1B8Calls = 0;
        uint64_t derive1B8Fallbacks = 0;
        uint64_t derive1B8UnexpectedFailures = 0;

        uint64_t invalidHeapTypeCalls = 0;
        uint64_t droppedFailureEvents = 0;
        uint64_t droppedUniqueInvalidHeapTypes = 0;
        uint64_t emittedSummaryLines = 0;
        uint64_t emittedSampleLines = 0;

        std::vector<FailureSample> failureSamples;
        std::vector<InvalidHeapTypeSample> invalidHeapTypes;
    };

    explicit ScarlettDiagnosticPsoTraceSummary(
        EmitFn defaultEmit = nullptr,
        void* defaultContext = nullptr,
        uint64_t steadyInterval = 16384u) noexcept
        : defaultEmit_(defaultEmit),
          defaultContext_(defaultContext),
          steadyInterval_(steadyInterval == 0u ? 16384u : steadyInterval)
    {}

    ~ScarlettDiagnosticPsoTraceSummary() noexcept
    {
        Flush(defaultEmit_, defaultContext_, "final");
    }

    ScarlettDiagnosticPsoTraceSummary(const ScarlettDiagnosticPsoTraceSummary&) = delete;
    ScarlettDiagnosticPsoTraceSummary& operator=(const ScarlettDiagnosticPsoTraceSummary&) = delete;

    void RecordStream2B0(
        HRESULT finalHr,
        HRESULT createHr,
        const ScarlettDiagnosticPsoCache::LookupInfo& lookup,
        UINT numRenderTargets,
        DXGI_FORMAT originalDsvFormat,
        EmitFn emit = nullptr,
        void* context = nullptr) noexcept
    {
        char sampleLine[320]{};
        char summaryLine[512]{};
        bool hasSample = false;
        bool hasSummary = false;

        {
            std::lock_guard lock(mutex_);
            const bool firstOp = (stream2B0Calls_ == 0u);
            ++stream2B0Calls_;
            ++totalEvents_;
            if (SUCCEEDED(finalHr)) {
                ++stream2B0Succeeded_;
                if (lookup.cacheHit) {
                    ++stream2B0CacheHits_;
                } else {
                    ++stream2B0CacheMisses_;
                }
                if (lookup.dsvNormalized) {
                    ++stream2B0DsvNormalized_;
                }
            } else {
                ++stream2B0Failed_;
                hasSample = RecordFailureLocked(
                    DiagnosticPsoOp::Stream2B0, finalHr, createHr,
                    numRenderTargets, originalDsvFormat, sampleLine, sizeof(sampleLine));
            }
            if (ShouldEmitMilestoneLocked(firstOp)) {
                FormatSummaryLocked("milestone", summaryLine, sizeof(summaryLine));
                hasSummary = true;
            }
        }

        EmitLine(emit, context, hasSample ? sampleLine : nullptr);
        EmitLine(emit, context, hasSummary ? summaryLine : nullptr);
    }

    void RecordCache1C8(
        HRESULT finalHr,
        HRESULT createHr,
        const ScarlettDiagnosticPsoCache::LookupInfo& lookup,
        EmitFn emit = nullptr,
        void* context = nullptr) noexcept
    {
        char sampleLine[320]{};
        char summaryLine[512]{};
        bool hasSample = false;
        bool hasSummary = false;

        {
            std::lock_guard lock(mutex_);
            const bool firstOp = (cache1C8Calls_ == 0u);
            ++cache1C8Calls_;
            ++totalEvents_;
            if (SUCCEEDED(finalHr)) {
                ++cache1C8Succeeded_;
                if (lookup.cacheHit) {
                    ++cache1C8CacheHits_;
                } else {
                    ++cache1C8CacheMisses_;
                }
            } else {
                ++cache1C8Failed_;
                hasSample = RecordFailureLocked(
                    DiagnosticPsoOp::Cache1C8, finalHr, createHr,
                    0u, DXGI_FORMAT_UNKNOWN, sampleLine, sizeof(sampleLine));
            }
            if (ShouldEmitMilestoneLocked(firstOp)) {
                FormatSummaryLocked("milestone", summaryLine, sizeof(summaryLine));
                hasSummary = true;
            }
        }

        EmitLine(emit, context, hasSample ? sampleLine : nullptr);
        EmitLine(emit, context, hasSummary ? summaryLine : nullptr);
    }

    void RecordDerive1B8(
        HRESULT hr,
        UINT overrideCount,
        EmitFn emit = nullptr,
        void* context = nullptr) noexcept
    {
        char sampleLine[320]{};
        char summaryLine[512]{};
        bool hasSample = false;
        bool hasSummary = false;

        {
            std::lock_guard lock(mutex_);
            const bool firstOp = (derive1B8Calls_ == 0u);
            ++derive1B8Calls_;
            ++totalEvents_;
            if (hr == DXGI_ERROR_UNSUPPORTED) {
                ++derive1B8Fallbacks_;
            } else if (FAILED(hr)) {
                ++derive1B8UnexpectedFailures_;
                hasSample = RecordFailureLocked(
                    DiagnosticPsoOp::Derive1B8, hr, S_OK,
                    overrideCount, DXGI_FORMAT_UNKNOWN, sampleLine, sizeof(sampleLine));
            }
            if (ShouldEmitMilestoneLocked(firstOp)) {
                FormatSummaryLocked("milestone", summaryLine, sizeof(summaryLine));
                hasSummary = true;
            }
        }

        EmitLine(emit, context, hasSample ? sampleLine : nullptr);
        EmitLine(emit, context, hasSummary ? summaryLine : nullptr);
    }

    void RecordInvalidDescriptorHeapType(
        D3D12_DESCRIPTOR_HEAP_TYPE type,
        EmitFn emit = nullptr,
        void* context = nullptr) noexcept
    {
        char sampleLine[320]{};
        bool hasSample = false;
        const UINT rawType = static_cast<UINT>(type);

        {
            std::lock_guard lock(mutex_);
            ++invalidHeapTypeCalls_;
            bool found = false;
            for (size_t i = 0; i < invalidHeapTypeCount_; ++i) {
                if (invalidHeapTypes_[i].rawType == rawType) {
                    ++invalidHeapTypes_[i].count;
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (invalidHeapTypeCount_ < kMaxUniqueInvalidHeapTypes) {
                    invalidHeapTypes_[invalidHeapTypeCount_++] = InvalidHeapTypeSample{rawType, 1u};
                    ++emittedSampleLines_;
                    std::snprintf(
                        sampleLine, sizeof(sampleLine),
                        "[pc_compat] Scarlett guarded GetDescriptorHandleIncrementSize invalid heapType=%u -> 0 (avoids #646; sample %zu/%zu)",
                        rawType, invalidHeapTypeCount_, kMaxUniqueInvalidHeapTypes);
                    hasSample = true;
                } else {
                    ++droppedUniqueInvalidHeapTypes_;
                }
            }
        }

        EmitLine(emit, context, hasSample ? sampleLine : nullptr);
    }

    void Flush(
        EmitFn emit = nullptr,
        void* context = nullptr,
        const char* tag = "flush") noexcept
    {
        char summaryLine[512]{};
        bool shouldEmit = false;
        {
            std::lock_guard lock(mutex_);
            if (totalEvents_ > lastEmittedTotalEvents_ ||
                (invalidHeapTypeCalls_ > 0u && emittedSummaryLines_ == 0u)) {
                FormatSummaryLocked(tag ? tag : "flush", summaryLine, sizeof(summaryLine));
                shouldEmit = true;
            }
        }
        if (shouldEmit) {
            EmitLine(emit, context, summaryLine);
        }
    }

    Snapshot GetSnapshot() const
    {
        Snapshot out{};
        std::lock_guard lock(mutex_);
        out.stream2B0Calls = stream2B0Calls_;
        out.stream2B0Succeeded = stream2B0Succeeded_;
        out.stream2B0Failed = stream2B0Failed_;
        out.stream2B0CacheHits = stream2B0CacheHits_;
        out.stream2B0CacheMisses = stream2B0CacheMisses_;
        out.stream2B0DsvNormalized = stream2B0DsvNormalized_;

        out.cache1C8Calls = cache1C8Calls_;
        out.cache1C8Succeeded = cache1C8Succeeded_;
        out.cache1C8Failed = cache1C8Failed_;
        out.cache1C8CacheHits = cache1C8CacheHits_;
        out.cache1C8CacheMisses = cache1C8CacheMisses_;

        out.derive1B8Calls = derive1B8Calls_;
        out.derive1B8Fallbacks = derive1B8Fallbacks_;
        out.derive1B8UnexpectedFailures = derive1B8UnexpectedFailures_;

        out.invalidHeapTypeCalls = invalidHeapTypeCalls_;
        out.droppedFailureEvents = droppedFailureEvents_;
        out.droppedUniqueInvalidHeapTypes = droppedUniqueInvalidHeapTypes_;
        out.emittedSummaryLines = emittedSummaryLines_;
        out.emittedSampleLines = emittedSampleLines_;

        out.failureSamples.assign(failureSamples_.begin(), failureSamples_.begin() + failureSampleCount_);
        out.invalidHeapTypes.assign(invalidHeapTypes_.begin(), invalidHeapTypes_.begin() + invalidHeapTypeCount_);
        return out;
    }

private:
    bool ShouldEmitMilestoneLocked(bool firstForOp) const noexcept
    {
        if (firstForOp) {
            return true;
        }
        if (totalEvents_ == 64u || totalEvents_ == 512u || totalEvents_ == 4096u) {
            return true;
        }
        return totalEvents_ > 4096u && (totalEvents_ % steadyInterval_) == 0u;
    }

    bool RecordFailureLocked(
        DiagnosticPsoOp op,
        HRESULT hr,
        HRESULT auxHr,
        UINT numRenderTargets,
        DXGI_FORMAT dsvFormat,
        char* outLine,
        size_t outLineSize) noexcept
    {
        for (size_t i = 0; i < failureSampleCount_; ++i) {
            auto& sample = failureSamples_[i];
            if (sample.op == op && sample.hr == hr && sample.auxHr == auxHr &&
                sample.numRenderTargets == numRenderTargets && sample.dsvFormat == dsvFormat) {
                ++sample.count;
                return false;
            }
        }
        if (failureSampleCount_ < kMaxUniqueFailureSamples) {
            failureSamples_[failureSampleCount_++] =
                FailureSample{op, hr, auxHr, numRenderTargets, dsvFormat, 1u};
            ++emittedSampleLines_;
            std::snprintf(
                outLine, outLineSize,
                "[pc_compat] Scarlett diagnostic PSO failure sample %zu/%zu op=%s hr=0x%08lX aux=0x%08lX rts=%u dsv=%u",
                failureSampleCount_, kMaxUniqueFailureSamples, DiagnosticPsoOpName(op),
                static_cast<DWORD>(hr), static_cast<DWORD>(auxHr),
                numRenderTargets, static_cast<UINT>(dsvFormat));
            return true;
        }
        ++droppedFailureEvents_;
        return false;
    }

    void FormatSummaryLocked(const char* tag, char* outLine, size_t outLineSize) noexcept
    {
        lastEmittedTotalEvents_ = totalEvents_;
        ++emittedSummaryLines_;
        std::snprintf(
            outLine, outLineSize,
            "[pc_compat] Scarlett diagnostic PSO summary (%s): "
            "0x2B0=%llu(ok=%llu hit=%llu miss=%llu dsvNorm=%llu fail=%llu) "
            "0x1C8=%llu(ok=%llu hit=%llu miss=%llu fail=%llu) "
            "0x1B8=%llu(fallback=%llu fail=%llu) "
            "invalidHeapType=%llu failSamples=%zu(dropped=%llu)",
            tag,
            static_cast<unsigned long long>(stream2B0Calls_),
            static_cast<unsigned long long>(stream2B0Succeeded_),
            static_cast<unsigned long long>(stream2B0CacheHits_),
            static_cast<unsigned long long>(stream2B0CacheMisses_),
            static_cast<unsigned long long>(stream2B0DsvNormalized_),
            static_cast<unsigned long long>(stream2B0Failed_),
            static_cast<unsigned long long>(cache1C8Calls_),
            static_cast<unsigned long long>(cache1C8Succeeded_),
            static_cast<unsigned long long>(cache1C8CacheHits_),
            static_cast<unsigned long long>(cache1C8CacheMisses_),
            static_cast<unsigned long long>(cache1C8Failed_),
            static_cast<unsigned long long>(derive1B8Calls_),
            static_cast<unsigned long long>(derive1B8Fallbacks_),
            static_cast<unsigned long long>(derive1B8UnexpectedFailures_),
            static_cast<unsigned long long>(invalidHeapTypeCalls_),
            failureSampleCount_,
            static_cast<unsigned long long>(droppedFailureEvents_));
    }

    void EmitLine(EmitFn overrideEmit, void* overrideContext, const char* line) const noexcept
    {
        if (!line || !line[0]) {
            return;
        }
        const EmitFn fn = overrideEmit ? overrideEmit : defaultEmit_;
        void* ctx = overrideEmit ? overrideContext : defaultContext_;
        if (fn) {
            fn(line, ctx);
        }
    }

    EmitFn defaultEmit_ = nullptr;
    void* defaultContext_ = nullptr;
    uint64_t steadyInterval_ = 16384u;

    mutable std::mutex mutex_;
    uint64_t totalEvents_ = 0;
    uint64_t lastEmittedTotalEvents_ = 0;

    uint64_t stream2B0Calls_ = 0;
    uint64_t stream2B0Succeeded_ = 0;
    uint64_t stream2B0Failed_ = 0;
    uint64_t stream2B0CacheHits_ = 0;
    uint64_t stream2B0CacheMisses_ = 0;
    uint64_t stream2B0DsvNormalized_ = 0;

    uint64_t cache1C8Calls_ = 0;
    uint64_t cache1C8Succeeded_ = 0;
    uint64_t cache1C8Failed_ = 0;
    uint64_t cache1C8CacheHits_ = 0;
    uint64_t cache1C8CacheMisses_ = 0;

    uint64_t derive1B8Calls_ = 0;
    uint64_t derive1B8Fallbacks_ = 0;
    uint64_t derive1B8UnexpectedFailures_ = 0;

    uint64_t invalidHeapTypeCalls_ = 0;
    uint64_t droppedFailureEvents_ = 0;
    uint64_t droppedUniqueInvalidHeapTypes_ = 0;
    uint64_t emittedSummaryLines_ = 0;
    uint64_t emittedSampleLines_ = 0;

    std::array<FailureSample, kMaxUniqueFailureSamples> failureSamples_{};
    size_t failureSampleCount_ = 0;
    std::array<InvalidHeapTypeSample, kMaxUniqueInvalidHeapTypes> invalidHeapTypes_{};
    size_t invalidHeapTypeCount_ = 0;
};

} // namespace pc_compat
