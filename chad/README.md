# PC-Compatible XDSP / CHAD Audio Offload Module (`chad.dll`)

Windows x64 implementation of the CHAD / XDSP compatibility interface. The C ABI
exports `XDspActivate`, `XDspConnectWithMaximumStreamLimit`, `XDspDeactivate`,
`XDspDisconnect`, and `XDspSubmitCommand`.

## Session and stream contract

`XDspConnectWithMaximumStreamLimit` returns an opaque session handle and
retains the caller's memory range for bounds checks. `XDspActivate` enforces
the session's stream and channel limits and returns a stream handle and a
16-byte status block. Convolution requires a nonzero aggregate IR budget.
`XDspDeactivate` invalidates the stream handle and releases its DSP resources.
The caller may read that status block until session disconnect.
`XDspDisconnect` rejects sessions with active streams without invalidating
their handles.

The default submit path clears the output within the existing 64 KiB cap
and the remaining bytes of the session range when the destination starts
inside it. Successful submits record the command and publish the stream's
completion ID after the output write. The DLL owns the public status block
and handles and generates the ID sequence on both paths.

## CPU DSP

Real CPU DSP is enabled by default when connecting a session (disable with
`PC_COMPAT_AUDIO_REAL_DSP=0`).
The DLL records the setting at connect time. These modes follow the prebuilt
backend's contract verified with synthetic inputs. The title's command
semantics remain unverified.

| Activation | Interleaved float32 output |
| --- | --- |
| Mode 0, no IR | Input scaled by `param0`. |
| Mode 0, 1-2048 float IR taps | Direct convolution scaled by `param0`, plus dry input scaled by `param1`. |
| Mode 2, one 2048-float FFT-IR partition | Decoded convolution with the same wet and dry gains. |

CPU DSP requires stream type 1, 1-8192 frames, 1-2 channels, a full block of
at most 64 KiB, both audio pointers, and zero command flags. The DLL copies
the IR at activation. It stages input and output for each synchronous submit,
which supports aliased buffers. The caller must provide valid buffers for
the entire call. A recognized command with an unreadable input or unwritable
output fails without publishing a new completion ID. Unrecognized
configurations, nonzero flags, missing pointers, and output ranges that
require truncation follow the legacy completion path and leave convolution
history untouched.

CPU DSP writes to the caller's output buffer. Shared playback would require
a cross-DLL interface with a single audio host for registering a PCM stream,
submitting interleaved frames, and releasing the stream. The static library's
`AttachMixBus` takes an in-process C++ object pointer. The five XDSP exports
provide no way to obtain a shared host endpoint or identify which XDSP
buffers represent the final mix.

## Build and test

The build links the existing
`..\audio_backend\build\pc_compat_audio_backend.lib` incrementally with Ninja
and writes build outputs inside `build\`.

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
Get-Content .\build\chad_exports.txt
```

Supports `-Clean`, `-Jobs`, `-Deploy`, `-SkipTests` (alias `-SkipTest`),
`-VsInstallPath`, and `-VcVars`.

The standalone test executable (`build\chad_test.exe`) dynamically loads
`build\chad.dll` and checks names and ordinals, invalid arguments and handles,
the default handshake, stream limits and concurrent submits, stereo gain,
in-place output, bounds and fallback, direct convolution and retry, and
FFT-IR using synthetic buffers.

## Audio startup diagnostics

The [shared audio trace](../acphal/README.md#audio-startup-diagnostics) covers
all five XDSP exports, with their PE ordinals and parameters from `chad_abi.h`.
A successful connection also emits the opaque handle handed to the caller.
The handle is used by the C exports and has no COM vtable.

