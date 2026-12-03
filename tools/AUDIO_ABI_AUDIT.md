# Audio ABI audit — GDKX 261000

Base: a2076a9adbbc81b2328491f8dd8470c5a8ca0a7a. Branch: audit/audio-abi.
Scope: S-07 / D-13 and audio subsystem.

## Changes verified

- AcpHal: fixed single heap creation, default noncached size, flags, alignment, bounded allocation and heap exhaustion. Heap tests on Scarlett and desktop builds passed.
- audio_backend: removed unused heap budget/usage fields and internal CreateHeap, and unused queue-depth/flags state. All nine regression groups passed.
- CHAD: enforce client channel and stream limits, reject disconnect with active streams, synchronize shared host pointer, account aggregate IR budget and release it at deactivation. IR accounting uses the declared complex-pair count per channel at the software backend's 48 kHz rate; this is an interpretation of the SDK declarations, not measured Xbox hardware behavior. CHAD regression passed.
- XAPU: reserve an outstanding-command credit before side effects and return XAPU_E_QUEUE_FULL instead of dropping older results. Release credit on rejection or dequeue. Concurrent overflow and FIFO retention regression passed.
- XAudio2_9: existing build, 10 export/ordinal checks, native playback and spatial cadence tests passed; no implementation change in this pass.

## Independent probe

Run the module builds first, then:
```powershell
pwsh -NoProfile -File tools/Test-AudioGdkxAbi.ps1 -VsInstallPath '<VS installation>'
```

The probe uses actual GDKX 261000 headers instead of local ABI replicas. It verifies selected sizes, offsets, enum/error values and typed calls resolved by name and ordinal for CHAD, XAPU and APU. All three probe groups passed on Windows x64. No Xbox hardware was used.

## Remaining audit findings / limitations

- APU: ApuFree now matches the SDK void signature. VA/APU alias congruence supports tested 2 MiB and 64 MiB alignments without extra committed memory. Not all first-use paths are audited for lazy heap creation; cached queue allocation and allocation-metadata failure handling need further review.
- CHAD: invalid or unsupported real-DSP operations now return explicit errors rather than silence-success; all-zero IR remains a real zero filter. Duplicate IR storage and unused StreamSlot config removed. Aggregate duration conversion, full-length convolution (currently 2048-tap cap), stereo IR layout, standalone FFT, envelope processing, exact SDK block sizes and registered pointer constraints remain open. Explicit diagnostic silence remains.
- XAPU: per-stream credits, SDK-derived capacity, completed FIFO prefix, nonblocking dequeue, disconnect worker draining, and partial worker-start rollback implemented. Independent SDK probe verifies queue saturation and out-of-range stream IDs. DisableFifoOrdering, non-Opus process modes, exact result-event cadence and full pointer validation remain open; worker startup failure path has not been fault-injected. Explicit diagnostic silence remains.
- Additional SDK APIs absent from current title exports include XDspConnect, XDspSubmitCommandWithEnvelope, XApuGetUtilization and APU heap-state query. Need verify title import and ordinal requirements before extending DLL exports.
- XAudio2_9: X3DAudio forwarders use Windows SDK typed parameters; shared-context pointer type is explicit and absent native entrypoint reports E_NOTIMPL. Ten export/ordinal checks and native playback passed. Xbox-only SHAPE flags and full shared-context semantics/vtable comparison remain open.
- No full title audio regression or physical Xbox test performed. No deployments to the primary workspace; no D3D12 changes.
