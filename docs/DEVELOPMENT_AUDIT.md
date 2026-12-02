# Development Audit & Regression Status

Updated: 2026-12-03

This document tracks source-backed defects, verified regression fixes, and current optimization priorities across `boxpcxs` (primarily `d3d12_xs`, `xmem`, `xg_xs`, and `cpu_isa_compat`). Only reproduced failures, source-verified defects, or measured regressions are recorded here. For module-level build and test coverage, see [STATUS_MATRIX.md](../STATUS_MATRIX.md) and [docs/D3D12_INTEGRATION.md](D3D12_INTEGRATION.md).

## Verified Issue Ledger

| ID | Priority | Status | Summary & Commit |
| --- | :---: | --- | --- |
| `UMA-01` | P0 | Fixed & verified | Removed upper-layer `OptComputeListState::umaMemo` that bypassed WriteWatch / RO-guard dirty checks; tightened `ListRefreshMemo` and `TableMemoStorage` validation (`645203c`) |
| `AMB-01` | P1 | Fixed & verified | Resolved bound UAV/SRV mip and 3D slice dimensions instead of full resource dimensions in `TryResolveAmbientTableView` (`eecc5fb`) |
| `UMA-03` | P1 | Fixed & verified | Unified range accumulation and in-place coalescing across regular table and bindless UMA buffer refresh paths (`0fa9eaa`) |
| `DESC-02` | P1 | Fixed & verified | Shared pre-scanned descriptor tokens (up to 512 slots) across graphics table resolution, UMA texture/buffer refresh, and alias scanning (`1046084`) |
| `DESC-03` | P2 | Fixed & verified | Consolidated compute table commit paths (`commitResolvedTable`) across dispatch cache, command-list cache, and fresh resolution (`a70ce35`) |
| `AMB-02` | P2 | Fixed & verified | Removed permanently zero ambient telemetry counters and stale `indirectSeen` suppression (`8fef62e`) |
| `ARENA-02` | P1 | Fixed & verified | Preserved pinned arena page lifetime across active page unmaps (`86ff7ff`) |
| `DEMO-UMA-01` | P0 | Fixed & verified | Fixed all-zero UMA texture write/sample/readback by completing shader-visible heap mirroring and lazy SRV/UAV sync signatures (`d6f5b37`) |
| `DEMO-UMA-02` | P0 | Fixed & verified | Propagated dynamic per-frame CPU writes on UMA buffers into GPU backing (`d6f5b37`) |
| `DEMO-PERF-01` | P1 | Improved & tracked | Eliminated repeated empty UMA buffer scans on non-UMA descriptor tables via negative caching and 64 KiB private WriteWatch (`4ceb4df`, further converged in `6d9977a..3fb7f55`) |
| `DEMO-DEVICE-01` | P1 | Fixed & verified | Accepted GDKX `D3D12XBOX_DEFAULT_SIZE_BYTES` (`UINT(-1)`) sentinel values during device creation (`bfe553b`) |
| `DEMO-LIST-01` | P0 | Fixed & verified | Wrapped zero-flag `CreateCommandList` objects cleanly so `Reset` and submission succeed without allocator mismatch (`1457ecb`) |
| `DEMO-CLEAR-01` | P1 | Fixed & verified | Aligned committed RTV/DSV attachment tagging with placed resources so `ClearRenderTargetView` / `Close` succeed (`11be663`) |
| `UAV-01` | P1 | Fixed & verified | Routed compute dispatch UAV barriers through `EnqueueNativeBarrier` to avoid duplicate barriers (`292ce6e`) |
| `LAZY-BINDLESS-01` | P0 | Fixed & verified | Added `kSlotStateLazyPlaceholder` so background `SyncPlacedMirroredHeaps` scans do not eagerly materialize unbound lazy bindless slots during loading (`003c4c7`) |
| `INDIRECT-CONST-01` | P1 | Fixed & verified | Supported contiguous `CONSTANT + DISPATCH` indirect command signatures via `kFlagPreservePrefix` and `plan.cs.userData` remapping while keeping raw GPU VA indirect signatures fail-closed (`a552fad`) |

## Recent Engineering Milestones (`d3d12_xs`, `xmem`, `xg_xs`, `cpu_isa_compat`)

### Cross-Module Hardening (`e9b2244`..`ee051a2`)

- **Memory, Arena & WriteWatch**: Fixed arena journal tracking, added 64-stripe RO-guard fault epochs, resolved dying-proxy registry races, added `GpuWrittenResourceTracker::ClearWrittenRange`, widened private `MEM_WRITE_WATCH` coverage in `xmem`, and batched DirectStorage write notifications.
- **Queue & Retirement**: Replaced 1 ms async-queue polling with native fence-event wakeups, pooled native command lists, split retirement lock contention, and coalesced non-decaying submissions.
- **VRAM & Format Aliasing**: Enabled `RelaxedFormatCasting` packed-HDR support with 12-family typeless promotion (eliminating packed-HDR alias twin copies on supported hardware) and tightened VRAM budget accounting.
- **XG Texture Layout & SIMD**: Fixed GDKX 261000 3D XOR / mip-tail parity issues, shared `common/rdna2_layout_core.h` across `xg_xs` and `d3d12_xs`, and added SSE2/AVX2 256-byte micro-tile kernels.
- **CPU ISA & Native Host**: Added register-direct SSE4a `INSERTQ` fast trampolines, first-fault `cmpxchg16b` patching, zero-copy `MappedPeFile` inspection, and `VirtualProtect` span batching.
- **Legacy Cleanup (`c23c0a4`, `ee051a2`, `d721c2c`)**: Removed dead legacy UMA maps, `TargetedDirtyTable`, write-only epochs, zero-hit `CbvDestMemo` / `TryReuseIdenticalSrvSlot`, duplicate format-support caches, and redundant 1-entry TLS root catalog caches; unified format tables and SRV/UAV raw buffer range/alignment helpers.

### Multi-List Coherency, Shader Classification & Converged UMA Refresh (`333a6dc`..`3fb7f55`)

1. **Submit-Time UMA Buffer Prologue & Progress-Aware Wait (`333a6dc`)**:
   - Added monotonic `HeldQueueHub::progressEpoch_` across native submits, held-op dispatches, and command-list closes; `WaitForRetained` now uses a 5 s no-progress idle timeout with a 60 s hard ceiling, preserving deadlock detection in `d3d12_xs_queue_sync_test.exe` while preventing false `0x800705B4` timeouts during heavy frames.
   - Deferred `DEFAULT`-heap `CopyBufferRegion` UMA uploads into submit-time prologue command lists (`PendingUmaBufferUploadHub`) with cross-queue upload fence waits (`WaitForCrossQueueUmaBufferUploads`), verified by `UMA-PROLOGUE-01` and the `xbox-voxel-demo` `uma-heavy-stress` matrix (0 GPU errors).
2. **Exact Direct-Heap & Per-Table Resource Classification (`e6e4d29`, `f043b91`)**:
   - Consumes 5-bit direct-heap resource usage (`buffer_read`, `texture_read`, `buffer_uav`, `texture_uav`, `sampler_heap`) and per-table access-kind flags in `PCSH` `table_spans` byte 2, gating `NeedsBindlessHeapUmaRefresh` strictly on buffer usage and extending multi-table `BindSame` hints.
3. **Descriptor Materialization & Owning SRV Table Cache (`d27cbe6`)**:
   - Eliminated `matDirty` epoch thrashing and upgraded SRV table reuse to a `256x4` owning cache.
4. **Converged UMA Refresh & WC `MOVNTDQA` Streaming (`6d9977a`, `c501a45`, `3fb7f55`)**:
   - Converged UMA buffer refresh around a lock-free `FaultLogRing`, `shared_mutex` read paths, widened per-span `TableMemo` / `CleanSpanEntry`, `CpuReclaimEpoch`, RO-guard hot-sub-page re-arm (`UMA-HOTSUB-RO-01`), sharded `GpuWrittenResourceTracker` write epochs, and SSE4.1 `MOVNTDQA` streaming reads/hashing for write-combined memory (`UMA-WC-STREAM-01`).
   - On a 150 s mapped 3D title regression workload, compute CPU overhead dropped roughly 2x (`1,350 -> 679 us/dispatch`, `tblUma` `716 -> 315 us/dispatch`, `matDirty` `204 -> 48 us/dispatch`, `udResolve` `162 -> 75 us/dispatch`) while passing all 12 `d3d12_xs` unit/integration tests and `xbox-voxel-demo` exact GPU readback modes.

## Verification Suite

All `d3d12_xs` changes are gated on MSVC `/W4 /WX` zero-warning builds, Ninja header-dependency audits, DLL static-import audits (`USER32.dll` / `KERNEL32.dll` / `api-ms-win-core-synch-l1-2-0.dll` only), and the 12-binary `d3d12_xs` test suite:

```powershell
pwsh -NoProfile -File .\build_all.ps1 -Modules d3d12_xs -Deploy -Jobs 6
```

End-to-end PC vs. Xbox Scarlett workload validation runs independently via [boxpcxs-runner](https://github.com/Tiny-Lane/boxpcxs-runner) against [xbox-voxel-demo](https://github.com/Tiny-Lane/xbox-voxel-demo) and [xbox-voxel-demo-runner](https://github.com/Tiny-Lane/xbox-voxel-demo-runner) (16 workload modes, 10 exact CPU-oracle GPU checks, and 3 API probes). Archived historical demo baselines live in `boxpcxs-runner/docs/VOXEL_DEMO_HISTORY.md`.

## Open Optimization & Maintenance Priorities

1. **UMA Refresh WriteWatch & Lock Overhead (`tblUma`)**: Reduce clean-page `GetWriteWatch` syscall frequency and exclusive `syncMutex` contention on large mapped workloads.
2. **Direct Mirrored Slot Sync (`udResolve`)**: Trim `SyncDirectMirroredSlot` pending-decode and non-pending sync overhead.
3. **Descriptor Pool Pressure & Submission Diagnostics**: Investigate high dynamic slot-pool pressure (`resOom` / `pressureDrainFailed`) and rare `ERROR_PARTIAL_COPY` (`0x8007012B`) execution failures observed under sustained heavy 3D workloads.
4. **Post-Tuning Cleanup & Cross-Module Polish**: Retire temporary gated `uma_refresh_prof` / `ud_resolve_prof` QPC timers once optimization targets are met; save/restore `GetLastError` in `xmem` VEH, bump mapping generation on physical free, cache `xgameruntime` affinity queries, deduplicate `srv_backing_xcrdapi_notify.h` Pool A/B peers, and clamp static-sampler `MipLODBias` to `[-16.0, 15.99]`.
