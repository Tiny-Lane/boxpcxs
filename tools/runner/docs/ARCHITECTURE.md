# BoxPCXS Runner Architecture

`boxpcxs/tools/runner` launches workloads, collects telemetry and verifies results for [boxpcxs](https://github.com/Tiny-Lane/boxpcxs).

## Repository Boundaries & Dependency Direction

Dependency direction is strictly one-way:

```text
Title Adapter Repo (manifest + title hooks + scenarios/caches)
    -> boxpcxs/tools/runner (launch, monitor, collect, validate, report)
        -> boxpcxs (generic Xbox Series X|S -> PC native runtime DLLs + host)
```

| Component | Scope |
| --- | --- |
| BoxPCXS runtime | Generic runtime DLLs, host and internal tests. Runtime code has no runner or title dependencies. |
| `boxpcxs/tools/runner` | Generic CLI, mapped launcher, diagnostics, collectors, validation and reporting. The desktop GUI in `boxpcxs/tools/launcher` calls the same mapped script. |
| Game / Benchmark Repo (e.g. `xbox-voxel-demo`) | Pure game/workload source code, shaders, asset generation, and optional structured `result.json` output. |
| Title Adapter Repo (e.g. `xbox-voxel-demo-runner`, `vicebox`) | Declarative `runner-manifest.json`, optional `BoxPcXsTitleHooksV1` DLL, title-specific INI/scenario schedules and local gitignored caches/results. |

## Target Kinds (`schemas/manifest.v1.json`)

1. **`active_demo`** emits structured checks and image evidence. The host evaluates native shader support during PSO creation. Use `-SkipHost` for a PC-only control. Omitted stages cannot establish visual parity.
2. **`mapped_title`** stages a read-only layout on a temporary drive. Use `-Action play`, `launch`, `test` or `analyze`. Native pipeline caching is controlled by the runtime.
3. **`passive_title`**: Custom launch commands or scripts orchestrated by `passive/playtest.py` and `passive/telemetry_analysis.py` without requiring any in-game test IPC.

## Verification & Isolation Invariants

- **Read-only previews** use `-DryRun` to inspect the launch plan without staging or running a target.
- **Isolated runs**: Active benchmarks copy required runtime binaries into a fresh per-run directory and record SHA-256 hashes, Git revision/dirty state, console profile, and runtime switches; they never overwrite `boxpcxs/bin`.
- **No false passes**: Non-zero exit codes, timeouts, missing `result.json`, mismatched scenario/dispatch/present counts, or any non-zero GPU check fail the run. Pixel comparison supplements exact GPU readback validation and never replaces it.
- **Profile defaults** for active demos are listed in the [Runner README](../README.md#active-demo-profile-defaults). Check explicit overrides and the recorded environment before comparing performance.
- **Read-only title preservation**: `mapped/launch_mapped.ps1` symlinks immutable game archives onto a temporary drive letter, keeps caches/logs in an isolated staging/work directory, and cleans up the drive mapping on exit.
- **Mapped session shutdown**: `launch_diag` sends `WM_CLOSE` to windows owned by the monitored title after a Stop request. It can terminate that process after a fifteen-second grace period. With a debugger attached, it drains and acknowledges exit events and waits up to 30 seconds for the process handle to signal before handing staging cleanup back to PowerShell; the no-debugger branch waits for the process handle with the same 30-second bound.

## Runtime Telemetry

Active and Passive capture snapshots in `telemetry_timeline.jsonl` with `elapsed_ms`, `source`, and the runtime's `text`. Passive includes the phase for segment reports. `process_memory_timeline.jsonl` uses `elapsed_ms`, the sampled `pid`, and memory counters in bytes. Report readers accept archived timelines with the older file names or pre-parsed snapshots and MiB samples.

`collectors/telemetry_fields.py` decodes the runtime text for both report workflows. Active reports retain their dot-separated telemetry fields for existing baselines. The native diagnostic summary uses `frame_stats_all`, `cmdlist_counters` and `recording_workload` from the runtime telemetry file for cumulative graphics counts.

Active reports track `pc`, `xbox-cold` and `xbox-warm`. Passive reports expose `pso_pipeline_telemetry` directly, including cache hits, misses and coalesced requests. The independent `recording_workload` section counts recorded graphics and compute work even when no pipeline library statistics are available.

## Onboarding a New Title

1. Create a title adapter repository containing `runner-manifest.json` conforming to `schemas/manifest.v1.json`.
2. Add an optional `title_hooks/` DLL exporting `BoxPcXsGetTitleHooksV1` (`boxpcxs/common/title_hooks_abi.h`) only when the title needs runtime hot-patches or diagnostic probes.
3. Run `pwsh -NoProfile -File ../boxpcxs/tools/runner/run.ps1 -Manifest ./runner-manifest.json -Action test` for supported targets.
