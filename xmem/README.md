# Desktop PC Compatibility `xmem.dll`

Clean-room x64 Desktop Windows implementation of the 13 Microsoft GDK / Xbox
Series X|S `xmem.dll` exports required by PC compatibility tooling.

## Exported Symbols (13)

Defined in `xmem.def`:

1. `XMemAlloc`
2. `XMemAllocDefault`
3. `XMemAllocatePhysicalPages`
4. `XMemFree`
5. `XMemFreeDefault`
6. `XMemFreePhysicalPages`
7. `XMemGetWorkingSetStatistics`
8. `XMemIsToolsMemAvailable`
9. `XMemMapPhysicalPages`
10. `XMemMapPhysicalPagesScatter`
11. `XMemTransferMemory`
12. `XMemVirtualAlloc`
13. `XMemVirtualQuery`

## Architecture Notes

- **Heap & Physical Attributes (`XMemAlloc` / `XMemAllocDefault` / `XMemFree` / `XMemFreeDefault`)**:
  Decodes 64-bit GDKX 261000 `XALLOC_ATTRIBUTES` (`ObjectType` bits `0..13`, `PageSize` bits `14..15` for 4 KiB / 64 KiB / 2 MiB, `AllocatorId` bits `16..23`, `Alignment` 5-bit log2 code bits `24..28` decoded as `1 << code`, `MemoryType` bits `29..32` for `XALLOC_MEMTYPE_*`, and `Address32BitMapping` bit `33`). Graphics memory types (`0x1..0x6`, `0xA..0xC`) derive `XMEM_GRAPHICS`, while heap, `XALLOC_MEMTYPE_PHYSICAL_*` (`0x7..0x9`), and reserved types (`0xD..0xF`) derive `XMEM_CPU`; each `XALLOC_MEMTYPE_*` preserves its GDKX `PAGE_GRAPHICS_*` / `PAGE_WRITECOMBINE` / `PAGE_NOCACHE` protection semantics. Graphics/physical memory types, 32-bit-mapped allocations, and `>= 64 KiB` alignments allocate virtual ranges inside the Xbox VA ceiling via `VirtualAlloc2` without falling back to the 64-bit CRT heap; ordinary heap allocations use `_aligned_malloc`. Live allocations are tracked in sharded SRWLock tables, and virtual-backed `XMemAlloc` ranges are indexed in `virtualRegions` for `XMemVirtualQuery` and `XMemCompatQueryRegionMetadata`.
- **Read-Only Region Metadata Query (`XMemCompatQueryRegionMetadata` / `xmem_region_metadata.h`)**:
  Exposes a compact 48-byte C/C++-compatible C-ABI read-only query returning `XMemFlags`, physical allocation `XMemFlags`, original Xbox `PageProtection`, decoded `XALLOC_MEMTYPE_*` (`0xFF` when non-`XMemAlloc`), physical mapping category (committed private virtual, reserved/decommitted private virtual, `XMemAlloc` heap/virtual, external placeholder direct, managed pool direct/alias, or unmapped placeholder), and backing flags (`HAS_WRITE_WATCH`, `ADDRESS_32BIT`, `DEMAND_COMMIT`, `GPU_OPTIMAL`, `PENDING_UNMAP`, `COMMITTED`), verifying live OS `AllocationBase` / `Type` / `State` and paired-pool deferred unmaps.
- **Physical Page Pool (`XMemAllocatePhysicalPages` / `XMemFreePhysicalPages` / `XMemMapPhysicalPages` / `XMemMapPhysicalPagesScatter`)**:
  Backs physical page frame allocations (`64 KiB`, `2 MiB`, `4 MiB`) with real Windows page-file sections (`CreateFileMappingW(INVALID_HANDLE_VALUE, ...)`) reference-counted per PFN. Virtual mapping and scatter-gather aliasing use dynamically loaded `kernelbase.dll` placeholder APIs (`VirtualAlloc2(MEM_RESERVE | MEM_RESERVE_PLACEHOLDER)`, `VirtualFree(MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER / MEM_COALESCE_PLACEHOLDERS)`, `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)`, `UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER)`) with a safe `MapViewOfFileEx` fallback, providing genuine OS-coherent shared physical memory across multiple virtual aliases.
- **Independent static graphics backing (`XMemCompatOpenStaticGraphicsView`)**:
  Opens an independently owned section view across 64 KiB-aligned, contiguous, committed and live PFNs of explicitly retyped 32-bit graphics placeholders (at most 512 MiB). Rejects holes, noncontiguous section offsets, pending unmaps and ordinary streaming pools; the caller releases the view with `UnmapViewOfFile`. The independent view retains the original physical memory after a title VA is unmapped or freed; it does not retarget when the title remaps different PFNs.
  The D3D12 experimental consumer is opt-in via `PC_COMPAT_INPLACE_STATIC_XMEM=1` (and the normal `PC_COMPAT_INPLACE_HEAP` policy). Only CPU-upload, non-UAV buffers are admitted. The independent view and VRAM-budget accounting follow the native heap lifetime; the native resource retains the heap. Do not enable for a title whose imported resource range is remapped while live. GPU-writable/mixed-use pools, dynamic mappings, textures and unsupported drivers retain their ordinary mirror path.
- **Background Deferred Unmap (`xmem_defer_unmap.{h,cpp}`)**:
  Offloads managed placeholder `UnmapViewOfFile2(..., MEM_PRESERVE_PLACEHOLDER)` syscalls and cross-core TLB shootdowns from `XMemMapPhysicalPagesScatter`, `XMemMapPhysicalPages`, and `XMemCompatUpdateGpuPageMappingsV2` (`CopyPageMappingsBatchX` backend) onto a serialized Windows Threadpool FIFO worker with bounded pending-byte backpressure (default `192 MiB`, configurable via `PC_COMPAT_XMEM_DEFER_UNMAP_MAX_MB`). Strict VA/section coherence drains overlapping pending unmaps before remapping, `XMemVirtualQuery`, `XMemFreePhysicalPages`, region emptying, or DLL shutdown. Enabled by default; set `PC_COMPAT_XMEM_DEFER_UNMAP=0` to disable for A/B testing.
- **Virtual Memory (`XMemVirtualAlloc` / `XMemVirtualQuery`)**:
  Uses the five-argument GDKX `XMemVirtualAlloc(BaseAddress, Size, AllocationType, XMemFlags, PageProtection)` ABI and the 64-byte `XMEM_BASIC_INFORMATION` query ABI. Enforces 32-bit graphics and encoded VA ceilings without relaxing them on allocation failure. Physical page flags are independent of page protection; physical aliases share writable section backing, while original title protections are tracked separately. Sanitizes Xbox-only allocation and protection flags (`MEM_GRAPHICS`, `MEM_64K_PAGES = 0x20400000`, `MEM_2MB_PAGES = 0x20000000`, `MEM_4MB_PAGES = 0x80000000`, `MEM_TITLE_OVERRIDE`, `PAGE_GRAPHICS_*` / `PAGE_GPU_COHERENT` / `PAGE_GPU_READONLY`) to valid Desktop Win32 flags, supports `MEM_RESERVE | MEM_64K_PAGES` / `MEM_RESERVE | MEM_2MB_PAGES` (with `XMEM_MAPPABLE`) placeholder reservations and 64 KiB / 2 MiB / 4 MiB alignments, and preserves tracked Xbox protection attributes in `XMemVirtualQuery` while reconciling regions released via Win32 `VirtualFree`.
- Eligible private virtual reservations use Windows 4 KiB write-watch by default. This includes compatible, non-mappable `MEM_64K_PAGES` reserve-and-commit requests backed by private Win32 pages. Physical placeholder and section-mapped allocations retain their existing mapping path. Set `PC_COMPAT_XMEM_WRITE_WATCH=0` before loading xmem to disable automatic coverage. Explicit `MEM_WRITE_WATCH` remains available for compatible reservations. The compat query API supports atomic query and reset.
- **Working Set Statistics, Quota Transfers, and Retail Tools Query**:
  `XMemGetWorkingSetStatistics(DWORD WorkingSetFlags, PXMEM_WORKING_SET_STATISTICS Statistics)` matches the 120-byte (`0x78`) GDKX `XMEM_WORKING_SET_STATISTICS` layout and populates requested categories (`TITLE`, `TOOLS`, `STACK`, `KERNEL_POOL`, `CPU_PTE`) from live xmem state and console profile quotas. `XMemTransferMemory(XMEM_TRANSFER_TYPE TransferType, SIZE_T TransferSize)` accounts for Title/Tools/System quota transfers. `XMemIsToolsMemAvailable` returns `FALSE` (retail PC compatibility mode).
- **In-Process CPU ISA Compatibility & Optional Title Hooks (`cpu_isa_compat` + `common/title_hooks_abi.h`)**:
  Initialized automatically on `DLL_PROCESS_ATTACH` (and detached on `DLL_PROCESS_DETACH`) with zero external debugger dependency and zero on-disk EXE modifications:
  - **Generic VEH & Dynamic Patching**: Links `cpu_isa_compat.lib` to arm first-chance VEH emulation and first-exception atomic hot-patching for `CLZERO`, `MONITORX`/`MWAITX`, `SSE4a`, `CLWB`, `RDPRU`, and `RDPID`.
  - **Lazy Title-Hooks Loading (Outside `DllMain`)**: On the first non-`DllMain` allocation/query call, checks `PC_COMPAT_TITLE_HOOKS_DLL` via `BoxPcXsLoadTitleHooksFromEnv()` to run optional verified title CPU ISA hot-patches, XMem probes, and FFX hook registration without risking loader-lock deadlocks.
  - **Environment Controls**: `PC_COMPAT_CLZERO_MODE` (`auto` default = Plan 1 + Plan 2, `patch` = Plan 1 only, `veh` = Plan 2 only, `off` = disabled) and `PC_COMPAT_CLZERO_FORCE_ENABLE=1` (forces activation even on CPUs reporting native `CLZERO`).

## Build and Verification

Run from this directory in PowerShell 7 (`pwsh`) or Windows PowerShell (pure PowerShell incremental build, no temporary `.cmd` files):

```powershell
.\build.ps1
.\build\xmem_test.exe
Get-Content .\build\xmem_exports.txt
```

Pass `-VcVars "C:\path\to\vcvars64.bat"` to select a specific x64 MSVC toolchain, `-SkipTests` to skip compiling `xmem_test.exe`, or `-Clean` for a full rebuild.
All temporary files and build outputs are contained strictly under `build\`.
