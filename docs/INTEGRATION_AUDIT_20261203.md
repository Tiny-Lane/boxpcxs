# Agent 6 integration audit — 2026-12-03

## Scope and provenance

Integration branch: audit/integration; base: main fdf53f1. Independent worktree: C:\Users\QwQ\.devspace\worktrees\boxpcxs-b733c2d5. The main checkout's uncommitted edits are excluded and preserved. All five agent heads are ancestors of the integration branch.

| Agent | Integrated head | Merge |
|---|---|---|
| cleanup | a9ba5f1 | 875005d |
| audio-abi | 9803c9f | 0c6bdd3 |
| platform-abi | d5d2a5e | 47f3e0f |
| memory-abi | 636a0a8 | 68b843e |
| d3d12-abi | 7d35bd0 | 5c83f59 |

The Tag Buffer conflict was resolved by retaining serialized creation and COM reference protection from memory-abi, with the cleanup branch's removal of the persistent write-only flag and obsolete unlocked creation path. The local reserved-output parameter has a real diagnostic consumer. No agent worktree was modified.

## Integration corrections

- cc36466: restored explicit headless GameUI/GameUiClass, Package and GameAccessibility mocks, UI abort and package forwarding switches, and InitializeApiImplEx2 mock fallback. Kept typed ABI and COM reference counting. UI async completion uses real XAsync Begin/Complete, not a callback-only path or the removed time-based dedupe. Networking registration uses the SDK-correct 0x80 slot and tracks tokens; unregister validates lifetime. Fixed connectivity profile does not fabricate connectivity-change callbacks. Unknown arbitrary IIDs, invalid/consumed save results, unsupported file-save APIs and real certificate verification retain error semantics. No generic success fallback is reintroduced. Mock-disabled native behavior is preserved. Existing entitlement behavior is unchanged.
- 6475b2d: S-03 timeout diagnostics now use a bounded shared CAS acquisition protocol for reader and writer; no plain payload read races with a writer. VEH returns no snapshot if acquisition fails. S-04 PrivateData bytes are allocated before the old interface is released or its tag is changed. Existing D3D12 regressions passed; targeted allocation-failure injection and concurrent crash-snapshot stress remain outstanding.
- 343525d: aggregate build previously considered XCRDAPI self-testing, although its build script only built the test. Changed SelfRunsTests to false; aggregate xcrdapi build now explicitly runs its regression executable and passed.

## Audit disposition (integrated source, not main)

| Issue | Disposition |
|---|---|
| S-01/S-02 | XMem region metadata consumed in memory domains; InPlace imports/fallbacks reported by production telemetry. No title memory attribution measured. |
| S-03/S-04 | Source defects corrected as described above. |
| S-05 | Typed synchronization parameters and conservative ordering improved, but nonzero queue sync/flush flags in Signal2X/SignalX/WaitX return E_NOTIMPL; list sync still uses broad UAV barrier. Local range, phase and actual cache visibility semantics remain release blockers. |
| S-06 | Serialized Tag Buffer creation and redundant state removal retained. |
| S-07 | Audio queue/heap/IR and typed ABI improvements verified in software tests. Xbox hardware equivalence and timing remain open. |
| S-08 | SDK compile probes and typed slots added; not full GUID/enum/signature parity proof. |
| S-09/S-10 | Page mapping V2 and flags/range handling, error propagation, explicit Page Pool handles/unregister and range retirement wired. Explicit slots override fallback manifest entries. NO_HAZARD remains conservative; title-scale lifetime regression required. |
| S-11 | Typed frame statistics for observed presentation; hardware/display statistics not fully implemented. |
| S-12 | Title-specific CPU completion cell retained; true Fence GPUVA contract still missing. |
| S-13 | Typed fallbacks and coverage assertions replace generic ABI fallback; unsupported operations remain. Root staging capacity remains 32 versus SDK 128. |
| D-01–D-13 | Agent cleanup and audio redundant-state removal integrated. D-12 consolidated accessors retain real consumers. Refer to individual agent reports for the removal inventory. |
| R-01/R-02/R-03/V-02 | Title performance/visual and runner isolation issues not closed. Concurrent full-size CBV sharing requires dedicated verification. |

## Verification performed on this worktree

- D3D12 full build (115/115) and all 13 regression executables passed; after S-03/S-04 fixes incremental build (6/6) and all 13 passed again. GPU readback, UMA, remap, allocation, fences, descriptors and PSO tests exercised. No D3D12 debug layer errors reported.
- XMem/XG builds and regressions passed; XCRDAPI core and BCPACK tests passed both direct execution and corrected aggregate build.
- XGR build, independent SDK ABI checks, GameSave persistence and smoke tests passed after mock restoration.
- Audio backend (9 groups), AcpHal Scarlett/Desktop, CHAD, XAPU and XAudio2 passed. Independent GDKX audio probe passed all three groups.
- GameInput independent SDK consumer, FidelityFX native RTX 4070 Laptop GPU/WARP and 2000-iteration regression, and host loader/TLS tests passed.
- Independent D3D12 SDK ABI and memory SDK ABI probes passed.
- CPU ISA test first exited with 0xC0000005; direct rerun passed. No CPU ISA source change relative to integration base. Treat as unresolved intermittent failure, not stable green.
- git diff --check passed. Runtime staging completed: 14 artifacts in this worktree's bin, including SHA-256-verified third-party FidelityFX DX12 DLL.

## Release boundary

Integration is ready for isolated title validation, not for unconditional deployment. No real title launch, image comparison, performance A/B, external uma-heavy-stress or Xbox hardware differential test was performed. In particular the new strict queue synchronization/unsupported-slot failure behavior may reject title calls previously accepted by the baseline. Do not resolve genuine GPU operations by simply returning success. Confirm real synchronization flags, fence GPU address consumers, remaining feature capabilities, and CPU ISA reproducibility before promotion. Main and its dirty files were not deployed to or merged into.
