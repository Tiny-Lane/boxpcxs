# PC-Compatible XDSP / CHAD Audio Offload Module (`chad.dll`)

Windows x64 implementation of the CHAD / XDSP compatibility interface. The C ABI
exports `XDspActivate`, `XDspConnectWithMaximumStreamLimit`, `XDspDeactivate`,
`XDspDisconnect`, `XDspSubmitCommand`, `XDspConnect`, and `XDspSubmitCommandWithEnvelope`.

## Session and stream contract

`XDspConnectWithMaximumStreamLimit` returns an opaque session handle and
retains the caller's memory range for bounds checks. `XDspActivate` enforces
the session's stream and channel limits and returns a stream handle and a
16-byte status block. Convolution requires a nonzero aggregate IR budget.
`XDspDeactivate` invalidates the stream handle and releases its DSP resources.
The caller may read that status block until session disconnect.
`XDspDisconnect` rejects sessions with active streams without invalidating
their handles.

The default submit path requires a full readable input and writable output block
within the existing 64 KiB cap and registered-memory boundary when applicable.
Successful submits publish the completion ID after the output write.
Only the explicit diagnostic opt-out retains a silence path.

## CPU DSP

Real CPU DSP is enabled by default when connecting a session (disable with
`PC_COMPAT_AUDIO_REAL_DSP=0`).
The DLL records the setting at connect time. These modes follow the prebuilt
backend's contract verified with synthetic inputs. The title's command
semantics remain unverified.

| Activation | Interleaved float32 output |
| --- | --- |
| Mode 0, no IR | Input scaled by `param0`. |
| Mode 0, direct IR | Full-length pure-wet convolution; short filters use direct/FFT overlap-add, long filters use partitioned FFT. |
| Title FFT-IR modes 2/8/10 | Decoded convolution, including independent stereo IRs. |
| Forward/inverse FFT | 512/1024/2048-point Cartesian or polar transforms. |

CPU DSP supports convolution (type 1), power-of-two blocks of 1–8192 frames
(including smaller synthetic test blocks), and 1–2 channels, subject to the
session limits and 64 KiB block cap. Both audio pointers are required.
The caller must supply valid buffers for the entire synchronous submit.
The temporary IR copy is released after the backend takes ownership of the
coefficients. Invalid pointers, short output ranges, unsupported IR layouts,
and non-null convolution multipliers fail without publishing a completion ID.
An all-zero IR remains a valid zero convolution filter. There is no 2048-tap truncation. Per-partition envelope gains and per-frame begin/end scale ramps are supported. The hardware frequency packing and legacy title IR representation still need differential validation.

CPU DSP writes to the caller's output buffer. Shared playback would require
a cross-DLL interface with a single audio host for registering a PCM stream,
submitting interleaved frames, and releasing the stream. The static library's
`AttachMixBus` takes an in-process C++ object pointer. The XDSP exports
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
the original five XDSP exports, with their PE ordinals and parameters from `chad_abi.h`.
A successful connection also emits the opaque handle handed to the caller.
The handle is used by the C exports and has no COM vtable.

