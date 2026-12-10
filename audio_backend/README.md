# Audio processing and playback

AcpHal, CHAD and XAPU use CPU audio decoding and DSP. The Windows x64 build separates two static libraries.

- `pc_compat_audio_ops.lib` supplies codecs, CHAD convolution and the AcpHal C-ABI client.
- `pc_compat_audio_backend.lib` supplies the mixer, SHAPE processing and sinks. AcpHal links both libraries and owns the process playback provider.

## Directory Layout

- `include/pc_compat_audio/`
  - `audio_types.h` — Core formats and internal DSP descriptors. SDK-facing structures live in the corresponding DLL modules.
  - `audio_ring_buffer.h` — Lock-free SPSC interleaved float32/int16 PCM ring buffer (`LockFreePcmRingBuffer`).
  - `audio_decoders.h` — Unified decoder API (`OpusStreamDecoder`, PCM16, FFT-IR, XMA2, Opus pages, unified dispatch).
  - `audio_mixer.h` — 48 kHz floating-point `AudioMixBus` (1/2/4/5.1/7.1 downmix, Linear & Hermite4 resampler, constant-power pan, bus hierarchy, soft limiter, direct PCM streams).
  - `audio_sink.h` — `IAudioSink`, real Windows `WasapiAudioSink` (shared-mode event-driven + headless fallback), and `OfflineCaptureSink` (RMS/peak/DC/Goertzel analyzer + WAV export).
  - `acp_shape_backend.h` — `AcpShapeBackend` (APU VA<->APU interval map, SHAPE context staging and software DMA/PCM/XMA/SRC/FILT/EQ execution).
  - `chad_xdsp_backend.h` — `ChadXdspBackend` (30..4096 concurrent XDSP streams, real overlap-add convolution & gain DSP, 16-byte `XDspStreamStatus` completion).
  - `audio_backend.h` — Umbrella header & `AudioBackendHost` unified coordinator.
- `src/` — Modular implementation files and cleanly ported read-only decoder cores.
- `tests/audio_backend_test.cpp` — Self-contained offline unit test suite (zero external game files or audio hardware required).
- `build.ps1` — MSVC `/W4 /WX /O2 /MT /std:c++20` build & test driver (all build outputs stay inside `build/`).

## Built-in Decoder & DSP Components

| Component | Implementation | Role in `audio_backend` |
| --- | --- | --- |
| RFC 6716 Opus Reference Decoder (CELT + SILK + Hybrid) | `../third_party/opus/opus_rfc6716_vendor.cpp` | `OpusStreamDecoder`, `DecodeOpusPagesToFloat` |
| XMA2 (WMA Pro 512-sample MDCT) Decoder | `src/xma2_decoder_vendor.cpp` | `DecodeXma2ToInt16/Float`, `AcpShapeBackend` XMA contexts |
| 2048-pt Real Half-Spectrum FFT-IR Decoder | `src/fftir_decoder.cpp` | `DecodeFftIrToFloat/Int16`, `ChadXdspBackend` mode 2 |
| 4-point Cubic Hermite Resampler (`Hermite4`) & Soft-Knee Limiter (`SoftLimit`) | `src/audio_mixer.cpp` | `dsp::Hermite4` from `audio_dsp.h` and mixer `dsp::SoftLimit` |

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

## Runtime ownership

AcpHal exports `PcCompatAudioGetSharedHost` and stays loaded after publishing the provider or starting an output session. The last disconnect or PCM stream destruction stops and joins the output worker outside DLL teardown. SHAPE memory accesses resolve through the pinned AcpHal heap.

CHAD and XAPU write decoded buffers through their exported interfaces. They can run before AcpHal loads and bind to its provider when available. `PC_COMPAT_AUDIO_TAP_OFFLOAD=1` enables optional diagnostic playback for offload taps. The title owns final playback by default.

## Build & Offline Test

Run from `audio_backend\` (requires x64 MSVC tools):

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

Optional flags:
- `-SkipTests` builds the two libraries.
- `-VcVars "C:\path\to\vcvars64.bat"` — Specify an explicit MSVC environment batch script.
