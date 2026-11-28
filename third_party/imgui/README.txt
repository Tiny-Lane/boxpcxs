Dear ImGui v1.91.9b (MIT License, upstream https://github.com/ocornut/imgui, commit f5befd2d29e66809cd1110a152e375a7f1981f06)

Minimal vendored subset for pc_compat F1 runtime control panel and telemetry overlay:
- Core: imconfig.h, imgui.h, imgui_internal.h, imgui.cpp, imgui_draw.cpp, imgui_tables.cpp, imgui_widgets.cpp, imstb_*.h
- Backends: backends/imgui_impl_win32.{h,cpp}, backends/imgui_impl_dx12.{h,cpp}

pc_compat local adjustments (zero static imports outside USER32.dll / KERNEL32.dll):
1. imconfig.h defines IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS, IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS,
   IMGUI_DISABLE_DEMO_WINDOWS, IMGUI_DISABLE_DEBUG_TOOLS, and IMGUI_IMPL_WIN32_DISABLE_GAMEPAD.
2. backends/imgui_impl_win32.cpp removes #pragma comment(lib, "gdi32" / "dwmapi") and static GDI32/DWMAPI calls.
3. backends/imgui_impl_dx12.{h,cpp} removes #pragma comment(lib, "d3dcompiler"), dynamically loads
   D3D12SerializeVersionedRootSignature / D3D12SerializeRootSignature from System32 d3d12.dll and D3DCompile
   from System32 d3dcompiler_47.dll, supports multi-format RTV PSO caching, one-shot font upload when
   CommandQueue is null, ImGui_ImplDX12_RenderDrawDataEx(draw_data, cmd_list, slot_index, rtv_format),
   and ImGui_ImplDX12_DetachResourcesOnAbandon().
