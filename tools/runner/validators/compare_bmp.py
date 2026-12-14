"""Compare uncompressed 32-bit BMPs without third-party dependencies."""
from __future__ import annotations

import json
import struct
import sys
from pathlib import Path
from typing import Any


def load_bmp(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    if len(data) < 54:
        raise ValueError(f"Truncated BMP header: {path}")
    offset = struct.unpack_from("<I", data, 10)[0]
    width, height, planes, bits, compression = struct.unpack_from("<iiHHI", data, 18)
    if data[:2] != b"BM" or width <= 0 or height == 0 or planes != 1 or bits != 32 or compression != 0:
        raise ValueError(f"Unsupported BMP format: {path}")
    pitch = width * 4
    rows = [data[offset + y * pitch : offset + (y + 1) * pitch] for y in range(abs(height))]
    if any(len(row) != pitch for row in rows):
        raise ValueError(f"Truncated BMP pixel payload: {path}")
    if height > 0:
        rows.reverse()
    return width, abs(height), b"".join(rows)


def compare_images(a: tuple[int, int, bytes], b: tuple[int, int, bytes]) -> dict[str, Any]:
    if a[:2] != b[:2]:
        raise ValueError(f"Image size mismatch: {a[:2]} vs {b[:2]}")
    w, h = a[:2]
    buf_a, buf_b = a[2], b[2]
    exact = over2 = over10 = peak = total = 0
    for i in range(0, len(buf_a), 4):
        d0 = abs(buf_a[i] - buf_b[i])
        d1 = abs(buf_a[i + 1] - buf_b[i + 1])
        d2 = abs(buf_a[i + 2] - buf_b[i + 2])
        m = d0 if d0 >= d1 and d0 >= d2 else (d1 if d1 >= d2 else d2)
        if m == 0:
            exact += 1
        if m > 2:
            over2 += 1
        if m > 10:
            over10 += 1
        if m > peak:
            peak = m
        total += d0 + d1 + d2
    total_pixels = w * h
    return {
        "width": w,
        "height": h,
        "exact_pixels": exact,
        "total_pixels": total_pixels,
        "different_pixels": total_pixels - exact,
        "pixels_gt2": over2,
        "pixels_gt10": over10,
        "max_channel_error": peak,
        "mean_abs_rgb_error": total / (total_pixels * 3),
    }


def compare_run_directory(root: Path) -> dict[str, Any]:
    results: dict[str, Any] = {}
    pc_path = root / "pc" / "frame.bmp"
    cold_path = root / "xbox-cold" / "frame.bmp"
    warm_path = root / "xbox-warm" / "frame.bmp"

    pc_img = load_bmp(pc_path) if pc_path.is_file() else None
    cold_img = load_bmp(cold_path) if cold_path.is_file() else None
    warm_img = load_bmp(warm_path) if warm_path.is_file() else None

    if pc_img is not None:
        if cold_img is not None:
            results["xbox-cold"] = compare_images(pc_img, cold_img)
        if warm_img is not None:
            results["xbox-warm"] = compare_images(pc_img, warm_img)
    if cold_img is not None and warm_img is not None:
        results["cold_vs_warm"] = compare_images(cold_img, warm_img)

    checkpoints: dict[str, Any] = {}
    ref_dir = root / "pc" if pc_img is not None else root / "xbox-cold"
    if ref_dir.is_dir():
        for ref in sorted(ref_dir.glob("frame-*.bmp")):
            ref_img = load_bmp(ref)
            cp: dict[str, Any] = {}
            targets = ("xbox-cold", "xbox-warm") if pc_img is not None else ("xbox-warm",)
            for name in targets:
                guest = root / name / ref.name
                cp[name] = compare_images(ref_img, load_bmp(guest)) if guest.is_file() else None
            checkpoints[ref.name] = cp
    if checkpoints:
        results["checkpoints"] = checkpoints
    return results


def main(argv: list[str] | None = None) -> int:
    args = sys.argv[1:] if argv is None else argv
    if len(args) != 1:
        print("Usage: compare_bmp.py <result-dir>", file=sys.stderr)
        return 2
    root = Path(args[0])
    results = compare_run_directory(root)
    if not results:
        print("No comparable frame.bmp pairs found", file=sys.stderr)
        return 1
    report = json.dumps(results, indent=2)
    (root / "image-comparison.json").write_text(report + "\n", encoding="utf-8")
    print(report)
    return 0


if __name__ == "__main__":
    sys.exit(main())
