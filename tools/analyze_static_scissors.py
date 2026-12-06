"""Join static Mesh GPU readbacks and depth changes to the title's scissor calls."""

import argparse
import json
import re
import struct
from pathlib import Path

from analyze_pack_coverage import ENTRY, HEADER


def event_fields(line):
    return dict(re.findall(r"([\w-]+)=([^\s]+)", line))


def identity(fields):
    return int(fields["list"], 16), int(fields["recording"]), int(fields["op"])


def archived_scissors(path):
    archive = path.read_bytes()
    tail, capacity, version, _ = HEADER.unpack_from(archive)
    if version != 3 or not capacity or len(archive) != HEADER.size + capacity * ENTRY.size:
        raise ValueError("Invalid synchronization archive")
    results = {}
    for number in range(max(0, tail - capacity), tail):
        seq, _, _, event, command, generation, op, caller, image, upper, lower = ENTRY.unpack_from(
            archive, HEADER.size + (number % capacity) * ENTRY.size,
        )
        if seq == number + 1 and event == 80:
            rect = struct.unpack("<4i", struct.pack("<2Q", upper, lower))
            results.setdefault((command, generation), []).append((seq, op, caller, image, rect))
    return results


def depth_changes(before, after, width, height, roi):
    a, b = before.read_bytes(), after.read_bytes()
    if len(a) != len(b) or len(a) % height or len(a) // height < width * 4:
        raise ValueError("Raw depth plane has an unexpected footprint")
    pitch = len(a) // height
    x0, y0, x1, y1 = roi
    total = inside = 0
    for y in range(height):
        offset = y * pitch
        arow = memoryview(a)[offset:offset + width * 4].cast("I")
        brow = memoryview(b)[offset:offset + width * 4].cast("I")
        for x, (old, new) in enumerate(zip(arow, brow)):
            if old != new:
                total += 1
                inside += x0 <= x < x1 and y0 <= y < y1
    return {"wholePlane": total, "roi": inside}


def analyze(capture, frame, roi):
    prefix = f"capture_f{frame:04d}"
    lines = (capture / f"{prefix}.txt").read_text(encoding="utf-8").splitlines()
    current, = [event_fields(line) for line in lines if line.startswith("present ")]
    present = current["present"]
    tokens = set(current["tokens"].split("/"))
    raster = {}
    depth = {}
    for line in lines:
        if line.startswith("static-mesh-raster "):
            fields = event_fields(line)
            raster[identity(fields)] = fields
        elif line.startswith("gbuffer-draw-before-record "):
            fields = event_fields(line)
            if fields.get("present") == present and fields.get("shader") == "5dbc4bd373817984":
                depth[int(fields["native-list"], 16), int(fields["recording"]), int(fields["op"])] = fields
    scissor_events = archived_scissors(capture / f"{prefix}.sync.bin")
    rows = []
    for line in lines:
        if not line.startswith("static-mesh-gpu-readback "):
            continue
        gpu = event_fields(line)
        if gpu["present"] != present or gpu["submit-token"] not in tokens:
            continue
        key = identity(gpu)
        fields = raster[key]
        title = tuple(map(int, fields["title-scissor0"].split(",")))
        native = tuple(map(int, fields["scissor0"].split(",")))
        history = [item for item in scissor_events.get(key[:2], ()) if item[1] <= key[2]]
        source = None
        if history and history[-1][4] == title:
            seq, op, caller, image, _ = history[-1]
            source = {"sequence": seq, "precedingOperation": op, "address": hex(caller),
                      "titleImage": hex(image), "titleRva": hex(caller - image) if image and caller >= image else None}
        changes = None
        snap = depth.get(key)
        if snap and snap.get("dsvViewFmt") == "20":
            stem = f"gbuffer_f{frame:04d}_p{present}"
            before = capture / f"{stem}_b{snap['snap']}_depth.raw"
            after = capture / f"{stem}_a{snap['snap']}_depth.raw"
            if before.is_file() and after.is_file():
                viewport = fields["viewport0"].split(",")
                if viewport[:4] == ["0", "0", "1280", "720"]:
                    changes = depth_changes(before, after, 1280, 720, roi)
        rows.append({
            "list": hex(key[0]), "recording": key[1], "operation": key[2], "submitToken": int(gpu["submit-token"]),
            "fence": int(gpu["fence"]), "inputX": int(gpu["input-x"]), "nativeXYZ":
                [int(gpu[key]) for key in ("native-x", "native-y", "native-z")],
            "pixelShaderInvocations": int(gpu["ps-invocations"]), "titleScissor": title, "nativeScissor": native,
            "titleScissorSource": source, "depthChanges": changes,
        })
    return {"frame": frame, "present": int(present), "roi": roi, "draws": rows}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--frame", type=int, default=118)
    parser.add_argument("--roi", nargs=4, type=int, default=(980, 500, 1120, 650))
    args = parser.parse_args()
    print(json.dumps(analyze(args.capture, args.frame, args.roi), indent=2))
