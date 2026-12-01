# Architecture

## Layering & Build Dependency Order

`build_all.ps1` compiles modules in strict bottom-up dependency order so clean builds succeed without pre-existing artifacts:

1. **Foundation static libraries**: `cpu_isa_compat`, `audio_backend`.
2. **Storage, layout, and memory**: `xcrdapi`, `xg_xs`, `xmem` (links `cpu_isa_compat`).
3. **Graphics**. Build and stage `d3d12_xs` with `build_all.ps1`.
4. **Platform runtime & input**: `xgameruntime`, `gameinput`.
5. **Audio subsystem**: `acphal` -> `chad` -> `xapu` -> `xaudio2_9` (linking `audio_backend`; `chad`, `xapu`, and `xaudio2_9` align with `acphal` trace/bus contracts).
6. **Upscaler shim**: `amd_fidelityfx_xbox` (uses `common/scarlett_native_unwrap.h` and dynamically loads `third_party/fidelityfx/bin/amd_fidelityfx_dx12.dll`).

## Hosted runtime boundary

The host is an independently built executable, not an injected launcher.
Its versioned `BoxPcXsGetTitleModuleV1` export supplies the actual title
module to compatibility DLLs through `common/runtime_context.h`.
Standalone executable launches have no host export and retain the OS main
module as their title. Hosted processes return null until the title is
mapped; the compatibility layer must not patch or inspect the host image.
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

`BoxPcXsGetTitlePathV1` supplies the source path, and
`host/title_identity.cpp` binds title-local module/path and no-argument
command-line queries without changing the host's PEB or native API results.
The context and helpers are process-lived. The supervisor (or the external
diagnostic runner in direct execution mode) owns derivative cleanup.
Fixtures exercise fixed-slot TLS, process/thread attach/detach, CRT,
exceptions, source preservation and actual DXGI/D3D12 device creation.
The direct monitored host launch now reaches 3D rendering on the test
title. Long-running rendering stability and complete Graphics PSO
prewarm remain unvalidated; the standalone launch remains available.

`boxpcxs-host.exe warm` invokes `BoxPcXsPrewarmComputeV1` from the deployed
D3D12 compatibility DLL. This uses the existing pack, native adapter
selection, sampler priming and async Compute PSO compiler. No title image,
mapped drive or duplicate compiler is required. The child returns success
only after compiler shutdown and native device release. The shared
`common/compute_warm_manifest.h` parser accepts at most 40 unique lowercase
Compute identities, validates the entire input before enqueueing tasks,
and rejects malformed, oversized, or duplicate entries. The runtime
context validates actual `MEM_IMAGE` mappings and their declared extent;
private allocations are not treated as loaded modules. Driver-cache
identity follows this executable, not the current standalone game process.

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
- **`common/runtime_context.h`**: distinguishes process identity and actual title mapping, centralizes checked PE image ranges, and defines the host query ABI.
- **`common/system_profile_hooks.h`** handles the title image's console mode and memory reporting imports. A statically imported `xmem` installs the hooks during loader attach when the title is available; otherwise initialization is deferred. `xgameruntime` installs them in processes without `xmem`.

## Engineering Invariants

- **Strict separation**: No title-specific RVAs, binary hashes, executable names, or package IDs in runtime code.
- **Zero static graphics/compiler imports**: Runtime shims must not statically link `d3d12.lib`, `d3dcompiler_47.lib`, or `amd_fidelityfx_dx12.dll`; load native dependencies dynamically.
- **Code hygiene**: C/C++ headers and sources use strict 7-bit ASCII and build under MSVC `/W4 /WX` with C++20.
- **Build tooling**: PowerShell 7 (`pwsh`) + Ninja/MSVC incremental builds only; no `.cmd`/`.bat` wrappers.
- **Self-contained third-party dependencies** reside under `third_party/`, including `libdeflate`, `fast_inflate`, `fidelityfx`, `imgui`, and `opus`.
