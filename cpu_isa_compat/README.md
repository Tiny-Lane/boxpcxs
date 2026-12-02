# Xbox Scarlett / AMD Zen2 CPU ISA Compatibility (`cpu_isa_compat`)

Standalone static library (`cpu_isa_compat.lib`) providing in-process CPU ISA compatibility for running Xbox Series X|S (AMD Zen2 / Scarlett) x64 titles on non-AMD or feature-divergent PC CPUs without modifying the game executable on disk.

## Scope

- **`CLZERO` (`0F 01 FC`)**:
  - **Plan 1 (Generic Descriptor-Driven Leaf Hot-Patch)**: Exposes `PatchLeafFunctionInPlace` / `TryInstallLeafPatchInModule` so an optional title-hooks DLL (`common/title_hooks_abi.h`) can verify PE bounds and SHA-256 fingerprints before replacing a known `CLZERO` leaf function with an AVX2/AVX `VMOVNTDQ` + `SFENCE` loop (or SSE2 `MOVNTDQ` fallback).
  - **Plan 2 (In-Process VEH + First-Exception Dynamic Hot-Patch)**: First-chance `AddVectoredExceptionHandler` handler that atomically hot-patches verified unlisted `CLZERO` loops or NOP-padded sites on first fault (`VirtualProtect` + `InterlockedCompareExchange128` / `cmpxchg16b` + `FlushInstructionCache`) to a register/YMM/RFLAGS-preserving trampoline, and falls back to streaming-store zeroing + `SFENCE` for unpatchable sites.
- **`MONITORX` / `MWAITX` (`0F 01 FA` / `0F 01 FB`)**:
  - **Plan 1 (Generic Byte-Site Hot-Patch)**: Exposes `PatchByteSitesInPlace` / `TryInstallByteSitesPatchInModule` for SHA-256-verified in-memory site patching supplied by an optional title-hooks DLL.
  - **Plan 2 (In-Process VEH + First-Exception Dynamic Hot-Patch)**: Emulates `MONITORX` (NOP) and `MWAITX` (yield/pause) on `EXCEPTION_ILLEGAL_INSTRUCTION`, and atomically hot-patches unlisted 3-byte or `67`-prefixed 4-byte sites in place via `cmpxchg16b`.
- **AMD `SSE4a` (`INSERTQ`, `EXTRQ`, `MOVNTSS`, `MOVNTSD`)**:
  - **Plan 1 (Generic Trampoline Hot-Patch)**: Exposes `TryInstallSse4aInsertqSitesInModule` to redirect title-supplied `INSERTQ` call sites to an executable trampoline page when the host CPU lacks `CPUID 0x80000001 ECX[6]`, using dedicated zero-flag/zero-spill fast-path stubs for 8-bit (`PEXTRB`/`PINSRB`), 16-bit (`PEXTRW`/`PINSRW`), 32-bit (`MOVD`/`PINSRD`), and 64-bit (`MOVSD`) aligned insertions plus register-direct `MOVQ`/`PINSRQ` for general bitfields.
  - **Plan 2 (In-Process VEH + First-Exception Dynamic Hot-Patch)**: Decodes and emulates `EXTRQ`, `INSERTQ`, `MOVNTSS`, and `MOVNTSD` directly from the exception context on `EXCEPTION_ILLEGAL_INSTRUCTION`, and atomically hot-patches eligible `INSERTQ`/`EXTRQ` immediate sites on first fault in `Mode::Auto`.
- **`CLWB` (`66 0F AE /6`)**:
  - **VEH NOP + First-Exception Dynamic Hot-Patch**: Decodes ModRM/SIB/displacement instruction length, atomically replaces eligible sites in place with equivalent multi-byte NOPs via `cmpxchg16b`, and advances `RIP += insnLen`.
- **`RDPRU` (`0F 01 FD`)**:
  - **VEH Emulation + Dynamic Patch**: Emulates MPERF/APERF (`ECX == 0 || ECX == 1`) via `RDTSC` into `EDX:EAX` (returning `0` for unsupported IDs), and atomically replaces eligible MPERF/APERF sites with `rdtsc; nop` (`0F 31 90`) in `Mode::Auto`.
- **`RDPID` (`F3 0F C7 /7`)**:
  - **VEH Emulation + Dynamic Patch**: Decodes destination GPR (including `REX.B` for `r8..r15`), populates it with zero-extended `IA32_TSC_AUX` via `__rdtscp` (or `GetCurrentProcessorNumber` fallback), and atomically redirects 5-byte+ sites to an `RDTSCP` trampoline when `RDTSCP` is available.

## API & Telemetry Compatibility

- Public header: `cpu_isa_compat.h` (`namespace pc_compat::cpu_isa`, with `namespace pc_compat::clzero = pc_compat::cpu_isa;` alias preserved for existing callers and tests).
- Entry points: `pc_compat::cpu_isa::Initialize()` / `Shutdown()`, invoked from `xmem.dll` `DllMain` so generic VEH emulation and first-exception dynamic patching arm at process startup before the first `CLZERO` / `MWAITX` / `SSE4a` / `CLWB` / `RDPRU` / `RDPID` instruction executes. Optional title-specific Plan 1 patches run lazily outside `DllMain` via `PC_COMPAT_TITLE_HOOKS_DLL`.
- Environment controls (preserved):
  - `PC_COMPAT_CLZERO_MODE`: `auto` (default, hot-patch + VEH), `patch` (hot-patch only), `veh` (VEH only), `off` (disabled).
  - `PC_COMPAT_CLZERO_FORCE_ENABLE=1`: forces activation even on CPUs reporting native support.
- Debug telemetry format (`[pc_compat] CPU_COMPAT CLZERO_...`, `MWAITX_...`, `SSE4A_...`, `CLWB_...`, `RDPRU_...`, `RDPID_...`) is preserved for `launch_diag` and `runtime_telemetry_summary`.

## Build

```powershell
.\build.ps1
```

Outputs `build\cpu_isa_compat.lib` and runs `build\cpu_isa_compat_test.exe` (unless `-SkipTests` is passed) using MSVC `/nologo /W4 /WX /O2 /Gy /MT /EHsc /std:c++20`. Pass `-VcVars "C:\path\to\vcvars64.bat"` to select a specific x64 MSVC toolchain.
