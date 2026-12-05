# BoxPCXS architecture

BoxPCXS provides the Windows x64 host and native compatibility modules for Xbox Series X|S titles. The deployed runtime consists of `boxpcxs-host.exe`, the compatibility DLLs, and their native dependencies. The host's warm-only modes use the deployed D3D12 shim and its normal pipeline builders.

## Runtime and external tools

| Component | Responsibility |
| --- | --- |
| `host/`, `common/`, `cpu_isa_compat/` | Title loading and identity, shared ABI and layout contracts, and Scarlett CPU instruction compatibility. |
| `xmem/`, `xcrdapi/`, `xg_xs/` | Virtual and physical memory mappings, Xbox DirectStorage and decompression, and RDNA2 texture layout. |
| `d3d12_xs/`, `xbox_bvh_builder/` | Scarlett D3D12 ABI and recording translated to desktop D3D12. The BVH shim forwards supported Xbox BVH operations to the versioned runtime HWRT service. |
| `xgameruntime/`, `gameinput/` | GDK runtime services, local saves, and input. |
| `audio_backend/`, `acphal/`, `chad/`, `xapu/`, `xaudio2_9/` | Shared mixer and decoders, Scarlett audio interfaces, and XAudio2 forwarding. |
| `amd_fidelityfx_xbox/` | Xbox FidelityFX API translation backed by the desktop FidelityFX runtime. |
| BoxPCXS Runner | Manifest-driven launch, mapped package staging, offline PSO jobs, and telemetry and capture collection. |
| ViceBox | Target-specific hooks and launcher settings, scenario and save setup, and the offline Rust shader transcoder. |

The top-level build script builds the host and foundation libraries before the dependent DLLs and stages their outputs in `bin/`. The runner and title adapter are independently built companion projects. The runtime accepts the shader pack as data and loads the title hook DLL through the versioned `BoxPcXsGetTitleHooksV1` API. The Rust transcoder runs as a separate tool. [Build order](../build_all.ps1) · [Title hook ABI](../common/title_hooks_abi.h) · [Runner architecture](https://github.com/Tiny-Lane/boxpcxs-runner/blob/main/docs/ARCHITECTURE.md) · [ViceBox](https://github.com/Tiny-Lane/vicebox)

The D3D12 build uses C++20 and MSVC warning checks. The shim loads native graphics and compiler libraries dynamically. The build audits its static imports against the Windows core and UI allowlist. [D3D12 build](../d3d12_xs/build.ps1)

## Hosted runtime boundary

The Windows loader supplies imports, relocations, unwind metadata and static TLS. `play-module` uses the explicit `BoxPcXsTitleMainV1` contract. `play-exe` binds a disposable derivative of a relocatable unsigned native x64 executable, and the monitored `prepare-exe` and `run-prepared-exe` flow gives the runner ownership of the derivative. Title context is published through `BoxPcXsGetTitleModuleV1` and `BoxPcXsGetTitlePathV1`. Standalone titles use the OS main image, and warm-only host processes have no title image. [Host loader](../host/exe_loader.cpp) · [PE checks](../host/pe_image.cpp) · [Title context](../common/runtime_context.h)

The loader recognizes the title's fixed-slot static TLS access and adjusts it to the Windows-assigned slot. The title thread uses the PE stack reservation, receives deferred process attach before CRT entry, and gets subsequent thread lifecycle events through the host TLS forwarding path. Title-local identity queries resolve to the source image. Title hooks load at the first eligible XMem entry outside the loader lock. [TLS binding](../host/static_tls.cpp) · [Title identity](../host/title_identity.cpp) · [XMem hook host](../xmem/xmem_compat.cpp)

The loader fixtures exercise unsupported PE rejection, image and source preservation, TLS and callback ordering, unwind handling and exit propagation. [PE fixture](../host/test_pe.cpp) · [Host context fixture](../host/test_context.cpp) · [Title fixture](../host/test_exe.cpp)

## XMem physical mappings and UMA

XMem owns guest VA mappings, backing sections, physical page identity and write-watch state. XCRDAPI decompresses and delivers storage writes. Section-range indexing finds the active aliases to notify, and XG and D3D12 share a layout core for interpreting the resulting tiled bytes. The D3D12 placement policy selects eligible InPlace imports and manages mirrored or arena-backed resources where copies are required. [XMem metadata](../xmem/xmem_region_metadata.h) · [Layout core](../common/rdna2_layout_core.h) · [Placement policy](../d3d12_xs/memory/scarlett_memory_domains.cpp)

UMA refresh uses registration tokens, mapped identity, dirty-page evidence and GPU-written ownership before refreshing a range. Deferred buffer references are resolved when a list is submitted. CPU changes that require upload are staged and recorded in an ordered prologue ahead of the consuming GPU work. Raw translated VA accesses can use the translated page directory and arena transfer path. GPU-to-title publication validates the backing identity again when the readback lands. [UMA refresh](../d3d12_xs/core/uma/uma_buffer_refresh.cpp) · [Prologue recorder](../d3d12_xs/core/uma/uma_buffer_refresh_state.cpp) · [Arena transfers](../d3d12_xs/memory/scarlett_arena_transfer.cpp)

XMem enumerates physical alias intersections as byte ranges with a mapping generation. The D3D12 recorder clips the ranges against both native backings and validates the registrations before scheduling copies. If a new registry or XMem generation invalidates the fast path twice, the recorder holds a scoped registry read view and captures every affected writer in one XMem mapping observation. The snapshot follows registry-to-XMem lock order and releases both locks before recording GPU work. Multiple writers can propagate when their possible write ranges are disjoint. For the same ordered source and destination, adjacent compatible ranges can merge, and consecutive copies share one transition and restore. An unresolved overlap across independent backings fails before recording the GPU workload. The close-failure log includes the Compute shader ID and the resource ranges behind a rejection. A unified backing for arbitrary overlapping writes and reads remains open. [Current Alias validation](audit/RENDERING_AUDIT_20261205.md#12-06-gpu-alias-与-root-资源身份专项) · [Archived physical backing evidence · `UNIFIED_XMEM_BACKING_REFACTOR_20261203.md`](audit/HISTORICAL_AUDITS_20261203-05.zip)

## Descriptors, Compute and Graphics

The descriptor bridge tracks guest heap entries and materializes desktop shader-visible descriptors. It handles direct-bindless mirror updates, bounded tables, lazy backings and aligned shadow views. Compute and Graphics share table scanning and UMA resource preparation. Reuse depends on slot and registry identity, the scanned span, and relevant mutation state. Resources and descriptor leases survive until the final recorded or submitted reference retires. [Descriptor bridge](../d3d12_xs/scarlett_descriptor_bridge.h) · [Table scanner](../d3d12_xs/core/binding/descriptor_table_scan.cpp) · [Mirror commit](../d3d12_xs/descriptors/descriptor_pending_commit.cpp)

WriteWatch-enabled view and sampler heaps consume dirty pages under a per-heap lock through native descriptor publication. Each reset has output capacity for the entire heap. Once a reset may have consumed a bit, a failed query or unreadable slot requires a guarded scan of the heap. An incomplete recovery keeps the rescan pending for the next submission. [Descriptor heap publication](../d3d12_xs/descriptors/descriptor_tables.cpp)

Compute binds the translated root, user data and the resource views required by the program. Root VA lookup caches the exact requested address and access type for a registration generation. Graphics resolves the shader overlay, output and attachment state, and the native draw or Mesh path. ExecuteIndirect resolves argument and count buffers, prepares the referenced ranges, converts Scarlett records where needed, and issues the corresponding native operation. Packed HDR and depth/stencil view reconciliation are resource and subresource operations. [Compute recording](../d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp) · [Root VA lookup](../d3d12_xs/core/binding/binding_root_tables.cpp) · [Graphics recording](../d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp) · [Indirect recording](../d3d12_xs/core/translated_gfx/translated_gfx_indirect.cpp) · [D3D12 integration](D3D12_INTEGRATION.md)

## Queue, completion and Present

Closed guest recordings and sealed prefixes own their native references through replay. The queue can hold a producer-dependent packet until it is runnable. A native fence orders GPU work across queues. A separate publication point covers CPU-visible readback, deferred title writes and the completion marker. A title Signal depends on the required publication succeeding. Prologue and snapshot placement preserves resource states and the execution boundaries relied on for implicit decay. [Queue submission](../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [Queue ordering](../d3d12_xs/core/queue_state/queue_async_sync.cpp) · [CPU retirement](../d3d12_xs/core/queue_state/scarlett_command_submission.cpp)

Execute and Present resolve tile, neutral-gray, translated and immediate upload dependencies before submitting consuming work. Immediate uploaders publish an immutable registration list before entering asynchronous mode. The submission path retains that observation and checks live uploaders without allocating a new list. A failed native Wait forwards its HRESULT and leaves the title queue in its first dependency failure state. Later title signals return that failure. Completed or same-queue dependencies avoid redundant native waits. The current upload fence selection still covers each active uploader's submitted work. A failed Reset or Close discards an unsubmitted immediate recorder while preserving the queue and fence timeline. [Upload waits](../d3d12_xs/uma_upload/uma_upload_recorder.h) · [Microsoft multi-engine synchronization](https://learn.microsoft.com/en-us/windows/win32/direct3d12/user-mode-heap-synchronization) · [Microsoft command-list Reset contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-reset)

Present translates the title's planes and reports actual frame timing. Optional synchronization rings and frame captures can tie a title token to a native recording, fence value, shader and attachment. Phase totals measure accumulated work. Use 3D frame intervals and GPU active time for wall-clock and workload comparisons. [Present implementation](../d3d12_xs/core/queue_state/scarlett_present_impl.cpp) · [Synchronization diagnostics](../d3d12_xs/scarlett_sync_diagnostics.h) · [Capture](../d3d12_xs/scarlett_present_capture.h)

## Shader Pack and PSO workflow

1. The offline transcoder emits a validated `PCSHPK01` pack (`.pcshp`) for the target shaders and hardware profile. The D3D12 runtime uses its translated DXIL and access metadata to construct desktop pipeline plans and roots.
2. Runtime demand and offline prewarm share Prepare, TryLoad, CompileAndStore and Publish. A compute target is a shader identity. A graphics target is a content-addressed `.gpr` replay of native fixed state and shader identities. Graphics records are written as the runtime prepares the native state, ahead of driver compilation.
3. Use `boxpcxs-host.exe warm` and `warm-gfx` with the deployed runtime and matching pack, adapter and driver. Each manifest accepts up to 40 unique lowercase SHA-256 identities. The host primes static samplers and can persist the native `.psolib`. Check the individual targets in the adjacent `.result` file, then run an independent pass to confirm cache reuse. Compare native driver cache behavior under the same host executable.
4. The runner stages the same validated pack, runtime and cache for the title. Record the effective profile, runtime and pack fingerprints, existing cache coverage and new PSO demand in the run evidence. New scenes can request states outside the captured graphics set.

[PCSH contract](../d3d12_xs/scarlett_translated_shader_cache.h) · [PSO scheduler](../d3d12_xs/translated/translated_pso_scheduler.cpp) · [Graphics replay format](../d3d12_xs/translated/graphics_warm_record.h) · [Host prewarm APIs](../d3d12_xs/core/d3d12_xs_exports.cpp) · [Batch manifest](../common/compute_warm_manifest.h) · [Observed cache and title validation](audit/RENDERING_AUDIT_20261205.md#12-06-白天墙面和地板专项复核)

## Validation references

- [Module coverage](../STATUS_MATRIX.md) and [D3D12 integration](D3D12_INTEGRATION.md) locate active tests and entry points.
- The live [ABI verification guide](D3D12_INTEGRATION.md#abi-verification) lists the current test entry points. The packaged ABI reports retain the dated SDK and native results. [Historical audit archive](audit/HISTORICAL_AUDITS_20261203-05.zip)
- [Rendering audit](audit/RENDERING_AUDIT_20261205.md) records game scene and per-pass acceptance. For performance comparisons, match the scene, package, configuration and actual Draw, Dispatch and Indirect counts. Record CPU, frame and GPU timings and separate Private Commit, Working Set and DXGI local and non-local residency.
