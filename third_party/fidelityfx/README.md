# AMD FidelityFX SDK (DX12 Runtime for boxpcxs)

- **SDK Version**: AMD FidelityFX SDK `v1.1.4` (commit `c6efa6bf7f2027b3ec94f28578bb5965eabb9e55`, `ffx_api` v1.0.1 / FSR 3.1.4 DX12 backend)
- **Source URL**: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4
  - Prebuilt signed DLL: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v1.1.4/PrebuiltSignedDLL/amd_fidelityfx_dx12.dll
  - Public `ffx_api` headers: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4/ffx-api/include/ffx_api
- **License**: MIT (see `LICENSE.txt`)

## Binary Verification

| File | Size (bytes) | FileVersion / ProductVersion | Authenticode Signer | SHA-256 |
| --- | ---: | --- | --- | --- |
| `bin/amd_fidelityfx_dx12.dll` | 6,675,664 | `1.0.1.41314` / `1.0.1.0` | `CN=Advanced Micro Devices, O=Advanced Micro Devices, S=California, C=US` (Valid) | `12A5081257EC95B0B53AD51B4A87FB3C03F97FE0BBB59F9496968F8D50EF93A6` |

## Directory Layout

- `bin/amd_fidelityfx_dx12.dll` — Official AMD signed prebuilt DX12 FidelityFX API runtime (loaded dynamically at runtime via `LoadLibraryExW` + `GetProcAddress`; **never** statically linked into `d3d12_xs.dll`).
- `include/ffx_api/ffx_api.h` — Core FidelityFX API entry points and descriptors.
- `include/ffx_api/ffx_api.hpp` — Optional C++ convenience wrappers.
- `include/ffx_api/ffx_api_loader.h` — Dynamic loader helper (`ffxFunctions` / `ffxLoadFunctions`).
- `include/ffx_api/ffx_api_types.h` — Shared surface format, resource, and dimension types.
- `include/ffx_api/ffx_upscale.h`, `ffx_upscale.hpp` — FSR 3.1 Upscaler descriptors and queries.
- `include/ffx_api/dx12/ffx_api_dx12.h`, `ffx_api_dx12.hpp` — DirectX 12 backend descriptor and resource conversion helpers.
- `LICENSE.txt` — Official AMD MIT license text.
