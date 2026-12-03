# Rendering follow-up — 2026-12-03

Runtime: `bd8cf12` (`audit/b3-integration`). Scope: runtime PSO demand/prewarm and BVH backing correctness; shader translator and shader pack unchanged. Ambient override remains disabled.

## Fixes and regression coverage

- Actual graphics bind requests priority prewarm regardless of root bind ordering. Direct and indirect recording resolve the actual demanded overlay with an independent bounded deadline; timeout/failure is reported instead of silently dropping a draw on `E_PENDING`. Existing exact-key warm replay remains intact. Added delayed publication and stalled timeout regression.
- BVH traversal user-data is controlled by explicit traversal policy, not a device-wide CPU-observed completion bit. GPU traversal can use existing address-level lookup and fault feedback while builders execute in GPU order.
- BVH output residency pin is independent of initial snapshot publication. Physical-page remapping invalidates the prior pin/completion association. Required fresh BVH upload rejects partial initial reads, recovered upload is verified by GPU readback. Existing active-page GPU-write preservation and remap tests retained.
- Two complete D3D12 build/test passes: 14 test executables each. Explicit live XMem placement path is optional in default test invocation. Deployed isolated integration bin, not main.

## Actual title acceptance

Evidence directory: `vicebox/runner/build/verify_bd8cf12_render_bvh` (aggregate project). Existing shader pack, XSS, FSR off, automatic input, separate backup of the previously generated new-format save. Main/default save untouched.

- Launcher reports `Timed out (no-debugger), elapsed 150015ms, exit 0`; runner returns 1 and reports `runner_error`, `crashed=False`. Exit normalization discrepancy retained in evidence; not a full-run PASS. Evidence complete, pack match true. No crash report generated.
- 3D frames 45, scene3d presented 44; first 3D 77.9s, extended flow 126.4s. Graphics prewarm 15302/15302, failed/stale/outstanding 0; compute 2729/2729, failed/outstanding 0. gfxNoOv=0, gfxSkip=0, indSkip=0, csSkipped=0, slotMemorySkip=0; recording/close/readback failures 0. Prior manual run had gfxNoOv=279 and indSkip=251. Different input paths mean no controlled performance A/B.
- Frame mean 1503.44ms (~0.665 FPS), median 1309.65ms, p95 4334.09ms; compute 701.64us/dispatch. Private commit 19244.266 MiB, arena mirror committed 801701888 bytes. Performance remains inadequate.
- BVH ready telemetry 1, faultsDrained=23983, faultPages=11832, pendingFaults=4779, arenaReadFail=0, submitRefreshFail=0. The pending backlog and page-content/consumer validation remain open; completion alone is not a correctness oracle.
- Inspected actual screenshots: shot3d_0006 dark/subtitles; 0012 blurred dark scene; 0024 dark incomplete geometry with white openings; 0028 mostly white/subtitles. Visual acceptance remains FAILED. Five unique shader misses still present and deliberately out of scope. Next runtime investigation: BVH node/leaf bytes, address/offset identity, builder-to-traversal ordering, fault backlog service and GPU hit readback against known geometry. Do not force ambient lighting or claim full rendering fix from zero skips.
