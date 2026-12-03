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

- APU: SDK ApuFree returns void, whereas the compatibility export returns HRESULT. The SDK-typed probe ignores the return register; this is an outstanding source-level signature difference. Not all first-use paths are audited for lazy heap creation; cached queue allocation and large-alignment behavior need further review.
- CHAD: aggregate duration conversion and stereo accounting need hardware confirmation. Full FFT/IR formats, envelope processing, strict pointer/alignment constraints and existing zero-fill/truncation paths are not fully validated.
- XAPU: current ring capacity is still derived from legacy defaults; GDKX specifies maxStreamCount times maxQueuedCommandsPerStream. Per-stream credits, completed-only result count, nonblocking dequeue, disconnect pending-results semantics, full process types and partial worker-start failure cleanup remain open. Queue credit fix prevents loss at the current ring capacity; it does not establish full SDK queue behavior.
- Additional SDK APIs absent from current title exports include XDspConnect, XDspSubmitCommandWithEnvelope, XApuGetUtilization and APU heap-state query. Need verify title import and ordinal requirements before extending DLL exports.
- XAudio2_9: Xbox-only SHAPE flags and shared-context creation are not covered by existing Windows playback tests. Full SDK interface/vtable comparison is still open.
- No full title audio regression or physical Xbox test performed. No deployments to the primary workspace; no D3D12 changes.
