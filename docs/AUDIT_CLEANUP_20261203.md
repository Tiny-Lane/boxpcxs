# Audit cleanup — 2026-12-03

Branch: `audit/cleanup`. Base: `a2076a9adbbc81b2328491f8dd8470c5a8ca0a7a` (the committed audit baseline also used by the other audit worktrees). Source main had unrelated uncommitted edits; none were imported. Scope: D-01 through D-12 in the project-level BOXPCXS_FULL_CODE_AUDIT_20261203.md and verified additional redundancy.

| Issue | Resolution | Preserved contract |
| --- | --- | --- |
| D-01 | Removed OwnershipEpoch and its write-only atomic updates. | CpuReclaimEpoch, per-shard and alias write epochs, GPU-written ownership, readback publication. |
| D-02 | Removed HashZeroPage64k; follow-up removed its now-orphaned HashZeroPiece16k. | Actual page/piece/subpage hashes and zero detection. |
| D-03 | Removed fault stripes and obsolete single-range wrapper. | Exact fault-log ring, primary/peer publication, fault count, multi-range overlap, disarm and page protection ordering. |
| D-04 | Deleted the unused scarlett_srv_decode.h and its sole include; updated the registry comment. | Active ScarlettSrvBackingResolver decode paths, registry resolution. |
| D-05 | Deleted write-only tagBufferReserved_ and the private outReserved output parameter. | Reserved/L0/DEFAULT allocation order, tag creation epoch and resource ownership. No new telemetry state or allocation policy. |
| D-06 | Deleted the unobserved liveCommittedUmaTextureBytes_ atomic and nine stores. | Existing live UMA counts, retire accounting, budget accounting and reclamation. |
| D-07 | Deleted write-only g_fastPoolCount and its two stores. | Local count, active mask, min/max address bounds, topology generation and page-mapping behavior. |
| D-08 | Deleted nullHeapCount_. | Seed heap COM ownership, raw heap count and descriptor copy behavior. |
| D-09 | Deleted unused IsFiniteFloat in the ambient common HLSL. | All six compiled entry-point bytecode streams are unchanged. |
| D-10 | Deleted uncalled ScarlettXMemRegionMetadata::HasAny. | All metadata fields, conversion, placement decision and API intended for production wiring. |
| D-11 | Deleted unused ReloadRuntimeConfig. | Config load/update and environment overrides; SrwLock::try_lock_shared retained as a SharedLockable contract. |
| D-12 | Consolidated tests on existing LastNativeDiagnostics; deleted six scalar wrappers and used existing diagnostics.Succeeded(). | Complete native diagnostic record, all preexisting success/failure assertions, telemetry snapshots and later S-02 integration. |

Code commits: `a216be1`, `07ee87e`, `bf95bea`. Final test-only follow-up reuses Succeeded() with identical success criteria.

## Additional cross-repository checks

A text-level identifier/inline-function candidate scan covered 317 tracked non-third-party source files in the non-audio module set. A repository-wide reference search confirmed the orphan HashZeroPiece16k. Four apparently unused functions — PackHeader::IsRdna/IsValidated and PackCache::EntryCount/EntryAt — are called by boxpcxs-runner/pipeline/precompile_shaders/precompile_shaders.cpp (entry iteration at 734–735, flags at 823–824), so they remain intact. EvaluateScarlettResourcePlacement remains for S-01 production wiring. Shared heap diagnostics and telemetry remain available; no audio or public ABI changes. This scan is not a whole-program compiler data-flow proof and does not justify deleting RAII owners, callbacks, exported methods, virtual slots or semantically distinct caches.

## Regression evidence (isolated worktree)

- Fresh `pwsh.exe -NoProfile -File xmem/build.ps1`: build passed, CPU ISA suite passed. Explicit `xmem/build/xmem_test.exe`: ALL XMEM TESTS PASSED, including fast-pool overflow, alias and physical mapping, WriteWatch and GDKX 261000 metadata.
- Fresh `pwsh.exe -NoProfile -File d3d12_xs/build.ps1 -Jobs 8`: 115/115 build steps completed; all 13 configured test executables passed, including recording, texture layout, packed HDR, page directory, placement policy, fault backlog, PCSH, PSO, indirect, allocator fences, queue synchronization, binding/UMA and ABI/host entry. No SKIP printed in the run. The native shared heap capability matrix actually opened native heaps and verified GPU reads/writes.
- Repeated the D3D12 build and full suite after the final test-only change: incremental 2/2 steps completed, all tests passed.
- `d3d12_xs_texture_layout_test.exe --gpu-xor`: 18 GPU XOR/additive cases, 5,262,601 byte comparisons, 200 production dispatches; passed.
- Ambient HLSL: extracted baseline and current embedded raw strings, combined common + part exactly as CompileComputePso, called system D3DCompile (cs_5_1, O3, strictness, IEEE strictness) in memory. DownsampleRadiance, UpdateTemporalMean, ProjectGridPositions, AccumulateProbeField, ApplyDiffuseEstimate, ClampVolumetricAir compiled successfully and each output bytecode was byte-for-byte identical to baseline.
- `git diff --check` passed; no change to D3D12/XMem .def export tables or d3d12_xs_abi.h.

No deployment, title execution, full cross-module or merged multi-agent acceptance, or controlled performance A/B was performed. No FPS, committed-memory or title rendering improvement is claimed. D-13 and all ABI/page mapping/audio implementation tasks belong to other audit branches. S-01/S-02/S-06 integration and measurement remain separate from this cleanup.
