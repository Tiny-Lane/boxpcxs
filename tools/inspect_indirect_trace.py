#!/usr/bin/env python3
"""Inspect a live sync ring or a preserved GBuffer frame's sync archive.

Producer association is a recording-order hint, not GPU execution order.
Resource identities can be reused; unknown-address writes remain unknown.
"""
import argparse
from collections import Counter, defaultdict
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import struct

HEADER = struct.Struct("<qQQQ")
ENTRY = struct.Struct("<qQII7Q")
INPUT, PRODUCER, PENDING, EXECUTION = 59, 60, 61, 62
BUDGET_SAMPLE, MESH_PROBE, MESH_SAMPLE = 63, 64, 65
NATIVE_LIST_IDENTITY, NATIVE_LIST_OPERATION, CAPTURE_LIST_SUBMIT = 57, 58, 68
INDIRECT_MESH_PROBE, INDIRECT_MESH_SAMPLE = 69, 70
CAPTURE_PIXEL_BINDING = 71
CAPTURE_HIZ_BINDING = 72
CAPTURE_CULL_WRITE_SCOPE = 75
MESH_INPUT_USER_DATA, MESH_INPUT_TITLE_DESCRIPTOR = 78, 79
INDIRECT_MESH_STATISTICS, INDIRECT_MESH_RASTER_STATISTICS = 76, 77
CAPTURE_GEOMETRY_READ, CAPTURE_GEOMETRY_COVERAGE, CAPTURE_SELECTED_COMPUTE_WRITE = 83, 84, 85
COMPUTE_PROBE, COMPUTE_SAMPLE = 86, 87
SIGNAL_PUBLICATION_PENDING, VALUE_PUBLICATION_PENDING = 48, 88
DEFERRED_VALUE_WRITE = 89
DEFERRED_REASONS = {
    1: "xmem-or-protected", 2: "resource-overlap", 3: "arena-overlap",
    4: "page-type", 5: "page-open", 6: "same-list-overlap", 7: "unsupported-list",
}
LIST_BUDGET = 1 << 27
MAX_RECORD_COST = 1 << 26
COUNTED, SECOND_FLAG = 0x100, 0x200
MASK32 = (1 << 32) - 1
UNKNOWN_END = (1 << 64) - 1


def entries(data):
    if len(data) < HEADER.size:
        raise ValueError("truncated ring header")
    tail, capacity, version, _pid = HEADER.unpack_from(data)
    if version not in (2, 3) or not capacity or tail < 0:
        raise ValueError("unsupported or invalid diagnostic ring")
    if capacity > (len(data) - HEADER.size) // ENTRY.size:
        raise ValueError("truncated ring")
    for seq in range(max(1, tail - capacity + 1), tail + 1):
        offset = HEADER.size + ((seq - 1) % capacity) * ENTRY.size
        row = ENTRY.unpack_from(data, offset)
        if row[0] == seq:
            yield seq, row[3], row[4:]


def describe_publication_waits(rows, limit):
    # DeferredValueWrite (89) args: reason, queue, address, publication
    # fence, publication value, is64Bit, 1. Join pending samples (88 and
    # 48) by (publication fence, publication value). Every deferred write
    # of one batch shares the publication point, and the pending samples
    # carry no wait address, so a key with several reasons is reported as
    # an explicit mix instead of attributing the wait to the last write.
    reasons = {}
    for seq, kind, fields in rows:
        if kind == DEFERRED_VALUE_WRITE:
            reason, _queue, _address, publication, pub_target, _is64, _flag = fields
            name = DEFERRED_REASONS.get(reason, f"reason-{reason}")
            reasons.setdefault((publication, pub_target), Counter())[name] += 1

    def producer_label(key):
        counts = reasons.get(key)
        if not counts:
            return ""
        if len(counts) == 1:
            return next(iter(counts))
        return "mixed(" + ",".join(
            f"{name}={count}"
            for name, count in sorted(counts.items(), key=lambda item: (-item[1], item[0]))
        ) + ")"

    samples = []
    stages = Counter()
    producers = Counter()
    for seq, kind, fields in rows:
        if kind not in (SIGNAL_PUBLICATION_PENDING, VALUE_PUBLICATION_PENDING):
            continue
        queue, publication, pub_target, pub_completed, native, gpu_target, gpu_completed = fields
        if pub_completed == UNKNOWN_END or (native and gpu_completed == UNKNOWN_END):
            stage = "device-removed"
        elif pub_completed >= pub_target:
            stage = "publication-advanced"
        elif not native or not gpu_target:
            stage = "native-progress-unavailable"
        elif gpu_completed < gpu_target:
            stage = "gpu-incomplete"
        else:
            stage = "cpu-publication-incomplete"
        stages[stage] += 1
        label = producer_label((publication, pub_target))
        if label:
            producers[label] += 1
        op = "value wait" if kind == VALUE_PUBLICATION_PENDING else "title signal"
        samples.append((seq, op, stage, queue, publication, pub_target, pub_completed,
                        native, gpu_target, gpu_completed))
    if not samples:
        return
    print("Publication blocker samples:", ", ".join(f"{stage}={count}" for stage, count in sorted(stages.items())))
    if producers:
        print("Publication producers:", ", ".join(
            f"{label}={count}"
            for label, count in sorted(producers.items(), key=lambda item: (-item[1], item[0]))))
    for seq, op, stage, queue, publication, pub_target, pub_completed, native, gpu_target, gpu_completed in samples[-limit:]:
        reason = producer_label((publication, pub_target))
        reason_suffix = f" producer={reason}" if reason else ""
        print(f"publication {seq}: {op} queue=0x{queue:x} stage={stage}{reason_suffix} "
              f"native=0x{native:x} completed={gpu_completed}/{gpu_target} "
              f"cpu=0x{publication:x} completed={pub_completed}/{pub_target}")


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


def analyze(rows, resource=None, legacy_mesh_events=True, count_ambiguous_64_65=False):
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
        elif kind in (MESH_PROBE, MESH_SAMPLE) and count_ambiguous_64_65 and not legacy_mesh_events:
            # v2 ring without a trusted writer schema: kinds 64/65 may be
            # legacy Mesh events or modern UmaUpload events. Never guess.
            stats["ambiguous_v2_kind64_65_events"] += 1
        elif kind == INDIRECT_MESH_PROBE or (kind == MESH_PROBE and legacy_mesh_events):
            mesh_probes[list_key] = list_writers.get(a[:3])
        elif kind == INDIRECT_MESH_SAMPLE or (kind == MESH_SAMPLE and legacy_mesh_events):
            # A later recording may have reused the native list. Older captures
            # can contain a retirement note without a probe for this generation.
            if kind == INDIRECT_MESH_SAMPLE and list_key not in mesh_probes:
                stats["gpu_mesh_samples_without_matching_probe"] += 1
                continue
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


def recording_key(value):
    try:
        native, generation = value.split("/")
        return int(native, 0), int(generation, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("expected NATIVE_ADDRESS/GENERATION") from exc


def describe_frame(rows, token, recording, limit):
    submissions = [(seq, a) for seq, kind, a in rows
                   if kind == CAPTURE_LIST_SUBMIT and a[1] == token
                   and (recording is None or a[2:4] == recording)]
    recordings = {a[2:4] for _, a in submissions}
    print(f"title frame token {token}: {len(submissions)} submitted list entries, "
          f"{len(recordings)} native recordings")
    for seq, a in submissions[-limit:]:
        queue, _, native, generation, fence, value, title_index = a
        print(f"submit {seq}: queue=0x{queue:x} list=0x{native:x}/{generation} "
              f"retire=0x{fence:x}/{value} title-index={title_index}")
    # Older completion diagnostics can repeat the per-record entry at submit.
    # The first sequence represents the operation actually being recorded.
    operations = {}
    pixels = {}
    for seq, kind, a in rows:
        if a[:2] not in recordings:
            continue
        if kind == NATIVE_LIST_OPERATION:
            operations.setdefault(a[:3], (seq, a))
        elif kind == CAPTURE_PIXEL_BINDING:
            pixels[a[:3]] = a[3:]
    print(f"retained recording operations: {len(operations)}")
    for seq, a in list(operations.values())[-limit:]:
        native, generation, index, sha, xy, z_kind_flags, detail = a
        x, y, z = xy & MASK32, xy >> 32, z_kind_flags & MASK32
        kind, flags = (z_kind_flags >> 32) & 0xff, (z_kind_flags >> 40) & 0xff
        print(f"op {seq}: list=0x{native:x}/{generation} index={index} kind={kind} "
              f"hash-prefix=0x{sha:016x} work=({x},{y},{z}) flags=0x{flags:x} detail=0x{detail:x}")
        pixel_binding = pixels.get(a[:3])
        if pixel_binding:
            ps, pso, rt0, dsv = pixel_binding
            print(f"  ps-prefix=0x{ps:016x} pso=0x{pso:x} rt0=0x{rt0:x} dsv=0x{dsv:x}")
    return recordings


def describe_compute_samples(rows, token, recordings, resource, limit):
    probes = []
    latest_probe = {}
    samples = {}
    for seq, kind, args in rows:
        if kind not in (COMPUTE_PROBE, COMPUTE_SAMPLE):
            continue
        key = args[:2]
        if recordings is not None and key not in recordings:
            continue
        if kind == COMPUTE_PROBE:
            latest_probe[key] = seq
            if resource is None or resource == args[2]:
                probes.append((seq, args))
        elif key in latest_probe and (token is None or args[2] == token):
            samples[latest_probe[key]] = args
    for seq, (native, generation, source, offset, title_va, op, shader) in probes[-limit:]:
        print(f"compute probe {seq}: list=0x{native:x}/{generation} op={op} "
              f"shader-prefix=0x{shader:016x} source=0x{source:x}+0x{offset:x} title-va=0x{title_va:x}")
        sample = samples.get(seq)
        if sample is None:
            print("  retirement sample unavailable")
            continue
        axes = sample[4:7]
        source_xyz = tuple(axis & MASK32 for axis in axes)
        converted_xyz = tuple(axis >> 32 for axis in axes)
        print(f"  fence={sample[3]} source={source_xyz} converted={converted_xyz}")


def describe_frame_mesh_samples(rows, token, recordings, limit):
    probes = {}
    samples = []
    cull_writers = {}
    mesh_shaders = {}
    queue_positions = {}
    mesh_statistics = {}
    raster_statistics = {}
    for seq, kind, args in rows:
        if kind == CAPTURE_LIST_SUBMIT and args[1] == token:
            queue, _, native, generation, fence, value, _ = args
            queue_positions.setdefault((native, generation), []).append((queue, fence, value))
        elif kind == CAPTURE_CULL_WRITE_SCOPE:
            cull_writers.setdefault(args[2], []).append((seq, args))
        recording = args[:2]
        if recording not in recordings:
            continue
        if kind == NATIVE_LIST_OPERATION and (args[5] >> 32) & 0xff == 5:
            mesh_shaders.setdefault(args[:3], args[3])
        elif kind == INDIRECT_MESH_PROBE:
            probes[recording] = (seq, args)
        elif kind == INDIRECT_MESH_SAMPLE and args[2] == token:
            samples.append((seq, args, probes.get(recording)))
        elif kind == INDIRECT_MESH_STATISTICS and args[2] == token:
            mesh_statistics[args[:4]] = args[4:]
        elif kind == INDIRECT_MESH_RASTER_STATISTICS and args[2] == token:
            raster_statistics[args[:4]] = args[4:]

    matched_count = sum(probe is not None for _, _, probe in samples)
    print(f"retained GPU Mesh samples: {len(samples)} ({matched_count} with matching probes)")
    for seq, args, probe in samples[-limit:]:
        native, generation, _, fence, source_and_dest_x, y, z = args
        source_x, dest_x = source_and_dest_x & MASK32, source_and_dest_x >> 32
        print(f"mesh sample {seq}: list=0x{native:x}/{generation} fence={fence} "
              f"sourceX={source_x} converted=({dest_x},{y},{z})")
        statistics = mesh_statistics.get(args[:4])
        raster = raster_statistics.get(args[:4])
        if statistics is not None:
            ms, primitives, amplification = statistics
            print(f"  pipeline statistics: MSInvocations={ms} MSPrimitives={primitives} "
                  f"ASInvocations={amplification}")
        if raster is not None:
            clip, clipped, ps = raster
            print(f"  raster statistics: CInvocations={clip} CPrimitives={clipped} PSInvocations={ps}")
        if probe is not None:
            probe_seq, (_, _, resource, offset, title_va, op, statistics_requested) = probe
            mesh_sha = mesh_shaders.get((native, generation, op))
            print(f"  mesh probe {probe_seq}: resource=0x{resource:x} offset={offset} "
                  f"titleVA=0x{title_va:x} op={op}"
                  + (f" mesh-prefix=0x{mesh_sha:016x}" if mesh_sha is not None else ""))
            describe_mesh_cull_scopes(cull_writers.get(resource, []), probe, queue_positions, limit)
            if statistics_requested and (statistics is None or raster is None):
                print("  requested pipeline statistics incomplete or unavailable")
        else:
            print("  probe request for this recording was not retained")


def describe_mesh_cull_scopes(writers, probe, queue_positions, limit):
    probe_seq, request = probe
    offset = request[3]
    matching = []
    unknown = 0
    for writer_seq, writer in writers:
        if writer[:2] == request[:2]:
            order = "same list"
            if writer_seq >= probe_seq:
                continue
        else:
            # A recording can be replayed. Use only unambiguous retirement
            # order within a single queue and fence timeline. Cross-queue
            # overlap establishes a candidate without an ordering guarantee.
            earlier = queue_positions.get(writer[:2], [])
            later = queue_positions.get(request[:2], [])
            if len(earlier) != 1 or len(later) != 1:
                continue
            a, b = earlier[0], later[0]
            if a[0] != b[0]:
                order = "different queue, dependency unverified"
            elif a[1] and a[1] == b[1] and 0 < a[2] < b[2]:
                order = "earlier submission on the same queue"
            else:
                continue
        _, _, _, _, begin, end, _ = writer
        if end == UNKNOWN_END:
            unknown += 1
        # A mesh X is one DWORD even for an Xbox X-only signature.
        elif begin <= offset and offset + 4 <= end:
            matching.append((writer_seq, writer, order))
    if unknown:
        print(f"  unbounded candidate cull scopes on this resource: {unknown}")
    for writer_seq, (native, generation, _, sha, begin, end, op), order in matching[-limit:]:
        print(f"  possible cull writer {writer_seq}: list=0x{native:x}/{generation} "
              f"sha=0x{sha:016x} native-bytes=[{begin},{end}) op={op} ({order})")


def describe_frame_hiz_bindings(rows, recordings, limit):
    bindings = [(seq, args) for seq, kind, args in rows
                if kind == CAPTURE_HIZ_BINDING and args[:2] in recordings]
    if not bindings:
        return
    mirrored = sum(resource != 0 for _, (_, _, _, resource, _, _, _) in bindings)
    print(f"Hi-Z table bindings: {len(bindings)} ({mirrored} with a resolved resource)")
    for seq, (native, generation, sha, resource, indices, mips, layers) in bindings[-limit:]:
        heap_slot = indices & MASK32
        root_slot, relative = (indices >> 32) & 0xff, (indices >> 40) & 0xff
        role = "UAV" if (indices >> 48) & 1 else "SRV"
        binding = "lease" if (indices >> 49) & 1 else "direct"
        source = "published" if (indices >> 50) & 1 else "mirror"
        fmt, mip, mip_count, plane = ((mips >> shift) & 0xffff for shift in (0, 16, 32, 48))
        array, array_count, token = layers & 0xffff, (layers >> 16) & 0xffff, layers >> 32
        view = (f"{source}=0x{resource:x} fmt={fmt} mip={mip}+{mip_count} "
                f"array={array}+{array_count} plane={plane}") if resource else "resource=unknown"
        print(f"Hi-Z {seq}: list=0x{native:x}/{generation} sha=0x{sha:016x} "
              f"{role} root={root_slot}/{relative} heap={heap_slot} {binding} "
              f"{view} token=0x{token:08x}")


def mesh_input_bindings(rows, recordings):
    user_data, descriptors = {}, {}
    for _, kind, args in rows:
        if args[:2] not in recordings:
            continue
        if kind == MESH_INPUT_USER_DATA:
            user_data[args[:3]] = (args[3] & MASK32, args[3] >> 32,
                                   args[4] & MASK32, args[4] >> 32, *args[5:])
        elif kind == MESH_INPUT_TITLE_DESCRIPTOR:
            key = (*args[:2], args[2] & MASK32)
            descriptors.setdefault(key, {})[args[2] >> 32] = args[3:]
    return user_data, descriptors


def describe_frame_mesh_inputs(rows, recordings, limit):
    user_data, descriptors = mesh_input_bindings(rows, recordings)
    for key, data in list(user_data.items())[-limit:]:
        native, generation, op = key
        d8, d9, d13, d14, table, heap = data
        print(f"Mesh inputs: list=0x{native:x}/{generation} op={op} "
              f"CB0[8,9,13,14]=({d8:#010x},{d9:#010x},{d13:#010x},{d14:#010x}) "
              f"title-table1=0x{table:x} desktop-heap=0x{heap:x}")
        if d13 & (1 << 28):
            print(f"  compacted Mesh list: desktop heap slot={d13 & 1023} "
                  f"first element={(d13 >> 6) & 0x1ffff0} + GroupId.x")
        for slot, words in sorted(descriptors.get(key, {}).items()):
            raw = ' '.join(f'{word:016x}' for word in words)
            print(f"  title table1 slot={slot} token={raw} (title token, native view unverified)")


def correlate_geometry_bindings(rows, token, recordings):
    positions, frame_positions = defaultdict(set), defaultdict(set)
    shaders, writes, reads, coverage = {}, defaultdict(list), {}, {}
    for seq, kind, a in rows:
        if kind == NATIVE_LIST_IDENTITY:
            fence, value, native, _, generation, index, _ = a
            positions[(native, generation)].add((fence, value, index))
        elif kind == CAPTURE_LIST_SUBMIT:
            _, submit_token, native, generation, fence, value, index = a
            record = native, generation
            position = fence, value, index
            positions[record].add(position)
            if submit_token == token and record in recordings:
                frame_positions[record].add(position)
        elif kind == NATIVE_LIST_OPERATION:
            shaders[a[:3]] = a[3], (a[5] >> 32) & 0xff
        elif kind == CAPTURE_SELECTED_COMPUTE_WRITE:
            native, generation, resource, base_va, begin, end, op = a
            if resource and base_va and begin < end and end != UNKNOWN_END:
                writes[resource, base_va].append((seq, (native, generation, op), begin, end))
        elif kind == CAPTURE_GEOMETRY_READ and a[:2] in recordings:
            native, generation, binding, resource, begin, end, gpu_va = a
            if resource and gpu_va > begin and begin < end:
                reads[a] = seq, (native, generation, binding & MASK32)
        elif kind == CAPTURE_GEOMETRY_COVERAGE and a[:2] in recordings:
            coverage[a[:3]] = a[3:5]

    read_count = 0
    matches = []
    for args, (seq, read_key) in reads.items():
        if read_key not in coverage:
            continue
        read_count += 1
        submitted = frame_positions[read_key[:2]]
        if len(submitted) != 1:
            continue
        reader_fence, reader_value, reader_index = next(iter(submitted))
        if not reader_fence:
            continue
        _, _, binding, resource, begin, end, gpu_va = args
        candidates = []
        for write_seq, write_key, wb, we in writes[resource, gpu_va - begin]:
            # Old captures used a fixed shader filter for event 85. Resolve the
            # actual SHA and dispatch kind from the matching native recording.
            shader, op_kind = shaders.get(write_key, (0, 0))
            if wb >= end or begin >= we or not shader or op_kind not in (1, 2):
                continue
            prior = positions[write_key[:2]]
            if len(prior) != 1:
                continue
            writer_fence, writer_value, writer_index = next(iter(prior))
            if writer_fence != reader_fence:
                continue
            if ((writer_value, writer_index) == (reader_value, reader_index) and
                    write_key[:2] != read_key[:2]):
                continue
            writer_order = writer_value, writer_index, write_key[2]
            reader_order = reader_value, reader_index, read_key[2]
            if writer_order < reader_order:
                candidates.append((writer_order, write_seq, write_key, max(begin, wb), min(end, we), shader))
        if candidates:
            matches.append((seq, read_key, binding, resource, gpu_va, *max(candidates)))
    return coverage, read_count, sorted(matches)


def describe_frame_geometry_bindings(rows, token, recordings, limit):
    coverage, read_count, matches = correlate_geometry_bindings(rows, token, recordings)
    if not coverage:
        return
    runtime_unknown = sum(bool(flags & 2) for flags, _ in coverage.values())
    native_unknown = sum(bool(flags & 4) for flags, _ in coverage.values())
    truncated = sum(bool(flags & 8) for flags, _ in coverage.values())
    print(f"Geometry bindings: {len(coverage)} recorded draws, {read_count} native read bindings, "
          f"{len(matches)} overlapping preceding selected compute writes on the same fence")
    print(f"  Coverage gaps: runtime GPU addressing={runtime_unknown}, unresolved views={native_unknown}, "
          f"binding cap={truncated}")
    for match in matches[-limit:]:
        seq, (native, generation, op), binding, resource, gpu_va, order, write_seq, writer, begin, end, shader = match
        kind = binding >> 56
        root, slot = (binding >> 48) & 0xff, (binding >> 32) & 0xffff
        wn, wg, wo = writer
        print(f"  read {seq} list=0x{native:x}/{generation} op={op} "
              f"binding={kind}:{root}/{slot} resource=0x{resource:x} view-gpu-va=0x{gpu_va:x}")
        print(f"    overlap [{begin},{end}) with compute write {write_seq} "
              f"list=0x{wn:x}/{wg} op={wo} sha-prefix={shader.to_bytes(8, 'little').hex()} "
              f"fence-value={order[0]} title-index={order[1]}")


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
    # An old sample stamped under the reused list's next generation must not
    # count as a measured X for that recording.
    modern_rows = [
        (1, INDIRECT_MESH_PROBE, (1, 4, 0x55, 16, 0x19000, 5, 0)),
        (2, INDIRECT_MESH_SAMPLE, (1, 4, 8, 27, 7 | (7 << 32), 1, 1)),
        (3, INDIRECT_MESH_SAMPLE, (1, 5, 8, 28, 7 | (7 << 32), 1, 1)),
    ]
    modern, _, _ = analyze(modern_rows, legacy_mesh_events=False)
    assert modern["gpu_mesh_samples"] == modern["gpu_mesh_samples_without_matching_probe"] == 1
    # v2 unknown schema: bare 64/65 rows are ambiguous, never Mesh; the same
    # rows under an explicit legacy schema keep the historical interpretation.
    bare_rows = [
        (1, MESH_PROBE, (1, 2, 0x55, 16, 0x19000, 4, 0)),
        (2, MESH_SAMPLE, (1, 2, 13, 27, 7 | (7 << 32), 1, 1)),
    ]
    ambiguous, _, _ = analyze(bare_rows, legacy_mesh_events=False, count_ambiguous_64_65=True)
    assert ambiguous["gpu_mesh_samples"] == 0
    assert ambiguous["ambiguous_v2_kind64_65_events"] == 2
    legacy_rows, _, _ = analyze(bare_rows, legacy_mesh_events=True)
    assert legacy_rows["gpu_mesh_samples"] == 1
    assert legacy_rows["ambiguous_v2_kind64_65_events"] == 0
    modern_ambiguous, _, _ = analyze(modern_rows, legacy_mesh_events=False, count_ambiguous_64_65=True)
    assert modern_ambiguous["ambiguous_v2_kind64_65_events"] == 0
    mesh_rows = [
        (1, MESH_INPUT_USER_DATA, (1, 4, 5, (60 << 32) | 32, (9 << 32) | 0x10000480, 0xf0000, 2)),
        (2, MESH_INPUT_TITLE_DESCRIPTOR, (1, 4, (2 << 32) | 5, 0xa, 0xb, 0xc, 0xd)),
        (3, MESH_INPUT_TITLE_DESCRIPTOR, (1, 5, (2 << 32) | 5, 0, 0, 0, 0)),
    ]
    user_data, descriptors = mesh_input_bindings(mesh_rows, {(1, 4)})
    assert user_data == {(1, 4, 5): (32, 60, 0x10000480, 9, 0xf0000, 2)}
    assert descriptors == {(1, 4, 5): {2: (0xa, 0xb, 0xc, 0xd)}}
    fixture_shader = 0x1122334455667788
    geometry_rows = [
        (1, NATIVE_LIST_IDENTITY, (0xb1, 6, 1, 0, 4, 0, 3)),
        (2, NATIVE_LIST_OPERATION, (1, 4, 1, fixture_shader, 0, 1 << 32, 0)),
        (3, CAPTURE_SELECTED_COMPUTE_WRITE, (1, 4, 0x55, 0x18000, 8, 24, 1)),
        (4, NATIVE_LIST_IDENTITY, (0xb2, 7, 2, 0, 4, 0, 3)),
        (5, NATIVE_LIST_OPERATION, (2, 4, 1, fixture_shader, 0, 1 << 32, 0)),
        (6, CAPTURE_SELECTED_COMPUTE_WRITE, (2, 4, 0x55, 0x18000, 16, 32, 1)),
        (7, CAPTURE_LIST_SUBMIT, (0xa1, 15, 3, 4, 0xb1, 8, 1)),
        (8, CAPTURE_GEOMETRY_READ, (3, 4, 5, 0x55, 16, 32, 0x18010)),
        (9, CAPTURE_GEOMETRY_READ, (3, 4, 5 | (1 << 32), 0x55, 16, 32, 0x19010)),
        (10, CAPTURE_GEOMETRY_READ, (3, 4, 6, 0x55, 16, 32, 0x18010)),
        (11, CAPTURE_GEOMETRY_COVERAGE, (3, 4, 5, 2, 2, 0, 0)),
    ]
    coverage, read_count, overlaps = correlate_geometry_bindings(geometry_rows, 15, {(3, 4)})
    assert coverage == {(3, 4, 5): (2, 2)}
    assert read_count == 2 and len(overlaps) == 1
    assert overlaps[0][-5:] == (3, (1, 4, 1), 16, 24, fixture_shader)
    output = StringIO()
    with redirect_stdout(output):
        describe_frame_geometry_bindings(geometry_rows, 15, {(3, 4)}, 1)
    assert "compute write 3 list=0x1/4 op=1 sha-prefix=8877665544332211" in output.getvalue()
    compute_rows = [
        (1, COMPUTE_PROBE, (1, 4, 0x55, 0x20, 0x19000, 5, 0x5a941e65cb1dcec7)),
        (2, COMPUTE_SAMPLE, (1, 5, 8, 28, 33 | (5 << 32), 9 | (3 << 32), 3 | (2 << 32))),
        (3, COMPUTE_SAMPLE, (1, 4, 8, 29, 33 | (5 << 32), 9 | (3 << 32), 3 | (2 << 32))),
        (4, COMPUTE_PROBE, (1, 6, 0x55, 0x40, 0x19020, 7, 0x5a941e65cb1dcec7)),
    ]
    output = StringIO()
    with redirect_stdout(output):
        describe_compute_samples(compute_rows, None, None, 0x55, 2)
    assert "fence=29 source=(33, 9, 3) converted=(5, 3, 2)" in output.getvalue()
    assert "fence=28" not in output.getvalue()
    assert "retirement sample unavailable" in output.getvalue()
    publication_output = StringIO()
    with redirect_stdout(publication_output):
        describe_publication_waits([
            (1, VALUE_PUBLICATION_PENDING, (0xa, 0xb, 7, 6, 0xc, 12, 11)),
            (2, VALUE_PUBLICATION_PENDING, (0xa, 0xb, 7, 6, 0xc, 12, 12)),
            (3, SIGNAL_PUBLICATION_PENDING, (0xa, 0xb, 7, 7, 0xc, 12, 12)),
            (4, SIGNAL_PUBLICATION_PENDING, (0xa, 0xb, 7, 6, 0, 0, 0)),
            (5, VALUE_PUBLICATION_PENDING, (0xa, 0xb, 7, 6, 0xc, 12, UNKNOWN_END)),
        ], 2)
    report = publication_output.getvalue()
    assert "cpu-publication-incomplete=1" in report and "gpu-incomplete=1" in report
    assert "publication-advanced=1" in report and "native-progress-unavailable=1" in report
    assert "device-removed=1" in report and "publication 5: value wait" in report
    assert "publication 2:" not in report
    producer_output = StringIO()
    with redirect_stdout(producer_output):
        describe_publication_waits([
            (1, DEFERRED_VALUE_WRITE, (1, 0xa, 0x1000, 0xb, 7, 1, 1)),
            (2, DEFERRED_VALUE_WRITE, (1, 0xa, 0x1008, 0xb, 7, 1, 1)),
            (3, DEFERRED_VALUE_WRITE, (4, 0xa, 0x1010, 0xb, 7, 1, 1)),
            (4, VALUE_PUBLICATION_PENDING, (0xa, 0xb, 7, 6, 0xc, 12, 11)),
            (5, SIGNAL_PUBLICATION_PENDING, (0xa, 0xb, 7, 6, 0xc, 12, 11)),
            (6, DEFERRED_VALUE_WRITE, (2, 0xa, 0x1000, 0xd, 9, 1, 1)),
            (7, VALUE_PUBLICATION_PENDING, (0xa, 0xd, 9, 6, 0xc, 12, 11)),
        ], 20)
    report = producer_output.getvalue()
    assert "producer=mixed(xmem-or-protected=2,page-type=1)" in report
    assert "producer=resource-overlap" in report
    assert "mixed(xmem-or-protected=2,page-type=1)=2" in report
    assert "resource-overlap=1" in report
    signal_line = next(line for line in report.splitlines() if line.startswith("publication 5:"))
    assert "title signal" in signal_line
    assert "producer=mixed(xmem-or-protected=2,page-type=1)" in signal_line
    print("PASS: ring decoding, writer association, merge exclusions, pending work, Mesh bindings and publication phases")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ring", nargs="?", type=Path)
    parser.add_argument("--resource", type=lambda s: int(s, 0))
    parser.add_argument("--frame-token", type=lambda s: int(s, 0),
                        help="show submitted recordings and indirect inputs for a title frame token")
    parser.add_argument("--recording", type=recording_key,
                        help="restrict frame output to NATIVE_ADDRESS/GENERATION")
    parser.add_argument("--limit", type=int, default=20)
    parser.add_argument("--v2-schema", choices=("unknown", "legacy-mesh", "modern-uma"),
                        default="unknown",
                        help="meaning of v2 kinds 64/65 when the writer build is not "
                             "trusted; unknown never interprets them as Mesh")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    if args.ring is None or args.limit < 1:
        parser.error("a ring path and positive --limit are required")
    if args.recording is not None and args.frame_token is None:
        parser.error("--recording requires --frame-token")
    data = args.ring.read_bytes()
    rows = list(entries(data))
    _, _, version, _ = HEADER.unpack_from(data)
    # Kinds 66/67 (UMA copyback markers) and 69/70 (modern Mesh) only exist in
    # the modern writer, so their presence settles the v2 meaning of 64/65 as
    # UMA. Without them (or a trusted --v2-schema) 64/65 stays ambiguous.
    modern_events = (66, 67, INDIRECT_MESH_PROBE, INDIRECT_MESH_SAMPLE, COMPUTE_PROBE, COMPUTE_SAMPLE)
    has_modern = any(kind in modern_events for _, kind, _ in rows)
    if args.v2_schema == "legacy-mesh":
        legacy_mesh_events = version == 2
        count_ambiguous = False
    elif args.v2_schema == "modern-uma":
        legacy_mesh_events = False
        count_ambiguous = False
    else:
        legacy_mesh_events = False
        count_ambiguous = version == 2 and not has_modern
    stats, consumers, pending = analyze(
        rows, args.resource, legacy_mesh_events, count_ambiguous)
    if count_ambiguous and stats["ambiguous_v2_kind64_65_events"]:
        print("warning: v2 kinds 64/65 counted as ambiguous (legacy Mesh vs modern "
              "UMA); pass --v2-schema with the trusted writer build to interpret")
    for key, value in sorted(stats.items()):
        print(f"{key}: {value}")
    describe_publication_waits(rows, args.limit)
    recordings = None
    if args.frame_token is not None:
        recordings = describe_frame(rows, args.frame_token, args.recording, args.limit)
        describe_frame_mesh_samples(rows, args.frame_token, recordings, args.limit)
        describe_frame_mesh_inputs(rows, recordings, args.limit)
        describe_frame_geometry_bindings(rows, args.frame_token, recordings, args.limit)
        describe_frame_hiz_bindings(rows, recordings, args.limit)
        consumers = [entry for entry in consumers if entry[1][:2] in recordings]
        pending = [entry for entry in pending if entry[1][:2] in recordings]
    describe_compute_samples(rows, args.frame_token, recordings, args.resource, args.limit)
    print("Producer matches use recording order. Aliases, pointer reuse, producers outside "
          "the retained window and cross-queue ordering may change attribution.")
    for seq, a, writer, unknown in consumers[-args.limit:]:
        role = "count" if a[5] & SECOND_FLAG else "args"
        print(f"input {seq}: {role} resource=0x{a[2]:x} offset={a[3]} list=0x{a[0]:x}/{a[1]} op={a[6]}")
        print("  previous matching writer:", describe_writer(writer))
        print("  previous same-list opaque writer:", describe_writer(unknown))
    for seq, a in pending[-args.limit:]:
        print(f"pending {seq}: list=0x{a[0]:x}/{a[1]} pso=0x{a[2]:x} hash-prefix=0x{a[3]:016x} work={a[4:7]}")


if __name__ == "__main__":
    main()
