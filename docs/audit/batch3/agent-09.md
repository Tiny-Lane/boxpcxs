# Batch 3 integration audit — 2026-12-03

## Git and isolation

- Runtime baseline main b169223; integration worktree C:/Users/QwQ/.devspace/worktrees/boxpcxs-c5e7d449, branch audit/b3-integration.
- Runner baseline 6940b31; separate repository integration worktree C:/Users/QwQ/.devspace/worktrees/boxpcxs-runner-d776a44a, branch audit/b3-integration, HEAD 208117d.
- All eight agent tips verified ancestors of their integration HEADs before deleting their clean original worktrees. Agent branch refs retained; main checkouts unchanged.
- Runtime merge tips: 6797964, 33a3551, 700561f, 7901aa3, f87bb41, 0b487a9, 6a01096; runner 5827aca. Runtime merge 79d6a8e; conflict in test_recording_cpu.cpp resolved by preserving both root and sync tests.
- Runtime production/test HEAD c96e759 before this documentation commit.

## Actual integration work

- e2970a4: incorporated Agent06 exact cumulative/current/peak InPlace bytes and Agent07 CPU arena reserved/committed gauges into production telemetry; registered standalone GameSave fault/interruption and UMA WriteWatch CPU tests in the normal module builds. Updated stale workload case 10: title root slot 32 is legal under S-18; added slot 128 rejection. Did not relax GPU output checks.
- 208117d (Runner): exposed exact gauges in structured and console reports and stage summaries; test verifies new fields and absence in old logs. Import bytes, CPU mirror VA/commit and process/DXGI measures are separate.
- 1e4ae86: GameUI payloads use shared native XAsync operation provider, typed identity, generation and Cleanup, including non-consuming typed size query. Removed duplicated UI payload provider/native COM adapter; status-only mocks retain native completion without requiring result allocation. Existing headless policies, Package/Accessibility and mock-disabled forwarding preserved.
- c96e759: independent dumpbin /disasm of GDKX 261000 xbox/lib/x64/xgameruntime.lib shows XUserGetLocalId=0x48, FindUserByLocalId=0x50, GetId=0x58, FindUserById=0x60 on IUsers. Corrected swapped Get slots and implemented typed Find returning the fake user handle for matching ID (not a numeric ID cast as handle); unknown IDs return failure and null. Smoke tests now use correct slots. Exact native error code for unknown user remains a semantic comparison item.

## Tests actually run on integration worktrees

| Test | Result |
|---|---|
| Runtime D3D12 full Ninja build | PASS 117/117 initial build, then incremental rebuild |
| D3D12 default 14 test executables | PASS after root-slot test reconciliation and building XMem; includes recording CPU, WriteWatch, arena reclaim/remap, descriptor first-touch, Ambient view identity, external native list lifetime, cross-queue future fence, actual 0x428 UAV capability |
| Placement policy with explicit xmem.dll path | PASS (default run without argument skipped live metadata; explicit rerun passed) |
| XMem tests | ALL XMEM TESTS PASSED, including 64KiB/2MiB and mapping generation/alias lifecycle |
| CPU ISA | PASS once during XMem build; historical intermittent fault not proven eliminated |
| XGR DLL and five test executables | PASS after both shared-provider integration and XUser slot correction: SDK ABI, GameUI, GameSave, GameSave storage faults/interruption, smoke |
| D3D12 SDK and memory SDK 261000 independent probes | PASS |
| Runner precompile 11 and tests 26 | PASS (37 total; initial 36 passed before new gauge test) |
| CBV first-touch, 16KiB boundary, mutation (default) | PASS |
| CBV wrap diagnostic | Historical FAIL at integration baseline; PASS at b88459e for root and descriptor-table bindings (see follow-up) |
| Other unchanged module suites, demo matrix, title game and performance A/B | NOT RUN in this integration pass |

## Release blockers and remaining work

### V-02 [P0 correctness, GPU reproduction]
Run d3d12_xs/build_ninja/d3d12_xs_binding_uma_coherency_test.exe --cbv-wrap-oracle. Actual exit 1. All 20 old-recording samples printed mismatched first/last DWORD values; example expected first 0x12340000 and last 0x98760000, actual 0x000001ff and 0x00000000. Source: srv_backing_upload.cpp StageConstantBufferView uses 8 x 4MiB physical slabs with modulo wrap; TLS/L2 safe window controls memo lookup, not GPU/recording ownership. Descriptor leases retain descriptor slots without pinning the staged CBV range; an unsubmitted native recording can read overwritten data. A stale GPUVA may also make ActiveShare identify different versions as equal.

Required production follow-up: make staged CBV snapshots carry a lifetime-bearing range/generation; propagate ownership through initial CBV creation, CbvRestageFn, pre-restaged slots, direct/mirrored/translated descriptors, dynamic table leases, and recording/submission retirement. Old GPU range reuse must await both CPU writers and all recording/queue owners. Audit descriptor copy/invalidation, memo weak identity, allocation failure, Clear/Reset, replay, pressure and real multi-queue retire. Preserve first-touch sharing where safe. Do not merely enlarge ring, force wait on unsubmitted lists, or suppress wrap test. Retest direct and descriptor-table wrap readback. This fix was not implemented in the integration pass.

### Other open gates

- S-05/V-01: nonzero valid queue parameters now admitted with conservative native ordering; full list phase/range cache visibility, summary, DriverHintX and FlushPipelineX still require work. S-12 fence SDK GPUVA versus title CPU completion cell remains open. S-03/04 fault-injection coverage incomplete. R-02 real exit classification and long title run pending.
- S-18/S-22: CPU staging and view identity unit regressions pass; actual high-root-slot graphics/compute/indirect and Ambient output correctness still require dedicated GPU/title oracle. M-03 five shadow shader misses still lack dynamic descriptor-address metadata contract. No shader pack was changed.
- R-01/V-03: default descriptor tests pass; pressure, actual fallback/residency, long title and output acceptance pending. M-01/M-02/M-04/M-05 actual workload/commit/lock improvements still require controlled measurement.
- S-14–17/19/20: software tests pass. Real title save/sign-in and migration acceptance not performed. Typed zero-payload tokens are bounded and may remain if callers never consume Result or reuse block; generic status-only paths retain prior SDK-style status query, not proof of identity after native cleanup.
- D-14 production + Runner connection complete; real title telemetry emission/collection still needs launch validation.
- R-03 offline isolation tests pass; actual launch/replay fingerprint validation remains.
- Do not mark real-game verification or release CLOSED. No deploy or main merge. Known data corruption gate must be addressed before recommending main merge.

git diff --check passed for runtime and runner changes.

## Follow-up — b88459e

V-02: the reproduced CBV overwrite is repaired. Replaced fixed modulo upload slabs and unsafe unaligned scratch reuse with immutable snapshot ownership. The pooled allocator has coalescing 256-byte free ranges, reclaim on last owner, weak content memoization and per-slab VRAM budget lifetime. Initial creation, token restaging, direct and dynamic descriptor leases and native view storage now retain snapshot backing. Callback invocation is protected against teardown; title-backed token rematerialization cannot reuse a stale upload address just because it is aligned. Clear can release the allocator state without destroying outstanding snapshots. The standalone bridge fallback uses a dedicated upload resource.

GPU verification on RTX 4070 Laptop: both root and direct/dynamic table modes of --cbv-wrap-oracle pass. Tests retain 544 x 64 KiB allocations concurrently and clear the resolver before submitting the earlier recording; both wrap modes are now part of the default suite. Complete build_all.ps1 -Jobs 8 (14 modules, no Deploy) passes, including XGR, FFX hardware/WARP, XMem and CPU ISA smoke. Explicit placement test with ../../xmem/build/xmem.dll also passes. No main change or deployment.

Remaining: the new CBV allocator serializes shared staging allocation/memo publication and uses a captured CPU buffer; title workload A/B is needed for performance and memory retention. Combined actual title descriptor mutation/replay/queue pressure remains a title acceptance gate. M-03 requires coordinated translator and PCSH dynamic descriptor-address metadata, S-05/V-01 still need non-UAV ordering and complete cache semantics, S-12 still needs a real GPU-visible fence contract distinct from the title CPU completion cell. The GDKX 261000 header was rechecked for flush/sync flags; no unsupported GPU address or barrier behavior was fabricated. The existing host path explicitly prohibits mixing enhanced and legacy barriers after device hangs, so an untested enhanced-barrier insertion was not made. Other open gates above remain open. No fresh game run or controlled performance A/B was performed at that checkpoint.

## Fresh-format saves and title startup follow-up — e82045f

- 1028371: pre-release project requires no old-format migration. Removed opt-in legacy import, migration marker and flat-container blob reads; kept XUID/SCID isolation and crash-atomic generation publication. New empty containers and interrupted first commits remain valid. Old unscoped files are ignored, not automatically deleted. All five XGameRuntime tests passed.
- Initial direct and hosted runs of 4ebed16 exited with 0x80000003 at title RVA 0x14A6390. Failure-only resource diagnostics reproduced 0x428 returning DXGI_ERROR_UNSUPPORTED for R16_TYPELESS 512x512x6, flags 0x80300006, samples=1. The sanitizer legitimately removed the native UAV flag from a depth resource, but the capability gate rejected the existing twin contract. e00f5ba repaired the single-plane case; the next title run advanced to a second assertion at RVA 0x131A2AD, with the same HRESULT for R32G8X24_TYPELESS 1280x720x1.
- e82045f extends the same shape-preserving depth/UAV twin capability contract to supported single-sampled packed depth/stencil families. No general flag stripping or MSAA downgrade restored. Added actual 0x428 creation/placement-description tests for all four native typeless depth families; all 14 D3D12 default tests passed. Full per-plane title output correctness remains a GPU/title acceptance gate.
- Fresh-save direct run verify_b3_e82045f_fresh_save, same XSS/FSR Off/preset: runner timeout after 90 seconds, no child crash, 27037 UI presents, 24566 compute dispatches, zero 3D presents and zero translated workload skips. The automation remained in ui_menu. This clears the two reproduced initialization resource creation failures for that run, not the full gameplay gate. No valid new 3D FPS or memory comparison. Explicit DllDirectory used because passive run.ps1 does not propagate RuntimeBin. Runtime staged only in integration worktree; main unchanged.
- Evidence: vicebox/runner/build/verify_b3_resource_fail_diag, verify_b3_e00f5ba_fresh_save, verify_b3_e82045f_fresh_save (resource failure logs, crash logs, telemetry and run evidence). No additional blind A/B runs.
