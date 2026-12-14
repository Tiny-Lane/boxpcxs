"""Runtime telemetry grammar and report projections."""

from __future__ import annotations

from dataclasses import dataclass
import re
from typing import Any


TELEMETRY_SECTION = re.compile(r"^\[pc_compat\]\[([^\]]+)\][ \t]*(.*)$")
_GROUP = re.compile(r"([A-Za-z0-9_]+)\((.*)\)")
_NUMBER = r"-?\d+(?:\.\d+)?"
_SCALAR_PAREN = re.compile(rf"({_NUMBER})\((.*)\)")
_SCALAR_BRACKET = re.compile(rf"({_NUMBER})\[(.*)\]")
_INT = re.compile(r"-?\d+")
_FLOAT = re.compile(r"-?\d+\.\d+")
_REPORT_INT = re.compile(r"-?(?:0|[1-9]\d*)")
_REPORT_FLOAT = re.compile(r"-?\d+\.\d+(?:ms)?")

_AMOUNT = r"\d+(?:\.\d+)?"
_COUNT_MS = re.compile(rf"(\d+)\(({_AMOUNT})ms\)")
_COUNT_MB = re.compile(rf"(\d+)\(({_AMOUNT})MB\)", re.IGNORECASE)
_FENCE_MS = re.compile(rf"(\d+)/(\d+)\(({_AMOUNT})ms\)")
_MS = re.compile(rf"({_AMOUNT})ms")
_MB = re.compile(rf"({_AMOUNT})MB", re.IGNORECASE)
_COUNT_SLASH_MB = re.compile(rf"(\d+)/({_AMOUNT})MB", re.IGNORECASE)
_DXGI_BUDGET_PAIR = re.compile(rf"({_AMOUNT})(?:MB)?/({_AMOUNT})MB", re.IGNORECASE)
_COUNT_SIZE_FIELDS = {"kept", "keptDropped", "pollTrim", "keptTrim", "retDrain", "idleStagingTrim"}
_DXGI_BUDGET_FIELDS = {"dxgiLocal", "dxgiNonLocal", "dxgi_local", "dxgi_nonlocal"}


def split_top_level_tokens(body: str) -> list[str]:
    tokens: list[str] = []
    buf: list[str] = []
    paren_depth = 0
    bracket_depth = 0
    for ch in body:
        if ch == "(":
            paren_depth += 1
            buf.append(ch)
        elif ch == ")":
            if paren_depth > 0:
                paren_depth -= 1
            buf.append(ch)
        elif ch == "[":
            bracket_depth += 1
            buf.append(ch)
        elif ch == "]":
            if bracket_depth > 0:
                bracket_depth -= 1
            buf.append(ch)
        elif ch.isspace() and paren_depth == 0 and bracket_depth == 0:
            if buf:
                tokens.append("".join(buf))
                buf.clear()
        else:
            buf.append(ch)
    if buf:
        tokens.append("".join(buf))
    return tokens


def find_top_level_eq(tok: str) -> int:
    paren_depth = 0
    bracket_depth = 0
    for idx, ch in enumerate(tok):
        if ch == "(":
            paren_depth += 1
        elif ch == ")" and paren_depth > 0:
            paren_depth -= 1
        elif ch == "[":
            bracket_depth += 1
        elif ch == "]" and bracket_depth > 0:
            bracket_depth -= 1
        elif ch == "=" and paren_depth == 0 and bracket_depth == 0:
            return idx
    return -1


def parse_report_scalar(raw: str) -> str | int | float:
    """Keep the scalar values used by existing Active reports and stdout checks."""
    if _REPORT_INT.fullmatch(raw):
        return int(raw)
    if _REPORT_FLOAT.fullmatch(raw):
        return float(raw.removesuffix("ms"))
    return raw


@dataclass
class _GroupNode:
    value: str | None
    fields: list[tuple[str, str | _GroupNode]]


def _parse_group(body: str) -> list[tuple[str, str | _GroupNode]]:
    fields: list[tuple[str, str | _GroupNode]] = []
    for token in split_top_level_tokens(body):
        eq = find_top_level_eq(token)
        if eq < 0:
            group = _GROUP.fullmatch(token)
            if group and "=" in group[2]:
                fields.append((group[1], _GroupNode(None, _parse_group(group[2]))))
            continue
        key, value = token[:eq], token[eq + 1:].rstrip(",;")
        # Older emitters occasionally left a closing delimiter outside the field.
        value = _strip_unmatched_closers(value)
        group = _SCALAR_PAREN.fullmatch(value) or _SCALAR_BRACKET.fullmatch(value)
        if group and "=" in group[2]:
            fields.append((key, _GroupNode(group[1], _parse_group(group[2]))))
        else:
            fields.append((key, value))
    return fields


def _strip_unmatched_closers(value: str) -> str:
    for opening, closing in (("(", ")"), ("[", "]")):
        excess = value.count(closing) - value.count(opening)
        while excess > 0 and value.endswith(closing):
            value = value[:-1]
            excess -= 1
    return value


def _add_nested_value(out: dict[str, Any], key: str, val: str) -> None:
    if match := _FENCE_MS.fullmatch(val):
        out[key] = {"count": int(match[1]), "null_event_count": int(match[2]), "ms": float(match[3])}
    elif match := _COUNT_MS.fullmatch(val):
        out[key] = {"count": int(match[1]), "ms": float(match[2])}
    elif match := _COUNT_MB.fullmatch(val):
        out[key] = {"count": int(match[1]), "mb": float(match[2])}
    elif match := _MS.fullmatch(val):
        out[key + "_ms"] = float(match[1])
    elif key in _COUNT_SIZE_FIELDS and (match := _COUNT_SLASH_MB.fullmatch(val)):
        out[key] = {"count": int(match[1]), "mb": float(match[2])}
    elif key in _DXGI_BUDGET_FIELDS and (match := _DXGI_BUDGET_PAIR.fullmatch(val)):
        # Preserve on-disk telemetry from the old DXGI budget emitter.
        out[key + "_usage_mb"] = float(match[1])
        out[key + "_budget_mb"] = float(match[2])
    elif match := _MB.fullmatch(val):
        out[key + "_mb"] = float(match[1])
    elif _INT.fullmatch(val):
        out[key] = int(val)
    elif _FLOAT.fullmatch(val):
        out[key] = float(val)
    else:
        out[key] = val


def _nested(fields: list[tuple[str, str | _GroupNode]]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for key, node in fields:
        if isinstance(node, str):
            _add_nested_value(out, key, node)
        elif node.value is None:
            out[key] = _nested(node.fields)
        else:
            _add_nested_value(out, key, node.value)
            out[key + "_detail"] = _nested(node.fields)
    return out


def _flatten(fields: list[tuple[str, str | _GroupNode]], prefix: str, out: dict[str, Any]) -> None:
    for key, node in fields:
        path = prefix + key
        if isinstance(node, str):
            out[path] = parse_report_scalar(node)
        else:
            if node.value is not None:
                out[path] = parse_report_scalar(node.value)
            _flatten(node.fields, path + ".", out)


def parse_telemetry_fields(body: str, *, flat: bool = False) -> dict[str, Any]:
    fields = _parse_group(body)
    if not flat:
        return _nested(fields)
    out: dict[str, Any] = {"_raw": body}
    _flatten(fields, "", out)
    return out


def parse_telemetry_text(raw: str, *, flat: bool = False) -> dict[str, Any]:
    """Parse a telemetry snapshot using the nested or existing flat report layout."""
    sections: dict[str, Any] = {}
    vram_samples: list[dict[str, Any]] = []
    descriptor_heaps: list[dict[str, Any]] = []
    for line in raw.splitlines():
        line = line.lstrip("\ufeff").strip()
        match = TELEMETRY_SECTION.fullmatch(line)
        if match:
            section, body = match.groups()
        elif line.startswith("calls=") and (flat or "tbl(" in line):
            # Older builds left UMA refresh untagged.
            sections["uma_buffer_refresh"] = parse_telemetry_fields(line, flat=flat)
            continue
        else:
            continue

        parsed = parse_telemetry_fields(body, flat=flat)
        previous = sections.get(section)
        if flat and previous is not None:
            if isinstance(previous, list):
                previous.append(parsed)
            else:
                sections[section] = [previous, parsed]
        elif flat:
            sections[section] = parsed
        elif section in ("vram", "vram_stats"):
            vram_samples.append(parsed)
        elif section == "vram_snapshot":
            if previous is not None and not vram_samples:
                vram_samples.append(previous)
            if vram_samples:
                vram_samples.append(parsed)
            sections[section] = parsed
        elif section == "descriptor_pool_telemetry":
            descriptor_heaps.append(parsed)
            capacity = parsed.get("capacity", 0)
            previous_capacity = previous.get("capacity", 0) if previous is not None else -1
            if not isinstance(capacity, int):
                capacity = 0
            if not isinstance(previous_capacity, int):
                previous_capacity = 0
            if capacity >= previous_capacity:
                sections[section] = parsed
        else:
            sections[section] = parsed
    if vram_samples:
        sections["vram_samples"] = vram_samples
    if descriptor_heaps:
        sections["descriptor_pool_heaps"] = descriptor_heaps
    return sections
