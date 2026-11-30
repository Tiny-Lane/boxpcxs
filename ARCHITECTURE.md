# Architecture

## Layering & Build Dependency Order

`build_all.ps1` compiles modules in strict bottom-up dependency order so clean builds succeed without pre-existing artifacts:

1. **Foundation static libraries**: `cpu_isa_compat`, `audio_backend`.
2. **Storage, layout, and memory**: `xcrdapi`, `xg_xs`, `xmem` (links `cpu_isa_compat`).
3. **Graphics**. Build and stage `d3d12_xs` with `build_all.ps1`.
4. **Platform runtime & input**: `xgameruntime`, `gameinput`.
5. **Audio subsystem**: `acphal` -> `chad` -> `xapu` -> `xaudio2_9` (linking `audio_backend`; `chad`, `xapu`, and `xaudio2_9` align with `acphal` trace/bus contracts).
6. **Upscaler shim**: `amd_fidelityfx_xbox` (uses `common/scarlett_native_unwrap.h` and dynamically loads `third_party/fidelityfx/bin/amd_fidelityfx_dx12.dll`).

## D3D12 command execution

- The submit scheduler retains closed guest recordings until they reach the native queue.
  A value wait that follows a recorded write starts a new native segment. A sealed
  prefix owns its resources through replay and GPU retirement.
  Debug names follow the logical list across native rotations. Direct and Copy
  recordings with a pinned native identity retain their whole-list waits.
- Directory uploads and pre-readback snapshots restore buffer state to COMMON
  before the first guest list. These lists share a native ExecuteCommandLists call.
  Guest lists and post-readback snapshots keep separate calls where they rely on
  implicit buffer decay. A single retirement point can cover multiple calls.
- Cross-queue GPU ordering references the producer queue's native retirement
  point. Deferred writes and readbacks publish through their own completion
  timeline after the GPU point retires.
- Phase profiling emits bounded `frame_execution` samples between 3D presents.
  Per-queue fields report native calls, fenced batches, and batches observed
  after tracked native work had drained. These are enqueue-side observations.

## XMem physical mappings and UMA

- Fast placeholder pools use a fixed 32-slot lock-free page bitmap. Pool overflow
  retains the same checked slow-path alias rules, while an atomic envelope keeps
  unrelated addresses out of `mappingLock`.
- Active physical views are indexed by backing section and section offset. Mapping
  and unmapping helpers maintain this index with the VA-keyed mapping table, and
  DirectStorage write notifications visit only views intersecting their section
  ranges before coalescing contiguous guest VA ranges.
- The UMA and page-directory paths retain direct mappings as authoritative,
  validate physical identities across remaps, and use write-watch or guarded CPU
  page observations before reusing mirrored data.

## Shared Contracts (`common/`)

- **`common/title_hooks_abi.h`**: Versioned C ABI (`kBoxPcXsTitleHooksAbiVersion = 1`) decoupling generic runtime DLLs from title-specific in-memory patches.
  - `BoxPcXsCpuIsaHostApiV1`: generic descriptor-driven leaf replacement, byte-site patching, and SSE4a trampoline installation in `cpu_isa_compat`.
  - `BoxPcXsXMemHostApiV1`: pool base queries, audit ring recording, and trace emission for optional title probes.
  - `BoxPcXsFfxHostApiV1` / `BoxPcXsFfxTitleHooksV1`: delegates title-specific upscaler gates, RT pool sizing, and internal render-resolution globals to a registered hook provider.
  - `queryStreamingPageGlobals`: optional callback used by `d3d12_xs` (`scarlett_memory_domains.cpp`) to locate title streaming-page table globals without hardcoding RVAs in `boxpcxs`.
  - **Loader-lock safety**: `BoxPcXsLoadTitleHooksFromEnv()` must never run inside `DllMain`. `xmem.dll` triggers lazy one-time loading on the first non-`DllMain` allocation/query call and forwards the FFX hook table to `amd_fidelityfx_loader_xbox.dll!PcCompatFfxRegisterTitleHooks` when loaded.
- **`common/scarlett_native_unwrap.h`**: COM unwrap IIDs (`kScarlettNativeDeviceUnwrapIid`, `kScarlettNativeCommandListUnwrapIid`, `kScarlettNativeResourceUnwrapIid`) and `IScarlettExternalPassNotifier` shared between `d3d12_xs` and `amd_fidelityfx_xbox`.
- **`common/pc_compat_config.h`**: Console profile (`XSX` / `XSS`) and runtime INI configuration helpers shared across `xmem`, `xgameruntime`, `amd_fidelityfx_xbox`, and `d3d12_xs`.
- **`common/system_profile_hooks.h`** handles the main executable's console mode and memory reporting imports. A statically imported `xmem` installs the hooks before the executable entry point. `xgameruntime` installs them in processes without `xmem`.

## Engineering Invariants

- **Strict separation**: No title-specific RVAs, binary hashes, executable names, or package IDs in runtime code.
- **Zero static graphics/compiler imports**: Runtime shims must not statically link `d3d12.lib`, `d3dcompiler_47.lib`, or `amd_fidelityfx_dx12.dll`; load native dependencies dynamically.
- **Code hygiene**: C/C++ headers and sources use strict 7-bit ASCII and build under MSVC `/W4 /WX` with C++20.
- **Build tooling**: PowerShell 7 (`pwsh`) + Ninja/MSVC incremental builds only; no `.cmd`/`.bat` wrappers.
- **Self-contained third-party dependencies** reside under `third_party/`, including `libdeflate`, `fast_inflate`, `fidelityfx`, `imgui`, and `opus`.
