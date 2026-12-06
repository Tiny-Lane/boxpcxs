"""Compare the captured PackInstances input words against UMA ownership."""

import argparse
import collections
import json
import re
import struct
from pathlib import Path


def fields(line: str) -> dict[str, str]:
    return dict(re.findall(r"(?:^|\s)([\w-]+)=([^\s]+)", line))


def identity(row: dict[str, str]) -> tuple[str, str]:
    name = f"{int(row['list'], 16):#x}/{row['recording']}/{row['op']}"
    return name, row["recorded-present"]


def prior_scopes(path: Path, first: int) -> list:
    data = path.read_bytes()
    tail, capacity, version = struct.unpack_from("<qQQ", data)
    if version != 3 or not capacity or len(data) != 32 + capacity * 80 or not 0 <= tail - first < capacity:
        raise ValueError(f"Invalid synchronization archive: {path}")
    result = []
    for seq in range(first, tail + 1):
        offset = 32 + 80 * ((seq - 1) % capacity)
        if struct.unpack_from("<q", data, offset)[0] == seq and struct.unpack_from("<I", data, offset + 20)[0] == 75:
            result.append((seq, struct.unpack_from("<7Q", data, offset + 24)))
    return result


def analyze(run: Path, frame: int):
    capture = run / "capture"
    prefix = f"capture_f{frame:04}"
    report_path = run / f"capture-verify-f{frame:04}.json"
    if not report_path.is_file():
        report_path = run / f"capture-check-f{frame:04}.json"
    report = json.loads(report_path.read_text(encoding="utf-8-sig"))
    records = collections.defaultdict(list)
    for line in (capture / f"{prefix}.txt").read_text(encoding="utf-8").splitlines():
        event, _, _ = line.partition(" ")
        if event.startswith("terrain-pack-") or event == "sync-archive-start":
            records[event].append(fields(line))
    scopes = prior_scopes(capture / f"{prefix}.sync.bin", int(records["sync-archive-start"][0]["first"]))
    comparison = {row["identity"]: row for row in report["packSources"] if row["cpuDifferent"]}
    sources = {identity(row): row for row in records["terrain-pack-cpu-source"] if row["state"] == "saved"}
    gpus = {identity(row): row for row in records["terrain-pack-gpu"] if row["state"] == "retired"}
    ranges = collections.defaultdict(list)
    for row in records["terrain-pack-input-protection"]:
        ranges[identity(row)].append((int(row["begin"], 0), int(row["end"], 0)))

    for row in records["terrain-pack-input-protection-summary"]:
        pair = identity(row)
        producer = comparison.get(pair[0])
        if not producer or pair not in sources or pair not in gpus:
            continue
        begin, end = int(row["begin"], 0), int(row["end"], 0)
        protected = ranges[pair]
        stable = row["stable"] == "1" and row["capped"] == "0" and int(row["hr"], 0) == 0
        cpu = (capture / sources[pair]["file"]).read_bytes()
        gpu = (capture / gpus[pair]["file"]).read_bytes()
        within = outside = 0
        for words in struct.iter_unpack("<20I", gpu):
            if words[14:16] != (0x5041434b, 0x504f5354):
                continue
            offset = words[11] * 4
            if offset + 4 > len(cpu) or struct.unpack_from("<I", cpu, offset)[0] == words[0]:
                continue
            if any(lo <= begin + offset and begin + offset + 4 <= hi for lo, hi in protected):
                within += 1
            else:
                outside += 1
        if within + outside != producer["cpuDifferent"]:
            raise ValueError(f"CPU/GPU word counts disagree for {pair[0]} at frame {frame}")

        native_list, generation, op = (int(value, 0) for value in pair[0].split("/"))
        native_resource = int(row["resource"], 16)
        pack_seq = next((seq for seq, words in scopes if words[0] == native_list and words[1] == generation
                         and words[3] == 0xda6bbde223cedb00 and words[6] == op), 0)
        candidates = [
            {"seq": str(seq), "shader": f"{words[3]:x}", "range": [hex(words[4]), hex(words[5])],
             "identity": f"{words[0]:#x}/{words[1]}/{words[6]}"}
            for seq, words in scopes
            if seq < pack_seq and words[2] == native_resource and words[4] < end and words[5] > begin
        ]
        yield {
            "frame": f"{frame:04}", "identity": pair[0], "compare": producer["cpuCompared"],
            "differences": producer["cpuDifferent"], "gpuUploadCompared": producer["uploadCompared"],
            "gpuUploadDifferences": producer["uploadDifferent"], "stable": "1" if stable else "0",
            "begin": row["begin"], "end": row["end"],
            "blocked": sum(min(end, hi) - max(begin, lo) for lo, hi in protected),
            "changedWithinProtection": within, "changedOutsideProtection": outside,
            "protection": [[hex(lo), hex(hi)] for lo, hi in protected], "matchingKnownScopes": candidates[-6:],
        }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("frames", nargs="+", type=int)
    args = parser.parse_args()
    for frame in args.frames:
        for result in analyze(args.run, frame):
            print(json.dumps(result, separators=(",", ":")))


if __name__ == "__main__":
    main()
