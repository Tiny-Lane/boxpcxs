# XAudio2_9.dll Compatibility Forwarding Shim

Thin forwarding shim for C:\Windows\System32\XAudio2_9.dll (loaded exclusively via
LOAD_LIBRARY_SEARCH_SYSTEM32) that:

1. Preserves all 10 Windows XAudio2_9.dll exports and exact ordinals (@1..@10,
   including ordinal #1 XAudio2Create imported by Bink2Scarlett.dll).
2. Wraps IXAudio2::CreateMasteringVoice so InputSampleRate == 0
   (XAUDIO2_DEFAULT_SAMPLERATE) defaults to Xbox Scarlett's fixed 48000 Hz
   rather than inheriting a 96000 Hz desktop DAC mix format (with automatic
   fallback to the caller's original rate if 48 kHz creation fails; override via
   PC_COMPAT_XAUDIO2_SAMPLE_RATE, or 0 to pass through).
3. Acquires 1 ms Windows timer resolution (timeBeginPeriod(1), balanced on
   DLL_PROCESS_DETACH; opt out via PC_COMPAT_AUDIO_TIMER_1MS=0) so 5.333 ms
   (256-sample @ 48 kHz) Xbox audio loops do not starve under Windows' default
   15.625 ms timer tick.

## Build & Test

Run .\build.ps1 from this directory.
