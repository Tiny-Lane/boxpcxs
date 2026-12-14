"""Unified JSON and Markdown report generator for BoxPCXS test runs."""
from __future__ import annotations

import argparse
import csv
import json
import statistics
import sys
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from collectors.telemetry_fields import parse_telemetry_text  # noqa: E402
from collectors.timeline import read_memory_timeline, read_telemetry_timeline  # noqa: E402
from validators.validate_run import (  # noqa: E402
    compare_with_baseline,
    extract_stage_timings,
    parse_kv_fields,
    read_text,
)

RUN_STAGES = ("pc", "xbox-cold", "prewarm", "gfx-prewarm", "xbox-warm")
FENCE = chr(96) * 3
TICK = chr(96)


def read_json(path: Path) -> Any:
    return json.loads(read_text(path)) if path.is_file() else None


def collect_stage_report(root: Path, name: str) -> dict[str, Any]:
    d = root / name
    proc = read_json(d / "process-result.json")
    if proc is None:
        return {"status": "not_run"}

    stdout_logs = sorted(d.glob("*.stdout.txt"))
    raw = "\n".join(read_text(p) for p in stdout_logs)
    verdict_text = read_text(d / "verdict.txt").strip()
    verdict = int(verdict_text) if verdict_text else int(proc["exit_code"])
    validation = read_json(d / "validation.json")
    structured = read_json(d / "result.json")

    out: dict[str, Any] = {
        "status": "pass" if verdict == 0 else "fail",
        "process": proc,
        "verdict": verdict,
        "validation": validation,
        "structured_result": structured,
        "checks": {},
        "bcpack": [],
        "allocations": [],
        "captures": [],
        "errors": [],
    }

    frames: list[dict[str, Any]] = []
    for line in raw.splitlines():
        if line.startswith("FRAME "):
            try:
                frames.append({"frame": int(line.split()[1]), **parse_kv_fields(line)})
            except (ValueError, IndexError):
                continue
        elif line.split(maxsplit=1) and line.split(maxsplit=1)[0].rstrip(":").isupper() and parse_kv_fields(line):
            out["checks"][line.split()[0]] = parse_kv_fields(line)
        elif line.startswith("BCPACK "):
            out["bcpack"].append(parse_kv_fields(line))
        elif line.startswith("MEM_ALLOC "):
            out["allocations"].append(parse_kv_fields(line))
        elif line.startswith("CAPTURE "):
            out["captures"].append(parse_kv_fields(line))
        elif line.startswith(("ERROR ", "FAIL ")):
            out["errors"].append(line)

    for p in d.glob("*.stderr.txt"):
        out["errors"].extend(x for x in read_text(p).splitlines() if x.startswith(("FAIL ", "ERROR ")))
    if validation and validation.get("reasons"):
        for r in validation["reasons"]:
            if r not in out["errors"]:
                out["errors"].append(r)

    out["recorded_frames"] = len(frames)
    if frames:
        fieldnames: list[str] = []
        for row in frames:
            for k in row:
                if k not in fieldnames:
                    fieldnames.append(k)
        with (d / "frames.csv").open("w", newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, fieldnames=fieldnames)
            writer.writeheader()
            writer.writerows(frames)

    target = proc.get("target_pid")
    filtered = [s for s in read_memory_timeline(d) if target is not None and s.get("pid") == target]
    out["memory"] = {"samples": len(filtered), "pid": target}
    if filtered:
        for key in ("working_set_bytes", "private_bytes", "virtual_bytes"):
            out["memory"]["peak_" + key] = max((x[key] for x in filtered if key in x), default=None)
        out["memory"]["last_cpu_ms"] = filtered[-1].get("cpu_ms")

    out["hooks"] = []
    for line in read_text(d / "hook.txt").splitlines():
        parts = line.split(maxsplit=3)
        if len(parts) >= 3:
            out["hooks"].append({"event": parts[2], **parse_kv_fields(line)})

    out["audit_csv"] = {}
    for p in d.glob("hook.txt.*.csv"):
        with p.open(encoding="utf-8", newline="") as f:
            out["audit_csv"][p.name] = sum(1 for _ in csv.DictReader(f))

    out["telemetry_snapshots"] = sum(1 for _ in read_telemetry_timeline(d))
    out["telemetry"] = parse_telemetry_text(read_text(d / "telemetry.txt"), flat=True)
    meta = out["telemetry"].get("telemetry_meta", {})
    if isinstance(meta, list):
        meta = meta[-1] if meta else {}
    out["telemetry_pid_matches"] = None if not meta.get("pid") or not target else meta["pid"] == target
    out["artifacts"] = sorted(p.name for p in d.iterdir() if p.is_file())
    return out


def generate_report(run_dir: Path, baseline_dir: Path | None = None) -> dict[str, Any]:
    scenario = parse_kv_fields(read_text(run_dir / "scenario.txt"))
    metadata = read_json(run_dir / "run-metadata.json") or {}
    binary_hashes = read_json(run_dir / "binary-hashes.json")
    runs = {name: collect_stage_report(run_dir, name) for name in RUN_STAGES}
    image = read_json(run_dir / "image-comparison.json")
    for stage_report in runs.values():
        structured = stage_report.get("structured_result") or {}
        workload = structured.get("workload")
        if isinstance(workload, dict):
            scenario["workload"] = workload
            break

    baseline_cmp = None
    if baseline_dir is not None:
        base_report = read_json(baseline_dir / "report.json")
        if base_report is not None:
            baseline_cmp = compare_with_baseline(
                {"scenario": scenario, "runs": runs},
                base_report,
                stage="xbox-warm",
            )
            baseline_cmp["baseline_dir"] = str(baseline_dir)

    data: dict[str, Any] = {
        "schema_version": 1,
        "scenario": scenario,
        "metadata": metadata,
        "binary_hashes": binary_hashes,
        "runs": runs,
        "image_comparison": image,
        "baseline_comparison": baseline_cmp,
    }
    (run_dir / "report.json").write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")

    title = metadata.get("target_name") or "BoxPCXS Test Run"
    lines = [
        f"# {title} — recorded run",
        "",
        read_text(run_dir / "scenario.txt").strip(),
        "",
    ]
    if metadata:
        prov = metadata.get("git") or {}
        rt_git = prov.get("runtime") or {}
        tg_git = prov.get("target") or {}
        lines.append(
            f"Profile: {TICK}{metadata.get('profile', 'unknown')}{TICK} | "
            f"Runtime Git: {TICK}{rt_git.get('sha', 'unknown')}{TICK} (dirty={rt_git.get('dirty')}) | "
            f"Target Git: {TICK}{tg_git.get('sha', 'unknown')}{TICK} (dirty={tg_git.get('dirty')})"
        )
        lines.append("")

    lines += [
        "| Run | Exit | Frames | Presents | Median ms | Record ms | Compute ms | Submit ms | Peak private MiB | Telemetry |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for name, r in runs.items():
        if r["status"] == "not_run":
            lines.append(f"| {name} | not run | — | — | — | — | — | — | — | — |")
            continue
        pres = r["checks"].get("PRESENT_CHECK", {})
        sr = r.get("structured_result") or {}
        timing = extract_stage_timings(r)
        presents = sr.get("presents", pres.get("presents", 0))
        peak = r["memory"].get("peak_private_bytes")
        mem = f"{peak / 1048576:.1f}" if peak is not None else "—"
        rendered_timings = " | ".join(
            str(timing[key]) if timing[key] is not None else "—"
            for key in ("median_ms", "record_avg_ms", "compute_avg_ms", "submit_avg_ms")
        )
        lines.append(
            f"| {name} | {r['verdict']} | {r['recorded_frames']} | {presents} | "
            f"{rendered_timings} | {mem} | {r['telemetry_snapshots']} |"
        )

    lines += ["", "## Correctness and diagnostics"]
    for name, r in runs.items():
        if r["status"] == "not_run":
            continue
        lines += ["", f"### {name}"]
        if r.get("validation"):
            v = r["validation"]
            lines.append(f"- Validation: passed={v.get('passed')} source={v.get('result_source')}")
        structured = r.get("structured_result") or {}
        for group_name in ("checks", "workload", "timing"):
            values = structured.get(group_name)
            if not isinstance(values, dict) or not values:
                continue
            lines += ["", f"**{group_name.title()}**", "", "| Field | Value |", "|---|---|"]
            for key, value in values.items():
                rendered_value = json.dumps(value, ensure_ascii=True, sort_keys=True) if isinstance(value, (dict, list)) else str(value)
                lines.append(f"| {key} | {rendered_value} |")
        for key, value in r["checks"].items():
            lines.append(f"- {key}: {value}")
        for h in r["hooks"]:
            lines.append(f"- Hook: {h['event']} { {k: v for k, v in h.items() if k not in ('event', 'qpc', 'freq')} }")
        for e in r["errors"]:
            lines.append(f"- ERROR: {e}")
        if r["telemetry"]:
            lines.append(f"- Runtime telemetry captured; PID match: {r['telemetry_pid_matches']}.")
            meta = r["telemetry"].get("telemetry_meta") or {}
            if isinstance(meta, list):
                meta = meta[-1]
            profile_disabled = meta.get("phase_profile_enabled") == 0
            if profile_disabled:
                lines.append("- Phase profile instrumentation disabled.")
            for section in (
                "phase_profile",
                "compute_subphase",
                "uma_buffer_refresh",
                "raw_descriptor_work",
                "arena_refresh_telemetry",
                "descriptor_pool_telemetry",
                "translated_3d_diag",
                "recording_workload",
                "a06_maint_pass",
                "compute_prewarm",
                "graphics_prewarm",
                "pso_pipeline_telemetry",
                "frame_stats_all",
                "frame_stats_3d",
                "frame_stats_3d_wait",
                "vram_snapshot",
            ):
                if profile_disabled and section in ("phase_profile", "compute_subphase"):
                    continue
                if section in r["telemetry"]:
                    sec = r["telemetry"][section]
                    if isinstance(sec, list):
                        sec = sec[-1]
                    fields_out = {k: v for k, v in sec.items() if k != "_raw"}
                    lines.append(f"- {section}: {fields_out}")
        else:
            lines.append("- No runtime telemetry snapshot (unavailable; not interpreted as zero activity).")

    if baseline_cmp:
        lines += ["", "## Baseline performance comparison (xbox-warm)", ""]
        if not baseline_cmp["comparable"]:
            lines.append(f"WARNING: Baseline configuration mismatch: {baseline_cmp['mismatches']}")
            lines.append("")
        lines += ["| Metric | Baseline | Current | Delta | Delta % |", "|---|---:|---:|---:|---:|"]
        for metric, info in baseline_cmp["metrics"].items():
            if info["baseline"] is None and info["current"] is None:
                continue
            pct = f"{info['pct']:+.2f}%" if info["pct"] is not None else "—"
            lines.append(f"| {metric} | {info['baseline']} | {info['current']} | {info['delta']} | {pct} |")

    if image:
        lines += ["", "## Final image comparison", "", f"{FENCE}json", json.dumps(image, indent=2), FENCE]

    lines += [
        "",
        "Memory values are sampled title process counters (after PID discovery), not physical Xbox memory or total GPU residency. "
        "Capture/warmup frames are excluded from timing statistics. Per-frame fence wait is not pure GPU time. "
        "Missing records are marked unavailable, never assumed zero.",
        "",
    ]
    (run_dir / "report.md").write_text("\n".join(lines), encoding="utf-8")
    print(f"REPORT {run_dir / 'report.md'}")
    return data


def summarize_repeats(run_dirs: list[Path], out_dir: Path) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    series: dict[str, list[float]] = {
        "median_ms": [],
        "p95_ms": [],
        "record_avg_ms": [],
        "compute_avg_ms": [],
        "graphics_avg_ms": [],
        "submit_avg_ms": [],
    }
    run_records: list[dict[str, Any]] = []
    for d in run_dirs:
        rep = read_json(d / "report.json")
        if not rep:
            continue
        warm = (rep.get("runs") or {}).get("xbox-warm") or {}
        timing = extract_stage_timings(warm)
        rec = {
            "dir": str(d),
            "verdict": warm.get("verdict"),
            **{key: timing[key] for key in series},
        }
        run_records.append(rec)
        for k in series:
            if isinstance(rec.get(k), (int, float)):
                series[k].append(float(rec[k]))

    summary: dict[str, Any] = {"repeats": len(run_dirs), "runs": run_records, "aggregate": {}}
    for k, vals in series.items():
        if not vals:
            continue
        summary["aggregate"][k] = {
            "median": round(statistics.median(vals), 4),
            "min": round(min(vals), 4),
            "max": round(max(vals), 4),
            "spread": round(max(vals) - min(vals), 4),
        }
    (out_dir / "repeat-summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return summary


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate unified BoxPCXS test reports.")
    parser.add_argument("run_dir", nargs="?", help="Single result directory to report.")
    parser.add_argument("--baseline", help="Optional baseline result directory for xbox-warm comparison.")
    parser.add_argument("--summarize-repeats", nargs="+", help="Aggregate multiple repeat run directories.")
    parser.add_argument("--out", help="Output directory for --summarize-repeats.")
    args = parser.parse_args(argv)

    if args.summarize_repeats:
        out_dir = Path(args.out) if args.out else Path(args.summarize_repeats[0]).parent
        summary = summarize_repeats([Path(p) for p in args.summarize_repeats], out_dir)
        print(json.dumps(summary["aggregate"], indent=2))
        return 0
    if not args.run_dir:
        parser.error("run_dir is required unless --summarize-repeats is specified")
    generate_report(Path(args.run_dir), Path(args.baseline) if args.baseline else None)
    return 0


if __name__ == "__main__":
    sys.exit(main())
