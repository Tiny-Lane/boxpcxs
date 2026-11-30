# D3D12 integration

`d3d12_xs` translates Scarlett graphics commands, descriptor bindings and resource layouts for desktop D3D12. It loads translated shader bytecode from a compatible PCSH pack.

## Build and staging

```powershell
pwsh -NoProfile -File ./build_all.ps1 -Modules d3d12_xs -Deploy -SkipTests -Jobs 6
```

The Ninja build checks that the DLL has no static imports on D3D12, D3DCompiler or the FidelityFX provider. The `-Deploy` flag stages the DLL in `bin/`. Title runners supply their shader pack through `PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK`.

Without `-SkipTests`, `d3d12_xs/build.ps1` and `build_all.ps1` build and run
`d3d12_xs_test.exe` (`d3d12_xs/test.cpp`) to verify exports and runtime
behavior.

## Pipeline creation

Graphics and compute pipeline creation use desktop-compatible bytecode or a
matching PCSH translation. A deferred translation retains the title PSO identity
and its compile request. The recorder starts graphics compilation when a PSO
and its matching root signature are bound. It uses the native pipeline once
compilation completes.

A full Scarlett compute descriptor with unsupported shader bytecode retains a
title PSO identity while a PCSH pack is loaded. Direct and indirect dispatches
skip that identity and report the missing translation. A compute cache record
without recoverable shader bytecode returns unsupported so the title can retry
with the full descriptor.

Demanded compute dispatches default to strict PSO resolution: an in-flight
compile is promoted and can wait up to 30 seconds per demand independently of
the frame budget. A timeout or compilation failure is reported as a recording
failure instead of silently dropping a pending producer. For diagnostic runs,
`PC_COMPAT_D3D12_COMPUTE_PSO_STRICT=0` restores budget-limited waiting and
`PC_COMPAT_D3D12_LAZY_COMPUTE_ASYNC=1` explicitly permits asynchronous misses.
Direct and indirect compute demands share the same registry resolution and
publication path. Direct and indirect graphics commands also share the same
pipeline selection path. Screen-pass priority remains heuristic: an actual
screen-pass demand can wait an additional five seconds independently of the
normal frame budget. If the base overlay remains unavailable, recording fails
with the timeout or terminal compiler HRESULT. Ordinary graphics remains
budget-limited; there is no separate grace counter. This does not guarantee
that all one-time graphics producers execute. Graphics lazy submission uses a
single status-returning callback and attempt token; duplicate or stale failure
notifications cannot reset a newer attempt, and terminal failures wake waiters.

All PCSH record consumers validate the record stage, source SHA-256, DXBC hash,
feature mask, target flags and both view-heap layout fields before preparing a
translated pipeline. The pack's index and payload must not overlap, and the
index must be strictly ordered by stage and SHA-256. Unknown feature bits and
unknown target flags are rejected. User-data indices must be inside the declared
constant block. These checks establish consistency of the cache metadata, not
semantic equivalence of the translated shader or host WaveOps compatibility.
The GPU-independent `d3d12_xs_pcsh_contract_test.exe` smoke test constructs
structural fixtures for these checks and tests compute resource classification.

Graphics templates are cached by device and shader pair. Concurrent cold
creation is serialized within a cache shard to avoid duplicate Root Signature
creation and DXIL reads. Different shader pairs with identical root layouts are
not yet interned together. The compiler samples Windows available commit at
250ms intervals: background prewarm pauses under low headroom, and worker
concurrency for heavy foreground compute is limited to one until headroom
recovers. This is a worker admission policy, not a hard allocation quota.

Translated compute resource-access classification lives in
`translated/compute_resource_access.h`, independently of the PSO registry.
PSV0 counts remain actual reflection data. Direct heap access, raw slot
memory, opaque addressing and incomplete reflection require conservative
UAV ordering and cannot certify an indirect-clamp input as immutable. Known
written resources remain tracked even when a global barrier replaces local
barriers. Compute recording has one optimized path and the general recorder;
the retired fast recorder and its separate submission shadow are removed.

## Shared interfaces

- `common/scarlett_native_unwrap.h` defines native COM unwrapping and external compute notifications for the FidelityFX bridge.
- `common/pc_compat_config.h` defines console profiles and reads runtime configuration.
- `xmem` and `xcrdapi` provide mapping, write-watch and storage-write notifications.
- `xg_xs` provides Scarlett RDNA2 texture layout definitions.

## Resource synchronization and indirect dispatch

- The descriptor bridge owns host descriptor slots, descriptor metadata, and
  lazy materialization. Bindless draws and dispatches materialize dirty views
  in the currently bound shader-visible heap. Command recording resolves
  descriptors through the bridge and retains resources and temporary table
  allocations through submission completion.
  When the title needs more than a million-slot view bank, half of the usable
  bank defaults to leased tables and CBV snapshots. The last slot stays
  reserved for the shader clamp. `PC_COMPAT_D3D12_DYNAMIC_SLOTS` can override
  the reservation within the heap's capacity.
- Queue submission tracks the GPU completion fence independently of CPU
  timestamp publication. A CPU publication error after execution preserves
  command-list reuse and cross-queue ordering.
- Queue execution and presentation live in `core/queue_state/queue_exec_present.cpp`.
  Submission history and device-removal reporting live in `queue_diagnostics.cpp`.
  Swap-chain presentation and composition start at `ScarlettPresenter::Present`
  in `scarlett_present.cpp`.
- Translated texture uploads share staging and subresource validation in
  `core/uma/uma_texture_ahead.cpp`. Present polls that upload path and runs
  budget maintenance through `core/uma/uma_budget_trim.cpp`.
- The Scarlett device reports Enhanced Barriers as unsupported in `OPTIONS12`.
  The command-list `ResourceBarrierX` slot at `0x460` uses the legacy barrier
  translator for default flags and `PREVENT_PIPELINE_SYNC`. The desktop
  barrier records synchronization and the optional Xbox summary returns no
  remaining actions.
- The `0x490` barrier bridge translates supported texture layout changes to
  desktop transitions over the specified mips, array slices, and planes.
  Resources managed in COMMON retain that policy. Ordering-only barriers can
  use host enhanced synchronization when available. Global ordering uses
  COMMON access on both sides when the Xbox access tuple would otherwise
  require a texture layout transition on the host.
- Buffer copies and UMA uploads restore tracked intra-list compute buffer
  states after the transfer.
- Explicit placed-buffer readbacks retain the resources needed for command-list
  replay and publish the copied bytes to title memory after GPU completion.
  The command list records these copies using memory/scarlett_texture_readback.cpp.
- Read-only RAW views with unaligned offsets use a shadow buffer. The command
  list copies the requested range before use. Desktop UPLOAD and GPU_UPLOAD
  buffers serve as copy sources in their fixed state. Translated graphics
  restores the tracked source state after copying and transitions the shadow
  through its shader access state before returning it to COMMON.
- Translated graphics bounds scissors by the smallest active color or depth
  attachment at its bound mip. Explicit title viewport coordinates still
  determine the viewport transform.
- Texture copies and resolves invalidate the corresponding cross-format views.
  A later draw or dispatch can then refresh the view from the updated resource.
- Depth-stencil textures that use UAVs have separate desktop UAV twins.
  Direct command lists copy stencil through a shared R8 buffer layout and
  write the depth plane through a depth-only pass. The command list restores
  title graphics bindings after the internal pass and invalidates cached
  compute bindings.
- Xbox indirect DispatchMeshX records are 16 bytes and contain one group count.
  The indirect argument pass emits desktop X/Y/Z counts with Y and Z set to 1
  for active records. Desktop dispatch records retain their own dimensions.
- PCSH slot-memory compute shaders can be compiled during device setup.
  Dispatch requires a populated GPU page directory and a retained descriptor
  range. Slot-memory binding is enabled by default when its runtime backing
  is ready. Recorded directory uploads
  retain a snapshot of their bytes through submission. The first upload of an
  arena page copies the full page. Later uploads copy the words changed by
  the CPU so they preserve GPU writes elsewhere in that page.

BVH-enabled translated shaders use the completion status of the recognized
BVH build. That status is published after the build's submission fence.
The ambient estimation pass runs only with BVH traversal disabled.

With phase profiling enabled, `phase_profile_exec` reports command-list reuse
fence waits, descriptor mirror synchronization and upload synchronization as
subsets of submission preparation time.
