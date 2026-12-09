"""Summarize [framewaits] submission histograms from telemetry snapshots.

Each telemetry.txt snapshot carries cumulative per-millisecond bins since the
last present (48 bins; the last holds everything later) plus cumulative
counters. Pass one snapshot for process-to-date totals, or several snapshots
in chronological order to summarize the interval between the first and last.
Frame counts are cross-checked against the frame_stats_all presents counter
from the same snapshots.
"""
import argparse
import json
import re
from pathlib import Path


FRAMEWAITS_RE = re.compile(
    r"\[pc_compat\]\[framewaits\] presents=(?P<presents>\d+) .*?"
    r"draws and dispatches recorded: (?P<draws>[0-9 ]*); "
    r"ExecuteCommandLists begun: (?P<executes>[0-9 ]*)"
)
FRAME_STATS_RE = re.compile(r"\[pc_compat\]\[frame_stats_all\] presents=(?P<presents>\d+)")


def parse_bins(text):
    values = [int(x) for x in text.split()]
    if len(values) > 48 or any(x < 0 for x in values):
        raise ValueError("Unexpected histogram layout")
    return values


def read_snapshot(path):
    framewaits = None
    frame_stats_presents = None
    with path.open(encoding="utf-8", errors="replace") as src:
        for line in src:
            match = FRAMEWAITS_RE.search(line)
            if match:
                framewaits = {
                    "presents": int(match.group("presents")),
                    "draws": parse_bins(match.group("draws")),
                    "executes": parse_bins(match.group("executes")),
                }
            match = FRAME_STATS_RE.search(line)
            if match:
                frame_stats_presents = int(match.group("presents"))
    if framewaits is None:
        raise ValueError(f"No framewaits line in {path}")
    return framewaits, frame_stats_presents


def delta_bins(first, last):
    size = max(len(first), len(last))
    first = first + [0] * (size - len(first))
    last = last + [0] * (size - len(last))
    return [b - a for a, b in zip(first, last)]


def summarize(paths):
    snapshots = [read_snapshot(p) for p in paths]
    first_fw, first_stats = snapshots[0]
    last_fw, last_stats = snapshots[-1]
    frames = last_fw["presents"] - first_fw["presents"]
    if len(snapshots) == 1:
        frames = last_fw["presents"]
    draws = delta_bins(first_fw["draws"], last_fw["draws"]) if len(snapshots) > 1 else last_fw["draws"]
    executes = (
        delta_bins(first_fw["executes"], last_fw["executes"])
        if len(snapshots) > 1
        else last_fw["executes"]
    )
    stats_frames = None
    if first_stats is not None and last_stats is not None:
        stats_frames = last_stats - first_stats if len(snapshots) > 1 else last_stats
    if frames <= 0:
        raise ValueError("No presents in this interval")

    def tail_pct(values):
        total = sum(values)
        if not total:
            return None
        tail = values[47] if len(values) == 48 else 0
        return round(100 * tail / total, 1)

    return {
        "histogram_frames": frames,
        "frame_stats_frames": stats_frames,
        "frames_match": (stats_frames == frames) if stats_frames is not None else None,
        "records_per_frame": round(sum(draws) / frames, 3),
        "submits_per_frame": round(sum(executes) / frames, 3),
        "approx_pct_records_from_ms_47": tail_pct(draws),
        "approx_pct_executes_from_ms_47": tail_pct(executes),
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("snapshots", nargs="+", type=Path)
    args = parser.parse_args()
    print(json.dumps(summarize(args.snapshots), indent=2))
