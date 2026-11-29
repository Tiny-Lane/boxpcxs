# xapu.dll

Windows x64 implementation of the five XAPU session and queue exports. [xapu_abi.h](xapu_abi.h) defines the calling convention, structures, and opcodes. The decoder integration is verified with standalone synthetic packets. The title's runtime command semantics still require validation.

## Build and verification

Run `pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1`. The script builds incrementally with Ninja and links `../audio_backend/build/pc_compat_audio_backend.lib` and `ole32.lib` (supports `-Clean`, `-Jobs`, `-Deploy`, `-SkipTests`, `-VsInstallPath`, and `-VcVars`). It builds `build/xapu.dll` and `build/xapu_test.exe` with `/W4 /WX`, checks the five case-sensitive export names and their ordinals, and runs the standalone test from `build/`. The test loads the DLL beside its executable.

## Session and queue behavior

- `XApuConnect` creates an opaque session token and can return the session's zero-initialized shared memory. The default shared allocation is `0x104000` bytes. Disconnect releases the allocation, decoder state, and unread completions under the session mutex.
- `XApuEnqueueCommand` executes synchronously. The caller keeps command and buffer memory valid through the call. The 64-byte completion echoes the opcode, voice index, and submission flags. The FIFO holds `maxContexts * 4` results clamped to 1,024–65,536, with a default of 1,024. A full ring drops the oldest unread completion.
- `XApuGetResultCount` returns the number of unread completions. `XApuDequeueResult` returns `E_PENDING` when the ring is empty. A failed result copy leaves the oldest completion queued.
- With `PC_COMPAT_AUDIO_REAL_DSP=0` (or `PC_COMPAT_XAPU_OPUS=0`), decode requests produce silence and unknown opcodes receive the legacy success completion.

## Opus decoding

Opus decoding is enabled by default when `XApuConnect` runs (disable via `$env:PC_COMPAT_AUDIO_REAL_DSP = '0'` or `$env:PC_COMPAT_XAPU_OPUS = '0'`; set `$env:PC_COMPAT_XAPU_ASYNC_DECODE = '0'` to force synchronous decode). When set explicitly, only `PC_COMPAT_XAPU_OPUS=1` enables decoding, and each session keeps its initial setting for its lifetime.

- Stream open accepts the version-1 connect profile and one or two output channels from offset `0x18`. Open creates a fresh decoder for that voice. Reset clears its history, and close releases it.
- Decode accepts 20 ms raw Opus packets at 48 kHz. The command must specify 960 samples, `sampleRateOrPitch = 48000.0f`, and `streamParam = 0`. The packet must fit inside one `0x280`-byte slot before offset `0x14000`. The float-aligned output must fit in one `0x1E00`-byte slot starting at or after that offset, within the same session's allocation.
- Successful decode writes interleaved float32 PCM, returns 3,840 bytes for mono or 7,680 bytes for stereo, and clears any remaining bytes in the supplied output range. XApu keeps ownership of the public result ring and shared memory. The backend processes copies through private scratch memory.
- A readable command is queued with a completion. Unsupported requests report `E_NOTIMPL`, a decode without an open voice reports `HRESULT_FROM_WIN32(ERROR_INVALID_STATE)`, and invalid packet or buffer data reports `E_INVALIDARG`. A valid writable output range is silenced on these failures, and `outputBytes` reports the bytes cleared. A range that fails validation or cannot be written reports zero output bytes. An unreadable command descriptor returns `E_INVALIDARG` directly from enqueue. Raw Opus has no packet checksum, so damage that still forms a decodable packet may produce PCM.

### Playback

This integration delivers PCM through the XApu shared buffer. The library already exposes `XApuQueueBackend::AttachMixBus` for an in-process bus. Sharing playback across DLLs also needs a host-level API for attaching to one process-owned mix bus or submitting PCM to it, with stream registration, reset, teardown, and ownership defined across modules. The five XApu exports have no such interface.

## Audio startup diagnostics

The [shared audio trace](../acphal/README.md#audio-startup-diagnostics) covers all
five XAPU export entries with their PE ordinals and parameters from `xapu_abi.h`.
Successful `XApuConnect` calls also emit the opaque handle handed to the caller.
The handle is used by the C exports and has no COM vtable.
