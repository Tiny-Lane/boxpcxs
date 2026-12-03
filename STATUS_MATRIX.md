# Module Status Matrix

Batch 3 integration (2026-12-03, audit/b3-integration): see [Agent 09 verification and release blockers](docs/audit/batch3/agent-09.md). Unchanged module rows retain historical verification. D3D12 default suite passes, but the explicit CBV wrap GPU oracle FAILS; this branch is not release-ready.

| Module | Artifact(s) | Scope | Build & Test Status |
| --- | --- | --- | --- |
| `host` | `boxpcxs-host.exe` | Native DLL/EXE host loader (`play-module`, `inspect`, `play-exe`, `prepare-exe`, `run-prepared-exe`), static slot-0 TLS binding, title identity isolation, and title-free Compute/Graphics PSO prewarm workers (`warm`, `warm-gfx`) | Passing (`host_pe_test.exe`, `host_context_test.exe`, hosted DLL/EXE fixtures `host_test_module.dll` and `host_test_title.exe`, plus invalid-request rejection) |
| `cpu_isa_compat` | `cpu_isa_compat.lib` | Generic VEH + first-exception dynamic patching (`CLZERO`, `MONITORX`/`MWAITX`, `SSE4a`, `CLWB`, `RDPRU`, `RDPID`) and descriptor-driven host patch API | Passing (`/W4 /WX`, tested via `xmem_test.exe`) |
| `audio_backend` | `pc_compat_audio_backend.lib` | 48 kHz mixer, WASAPI sink + offline capture, PCM16 / FFT-IR / XMA2 / RFC 6716 Opus decoders | Passing (`audio_backend_test.exe`) |
| `xcrdapi` | `XCRDAPI.dll` | DirectStorage (`DStorageGetFactory`, `IDStorageFactoryX*`/`QueueX*`/`FileX`/`StatusArrayX`), RFC 1950 Zlib + 6-codec AVX2 BCPack | Passing (`xcrdapi_test.exe`) |
| `xg_xs` | `xg_xs.dll` | RDNA2 Linear / 256B / 4KB / 64KB 1D/2D/3D texture layout computer and CPU tile/detile | Passing (`xg_xs_test.exe`) |
| `xmem` | `xmem.dll` | 13 GDKX exports + compat extensions (placeholder scatter map, section-indexed DirectStorage aliases, deferred unmap, write-watch, lazy title-hooks loader) | Passing (`xmem_test.exe`, 24/24 exports; fast-pool overflow, alias enumeration and unmap covered) |
| `xgameruntime` | `xgameruntime.dll` | GDK runtime (`XAsync`, `XUser`, `XGameSave`, `XSystem`, `XPackage` via `PC_COMPAT_PACKAGE_ID`) | Passing on Batch 3 integration (`xgr_sdk_abi_test.exe`, `test_gameui.exe`, `test_gamesave.exe`, `test_gamesave_storage.exe`, `xgr_smoke_test.exe`) |
| `gameinput` | `GameInput.dll` | GameInput v0/v1, XInput pass-through, keyboard/mouse mapping, scripted input | Passing (`gameinput_test.exe`) |
| `acphal` | `AcpHal.dll` | 9 exports: APU shared heap, SHAPE context pool, Scarlett/Desktop command queue | Passing (`acphal_test.exe`, `desktop/acphal_test.exe`) |
| `chad` | `chad.dll` | 5 exports: XDSP/CHAD session, stream limit, CPU overlap-add convolution | Passing (`chad_test.exe`) |
| `xapu` | `xapu.dll` | 5 exports: XAPU shared-memory command/result queue and per-voice Opus decoding | Passing (`xapu_test.exe`) |
| `xaudio2_9` | `XAudio2_9.dll` | 10 ordinal-matched System32 forwarding exports, 48 kHz mastering voice default, 1 ms timer | Passing (`xaudio2_9_test.exe`) |
| `amd_fidelityfx_xbox` | `amd_fidelityfx_loader_xbox.dll`, `amd_fidelityfx_upscaler_xbox.dll` | Xbox `ffx_api` `@1..@5` + control/hook API `@6..@11`, backed by PC AMD FSR 3.1.4 DX12 | Passing (`scarlett_ffx_xbox_shim_test.exe`, HW+WARP 0 D3D12 errors) |
| `d3d12_xs` | `d3d12_xs.dll` | Direct3D 12.X Scarlett translation layer | Ninja build, dependency audit, static import check, and 14 default unit/integration executables pass on Batch 3 integration; standalone CBV wrap oracle fails (`d3d12_xs_recording_cpu_test.exe`, `d3d12_xs_uma_write_watch_cpu_test.exe`, `d3d12_xs_placement_policy_test.exe` (including explicit XMem path), `d3d12_xs_texture_layout_test.exe` (additional `--gpu-xor` historical), `d3d12_xs_packed_hdr_srv_test.exe`, `d3d12_xs_page_directory_refresh_test.exe`, `d3d12_xs_fault_backlog_test.exe`, `d3d12_xs_pcsh_contract_test.exe`, `d3d12_xs_pso_pipeline_test.exe`, `d3d12_xs_indirect_payload_test.exe`, `d3d12_xs_allocator_fences_test.exe`, `d3d12_xs_queue_sync_test.exe`, `d3d12_xs_binding_uma_coherency_test.exe`, `d3d12_xs_test.exe`). Visual compatibility remains under test. |
