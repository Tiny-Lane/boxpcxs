# Module Status Matrix

| Module | Artifact(s) | Scope | Build & Test Status |
| --- | --- | --- | --- |
| `cpu_isa_compat` | `cpu_isa_compat.lib` | Generic VEH + first-exception dynamic patching (`CLZERO`, `MONITORX`/`MWAITX`, `SSE4a`, `CLWB`, `RDPRU`, `RDPID`) and descriptor-driven host patch API | Passing (`/W4 /WX`, tested via `xmem_test.exe`) |
| `audio_backend` | `pc_compat_audio_backend.lib` | 48 kHz mixer, WASAPI sink + offline capture, PCM16 / FFT-IR / XMA2 / RFC 6716 Opus decoders | Passing (`audio_backend_test.exe`) |
| `dlss_bridge` | `scarlett_dlss_bridge.lib` | Dynamic NGX/DLSS D3D12 loader with safe unavailable fallback | Passing (`dlss_probe_check.exe`) |
| `xcrdapi` | `XCRDAPI.dll` | DirectStorage (`DStorageGetFactory`, `IDStorageFactoryX*`/`QueueX*`/`FileX`/`StatusArrayX`), RFC 1950 Zlib + 6-codec AVX2 BCPack | Passing (`xcrdapi_test.exe`) |
| `xg_xs` | `xg_xs.dll` | RDNA2 Linear / 4KB_D / 64KB_D texture layout computer and CPU tile/detile | Passing (`xg_xs_test.exe`) |
| `xmem` | `xmem.dll` | 13 GDKX exports + compat extensions (placeholder scatter map, deferred unmap, write-watch, lazy title-hooks loader) | Passing (`xmem_test.exe`, 24/24 exports) |
| `xgameruntime` | `xgameruntime.dll` | GDK runtime (`XAsync`, `XUser`, `XGameSave`, `XSystem`, `XPackage` via `PC_COMPAT_PACKAGE_ID`) | Passing (`test_gamesave.exe`, `xgr_smoke_test.exe`) |
| `gameinput` | `GameInput.dll`, `pc_compat_gameinput.dll` | GameInput v0/v1, XInput pass-through, keyboard/mouse mapping, scripted input | Passing (`gameinput_test.exe`) |
| `acphal` | `AcpHal.dll` | 9 exports: APU shared heap, SHAPE context pool, Scarlett/Desktop command queue | Passing (`acphal_test.exe`, `desktop/acphal_test.exe`) |
| `chad` | `chad.dll` | 5 exports: XDSP/CHAD session, stream limit, optional CPU overlap-add convolution | Passing (`chad_test.exe`) |
| `xapu` | `xapu.dll` | 5 exports: XAPU shared-memory command/result queue and optional Opus decoding | Passing (`xapu_test.exe`) |
| `xaudio2_9` | `XAudio2_9.dll` | 10 ordinal-matched System32 forwarding exports, 48 kHz mastering voice default, 1 ms timer | Passing (`xaudio2_9_test.exe`) |
| `amd_fidelityfx_xbox` | `amd_fidelityfx_loader_xbox.dll`, `amd_fidelityfx_upscaler_xbox.dll` | Xbox `ffx_api` `@1..@5` + control/hook API `@6..@11`, backed by PC AMD FSR 3.1.4 DX12 | Passing (`scarlett_ffx_xbox_shim_test.exe`, HW+WARP 0 D3D12 errors) |
| `d3d12_xs` | `d3d12_xs.dll` | Direct3D 12.X Scarlett translation layer | **Deferred** (refactoring in progress; see `docs/D3D12_INTEGRATION.md`) |
| `tools/cleanroom_shader_translator` | `cleanroom_shader_translator.exe` | Standalone DXBC/RDNA2 disassembler and Wave32 PCSH v1 translator | Standalone build (`tools/cleanroom_shader_translator/build.ps1 -SelfTest`) |
