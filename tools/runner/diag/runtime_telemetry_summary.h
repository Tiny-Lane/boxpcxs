#pragma once

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <ostream>
#include <string>
#include <string_view>

namespace runtime_telemetry {

struct AudioCounters {
    std::uint64_t totalLines{};
    std::uint64_t acpHalLines{};
    std::uint64_t xapuLines{};
    std::uint64_t chadLines{};
    std::uint64_t acpHalCreate{};
    std::uint64_t acpHalConnect{};
    std::uint64_t acpHalSubmit{};
    std::uint64_t apuAlloc{};
    std::uint64_t xapuConnect{};
    std::uint64_t xapuEnqueue{};
    std::uint64_t xapuDequeue{};
    std::uint64_t chadConnect{};
    std::uint64_t chadActivate{};
    std::uint64_t chadDeactivate{};
    std::uint64_t chadDisconnect{};
    std::uint64_t chadSubmit{};
    std::uint64_t maxAcpHalSampledCount{};
    std::uint64_t maxXapuSampledCount{};
    std::uint64_t maxChadSampledCount{};
};

struct ClzeroCounters {
    bool hotpatchInstalled{};
    bool vehArmed{};
    std::uint64_t hotpatchLines{};
    std::uint64_t vehArmedLines{};
    std::uint64_t vehHits{};
    std::uint64_t vehMaxSampledHits{};
    std::wstring hotpatchIsa;
    std::wstring hotpatchDetail;
    std::uint64_t runnerEmulated{};
    std::uint64_t runnerLinesCleared{};
    std::uint64_t runnerVehForwarded{};

    std::uint64_t VehEffectiveMaxHits() const noexcept {
        return (std::max)(vehHits, vehMaxSampledHits);
    }
};

inline bool Contains(std::wstring_view haystack, std::wstring_view needle) noexcept {
    return haystack.find(needle) != std::wstring_view::npos;
}

inline bool ParseDecimalAfter(std::wstring_view text, std::wstring_view key, std::uint64_t& value) noexcept {
    const auto pos = text.find(key);
    if (pos == std::wstring_view::npos) return false;
    size_t index = pos + key.size();
    if (index >= text.size() || text[index] < L'0' || text[index] > L'9') return false;
    std::uint64_t parsed{};
    while (index < text.size() && text[index] >= L'0' && text[index] <= L'9') {
        const auto digit = static_cast<std::uint64_t>(text[index] - L'0');
        if (parsed > (UINT64_MAX - digit) / 10u) return false;
        parsed = parsed * 10u + digit;
        ++index;
    }
    value = parsed;
    return true;
}

inline bool IsClzeroDelimiter(wchar_t ch) noexcept {
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' ||
           ch == L':' || ch == L'(' || ch == L',' || ch == L';';
}

inline bool HasPrefixedStatus(std::wstring_view text, std::wstring_view prefix, size_t& afterPos) noexcept {
    const auto pos = text.find(prefix);
    if (pos == std::wstring_view::npos) return false;
    const size_t end = pos + prefix.size();
    if (end < text.size() && !IsClzeroDelimiter(text[end])) return false;
    afterPos = end;
    return true;
}

inline std::wstring SanitizeClzeroDetail(std::wstring_view raw) {
    size_t start = 0;
    while (start < raw.size() &&
           (raw[start] == L' ' || raw[start] == L'\t' || raw[start] == L'\r' ||
            raw[start] == L'\n' || raw[start] == L':')) {
        ++start;
    }
    size_t end = raw.size();
    while (end > start &&
           (raw[end - 1] == L' ' || raw[end - 1] == L'\t' || raw[end - 1] == L'\r' || raw[end - 1] == L'\n')) {
        --end;
    }
    std::wstring out;
    out.reserve((std::min)(end - start, size_t{160u}));
    bool prevSpace = false;
    for (size_t i = start; i < end && out.size() < 160u; ++i) {
        wchar_t ch = raw[i];
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') {
            if (!prevSpace && !out.empty()) out.push_back(L' ');
            prevSpace = true;
            continue;
        }
        prevSpace = false;
        if (ch == L'"') ch = L'\'';
        out.push_back(ch);
    }
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out;
}

inline bool ParseTokenAfter(std::wstring_view text, std::wstring_view key, std::wstring& value) {
    size_t search = 0;
    while (search < text.size()) {
        const auto pos = text.find(key, search);
        if (pos == std::wstring_view::npos) return false;
        if (pos > 0u) {
            const wchar_t prev = text[pos - 1u];
            if (prev != L' ' && prev != L'\t' && prev != L'(' && prev != L'[' && prev != L',' && prev != L';') {
                search = pos + 1u;
                continue;
            }
        }
        size_t i = pos + key.size();
        const size_t begin = i;
        while (i < text.size()) {
            const wchar_t ch = text[i];
            if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' ||
                ch == L')' || ch == L']' || ch == L',' || ch == L';' || ch == L'"') {
                break;
            }
            ++i;
        }
        if (i == begin) return false;
        value.assign(text.substr(begin, i - begin));
        return true;
    }
    return false;
}

inline void WriteFileGraphicsSummary(std::wostream& log, std::wstring_view text) {
    // Use cumulative counters published by the runtime. Debug strings sample calls and
    // can be suppressed entirely, so their frequency cannot measure recorded work.
    bool wroteCounter = false;
    const auto appendSection = [&](std::wstring_view prefix, std::initializer_list<std::wstring_view> keys) {
        const auto start = text.rfind(prefix);
        if (start == std::wstring_view::npos) return;
        const auto body = text.substr(start + prefix.size());
        const auto newline = body.find(L'\n');
        if (newline == std::wstring_view::npos) return; // The 64 KiB read can cut a line.
        const auto row = body.substr(0, newline);
        std::wstring value;
        for (const auto key : keys) {
            if (!ParseTokenAfter(row, key, value) || value.find_first_not_of(L"0123456789") != std::wstring::npos) {
                continue;
            }
            if (!wroteCounter) log << L"TELEMETRY_GRAPHICS";
            wroteCounter = true;
            log << L' ' << key << value;
        }
    };
    appendSection(L"[pc_compat][frame_stats_all] ", {L"presents="});
    appendSection(L"[pc_compat][cmdlist_counters] ", {L"closes=", L"close_fail=", L"rec_fail="});
    appendSection(L"[pc_compat][recording_workload] ",
                  {L"nativeGfxDirect=", L"nativeCsTotal=", L"nativeGfxIndirectChunks=", L"nativeCsIndirectChunks="});
    if (wroteCounter) log << L'\n';
}

inline std::wstring InferHotpatchIsa(std::wstring_view detail) {
    std::wstring isa;
    if (ParseTokenAfter(detail, L"isa=", isa) || ParseTokenAfter(detail, L"ISA=", isa) ||
        ParseTokenAfter(detail, L"mode=", isa)) {
        return isa;
    }
    std::wstring lower;
    lower.reserve(detail.size());
    for (wchar_t ch : detail) {
        if (ch >= L'A' && ch <= L'Z') lower.push_back(static_cast<wchar_t>(ch - L'A' + L'a'));
        else lower.push_back(ch);
    }
    constexpr std::wstring_view kKnownIsas[] = {
        L"avx512", L"avx2", L"avx", L"sse2", L"erms", L"rep_stosb", L"stosb", L"scalar"
    };
    for (const auto candidate : kKnownIsas) {
        if (lower.find(candidate) != std::wstring::npos) {
            return std::wstring(candidate);
        }
    }
    return {};
}


class Tracker {
public:
    void ObserveDebugString(std::wstring_view line) {
        if (Contains(line, L"[pc_compat] CPU_COMPAT ")) {
            size_t afterPos{};
            if (Contains(line, L"[pc_compat] CPU_COMPAT CLZERO_HOTPATCH")) {
                ++clzero_.hotpatchLines;
                if (HasPrefixedStatus(line, L"[pc_compat] CPU_COMPAT CLZERO_HOTPATCH installed", afterPos)) {
                    clzero_.hotpatchInstalled = true;
                    const auto detail = SanitizeClzeroDetail(line.substr(afterPos));
                    if (!detail.empty()) {
                        clzero_.hotpatchDetail = detail;
                        const auto isa = InferHotpatchIsa(detail);
                        if (!isa.empty()) clzero_.hotpatchIsa = isa;
                    }
                }
            } else if (HasPrefixedStatus(line, L"[pc_compat] CPU_COMPAT CLZERO_VEH armed", afterPos)) {
                clzero_.vehArmed = true;
                ++clzero_.vehArmedLines;
            } else if (HasPrefixedStatus(line, L"[pc_compat] CPU_COMPAT CLZERO_VEH hit", afterPos)) {
                ++clzero_.vehHits;
                std::uint64_t sampledCount{};
                // boxpcxs/cpu_isa_compat emits total=<N> on CLZERO_VEH hit lines.
                if (ParseDecimalAfter(line, L"total=", sampledCount) ||
                    ParseDecimalAfter(line, L"count=", sampledCount) ||
                    ParseDecimalAfter(line, L"hits=", sampledCount)) {
                    clzero_.vehMaxSampledHits = (std::max)(clzero_.vehMaxSampledHits, sampledCount);
                }
            }
            return;
        }

        if (Contains(line, L"[pc_compat] AUDIO ")) {
            ++audio_.totalLines;
            std::uint64_t sampledCount{};
            const bool hasCount = ParseDecimalAfter(line, L"count=", sampledCount);
            if (Contains(line, L"[pc_compat] AUDIO AcpHal.dll ")) {
                ++audio_.acpHalLines;
                if (hasCount) audio_.maxAcpHalSampledCount = (std::max)(audio_.maxAcpHalSampledCount, sampledCount);
                if (Contains(line, L"AcpHalCreate ") && !Contains(line, L"phase=created")) ++audio_.acpHalCreate;
                if (Contains(line, L"::Connect ")) ++audio_.acpHalConnect;
                if (Contains(line, L"::SubmitCommand ")) ++audio_.acpHalSubmit;
                if (Contains(line, L"ApuAlloc ") || Contains(line, L"ApuCreateHeap ")) ++audio_.apuAlloc;
            } else if (Contains(line, L"[pc_compat] AUDIO xapu.dll ")) {
                ++audio_.xapuLines;
                if (hasCount) audio_.maxXapuSampledCount = (std::max)(audio_.maxXapuSampledCount, sampledCount);
                if (Contains(line, L"XApuConnect ") && !Contains(line, L"phase=created")) ++audio_.xapuConnect;
                if (Contains(line, L"XApuEnqueueCommand ")) ++audio_.xapuEnqueue;
                if (Contains(line, L"XApuDequeueResult ")) ++audio_.xapuDequeue;
            } else if (Contains(line, L"[pc_compat] AUDIO chad.dll ")) {
                ++audio_.chadLines;
                if (hasCount) audio_.maxChadSampledCount = (std::max)(audio_.maxChadSampledCount, sampledCount);
                if (Contains(line, L"XDspConnectWithMaximumStreamLimit ") && !Contains(line, L"phase=created")) {
                    ++audio_.chadConnect;
                }
                if (Contains(line, L"XDspActivate ")) ++audio_.chadActivate;
                if (Contains(line, L"XDspDeactivate ")) ++audio_.chadDeactivate;
                if (Contains(line, L"XDspDisconnect ")) ++audio_.chadDisconnect;
                if (Contains(line, L"XDspSubmitCommand ")) {
                    ++audio_.chadSubmit;
                }
            }
            return;
        }

    }

    void RecordRunnerClzeroEmulated(std::uint64_t linesCleared) noexcept {
        ++clzero_.runnerEmulated;
        clzero_.runnerLinesCleared += linesCleared;
    }
    void RecordRunnerClzeroVehForwarded() noexcept {
        ++clzero_.runnerVehForwarded;
    }

    const AudioCounters& Audio() const noexcept { return audio_; }
    const ClzeroCounters& Clzero() const noexcept { return clzero_; }

    void WriteSummary(std::wostream& log) const {
        log << std::dec;
        log << L"RUNTIME_COUNTERS audio"
            << L" lines=" << audio_.totalLines
            << L" acphal_lines=" << audio_.acpHalLines
            << L" acphal_max_count=" << audio_.maxAcpHalSampledCount
            << L" acphal_create=" << audio_.acpHalCreate
            << L" acphal_connect=" << audio_.acpHalConnect
            << L" acphal_submit=" << audio_.acpHalSubmit
            << L" apu_alloc=" << audio_.apuAlloc
            << L" xapu_lines=" << audio_.xapuLines
            << L" xapu_max_count=" << audio_.maxXapuSampledCount
            << L" xapu_connect=" << audio_.xapuConnect
            << L" xapu_enqueue=" << audio_.xapuEnqueue
            << L" xapu_dequeue=" << audio_.xapuDequeue
            << L" chad_lines=" << audio_.chadLines
            << L" chad_max_count=" << audio_.maxChadSampledCount
            << L" chad_connect=" << audio_.chadConnect
            << L" chad_activate=" << audio_.chadActivate
            << L" chad_deactivate=" << audio_.chadDeactivate
            << L" chad_disconnect=" << audio_.chadDisconnect
            << L" chad_submit=" << audio_.chadSubmit
            << L'\n';

        log << L"RUNTIME_COUNTERS clzero"
            << L" hotpatch=" << (clzero_.hotpatchInstalled ? L"yes" : L"no")
            << L" isa=" << (clzero_.hotpatchIsa.empty() ? L"none" : clzero_.hotpatchIsa)
            << L" veh_armed=" << (clzero_.vehArmed ? L"yes" : L"no")
            << L" veh_hits=" << clzero_.vehHits
            << L" veh_max_count=" << clzero_.VehEffectiveMaxHits()
            << L" runner_emulated=" << clzero_.runnerEmulated
            << L" runner_lines_cleared=" << clzero_.runnerLinesCleared
            << L" runner_veh_forwarded=" << clzero_.runnerVehForwarded;
        if (clzero_.hotpatchDetail.empty()) {
            log << L" detail=none\n";
        } else {
            log << L" detail=\"" << clzero_.hotpatchDetail << L"\"\n";
        }

    }

private:
    AudioCounters audio_{};
    ClzeroCounters clzero_{};
};

} // namespace runtime_telemetry
