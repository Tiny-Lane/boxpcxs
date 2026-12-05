# Architecture

## Layering & Build Dependency Order

`build_all.ps1` compiles modules in strict bottom-up dependency order so clean builds succeed without pre-existing artifacts:

1. **Hosted runtime loader**: `host` (`boxpcxs-host.exe`, header-only dependency on `common/`; dynamically loads `d3d12_xs.dll` for prewarm modes).
2. **Foundation static libraries**: `cpu_isa_compat`, `audio_backend`.
3. **Storage, layout, and memory**: `xcrdapi`, `xg_xs`, `xmem` (links `cpu_isa_compat`).
4. **Graphics**: `d3d12_xs` (built and staged via `build_all.ps1`).
5. **Platform runtime & input**: `xgameruntime`, `gameinput`.
6. **Audio subsystem**: `acphal` -> `chad` -> `xapu` -> `xaudio2_9` (linking `audio_backend`; `chad`, `xapu`, and `xaudio2_9` align with `acphal` trace/bus contracts).
7. **Upscaler shim**: `amd_fidelityfx_xbox` (uses `common/scarlett_native_unwrap.h` and dynamically loads `third_party/fidelityfx/bin/amd_fidelityfx_dx12.dll`).

## Hosted runtime boundary

The host is an independently built executable, not an injected launcher.
Its versioned `BoxPcXsGetTitleModuleV1` and `BoxPcXsGetTitlePathV1` exports
supply the actual title module and source path to compatibility DLLs through
`common/runtime_context.h`.
Standalone executable launches have no host export and retain the OS main
module as their title. Hosted processes return null until the title is mapped
(and warm-only processes have no title image); the compatibility layer must not
patch or inspect the host image. `common/runtime_context.h` validates actual
`MEM_IMAGE` mappings and their declared extent so private allocations are never
treated as loaded modules.
The title is pinned for the lifetime of the process. Title-bound
initialization is retried after mapping; CPU ISA refresh updates the
image range without adding another exception handler.

The shared native-module loader lets Windows bind normal imports, relocate
images, register unwind metadata and allocate static TLS. DLLs use the
explicit `BoxPcXsTitleMainV1` entry ABI. Native x64 EXEs use a checked,
disposable derivative with its DLL characteristic set, loader entry cleared
and first TLS callback temporarily suppressed on disk together with its
relocation. The original executable remains unchanged. Signed, managed,
fixed-address and non-native images are not converted.

An EXE can encode static TLS loads assuming slot zero even though the
Windows DLL loader assigns another slot. `host/static_tls.cpp` recognizes
the canonical x64 TLS-array load in executable code sections and binds
it to the OS-assigned title slot using nearby leaf helpers, retaining
the original flags and register behavior. The image-local CRT index
then becomes zero relative to that adjusted array pointer. No host or
system DLL TLS index/array is changed. This specialized instruction
recognizer is not a general-purpose x86 decoder.

The title main thread uses the original PE stack reservation. After
binding, it delivers the deferred process-attach callbacks once before
CRT entry; a native host TLS callback forwards subsequent thread and
process detach events without restoring the suppressed on-disk callback
list. No second thread-creation interception or manual TLS allocator
is needed.

`host/title_identity.cpp` binds title-local module/path and no-argument
command-line queries without changing the host's PEB or native API results.
The context and helpers are process-lived. In `play-exe` mode the host
removes its temporary derivative on exit; in direct monitored execution
(`prepare-exe` / `run-prepared-exe`), the external runner owns exclusive
derivative creation and cleanup.
Fixtures and unit tests (`host_pe_test.exe`, `host_context_test.exe`,
`host_test_module.dll`, `host_test_title.exe`) exercise malformed/unsupported
PE rejection, checked image ranges, fixed-slot TLS, process/thread
attach/detach, CRT startup and exit propagation, unwind/exceptions, source
preservation, invalid-request rejection, and native DXGI/D3D12 initialization.
The direct monitored host launch now reaches 3D rendering on the test
title. Long-running rendering stability and complete Graphics PSO
prewarm remain unvalidated; the standalone launch remains available.

`boxpcxs-host.exe warm` (`BoxPcXsPrewarmComputeV1`) and
`boxpcxs-host.exe warm-gfx` (`BoxPcXsPrewarmGraphicsV1`) invoke the deployed
`d3d12_xs.dll` directly using the existing pack, native adapter selection,
sampler priming, and async PSO compiler. No title image, mapped drive, or
duplicate compiler is required, and the child returns success only after
compiler shutdown and native device release. Compute manifests are parsed by
`common/compute_warm_manifest.h` (at most 40 unique lowercase SHA-256
identities, one per line; validated in full before enqueueing tasks, with a
`.result` report emitted next to the manifest). Graphics workers replay
captured native fixed-function states (`warm_graphics_v1`). GPU driver-cache
identity follows the host executable rather than a standalone title process, so
driver-cache reuse is not shared across executables.

## D3D12 command execution

- The submit scheduler retains closed guest recordings until they reach the native queue.
  A value wait that follows a recorded write starts a new native segment. A sealed
  prefix owns its resources through replay and GPU retirement.
  Debug names and COM private data follow the logical list across native rotations and
  prefix splits. External native command-list unwrap pins expire on pass completion or
  reset so pooled Direct lists always split value-wait prefixes cleanly.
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

- Translated Compute and Graphics use `core/binding/descriptor_table_scan` for
  descriptor-table scanning and buffer refresh. Each snapshot carries its exact UMA scan window
  and SRV slot indices. A large guest table can resolve to a shorter span with a
  wider UMA scan window, so the scanner captures indices across the full 512-slot
  prefix. Graphics shares a fresh snapshot of a materialized bounded table with
  its texture, buffer and alias preparation. Mirror changes during texture
  preparation send the remaining consumers through their ordinary scans.
- Fast placeholder pools use a fixed 32-slot lock-free page bitmap. Pool overflow
  retains the same checked slow-path alias rules, while an atomic envelope keeps
  unrelated addresses out of `mappingLock`.
- Active physical views are indexed by backing section and section offset. Mapping
  and unmapping helpers maintain this index with the VA-keyed mapping table, and
  DirectStorage write notifications visit only views intersecting their section
  ranges before coalescing contiguous guest VA ranges.
- The UMA and page-directory paths retain direct mappings as authoritative,
  validate physical identities across remaps, and use write-watch or guarded CPU
  page observations (lock-free `FaultLogRing`, per-span `TableMemo`,
  `CpuReclaimEpoch`, RO-guard hot-sub-page re-arm, and SSE4.1 `MOVNTDQA`
  write-combined reads) before reusing mirrored data. Multi-command-list and
  cross-queue UMA buffer uploads stage into submit-time prologue lists
  (`PendingUmaBufferUploadHub`).
- Post-compute GPU buffer alias propagation enumerates distinct overlapping
  native backings, including large spans (using the registry's canonical entries
  for wide VA searches). GPU copies are clipped to the overlapping resource
  extents; neither the number of aliases nor the source buffer size is a
  correctness cutoff. CPU readback retains its separate bounded policy. Alias
  lookup caches are invalidated by registry and XMem mapping generations.
  `TestPhase26RootRefreshAndOverlappingBufferAliases` covers 12 targets, distant
  registered views, and GPU readback in both parent-to-child and reverse directions.
- Published UMA root-pool entries keep an immutable native resource reference.
  Retirement marks the entry evicted and gives the retired queue a separate COM
  reference, so concurrent readers holding the entry can safely finish resolving
  it. `TestRootPoolConcurrentRetirement` exercises lookup under eviction pressure.

## Shared Contracts (`common/`)

- **`common/title_hooks_abi.h`**: Versioned C ABI (`kBoxPcXsTitleHooksAbiVersion = 1`) decoupling generic runtime DLLs from title-specific in-memory patches.
  - `BoxPcXsCpuIsaHostApiV1`: generic descriptor-driven leaf replacement, byte-site patching, and SSE4a trampoline installation in `cpu_isa_compat`.
  - `BoxPcXsXMemHostApiV1`: pool base queries, audit ring recording, and trace emission for optional title probes.
  - `BoxPcXsFfxHostApiV1` / `BoxPcXsFfxTitleHooksV1`: delegates title-specific upscaler gates, RT pool sizing, and internal render-resolution globals to a registered hook provider.
  - `queryStreamingPageGlobals`: optional callback used by `d3d12_xs` (`scarlett_memory_domains.cpp`) to locate title streaming-page table globals without hardcoding RVAs in `boxpcxs`.
  - **Loader-lock safety**: `BoxPcXsLoadTitleHooksFromEnv()` must never run inside `DllMain`. `xmem.dll` triggers lazy one-time loading on the first non-`DllMain` allocation/query call and forwards the FFX hook table to `amd_fidelityfx_loader_xbox.dll!PcCompatFfxRegisterTitleHooks` when loaded.
- **`common/scarlett_native_unwrap.h`**: COM unwrap IIDs (`kScarlettNativeDeviceUnwrapIid`, `kScarlettNativeCommandListUnwrapIid`, `kScarlettNativeResourceUnwrapIid`) and `IScarlettExternalPassNotifier` shared between `d3d12_xs` and `amd_fidelityfx_xbox`.
- **`common/pc_compat_config.h`**: Console profile (`XSX` / `XSS`), canonical upscaler overrides (`PC_COMPAT_UPSCALER_MODE` / `PC_COMPAT_UPSCALER_QUALITY`), and runtime INI configuration helpers shared across `xmem`, `xgameruntime`, `amd_fidelityfx_xbox`, and `d3d12_xs`.
- **`common/runtime_context.h`**: distinguishes process identity and actual title mapping, centralizes checked PE image ranges, and defines the host query ABI.
- **`common/rdna2_layout_core.h`**: single authoritative RDNA2 texture layout, GF(2) XOR addressing/inverse, mip-chain planner, and zero-allocation CPU tile/detile core shared by `xg_xs` and `d3d12_xs`.
- **`common/system_profile_hooks.h`** handles the title image's console mode and memory reporting imports. A statically imported `xmem` installs the hooks during loader attach when the title is available; otherwise initialization is deferred. `xgameruntime` installs them in processes without `xmem`.

## Engineering Invariants

- **Strict separation**: No title-specific RVAs, binary hashes, executable names, or package IDs in runtime code.
- **Zero static graphics/compiler imports**: Runtime shims must not statically link `d3d12.lib`, `d3dcompiler_47.lib`, or `amd_fidelityfx_dx12.dll`; load native dependencies dynamically.
- **Code hygiene**: C/C++ headers and sources use strict 7-bit ASCII and build under MSVC `/W4 /WX` with C++20.
- **Build tooling**: PowerShell 7 (`pwsh`) + Ninja/MSVC incremental builds only; no `.cmd`/`.bat` wrappers.
- **Self-contained third-party dependencies** reside under `third_party/`, including `libdeflate`, `fast_inflate`, `fidelityfx`, `imgui`, and `opus`.
