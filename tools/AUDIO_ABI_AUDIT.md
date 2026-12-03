# Audio ABI audit — GDKX 261000

Base: a2076a9adbbc81b2328491f8dd8470c5a8ca0a7a. Branch: audit/audio-abi.
Scope: S-07 / D-13 and audio subsystem.

## Changes verified

- AcpHal: fixed single heap creation, default noncached size, flags, alignment, bounded allocation and heap exhaustion. Heap tests on Scarlett and desktop builds passed.
- audio_backend: removed unused heap budget/usage fields and internal CreateHeap, and unused queue-depth/flags state. All nine regression groups passed.
- CHAD: enforce client channel and stream limits, reject disconnect with active streams, synchronize shared host pointer, account aggregate IR budget and release it at deactivation. IR accounting uses the declared complex-pair count per channel at the software backend's 48 kHz rate; this is an interpretation of the SDK declarations, not measured Xbox hardware behavior. CHAD regression passed.
- XAPU: reserve an outstanding-command credit before side effects and return XAPU_E_QUEUE_FULL instead of dropping older results. Release credit on rejection or dequeue. Concurrent overflow and FIFO retention regression passed.
- XAudio2_9: existing build, 10 export/ordinal checks, native playback and spatial cadence tests passed.
- Follow-up: CHAD full-length partitioned convolution (145408 taps checked), independent stereo IR, FFT/IFFT, per-frame gain ramps, FFT input multiplier, per-partition envelopes including cross-block gain changes, and XDspConnect. All CHAD/backend regression groups passed.
- Follow-up: XAPU per-stream ordered/non-FIFO completions, PCM and Opus conversion with SDK processing buffer layout, pitch ramp, flush, planar I/O, reset, and XApuGetUtilization. A process-wide software limit of 500 active streams per processing type (shared by mono and stereo) is enforced and tested; this is not a measured Xbox hardware capacity.
- Follow-up: AcpHal heap state query, implicit initialization, and transactional APU mappings. The named exports added in this round preserve existing title ordinals; the new compatibility ordinals are appended.

## Independent probe

Run the module builds first, then:
```powershell
pwsh -NoProfile -File tools/Test-AudioGdkxAbi.ps1 -VsInstallPath '<VS installation>'
```

The probe uses actual GDKX 261000 headers instead of local ABI replicas. It verifies selected sizes, offsets, enum/error values and typed calls resolved by name and ordinal for CHAD, XAPU and APU. All three probe groups passed on Windows x64. No Xbox hardware was used.

## Remaining audit findings / limitations

- APU: ApuFree matches the SDK void signature; VA/APU alias congruence supports tested 2 MiB and 64 MiB alignments without extra committed memory. Heap state, lazy initialization and map metadata rollback are implemented. ACP command/message queues still use host-side allocations, and cached physical heap charging and actual audio-frame scheduling remain open. Allocation-failure injection is outstanding.
- CHAD: full IR convolution, standalone FFT/IFFT, independent stereo IR and envelopes are implemented and regression-tested. Legacy direct-IR modes, aggregate-duration interpretation, permissive block sizes and pointer compatibility are retained for title compatibility; exact Xbox frequency packing, IR/envelope semantics and scale behavior need hardware differential tests. Explicit diagnostic silence remains.
- XAPU: FIFO and per-stream ordered non-FIFO completions, SDK-derived capacities, nonblocking dequeue, disconnect worker draining and partial worker-start rollback implemented. PCM/Opus conversion is synchronous Hermite-based CPU DSP, not hardware-identical resampling. Decode-only title packet-slot/rate/pre-skip behavior is retained, as is explicit diagnostic silence. Exact event cadence, descriptor/range constraints and hardware sample equivalence remain to be validated; worker startup failure path has not been fault-injected.
- All previously missing named SDK APIs listed above are now present: XDspConnect, XDspSubmitCommandWithEnvelope, XApuGetUtilization and ApuHeapGetState. The independent header-based probe verifies typed calls and existing/new compatibility exports. Original hardware ordinals for newly added exports are not established by the import-library hints.
- XAudio2_9: X3DAudio forwarders use Windows SDK typed parameters; shared-context pointer type is explicit and absent native entrypoint reports E_NOTIMPL. Ten export/ordinal checks and native playback passed. Xbox-only SHAPE flags and full shared-context semantics/vtable comparison remain open.
- No full title audio regression or physical Xbox test performed. No deployments to the primary workspace; no D3D12 changes.
