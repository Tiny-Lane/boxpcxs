# Integrating `d3d12_xs` into `boxpcxs`

`d3d12_xs` is intentionally deferred while it undergoes standalone refactoring into a lean translation-only graphics layer. All hooks and build integration points in `boxpcxs` are already prepared for drop-in migration.

## Drop-In Requirements

1. Place the refactored module at `d3d12_xs\` with an incremental Ninja entrypoint `d3d12_xs\build_ninja.ps1` producing `d3d12_xs\build_ninja\d3d12_xs.dll`.
2. `build_all.ps1` automatically detects `d3d12_xs\build_ninja.ps1`, inserts `d3d12_xs` right after `xmem`, runs `-SmokeTests` unless `-SkipTests` is passed, and stages `d3d12_xs.dll` into `bin\` when `-Deploy` is specified.
3. Keep `d3d12_xs.dll` free of static imports on `d3d12.lib`, `d3dcompiler_47.lib`, and `amd_fidelityfx_dx12.dll`.
4. Keep all code title-agnostic; consume any title-specific shader packs or cache paths via environment variables or `common\pc_compat_config.h`.

## Shared Cross-Module Contracts Already in `boxpcxs`

- **COM unwrap & external pass notification**: include `../common/scarlett_native_unwrap.h` (`kScarlettNativeDeviceUnwrapIid`, `kScarlettNativeCommandListUnwrapIid`, `kScarlettNativeResourceUnwrapIid`, `IScarlettExternalPassNotifier`). `amd_fidelityfx_xbox` already targets this header.
- **Runtime config**: include `../common/pc_compat_config.h` for `XSX`/`XSS` console profile and INI settings.
- **Memory & write-watch**: import `xmem` compat exports (`xmem/xmem_write_watch.h`, `xmem/xmem_internal.h` / compat entry points) and `xcrdapi/xcrdapi_write_notify.h`.
- **Texture layout**: share RDNA2 ABI definitions from `xg_xs/xg_xs_abi.h` and `xg_xs/rdna2_tiling.h`.
- **Upscalers & overlay**: load `amd_fidelityfx_loader_xbox.dll` (`@6..@10` control API) dynamically, link `dlss_bridge/build/scarlett_dlss_bridge.lib` if desired, and compile Dear ImGui from `third_party/imgui/`.

## Temporary Usage Before Migration

While `d3d12_xs.dll` is built outside this repository, title launchers can either stage `d3d12_xs.dll` alongside `boxpcxs\bin\` or pass `-DllDirectory` pointing to a combined staging directory.
