# xg_xs texture layout shim

This Windows x64 DLL exposes a CPU texture layout and tile/detile API for
single-sample 1D, 2D, 2D array, and 3D volume textures, including 2-plane
depth/stencil formats. It also supports single-mip, even-sized row-major 2D
`NV12` and `P010` textures (including arrays), with separate luma and UV planes.
Other video formats and video layouts are not implemented. Build and test
with PowerShell and Ninja:

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

The script imports the x64 MSVC toolchain via `..\tools\Import-VsDevEnv.ps1`
and builds incrementally with Ninja (`-Clean`, `-Jobs`, `-Deploy`, `-SkipTests`,
`-VsInstallPath`, and `-VcVars` are supported). Build intermediates, temporary
files, the DLL, the test executable, and the export listing live in `build\`.
The test loads `xg_xs.dll` from its own directory by absolute path.

## Local API

Set `XG_RESOURCE_DESC::Dimension` to `TEXTURE1D`, `TEXTURE2D`, or `TEXTURE3D`.
Populate the dimensions, DXGI format, array size (depth for `TEXTURE3D`), and
sample count of one. A mip count of zero requests the full mip chain. A swizzle
value of zero selects the local size-based suggestion. For an explicit swizzle
use `0x100 | mode`. Supported layouts include `Linear`, `256B_*`, `4KB_*`, and
`64KB_*` modes (`2D` and `3D`). BC1 through BC7 use 4x4 blocks, including
partial edge blocks; uncompressed paths include RGBA8, BGRA8, R8, R16F, RGBA16F,
depth/stencil, and planar YUV formats. See `rdna2_tiling.h` for the complete
DXGI mapping.

Offsets are relative to the start of the resource. X and Y are element
coordinates, measured in blocks for BC formats and pixels for uncompressed
formats. A subresource index is mip + array slice * mip count. The copy
methods take the complete tiled resource buffer, a separate linear
subresource buffer, and the linear row and slice pitches in bytes. The caller
owns both buffers. Invalid element offsets return `XG_INVALID_OFFSET`.

## Reference coverage

The block-local permutations and pitch quanta follow RDNA2 / GFX10 standard
microtile bit equations. For BC 64 KiB sub-tile mip tails, the shim aligns
resident tail mips into
successively smaller aligned windows when the remaining mip chain fits.
The remaining tail placements, linear pitch, array stride, and size-based
swizzle suggestion thresholds are local policies pending platform validation.

`xg_xs_abi.h` matches the GDKX `XG_RESOURCE_LAYOUT`, `XG_PLANE_LAYOUT` (`0x18`
plane offset, `0x6c8` plane stride), and `XG_MIPLEVEL_LAYOUT` (`0x70` mip
stride) layouts via `static_assert`. `GetMipLevelOffsetBytes` (`0x28`) takes
`(plane, mip)`. `GetResourceTiling` (`0x50`) is implemented for 64 KiB tiled
2D/3D resources. Packed mip output positions are left untouched, and the
in/out count reports standard mip entries written within the requested window
(verified for 2D). The local 3D extension is retained; Gen9 PC tools return
`E_NOTIMPL` for the sampled explicit 64 KiB 3D resource, so console parity
for 3D tiling queries is not established.
`GetTextureViewDescriptor` (`0x58`) returns `E_NOTIMPL`.
`XGSuggestSwizzleMode` supports `NONE`, `OPTIMIZE_FOR_PERFORMANCE`, and
`OPTIMIZE_FOR_MEMORY_FOOTPRINT`. Unsupported descriptors can still produce a
failed factory call with a null output.

## Verification

The optional `build\xg_xs_test.exe --sdk-tiling` mode compares tiling windows
against the locally installed Gen9 PC tools DLL. The `--sdk-probe` mode reports
reference video texture layouts. Both use `GameDKXboxLatest` and a locally
authorized SDK installation in the test process; SDK files are not linked or
required by the runtime.

The standalone test (`xg_xs_test.exe`) resolves both exports dynamically, checks
2D/3D bijection equations and 7 swizzle suggestions, exercises 141 texture
cases across `LINEAR`, `4KB_S`, `4KB_D`, `64KB_S`, and `64KB_D` (including
3D volumes, mip-tails, and 120 NPOT chunked copy cross-checks), verifies
`GetResourceTiling` (`0x50`), and runs a 4-thread concurrent stress test. The
export listing is at `build\xg_xs_exports.txt`.
