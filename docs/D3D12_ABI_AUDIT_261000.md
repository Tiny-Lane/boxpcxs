# GDKX 261000 ABI audit — audit/d3d12-abi

Base: a2076a9adbbc81b2328491f8dd8470c5a8ca0a7a. Scope: S-05, S-08, S-11–S-13 of BOXPCXS_FULL_CODE_AUDIT_20261203.md. GPU page mappings/Page Pool belong to the memory worktree.

## Evidence and validation

Run `pwsh -NoProfile -File d3d12_xs/test_sdk_abi.ps1` in this checkout. The oracle independently compiles the installed Xbox SDK and shim definitions, so a copied shim declaration is not itself proof of SDK layout. No SDK binaries or headers are checked in.

* SDK assertions cover the Device11, GraphicsCommandList6/8, Queue, Resource2, Fence1 and DescriptorHeap table extents, selected offsets/signatures, queue flags, sync params and frame statistics structures. This is not a full per-interface GUID/signature manifest.
* Modified production translation units and test.cpp have passed MSVC syntax checking with /W4 /WX /Zs; the standalone recording CPU test passed, including measured frame statistics and token expiry.
* The new GPU-facing queue test cases in test.cpp have not been executed. Full DLL link, hardware regression and title execution are not claimed.

## Work and remaining contracts

| Audit | This branch | Remaining |
|---|---|---|
| S-05 | Exact-width SyncTop/Bottom, typed Signal2X/WaitX; no successful fence operation with unimplemented explicit cache/control flags. Zero flags retain existing native ordering. | Nonzero queue sync/flush returns E_NOTIMPL. Nonzero list sync still uses the conservative global UAV barrier; local range, phase and flag semantics need implementation and GPU tests. This may change title behavior and is not a merge-ready synchronization solution. |
| S-08 | Correct queue GetDesc void/out, native clock calibration, preserve title queue type/flags and decode priority. | Seven Xbox priority levels are collapsed into NORMAL/HIGH on Windows, not equivalent scheduling. Physical pipe selection and full ABI/GUID manifest remain open. DescriptorHeap and other structure-return adapters require independent x64 member/sret consumer verification. |
| S-11 | Replace synthetic records with 56-byte SDK-layout tagged union and measured PresentX entry/return times for tracked tokens. Query does not synthesize scanout timestamps. | Queue, render and display times are not measured; unmeasured fields remain zero as a local convention, not an SDK guarantee. Remaining statistics types and hardware presentation verification open. |
| S-12 | Preserve title-specific stable CPU completion cell. Existing Fence slot 0x60 consumer contract is documented in scarlett_fence.h; SDK oracle verifies GetGpuAddressX returns GPUVA with no extra arguments. | Same slot cannot safely distinguish SDK and title callers by spare register contents. Requires proven GPU-accessible backing and distinct interface/consumer routing, plus lifetime/ordering tests. No fake GPUVA provided. |
| S-13 | Typed fail-closed recording thunks for FlushPipelineX, Write32/64BitValueBottomOfPipe2X; typed queue HRESULT rejection for PIX capture, HDR tone mapper, live debugging. | Remaining missing device/list/queue slots and oversized title extensions still use generic fallback. No claim of complete ABI or feature support. |

The changes avoid touching GPU mapping implementation, Page Pool or audio. Integrators should resolve overlapping queue/device/core header edits with the memory and cleanup branches. Do not deploy or merge as a completed ABI repair without resolving the remaining synchronization and Fence contracts.
