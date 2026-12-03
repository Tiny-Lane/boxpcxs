# Platform ABI audit — 2026-12-03

Branch: audit/platform-abi. Base: a2076a9adbbc81b2328491f8dd8470c5a8ca0a7a.
Scope: GameInput, XGameRuntime, FidelityFX, host and CPU ISA compatibility.
Reference: project/BOXPCXS_FULL_CODE_AUDIT_20261203.md, installed Microsoft GDKX 261000 Xbox headers/libraries, local native runtime exports, bundled FidelityFX PC SDK headers and original Xbox DLL export tables. No modifications to other audit branches or deployment.

## Completed fixes and evidence

| Commit | Evidence and change |
|---|---|
| 776ce0a | XGR unknown IID/native failure no longer yields generic success; failed InitializeApiImplEx2 propagates; COM QueryInterface validates IID and out pointer; ULONG/atomic reference counts and heap lifetime. Smoke and persistence regression passed. |
| 3e483a6 | GameInput Xbox GDKX header has RegisterGuideButtonCallback in slot 10 (four explicit arguments), Windows SDK 28000 has RegisterSystemButtonCallback (five), plus trailing DeviceInfo fields. Pin GDKX header and use proxy even when virtual input disabled. Unsupported callback registrations fail, remove invented tokens; historical input preserves actual sample timestamps. Independent SDK consumer and existing tests passed. |
| 6ccf76a | FidelityFX global debug returns provider result, unknown keys/descriptors fail, spatial fallback rejects unsupported ReactiveMask dispatch instead of claiming success. Tests explicitly force fallback (WARP can run FSR 3.1.4). Hardware, WARP, dynamic resolution, error propagation and 2000-iteration concurrency tests passed; zero D3D12 Debug Layer errors. |
| fb79686 | XGR uses SDK XSystem types and declarations rather than copied structs; separate consumer loads built DLL and tests typed calls, XAsyncBlock size/alignment/offsets, XSystem enum and all ten named/ordinal exports. SDK ABI, persistence and smoke tests passed. |

## ABI reference boundaries

- GameInput GDKX 261000 GameInput.lib specifies GameInputCreate ordinal 1, verified on the built DLL by the independent test. Native System32 GameInput.dll exports 1 GameInputCreate, 2 DllCanUnloadNow, 3 DllGetClassObject. Native Windows DLL version observed: 0.2309.29708.1003. GDKX Xbox and Windows GameInput headers compared byte-identical; Windows SDK 28000 differs. Host COM factory and native version-specific interfaces are not exhaustively validated.
- Native System32 xgameruntime.dll has seven exports matching shim ordinals 1–7. Shim 8–10 are host extensions, not native runtime parity: XSystemGetAnalyticsInfo, XSystemGetDeviceType, XSystemGetRuntimeInfo. SDK xgameruntime.lib is a static dispatch library (601 symbols), not a DLL import library. Public XSystem signatures/layouts are now compiler-checked against SDK. XAsyncBlock has size 56 on x64 and matching offsets, not proof of its private state semantics.
- Original Xbox FidelityFX loader/upscaler both export ffxConfigure @1, ffxCreateContext @2, ffxDestroyContext @3, ffxDispatch @4, ffxQuery @5. Local dumpbin confirmed each. Loader extension exports 6–11 are project-defined; upscaler has five. Installed GDKX tree does not contain FidelityFX headers/libs; private Xbox descriptors are not independently SDK-verified. Existing PC SDK 3.1.4 and independent original binary export checks provide narrower evidence.
- Host: PE directories, bounds, import/TLS handling, source preservation, invalid launch rejection, exit propagation, native D3D12 device and monitored execution fixture passed. CPU ISA: CPUID/hash, SSE4a, register and flag preservation, CLZERO concurrent hot patching, MONITORX/MWAITX/RDPRU and fail-closed static patch verification passed. No changes made to these two modules.

## Open issues — not closure claims

1. XGR private IID and every vtable slot require SDK static dispatch library call-site comparison; current generic StubNoop/StubTracedNoop and UiTracedStub remain untyped success paths for recognized mock interfaces. Simply returning HRESULT from an unknown slot is not safe for bool, pointer or void signatures. Replace with typed implementations or reject unsupported interface acquisition once individual slots are classified. ScheduleAsyncCompletion fallback needs queue ownership, status/result, cancellation and single-completion verification. User/store/network semantics need individual checks.
2. GameInput real GuideButton bridging and virtual callback dispatch remain unsupported (explicit E_NOTIMPL). Full timestamp retention/interpolation, async enumeration semantics, native COM class factory and module unload lifetime remain to verify. The current proxy only returns actual retained current/previous samples for virtual temporal reads.
3. FidelityFX private Xbox descriptor chain translation, extended query 0x1000A and version/provider query failure semantics need independent reference evidence. Unknown create descriptors are still skipped; full validation is pending. Descriptor ring wraparound and scratch texture replacement need actual GPU submission/fence-based lifetime proof, not merely CPU scope retention. Spatial fallback has no reactive mask implementation and correctly returns NO_PROVIDER; it is not a temporal SDK substitute.
4. Host/CPU tests are regression evidence, not a complete audit of every PE/TLS/ISA boundary. No full game launch, title-level end-to-end stress, or integration against other worktree changes was performed.

## Reproduce

Run from isolated worktree, without deployment:

```powershell
pwsh -NoProfile -File gameinput/build.ps1
pwsh -NoProfile -File xgameruntime/build.ps1
pwsh -NoProfile -File amd_fidelityfx_xbox/build.ps1
pwsh -NoProfile -File host/build.ps1
pwsh -NoProfile -File cpu_isa_compat/build.ps1
git diff --check
```

Final individual module test runs passed. Initial test failures were corrected: the GameInput consumer now explicitly loads the worktree DLL; XGR unknown interface regression supplies an actual API IID pointer; FidelityFX fallback regression explicitly selects the fallback rather than assuming WARP always selects it. These results do not establish full platform ABI closure.
