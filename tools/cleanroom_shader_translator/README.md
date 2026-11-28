# Scarlett clean-room shader translator

Standalone Windows x64 C++20 library and CLI for DXBC inspection, AMD RDNA 2 disassembly, and Wave32 compute translation. The library implements PCSH v1 read/write using the local runtime's serialized format. The CLI runs DXC in a separate process for Shader Model 6.6 output.

## Build and verify

From the tool directory, run:

```powershell
.\build.ps1 -SelfTest
```

The build uses MSVC `/std:c++20 /MP /W4 /WX` and prints the location of the executable and its companion static library in a private temporary directory. `-VcVars` selects a Visual Studio toolchain and `-OutDir` overrides the build directory. The library links Windows BCrypt for digests and the vendored `third_party/libdeflate` for zlib decoding. SDK DXC is located via PATH or the installed Windows SDK. DXC is required for the DXIL and pack portion of the tests because FXC targets older shader models.

## CLI

```text
cleanroom_shader_translator inspect FILE [--native FOURCC:OFFSET:SIZE]
cleanroom_shader_translator inspect PACK.pcshp [--pack-record N] [--pack-stage ps|vs|cs|ms] [--pack-verify]
cleanroom_shader_translator translate FILE -o NEW.hlsl --native FOURCC:OFFSET:SIZE
    [--threads X,Y,Z] [--local-id VX,VY,VZ] [--root KIND:SGPR:SLOT[:DWORD]]
    [--expect-sha256 HEX] [--compile-dxil NEW.dxil] [--emit-pcshp NEW.pcshp] [--dxc PATH]
cleanroom_shader_translator emit-header FILE -o NEW.hlsl [--threads X,Y,Z]
    [--root KIND:SGPR:SLOT[:DWORD]] [--expect-sha256 HEX]
    [--compile-dxil NEW.dxil] [--emit-pcshp NEW.pcshp] [--dxc PATH]
cleanroom_shader_translator self-test
```

- `inspect` lists chunk offsets and sizes, DXBC and SHA-256 digests, stage, PSV0 resource bindings, and threadgroup dimensions when available. It reports DXBC retail digest verification, standard MD5 matches over the container body, or missing or unrecognized digest status. SHA-256 verification against a known digest is available through `--expect-sha256`.
- `inspect` also parses `SFI0` feature flags, `PSV0` stage-specific runtime metadata (Vertex `outputPositionPresent`, Pixel `depthOutput`/`sampleFrequency`, Mesh `meshOutputTopology`/`maxOutputVertices`/`maxOutputPrimitives`/`groupSharedBytes`/`payloadBytes`), and `ISG1`/`OSG1`/`PSG1` (`ISGN`/`OSGN`/`PCSG`) signature tables.
- `inspect PACK.pcshp` prints a per-stage summary across Pixel (0), Vertex (1), Compute (5), and Mesh (13) records and validates stage-representative records; `--pack-verify` validates every record container in the pack, and `--pack-record N` or `--pack-stage ps|vs|cs|ms` inspects a single record plus its embedded DXIL stage metadata.
- `inspect` automatically disassembles the observed XDAT v3/XBCH v3/FSSM 1.1 vertex and pixel layout after validating zlib and section bounds. `--native` selects a DWORD-aligned instruction range relative to a chunk payload and prints instruction offsets, opcodes, operands, and branch targets. Translation uses an explicit raw instruction range and ABI mapping.
- `--threads` supplies dimensions when PSV0 lacks them. `--local-id 0,-,-` maps the workgroup-local X coordinate to `v0`. A dash leaves that component unmapped. `--root constant:3:1:2` maps `s3` to dword 2 of title root parameter 1. `--root table:2:4` maps `s2` to the translated table token for title parameter 4. `--root srv:0:5` and `--root uav:0:5` map scalar address pairs starting at `s0` to raw desktop descriptors for title parameter 5. Supply only mappings established for the specific shader.
- `--emit-pcshp` compiles the HLSL with DXC and writes a v1 record keyed by the original input's stage, SHA-256, and DXBC digest. `--compile-dxil` also saves the standalone desktop container. The reader loads the index and reads requested records by offset, including from large packs.
- `emit-header` emits clean-room HLSL stage headers and signature structs (`vs_6_6` / `ms_6_6`) from parsed Vertex or Mesh metadata and optionally compiles DXIL or writes a PCSH v1 pack record.

## Translation coverage

The instruction decoder uses AMD's published RDNA 2 encoding data for scalar and vector ALU, scalar memory, buffer and image operations, flat/global/scratch memory, LDS and export. It records extension words for literals, NSA, DPP and SDWA. Decoding and CFG inspection cover more instructions than HLSL emission.

Wave32 emission supports a compute subset with DWORD moves, selected arithmetic and comparisons, SCC/VCC/EXEC branches, mask save and restore, straight-line barriers, and explicitly mapped raw root SRV/UAV loads and stores. It represents conditional vector writes with per-lane EXEC predicates and computes comparison masks with wave ballots. Unsupported instructions, unbound register inputs and unsupported resource addressing produce errors. Vertex and Mesh stages support stage metadata/signature parsing and compilable SM 6.6 stage header emission (`vs_6_6` / `ms_6_6`), plus full PCSH v1 stage-0/1/5/13 inspection and verification. Private Xbox resource, interpolation, export and mesh body semantics require additional evidence before full HLSL lowering can be implemented. The self-test verifies DXC `cs_6_6`/`vs_6_6`/`ms_6_6`/`ps_6_6` compilation and multi-stage PCSH v1 serialization.

## Sources

- Microsoft DXIL container, PSV0 structures and retail digest format. [DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler)
- AMD opcode, instruction encoding and operand layout data. `python generate_isa.py AMD_GPU_MR_ISA_XML_2026_08_06.zip` regenerates the checked-in table. [AMD GPUOpen machine-readable ISA](https://gpuopen.com/machine-readable-isa/)
- PCSH v1 field offsets and binding conventions come from the workspace's translated shader cache header. XDAT/FSSM container boundaries were checked against two read-only shader inputs.
