NVIDIA DLSS runtime staging directory
=====================================

- ngx_d3d12_abi.h: Clean-room public NGX D3D12 ABI declarations used for
  dynamic loading via LoadLibraryW / GetProcAddress (zero static imports).
- Optional runtime DLL placement: Place nvngx_dlss.dll here (or alongside the
  executable or in bin/). ScarlettDlssBridge also discovers
  the NVIDIA driver NGXCore runtime (_nvngx.dll) automatically via
  HKLMSOFTWARENVIDIA CorporationGlobalNGXCoreFullPath.
