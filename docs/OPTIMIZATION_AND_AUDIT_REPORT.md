# BoxPCXS Optimization and Audit Report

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
- `PC_COMPAT_D3D12_INDIRECT_MESH_PROBE=1` with `PC_COMPAT_D3D12_SYNC_DIAG=1` enables a bounded sample of uncounted single-record Mesh arguments inside the conversion shader. It reuses the existing budget readback and retirement fence. Without the switch the shader compiles without the probe instructions. The source is the GPU value seen by conversion, and the result is the data written to the ExecuteIndirect scratch buffer. The probe uses the same barriers and batching as the control.
- In the opening snapshot, 445 of 1,522 input X values were already zero and 1,077 were nonzero. In the final ring, 456 of 1,808 input X values were already zero and 1,352 were nonzero. All sampled X values were preserved, Y and Z were one, and the sampled GPU work budget reported no limits. The bounded snapshots may overlap and are reported individually. Most producer associations expired before retirement. The retained same-recording matches include both zero and nonzero results for `CS_BatchCullPreSkinnedMeshlets` variants. An input X of zero can be a valid cull and does not establish which model should have drawn. Earliest and final ring summaries and per-sample CSVs are saved in the run directory.
- The D3D12 suite passed on retry after one event-driven queue handoff timing test exceeded its limit. The probe-enabled indirect payload test confirmed input and output parity for both standalone and live-batched conversions. All three serial UMA Heavy Stress runs (`20261203-164024-822-r1`, `20261203-164031-739-r2`, `20261203-164038-214-r3`) retained 19,260 draws, 1,920 indirect commands and 4,440 cluster dispatches per run, with zero integer errors and identical Cold/Warm images. Native PC RGB mean error was `0.0108822`. The scope adds opt-in GPU diagnostics and tests, with no new production resource cache or synchronization path.
- `verify_indirect_mesh_debugger` ran with `launch_diag` attached from startup for 190 seconds. `verify_indirect_mesh_late_debug` attached CDB during the 200-second run. Both ended at the runner limit with zero indirect Mesh work and no second-chance exception. The first run captured repeated first-chance writes at `game_scarlett_master.exe+0x18849C`. The failing indoor workload and the prior fatal exit were outside the coverage of these two runs.

### Indirect UMA range experiment

- The earlier ring retained 22,151 uncounted Mesh requests with one 12-byte record. The current UMA path checks up to 64 KiB per resolved buffer, including the indirect count buffer. The candidate switched first and later chunks to their validated spans, refreshed only four bytes for the count, and removed the overlapping first-chunk check. Its production diff was 30 insertions and 44 deletions before reversal.
- `verify_indirect_range_base` (`eb2bc29`, DLL `4A03516E39C0F85F714A39807841B60E1AA7E1B1203D9DCFD9D81ADB1D42D32B`) and `verify_indirect_range_exact` (candidate DLL `30A96476731C0C8C06C278D86E75043C591A071F15DC14B47C5A48B14D80F404`) used the same preset, Shader Pack, XSS, upscaler Off, Ambient on, BVH off and 155-second runner limit. They reached 42 and 66 observed 3D frames and recorded 108,835 and 231,552 compute dispatches. Both had zero Compute, Graphics and Indirect skips, and the candidate process returned `0xC0000005` near the runner limit. A pre-candidate run had previously returned the same exception code. The launch had no debugger and did not identify the fault location. Workload and launch-time variation prevent a frame-time conclusion, and comparable cutscene checkpoints did not establish a consistent CPU gain. The candidate was removed from the working source after review. Its patch and binaries are preserved under `d3d12_xs/build_ninja/indirect_range_validation` for reproduction.
- The candidate passed the D3D12 suite and three serial Heavy Stress runs (`20261203-163155-699-r1`, `20261203-163202-668-r2`, `20261203-163209-408-r3`). All integer errors were zero, Cold/Warm images matched, and native PC RGB mean error stayed at `0.0108822`.

## Remaining Stages

1. Compare culling UAV output at its producer with the exact Mesh input range and trace the Mesh shader's geometry output for nonzero dispatches. Keep the dynamic `CS_TraceShadowRays` descriptor-address translation issue separate until a visual A/B establishes its effect.
2. Identify the faulting instruction and wait object behind the observed exits. Track the `0xC0000005` access violation and the `0x800705B4` timeout breakpoint independently.
3. Measure and reduce duplicate UMA refresh validation and binding work while preserving CPU/GPU ownership semantics.
4. Audit remaining tracker and cache overlap, remove obsolete profiling code, then run the final regression and live-game suite.
