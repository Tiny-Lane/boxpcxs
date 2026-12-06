"""Read the verified title build's two camera candidates during an isolated playtest."""

import argparse
import ctypes
from ctypes import wintypes
from datetime import datetime, timezone
import json
import math
from pathlib import Path
import re
from struct import unpack_from
import time


def sample(run: Path, duration: float) -> None:
    process_log = run / "process_memory_timeline.jsonl"
    pid = json.loads(process_log.read_text(encoding="utf-8").splitlines()[0])["pid"]
    launcher_log = (run / "launcher_stdout.txt").read_text(encoding="utf-8", errors="replace")
    base_match = re.search(r"^HOST_TITLE_ENTRY base=(?:0x)?([0-9a-f]+)\b", launcher_log, re.I | re.M)
    if not base_match:
        raise ValueError("Missing mapped title address")
    base = int(base_match[1], 16)

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                         ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
    kernel.ReadProcessMemory.restype = wintypes.BOOL
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel.OpenProcess(0x0010, False, pid)  # PROCESS_VM_READ
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())

    def read(rva: int, size: int) -> bytes:
        buffer = ctypes.create_string_buffer(size)
        got = ctypes.c_size_t()
        if not kernel.ReadProcessMemory(handle, base + rva, buffer, size, ctypes.byref(got)) or got.value != size:
            raise ctypes.WinError(ctypes.get_last_error())
        return buffer.raw

    try:
        header = read(0, 4096)
        pe = unpack_from("<I", header, 0x3C)[0]
        if (header[:2] != b"MZ" or header[pe:pe+4] != b"PE\0\0" or
                unpack_from("<I", header, pe + 8)[0] != 0x6AF783D4 or
                unpack_from("<I", header, pe + 24 + 56)[0] != 0x0B06D000):
            raise ValueError("Camera offsets require the verified Scarlett title build")

        end = time.monotonic() + duration
        with (run / "opening-cameras.jsonl").open("x", encoding="utf-8", buffering=1) as out:
            while time.monotonic() < end and not (run / "playtest_report.json").exists():
                try:
                    selectors = read(0xA210D10, 8)
                    records = read(0xA94BBB0, 16 * 0x730)
                    if read(0xA210D10, 8) != selectors:
                        time.sleep(0.25)
                        continue
                except OSError:
                    break  # The guarded title may have just exited.
                views = []
                # The local title thread selects one via TLS. Preserve both
                # candidates so this external read never guesses thread state.
                for index in sorted(set(unpack_from("<2i", selectors))):
                    if not 0 <= index < 16:
                        continue
                    matrix = unpack_from("<16f", records, index * 0x730 + 0xC0)
                    perspective = unpack_from("<4f", records, index * 0x730 + 0x6D0)
                    if all(math.isfinite(value) for value in matrix + perspective):
                        views.append(dict(index=index, matrix=matrix, perspective=perspective))
                out.write(json.dumps(dict(utc=datetime.now(timezone.utc).isoformat(), views=views)) + "\n")
                time.sleep(0.25)
    finally:
        kernel.CloseHandle(handle)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--duration", type=float, default=120.0)
    args = parser.parse_args()
    sample(args.run, args.duration)
