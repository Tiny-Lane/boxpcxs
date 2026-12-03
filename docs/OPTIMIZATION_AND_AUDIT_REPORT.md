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

## Remaining Stages

1. Diagnose and repair the Arena upload / queue timeout using the captured crash and submission evidence.
2. Consolidate UMA WC load, copy, and hash primitives without adding an extra read or copy.
3. Measure and reduce duplicate UMA refresh validation and binding work while preserving CPU/GPU ownership semantics.
4. Audit remaining tracker and cache overlap, remove obsolete profiling code, then run the final regression and live-game suite.
