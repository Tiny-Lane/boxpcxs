# PC-Compatible `AcpHal.dll`

Clean-room x64 Windows implementation of an APU shared heap, SHAPE context
allocation, and the AcpHal startup object used by the Scarlett caller.

## Exported Symbols (`AcpHal.def`)

1. `AcpHalAllocateShapeContexts`
2. `AcpHalCreate`
3. `AcpHalReleaseShapeContexts`
4. `ApuAlloc`
5. `ApuCreateHeap`
6. `ApuFree`
7. `ApuIsVirtualAddressValid`
8. `ApuMapApuAddress`
9. `ApuMapVirtualAddress`

## Architecture

- **APU Shared Heap & Bidirectional Interval Map (`ApuCreateHeap`, `ApuAlloc`, `ApuFree`, `ApuMapVirtualAddress`, `ApuMapApuAddress`, `ApuIsVirtualAddressValid`)**:
  - Maintains separate fixed-budget `VirtualAlloc`-backed cached (`APU_ALLOC_CACHED`) and non-cached (`APU_ALLOC_NONCACHED`) pools with demand page commitment and coalescing free lists. Lazy allocation defaults to 64 MiB cached and 1 MiB non-cached. Explicit creation rejects zero cached size and repeated creation; allocation rejects zero alignment and returns `E_OUTOFMEMORY` when no aligned range fits.
  - Assigns unique non-zero 32-bit `APU_ADDRESS` intervals starting at `0x10000000` and registers bidirectional `[virtBase, virtBase + size) <-> [apuBase, apuBase + size)` interval maps protected by `std::shared_mutex` for exact interior-offset translation.
- **SHAPE Hardware Context Pool (`AcpHalAllocateShapeContexts`, `AcpHalReleaseShapeContexts`)**:
  - Allocates 64-byte-aligned arrays for `SHAPE_SRC_CONTEXT`, `SHAPE_EQ_CONTEXT`, `SHAPE_FILT_CONTEXT`, `SHAPE_DMA_CONTEXT`, `SHAPE_PCM_CONTEXT`, and `SHAPE_XMA_CONTEXT` through the non-cached APU allocator so every context element has a valid, translatable 32-bit `APU_ADDRESS`.
  - The context pool owns those arrays. Release them via `AcpHalReleaseShapeContexts`. Buffers allocated through `ApuAlloc` remain caller-owned.
- **Scarlett factory object (`AcpHalCreate`)**:
  - Slot 0 connects two queues using the supplied capacities. Slot 1 disconnects
    them (returning `HRESULT`), and slot 5 destroys the object. These positions
    come from the title's factory result and vtable call sites.
  - Slot 2 (`SubmitCommand`, 64-bit `commandId`) acknowledges the startup word,
    voice enable and stop, and XMA consumption notification. Slot 3 (`PopMessage`)
    drains completions (returning `bool`), and slot 4 (`GetNumMessages`) returns
    the queued message count (`UINT32`). The consumption acknowledgement tracks
    the reported count.
- **Desktop standalone test variant**:
  - Reference-counted COM implementation (`IUnknown` + `IAcpHal`: `Connect`, `Disconnect`, `SubmitCommand`, `GetMessage`, `WaitForMessage`, `GetQueueStatus`, `FlushCommands`, `FlushMessages`, `SetMessageEvent`).
  - Bounded queues post FIFO completions with optional Win32 event
    notification. Typed SHAPE commands use the same processing path as the
    standalone Scarlett protocol.

## Standalone SHAPE processing

The desktop variant accepts `ACP_SHAPE_COMMAND_DATA` directly. For the Scarlett
factory, standalone SHAPE processing is enabled by default (disable via
`PC_COMPAT_AUDIO_REAL_DSP=0` or `PC_COMPAT_ACPHAL_SHAPE=0`) when submitting one
of the following opcodes to slot 2 with `arg3 = PC_ACPHAL_SHAPE_COMMAND_TAG`
(`0x50414853`) and `arg5 = sizeof(ACP_SHAPE_COMMAND_DATA)` (16 bytes). This tag
is defined for this module's standalone callers. Ordinary Scarlett commands
continue through the startup and voice acknowledgement path.

| Opcode | Operation |
| --- | --- |
| 6 | Validate the mapped context address, type and index. The caller configures the descriptor by writing to its mapped memory. |
| 7 | Process a supported context synchronously and report the byte count and context index in the completion. |

The command flags field must be zero. The context address must point to the
exact element at the supplied index in the active context pool. Processing
temporarily registers the caller's buffer allocations with `AcpShapeBackend`
and pins them for the duration of the call. Callers must finish writing
descriptors and buffers before submission and can reuse or free them after
submission returns.

| Context type | Supported input and output |
| --- | --- |
| DMA (3) | Byte copy between mapped ranges, including overlapping ranges. Context flags must be zero. |
| PCM (4) | Interleaved PCM16 (`sampleFormat=0`) or float PCM (`1`). Reads from `readOffsetBytes`, copies whole frames to the start of a separate destination range, and updates the read and write offsets. Context flags and loop count must be zero. |
| XMA (5) | One complete buffer of 2048-byte XMA2 packets in slot 0, decoded to interleaved PCM16. Supports mono and stereo with the backend's 32 kHz default or explicit 32, 44.1, or 48 kHz. Input and output offsets must start at zero. The backend caps the result to output capacity. |

The XMA path has no streaming state, second input buffer processing, loops or
hardware read-cursor integration. SRC, EQ and filter processing are outside
this interface. Output is written to the caller's APU buffer. A shared
playback sink across AcpHal, xapu and chad needs a host-owned mixer and a
cross-DLL contract for registering PCM streams, submitting frames and releasing
streams. The static library exposes local `AudioBackendHost` and
`AttachMixBus` C++ APIs. It provides no process-wide mixer discovery or
cross-DLL registration API.

## Build & Test

Run from `acphal\` with PowerShell 7, Ninja, and the existing
`audio_backend\build\pc_compat_audio_backend.lib`. Both DLL variants link that
library and `ole32.lib`.

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
.\build\acphal_test.exe
.\build\desktop\acphal_test.exe
Get-Content .\build\acphal_exports.txt
```

The host build is `build\AcpHal.dll` with matching symbols in `build\AcpHal.pdb`.
The desktop variant in `build\desktop\` exercises the original COM ABI. Both
variants are tested by the build script with synthetic DMA, PCM and XMA2
buffers and lifecycle checks. Supports `-Clean`, `-Jobs`, `-Deploy`,
`-SkipTests`, `-VsInstallPath`, and `-VcVars`.

## Audio startup diagnostics

Set `$env:PC_COMPAT_TRACE = '1'` before starting the host and capture its Windows
debug output. Filter for `[pc_compat] AUDIO`. The shared switch is off by default
and is read on first use in each DLL.

All nine exports and each implemented Scarlett slot emit entry events. The
desktop build also traces all 12 declared `IAcpHal` methods. Exports include
their PE ordinal. Vtable calls include the
zero-based vtable slot, x64 byte offset and object address. The successful
factory event reports the returned object address so it can be matched to the
COM calls. Entry probes record typed scalar arguments and pointer values.

For slot 2 with opcode `2`, command ID `0xF0F0F0F0`, third argument
`0xFFFFFFFF` and final argument `0`, the first eight matching calls also emit
`phase=startup_payload`. The startup caller supplies a stack
DWORD, so the probe copies four bytes at most and reports the word, a null
pointer, or an unreadable address. The command returns `S_OK` for a readable
payload and `E_INVALIDARG` for a null or unreadable pointer.

Each event site emits calls 1–8, then 16, 32, 64 and subsequent powers of two.
`count` is the cumulative count at that site when sampled. Factory success
events have separate counters. Concurrent events may arrive out of order.
