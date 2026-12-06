"""Match captured PackInstances SRV bytes to the title's preceding CPU writeback."""

import argparse
import bisect
import collections
import json
import re
import sys
from pathlib import Path


def hash_bytes(data: bytes) -> str:
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & 0xffffffffffffffff
    return f"{value:016x}"


def read_writebacks(path: Path) -> dict:
    writes = collections.defaultdict(list)
    installed = set()
    expected_sites = {0x0038FD58, 0x035B7858}
    with path.open(encoding="utf-8") as source:
        for line in source:
            event = json.loads(line)
            if event["event"] == "limit":
                raise ValueError("Title writeback trace reached its capacity")
            if event["event"] == "install" and event["status"] == "installed":
                installed.add(int(event["site"], 0))
            if event["event"] != "clwb":
                continue
            if event["qpc"] <= 0 or event["tid"] <= 0 or int(event["site"], 0) not in expected_sites:
                raise ValueError(f"Invalid timestamp, thread or site on writeback {event['seq']}")
            writes[event["tid"], int(event["title"], 0)].append(event)
    if installed != expected_sites:
        raise ValueError(f"Title writeback hooks were not both installed: {sorted(installed)}")
    for entries in writes.values():
        entries.sort(key=lambda entry: (entry["qpc"], entry["seq"]))
    return writes


def verify(capture: Path, frames: list[int]) -> int:
    writes = read_writebacks(capture / "pack-clwb-events.jsonl")
    compared = verified = 0
    for frame in frames:
        path = capture / f"capture_f{frame:04}.txt"
        for line in path.read_text(encoding="utf-8").splitlines():
            if not line.startswith("terrain-pack-cpu-source "):
                continue
            fields = dict(re.findall(r"\s([\w-]+)=([^\s]+)", line))
            if fields["state"] != "saved" or fields["format"] != "42":  # DXGI_FORMAT_R32_UINT
                continue
            qpc, tid = int(fields["qpc"]), int(fields["tid"])
            file = Path(fields["file"])
            if qpc <= 0 or tid <= 0 or file.name != fields["file"]:
                raise ValueError(f"Invalid CPU sidecar metadata in {path}")
            view_bytes = int(fields["view-bytes"])
            data = (capture / file).read_bytes()
            consumer_hash = hash_bytes(data)
            # Keep the nearest writer, including failures or different payloads.
            # Falling back to a matching older hash could hide address reuse.
            entries = writes.get((tid, int(fields["title"], 0)), [])
            index = bisect.bisect_left(entries, qpc, key=lambda entry: entry["qpc"])
            writer = entries[index - 1] if index else None
            if len(data) != view_bytes or view_bytes != int(fields["bytes"]):
                result = "truncated-consumer"
            elif writer is None:
                result = "missing-writer"
            elif writer["viewBytes"] != view_bytes:
                result = "different-view-length"
            elif writer["status"] != "hashed":
                result = "unreadable-writer"
            elif writer["hash"].lower().removeprefix("0x") != consumer_hash:
                result = "different-bytes"
            elif writer["flushBytes"] < view_bytes:
                result = "writeback-shorter-than-view"
            else:
                result = "matched"
                verified += 1
            compared += 1
            print(json.dumps({
                "frame": frame, "list": fields["list"], "recording": int(fields["recording"]),
                "operation": int(fields["op"]), "recordedPresent": fields["recorded-present"],
                "token": fields["token"], "resource": fields["resource"], "begin": fields["begin"],
                "end": fields["end"], "qpc": qpc, "tid": tid, "title": fields["title"],
                "viewBytes": view_bytes, "hash": consumer_hash, "result": result, "writer": writer,
            }))
    print(f"Pack writeback: {verified}/{compared} CPU sidecars fully covered by matching writes", file=sys.stderr)
    return 0 if compared and compared == verified else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("frames", type=int, nargs="+")
    args = parser.parse_args()
    if any(frame < 1 for frame in args.frames):
        parser.error("Scene frame ordinals must be positive")
    try:
        return verify(args.capture, args.frames)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(str(error), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
