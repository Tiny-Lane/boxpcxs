# xg_xs texture layout shim

This Windows x64 DLL exposes a CPU texture layout and tile/detile API for
single-sample 1D, 2D, 2D array, and 3D volume textures, including 2-plane
depth/stencil formats. It also supports even-sized row-major 2D
`NV12`, `P010`, `P016` and `NV11` textures (including arrays and mip chains),
with separate luma and UV storage planes. In the Gen9 PC tools reference,
P016 and NV11 have full-size chroma storage, unlike ordinary DXGI video views.
Other video formats, odd dimensions and tiled video layouts are not implemented. Build and test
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
use `0x100 | mode`. Addressable layouts include Linear, 2D `256B_S/D`,
`4KB_S/D`, `64KB_S/D`, verified 2D/3D XOR equations, and 3D `4KB_S`,
`64KB_S` (plus the existing local `256B_S` volume extension). Unsupported
explicit modes fail creation with `E_NOTIMPL` and a null output, except
for the layout-only cases below. BC1 through BC7 use 4x4 blocks, including
partial edge blocks; uncompressed paths include RGBA8, BGRA8, R8, R16F, RGBA16F,
depth/stencil, and planar YUV formats. See `common/rdna2/rdna2_tiling.h` for the complete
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
Linear 1D, 2D and 3D mip chains are stored smallest mip first, as verified
against Gen9 PC tools. Each linear volume depth slice reserves a complete
mip chain; logical Z bounds shrink at each mip. NPOT mip storage uses
ceil-divided base element extents before pitch alignment; logical texel
bounds use floor-divided pixel dimensions. Copies exclude padding rows
and inactive depth slices, even for tightly packed source/destination buffers.
For thick 3D packed mips, the layout and GetMipLevelOffsetBytes expose the
shared tail base; coordinate addressing still applies the tail X/Y origin.
Remaining unverified tail placements, layout cases and size-based swizzle
thresholds need platform validation.

`common/rdna2/xg_xs_abi.h` matches the GDKX `XG_RESOURCE_LAYOUT`, `XG_PLANE_LAYOUT` (`0x18`
plane offset, `0x6c8` plane stride), and `XG_MIPLEVEL_LAYOUT` (`0x70` mip
stride) layouts via `static_assert`. `GetMipLevelOffsetBytes` (`0x28`) takes
`(plane, mip)`. `GetResourceTiling` (`0x50`) is implemented for 64 KiB tiled
2D/3D resources. Packed mip output positions are left untouched, and the
in/out count reports standard mip entries written within the requested window
(verified for 2D). The local 3D extension is retained; Gen9 PC tools return
`E_NOTIMPL` for the sampled explicit 64 KiB 3D resource, so console parity
for 3D tiling queries is not established.
`GetTextureViewDescriptor` (`0x58`) produces the Gen9 eight-DWORD template
for the supported 8/16/32-bit single- and multi-channel formats, RGBA/BGRA,
BC1 through BC7 (including supported sRGB, SNORM and typeless variants),
D24S8 and D32_FLOAT across LINEAR, 256B_S, 4KB_S/D and 64KB_S/D in 2D.
NV12, P010, P016 and NV11 planes are supported for linear 2D textures.
1D linear and 3D LINEAR/4KB_S/64KB_S view types are also implemented;
the dimension-specific differential suite uses RGBA8. Unverified formats
and other view swizzles return `E_NOTIMPL`. Descriptor support does not imply
complete hardware tiling or compression metadata emulation.
Gen9 pipe/bank XOR address equations for the tested 2D modes and 3D
standard, display, Z and render modes live in `rdna2_xor_equations.h`.
The equations are interoperability masks derived from coordinate queries,
not SDK code or a runtime SDK dependency. Forward addressing and the
GF(2) inverse share these equations; XOR copies use the same addresses.
3D Z/R use thin slices, and thick 3D modes (including 3D 64KB_D_X) use packed
mip tails with ceil-divided mip depth padding and tail Slice2DSizeBytes equal
to tileSize / blockD (matching GDKX 261000). Gen9 XOR equations cover 11-bit
X/Y and 8-bit Z/slice masks (including z[7] = 0x0100 for 3D 1B/2B 64KB_S_X).
For 3D D_X at 8/16 bytes per element the reference exposes no address equation;
local address queries return XG_INVALID_OFFSET and copies fail E_NOTIMPL.
CPU subresource copies in `common/rdna2/transfer.cpp`
exploit the compile-time verified 256-byte atomic micro-tile invariant with
SSE2/AVX2 micro-tile kernels (including Morton 64KB_Z_X), macro-tile hoisted
XOR bases, write-sequential linear row streaming on detile, and single-memcpy
linear pass-through.
The old additive-microtile fallback for unsupported swizzles is removed
from XG. Each plane explicitly distinguishes Linear, Standard, XOR and
Unavailable addressing. Shared block geometry does not authorize data
access. Legacy 2D non-XOR Z layout queries, observed 1D Z_X/R_X geometry,
and the 3D D_X cases without a usable equation retain layout-only objects.
The 1D reference reports an invalid public equation index but can still
address some texels internally; the local 1D tiled path is not implemented.
Unavailable planes return XG_INVALID_OFFSET from forward queries and
E_NOTIMPL from inverse queries and copies without touching copy buffers.
The legacy 2D non-XOR Z geometry is not claimed to be hardware-validated.
`GetSwizzlePatternInfo` returns the Gen9 equation index and block geometry
for the verified dimension/mode/element-size combinations, with an invalid
index for linear and unverified equations. `d3d12_xs` UMA/SRV CPU and GPU
detilers share these equations and mip-tail geometry via `common/rdna2/layout_core.h`.
D3D12 CPU upload and readback use the same bounded transfer implementation as XG.
`XGSuggestSwizzleMode` supports `NONE`, `OPTIMIZE_FOR_PERFORMANCE`, and
`OPTIMIZE_FOR_MEMORY_FOOTPRINT`. Unsupported descriptors can still produce a
failed factory call with a null output.

## Verification

The optional `build\xg_xs_test.exe --sdk-tiling` mode compares tiling windows
against the locally installed Gen9 PC tools DLL. The `--sdk-probe` mode compares linear 2D layouts, individual mip offsets,
and all eight texture descriptor DWORDs against the official PC tools DLL.
`--sdk-views` compares 351 2D view templates and the corresponding layouts
(total size, plane offsets, array strides, mip offsets and row pitches) across
16 formats, three dimension/array/mip configurations and seven layouts where
accepted by the reference. A descriptor or layout mismatch fails the test.
`--sdk-dimensions` compares 12 RGBA8 1D/3D resource views and layouts,
including 256 corner-coordinate comparisons. `--sdk-formats` checks 179
view templates for accepted single-mip 2D formats and layouts.
`--sdk-xor` verifies 68 accepted 2D/3D configurations: 151074 valid
coordinate queries, 4188 SDK-invalid queries, 151074 inverse queries and
198 copy round trips against buffers independently populated using SDK
addresses; resource size, slice stride, view template and bank rotation
fields are also checked. `--sdk-patterns` compares 132 complete swizzle
pattern info results, including size/stride checks for the sampled 1D
tiled layouts. The standalone suite rejects unsupported modes and verifies
that metadata-only copies fail without modifying source or destination.
`--sdk-xor-basis` and `--sdk-xor-volume` are diagnostic
probes for coordinate equations and volume layouts, respectively.
These tests cover the sampled Gen9 PC tool configuration, not all console
hardware or all possible formats, flags, mip chains and samples. All SDK
probes use `GameDKXboxLatest` and a locally authorized SDK installation in
the test process; SDK files are not linked or required by the runtime.

The standalone test (`xg_xs_test.exe`) resolves both exports dynamically, checks
2D/3D bijection equations and 7 swizzle suggestions, exercises 141 texture
cases across `LINEAR`, `4KB_S`, `4KB_D`, `64KB_S`, and `64KB_D` (including
3D volumes, mip-tails, and 120 NPOT chunked copy cross-checks), verifies
`GetResourceTiling` (`0x50`), and runs a 4-thread concurrent stress test. The
export listing is at `build\xg_xs_exports.txt`.
