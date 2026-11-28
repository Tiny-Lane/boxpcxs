# xg_xs texture layout shim

This Windows x64 DLL exposes a local CPU texture layout API for single-sample,
single-plane 2D textures and 2D arrays. Build and test with PowerShell:

```powershell
.\build.ps1
```

The script selects the latest MSVC installation including prereleases via
`vswhere` and initializes the x64 toolchain with `vcvars64.bat`. Pass
`-VcVars` to select another installation. Build intermediates, temporary files,
the DLL, the test executable, and the export listing live in `build\`.
The test loads `xg_xs.dll` from its own directory by absolute path.

## Local API

Set `XG_RESOURCE_DESC::Dimension` to `TEXTURE2D`. Populate the dimensions,
DXGI format, array size, and sample count of one. A mip count of zero
requests the full mip chain. A swizzle value of zero selects the local
size-based suggestion. For an explicit swizzle use `0x100 | mode`.
Supported layouts are Linear, 4KB_D, and
64KB_D. BC1 through BC7 use 4x4 blocks, including partial edge blocks. The
uncompressed paths include RGBA8, BGRA8, R8, R16F, and RGBA16F. See
`rdna2_tiling.h` for the complete DXGI mapping.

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

The four factory callers and their descriptor builder establish the input
field offsets and the vtable offsets for Release (0x08), GetResourceLayout
(0x10), CopyIntoSubresource (0x40), and a tile summary call (0x50).
The layout readers establish the 0x18 plane offset, 0x6c8 plane stride,
and 0x70 mip stride. Field names for the remaining layout bytes are local
interpretations. The 0x50 placeholder clears the observed summary outputs
and returns E_NOTIMPL. The tiling implementation covers the modes listed
above. Unsupported descriptors can still produce a failed factory call
with a null output.

## Verification

The standalone test resolves both exports dynamically, checks five swizzle
suggestions, checks reference-derived offsets for all six element layouts,
and exercises 84 texture cases and 882 byte-exact subresource round trips.
It calls slots 0x08, 0x10, and 0x40 by byte offset.
It also checks reverse coordinates, address uniqueness across mips and slices,
and preservation of linear row padding. The export listing is at
`build\xg_xs_exports.txt`.
