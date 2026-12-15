# D3D12 integration

`d3d12_xs` translates Scarlett graphics commands, descriptor bindings and resource layouts for desktop D3D12.

## Build, tests and staging

Run these commands from the BoxPCXS checkout. Keep the combined build and shader
compilation concurrency within half the physical cores.

```powershell
# DLL and its dependency/import checks
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -SkipTests -Jobs 6

# List tests, then build and run one selected executable and its prerequisites
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -ListTests
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -Tests d3d12_xs_indirect_payload_test.exe -Jobs 6

# Daily iteration: default cases without the long wall-clock timeout tests
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -Gate quick -Jobs 4

# Compile the full suite, then run the existing suite separately
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -BuildTestsOnly -Jobs 6
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -SkipBuild -Gate strict

# Audit and stage an already-built DLL and its PDB in bin/
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -SkipBuild -SkipTests -Deploy
```

`-Tests` accepts executable names from `-ListTests`, separated by commas.
Combine it with `-BuildTestsOnly` to compile selected tests or with
`-SkipBuild` to run selected tests from existing outputs. A selected test that
loads the shim also builds the DLL and runs its dependency and static import
checks. A plain module build and `build_all.ps1 -Modules d3d12_xs` still build
and run the full suite. DLL checks keep the MSVC/Ninja header dependencies and
the restricted desktop static imports in the build and staging paths.

The module's D3D12 gates use the XMem build output from the same checkout
(`xmem/build/xmem.dll`) and print its SHA-256. Build it with
`./xmem/build.ps1 -Jobs 6`; deployment to `bin/` is not needed for the
gate. If that output is missing, the existing optional/required dependency
rules apply without falling back to a DLL next to the D3D12 test. A
selected suite's explicit `--xmem <path>` still overrides that default;
running a test executable directly keeps its standalone lookup behavior.
The printed path is the configured default, not a receipt from the loader.
`-SkipBuild` cannot verify whether existing executables honor the policy;
rebuild the test executables before accepting the gate.

`-Gate cpu` includes the Present destination, acceptance telemetry, HDR
switching, plane trace, studio range and PassProbe slot tests. `-Gate gpu`
includes the headless PassProbe readback fixture. A selected graphics SHA (`PC_COMPAT_D3D12_PASS_PROBE_GRAPHICS_SHADER`, full 64 hex characters) and the configured scene list select a single-RTV before/after draw pair on direct and indirect translated paths. Both snapshots retain the exact native RTV and retire together on one fence. FSR external input/output readbacks now require the separate explicit `PC_COMPAT_D3D12_PASS_PROBE_EXTERNAL=1` opt-in; otherwise only the HDR close-probe identity is observed, without inserting diagnostic barriers or copies. `PC_COMPAT_D3D12_PASS_PROBE_COMPUTE_SHADER` (full SHA) restricts the bounded compute UAV probe slots to the actual selected producer. The sync stream also records its resolved texture views and the selected graphics shader's published table summaries (events 90–93; unresolved/direct tables and truncation are explicit). `PC_COMPAT_D3D12_CAPTURE_UI_TRACE=1` preserves sampled first-scene UI draw, target, title/native scissor, viewport, and published descriptor metadata in the independent `telemetry.txt.ui.bin` ring (events 91–97); later 3D traffic cannot overwrite it. These are recording identities, not proof of actual shader execution. Use the native submission/fence, screenshot and ETW timeline to correlate them. The fixture checks different raw texels before and after a real native write. It validates native mip and
format footprints, exact texels and capture retirement on a real D3D12 fence.
Present captures copy the native storage footprint and decode it with the
actual composition SRV or direct-copy backbuffer format. The fixture also
checks a typeless BGRA target through its typed view and rejects missing,
typeless or incompatible views before allocating a readback.
The fixture creates a private capture directory and removes it on success.
For an inspectable capture, pass an empty output directory with `-TestArgs`
when selecting `d3d12_xs_pass_probe_rtv_mip_gpu_test.exe`. [Present test sources](../d3d12_xs/tests/present)

`-Gate quick` runs the normal default cases except those explicitly marked
`slow`. The four slow cases exercise the real suspend, command-list reset,
allocator reset and urgent compute PSO timeout/recovery deadlines. Quick still
runs the urgent compute budget-bypass test and enforces mandatory GPU cases.
Default and strict retain the four long cases; strict also enforces required
dependencies. Explicit test arguments take precedence over quick selection.
Use `--group slow` with a selected queue-sync or PSO-pipeline test executable
to run only its long timeout cases. Run strict before accepting a change.

Pass `-TestArgs` with exactly one selected test to run a specific mode. Use the
quoted `'-TestArgs:--option'` form for a single flag with `pwsh -File`. When a
mode takes several arguments, invoke the script directly from PowerShell with
an array.

```powershell
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -SkipBuild -Tests d3d12_xs_binding_uma_coherency_test.exe '-TestArgs:--windowed-srv'
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -SkipBuild -Tests d3d12_xs_binding_uma_coherency_test.exe '-TestArgs:--gpu-alias-multi-writer'
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -SkipBuild -Tests d3d12_xs_writable_alias_gpu_test.exe '-TestArgs:--tiled-family'
& ./d3d12_xs/build.ps1 -SkipBuild -Tests d3d12_xs_writable_alias_gpu_test.exe -TestArgs @('--direct-heap', $dxCompilerPath)
```

Run the SDK ABI checks separately before integration when shared interfaces
change. For native-compatible workloads, reuse verified PSO artifacts only with
the matching runtime and driver.

The launcher supplies `PC_COMPAT_D3D12_PSO_CACHE_DIR` when it wants a persistent
pipeline library. Ordinary runtime initialization otherwise uses an in-memory
library. Set `PC_COMPAT_CONFIG_PATH` (or supply `PC_COMPAT_ROOT` for its
`config/pc_compat_settings.ini`) to load and save runtime settings. With neither
set, runtime settings use the compiled defaults and environment overrides.

With XMem built, run `d3d12_xs_writable_alias_gpu_test.exe --require` from
`d3d12_xs/build_ninja` to check real cross-queue copies, exact CPU publication
and stale submit rejection after remapping. Run `--indirect` to check native
dispatch output with a projected resource-pointer argument and title-VA count.
Run `--queue` to check that title submission automatically retains the recorded
backing's lease and rejects a stale recording without changing GPU readback.
Run `--query` to check an occlusion query and both predicate operations on a
nonzero projection. It checks the logical window boundary and exact GPU and
CPU results, including the adjacent bytes.
Run `--expand` to prepare a replacement for the 12 MiB and 8 MiB windows from
the skinning failure. It verifies readback after two real producer queues and
checks a producer timeout and rejection when separate backings claim the same
physical bytes. It exercises registry cutover with an extra native owner and a
stale mapping generation. Both original tokens read back the migrated GPU bytes
after successful publication. A separate region retains newer CPU bytes while
an unsubmitted copy to that region remains closed. The same test reclaims one
page via the UMA upload prologue, then checks a later GPU overwrite within
that page and GPU-owned bytes on both sides. Run `--reserve` to check that queue admission waits for an
active reservation, resumes on release, and rejects a closed list that still
references a retired backing.
Run `--busy-admission` to hold an XMem mapping batch open while a native
submission attempts admission. It checks GPU copy bytes, enqueue order, continued
retirement, and a single CPU publication after the batch can proceed.
Run `--direct-heap <absolute path to SDK dxcompiler.dll>` to exercise a native
SM 6.6 shader that reads a shared buffer published to the directly indexed heap
after `Close`. The stale-layout case must leave the GPU readback unchanged.
Run `--standalone-heap <absolute path to SDK dxcompiler.dll>` to check the same
late descriptor publication for an independent title buffer. The reservation
must contain its initial-upload and shader-use fences.
These modes require both the XMem library and a native D3D12 device.

## ABI verification

- Run `d3d12_xs/test_sdk_abi.ps1` for the independent GDKX 261000 and shim compile-time checks. They exercise the selected COM slots, machine signatures and typed structures used by Device, command lists, Queue, Resource, Fence and descriptor heaps. Run the separate memory SDK check for mapping and Page Pool declarations. [D3D12 SDK check](../d3d12_xs/test_sdk_abi.ps1) · [Memory SDK check](../tools/test_memory_gdkx_abi.ps1)
- Pair the SDK checks with real-GPU queue and resource tests. The title-facing Fence completion address is a CPU-readable cell. GDKX checks the public `GetGpuAddressX` signature at the same slot. The native queue, title publication and public GPU address each require their own coverage. [Fence implementation](../d3d12_xs/scarlett_fence.h) · [Queue test](../d3d12_xs/test_queue_sync.cpp)
- The XGameRuntime build runs the platform SDK ABI tests, the typed GameUI dispatch fixture, GameSave persistence, multi-user isolation, registration lifetime and storage-fault checks, and the smoke test. [XGameRuntime build](../xgameruntime/build.ps1) · [Module status](../STATUS_MATRIX.md)

The descriptor mirror determines whether a structured UAV has a separate counter from the resource supplied to `CreateUnorderedAccessView`. A zero counter offset is valid for a present counter. The Compute table scan treats writer coverage as incomplete when an actual counter could be written and tracks the primary buffer's range independently. [Microsoft D3D12 UAV counters](https://learn.microsoft.com/en-us/windows/win32/direct3d12/uav-counters) · [Descriptor scan regression](../d3d12_xs/test_binding_uma_coherency.cpp)

## Command-list recording modules

Command-list, device, queue, descriptor, and UMA subsystems are split into
focused translation units:

- `core/d3d12_xs_cmdlist_core.cpp`, `core/cmdlist/cmdlist_side_state.cpp`, and
  `core/cmdlist/cmdlist_barriers_queries.cpp` own command-list lifecycle/vtable,
  side-state/staging pools, and barriers/queries/clears.
  Cached COM interfaces follow the native list identity. Reset rotation and
  segment splits both invalidate them. Variable rate shading uses the same
  cached List6 interface as mesh commands, with a local List5 query for
  devices exposing only the earlier interface.
- `core/d3d12_xs_cmdlist_binding.cpp` and `core/binding/cmdlist_compute_opt_state.cpp`
  own shared PSO selection, compute root setters, and optimized compute recording,
  backed by `core/binding/uma_root_buffer_pool.cpp`, `core/binding/binding_root_tables.cpp`,
  and `core/binding/compute_recording.cpp`.
- `core/d3d12_xs_cmdlist_translated_gfx.cpp`,
  `core/translated_gfx/translated_gfx_caches.cpp`, and
  `core/translated_gfx/translated_gfx_indirect.cpp` own translated direct draws,
  cross-draw caches/output barrier tracking, and `ExecuteIndirect` recording.
- `core/d3d12_xs_cmdlist_graphics_state.cpp` owns graphics root arguments and
  fixed-function state setters; `core/d3d12_xs_cmdlist_ia.cpp` owns pending
  input-assembler view recording and topology selection.
- `core/d3d12_xs_device.cpp`, `core/device/device_fast_state.cpp`,
  `core/device/device_pso_creation.cpp`, and `core/device/scarlett_resource_registry.cpp`
  own device lifecycle, fast root/shader caches, PSO creation, and address registry.

`core/binding/vertex_upload.cpp` shares the mapped upload allocator between
normal vertex staging and expanded console quad geometry.
`core/binding/translated_ia.cpp` owns quad conversion;
vertex-ID indices grow inside the recording's upload pool and reset with it,
without a device-private resource cache or raw pointer TLS lookup.
`core/cmdlist_telemetry.cpp` owns frame aggregation and telemetry output;
command recording calls a small counter interface rather than depending on the
collector implementation. GPU-active pool teardown stays in command-list core
and is invoked after the telemetry exit flush.

## Device child ownership

Scarlett queues, lists, allocators, fences, descriptor heaps, and resource
proxies retain the guest device that created them. Their `GetDevice` returns
that device's COM identity. Native interop can request the existing
`kScarlettNativeDeviceUnwrapIid` through `GetDevice` or query it on the returned
guest device. Lazy textures return the same guest identity before and after
materialization.

Synthetic CPU mirrors belong to their descriptor heaps. A recording or
pending submission that needs a heap's CPU mirror retains the title heap
through its existing registration lease. The mirror is freed after that
registration ends. Externally placed descriptor memory remains caller-owned.

Scarlett allocation queries for single-sample RGB9E5 return the packed
footprint when a desktop RT/UAV stand-in uses a wider format. The query still
validates the host resource requirements. Materialization allocates and
charges the actual host resource separately.

Default-aligned 3D render targets use the Scarlett thin-tile span for alias
placement alongside the native allocation requirements. Explicit 4 KiB
render-target queries retain the host alignment check.
The UMA pool rounds the top mip to 4 KiB tiles, accounting for compression
blocks and depth. It asks the driver for small placement only when the mip
fits within sixteen tiles. The driver still decides the final allocation.

Barrier-origin diagnostics register once per native device, including devices
returned directly to desktop callers. The native InfoQueue owns the callback
lifetime. The diagnostic keeps the callback's module loaded while it can be
invoked.

Deferred texture drains resume at the saved word within the dirty bitmap group.
Mirrored raw descriptors revalidate the backing mapping epoch under the
destination slot lock before publishing a native view.

Reserved and placed texture rechecks keep a scan position per resolver. After a
time or upload limit stops the scan, the next batch starts at the first live
candidate that was left unvisited. Capacity eviction uses a separate position.
DirectStorage completion records reach every XMem physical alias in a stable
mapping snapshot. Readers advance their dirty-range checkpoint only through
completed writes, including when callbacks finish out of order.

Content deduplication keys for mip-clamped UMA textures include the title
address. Upgrading a clamped texture copies resident GPU mips only when their
content index proves that the retained range matches the current source.
An in-place upload withdraws the previous content index.
When the current source of a shared texture detaches, the remaining binding
becomes its coherency and streaming source before the share count drops.
The detached address is queued for descriptor rebind. Addresses published at the same maintenance boundary are sorted and deduplicated; the descriptor bridge revalidates each affected slot and sweeps its Overflow and BindingPlan caches once for the union of exact VA points and pending content IDs. Unrelated addresses between the points are not invalidated. Independent registry publications retain their single-address/range notification semantics.

## Pipeline creation

Scarlett wrappers with the same native COM identity share the PSO compiler,
pipeline library, graphics materializer, and HWRT caches.

HWRT records native compacted-size queries for compactable TLASes and BLASes
that cannot be refit in place. A copy can use the measured size once the build
recording has been reset or released and its final GPU submission fence has
completed. Until then, the allocation uses the source capacity. The build and
copy recordings retain their acceleration structures and dependencies through
GPU retirement. A BLAS resolves its geometry on the recording that received
the request, while its input VA still describes the title's intended geometry.
HWRT enters the native compute scope after flushing queued title barriers.
Guest postbuild output temporarily takes the destination's native `COPY_DEST`
state, restores its previous state, and marks the exact written slab range.
Registered CPU mirrors publish postbuild sizes through the submission fence.
Consecutive BLAS builds place their scratch in disjoint, 256-byte-aligned
windows sized by native prebuild results. Each page uses the existing UAV
bucket and stays in UAV state throughout its use. The recording retains
the page through replay and submission retirement. Geometry buffers and
TLAS builds use their own transitions and leases.
Only an explicit null GPU address selects the empty TLAS. A nonzero address
must resolve to a live top-level build on this device, directly or by alias.
An unknown address, a BLAS or a retired allocation fails binding. A later
build can publish that address, including a valid zero-instance scene.
[HWRT scratch allocation](../d3d12_xs/hwrt/scarlett_hwrt.cpp)

Releasing one wrapper leaves its siblings' native cache state usable. The
last wrapper drains the shared state before a new owner can take over the same
native identity.

The [compute proxy](../d3d12_xs/core/device/device_pso_creation.cpp) retains the original descriptor from creation through final release. For an accepted asynchronous request, `GetComputeDesc` and `GetDevice` are available immediately. Methods requiring the native pipeline wait for publication and propagate compilation failures. Queue admission alone does not count as a successful driver creation.

Native requests without preparation, cache lookup or rekeying enter the compile queue directly. When a promoted compile and pending loads compete for the same workers, the scheduler alternates between them and keeps the cold concurrency limit. Compute sources of at least 512 KiB before compression use the slow background queue even when the driver library is warm. Dispatch demand promotes these jobs to the urgent queue. Large HLSL inputs are compressed in memory until a worker verifies and compiles them. Producers wait at the 512 MiB queue limit. The explicit mask for node zero shares the implicit default on a single-node device.

Compute prewarm reserves the digest of the uncompressed source independently
of the root-specific PSO key. During the initial input hold one worker
can start a long kernel alongside short jobs. The slow queue favors
larger sources within a bounded window and limits overtaking. When only
slow jobs remain they can use the remaining workers. After startup one
worker stays available for demand. Memory pressure and foreground work
take priority over this scheduling policy. A consumer promoting
a background job records its submission-key digest in `pipeline-demand.keys`
beside the library. The first direct or indirect dispatch also records
the digest if the pipeline finished before a consumer had to wait.
Binding a ready pipeline alone does not count as use.
The next launch gives those submissions earlier turns
within background work. They remain cancellable until demanded again.
For speculative native compilations in the same queue, a worker compares
uncompressed source lengths in the first 32 positions. The oldest eligible
source runs after at most seven shorter jobs pass it at the head. Previous
demand, active consumers and requests without a size hint keep their order.
The file contains up to 8,192 scheduling hashes and a checksum. It cannot
supply a shader, establish a cache hit or bypass validation.
After stage resolution an asynchronous host PSO creation that returns
`E_OUTOFMEMORY` can retry once after the device's normal reclaim pass.
The job locks the weak lifecycle owner only for that pass. It reuses
the resolved descriptor and never replays stage compilation. The OOM
counter includes recovered jobs. Startup failures count final results.

The worker that starts a cold compile owns the reservation for each supplied
stage key until that compile ends. Cache hits, failures during preparation
and coalesced followers cannot release another worker's reservation.
Waiting workers can resume before the publication callback completes.
Standalone, inline and queued builds use the same exception and result
checks. A cold build that returns no pipeline fails even when its callback
reports success. The scheduler's `coldOom` counter counts failed cold
builds. Retrying requires another request. The worker never replays a
callback that may have consumed the source during its first invocation.

The [registry](../d3d12_xs/scarlett_compute_binding.h) keeps the submitted generation alive through recording. A recycled COM address cannot redirect a pending dispatch to a later PSO. The same-key GPU regression releases the first proxy, overwrites the caller's input and checks both direct and indirect writes through the remaining proxies.

The shader inspector distinguishes desktop programs, Scarlett DXIL and
XDAT directories containing XBCH native entries. The latter are classified
without running the desktop LLVM reader. For direct Compute PSOs, the C++
frontend tracks scalar and vector moves, table address copies, descriptor
loads, waits and sequences of UAV writes. The same instruction decoder and
view contract cover buffer and texture accesses. A resource write without
reflection needs a direct raw UAV at the registered table base. With PSV0,
the FSSM load identifies the physical slot and PSV0 supplies the logical
type and space. Each table supplies its own heap byte offset to SM 6.6.
A root constant block must agree with the registered parameter in slot,
space, register and DWORD count. Its contiguous SGPRs cannot overlap heap
or table pointers. Each DWORD retains its own root offset. The 32 user
SGPRs and up to 128 resource records occupy separate namespaces. The
descriptor bridge publishes the guest stride alongside the normalized RAW
view. At dispatch the recorder checks this exact lease, stride, maximum end
offset of static accesses and counter absence. An incompatible view fails
Close before submission. The two-table readback changes a root constant and
checks the resulting structured write, then tests reversed bindings separately.

Each translation owns a [register and control-flow state](../d3d12_xs/compute/native_emitter.h).
[Instruction decoding and scalar operations](../d3d12_xs/compute/native_scalar.cpp),
[vector and lane operations](../d3d12_xs/compute/native_vector.cpp),
[buffer accesses](../d3d12_xs/compute/native_buffer.cpp),
[texture operations](../d3d12_xs/compute/native_texture.cpp) and
[branches](../d3d12_xs/compute/native_branch.cpp) compile independently.
Instruction families run in guest order within a program. A branch join,
a pending memory operation and a descriptor load can all affect the next
instruction. Keep those facts in the emitter and test their interactions in
`wide_table_gpu_readback`. Independent programs may compile in parallel.

With tracing enabled, the [compute PSO creation record](../d3d12_xs/core/device/device_pso_creation.cpp)
includes the caller output address, shader hash, translation rejection
stage and HRESULT. The address is meaningful only within the same process
and before reuse. For `instruction`, `word` indexes the guest code in DWORDs.
For `scheduled-instruction`, it indexes the reordered code. Use `op` to
inspect the rejected instruction. A word of -1 indicates a different stage.

The [compute frontend](../d3d12_xs/compute/native_image.cpp) checks the
physical FSSM layout against PSV0 and the registered root arguments in the
[binding reader](../d3d12_xs/compute/native_image_bindings.cpp). One root
parse validates all used ranges. Each compact view entry names the root
slot and the physical descriptor ordinal. Declared holes preserve physical offsets
without creating a shader handle. A descriptor load from a hole fails.
Buffer instructions distinguish byte displacements from structure indices.
The generated code checks each index against the raw view's byte length
before multiplication. Out-of-range indices read zero or suppress the write.
A structured UAV used exclusively for constant byte addresses in element
zero can bind a RAW view covering the entire accessed byte range. Any
indexed access, vector or scalar offset requires the declared stride.
An unformatted DWORD load from a reflected four-byte buffer SRV requires
a RAW alias with that exact original stride. BUFFER_LOAD_FORMAT_X resolves
that declaration to Buffer<uint> on first use. Close requires an R32_UINT
SRV with default component mapping. A floating-point view or a RAW view
cannot satisfy that formatted read. A descriptor consumed both as typed
and RAW requires a validated RAW twin. The [heap layout](../d3d12_xs/descriptors/stride_layout.h)
sets the offset used by the compiler, the bridge and the recording checks.
Both banks reserve their final slot for clamping. Incompatible layouts fail
before dispatch.

A direct raw root SRV occupies two symbolic guest SGPRs. The host binds
a bounded view in space 1 and passes its alignment bias in the packed
user arguments. Static accesses must fit before the prefix is added.
Dynamic reads subtract that prefix from the live byte bound. An alternate
root must retain the original SRV slot, register, space and visibility.
A compact descriptor table can use an unaccessed register as evidence
of a physical shift only when the complete PRIV and FSSM declarations
agree and every used PSV binding keeps its type and space.
When both root constants and outputs change names, physical ordinals
must prove a unique, contiguous prefix with a reflected output. A wider
registered table may retain an unused suffix only when its UAV ranges
share one space and have distinct registers and physical slots. A
heap-only output instead requires exact static bindings, including unused
slots, matching direct-index flags and the SFI0 resource heap feature.
The emitter still requires an actual write.

Direct formatted stores check the live typed UAV class in the stride
mirror before creating a nonuniform handle. An invalid class or heap slot
faults the submission. An element outside a valid view follows the guest
out-of-range store rule.
Vector FORMAT reads and D16 transfers use a float-compatible binding with
the requested channel count. Compute and graphics SRV reads share the
widest required format. An earlier FORMAT_X reads its X bits from that
same view. Without a wider or D16 access the X-only SRV still requires
R32_UINT at Close. D16 packs two half channels per VGPR in little-endian
order, rounding to nearest even. A D16 store can supply excess components
only when the UAV already has a known float width. The decoder checks
all packed source words and Close requires that exact destination width. MTBUF carries its own Ufmt
and unpacks the original bytes, including the two encodings of SNORM -1.
The vector address selects a record and field. SOFFSET shifts the base
in bytes and is checked against the remaining extent before addition.
For pure stores the leased descriptor determines the numeric type at
dispatch. A fixed, single-DWORD formatted store can target either an
R32_UINT buffer or DWORD zero of a bounded RAW view. A floating-point
2D image store can also target R32_UINT by writing the X register bits.
The recorder selects the compiled handle with a bit in the host root
constants after the guest arguments. Both packing paths regenerate these
bits at every dispatch, including lease reuse. A load, atomic, indexed
buffer operation or packed integer image store disables that alternative.
The shader creates the selected handle within its branch.
Buffer compare-exchange takes the replacement from the first data VGPR
and the comparison from the second. Only the optional returned word
becomes pending. The GPU test checks both a match and a mismatch.
It snapshots addresses before writing aliased destinations. Scalar loads add
a signed 21-bit displacement to a scalar register. Scalar waits are
tracked per destination. A pending scalar word cannot be overwritten
by arithmetic or a predicate, even if a later wait precedes the read.
For two ordered vector loads, vmcnt(1) retires
only the older result. A full wait retires both. The [instruction length
decoder](../d3d12_xs/compute/native_control_flow.h) accounts for literal
words, DPP, SDWA and extra MIMG address words before identifying edges.
The [block scheduler](../d3d12_xs/compute/native_schedule.h)
checks the operand boundaries, visits only reachable blocks and orders
single-entry loop components. Each component funnels returns through one
latch. A lane group exiting a loop keeps its own destination until the other
groups finish. Split a second loop entry by copying its path up to the
header within the scheduler's block and word limits. GETPC keeps the
original guest address in every copy. For a relative SETPC, the scheduler
uses a PC-relative low word to locate a candidate instruction boundary.
The emitter verifies the full retired pair, including carry and the high
word, on every incoming path. Relocated edges beyond the SOPP range
keep their destination separately. A backward ADD/ADDC or SUB/SUBB pair
must reach an instruction boundary and satisfy the same loop and LDS
ordering checks as a direct backedge. Reject jumps into literals,
counted data, malformed trailers and graphs exceeding these limits. The
emitter cross-checks how many words it consumed for each instruction.
Vector GLOBAL loads use the original counted table only when the guest
PC base, high word, carry, alignment and the full range of lane offsets
are proven. Address facts expire at branches, joins and EXEC changes.
The destination can overlap the address pair. Byte and aligned halfword
loads extract a little-endian field and extend its sign only for signed
operations. Each load advances the VM counter once, including a load
of up to four words.
Graphics stages locate the counted trailer on instruction boundaries
before arranging control flow. Each relocated or duplicated GETPC keeps
the original next-word address. The emitter verifies the original opcode
before using this address. Scalar reads through a masked index need a DWORD-aligned
upper bound and a carry proof. The last data word is addressable, while
the terminator and alignment padding cannot satisfy a graphics read.
Integer CMP and CMPX read both halves of 64-bit operands through the same
pending-load checks. Only the high halves use signed ordering for I64.
SDWA can select and extend either operand of a 32-bit integer comparison.
For integer ALU results SDWA places the byte or halfword after evaluating
the operands. PRESERVE requires a defined and ready destination. SEXT
fills the bits above the field and clears those below it.
ALIGNBIT and ALIGNBYTE read a pair of DWORDs and mask the shift in bits
or bytes. A zero shift returns the low word.
DPP8 and DPP16 ADD and OR read source zero within a 32-lane host wave.
Row and bank masks preserve suppressed destinations. Out-of-row shifts
respect BOUND_CTRL. WQM expands a predicate to aligned groups of four.
The two halves of a guest wave still exchange through group memory.
Guest wave32 stores EXEC, VCC, SAVEEXEC and compare results in a single DWORD.
In a complete compute wave, SALU can also write a numeric byte offset to
VCC_LO. Signed addition sets SCC on overflow and bitwise OR sets it on
a nonzero result. Scalar multiplication and S_BFM_B32 preserve SCC.
The mask width and starting bit each use the low five operand bits.
SMEM reconstructs the VCC word by ballot before marking
the destination pending. A partial wave cannot supply the missing bits.
Odd SGPRs can hold predicates without overwriting adjacent scalar data.
The scalar evaluator retains constant arithmetic shifts through bounded
reduction loops. V_BFREV reverses all bits, FFBH counts from the high
end and FFBL counts from the low end. Empty scans return all ones.
WRITELANE can save an SGPR in an inactive lane. READLANE reads the
updated value even if an earlier read cached a snapshot of the VGPR.
For sparse registers with a dynamically selected lane, the translator
tracks numeric writes per invocation. The same guest lane supplies both
the value and its validity bit. A read from an unwritten lane faults
before the wave can publish a result. LDS stores may use a local ALU
definition only under the EXEC that produced it.
An intact eight-word heap texture can also travel through consecutive
VGPRs. Its snapshot records the original selector, dimension fields and
participating lanes. READFIRSTLANE can restore the tuple only within
that lane set. Equality of a restored pair requires matching source and
destination components from the same snapshot. Individual descriptor
words never become numeric data through this transfer.
Mask pairs saved this way are reconstructed from the two membership
words before a join with a path that retained the predicate. On complete
waves, incoming jump and fallthrough edges can also ballot a predicate
into live numeric words. Neither conversion may consume pending loads.
CNDMASK
can also select a bit directly from restored numeric words. Wave64
requires an aligned pair with both halves ready. Replacing one half with
a numeric DWORD preserves the other half for individual SALU and VALU
reads on complete guest waves. A zero mask can prove a prior comparison
covered EXEC when its bitwise derivation preserves every unmatched lane.
Replacing the vote or changing EXEC invalidates that implication.
Reusing a saved EXEC as evidence of active lanes requires agreement on
every incoming edge, including the loop latch. The loop's write set must
exclude both halves of an inherited Wave64 mask. Logical and arithmetic
64-bit shifts snapshot both inputs and the count before updating either
word. SCC tests both result words. Masked compute register
updates use HLSL select to retain inactive lane values without adding
a branch for each ALU operation. LDS reads, atomics and stores keep
their access predicates. Scalar
bit-field extraction accepts a register holding both offset and width.
Scalar buffer loads into VCC require a full wave and exactly one bit per
guest lane. The load ignores EXEC and the LGKM wait protects both halves.
Typed UAV reads can consume a narrower prefix of a later read on the
same view. A store or atomic fixes the declaration. Close still checks
the live format and channel count.
V_FLOOR_F32 applies source modifiers before rounding and output scaling afterwards.
Code-relative scalar loads validate the entire range before replacing
aliased SGPRs. A sparse VGPR can hold both numeric lanes and descriptor
identities. Reads require an exact lane and a reaching definition.
A direct texture descriptor can be restored from fixed lanes only when
all eight components trace to the same completed scalar load. The saved
index and projected dimensions survive reuse of the original SGPRs.
Every loop-carried identity must hold at the back edge. Conditional
scratch writes cannot initialize a lane at the next loop entry.
For renamed root constants, require matching slot, space and word count,
a unique type-correct range at every accessed table ordinal, and both
an unchanged and a renamed register of the same class within one table.
Compact tables and full permutations must cover each declared descriptor
offset exactly once. Explicit offsets may be out of order. Every declaration
must have a distinct reflected register in its class and space, with at
least one moved entry. The shader still consumes the full FSSM span
from the same root slot.
Reject an isolated mismatch or a CBV already assigned elsewhere.
If a compact root omits logical keys, require an independent, complete
physical layout. Verify the contiguous user SGPR allocation, table offsets,
root constant widths, heap flags and parameter boundaries. A shared
register of the same class and space must move within its original slot.
A compact root containing only one table output and matching constants
can project the sole UAV of a mixed table. This requires full reflection
of all physical ordinals in the same space, the same root slots and a
relocated UAV. Dispatch still checks the entire table and write lease.
An internal run of UAVs can also retain its physical ordinals when a
reflected SRV and trailing CBV bound the outputs, every declaration matches
the private dictionary and a separate renamed constants argument proves
the same slot and width. Without a trailing CBV, an all-typed buffer table
requires every physical ordinal to be reflected and loaded, a renamed
constants argument and a distinct FORMAT write to every UAV. Neither an
atomic nor a dynamic selection proves those individual writes.
An unreferenced SRV in the physical prefix can
be absent from PSV only with reflected constants and complete UAV and
CBV coverage. The recorder checks the GPU descriptor size for
direct CBVs and also checks the original byte extent for staged UMA CBVs.
Alignment padding cannot extend a staged view.
Ambiguous keys, unrelated tables and holes cannot establish that identity.
On this path, missing static sampler keys require validated inline state.
A shorter creation dictionary can reuse a sampler name when the complete
state sequence has a unique ordered embedding in PRIV. A table with a
single public name per resource run instead requires full reflection,
matching class and space order, and independent evidence from the other
sampler states. Sampling still validates every consumed physical state.
Loop-carried sampler words must retain their literal value and identity
at every intervening latch, including exits into sibling loops. Reloading
the same literal on one arm retains the latch obligation.
An equal-width UAV table may describe a mixed physical table when all
PRIV, FSSM and PSV entries agree at their exact offsets and an independent
constant or sampler mapping establishes the slot. With a validated compact
sampler and renamed constants declaration, an unused UAV suffix may be
absent from PSV. The physical dictionary still covers all outputs and a
load cannot use an omitted entry. The public root never
changes the type of a physical view. A joined four-word buffer descriptor
retains every candidate across scalar branches. DWORD, FORMAT and D16
stores check every candidate's class, format and extent and write only
the selected UAV. A single physical table can use a different public
register space only when its full PRIV dictionary and FSSM ordinals agree
with every PSV key and the registered argument has an unambiguous
projection. Root constants and sampler identity are checked separately.

An unused read-only table declaration can be removed only after a full
binding pass and an independent match against the embedded dictionary.
Every descriptor loaded on a reachable path must still have a consumer.
The second pass keeps guest ordinals, rebuilds compact host inputs and
checks both the reduced root and the states of all consumed samplers.
An unused sampler must match the creation and embedded roots by name
and state. Missing writes and ambiguous UAV projections remain errors.

For compute, a reflected acceleration structure with a four-word FSSM
descriptor has a distinct node view. The [node test](../d3d12_xs/compute/native_bvh.h)
accepts an E6 resource-relative pointer into a leased, 64-byte aligned
RAW buffer, or an E6/E7 address assembled from the descriptor base in
256-byte units and a node pointer in 64-byte units. A host TLAS cannot
supply guest node bytes. Address extraction requires the reflected
view's low and high title words, packed from the same verified lease and
page mapping. An allocation serving this address cannot simultaneously
serve as an ordinary bound buffer SRV or UAV.

Address-based traversal shares the read-only page directory with scalar
and vector DWORD loads. The [emitter](../d3d12_xs/compute/native_image.cpp)
uses t254 and u253 in space 1 and a heap base after the guest user words.
It checks each 64 KiB page, copy number and backing extent independently,
including a full-precision box spanning two different backing UAVs.
A missing page records its number in the fault ring. Invalid accesses
park the affected invocation and report a register fault before publishing
any destination word. A parked invocation still reaches group barriers.

The synthesized root belongs to the host PSO. A different guest root
at dispatch must supply every consumed table and constant DWORD.
The [recorder](../d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp) checks the
range type at every used ordinal and the live view on the GPU lease.
Untranslated PSOs still require matching roots. The failure log identifies
the compute PSO, bound root and failed slot. The native UAV trace includes
the actual format, dimension and encoded stride.

Tests verify both
words after an indexed store, a wrapping index, the old atomic value and
64 additions with a lane-zero broadcast across two host waves. A resource heap pointer is distinct from a table or sampler pointer.
An indexed four-word descriptor load snapshots the byte offset before it
overwrites any SGPR. The generated shader reads the actual direct prefix
length from the [stride table trailer](../d3d12_xs/descriptors/stride_layout.h)
at t255, space 1. Temporary table leases also publish strides, but they
remain outside that prefix. A dynamic structured read checks alignment,
stride, field extent and element count before accessing the normalized RAW
SRV. OFFEN without IDXEN addresses the full view in bytes. Scalar loads
snapshot the byte address before any writes and check each DWORD separately.
In the [live stride table](../d3d12_xs/descriptors/stride_layout.h), bit 29
identifies a typed buffer SRV. Bits 31 and 30 retain integer and signed
classification. The direct typed load checks the heap prefix and the
descriptor class before creating a float, uint or int handle. Replacing
a descriptor republishes the classification along with the element width.
An unclassified heap entry cannot establish a CBV binding. Full-width
FLAT_SCRATCH_LO and HI writes consume their literal and have no effect
on accepted instructions. Scratch reads and writes remain unsupported.
Missing live stride metadata rejects the dispatch or draw. No zero-filled
allocation can substitute for the active heap.

An eight-word resource-heap load uses the same image shape table as a
descriptor table. The heap records the actual 1D, 2D, 2D array, 3D or
cube SRV dimension. Tags with bits 31:30 equal to 01 use bit 23 for UINT
and bit 22 for SINT. A resolved view publishes its numeric class after
materialization, including a replacement on the same typeless allocation.
Compute LOAD, LOAD_MIP and dimension queries use the live SRV type.
Texel loads exclude cubes. Filtered reads and D16 require a floating-point
sample type. Compute reports an incompatible numeric class through the
fault UAV before creating a handle. Out-of-range, non-image and wrong-shape
reads retain the existing null-read behavior.

Direct Compute IMAGE_STORE uses an intact, retired eight-word descriptor
and a full channel mask. Bit 21 of the image tag identifies a backed
Texture2D UAV and bit 20 selects a scalar R32 view. A16 packs XY in one
word. D16 expands two half pairs and requires a floating-point view.
An invalid heap offset, class or format faults before a handle is formed.
An out-of-range texel leaves the image unchanged. Shadow views require
their table synchronization and cannot publish a direct writable tag.
The recorder snapshots writable resource and mip pairs from live slots.
Overlapping readable mips and unfinished split transitions reject the
dispatch. Each candidate participates in state tracking and replay
writeback. An explicit title UAV state remains title-owned. The queue
checks the recorded image publication epoch under the heap lock before
enqueue, including for bundles and replay. Read-only lists retain the
late-bound heap contract.

Filtered cube reads use direction vectors.
Implicit compute gradients exclude the array slice and are evaluated
before the heap guard. Direct heap gathers remain unsupported.
A mip query uses the level relative to the bound SRV. Width minus one is
split across descriptor words 1 and 2. Word 2 also carries height minus one,
and word 3 carries the last visible level. The host base address is never
exposed. A constant ALIGNBIT or ALIGNBYTE shift can read the known
dimension bits across two words. A dynamic shift requires all input bits.
Image loads compact the selected channels only after evaluating
the address. Both images and buffers participate in the ordered VM wait.
When scalar branches select different table images, every incoming
descriptor must be complete and every candidate must satisfy the same
access contract. Loads, stores and samples branch on the compact view
index. Implicit and biased samples form quad gradients before selecting a
view or testing a dynamic sampler. Compute requires complete participating
quads for these selectors. Only the selected access executes.
Restoring the first descriptor word from a fixed lane restores this index.

The [image shape table](../d3d12_xs/compute/native_image.h) relates PSV
resource kind to MIMG dimension and coordinate count for 1D, 2D, 3D,
2D array and cube views. Cube sampling needs an SRV. Image loads accept
an explicit mip on SRVs and the selected mip on UAVs. Vertex and mesh
sampling requires explicit level or gradient information. Pixel shaders
can use rasterizer derivatives for bias and LOD queries. Cube coordinates
use the same face-to-direction conversion across stages. Explicit cube
gradients project the two face tangents onto the corresponding XYZ axes.
The CL variants of ordinary, gradient, bias and comparison samples take
a trailing minimum mip. A16 packs it with the final coordinate when a
half-word is available. NSA validates the full address count and padding.
VS and MS invalidate register facts for exactly the returned DWORDs,
including compacted channels, packed results and returning atomics.
For a biased sample under a divergent resource guard, evaluate spatial
differences before the guard and scale both gradients by the lane's
power-of-two LOD bias. Implicit compute samples
compute gradients from neighboring guest lanes within a quad and exclude
the array slice. Coordinates can occupy consecutive VGPRs or separately
named VGPRs. A16 samples pack binary16 X and Y in one word. A table-backed,
non-mip 2D-array SRV load instead takes unsigned 16-bit X/Y from one word
and the slice from the low half of the next address operand. The upper
half is ignored. DMASK compacts the selected channels, and each sample advances
the VM count once. The sampler ordinal is local to FSSM. Normally the
register and space in PSV0 identify a unique compute-visible sampler.
When a table shift independently proves a physical remap, a surviving
name can describe another state. Resolving that conflict requires a
complete PRIV table matching the FSSM ordinals and PSV keys, unique
visible root keys and every used state in the same register space.
At each ordinary sample or gather, match the four inline sampler words
against the filter, address modes, LOD and border. Reuse identical tuples
and assign host registers in first-use order. Overwriting the same four
SGPRs can select a different sampler. Static samplers occupy no physical
resource heap slots.

Four-word SMEM reads through a sampler-heap base use 16-byte slots.
Keep both halves of the base and check descriptor identity across loop
backedges. A fixed offset records the slot, comparison mode and level-zero
gather requirement on the PSO. At recording time resolve the current
mirror token on the bound heap, check the direct prefix, initialization,
filter class and required LOD range. Never use the fallback heap for
these reads. A sampler rewrite changes the result without rebuilding
the PSO. A dynamic SGPR offset uses a dispatch-owned snapshot of the
sampler classes. The shader validates alignment, slot bounds, filter
class and required LOD bits before using the corresponding heap entry.
The recording retains the snapshot through completion.

Gathers use a single selected channel and signed six-bit texel offsets.
For explicit LOD, compute the level relative to the SRV, then read the
four neighboring texels in GFX10 order. Each tap independently honors
CLAMP or BORDER. The GPU tests use distinct 4x4 and 2x2 input levels.
Integer packing selects a UINT surface store. The recorder
requires a two- or four-component 32-bit UINT UAV for that store.
Non-sequential coordinate words are checked
before reading or overwriting any register. The recorder checks the leased SRV, UAV and CBV
views, including original structured strides and lazy textures already
published in the access summary.

For a table SRV backed by a byte-address view, descriptor DWORD 2
reports the view's byte count for RAW or its element count for a proven
structure stride. The other descriptor fields stay opaque. A pending
scalar load, a root address or a direct heap index cannot supply this
count. Unformatted buffer loads with OFFEN can combine a byte displacement
and a VGPR offset into a DWORD-aligned address. Check the field and view
extents before addition so wrapping cannot admit an out-of-bounds load.

Comparisons can update a predicate or narrow the active lane mask. Saving,
inverting and restoring that mask controls vector writes. Constant SCC
back-edges expand across resolved forward joins, at most 64 repeats per
static edge, with limits on expanded words and emitted source size.
Dynamic M0 addressing checks the VGPR range declared in RECORD_REGS.
An out-of-range relative source selects v0 and an out-of-range destination
suppresses the write (RDNA 2 ISA §6.2.6). In-range reads require defined,
ready sources. For a dynamic loop reading an initialized prefix followed
by a never-written tail, the shader votes on the actual M0 and EXEC.
An active tail access parks the guest wave before the read and records
the first scheduled PC and VGPR in a private root UAV at `u255, space1`.
Parked waves still participate in group barriers. Interior holes, pending
loads and later writes to the guarded tail remain translation errors.

A reflected compute shader can issue `S_BARRIER` for UAV traffic without
allocating LDS. The rendezvous must be common to all continuing waves.
Waves branching directly to END can park at the host barrier. A single
loop level can also park finished waves when both the barrier and latch
prove all pending exits are terminal. A bypass to any live instruction
remains unsupported. When EXEC is provably nonempty, an EXECZ edge
can still carry a group rendezvous. It contributes no register state,
and other reachable edges into the same block still participate in the
merge. An initially undefined WRITELANE destination in a
loop starts as unreadable scratch. Only a dominating definition in the
current iteration permits a read of that lane. Scalar
and vector loads still require their own waits.

The queue snapshots and clears the private UAV outside guest predication.
The completion callback checks the snapshot before publishing guest
memory or signaling success. A fault fails publication with
`DXGI_ERROR_UNSUPPORTED`. This cannot roll back earlier GPU writes.
Replay of a closed list waits for its staging slices. Successful Reset
starts a fresh recording with new slices, while the completion callback
retains the old ones. The GPU test selects the last initialized source,
then faults on the next index on a separate queue and checks both original
output words. A relative write preserves unselected registers and inactive
lanes. Scalar countdown, sentinel,
VCC and saved-EXEC loops run in lockstep
across the group. Each wave that finishes parks at its exit until every
wave has finished. The translator checks the FSSM local-memory request
against COMPUTE_PGM_RSRC2 in 512-byte units and reserves space for the
wave vote and broadcast scratch within the 32 KiB group limit. When that
scratch would exceed the limit, complete Wave64 groups on pinned Wave32
can borrow one LDS word per thread for the duration of a collective.
Group barriers separate saving the words in registers, publishing,
reading and restoring them. Persistent lane snapshots cannot borrow LDS.
For pinned Wave32 groups using all 32 KiB, a loop latch alone can borrow
word zero. The first active lane of each host wave contributes its vote,
including a partial final wave. Thread zero restores the word before the
next guest instruction.
When a short compute group explicitly widens EXEC for a lane exchange,
the host launches complete waves. The entry mask excludes the extra
threads. Local IDs and dispatch dimensions still use the guest group,
while DXIL reflection checks the padded host dimensions. A dormant lane
must have a definition before contributing a register. A CNDMASK using
the saved entry mask can initialize those lanes independently. Memory
access under expanded EXEC requires the original mask to be restored.
Signed DWORD min and max retry an atomic compare-exchange on the raw
bits. Returning forms preserve the old value even when it wins.
Single,
paired and ST64 DWORD accesses use byte, DWORD and 256-byte offsets
respectively. The 1,024-thread readback checks a 12 KiB allocation,
exchange between threads and 2,050 loop visits with both zero and 32 KiB
of guest LDS. A 128-thread dispatch checks a zero-initialized scalar
counter, independent VCC exits, returning LDS add and compare-exchange,
mask counts, exclusive ranks and reads from lane 63 of each wave. The
full allocation also checks the original words after the exchange.
Each guest wave64
has a separate group-shared vote across two 32-lane host waves. All lanes
reach the barriers outside conditional blocks, even when one guest wave
skips a nested branch. The wide-table GPU test checks a 64-texel volume,
a 128-texel line with separate wave decisions and a structured SRV,
a transposed 4×4 texture and a clamped 8×8 sample with a reordered root.
For a full single-wave group, swizzle and constant-index lane reads share
a snapshot per source register version, indexed by guest group index. The
test exchanges adjacent red channels and broadcasts green from lane 63.
An independent 8×8 integer readback covers sparse tables, offset gather,
relative reads, carry, register exchange and packed output. A separate
readback checks M0-relative destination writes across a loop join,
separately rounded MAD products and a padded SDWA byte. Counted data
after a double S_ENDPGM must end at another S_ENDPGM. Invalid loop
targets, nontermination and incompatible views are negative cases.

For GLOBAL loads from a counted code table, the low and high SGPRs
carry the exact original PC-relative base across a branch only if both
incoming paths agree. A loop must preserve the base on its back edge.
At a join, vector offsets combine only for compatible bases and carry
proofs require agreement on both paths. Loop headers and changes in
participating lanes invalidate stale offsets. An ordered comparison of
a scaled float can bound a later affine conversion of the same input
inside the selected EXEC arm. The [interval check](../d3d12_xs/compute/native_code_range.h)
expands both endpoints for rounding and flush-to-zero. The final address
proof includes the displacement, alignment and every loaded DWORD within
the declared table. Masked lanes cannot issue table reads.
For a dynamic index from LDS, a sign-extended DWORD or an extracted integer field, a matching
ADD_CO/ADDC chain must retain the original GETPC table base. A 64-bit
shift supplies both offset words. A DWORD shift truncates before the
addition and needs a proven zero high addend. A join that loses a pair's
identity cannot reinterpret its low word as a standalone DWORD. The
sign-extension proof expires on a write to either part. A logical right
shift extracts an upper field. A loop may keep that word or replace it
with an independent integer through CNDMASK. Every back edge must preserve
the integer origin before the exit can use it. Its prior numeric
bound does not survive an EXEC expansion. The GPU
checks the high word, alignment and complete tuple extent before access.
A fault parks the guest wave and records the scheduled PC. Failed float
range proofs and mismatched address pairs cannot use this path.
A saved EXEC can also preserve a numeric index bound across narrowing.
Restoration combines complete writes with the bounds of excluded lanes.
An unrelated mask, a modified mask half or an unbounded partial write
invalidates that proof. It never restores pointer provenance.
Two nonnegative constant operands of MED3 bound its result. A validated
load can supply another index when all reachable table words establish
the bounds. Addition of a constant preserves that interval only when
both endpoints have the same carry. Joins take the union of the bounds.
Spilling both address words into fixed lanes preserves a scalar pointer
only when the definition stamps match and the words return to an aligned
pair in one block. For unsigned remainder indexing, the multiply-high
reciprocal and shift must yield the exact quotient for all 32-bit inputs.
The original dividend and all scaled terms must survive every incoming edge.
Unsigned field extraction followed by a 24-bit multiply can also prove
the extent of a strided record, including the last displaced read.
For packed guest addresses, OR may select a field in known zero bits
of the low word while retaining the matching shifted high word.

On a complete compute wave, scalar operations can read a predicate as a
DWORD and write a single VCC word. Wave64 requires a defined opposite
half. Packed and half-precision VALU operands use the same ballot
reconstruction before extracting a subword. A numeric S_MOV_B64 preserves
both scalar words even when some guest lanes do not exist. Compute can
move a heap or table pointer together with its validated zero high word.
Overlapping image moves keep all eight components opaque until every
pair has arrived from a single load in the same block. Graphics SALU
can write numeric VCC halves for arithmetic and scalar buffer offsets.
An overwritten half invalidates the previous ballot. A temporary word
defined only under selected EXEC cannot escape an EXECZ bypass. Compute
ADDK on a complete VCC half updates signed overflow. MULK leaves SCC
unchanged. Both preserve the opposite half of a 64-lane ballot.
When SALU consumes a direct buffer SRV address, t251 supplies the guest
VA including FirstElement. Its visible slot count must agree with t255.
Only the low 16 bits of the second word belong to the address. Accesses
through that address additionally require the guest page directory.
In a compute loop, a dynamic M0 read can consume a later write from a
prior iteration only after the current lane has executed the write and
the required waits have retired. A masked arithmetic write over lane
scratch supplies a local operand under unchanged EXEC. It cannot prove
that a different lane has a readable word.
DS_SWIZZLE and DS_BPERMUTE exchange words within each 32-lane half.
An inactive source supplies zero and an inactive destination retains
its word. The result retires through LGKM. A numeric overwrite of an
opaque image word stays readable under a narrowing EXEC, but expanding
the mask requires a fresh proof. An ordinary FP32 consumer can check a
per-lane numeric write at runtime. Saving a new descriptor revokes the
corresponding write bit before any later execution-mask change.
Self-preserving BFI writes accumulate defined bits separately per lane.
Loop-carried CNDMASK writes can mark an entire word defined for each
lane that selected a new value. A later floating-point read checks that
word before use. A lane that only preserved an undefined word faults.
Half and packed readers check only the bits selected by their operands.
An observable read of missing bits faults. A transient bitwise result
cannot carry its proof across a branch or an EXEC change.
For an FP32 fraction, the emitter subtracts the floor explicitly and
maps a rounded one to the preceding float. An in-place scale followed by
integer conversion can then bound a GETPC table access.
Half-precision floor, ceiling, truncation, nearest-even rounding, fraction,
sine and cosine preserve the unselected half when requested. Half ties
use the retained integer bit, including a negative zero result. Sine and
cosine reduce whole turns before evaluating the remainder.

Paired READFIRSTLANE broadcasts of a compute code address require a
nonempty EXEC on both reads. A proof inherited from a loop must survive
the merged latch and every saved-mask equality it uses. Each EXEC copy
records the loop headers on which that equality depends. A local save
and restore can therefore survive reuse of an unrelated outer register.
MOV, AND and AND_SAVEEXEC preserve the peer's nonempty proof when a
complete guest wave supplies an all-ones mask. An empty-EXEC
branch proven unreachable can be folded only when the join is not needed
for LDS visibility between host waves. On an empty incoming edge,
`saved & ~EXEC` equals the saved mask. A subsequent zero test can
exclude that edge only if the saved mask was nonempty and both inputs
still carry their original definitions. Pending loads remain pending.

Mesh READFIRSTLANE elects the lowest active guest lane, and BCNT
requires proof that no unrepresented lane contributes a set bit. Both
operations synchronize only after the workgroup has reconverged.
For a scaled lane comparison, the shift, count and result must keep
their identities from the producer through the final consumer.

The [native program reader](../d3d12_xs/translated/native_program.cpp)
checks the compressed length, stage directory, executable bounds and
resource tables for compute, vertex, pixel, amplification and mesh shaders. Both frontends
and DXC share a 2 MiB generated source limit including declarations.
Compute reports `source-size` separately from instruction failures.
Large single-wave Compute programs can share identical lowered blocks.
The schedule records each occurrence, including its PC, branch operands
and delayed typed reads. Every occurrence goes through the usual register,
control-flow and resource checks. Forward intervals stop at loop boundaries.
When this still exceeds the source budget, a single-wave program with a
complete loop schedule and no scalar edges can share a dispatch loop.
Each step carries its original PC, branch operands and register indices.
The latch rewinds the step counter only after the wave votes. Both passes
start from the original binding metadata and enforce the same size limits.
Wave64 votes execute in order even for lanes waiting at a later target.
After a collective vote or an initialized Compute SCC test, a guarded
update to a literal PC uses a value selection to avoid nested branches
in DXC. Indexed targets and shared PCs retain their control guards.
The vote and its barriers remain outside the selection. With fixed
32-lane host waves, READFIRSTLANE elects a lane in each half before
sharing one ballot and one word per half of a split Wave64. Two group
barriers protect publication and reuse, including a short final wave.
Small group loop votes can reuse the completed wave vote storage.
Direct heap kernels without guest writes require a lowered image check,
complete view coverage and reflected metadata and fault resources. A
descriptor fetch alone cannot establish this contract.
In the final eighth of the source budget, fixed constant-buffer loads
emit the known row and component directly. Dynamic offsets retain their
address computation and range checks.
The compiler bounds both DXC and validator output at 2 MiB each.
The complete signed containers must match byte for byte before publication.
Tools invoking DXC on large register programs must match the host's
2 MiB thread stack reservation. The default 1 MiB stack can overflow
during compilation even when both source and DXIL fit their limits.
The signed DXIL
[compile cache](../d3d12_xs/translated/native_compile_cache.h) keys up to
128 entries by full source and resolved DXC target. Stage and feature
requests are validated before lookup. Requests for the same stage and
shader model share the compiled code even if different features selected
that model. Only the depth reflection path creates DXC utilities. A fixed-size
key locates candidates under the map lock. Readers pin a generation and
compare its immutable source outside that lock, advancing to the next
generation on a hash collision. Callers for the
same key wait on that generation's completion flag. Up to eight request
threads compile and validate different keys outside the cache lock.
At capacity, the completing owner hands its slot directly to a waiter.
Synchronous calls, promoted jobs and joined keys take priority over
speculative work. While foreground compilation is active, newly admitted
background owners can occupy up to four slots. This leaves room for
producers requested after pixel signatures become available. Existing
owners finish normally. The last foreground release wakes all eligible
background owners. After three overtakes the oldest eligible request goes first.
Failure wakes that key's waiters
and removes the failed generation, so a later request can retry. The compute
PSO lookup uses the actual host root and DXIL. Encodable root signatures
are interned per device. The root signature catalog keeps the original
serialized bytes (up to 1 MiB) and the decoded parameters together for
each registered root. Graphics validation and host key generation pin
the same record until root extension supplies a new serialization.
Creating more roots cannot evict a live root's identity.
Deterministic static-sampler disk keys require an
identified adapter and a primed sampler set. A job promoted by a waiter
returns to its original thread priority when the promotion ends.
New variants use the Windows SDK 10.0.28000.0 x64 DXC and validator.
Resolution probes approved pairs under KitsRoot10 and then ProgramFiles(x86).
Explicit PC_COMPAT_DXCOMPILER_DLL and PC_COMPAT_DXIL_DLL overrides must
be supplied together under matching version/x64 directories. Both binaries
must match their registered SHA-256 digests before loading.
The first compile verifies both SDK file hashes and retains read handles
without write or delete sharing until the runtime unloads. Later compiles
check each file ID against its pinned handle. Devices and active jobs
hold shared module references. The last owner releases the DLLs after
the compiler interfaces have been released. Each compile owns its COM
objects and runs the validator on the complete signed DXIL. Close the
runtime before replacing either SDK binary.

[Native graphics](../d3d12_xs/translated/native_graphics.cpp) shares
register operations and the memory decoder with compute. The
[graphics binding reader](../d3d12_xs/translated/native_graphics_bindings.h)
checks FSSM slots and PSV register spaces against each other and retains
the original graphics register declarations. For a compact IA root, VS and
PS must independently agree on every PRIV key, physical ordinal, user SGPR,
heap flag and sampler record. A single SRV/CBV table can expand from one
public range per class with matching root constants, or from a sole CBV
range when the pixel program supplies a complete static sampler dictionary.
For an unchanged two-entry SRV/CBV table, a relocated CBV also requires
the exact SRV register, a consumed and matching root constant block,
views used by both stages and no static sampler records. Both original
spaces, ordinal offsets, visibility and descriptor flags remain binding.
Every physical slot must be consumed by at least one stage. The host root
keeps the original parameter indices and visibility. Existing static states
must match. The CBV-only form can supply missing pixel samplers from
verified compact records when the public root has no static samplers.
Direct and indirect draws validate the actual heap view at each ordinal.
For a reflected structured SRV, graphics translation can prove that every
read is a fixed SMEM byte offset. Only then may a RAW byte-stride descriptor
cover the whole records and the entire proven byte range. Indexed VMEM,
dynamic offsets, descriptor size queries and guest VA reads exclude this
case. Format, alignment, backing resource and lease checks still apply.
The standard graphics descriptor
(0x50), extended descriptor (0x1E0) and stream (0x2B0) use the same
[stage preparation and linkage checks](../d3d12_xs/core/device/device_pso_creation.cpp).
Replacing any stage discards the caller's cached driver blob on the
private copy. Desktop-only stages keep their original cache.
Single-node graphics streams validate guest code, resources, root layout
and linkage before queueing. Self-contained streams submit DXC and driver
creation to the same workers as Compute. Streams borrowing layout pointers,
rectangle GS synthesis and table UAV reflection finish synchronously.
The temporary queue identity covers the guest stages, host root and fixed
state. Only the validated DXIL stream is eligible for the driver library.
Unprimed static samplers restrict reuse to the process. Each guest view
retains its own names and private data. Draw, ExecuteIndirect, residency
and cached-blob requests wait for publication and propagate failures.

The native device uses a shared pool for cache loads, compilation and PSO
creation. It uses half the physical cores of the processor group, with a
minimum of one and a maximum of eight workers. Hosts with at most 16 GiB
of RAM use at most four. An explicit lower worker limit takes precedence.
The existing pressure checks continue to restrict cold work.

The [startup counter](../d3d12_xs/translated/startup_prewarm.h) counts each
accepted native background owner once through publication, including jobs
already picked up by workers. The presenter shows completed, cached, compiled,
running, waiting and failed counts plus elapsed time independently of the
optional HUD. Running counts owners inside a cache lookup or cold build.
Waiting includes queued owners and those awaiting publication. A lookup
that requeues or joins an existing job releases its running count. GameInput
queries `BoxPcXsStartupInputHoldV1` and pauses script time during this batch.
The first fenced Present starts the earliest possible three-second quiet
interval. Synchronous graphics stream creation keeps the producer active
between enqueue bursts. A later fenced Present confirms all owners have
finished and no stream submission interrupted the quiet interval. Neither
input polling nor a long pause on a loading frame can release the hold.
PSO telemetry reports this same snapshot and paused time. The startup
worker totals split at the first native library lookup. Stage time includes
source unpacking, DXC, validation, shared-stage waits and key generation.
Pipeline time includes lookup, driver creation and storage. Both include
completed callbacks on cache hits. Failure counts use the same boundary.
Simultaneous workers contribute overlapping time. Subsequent
streaming jobs cannot freeze gameplay again. A failed job is terminal for
progress and remains an error for its consumers.

Pixel-frequency shaders with conservative depth output use screen-linear
centroid position. Other interpolants retain their original qualifiers.
Wave32 pixel MBCNT with an all-ones mask uses the low five bits of the
host lane index for LO and preserves the addend for HI. The helper-lane
profile requires waves of at least 32 lanes. A variable mask or a guest
Wave64 requires a separate proof of lane correspondence.
Low-half quad agreement is tracked separately from whole-register agreement.
Implicit texture gradients still require defined coordinates for the quad.

The [internal DXBC helpers](../d3d12_xs/translated/translated_runtime_helpers.h)
reuse at most 64 compiled passes per process, matching source bytes, source
name, entry, profile, flags and ordered macro definitions. The first use
requires the system compiler. Compiled shaders stay in memory. The native
library persists driver PSOs alongside the scheduling hints described above.

Scarlett PSO topology 19 requires a signature-compatible rectangle
geometry shader and disabled face culling. Topology 32 requires quad
index expansion on direct draws. Both use triangle state on the host.
An indirect quad draw needs conversion of its GPU-generated arguments
and is rejected until such conversion is available. Unknown topology
values fail at PSO creation.

Vertex fetch
and vertex ID feed the VS. The signature links interpolated and flat rows.
PS exports carry the target mask and depth flag into pipeline validation.
A terminal EXP_NULL requires a validated kill or a real UAV store without
color, depth or mask output. DB_SHADER_CONTROL selects early depth testing
when requested and compatible with those exports. At an EXEC split the
untouched complement can reuse a uniform VGPR from the parent until another
selection or reconvergence invalidates that proof.
The bounded stage cache compares the full guest container, stage and
consumer flat-row mask for a VS or MS. Each of 256 buckets shares
512 KiB of guest and DXIL bytes across at most 64 entries and evicts
the least recently used entry first. It reuses successful translations
and deterministic unsupported results. Concurrent requests join before
decompression. The owner lowers and compiles outside the bucket lock.
Transient failures wake the waiting requests and permit a later retry.
Linkage, root and target checks run for each PSO. The compiled blobs
remain live across driver retries. Dual-source blending consumes both
floating-point color exports on a single compatible render target.
A pass without a pixel shader requires a depth format. Retaining color
attachments in that pass requires active depth or stencil testing and
disabled color writes, blending, logic operations and alpha-to-coverage.
The same checks apply when a color-exporting pixel shader runs without
color attachments. Its discard, depth and UAV effects still execute.

Vertex M0 indexing can address a contiguous defined prefix. An undefined
in-file index faults before publication. A checked vertex selection omits
pending VMEM results from the value expression. Selecting one faults and
does not retire the pending load. A dynamic GETPC table load checks
both words of the signed offset and carry chain, alignment and the entire
read range. Scalar loads also require a counted table, a matching ADD
and ADDC pair and full EXEC. Shared straight-line successors retain
original GETPC addresses when placed after a second incoming edge.
These checks require a vertex-visible fault UAV.

Mesh and Pixel shaders can declare table SRVs that no instruction
loads. Pixel also supports untouched table CBVs. Omitting an entry
from the access plan requires the complete physical dictionary, matching
reflection and a matching root range at creation. A Pixel declaration
also requires the original root flags and excludes table projection.
Root SRVs retain their VA identity and cannot establish a table span.
The translator still rejects a loaded descriptor with no verified use.
An unused static sampler still has to match the guest root, including
its visibility and sampler state, even when all samples use the heap.
An outstanding VMEM read may cross a scalar loop only if the same writer
and issue age reach the latch unchanged. Consumers still require a wait.
An aligned dynamic relative read can select among sparse mesh registers.
If the selected register is unavailable, the group suppresses its exports
and reports the invalid selection. This path excludes observable stores.

[Vertex and mesh control flow](../d3d12_xs/translated/native_graphics_flow.h)
tracks saved EXEC scopes across forward branches. At a scalar loop header
the entry and back edge must agree on every assumption used by the body.
Translation repeats the loop analysis when merging edges loses a definition
or a uniform value. Each uniform break contributes its own register and
wait state to the destination before subsequent loop writes. Only the
stable iteration supplies exits. A wave-wide test normally needs a
uniform predicate or a proven single participant. For a Wave64 mesh vote
confined to the current EXEC, the group can combine both halves in LDS
and resume the exact nested guards. The branch reads the combined result
while later vector instructions retain the original per-lane VCC.
Inside a loop this vote may run at the converged preheader only when
the entry EXEC is unchanged and no path writes either source word.
Mesh reductions track the contributing lanes through DPP, row exchange
and scalar broadcasts. An unsigned min, max or bitwise OR may use group
memory only after all 64 inputs and the neutral value are proven. Inside
a convergent loop, retired lanes stop writing and still reach every group
barrier until all waves finish. Forward branches retain their pending PC
when enclosing guards are suspended for the reduction.
Complementary EXEC arms share the scalar memory scoreboard.
An initial scalar bypass may skip the sibling block and a loop update.
The actual back edge determines which update belongs to the loop.
Vertex branches can reach cold blocks after ENDPGM. Reordering verifies
instruction boundaries and preserves original GETPC addresses.
For relative vertex reads, known bits of M0 exclude unreachable
VGPRs. Every possible source still needs a definition and completed loads.
An out-of-range relative read selects VGPR0. A read-only loop with an
independent scalar limit may retire lanes individually when both exits
restore the same EXEC and no lane exchange or scalar result escapes.
An early exit and the latch may each clear lanes from the same remaining
mask. The initial jump can bypass the continuation update. Each exit
must still reach the matching restore at an instruction boundary.
Mesh DS reads and cross-lane exchanges share Compute's LGKM issue ages.
READ2 retires both words together. An unrelated ALU instruction can run
before the wait, but neither word can be consumed or overwritten early.
A read-only descriptor loop can use
the per-lane heap index when equality on one unchanged VGPR partitions
the active lanes and the latch removes precisely the selected lanes.
The load's actual VM write set must preserve that key. Private scalar
definitions expire at loop exit. Wave64 mesh BITSET reads a ready numeric
SGPR, uses the low five bits of the bit index and preserves SCC. It cannot
use a saved lane mask as a numeric word. At a converged mesh read of the first
lane, each guest wave publishes one DWORD per instruction site before a
group barrier. These words and mesh allocation scratch share the 28 KiB
budget with guest LDS and mesh DS_SWIZZLE exchanges. Nested EXEC guards
record each thread's depth before a rendezvous and resume the same
guards afterwards. Independent swizzles share a group snapshot indexed
by the guest thread number.
Inactive sources contribute zero. The exchange requires converged
barriers and consumers must observe the guest LGKM wait.
Mesh exports snapshot
positions, parameters and triangles before register reuse. The translator
proves allocation limits and write coverage before emitting a single
converged `SetMeshOutputCounts`. [Count checks](../d3d12_xs/translated/native_mesh_counts.h)
prove positive bounded vertex and primitive counts on the surviving path.
A bound on the allocating lane alone cannot prove that every producing
wave supplies the required exports. A periodic input can prove that all
waves broadcast the same first lane value without making every lane
uniform. For bounded counts with wave-dependent prefixes, each export
keeps its own EXEC predicate. The group compares coverage with the actual
request from lane zero before setting the host counts. A missing producer
cancels that group's exports and records a fault in a private root UAV.
The submission checks the fault after the fence and before publishing
guest memory. An empty mesh still requires both the disabled position
and the culled primitive. Unbounded counts and unproven register sources
fail translation.

[Amplification](../d3d12_xs/translated/native_amplification.h) reads the
native task record at directory offset 56. It tracks the payload store
and indirect launch addresses separately. Split stores snapshot their
source values at issue and must cover each launch word exactly once.
The supported launch is
group-uniform and one-dimensional with no user resources. The
[mesh consumer](../d3d12_xs/translated/native_graphics_payload.h)
checks the complete load range and VM waits. The stream linker requires
identical payload sizes even when MS precedes AS in the stream.

VS and MS emit position in the first host register. PS reserves that
register when consuming position or user parameters. A position-only
PS can therefore use either producer with additional outputs. For user
parameters, linkage checks the entire prefix up to the last PS row,
including holes, component masks, packed half channels and clip semantics.
The PS is prepared before the VS or MS in both creation paths. Stream
translation saves the producer offset while parsing other subobjects.
Short rows can share a register only if their host interpolation modes
match. A flat floating-point PS input therefore marks the corresponding
producer row `nointerpolation`. Packed half pairs already travel as integers.
The producer may append unconsumed rows. An extra POS1 still controls
clipping when the PS omits the trailing clip parameter. Two equally wide
rows cannot trade clip and ordinary semantics. Explicit half interpolation uses shader
model 6.1 barycentrics and the original vertex values. VS and MS transport
two half components per DWORD in logical row order. PS extracts the bits
at each vertex before interpolation and preserves raw bits for flat inputs.
Scalar alternatives carry their own half rounding mode. A disagreement
at a join or an EXECZ bypass can leave rounding ambiguous after a MODE write.
A later rounded interpolation requires a known direction or an explicit
reset. The primitive mask follows the pixel user SGPRs and keeps its
identity through scalar moves. Fixed VGPR lanes can hold symbolic
descriptor words and straight-line scalar snapshots across SGPR reuse.
Arbitrary numeric lane exchange still requires a proven guest lane mapping.
For a pure mask calculation, a bypass can avoid reading an undefined
scalar only when every possible comparison result forces the same
outgoing branch. Temporary masks and SCC cannot escape that bypass.
An intervening VGPR zero write is retained on both paths when the
bypassing edge already carries a defined zero and has no outstanding
write. Interleaved scalar continuations may be regrouped only when each
instruction belongs to a single arm before the shared exit. All branches
and original GETPC locations follow the moved ranges.
Pixel paths that re-enter whole-quad mode require a proven helper-lane
state and restore live coverage before export. Between kills, a live quad
may split into opposite predicated ALU arms using a fresh copy of its
parent EXEC. Only words defined on both arms survive the restore.
A scalar branch can narrow the surviving set again, provided its local
save is consumed before the join. A straight-line SAVEEXEC region can
reuse the old mask register while a separate intact parent still
supplies the restore. An EXECZ bypass supplies no active lanes to the selected partition.
Its scalar state and pending reads still participate in the merge.
Uniform alternatives can each restore covered execution from whole-quad
mode. Both arms must agree at the join before the shader can export.
A parent vote remains uniform across that split only if no arm replaced
its predicate. DPP16 moves support full row and bank masks with quad-local
broadcasts, exchanges and arbitrary four-corner selections in whole-quad
execution. With partial EXEC, fetch-inactive reads need a definition
at the first split for every source corner. With FI clear, an inactive
source contributes zero. `LocalQuadArm(e)` also accepts a wave-uniform
VCC vote (`selectedVote` with `flow.uniform[106]` and a defined
predicate 106) as the whole-quad proof when `selectedQuads` is
unavailable inside an open scalar selection; it still requires every
enclosing parent to retain whole quads, an enclosing join, and no
drain, exclusion, or enclosing loop.
READLANE and WRITELANE before WQM preserve the
availability of unrelated inputs. A sparse VGPR still requires a known
lane to restore its word. Lane IDs identify the current corner through a quad read without
assuming a particular host lane ordering. DPP issues no LGKM request.
DS_SWIZZLE exchanges in loops must retire before the latch
and cannot enter the loop pending. Inside a selected branch the four
corners reconverge before the exchange. A disabled source contributes
zero and only the recorded active path receives a write. A scalar loop
over surviving pixels can temporarily narrow EXEC if the matching save
restores the original live domain before the back edge.
Bit-drain loops must remove a proven set bit from the same mask snapshot
and preserve the enclosing EXEC domain. Unrolled scalar loads retain
their LGKM dependencies. A divergent first-lane read requiring helper
participation selects SM 6.7 and WaveOpsIncludeHelperLanes. The minimum
profile participates in the compiler key and the PSO owner checks wave
and shader-model support. A host wave cannot supply votes for a guest
wave spanning multiple host waves.
A pixel path can spill a scalar into a fixed guest lane and recover it
after SGPR reuse. A scalar branch retains a slot at its join only when
both inputs carry the same snapshot. Root words and fixed sampler
components retain their original identities. Sampling still checks
the complete descriptor. A different lane or a snapshot whose
definition does not dominate the read cannot supply the value.
For vertex and mesh programs, an exact complementary partition may use
an untouched inactive lane's incoming uniform value. The proof ends at
reconvergence. A scalar conditional restores a borrowed parent register
only when both edges copy back the same surviving definition.
An integer texel load from a fixed SRV preserves wave uniformity when
all address operands, including any mip, agree on every iteration.
Within a complete pixel quad, a fixed read-only table can also preserve
quad agreement through an integer fetch. Scalar loads and waits leave
the participating VGPRs intact. Their outstanding reads still require
the matching wait. For vertex sampling at an explicit mip, the proof
includes every address word, the sampler and the complete SRV. A heap
handle requires a uniform table index and an intact descriptor load.
Pixel BCNT and bit scans accept numeric words and preserve the
guest SCC rules without converting a raster predicate to a host ballot.
Vertex and pixel programs can read the first active lane when the source
VGPR is provably uniform. A pixel CNDMASK retains uniformity only when both
data operands and the selector are uniform in that EXEC domain. The proof
does not cover helper lanes added after a covered write.
Inside an EXECZ arm, independent register arithmetic preserves a
selected value's uniformity. Overwriting that register with a varying
result ends the proof. Flat pixel inputs can also prove agreement within
one quad through register arithmetic and a fixed structured SRV read.
This allows implicit gradients in a descriptor partition selected by
complete quads. It cannot justify a wave-wide vote or first-lane read.
Branch joins retain quad agreement when one incoming value is uniform
across the wave and the other is uniform within the quad. Nested implicit
samples require every enclosing selection to preserve complete quads
or a proven coordinate snapshot at the split. Removing the former
`flow.Selected()` early exit from `QuadOperands()` does not relax that
rule: an open forward selection still resolves coordinates through its
parent (`survivorInputs` for a Surviving parent, otherwise the first
non-whole-quad parent entry or `quadEntry`), never from definitions
made only inside the current arm.
Wave32 and Wave64 descriptor partitions require matching mask widths
through WREXEC and the final restore. Resource and sampler keys may be
captured in either order. A key SGPR may be reused only after the SMEM
snapshot. A saved pre-WQM coverage mask can exclude helpers from a
selected UAV store until its identity changes or a kill changes coverage.
Loop-local pixel interpolation requires an intact primitive mask, a
complete pair before the latch and unchanged barycentric inputs.
For a bias sample over intact quads, a fixed sampler, a scalar resource
and wave-uniform coordinates and bias establish the same result in every
lane. This proof applies to each returned channel.
For descriptor partitions, the compiler checks
the key, remaining mask and final EXEC restore. Per-lane descriptor
selection requires the same key for each resource in the partition.
SDWA integer-to-float conversion selects and
extends the component, then scales the result before applying saturation.
[Pixel control flow](../d3d12_xs/translated/native_graphics_wave.h)
uses a scalar VCC test only when the comparison and mask operations
prove that all active lanes agree. SCC and VCC loops use the same
back-edge intersection for register definitions, descriptor alternatives
and uniformity. A folded READFIRSTLANE requires that proof on every trip.
Pending VM reads may cross a latch if the header starts with a full VM
wait. The exit path must retire them independently. Forward branches intersect incoming
definitions. Acyclic regions with shared tails use common postdominators
to order both paths before the join. Guards sharing an ELSE arm each
contribute to the intersection of bypass states. A wait in that arm
retires reads only on paths that execute it. A zero guard can defer a
scalar read until a uniform vote excludes every undefined path.
When two branches share a terminal MOV EXEC, each branch must prove its
own save and restore. A guard that skips the shared suffix can use a
local copy of its straight-line instructions. Incoming edges retain
their entry points and GETPC uses the original addresses. For GETPC
inside a Selected EXECZ region with a join, the destination pair is
held in temporary words written under `if(active)` and discarded at
the join, like other selected words.
Scheduling instructions that preserve EXEC and
VGPRs retain a selected lane's uniform values. Waits still retire normally.
Pixel loops with a shrinking EXEC preserve the last VGPR values of
exiting lanes. A nested equality exit can advance one VGPR by one
modulo 2^32 if the other operand is invariant. A signed GE exit can carry
the next index in another VGPR when every iteration copies and advances
it unconditionally. No child selection may overwrite the limit or bypass
the step. Fixed descriptor reloads must pass binding and wait checks
on each trip. Loop-local scalars cannot escape. Selected fixed-trip SCC
loops use the same bounded expansion as compute programs. The emitter
checks every trip, then combines consecutive identical bodies into a
fixed-count HLSL loop only when temporary values stay inside the body.
A selected scalar loop merges pending vector reads at its header. The
preheader, back edges and exit all enforce waits before reads or overwrites.
A DWORD counter with an SCC latch can use the same unsigned range proof
on Wave32 and Wave64. Dominating equality and unsigned lower-bound tests
constrain the limit. An equality latch also requires a starting value
below the proven minimum. Lane votes retain their separate width checks.
Large pixel programs share one EXEC guard across adjacent VGPR assignments
after the last control-flow edit. Each other statement ends the group.
A saved EXEC followed by CMPX can restore its direct parent without
an EXECZ bypass. `CanReacquireCoverage()` additionally requires that
no drain, repeat, or inline restore is active, so coverage cannot be
reacquired through a survivor-register MOV in those states. A scalar
MOV to the survivor register is otherwise admitted only for source
EXEC (126), or for a scalar constant when `HasSurvivorRestore(e)`
holds.
A shrinking EXEC loop can exit when a unit counter
reaches an inclusive unsigned bound and the selected mask covers EXEC.
Bounded repetitions can remove individual lanes from the remaining
mask. Each exit contributes its own register state to the restore.
A word defined only on one exit cannot be read after reconvergence.
Within a selected Wave32 or Wave64 pixel region, [lane analysis](../d3d12_xs/translated/native_graphics_reduction.h)
tracks the input set of each DPP and PERMLANEX16 result. READLANE can
consume a complete unsigned minimum, maximum or bitwise OR with the
correct identity and a matching EXEC restore. Intermediate VGPRs cannot
escape. A Wave64 reduction must combine both halves before exposing its
scalar result. READFIRSTLANE selects the lowest participating lane in each
raster wave partition. Quad operations carry helper contributions into and
out of the host wave reduction during whole-quad execution. A non-helper
reduction may also run inside a scalar arm when the vote is uniform for
the participating lanes and the arm restores EXEC before its own exit.
An inline logical right shift by at least 16 bits bounds the selected
DWORDs. MAX_U32 and OR preserve this bound with zero as their neutral
input. The scalar result can bound a strict unsigned loop comparison,
without granting table alignment. A VGPR overwrite or a control-flow
join ends the local input proof.
In selected Wave32 whole-quad execution, FF1 of the intersection with
raster coverage can produce an empty election. Subsequent READLANE data
and its comparison stay restricted to that same coverage domain.
On Wave64, paired MBCNT operations on all-ones masks may recover the
quad corner if every consumer discards the higher lane bits before a
branch or a side effect. A fixed lane read can reuse a dead predicate
only after invalidating both words and protecting all EXEC saves.
Scalar branches preserve a selected VCC vote through a join only when
both paths retain the same selection. A selected MOV to VCC (106/107)
is likewise kept in temporary words under the active mask, clears both
vote proofs, and cannot supply a wave vote after the join.
A signed ascending counter needs
a nonnegative initial value, a bounded endpoint and a proven increment.
Checked code addresses have distinct register tags from numeric bounds.
Numeric Wave64 VCC halves support independent bitwise operations and
shifts. A write to either word invalidates the old vote. After a kill,
both compact and extended carry instructions require a surviving EXEC
restore and a valid incoming predicate when they consume a carry.
For 24-bit multiply-add, wave agreement includes the full-width addend
before any aliased destination is overwritten.
A bounded scalar loop inside a narrowed EXEC still executes with an
empty mask when no EXECZ branch skips it. Each trip requires proven
constant operands, an unambiguous latch and a known SCC decision.
In a selected Pixel Shader branch, a compact MAD or FMA with a literal
factor or addend preserves agreement when both register inputs agree.
`CoverageInstruction` admits MAD kind `0x12b` under the same masked,
non-exchange gates as kinds `0x181` and `0x101`–`0x127` in Empty,
SurvivingSubset, and qualifying inline-live selected scopes.
Full-DWORD binary integer SDWA operations check the register bank of
each operand before publishing wave or quad agreement. A conditional
load bypass can replay an inline VGPR move only after proving the vote
on every possible scalar comparison result. A later vote cannot use
the previous value of the overwritten register.
When two scalar guards share an alternative, each bypass executes its own
register moves before the merge. Moving a shared continuation preserves
incoming targets and the original GETPC addresses. An inner selected
counter can run within a scalar loop only when its complete parent EXEC
is restored before the enclosing latch. Spill presence alone no longer
rejects `SelectedCounter`; the enclosing loop latch instead requires
identical spill state (`e.state.spills==entry.spills`) on entry and
back edge. Wave64 exit masks require both
words. A scalar READFIRSTLANE result leaves a same-numbered VGPR intact.
An ordinary shrinking-mask loop can carry a pending scalar load only
when its destination is disjoint from the saved masks and loop writes.
The exit retains the incoming wait requirement for the zero-trip path.
Selected Wave32 BCNT reads a ballot of a proven EXEC subset before
overwriting a source SGPR. It updates SCC with the count and excludes
raster helpers outside whole-quad mode. Neither the count nor its SCC
proof authorizes a fixed-lane read on another path.
GET_LOD in partial EXEC requires a static resource and sampler and
defined spatial coordinates at all four corners. The query runs before
the lane guard and only active lanes receive the result.
Quads that stay complete until a later EXEC split retain newly defined
gradient inputs on their inactive corners. This does not publish those
registers on an earlier empty-EXEC bypass to the same join.
Uniform VGPRs remain usable across independent scalar loads and ALU
writes inside a selected branch. A wave-uniform scalar branch restores
the incoming facts on the alternate arm and intersects both sets at the
join. Varying VCC branches vote on participating raster lanes within
one host wave. Wave32 selects one ballot DWORD and Wave64 combines the
aligned pair. Bits beyond the host width have no participants. This
rule cannot supply an arbitrary fixed console lane. Covered execution excludes
helpers, while whole-quad execution includes them. FF1 can select a
READLANE source only while the nonempty mask and index proofs hold.
VS and MS keep scalar edges into shared tails separate from EXECZ
bypasses until the join. Complementary partitions preserve parent
uniformity only for unmodified words fully defined on both paths.
VCCZ and VCCNZ apply the matching conditional definitions independently
to each successor, preserving pending loads and sparse register spills.
Both stages capture address agreement before an image load overwrites
its coordinate registers. A comparison in a pair of
fall-through EXEC partitions cannot replace the saved parent mask or
pass its predicate into the opposite arm. `RegisterInstruction` routes
`ANDN2 EXEC, saved, EXEC` to `Complement` before generic `Exclude`
when a live selection exists or no specialized Exclude owner (sibling
kill, repeat, drain, or a selected-scope latch) claims it. In
`Complement`, the `survivorArm` exception applies only after a kill
with `beforeSelect==Surviving`, `src==survivors`, a live parent mask of
Surviving scope, no drain, repeat, or inlineRestore and no other
excluded, test, null, discarded, or retired-survivor state, no open
flow, expanded, saved-subset, local-save, or inline-narrowing state,
and no pending scalar source; the opposite arm is then the complement
within the recorded survivor mask and closes no enclosing selection.
Branch targets must land on instruction
boundaries. This includes two crossing conditional branches with no
unconditional jump. A selected scalar branch restores the incoming state
on the second arm and predicates both arms on active lanes. A shared
empty-wave exit requires a proven empty survivor mask and a null export.
An IF arm may jump over that block into the join only when the decoded
null terminal ends exactly at the ELSE entry. A loop entered below its
update block can execute a separate first iteration. Its inverted latch
skips the remaining loop on exit. Both copies retain the same register
checks and external branches must preserve the single entry.
A loop with an SCC test at the top and an unconditional back edge
executes its initial test before the body. Subsequent tests follow the
update block, preserving continue edges and any shared EXEC restore.
Nested loop headers retain only uniform values that stay
uniform on the back edge. If a table descriptor word loses its identity
at the latch, the compiler discards that fact at the header and lowers
the loop again. A use before a fresh definition on every path is rejected.
An EXECZ arm can load an image under its lane mask, but a descriptor
defined only inside the arm cannot be used after the join. Within such
an arm, `SelectedMaskCopy` may relocate a static descriptor pair from
a non-pending even source below 105 with consecutive tag words, as
opaque tag words, to an even destination protected by `CanSave` and
temporary-word allocation; the pair keeps its view tag for Buffer/Image
validation and does not become numeric data. Guarded
scalar loads and comparisons track the selected arm and its waits. Image
atomics (typed 32-bit and paired 64-bit maximum) also execute in a
Selected scope derived from Covered or Surviving lanes, including the
predicated form without a join and the EXECZ arm, and in a proven
Surviving scope. A selection inside LiveQuad may write an image only
after AND_SAVEEXEC has excluded helpers using the current survivor
mask. Complementing or restoring EXEC invalidates that proof. Definitions
made inside the arm still cannot escape the join.
A VCC test can cross independent instructions while its predicate stays
valid. Killing pixels invalidates saved temporary parent masks so that
a later restore cannot revive discarded pixels. Complementary
EXEC paths intersect definitions and packed-value metadata. A coverage-only
pixel shader uses the guest kill predicate and a null export without
inventing a color output.

The graphics proxy retains a binding plan for shaders compiled against
the guest root. PSO creation matches stage visibility, register, space, type and table
ordinal against the root catalog. Draw recording checks live table leases,
all required constant words and the selected sampler. Structured SRVs
retain their DWORD-aligned guest stride. Recording requires a RAW view
with a 16-byte aligned base, a matching stride and a whole number of
elements. An unaligned origin needs an exact aligned shadow. A pixel shader can
index the sampler heap with a root word scaled by the descriptor size
(16 bytes) when SFI0 declares the heap. An index computed from a CBV
uses the same per-command snapshot of sampler classes as compute. Only
a covered invocation reports a bad index or filter through the shared
fault UAV. Quad helpers supply derivatives without publishing faults.
Implicit samples under narrowed EXEC require defined whole-quad
coordinates before computing gradients. Bitwise combinations of masks
that agree within each quad preserve that property in whole-quad scope.
Paired shifts require agreement for both words and the shift count.
Carry propagation also checks the incoming predicate. A sample through
a single proven sampler can preserve agreement when all coordinates and
the bias agree. A varying interpolant mixed into a coordinate ends it.
At an EXECZ join a fully selected quad can replace a wave constant with a
quad constant only if both incoming values are defined. Pending loads
still require their original waits. Direct and indirect draws use
the same validation and keep the upload alive through retirement.
At an implicit sample inside a divergent scalar branch, all four lanes
must have ready coordinates on entry. The emitter reconverges at the
sample to take spatial derivatives from updated and retained VGPRs, then
resumes the recorded branch paths before reading descriptors or samplers.
A local primitive mask in M0 expires at the first bypass join unless a
dominating load already established it. Interpolation pairs must complete
within the same arm. Only active pixels receive the completed value.
A varying READFIRSTLANE elects the lowest participating guest lane in
each supported partition. Covered pixel votes exclude helpers and use
the SM 6.7 helper-aware path for broadcast. A local uniformity proof
expires when the selected EXEC scope changes.
Vertex and pixel partitions can extract a split texture extent with
ALIGNBIT from the current waited descriptor. A vertex scalar bitfield
result can escape the partition only with a uniform resource key.
Indirect commands that change root
arguments require additional validation and are rejected on this path.

Graphics UAVs keep the original table register, space and ordinal. FSSM
`0x303` requires matching UAV reflection. Each binding has one physical
type, with no runtime alias selector. Recording validates the leased view
before publishing the corresponding writer range. Only touched texture
subresources enter temporary UAV state. The post-draw barrier orders
writes before restoring temporary transitions. Explicit guest UAV state
is preserved. Pixel writes require covered execution outside helper scopes,
which includes Covered- or Surviving-derived selected scopes and the
proven Surviving scope; Quad and LiveQuad derived scopes remain excluded.

Integer image atomics use an R32_UINT 2D UAV. A 64-bit unsigned maximum
uses a single interlocked operation on an R32G32_UINT view, with the low
word first. This path requires a matching PSV atomic flag, SFI0 integer
and typed atomic capabilities, Shader Model 6.6 and device support for
typed 64-bit atomics. It cannot share a view with ordinary image accesses.
The GPU readback checks a maximum whose high word increases while the
low word decreases. Exactly one pixel must receive the original pair
when GLC requests the old value. Separate buffer and texture counters
check all 64 covered pixels.

Root SRVs keep the two user SGPRs symbolic. The buffer decoder validates
the reconstructed byte stride, record count and format. Recording resolves
the exact VA against registered resources, native uploads or readable UMA
and retains the backing for the command list. Static accesses require a
sufficient readable prefix. For dynamic accesses, both PSO entry points
append a host constant with the live byte bound. Direct heap reads share
the compute metadata helpers and bind the live stride SRV. These additions
preserve the guest parameter order and static samplers. Register collisions
or a cost above 64 DWORDs reject the extension.

Run `scarlett_pipeline_stream` to validate real PSO creation, two uniform
colors and an interpolated 8×8 gradient on the GPU. These checks unwrap
the graphics proxy. The dynamic sampler case submits Draw and ExecuteIndirect
through the Scarlett command list and queue against the same PSO, then
checks 32 clamp and 32 wrap pixels. It rejects missing constant words
and unwritten samplers. The same draws check nested wave32 and wave64
loops, a bypassed load, descriptor reloads and a selected texel. Stale
loop-carried bindings are rejected. The guest gradient runs
both without a descriptor heap and with indexed structured positions.
An incompatible stride must fail even when the RAW byte range is identical.
The suite also checks invalid export offsets,
sparse rows, interleaved and masked P1/P2 pairs, an M0 load bypassed
by a scalar branch, duplicate exports and mismatched
signature rows. Two direct typed SRVs in separate draws supply distinct
colors and positions. The non-indexed vertex ID begins at zero for each
draw even when the IA start vertex changes. On mesh-capable adapters the same guest queue checks
fixed and bounded dynamic mesh counts, task payload reads, clipping and
zero-child dispatch. Title submission is checked separately.

Run the GPU case `wide_table_gpu_readback` for a synthetic compressed store,
invalid zlib, unknown instruction, root mismatch, and two different values
written through the standard and extended device slots. The fixture also
repeats the first input after the second to check reuse against GPU output.
It also rewrites one heap slot across RAW and structured views, checks
nonzero byte offsets and rejects an incorrect stride and a truncated UAV.
Additional cases exercise SGPR and VGPR half operands, separately rounded
MAC, branch-selected sampler heaps and static sampler aliases. A physical
remap can equate static sampler states only with a complete compact PRIV
table consistent with FSSM ordinals and PSV registers and spaces.
If re-enumeration drops a static state, a moved table, an unchanged
used sampler and a reversal of shared registers in the same space are
required. The host PSO owns the original compact state. The instruction
must match its complete inline sampler words.

Both GPU cases use the ordinary runtime build. Select the test executable
and the case through `build.ps1 -Tests` and `-TestArgs`. The compute and
graphics entry points take their inputs through the same device ABI used
by the runner.

The GDKX extended graphics and compute creation slots (0x1E0 and 0x1F0)
validate descriptor tags, counts and active payloads before creating a PSO.
Default pixel options, graphics shader limits, tessellation parameters and
compute shader limits are accepted. Non-default hardware-specific extensions
and graphics depth/stencil extensions return E_NOTIMPL; invalid tags or
duplicate descriptors return E_INVALIDARG. The compute PSO proxy retains the
original bytecode and root signature and supports GetComputeDesc with the
default shader-limits descriptor.

Graphics descriptors and slot 0x2B0 streams share integer render-target
blend normalization. The stream collects formats before emitting blend
state, independent of order. Shared blend state is expanded only when an
integer target needs blending disabled. Other targets retain their factors
and write masks. The GPU case `scarlett_pipeline_stream` exercises mixed
UNORM/UINT attachments in both orders and checks caller bytes are unchanged.

A recipe without a supported path does not produce a replacement shader or PSO.
Native-compatible D3D12 Pipeline Library entries remain driver-scoped. The
`.psolib` filenames include hardware identity, driver version, and compatibility
DLL content hash. Pipeline identity includes the serialized host root signature,
ordered host shader bytecode and fixed state. A library hit is not coverage for
a missing shader recipe.

Compute proxies retain the guest descriptor, name and private data per
object. Metadata access never waits for a shared build. First use promotes
the keyed background job. Residency calls propagate its failure. Shutdown
cancels queued background work and drains promoted requests. Compressed
source is transient and shares a 512 MiB budget. A producer waiting for
space checks whether commit pressure has paused background compilation
and returns `E_OUTOFMEMORY` if the queue still cannot admit its input.
Only the native pipeline library persists compiled pipelines.

Shared resource classification still handles real PSV0 reflection. Direct
heap access, opaque addressing and incomplete reflection remain conservative
for UAV ordering and cannot certify an indirect-clamp input as immutable.
The native Compute ABI and common Direct/Indirect recording machinery are kept.

## Shared interfaces

- `common/scarlett_native_unwrap.h` defines native COM unwrapping and external compute notifications for the FidelityFX bridge.
- `common/pc_compat_config.h` defines console profiles and reads runtime configuration.
- `xmem` and `xcrdapi` provide mapping, write-watch and storage-write notifications.
- Translated uploads that can skip a single all-zero subresource check the
  complete storage span with guarded UMA streaming loads before computing the
  dedup digest. A populated subresource still uses the full digest and upload
  path. Placed textures remain eligible for streaming rechecks when data arrives.
- D3D12 UMA/SRV CPU and GPU detilers consume the same measured GF(2) equations as `xg_xs`: 2D 64KB S/D T, 4KB S/D X, 64KB Z/S/D/R X and their SDK-supported thin/thick 3D variants. XOR mip tails read the entire shared tile; array indices and full coordinates contribute to the address. GPU staging packs active volume slabs and passes the equation masks as root constants. The ordinary S/D fast path remains separate from the XOR equation. XG and CPU UMA share `rdna2::xorTileRow` for full-coordinate XOR addressing and `rdna2::planMipTail` / `mipTailLocation` for packed-tail geometry. XG ABI tail metadata is intentionally distinct from the physical transfer window. Ordinary Z/R enum values are not aliases for S/D or X modes; GDKX 261000 PC tools reject the tested explicit ordinary Z/R descriptors. Unknown color render-target layout resolves to 64KB_R_X as in the reference resource policy. XG and D3D12 share 1D/2D/3D linear mip pitch/offset calculation with smallest-first storage and NPOT padding. Linear volumes reserve one complete mip chain per base-depth slice; active depth shrinks per mip, and synchronous/asynchronous CPU uploads use the complete-chain depth stride. Ordinary and XOR tiled volumes share `ScarlettSubresourceStorage` for physical segment count, stride, enclosing span and packed size. CPU staging and GPU staging share `uma_subresource_transfer.h` for segment traversal and packed copies, copying only active tiled segments; CPU detile accepts packed input only through an explicit representation. Short physical source windows are rejected, not guessed as packed. Sparse resident mip snapshots in `srv_backing_resident_mips.h` and tiled all-zero detection use the same `VisitStorageSegments` walker as CPU/GPU packed copies, preserving guard pages between mips. Failed snapshots clear their output rather than retaining stale or partial data. `uma_payload_digest.h` owns the full 128-bit payload hash independently of scheduling: its 32-byte lane buffering makes digest results independent of update boundaries while preserving the legacy single-buffer digest. Translated tiled-texture scan, dedup digest, exact-copy digest, background hash and dirty-range checks now use the packed slab domain (no inter-slab holes). The alias probe requires a single affine CPU mapping for all active slabs; incompatible mappings decline this path. Linear uploads use active per-depth-slice transfer segments, excluding inter-mip holes. Synchronous linear upload falls back to a packed snapshot for non-affine CPU aliases. GPU staging resolves each physical segment again at copy time rather than retaining a preflight CPU alias. Single and batched GPU recording share mip constants and dispatch geometry. Shared tail tiles and intra-slab padding are still included; this is a storage-segment hash, not a logical-texel hash. The local 256B_S volume extension is not covered by the GDKX 261000 PC-tool oracle. `d3d12_xs_texture_layout_test.exe --sdk-linear`, `--sdk-additive`, `--sdk-xor`, and `--gpu-xor` exercise independent SDK address comparisons and production GPU detile/readback; `--gpu-sdk` checks the same tiled allocations against SDK byte addresses, CPU detile, native GPU readback and inverse CPU tiling of the mapped native footprints. `TransferSubresource` shares the CPU address walk for both directions; `TileSubresourceFromLinear` writes only active elements, preserving neighbouring mip and padding bytes. This inverse kernel operates on accessible storage; arbitrary tiled GPU-to-title UMA publication and fence/mapping lifetime integration remain unsupported by this kernel alone.

## Resource synchronization and indirect dispatch

### Queue admission and address waits

Zero-count title submissions leave queue state and asynchronous work unchanged.
Queues reject bundles at admission, before wait segmentation or native
submission. Bundles execute through a direct list's `ExecuteBundle` entry.
Nonempty invalid batches preserve the first dependency error, which later
queue waits and signals report.

Recorded value waits distinguish an unmet comparison from an invalid
dependency. An unfinished producer retains the consumer at its existing wait
boundary. After a failed CPU read, an address Windows confirms is inaccessible
with no pending producer fails the queue with `ERROR_NOACCESS`. A following
signal cannot publish work the queue did not execute. [Title queue admission](../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [Address wait scheduling](../d3d12_xs/core/queue_state/queue_async_sync.cpp)

Native QWORD stores use write-once upload bytes. The recording retains each
upload page and its old offsets stay valid for closed-list replay after a
new page is allocated. [Marker recording](../d3d12_xs/scarlett_gpu_shared_memory.h) · [Native marker regression](../d3d12_xs/test_page_directory_refresh.cpp)

### Sparse Copy retirement

A CPU Sparse Copy flush reports the result of waiting on the last native
submission. A timeout leaves pending work or its submitted fence available for
retry. Once partial submission fails, consumer publication stays failed. The
queue and static geometry retirement use the emitted tail, which includes
native waits and tile-only mappings. If the original Signal failed, teardown
can submit a marker on the same queue and retire references after completion.

A SparseBuffer keeps its chunk mapped and its lease charged until the queue
accepts ownership of the NULL mapping. Unmap enqueue is transactional across
the operation and ownership records. When an incomplete consumer-fence
snapshot is retried, the queue constructs the replacement dependency set
before publishing its Complete status, retaining any earlier known fence
points and their maximum values. If allocation fails, the original points
and tile lease remain held and the snapshot stays Failed. Both idle
promotion and shutdown use this same adoption rule; neither can emit the
NULL mapping on a failed proof. The completion result for an identical
fresh dependency set may be reused within the current drain only.
Teardown drains accepted unmaps after their consumer fences and retains
resources and leases while completion is pending. A final owner with
unresolved GPU references retains them for the process lifetime.
The C04 GPU regression injects snapshot-adoption failure on idle promotion
and shutdown, checks that unmaps do not occur prematurely, and verifies
the original tile bytes after the gated consumer completes.
[Sparse queue and buffer](../d3d12_xs/memory/scarlett_sparse_buffer_pool.h) · [GPU regression](../d3d12_xs/tests/resources/c04_sparse_cross_queue_oracles.h)

Each live sparse geometry slice indexes the complete 64 KiB page span of its source and reserves space for its retirement record. A failed registration rolls back every published page entry. Unmapping any part of a slice withdraws the slice before descriptor purge, removes its full index span and transfers it to the retirement list without an allocation. The arena keeps the old bytes and physical pin until the copy fence, descriptor purge, consumer fence and staged-upload-use gates are satisfied; retirement does not depend on an artificial frame or elapsed-time grace period. [Sparse geometry pool](../d3d12_xs/srv_backing/srv_backing_decode.cpp) · [Sparse geometry GPU test](../d3d12_xs/test_writable_alias_gpu.cpp)

Static geometry also retains the slice while its initial upload is staged. The decoder takes the use before making the slice visible to withdrawal, the pending Copy takes it before the decoder returns, and the native slot takes it before Execute. A slice can return to the free list when its retirement record is the only holder and the other gates have passed.

### Buffer projections

Writable-family discovery and placed alias pools use the same XMem batch
reader. A capacity retry must observe the original mapping generation,
and each slice must fit the published spans. Large, sparse registry
queries check all overlapping texture registrations. A physical layout
lease protects mapped identity. CPU and GPU data authority follows the
existing ownership and submission contracts.
[Physical mapping reader](../d3d12_xs/memory/scarlett_mapped_identity.h) · [Resource registry](../d3d12_xs/core/device/scarlett_resource_registry.cpp)

Descriptor table leases retain the certified Buffer SRV ranges and the slots
whose source or projection still needs verification. A refresh reuses the
ranges in its requested interval and inspects only unresolved slots inside
that interval. Sparse inspection requires the lease's original title table,
CPU mirror stride and live heap generation. After recording an upload or copy,
a later range failure propagates to the command list. The full scan remains
available when the summary cannot establish coverage before recording.
[UMA table refresh](../d3d12_xs/core/uma/uma_buffer_refresh_tables.cpp) · [GPU regression](../d3d12_xs/tests/memory/p02_r09_uma_access_oracles.h)

Graphics, Compute and Indirect reuse the exact texture view windows of a
complete retained table lease for alias and depth checks. Sparse or direct
bindings still resolve the requested views. Immutable, fully materialized
read-only tables can keep an optional lease across a successful Present.
The existing reuse validation checks current bindings, and heap pressure
releases the optional reference before draining submissions.
[Recording access scan](../d3d12_xs/core/binding/cmdlist_compute_opt_state.cpp) · [Table retention](../d3d12_xs/descriptors/descriptor_tables.cpp)

For a direct draw or a graphics indirect chunk, the [buffer state tracker](../d3d12_xs/core/binding/compute_recording.cpp) combines vertex, index, constant and shader-resource reads of the same native allocation. Inline uploads restore these exact bits before drawing. Each chunk restores the backing state before writable shadow copies return their data. The [table resolver](../d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp) registers only the validated physical buffer views. A shadow's source remains a copy input.

For a registered title window, the native offset is the projection's origin plus the requested offset from the title base. The remaining range ends at the earlier of the logical window end and the native resource end. An explicit projection still has its own logical extent when its origin is zero. Root and IA access validate the resolved GPU address. Where the translated shader uses a bounded table, its descriptor uses the logical length. A direct root descriptor carries the GPU virtual address, so native hardware bounds cannot be inferred from that root parameter. [Registry](../d3d12_xs/scarlett_resource_registry.h) · [Microsoft root descriptors](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-descriptors-directly-in-the-root-signature)

Translated graphics publishes the current input layout's consumed vertex buffer slots with each IA bind. An unbound slot is published as a zero vertex buffer view so it cannot inherit the preceding draw's native stream. Resource resolution is confined to the slots that the current layout consumes and the title has bound. [IA translation](../d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp)

The desktop SDK requires 256-byte constant-buffer address alignment, while the GDKX 261000 Gen9 header defines 16 bytes. The desktop check applies to the resulting GPU address. Descriptor publication retains the title address and registration token separately from the normalized desktop descriptor. Projected UMA uploads keep the original guest-relative dirty-page coordinates and add the native origin when recording transfers. Refresh respects GPU-owned bytes on the shared resource. [Compute root binding](../d3d12_xs/core/binding/binding_root_tables.cpp) · [Descriptor materialization](../d3d12_xs/descriptors/descriptor_materialization.cpp) · [UMA refresh](../d3d12_xs/core/uma/uma_buffer_refresh.cpp)

Regular SRV tables and direct-bindless refresh use the same projection range resolver. A rebind changes the direct slot's refresh identity when its title registration token changes, even if the desktop descriptor bytes are identical. The read-only physical SRV cache and static in-place buffer import require XMem to certify a stable mapping generation before using physical identity. [SRV refresh](../d3d12_xs/core/uma/uma_buffer_refresh_tables.cpp) · [XMem bridge](../d3d12_xs/memory/scarlett_mapped_identity.h)

A lazy buffer materializer can return a native resource and a projection origin in the same result. The registry commits that result to the original title token, trims the registered interval to the logical width, and invalidates lookups covering the former padding. A failed attachment leaves the proxy deferred. Root and IA lookups re-read the published metadata after first materialization. Copies re-read native offsets and preserve title offsets for CPU publication. A lazy source that can share an already-written GPU backing resolves the backing before the recorder chooses CPU staging. [Proxy publication](../d3d12_xs/scarlett_resource_proxy.h) · [Registry transaction](../d3d12_xs/core/device/scarlett_resource_registry.cpp) · [Copy paths](../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp)

`CreateUmaResource` groups first use for compatible XMem-backed default-heap UAV buffers. The device discovers the complete physical family and allocates a backing when every member is deferred and uses the title address for CPU storage. An affine family fits a committed buffer. A family with a non-affine layout uses a reserved buffer if every window can be represented by 64 KiB mappings. The reserved buffer contains a one-to-one view of the physical heap followed by the virtual views needed to preserve each title window's byte order. Residency calls target the heap. The budget charges its physical allocation once and publication clears the individual deferred charges. [UMA creation](../d3d12_xs/core/d3d12_xs_device_resources.cpp) · [Tile layout](../d3d12_xs/memory/scarlett_writable_buffer_tiles.h) · [Microsoft reserved resources](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createreservedresource) · [Microsoft residency](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-evict)

For a late join, the planner aligns the new window against existing live projections on one native backing. Their union must cover the entire new logical window. Registry publication validates the exact physical leases and publishes the new registration and its own lease together. It preserves the existing GPU contents and the native allocation charge. Recording close snapshots joined leases for retained native references. The queue also observes live joined leases for descriptors resolved at enqueue. Retirement removes a joined window from subsequent lookups, while lists closed earlier and in-flight batches retain their leases. [Family publication](../d3d12_xs/memory/scarlett_writable_buffer_publication.cpp) · [Recording lifetime](https://learn.microsoft.com/en-us/windows/win32/direct3d12/recording-command-lists-and-bundles#reference-counting)

Cold initialization and replacement preparation use the same native copy submission. Tiled mappings enqueue after the XMem lease and queue admission checks, then the copy list writes each physical byte through its one-to-one native view. The batch retains the reserved resource, heap, staging and original layout through the fence. Replacement clips tracked GPU ownership against each old window's logical bounds, converts both source and destination coordinates to storage offsets and packs the remaining CPU ranges once. The caller supplies the source leases and reserves the allocations. Independently allocated title UAV buffers can save the original direct XMem mapping for a future move. [Backing initialization](../d3d12_xs/memory/scarlett_writable_buffer_initialization.cpp) · [Native submission](../d3d12_xs/core/queue_state/scarlett_command_submission.cpp) · [Microsoft tile mapping](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-updatetilemappings)

Native admission records each use before executing the lists and exposes its fence point once the queue Signal succeeds. This also covers the uploader's immediate DIRECT and asynchronous COPY paths. The reservation blocks new native use and retains the source allocations. Preparation waits a bounded interval for the last uses before enqueueing its copies, then checks ownership and physical identity again. On a producer timeout the caller can release the reservation with no migration copies pending. Buffer-region writes retain their exact native offsets with the recording or its sealed prefix. The copy also updates hazard tracking during recording for later commands on the list. Migration uses intervals from accepted native work. Reset discards the prior recording's writes. Predicated copies and reported writes without admission evidence prevent migration until their ownership can be proven. [Native use tracking](../d3d12_xs/memory/scarlett_writable_buffer_use.cpp) · [Copy recording](../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp) · [GPU queue Signal](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-signal)

The CPU upload removes only the GPU ownership intervals it actually overlaps. The operation carries the native offset from the emitted upload, including the projection origin. For tiled buffers, native admission folds both GPU writes and CPU reclamation into the same physical offsets. Recorder-side protection applies each change to the corresponding aliases so a virtual view sees writes or reclamation through its peers. The UMA prologue publishes its operations before title lists in the same batch. Pending uploads leave migration ownership intact until admission. [UMA upload recording](../d3d12_xs/core/uma/uma_buffer_refresh_state.cpp) · [Native use tracking](../d3d12_xs/memory/scarlett_writable_buffer_use.cpp) · [Recorder hazard tracking](../d3d12_xs/scarlett_gpu_written_tracker.h)

Private UMA page guards bind the armed epoch to the Windows allocation base. Completion and readback publication accept an armed read-only page only when the allocation still owns that guard. Re-arming a private page whose protection was restored externally publishes a fresh epoch. XMem mapped guards use the mapped page's 64 KiB identity, while region queries retain their separate 4 MiB epochs. [Page guards](../d3d12_xs/memory/scarlett_write_watch_journal.cpp) · [Readback publication](../d3d12_xs/memory/scarlett_writable_buffer_publication.cpp) · [XMem epochs](../xmem/xmem_state.cpp)

Compute Alias planning compares the complete sequence of mapped bytes when two ranges of a reserved buffer have different virtual offsets. A shared physical sequence is already visible through both views. Detached UAV shadows and destination writers still conflict if any portion of their physical ranges overlaps. The `--tiled-family` hardware regression exercises both decisions through the Compute Alias planner and reads the shared contents back through each title window. [Compute recording](../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp) · [Hardware regression](../d3d12_xs/test_writable_alias_gpu.cpp)

Registry replacement validates the exact old native binding and origin of each title token and rejects sources that retain any unaccounted binding or owner. It stages the new indices before taking the XMem guards, then publishes the new projections and transfers ownership together. It holds the old native registry gates closed through caller cleanup. The successful callback runs while both guards are held. Live title replacement still requires proxy and descriptor rebinding and handling of older recording generations. [Publication transaction](../d3d12_xs/core/device/scarlett_resource_registry.cpp)

The native submission helper accepts the physical layout leases used by a batch. It checks them while issuing the native queue calls. The XMem admission locks cover only enqueue, and the batch retains the leases through its fence and CPU completion callback. Submission gathers the original leases from retained native references, sealed prefixes, bounded descriptor tables including counters, and prepared UMA uploads. [Submission helper](../d3d12_xs/core/queue_state/scarlett_command_submission.cpp) · [Title queue](../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [XMem admission contract](../xmem/xmem_region_metadata.h)

Translated graphics and compute recordings identify heaps used for direct resource indexing. After any native-list replay wait, the title queue holds the descriptor publication guard through native enqueue. It pins the current texture views in the direct prefix even if no writable buffers are tracked. A submission retains the immutable snapshot through its fence. Replays share unchanged groups of 4096 slots and rebuild only modified 64-slot pages.

For migration-tracked buffers the queue walks the reverse index, retains the current resource, counter, shadow source and RAW twin references, and validates the captured shared layouts. It also captures independent buffers used only through the live heap. The guard reports contention without waiting for a bridge writer under the native queue lock. View lifetime alone cannot authorize dynamic UAV writes or synchronize a shadow after late replacement. [Direct heap admission](../d3d12_xs/core/queue_state/queue_direct_heap_admission.h) · [Direct descriptor volatility](https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_6_DynamicResources.html#descriptor-and-data-volatility)

The descriptor mirror maintains direct Buffer SRV candidate slots as views
change. Each recording owns its deferred upload registrations independently.
An earlier recording in the same frame may be abandoned or submitted later.
Each visible heap owns one immutable range plan while its slot structure and
buffer registrations agree. Recordings can reference it across workers and
register their own dependencies. Unrelated heap creation refreshes heap lookup
without rebuilding the plan. Submission retains each unique plan, merges its
ranges with ordinary access references outside the recording locks and resolves
current CPU bytes and GPU ownership before execution.
[Bindless mirror](../d3d12_xs/descriptors/descriptor_mirror_stores.cpp) · [UMA registration](../d3d12_xs/core/uma/uma_buffer_refresh_tables.cpp)

When the descriptor guard or XMem layout validation reports `ERROR_BUSY`, submission reserves its position in the native queue and releases the queue mutex between attempts. The prepared lists, UMA prologues, and completion work stay together. Each attempt recaptures the live descriptor references. Later Execute, Signal and Wait operations on that queue wait for the reservation while fence collection can continue. A rejected stale layout still returns `ERROR_RETRY` before native execution. Continuous contention times out after five seconds. [Native submission](../d3d12_xs/core/queue_state/scarlett_command_submission.cpp)

An explicit title heap bind records the bridge owner of the visible heap. When a command list seals a prefix, it carries the same owner into the sealed recording. Submission retains the owner through the GPU fence, so releasing the title heap and command list leaves the registered descriptor slots available to accepted work. The native heap pointer remains the deduplication identity. [Command-list heap binding](../d3d12_xs/core/d3d12_xs_cmdlist_core.cpp) · [D3D12 heap binding contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-setdescriptorheaps)

Timestamp submissions use the same lease validation when supplied. Post-write snapshot lists are accepted alongside the writer, before the CPU timestamp wait, with an execution boundary for implicit buffer decay. After the fence, a caller with a captured registration window can use `XMemCompatWriteLeasedPhysicalRangeRuns` to update its original live physical pages. The API checks all changed byte runs together and rejects a retired destination PFN before writing any run. [Timestamp submission](../d3d12_xs/core/queue_state/scarlett_timestamp_readback.cpp) · [Leased write contract](../xmem/xmem_region_metadata.h)

On first use of an entirely deferred family, the materializer copies the initial bytes under the exact layout lease and performs the native upload after releasing the XMem locks. It publishes all logical windows together after checking the original registration epoch and mapping generation. The native lifetime tag retains the published registry ID, tokens, title windows and native origins as immutable identities. Exact readback consumers can obtain the layout only for those registrations. A stale candidate leaves all original registrations deferred. The scattered four-window regression checks concurrent first use and the entire 19.3125 MiB GPU allocation. [Initialization](../d3d12_xs/memory/scarlett_writable_buffer_initialization.cpp) · [GPU regression](../d3d12_xs/test_page_directory_refresh.cpp)

SRV and UAV creation from a resource pointer retains one snapshot of the native buffer, projection origin, logical length and registry identity. The planner confirms the exact registration in that registry before converting view elements to native offsets. Eager publication, lazy heap slots, and mirror token inspection use the same range checks. Descriptors that exceed the logical window fail. A structured view whose native origin cannot be expressed in units of its stride uses an exact raw range where possible. The mirror retains the original stride and title identity. Strided typed views interpret the GDKX count field as a byte offset. A separate UAV counter uses its own snapshot and the desktop 4096-byte alignment rule. The registry checks the current data and counter bindings together when both are registered in the bridge. Compute treats a counter as an untracked writer until it can carry and verify the counter's title identity. [Pointer view conversion](../d3d12_xs/descriptors/descriptor_raw_views.cpp) · [Microsoft UAV counter rules](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createunorderedaccessview)

`CopyResourceX`, `CopyResourceFlagsX` and `CopyBufferRegionX` share the buffer recorder. Whole-buffer copies use the title extent, including for views into a larger native allocation. The recorder retains each resolved native buffer and its projection origin together for barriers, copy commands and ownership tracking. Ordinary CPU staging sources can remain deferred. Distinct regions in one native allocation use a temporary buffer. Explicit copy writeback uses the native offset for the GPU snapshot and the title-relative offset for CPU publication. Native buffer copies grant migration ownership over the written interval when the queue admits the recording. The `--whole-copy` GPU regression checks the exact interval before and after title queue submission. [Copy recording](../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp) · [GPU regression](../d3d12_xs/test_writable_alias_gpu.cpp) · [Microsoft CopyBufferRegion](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-copybufferregion) · [Microsoft CopyResource](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-copyresource)

An unregistered `CopyMemoryToMemoryX` can read a directly mapped XMem window and write an importable private Win32 destination. XMem maps independent views of consecutive section runs from the layout lease. The GPU uses those views while the title can remap its original source VA. Each replay checks the recorded source layout and current reverse aliases at submission. If the global mapping generation changes after writeback ordering, the queue rechecks all physical byte intervals and VA aliases before admission. Only identical dependencies can renew that observation. The final generation and recorded layout checks still run under the submission locks. Resource registrations and raw arena windows must prove there is no competing backing. The title keeps its private destination allocation alive for the execution and any later replay. [Copy recording](../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp) · [XMem lease contract](../xmem/xmem_region_metadata.h) · [GPU regression](../d3d12_xs/test_writable_alias_gpu.cpp)

Native marker writes and imported copies publish their bytes on the GPU execution timeline. A different queue can use the producer's native fence for an overlapping access. When a GPU operation depends on a deferred CPU write, submission waits on that exact publication. The producer packet keeps the relevant list boundary so the write can publish before its consumer enters the native queue. A replayable recording can seal a prefix for an earlier scalar write to a CopyMemory alias. [Queue routing](../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [Writeback ordering](../d3d12_xs/core/queue_state/queue_async_sync.cpp)

A CPU-staged source can produce a GPU-owned destination range. When the CPU mirror is unavailable, the upload slice and destination are retained before the native copy, and the recorder submits the resulting GPU interval through the same ownership path. The `--staged-copy` regression uses a deferred title upload buffer and a read-only CPU view of a GPU-writable destination. [CPU staging](../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp)

For a predicated buffer copy with CPU publication or migration tracking, a queue prologue resets the execution marker before every submission. The title list writes the marker under the same hardware predicate as the copy. CPU publication reads it after GPU completion. A CPU-staged copy uses the retained upload bytes for publication, and a native GPU copy uses the recorded readback. Replay waits for publication before resetting the marker. Migration holds an independent result for each admitted execution and folds later writes and uploads in submission order after the result is ready. A suppressed copy contributes no new ownership. [Queue submission](../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [Migration ownership](../d3d12_xs/memory/scarlett_writable_buffer_use.cpp) · [Microsoft predication](https://learn.microsoft.com/en-us/windows/win32/direct3d12/predication)

Query resolve, predication, and resource-pointer indirect access retain the native buffer and its projection in a single snapshot. Query resolve validates the title range and the translated native alignment. Ownership tracking and GPU readback use that same native offset, while CPU publication uses the title offset. Predication uses the snapshot's registration to refresh CPU-authored bytes and stores the native offset for command-list replay. [Query and predication recording](../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp) · [Microsoft ResolveQueryData](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-resolvequerydata) · [Microsoft SetPredication](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-setpredication)

Predication changes are recorded on direct and compute lists. An invalid buffer, range, operation or list type latches a Close error while preserving the previous native predicate. The explicit null-buffer clear and the hardware predication opt-out still clear the latch on supported lists. A depth/stencil clear selects the requested writable aspects from the DSV. A request with no writable aspect latches `E_INVALIDARG`. [Recording validation](../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp)

For a projected buffer's placed texture footprint, the source takes a CPU snapshot or reads the native resource according to ownership of the rows inside the copy box. A GPU-owned source requires a native-aligned footprint. A supported texture readback writes only the requested native rows and publishes the same rows at the original title offset. If the projected destination cannot use a desktop footprint, the recorder repacks the rows through a scratch buffer. Gen9 GDKX 261000 allows a 256-byte placement offset. The normal desktop requirement is 512 bytes and both SDKs specify 256-byte row pitch alignment. A copy box with bytes split between CPU and GPU ownership still requires assembly before recording, and the existing texture readback format limits apply. [Copy recording](../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp) · [Readback recording](../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp) · [Microsoft placed footprint](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_placed_subresource_footprint)

Selective Compute UAV readback intersects known native write ranges with the logical window of each live registration, including sub-DWORD tails. Each record retains its exact token and captures the native and title offsets independently. The first snapshot of an overlapping interval in a command list remains its GPU baseline. Recording temporarily disables predication for this internal copy and restores the title predicate for dispatch. The submission epilogue captures the final native bytes and the publication fence covers the differential CPU write. Ordinary backings publish changed bytes while their original XMem mapping remains valid. Shared buffers use the lease associated with each registration, including late joins. The queue orders the write by the captured PFNs. Completion validates the changed ranges together and copies the GPU-different bytes, preserving CPU changes in the gaps and leaving the replacement mapping untouched. [Compute recording](../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp) · [Submission epilogue](../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [Readback publication](../d3d12_xs/memory/scarlett_texture_readback.cpp) · [Microsoft predication](https://learn.microsoft.com/en-us/windows/win32/direct3d12/predication)

The `--join-shader` oracle dispatches a native Compute shader through a late-joined window and checks both a changed byte and a suppressed dispatch. `--projected-compute-readback` verifies byte-level publication within a changed DWORD and at a sub-DWORD tail on the current-mapping path. [Joined shader regression](../d3d12_xs/test_writable_alias_gpu.cpp) · [Projected readback regression](../d3d12_xs/test_binding_uma_coherency.cpp)

When a batch uses slot memory, the queue completes its readback-publication dependency before deferred UMA refresh samples title bytes. The refresh feeds the later prologue upload, so observing the dependency only when building that upload would allow a stale CPU snapshot. [Queue submission sequence](../d3d12_xs/core/queue_state/queue_exec_present.cpp)

The two GPU snapshots establish which byte values changed. When a Shader stores the same value and the CPU concurrently changes that byte, the snapshots cannot recover the order of those writes. The queue's publication conflict checks continue to cover the recorded ranges. Leased publication omits title-VA dirty notifications because the VA can be remapped before a notification is delivered. Peers using the same native backing already see the GPU write. Physical dirty notification for separate sibling backings remains open. [Readback publication](../d3d12_xs/memory/scarlett_texture_readback.cpp)

Targeted coverage in `d3d12_xs_binding_uma_coherency_test.exe` includes `--root-exact-lookup`, `--projected-buffer-view`, `--projected-pointer-view`, `--projected-uma`, `--projected-buffer-copy`, and `--physical-srv`. The projection registry is exercised with real native resources and GPU readback. [Regression tests](../d3d12_xs/test_binding_uma_coherency.cpp)

- `SetIndexBufferX` accepts GPU-only interior addresses when the registered
  buffer covers the complete index view. It keeps the same-base candidate
  search for overlapping registrations and leaves native resolution and
  retention to the draw path. [Index binding](../d3d12_xs/core/d3d12_xs_cmdlist_ia.cpp) ·
  [D3D12 index buffer view](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_index_buffer_view)

- The resource registry reports the full native buffer descriptor, the title
  interval, and the interval's byte offset in the native buffer. The Alias
  planner accepts native writer offsets and queries XMem in guest address
  space. A copy can be elided when the source and destination name identical
  native bytes. A repeated PFN at a different offset is included in the
  conflict check even when both guest addresses belong to one registration.
  The translated page directory publishes only full pages within each
  registration and adds the native base offset to the page position.
  [Resource registry](../d3d12_xs/scarlett_resource_registry.h) ·
  [Alias planner](../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp) ·
  [Page directory](../d3d12_xs/memory/scarlett_translated_page_directory.cpp)

- The descriptor bridge owns host descriptor slots, descriptor metadata, and
  lazy materialization. Bindless draws and dispatches materialize dirty views
  in the currently bound shader-visible heap. Command recording resolves
  descriptors through the bridge and retains resources and temporary table
  allocations through submission completion. Both `SetDescriptorHeapsX` and
  the temporary view-heap bind for a UAV clear retain the title heap wrapper
  with the recording. A sealed prefix and an in-flight queue batch carry this
  reference through retirement, preserving the bridge registration, staging
  mirror, and view metadata. The clear resolves its GPU descriptor in the
  shader-visible heap and its CPU descriptor in staging.
  [D3D12 UAV clear contract](https://learn.microsoft.com/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-clearunorderedaccessviewuint)
  · [Clear recording](../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp)

  The single-range and multi-range copy entries resolve registered title mirror
  sources before publishing their destinations. A raw write can replace an
  initialized staging slot, so the bridge compares the current token with the
  version stored in native staging. Both entries use the existing view and
  sampler materializers for changed tokens. The multi-range entry checks all
  source ranges first so a rejected token leaves the destination ranges intact.
  [Descriptor copy and validation](../d3d12_xs/descriptors/descriptor_shadow_pool.cpp)

  Pending raw descriptors and deferred
  textures use separate two-level dirty bitmaps with shared summary maintenance
  in `descriptors/dirty_slot_tracker.h`. Clearing the last leaf bit rechecks
  concurrent publication. Pending-token commit and deferred texture draining
  live in `descriptors/descriptor_pending_commit.cpp`. Table snapshots use
  a shared, range-checked CPU mirror token reader; explicit half-view overrides
  outside the logical heap are rejected. UAV shadow removal updates the shadow
  count and preserves metadata for any remaining lazy view through one helper.
  UMA Buffer SRV refresh consumes the published byte windows kept alive by the
  matching descriptor lease. When the same registry and quiescent mapping epoch
  still hold, the sorted windows can be coalesced in one pass. A changed epoch
  requires range resolution again, including views that were unregistered at
  publication. The current CPU writes and GPU ownership are checked for every
  resulting range. Unproved descriptors go through exact mirror inspection.
  `sumPlan.capture` counts uses of the published ranges, and `sumPlan.epochMiss`
  counts the epoch-invalidated subset of `sumPlan.miss`.
  Dynamic tables and exact CBV snapshots share one length-indexed best-fit
  allocator in `descriptors/descriptor_slot_pool.inl`. Boundary tags coalesce
  adjacent free runs; the two-level size index selects the smallest fitting
  interval without a full slot scan or stale failed-length cache. The pool
  rejects partial and overlapping releases. Metadata is allocated at heap
  creation (about 20 bytes per dynamic slot), so retirement cannot fail due
  to allocator metadata allocation. Pressure callbacks execute outside the
  pool mutex, and leases return slots after zeroing their live stride entries.
  The test exercises 512 fragmented short runs, a preserved wide interval,
  exact 258-slot allocation, and complete coalescing after retirement.
  Deferred VA invalidation is indexed by ordered title address and checks the
  current pending-write sequence or mirror-token signature before resetting a
  view. Range notifications detach affected index nodes rather than scanning
  every tracked VA and copying reference vectors. The native view reverse index
  includes the descriptor resource, UAV counter, and original shadow source.
  Retiring any of these resources invalidates the affected main and RAW slots.
  Projected SRV and UAV ranges use their registration token as an additional
  reverse-index key. Removing one projection invalidates its published and
  staging views and CPU mirror records. Other registrations can keep using
  their views of the same native backing. For a UAV with a projected counter,
  the counter's registration enters both the mirror deduplication key and the
  native and mirror reverse indices. The counter offset is resolved against
  its own native projection window before publication. [D3D12 counter requirements](https://learn.microsoft.com/windows/win32/api/d3d12/nf-d3d12-id3d12device-createunorderedaccessview)
  Native view removal updates the view map, reverse index, and counters together,
  even when a quick key has already been cleared.
  Direct CBV generation retirement snapshots the tracked queue fences before flipping generations; failure to track a submitted fence
  disables generation retirement rather than treating an incomplete fence set
  as proof of completion. Native SRV byte reuse validates and repairs the title
  alias under the slot's view stripe.
  The default reservation is 131072 slots for banks up to 512000 slots,
  393216 for 512001..1048576 banks (capped at 524288 on 1M-class portable
  heaps), and 524288 for larger Tier-3 banks, clamped to usable headroom so
  direct slots and small test heaps remain viable.
  The last slot stays reserved for the shader clamp. The GDKX 261000 header
  defines the Tier 2 shader-visible heap limit as 1000000 descriptors.
  `PC_COMPAT_D3D12_DYNAMIC_SLOTS` overrides the reservation within the
  bank-specific cap, which is 262144 slots for the 500000-slot bank.
  Concurrent recorders publishing the same resolved SRV mirror table share a
  live slice after matching the complete descriptor keys, epochs, auxiliary
  buffers, and any PendingRaw publications. The duplicate private slice is
  returned after releasing the active-content lock. The GPU regression
  `--concurrent-wide-table-publication` reproduces two overlapping 164-slot
  publications leaving 175 free slots with a largest run of 111. It verifies that
  a different 164-slot request succeeds after coalescing and reads the original
  and replacement descriptors from both the primary and RAW banks.
- Queue submission tracks the GPU completion fence independently of CPU
  timestamp publication. A CPU publication error after execution preserves
  command-list reuse and cross-queue ordering. Timestamp-bearing closed lists
  can replay after prior execution/publication; native query targets revalidate
  the recorded alias and allocation and snapshot the current bytes before replay.
  Explicit mock timestamp recordings remain supported but cannot substitute for
  a recorded native query; failed timestamp stores propagate as publication errors.
  Recorded cross-queue waits are
  merged into a runnable prefix only after the entire list is ready. Failed
  internal GPU waits and asynchronous fence operations latch a per-queue error
  instead of allowing subsequent signals to advertise skipped work as complete.
  A removed-device fence value (`UINT64_MAX`) is not a completed publication.
  Overlapping raw-arena CPU snapshots wait for publication with a bounded,
  device-removal-aware wait; a publication timeout alone is not a device hang.
  A recorded 32-bit or 64-bit value producer retains its submitted GPU
  completion point. If recording could not emit the native store, the
  producer also retains the CPU publication point. Only CPU publication
  can release that address wait, including on the same queue. A native
  store can use the exact submitted GPU fence for cross-queue ordering.
  Typed publication points retain their fence and shared failure status
  separately from title-address writes. Both retirement paths publish through
  the same completion routine; callback or write failures do not signal the
  publication fence. CPU-publication dependencies use bounded failure-aware
  waits rather than enqueueing potentially unresolvable native GPU waits.
  Synchronous completion returns publication failures to its caller. Urgent readback waits run after the submission has registered its GPU and publication fences, released recording locks, and discarded temporary submission references. A blocked CPU publication therefore does not retain the recording mutex; the original bounded wait and failure semantics still apply. The `urgent-readback-releases-recording-lock` regression holds a real GPU queue gate, observes the retirement identity and unlocked recording before releasing it, and checks the published bytes.
  `queue_state/queue_value_index.h` indexes the latest producer per DWORD
  instead of evicting dependencies from a fixed history ring. QWORD writes
  replace two cells; a later DWORD write replaces only its own half. Mapping
  and unmapping invalidate overlapping title and CPU alias cells. Fence
  completion is checked before sampling memory; pending producers cannot be
  bypassed by an old CPU value. Completed cells use actual readable memory.
  Submission and Present incrementally reclaim completed cells with bounded
  scans; pending and failed publication cells are never evicted by age.
  Queue teardown clears the producer's wrapper identity but retains its fence
  until retirement, so a reused queue address cannot bypass an old dependency.
- Both the ordered async lane and held-queue scheduler retain command lists,
  allocators and fence operations through `queue_state/queue_submission_packet.h`.
  In-flight reference lookups borrow the immutable packet under the scheduler
  lock instead of allocating duplicate pointer arrays. Recorded value metadata
  is shared through `queue_state/queue_recorded_sync.h`; closed recordings expose
  read-only spans. Reset still drains referencing submissions before changing
  the recording or allocator; native recording generations are not detached.
  Signal and Wait obey the async lane's capacity limit. Both an unmet value
  dependency and an unresolved title fence wait remain queued. The latter
  must not be inserted into the native GPU queue ahead of the global
  Direct/Compute write-ordering marker: a producer submitted on another
  queue could inherit that marker and deadlock against its own future signal.
  Once the actual title fence reaches the requested value, its held packet
  is released in FIFO order without a redundant native wait. Internal waits
  for already-submitted producer markers are unchanged. The regression suite
  exercises a real cross-queue future fence producer and exact CPU publication.
  Mandatory drains retry ready producers
  without holding the scheduler lock and fail closed only after an actual
  five-second unresolved wait. Recording and allocator drains stop when
  the relevant packet has submitted; unrelated held suffixes remain queued.
  The held queue has a separate hard allocation bound; capacity exhaustion
  is not reported as a dependency timeout. This still does not detach a
  recording that has not been submitted.
  Held batches are partitioned at command-list wait boundaries so earlier
  producers can submit before later consumers. A local deferred write forces
  a submission boundary before its consumer. Present attempts ready producer
  queues but only mandates a drain on its own held queue; the ordered async
  lane and global best-effort CPU publication drain remain unchanged.
  Compute recording additionally seals a native prefix before a value wait
  following recorded value writes. The prefix owns its resources, timestamps,
  page references and deferred writes. The existing UMA recording bucket moves
  to the sealed segment's identity before publication. The suffix records its
  own uploads and writes. Submission expands logical lists into ordered native
  segments. Each segment has its own retirement and publication
  boundary. The next segment rebinds compute state, and retained scratch blocks
  are not reused until GPU retirement. Scheduler packets retain the logical
  owner as well as the segment so Reset cannot discard a held prefix.
  This resolves interleaved compute write/wait dependencies; direct-list waits
  and waits preceding any recorded value write still use list-boundary
  emulation. Lists with externally pinned native identity cannot be split.
- Initial arena snapshots are published only when complete. Failed unrelated
  pages keep their pending slots but hide their directory entries until a
  successful refresh. Historical GPU fault backlog processing does not add
  explicit dependencies to the current dispatch. Explicitly referenced initial
  pages and raw readback mapping validation still fail closed. Known arena
  page slots are pinned by one COM recording-reference object retained across
  replay, sealed-prefix submission and fence retirement. The readback path
  shares the same page lifetime token; neither explicit unmap nor automatic
  sweep may recycle a pinned slot. This does not pin unknown shader-computed
  addresses. Graphics direct and indirect recording now gathers active-stage
  special root/view addresses and staged constants before binding the page
  directory. Compute and Graphics share the same view-address and UAV-kind
  resolver instead of inspecting a second CPU descriptor token.
  Aligned read-only builder input addresses outside known native buffers are
  recorded as packed-source candidates. The title-observed version-6 packed
  BLAS header (bottom-level and packed flags, nonzero 64-byte node count, at
  most 64 MiB) supplies an exact span instead of a guessed 256 KiB window.
  Submission rechecks the header, retries previously refused pages and pins
  any newly mapped arena slots. The descriptor suffix of each recorded heap
  is published before the directory upload; an incomplete recognized span
  fails closed. This convention is not a general GDKX resource-size field.
  A native GPU regression covers a late header, a same-frame recommitted
  hole, fresh copy numbers, exact GPU readback and page lifetime. The default
  arena cap is 768 MiB, allocated lazily, and the historical fault service
  budget is 1024 pages per frame. If arena allocation and reclamation fail,
  the remainder of that drain can still resolve native title-buffer mappings
  without repeating a full eviction scan; readable unmapped pages remain queued.
  CPU delta merging compares four DWORDs at once but uploads only changed
  DWORDs. Bindless buffer-view deduplication compares complete resource/range
  identity, and clean observations use a thread-local heap-generation tuple.
- Optional `PC_COMPAT_D3D12_SYNC_DIAG=1` retains a bounded 128K-entry ring for
  held dependencies, deferred publication, and arena validation failures.
  Events 44–51 include title fence readiness, failed signals, retained
  recording timeouts, blocked packet kinds, and publication commit/start/end.
  Pending signal publication (48) and held address dependencies (88) sample
  the submitted GPU marker first and the CPU publication point second.
  A completed GPU marker followed by a pending CPU point identifies a
  publication stall at that sample. Ordinary successful signals and value
  samples are not traced. The latest actual title
  reproduction reached 3D but timed out resetting a retained recording
  while a submitted GPU marker remained incomplete. This is not evidence
  of a stuck CPU writeback callback, nor proof of device removal.
- Queue execution and presentation live in `core/queue_state/queue_exec_present.cpp`,
  cross-queue synchronization and ordered async submission live in
  `core/queue_state/queue_async_sync.cpp`, submission/retirement live in
  `core/queue_state/scarlett_command_submission.cpp`, and timestamp readback
  lives in `core/queue_state/scarlett_timestamp_readback.cpp`.
  Submission history and device-removal reporting live in `queue_diagnostics.cpp`.
  Swap-chain presentation and composition start at `ScarlettPresenter::Present`
  in `scarlett_present.cpp`. Composition fits the logical canvas to the
  window's current client area. Both planes use the same canvas and preserve
  their title-specified destination rectangles. Single planes that can only
  be copied retain the direct-copy path.
- Translated texture uploads share staging and subresource validation in
  `core/uma/uma_texture_ahead.cpp`. Present polls upload completion. The
  ordinary idle staging trim uses a coalesced thread-pool callback with the
  existing owner and recycler. The callback verifies idle state when it
  runs. Shared textures recheck a recorded direct physical span after
  a mapping-generation change. A remapped source detaches its binding and
  keeps the previous native view available to its other leases.
  UMA buffer dirty refresh is split across
  `core/uma/uma_buffer_refresh.cpp`, `core/uma/uma_buffer_refresh_state.cpp`,
  and `core/uma/uma_buffer_refresh_tables.cpp`.
  `PhysicalMemoryAccount` tracks standalone SRV backing through committed resource leases
  in their D3D12 heap memory pool. Each placed-texture parent heap contributes
  its entire capacity once, split between occupied spans and reusable space.
  Native charges stay with the creation account until final COM release.
  `LiveSrvTextureBytes` measures unique hosted SRV cache usage. Empty parent
  heaps are released independently from live placed-texture leases.
  Ordinary root-buffer trimming resumes from the next address in bounded
  batches. Allocation failure can still trigger a full scan. The
  `a06_maint_pass.primaryHeapFree` diagnostic compares the primary account
  with the pool during telemetry collection. Reclamation uses the current
  lease and ownership state.
  Both ahead COPY and async GPU detile ring acquisition use the common
  `WaitForFenceProgress` helper outside the ring mutex. A saturated ring has
  a 250 ms acquisition budget per copy request or coalesced compute wave;
  a timeout returns E_PENDING without submitting the unrecorded work. The
  existing upload caller can fall back to ordinary recording. Completed
  callbacks are dispatched outside the ring lock, including on COPY
  acquisition failure. Normal shutdown still drains submitted resources
  before release; it is not a bounded optional upload request. The
  `--gpu-xor` texture-layout regression holds a real native queue behind a
  fence, fills both slots, checks backpressure, then drains and reuses them.
- On discrete GPUs, CPU-written buffers of at least 16 MiB can use GPU-only
  non-local L0 once committed placement is selected. GPU-optimal XMem allocations
  and GPU-owned alias pools keep L1 placement. Direct `GPU_UPLOAD` requests,
  including upload-only staging, cap each allocation at 4 MiB. New optional
  BAR allocations also consult a 256 MiB soft limit on tracked pooled and tagged
  BAR bytes. Dedicated copies above the staging slab size use system `UPLOAD`.
- The Scarlett device reports Enhanced Barriers as unsupported in `OPTIONS12`.
  The command-list `ResourceBarrierX` slot at `0x460` uses the legacy barrier
  translator for default flags and `PREVENT_PIPELINE_SYNC`. Per-barrier
  `PREVENT_PIPELINE_FLUSH` is accepted with conservative desktop ordering;
  unknown flag bits and invalid split-flag combinations fail recording.
  The desktop barrier records synchronization and the optional Xbox summary
  returns no remaining actions; this is not an exact Xbox cache-action model.
- The `0x490` barrier bridge translates supported texture layout changes to
  desktop transitions over the specified mips, array slices, and planes.
  Resources managed in COMMON retain that policy. Ordering-only barriers can
  use host enhanced synchronization when available. Global ordering uses
  COMMON access on both sides when the Xbox access tuple would otherwise
  require a texture layout transition on the host.
- Buffer copies and UMA uploads restore tracked intra-list compute buffer
  states after the transfer.
- Depth/stencil copies between a texture plane and a placed buffer footprint
  validate the selected native subresource through `GetCopyableFootprints`.
  Full-plane copies preserve plane-specific footprint formats and validate
  the buffer range before recording.
- Depth/stencil UAV colour twins use legacy UAV initialization to match the
  barriers used by depth seed and writeback. Ordinary packed-HDR colour
  twins retain relaxed format casting when supported.
- Explicit placed-buffer readbacks retain the resources needed for command-list
  replay and publish the copied bytes to title memory after GPU completion.
  The command list records these copies using memory/scarlett_texture_readback.cpp.
- Read-only RAW views with unaligned offsets use a shadow buffer. The command
  list copies the requested range before use. Desktop UPLOAD and GPU_UPLOAD
  buffers serve as copy sources in their fixed state. Translated graphics
  restores the tracked source state after copying and transitions the shadow
  through its shader access state before returning it to COMMON.
- Native Compute programs with only primary table UAVs do not synchronize
  unused writable RAW twins. Primary shadows and read-only twins still
  synchronize. Direct, opaque and mixed-bank writes keep the full checks.
- When a writable raw twin in a mirrored Compute lease starts at a 16-byte
  boundary, verified access metadata can exclude the last, incomplete DWORD from its
  accessible range. The lease then publishes a raw UAV over the same native
  buffer as the primary UAV and omits that shadow from its copy-back list.
  The primary view retains the precise logical range. The proof is part of
  the lease cache identity. Views without a proof keep their current shadow
  behavior, including half-view reinterpretation and unaligned starts.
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
- Indirect argument conversion uses the same shader for standalone and batched
  recording. It reads the payload at the console signature offset, writes it
  at the beginning of the desktop record, and keeps the record stride.
  Counted chunks use the producer count minus their first record index.
  DispatchX reads flags from each record. DispatchL2 takes flags from the
  signature. Thread dimensions round up using the active translated shader's
  group size. DispatchMeshX emits X/1/1 for its 16-byte source record.
  Draw conversion rejects at least 2^23 vertices or indices per instance
  and limits the vertex-instance product to 2^26. Compute keeps every
  desktop-legal XYZ combination. Signatures that carry a group-offset
  constant can expand X through 2^20 into segments of up to 65,535 groups.
  Y and Z retain the desktop limit of 65,535. An out-of-range axis zeros
  only the dispatch dimensions. Mesh conversion uses the console X count
  with a limit of 65,535. When enabled, the GPU diagnostic accumulates
  weighted work modulo 2^32 and counts individually limited records in a
  separate word. The weights are 64 per compute group, 128 per mesh group,
  and one per vertex instance. They do not affect command execution.
  A live-batch append emits no new clamp or root-changing operation. The
  translated compute recorder reuses native PSO/root bindings only when the
  native state epoch still matches; new clamps invalidate that epoch.
  Contiguous `CONSTANT + DISPATCH` indirect signatures (without raw GPU VAs)
  are translated via `kFlagPreservePrefix` and `plan.cs.userData` remapping,
  invalidating cached compute root constants/BindSame state after execution;
  indirect signatures carrying raw GPU VAs or unsupported root arguments
  remain rejected. Native indirect argument errors propagate to Close.
  Concurrent misses share one signature creation per device, root,
  stride and full remapped descriptor sequence. The driver call runs
  outside the cache lock. Failed creations can retry and teardown detaches
  pending entries for that device. This does not merge separate
  ExecuteIndirect calls or skip resource validation, barriers or refreshes.
  Job reuse requires identical effective destination pitches. A walking
  window uses the source byte offset directly and requires equal pitches.
  The produced count is bounded by maxRecords after subtracting the record
  base with saturation. Without a count input the full range is active.
  Wide expansion reserves 17 output slots per active source record.
  Inactive counted records contribute no diagnostic cost. Source argument
  and count buffers stay unchanged. Scratch growth retains the current
  diagnostic counters, which initialize once per recording. Without the
  diagnostic counter, contiguous uncounted one-record sweeps may reuse
  converted scratch slots within the current backing and recording proof.
  Sync diagnostic events 59–62 record indirect input requests, possible
  producer resources and opaque writes, skipped pending compute work, and
  successful indirect execution chunks. With the existing telemetry path
  configured, run `python tools/inspect_indirect_trace.py <telemetry>.sync.bin`
  after capture (or `--self-test` for the reader regression). Associations
  are recording-order hints, not proof of GPU write or submission order;
  the reader reports only necessary merge conditions, not actual merges.
  With sync diagnostics enabled, `PC_COMPAT_D3D12_CAPTURE_GBUFFER_FRAME`
  accepts up to four increasing, comma-separated 3D frame ordinals.
  `PC_COMPAT_D3D12_CAPTURE_GBUFFER_DIR` receives one `capture_fNNNN.sync.bin`
  archive and sidecar for each ordinal. Each archive has eight ring capacities
  including up to one ring of earlier events. A selected PackInstances
  producer can start the archive up to four 3D ordinals before the target.
  The sidecar records the actual archive start and the target's PresentX
  and submitted token for `inspect_indirect_trace.py --frame-token`.
  Set `PC_COMPAT_D3D12_CAPTURE_GBUFFER_POINTS` to up to four native
  attachment coordinates, such as `808,198;1003,500;277,288`. The sidecar
  logs each requested texel's original bytes as `rawLE` from the retired
  attachment copy, with its plane, format and size. The BMP may be resized
  and depth is remapped for display.
  Set `PC_COMPAT_D3D12_CAPTURE_GBUFFER_RAW_DEPTH=1` to save the original
  RT0, RT1, depth plane 0 and, where the DSV has it, stencil plane 1.
  End-of-list copies use `gbuffer_fNNNN_pP_sS_{rt0,rt1,depth,stencil}.raw`
  after the command list restores managed textures to their resting states.
  The raw files have top-down rows containing only native texel bytes.
  Their sidecar entries give extent, row and pixel sizes, formats,
  subresource, and the expected, written and measured file lengths.
  The record for each snapshot includes the native list, recording
  generation, DSV resource and descriptor, format, mip, array range and
  flags. The submission and PresentX entries record the queue and token
  match. The retirement entry records GPU fence completion before publishing.
  For D32S8, depth is a little-endian float32. For D24S8, use the low 24
  bits of a little-endian 32-bit value and divide by 16777215. Both use a
  byte per pixel for the stencil plane. The DSV format determines the depth
  encoding when both native footprints report `R32_TYPELESS`.
  `PC_COMPAT_D3D12_INDIRECT_MESH_PROBE=1` adds at most one eligible
  single-record Mesh sample per recording of the target frame. The existing
  retirement readback supplies the original X and converted XYZ. Set
  `PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_SHADER` to the 16-digit hexadecimal
  `mesh-prefix` reported by the capture reader to sample only that Mesh
  program. With `PC_COMPAT_D3D12_INDIRECT_MESH_PROBE_STATS=1`, a supported
  desktop device records pipeline statistics for that one native draw on
  its direct command list. The same retirement readback publishes Mesh,
  amplification, clipper and pixel counters in events 76-77.
  The Hi-Z binding trace includes UAV views recovered from the bound table
  lease. Command conversion still enforces input and per-record limits with
  diagnostics off. These protections can suppress legitimate oversized work;
  they do not correct a bad producer or certify rendered output. Oversized
  console grids and DispatchMeshX amplification payloads still require a
  shader-aware translation.
- Slot-memory binding requires a populated GPU page directory and a retained
  descriptor range. The memory infrastructure is not evidence of support for
  legacy shader recipes. Recorded directory uploads
  retain a snapshot of their bytes through submission. The first upload of an
  arena page copies the full page. Later uploads copy the words changed by
  the CPU so they preserve GPU writes elsewhere in that page.
  Fully mapped, pinned arena windows can be reused within a recording and
  frame while existing directory entries and the XMem mapping generation
  remain unchanged. Adding unrelated mappings does not invalidate a prepared
  window. Incomplete and native-buffer mappings still take the ordinary path.
  Arena lookup and recording pinning share a single mapping path. Dirty-page
  retirement compacts its live worklist once, including zero-delta uploads.
  Submission revalidates all referenced arena pages, including late writes;
  a single recording supplies its existing pinned-page map directly.
  `arena_refresh_telemetry` reports `recordingWindows(hit=... pagesAvoided=...)`
  for avoided recording-time window preparation, not skipped GPU uploads.
  Consecutive dirty subpages are read as one span, with per-piece fallback
  on a failed span. Failed WriteWatch probes back off progressively
  (2 s, 8 s, then 30 s; pages classified as not-applicable stay backed off
  until the PFN, identity kind, or XMem tracking state changes); every such
  refresh still reads the full page. In `arena_refresh_telemetry`,
  `retrySuppressed`, `submitRetrySuppressed` and `coalescedReads`
  distinguish avoided queries/reads from actual clean-page skips (the
  same-named `retrySuppressed` in `slot_memory_telemetry` is a separate
  counter).

For direct compute builds the optional bvhHeaderBytes title callback identifies
root-0 headers. Only 64- and 128-byte layouts enable completion tracking.
Older providers without this field still support their original callbacks.
BVH build completion status is published after the build's submission
fence and is used for telemetry only; per-dispatch empty-BVH publication
does not read it. `USER_BVH_EMPTY` is published when hardware ray tracing
replaces the software BVH (unlifted software-BVH shaders then take the
empty branch without reading title memory) or when the translated page
directory is unavailable; otherwise translated shaders traverse the
software BVH with address-level miss and fault publication for absent
pages. There is no runtime ambient estimation pass.

With phase profiling enabled, `phase_profile_exec` reports command-list reuse
fence waits, descriptor mirror synchronization and upload synchronization as
subsets of submission preparation time.

## Unified Runtime Subsystems

- **UMA texture transfers and RDNA2 layout** — `common/rdna2/` defines the shared mip planner, address equations and bounded SIMD tile transfers. Allocation rounds the resulting title payload size to the requested placement alignment. The upload and readback walks address only the physical payload. Ninja builds the single GPU detile shader into SM 6.6 Wave32 and SM 5.1 bytecode. Device warmup builds one PSO for all supported addressing modes.
  `xg_xs` and `d3d12_xs` share the GF(2) XOR equations and their inverse.
  `uma_upload/uma_texture_transfer_plan.h`
  plans initial upload, incremental refresh, deferred materialization, mip
  upgrade, and GPU detile spans across CPU upload, GPU detile, and async upload
  backends.
- **Raw arena & memory pipeline**: `memory/scarlett_mapped_identity.h` owns the
  single dynamic XMem identity/generation/range bridge and packed BVH header
  decoder. `ScarlettTranslatedPageDirectory` is split across
  `scarlett_translated_page_directory.cpp` (address mapping and lifecycle),
  `scarlett_arena_residency.cpp` (out-of-lock sampling with OCC sequencing,
  bounded ordinary UAV vs builder window classification, and lock-free
  recording window hits), and `scarlett_arena_transfer.cpp` (short-lock upload
  snapshots and out-of-lock pooled command recording and readback slabs).
- **4-phase PSO build pipeline**: `translated/pipeline_cache_file.h` owns the
  PCPL v5 stable-identity contract; `translated/translated_pipeline_library.cpp`
  owns library storage/fingerprinting; `translated/translated_pso_scheduler.cpp`
  owns async/sync scheduling, wait budgets, and `ExecutePsoBuildPhasesSync` /
  `AsyncPsoCompiler::SubmitPhased` (`Prepare -> TryLoad -> CompileAndStore ->
  Publish`). Once DXC supplies the canonical Compute key, lookup, creation
  and storage use the same host descriptor and fingerprint. A cache hit or
  a store attempt suppresses a second store under the transient submission
  key. Non-default flags or node masks go directly to the driver. The
  scheduler lifts background throttling when the library serves warm hits.
  Bounded waits share wall time by submission priority. The default normal
  cap is 2000 ms. Screen passes and urgent demand use the larger of the
  normal and screen caps (2500 ms by default). Disabling shared accounting
  retains the individual timeout and held-frame limit. Each active wait
  slice accounts for its elapsed time once, including concurrent waiters.
- **Unified resource pools & lifetime**: `memory/scarlett_resource_pool_core.h`
  provides shared process-shutdown guards, COM sole-ownership checks,
  fence-and-keepAlive `ResourcePoolLeaseToken`, `PooledBufferRecycler`, and
  `CommandRecorderPool`, wired into arena upload/readback transfers,
  `SmallReadbackStagingPool`, `UmaCopyStagingPool`, `UmaRootBufferPool`,
  `DeferredTextureReclaimPool`, `VertexBufferStagingPool`,
  `UnalignedRawBufferShadowPool::TrimTo`, and smooth VRAM pressure trimming.
- **Descriptor/binding decoupling & state synchronization**: Compute and
  Graphics share table resolution, non-truncating span checks, token scanning,
  UMA refresh setup, buffer-shadow validation, and cache-version invalidation.
  `CommandListTextureStates`, `GpuWrittenResourceTracker`, and
  `CrossFormatAliasTwinRegistry` share one authoritative write epoch and direct
  texture transitions, eliminating redundant COMMON round-trips and paired
  alias write notifications, while indirect clamp batches track buffer-only
  mutation epochs, reclaim unused job-table tail space, and preserve
  UPLOAD-only batches across writes.
- **Precise shader resource classification & converged UMA refresh**:
  `d3d12_xs` retains common shader resource classification and conservative
  ordering when reflection cannot prove access coverage. UMA buffer
  synchronization combines submit-time prologue uploads
  (`PendingUmaBufferUploadHub`), progress-aware `HeldQueueHub::WaitForRetained`
  timeouts (5 s idle / 60 s ceiling), a lock-free `FaultLogRing`, `shared_mutex`
  fast paths, per-span `TableMemo`, `CpuReclaimEpoch` + RO-guard hot-sub-page
  re-arm, sharded `GpuWrittenResourceTracker` epochs, and SSE4.1 `MOVNTDQA`
  streaming reads/hashing for write-combined memory. Descriptor reuse uses a
  `256x4` owning SRV table cache after removing zero-hit legacy caches
  (`CbvDestMemo`, duplicate format/root caches).
