# Xbox Scarlett FidelityFX SDK Replacement (`amd_fidelityfx_loader_xbox.dll` / `amd_fidelityfx_upscaler_xbox.dll`)

Drop-in PC replacement for the Xbox Scarlett FidelityFX FSR4 loader/upscaler DLL pair that translates Xbox `ffx_api` calls directly onto the official PC AMD FidelityFX FSR 3.1.4 DX12 runtime (`amd_fidelityfx_dx12.dll`).

## Verified Xbox ABI Differences Handled

Verified against the Xbox Scarlett `ffx_api` ABI (`amd_fidelityfx_loader_xbox.dll` and `amd_fidelityfx_upscaler_xbox.dll`):

- **Exports (exact ordinal parity)**:
  - `@1 ffxConfigure`
  - `@2 ffxCreateContext`
  - `@3 ffxDestroyContext`
  - `@4 ffxDispatch`
  - `@5 ffxQuery`
  - `@6..@11` extended control & hook registration APIs (`PcCompatFfxQueryStatus`, `PcCompatFfxApplyControl`, `PcCompatFfxQueryResolutionScale`, `PcCompatFfxSetResolutionScale`, `PcCompatFfxSetQualityPresetLive`, `PcCompatFfxRegisterTitleHooks`)
- **Xbox Backend Descriptor Type**: `0x01000002` -> translated to PC `FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12` (`0x00000002`) with COM unwrap via `pc_compat::kScarlettNativeDeviceUnwrapIid`.
- **Xbox Upscale Version Extension**: `0x0001000B` (`ffxCreateContextDescUpscaleVersion`, e.g. `0x01001001`) -> stripped before forwarding to PC FSR 3.1.4.
- **Xbox Global Debug v2**: `0x00000007` -> translated to PC `FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1` (`0x00000001`).
- **Xbox GPU Memory Usage V2 Query**: `0x00010009` -> handled cleanly with device unwrap and memory estimate.
- **Struct Layouts**: `FfxApiResource` (`0x30`), `ffxCreateContextDescUpscale` (`0x30`), and `ffxDispatchDescUpscale` (`0x1B0`) match PC `ffx_api` v1.x byte-for-byte (enforced via `static_assert`).
- **Resource & Command List Unwrapping**: Uses `../common/scarlett_native_unwrap.h`, notifies `IScarlettExternalPassNotifier` before/after native compute passes, respects `d3d12_xs`'s `D3D12_RESOURCE_STATE_COMMON` resting invariant, sanitizes Scarlett-only DXGI formats (`116..120`), and transparently stages non-UAV / `_SRGB` output targets through a cached UAV scratch texture.
- **Off Descriptor Lifetime**: `IScarlettExternalRecordingLifetime` pins each fallback descriptor pair and its resources for closed-list replay and GPU retirement. With a raw native command list, immutable pairs are cached by source and destination view identity until context destruction. Raw-list callers keep their context and textures alive through their last GPU use.
- **Title Hook Delegation (`ffx_xbox_game_hook.{h,cpp}`)**: Delegates title-specific upscaler gates, RT pool expansion, and internal render-resolution globals to an optional `BoxPcXsFfxTitleHooksV1` provider registered via `PcCompatFfxRegisterTitleHooks` (`@11`) or loaded lazily outside `DllMain` from `PC_COMPAT_TITLE_HOOKS_DLL`.
- **Runtime Control (`ffx_xbox_control.{h,cpp}`)**: Preserves exact `@1..@5` Xbox export ordinal parity and exposes direct C APIs `@6..@11` plus private `ffxConfigure`/`ffxQuery` descriptors (`0x50434301..0x50434304`) for zero-link `GetProcAddress` integration from runtime control panels.
- **Zero Static Imports**: Neither replacement DLL statically imports `d3d12.dll`, `d3dcompiler_47.dll`, or `amd_fidelityfx_dx12.dll`.

## Build & Verify

```powershell
pwsh -NoProfile -File .\build.ps1
```

## Runtime Environment Variables

- `PC_COMPAT_D3D12_FSR_DLL_PATH`: explicit file or directory path to PC `amd_fidelityfx_dx12.dll`.
- `PC_COMPAT_UPSCALER_CONFIG`: optional path to INI config (default `<exeDir>\pc_compat_upscaler.ini`).
- `PC_COMPAT_UPSCALER_MODE`: case-insensitive `Auto` | `FSR` | `Off` | `Bypass` (default `Auto`; canonical shared env var with `pc_compat_config.h`; also accepts `None`/`0` for `Off`, `1`/`on` for `FSR`, and `passthrough` for `Bypass`).
- `PC_COMPAT_UPSCALER_QUALITY`: case-insensitive `Native` (1.0x) | `Quality` (1.5x, default) | `Balanced` (1.7x) | `Performance` (2.0x) | `UltraPerformance` (3.0x) (canonical shared env var with `pc_compat_config.h`; INI aliases `native_aa` and `ultra_performance` are also accepted).
- `PC_COMPAT_FSR_SHARPNESS`: `default` or float in `[0.0, 1.0]`.
- `PC_COMPAT_FSR_XBOX_HOOK_GAME`: `1` (default) or `0` to disable registered title upscaler hooks.
- `PC_COMPAT_FSR_RT_POOL_MB`: optional demand-backed RT pool size in MiB when a title RT pool hook is active (default `960` on XSX/PC, `512` on XSS; clamped to `[297, 1008]`).
- `PC_COMPAT_FSR_XBOX_TRACE=1` (or `PC_COMPAT_TRACE=1`): enables compact OutputDebugString trace & detach telemetry summary.
- `PC_COMPAT_FSR_XBOX_FORCE_FALLBACK=1`: forces the lightweight compute upscale fallback path for diagnostics.
- `PC_COMPAT_FFX_DEBUG_CHECK=1`: enables PC FidelityFX SDK debug checking create flag (`FFX_UPSCALE_ENABLE_DEBUG_CHECKING`).
- `PC_COMPAT_FFX_DISABLE_AUTO_EXPOSURE=1`: clears `FFX_UPSCALE_ENABLE_AUTO_EXPOSURE` on context creation.
- `PC_COMPAT_BENCHMARK_UPSCALER_OFF=1`: locks upscaler mode to `Off` and disables title upscaler hooks for benchmark runs.

