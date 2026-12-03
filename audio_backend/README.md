# PC-Compatible Audio Processing & Playback Backend (`pc_compat_audio_backend.lib`)

Standalone, zero-external-DLL Windows x64 C++20 static library providing real CPU audio decoding, real-time 48 kHz multi-voice floating-point mixing, Scarlett subsystem adapters (`AcpHal` / `xapu` / `chad`), direct PCM stream injection (e.g., Bink2 video audio), and real Windows WASAPI shared-mode playback plus deterministic offline capture for testing.

This module builds into `build/pc_compat_audio_backend.lib` and is linked by `acphal`, `chad`, and `xapu`.

## Directory Layout

- `include/pc_compat_audio/`
  - `audio_types.h` — Core enums/constants and `static_assert`-verified ABI structs matching `acphal_abi.h`, `xapu_abi.h`, and `chad_abi.h`.
  - `audio_ring_buffer.h` — Lock-free SPSC interleaved float32/int16 PCM ring buffer (`LockFreePcmRingBuffer`).
  - `audio_decoders.h` — Unified decoder API (`OpusStreamDecoder`, PCM16, FFT-IR, XMA2, Opus pages, unified dispatch).
  - `audio_mixer.h` — 48 kHz floating-point `AudioMixBus` (1/2/4/5.1/7.1 downmix, Linear & Hermite4 resampler, constant-power pan, bus hierarchy, soft limiter, direct PCM streams).
  - `audio_sink.h` — `IAudioSink`, real Windows `WasapiAudioSink` (shared-mode event-driven + headless fallback), and `OfflineCaptureSink` (RMS/peak/DC/Goertzel analyzer + WAV export).
  - `acp_shape_backend.h` — `AcpShapeBackend` (APU VA<->APU interval map, 350+ SHAPE contexts, Scarlett opcodes `2/5/7/0x12`, real SHAPE DMA/PCM/XMA/SRC/FILT/EQ execution).
  - `xapu_queue_backend.h` — `XApuQueueBackend` (1,064,960 B `0x104000` shared memory, per-voice persistent Opus decoders, command/result ring).
  - `chad_xdsp_backend.h` — `ChadXdspBackend` (30..4096 concurrent XDSP streams, real overlap-add convolution & gain DSP, 16-byte `XDspStreamStatus` completion).
  - `audio_backend.h` — Umbrella header & `AudioBackendHost` unified coordinator.
- `src/` — Modular implementation files and cleanly ported read-only decoder cores.
- `tests/audio_backend_test.cpp` — Self-contained offline unit test suite (zero external game files or audio hardware required).
- `build.ps1` — MSVC `/W4 /WX /O2 /MT /std:c++20` build & test driver (all build outputs stay inside `build/`).

## Built-in Decoder & DSP Components

| Component | Implementation | Role in `audio_backend` |
| --- | --- | --- |
| RFC 6716 Opus Reference Decoder (CELT + SILK + Hybrid) | `../third_party/opus/opus_rfc6716_vendor.cpp` | `OpusStreamDecoder`, `DecodeOpusPagesToFloat`, `XApuQueueBackend` |
| XMA2 (WMA Pro 512-sample MDCT) Decoder | `src/xma2_decoder_vendor.cpp` | `DecodeXma2ToInt16/Float`, `AcpShapeBackend` XMA contexts |
| 2048-pt Real Half-Spectrum FFT-IR Decoder | `src/fftir_decoder.cpp` | `DecodeFftIrToFloat/Int16`, `ChadXdspBackend` mode 2 |
| 4-point Cubic Hermite Resampler (`Hermite4`) & Soft-Knee Limiter (`SoftLimit`) | `src/audio_mixer.cpp` | `dsp::Hermite4`, `dsp::SoftLimit`, `dsp::Sanitize`, `dsp::FlushDenormal` |

### Native Codec Support vs. Graceful Fallback

- **Natively decoded on CPU (zero external DLLs)**:
  - `CodecId::Pcm16` (0): Signed 16-bit little-endian PCM (1..8 channels).
  - `CodecId::FftIr` (2): Partitioned 2048-point real half-spectrum convolution impulse responses (48 kHz).
  - `CodecId::Xma2` (5): Xbox Media Audio 2 (2048-byte packets, 512-sample WMA Pro MDCT frames, mono/stereo).
  - `CodecId::Opus` (11): Full RFC 6716 Opus (CELT, SILK, Hybrid, mono/stereo, single packets & 2048-byte ADAT pages).
  - `CodecId::PcmFloat32` (100): Direct interleaved IEEE 754 float32 PCM.
- **Unknown or malformed codec frames**:
  - Unknown codec IDs return `AudioStatus::UnsupportedCodec` cleanly with diagnostic text.
  - Truncated, zero-length, or corrupt frames return `AudioStatus::MalformedData` (and zero-fill XAPU output buffers) without crashing or reading out of bounds.

## Subsystem Integration Points

`pc_compat_audio_backend.lib` (linked with `ole32.lib`) backs the audio compatibility DLLs:

1. **`AcpHal.dll` (`acphal/`)**:
   - The production APU heap is owned by `ApuHeapManager` in AcpHal. Register its live mappings with `AcpShapeBackend::RegisterExternalMapping`; the backend's owned allocations are for standalone contexts, not a second SDK heap budget.
   - Route `AcpHalAllocateShapeContexts` (350 contexts) and `ScarlettAcpHal::SubmitCommand` (opcodes `2`, `5`, `7`, `0x12`) into `AcpShapeBackend::SubmitScarlettCommand`, triggering `ProcessShapeContext` when XMA/PCM buffers become valid.
2. **`xapu.dll` (`xapu/`)**:
   - Replace the zero-fill stub in `XAPU_CMD_DECODE_PACKET` with `XApuQueueBackend`, keeping the exact `0x104000` shared memory layout (`[base + slot*0x280]` input -> `[base + 0x14000 + slot*0x1E00]` decoded float32 output) and 64-byte `XAPU_RESULT` ring.
3. **`chad.dll` (`chad/`)**:
   - Replace the zero-fill stub in `XDspSubmitCommand` with `ChadXdspBackend` (30+ streams, 393,216 B memory region, real overlap-add convolution/gain DSP, exact 16-byte `XDspStreamStatus` completion with release fence).
4. **Bink2 / Direct PC Playback**:
   - Use `AudioBackendHost::InitializeWithWasapi` (shared-mode 48 kHz float32 event-driven WASAPI with `AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM` + automatic headless fallback) and `CreateDirectPcmStream(..., MixBusId::BinkVideo)` to feed decoded Bink2 audio frames directly into the master mix bus.

## Build & Offline Test

Run from `audio_backend\` (requires x64 MSVC tools):

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

Optional flags:
- `-SkipTests` — Build `build\pc_compat_audio_backend.lib` and `build\audio_backend_test.exe` without running tests.
- `-VcVars "C:\path\to\vcvars64.bat"` — Specify an explicit MSVC environment batch script.
