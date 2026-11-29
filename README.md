# boxpcxs

Generic clean-room C++20 runtime compatibility layer for executing Xbox Series X|S (Scarlett / GDKX) x64 binaries on Desktop Windows x64.

The compatibility modules expose [common/title_hooks_abi.h](common/title_hooks_abi.h) for title-specific adapters (CPU ISA hot-patches, XMem probes, FFX upscaler hooks, and streaming-page table globals). Note that `d3d12_xs/scarlett_display_allocator.h` still retains a title-specific startup display allocation fallback.

## Repository Layout

| Directory | Output | Role |
| --- | --- | --- |
| `common/` | Headers only | Shared contracts (`title_hooks_abi.h`, `scarlett_native_unwrap.h`, `pc_compat_config.h`, `system_profile_hooks.h`) |
| `cpu_isa_compat/` | `cpu_isa_compat.lib` | AMD Zen2/Scarlett ISA compat (`CLZERO`, `MONITORX`/`MWAITX`, `SSE4a`, `CLWB`, `RDPRU`, `RDPID`) |
| `xmem/` | `xmem.dll` | GDKX virtual/physical memory, placeholder scatter mapping, deferred unmap, write-watch, stats |
| `xcrdapi/` | `XCRDAPI.dll` | Xbox DirectStorage (`IDStorageFactoryX*`/`QueueX*`/`FileX`/`StatusArrayX`), RFC 1950 Zlib + 6-codec AVX2 BCPack |
| `xg_xs/` | `xg_xs.dll` | RDNA2 Linear / 256B / 4KB / 64KB 1D/2D/3D texture addressing and CPU tile/detile layout computer |
| `xgameruntime/` | `xgameruntime.dll` | GDK runtime (`XAsync`, `XUser`, `XGameSave`, `XSystem`, `XPackage`, local services) |
| `gameinput/` | `GameInput.dll` | Scarlett GameInput v0/v1 with XInput pass-through, keyboard/mouse mapping, and script injection |
| `audio_backend/` | `pc_compat_audio_backend.lib` | Shared 48 kHz audio mixer, WASAPI sink, PCM16/FFT-IR/XMA2/Opus decoders |
| `acphal/` | `AcpHal.dll` | APU shared heap, SHAPE context allocator, and Scarlett command/message queue |
| `chad/` | `chad.dll` | XDSP / CHAD audio offload session, stream activation, and optional CPU convolution DSP |
| `xapu/` | `xapu.dll` | XAPU shared-memory queue and optional per-voice Opus packet decoder |
| `xaudio2_9/` | `XAudio2_9.dll` | System32 forwarding shim enforcing 48 kHz mastering voice default and 1 ms timer period |
| `amd_fidelityfx_xbox/` | `amd_fidelityfx_loader_xbox.dll`, `amd_fidelityfx_upscaler_xbox.dll` | Xbox `ffx_api` translator backed by official PC AMD FidelityFX FSR 3.1.4 DX12 |
| `d3d12_xs/` | `d3d12_xs.dll` | Scarlett command, memory, descriptor and PCSH pipeline translation |
| `tools/` | PowerShell & CLI tools | `Import-VsDevEnv.ps1` |
| `third_party/` | Vendored deps | `libdeflate`, `fast_inflate`, `fidelityfx` (v1.1.4 MIT), `imgui`, `opus` |

## Build & Test

Requires PowerShell 7 (`pwsh`), Visual Studio x64 C++20 toolchain, and Ninja.

```powershell
# Build all active modules, run unit tests, and stage DLLs into bin\
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build_all.ps1 -Deploy -Jobs 6

# Build specific modules without running tests
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build_all.ps1 -Modules xmem,xcrdapi -Deploy -SkipTests

# Clean rebuild
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build_all.ps1 -Clean -Deploy -Jobs 6
```

Staged runtime DLLs are written to `bin\` (ignored by Git).

## Optional Title Hooks Extension

Title-specific adapter repositories integrate without modifying this repository:

- `PC_COMPAT_TITLE_HOOKS_DLL`: absolute path to a DLL exporting `BoxPcXsGetTitleHooksV1` (`common/title_hooks_abi.h`). Loaded lazily outside `DllMain` on the first `xmem` API call to install verified CPU ISA patches, optional XMem probes, and `amd_fidelityfx_loader_xbox` upscaler hooks (`PcCompatFfxRegisterTitleHooks @11`).
- `PC_COMPAT_PACKAGE_ID`: overrides the default package identifier (`BOXPCXS_BASE_PKG`) reported by `xgameruntime.dll`.

## Further Documentation

- [ARCHITECTURE.md](ARCHITECTURE.md) -- module boundaries, dependency order, and engineering invariants
- [STATUS_MATRIX.md](STATUS_MATRIX.md) -- module-by-module export, build, and test matrix
- [docs/D3D12_INTEGRATION.md](docs/D3D12_INTEGRATION.md) -- D3D12 build and launch integration
