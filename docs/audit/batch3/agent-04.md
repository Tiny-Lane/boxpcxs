# Agent 04 — Render / Root / PCSH handoff

## Baseline and isolation

- boxpcxs base: `b1692237eb15c5071db5dc96a2403845c039c9ff` (includes Ambient handoff `1e3ba76892ae0cda7817fdd6130c7ba92ae7ae6c`).
- Branch: `audit/b3-a04-render-root`. Independent worktree; main not modified, no deployment.
- vicebox reference: `8d0815e7dcbbbfe1e0293d8b0d0dd44cc58b7f52`; no changes to vicebox/runner or shader packs.

## S-18 — IMPLEMENTED; targeted CPU regression PASS

Commit: `a8ce1eed95aa496a94f1990129891988a22c339d`.

Root cause: title root indices and native PC root-signature limits shared a 32-slot staging limit. Title root constants, descriptor tables and root VAs beyond that boundary could be lost before translated bindings were resolved. Console title slots 0–127 are a separate namespace from the desktop 64-DWORD root cost.

Changes:
- `scarlett_compute_binding.h`: independent title-slot capacity; sparse allocation of extended constant slots preserves the original inline storage for low slots. Invalid slot/range and allocation failures return HRESULT rather than truncate silently. Native desktop bookkeeping remains bounded by desktop root cost.
- `core/binding/compute_recording.cpp`, `core/d3d12_xs_cmdlist_binding.cpp`, `core/binding/cmdlist_compute_opt_state.cpp`: staging and translated lookup use title namespace; propagate failure and maintain constant epochs. Native dispatch retains desktop limit.
- `core/d3d12_xs_cmdlist_graphics_state.cpp`: validate root constant writes before reading source memory and propagate staging failure. Graphics descriptor and VA staging use the inherited title capacity.
- `core/translated_gfx/translated_gfx_indirect.cpp`: validate title constant argument slot and DWORD range before remapping PCSH user-data entries.
- `test_recording_cpu.cpp`: root indices 31/32/63/127, 128 rejection, DWORD 63/64 and range overflow, reset and exact translated user-data packing. Added CPU-only invocation `--title-root-only`.

Verification: MSVC /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 build of test_recording_cpu.cpp, then `agent04_recording_cpu.exe --title-root-only`: PASS. Six affected C++ units (see verification section): PASS syntax/type checking. Full GPU execution (including actual high-slot descriptor/VA, graphics and indirect readback) remains SKIP pending Agent09. Native root-signature serialization still enforces 64-DWORD PC cost.

## S-22 — IMPLEMENTED; GPU regression pending

Commits:
- `74ed713ea3dcd064c3ef80823a5d8fd51fe79b16`: resource identity and subresource-matched fallback.
- `dbbd885b9445321c3bf8c6c5579a61765c058674`: mismatched mip range regression.

The previous Ambient fallback searched for a same-size depth-compatible view. Multiple distinct DSV resources can have identical dimensions. A stencil token is evidence of the actual resource, not evidence that the first same-sized candidate is correct.

`core/binding/cmdlist_compute_opt_state.cpp`: use the bound stencil SRV identity from the existing mirror token; require depth-stencil backing, stencil plane, same native resource and same mip range before accepting plane-0 candidate in the bound table. Missing identity or matching view returns failure with cleared result. Removed size-only selection. Explicit bound depth views retain the existing path.

`test_binding_uma_coherency.cpp`, TestAmbientViews / AMB-01: same-size unrelated DSV and color views, candidate order reversed, missing matching view, same resource with mismatched mip range. Compile PASS. Native GPU suite and actual Ambient output readback SKIP in parallel agent session (Agent09 schedules serial GPU runs).

## M-03 — OPEN; actual historical evidence rechecked

Reference: vicebox/runner/build/verify_render_shader_miss_audit/telemetry.txt.shaders.txt and descriptor_source/translate.log. Five compute-stage keys absent from PCSH, each requested twice:

- 7dca0804f3b6757e24168d3487da660d2bb8959ad9c5eb38ee4727df49f37388
- 1c15e1819ae9576a0f4acd4c4b4c03a3820e666f349c6497a9c23029f4ebfaa2
- 0accbcc736869476400e6ca60b3e6bb5c011d8b672e8f565c333781d2ff9ec23
- e5e0cff7c391f1f9b41c4637d8c1971f5093d3dcbbc8087e408d92bc0560ee27
- 8b86707ea77aadd6b10d5abc24160b0750f099a5f08f285c9f70e5d12a44f9cd

These are CS_TraceShadowRays resolution variants. Filtered translation failed all five with `a descriptor read only as data`. The lowering diagnostic identifies a dynamic s_load_dwordx4 from ResourceHeap; the shader consumes descriptor address bits. In victory-shader/src/emit/lower.rs, view_address accepts only a static Table offset; runtime USER_VIEW_ADDRESS consequently cannot represent a dynamic heap descriptor address. The correct next implementation requires a PCSH contract for dynamic GPU-visible title descriptor-address metadata, coherent with descriptor writes/copies and generation/lifetime (coordinate Agent05 and Agent09). SLOT_STRIDES is not a title VA substitute. No fake outputs, cache duplication, thread increase, or speculative pack change made.

Historical producer/consumer evidence: verify_indirect_mesh_args found zero X already in input (445/1522 opening, 456/1808 final); conversion preserved X, produced Y/Z=1 and zero budget-limit events. 3131 of 3193 preceding writer candidates were CS_BatchCullPreSkinnedMeshlets variants. This localizes investigation upstream of conversion; it does not establish whether a zero is a valid cull or an incorrect producer result. Capture producer output VA/range and data, barriers/visibility, consumer input and identity for a known visible mesh with the serial game run. Shadow shader absence and mesh cull must remain separate issues until causal data exists.

Historical shader audit report: 36800 pack entries, compute PSO created 2729 / failed 0, recorded 151524, dispatch/draw/indirect skips 0, Ambient resolve/fallback 34. These counters are historical and not acceptance results for this branch.

## Verification and integration

- PASS: `git diff --check` before each change commit.
- PASS: initialize MSVC environment using tools/ModuleBuildCommon.ps1 and Initialize-BoxPcXsVsEnv, compile test_recording_cpu.cpp with /W4 /WX /O2 /Gy /MT /EHsc /std:c++20, execute --title-root-only (CPU-only).
- PASS: MSVC /W4 /WX /EHsc /std:c++20 /Zs for core/binding/cmdlist_compute_opt_state.cpp, core/binding/compute_recording.cpp, core/d3d12_xs_cmdlist_binding.cpp, core/d3d12_xs_cmdlist_graphics_state.cpp, core/translated_gfx/translated_gfx_indirect.cpp, test_binding_uma_coherency.cpp. Rechecked latter after mismatched-mip addition.
- SKIP: full module build/link, GPU regression/readbacks, game run, fresh shader pack translation. No parallel game/GPU run performed.
- Agent09: integrate independent commits in planned order, resolve overlapping test registration if any, run full build/suites and GPU oracle/real game serially. S-18 CPU subset passed; S-22 compile checked only. Neither qualifies for GAME_VERIFIED or CLOSED. M-03 stays OPEN.
