# boxpcxs

Generic C++20 runtime compatibility layer for executing Xbox Series X|S (Scarlett / GDKX) x64 binaries on Desktop Windows x64.

The compatibility modules expose [common/title_hooks_abi.h](common/title_hooks_abi.h) for title-specific adapters (CPU ISA hot-patches, XMem probes, FFX upscaler hooks, streaming-page table globals, and startup display allocation).

## Repository Layout

| Directory | Output | Role |
| --- | --- | --- |
| `host/` | `boxpcxs-host.exe` | Native DLL/EXE host loader and title-free Compute/Graphics PSO prewarm workers |
| `common/` | Shared C++ contracts and algorithms | Runtime and title-hook contracts, hardware profile, and shared RDNA2 texture layout and CPU transfer code (`rdna2/`) |
| `cpu_isa_compat/` | `cpu_isa_compat.lib` | AMD Zen2/Scarlett ISA compat (`CLZERO`, `MONITORX`/`MWAITX`, `SSE4a`, `CLWB`, `RDPRU`, `RDPID`) |
| `xmem/` | `xmem.dll` | GDKX virtual/physical memory, placeholder scatter mapping, deferred unmap, write-watch, stats |
| `xcrdapi/` | `XCRDAPI.dll` | Xbox DirectStorage (`IDStorageFactoryX*`/`QueueX*`/`FileX`/`StatusArrayX`), RFC 1950 Zlib + 6-codec AVX2 BCPack |
| `xg_xs/` | `xg_xs.dll` | RDNA2 Linear / 256B / 4KB / 64KB 1D/2D/3D texture addressing and CPU tile/detile layout computer |
| `xgameruntime/` | `xgameruntime.dll` | GDK runtime (`XAsync`, `XUser`, `XGameSave`, `XSystem`, `XPackage`, local services) |
| `gameinput/` | `GameInput.dll` | Scarlett GameInput v0/v1 with XInput pass-through, keyboard/mouse mapping, and script injection |
| `audio_backend/` | `pc_compat_audio_backend.lib` | Shared 48 kHz audio mixer, WASAPI sink, PCM16/FFT-IR/XMA2/Opus decoders |
| `acphal/` | `AcpHal.dll` | APU shared heap, SHAPE context allocator, and Scarlett command/message queue |
| `chad/` | `chad.dll` | XDSP / CHAD audio offload session, stream activation, and CPU convolution DSP |
| `xapu/` | `xapu.dll` | XAPU shared-memory queue and per-voice Opus packet decoder |
| `xaudio2_9/` | `XAudio2_9.dll` | System32 forwarding shim enforcing 48 kHz mastering voice default and 1 ms timer period |
| `amd_fidelityfx_xbox/` | `amd_fidelityfx_loader_xbox.dll`, `amd_fidelityfx_upscaler_xbox.dll` | Xbox `ffx_api` translator backed by official PC AMD FidelityFX FSR 3.1.4 DX12 |
| `d3d12_xs/` | `d3d12_xs.dll` | Scarlett command, memory, descriptor and PCSH pipeline translation |
| `xbox_bvh_builder/` | `XboxBvhBuilder.dll` | Xbox BVH builder ABI forwarding to the D3D12 shim's HWRT service |
| `tools/` | PowerShell & Python helpers | Build toolchain setup, Ninja MSVC dependency wrapper, shared module build helpers, and trace analysis (see `tools/` below) |
| `third_party/` | Vendored deps | `libdeflate`, `fidelityfx` (v1.1.4 MIT), `imgui`, `opus` |

### `tools/`

| Tool | Role |
| --- | --- |
| `Import-VsDevEnv.ps1` | Discovers and imports the Visual Studio x64 MSVC and Windows SDK toolchain environment into PowerShell |
| `ModuleBuildCommon.ps1` | Shared PowerShell build helpers for Ninja/MSVC module scripts |
| [`shader_cache_transcoder/`](tools/shader_cache_transcoder/README.md) | Standalone offline Rust tool for generating `PCSHPK01` packs from title shader inputs |
| `Setup-LocalGamingServices.ps1` | Configures `HKLM:\SOFTWARE\Microsoft\GamingServices\ForceUseLocalServices` (`-Status` / `-Disable`) for local `xgameruntime.dll` shim loading |
| `inspect_indirect_trace.py` | Offline analyzer (with `--self-test`) for v2 D3D12 sync diagnostic rings (`*.sync.bin`) covering indirect dispatch events |

## Build & Test

Requires PowerShell 7 (`pwsh`), Visual Studio x64 C++20 toolchain, and Ninja.

```powershell
# Build all active modules, run unit tests, and stage DLLs into bin\
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build_all.ps1 -Deploy -Jobs 6

# Build specific modules without running tests
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build_all.ps1 -Modules xmem,xcrdapi -Deploy -SkipTests -Jobs 6

# Clean rebuild
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build_all.ps1 -Clean -Deploy -Jobs 6
```

With `-Deploy`, the selected builds, requested tests, and artifact checks
must all succeed before staging begins. Staged runtime artifacts are written to
`bin\` (ignored by Git).
CPU ISA unit tests run through `cpu_isa_compat`. The `xmem` test exercises ISA
handler installation through the loaded DLL. `-SkipTests` also skips compiling
the host and FidelityFX test fixtures.

## GameInput automation

Scripted input shares the virtual controller with XInput and foreground keyboard input. Native GameInput devices remain available. `PC_COMPAT_GAMEINPUT_SCRIPT` accepts inline timed events, and `PC_COMPAT_GAMEINPUT_SCRIPT_FILE` loads the same format from a file at startup. For `PC_COMPAT_GAMEINPUT_LIVE_FILE`, publish each sequenced `HOLD` or `CLEAR` command by atomically replacing the file. The background reader validates the command, and the first eligible title read starts its duration. The Runner uses this path for passive playtests. [GameInput implementation](gameinput/gameinput.cpp)

## Hosted Runtime (`boxpcxs-host.exe`)

`boxpcxs-host.exe` hosts native x64 DLL/EXE titles with separate process and title identities. Its Compute and Graphics PSO prewarm modes use the deployed `d3d12_xs.dll`. [Hosted runtime boundary](docs/ARCHITECTURE.md#hosted-runtime-boundary) · [Shader Pack and PSO workflow](docs/ARCHITECTURE.md#shader-pack-and-pso-workflow)

```powershell
pwsh -NoProfile -File .\build_all.ps1 -Modules host,d3d12_xs -Deploy -Jobs 6
.\bin\boxpcxs-host.exe play-module .\host\build\host_test_module.dll
.\bin\boxpcxs-host.exe inspect .\host\build\host_test_title.exe
.\bin\boxpcxs-host.exe play-exe .\host\build\host_test_title.exe
.\bin\boxpcxs-host.exe warm <pack.pcshp> <targets.txt>
.\bin\boxpcxs-host.exe warm-gfx <pack.pcshp> <targets.txt>
```

## Optional Title Hooks Extension

Title-specific adapter repositories integrate without modifying this repository:

- `PC_COMPAT_TITLE_HOOKS_DLL`: absolute path to a DLL exporting `BoxPcXsGetTitleHooksV1` (`common/title_hooks_abi.h`). Loaded lazily outside `DllMain` on the first `xmem` API call to install verified CPU ISA patches, optional XMem probes, and `amd_fidelityfx_loader_xbox` upscaler hooks (`PcCompatFfxRegisterTitleHooks @11`).
- `PC_COMPAT_PACKAGE_ID`: overrides the default package identifier (`BOXPCXS_BASE_PKG`) reported by `xgameruntime.dll`.
- `PC_COMPAT_UPSCALER_MODE` / `PC_COMPAT_UPSCALER_QUALITY`: canonical runtime upscaler mode and quality overrides shared across `common/pc_compat_config.h` and `amd_fidelityfx_xbox`.

## Further Documentation

- [Architecture](docs/ARCHITECTURE.md) -- runtime modules, GPU execution, Shader Pack and PSO workflow, and companion tools
- [STATUS_MATRIX.md](STATUS_MATRIX.md) -- module-by-module export, build, and test matrix
- [docs/D3D12_INTEGRATION.md](docs/D3D12_INTEGRATION.md) -- D3D12 build and launch integration
- [ABI verification](docs/D3D12_INTEGRATION.md#abi-verification) -- independent SDK and runtime controls

## Companion Repositories

Title-specific launch adapters, scenarios and validation workloads live in the companion projects.

- [Tiny-Lane/boxpcxs-runner](https://github.com/Tiny-Lane/boxpcxs-runner) -- target-agnostic runner, GDKX mapped-package launcher, diagnostic collector, offline PSO precompiler, and automated test framework
- [Tiny-Lane/xbox-voxel-demo](https://github.com/Tiny-Lane/xbox-voxel-demo) -- pure Windows/Xbox Scarlett deterministic 3D voxel workload and stress benchmark
- [Tiny-Lane/xbox-voxel-demo-runner](https://github.com/Tiny-Lane/xbox-voxel-demo-runner) -- declarative `runner-manifest.json` and cooperative `BoxPcXsTitleHooksV1` adapter for `xbox-voxel-demo`
- [Tiny-Lane/vicebox](https://github.com/Tiny-Lane/vicebox) -- Americas (`game_scarlett_master.exe` v1.0.2.1) runtime hooks (`BoxPcXsTitleHooksV1`), WPF launcher GUI, and title manifest

## Licensing

BoxPCXS uses [Apache-2.0](LICENSE). The standalone offline shader transcoder uses [GPL-3.0-or-later](tools/shader_cache_transcoder/LICENSE). [License notices](NOTICE)
