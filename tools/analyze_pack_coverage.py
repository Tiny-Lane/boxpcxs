"""Join captured PackInstances lanes to recorded Mesh indirect argument reads."""

import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import struct


HEADER = struct.Struct("<4Q")
ENTRY = struct.Struct("<QQII7Q")
WORD = struct.Struct("<I")
PACK_LANE = struct.Struct("<20I")
INDEX_MASK = (1 << 29) - 1
PACK_MAGIC = int.from_bytes(b"KCAP", "little")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def load_sidecar(path, identity):
    records = defaultdict(list)
    for line in path.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        name, *fields = line.split()
        if name not in {"terrain-pack-cpu-source", "terrain-pack-gpu", "terrain-pack-view"}:
            continue
        row = dict(field.split("=", 1) for field in fields)
        if (int(row["list"], 16), int(row["recording"]), int(row["op"])) == identity:
            records[name].append(row)

    cpu, = records["terrain-pack-cpu-source"]
    gpu, = records["terrain-pack-gpu"]
    views = records["terrain-pack-view"]
    require(sorted(int(row["slot"]) for row in views) == [0, 1, 2], "expected three distinct Pack views")
    return cpu, gpu, {int(row["slot"]): row for row in views}


def read_archive(path, identity, resource, begin, end, shader):
    archive = path.read_bytes()
    next_entry, capacity, version, _ = HEADER.unpack_from(archive)
    require(version == 3 and len(archive) == HEADER.size + capacity * ENTRY.size,
            "unexpected sync archive format")
    producer = []
    writes = []
    submissions = defaultdict(list)
    reads = []
    for index in range(max(0, next_entry - capacity), next_entry):
        offset = HEADER.size + index % capacity * ENTRY.size
        seq, _, tid, event, *args = ENTRY.unpack_from(archive, offset)
        if seq != index + 1:
            continue
        if event == 68:  # CaptureListSubmit: queue, token, list, generation, fence object/value.
            queue, token, command_list, recording, fence_object, fence, _ = args
            submissions[command_list, recording].append({
                "seq": seq, "token": token, "queue": hex(queue),
                "fenceObject": hex(fence_object), "fence": fence,
            })
        elif event == 60:  # IndirectProducer
            command_list, recording, destination, digest, _, op, _ = args
            if (command_list, recording, op) == identity and destination == resource and digest == shader:
                producer.append(seq)
        elif event == 75:  # CaptureCullWriteScope
            command_list, recording, destination, digest, start, stop, op = args
            if (command_list, recording, op) == identity and (destination, digest) == (resource, shader):
                if (start, stop) == (begin, end):
                    writes.append(seq)
        elif event == 59:  # IndirectInput
            command_list, recording, source, argument, packed, flags, op = args
            # This archive's Mesh record has three DWORDs, no separate count buffer,
            # and a 16-byte pitch in the producer's UAV.
            if source == resource and packed == ((12 << 32) | 1) and flags == 3:
                if begin <= argument and argument + 12 <= end and (argument - begin) % 16 == 0:
                    reads.append((seq, tid, command_list, recording, op, argument))

    producer_seq, = producer
    write_seq, = writes
    require(producer_seq < write_seq, "expected Pack output scope to follow its producer event")
    return producer_seq, write_seq, submissions, reads


def analyze(directory, frame, identity):
    stem = f"capture_f{frame:04d}"
    cpu_info, gpu_info, views = load_sidecar(directory / f"{stem}.txt", identity)
    source = views[0]
    output = views[2]
    require(cpu_info["state"] == "saved" and gpu_info["state"] == "retired", "incomplete Pack artifacts")
    require(all(int(cpu_info[key], 16) == int(source[key], 16) for key in ("resource", "begin", "end")),
            "CPU source and native slot 0 disagree")
    require(int(source["format"]) == 42 and int(source["stride"]) == 4, "slot 0 is not R32_UINT")
    cpu = (directory / cpu_info["file"]).read_bytes()
    gpu = (directory / gpu_info["file"]).read_bytes()
    source_begin, source_end = (int(source[key], 16) for key in ("begin", "end"))
    require(len(cpu) == source_end - source_begin == int(cpu_info["view-bytes"]),
            "CPU snapshot does not span the entire source view")
    words = [word for word, in WORD.iter_unpack(cpu)]
    lanes = list(PACK_LANE.iter_unpack(gpu))
    require(len(words) == len(lanes) == int(gpu_info["active"]) == int(gpu_info["captured"]),
            "Pack lane count does not match the source view")
    require(all(lane[14] == PACK_MAGIC and lane[1] == (lane[0] & INDEX_MASK) for lane in lanes),
            "invalid Pack lane magic or decoded index")
    expected = {word & INDEX_MASK: (index, word) for index, word in enumerate(words)}
    require(len(expected) == len(words), "duplicate CPU indices need separate analysis")
    actual = Counter(lane[1] for lane in lanes)
    stride = int(gpu_info["cb0"].split(",")[2], 16)
    require(stride == 16, "unsupported Pack output pitch")
    begin, end = (int(output[key], 16) for key in ("begin", "end"))
    resource = int(output["resource"], 16)
    token = int(gpu_info["token"])
    shader = int(gpu_info["shader"], 16)
    require(all(begin + index * stride + stride <= end for index in expected.keys() | actual.keys()),
            "Pack index outside its output view")

    archive = directory / f"{stem}.sync.bin"
    producer_seq, write_seq, submissions, reads = read_archive(
        archive, identity, resource, begin, end, shader,
    )
    pack_submission, = [row for row in submissions[identity[:2]] if row["token"] == token]
    require(pack_submission["queue"] == hex(int(gpu_info["queue"], 16)) and
            pack_submission["fenceObject"] == hex(int(gpu_info["fence-object"], 16)) and
            pack_submission["fence"] == int(gpu_info["fence"]),
            "sidecar and archive disagree on the Pack submission")
    matched = []
    read_count = 0
    for seq, thread, command_list, recording, op, argument in reads:
        if seq <= write_seq:
            continue
        same_token = [row for row in submissions[command_list, recording] if row["token"] == token]
        if not same_token:
            continue
        read_count += 1
        j = (argument - begin) // stride
        if j not in expected:
            continue
        source_index, word = expected[j]
        matched.append({
            "j": j, "cpuShift": word >> 29, "cpuWord": f"0x{word:08x}",
            "sourceWordIndex": source_index,
            "sourceTitleAddress": hex(int(cpu_info["title"], 16) + source_index * WORD.size),
            "actualPackLanes": actual[j],
            "consumer": {
                "list": hex(command_list), "recording": recording, "op": op,
                "syncSeq": seq, "thread": thread, "argumentResource": hex(resource),
                "argumentOffset": hex(argument), "argumentBytes": 12, "submissions": same_token,
            },
        })

    omissions = [row for row in matched if row["actualPackLanes"] == 0]
    touched_reads = [row for row in matched if row["actualPackLanes"] != 0]
    return {
        "archiveFrame": frame,
        "pack": {
            "list": hex(identity[0]), "recording": identity[1], "op": identity[2],
            "recordedScene": int(gpu_info["recorded-scene"]),
            "recordedPresent": int(gpu_info["recorded-present"]),
            "submittedPresent": int(gpu_info["submitted-present"]),
            "shaderHashPrefix": gpu_info["shader"],
            "producerSyncSeq": producer_seq, "outputScopeSyncSeq": write_seq,
            "submission": pack_submission,
        },
        "cpuSource": {
            "file": cpu_info["file"], "fileSha256": hashlib.sha256(cpu).hexdigest(),
            "phase": cpu_info["phase"], "mappingToken": hex(int(cpu_info["token"], 16)),
            "nativeResource": hex(int(source["resource"], 16)),
            "nativeBegin": hex(source_begin), "nativeEndExclusive": hex(source_end),
            "titleBegin": hex(int(cpu_info["title"], 16)),
            "titleEndExclusive": hex(int(cpu_info["title"], 16) + len(cpu)),
            "bytes": len(cpu), "format": "R32_UINT",
        },
        "gpuLaneArtifact": {
            "file": gpu_info["file"], "fileSha256": hashlib.sha256(gpu).hexdigest(),
            "jHistogram": dict(sorted(actual.items())),
        },
        "slot2Output": {
            "nativeResource": hex(resource), "nativeBegin": hex(begin),
            "nativeEndExclusive": hex(end), "recordPitchBytes": stride,
        },
        "counts": {
            "cpuWords": len(words), "cpuDistinctJ": len(expected), "gpuLanes": len(lanes),
            "gpuDistinctJ": len(actual),
            "cpuGpuWordsDiffer": sum(word != lane[0] for word, lane in zip(words, lanes)),
            "cpuGpuLaneIndicesDiffer": sum((word & INDEX_MASK) != lane[1] for word, lane in zip(words, lanes)),
            "cpuGpuLaneShiftsDiffer": sum((word >> 29) != (lane[0] >> 29) for word, lane in zip(words, lanes)),
            "sameSubmissionTokenMeshReads": read_count,
            "meshReadsListedByCpu": len(matched),
            "meshReadsListedByCpuButOmittedByGpuPack": len(omissions),
            "distinctOmittedMeshJ": len({row["j"] for row in omissions}),
            "meshReadsListedByCpuAndTouchedByGpuPack": len(touched_reads),
        },
        "omissions": omissions,
        "touchedMeshReads": touched_reads,
        "interpretation": (
            "An omission means the CPU listed j and a same-token Mesh input used its slot 2 record, "
            "but no observed lane of this Pack dispatch indexed j. This does not measure the original "
            "consumer count for omitted rows or establish which draws cover the target depth region."
        ),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture_directory", type=Path)
    parser.add_argument("--frame", type=int, required=True)
    parser.add_argument("--list", dest="native_list", type=lambda value: int(value, 0), required=True)
    parser.add_argument("--recording", type=int, required=True)
    parser.add_argument("--op", type=int, required=True)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    identity = (args.native_list, args.recording, args.op)
    result = analyze(args.capture_directory, args.frame, identity)
    output = json.dumps(result, indent=2) + "\n"
    if args.output:
        args.output.write_text(output, encoding="utf-8", newline="\n")
    else:
        print(output, end="")


if __name__ == "__main__":
    main()
