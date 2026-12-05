# BoxPCXS Optimization and Audit Report

Run directory names identify historical measurements. Local copies of some
ViceBox and Voxel Demo artifacts were cleared on December 5, 2026.
Current title findings, repair status and live evidence are recorded in the
[rendering audit](RENDERING_AUDIT_20261205.md).

## Stage 1: Descriptor Pool Pressure

Date: 2026-12-03  
Base commit: `0b70ff4c3fb15d0cf9a4b5cd96d27477c0d81e1b`  
Runtime: `d3d12_xs.dll` SHA-256 `4756ADF75C1EC62D6B02EC3E57F982CA153E5A8A06091465FC669FD27F91A940`  
Shader Pack: `shaders_rtx4070.pcshp` SHA-256 `C9159886F8D20DD8280497F3475D157E8C7F4B7CD7279E4BBE5D5A3F753D5D3C`  
Game preset: `raw_views_precise_direct_heap`, XSS, 150-second passive workload.

### Changes

- Removed the duplicate Shared Read-Only Table Lease Cache, the owning reusable SRV cache, and the associated OOM eviction hooks and bookkeeping.
- Added zero-pin sharing for active descriptor leases and one-slot raw root views. Prefix reuse retains the lease's full valid descriptor range.
- Released closed command-list descriptor leases after the allocator reset succeeds and its tracked GPU fences retire.
- Made allocator reclaim callback publication atomic. Lease reverse-index fields are now read and cleared under the pool mutex.
- Changed high-end multi-slot allocations to use the tightest fitting run when the tail is occupied. Single-slot root views retain their established placement policy.
- Added allocator detach/reclaim race coverage and a descriptor-fragmentation regression for a 181-slot request.
- Code delta, excluding this report: 916 insertions and 1,433 deletions, net -517 lines. Removed mechanisms include both owning lease caches and their OOM eviction path.

### Verification

- `d3d12_xs/build.ps1 -Deploy`: passed with `/W4 /WX`; all 63 build steps and the complete D3D12 test suite passed.
- Static imports remain `USER32.dll`, `KERNEL32.dll`, and `api-ms-win-core-synch-l1-2-0.dll`.
- Three `uma-heavy-stress` runs completed with all integer checks at zero. Each run used 60 frames and 4 dispatches, with 19,260 draws, 1,920 indirect commands, 4,440 cluster dispatches, 361 command lists, 180 alias passes, 60 queue handoffs, and 4 worker threads. Cold and warm output hashes matched, and cold/warm image comparison reported zero differing pixels.
- GTA VI run `verify_stage1-pool-fix-150s` executed the same preset and workload through 53 3D frames before the existing timeout breakpoint. Descriptor telemetry improved from the recorded baseline of 2,717 OOMs, 2,717 failed pressure drains, 588 compute skips, 770 graphics skips, and 1,193 indirect skips to 0 OOMs, 0 pressure drains, 0 graphics skips, and 7 indirect skips. All 7 indirect skips were PSO Pending. Pool peak use fell from 261,881 to 229,877 of 262,144 slots; largest free run was 24,352.
- The game still exited at 148.594 seconds with `0x80000003` at `game_scarlett_master.exe+0x2474CE1`, `RAX=0x800705B4`, and `DeviceRemovedReason=S_OK`. This remains under investigation in Stage 2. The descriptor-pool fix did not resolve this separate queue/submission timeout.

## Stage 2: Ambient Resolve

- Base runtime `7eb5816`. Game preset `raw_views_precise_direct_heap`, XSS, upscaler Off, Ambient on, BVH off. Game Shader Pack SHA-256 `C9159886F8D20DD8280497F3475D157E8C7F4B7CD7279E4BBE5D5A3F753D5D3C`. Runtime DLL SHA-256 `2D0D8648E87CDA9128AF5AA2EC8BAF8C134BC16D1FB78A22722E62C6D42635E2`.
- Full D3D12 suite and three serial 60-frame, four-dispatch UMA Heavy Stress runs passed. All integer checks were zero and Cold/Warm images matched exactly. Native PC mean absolute RGB error stayed at 0.0108822. Run reports are under `xbox-voxel-demo-runner/results/20261203-151738-008-r1`, `20261203-151744-902-r2` and `20261203-151751-485-r3`.
- The 150-second hosted run `verify_ambient_resolve_final` recorded 43 resolve passes and 43 depth fallback hits, with zero resolve failures, skips or descriptor OOM. The earlier direct-launch capture `verify_bvh_off_ambient_on` had 49 resolve failures and zero passes. Different launch modes and workload counts prevent a frame-time A/B claim.
- Missing indoor geometry and skinning remained visible. The extended hosted capture `verify_ambient_indirect_sync_diag` recorded 47 successful resolve passes and zero resolve failures or skips, then exited with `0xC0000005` at 167.5 seconds of runner time. The runner used no-debugger mode and did not capture a fault stack.
- Production diff before documentation has 175 insertions and 58 deletions. The expanded candidate's duplicate UAV token handling and separate depth state loop were dropped in favor of the existing compute resolvers. The aggregate resolve-failure counter was replaced by the sum of its two component counters.

## Stage 2: Missing Geometry and Shader Audit

- `verify_indirect_budget_sample` ran the same game preset in direct launch mode with the original indirect limits and the opt-in sync ring. The diagnostic DLL SHA-256 was `E230E6B7461BA86546CDEA0451C9376768B93859C6D9B6A3559C105B2F5C4DB0`. The runner reached its 150-second limit with 64 observed 3D frames. `opening_geometry.jpg` still shows missing walls and skinning.
- `indirect_budget_samples.csv` contains 295 retired GPU samples, one probe per 32 indirect-bearing recordings. All 295 reported zero limited records. The highest accepted cost was 1,843,200 of 134,217,728. CPU Compute, Graphics and Indirect skips, command-list failures and descriptor OOM were zero. Descriptor use peaked at 92,410 of 262,144 with a 191,674-slot largest free run in the final snapshot.
- `verify_render_shader_miss_audit/telemetry.txt.shaders.txt` identifies all five missing pack keys as the Full, FullAdaptive, Half, Quarter and Eighth `CS_TraceShadowRays` variants. Every hash was looked up twice. Filtered translation reproduced all five failures in `descriptor_source/translate.log`. Each shader reads four dwords from a dynamically indexed resource-heap descriptor and extracts an address. The current `USER_VIEW_ADDRESS` lowering supports static table entries. This leaves a verified Shader Pack gap in the shadow-mask chain.
- The opening ring snapshot matched 3,193 recorded mesh input requests with an earlier writer candidate for the same native buffer and recording. The three `CS_BatchCullPreSkinnedMeshlets` variants accounted for 3,131 candidates. The exact keys and shader names are in `cutscene_mesh_writer_candidates.tsv` and `identified_mesh_writers/summary.txt`. These associations do not establish execution or byte values.
- The geometry cause remains open. A recorded Indirect chunk can receive zero or stale inputs from the producer. Capture the culling UAV output and the actual mesh input after the existing synchronization point, with the title address and native buffer identity, before changing alias or write-back policy.
- Final probe DLL SHA-256 `4A03516E39C0F85F714A39807841B60E1AA7E1B1203D9DCFD9D81ADB1D42D32B`. Unit tests confirmed the probe returns exactly the native budget words in the saturation case. Three further Heavy Stress runs had zero integer errors, zero Cold/Warm pixel differences and the same native PC image error. In a serial control with the saved Ambient-only DLL, Warm median time was 44.163 ms and the final probe DLL was 32.696 ms. Native PC timings also varied strongly in this session, so it does not supply a performance change estimate. The final 110-second live rerun stayed at the opening logo and produced no 3D samples. The 295 samples above are from the first diagnostic DLL.

### Mesh conversion inputs and outputs

- `verify_indirect_mesh_args` exercised XSS, upscaler Off, Ambient on, BVH off, the same precalculated V3 Shader Pack (`C9159886F8D20DD8280497F3475D157E8C7F4B7CD7279E4BBE5D5A3F753D5D3C`), and DLL SHA-256 `F673A148D6FA7F2079D8B672885C2432398CC41167F8DB82FE2B5747EC5640B0`. The runner reached its configured 175-second limit without an application crash, with 68 observed 3D frames and the indoor geometry, skinning and exposure problems visible in `cutscene_mesh_contact.jpg`. Ambient recorded 51 successful resolves and zero failures. The game recorded 293,737 direct compute dispatches, 88,986 indirect Mesh calls and zero Compute, Graphics, or Indirect skips. Descriptor occupancy peaked at 74,562 of 262,144 with zero pressure drains or OOMs.
- This run used a now-retired single-record Mesh probe. It read the GPU input to conversion and the GPU output written to ExecuteIndirect scratch. The historical trace reader still decodes those samples.
- In the opening snapshot, 445 of 1,522 input X values were already zero and 1,077 were nonzero. In the final ring, 456 of 1,808 input X values were already zero and 1,352 were nonzero. All sampled X values were preserved, Y and Z were one, and the sampled GPU work budget reported no limits. The bounded snapshots may overlap and are reported individually. Most producer associations expired before retirement. The retained same-recording matches include both zero and nonzero results for `CS_BatchCullPreSkinnedMeshlets` variants. An input X of zero can be a valid cull and does not establish which model should have drawn. Earliest and final ring summaries and per-sample CSVs are saved in the run directory.
- The D3D12 suite passed on retry after one event-driven queue handoff timing test exceeded its limit. The probe-enabled indirect payload test confirmed input and output parity for both standalone and live-batched conversions. All three serial UMA Heavy Stress runs (`20261203-164024-822-r1`, `20261203-164031-739-r2`, `20261203-164038-214-r3`) retained 19,260 draws, 1,920 indirect commands and 4,440 cluster dispatches per run, with zero integer errors and identical Cold/Warm images. Native PC RGB mean error was `0.0108822`. The scope adds opt-in GPU diagnostics and tests, with no new production resource cache or synchronization path.
- `verify_indirect_mesh_debugger` ran with `launch_diag` attached from startup for 190 seconds. `verify_indirect_mesh_late_debug` attached CDB during the 200-second run. Both ended at the runner limit with zero indirect Mesh work and no second-chance exception. The first run captured repeated first-chance writes at `game_scarlett_master.exe+0x18849C`. The failing indoor workload and the prior fatal exit were outside the coverage of these two runs.

### Indirect UMA range experiment

- The earlier ring retained 22,151 uncounted Mesh requests with one 12-byte record. The current UMA path checks up to 64 KiB per resolved buffer, including the indirect count buffer. The candidate switched first and later chunks to their validated spans, refreshed only four bytes for the count, and removed the overlapping first-chunk check. Its production diff was 30 insertions and 44 deletions before reversal.
- `verify_indirect_range_base` (`eb2bc29`, DLL `4A03516E39C0F85F714A39807841B60E1AA7E1B1203D9DCFD9D81ADB1D42D32B`) and `verify_indirect_range_exact` (candidate DLL `30A96476731C0C8C06C278D86E75043C591A071F15DC14B47C5A48B14D80F404`) used the same preset, Shader Pack, XSS, upscaler Off, Ambient on, BVH off and 155-second runner limit. They reached 42 and 66 observed 3D frames and recorded 108,835 and 231,552 compute dispatches. Both had zero Compute, Graphics and Indirect skips, and the candidate process returned `0xC0000005` near the runner limit. A pre-candidate run had previously returned the same exception code. The launch had no debugger and did not identify the fault location. Workload and launch-time variation prevent a frame-time conclusion, and comparable cutscene checkpoints did not establish a consistent CPU gain. The candidate was removed from the working source after review. Its patch and binaries are preserved under `d3d12_xs/build_ninja/indirect_range_validation` for reproduction.
- The candidate passed the D3D12 suite and three serial Heavy Stress runs (`20261203-163155-699-r1`, `20261203-163202-668-r2`, `20261203-163209-408-r3`). All integer errors were zero, Cold/Warm images matched, and native PC RGB mean error stayed at `0.0108822`.

## December 5: Startup regression and opening cutscene

- On the XSS opening scenario with upscaling off and the precise-direct-heap V3
  pack, a startup recheck repeatedly read a 4,224 × 4,224, single-subresource
  texture spanning 8,921,088 bytes. It spent about 80 ms per retry scanning
  all-zero write-combined memory for a dedup digest. The deployed upload path
  uses a guarded streaming scan to recognize this case before hashing. The
  normal streaming recheck can still upload the texture when data arrives.
  The loading stage recovered from 13–17 to 29–30 presents/s in
  `verify_startup_regression_control` and `verify_startup_zero_scan_fix`.
- The runnable fix still reached a 75.7% one-second host process CPU peak
  during PSO prewarm. Halving background cache concurrency shifted the peak
  to 61.8% and prolonged the busy period in `verify_startup_cache_budget`.
  That scheduler change was reverted.
- `verify_restored_standard_launch` used the default pack and recorded 2,163
  cold PSO compiles with 1,246 still queued at exit. A demanded graphics PSO
  timed out during `ExecuteIndirectX`. `verify_startup_current_v3_control`
  used the deployed zero-scan fix with the precise-direct-heap pack and its
  warmed cache. It reached 76 measured 3D frames and the 125-second limit.
- Source cleanup removed the temporary GBuffer pipeline and single-record
  Mesh probes, the unused compute root-parameter mirror, and debug-only
  submission counters and wait timings. DRED and per-command forensic
  history require an explicit diagnostics option. Ordinary launches no
  longer turn on phase timing when they request frame telemetry. The 8 MiB
  WriteWatch gap experiment was removed after review of its overlap with the
  later same-VAD grouping. The cleaned runtime has not been validated in game.
- Existing GBuffer captures in `verify_lds_extent_overlay` and
  `verify_phase26b_isolated` show holes and stretched triangles in depth
  and material targets before lighting. The wider Mesh/PS pack still showed
  missing character surfaces in `verify_character_mesh_links`, with zero
  translated compute, graphics and indirect skips. The exact faulty inputs
  or shader remain unidentified. The V3 pack misses five shadow-mask compute
  variants, and the Phase 25 pack still reproduced abnormal lighting with
  those lookups resolved in `verify_lds_extent_control`.

## Stage 3: UMA, Arena and Process Commit

Baseline reviewed against `31641ee`. The live UMA creation path already queries `XMemCompatQueryRegionMetadata` through `QueryScarlettXMemRegionMetadata`, evaluates the unified placement policy, and attempts InPlace import before adding synthetic UAV capability. Stage 3 uses that path and the existing refresh and mapping identities. The reviewed BoxPCXS and ViceBox Git checkouts each showed one clean main worktree.

| Live run | Recorded compute dispatches | Compute CPU μs/dispatch | UMA Table Refresh | Slot Memory | Bindless UMA | Share of Compute CPU |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `verify_indirect_mesh_args` | 293,737 | 500.4 | 213.2 | 89.2 | 69.4 | 74.3% |
| `verify_indirect_budget_sample` | 233,083 | 524.9 | 249.4 | 97.7 | 52.1 | 76.1% |

The CPU values come from cumulative recording timers divided by dispatch count. The runs cover different workloads and serve as priority evidence. The latest run contained 68 observed 3D frames.

### CPU and mirror work

1. **UMA Table Refresh and Bindless UMA.** Within the same comparable scene window, measure repeated validation of the same backing range in different tables and recordings. Split metadata resolution, clean checks and actual upload bytes in the existing telemetry. Verify when `PreScannedTableUmaHint`, the recorded range, and `CleanSpan` can share proof of validity through the existing mutation and ownership checks. Preserve actual V3 dynamic descriptor dependencies, CPU writes, GPU writes, remaps and cross-queue handoffs. The exact-span indirect experiment above remains unmerged pending a controlled result.
2. **Slot Memory and Arena snapshots.** Attribute the latest run’s 176,367 existing-page submission refreshes, 851,366 existing 4 KiB reads and 41,373 arena uploads to recording, submit-time validation or real changes. Use physical page identity, mapping revision and byte range to establish when recording and submission observe the same data. The counters alone do not identify redundant work. Reuse the existing journal, guard, recording windows and submission prologue, and remove any scan or copy the verified path supersedes.
3. **Raw Arena CPU Commit and same-source backing.** Arena growth commits the entire CPU mirror and allocates an equal-size DEFAULT GPU buffer. At 48 × 16 MiB this is 768 MiB of CPU Commit plus 768 MiB of GPU buffer capacity. The GPU capacity is included in `internalL1MB`. The latest final snapshot occupied 12,244 of 12,288 slots, so committing only occupied slots would save at most 2.75 MiB at that point. Classify active snapshots by whether they can be reconstructed after retirement. `scarlett_arena_residency.cpp` uses them for dirty-DWORD comparisons, and `scarlett_arena_transfer.cpp` also uses them for staging and GPU writeback publication. Only release pages once those uses, remap validity and replay are covered. For repeated backing, compare physical segments and offsets with the existing InPlace policy, preserving local placement for GPU-heavy reads on discrete adapters and validating the UMA adapter separately.

Compute and Graphics now use the same helper to consume caller-owned descriptor
snapshots. Resolving a table above 1,024 slots to a bounded span can expose SRV
slots 256 through 511 to UMA refresh. The pre-scan records these indices and the
refresh memo uses the digest for the exact resolved window. The existing
binding/UMA suite covers a 1,025-slot table narrowed to 257 slots and checks
that refresh finds the SRV at slot 256 and matches a direct scan.

### Account for the late Commit increase independently

| Live run | Wall-clock samples | Private Commit MiB | Working Set MiB | DXGI local / non-local MiB at the later sample |
| --- | --- | --- | --- | --- |
| `verify_indirect_budget_sample` | 90.595 → 149.228 s | 16,526.5 → 18,775.1 (+2,248.6) | 18,523.2 → 15,928.1 | 5,798.4 / 3,422.2 |
| `verify_indirect_mesh_args` | 90.206 → 147.551 s | 16,367.4 → 18,392.2 (+2,024.8) | 18,803.2 → 15,619.4 | 5,649.2 / 3,260.7 |

Join `process_memory_timeline.jsonl` and `telemetry_timeline.jsonl` by run and wall time, using the latest available resource snapshot at each process sample. Both intervals held 48 arenas and 848 MiB of internal L1. The available samples establish continued process Commit growth at fixed Arena capacity. Pending attribution covers actual XMem section commitment, private allocations by game callers, and driver or compatibility runtime allocations. Use the existing XMem audit and scoped allocation stacks for the growth window, and keep reservations, process Commit, Working Set and DXGI residency as separate measurements.

The final Mesh capture reports 157 live `Address1` InPlace heaps totaling 9.8 MiB in the standalone heap telemetry, with 1,823.2 MiB attributed to UMA L1 in the budget snapshot. The same snapshot shows `inPlaceHeapMB=0.0`. Reconcile the accounting scope of the two InPlace counters before using them for a coverage or Commit savings claim. Report both alongside the process measurements until the allocation sets are established.

### Acceptance

- Match scene, Shader Pack, adapter, run configuration, and actual Draw, Dispatch and Indirect counts for performance A/B. Publish CPU time per dispatch, actual frame intervals, bytes read/uploaded, Arena slot use, and the separate process and DXGI memory measures.
- Run the existing page-directory and binding/UMA tests with remap, GPU-write publication and multi-queue cases. Run three serial UMA Heavy Stress rounds with zero integer errors, unchanged workload counts and Cold/Warm image parity. Verify the affected game workload before accepting any production change or deleting replaced logic.

### Earlier regression controls

- The 2026-12-03 ledger recorded representative fixes for UMA dirty checks (`645203c`), ambient view subresource bounds (`eecc5fb`), table and bindless range coalescing (`0fa9eaa`), shared descriptor scans (`1046084`), arena page pinning (`86ff7ff`), UMA texture and dynamic buffer sampling (`d6f5b37`), command-list allocator reuse (`1457ecb`), lazy bindless placeholders (`003c4c7`) and contiguous `CONSTANT + DISPATCH` indirect payloads (`a552fad`).
- The submit-time UMA prologue change at `333a6dc` passed `UMA-PROLOGUE-01` and exact GPU checks in the voxel demo's UMA Heavy Stress matrix. The later refresh series `6d9977a` through `3fb7f55` covered dirty-page and WC read controls in `UMA-HOTSUB-RO-01` and `UMA-WC-STREAM-01`. D3D12 test suite and exact GPU readback results apply to those build snapshots. [Current integration paths](../D3D12_INTEGRATION.md#resource-synchronization-and-indirect-dispatch) · [Demo A/B evidence](DEMO_NATIVE_COMPAT_OVERHEAD_20261204.md)
- A historical 150-second mapped title workload reported compute CPU at 1,350 to 679 µs/dispatch, table UMA at 716 to 315, materialization at 204 to 48 and user-data resolution at 162 to 75. The retired ledger did not give the matched per-run work counts needed to reproduce a controlled live A/B. Treat the numbers as dated measurements.
