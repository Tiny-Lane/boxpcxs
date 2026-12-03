# Native versus compatibility-layer demo overhead — 2026-12-04

Scope: offscreen Xbox Voxel Demo only. Target 16586af78df1, Performance profile, XSS, 120 frames (114 measured), four dispatches, no present, 250ms memory sampling, memory audit disabled. Native PC uses native resources; Xbox UMA modes exercise actual UMA/tiled backing, so this is an end-to-end comparison of the same logical workload, not an isolated API microbenchmark.

## Baseline (9c93896)

| Mode | PC private MiB | Xbox cold private MiB | Xbox warm private MiB | PC median ms | Xbox warm median ms |
|---|---:|---:|---:|---:|---:|
| standard |107.6|329.1|274.0|0.480|0.795|
| uma-tiled |105.8|383.7|332.9|0.458|0.880|
| uma-heavy-stress (median of 3) |147.3|696.7|617.0|1.388|8.778|

Heavy workload PC record avg 0.655ms, Xbox warm 7.250ms; warm submit 2.037ms. Representative telemetry interval: 10309 SRV writes (332.59ms cumulative), 3448 dedup; 1500 compute dispatches (135.23ms), UD resolve 66.91ms, table UMA 37.94ms, native recording 2.03ms. Timings may overlap across workers and are not additive wall time. UMA refresh 7144 calls, 30 default uploads totaling 1.64MiB, 5340 table scans. Arena zero. DXGI local/nonlocal 106.6/126.9MiB; dynamic descriptor pool 524288 slots with zero peak use. These are distinct accounting domains, not summable against process commit.

## Change e27a75f

CPU mirror record store formerly allocated 16384 shared_ptr records, generations and keys per touched shard, across 64 shards. Maximum old index capacity 1048576, about 148MiB of initialized storage at 148 bytes/slot. Now vector of records grows geometrically on demand, capped at original shard capacity. IDs remain indices; generation and eviction checks preserved; intrusive free chain avoids allocations during recycle and allocation-failure rollback. Regression creates 2048 distinct SRVs, checks lookup and stale token rejection through growth and reuse; allocated capacity 3072 and unchanged after recycling. All 14 D3D12 test executables passed.

## Retest

| Mode | Xbox cold private MiB | Xbox warm private MiB | Xbox warm median ms |
|---|---:|---:|---:|
| standard (1 run) |296.2|257.2|0.842|
| uma-tiled (1 run) |348.8|300.5|0.879|
| uma-heavy-stress (median of 5 successful pairs) |566.1|486.7|9.066|

Heavy successful warm memory values 484.0, 489.1, 486.7, 484.7, 509.2 MiB; warm frame medians 9.010, 9.066, 9.139, 8.938, 9.068ms. Memory reduction 130.3MiB warm (21.1%), 130.6MiB cold (18.7%). No demonstrated frame-time improvement; warm median 9.066 vs 8.778ms (+3.3%). Warm record median 7.505ms. Warm P95 median 11.984ms vs 11.935ms. PC heavy hashes f782304b41499886; Xbox cold/warm hashes 2631efc342dc3806, pattern_bad=0 throughout. Standard/tiled Xbox hash 8792897dda8cc3e6 unchanged. These are same-path before/after checks, not native pixel equality.

One of six heavy warm runs completed all 120 frames with expected hash then exited 0xC0000005. Remaining five pairs and both other modes exited 0. No matching crash event was available. Historical pre-change run at 6f48fa4 also records 0xC0000005 (different 12-frame run, zero completed frames); cause of new exit failure remains open. No claim of fully resolved teardown stability.

## Evidence

Runner results directory: xbox-voxel-demo-runner/results/. Baseline heavy: 20261204-022719-969-r1, 20261204-022728-039-r2, 20261204-022735-802-r3; standard 20261204-022936-140; tiled 20261204-022941-473. Retest: 20261204-023724-772-r1 (exit failure), 20261204-023732-898-r2, 20261204-023740-690-r3, 20261204-023822-397-r1, 20261204-023830-475-r2, 20261204-023838-264-r3; standard 20261204-023900-337; tiled 20261204-023905-828.

## Remaining priorities

1. Descriptor writes and translated command recording: profile per-stage CPU costs, exact redundant descriptor update elimination, UD resolution/table scan reuse only when invalidation and alias correctness are proven.
2. Attribute remaining private commit, especially idle descriptor-pool allocation, directory shadow, fixed-size native heaps and retained upload resources. Do not shrink fixed shader ABI ranges or disable slot memory/BVH semantics merely to improve demo metrics.
3. Capture stack on intermittent teardown AV; keep reporting failed runs separately.
4. Use same offscreen workloads, hashes and repeated native comparisons before accepting further optimizations. No game process was launched.
