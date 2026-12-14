"""Shared JSONL timeline names and readers for current and archived runs."""

from __future__ import annotations

from collections.abc import Iterator
import json
from pathlib import Path
from typing import Any


PROCESS_MEMORY_TIMELINE = "process_memory_timeline.jsonl"
TELEMETRY_TIMELINE = "telemetry_timeline.jsonl"
BYTES_PER_MIB = 1024 * 1024


def _read_timeline(directory: Path, current: str, legacy: str) -> Iterator[dict[str, Any]]:
    path = directory / current
    if not path.is_file():
        path = directory / legacy
    if not path.is_file():
        return
    with path.open(encoding="utf-8-sig", errors="replace") as stream:
        for line in stream:
            try:
                row = json.loads(line)
            except json.JSONDecodeError:
                # An interrupted writer can leave an incomplete last record.
                continue
            if isinstance(row, dict):
                if "elapsed_ms" not in row and type(row.get("wall_elapsed_s")) in (int, float):
                    row["elapsed_ms"] = round(row.pop("wall_elapsed_s") * 1000, 3)
                yield row


def read_memory_timeline(directory: Path) -> Iterator[dict[str, Any]]:
    for row in _read_timeline(directory, PROCESS_MEMORY_TIMELINE, "process-memory.jsonl"):
        # Legacy Passive records projected process counts to MiB at write time.
        for bytes_key, mib_key in (
            ("private_bytes", "private_commit_mb"),
            ("working_set_bytes", "working_set_mb"),
            ("lifetime_peak_working_set_bytes", "lifetime_peak_working_set_mb"),
        ):
            if bytes_key not in row and type(row.get(mib_key)) in (int, float):
                row[bytes_key] = round(row.pop(mib_key) * BYTES_PER_MIB)
        yield row


def read_telemetry_timeline(directory: Path) -> Iterator[dict[str, Any]]:
    yield from _read_timeline(directory, TELEMETRY_TIMELINE, "telemetry-timeline.jsonl")
