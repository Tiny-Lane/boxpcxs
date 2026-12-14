"""Structured result, stdout fallback, runtime telemetry parsing, and baseline comparison."""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from collectors.telemetry_fields import parse_report_scalar

KV = re.compile(r"([A-Za-z_][\w]*)=([^\s]+)")


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8-sig", errors="replace") if path.is_file() else ""


def parse_kv_fields(line: str) -> dict[str, Any]:
    return {k: parse_report_scalar(v) for k, v in KV.findall(line)}


def validate_structured_result(
    result_data: dict[str, Any],
    expected_frames: int | None = None,
    require_present: bool = False,
    min_presents: int | None = None,
    stage_dir: Path | None = None,
    expected_scenario: str | None = None,
    expected_dispatches: int | None = None,
    expected_checks: dict[str, int] | None = None,
) -> tuple[bool, list[str]]:
    errors: list[str] = []
    if result_data.get("schema_version") != 1:
        errors.append(f"Unsupported result schema_version: {result_data.get('schema_version')}")
    if result_data.get("status") != "completed":
        errors.append(f"Target reported non-completed status: {result_data.get('status')}")
    frames = result_data.get("frames")
    if expected_frames is not None and frames != expected_frames:
        errors.append(f"Frame count mismatch: expected={expected_frames} actual={frames}")
    if expected_scenario is not None and result_data.get("scenario") != expected_scenario:
        errors.append(f"Scenario mismatch: expected={expected_scenario} actual={result_data.get('scenario')}")
    if expected_dispatches is not None and result_data.get("dispatches") != expected_dispatches:
        errors.append(f"Dispatch count mismatch: expected={expected_dispatches} actual={result_data.get('dispatches')}")
    checks = result_data.get("checks")
    if not isinstance(checks, dict):
        errors.append("Missing structured checks object")
    else:
        for key, expected in (expected_checks or {}).items():
            if key not in checks:
                errors.append(f"Missing required check field: {key}")
            elif type(checks[key]) is not type(expected) or checks[key] != expected:
                errors.append(f"GPU validation failed: {key}={checks[key]}, expected={expected}")
        non_sky = checks.get("non_sky_pixels")
        if non_sky is not None and non_sky < 1000:
            errors.append(f"Rendered image appears blank: non_sky_pixels={non_sky}")
    if require_present:
        presents = result_data.get("presents", 0)
        minimum = min_presents if min_presents is not None else (expected_frames if expected_frames is not None else 1)
        if result_data.get("present") is not True or type(presents) is not int or presents < minimum:
            errors.append(f"Foreground present count mismatch: minimum={minimum} actual={presents}")
    if stage_dir is not None:
        artifacts = result_data.get("artifacts") or {}
        final_frame = artifacts.get("final_frame", "frame.bmp")
        if final_frame and not (stage_dir / final_frame).is_file():
            errors.append(f"Missing declared final_frame artifact: {final_frame}")
    return (len(errors) == 0), errors


def validate_stage_outputs(
    stage_dir: Path,
    stage_name: str,
    process_exit_code: int,
    expected_frames: int | None = None,
    require_present: bool = False,
    min_presents: int | None = None,
    require_frame_bmp: bool = True,
    hook_log_path: Path | None = None,
    required_hook_patterns: list[str] | None = None,
    display_probe: bool = False,
    display_hook_pattern: str | None = None,
    streaming_hook: bool = False,
    streaming_hook_pattern: str | None = None,
    expected_scenario: str | None = None,
    expected_dispatches: int | None = None,
    expected_checks: dict[str, int] | None = None,
) -> dict[str, Any]:
    reasons: list[str] = []
    if process_exit_code != 0:
        reasons.append(f"Process exited with code {process_exit_code}")

    if hook_log_path is not None and stage_name in ("xbox-cold", "xbox-warm"):
        hook_text = read_text(hook_log_path)
        for pat in required_hook_patterns or []:
            if not re.search(pat, hook_text):
                reasons.append(f"Missing hook lifecycle pattern: {pat}")
        if display_probe and display_hook_pattern and not re.search(display_hook_pattern, hook_text):
            reasons.append("Display probe hook was not exercised cleanly")
        if streaming_hook and streaming_hook_pattern and not re.search(streaming_hook_pattern, hook_text):
            reasons.append("Streaming hook globals were not published")

    result_path = stage_dir / "result.json"
    result_source = "missing"
    structured: dict[str, Any] | None = None
    if result_path.is_file():
        try:
            structured = json.loads(read_text(result_path))
            result_source = "structured_json"
            ok, errs = validate_structured_result(
                structured,
                expected_frames=expected_frames,
                require_present=require_present,
                min_presents=min_presents,
                stage_dir=stage_dir if require_frame_bmp else None,
                expected_scenario=expected_scenario,
                expected_dispatches=expected_dispatches,
                expected_checks=expected_checks,
            )
            if not ok:
                reasons.extend(errs)
        except Exception as exc:
            reasons.append(f"Malformed result.json: {exc}")
    else:
        # Legacy stdout fallback for older target binaries.
        stdout_text = "\n".join(read_text(p) for p in sorted(stage_dir.glob("*.stdout.txt")))
        if expected_checks is not None:
            reasons.append("Missing structured result required by manifest")
        if stdout_text:
            result_source = "stdout_legacy"
            if expected_frames is not None and not re.search(rf"(?m)^RESULT frames={expected_frames}\b", stdout_text):
                reasons.append(f"Missing RESULT frames={expected_frames} line in stdout")
            if expected_scenario is not None:
                scenario_fields = next(
                    (parse_kv_fields(line) for line in stdout_text.splitlines()
                     if "scenario" in parse_kv_fields(line) or "mode" in parse_kv_fields(line)),
                    {},
                )
                actual_scenario = scenario_fields.get("scenario", scenario_fields.get("mode"))
                if actual_scenario != expected_scenario:
                    reasons.append(f"Scenario mismatch: expected={expected_scenario} actual={actual_scenario}")
            if expected_dispatches is not None:
                result_fields = next(
                    (parse_kv_fields(line) for line in stdout_text.splitlines() if line.startswith("RESULT ")),
                    {},
                )
                if result_fields.get("dispatches") != expected_dispatches:
                    reasons.append(
                        f"Dispatch count mismatch: expected={expected_dispatches} actual={result_fields.get('dispatches')}"
                    )
            if require_present:
                minimum = min_presents if min_presents is not None else (expected_frames if expected_frames is not None else 1)
                present_match = re.search(r"(?m)^PRESENT_CHECK\b.*?\bpresents=(\d+)\b", stdout_text)
                if present_match is None or int(present_match.group(1)) < minimum:
                    reasons.append(f"Missing PRESENT_CHECK with at least {minimum} presents in stdout")
        else:
            reasons.append("Missing both result.json and stdout output")

    if require_frame_bmp and not (stage_dir / "frame.bmp").is_file():
        reasons.append("Missing frame.bmp")

    verdict = 0 if (process_exit_code == 0 and not reasons) else (process_exit_code if process_exit_code != 0 else 1)
    return {
        "verdict": verdict,
        "passed": verdict == 0,
        "result_source": result_source,
        "structured_result": structured,
        "reasons": reasons,
    }


def extract_stage_timings(run: dict[str, Any]) -> dict[str, float | int | None]:
    checks = run.get("checks") or {}
    res = checks.get("RESULT") or {}
    phase = checks.get("PHASE") or {}
    structured = run.get("structured_result") or {}
    timing = structured.get("timing") or {}
    # Structured timing is authoritative. Archived stdout supplies missing fields.
    return {
        key: timing[key] if timing.get(key) is not None else stdout.get(key)
        for stdout, keys in (
            (res, ("median_ms", "p95_ms", "record_avg_ms", "submit_avg_ms")),
            (phase, ("compute_avg_ms", "graphics_avg_ms", "gpu_exec_avg_ms")),
        )
        for key in keys
    }


def _extract_perf_metrics(report_data: dict[str, Any], stage: str = "xbox-warm") -> dict[str, float | int | None]:
    run = (report_data.get("runs") or {}).get(stage) or {}
    tel = run.get("telemetry") or {}
    meta = tel.get("telemetry_meta") or {}
    if isinstance(meta, list):
        meta = meta[-1]
    measured = meta.get("phase_profile_enabled") != 0
    pp = (tel.get("phase_profile") or {}) if measured else {}
    sub = (tel.get("compute_subphase") or {}) if measured else {}
    uma = tel.get("uma_buffer_refresh") or {}
    mem = run.get("memory") or {}
    peak_priv = mem.get("peak_private_bytes")
    return {
        **extract_stage_timings(run),
        "compute_cpu_ms": pp.get("compute"),
        "udResolve_ms": sub.get("udResolve"),
        "tblUma_ms": sub.get("tblUma"),
        "matDirty_ms": sub.get("matDirty"),
        "uavShadow_ms": sub.get("uavShadow"),
        "slotMem_ms": sub.get("slotMem"),
        "nativeRec_ms": sub.get("nativeRec"),
        "tbl_scans": uma.get("tbl.scans"),
        "tableOpt_memo": uma.get("tableOpt.memo"),
        "peak_private_mib": round(peak_priv / 1048576.0, 2) if peak_priv is not None else None,
    }


def compare_with_baseline(
    current: dict[str, Any],
    baseline: dict[str, Any],
    stage: str = "xbox-warm",
) -> dict[str, Any]:
    cur_sc = current.get("scenario") or {}
    base_sc = baseline.get("scenario") or {}
    mismatches: list[str] = []
    unknown: list[str] = []
    config_keys = (
        "profile",
        "mode",
        "api_probe",
        "frames",
        "dispatches",
        "present",
        "console",
        "uma_initial_common",
        "reflection_disabled",
        "streaming",
        "display_probe",
        "trace",
        "debug",
        "memory_audit_disabled",
        "capture_every",
    )
    for key in config_keys:
        if key not in cur_sc or key not in base_sc:
            unknown.append(key)
        elif cur_sc[key] != base_sc[key]:
            mismatches.append(f"{key}: current={cur_sc[key]} vs baseline={base_sc[key]}")

    cur_workload = cur_sc.get("workload")
    base_workload = base_sc.get("workload")
    if cur_workload is not None or base_workload is not None:
        if not isinstance(cur_workload, dict) or not isinstance(base_workload, dict):
            unknown.append("workload")
        elif cur_workload != base_workload:
            mismatches.append(f"workload: current={cur_workload} vs baseline={base_workload}")

    cur_m = _extract_perf_metrics(current, stage)
    base_m = _extract_perf_metrics(baseline, stage)
    deltas: dict[str, Any] = {}
    for k, cv in cur_m.items():
        bv = base_m.get(k)
        if cv is None or bv is None:
            deltas[k] = {"baseline": bv, "current": cv, "delta": None, "pct": None}
            continue
        diff = cv - bv
        pct = (diff / bv * 100.0) if bv != 0 else None
        deltas[k] = {
            "baseline": bv,
            "current": cv,
            "delta": round(diff, 4) if isinstance(diff, float) else diff,
            "pct": round(pct, 2) if pct is not None else None,
        }
    return {
        "stage": stage,
        "comparable": not mismatches and not unknown,
        "mismatches": mismatches + [f"unknown configuration field: {key}" for key in unknown],
        "unknown": unknown,
        "metrics": deltas,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Validate one BoxPCXS stage directory.")
    parser.add_argument("--stage-dir", required=True)
    parser.add_argument("--stage-name", required=True)
    parser.add_argument("--exit-code", type=int, required=True)
    parser.add_argument("--expected-frames", type=int, default=None)
    parser.add_argument("--require-present", action="store_true")
    parser.add_argument("--min-presents", type=int, default=None)
    parser.add_argument("--expected-scenario")
    parser.add_argument("--expected-dispatches", type=int)
    parser.add_argument("--expected-checks-json")
    parser.add_argument("--no-require-frame-bmp", action="store_true")
    parser.add_argument("--hook-log", default=None)
    parser.add_argument("--hook-pattern", action="append", default=[])
    parser.add_argument("--display-probe", action="store_true")
    parser.add_argument("--display-hook-pattern", default=None)
    parser.add_argument("--streaming-hook", action="store_true")
    parser.add_argument("--streaming-hook-pattern", default=None)
    args = parser.parse_args(argv)

    stage_dir = Path(args.stage_dir)
    res = validate_stage_outputs(
        stage_dir=stage_dir,
        stage_name=args.stage_name,
        process_exit_code=args.exit_code,
        expected_frames=args.expected_frames,
        require_present=args.require_present,
        min_presents=args.min_presents,
        require_frame_bmp=not args.no_require_frame_bmp,
        hook_log_path=Path(args.hook_log) if args.hook_log else None,
        required_hook_patterns=args.hook_pattern,
        display_probe=args.display_probe,
        display_hook_pattern=args.display_hook_pattern,
        streaming_hook=args.streaming_hook,
        streaming_hook_pattern=args.streaming_hook_pattern,
        expected_scenario=args.expected_scenario,
        expected_dispatches=args.expected_dispatches,
        expected_checks=json.loads(args.expected_checks_json) if args.expected_checks_json else None,
    )
    (stage_dir / "validation.json").write_text(json.dumps(res, indent=2) + "\n", encoding="utf-8")
    (stage_dir / "verdict.txt").write_text(f"{res['verdict']}\n", encoding="ascii")
    if res["reasons"]:
        for r in res["reasons"]:
            print(f"VALIDATION[{args.stage_name}]: {r}")
    return int(res["verdict"])


if __name__ == "__main__":
    sys.exit(main())
