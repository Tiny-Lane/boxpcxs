"""Replay a v1 BCPack cache index against the original, unmodified archives.

Only the index is used as a request manifest; old decoded bytes are never reused.
Requires an authorized local Gen9 GDKX installation and a built xcrdapi_test.exe.
"""
import argparse
import collections
import os
import pathlib
import struct
import subprocess
import tempfile

RECORD = struct.Struct("<IHH7Q5IBBHII")
MASK64 = (1 << 64) - 1


def crc32c(data):
    value = 0xFFFFFFFF
    for b in data:
        value ^= b
        for _ in range(8):
            value = (value >> 1) ^ (0x82F63B78 if value & 1 else 0)
    return value ^ 0xFFFFFFFF


def basename_hash(name):
    value = 0xCBF29CE484222325
    # Windows wchar_t is UTF-16.
    for (unit,) in struct.iter_unpack("<H", name.lower().encode("utf-16-le")):
        value = ((value ^ unit) * 0x100000001B3) & MASK64
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--old-index", type=pathlib.Path, required=True)
    parser.add_argument("--archive-root", type=pathlib.Path, required=True)
    parser.add_argument("--cache-dir", type=pathlib.Path, required=True)
    parser.add_argument("--exclude", type=pathlib.Path, action="append", default=[])
    parser.add_argument("--check-auto-advanced", action="store_true",
                        help="replay only BC6H/BC7 using the legacy automatic policy (SDK=2)")
    parser.add_argument("--check-native", action="store_true",
                        help="compare standalone decoder output with the verified cache")
    parser.add_argument("--check-native-queue", action="store_true",
                        help="compare cache-disabled native queue output with independent SDK decoding")
    parser.add_argument("--test-exe", type=pathlib.Path,
                        default=pathlib.Path(__file__).parent / "build/xcrdapi_test.exe")
    args = parser.parse_args()
    old = args.old_index.resolve()
    cache = args.cache_dir.resolve()
    exe = args.test_exe.resolve()
    if cache == old.parent or cache in old.parents or old.parent in cache.parents:
        raise SystemExit("Choose a separate new cache directory.")
    if not exe.is_file() or not os.environ.get("GameDKXboxLatest"):
        raise SystemExit("Build XCRDAPI and configure GameDKXboxLatest first.")
    data = old.read_bytes()
    if not data or len(data) % RECORD.size:
        raise SystemExit("Invalid v1 index length")
    requests = []
    for pos in range(0, len(data), RECORD.size):
        raw = data[pos:pos + RECORD.size]
        row = RECORD.unpack(raw)
        if row[:3] != (0x49434258, 1, 1) or crc32c(raw[:-4]) != row[-1]:
            raise SystemExit(f"Invalid v1 record at byte {pos}")
        _, _, _, _, _, name, offset, length, mtime, _, src, dst, mid, _, _, mode, flags, _, _, _ = row
        if (mode not in (1, 3, 4, 5, 6, 7) or flags not in (0, 1)
                or not src or not dst or dst > 64 * 1024 * 1024
                or dst % (8 if mode in (1, 4) else 16)
                or offset + src > length or (flags and not mid)):
            raise SystemExit(f"Invalid request at byte {pos}")
        if not args.check_auto_advanced or mode in (6, 7):
            requests.append(((name, length, mtime), mode, offset, src, dst, mid, flags))
    keys = {r[0] for r in requests}
    hashes = {k[0] for k in keys}
    matches = collections.defaultdict(list)
    excluded = {old.parent, cache, *(p.resolve() for p in args.exclude)}
    for root, dirs, files in os.walk(args.archive_root.resolve()):
        dirs[:] = [d for d in dirs if d != ".git" and
                   (pathlib.Path(root) / d).resolve() not in excluded]
        for name in files:
            h = basename_hash(name)
            if h not in hashes:
                continue
            path = pathlib.Path(root) / name
            st = path.stat()
            key = h, st.st_size, st.st_mtime_ns // 100 + 116444736000000000
            if key in keys:
                matches[key].append(path)
    bad = [k for k in keys if len(matches[k]) != 1]
    if bad:
        missing = sum(not matches[k] for k in bad)
        raise SystemExit(f"{missing} archives missing; {len(bad)-missing} ambiguous; nothing written.")
    if any("\t" in str(p) or "\n" in str(p) for v in matches.values() for p in v):
        raise SystemExit("Archive path contains an unsupported separator.")
    rows = sorted({(str(matches[key][0]), mode, offset, src, dst, mid, flags)
                   for key, mode, offset, src, dst, mid, flags in requests},
                  key=lambda r: (r[0], r[2], r[1]))
    print(f"Matched {len(keys)} archives; {len(rows)} unique requests.", flush=True)
    cache.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR"] = str(cache)
    # Size the v3 cache cap in MiB (round up to cover all replayed entries, minimum 4096 MiB).
    mib = 1024 * 1024
    required_bytes = sum(r[4] + 32 for r in rows)
    env["PC_COMPAT_XCRDAPI_BCPACK_CACHE_MAX_MB"] = str(max(4096, (required_bytes + mib - 1) // mib))
    replay_mode = "--recache-auto" if args.check_auto_advanced else "--recache"
    # Keep replay inputs outside the runtime tree and clean up on replay failure.
    with tempfile.TemporaryDirectory(prefix="xcrdapi-bcpack-") as temp_dir:
        manifest = pathlib.Path(temp_dir) / "requests.tsv"
        with manifest.open("w", encoding="utf-8", newline="\n") as out:
            for row in rows:
                out.write("\t".join(map(str, row)) + "\n")
        subprocess.run([str(exe), replay_mode, str(manifest)], env=env, check=True)
        subprocess.run([str(exe), "--verify-cache", str(manifest)], env=env, check=True)
        print(f"Rebuilt and verified {len(rows)} requests in {cache}", flush=True)
        if args.check_native:
            result = subprocess.run([str(exe), "--verify-native-cache", str(manifest)], env=env)
            if result.returncode:
                raise SystemExit("Native decoder parity failed; verified cache retained.")
        if args.check_native_queue:
            subprocess.run([str(exe), "--verify-native-queue", str(manifest)], env=env, check=True)


if __name__ == "__main__":
    main()
