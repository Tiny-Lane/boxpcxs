#!/usr/bin/env python3
"""Parse and report BoxPCXS passive-playtest telemetry."""

from __future__ import annotations

import datetime as dt
import json
import math
from pathlib import Path
import re
import statistics
import sys
from typing import Any, Dict, List, Optional, TextIO, Tuple

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from collectors.telemetry_fields import (
    TELEMETRY_SECTION,
    parse_telemetry_fields,
    parse_telemetry_text,
)
from collectors.timeline import BYTES_PER_MIB, read_memory_timeline, read_telemetry_timeline

try:
    from PIL import Image
except ImportError:  # pragma: no cover
    Image = None  # type: ignore[assignment]


def _probe_non_solid(img: "Image.Image") -> bool:
    """Require local contrast across multiple interior image tiles."""
    w, h = img.size
    if w < 64 or h < 64:
        return False
    sample = img.crop((w // 20, h * 3 // 10, w * 19 // 20, h * 4 // 5))
    sample = sample.convert("RGB").resize((96, 48), Image.Resampling.BOX)
    rgb = sample.tobytes()
    pixels = list(zip(rgb[0::3], rgb[1::3], rgb[2::3]))
    detail_tiles = 0
    for ty in range(4):
        for tx in range(8):
            edges = 0
            for y in range(ty * 12, (ty + 1) * 12 - 1):
                for x in range(tx * 12, (tx + 1) * 12 - 1):
                    index = y * 96 + x
                    pixel = pixels[index]
                    if any(
                        max(abs(pixel[channel] - pixels[neighbor][channel]) for channel in range(3)) >= 12
                        for neighbor in (index + 1, index + 96)
                    ):
                        edges += 1
            if edges >= 8:
                detail_tiles += 1
    return detail_tiles >= 5


# Telemetry, VRAM, report parsing & post-run analyzer
# ---------------------------------------------------------------------------

_EXEC_LISTS_SUBPHASE_SPECS: Tuple[Tuple[str, Tuple[str, ...]], ...] = (
    ("execPrep", ("execPrep", "prep", "exec_prep")),
    ("execActiveStatus", ("execActiveStatus", "activeStatus", "exec_active_status", "active_status")),
    ("execCollect", ("execCollect", "collect", "exec_collect")),
    ("execLockWait", ("execLockWait", "lockWait", "exec_lock_wait", "lock_wait")),
    ("execNativeDriver", ("execNativeDriver", "nativeDriver", "exec_native_driver", "native_driver")),
    (
        "execTimestampPublish",
        ("execTimestampPublish", "timestampPublish", "exec_timestamp_publish", "timestamp_publish"),
    ),
    (
        "execDeferredCompletion",
        ("execDeferredCompletion", "deferredCompletion", "exec_deferred_completion", "deferred_completion"),
    ),
    ("execRetireDestroy", ("execRetireDestroy", "retireDestroy", "exec_retire_destroy", "retire_destroy")),
    ("execSignal", ("execSignal", "signal", "exec_signal")),
    # The native timers deduct crossQueue, slotUpload and the UMA prologue
    # from their enclosing phases. Mirror sync is included in prep and inline
    # retire is included in retireDestroy.
    ("execRetireHandoff", ("handoff",)),
    ("execSubmitFenceWait", ("submitFenceWait",)),
    ("execCrossQueue", ("execCrossQueue", "crossQueue", "exec_cross_queue", "cross_queue")),
    ("execSlotUpload", ("execSlotUpload", "slotUpload", "exec_slot_upload", "slot_upload")),
    ("execUmaPrologue", ("umaPrologue",)),
    ("execSubmitResidual", ("submitResidual",)),
    ("execPostTrack", ("postTrack",)),
    ("execPostValue", ("postValue",)),
    ("execPostDescriptor", ("postDescriptor",)),
    ("execPostCleanup", ("postCleanup",)),
)

_EXEC_LISTS_SUBPHASES: Tuple[str, ...] = tuple(spec[0] for spec in _EXEC_LISTS_SUBPHASE_SPECS)
_EXEC_LISTS_SUBPHASE_ALIASES: Dict[str, Tuple[str, ...]] = {
    canon: aliases for canon, aliases in _EXEC_LISTS_SUBPHASE_SPECS
}
_EXEC_FAILED_ALIASES: Tuple[str, ...] = ("execFailed", "failed", "exec_failed")

_EXEC_SUBPHASE_SECTIONS = (
    "phase_profile_exec",
    "phase_profile_exec_detail",
    "phase_profile_ext",
    "phase_profile",
)

_UNMATCHED_BREAKDOWN_SPECS: Tuple[Tuple[str, Tuple[str, ...]], ...] = (
    ("unmA_noFb", ("unmA_noFb", "unm_a_no_fb")),
    ("unmA_noCh", ("unmA_noCh", "unm_a_no_ch")),
    ("unmA_tagMiss", ("unmA_tagMiss", "unm_a_tag_miss")),
    ("unmBCD_noInst", ("unmBCD_noInst", "unm_bcd_no_inst")),
    ("unmBCD_noRaw", ("unmBCD_noRaw", "unm_bcd_no_raw")),
)

_UNMATCHED_SECTIONS = (
    "scene3d_counters",
)

_UMA_MATERIAL_SPECS: Tuple[Tuple[str, Tuple[str, ...]], ...] = (
    ("lazyMaterialized", ("lazyMaterialized", "lazy_materialized")),
    ("asyncDetileSubmitted", ("asyncDetileSubmitted", "async_detile_submitted")),
    ("asyncDetileCompleted", ("asyncDetileCompleted", "async_detile_completed")),
)

_UMA_MATERIAL_SECTIONS = (
    "uma_material_telemetry",
    "vram_snapshot",
    "scene3d_counters",
)

_VRAM_MB_FIELDS = (
    "dxgiLocalUsageMB",
    "dxgiLocalBudgetMB",
    "dxgiNonLocalUsageMB",
    "dxgiNonLocalBudgetMB",
    "srvTexMB",
    "umaL1MB",
    "umaL0MB",
    "internalL1MB",
    "stagingMB",
)


def _first_numeric(kv: Dict[str, Any], keys: Tuple[str, ...]) -> Optional[float]:
    for key in keys:
        val = kv.get(key)
        if isinstance(val, (int, float)) and not isinstance(val, bool):
            return float(val)
    return None


def _first_int(kv: Dict[str, Any], keys: Tuple[str, ...]) -> Optional[int]:
    for key in keys:
        val = kv.get(key)
        if isinstance(val, (int, float)) and not isinstance(val, bool):
            return int(val)
    return None


def _normalize_vram_kv(kv: Dict[str, Any]) -> Optional[Dict[str, Any]]:
    """Normalize raw [pc_compat][vram] / [vram_stats] / [vram_snapshot] kv dict."""
    if not isinstance(kv, dict) or not kv:
        return None
    sample: Dict[str, Any] = {
        "dxgiLocalUsageMB": _first_numeric(
            kv,
            (
                "dxgiLocalUsageMB",
                "dxgiLocalUsageMB_mb",
                "dxgiLocal_usage_mb",
                "dxgiLocalUsage_mb",
                "dxgiLocalUsage",
                "dxgi_local_usage_mb",
            ),
        ),
        "dxgiLocalBudgetMB": _first_numeric(
            kv,
            (
                "dxgiLocalBudgetMB",
                "dxgiLocalBudgetMB_mb",
                "dxgiLocal_budget_mb",
                "dxgiLocalBudget_mb",
                "dxgiLocalBudget",
                "dxgi_local_budget_mb",
            ),
        ),
        "dxgiNonLocalUsageMB": _first_numeric(
            kv,
            (
                "dxgiNonLocalUsageMB",
                "dxgiNonLocalUsageMB_mb",
                "dxgiNonLocal_usage_mb",
                "dxgiNonLocalUsage_mb",
                "dxgiNonLocalUsage",
                "dxgi_nonlocal_usage_mb",
            ),
        ),
        "dxgiNonLocalBudgetMB": _first_numeric(
            kv,
            (
                "dxgiNonLocalBudgetMB",
                "dxgiNonLocalBudgetMB_mb",
                "dxgiNonLocal_budget_mb",
                "dxgiNonLocalBudget_mb",
                "dxgiNonLocalBudget",
                "dxgi_nonlocal_budget_mb",
            ),
        ),
        "srvTexMB": _first_numeric(
            kv,
            ("srvTexMB", "srvTexMB_mb", "srvTex_mb", "srvTex", "srv_tex_mb"),
        ),
        "umaL1MB": _first_numeric(
            kv,
            ("umaL1MB", "umaL1MB_mb", "umaL1_mb", "umaL1", "L1_mb", "L1", "uma_l1_mb"),
        ),
        "umaL0MB": _first_numeric(
            kv,
            ("umaL0MB", "umaL0MB_mb", "umaL0_mb", "umaL0", "L0_mb", "L0", "uma_l0_mb"),
        ),
        "internalL1MB": _first_numeric(
            kv,
            ("internalL1MB", "internalL1MB_mb", "internalL1_mb", "internalL1", "internal_l1_mb"),
        ),
        "stagingMB": _first_numeric(
            kv,
            (
                "stagingMB",
                "stagingMB_mb",
                "staging_mb",
                "staging",
                "stagingL0MB",
                "stagingL0MB_mb",
                "stagingL0_mb",
                "stagingL0",
                "staging_l0_mb",
            ),
        ),
        "reclaims": _first_int(kv, ("reclaims", "reclaimTriggers", "reclaim_triggers")),
    }
    if any(sample[k] is not None for k in _VRAM_MB_FIELDS) or sample["reclaims"] is not None:
        mode_val = kv.get("mode")
        if isinstance(mode_val, str) and mode_val:
            sample["mode"] = mode_val
        return sample
    return None


def _extract_vram_samples_from_texts(texts: List[str]) -> List[Dict[str, Any]]:
    samples: List[Dict[str, Any]] = []
    for text in texts:
        if not text:
            continue
        for raw_line in text.splitlines():
            if "[pc_compat][vram" not in raw_line:
                continue
            idx = raw_line.find("[pc_compat][vram")
            m = TELEMETRY_SECTION.match(raw_line[idx:].strip())
            if not m:
                continue
            if m.group(1) not in ("vram", "vram_stats", "vram_snapshot"):
                continue
            norm = _normalize_vram_kv(parse_telemetry_fields(m.group(2)))
            if norm is not None:
                samples.append(norm)
    return samples


def _vram_sample_signature(sample: Dict[str, Any]) -> Tuple[Any, ...]:
    return tuple(sample.get(k) for k in (_VRAM_MB_FIELDS + ("reclaims",)))


def _aggregate_vram_samples(
    all_samples: List[Dict[str, Any]],
    samples_3d: List[Dict[str, Any]],
    timeline_sample_count: int = 0,
) -> Tuple[Dict[str, Any], Dict[str, Any]]:
    """Compute backward-compatible vram_peak and full peak/steady_state/latest vram_metrics."""
    def _empty_metrics() -> Dict[str, Any]:
        out: Dict[str, Any] = {k: None for k in _VRAM_MB_FIELDS}
        out["reclaims"] = None
        return out

    peak = _empty_metrics()
    latest = _empty_metrics()
    steady = _empty_metrics()
    mode_val: Optional[str] = None

    for s in all_samples:
        if s.get("mode"):
            mode_val = str(s["mode"])
        for k in _VRAM_MB_FIELDS:
            v = s.get(k)
            if isinstance(v, (int, float)):
                fv = round(float(v), 2)
                peak[k] = fv if peak[k] is None else max(peak[k], fv)
                latest[k] = fv
        rv = s.get("reclaims")
        if isinstance(rv, int):
            peak["reclaims"] = rv if peak["reclaims"] is None else max(peak["reclaims"], rv)
            latest["reclaims"] = rv

    if len(samples_3d) >= 4:
        steady_window = samples_3d[len(samples_3d) // 2 :]
        steady_basis = "3d_latter_half"
    elif samples_3d:
        steady_window = samples_3d
        steady_basis = "3d_all"
    elif len(all_samples) >= 4:
        steady_window = all_samples[len(all_samples) // 2 :]
        steady_basis = "all_latter_half"
    elif all_samples:
        steady_window = all_samples
        steady_basis = "all_samples"
    else:
        steady_window = []
        steady_basis = "none"

    if steady_window:
        for k in _VRAM_MB_FIELDS:
            vals = [float(s[k]) for s in steady_window if isinstance(s.get(k), (int, float))]
            if vals:
                steady[k] = round(float(statistics.median(vals)), 2)
        rvals = [int(s["reclaims"]) for s in steady_window if isinstance(s.get("reclaims"), int)]
        if rvals:
            steady["reclaims"] = rvals[-1]

    steady_summary: Dict[str, Any] = dict(steady)
    steady_summary["sample_count"] = len(steady_window)
    steady_summary["basis"] = steady_basis

    vram_peak: Dict[str, Any] = {
        "samples_found": len(all_samples),
        "dxgi_local_usage_mb": peak["dxgiLocalUsageMB"],
        "dxgi_local_budget_mb": peak["dxgiLocalBudgetMB"],
        "dxgi_nonlocal_usage_mb": peak["dxgiNonLocalUsageMB"],
        "dxgi_nonlocal_budget_mb": peak["dxgiNonLocalBudgetMB"],
        "srv_tex_mb": peak["srvTexMB"],
        "uma_l1_mb": peak["umaL1MB"],
        "uma_l0_mb": peak["umaL0MB"],
        "internal_l1_mb": peak["internalL1MB"],
        "staging_mb": peak["stagingMB"],
        "reclaims": peak["reclaims"],
    }
    vram_metrics: Dict[str, Any] = {
        "samples_found": len(all_samples),
        "timeline_samples": timeline_sample_count,
        "samples_3d": len(samples_3d),
        "mode": mode_val,
        "peak": peak,
        "steady_state": steady_summary,
        "latest": latest,
    }
    return vram_peak, vram_metrics


def summarize_vram_metrics(
    timeline_records: List[Dict[str, Any]],
    texts: List[str],
) -> Tuple[Dict[str, Any], Dict[str, Any]]:
    """Aggregate VRAM peak & steady-state metrics across timeline JSONL and log texts."""
    all_samples: List[Dict[str, Any]] = []
    samples_3d: List[Dict[str, Any]] = []
    timeline_sample_count = 0

    for rec in timeline_records:
        tel = rec.get("telemetry", {})
        if not isinstance(tel, dict):
            continue
        phase_name = str(rec.get("phase", ""))
        f3d = tel.get("frame_stats_3d", {})
        s3d = tel.get("scene3d_counters", {})
        tr_tel = _extract_translated_stats(tel)
        is_3d = (
            phase_name.startswith("3d_")
            or int(f3d.get("frames", 0)) > 0
            or int(s3d.get("gb_draws_total", 0)) > 0
            or int(tr_tel.get("gfxMesh") or 0) > 0
            or int(tr_tel.get("indMesh") or 0) > 0
        )
        raw_list: List[Dict[str, Any]] = []
        if isinstance(tel.get("vram_samples"), list) and tel["vram_samples"]:
            raw_list.extend(x for x in tel["vram_samples"] if isinstance(x, dict))
        elif isinstance(tel.get("vram_snapshot"), dict):
            raw_list.append(tel["vram_snapshot"])
        for raw_kv in raw_list:
            norm = _normalize_vram_kv(raw_kv)
            if norm is not None:
                all_samples.append(norm)
                timeline_sample_count += 1
                if is_3d:
                    samples_3d.append(norm)

    last_tl_sig = _vram_sample_signature(all_samples[-1]) if all_samples else None
    text_samples = _extract_vram_samples_from_texts(texts)
    seen_text_sigs: set[Tuple[Any, ...]] = set()
    if last_tl_sig is not None:
        seen_text_sigs.add(last_tl_sig)
    for idx, norm in enumerate(text_samples):
        sig = _vram_sample_signature(norm)
        if sig in seen_text_sigs and timeline_sample_count > 0:
            continue
        if idx > 0 and all_samples and sig == _vram_sample_signature(all_samples[-1]):
            continue
        seen_text_sigs.add(sig)
        all_samples.append(norm)
        if samples_3d and idx == len(text_samples) - 1:
            # Include final exit snapshot in 3D stream if 3D was already active
            samples_3d.append(norm)

    return _aggregate_vram_samples(
        all_samples,
        samples_3d,
        timeline_sample_count=timeline_sample_count,
    )


def parse_report_text(text: str) -> Dict[str, Any]:
    """Parse launch_diag report.txt for process status, crash indicators, and fallback telemetry."""
    info: Dict[str, Any] = {
        "pid": None,
        "debugger_mode": None,
        "elapsed_ms": None,
        "timed_out": False,
        "stop_requested": False,
        "stop_forced": False,
        "process_stopped": None,
        "exit_code": None,
        "summary_line": None,
        "window_line": None,
        "crashed": False,
        "crash_reasons": [],
        "exit_status": "unknown",
        "embedded_telemetry": None,
    }
    if not text:
        return info

    in_tel = False
    saw_process_exit = False
    tel_lines: List[str] = []
    crash_patterns = [
        "EXCEPTION_ACCESS_VIOLATION",
        "UNHANDLED_EXCEPTION",
        "STATUS_ACCESS_VIOLATION",
        "FATAL_ERROR",
        "CRASH",
        "STACK_OVERFLOW",
        "ILLEGAL_INSTRUCTION",
    ]

    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line == "[IN_PROCESS_TELEMETRY_BEGIN]":
            in_tel = True
            continue
        if line == "[IN_PROCESS_TELEMETRY_END]":
            in_tel = False
            continue
        if in_tel:
            tel_lines.append(line)
            continue

        if line == "[TIMEOUT]":
            info["timed_out"] = True
        elif line == "PROCESS_STOP_REQUESTED":
            info["stop_requested"] = True
        elif line == "PROCESS_STOP_FORCED":
            info["stop_forced"] = True
        elif line.startswith(("PROCESS_STARTED ", "CREATE_PROCESS_DEBUG_EVENT ")):
            m = re.search(r"pid=(\d+)", line)
            if m:
                info["pid"] = int(m.group(1))
        elif line.startswith("PROCESS_EXIT "):
            m = re.match(r"PROCESS_EXIT code=(0x[0-9a-fA-F]+|-?\d+)\b", line)
            if m:
                raw_code = m.group(1)
                info["exit_code"] = int(raw_code, 16) if raw_code.lower().startswith("0x") else int(raw_code)
                saw_process_exit = True
        elif line.startswith("DEBUGGER_MODE "):
            info["debugger_mode"] = line.split(" ", 1)[1].strip()
        elif line.startswith("WINDOW "):
            info["window_line"] = line
        elif line.startswith(("debugger_mode=", "loader_breakpoint=", "process_stopped=")):
            kv = parse_telemetry_fields(line)
            if "debugger_mode" in kv:
                info["debugger_mode"] = kv["debugger_mode"]
            if "elapsed_ms" in kv:
                info["elapsed_ms"] = kv["elapsed_ms"]
            if kv.get("process_stopped") in ("yes", "no"):
                info["process_stopped"] = kv["process_stopped"] == "yes"
        elif line.startswith("SUMMARY "):
            info["summary_line"] = line[len("SUMMARY "):].strip()
            m_exit = re.search(r"exit\s+(0x[0-9a-fA-F]+|-?\d+)\b", line)
            if m_exit:
                raw_code = m_exit.group(1)
                info["exit_code"] = int(raw_code, 16) if raw_code.lower().startswith("0x") else int(raw_code)
            if "timed out" in line.lower():
                info["timed_out"] = True

        upper = line.upper()
        for pat in crash_patterns:
            if pat in upper and not line.startswith("[pc_compat]"):
                info["crash_reasons"].append(line)
                break

    if tel_lines:
        info["embedded_telemetry"] = "\n".join(tel_lines)

    if saw_process_exit and info["process_stopped"] is None:
        info["process_stopped"] = True
    exit_code = info["exit_code"]
    summary_lower = str(info.get("summary_line") or "").lower()
    is_timeout_exit = (
        info["timed_out"]
        and exit_code == 1460
        and ("timed out (no-debugger)" in summary_lower or "timed out" in summary_lower)
    )
    # ERROR_CANCELLED belongs to the explicit stop protocol. The process may
    # have exited via WM_CLOSE or the owned-child termination fallback.
    is_requested_stop = (
        info["stop_requested"] and summary_lower.startswith("stopped") and exit_code in (0, 1223)
    )
    if info["crash_reasons"]:
        info["crashed"] = True
        info["exit_status"] = "crashed"
    elif info["process_stopped"] is False:
        info["exit_status"] = "exit_unconfirmed"
    elif is_requested_stop:
        info["exit_status"] = "stopped_forced" if info["stop_forced"] else "stopped"
    elif exit_code is not None and exit_code != 0 and not is_timeout_exit:
        info["crashed"] = True
        info["crash_reasons"].append(f"non-zero exit code: {exit_code}")
        info["exit_status"] = "crashed"
    elif info["timed_out"] and (exit_code is None or exit_code == 0 or is_timeout_exit):
        info["exit_status"] = "timeout_ok"
    elif exit_code == 0:
        info["exit_status"] = "exited_ok"

    return info


def _classify_live_exit(meta: Dict[str, Any], launcher_pid: int, launcher_code: Optional[int],
                        managed: bool) -> None:
    """Require an exit source tied to the process this run actually observed."""
    meta["launcher_exit_code"] = launcher_code
    if meta["crashed"] or meta["gpu_device_failure"]:
        return
    report_pid = meta["report_pid"]
    telemetry_pid = meta["telemetry_pid"]
    if (launcher_code is None or meta["process_stopped"] is False or
            (report_pid is not None and telemetry_pid is not None and report_pid != telemetry_pid)):
        meta["exit_status"] = "exit_unconfirmed"
        return
    if report_pid is not None and meta["process_stopped"] is True:
        # A normal diag timeout returns 1; a requested and confirmed Stop returns 130.
        expected = {"exited_ok": (0,), "timeout_ok": (0, 1),
                    "stopped": (0, 130), "stopped_forced": (0, 130)}
        status = meta["exit_status"]
        if status not in expected:
            meta["exit_status"] = "exit_unconfirmed"
        elif launcher_code not in expected[status]:
            meta["exit_status"] = "launcher_failed"
        return
    if not managed and telemetry_pid == launcher_pid:
        # External commands may be the title itself rather than a wrapper.
        meta["process_stopped"] = True
        meta["exit_code"] = launcher_code
        meta["exit_status"] = "exited_ok" if launcher_code == 0 else "launcher_failed"
        return
    meta["exit_status"] = ("launcher_failed" if launcher_code and report_pid is None and telemetry_pid is None
                           else "exit_unconfirmed")


def _percentile(sorted_vals: List[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    k = (len(sorted_vals) - 1) * pct
    lo = int(math.floor(k))
    hi = int(math.ceil(k))
    if lo == hi:
        return sorted_vals[lo]
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (k - lo)


def _iter_candidate_exec_sections(
    telemetry: Dict[str, Any],
    include_other_sections: bool = True,
) -> List[Tuple[str, Dict[str, Any]]]:
    seen: set[str] = set()
    out: List[Tuple[str, Dict[str, Any]]] = []
    for name in _EXEC_SUBPHASE_SECTIONS:
        sec = telemetry.get(name)
        if isinstance(sec, dict):
            out.append((name, sec))
            seen.add(name)
    if include_other_sections:
        for name, sec in telemetry.items():
            if name not in seen and isinstance(sec, dict):
                out.append((name, sec))
    return out


def _find_exec_subphase_raw(
    telemetry: Dict[str, Any],
    key: str,
) -> Optional[Tuple[float, Optional[int]]]:
    aliases = _EXEC_LISTS_SUBPHASE_ALIASES.get(key, (key,))
    for sec_name, sec in _iter_candidate_exec_sections(telemetry, include_other_sections=True):
        in_exec_sec = sec_name in _EXEC_SUBPHASE_SECTIONS
        for alias in aliases:
            is_long_alias = alias.startswith("exec")
            if not in_exec_sec and not is_long_alias:
                continue
            val = sec.get(alias)
            if isinstance(val, dict) and "ms" in val:
                cnt = int(val["count"]) if isinstance(val.get("count"), (int, float)) else None
                return float(val["ms"]), cnt
            for alt_key in (f"{alias}_ms", f"{alias}Ms", f"{alias}Ms_ms"):
                alt_val = sec.get(alt_key)
                if isinstance(alt_val, (int, float)) and not isinstance(alt_val, bool):
                    cnt = int(val) if isinstance(val, int) and not isinstance(val, bool) else None
                    return float(alt_val), cnt
            if isinstance(val, (int, float)) and not isinstance(val, bool):
                if is_long_alias or sec_name in ("phase_profile_exec", "phase_profile_exec_detail"):
                    return float(val), None
    return None


def _find_exec_failed(
    telemetry: Dict[str, Any],
) -> Tuple[Optional[float], Optional[int]]:
    """Return (ms_or_none, count_or_none) for execFailed / failed if emitted."""
    for _sec_name, sec in _iter_candidate_exec_sections(telemetry, include_other_sections=False):
        for alias in _EXEC_FAILED_ALIASES:
            val = sec.get(alias)
            if isinstance(val, dict) and "ms" in val:
                cnt = int(val["count"]) if isinstance(val.get("count"), (int, float)) else None
                return float(val["ms"]), cnt
            for alt_key in (f"{alias}_ms", f"{alias}Ms", f"{alias}Ms_ms"):
                alt_val = sec.get(alt_key)
                if isinstance(alt_val, (int, float)) and not isinstance(alt_val, bool):
                    cnt = int(val) if isinstance(val, int) and not isinstance(val, bool) else None
                    return float(alt_val), cnt
            if isinstance(val, bool):
                continue
            if isinstance(val, int):
                return None, int(val)
            if isinstance(val, float):
                return float(val), None
    return None, None


def _find_keep_alive_total(telemetry: Dict[str, Any]) -> Optional[int]:
    for _sec_name, sec in _iter_candidate_exec_sections(telemetry):
        for total_key in ("keepAliveTotal", "totalKeepAlive", "keep_alive_total"):
            val = sec.get(total_key)
            if isinstance(val, (int, float)) and not isinstance(val, bool):
                return int(val)
    return None


def _find_avg_keep_alive(
    telemetry: Dict[str, Any],
    exec_lists_count: int,
) -> Optional[float]:
    for _sec_name, sec in _iter_candidate_exec_sections(telemetry):
        for key in (
            "avgKeepAlivePerExec",
            "avg_keep_alive_per_exec",
            "avgKeepAlive",
            "keepAlivePerExec",
        ):
            val = sec.get(key)
            if isinstance(val, (int, float)) and not isinstance(val, bool):
                return round(float(val), 2)
    if exec_lists_count > 0:
        total_ka = _find_keep_alive_total(telemetry)
        if total_ka is not None:
            return round(float(total_ka) / float(exec_lists_count), 2)
    return None


def _extract_exec_lists_breakdown(
    telemetry: Dict[str, Any],
    frames_3d: int,
    exec_lists_entry: Dict[str, Any],
) -> Dict[str, Any]:
    denom = float(frames_3d) if frames_3d > 0 else 0.0
    sub_entries: Dict[str, Optional[Dict[str, Any]]] = {}
    any_present = False
    accounted_ms = 0.0
    for sub_key in _EXEC_LISTS_SUBPHASES:
        found = _find_exec_subphase_raw(telemetry, sub_key)
        if found is None:
            sub_entries[sub_key] = None
        else:
            any_present = True
            ms, cnt = found
            accounted_ms += ms
            entry: Dict[str, Any] = {
                "total_ms": round(ms, 2),
                "ms_per_3d_frame": round(ms / denom, 2) if denom > 0 else None,
            }
            if cnt is not None:
                entry["count"] = cnt
            sub_entries[sub_key] = entry

    exec_failed_ms, exec_failed_cnt = _find_exec_failed(telemetry)
    exec_failed_entry: Optional[Dict[str, Any]] = None
    if exec_failed_ms is not None:
        any_present = True
        accounted_ms += exec_failed_ms
        exec_failed_entry = {
            "total_ms": round(exec_failed_ms, 2),
            "ms_per_3d_frame": round(exec_failed_ms / denom, 2) if denom > 0 else None,
        }
        if exec_failed_cnt is not None:
            exec_failed_entry["count"] = exec_failed_cnt
    elif exec_failed_cnt is not None:
        any_present = True

    exec_count = int(exec_lists_entry.get("count", 0)) if isinstance(exec_lists_entry, dict) else 0
    if exec_count == 0:
        exec_sec = telemetry.get("phase_profile_exec", {})
        if isinstance(exec_sec, dict) and isinstance(exec_sec.get("execLists"), int):
            exec_count = int(exec_sec["execLists"])
    avg_keep_alive = _find_avg_keep_alive(telemetry, exec_count)
    keep_alive_total = _find_keep_alive_total(telemetry)
    if avg_keep_alive is not None:
        any_present = True

    exec_total_ms = float(exec_lists_entry.get("total_ms") or 0.0) if isinstance(exec_lists_entry, dict) else 0.0
    accounted_pct = round(accounted_ms / exec_total_ms * 100.0, 2) if exec_total_ms > 0.0 else None
    unaccounted_ms = (exec_total_ms - accounted_ms) if exec_total_ms > 0.0 else None
    unaccounted_pct = (
        round(unaccounted_ms / exec_total_ms * 100.0, 2)
        if (unaccounted_ms is not None and exec_total_ms > 0.0)
        else None
    )

    out: Dict[str, Any] = {
        "available": any_present,
        "execLists": exec_lists_entry,
    }
    for sub_key in _EXEC_LISTS_SUBPHASES:
        out[sub_key] = sub_entries[sub_key]
    out["execFailed"] = exec_failed_entry
    out["execFailedCount"] = exec_failed_cnt
    out["avgKeepAlivePerExec"] = avg_keep_alive
    out["keepAliveTotal"] = keep_alive_total
    out["accounted"] = {
        "total_ms": round(accounted_ms, 2),
        "ms_per_3d_frame": round(accounted_ms / denom, 2) if denom > 0 else None,
        "pct_of_exec_lists": accounted_pct,
    }
    out["unaccounted"] = {
        "total_ms": round(unaccounted_ms, 2) if unaccounted_ms is not None else None,
        "ms_per_3d_frame": round(unaccounted_ms / denom, 2) if (unaccounted_ms is not None and denom > 0) else None,
        "pct_of_exec_lists": unaccounted_pct,
    }
    return out


def _find_optional_field(
    telemetry: Dict[str, Any],
    preferred_sections: Tuple[str, ...],
    aliases: Tuple[str, ...],
) -> Any:
    seen: set[str] = set()
    ordered_secs: List[Dict[str, Any]] = []
    for name in preferred_sections:
        sec = telemetry.get(name)
        if isinstance(sec, dict):
            ordered_secs.append(sec)
            seen.add(name)
    for name, sec in telemetry.items():
        if name not in seen and isinstance(sec, dict):
            ordered_secs.append(sec)
    for sec in ordered_secs:
        for alias in aliases:
            if alias in sec and sec[alias] is not None:
                return sec[alias]
    return None


def _extract_unmatched_breakdown(telemetry: Dict[str, Any]) -> Dict[str, Any]:
    out: Dict[str, Any] = {"available": False}
    total = 0
    any_numeric = False
    for canon, aliases in _UNMATCHED_BREAKDOWN_SPECS:
        val = _find_optional_field(telemetry, _UNMATCHED_SECTIONS, aliases)
        if isinstance(val, bool):
            val = None
        elif isinstance(val, (int, float)):
            val = int(val)
            total += val
            any_numeric = True
        if val is not None:
            out["available"] = True
        out[canon] = val
    out["sum"] = total if any_numeric else None
    return out


def _extract_uma_material_stats(telemetry: Dict[str, Any]) -> Dict[str, Any]:
    out: Dict[str, Any] = {"available": False}
    for canon, aliases in _UMA_MATERIAL_SPECS:
        val = _find_optional_field(telemetry, _UMA_MATERIAL_SECTIONS, aliases)
        if isinstance(val, bool):
            val = None
        elif isinstance(val, float) and val.is_integer():
            val = int(val)
        if val is not None:
            out["available"] = True
        out[canon] = val
    extra: Dict[str, Any] = {}
    known_aliases = {a for _, al in _UMA_MATERIAL_SPECS for a in al}
    sec = telemetry.get("uma_material_telemetry")
    if isinstance(sec, dict):
        for k, v in sec.items():
            if k not in known_aliases:
                extra[k] = v
                out["available"] = True
    if extra:
        out["extra"] = extra
    return out


_FSR_XBOX_TELEMETRY_KEYS: Tuple[str, ...] = (
    "create_sdk_ok",
    "create_fb_ok",
    "create_fail",
    "destroy_ok",
    "query_ok",
    "configure_ok",
    "dispatch_sdk_ok",
    "dispatch_fb_ok",
    "dispatch_react_ok",
    "dispatch_fail",
    "last_error",
    "last_fail_stage",
    "render",
    "display",
    "depth_fmt",
    "has_depth",
    "has_mv",
    "used_scratch",
    "provider",
    "dll",
)


def _parse_fsr_kv_tokens(rest: str) -> Dict[str, Any]:
    dll_val: Optional[str] = None
    m_dll = re.search(r"(?:^|\s)dll=(.+)$", rest)
    if m_dll:
        dll_val = m_dll.group(1).strip()
        rest = rest[: m_dll.start()].strip()
    kv = parse_telemetry_fields(rest)
    if dll_val is not None:
        kv["dll"] = dll_val
    return kv


def _extract_fsr_xbox_stats(
    telemetry: Dict[str, Any],
    texts: List[str],
    ffx_telemetry_text: str = "",
    ffx_telemetry_path: Optional[Path] = None,
) -> Dict[str, Any]:
    """Collect optional FSR Xbox SDK shim telemetry from telemetry_ffx_xbox.txt, telemetry.txt, or logs."""
    sections: Dict[str, Dict[str, Any]] = {}
    flat: Dict[str, Any] = {}
    staged_files: List[str] = []
    shim_disabled: Optional[bool] = None

    for sec_name, sec in telemetry.items():
        if "fsr" in sec_name.lower() and isinstance(sec, dict) and sec:
            sections[sec_name] = dict(sec)

    re_fsr_tag = re.compile(r"\[(fsr[a-zA-Z0-9_-]*|amd_fidelityfx[a-zA-Z0-9_-]*)\]\s+(.*)$", re.IGNORECASE)
    all_texts = list(texts)
    if ffx_telemetry_text:
        all_texts.append(ffx_telemetry_text)
    for text in all_texts:
        if not text:
            continue
        for raw_line in text.splitlines():
            line = raw_line.strip()
            if not line:
                continue
            if "FSR Xbox SDK shim staging disabled" in line:
                shim_disabled = True
            elif line.startswith("Staged amd_fidelityfx_"):
                parts = line.split()
                if len(parts) >= 2 and parts[1] not in staged_files:
                    staged_files.append(parts[1])
            idx = line.find("[pc_compat][")
            if idx >= 0:
                m = TELEMETRY_SECTION.match(line[idx:])
                if m and "fsr" in m.group(1).lower():
                    kv = _parse_fsr_kv_tokens(m.group(2))
                    if kv:
                        sections[m.group(1)] = kv
                continue
            m_tag = re_fsr_tag.search(line)
            if m_tag:
                kv = _parse_fsr_kv_tokens(m_tag.group(2))
                if kv:
                    sections[m_tag.group(1).lower()] = kv

    for sec_name, sec_kv in sections.items():
        if sec_name != "fsr_xbox_telemetry":
            for k, v in sec_kv.items():
                flat[k] = v
    if "fsr_xbox_telemetry" in sections:
        for k, v in sections["fsr_xbox_telemetry"].items():
            flat[k] = v

    out: Dict[str, Any] = {
        "available": bool(flat or staged_files or shim_disabled is not None),
        "sections": sections,
        "flat": flat,
    }
    for key in _FSR_XBOX_TELEMETRY_KEYS:
        if key in flat:
            out[key] = flat[key]
    if ffx_telemetry_text and ffx_telemetry_path is not None:
        out["telemetry_file"] = str(ffx_telemetry_path)
    if staged_files:
        out["staged_files"] = staged_files
    if shim_disabled is not None:
        out["shim_disabled"] = shim_disabled
    return out


_TRANSLATED_PACK_KEYS: Tuple[str, ...] = (
    "loaded",
    "entries",
    "csCreated",
    "csFailed",
    "vsPsCreated",
    "msPsCreated",
    "rejFeat",
    "misses",
    "vsPsFailed",
    "msPsFailed",
    "libHits",
    "msAtt",
    "csRecorded",
    "csSkipped",
    "gfxIdx",
    "gfxInst",
    "gfxMesh",
    "gfxSkip",
    "gfxNoOv",
)

_TRANSLATED_INDIRECT_KEYS: Tuple[str, ...] = (
    "indDraw",
    "indIdx",
    "indDisp",
    "indMesh",
    "indSkip",
)

_TRANSLATED_SKIP_BREAKDOWN_KEYS: Tuple[str, ...] = (
    "rec",
    "pend",
    "c",
    "h",
    "pNo",
    "pRtv",
    "pDsv",
    "pStr",
    "pOth",
    "pol",
    "top",
    "ia",
    "str",
    "life",
    "bInv",
    "bH",
    "bT",
    "bVa",
)

_TRANSLATED_3D_DIAG_KEYS: Tuple[str, ...] = (
    "aliasTwinCreated",
    "aliasTwinCopied",
    "aliasTwinSkippedClean",
)

_CLAMP_BATCH_KEYS: Tuple[str, ...] = (
    "open",
    "add",
    "sng",
    "sng1",
    "csOpen",
    "csAdd",
)

_CPU_MIRROR_SUMMARY_KEYS: Tuple[str, ...] = (
    "resOom",
    "poolDrain",
    "resDyn",
    "resDir",
    "resInv",
)


def _extract_descriptor_pool_stats(
    telemetry: Dict[str, Any],
    fallback_text: str = "",
) -> Dict[str, Any]:
    """Extract optional descriptor_pool_telemetry and CPU mirror OOM/drain counters."""
    pool_sec = telemetry.get("descriptor_pool_telemetry")
    mirror_sec = telemetry.get("cpu_mirror_telemetry")
    if fallback_text and not (
        isinstance(pool_sec, dict) and pool_sec
        and isinstance(mirror_sec, dict) and mirror_sec
    ):
        fb = parse_telemetry_text(fallback_text)
        if not isinstance(pool_sec, dict) or not pool_sec:
            pool_sec = fb.get("descriptor_pool_telemetry")
        if not isinstance(mirror_sec, dict) or not mirror_sec:
            mirror_sec = fb.get("cpu_mirror_telemetry")

    pool_d = pool_sec if isinstance(pool_sec, dict) else {}
    mirror_d = mirror_sec if isinstance(mirror_sec, dict) else {}
    heaps_raw = telemetry.get("descriptor_pool_heaps")
    if not isinstance(heaps_raw, list) and fallback_text:
        fb = parse_telemetry_text(fallback_text)
        heaps_raw = fb.get("descriptor_pool_heaps")

    out: Dict[str, Any] = {
        "available": bool(pool_d or mirror_d),
    }
    if mirror_d:
        for key in _CPU_MIRROR_SUMMARY_KEYS:
            val = _first_int(mirror_d, (key,))
            if val is not None:
                out[key] = val
        out["cpu_mirror_telemetry"] = dict(mirror_d)
    if pool_d:
        out["descriptor_pool_telemetry"] = dict(pool_d)
    if isinstance(heaps_raw, list) and heaps_raw:
        out["descriptor_pool_heaps"] = [dict(h) for h in heaps_raw if isinstance(h, dict)]
    return out


def _extract_translated_stats(
    telemetry: Dict[str, Any],
    fallback_text: str = "",
) -> Dict[str, Any]:
    """Extract translated pack, graphics, indirect, skip-breakdown, and 3D diag telemetry."""
    pack_sec = telemetry.get("translated_pack_telemetry")
    skip_sec = telemetry.get("translated_gfx_skip_breakdown")
    ind_skip_sec = telemetry.get("translated_indirect_skip_breakdown")
    diag_3d_sec = telemetry.get("translated_3d_diag")
    if fallback_text and not (
        isinstance(pack_sec, dict) and pack_sec
        and isinstance(skip_sec, dict) and skip_sec
        and isinstance(ind_skip_sec, dict) and ind_skip_sec
        and isinstance(diag_3d_sec, dict) and diag_3d_sec
    ):
        fb = parse_telemetry_text(fallback_text)
        if not isinstance(pack_sec, dict) or not pack_sec:
            pack_sec = fb.get("translated_pack_telemetry")
        if not isinstance(skip_sec, dict) or not skip_sec:
            skip_sec = fb.get("translated_gfx_skip_breakdown")
        if not isinstance(ind_skip_sec, dict) or not ind_skip_sec:
            ind_skip_sec = fb.get("translated_indirect_skip_breakdown")
        if not isinstance(diag_3d_sec, dict) or not diag_3d_sec:
            diag_3d_sec = fb.get("translated_3d_diag")

    pack_d = pack_sec if isinstance(pack_sec, dict) else {}
    skip_d = skip_sec if isinstance(skip_sec, dict) else {}
    ind_skip_d = ind_skip_sec if isinstance(ind_skip_sec, dict) else {}
    diag_3d_d = diag_3d_sec if isinstance(diag_3d_sec, dict) else {}

    out: Dict[str, Any] = {
        "available": bool(pack_d or skip_d or ind_skip_d or diag_3d_d),
    }
    for key in _TRANSLATED_PACK_KEYS:
        val = _first_int(pack_d, (key,))
        if val is not None:
            out[key] = val
    # boxpcxs emits indirect counters inside [pc_compat][translated_pack_telemetry].
    for key in _TRANSLATED_INDIRECT_KEYS:
        val = _first_int(pack_d, (key,))
        if val is not None:
            out[key] = val

    skip_breakdown: Dict[str, int] = {}
    for key in _TRANSLATED_SKIP_BREAKDOWN_KEYS:
        val = _first_int(skip_d, (key,))
        if val is not None:
            skip_breakdown[key] = val
    for key, raw_val in skip_d.items():
        if key not in skip_breakdown and isinstance(raw_val, (int, float)) and not isinstance(raw_val, bool):
            skip_breakdown[key] = int(raw_val)
    if skip_breakdown:
        out["skip_breakdown"] = skip_breakdown
        out["nonzero_skip_breakdown"] = {k: v for k, v in skip_breakdown.items() if v > 0}

    if ind_skip_d:
        out["indirect_skip_breakdown"] = dict(ind_skip_d)
        cb_raw = ind_skip_d.get("clampBatch")
        if isinstance(cb_raw, dict):
            clamp_batch: Dict[str, int] = {}
            for cb_key in _CLAMP_BATCH_KEYS:
                val = _first_int(cb_raw, (cb_key,))
                if val is not None:
                    clamp_batch[cb_key] = val
            for k, raw_val in cb_raw.items():
                if k not in clamp_batch and isinstance(raw_val, (int, float)) and not isinstance(raw_val, bool):
                    clamp_batch[k] = int(raw_val)
            if clamp_batch:
                out["clamp_batch"] = clamp_batch

    if diag_3d_d:
        out["translated_3d_diag"] = dict(diag_3d_d)
        for key in _TRANSLATED_3D_DIAG_KEYS:
            val = _first_int(diag_3d_d, (key,))
            if val is not None:
                out[key] = val
    return out


def _extract_phase_breakdown(telemetry: Dict[str, Any], frames_3d: int) -> Dict[str, Any]:
    pp = telemetry.get("phase_profile", {})
    ppe = telemetry.get("phase_profile_ext", {})
    denom = float(frames_3d) if frames_3d > 0 else 0.0

    def _entry_pair(src: Dict[str, Any], key: str) -> Dict[str, Any]:
        val = src.get(key)
        if isinstance(val, dict):
            ms = float(val.get("ms", 0.0))
            cnt = int(val.get("count", 0))
            out: Dict[str, Any] = {
                "count": cnt,
                "total_ms": round(ms, 2),
                "ms_per_3d_frame": round(ms / denom, 2) if denom > 0 else None,
            }
            if "null_event_count" in val:
                out["null_event_count"] = int(val["null_event_count"])
            return out
        return {"count": 0, "total_ms": 0.0, "ms_per_3d_frame": None}

    def _entry_ms(src: Dict[str, Any], ms_key: str, count_key: Optional[str] = None) -> Dict[str, Any]:
        ms = float(src.get(ms_key, 0.0))
        cnt = int(src.get(count_key, 0)) if count_key else None
        out: Dict[str, Any] = {
            "total_ms": round(ms, 2),
            "ms_per_3d_frame": round(ms / denom, 2) if denom > 0 else None,
        }
        if cnt is not None:
            out["count"] = cnt
        return out

    breakdown: Dict[str, Any] = {
        "tryDispatch": _entry_pair(pp, "tryDispatch"),
        "defFlush": _entry_pair(pp, "defFlush"),
        "matExtract": _entry_pair(pp, "matExtract"),
        "execLists": _entry_pair(ppe, "execLists"),
        "srvWrite": _entry_pair(ppe, "srvWrite"),
        "csmPass": _entry_pair(ppe, "csmPass"),
        "deferredPass": _entry_pair(ppe, "deferredPass"),
        "cbvStage": _entry_pair(ppe, "cbvStage"),
        "copyDesc": _entry_pair(ppe, "copyDesc"),
        "fenceWait": _entry_pair(ppe, "fenceWait"),
        "sweep": _entry_pair(pp, "sweep"),
        "batchFlush": _entry_pair(pp, "batchFlush"),
        "flush": _entry_ms(pp, "flush_ms", "closes"),
        "refresh": _entry_ms(pp, "refresh_ms"),
        "nativeClose": _entry_ms(pp, "nativeClose_ms"),
        "compute": _entry_ms(pp, "compute_ms", "computeDispatches"),
    }
    comp_cnt = breakdown["compute"].get("count") or 0
    comp_ms = float(breakdown["compute"].get("total_ms") or 0.0)
    breakdown["compute_us_per_dispatch"] = (
        round(comp_ms * 1000.0 / float(comp_cnt), 2) if comp_cnt > 0 else None
    )
    cs_sub = telemetry.get("compute_subphase")
    if isinstance(cs_sub, dict) and cs_sub:
        sub_out: Dict[str, Any] = {}
        for k, v in cs_sub.items():
            if isinstance(v, (int, float)) and not isinstance(v, bool):
                clean_k = k[:-3] if k.endswith("_ms") else k
                sub_out[clean_k] = {
                    "total_ms": round(float(v), 2),
                    "ms_per_3d_frame": round(float(v) / denom, 2) if denom > 0 else None,
                    "us_per_dispatch": round(float(v) * 1000.0 / float(comp_cnt), 2) if comp_cnt > 0 else None,
                }
        if sub_out:
            breakdown["compute_subphase"] = sub_out
    for sub_key in _EXEC_LISTS_SUBPHASES:
        found = _find_exec_subphase_raw(telemetry, sub_key)
        if found is not None:
            ms, cnt = found
            entry: Dict[str, Any] = {
                "total_ms": round(ms, 2),
                "ms_per_3d_frame": round(ms / denom, 2) if denom > 0 else None,
            }
            if cnt is not None:
                entry["count"] = cnt
            breakdown[sub_key] = entry
    exec_failed_ms, exec_failed_cnt = _find_exec_failed(telemetry)
    if exec_failed_ms is not None:
        ef_entry: Dict[str, Any] = {
            "total_ms": round(exec_failed_ms, 2),
            "ms_per_3d_frame": round(exec_failed_ms / denom, 2) if denom > 0 else None,
        }
        if exec_failed_cnt is not None:
            ef_entry["count"] = exec_failed_cnt
        breakdown["execFailed"] = ef_entry
    return breakdown


def _phase_metric_ms(telemetry: Dict[str, Any], section: str, key: str) -> Optional[float]:
    sec = telemetry.get(section, {})
    val = sec.get(key)
    if isinstance(val, dict):
        return float(val.get("ms", 0.0))
    if isinstance(val, (int, float)):
        return float(val)
    return None


def compute_segments_from_timeline(
    records: List[Dict[str, Any]],
    split_sec: float = 60.0,
) -> Dict[str, Any]:
    """Split 3D telemetry snapshots into 3d_first_60s vs 3d_later_flow and per-phase segments."""
    if len(records) < 2:
        return {"mode": "cumulative_only", "split_sec": split_sec, "segments": {}}

    first_3d_t: Optional[float] = None
    for rec in records:
        tel = rec.get("telemetry", {})
        f3d = tel.get("frame_stats_3d", {})
        s3d = tel.get("scene3d_counters", {})
        tr_tel = _extract_translated_stats(tel)
        if (
            int(f3d.get("frames", 0)) > 0
            or int(s3d.get("gb_draws_total", 0)) > 0
            or int(tr_tel.get("gfxMesh") or 0) > 0
            or int(tr_tel.get("indMesh") or 0) > 0
        ):
            first_3d_t = float(rec.get("wall_elapsed_s", 0.0))
            break

    if first_3d_t is None:
        return {"mode": "timeline_no_3d", "split_sec": split_sec, "segments": {}}

    buckets: Dict[str, Dict[str, Any]] = {}

    def _ensure_bucket(name: str) -> Dict[str, Any]:
        if name not in buckets:
            buckets[name] = {
                "frames": 0,
                "elapsed_s": 0.0,
                "gb_draws": 0,
                "interval_dt_samples_ms": [],
                "phase_delta_ms": {},
            }
        return buckets[name]

    phase_keys = [
        ("tryDispatch", "phase_profile", "tryDispatch"),
        ("defFlush", "phase_profile", "defFlush"),
        ("matExtract", "phase_profile", "matExtract"),
        ("execLists", "phase_profile_ext", "execLists"),
        ("srvWrite", "phase_profile_ext", "srvWrite"),
        ("csmPass", "phase_profile_ext", "csmPass"),
        ("deferredPass", "phase_profile_ext", "deferredPass"),
    ]
    present_exec_subphases = [
        sub_key
        for sub_key in _EXEC_LISTS_SUBPHASES
        if any(_find_exec_subphase_raw(rec.get("telemetry", {}), sub_key) is not None for rec in records)
    ]
    has_exec_failed_timer = any(_find_exec_failed(rec.get("telemetry", {}))[0] is not None for rec in records)

    for prev, cur in zip(records, records[1:]):
        t_prev = float(prev.get("wall_elapsed_s", 0.0))
        t_cur = float(cur.get("wall_elapsed_s", 0.0))
        dt_wall = t_cur - t_prev
        if dt_wall <= 0.0 or t_cur < first_3d_t:
            continue

        tel_prev = prev.get("telemetry", {})
        tel_cur = cur.get("telemetry", {})
        f_prev = int(tel_prev.get("frame_stats_3d", {}).get("frames", 0))
        f_cur = int(tel_cur.get("frame_stats_3d", {}).get("frames", 0))
        df = f_cur - f_prev
        if df <= 0:
            continue

        gb_prev = int(tel_prev.get("frame_stats_3d", {}).get("gb_draws_total", 0))
        gb_cur = int(tel_cur.get("frame_stats_3d", {}).get("gb_draws_total", 0))
        dgb = max(0, gb_cur - gb_prev)

        tel_dt_prev = float(tel_prev.get("telemetry_meta", {}).get("elapsed_s", t_prev))
        tel_dt_cur = float(tel_cur.get("telemetry_meta", {}).get("elapsed_s", t_cur))
        dt_s = tel_dt_cur - tel_dt_prev
        if dt_s <= 0.0:
            dt_s = dt_wall
        approx_dt_ms = (dt_s * 1000.0) / float(df)

        since_3d = t_cur - first_3d_t
        seg_name = f"3d_first_{int(split_sec)}s" if since_3d <= split_sec else "3d_later_flow"
        phase_name = str(cur.get("phase", ""))
        target_names = [seg_name]
        if phase_name.startswith("3d_"):
            target_names.append(f"phase:{phase_name}")

        for bname in target_names:
            b = _ensure_bucket(bname)
            b["frames"] += df
            b["elapsed_s"] += dt_s
            b["gb_draws"] += dgb
            b["interval_dt_samples_ms"].extend([approx_dt_ms] * min(df, 200))
            if (tel_cur.get("telemetry_meta", {}).get("phase_profile_enabled") == 0
                    or tel_prev.get("telemetry_meta", {}).get("phase_profile_enabled") == 0):
                continue
            for pk, sec_name, key_name in phase_keys:
                cur_ms = _phase_metric_ms(tel_cur, sec_name, key_name)
                if cur_ms is not None:
                    prev_ms = _phase_metric_ms(tel_prev, sec_name, key_name) or 0.0
                    b["phase_delta_ms"][pk] = b["phase_delta_ms"].get(pk, 0.0) + max(0.0, cur_ms - prev_ms)
            for sub_key in present_exec_subphases:
                cur_sub = _find_exec_subphase_raw(tel_cur, sub_key)
                prev_sub = _find_exec_subphase_raw(tel_prev, sub_key)
                cur_ms = cur_sub[0] if cur_sub is not None else 0.0
                prev_ms = prev_sub[0] if prev_sub is not None else 0.0
                b["phase_delta_ms"][sub_key] = b["phase_delta_ms"].get(sub_key, 0.0) + max(0.0, cur_ms - prev_ms)
            if has_exec_failed_timer:
                cur_ef = _find_exec_failed(tel_cur)[0] or 0.0
                prev_ef = _find_exec_failed(tel_prev)[0] or 0.0
                b["phase_delta_ms"]["execFailed"] = b["phase_delta_ms"].get("execFailed", 0.0) + max(0.0, cur_ef - prev_ef)

    summarized: Dict[str, Any] = {}
    for name, b in buckets.items():
        frames = int(b["frames"])
        elapsed_s = float(b["elapsed_s"])
        samples = sorted(float(x) for x in b["interval_dt_samples_ms"])
        dt_avg = (elapsed_s * 1000.0 / frames) if frames > 0 else 0.0
        dt_med = statistics.median(samples) if samples else 0.0
        dt_p95 = _percentile(samples, 0.95) if samples else 0.0
        fps_med = (1000.0 / dt_med) if dt_med > 0.0 else 0.0
        fps_p95 = (1000.0 / dt_p95) if dt_p95 > 0.0 else 0.0
        fps_avg = (1000.0 / dt_avg) if dt_avg > 0.0 else 0.0
        gb_avg = (float(b["gb_draws"]) / frames) if frames > 0 else 0.0
        summarized[name] = {
            "frames": frames,
            "elapsed_s": round(elapsed_s, 2),
            "dt_median_ms": round(dt_med, 2),
            "dt_p95_ms": round(dt_p95, 2),
            "dt_avg_ms": round(dt_avg, 2),
            "fps_median": round(fps_med, 1),
            "fps_p95": round(fps_p95, 1),
            "fps_avg": round(fps_avg, 1),
            "gb_draws_total": int(b["gb_draws"]),
            "gb_draws_avg": round(gb_avg, 1),
            "phase_profile_ms": {k: round(v, 2) for k, v in b["phase_delta_ms"].items()},
        }

    return {
        "mode": "timeline_segmented",
        "first_3d_wall_s": round(first_3d_t, 2),
        "split_sec": split_sec,
        "segments": summarized,
    }


def _read_text_if_exists(path: Path) -> str:
    if not path.is_file():
        return ""
    return path.read_text(encoding="utf-8", errors="replace")


def summarize_process_memory(directory: Path) -> Dict[str, Any]:
    """Summarize live Win32 samples captured during this playtest."""
    samples: List[Dict[str, Any]] = []
    for sample in read_memory_timeline(directory):
        if any(not isinstance(sample.get(key), int) for key in ("private_bytes", "working_set_bytes")):
            continue
        peak = sample.get("lifetime_peak_working_set_bytes")
        samples.append({
            "pid": sample.get("pid"),
            "phase": sample.get("phase"),
            "wall_elapsed_s": round(sample.get("elapsed_ms", 0) / 1000, 3),
            "private_commit_mb": round(sample["private_bytes"] / BYTES_PER_MIB, 3),
            "working_set_mb": round(sample["working_set_bytes"] / BYTES_PER_MIB, 3),
            "lifetime_peak_working_set_mb": round(peak / BYTES_PER_MIB, 3) if isinstance(peak, int) else None,
        })

    samples_3d = [
        sample for sample in samples if str(sample.get("phase", "")).startswith("3d_")
    ]

    def _sampled_peak(records: List[Dict[str, Any]]) -> Dict[str, Optional[float]]:
        return {
            key: max((sample[key] for sample in records), default=None)
            for key in ("private_commit_mb", "working_set_mb")
        }

    return {
        "source": "GetProcessMemoryInfo/PROCESS_MEMORY_COUNTERS_EX",
        "unit": "MiB",
        "pid": samples[0].get("pid") if samples else None,
        "samples_found": len(samples),
        "sampled_peak": _sampled_peak(samples),
        "lifetime_peak_working_set_mb": max(
            (sample["lifetime_peak_working_set_mb"] for sample in samples
             if sample["lifetime_peak_working_set_mb"] is not None), default=None
        ),
        "sampled_peak_3d": _sampled_peak(samples_3d),
        "samples_3d": samples_3d,
    }


def analyze_verify_dir(
    verify_dir: Path,
    report_out: Optional[Path] = None,
    split_sec: float = 60.0,
    write_report: bool = True,
    *,
    exclusive_report: bool = False,
    live_launcher: Optional[Tuple[int, Optional[int], bool]] = None,
    report_output: Optional[TextIO] = None,
    observation_interrupted: bool = False,
) -> Dict[str, Any]:
    """Analyze a playtest output directory and save playtest_report.json."""
    verify_dir = verify_dir.resolve()
    telemetry_path = verify_dir / "telemetry.txt"
    telemetry_ffx_xbox_path = verify_dir / "telemetry_ffx_xbox.txt"
    report_txt_path = verify_dir / "report.txt"
    runtime_txt_path = verify_dir / "runtime.txt"
    launcher_log_path = verify_dir / "launcher_stdout.txt"
    capture_idx_path = verify_dir / "capture_index.json"
    input_tl_path = verify_dir / "input_timeline.json"

    telemetry_text = _read_text_if_exists(telemetry_path)
    telemetry_ffx_xbox_text = _read_text_if_exists(telemetry_ffx_xbox_path)
    report_text = _read_text_if_exists(report_txt_path)
    runtime_text = _read_text_if_exists(runtime_txt_path)
    launcher_log_text = _read_text_if_exists(launcher_log_path)

    report_info = parse_report_text(report_text)
    device_failure_marker = re.compile(
        r"^\[pc_compat\]\[(device_removed|device_fail|exec_device_removed_trap)\]\s"
    )
    device_failure_hr = re.compile(
        r"(?:^|\s)(?:devRemoved|removedReason|submitHr|hr|reason)=0x887a00(?:0[567]|20)\b",
        re.IGNORECASE,
    )
    device_failure_line = next(
        (
            line
            for source in (
                _read_text_if_exists(verify_dir / "device_removed_trap.txt"),
                _read_text_if_exists(telemetry_path.with_suffix(".txt.device_fail.txt")),
                telemetry_text,
                str(report_info.get("embedded_telemetry") or ""),
            )
            for raw_line in source.splitlines()
            if device_failure_marker.match(line := raw_line.strip())
            and device_failure_hr.search(line)
        ),
        None,
    )
    if device_failure_line:
        report_info["gpu_device_failure"] = device_failure_line
        if not report_info["crashed"]:
            report_info["exit_status"] = "gpu_device_failure"
    if not telemetry_text and report_info.get("embedded_telemetry"):
        telemetry_text = str(report_info["embedded_telemetry"])

    telemetry = parse_telemetry_text(telemetry_text)
    meta = telemetry.get("telemetry_meta", {})
    fs_all = dict(telemetry.get("frame_stats_all", {}))
    fs_3d = dict(telemetry.get("frame_stats_3d", {}))
    fs_3d_wait = dict(telemetry.get("frame_stats_3d_wait", {}))
    cmd_counters = telemetry.get("cmdlist_counters", {})
    scene3d_counters = telemetry.get("scene3d_counters", {})

    for fs_obj in (fs_all, fs_3d):
        if "fps_p95" not in fs_obj:
            p95_ms = fs_obj.get("dt_p95_ms")
            if isinstance(p95_ms, (int, float)) and float(p95_ms) > 0.0:
                fs_obj["fps_p95"] = round(1000.0 / float(p95_ms), 1)

    frames_3d = int(fs_3d.get("frames", 0))
    gb_total = int(fs_3d.get("gb_draws_total", 0))
    fs_3d["gb_draws_avg"] = round(float(gb_total) / frames_3d, 1) if frames_3d > 0 else 0.0

    # Check cmdlist failure counters as soft health signal
    close_fail = int(cmd_counters.get("close_fail", 0))
    rec_fail = int(cmd_counters.get("rec_fail", 0))

    # Load timeline JSONL if available
    timeline_records: List[Dict[str, Any]] = []
    for record in read_telemetry_timeline(verify_dir):
        if record.get("source", telemetry_path.name) != telemetry_path.name:
            continue  # Auxiliary producers have independent cumulative counters.
        elapsed_ms = record.get("elapsed_ms")
        if type(elapsed_ms) not in (int, float):
            continue
        raw = record.get("text")
        parsed = parse_telemetry_text(raw) if isinstance(raw, str) else record.get("telemetry")
        if isinstance(parsed, dict):
            timeline_records.append({
                "wall_elapsed_s": elapsed_ms / 1000,
                "phase": record.get("phase", "unknown"),
                "telemetry": parsed,
            })

    segments_3d = compute_segments_from_timeline(timeline_records, split_sec=split_sec)
    if segments_3d["mode"] == "cumulative_only" and frames_3d > 0:
        segments_3d["segments"]["3d_overall"] = {
            "frames": frames_3d,
            "dt_median_ms": fs_3d.get("dt_median_ms", 0.0),
            "dt_p95_ms": fs_3d.get("dt_p95_ms", 0.0),
            "dt_avg_ms": fs_3d.get("dt_avg_ms", 0.0),
            "fps_median": fs_3d.get("fps_median", 0.0),
            "fps_p95": fs_3d.get("fps_p95", 0.0),
            "fps_avg": fs_3d.get("fps_avg", 0.0),
            "gb_draws_total": gb_total,
            "gb_draws_avg": fs_3d.get("gb_draws_avg", 0.0),
            "gb_draws_max": fs_3d.get("gb_draws_max", 0),
        }

    phase_breakdown = {}
    exec_lists_breakdown = {}
    if meta.get("phase_profile_enabled") != 0 and any(
        telemetry.get(section) for section in (*_EXEC_SUBPHASE_SECTIONS, "compute_subphase")
    ):
        phase_breakdown = _extract_phase_breakdown(telemetry, frames_3d)
        exec_lists_breakdown = _extract_exec_lists_breakdown(
            telemetry, frames_3d, phase_breakdown.get("execLists", {}),
        )
    unmatched_breakdown = _extract_unmatched_breakdown(telemetry)
    uma_material_stats = _extract_uma_material_stats(telemetry)
    translated_stats = _extract_translated_stats(telemetry, fallback_text=report_text)
    descriptor_pool_stats = _extract_descriptor_pool_stats(telemetry, fallback_text=report_text)
    uma_buffer_refresh = telemetry.get("uma_buffer_refresh") if isinstance(telemetry.get("uma_buffer_refresh"), dict) else {}
    raw_descriptor_work = telemetry.get("raw_descriptor_work") if isinstance(telemetry.get("raw_descriptor_work"), dict) else {}
    arena_refresh_telemetry = telemetry.get("arena_refresh_telemetry") if isinstance(telemetry.get("arena_refresh_telemetry"), dict) else {}
    recording_workload = telemetry.get("recording_workload") if isinstance(telemetry.get("recording_workload"), dict) else {}
    a06_maint_pass = telemetry.get("a06_maint_pass") if isinstance(telemetry.get("a06_maint_pass"), dict) else {}
    pso_prewarm = {
        k: telemetry[k]
        for k in ("compute_prewarm", "graphics_prewarm", "menu_prewarm", "pso_pipeline_telemetry")
        if isinstance(telemetry.get(k), dict) and telemetry[k]
    }
    fsr_xbox_stats = _extract_fsr_xbox_stats(
        telemetry,
        [telemetry_text, report_text, runtime_text, launcher_log_text],
        ffx_telemetry_text=telemetry_ffx_xbox_text,
        ffx_telemetry_path=telemetry_ffx_xbox_path if telemetry_ffx_xbox_text else None,
    )
    vram_peak, vram_metrics = summarize_vram_metrics(
        timeline_records,
        [telemetry_text, report_text, runtime_text],
    )

    # Load capture & input summaries if present
    captures_summary: Dict[str, Any] = {
        "total": 0,
        "ui_count": 0,
        "3d_count": 0,
        "non_solid_3d_count": 0,
    }
    if capture_idx_path.is_file():
        try:
            cap_list = json.loads(_read_text_if_exists(capture_idx_path))
            if isinstance(cap_list, list):
                captures_summary["total"] = len(cap_list)
                for c in cap_list:
                    ph = str(c.get("phase", ""))
                    if ph.startswith("3d_"):
                        captures_summary["3d_count"] += 1
                        # Re-evaluate historical captures with the current
                        # probe; legacy flags may include only HUD pixels.
                        filename = c.get("filename")
                        shot = verify_dir / Path(filename).name if isinstance(filename, str) else None
                        if Image is not None and shot is not None and shot.is_file():
                            try:
                                with Image.open(shot) as img:
                                    if _probe_non_solid(img):
                                        captures_summary["non_solid_3d_count"] += 1
                            except (OSError, ValueError):
                                pass
                        elif c.get("is_non_solid"):
                            captures_summary["non_solid_3d_count"] += 1
                    else:
                        captures_summary["ui_count"] += 1
        except json.JSONDecodeError:
            pass
    else:
        # Count existing PNGs under verify_dir or verify_dir/shots if capture_index.json wasn't generated
        pngs = list(verify_dir.glob("*.png")) + list((verify_dir / "shots").glob("*.png"))
        captures_summary["total"] = len(pngs)
        captures_summary["3d_count"] = sum(1 for p in pngs if p.name.startswith("shot3d_"))
        captures_summary["ui_count"] = sum(1 for p in pngs if p.name.startswith("shot_ui_"))

    inputs_summary: Dict[str, Any] = {"injected_count": 0, "phases_seen": []}
    if input_tl_path.is_file():
        try:
            inp_list = json.loads(_read_text_if_exists(input_tl_path))
            if isinstance(inp_list, list):
                inputs_summary["injected_count"] = len(inp_list)
                seen: List[str] = []
                for item in inp_list:
                    ph = str(item.get("phase", ""))
                    if ph and ph not in seen:
                        seen.append(ph)
                inputs_summary["phases_seen"] = seen
        except json.JSONDecodeError:
            pass

    report: Dict[str, Any] = {
        "schema_version": 1,
        "analyzed_at": dt.datetime.now().isoformat(timespec="seconds"),
        "verify_dir": str(verify_dir),
        "meta": {
            "pid": meta.get("pid", report_info.get("pid")),
            "telemetry_pid": meta.get("pid"),
            "report_pid": report_info.get("pid"),
            "process_stopped": report_info.get("process_stopped"),
            "elapsed_s": meta.get("elapsed_s"),
            "report_elapsed_ms": report_info.get("elapsed_ms"),
            "debugger_mode": report_info.get("debugger_mode"),
            "timing_source": meta.get("timing_source"),
            "trace_enabled": meta.get("trace_enabled"),
            "phase_profile_enabled": meta.get("phase_profile_enabled"),
            "flushes": meta.get("flushes"),
            "exit_status": report_info.get("exit_status"),
            "crashed": report_info.get("crashed"),
            "exit_code": report_info.get("exit_code"),
            "crash_reasons": report_info.get("crash_reasons", []),
            "gpu_device_failure": report_info.get("gpu_device_failure"),
            "summary_line": report_info.get("summary_line"),
            "cmdlist_close_fail": close_fail,
            "cmdlist_rec_fail": rec_fail,
        },
        "frame_stats_all": fs_all,
        "frame_stats_3d": fs_3d,
        "frame_stats_3d_wait": fs_3d_wait,
        "segments_3d": segments_3d,
        "phase_profile": phase_breakdown,
        "exec_lists_breakdown": exec_lists_breakdown,
        "cmdlist_counters": cmd_counters,
        "scene3d_counters": scene3d_counters,
        "unmatched_breakdown": unmatched_breakdown,
        "uma_material_stats": uma_material_stats,
        "uma_buffer_refresh": uma_buffer_refresh,
        "raw_descriptor_work": raw_descriptor_work,
        "arena_refresh_telemetry": arena_refresh_telemetry,
        "recording_workload": recording_workload,
        "a06_maint_pass": a06_maint_pass,
        "pso_prewarm": pso_prewarm,
        "translated_stats": translated_stats,
        "descriptor_pool_stats": descriptor_pool_stats,
        "fsr_xbox_stats": fsr_xbox_stats,
        "vram_peak": vram_peak,
        "vram_metrics": vram_metrics,
        "process_memory": summarize_process_memory(verify_dir),
        "captures": captures_summary,
        "inputs": inputs_summary,
    }

    if live_launcher is not None:
        report["meta"]["observation_interrupted"] = observation_interrupted
        _classify_live_exit(report["meta"], *live_launcher)
    if write_report:
        payload = json.dumps(report, indent=2, ensure_ascii=False) + "\n"
        if report_output is not None:
            report_output.write(payload)
            report["report_path"] = str(report_output.name)
        else:
            out_file = report_out if report_out is not None else (verify_dir / "playtest_report.json")
            out_file = (out_file.parent.resolve() / out_file.name) if exclusive_report else out_file.resolve()
            out_file.parent.mkdir(parents=True, exist_ok=True)
            with out_file.open("x" if exclusive_report else "w", encoding="utf-8") as output:
                output.write(payload)
            report["report_path"] = str(out_file)

    return report


def _fmt_num(val: Any, suffix: str = "", digits: int = 2) -> str:
    if val is None:
        return "n/a"
    if isinstance(val, int):
        return f"{val:,}{suffix}"
    if isinstance(val, float):
        return f"{val:,.{digits}f}{suffix}"
    return f"{val}{suffix}"


def format_console_report(report: Dict[str, Any]) -> str:
    """Render a clean pure-ASCII console table for playtest_report.json."""
    meta = report.get("meta", {})
    fs_all = report.get("frame_stats_all", {})
    fs_3d = report.get("frame_stats_3d", {})
    fs_3d_wait = report.get("frame_stats_3d_wait", {})
    pp = report.get("phase_profile", {})
    exec_bd = report.get("exec_lists_breakdown", {})
    s3d = report.get("scene3d_counters", {})
    unm_bd = report.get("unmatched_breakdown", {})
    uma_mat = report.get("uma_material_stats", {})
    tr_stats = report.get("translated_stats", {})
    desc_pool_stats = report.get("descriptor_pool_stats", {})
    uma_buf_ref = report.get("uma_buffer_refresh", {})
    raw_desc_work = report.get("raw_descriptor_work", {})
    arena_ref = report.get("arena_refresh_telemetry", {})
    rec_work = report.get("recording_workload", {})
    a06_maint = report.get("a06_maint_pass", {})
    pso_prewarm = report.get("pso_prewarm", {})
    proc_mem = report.get("process_memory", {})
    fsr_stats = report.get("fsr_xbox_stats", {})
    vram = report.get("vram_peak", {})
    vram_m = report.get("vram_metrics", {})
    caps = report.get("captures", {})
    inps = report.get("inputs", {})
    segs = report.get("segments_3d", {})

    def _fps_pair(obj: Dict[str, Any]) -> str:
        med = obj.get("fps_median")
        p95 = obj.get("fps_p95")
        if p95 is None:
            p95_ms = obj.get("dt_p95_ms")
            if isinstance(p95_ms, (int, float)) and float(p95_ms) > 0.0:
                p95 = round(1000.0 / float(p95_ms), 1)
        return f"{_fmt_num(med, digits=1)}/{_fmt_num(p95, digits=1)}"

    lines: List[str] = []
    sep = "=" * 84
    sub = "-" * 84
    lines.append(sep)
    lines.append(f"  AUTO PLAYTEST REPORT : {Path(report.get('verify_dir', '')).name}")
    lines.append(sep)
    lines.append(
        f"  PID: {meta.get('pid', 'n/a')} | Elapsed: {_fmt_num(meta.get('elapsed_s'), 's')} | "
        f"Status: {meta.get('exit_status', 'unknown')} (crashed={meta.get('crashed')}) | "
        f"Mode: {meta.get('debugger_mode', 'n/a')}"
    )
    if meta.get("summary_line"):
        lines.append(f"  Summary: {meta['summary_line']}")
    phase_profile = meta.get("phase_profile_enabled")
    if phase_profile in (0, 1):
        lines.append(f"  Stage timing: {'enabled' if phase_profile else 'disabled'}")
    if meta.get("crash_reasons"):
        lines.append(f"  Crash Reasons: {'; '.join(meta['crash_reasons'])}")
    if meta.get("gpu_device_failure"):
        lines.append(f"  GPU device failure: {meta['gpu_device_failure']}")

    lines.append(sub)
    lines.append("  FRAME PERFORMANCE")
    lines.append(
        f"  {'Series':<18} {'Frames':>8} {'Med ms':>9} {'P95 ms':>9} {'Avg ms':>9} "
        f"{'Med/P95 FPS':>12} {'GB Avg/Max':>13}"
    )
    lines.append(
        f"  {'all_presents':<18} {_fmt_num(fs_all.get('presents')):>8} "
        f"{_fmt_num(fs_all.get('dt_median_ms')):>9} {_fmt_num(fs_all.get('dt_p95_ms')):>9} "
        f"{_fmt_num(fs_all.get('dt_avg_ms')):>9} {_fps_pair(fs_all):>12} {'-':>13}"
    )
    gb_str = f"{_fmt_num(fs_3d.get('gb_draws_avg'), digits=0)}/{_fmt_num(fs_3d.get('gb_draws_max'))}"
    lines.append(
        f"  {'3d_overall':<18} {_fmt_num(fs_3d.get('frames')):>8} "
        f"{_fmt_num(fs_3d.get('dt_median_ms')):>9} {_fmt_num(fs_3d.get('dt_p95_ms')):>9} "
        f"{_fmt_num(fs_3d.get('dt_avg_ms')):>9} {_fps_pair(fs_3d):>12} {gb_str:>13}"
    )

    seg_map = segs.get("segments", {})
    if segs.get("mode") == "timeline_segmented" and seg_map:
        for seg_name, sv in seg_map.items():
            sgb = f"{_fmt_num(sv.get('gb_draws_avg'), digits=0)}/-"
            lines.append(
                f"  {seg_name[:18]:<18} {_fmt_num(sv.get('frames')):>8} "
                f"{_fmt_num(sv.get('dt_median_ms')):>9} {_fmt_num(sv.get('dt_p95_ms')):>9} "
                f"{_fmt_num(sv.get('dt_avg_ms')):>9} {_fps_pair(sv):>12} {sgb:>13}"
            )
    else:
        lines.append("  (Segment split 3d_first_60s / 3d_later_flow requires telemetry_timeline.jsonl)")

    lines.append(sub)
    if meta.get("phase_profile_enabled") == 0:
        lines.append("  PHASE PROFILE: instrumentation disabled")
    elif not pp:
        lines.append("  PHASE PROFILE: telemetry unavailable")
    else:
        lines.append("  PHASE PROFILE BREAKDOWN")
        lines.append(f"  {'Phase':<18} {'Count':>12} {'Total ms':>13} {'ms / 3D Frame':>15}")
        key_order = [
            "tryDispatch",
            "defFlush",
            "matExtract",
            "execLists",
            "srvWrite",
            "csmPass",
            "deferredPass",
            "batchFlush",
            "sweep",
            "cbvStage",
            "flush",
            "nativeClose",
            "compute",
        ]
        for k in key_order:
            ev = pp.get(k, {})
            cnt = ev.get("count")
            tot = ev.get("total_ms")
            per = ev.get("ms_per_3d_frame")
            if k == "compute" and not cnt and not tot:
                continue
            lines.append(
                f"  {k:<18} {_fmt_num(cnt):>12} {_fmt_num(tot):>13} {_fmt_num(per):>15}"
            )
        cs_us = pp.get("compute_us_per_dispatch")
        cs_sub = pp.get("compute_subphase")
        if isinstance(cs_sub, dict) and cs_sub:
            sub_parts = [f"{sk}={_fmt_num(sv.get('total_ms'), 'ms')}" for sk, sv in cs_sub.items() if isinstance(sv, dict)]
            if cs_us is not None:
                sub_parts.insert(0, f"us/disp={_fmt_num(cs_us)}")
            lines.append("  CS_SUBPH : " + " | ".join(sub_parts[:5]))
            if len(sub_parts) > 5:
                lines.append("             " + " | ".join(sub_parts[5:]))

        if isinstance(exec_bd, dict) and exec_bd.get("available"):
            avg_ka = exec_bd.get("avgKeepAlivePerExec")
            ef_cnt = exec_bd.get("execFailedCount")
            hdr_notes: List[str] = []
            if avg_ka is not None:
                hdr_notes.append(f"avgKeepAlivePerExec={_fmt_num(avg_ka, digits=2)}")
            if ef_cnt is not None:
                hdr_notes.append(f"execFailed={_fmt_num(ef_cnt)}")
            ka_note = f" ({', '.join(hdr_notes)})" if hdr_notes else ""
            lines.append(sub)
            lines.append(f"  EXEC_LISTS SUB-BREAKDOWN{ka_note}")
            lines.append(f"  {'Sub-Phase':<24} {'Total ms':>13} {'ms / 3D Frame':>15} {'% of execLists':>16}")
            exec_total_ms = float(pp.get("execLists", {}).get("total_ms") or 0.0)
            sub_keys_to_show = list(_EXEC_LISTS_SUBPHASES)
            if isinstance(exec_bd.get("execFailed"), dict):
                sub_keys_to_show.append("execFailed")
            for sub_k in sub_keys_to_show:
                sev = exec_bd.get(sub_k)
                if not isinstance(sev, dict):
                    continue
                stot = sev.get("total_ms")
                sper = sev.get("ms_per_3d_frame")
                pct_str = (
                    f"{(float(stot) / exec_total_ms * 100.0):.1f}%"
                    if exec_total_ms > 0.0 and isinstance(stot, (int, float))
                    else "n/a"
                )
                lines.append(
                    f"  {sub_k:<24} {_fmt_num(stot):>13} {_fmt_num(sper):>15} {pct_str:>16}"
                )
            acct = exec_bd.get("accounted")
            unacct = exec_bd.get("unaccounted")
            if isinstance(acct, dict) and exec_total_ms > 0.0:
                a_pct = f"{float(acct['pct_of_exec_lists']):.1f}%" if acct.get("pct_of_exec_lists") is not None else "n/a"
                lines.append(
                    f"  {'accounted_sum':<24} {_fmt_num(acct.get('total_ms')):>13} "
                    f"{_fmt_num(acct.get('ms_per_3d_frame')):>15} {a_pct:>16}"
                )
            if isinstance(unacct, dict) and unacct.get("total_ms") is not None:
                u_pct = f"{float(unacct['pct_of_exec_lists']):.1f}%" if unacct.get("pct_of_exec_lists") is not None else "n/a"
                lines.append(
                    f"  {'unaccounted_gap':<24} {_fmt_num(unacct.get('total_ms')):>13} "
                    f"{_fmt_num(unacct.get('ms_per_3d_frame')):>15} {u_pct:>16}"
                )
        else:
            lines.append("  EXEC_LISTS SUB-BREAKDOWN: n/a (not emitted in this run)")

    lines.append(sub)
    lines.append(
        f"  SCENE3D  : presented={_fmt_num(s3d.get('scene3d_presented'))} | "
        f"gb_draws={_fmt_num(s3d.get('gb_draws_total'))} | "
        f"cull_hdrs={_fmt_num(s3d.get('cull_hdrs'))} | "
        f"mat_matched={_fmt_num(s3d.get('matrices_matched'))} | "
        f"unmatched={_fmt_num(s3d.get('unmatched'))}"
    )
    if isinstance(fs_3d_wait, dict) and fs_3d_wait:
        gpu_avg = fs_3d_wait.get("gpu_frame_avg_ms")
        gpu_max = fs_3d_wait.get("gpu_frame_max_ms")
        gpu_copy = fs_3d_wait.get("gpu_copy_avg_ms")
        gpu_active = fs_3d_wait.get("gpu_active_avg_ms")
        gpu_busy = fs_3d_wait.get("gpu_busy_pct")
        non_3d_gap = fs_3d_wait.get("non_3d_gap_ms")
        non_3d_frames = fs_3d_wait.get("non_3d_gap_frames")
        if any(v is not None for v in (gpu_avg, gpu_max, gpu_copy, gpu_active, gpu_busy, non_3d_gap)):
            gpu_line = (
                f"  GPU/WAIT : gpuAvgMs={_fmt_num(gpu_avg)} | "
                f"gpuMaxMs={_fmt_num(gpu_max)} | "
                f"gpuCopyAvgMs={_fmt_num(gpu_copy)} | "
                f"non3dGapMs={_fmt_num(non_3d_gap)} (frames={_fmt_num(non_3d_frames)})"
            )
            if gpu_active is not None or gpu_busy is not None:
                gpu_line += f" | gpuActiveMs={_fmt_num(gpu_active)} | gpuBusy={_fmt_num(gpu_busy, '%', 1)}"
            lines.append(gpu_line)
    if isinstance(unm_bd, dict) and unm_bd.get("available"):
        unm_parts = [
            f"{canon}={_fmt_num(unm_bd.get(canon))}"
            for canon, _ in _UNMATCHED_BREAKDOWN_SPECS
            if unm_bd.get(canon) is not None
        ]
        if unm_parts:
            lines.append("  UNMATCHED: " + " | ".join(unm_parts))
    if isinstance(uma_mat, dict) and uma_mat.get("available"):
        uma_parts = [
            f"{canon}={_fmt_num(uma_mat.get(canon))}"
            for canon, _ in _UMA_MATERIAL_SPECS
            if uma_mat.get(canon) is not None
        ]
        extra_uma = uma_mat.get("extra", {})
        if isinstance(extra_uma, dict):
            for k, v in extra_uma.items():
                if isinstance(v, dict) and "count" in v and "ms" in v:
                    uma_parts.append(f"{k}={_fmt_num(v['count'])}({_fmt_num(v['ms'], 'ms')})")
                else:
                    uma_parts.append(f"{k}={_fmt_num(v)}")
        if uma_parts:
            lines.append("  UMA/MAT  : " + " | ".join(uma_parts[:4]))
            if len(uma_parts) > 4:
                lines.append("             " + " | ".join(uma_parts[4:]))
    if isinstance(uma_buf_ref, dict) and uma_buf_ref:
        skip_d = uma_buf_ref.get("skip") if isinstance(uma_buf_ref.get("skip"), dict) else {}
        topt_d = uma_buf_ref.get("tableOpt") if isinstance(uma_buf_ref.get("tableOpt"), dict) else {}
        tbl_d = uma_buf_ref.get("tbl") if isinstance(uma_buf_ref.get("tbl"), dict) else {}
        def_sync = uma_buf_ref.get("defSync")
        def_str = (
            f"{_fmt_num(def_sync.get('count'))}({_fmt_num(def_sync.get('mb'), 'MB')})"
            if isinstance(def_sync, dict)
            else _fmt_num(def_sync)
        )
        bindless_d = uma_buf_ref.get("bindlessAttr") if isinstance(uma_buf_ref.get("bindlessAttr"), dict) else {}
        summary_d = uma_buf_ref.get("summaryAttr") if isinstance(uma_buf_ref.get("summaryAttr"), dict) else {}
        uma_buf_line = (
            f"  UMA_BUF  : calls={_fmt_num(uma_buf_ref.get('calls'))} | defSync={def_str} | "
            f"hash={_fmt_num(skip_d.get('hash'))} | roClean={_fmt_num(skip_d.get('roClean'))} | "
            f"tblScans={_fmt_num(tbl_d.get('scans'))} | tblMemo={_fmt_num(topt_d.get('memo'))}"
        )
        if bindless_d:
            uma_buf_line += (
                f" | bindlessAttr(rel={_fmt_num(bindless_d.get('rel'))},unrel={_fmt_num(bindless_d.get('unrel'))},"
                f"unk={_fmt_num(bindless_d.get('unk'))},mis={_fmt_num(bindless_d.get('regMis'))})"
            )
        if summary_d:
            uma_buf_line += (
                f" | summaryAttr(rel={_fmt_num(summary_d.get('rel'))},unrel={_fmt_num(summary_d.get('unrel'))},"
                f"unk={_fmt_num(summary_d.get('unk'))})"
            )
        lines.append(uma_buf_line)
    if isinstance(a06_maint, dict) and a06_maint:
        lines.append(
            f"  A06_MAINT: passes={_fmt_num(a06_maint.get('passes'))} | "
            f"wallUs={_fmt_num(a06_maint.get('wallUs'))} | maxUs={_fmt_num(a06_maint.get('maxUs'))}"
        )
        steps_d = a06_maint.get("stepsUs") if isinstance(a06_maint.get("stepsUs"), dict) else {}
        if steps_d:
            lines.append("             stepsUs: " + " | ".join(f"{k}={v}" for k, v in steps_d.items()))
    if isinstance(arena_ref, dict) and arena_ref:
        j_d = arena_ref.get("journal") if isinstance(arena_ref.get("journal"), dict) else {}
        sj_d = arena_ref.get("submitJournal") if isinstance(arena_ref.get("submitJournal"), dict) else {}
        us_d = arena_ref.get("us") if isinstance(arena_ref.get("us"), dict) else {}
        lines.append(
            f"  ARENA_REF: init4k={_fmt_num(arena_ref.get('initialRead4k'))} | "
            f"exist4k={_fmt_num(arena_ref.get('existingRead4k'))} | "
            f"journal={_fmt_num(j_d.get('ok'))}/{_fmt_num(j_d.get('fail'))} | "
            f"subJ={_fmt_num(sj_d.get('ok'))}/{_fmt_num(sj_d.get('fail'))} | "
            f"readUs={_fmt_num(us_d.get('read'))} | syncUs={_fmt_num(us_d.get('sync'))}"
        )
    if isinstance(raw_desc_work, dict) and raw_desc_work:
        lines.append(
            f"  RAW_DESC : srvStaged={_fmt_num(raw_desc_work.get('srvStaged'))} | "
            f"matHistHit={_fmt_num(raw_desc_work.get('matHistoryHit'))} | "
            f"matDecode={_fmt_num(raw_desc_work.get('matDecode'))} | "
            f"matVisit={_fmt_num(raw_desc_work.get('matVisit'))}"
        )
    if isinstance(pso_prewarm, dict) and pso_prewarm:
        cp = pso_prewarm.get("compute_prewarm", {})
        gp = pso_prewarm.get("graphics_prewarm", {})
        mp = pso_prewarm.get("menu_prewarm", {})
        pw_parts: List[str] = []
        if isinstance(cp, dict) and cp:
            pw_parts.append(f"cs={_fmt_num(cp.get('ready'))}/{_fmt_num(cp.get('queued'))}(fail={_fmt_num(cp.get('failed'))})")
        if isinstance(gp, dict) and gp:
            pw_parts.append(
                f"gfx={_fmt_num(gp.get('ready'))}/{_fmt_num(gp.get('queued'))}"
                f"(stale={_fmt_num(gp.get('stale'))},fail={_fmt_num(gp.get('failed'))})"
            )
        if isinstance(mp, dict) and mp:
            pw_parts.append(
                f"menu={mp.get('state', '?')}/{mp.get('reason', '?')}"
                f"(cached={_fmt_num(mp.get('cached'))},comp={_fmt_num(mp.get('compiled'))},"
                f"ms={_fmt_num(mp.get('elapsedMs'))})"
            )
        if isinstance(rec_work, dict) and rec_work:
            pw_parts.append(f"csRec={_fmt_num(rec_work.get('nativeCsTotal'))}")
            pw_parts.append(f"gfxRec={_fmt_num(rec_work.get('nativeGfxDirect'))}")
        if pw_parts:
            lines.append("  PREWARM  : " + " | ".join(pw_parts))
    if isinstance(tr_stats, dict) and tr_stats.get("available"):
        if any(tr_stats.get(k) is not None for k in (_TRANSLATED_PACK_KEYS + _TRANSLATED_INDIRECT_KEYS)):
            lines.append(
                f"  TR_PACK  : loaded={_fmt_num(tr_stats.get('loaded'))} | "
                f"entries={_fmt_num(tr_stats.get('entries'))} | "
                f"cs={_fmt_num(tr_stats.get('csCreated'))}/{_fmt_num(tr_stats.get('csFailed'))} | "
                f"vsPs={_fmt_num(tr_stats.get('vsPsCreated'))} | "
                f"msPs={_fmt_num(tr_stats.get('msPsCreated'))} | "
                f"csRecorded={_fmt_num(tr_stats.get('csRecorded'))}"
            )
            lines.append(
                f"  TR_GFX   : gfxIdx={_fmt_num(tr_stats.get('gfxIdx'))} | "
                f"gfxInst={_fmt_num(tr_stats.get('gfxInst'))} | "
                f"gfxMesh={_fmt_num(tr_stats.get('gfxMesh'))} | "
                f"gfxSkip={_fmt_num(tr_stats.get('gfxSkip'))} | "
                f"gfxNoOv={_fmt_num(tr_stats.get('gfxNoOv'))}"
            )
            lines.append(
                f"  TR_IND   : indDraw={_fmt_num(tr_stats.get('indDraw'))} | "
                f"indIdx={_fmt_num(tr_stats.get('indIdx'))} | "
                f"indDisp={_fmt_num(tr_stats.get('indDisp'))} | "
                f"indMesh={_fmt_num(tr_stats.get('indMesh'))} | "
                f"indSkip={_fmt_num(tr_stats.get('indSkip'))}"
            )
        skips = tr_stats.get("skip_breakdown", {})
        if isinstance(skips, dict) and skips:
            nz = [f"{k}={_fmt_num(v)}" for k, v in skips.items() if isinstance(v, (int, float)) and v > 0]
            if nz:
                lines.append("  TR_SKIP  : " + " | ".join(nz[:6]))
                if len(nz) > 6:
                    lines.append("             " + " | ".join(nz[6:12]))
                if len(nz) > 12:
                    lines.append("             " + " | ".join(nz[12:]))
            else:
                lines.append("  TR_SKIP  : all 0")
        clamp_batch = tr_stats.get("clamp_batch", {})
        if isinstance(clamp_batch, dict) and clamp_batch:
            cb_keys = [k for k in _CLAMP_BATCH_KEYS if k in clamp_batch]
            cb_keys.extend(k for k in clamp_batch if k not in cb_keys)
            cb_parts = [f"{k}={_fmt_num(clamp_batch[k])}" for k in cb_keys]
            lines.append("  TR_CLAMP : " + " | ".join(cb_parts))
        diag_parts = [
            f"{k}={_fmt_num(tr_stats.get(k))}"
            for k in _TRANSLATED_3D_DIAG_KEYS
            if tr_stats.get(k) is not None
        ]
        if diag_parts:
            lines.append("  TR_3DDIAG: " + " | ".join(diag_parts))
    if isinstance(desc_pool_stats, dict) and desc_pool_stats.get("available"):
        cm_parts = [
            f"{k}={_fmt_num(desc_pool_stats.get(k))}"
            for k in _CPU_MIRROR_SUMMARY_KEYS
            if desc_pool_stats.get(k) is not None
        ]
        if cm_parts:
            lines.append("  CPU_MIRR : " + " | ".join(cm_parts))
        dp_sec = desc_pool_stats.get("descriptor_pool_telemetry")
        if isinstance(dp_sec, dict) and dp_sec:
            dp_parts: List[str] = []
            for k, v in dp_sec.items():
                if isinstance(v, dict):
                    if "count" in v and "ms" in v:
                        dp_parts.append(f"{k}={_fmt_num(v['count'])}({_fmt_num(v['ms'], 'ms')})")
                    else:
                        inner = ",".join(f"{ik}={_fmt_num(iv)}" for ik, iv in v.items())
                        dp_parts.append(f"{k}=({inner})")
                else:
                    dp_parts.append(f"{k}={_fmt_num(v)}")
            if dp_parts:
                lines.append("  DESC_POOL: " + " | ".join(dp_parts[:5]))
                for start in range(5, len(dp_parts), 5):
                    lines.append("             " + " | ".join(dp_parts[start : start + 5]))
    if isinstance(fsr_stats, dict) and fsr_stats.get("available"):
        fsr_parts: List[str] = []
        if fsr_stats.get("shim_disabled"):
            fsr_parts.append("shim=disabled")
        flat_fsr = fsr_stats.get("flat", {})
        if isinstance(flat_fsr, dict) and flat_fsr:
            handled_keys = set()
            if "provider" in flat_fsr:
                fsr_parts.append(f"provider={flat_fsr['provider']}")
                handled_keys.add("provider")
            for k in (
                "create_sdk_ok",
                "query_ok",
                "dispatch_sdk_ok",
                "dispatch_fb_ok",
                "dispatch_fail",
            ):
                if k in flat_fsr:
                    fsr_parts.append(f"{k}={_fmt_num(flat_fsr[k])}")
                    handled_keys.add(k)
            if "render" in flat_fsr or "display" in flat_fsr:
                r_str = str(flat_fsr.get("render", "n/a"))
                d_str = str(flat_fsr.get("display", "n/a"))
                fsr_parts.append(f"res={r_str}->{d_str}")
                handled_keys.update(("render", "display"))
            for k in ("depth_fmt", "has_mv"):
                if k in flat_fsr:
                    fsr_parts.append(f"{k}={_fmt_num(flat_fsr[k])}")
                    handled_keys.add(k)
            if "last_error" in flat_fsr:
                err_str = str(flat_fsr["last_error"])
                stage = flat_fsr.get("last_fail_stage")
                if stage and str(stage) != "none":
                    fsr_parts.append(f"last_error={err_str}({stage})")
                else:
                    fsr_parts.append(f"last_error={err_str}")
                handled_keys.update(("last_error", "last_fail_stage"))
            if "fsr_xbox_telemetry" not in fsr_stats.get("sections", {}):
                for k, v in flat_fsr.items():
                    if k in handled_keys:
                        continue
                    if isinstance(v, dict) and "count" in v and "ms" in v:
                        fsr_parts.append(f"{k}={_fmt_num(v['count'])}({_fmt_num(v['ms'], 'ms')})")
                    else:
                        fsr_parts.append(f"{k}={_fmt_num(v)}")
        elif fsr_stats.get("staged_files") and not fsr_stats.get("shim_disabled"):
            fsr_parts.append("staged=" + ",".join(str(x) for x in fsr_stats["staged_files"]))
        if fsr_parts:
            lines.append("  FSR XBOX : " + " | ".join(fsr_parts[:5]))
            if len(fsr_parts) > 5:
                lines.append("             " + " | ".join(fsr_parts[5:]))
    if vram.get("samples_found", 0) > 0:
        def _fmt_vram_row(label: str, d: Dict[str, Any], suffix_note: str) -> str:
            parts = [
                f"dxgiLocal={_fmt_num(d.get('dxgiLocalUsageMB'), '', 1)}/"
                f"{_fmt_num(d.get('dxgiLocalBudgetMB'), 'MB', 1)}",
            ]
            if d.get("dxgiNonLocalUsageMB") is not None:
                parts.append(f"nonLocal={_fmt_num(d.get('dxgiNonLocalUsageMB'), 'MB', 1)}")
            parts.append(f"srvTex={_fmt_num(d.get('srvTexMB'), 'MB', 1)}")
            parts.append(f"umaL1={_fmt_num(d.get('umaL1MB'), 'MB', 1)}")
            if d.get("internalL1MB") is not None:
                parts.append(f"intL1={_fmt_num(d.get('internalL1MB'), 'MB', 1)}")
            if d.get("stagingMB") is not None:
                parts.append(f"stg={_fmt_num(d.get('stagingMB'), 'MB', 1)}")
            parts.append(f"reclaims={_fmt_num(d.get('reclaims'))}")
            return f"  {label:<11}: " + " | ".join(parts) + suffix_note

        v_peak_d = vram_m.get("peak") if isinstance(vram_m, dict) and vram_m.get("peak") else {
            "dxgiLocalUsageMB": vram.get("dxgi_local_usage_mb"),
            "dxgiLocalBudgetMB": vram.get("dxgi_local_budget_mb"),
            "dxgiNonLocalUsageMB": vram.get("dxgi_nonlocal_usage_mb"),
            "srvTexMB": vram.get("srv_tex_mb"),
            "umaL1MB": vram.get("uma_l1_mb"),
            "internalL1MB": vram.get("internal_l1_mb"),
            "stagingMB": vram.get("staging_mb"),
            "reclaims": vram.get("reclaims"),
        }
        lines.append(
            _fmt_vram_row("VRAM PEAK", v_peak_d, f" (n={vram.get('samples_found')})")
        )
        v_steady_d = vram_m.get("steady_state") if isinstance(vram_m, dict) else None
        if isinstance(v_steady_d, dict) and int(v_steady_d.get("sample_count", 0)) > 0:
            lines.append(
                _fmt_vram_row(
                    "VRAM STEADY",
                    v_steady_d,
                    f" ({v_steady_d.get('basis', 'n/a')}, n={v_steady_d.get('sample_count')})",
                )
            )
    else:
        lines.append("  VRAM PEAK  : n/a (no [pc_compat][vram_snapshot]/[vram] telemetry lines in this run)")

    lines.append(
        f"  ARTIFACTS: captures={caps.get('total', 0)} (ui={caps.get('ui_count', 0)}, "
        f"3d={caps.get('3d_count', 0)}, non_solid_3d={caps.get('non_solid_3d_count', 0)}) | "
        f"live_inputs={inps.get('injected_count', 0)}"
    )
    if report.get("report_path"):
        lines.append(f"  JSON PATH: {report['report_path']}")
    if proc_mem.get("samples_found", 0) > 0:
        peak = proc_mem.get("sampled_peak", {})
        lines.append(
            f"  PROC_MEM : samples={_fmt_num(proc_mem.get('samples_found'))} | "
            f"peakPrivate={_fmt_num(peak.get('private_commit_mb'), 'MiB', 1)} | "
            f"peakWS={_fmt_num(peak.get('working_set_mb'), 'MiB', 1)}"
        )
    lines.append(sep)
    return "\n".join(lines)


