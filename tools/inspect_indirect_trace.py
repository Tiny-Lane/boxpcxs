#!/usr/bin/env python3
"""Inspect the bounded v2 sync diagnostic ring after a recording run.

Producer association is a recording-order hint, not GPU execution order.
Resource identities can be reused; unknown-address writes remain unknown.
"""
import argparse
from collections import Counter
from pathlib import Path
import struct

HEADER = struct.Struct("<qQQQ")
ENTRY = struct.Struct("<qQII7Q")
INPUT, PRODUCER, PENDING, EXECUTION = 59, 60, 61, 62
BUDGET_SAMPLE, MESH_PROBE, MESH_SAMPLE = 63, 64, 65
LIST_BUDGET = 1 << 27
MAX_RECORD_COST = 1 << 26
COUNTED, SECOND_FLAG = 0x100, 0x200
MASK32 = (1 << 32) - 1


def entries(data):
    if len(data) < HEADER.size:
        raise ValueError("truncated ring header")
    tail, capacity, version, _pid = HEADER.unpack_from(data)
    if version != 2 or not capacity or tail < 0:
        raise ValueError("unsupported or invalid diagnostic ring")
    if capacity > (len(data) - HEADER.size) // ENTRY.size:
        raise ValueError("truncated ring")
    for seq in range(max(1, tail - capacity + 1), tail + 1):
        offset = HEADER.size + ((seq - 1) % capacity) * ENTRY.size
        row = ENTRY.unpack_from(data, offset)
        if row[0] == seq:
            yield seq, row[3], row[4:]


def merge_candidate(previous, current):
    """Necessary conditions only. Never licenses merging native commands."""
    if previous is None:
        return False
    a, b = previous, current
    return (
        a[:4] == b[:4] and
        a[5] & MASK32 == b[5] & MASK32 == 1 and
        a[5] >> 32 == b[5] >> 32 != 0 and
        a[4] + (a[5] >> 32) == b[4] and
        not (a[6] & COUNTED or b[6] & COUNTED) and
        b[6] & SECOND_FLAG != 0 and
        a[6] & 0xff == b[6] & 0xff and
        ((a[6] >> 32) + 1) & MASK32 == b[6] >> 32
    )


def analyze(rows, resource=None):
    latest = {}
    list_writers = {}
    opaque = {}
    prior_execution = {}
    mesh_probes = {}
    consumers, pending = [], []
    stats = Counter()
    for seq, kind, a in rows:
        list_key = a[:2]
        if kind == PRODUCER:
            if a[2]:
                latest[a[2]] = (seq, a)
                list_writers[a[:3]] = (seq, a)
                stats["known_writer_candidates"] += 1
            else:
                opaque[list_key] = (seq, a)
                stats["opaque_writer_candidates"] += 1
        elif kind == INPUT:
            stats["input_requests"] += 1
            if resource is None or resource == a[2]:
                consumers.append((seq, a, latest.get(a[2]), opaque.get(list_key)))
        elif kind == PENDING:
            pending.append((seq, a))
            stats["pending_compute_work"] += 1
        elif kind == EXECUTION:
            stats["recorded_indirect_chunks"] += 1
            stats["live_batch_appends"] += bool(a[6] & SECOND_FLAG)
            stats["possible_merge_pairs"] += merge_candidate(prior_execution.get(list_key), a)
            prior_execution[list_key] = a
        elif kind == BUDGET_SAMPLE:
            cost, limited = a[3:5]
            stats["gpu_budget_samples"] += 1
            stats["gpu_budget_peak_cost"] = max(stats["gpu_budget_peak_cost"], cost)
            stats["gpu_limited_records"] += limited
            stats["gpu_samples_with_limits"] += bool(limited)
            stats["gpu_samples_at_budget"] += cost == LIST_BUDGET
            # If even the final remainder holds a largest record, it could
            # not have been rejected by the cumulative cap in this recording.
            stats["gpu_limited_samples_near_budget"] += bool(limited and cost > LIST_BUDGET - MAX_RECORD_COST)
        elif kind == MESH_PROBE:
            mesh_probes[list_key] = list_writers.get(a[:3])
        elif kind == MESH_SAMPLE:
            source_x, converted_x = a[4] & MASK32, a[4] >> 32
            stats["gpu_mesh_samples"] += 1
            stats["gpu_mesh_source_zero"] += source_x == 0
            stats["gpu_mesh_changed_x"] += source_x != converted_x
            stats["gpu_mesh_nonzero_to_zero"] += source_x != 0 and converted_x == 0
            stats["gpu_mesh_nonunit_y_or_z"] += a[5:7] != (1, 1)
            stats["gpu_mesh_converted_nonzero"] += converted_x != 0
            writer = mesh_probes.pop(list_key, None)
            if writer:
                prefix = f"gpu_mesh_writer_{writer[1][3]:016x}"
                stats[f"{prefix}_samples"] += 1
                stats[f"{prefix}_source_zero"] += source_x == 0
    return stats, consumers, pending


def describe_writer(candidate):
    if candidate is None:
        return "none retained"
    seq, a = candidate
    return (f"event={seq} list=0x{a[0]:x}/{a[1]} "
            f"hash-prefix=0x{a[3]:016x} pso=0x{a[4]:x} flags=0x{a[6]:x}")


def self_test():
    capacity = 11
    data = bytearray(HEADER.size + capacity * ENTRY.size)
    HEADER.pack_into(data, 0, 13, capacity, 2, 123)
    def put(seq, kind, args, committed=True):
        ENTRY.pack_into(data, HEADER.size + ((seq - 1) % capacity) * ENTRY.size,
                        seq if committed else -seq, 0, 1, kind, *args)
    put(2, PRODUCER, (1, 2, 0x99, 0x111, 4, 0, 0))  # overwritten
    put(3, PRODUCER, (1, 2, 0x55, 0x222, 4, 0, 0))
    put(4, PRODUCER, (1, 2, 0, 0x333, 4, 0, 1))
    put(5, INPUT, (1, 2, 0x55, 16, 1 | (16 << 32), 0, 0))
    put(6, EXECUTION, (1, 2, 5, 6, 0, 1 | (16 << 32), 1 << 32))
    put(7, EXECUTION, (1, 2, 5, 6, 16, 1 | (16 << 32), (2 << 32) | SECOND_FLAG))
    put(8, EXECUTION, (1, 2, 5, 6, 32, 1 | (16 << 32), (3 << 32) | SECOND_FLAG | COUNTED))
    put(9, PRODUCER, (1, 2, 0x55, 0x444, 4, 0, 0), False)
    put(10, PENDING, (1, 2, 4, 0x222, 32, 1, 1))
    put(11, BUDGET_SAMPLE, (1, 2, 13, LIST_BUDGET, 2, 0, 0))
    put(12, MESH_PROBE, (1, 2, 0x55, 16, 0x19000, 4, 0))
    put(13, MESH_SAMPLE, (1, 2, 13, 27, 7 | (7 << 32), 1, 1))
    stats, inputs, pending = analyze(entries(data))
    assert stats["possible_merge_pairs"] == 1
    assert stats["known_writer_candidates"] == 1
    assert stats["recorded_indirect_chunks"] == 3
    assert stats["gpu_budget_samples"] == stats["gpu_limited_samples_near_budget"] == 1
    assert stats["gpu_limited_records"] == 2
    assert stats["gpu_mesh_samples"] == stats["gpu_mesh_converted_nonzero"] == 1
    assert stats["gpu_mesh_writer_0000000000000222_samples"] == 1
    assert len(inputs) == 1 and inputs[0][2][0] == 3 and inputs[0][3][0] == 4
    assert len(pending) == 1
    print("PASS: wrapped ring, incomplete entry, writer association, counted merge exclusion and pending work")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ring", nargs="?", type=Path)
    parser.add_argument("--resource", type=lambda s: int(s, 0))
    parser.add_argument("--limit", type=int, default=20)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    if args.ring is None or args.limit < 1:
        parser.error("a ring path and positive --limit are required")
    stats, consumers, pending = analyze(entries(args.ring.read_bytes()), args.resource)
    for key, value in sorted(stats.items()):
        print(f"{key}: {value}")
    print("Recording-order candidates only; aliases, pointer reuse, missing ring entries and cross-queue ordering may change attribution.")
    for seq, a, writer, unknown in consumers[-args.limit:]:
        role = "count" if a[5] & SECOND_FLAG else "args"
        print(f"input {seq}: {role} resource=0x{a[2]:x} offset={a[3]} list=0x{a[0]:x}/{a[1]} op={a[6]}")
        print("  previous matching writer:", describe_writer(writer))
        print("  previous same-list opaque writer:", describe_writer(unknown))
    for seq, a in pending[-args.limit:]:
        print(f"pending {seq}: list=0x{a[0]:x}/{a[1]} pso=0x{a[2]:x} hash-prefix=0x{a[3]:016x} work={a[4:7]}")


if __name__ == "__main__":
    main()
