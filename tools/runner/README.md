# BoxPCXS Runner

Unified, target-agnostic runner, diagnostic launcher, and automated test framework for [BoxPCXS](https://github.com/Tiny-Lane/boxpcxs). Targets supply only a declarative `runner-manifest.json`, optional title hooks, and target-specific scenarios/caches.

## Architecture & Entry Points

- `run.ps1` -- single entry point supporting `-Action test | launch | play | analyze` across `active_demo`, `mapped_title`, and `passive_title` manifests.
- `mapped/launch_mapped.ps1` -- generic manifest-driven GDKX mapped-package runner (stages a read-only layout onto a temporary subst drive, applies compatibility DLLs, title hooks, and INI configuration, optional `-NativeHost`, `-Playable` profile, named presets, and `-DryRun`).

For manual performance runs, use `run.ps1 -Action play -TimeoutSeconds 0 -NoDebugger -NoDebugLayer -NoTrace -TelemetryPath <file>` with the title manifest. An explicit zero lets the process run until it exits. Omitting the timeout uses the configured default. The mapped runner waits for process exit before cleaning up the package.

Use `run.ps1 -PhaseProfile` or `passive/playtest.py --phase-profile` for a separate diagnostic run with per-stage D3D12 timing. The playtest report shows the instrumentation state observed in runtime telemetry. Keep phase timing off for baseline acceptance runs.

- `diag/build.ps1` incrementally builds `diag/build/launch_diag.exe` and its PDB using Ninja and the selected BoxPCXS headers. `-Clean` rebuilds the diagnostic outputs and `-BoxPcXsRoot` selects a checkout outside the standard sibling layout.
- `passive/playtest.py` -- automated playtest orchestrator with Win32 window discovery, PrintWindow capture, process-memory sampling, scheduled live input, and `--manifest` / `--analyze-only` support.
- `passive/telemetry_analysis.py` -- parses BoxPCXS telemetry timelines and produces structured reports (exec-list subphases, VRAM peak/steady, descriptor pool, UMA/material stats, indirect clamp batching, FSR Xbox counters, phase profile).
- `runner/`, `collectors/`, `validators/`, `reports/`, `schemas/` -- process isolation, manifest `env_map` binding, structured result & BMP pixel validation, Markdown/JSON reporting, and baseline comparison.

## Manifest Contract (`schemas/manifest.v1.json`)

- **`active_demo`** declares executables, optional build commands, environment mappings, modes and validation. The Xbox stage uses the runtime shader frontend and reports PSO failures for unsupported programs.
- **`mapped_title`**: declares `mapped` (`game_root`, `layout_glob`, `target_exe`, `archive_extensions`, `extra_entries`, `subst_drive`, `package_id`, `title_hooks_dll`, `config_ini`, `default_pso_cache_dir`, `default_bcpack_cache_dir`, `presets`) and optional `passive` playtest defaults (`scenario`, `window_title`, `window_class`, `duration_seconds`). Presets can select a native `pso_cache_dir`.
- **`passive_title`**: declares custom `passive.launch_script` or `passive.launch_command` alongside optional scenario and telemetry metadata.

The desktop launcher accepts `BOXPCXS_TITLE_ROOT` pointing at the directory containing a mapped title manifest. Otherwise it looks for an enclosing adapter or a unique mapped adapter beside the compatibility checkout or under `project/`. When several adapters share a directory, select one explicitly. `BOXPCXS_RUNNER_ROOT` can select a runner containing `mapped/launch_mapped.ps1`.

Omit `mapped.subst_drive` to reuse an existing mapping to this stage or select the first free drive letter from `G:` through `Z:`. The mapped runner checks the target again under the stage lock before removing a stale mapping. An explicit drive letter takes precedence.

`mapped.timeout_ms` and `mapped.playable_timeout_ms` accept 0 through 2,147,483,647 milliseconds. Zero disables the deadline. For play sessions, an explicit `-TimeoutSeconds` overrides the Launcher INI `runTimeout` value. Set `runTimeout=default` to use the selected manifest or the 600-second fallback. A value such as `1800s` also survives a GUI settings save.

Use `mapped.default_bcpack_cache_dir` for a title-owned persistent BCPack
cache. Relative manifest paths resolve against the manifest directory. An
explicit absolute `PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR` in the caller's
environment takes precedence. Set `PC_COMPAT_XCRDAPI_BCPACK_CACHE=0` to
disable caching for a run. Passive playtests of mapped titles use the same
launcher and manifest.

## Profiles

| Profile | Phase Profile | Shader Audit | XMem Audit | Trace | D3D12 Debug |
| --- | :---: | :---: | :---: | :---: | :---: |
| `Release` | 0 | 0 | 0 | 0 | 0 |
| `Performance` | 1 | 0 | 0 | 0 | 0 |
| `Diagnostic` | 1 | 1 | 1 | 0 | 0 |
| `Debug` | 1 | 1 | 1 | 0 | 1 |

Mapped titles can collect frame telemetry during ordinary play. Set
`PC_COMPAT_D3D12_PHASE_PROFILE=1` for CPU phase timings or
`PC_COMPAT_D3D12_DRED=1` to force Windows device-removal diagnostics.

## Usage

```powershell
# Run framework regression tests
python -m unittest discover -s tests -v

# Build the diagnostic launcher
pwsh -NoProfile -File diag/build.ps1

# Run an active demo benchmark / validation suite
pwsh -NoProfile -File run.ps1 -Manifest ../xbox-voxel-demo-runner/runner-manifest.json -SkipHost -Mode uma-heavy-stress -Profile Performance

# Launch or play a mapped GDKX title from its runner-manifest.json
pwsh -NoProfile -File run.ps1 -Manifest path/to/runner-manifest.json -Action play
pwsh -NoProfile -File run.ps1 -Manifest path/to/runner-manifest.json -Action launch -NativeHost -TimeoutSeconds 150

# Run automated playtest or read-only telemetry analysis for a mapped/passive title
pwsh -NoProfile -File run.ps1 -Manifest path/to/runner-manifest.json -Action test -NativeHost -Duration 150
pwsh -NoProfile -File run.ps1 -Manifest path/to/runner-manifest.json -Action analyze -AnalyzeDir path/to/verify_dir

```

Only runtime-native PSO caches are supported. Use `-SkipHost` for a PC-only run. Only a successful host run establishes guest coverage.
### Isolated visual runtime check

Run the read-only check against an explicit private component folder:

```powershell
pwsh -NoProfile -File run.ps1 -VisualStartup -Action launch -DryRun -RuntimeBin F:\BoxPCXS-Visual-Startup-YYYYMMDD-HHMMSS-8hex
```

A dry run does not read an application or manifest, load a DLL, or copy files.
It reports missing standard compatibility DLLs (exit code 2). Exit code 0
only means the expected file names are present.

To run the reviewed, project-owned startup smoke module:

```powershell
pwsh -NoProfile -File run.ps1 -VisualStartup -Action launch -RuntimeBin F:\BoxPCXS-Visual-Startup-YYYYMMDD-HHMMSS-8hex -VisualModule C:\reviewed-build\boxpcxs-owned-startup-smoke.dll
```

The module and its sibling build seal must match this runner's reviewed hashes.
The runner verifies the complete compatibility bundle, copies only the approved
module into a fresh private run directory, and calls the stock host's
`play-module` entry. Each run has separate
saves, logs, caches, and temporary directories. The private run directory contains
the child logs and its actual exit receipt. This validates normal startup of the
owned module; it does not launch a game, accept arbitrary modules, or use a mapped
package, title hooks, or presets.

## Further Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) -- multi-repo boundaries, manifest contract, verification rules, and target onboarding

## Companion Repositories

- [Tiny-Lane/boxpcxs](https://github.com/Tiny-Lane/boxpcxs) -- generic C++20 Xbox Series X|S (Scarlett / GDKX) to Windows x64 runtime compatibility layer
- [Tiny-Lane/xbox-voxel-demo](https://github.com/Tiny-Lane/xbox-voxel-demo) -- pure Windows/Xbox Scarlett deterministic 3D voxel workload and stress benchmark
- [Tiny-Lane/xbox-voxel-demo-runner](https://github.com/Tiny-Lane/xbox-voxel-demo-runner) -- declarative `runner-manifest.json` and cooperative `BoxPcXsTitleHooksV1` adapter for `xbox-voxel-demo`
- [Tiny-Lane/vicebox](https://github.com/Tiny-Lane/vicebox) -- Americas (`game_scarlett_master.exe` v1.0.2.1) runtime hooks (`BoxPcXsTitleHooksV1`), WPF launcher GUI, and title manifest
