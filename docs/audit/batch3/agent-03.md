# Batch 3 — Agent 03：同步、队列、Fence 与图形 ABI

- Base: `b169223` (contains 7eb5816); branch: `audit/b3-a03-sync-abi`.
- Scope: R-02, S-03/04, S-05/V-01, S-08–13, M-04. No deployment, main merge, title run or changes to other worktrees.
- This is a partial repair and verification record, not a statement that all acceptance gates have passed.

## Changes and evidence

| Issue | State | Evidence / implementation | Remaining acceptance |
|---|---|---|---|
| S-05/V-01 | IMPLEMENTED (queue subset) | 103bf72: SDK-proven flag masks, shared top/bottom/range validation, reserved fence value rejected before async admission. SignalX/Signal2X/WaitX use existing full native queue retirement and CPU publication dependency path instead of blanket E_NOTIMPL; sampled diagnostic records queue/fence/value/flags/control/range. 5546310 exercises parameter validator on CPU. | Full-boundary PC ordering is conservative; exact phase/range cache semantics and non-UAV visibility require actual GPU oracle. List SyncTop/Bottom retain global UAV barrier; ResourceBarrierX summary, DriverHintX and FlushPipelineX remain open. No mixed enhanced/legacy barriers introduced. |
| S-04 | IMPLEMENTED | f6b4e53: SetName stages all fallible allocations before changing native debug label and commits side-state only after native success. Existing private byte replacement preserves interface until byte allocation succeeds. Extended GPU test holds external native COM reference through Reset, prefix sealing and wrapper destruction. | Run the external-reference GPU test and allocator-failure injection. SetPrivateData debug-label special path still deserves separate failure injection. |
| S-03 | OPEN | Base has bounded exclusive CAS for both readers and writers of SyncTimeoutRecord payload; no unsynchronized payload copying observed in inspected path. | Concurrent snapshot/timeout injection and exception attribution. |
| S-08/S-13 | UNIT_VERIFIED (tested ABI subset) | Independent GDKX 261000 and shim compile assertions pass including SignalX signature and sync masks; baseline already has typed fallback manifests, full-table assertions and hidden sret special views. | Full semantic coverage of unsupported features and remaining non-equivalent operations. No claim that every SDK method is implemented. |
| S-09/S-10 | UNIT_VERIFIED (ABI subset) | Existing V2 page mapping and Page Pool registration/retirement retained; tools/test_memory_gdkx_abi.ps1 independently verifies SDK memory enums, layouts, slots, signatures. No duplicate mapping implementation. | Real 64KiB/2MiB, flags/partial failure, GPU-only pool and retirement tests after 06 integration. |
| S-11 | UNIT_VERIFIED (CPU timing subset) | 9548cf8 clears output count when frame timing/device is missing. Existing CPU regression passes measured Present entry/return values, output capacity guard, stale token expiry and absence of invented display stats. | GPU queue/render/display timing provenance and retirement; no synthetic values added. |
| S-12 | OPEN | Existing title completion cell is CPU-readable at slot 0x60; public SDK GetGpuAddressX is a GPU address at the same slot. SDK probe passes signature check only. Preserved special title view and hidden sret. | Real GPU-visible fence backing and safe consumer distinction. A CPU pointer, guessed caller classification, or CPU-polled upload value is not an exact native fence GPUVA implementation. |
| R-02 | OPEN | Future-fence producer regression now uses nonzero WaitX/Signal2X flags and verifies published 71/72 values and fence completion; separate test covers invalid arguments, range overflow and cross-queue retirement. | Run GPU tests; capture producer/consumer, wait, publication and exit evidence in serial real-game A/B. |
| M-04 | OPEN | Registry copies mergedCoverage during registration and rebuilds coverage during unregister. Searched existing vicebox/runner/build text/logs for RegisterPagePoolX/RegisterAddressRangeX; no matching measurements. | Obtain actual registration frequency, overlap and lock cost from 06 instrumentation/09 game run before changing algorithm. |

No whole-file rewrites or broad fallback changes. Removed only blanket rejection for valid sync flags and replaced old tests expecting blanket E_NOTIMPL. Native resource state transitions remain necessary; a queue fence does not repair an invalid resource state. Compute lists remain mapped to DIRECT where required by depth/color twin publication. No pipe-index-to-priority mapping.

## Verification

| Command / gate | Result |
|---|---|
| pwsh -NoProfile -File d3d12_xs/build.ps1 -SkipTests -Jobs 4 | PASS (89/89 full DLL build, imports/exports and dependency audit) |
| Incremental Ninja DLL + recording CPU build after 9548cf8 | PASS (4/4) |
| d3d12_xs/test_sdk_abi.ps1 | PASS (independent SDK + shim compile-time assertions) |
| tools/test_memory_gdkx_abi.ps1 | PASS (SDK memory ABI compile-time assertions) |
| d3d12_xs_recording_cpu_test.exe | PASS (new sync-stage/flags/range tests plus existing measured frame statistics and all recording CPU regressions) |
| d3d12_xs_test.exe | BUILD PASS; GPU execution SKIP (reserved for Agent09 serial device testing) |
| Real game 150s x3, 300s, 600s | SKIP (Agent09 serial acceptance) |
| Fault injection S-03/S-04 | SKIP (not implemented/run in this change set) |
| git diff --check | PASS |

## Integration handoff

- 09: merge this branch first in graphics sequence. Run d3d12_xs_test.exe on the shared serial GPU lane; cross-queue future producer/consumer tests must check actual data and not only HRESULT. Verify recorded flags/ranges, publication and retirement in title trace, and keep failures open rather than declaring S-05 complete.
- 06: retain V2 mapping contract and Page Pool production ownership. Instrument call frequency, overlap, rebuild work and lock duration; furnish measured results before M-04 optimization. Include real 64KiB/2MiB, partial failure, GPU-only pool and retirement cases.
- 03 follow-up: phase/range-specific visibility/summary/DriverHintX, actual GPU fence dual-view backing, unsupported feature semantics, fault injection and R-02 attribution remain open. No new hardware-semantic claims based solely on compiler success.

## Commits

- `103bf72` fix(d3d12): validate GDKX sync flags and preserve queue retirement ordering
- `f6b4e53` fix(d3d12): stage command-list debug name before native mutation
- `5546310` test(d3d12): exercise sync parameter validation on CPU
- `9548cf8` fix(d3d12): clear frame statistics count on missing device state
