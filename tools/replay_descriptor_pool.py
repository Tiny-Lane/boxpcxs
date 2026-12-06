"""Replay BoxPCXS dynamic descriptor pool allocation attempts and retirements."""

import argparse
from bisect import bisect_left, insort
from collections import Counter
import json
import mmap
from pathlib import Path
import struct


HEADER = struct.Struct("<8sQ8I16x")
RECORD = struct.Struct("<II")
COUNT_BITS = 29
COUNT_MASK = (1 << COUNT_BITS) - 1
BUCKET_SHIFT = 8
SMALL_LIMIT = 128
ALLOC_LOW, ALLOC_HIGH, FREE, FAIL_LOW, FAIL_HIGH, INVALID_FREE = range(6)


class Pool:
    def __init__(self, capacity, small_best_fit):
        self.capacity = capacity
        self.free_slots = capacity
        self.by_end = {}
        self.buckets = [{} for _ in range((capacity + 255) >> BUCKET_SHIFT)]
        self.leaf = 1 << (len(self.buckets) - 1).bit_length()
        self.max_run = [0] * (2 * self.leaf)
        self.small_by_size = {} if small_best_fit else None
        self.small_sizes = []
        self.insert(0, capacity)

    def set_max(self, bucket, size):
        node = self.leaf + bucket
        while self.max_run[node] != size:
            self.max_run[node] = size
            node >>= 1
            if not node:
                break
            size = max(self.max_run[node * 2], self.max_run[node * 2 + 1])

    def insert(self, start, size):
        bucket = start >> BUCKET_SHIFT
        self.buckets[bucket][start] = size
        self.by_end[start + size] = start
        if size > self.max_run[self.leaf + bucket]:
            self.set_max(bucket, size)
        if self.small_by_size is not None and size <= SMALL_LIMIT:
            starts = self.small_by_size.get(size)
            if starts is None:
                starts = self.small_by_size[size] = set()
                insort(self.small_sizes, size)
            starts.add(start)

    def remove(self, start):
        bucket = start >> BUCKET_SHIFT
        runs = self.buckets[bucket]
        size = runs.pop(start)
        del self.by_end[start + size]
        if size == self.max_run[self.leaf + bucket]:
            self.set_max(bucket, max(runs.values(), default=0))
        if self.small_by_size is not None and size <= SMALL_LIMIT:
            starts = self.small_by_size[size]
            starts.remove(start)
            if not starts:
                del self.small_by_size[size]
                self.small_sizes.pop(bisect_left(self.small_sizes, size))
        return size

    def first_bucket(self, size, minimum=0):
        if minimum >= len(self.buckets):
            return None
        node = self.leaf + minimum
        if self.max_run[node] >= size:
            return minimum
        # Find the next subtree to the right containing an eligible free run.
        while node > 1:
            if not node & 1 and self.max_run[node | 1] >= size:
                node |= 1
                while node < self.leaf:
                    node *= 2
                    if self.max_run[node] < size:
                        node += 1
                return node - self.leaf
            node >>= 1
        return None

    def largest_address_run(self, size):
        node = 1
        while node < self.leaf:
            node *= 2
            if self.max_run[node + 1] >= size:
                node += 1
        return max(start for start, length in self.buckets[node - self.leaf].items()
                   if length >= size)

    def lowest_address_run(self, size):
        bucket = self.first_bucket(size)
        first = min(start for start, length in self.buckets[bucket].items() if length >= size)
        if size <= SMALL_LIMIT:
            return first
        # Match the runtime's exact, same-width or wide-remainder preference.
        fits = [None, None, None]
        for probe in range(32):
            for start, length in self.buckets[bucket].items():
                remaining = length - size
                if remaining == 0:
                    priority = 0
                elif remaining >= size:
                    priority = 1
                elif remaining >= SMALL_LIMIT + 1:
                    priority = 2
                else:
                    continue
                if fits[priority] is None or start < fits[priority]:
                    fits[priority] = start
            if fits[0] is not None or probe == 31:
                break
            bucket = self.first_bucket(size, bucket + 1)
            if bucket is None:
                break
        return next((start for start in fits if start is not None), first)

    def choose_run(self, size, high):
        if not high:
            return self.lowest_address_run(size)
        # Filling existing small holes first avoids cutting a large interval
        # for a small high-end lease while an adequate small hole still exists.
        if self.small_by_size is not None and size <= SMALL_LIMIT:
            fit = bisect_left(self.small_sizes, size)
            if fit < len(self.small_sizes):
                return max(self.small_by_size[self.small_sizes[fit]])
        return self.largest_address_run(size)

    def allocate(self, size, high):
        if not size or self.max_run[1] < size:
            return None
        start = self.choose_run(size, high)
        remaining = self.remove(start) - size
        allocated = start + remaining if high else start
        if remaining:
            self.insert(start if high else start + size, remaining)
        self.free_slots -= size
        return allocated

    def release(self, start, size):
        self.free_slots += size
        left = self.by_end.get(start)
        if left is not None:
            size += self.remove(left)
            start = left
        right = start + size
        if right < self.capacity and right in self.buckets[right >> BUCKET_SHIFT]:
            size += self.remove(right)
        self.insert(start, size)


def read_header(trace):
    if len(trace) < HEADER.size:
        raise ValueError("truncated pool trace header")
    magic, heap_id, version, header_size, record_size, base, capacity, limit, count, flags = HEADER.unpack_from(trace)
    if (magic, version, header_size, record_size) != (b"BPCXPOOL", 1, HEADER.size, RECORD.size):
        raise ValueError("unsupported pool trace format")
    if not capacity or flags & ~3 or count > limit or header_size + count * record_size > len(trace):
        raise ValueError("inconsistent pool trace bounds or flags")
    return {
        "heap_id": heap_id, "base": base, "capacity": capacity, "records": count,
        "saturated": bool(flags & 1) or count == limit, "closed": bool(flags & 2),
    }


def replay(trace, header, alternate):
    pool = Pool(header["capacity"], small_best_fit=alternate)
    live = {}
    failures = Counter()
    recovered = Counter()
    allocations = releases = invalid_releases = relocated = peak_used = 0
    first_regression = None
    base = header["base"]
    end = HEADER.size + header["records"] * RECORD.size
    with memoryview(trace)[HEADER.size:end] as records:
        for number, (packed, slot) in enumerate(RECORD.iter_unpack(records), 1):
            operation, size = packed >> COUNT_BITS, packed & COUNT_MASK
            if operation in (FREE, INVALID_FREE):
                allocation = live.get(slot)
                matches = allocation is not None and allocation[1] == size
                if matches != (operation == FREE):
                    raise ValueError(f"record {number}: inconsistent free of slot {slot} size {size}")
                if matches:
                    pool.release(*live.pop(slot))
                    releases += 1
                else:
                    invalid_releases += 1
                continue
            if operation not in (ALLOC_LOW, ALLOC_HIGH, FAIL_LOW, FAIL_HIGH):
                raise ValueError(f"record {number}: unknown operation {operation}")
            was_successful = operation in (ALLOC_LOW, ALLOC_HIGH)
            free_before = pool.free_slots
            chosen = pool.allocate(size, operation in (ALLOC_HIGH, FAIL_HIGH))
            if was_successful:
                if chosen is None and alternate:
                    first_regression = {"record": number, "size": size, "free_slots": free_before,
                                        "largest_free_run": pool.max_run[1], "original_slot": slot}
                    break
                if chosen is None or (not alternate and base + chosen != slot) or slot in live:
                    raise ValueError(f"record {number}: returned slot {slot}, replay position {chosen}")
                live[slot] = chosen, size
                relocated += base + chosen != slot
                allocations += 1
                peak_used = max(peak_used, pool.capacity - pool.free_slots)
            elif chosen is None:
                cause = "invalid_request" if not size or size > pool.capacity else (
                    "insufficient_slots" if size > free_before else "fragmentation"
                )
                failures[cause] += 1
            elif alternate:
                # The real attempt failed, so there is no observed lifetime.
                # Count the opportunity and immediately restore the free space.
                pool.release(chosen, size)
                recovered[size] += 1
            else:
                raise ValueError(f"record {number}: recorded failure was replayable at slot {base + chosen}")
    return {
        "policy": "small_best_fit" if alternate else "current",
        "allocations": allocations, "releases": releases, "invalid_releases": invalid_releases,
        "live": len(live), "peak_used": peak_used, "relocated": relocated,
        "failed_attempts": failures, "could_fit_recorded_failures_by_size": recovered,
        "first_regression": first_regression,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--baseline-only", action="store_true")
    args = parser.parse_args()
    try:
        with args.trace.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as trace:
            header = read_header(trace)
            current = replay(trace, header, alternate=False)
            result = {"trace": header, "current": current}
            if not args.baseline_only:
                result["candidate"] = replay(trace, header, alternate=True)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
