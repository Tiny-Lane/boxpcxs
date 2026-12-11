"""Join opt-in pass probe readbacks to a confirmed Present and, if available, a G-buffer close.

Set PC_COMPAT_D3D12_PASS_PROBE_FRAMES and PC_COMPAT_D3D12_PASS_PROBE_DIR
to the target scene ordinals and one fresh directory. Set G-buffer capture to
the same scene and directory only when that evidence is also needed.
Set PC_COMPAT_D3D12_PASS_PROBE_COMPUTE=1 to also capture resolved small UAVs
and selected volume slices. Their raw files retain the native texel words.
Set PC_COMPAT_D3D12_PASS_PROBE_EXPOSURE=1 and supply the exact pixel shader
SHA-256 in PC_COMPAT_D3D12_PASS_PROBE_EXPOSURE_SHADER to capture its 1x1 RTV.
Set PC_COMPAT_D3D12_PASS_PROBE_GRAPHICS_SHADER to the full pixel shader SHA-256
and use --require-graphics-pair to require both native RTV snapshots.
External input/output copies require PC_COMPAT_D3D12_PASS_PROBE_EXTERNAL=1.
Run: python tools/inspect_pass_probe.py CAPTURE_DIRECTORY --frame 84
Use --require-external-pair for the external pair and P0/P2 without G-buffer,
or --require-frame-chain for G-buffer, the pair and all three Present planes.
The scene, PresentX interval and recording slot are different counters. The
presenter's frame_NNNNNN_pN.bmp or the displayed HUD do not prove this join.
Both external readbacks are taken after the operation; neither proves FSR mode.
The presenter's actual first (P0) token can differ from the title's input order.
For an untagged old capture, any input-0 association is labeled as an assumption.
"""

import argparse
from collections import defaultdict
import json
from pathlib import Path
import struct


DRAW = "selected-graphics-draw"
TAGS = {
    "command-list-close": {"gb_rt0", "gb_depth", "sdr_rt", "hdr_rt"},
    "external-upscale-post": {"fsr_in", "fsr_out"},
    "translated-compute-post": {"uav_small", "uav_volume"},
    "exposure-draw-post": {"exposure_rt"},
    DRAW: {"draw_rt_before", "draw_rt_after"},
}
U64_MAX = (1 << 64) - 1
PROBE_SCHEMA = "2"
# Compute slots are independently bounded and preserve the original assignments.
SLOTS = {"command-list-close": range(10), "external-upscale-post": range(10, 12),
         "translated-compute-post": range(12, 16), "exposure-draw-post": range(16, 18),
         DRAW: range(18, 20)}
RAW_SLOTS = {"uav_small": range(12, 14), "uav_volume": range(14, 16),
             "exposure_rt": SLOTS["exposure-draw-post"], **dict.fromkeys(TAGS[DRAW], SLOTS[DRAW])}
# Slot layout must stay identical to ScarlettPassProbeCapture in
# scarlett_present_capture.h (close 9 general + 1 reserved HDR, external 2,
# small 2, volume 2, exposure 2, selected graphics 2).
assert SLOTS["command-list-close"] == range(10)
assert SLOTS["external-upscale-post"] == range(10, 12)
assert SLOTS["translated-compute-post"] == range(12, 16)
assert SLOTS["exposure-draw-post"] == range(16, 18)
assert RAW_SLOTS["uav_small"] == range(12, 14)
assert RAW_SLOTS["uav_volume"] == range(14, 16)
assert RAW_SLOTS["exposure_rt"] == range(16, 18)


PRESENT_SCHEMA_FIELD = "present-readback-schema"
PRESENT_SCHEMA = "2"
PRESENT_READBACK_IDENTITY = {PRESENT_SCHEMA_FIELD, "scene", "queue", "scene-token"}
PRESENT_CHAIN_FIELDS = {
    "present": {PRESENT_SCHEMA_FIELD, "present", "confirmed-scene", "confirmed-present", "queue", "tokens", "hr"},
    "present-readback": PRESENT_READBACK_IDENTITY | {"present", "plane", "saved", "status", "size",
                                                      "preview", "expectedBytes", "actualBytes", "writtenBytes"},
}


def rows(path, names, strict_present=False):
    if not path.is_file():
        return
    with path.open(encoding="utf-8-sig", errors="replace") as stream:
        for line in stream:
            first, _, rest = line.strip().partition(" ")
            name = "target" if first.startswith("seq=") else first
            if name not in names:
                continue
            fields, duplicates = {}, set()
            strict_keys = PRESENT_CHAIN_FIELDS.get(name, ()) if strict_present else ()
            for item in ((first + " " + rest) if name == "target" else rest).split():
                key, separator, value = item.partition("=")
                if key in strict_keys and key in fields:
                    duplicates.add(key)
                # A bare identity marker is malformed, not evidence of a legacy row.
                if separator or key in strict_keys:
                    fields[key] = value
            if strict_keys:
                fields["_strict_duplicates"] = duplicates
            yield name, fields


def number(row, key, base=10):
    try:
        value = int(row[key], base)
        return value if 0 <= value <= U64_MAX else None
    except (KeyError, ValueError):
        return None


def validate_raw_target(directory, seq, tag, target):
    if seq not in RAW_SLOTS[tag]:
        return False
    try:
        w, h = map(int, target["size"].split("x"))
        depth, z = number(target, "source-depth"), number(target, "source-z")
        pixel_bytes = number(target, "pixel-bytes")
        effective_format = number(target, "viewFmt") or number(target, "resFmt")
        draw = tag in TAGS[DRAW]
        fp32_rt = (draw or tag == "exposure_rt") and effective_format == 2
        valid_pixel_bytes = (16,) if fp32_rt else (2, 4, 8)
        if (z is None or depth is None or z >= depth or (tag == "uav_small" and depth != 1)
                or pixel_bytes not in valid_pixel_bytes or w <= 0 or h <= 0):
            return False
        if draw or tag == "exposure_rt":
            digest_text = target.get("shader-sha", "")
            digest = bytes.fromhex(digest_text)
            if (depth != 1 or ((not draw or fp32_rt) and (w, h) != (1, 1))
                    or (draw and (number(target, "draws"), number(target, "rts")) != (1, 1))
                    or len(digest_text) != 64 or len(digest) != 32
                    or number(target, "shader", 16) != int.from_bytes(digest[:8], "little")
                    or not number(target, "writer-pso", 16)
                    or number(target, "writer-op") in (None, (1 << 32) - 1)):
                return False
        name = Path(target["file"]).with_suffix(".raw").name
        expected = w * h * pixel_bytes
        if (target.get("raw-saved") != "1" or number(target, "raw-bytes") != expected
                or (directory / name).stat().st_size != expected):
            return False
        target["raw-file"] = name
        return True
    except (KeyError, OSError, ValueError):
        return False


def bitmap_ok(path, size, expected_bytes=None, strict_width=False, preview_size=None):
    # These previews use WriteTopDownBmp24; verify the file, not just saved=1.
    try:
        src_w, src_h = map(int, size.split("x"))
        with path.open("rb") as f:
            head = f.read(54)
            length = f.seek(0, 2)
        if len(head) != 54 or src_w <= 0 or src_h <= 0:
            return False
        magic, advertised, _, offset, dib, w, h, planes, bits, compression = struct.unpack_from(
            "<2sIIIIiiHHI", head)
        return (magic == b"BM" and offset == 54 and dib == 40 and planes == 1 and bits == 24
                and compression == 0 and 0 < w <= src_w and -h == max(1, src_h * w // src_w)
                and advertised == length == 54 + ((w * 3 + 3) & ~3) * -h
                and (expected_bytes is None or length == expected_bytes)
                and (preview_size is None or preview_size == f"{w}x{-h}")
                and (not strict_width or min(64, src_w) <= w <= min(3840, src_w)))
    except (ValueError, OSError):
        return False


def present_problem(scene, present, meta, confirmations):
    if number(meta, "submissions") != 1:
        return "missing or replayed submission"
    if not present or number(meta, "submit-scene") != scene or number(meta, "submit-present") != present:
        return "recording and submission refer to different or unknown frames"
    if not all(number(meta, field, base) for field, base in
               (("list-id", 10), ("recording", 10), ("native-list", 16),
                ("queue", 16), ("token", 10), ("fence", 16), ("value", 10))):
        return "incomplete recording, queue, token or fence identity"
    completed = number(meta, "completed")
    if completed is None or completed == U64_MAX or completed < number(meta, "value"):
        return "fence completion not proven"
    if len(confirmations) != 1:
        return "missing or non-unique Present confirmation"
    p = confirmations[0]
    if (number(p, "hr", 16) != 0 or number(p, "confirmed-scene") != scene or
            number(p, "present") != present or number(p, "confirmed-present") != present or
            number(p, "queue", 16) != number(meta, "queue", 16)):
        return "successful Present frame/queue mismatch"
    try:
        t0, t1 = map(int, p["tokens"].split("/"))
    except (KeyError, ValueError):
        return "invalid Present plane tokens"
    if number(meta, "token") not in (t0, t1):
        return "Present does not name the submitted title token"
    return None


def gbuffer_snapshot(meta, present, captures, targets):
    """Identify the exact attachment cut, never join solely on resource pointer or dimensions."""
    if meta.get("phase") != "command-list-close" or not (targets.keys() & {"gb_rt0", "gb_depth"}):
        return None
    matches = []
    for rec in captures["gbuffer-record"]:
        snap = number(rec, "snap")
        if (snap is None or rec.get("snapshot") != "command-list-close" or number(rec, "present") != present
                or any(number(rec, k, b) != number(meta, k, b) for k, b in
                       (("native-list", 16), ("list-id", 10), ("recording", 10)))):
            continue
        expected = {"gb_rt0": (number(rec, "rt0-resource", 16), 0),
                    "gb_depth": (number(rec, "depth-resource", 16), number(rec, "depthSubresource"))}
        if any((number(t, "source-resource", 16), number(t, "subresource")) != expected.get(tag)
               for tag, t in targets.items()):
            continue
        submits = [s for s in captures["gbuffer-submit"]
                   if number(s, "present") == present and number(s, "snap") == snap]
        if len(submits) == 1 and submits[0].get("matched") == "1" and all(
                number(submits[0], k, b) == number(meta, k, b) for k, b in
                (("queue", 16), ("token", 10), ("fence", 16), ("value", 10),
                 ("submit-scene", 10), ("submit-present", 10))):
            matches.append(snap)
    return matches[0] if len(matches) == 1 else None


def identity_number(row, key, base=10):
    value = row.get(key, "")
    digits = value[2:] if base == 16 and value[:2].lower() == "0x" else value
    alphabet = "0123456789abcdefABCDEF" if base == 16 else "0123456789"
    return number(row, key, base) if digits and all(c in alphabet for c in digits) else None


def scene_token_from_readbacks(scene, present, confirmation, rows, p0):
    if (not present or confirmation.get("_strict_duplicates") or
            identity_number(confirmation, "hr", 16) != 0 or
            identity_number(confirmation, "present") != present or
            identity_number(confirmation, "confirmed-scene") != scene or
            not (queue := identity_number(confirmation, "queue", 16))):
        return None, "unconfirmed-present"
    if any(not identity_number(r, "present") or identity_number(r, "plane") not in (0, 1, 2) or
           (r["_strict_duplicates"] & {"present", "plane"}) for r in rows):
        return None, "unassignable-present-readback"
    inputs = confirmation.get("tokens", "").split("/")
    tokens = [identity_number({"token": raw}, "token") for raw in inputs]
    if len(tokens) != 2 or None in tokens:
        return None, "invalid-confirmation-tokens"
    new_schema = PRESENT_SCHEMA_FIELD in confirmation or any(PRESENT_READBACK_IDENTITY & r.keys() for r in rows)
    if new_schema:
        if confirmation.get(PRESENT_SCHEMA_FIELD) != PRESENT_SCHEMA:
            return None, "invalid-present-readback-schema"
        for r in rows:
            if identity_number(r, "present") != present:
                continue
            token = identity_number(r, "scene-token")
            is_p0 = identity_number(r, "plane") == 0
            valid_token = bool(token) and token in tokens if is_p0 else token == 0
            if (r["_strict_duplicates"] or r.get(PRESENT_SCHEMA_FIELD) != PRESENT_SCHEMA or
                    identity_number(r, "scene") != scene or identity_number(r, "queue", 16) != queue or
                    not valid_token):
                return None, "invalid-present-readback-identity"
        if p0 is not None:
            return identity_number(p0, "scene-token"), "presenter-p0"
    elif p0 is not None and tokens[0] and tokens[1] in (0, tokens[0]):
        # No explicit host role in genuine old artifacts. Do not guess when
        # two distinct nonzero input tokens could name different planes.
        return tokens[0], "legacy-input0-assumption"
    return None, "missing-present-p0" if p0 is None else "legacy-role-unproven"


def frame_chain(directory, scene, captures, probes, stamps, require_gbuffer=True):
    issues = []
    if any(not p["present_matched"] for p in probes):
        issues.append("capture includes unattributable probe records")
    confirmations = captures["present"]
    confirmation = confirmations[0] if len(confirmations) == 1 else {}
    present = identity_number(confirmation, "confirmed-present")
    gbuffer, external, graphics, planes = [], [], [], []
    plane_previews = {}
    readbacks = captures["present-readback"]
    p0 = None
    for plane in (range(3) if require_gbuffer else (0, 2)):
        records = [r for r in readbacks
                   if present and identity_number(r, "present") == present and identity_number(r, "plane") == plane]
        if len(records) == 1:
            r = records[0]
            size = identity_number(r, "expectedBytes")
            if (not r["_strict_duplicates"] and r.get("saved") == "1" and r.get("status") == "ok" and size
                    and size == identity_number(r, "actualBytes") == identity_number(r, "writtenBytes")
                    and bitmap_ok(directory / f"scene_f{scene:04}_p{present}_color{plane}.bmp",
                                  r.get("size", ""), size, strict_width=True, preview_size=r.get("preview"))):
                planes.append(plane)
                if plane == 0:
                    p0 = r
                cs, hdr_route = number(r, "presenter-output-cs"), number(r, "presenter-hdr-route")
                known = plane == 2 and cs is not None and cs < 0xFFFFFFFF and hdr_route in (0, 1)
                plane_previews[plane] = {
                    "size": r.get("preview"), "encoding": r.get("preview-encoding"),
                    "resource_format": number(r, "format"),
                    "presenter_output_color_space": cs if known else None,
                    "presenter_hdr_route": bool(hdr_route) if known else None,
                }
                continue
        issues.append(f"missing, ambiguous or incomplete confirmed Present plane: {plane}")
    scene_token, scene_token_source = scene_token_from_readbacks(scene, present, confirmation, readbacks, p0)
    if scene_token is None:
        issues.append(f"no evidenced Present P0 scene token: {scene_token_source}")
    for p in probes:
        stamp = stamps.get((p["seq"], p["present"]), {})
        if (not p["present_matched"] or not present or p["present"] != present
                or not scene_token or number(stamp, "token") != scene_token):
            continue
        targets = {t["tag"]: t for t in p["targets"]}
        if p["same_gbuffer_close_snap"] is not None and {"gb_rt0", "gb_depth"} <= targets.keys():
            gbuffer.append(p["seq"])
        if p["phase"] == DRAW:
            graphics.append(p["seq"])
        if p["phase"] == "external-upscale-post" and {"fsr_in", "fsr_out"} <= targets.keys():
            # Both are read after the pass. Sampling the same texel storage
            # twice cannot distinguish input from output.
            identities = {(number(targets[tag], "source-resource", 16), number(targets[tag], "subresource"))
                          for tag in ("fsr_in", "fsr_out")}
            if len(identities) == 2:
                external.append(p["seq"])
    if require_gbuffer and not gbuffer:
        issues.append("no matched scene-token G-buffer close with both color and depth")
    if not external:
        issues.append("no single scene-token external-upscale record with distinct input and output")
    return {"complete": not issues, "present": present, "presentx_interval": present,
            "gbuffer_seqs": gbuffer, "external_seqs": external, "graphics_seqs": graphics,
            "planes": planes, "plane_previews": plane_previews,
            "scene_token": scene_token, "scene_token_source": scene_token_source, "issues": issues,
            "coverage": "Same-interval evidence; BMPs are previews and presenter color tags are not display calibration. "
                        "Not pass order, shader dataflow, camera identity, "
                        "FSR mode, or GI/exposure correctness; verify those separately."}


def inspect(directory, scene, require_frame_chain=False, require_external_pair=False):
    groups = defaultdict(lambda: defaultdict(list))
    captures, legacy_names = defaultdict(list), defaultdict(set)
    check_chain = require_frame_chain or require_external_pair
    invalid = 0
    names = {"present", "gbuffer-record", "gbuffer-submit"}
    if check_chain:
        names.add("present-readback")
    for name, r in rows(directory / f"capture_f{scene:04}.txt", names, strict_present=check_chain):
        captures[name].append(r)
    for name, r in rows(directory / f"pass_probe_f{scene:04}.txt", {"probe-retire", "target"}):
        seq, present = number(r, "seq"), number(r, "present")
        schema = r.get("schema")
        if (seq is None or (schema is not None and
                            (schema != PROBE_SCHEMA or not present or number(r, "scene") != scene))):
            invalid += 1
            continue
        if schema is None:
            legacy_names[seq].add(present)
        groups[seq, present][name].append(r)
    probes, stamps = [], {}
    for (seq, present), events in groups.items():
        retired = events["probe-retire"]
        meta = retired[0] if len(retired) == 1 else {}
        if check_chain:
            stamps[seq, present] = meta
        phase = meta.get("phase")
        schemas = {r.get("schema") for records in events.values() for r in records}
        tagged = schemas == {PROBE_SCHEMA}
        issues = []
        if invalid:
            issues.append("manifest has unassigned probe records")
        if len(schemas) != 1:
            issues.append("mixed legacy and interval-tagged records")
        if tagged and seq not in SLOTS.get(phase, ()):
            issues.append("probe slot is outside its recording-phase reservation")
        if not tagged and len(legacy_names[seq]) > 1:
            # The original BMP name contains the scene and sequence but not the Present.
            issues.append("multiple Present intervals share this BMP name")
        if not meta:
            issues.append("missing/duplicate probe identity (legacy or incomplete capture)")
        elif issue := present_problem(scene, present, meta, captures["present"]):
            issues.append(issue)
        targets = {}
        for r in events["target"]:
            tag = r.get("tag", "")
            if tag not in TAGS.get(phase, set()) or (tagged and r.get("phase") != phase):
                issues.append(f"unidentified target or recording phase: {tag}")
                continue
            if tag in targets:
                issues.append(f"duplicate target: {tag}")
            name = (f"pass_f{scene:04}_p{present}_s{seq:02}_{tag}.bmp" if tagged
                    else f"pass_f{scene:04}_s{seq:02}_{tag}.bmp")
            targets[tag] = {**r, "file": name}
            if (not number(r, "source-resource", 16) or number(r, "subresource") is None or
                    r.get("saved") != "1" or not bitmap_ok(directory / name, r.get("size", ""),
                                                          strict_width=check_chain)):
                issues.append(f"missing resource identity or incomplete BMP: {tag}")
            if tag in RAW_SLOTS and not validate_raw_target(directory, seq, tag, targets[tag]):
                issues.append(f"invalid selected slice or incomplete raw capture: {tag}")
        if phase == DRAW:
            # A pre-copy can survive a rejected draw. Never join across leases,
            # even for the same PS and RTV, or require the pixels to differ.
            if not tagged or targets.keys() != TAGS[DRAW]:
                issues.append("missing interval-tagged before/after pair for selected draw")
            else:
                before, after = targets["draw_rt_before"], targets["draw_rt_after"]
                fields = ("source-resource", "subresource", "binding-token", "size", "pixel-bytes",
                          "resFmt", "fpFmt", "viewFmt", "shader-sha", "writer-pso", "writer-op")
                if any(not before.get(k) or before[k] != after.get(k) for k in fields):
                    issues.append("selected draw snapshots do not identify the same writer and RTV")
        if not targets:
            issues.append("no attributable readback target")
        snap = None if issues else gbuffer_snapshot(meta, present, captures, targets)
        probes.append({"seq": seq, "present": present, "presentx_interval": present, "phase": phase,
                       "present_matched": not issues,
                       "recording": [meta.get("list-id"), meta.get("recording")],
                       "fence": [meta.get("fence"), meta.get("value")],
                       "same_gbuffer_close_snap": snap,
                       "targets": [{k: t[k] for k in ("tag", "source-resource", "binding-token", "write-epoch",
                                   "shader", "shader-sha", "writer-pso", "writer-op", "subresource", "size", "source-depth", "source-z", "pixel-bytes",
                                   "resFmt", "fpFmt", "viewFmt", "nz", "zero", "nan", "inf", "mean", "file",
                                   "raw-file") if k in t}
                                   for t in targets.values()], "issues": issues})
    report = {"frame": scene, "scene_3d_ordinal": scene,
              "unassigned_probe_records": invalid, "present_confirmations": len(captures["present"]),
            "gbuffer_records": len(captures["gbuffer-record"]), "probes": sorted(probes, key=lambda p: p["seq"]),
            "coverage": "Readback correlation only. Shader-specific GI, shadow, exposure, autofocus, "
                        "DoF and GPU constant inputs are not recorded by these hooks. "
                        "Sequence is not GPU order. A matched close is not a unique draw."}
    if check_chain:
        report["frame_chain"] = frame_chain(directory, scene, captures, probes, stamps, require_frame_chain)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--frame", type=int, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--require-frame-chain", action="store_true",
                      help="require G-buffer color/depth, an external input/output pair and three Present planes")
    mode.add_argument("--require-external-pair", action="store_true",
                      help="require an external input/output pair and Present P0/P2, without requiring G-buffer")
    parser.add_argument("--require-graphics-pair", action="store_true",
                        help="require at least one complete before/after RTV pair from a selected draw")
    args = parser.parse_args()
    if not args.directory.is_dir() or not 1 <= args.frame <= 1_000_000:
        parser.error("expected an existing capture directory and positive 3D frame ordinal")
    report = inspect(args.directory, args.frame, args.require_frame_chain, args.require_external_pair)
    print(json.dumps(report, indent=2))
    # Fail closed for automated use: absence, partial results and historical
    # manifests without proof must not turn a rendering check green.
    ok = report["probes"] and all(p["present_matched"] for p in report["probes"])
    check_chain = args.require_frame_chain or args.require_external_pair
    if args.require_graphics_pair:
        ok = ok and (report["frame_chain"]["graphics_seqs"] if check_chain else
                     any(p["phase"] == DRAW for p in report["probes"]))
    return 0 if ok and (not check_chain or report["frame_chain"]["complete"]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
