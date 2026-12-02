# BoxPCXS Optimization, Convergence & Multi-Agent Audit Report

Updated: 2026-12-03 (Asia/Shanghai)
Workspace: `F:\GTAVI\GTA6.Xbox.v1.0.2.1-CYBERLEEK`

---

## 1. Executive Summary & Current Performance Baseline

| Milestone | Commit (`boxpcxs` / `vicebox`) | Status | Key Results |
|---|---|---|---|
| Pre-convergence Baseline (Wave 4) | `b4beb91` / `a44923e` | Historical baseline | Heavy 3D avg ~4.02s/frame, GPU busy 16.2%, Compute `1,350 us/disp` (`tblUma=716us`, `matDirty=204us`, `udResolve=162us`) |
| **Phase 1: Stability + Multi-CmdList UMA Prologue** | `333a6dc` / `a44923e` | **Committed & Verified** | Fixed live `0x800705B4` timeout in `WaitForRetained` (progress-aware 5s idle / 60s ceiling); fixed `uma-heavy-stress` 6/6 matrix (**0 errors** across single/multi-list & cross-queue); 10/10 `d3d12_xs` unit tests pass |
| **Phase 2: Exact Shader Direct Heap Classification (v2)** | `e6e4d29` / `bb9d940` | **Committed & A/B Audited** | 36,800 GTA VI shaders (`71/71` linked mesh): 46.4% CS table-only, only 1.49% CS ResourceHeap UAV. Loading `matDirty` `10,047ms -> 0ms`, `matDecode -41.8%`, `TR_CLAMP sng -97.2%`, 150s live run `crashed=False`. **Audit uncovered 2 issues**: (1) `NeedsBindlessHeapUmaRefresh` fired on texture-only `ResourceHeap` shaders (+51.6k loading scans, +198.5 MB `defSync`); (2) background `ninja -j 16` ran during Run B (`22:36-22:38`), paging out 10 GB working set |
| **Phase 2b + Phase 3A/3B/3C Base** | `f043b91..c501a45` / `23fc1f1` | **Committed & Verified** | PCSHPK v3 5-bit DirectHeap + per-table access-kind flags in unused `table_spans` byte 2 padding (zero binary growth, 36,800 entries); `matDirty` epoch/ping-pong fixes; `FaultLogRing` + `shared_mutex` + per-span Layer 3 `TableMemo` + `CpuReclaimEpoch` + RO-guard hot-sub-page re-arm (`UMA-HOTSUB-RO-01`) |
| **Phase 3B+ WC `MOVNTDQA` + CleanSpan/ShardWriteEpoch** | pending commit / `23fc1f1` | **Built, Tested & Live-Verified** | Unified SSE4.1 `MOVNTDQA` WC streaming reads/hashing (64 KiB WC hash `587.39->14.87 us` [39.5x], copy `90.54->6.28 us` [14.4x], `UMA-WC-STREAM-01`); per-shard `GpuWrittenResourceTracker` write epochs; widened `CleanSpanEntry`/`TableMemo`. GTA VI (`verify_verify_p3b-wc-movntdqa-150s`): **52 3D frames** (was 21), 3D avg **1,237 ms** (med 1,109 ms), Compute **678.99 us/d** (-49.7%), `tblUma` **315.3 us/d**, `matDirty` **48.2 us/d** (TARGET MET), `udResolve` **74.8 us/d**; 12/12 unit tests + 3/3 voxel demo modes (`pattern_bad=0`) |

### Target Metrics Progress (GTA VI 150s Live Telemetry)

| Metric | Wave 4 (`b4beb91`) | Prior (`xray-v3`) | Current (`wc-movntdqa`) | Stage Target | Status |
|---|---:|---:|---:|---:|---|
| 3D Frames Rendered | ~20 | 21 | **52** (`3d_extended_flow`) | - | +2.48x |
| 3D Frame Avg / Median | `4,020 ms` | `1,794 ms` | **`1,237 ms / 1,109 ms`** | - | -69.2% |
| `UMA Table Refresh` (`tblUma`) | `716 us/disp` | `535.4 us/disp` | **`315.3 us/disp`** | `<= 150 us/disp` | Next P0-1 (`ww=32.7s`, `lock=19.2s`) |
| `Descriptor Materialization` (`matDirty`) | `204 us/disp` | `6.8 us/disp` | **`48.2 us/disp`** | `<= 50 us/disp` | **ACHIEVED** |
| `User Data Resolve` (`udResolve`) | `162 us/disp` | `289.5 us/disp` | **`74.8 us/disp`** | `<= 50 us/disp` | Next P0-2 (`dir=17.8s`) |
| Compute Total CPU | `1,350 us/disp` | `1,179 us/disp` | **`678.99 us/disp`** | `<= 350 us/disp` | -49.7% (2.0x faster) |

---

## 2. Phase 1 Detailed Verification (`333a6dc`)

1. **Live GTA VI `0x800705B4` (`ERROR_TIMEOUT`) Fix**:
   - Added monotonic `HeldQueueHub::progressEpoch_` bumped on native submits (`queue_exec_present.cpp`), held-op dispatches (`queue_async_sync.cpp`), and successful `ScarlettCommandList::Close()` (`d3d12_xs_cmdlist_core.cpp`).
   - `HeldQueueHub::WaitForRetained` now uses a **5s no-progress idle timeout** (preserving genuine deadlock detection in `d3d12_xs_queue_sync_test`) extending up to a **60s hard ceiling** while other queues/threads make forward progress.
   - Live GTA VI verified surviving `16.6s`, `5.25s`, `5.15s`, `6.16s` frames with **0 `0x800705B4` timeouts**; full 150.0s completion (`crashed=False`, `exit=0`).
2. **Multi-Command-List & Cross-Queue UMA Buffer Coherency (`PendingUmaBufferUploadHub`)**:
   - Deferred `DEFAULT`-heap `CopyBufferRegion` staging into submit-time prologue command lists prepended before `native[0]`, with cross-queue upload fence waits (`WaitForCrossQueueUmaBufferUploads`) and teardown hooks.
   - Added `UMA-PROLOGUE-01` unit test in `test_binding_uma_coherency.cpp`.
   - Clean `xbox-voxel-demo` (`926e08a`): **6/6** `uma-heavy-stress` isolation matrix cases -> **0 errors**; `uma-heavy-stress`, `heavy-stress`, `uma-descriptor-churn` (`60/4`) all **0 errors**.

---

## 3. Phase 2 Isolated A/B Forensic Audit (`e6e4d29` + `bb9d940`)

Pack: `project/vicebox/runner/build/shader_candidate_precise_direct_heap_v2/shaders_rtx4070.pcshp` (`36,800` entries, `71/71` linked mesh).
- CS (`2,758`): `sfi0_heap=2,753` -> `title_direct=1,472` (`res_read=1,460`, `res_uav=41` [1.49%], `sampler=986`), `table_or_mem_only=1,281` (46.4%).
- PS (`16,480`): `res_uav=148` (0.9%), `table_or_mem_only=3,991`. VS (`2,192`) / MS (`13,178`): `res_uav=0`.

| Metric | Run A (`PRECISE_DIRECT_HEAP=0`) | Run B (`PRECISE_DIRECT_HEAP=1`) | Notes |
|---|---|---|---|
| Run outcome | Crashed at 129.7s (`0xC0000005`, 0 timeout) | **150.0s `timeout_ok`, `crashed=False`, `exit=0`** | Stable |
| Loading `matDirty` (`t=42-58s`) | `10,047 ms` | **`0 ms` (-100%!)** | Reached 3D gameplay 9.3s earlier |
| Heavy Frame 1 (`+12.3k` disp) `tblUma` | `6,109 ms` (`496 us/d`) | **`3,763 ms` (`306 us/d`, -38%)** | Before background ninja interference |
| Heavy Frame 2 (`+7.1k` disp) `tblUma` | `4,503 ms` (`637 us/d`) | **`3,648 ms` (`517 us/d`, -19%)** | Before background ninja interference |
| `RAW_DESC` `matDecode` / `matVisit` | `2,384,401` / `2,279,682` | **`1,387,695` (-41.8%) / `1,251,121` (-45.1%)** | Huge materialization cut |
| `TR_CLAMP` Indirect Batching | `sng=6,611`, `csOpen=360` | **`sng=187` (-97.2%), `csOpen=7,067` (19.6x)** | Huge indirect batching win |
| Loading `bindless(bufSrvs)` / `defSync` | `0` / `171.0 MB` | **`51,639` / `368.1 MB` (+198.5 MB BUG)** | **Real Phase 2 bug**: texture-only `ResourceHeap` triggered buffer bindless refresh |
| Heavy Frame 5+ (`t=89-149s`) | `~1,100 us/d`, WS `7.3-9.8 GB` | `1,700-3,713 us/d`, WS dropped `12.1->1.25 GB` | **Measurement artifact**: concurrent `ninja -j 16` ran `22:36-22:38` during Run B |

**Corrective Actions (Phase 2b)**:
1. Split `DirectHeapUsage` into 5 bits (`buffer_read`, `texture_read`, `buffer_uav`, `texture_uav`, `sampler_heap`) and gate `NeedsBindlessHeapUmaRefresh` strictly on `buffer_read || buffer_uav`.
2. Encode per-table access-kind flags (`CBV`, `BUFFER_SRV`, `TEXTURE_SRV`, `BUFFER_UAV`, `TEXTURE_UAV`, `DYNAMIC_SPAN`) in the existing unused padding byte 2 of `PCSHPK` `table_spans` (zero binary size growth, authorized by user).
3. Enforce strictly serial builds and benchmarks (zero background `ninja` during live GTA VI runs).

---

## 4. Consolidated Multi-Agent Prior Findings (Preserved from `AGENT00_AUDIT_AND_REPORTS.md`)

### Integrated in `e9b2244 -> b4beb91 -> ee051a2`
- **Agent 04 (Memory / Arena / WriteWatch)**: Fixed Arena Journal 100% failure (`ok=0 -> ok=2437, fail=0`), added 64-stripe RO-guard fault epochs, fixed dying-proxy registry race, added `GpuWrittenResourceTracker::ClearWrittenRange`.
- **Agent 06 (Xbox Voxel Demo, `926e08a`)**: Fixed 7 D3D12/GDKX legality bugs, isolated readback timing, added GPU timestamp queries, confirmed bit-exact CBV=0 repro; PC Debug Layer 7/7 modes 0 errors.
- **Agent 07 (Queue/Retire, `00dea87`)**: Pooled native command lists, split retire lock contention, coalesced non-decaying submits.
- **Agent 09 (XMem/Copy, `7a12a0c`)**: Widened private `MEM_WRITE_WATCH` coverage (WC/NC/ERW/placeholder/64K+), batched DirectStorage notifications, avoided premature copy L1 materialization.
- **Agent 11 (VRAM/Backing, `5aadb77`)**: Added `RelaxedFormatCasting` packed-HDR support (`aliasTwinCreated=59 -> 0`, `aliasTwinCopied=28,298 -> 0` on RTX 4070!), 12-family typeless promotion, fixed VRAM accounting.
- **Agent 12 (XG/Texture, `26255bf`)**: Fixed 3 GDKX 261000 3D XOR/mip-tail parity bugs, added SSE2/AVX2 256B micro-tile kernels (10x-679x speedup on XOR modes), verified 24.2M elements vs SDK.
- **Agent 13 (CPU ISA/Host, `96d9e72`)**: Register-direct SSE4a `INSERTQ` fast trampolines, first-fault `cmpxchg16b` patching, zero-copy `MappedPeFile` (`11.94 ms` on 114.6 MiB exe), `VirtualProtect` span batching.
- **Historical Cleanup (`c23c0a4`, `ee051a2`)**: Removed dead legacy UMA maps, `TargetedDirtyTable`, write-only epochs, uncalled helpers; unified format tables, SRV/UAV raw buffer range/alignment, and translated draw context prep.

### Remaining Open Items (Tracked for Phase 3 & Phase 4)
1. **Next P0-1 (`tblUma <= 150 us/d`)**: Eliminate WriteWatch syscall storm & `syncMutex` exclusive contention (`ww=32,729.63 ms` across `855,140` calls skipping `37.12M` clean pages with only `4,926` dirty, plus `lock=19,225.64 ms` on `1.31M` exclusive locks, plus `roLoop=7.15M`).
2. **Next P0-2 (`udResolve <= 50 us/d`)**: Cut `SyncDirectMirroredSlot` cost (`17,782.27 ms` across `789,094` calls, including `pend=10,338.31 ms` across `454,040` `matDecode`, `defTex=1,864.27 ms`, and `5,580 ms` non-pending sync overhead).
3. **Next P1 (134.46s `0x80000003` / `0x800705B4` + `lastFailHr=0x8007012B` + `resOom=2,717` + `slotMem=19.97s`)**:
   - Diagnose why `execLists failed=1 lastFailHr=0x8007012B` (`ERROR_PARTIAL_COPY`) occurred right before the 134.46s `0x80000003` crash (`RAX/RCX/RSI=0x800705B4`, `DeviceRemovedReason=S_OK`).
   - Diagnose `resOom=2,717` / `pressureDrainFailed=2,717` (capacity `262,144`, `peakUsed=261,881`, `freeRuns=978`, `peakLiveLeases=13,183`) and `slotMem=19,973.76 ms` (`execSlotUpload=8,087.42 ms`).
4. **Phase 4 (Cleanup, Cache Audit & Misc Cross-Module Fixes)**:
   - Remove temporary gated `uma_refresh_prof` / `ud_resolve_prof` QPC timers after targets are achieved.
   - Measure cache hit rates via stashed `cache_audit_probe.h` and prune zero-value redundant caches.
   - Apply remaining small cross-module fixes: `xmem/xmem_state.cpp` `GetLastError` save/restore in VEH, `xmem/xmem_physical.cpp` `BumpMappingGeneration` on free, `xgameruntime/xgr_system.cpp` affinity cache, `srv_backing_xcrdapi_notify.h` Pool A/B peer dedup, static sampler `MipLODBias` clamp `[-16.0, 15.99]`, stale `d3d12_xs_binding_audit.exe` & `project/_worktrees/` cleanup, `boxpcxs-runner` telemetry parser fixes, and `DEVELOPMENT_AUDIT.md` / `D3D12_INTEGRATION.md` updates.
