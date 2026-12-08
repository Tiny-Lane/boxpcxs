#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pc_compat::test_runner {

enum class CaseOutcome : uint8_t {
    Pass = 0u,
    Fail = 1u,
    Skip = 2u,
    Blocked = 3u,
};

inline const char* CaseOutcomeName(CaseOutcome outcome) noexcept
{
    switch (outcome) {
    case CaseOutcome::Pass:    return "PASS";
    case CaseOutcome::Fail:    return "FAIL";
    case CaseOutcome::Skip:    return "SKIP";
    case CaseOutcome::Blocked: return "BLOCKED";
    default:                   return "FAIL";
    }
}

struct CaseResult {
    CaseOutcome outcome = CaseOutcome::Pass;
    std::string reason;

    static CaseResult Pass(std::string detail = {})
    {
        return CaseResult{CaseOutcome::Pass, std::move(detail)};
    }
    static CaseResult Fail(std::string detail = {})
    {
        return CaseResult{CaseOutcome::Fail, std::move(detail)};
    }
    static CaseResult Skip(std::string detail = {})
    {
        return CaseResult{CaseOutcome::Skip, std::move(detail)};
    }
    static CaseResult Blocked(std::string detail = {})
    {
        return CaseResult{CaseOutcome::Blocked, std::move(detail)};
    }
};

enum DepFlags : uint32_t {
    kDepNone  = 0u,
    kDepCpu   = 0u,
    kDepGpu   = 1u << 0u,
    kDepXmem  = 1u << 1u,
    kDepSdk   = 1u << 2u,
    kDepDll   = 1u << 3u,
    kDepHwOpt = 1u << 4u,
};

inline std::string FormatDeps(uint32_t deps)
{
    if (deps == kDepNone) return "cpu";
    std::string out;
    auto append = [&](const char* tok) {
        if (!out.empty()) out.push_back('+');
        out.append(tok);
    };
    if ((deps & kDepGpu) != 0u) append("gpu");
    if ((deps & kDepXmem) != 0u) append("xmem");
    if ((deps & kDepSdk) != 0u) append("sdk");
    if ((deps & kDepDll) != 0u) append("dll");
    if ((deps & kDepHwOpt) != 0u) append("hw_opt");
    return out.empty() ? std::string("cpu") : out;
}

inline std::string SanitizeSingleLine(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '\r' || c == '\n' || c == '\t') {
            out.push_back(' ');
        } else if (static_cast<unsigned char>(c) >= 0x20u &&
                   static_cast<unsigned char>(c) <= 0x7Eu) {
            out.push_back(c);
        } else {
            out.push_back('?');
        }
    }
    return out;
}

inline std::string WideToUtf8(std::wstring_view w)
{
    std::string out;
    out.reserve(w.size());
    for (size_t i = 0u; i < w.size(); ++i) {
        uint32_t cp = static_cast<uint32_t>(w[i]);
        if (cp >= 0xD800u && cp <= 0xDBFFu && (i + 1u) < w.size()) {
            const uint32_t lo = static_cast<uint32_t>(w[i + 1u]);
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10u) | (lo - 0xDC00u));
                ++i;
            }
        }
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

inline std::wstring Utf8ToWide(std::string_view s)
{
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0u;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0u;
        if (b0 < 0x80u) {
            cp = b0;
            ++i;
        } else if ((b0 & 0xE0u) == 0xC0u && (i + 1u) < s.size()) {
            cp = ((b0 & 0x1Fu) << 6u) | (static_cast<unsigned char>(s[i + 1u]) & 0x3Fu);
            i += 2u;
        } else if ((b0 & 0xF0u) == 0xE0u && (i + 2u) < s.size()) {
            cp = ((b0 & 0x0Fu) << 12u) |
                 ((static_cast<unsigned char>(s[i + 1u]) & 0x3Fu) << 6u) |
                 (static_cast<unsigned char>(s[i + 2u]) & 0x3Fu);
            i += 3u;
        } else if ((b0 & 0xF8u) == 0xF0u && (i + 3u) < s.size()) {
            cp = ((b0 & 0x07u) << 18u) |
                 ((static_cast<unsigned char>(s[i + 1u]) & 0x3Fu) << 12u) |
                 ((static_cast<unsigned char>(s[i + 2u]) & 0x3Fu) << 6u) |
                 (static_cast<unsigned char>(s[i + 3u]) & 0x3Fu);
            i += 4u;
        } else {
            cp = static_cast<uint32_t>('?');
            ++i;
        }
        if (cp <= 0xFFFFu) {
            out.push_back(static_cast<wchar_t>(cp));
        } else {
            cp -= 0x10000u;
            out.push_back(static_cast<wchar_t>(0xD800u + (cp >> 10u)));
            out.push_back(static_cast<wchar_t>(0xDC00u + (cp & 0x3FFu)));
        }
    }
    return out;
}

struct RunOptions {
    bool listOnly = false;
    bool showHelp = false;
    bool requireAll = false;
    bool requireGpu = false;
    bool requireXmem = false;
    bool requireSdk = false;
    bool requireHwOpt = false;
    bool explicitCaseSelection = false;
    std::string xmemPath;
    std::vector<std::string> selectedCases;
    std::vector<std::string> selectedGroups;
    std::vector<std::string> activeLegacyFlags;
    std::vector<std::string> positionalArgs;

    [[nodiscard]] bool HasLegacyFlag(std::string_view flag) const noexcept
    {
        for (const auto& f : activeLegacyFlags) {
            if (f == flag) return true;
        }
        return false;
    }
};

struct CaseContext {
    const RunOptions* options = nullptr;
    const char* caseId = nullptr;
    uint32_t deps = kDepNone;
    bool mandatory = false;
    bool requireGpu = false;
    bool requireXmem = false;
    bool requireSdk = false;
    bool requireHwOpt = false;
    void* userData = nullptr;
};

struct CaseSpec {
    const char* id = nullptr;
    const char* group = "default";
    const char* extraGroups = nullptr; // optional comma-separated group names
    uint32_t deps = kDepNone;
    bool defaultRun = true;
    bool mandatory = false;
    bool excludeFromAllGroup = false; // e.g. strict-subset legacy case
    const char* description = "";
    std::function<CaseResult(const CaseContext&)> run;
};

struct LegacyFlagSpec {
    const char* flag = nullptr;        // e.g. "--physical-layout-submission"
    const char* targetCases = nullptr; // comma-separated case IDs (nullptr = pure option toggle)
    const char* targetGroup = nullptr; // optional group alias
    bool impliesRequireGpu = false;
    bool impliesRequireXmem = false;
    bool impliesRequireSdk = false;
    bool impliesRequireHwOpt = false;
    const char* description = "";
};

struct RunnerConfig {
    const char* suiteName = "d3d12_xs_test";
    bool acceptXmemFlag = false;
    bool acceptPositionalXmem = false;
    bool acceptRequireInPlaceHw = false;
    std::vector<LegacyFlagSpec> legacyFlags;
    void* userData = nullptr;
    std::function<CaseResult(const RunOptions&, uint32_t selectedDepsMask, const std::vector<size_t>& selectedIndices)> beforeRun;
    std::function<CaseResult(const CaseSpec&, const RunOptions&)> beforeEachCase;
    std::function<CaseResult(const RunOptions&)> afterRun;
};

namespace detail {

inline void SplitCommaTokens(const char* csv, std::vector<std::string>& out)
{
    if (!csv || csv[0] == '\0') return;
    std::string_view view(csv);
    size_t start = 0u;
    while (start <= view.size()) {
        const size_t comma = view.find(',', start);
        const size_t len = (comma == std::string_view::npos) ? (view.size() - start) : (comma - start);
        std::string_view tok = view.substr(start, len);
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.remove_prefix(1u);
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.remove_suffix(1u);
        if (!tok.empty()) out.emplace_back(tok);
        if (comma == std::string_view::npos) break;
        start = comma + 1u;
    }
}

inline bool MatchesGroupToken(const CaseSpec& spec, std::string_view token) noexcept
{
    if (token == "all") return !spec.excludeFromAllGroup;
    if (token == "default") return spec.defaultRun;
    if (spec.group && token == spec.group) return true;
    if (spec.extraGroups && spec.extraGroups[0] != '\0') {
        std::string_view view(spec.extraGroups);
        size_t start = 0u;
        while (start <= view.size()) {
            const size_t comma = view.find(',', start);
            const size_t len = (comma == std::string_view::npos) ? (view.size() - start) : (comma - start);
            std::string_view tok = view.substr(start, len);
            while (!tok.empty() && tok.front() == ' ') tok.remove_prefix(1u);
            while (!tok.empty() && tok.back() == ' ') tok.remove_suffix(1u);
            if (!tok.empty() && tok == token) return true;
            if (comma == std::string_view::npos) break;
            start = comma + 1u;
        }
    }
    if (token == "cpu") return spec.deps == kDepCpu;
    if (token == "gpu") return (spec.deps & kDepGpu) != 0u;
    if (token == "xmem") return (spec.deps & kDepXmem) != 0u;
    if (token == "sdk") return (spec.deps & kDepSdk) != 0u;
    if (token == "dll") return (spec.deps & kDepDll) != 0u;
    if (token == "hw_opt") return (spec.deps & kDepHwOpt) != 0u;
    return false;
}

inline void PrintUsage(const RunnerConfig& cfg, FILE* stream) noexcept
{
    const char* name = (cfg.suiteName && cfg.suiteName[0] != '\0') ? cfg.suiteName : "test";
    std::fprintf(stream,
        "Usage: %s%s [--list] [--help] [--case <id>] [--group <name|all|default>]\n"
        "       [--require] [--require-gpu] [--require-xmem] [--require-sdk]%s%s\n",
        name,
        cfg.acceptPositionalXmem ? " [xmem.dll]" : "",
        cfg.acceptXmemFlag ? " [--xmem <path>]" : "",
        cfg.acceptRequireInPlaceHw ? " [--require-inplace-hw]" : "");
    if (!cfg.legacyFlags.empty()) {
        std::fprintf(stream, "Legacy/suite flags:");
        for (const auto& lf : cfg.legacyFlags) {
            if (lf.flag) std::fprintf(stream, " %s", lf.flag);
        }
        std::fprintf(stream, "\n");
    }
}

inline int RunSuiteArgs(
    const RunnerConfig& cfg,
    const std::vector<CaseSpec>& cases,
    const std::vector<std::string>& args)
{
    RunOptions opts{};
    bool positionalXmemUsed = false;

    for (size_t i = 0u; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--list") {
            opts.listOnly = true;
        } else if (arg == "--help" || arg == "-h") {
            opts.showHelp = true;
        } else if (arg == "--require") {
            opts.requireAll = true;
            opts.requireGpu = true;
            opts.requireXmem = true;
            opts.requireSdk = true;
        } else if (arg == "--require-gpu") {
            opts.requireGpu = true;
        } else if (arg == "--require-xmem") {
            opts.requireXmem = true;
        } else if (arg == "--require-sdk") {
            opts.requireSdk = true;
        } else if (cfg.acceptRequireInPlaceHw && arg == "--require-inplace-hw") {
            opts.requireHwOpt = true;
        } else if (arg == "--case") {
            if ((i + 1u) >= args.size() || args[i + 1u].empty()) {
                std::fprintf(stderr, "error: --case requires a non-empty case id\n");
                PrintUsage(cfg, stderr);
                return 2;
            }
            opts.selectedCases.push_back(args[++i]);
            opts.explicitCaseSelection = true;
        } else if (arg.rfind("--case=", 0u) == 0u) {
            const std::string val = arg.substr(7u);
            if (val.empty()) {
                std::fprintf(stderr, "error: --case= requires a non-empty case id\n");
                PrintUsage(cfg, stderr);
                return 2;
            }
            opts.selectedCases.push_back(val);
            opts.explicitCaseSelection = true;
        } else if (arg == "--group") {
            if ((i + 1u) >= args.size() || args[i + 1u].empty()) {
                std::fprintf(stderr, "error: --group requires a non-empty group name\n");
                PrintUsage(cfg, stderr);
                return 2;
            }
            opts.selectedGroups.push_back(args[++i]);
        } else if (arg.rfind("--group=", 0u) == 0u) {
            const std::string val = arg.substr(8u);
            if (val.empty()) {
                std::fprintf(stderr, "error: --group= requires a non-empty group name\n");
                PrintUsage(cfg, stderr);
                return 2;
            }
            opts.selectedGroups.push_back(val);
        } else if (cfg.acceptXmemFlag && arg == "--xmem") {
            if ((i + 1u) >= args.size() || args[i + 1u].empty()) {
                std::fprintf(stderr, "error: --xmem requires a DLL path\n");
                PrintUsage(cfg, stderr);
                return 2;
            }
            opts.xmemPath = args[++i];
        } else if (cfg.acceptXmemFlag && arg.rfind("--xmem=", 0u) == 0u) {
            const std::string val = arg.substr(7u);
            if (val.empty()) {
                std::fprintf(stderr, "error: --xmem= requires a non-empty DLL path\n");
                PrintUsage(cfg, stderr);
                return 2;
            }
            opts.xmemPath = val;
        } else {
            bool matchedLegacy = false;
            for (const auto& lf : cfg.legacyFlags) {
                if (lf.flag && arg == lf.flag) {
                    matchedLegacy = true;
                    opts.activeLegacyFlags.push_back(arg);
                    if (lf.impliesRequireGpu) opts.requireGpu = true;
                    if (lf.impliesRequireXmem) opts.requireXmem = true;
                    if (lf.impliesRequireSdk) opts.requireSdk = true;
                    if (lf.impliesRequireHwOpt) opts.requireHwOpt = true;
                    if (lf.targetCases && lf.targetCases[0] != '\0') {
                        SplitCommaTokens(lf.targetCases, opts.selectedCases);
                        opts.explicitCaseSelection = true;
                    }
                    if (lf.targetGroup && lf.targetGroup[0] != '\0') {
                        opts.selectedGroups.emplace_back(lf.targetGroup);
                    }
                    break;
                }
            }
            if (matchedLegacy) continue;

            if (cfg.acceptPositionalXmem && !arg.empty() && arg[0] != '-' &&
                !positionalXmemUsed && opts.xmemPath.empty()) {
                opts.xmemPath = arg;
                opts.positionalArgs.push_back(arg);
                positionalXmemUsed = true;
                continue;
            }

            std::fprintf(stderr, "error: unknown argument '%s'\n", arg.c_str());
            PrintUsage(cfg, stderr);
            return 2;
        }
    }

    if (opts.showHelp) {
        PrintUsage(cfg, stdout);
        return 0;
    }

    if (opts.listOnly) {
        for (const auto& c : cases) {
            const std::string depsStr = FormatDeps(c.deps);
            std::printf("CASE_LIST: id=%s group=%s deps=%s default=%d mandatory=%d desc=%s\n",
                c.id ? c.id : "",
                c.group ? c.group : "default",
                depsStr.c_str(),
                c.defaultRun ? 1 : 0,
                c.mandatory ? 1 : 0,
                SanitizeSingleLine(c.description ? c.description : "").c_str());
        }
        std::printf("TOTAL_CASES=%zu\n", cases.size());
        return 0;
    }

    // Validate duplicate IDs in registry defensively.
    for (size_t i = 0u; i < cases.size(); ++i) {
        if (!cases[i].id || cases[i].id[0] == '\0' || !cases[i].run) {
            std::fprintf(stderr, "error: invalid case entry at index %zu\n", i);
            return 1;
        }
    }

    // Build deduplicated selection bitmask in canonical registry order.
    const bool unfiltered = opts.selectedCases.empty() && opts.selectedGroups.empty();
    std::vector<bool> mask(cases.size(), false);
    if (unfiltered) {
        for (size_t i = 0u; i < cases.size(); ++i) {
            if (cases[i].defaultRun) mask[i] = true;
        }
    }

    for (const auto& cid : opts.selectedCases) {
        bool found = false;
        for (size_t i = 0u; i < cases.size(); ++i) {
            if (cid == cases[i].id) {
                mask[i] = true;
                found = true;
            }
        }
        if (!found) {
            std::fprintf(stderr, "error: unknown --case '%s' (use --list to inspect cases)\n", cid.c_str());
            return 2;
        }
    }

    for (const auto& grp : opts.selectedGroups) {
        bool found = false;
        for (size_t i = 0u; i < cases.size(); ++i) {
            if (MatchesGroupToken(cases[i], grp)) {
                mask[i] = true;
                found = true;
            }
        }
        if (!found) {
            std::fprintf(stderr, "error: unknown or empty --group '%s' (use --list to inspect groups)\n", grp.c_str());
            return 2;
        }
    }

    std::vector<size_t> selectedIndices;
    uint32_t selectedDepsMask = kDepNone;
    for (size_t i = 0u; i < cases.size(); ++i) {
        if (mask[i]) {
            selectedIndices.push_back(i);
            selectedDepsMask |= cases[i].deps;
        }
    }

    const char* suiteName = (cfg.suiteName && cfg.suiteName[0] != '\0') ? cfg.suiteName : "test";
    if (selectedIndices.empty()) {
        std::fprintf(stderr, "error: 0 test cases selected in %s\n", suiteName);
        std::printf("SUMMARY: suite=%s executed=0 pass=0 fail=1 skip=0 blocked=0 mandatory_skip=0 total_ms=0.00\n",
            suiteName);
        return 1;
    }

    const auto suiteStart = std::chrono::steady_clock::now();

    if (cfg.beforeRun) {
        const CaseResult setup = cfg.beforeRun(opts, selectedDepsMask, selectedIndices);
        if (setup.outcome != CaseOutcome::Pass) {
            const double totalMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - suiteStart).count();
            const std::string cleanReason = SanitizeSingleLine(setup.reason);
            const char* outName = CaseOutcomeName(setup.outcome);
            std::fprintf(stderr, "[%s] %s fixture setup: %s\n",
                outName, suiteName, cleanReason.empty() ? "setup failed" : cleanReason.c_str());
            std::printf("CASE_RESULT: id=__fixture_setup__ outcome=%s mandatory=1 deps=%s ms=%.2f reason=%s\n",
                outName, FormatDeps(selectedDepsMask).c_str(), totalMs,
                cleanReason.empty() ? "setup_failed" : cleanReason.c_str());
            const int failCnt = (setup.outcome == CaseOutcome::Blocked) ? 0 : 1;
            const int blockedCnt = (setup.outcome == CaseOutcome::Blocked) ? 1 : 0;
            std::printf("SUMMARY: suite=%s executed=0 pass=0 fail=%d skip=0 blocked=%d mandatory_skip=0 total_ms=%.2f\n",
                suiteName, failCnt, blockedCnt, totalMs);
            return 1;
        }
    }

    int passCount = 0;
    int failCount = 0;
    int skipCount = 0;
    int blockedCount = 0;
    int mandatorySkipCount = 0;

    for (size_t idx : selectedIndices) {
        const CaseSpec& spec = cases[idx];
        const std::string depsStr = FormatDeps(spec.deps);
        const bool reqGpu = opts.requireGpu || ((spec.deps & kDepGpu) != 0u && (spec.mandatory || opts.requireAll || opts.explicitCaseSelection));
        const bool reqXmem = opts.requireXmem || ((spec.deps & kDepXmem) != 0u && (spec.mandatory || opts.requireAll || opts.explicitCaseSelection));
        const bool reqSdk = opts.requireSdk || ((spec.deps & kDepSdk) != 0u && (spec.mandatory || opts.requireAll || opts.explicitCaseSelection));
        const bool reqHwOpt = opts.requireHwOpt || ((spec.deps & kDepHwOpt) != 0u && (spec.mandatory || opts.requireAll || opts.explicitCaseSelection));
        const bool effectiveMandatory =
            spec.mandatory ||
            opts.requireAll ||
            opts.explicitCaseSelection ||
            ((spec.deps & kDepGpu) != 0u && opts.requireGpu) ||
            ((spec.deps & kDepXmem) != 0u && opts.requireXmem) ||
            ((spec.deps & kDepSdk) != 0u && opts.requireSdk) ||
            ((spec.deps & kDepHwOpt) != 0u && opts.requireHwOpt);

        if (cfg.beforeEachCase) {
            const CaseResult pre = cfg.beforeEachCase(spec, opts);
            if (pre.outcome != CaseOutcome::Pass) {
                const std::string cleanReason = SanitizeSingleLine(pre.reason);
                if (pre.outcome == CaseOutcome::Blocked) {
                    ++blockedCount;
                } else {
                    ++failCount;
                }
                std::fprintf(stderr, "[%s] %s (beforeEachCase): %s\n",
                    CaseOutcomeName(pre.outcome), spec.id, cleanReason.c_str());
                std::printf("CASE_RESULT: id=%s outcome=%s mandatory=%d deps=%s ms=0.00 reason=%s\n",
                    spec.id, CaseOutcomeName(pre.outcome), effectiveMandatory ? 1 : 0,
                    depsStr.c_str(), cleanReason.c_str());
                continue;
            }
        }

        CaseContext ctx{};
        ctx.options = &opts;
        ctx.caseId = spec.id;
        ctx.deps = spec.deps;
        ctx.mandatory = effectiveMandatory;
        ctx.requireGpu = reqGpu;
        ctx.requireXmem = reqXmem;
        ctx.requireSdk = reqSdk;
        ctx.requireHwOpt = reqHwOpt;
        ctx.userData = cfg.userData;

        const auto t0 = std::chrono::steady_clock::now();
        CaseResult res = spec.run(ctx);
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();

        if (res.outcome == CaseOutcome::Skip && effectiveMandatory) {
            ++mandatorySkipCount;
            res.outcome = CaseOutcome::Fail;
            res.reason = res.reason.empty()
                ? std::string("mandatory case skipped")
                : (std::string("mandatory skip: ") + res.reason);
        }

        const std::string cleanReason = SanitizeSingleLine(res.reason);
        const char* outName = CaseOutcomeName(res.outcome);

        switch (res.outcome) {
        case CaseOutcome::Pass:
            ++passCount;
            std::printf("[PASS] %s (%.2f ms)\n", spec.id, ms);
            break;
        case CaseOutcome::Skip:
            ++skipCount;
            std::printf("[SKIP] %s (%.2f ms): %s\n", spec.id, ms, cleanReason.c_str());
            break;
        case CaseOutcome::Blocked:
            ++blockedCount;
            std::fprintf(stderr, "[BLOCKED] %s (%.2f ms): %s\n", spec.id, ms, cleanReason.c_str());
            break;
        case CaseOutcome::Fail:
        default:
            ++failCount;
            std::fprintf(stderr, "[FAIL] %s (%.2f ms): %s\n",
                spec.id, ms, cleanReason.empty() ? "assertion failed" : cleanReason.c_str());
            break;
        }

        std::printf("CASE_RESULT: id=%s outcome=%s mandatory=%d deps=%s ms=%.2f reason=%s\n",
            spec.id, outName, effectiveMandatory ? 1 : 0, depsStr.c_str(), ms,
            cleanReason.c_str());
    }

    if (cfg.afterRun) {
        const CaseResult teardown = cfg.afterRun(opts);
        if (teardown.outcome != CaseOutcome::Pass) {
            const std::string cleanReason = SanitizeSingleLine(teardown.reason);
            const char* outName = CaseOutcomeName(teardown.outcome);
            if (teardown.outcome == CaseOutcome::Blocked) {
                ++blockedCount;
            } else {
                ++failCount;
            }
            std::fprintf(stderr, "[%s] %s fixture teardown: %s\n",
                outName, suiteName, cleanReason.c_str());
            std::printf("CASE_RESULT: id=__fixture_teardown__ outcome=%s mandatory=1 deps=%s ms=0.00 reason=%s\n",
                outName, FormatDeps(selectedDepsMask).c_str(), cleanReason.c_str());
        }
    }

    const double totalMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - suiteStart).count();
    const int executedCount = passCount + failCount + skipCount + blockedCount;
    std::printf("SUMMARY: suite=%s executed=%d pass=%d fail=%d skip=%d blocked=%d mandatory_skip=%d total_ms=%.2f\n",
        suiteName, executedCount, passCount, failCount, skipCount, blockedCount, mandatorySkipCount, totalMs);

    if (failCount > 0 || blockedCount > 0 || mandatorySkipCount > 0 || executedCount == 0) {
        return 1;
    }
    return 0;
}

} // namespace detail

inline int RunSuite(
    const RunnerConfig& cfg,
    const std::vector<CaseSpec>& cases,
    int argc,
    char** argv)
{
    std::vector<std::string> args;
    if (argc > 1 && argv != nullptr) {
        args.reserve(static_cast<size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            args.emplace_back(argv[i] ? argv[i] : "");
        }
    }
    return detail::RunSuiteArgs(cfg, cases, args);
}

inline int RunSuiteWide(
    const RunnerConfig& cfg,
    const std::vector<CaseSpec>& cases,
    int argc,
    wchar_t** argv)
{
    std::vector<std::string> args;
    if (argc > 1 && argv != nullptr) {
        args.reserve(static_cast<size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            args.push_back(WideToUtf8(argv[i] ? std::wstring_view(argv[i]) : std::wstring_view{}));
        }
    }
    return detail::RunSuiteArgs(cfg, cases, args);
}

} // namespace pc_compat::test_runner
