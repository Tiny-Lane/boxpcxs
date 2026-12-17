#!/usr/bin/env python3
"""Run a passive title playtest and capture runtime telemetry."""

from __future__ import annotations

import argparse
from contextlib import ExitStack, contextmanager
import ctypes
from ctypes import wintypes
import datetime as dt
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import statistics
import subprocess
import tempfile
import sys
import time
import uuid
from typing import Any, Dict, Iterator, List, Optional, TextIO, Tuple

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from collectors.telemetry_fields import parse_telemetry_text
from collectors.timeline import PROCESS_MEMORY_TIMELINE, TELEMETRY_TIMELINE

try:
    from PIL import Image
except ImportError:  # pragma: no cover
    Image = None  # type: ignore[assignment]


SCRIPT_DIR = Path(__file__).resolve().parent


# ---------------------------------------------------------------------------
# Win32 process counters, window discovery & PrintWindow screenshot capture
# ---------------------------------------------------------------------------

if os.name == "nt":
    _user32 = ctypes.windll.user32
    _gdi32 = ctypes.windll.gdi32
    _kernel32 = ctypes.windll.kernel32
    _psapi = ctypes.windll.psapi

    class _PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD),
            ("PageFaultCount", wintypes.DWORD),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
            ("PrivateUsage", ctypes.c_size_t),
        ]

    _kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    _kernel32.OpenProcess.restype = wintypes.HANDLE
    _kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    _kernel32.CloseHandle.restype = wintypes.BOOL
    _kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    _kernel32.WaitForSingleObject.restype = wintypes.DWORD
    _kernel32.CreateEventW.argtypes = [wintypes.LPVOID, wintypes.BOOL, wintypes.BOOL, wintypes.LPCWSTR]
    _kernel32.CreateEventW.restype = wintypes.HANDLE
    _kernel32.SetEvent.argtypes = [wintypes.HANDLE]
    _kernel32.SetEvent.restype = wintypes.BOOL
    _psapi.GetProcessMemoryInfo.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(_PROCESS_MEMORY_COUNTERS_EX),
        wintypes.DWORD,
    ]
    _psapi.GetProcessMemoryInfo.restype = wintypes.BOOL

    class _RECT(ctypes.Structure):
        _fields_ = [
            ("L", ctypes.c_long),
            ("T", ctypes.c_long),
            ("R", ctypes.c_long),
            ("B", ctypes.c_long),
        ]

    class _BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", wintypes.DWORD),
            ("biWidth", ctypes.c_long),
            ("biHeight", ctypes.c_long),
            ("biPlanes", wintypes.WORD),
            ("biBitCount", wintypes.WORD),
            ("biCompression", wintypes.DWORD),
            ("biSizeImage", wintypes.DWORD),
            ("biXPelsPerMeter", ctypes.c_long),
            ("biYPelsPerMeter", ctypes.c_long),
            ("biClrUsed", wintypes.DWORD),
            ("biClrImportant", wintypes.DWORD),
        ]

    _EnumWindowsProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    _user32.FindWindowW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR]
    _user32.FindWindowW.restype = wintypes.HWND


def find_target_window(
    window_class: str = "",
    window_title: str = "",
    target_pid: Optional[int] = None,
) -> Tuple[int, int]:
    """Return (hwnd, pid) for the game window, or (0, 0) if not found."""
    if os.name != "nt":
        return 0, 0

    hwnd = int(_user32.FindWindowW(window_class or None, window_title or None) or 0) if (window_class or window_title) else 0
    if hwnd and _user32.IsWindowVisible(hwnd):
        pid_val = wintypes.DWORD(0)
        _user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid_val))
        if target_pid is None or int(pid_val.value) == target_pid:
            return hwnd, int(pid_val.value)

    if target_pid and target_pid > 0:
        best = [0, 0]

        def _cb(cur_hwnd: int, _lparam: int) -> bool:
            p = wintypes.DWORD(0)
            _user32.GetWindowThreadProcessId(cur_hwnd, ctypes.byref(p))
            if int(p.value) != target_pid or not _user32.IsWindowVisible(cur_hwnd):
                return True
            rect = _RECT()
            if not _user32.GetWindowRect(cur_hwnd, ctypes.byref(rect)):
                return True
            area = max(0, rect.R - rect.L) * max(0, rect.B - rect.T)
            if area > best[1]:
                best[0], best[1] = int(cur_hwnd), area
            return True

        _user32.EnumWindows(_EnumWindowsProc(_cb), 0)
        if best[0]:
            return best[0], target_pid

    return 0, 0


def _open_memory_sample_handle(pid: int) -> Optional[int]:
    if os.name != "nt":
        return None
    process_query_limited_information = 0x1000
    synchronize = 0x00100000
    return _kernel32.OpenProcess(process_query_limited_information | synchronize, False, pid)


def _sample_process_memory(handle: int) -> Optional[Dict[str, int]]:
    """Read Win32 process memory counters in bytes."""
    wait_timeout = 0x102  # A running process has an unsignaled handle.
    if _kernel32.WaitForSingleObject(handle, 0) != wait_timeout:
        return None

    counters = _PROCESS_MEMORY_COUNTERS_EX()
    counters.cb = ctypes.sizeof(counters)
    if not _psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
        return None
    if counters.PrivateUsage == 0:
        return None  # The game may have exited while the query was in flight.
    return {
        "private_bytes": counters.PrivateUsage,
        "working_set_bytes": counters.WorkingSetSize,
        "lifetime_peak_working_set_bytes": counters.PeakWorkingSetSize,
    }


def capture_window_png(hwnd: int, out_path: Path) -> Dict[str, Any]:
    """Capture hwnd via PrintWindow(PW_RENDERFULLCONTENT=2) and save as PNG."""
    result: Dict[str, Any] = {
        "ok": False,
        "width": 0,
        "height": 0,
        "size_bytes": 0,
        "is_non_solid": False,
    }
    if os.name != "nt" or not hwnd or Image is None:
        return result

    rect = _RECT()
    if not _user32.GetWindowRect(hwnd, ctypes.byref(rect)):
        return result
    w = int(rect.R - rect.L)
    h = int(rect.B - rect.T)
    if w < 64 or h < 64:
        return result

    hdc_win = _user32.GetWindowDC(hwnd)
    if not hdc_win:
        return result
    hdc_mem = _gdi32.CreateCompatibleDC(hdc_win)
    hbmp = _gdi32.CreateCompatibleBitmap(hdc_win, w, h)
    old_obj = _gdi32.SelectObject(hdc_mem, hbmp)
    try:
        # PW_RENDERFULLCONTENT = 2; a failed capture must not count as a frame.
        if not _user32.PrintWindow(hwnd, hdc_mem, 2):
            return result
        # GetDIBits requires the bitmap not to be selected into a DC.
        _gdi32.SelectObject(hdc_mem, old_obj)
        bmi = _BITMAPINFOHEADER()
        bmi.biSize = ctypes.sizeof(_BITMAPINFOHEADER)
        bmi.biWidth = w
        bmi.biHeight = -h  # top-down DIB
        bmi.biPlanes = 1
        bmi.biBitCount = 32
        buf = ctypes.create_string_buffer(w * h * 4)
        rows_read = _gdi32.GetDIBits(hdc_mem, hbmp, 0, h, buf, ctypes.byref(bmi), 0)
        if rows_read != h:
            return result
        img = Image.frombuffer("RGBA", (w, h), buf.raw, "raw", "BGRA", 0, 1).convert("RGB")
        non_solid = _probe_non_solid(img)
        partial_path = out_path.with_suffix(".png.tmp")
        try:
            out_path.parent.mkdir(parents=True, exist_ok=True)
            img.save(str(partial_path), format="PNG")
            size_bytes = partial_path.stat().st_size
            partial_path.replace(out_path)
        except OSError as exc:
            # A failed screenshot must leave telemetry active and never publish a partial PNG.
            try:
                partial_path.unlink(missing_ok=True)
            except OSError:
                pass
            print(f"[auto_playtest] screenshot {out_path.name} failed: {exc}", file=sys.stderr, flush=True)
            return result
        result["ok"] = True
        result["width"] = w
        result["height"] = h
        result["size_bytes"] = size_bytes
        result["is_non_solid"] = non_solid
        return result
    finally:
        _gdi32.SelectObject(hdc_mem, old_obj)
        _gdi32.DeleteObject(hbmp)
        _gdi32.DeleteDC(hdc_mem)
        _user32.ReleaseDC(hwnd, hdc_win)


# ---------------------------------------------------------------------------
# Atomic live input writer
# ---------------------------------------------------------------------------

def _atomic_write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=path.name + ".", suffix=".tmp")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(text.encode("utf-8"))
        # The game input reader briefly holds the live file open on
        # every poll; under full CPU load a replace can contend for
        # seconds. Retry across a two-second window before failing.
        for attempt in range(100):
            try:
                os.replace(tmp, path)
                return
            except OSError:
                if attempt == 99:
                    raise
                time.sleep(0.02)
    finally:
        Path(tmp).unlink(missing_ok=True)


class LiveInputWriter:
    """Writes monotonic SEQ commands to PC_COMPAT_GAMEINPUT_LIVE_FILE."""

    def __init__(self, path: Path) -> None:
        self.path = path
        self.seq = 0

    def send_hold(self, duration_ms: int, tokens: str) -> Tuple[int, str]:
        self.seq += 1
        dur = max(0, int(duration_ms))
        tok = tokens.strip()
        payload = f"SEQ {self.seq}\nHOLD {dur} {tok}\n"
        _atomic_write_text(self.path, payload)
        return self.seq, payload.strip().replace("\n", " | ")

    def send_clear(self) -> Tuple[int, str]:
        self.seq += 1
        payload = f"SEQ {self.seq}\nCLEAR\n"
        _atomic_write_text(self.path, payload)
        return self.seq, payload.strip().replace("\n", " | ")


# ---------------------------------------------------------------------------
if __package__:
    from .telemetry_analysis import (
        _extract_unmatched_breakdown,
        _extract_translated_stats,
        _first_int,
        _first_numeric,
        _fmt_num,
        _normalize_vram_kv,
        _probe_non_solid,
        _read_text_if_exists,
        analyze_verify_dir,
        format_console_report,
    )
else:
    from telemetry_analysis import (
        _extract_unmatched_breakdown,
        _extract_translated_stats,
        _first_int,
        _first_numeric,
        _fmt_num,
        _normalize_vram_kv,
        _probe_non_solid,
        _read_text_if_exists,
        analyze_verify_dir,
        format_console_report,
    )
# ---------------------------------------------------------------------------
# Scenario loader & real-time phase input scheduler
# ---------------------------------------------------------------------------

def _normalize_pause_menu_steps(
    steps: List[Dict[str, Any]],
    enable_pause_check: bool = False,
) -> List[Dict[str, Any]]:
    """Ensure MENU pause checks stay brief and unpause cleanly with B (preserving explicit B close steps)."""
    out: List[Dict[str, Any]] = []
    i = 0
    n = len(steps)
    while i < n:
        step = dict(steps[i])
        if step.get("stage") != "pause_menu_check":
            out.append(step)
            i += 1
            continue

        # Gather contiguous pause_menu_check steps as a single block
        block: List[Dict[str, Any]] = []
        while i < n and steps[i].get("stage") == "pause_menu_check":
            s = dict(steps[i])
            if enable_pause_check:
                s["enabled"] = True
            block.append(s)
            i += 1

        menu_indices = [
            idx
            for idx, s in enumerate(block)
            if str(s.get("command", "HOLD")).upper() == "HOLD"
            and str(s.get("tokens", "")).strip().upper() == "MENU"
        ]
        if len(menu_indices) == 1:
            open_idx = menu_indices[0]
            open_step = dict(block[open_idx])
            open_enabled = bool(open_step.get("enabled", True))
            open_step["duration_ms"] = int(open_step.get("duration_ms", 250))
            open_step["gap_sec"] = min(max(float(open_step.get("gap_sec", 1.5)), 1.2), 1.8)
            open_step["_pause_action"] = "open"
            explicit_close = None
            for candidate in block[open_idx + 1 :]:
                if str(candidate.get("command", "HOLD")).upper() == "HOLD" and str(candidate.get("tokens", "")).strip():
                    explicit_close = dict(candidate)
                    break
            if explicit_close is not None:
                explicit_close["enabled"] = open_enabled
                explicit_close["duration_ms"] = int(explicit_close.get("duration_ms", 250))
                explicit_close["gap_sec"] = max(float(explicit_close.get("gap_sec", 1.0)), 0.8)
                explicit_close["_pause_action"] = "close"
                unpause_step = explicit_close
            else:
                unpause_step = {
                    "stage": "pause_menu_check",
                    "enabled": open_enabled,
                    "delay_sec": 0.0,
                    "command": "HOLD",
                    "duration_ms": 250,
                    "tokens": "B",
                    "gap_sec": 1.0,
                    "note": "Unpause cleanly by pressing B after brief pause check",
                    "_pause_action": "close",
                }
            out.append(open_step)
            out.append(unpause_step)
        else:
            if len(menu_indices) >= 2:
                block[menu_indices[0]]["_pause_action"] = "open"
                block[menu_indices[0]]["gap_sec"] = min(max(float(block[menu_indices[0]].get("gap_sec", 1.5)), 1.2), 1.8)
                block[menu_indices[-1]]["_pause_action"] = "close"
            out.extend(block)
    return out


def load_scenario(path: Path, enable_pause_check: bool = False) -> Dict[str, Any]:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or "phases" not in data:
        raise ValueError(f"Invalid scenario JSON: {path}")
    ext = data.get("phases", {}).get("3d_extended_flow")
    if isinstance(ext, dict) and isinstance(ext.get("steps"), list):
        ext["steps"] = _normalize_pause_menu_steps(ext["steps"], enable_pause_check=enable_pause_check)
    return data


class PhaseInputScheduler:
    """Executes enabled steps for the active playtest phase without overlapping holds."""

    def __init__(self, scenario: Dict[str, Any]) -> None:
        self.phases_cfg: Dict[str, Any] = scenario.get("phases", {})
        self.current_phase: str = "boot"
        self.step_idx: int = 0
        self.next_fire_wall: float = 0.0
        self.done: bool = True
        self.active_steps: List[Dict[str, Any]] = []
        self.loop_phase: bool = False

    def enter_phase(self, phase: str, now_wall: float) -> None:
        self.current_phase = phase
        cfg = self.phases_cfg.get(phase, {})
        raw_steps = cfg.get("steps", []) if isinstance(cfg, dict) else []
        self.active_steps = [s for s in raw_steps if s.get("enabled", True)]
        self.loop_phase = bool(cfg.get("loop", False)) if isinstance(cfg, dict) else False
        self.step_idx = 0
        if self.active_steps:
            self.done = False
            first_delay = float(self.active_steps[0].get("delay_sec", 0.0))
            self.next_fire_wall = now_wall + max(0.0, first_delay)
        else:
            self.done = True
            self.next_fire_wall = float("inf")

    def poll_due_step(self, now_wall: float) -> Optional[Dict[str, Any]]:
        if self.done or not self.active_steps or now_wall < self.next_fire_wall:
            return None

        step = self.active_steps[self.step_idx]
        dur_sec = max(0.0, float(step.get("duration_ms", 0)) / 1000.0)
        gap_sec = max(0.0, float(step.get("gap_sec", 0.3)))

        self.step_idx += 1
        if self.step_idx >= len(self.active_steps):
            if self.loop_phase:
                self.step_idx = 0
                next_delay = float(self.active_steps[0].get("delay_sec", 0.0))
                self.next_fire_wall = now_wall + dur_sec + gap_sec + max(0.0, next_delay)
            else:
                self.done = True
                self.next_fire_wall = float("inf")
        else:
            next_delay = float(self.active_steps[self.step_idx].get("delay_sec", 0.0))
            self.next_fire_wall = now_wall + dur_sec + gap_sec + max(0.0, next_delay)

        return step

    def defer_to(self, min_next_fire_wall: float) -> None:
        if not self.done and self.next_fire_wall < min_next_fire_wall:
            self.next_fire_wall = min_next_fire_wall


def _detect_powershell_exe() -> str:
    for candidate in ("pwsh.exe", "pwsh", "powershell.exe", "powershell"):
        found = shutil.which(candidate)
        if found:
            return found
    return "powershell.exe"


def _parse_extra_env(items: List[str]) -> Dict[str, str]:
    parsed: Dict[str, str] = {}
    for item in items:
        if "=" not in item:
            raise ValueError(f"Invalid --extra-env '{item}': expected KEY=VAL")
        k, v = item.split("=", 1)
        k = k.strip()
        if not k:
            raise ValueError(f"Invalid --extra-env '{item}': empty key")
        parsed[k] = v
    return parsed


def _build_launch_command(args: argparse.Namespace, live_input_path: Path, out_dir: Path) -> List[str]:
    if args.launch_script and args.launch_cmd:
        raise ValueError("Choose either --launch-script or --launch-cmd")
    if args.launch_script:
        script_path = Path(args.launch_script).resolve()
        if script_path.suffix.lower() == ".ps1":
            command = [
                _detect_powershell_exe(),
                "-NoProfile",
                "-ExecutionPolicy",
                "Bypass",
                "-File",
                str(script_path),
            ]
        else:
            command = [str(script_path)]
        command.extend(args.launch_arg or [])
    elif args.launch_cmd:
        try:
            decoded = json.loads(args.launch_cmd)
        except json.JSONDecodeError:
            if Path(args.launch_cmd).is_file():
                decoded = [args.launch_cmd]
            else:
                decoded = shlex.split(args.launch_cmd, posix=os.name != "nt")
                if os.name == "nt":
                    decoded = [part[1:-1] if len(part) >= 2 and part[0] == part[-1] == '"' else part
                               for part in decoded]
        if isinstance(decoded, list) and all(isinstance(part, str) for part in decoded):
            command = decoded
        elif isinstance(decoded, str):
            command = shlex.split(decoded, posix=True)
        else:
            raise ValueError("--launch-cmd must be a command string or JSON string array")
        command.extend(args.launch_arg or [])
    else:
        raise ValueError("Live playtests require --launch-cmd or --launch-script")

    timeout_ms = max(1000, int(round(float(args.duration) * 1000.0)))
    substitutions = {
        "{live_input}": str(live_input_path),
        "{out_dir}": str(out_dir),
        "{report}": str(out_dir / "report.txt"),
        "{telemetry}": str(out_dir / "telemetry.txt"),
        "{duration}": str(args.duration),
        "{timeout_ms}": str(timeout_ms),
    }
    rendered = []
    for part in command:
        for token, value in substitutions.items():
            part = part.replace(token, value)
        rendered.append(part)
    return rendered


def _resolve_manifest_path(manifest_dir: Path, raw: Optional[str]) -> str:
    if not raw:
        return ""
    p = Path(raw)
    if p.is_absolute():
        return str(p)
    return str((manifest_dir / p).resolve())


def _apply_manifest_defaults(args: argparse.Namespace) -> None:
    if not args.manifest:
        return
    manifest_path = Path(args.manifest).resolve()
    manifest_dir = manifest_path.parent
    cfg = json.loads(manifest_path.read_text(encoding="utf-8"))
    passive = cfg.get("passive") or {}
    mapped = cfg.get("mapped") or {}
    defaults = cfg.get("defaults") or {}

    if not args.scenario and passive.get("scenario"):
        args.scenario = _resolve_manifest_path(manifest_dir, str(passive["scenario"]))
    if not args.window_title and passive.get("window_title"):
        args.window_title = str(passive["window_title"])
    if not args.window_class and passive.get("window_class"):
        args.window_class = str(passive["window_class"])
    if not args.working_dir and passive.get("working_dir"):
        args.working_dir = _resolve_manifest_path(manifest_dir, str(passive["working_dir"]))
    if args.duration is None:
        dur = passive.get("duration_seconds", defaults.get("duration_seconds", 210.0))
        args.duration = float(dur)
    out_root = defaults.get("out_root")
    if out_root:
        args.manifest_out_root = _resolve_manifest_path(manifest_dir, str(out_root))

    # Populate default launch script from manifest (custom passive script or built-in mapped runner).
    if not args.launch_script and not args.launch_cmd:
        if passive.get("launch_script"):
            args.launch_script = _resolve_manifest_path(manifest_dir, str(passive["launch_script"]))
            args.launch_arg = [str(x) for x in (passive.get("launch_args") or [])] + list(args.launch_arg or [])
        elif passive.get("launch_command"):
            args.launch_cmd = json.dumps([str(x) for x in passive["launch_command"]])
            args.launch_arg = [str(x) for x in (passive.get("launch_args") or [])] + list(args.launch_arg or [])
        elif mapped:
            args.managed_mapped_launcher = True
            mapped_script = (SCRIPT_DIR.parent / "mapped" / "launch_mapped.ps1").resolve()
            args.launch_script = str(mapped_script)
            mapped_args: List[str] = [
                "-Manifest", str(manifest_path),
                "-TimeoutMs", "{timeout_ms}",
                "-ReportPath", "{report}",
                "-TelemetryPath", "{telemetry}",
                "-GameInputLiveFile", "{live_input}",
                "-NoDebugger",
                "-NoTrace",
            ]
            mapped_args.append("-EnableD3D12Debug" if args.debug_layer else "-NoDebugLayer")
            if args.phase_profile:
                mapped_args.append("-PhaseProfile")
            eff_profile = args.console_profile or passive.get("default_console_profile") or defaults.get("console_profile")
            if eff_profile:
                mapped_args.extend(["-ConsoleProfile", str(eff_profile)])
            eff_upscaler = args.upscaler_mode or passive.get("default_upscaler_mode")
            if eff_upscaler:
                mapped_args.extend(["-UpscalerMode", str(eff_upscaler)])
            if args.preset:
                mapped_args.extend(["-Preset", str(args.preset)])
            if args.native_host:
                mapped_args.append("-NativeHost")
            mapped_args.extend(str(x) for x in (passive.get("launch_args") or []))
            args.launch_arg = mapped_args + list(args.launch_arg or [])

    # Merge manifest env defaults without overriding explicit CLI --extra-env values.
    existing_keys = {item.split("=", 1)[0] for item in (args.extra_env or []) if "=" in item}
    merged_env: List[str] = []
    for env_block in (defaults.get("env") or {}, passive.get("env") or {}):
        for k, v in env_block.items():
            if k not in existing_keys:
                merged_env.append(f"{k}={v}")
                existing_keys.add(k)
    args.extra_env = merged_env + list(args.extra_env or [])


def _requested_output_dir(args: argparse.Namespace, tag: str) -> Path:
    if args.out_dir:
        requested = Path(os.path.abspath(args.out_dir))
    else:
        root = Path(getattr(args, "manifest_out_root", None) or (SCRIPT_DIR / "build"))
        if "/" in tag or "\\" in tag:
            raise ValueError("--tag must be a name, not a path; use --out-dir for a path")
        requested = root / f"verify_{tag}"
    # Resolve the parent, not the leaf: a dangling link at the requested
    # directory is still an existing entry and must not redirect the run.
    return requested.parent.resolve() / requested.name


def _claim_output_dir(out_dir: Path, *, explicit: bool) -> Path:
    # Creating the last component, not checking its contents, reserves the run.
    try:
        out_dir.mkdir(parents=True)
        return out_dir
    except FileExistsError:
        if explicit:
            raise
        # A concurrent/default run already owns this name. Do not open it.
        return Path(tempfile.mkdtemp(prefix=f"{out_dir.name}_", dir=out_dir.parent))


def _explicit_report_path(raw: str, out_dir: Path, requested_dir: Path) -> Path:
    path = Path(os.path.abspath(raw))
    path = path.parent.resolve() / path.name
    if out_dir != requested_dir and path.is_relative_to(requested_dir.resolve()):
        raise ValueError("report path belongs to the run already using the requested directory")
    if path.is_relative_to(out_dir):
        parts = path.relative_to(out_dir).parts
        reserved = {
            "report.txt", "runtime.txt", "live_input.txt", "launcher_stdout.txt", "telemetry_ffx_xbox.txt",
            "device_removed_trap.txt", "input_timeline.json", "capture_index.json", "capture",
            TELEMETRY_TIMELINE, PROCESS_MEMORY_TIMELINE,
        }
        first = parts[0].rstrip(" .").lower() if parts else ""
        if (not first or first in reserved or
                first.startswith(("telemetry.txt", "shot_ui_", "shot3d_"))):
            raise ValueError("report path conflicts with live playtest output")
    return path


@contextmanager
def _session_stop_event(enabled: bool) -> Iterator[Tuple[Optional[str], Optional[int]]]:
    if not enabled or os.name != "nt":
        yield None, None
        return
    name = f"Local\\BoxPCXS.Passive.{uuid.uuid4().hex}"
    handle = _kernel32.CreateEventW(None, True, False, name)
    if not handle:
        raise ctypes.WinError()
    try:
        yield name, handle
    finally:
        _kernel32.CloseHandle(handle)


def _wait_for_launcher(proc: subprocess.Popen, stop_handle: Optional[int]) -> None:
    if proc.poll() is not None:
        return
    wait_seconds = 15.0
    if stop_handle:
        if _kernel32.SetEvent(stop_handle):
            # The owned diagnostic allows 15 s for WM_CLOSE and 30 s to settle.
            wait_seconds = 50.0
        else:
            print("[auto_playtest] Could not request the mapped session to stop; awaiting launcher.")
    try:
        proc.wait(timeout=wait_seconds)
    except subprocess.TimeoutExpired:
        # This handle belongs to a wrapper, not necessarily to the title.
        # Leave it to finish the protocol; never terminate an external launcher.
        print("[auto_playtest] Launcher did not finish; title exit is unconfirmed.", file=sys.stderr)


def run_live_playtest(args: argparse.Namespace) -> int:
    scenario_path = Path(args.scenario).resolve() if args.scenario else None
    scenario = (
        load_scenario(scenario_path, enable_pause_check=args.enable_pause_check)
        if scenario_path is not None
        else {"name": "unspecified", "phases": {}}
    )
    extra_env = _parse_extra_env(args.extra_env or [])

    tag = args.tag or dt.datetime.now().strftime("%Y%m%d_%H%M%S")
    requested_dir = _requested_output_dir(args, tag)
    out_dir = requested_dir
    if not args.no_launch:
        if not (args.launch_cmd or args.launch_script):
            raise ValueError("Live playtests require --launch-cmd or --launch-script")
        try:
            out_dir = _claim_output_dir(out_dir, explicit=bool(args.out_dir))
        except FileExistsError:
            print(f"[passive-playtest] ERROR: output directory already exists: {out_dir}", file=sys.stderr)
            return 1
    split_sec = float(args.segment_split_sec if args.segment_split_sec is not None else scenario.get("segment_split_sec", 60.0))
    launch_cmd = (_build_launch_command(args, out_dir / "live_input.txt", out_dir)
                  if args.launch_cmd or args.launch_script else [])

    if args.no_launch:
        print("[passive-playtest] --no-launch offline check")
        print(f"  scenario   : {scenario.get('name')} ({scenario_path or 'none'})")
        print(f"  out_dir    : {out_dir}")
        print(f"  launch_cmd : {' '.join(launch_cmd)}")
        if (out_dir / "telemetry.txt").is_file() or (out_dir / "report.txt").is_file():
            report_out = Path(args.report_out) if args.report_out else None
            report = analyze_verify_dir(out_dir, report_out=report_out, split_sec=split_sec, write_report=not args.no_write)
            print(format_console_report(report))
        else:
            print("  status     : Scenario & command validated (no existing telemetry in out_dir to analyze).")
        return 0

    with ExitStack() as resources:
        report_output = None
        if args.report_out and not args.no_write:
            try:
                path = _explicit_report_path(args.report_out, out_dir, requested_dir)
                path.parent.mkdir(parents=True, exist_ok=True)
                # Hold the same exclusive file through publication. An existing
                # report is diagnosed before any input/output from a live run.
                report_output = resources.enter_context(path.open("x", encoding="utf-8"))
            except (OSError, ValueError) as exc:
                print(f"[passive-playtest] ERROR: cannot reserve report: {exc}", file=sys.stderr)
                return 1
        return _run_owned_playtest(args, scenario, extra_env, out_dir, tag, launch_cmd,
                                   split_sec, report_output)


def _strip_legacy_pack_child_env(env: Dict[str, str]) -> None:
    """Drop retired inputs after all passive child-only environment overlays."""
    retired = {
        "PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK",
        "PC_COMPAT_SHADER_TRANSCODER",
        "PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB",
        "PC_COMPAT_D3D12_MENU_PREWARM",
        "PC_COMPAT_D3D12_SHADER_CACHE_DIR",
    }
    for name in list(env):
        if name.upper() in retired:
            del env[name]


def _run_owned_playtest(args: argparse.Namespace, scenario: Dict[str, Any], extra_env: Dict[str, str],
                        out_dir: Path, tag: str, launch_cmd: List[str], split_sec: float,
                        report_output: Optional[TextIO]) -> int:
    live_input_path = out_dir / "live_input.txt"
    telemetry_path = out_dir / "telemetry.txt"
    timeline_path = out_dir / TELEMETRY_TIMELINE
    input_timeline_path = out_dir / "input_timeline.json"
    capture_index_path = out_dir / "capture_index.json"
    launcher_log_path = out_dir / "launcher_stdout.txt"
    writer = LiveInputWriter(live_input_path)
    writer.send_clear()

    env = os.environ.copy()
    env.update(extra_env)
    _strip_legacy_pack_child_env(env)
    if args.phase_profile:
        env["PC_COMPAT_D3D12_PHASE_PROFILE"] = "1"
    session_env = {
        "PC_COMPAT_GAMEINPUT_LIVE_FILE": str(live_input_path),
        "PC_COMPAT_TELEMETRY_FILE": str(telemetry_path),
        "BOXPCXS_RUNNER_LIVE_INPUT_FILE": str(live_input_path),
        "BOXPCXS_RUNNER_TELEMETRY_FILE": str(telemetry_path),
        "BOXPCXS_RUNNER_OUT_DIR": str(out_dir),
    }
    # Windows treats environment names case-insensitively. Remove inherited
    # aliases so no alternate spelling can select a different session's file.
    for key in list(env):
        if key.upper() in session_env:
            del env[key]
    env.update(session_env)

    print(f"[passive-playtest] Starting tag={tag} scenario={scenario.get('name')} duration={args.duration}s")
    print(f"[passive-playtest] OutDir={out_dir}")

    extended_delay = float(scenario.get("extended_flow_delay_sec", 20.0))
    scheduler = PhaseInputScheduler(scenario)

    start_wall = time.monotonic()
    phase = "boot"
    scheduler.enter_phase("boot", start_wall)
    first_3d_wall: Optional[float] = None
    target_pid: Optional[int] = None
    memory_pid: Optional[int] = None
    memory_handle: Optional[int] = None
    last_tel_raw = ""
    last_tel_parsed: Dict[str, Any] = {}

    ui_shot_seq = 0
    shot3d_seq = 0
    next_capture_wall = start_wall + 1.0
    next_live_summary_wall = start_wall + 15.0
    captures: List[Dict[str, Any]] = []
    input_timeline: List[Dict[str, Any]] = []
    prev_frames_3d = 0
    last_3d_advance_wall: Optional[float] = None
    last_3d_advance_presents = 0
    pause_check_active = False
    pause_close_sent = False
    pause_unpause_sent_wall: Optional[float] = None
    pause_post_settle_baseline: Optional[int] = None
    pause_presents_baseline = 0
    pause_recovery_attempts = 0
    stall_recovery_attempts = 0
    last_stall_recovery_wall: Optional[float] = None

    managed_launcher = getattr(args, "managed_mapped_launcher", False)
    # Respect an explicitly supplied stop event without signalling it ourselves.
    # PowerShell also accepts unambiguous option prefixes, e.g. -StopE.
    already_has_stop = any(len(option) > 1 and "-stopevent".startswith(option)
                           for option in (arg.split(":", 1)[0].lower() for arg in launch_cmd))
    interrupted = False
    with _session_stop_event(managed_launcher and not already_has_stop) as (stop_name, stop_handle), \
            launcher_log_path.open("wb") as log_fh:
        if stop_name:
            launch_cmd.extend(["-StopEvent", stop_name])
        launch_wall_ns = time.time_ns()
        working_dir = Path(args.working_dir).resolve() if args.working_dir else (
            Path(args.launch_script).resolve().parent if args.launch_script else Path.cwd()
        )
        proc = subprocess.Popen(
            launch_cmd,
            cwd=str(working_dir),
            env=env,
            stdout=log_fh,
            stderr=subprocess.STDOUT,
            # Keep a console Ctrl+C from racing our named stop protocol. Only
            # isolate a Windows wrapper whose stop event this process owns.
            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if stop_handle and os.name == "nt" else 0,
        )

        try:
            memory_timeline_path = out_dir / PROCESS_MEMORY_TIMELINE
            with open(timeline_path, "w", encoding="utf-8") as tl_fh, \
                    memory_timeline_path.open("w", encoding="utf-8", buffering=1) as memory_fh:
                max_wall = float(args.duration) + 45.0
                while True:
                    now_wall = time.monotonic()
                    elapsed_wall = now_wall - start_wall

                    # 1. Poll telemetry.txt every 0.5s
                    telemetry_is_fresh = False
                    try:
                        if os.name == "nt" and memory_pid is None:
                            telemetry_is_fresh = telemetry_path.stat().st_mtime_ns >= launch_wall_ns
                        tel_raw = _read_text_if_exists(telemetry_path)
                    except (FileNotFoundError, PermissionError):
                        # The live writer may replace or briefly lock the file.
                        tel_raw = ""
                    if tel_raw and tel_raw != last_tel_raw:
                        last_tel_raw = tel_raw
                        last_tel_parsed = parse_telemetry_text(tel_raw)
                        tel_pid = last_tel_parsed.get("telemetry_meta", {}).get("pid")
                        if isinstance(tel_pid, int) and tel_pid > 0:
                            target_pid = tel_pid
                            if telemetry_is_fresh:
                                memory_pid = tel_pid
                        rec = {
                            "elapsed_ms": round(elapsed_wall * 1000, 3),
                            "phase": phase,
                            "source": telemetry_path.name,
                            "text": tel_raw,
                        }
                        tl_fh.write(json.dumps(rec, ensure_ascii=False) + "\n")
                        tl_fh.flush()

                    # 2. Discover window & evaluate phase state machine
                    hwnd, win_pid = find_target_window(args.window_class, args.window_title, target_pid)
                    if win_pid > 0 and target_pid is None:
                        target_pid = win_pid

                    fs_all = last_tel_parsed.get("frame_stats_all", {})
                    fs_3d = last_tel_parsed.get("frame_stats_3d", {})
                    s3d = last_tel_parsed.get("scene3d_counters", {})
                    tr_live = _extract_translated_stats(last_tel_parsed)
                    presents_all = int(fs_all.get("presents", 0))
                    frames_3d = int(fs_3d.get("frames", 0))
                    gb_draws_total = max(int(fs_3d.get("gb_draws_total", 0)), int(s3d.get("gb_draws_total", 0)))
                    scene3d_pres = int(s3d.get("scene3d_presented", 0))
                    gfx_mesh = int(tr_live.get("gfxMesh") or 0)
                    ind_mesh = int(tr_live.get("indMesh") or 0)
                    is_3d_active = (
                        (frames_3d > 0)
                        or (gb_draws_total > 0)
                        or (scene3d_pres > 0)
                        or (gfx_mesh > 0)
                        or (ind_mesh > 0)
                    )
                    if frames_3d > prev_frames_3d:
                        prev_frames_3d = frames_3d
                        last_3d_advance_wall = now_wall
                        last_3d_advance_presents = presents_all
                        if not pause_check_active:
                            stall_recovery_attempts = 0

                    new_phase = phase
                    if phase == "boot":
                        if is_3d_active:
                            new_phase = "3d_cutscene"
                        elif hwnd != 0 or presents_all > 0:
                            new_phase = "ui_menu"
                    elif phase == "ui_menu":
                        if is_3d_active:
                            new_phase = "3d_cutscene"
                    elif phase == "3d_cutscene":
                        if first_3d_wall is not None and (now_wall - first_3d_wall) >= extended_delay:
                            new_phase = "3d_extended_flow"

                    if new_phase != phase:
                        print(
                            f"[auto_playtest] t={elapsed_wall:6.1f}s phase: {phase} -> {new_phase} "
                            f"(presents={presents_all}, 3d_frames={frames_3d}, gb_draws={gb_draws_total}, "
                            f"gfxMesh={gfx_mesh}, indMesh={ind_mesh})"
                        )
                        phase = new_phase
                        if phase == "3d_cutscene" and first_3d_wall is None:
                            first_3d_wall = now_wall
                            # Immediately reset capture timer so first 3D frame gets captured promptly
                            next_capture_wall = min(next_capture_wall, now_wall + 0.5)
                            next_live_summary_wall = now_wall + 15.0
                        scheduler.enter_phase(phase, now_wall)

                    if memory_pid is not None:
                        if memory_handle is None:
                            memory_handle = _open_memory_sample_handle(memory_pid)
                        if memory_handle:
                            memory_sample = _sample_process_memory(memory_handle)
                            if memory_sample is not None:
                                memory_record = {
                                    "pid": memory_pid,
                                    "elapsed_ms": round(elapsed_wall * 1000, 3),
                                    "phase": phase,
                                    **memory_sample,
                                }
                                memory_fh.write(json.dumps(memory_record) + "\n")

                    # 2b. Crisp periodic live 3D summary (FPS + live DXGI VRAM if present)
                    if phase in ("3d_cutscene", "3d_extended_flow") and now_wall >= next_live_summary_wall:
                        med_ms = fs_3d.get("dt_median_ms")
                        p95_ms = fs_3d.get("dt_p95_ms")
                        med_fps = fs_3d.get("fps_median")
                        p95_fps = (
                            round(1000.0 / float(p95_ms), 1)
                            if isinstance(p95_ms, (int, float)) and float(p95_ms) > 0.0
                            else None
                        )
                        fs_3d_wait = last_tel_parsed.get("frame_stats_3d_wait", {})
                        gpu_avg_ms = _first_numeric(fs_3d_wait, ("gpu_frame_avg_ms",))
                        unm_bd_live = _extract_unmatched_breakdown(last_tel_parsed)
                        uma_live = (
                            last_tel_parsed.get("uma_material_telemetry")
                            or last_tel_parsed.get("uma_material_stats")
                            or {}
                        )
                        detile_sub = _first_int(uma_live, ("asyncDetileSubmitted", "async_detile_submitted"))
                        detile_comp = _first_int(uma_live, ("asyncDetileCompleted", "async_detile_completed"))

                        def _compact_int(v: Any) -> str:
                            return str(int(v)) if isinstance(v, (int, float)) and not isinstance(v, bool) else "-"

                        unm_str = (
                            f" unm=({_compact_int(unm_bd_live.get('unmA_tagMiss'))},"
                            f"{_compact_int(unm_bd_live.get('unmA_noCh'))},"
                            f"{_compact_int(unm_bd_live.get('unmBCD_noInst'))})"
                        )
                        gpu_str = f" gpuAvgMs={_fmt_num(gpu_avg_ms, '', 1)}"
                        detile_str = f" asyncDetile={_compact_int(detile_comp)}/{_compact_int(detile_sub)}"
                        tr_str = ""
                        if tr_live.get("available"):
                            tr_str = (
                                f" tr=(idx:{_compact_int(tr_live.get('gfxIdx'))},"
                                f"inst:{_compact_int(tr_live.get('gfxInst'))},"
                                f"mesh:{_compact_int(tr_live.get('gfxMesh'))},"
                                f"indM:{_compact_int(tr_live.get('indMesh'))},"
                                f"skip:{_compact_int(tr_live.get('gfxSkip'))})"
                            )
                        vram_live = _normalize_vram_kv(last_tel_parsed.get("vram_snapshot", {}))
                        vram_str = ""
                        if vram_live is not None:
                            vram_str = (
                                f" | vram dxgiLocal={_fmt_num(vram_live.get('dxgiLocalUsageMB'), '', 1)}/"
                                f"{_fmt_num(vram_live.get('dxgiLocalBudgetMB'), 'MB', 1)} "
                                f"srvTex={_fmt_num(vram_live.get('srvTexMB'), 'MB', 1)}"
                            )
                        print(
                            f"[auto_playtest] t={elapsed_wall:6.1f}s live [{phase}]: "
                            f"3d_frames={frames_3d} med={_fmt_num(med_ms, 'ms')} ({_fmt_num(med_fps, ' FPS', 1)}) "
                            f"p95={_fmt_num(p95_ms, 'ms')} ({_fmt_num(p95_fps, ' FPS', 1)})"
                            f"{gpu_str}{unm_str}{detile_str}{tr_str}{vram_str}"
                        )
                        next_live_summary_wall = now_wall + 15.0

                    # 3. Inject due live gamepad inputs
                    if pause_check_active and pause_close_sent and pause_unpause_sent_wall is not None:
                        elapsed_since_close = now_wall - pause_unpause_sent_wall
                        if elapsed_since_close >= 0.8 and pause_post_settle_baseline is None:
                            pause_post_settle_baseline = frames_3d
                        if (
                            pause_post_settle_baseline is not None
                            and frames_3d >= (pause_post_settle_baseline + 2)
                            and last_3d_advance_wall is not None
                            and last_3d_advance_wall >= (pause_unpause_sent_wall + 0.5)
                        ):
                            print(
                                f"[auto_playtest] t={elapsed_wall:6.1f}s [{phase}/pause_menu_check] "
                                f"verified 3D resumed (3d_frames={frames_3d}, baseline={pause_post_settle_baseline})"
                            )
                            pause_check_active = False
                            pause_close_sent = False
                            pause_unpause_sent_wall = None
                            pause_post_settle_baseline = None
                            pause_recovery_attempts = 0
                            stall_recovery_attempts = 0
                            scheduler.defer_to(now_wall + 0.3)

                    if (
                        pause_check_active
                        and pause_close_sent
                        and pause_unpause_sent_wall is not None
                        and (now_wall - pause_unpause_sent_wall) >= 2.2
                        and ((presents_all - pause_presents_baseline) >= 6 or (now_wall - pause_unpause_sent_wall) >= 3.0)
                    ):
                        if pause_recovery_attempts < 6:
                            rec_seq = ("B", "B", "MENU", "B", "MENU", "B")
                            rec_tokens = rec_seq[pause_recovery_attempts]
                            seq_num, wire = writer.send_hold(250, rec_tokens)
                            pause_recovery_attempts += 1
                            pause_unpause_sent_wall = now_wall
                            pause_post_settle_baseline = None
                            pause_presents_baseline = presents_all
                            tel_elapsed = last_tel_parsed.get("telemetry_meta", {}).get("elapsed_s")
                            evt = {
                                "seq": seq_num,
                                "wall_elapsed_s": round(elapsed_wall, 3),
                                "telemetry_elapsed_s": tel_elapsed,
                                "phase": phase,
                                "stage": "pause_menu_recovery",
                                "command": "HOLD",
                                "duration_ms": 250,
                                "tokens": rec_tokens,
                                "wire": wire,
                                "note": f"Auto-unpause pulse ({rec_tokens}) #{pause_recovery_attempts} until 3D frames advance",
                            }
                            input_timeline.append(evt)
                            _atomic_write_text(
                                input_timeline_path,
                                json.dumps(input_timeline, indent=2, ensure_ascii=False) + "\n",
                            )
                            print(
                                f"[auto_playtest] t={elapsed_wall:6.1f}s input #{seq_num} "
                                f"[{phase}/pause_menu_recovery]: {wire}"
                            )
                        else:
                            print(
                                f"[auto_playtest] t={elapsed_wall:6.1f}s [{phase}/pause_menu_recovery] "
                                f"exhausted 6 recovery pulses (3d_frames={frames_3d}); releasing scheduler"
                            )
                            pause_check_active = False
                            pause_close_sent = False
                            pause_unpause_sent_wall = None
                            pause_post_settle_baseline = None
                            pause_recovery_attempts = 0
                            scheduler.defer_to(now_wall + 0.5)
                    elif (
                        not pause_check_active
                        and phase == "3d_extended_flow"
                        and last_3d_advance_wall is not None
                        and (now_wall - last_3d_advance_wall) >= 6.0
                        and (presents_all - last_3d_advance_presents) >= 40
                        and stall_recovery_attempts < 4
                        and (last_stall_recovery_wall is None or (now_wall - last_stall_recovery_wall) >= 2.5)
                    ):
                        stall_recovery_attempts += 1
                        last_stall_recovery_wall = now_wall
                        pause_check_active = True
                        pause_close_sent = True
                        pause_unpause_sent_wall = now_wall
                        pause_post_settle_baseline = None
                        pause_presents_baseline = presents_all
                        pause_recovery_attempts = 1
                        seq_num, wire = writer.send_hold(250, "B")
                        tel_elapsed = last_tel_parsed.get("telemetry_meta", {}).get("elapsed_s")
                        evt = {
                            "seq": seq_num,
                            "wall_elapsed_s": round(elapsed_wall, 3),
                            "telemetry_elapsed_s": tel_elapsed,
                            "phase": phase,
                            "stage": "pause_menu_recovery",
                            "command": "HOLD",
                            "duration_ms": 250,
                            "tokens": "B",
                            "wire": wire,
                            "note": "Watchdog B pulse because 3D frames stalled while UI presents kept advancing",
                        }
                        input_timeline.append(evt)
                        _atomic_write_text(
                            input_timeline_path,
                            json.dumps(input_timeline, indent=2, ensure_ascii=False) + "\n",
                        )
                        print(
                            f"[auto_playtest] t={elapsed_wall:6.1f}s input #{seq_num} "
                            f"[{phase}/pause_menu_recovery]: {wire} (3D stall watchdog)"
                        )

                    if pause_check_active and pause_close_sent:
                        scheduler.defer_to(now_wall + 0.3)
                        due_step = None
                    else:
                        due_step = scheduler.poll_due_step(now_wall)
                    if due_step is not None:
                        cmd_kind = str(due_step.get("command", "HOLD")).upper()
                        dur_ms = int(due_step.get("duration_ms", 250))
                        tokens = str(due_step.get("tokens", "")).strip()
                        stage = str(due_step.get("stage", phase))
                        note = str(due_step.get("note", ""))
                        pause_action = str(due_step.get("_pause_action", ""))
                        if pause_check_active and stage == "advance_prompts" and tokens.upper() == "A":
                            print(
                                f"[auto_playtest] t={elapsed_wall:6.1f}s skipped [{phase}/{stage}] A "
                                f"while waiting for 3D frames to resume from pause menu"
                            )
                        else:
                            if cmd_kind == "CLEAR":
                                seq_num, wire = writer.send_clear()
                            else:
                                seq_num, wire = writer.send_hold(dur_ms, tokens)
                            if pause_action == "open":
                                pause_check_active = True
                                pause_close_sent = False
                                pause_unpause_sent_wall = None
                                pause_post_settle_baseline = None
                                pause_presents_baseline = presents_all
                                pause_recovery_attempts = 0
                            elif pause_action == "close":
                                pause_check_active = True
                                pause_close_sent = True
                                pause_unpause_sent_wall = now_wall
                                pause_post_settle_baseline = None
                                pause_presents_baseline = presents_all
                                pause_recovery_attempts = 0
                            tel_elapsed = last_tel_parsed.get("telemetry_meta", {}).get("elapsed_s")
                            evt = {
                                "seq": seq_num,
                                "wall_elapsed_s": round(elapsed_wall, 3),
                                "telemetry_elapsed_s": tel_elapsed,
                                "phase": phase,
                                "stage": stage,
                                "command": cmd_kind,
                                "duration_ms": dur_ms if cmd_kind == "HOLD" else 0,
                                "tokens": tokens if cmd_kind == "HOLD" else "",
                                "wire": wire,
                                "note": note,
                            }
                            input_timeline.append(evt)
                            _atomic_write_text(
                                input_timeline_path,
                                json.dumps(input_timeline, indent=2, ensure_ascii=False) + "\n",
                            )
                            print(f"[auto_playtest] t={elapsed_wall:6.1f}s input #{seq_num} [{phase}/{stage}]: {wire}")

                    # 4. Optional screenshot; PrintWindow can wait on the title window.
                    if not args.no_capture and hwnd != 0 and now_wall >= next_capture_wall:
                        in_3d = phase in ("3d_cutscene", "3d_extended_flow")
                        if in_3d:
                            shot3d_seq += 1
                            fname = f"shot3d_{shot3d_seq:04d}.png"
                            interval = float(args.capture_interval_3d)
                        else:
                            ui_shot_seq += 1
                            fname = f"shot_ui_{ui_shot_seq:04d}.png"
                            interval = float(args.capture_interval_ui)

                        shot_path = out_dir / fname
                        cap = capture_window_png(hwnd, shot_path)
                        if cap.get("ok"):
                            tel_elapsed = last_tel_parsed.get("telemetry_meta", {}).get("elapsed_s")
                            captures.append(
                                {
                                    "seq": len(captures) + 1,
                                    "filename": fname,
                                    "phase": phase,
                                    "wall_elapsed_s": round(elapsed_wall, 3),
                                    "telemetry_elapsed_s": tel_elapsed,
                                    "width": cap["width"],
                                    "height": cap["height"],
                                    "size_bytes": cap["size_bytes"],
                                    "is_non_solid": cap["is_non_solid"],
                                    "captured_at": dt.datetime.now().isoformat(timespec="milliseconds"),
                                }
                            )
                            _atomic_write_text(
                                capture_index_path,
                                json.dumps(captures, indent=2, ensure_ascii=False) + "\n",
                            )
                        else:
                            if in_3d:
                                shot3d_seq -= 1
                            else:
                                ui_shot_seq -= 1
                        next_capture_wall = now_wall + max(0.25, interval)

                    # 5. Check launcher termination
                    if proc.poll() is not None:
                        break
                    if elapsed_wall >= max_wall:
                        print(f"[auto_playtest] Safety wall timeout ({max_wall:.0f}s) reached; ending observation.")
                        break

                    time.sleep(0.5)
        except KeyboardInterrupt:
            interrupted = True
            print("[auto_playtest] Observation interrupted; preserving the partial report.", file=sys.stderr)
        finally:
            if memory_handle:
                _kernel32.CloseHandle(memory_handle)
            try:
                writer.send_clear()
            except OSError:
                pass
            _wait_for_launcher(proc, stop_handle)

    _atomic_write_text(input_timeline_path, json.dumps(input_timeline, indent=2, ensure_ascii=False) + "\n")
    _atomic_write_text(capture_index_path, json.dumps(captures, indent=2, ensure_ascii=False) + "\n")

    try:
        report = analyze_verify_dir(out_dir, split_sec=split_sec, write_report=not args.no_write,
                                    exclusive_report=True, report_output=report_output,
                                    live_launcher=(proc.pid, proc.returncode, managed_launcher),
                                    observation_interrupted=interrupted)
    except FileExistsError as exc:
        print(f"[passive-playtest] ERROR: report already exists: {exc.filename}", file=sys.stderr)
        return 130 if interrupted else 1
    print(format_console_report(report))

    if interrupted:
        return 130
    meta = report["meta"]
    confirmed = meta["exit_status"] in ("exited_ok", "timeout_ok", "stopped", "stopped_forced")
    return 0 if confirmed and not meta["crashed"] and not meta["gpu_device_failure"] else 1


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Capture a passive title playtest and analyze BoxPCXS telemetry."
    )
    p.add_argument("--manifest", type=str, default="", help="Path to runner-manifest.json for mapped/passive targets")
    p.add_argument("--launch-cmd", type=str, default="", help="Command string or JSON string array to launch the target")
    p.add_argument("--launch-script", type=str, default="", help="PowerShell or executable launch script")
    p.add_argument("--launch-arg", action="append", default=[], help="Extra launch argument (repeatable)")
    p.add_argument("--working-dir", type=str, default="", help="Target launch working directory")
    p.add_argument("--tag", type=str, default="", help="Run tag used for the default output directory")
    p.add_argument("--out-dir", type=str, default="", help="Live output directory (must not exist); offline modes may read an existing directory")
    p.add_argument("--duration", type=float, default=None, help="Playtest duration in seconds (default: manifest or 210)")
    p.add_argument("--console-profile", choices=("XSS", "XSX", "Auto"), default="", help="Console profile passed to mapped runner")
    p.add_argument("--upscaler-mode", choices=("Auto", "Off", "FSR"), default="", help="Upscaler mode passed to mapped runner")
    p.add_argument("--preset", type=str, default="", help="Named mapped preset (defined in runner-manifest.json)")
    p.add_argument("--native-host", action="store_true", help="Launch mapped target inside boxpcxs-host.exe")
    p.add_argument("--debug-layer", action="store_true", help="Enable D3D12 Debug Layer when using mapped runner")
    p.add_argument("--phase-profile", action="store_true", help="Enable D3D12 per-stage timing in the launched process")
    p.add_argument("--scenario", type=str, default="", help="Optional JSON input schedule")
    p.add_argument(
        "--no-capture",
        action="store_true",
        help="Disable window screenshots while retaining input scheduling and telemetry collection",
    )
    p.add_argument(
        "--capture-interval-3d",
        type=float,
        default=2.0,
        help="Screenshot interval in seconds once 3D rendering starts (default: 2.0)",
    )
    p.add_argument(
        "--capture-interval-ui",
        type=float,
        default=5.0,
        help="Screenshot interval in seconds during boot/UI (default: 5.0)",
    )
    p.add_argument(
        "--extra-env",
        action="append",
        default=[],
        metavar="KEY=VAL",
        help="Extra environment variable for launched game (repeatable)",
    )
    p.add_argument(
        "--no-launch",
        action="store_true",
        help="Offline mode: validate scenario/command and run telemetry report without launching game",
    )
    p.add_argument(
        "--analyze-only",
        nargs="?",
        const=True,
        default=None,
        metavar="VERIFY_DIR",
        help="Analyze an existing output directory without writing unless --report-out is set",
    )
    p.add_argument(
        "--report-out",
        type=str,
        default="",
        help="Optional report path (live runs never overwrite an existing report)",
    )
    p.add_argument(
        "--no-write",
        action="store_true",
        help="Print console report without writing playtest_report.json",
    )
    p.add_argument(
        "--segment-split-sec",
        type=float,
        default=None,
        help="3D segment split threshold in seconds (default: scenario value or 60.0)",
    )
    p.add_argument(
        "--enable-pause-check",
        action="store_true",
        help="Enable optional pause_menu_check steps in the scenario",
    )
    p.add_argument("--window-class", type=str, default="", help="Optional target Win32 window class")
    p.add_argument("--window-title", type=str, default="", help="Optional target Win32 window title")
    return p


def main(argv: Optional[List[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    _apply_manifest_defaults(args)
    if args.duration is None:
        args.duration = 210.0

    if args.analyze_only:
        analyze_path = args.analyze_only if isinstance(args.analyze_only, str) else args.out_dir
        if not analyze_path and getattr(args, "manifest_out_root", None):
            tag = args.tag or dt.datetime.now().strftime("%Y%m%d_%H%M%S")
            analyze_path = str(_requested_output_dir(args, tag))
        if not analyze_path:
            parser.error("--analyze-only requires a directory argument or --out-dir")
        verify_dir = Path(analyze_path).resolve()
        if not verify_dir.is_dir():
            print(f"[passive-playtest] ERROR: directory not found: {verify_dir}", file=sys.stderr)
            return 1
        split_sec = float(args.segment_split_sec if args.segment_split_sec is not None else 60.0)
        report_out = Path(args.report_out) if args.report_out else None
        report = analyze_verify_dir(
            verify_dir,
            report_out=report_out,
            split_sec=split_sec,
            write_report=bool(args.report_out) and not args.no_write,
        )
        print(format_console_report(report))
        return 0

    return run_live_playtest(args)


if __name__ == "__main__":
    sys.exit(main())
