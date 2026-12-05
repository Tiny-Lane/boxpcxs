# Platform ABI audit — 2026-12-03

Branch: audit/platform-abi. Base: a2076a9adbbc81b2328491f8dd8470c5a8ca0a7a.
Scope: GameInput, XGameRuntime, FidelityFX, host and CPU ISA compatibility.
The historical review used Microsoft GDKX 261000 Xbox headers and libraries, local native runtime exports, bundled FidelityFX PC SDK headers and original Xbox DLL export tables. [Original audit](archive/BOXPCXS_FULL_CODE_AUDIT_20261203.md)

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

## Follow-up fixes and evidence

| Commit | Evidence and change |
|---|---|
| feb1934 | SDK static dispatch call sites establish PLS slots 0x18/0x20/0x28, Networking certificate/hint/register/unregister slots 0x70/0x78/0x80/0x88. PLS uses SDK 32-byte space info and measured local storage; unsupported network registration and certificate verification fail explicitly. Independent SDK and persistence/smoke tests passed. |
| 0025b3b | SDK library symbol signatures establish QueryApiImpl's three arguments, initialization variants' two/three/four arguments, HRESULT and void results and typed error reporting. Removed generic Fn4/Fn0; native runtime initialization serialized and system directory resolved explicitly. XGR tests passed. |
| 2558f67 | Native XAsync begin/complete owns status and queue dispatch. Removed callback-only fallback and use COM RAII; Begin failure propagated. Independent manual queue, polling without callback and single-completion tests passed. |
| a584fd9 | FidelityFX rejects malformed/duplicate/cyclic descriptor chains and invalid callback pairs; translated descriptors retained in context, redundant scratch dimension state removed; unknown extended query and contextless usage fail. Hardware/WARP and negative tests passed. |
| 3da49e1 | GameInput retains 256 ordered samples, removes duplicate sampling and two-snapshot state; historical reads preserve actual samples and stale-reference errors. Independent SDK history/eviction and existing tests passed. |
| 8eb0197 | GameUI, Package and Accessibility no longer acquire fabricated local interfaces; native query results propagated. Removed speculative async pointer scanning, unsynchronized suppression cache and UI-specific vtable. GameSave file API slots 0xF0/0xF8/0x100 checked against SDK and return E_NOTIMPL; unstarted/consumed save results fail instead of synthesizing handles, quota or success. Native forwarding, negative save-result tests, SDK ABI and persistence/smoke tests passed. |

## Open issues — not closure claims

1. XGR remaining mixed-interface generic StubNoop/StubTracedNoop slots require individual SDK classification and typed implementations or rejection. User/store offline mock semantics, real network certificate/callback behavior, GameSave async-result ownership/type matching and cancellation remain open. Native forwarding for GameUI/Package/Accessibility can expose native unsupported errors; actual title startup has not been retested after removing synthetic success. The old PC_COMPAT_XGR_UI_ABORT and PC_COMPAT_XGR_FORWARD_PACKAGE switches have been removed.
2. GameInput real GuideButton bridging, virtual callback dispatch, cross-device ordering, async enumeration, native COM factory and module unload lifetime remain open. The bounded history holds real sampled states; no interpolation is claimed.
3. FidelityFX private Xbox version/provider mappings and extended query 0x1000A still require independent reference evidence. Descriptor ring wraparound and scratch texture replacement require GPU submission/fence-based lifetime validation. Spatial fallback remains a spatial provider, with no reactive mask support.
4. Host/CPU baseline tests are regression evidence. No full game launch, title-level end-to-end stress or integration against other worktree changes was performed.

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

## 2026-12-03 isolated integration evidence

- The subsequent `cc36466` integration retained typed local GameUI, GameUiClass, Package and GameAccessibility mocks and restored their explicit fallback and forwarding switches. UI work uses XAsync begin and complete. Network callback registration uses the SDK-correct `0x80` slot and verifies token lifetime on unregister. XGR build, independent SDK ABI, GameSave persistence and smoke tests passed on the integrated tree. [Later GameSave and GameUI ABI](archive/BATCH3_VALIDATION_20261203.md#gamesave-and-gameui-abi)
- `343525d` made the aggregate build run the XCRDAPI regression executable explicitly. XMem and XG suites and the XCRDAPI core and BCPack tests passed. The audio suite and independent SDK probes, the GameInput SDK consumer, the FidelityFX RTX 4070 Laptop GPU and WARP controls, the 2,000-iteration FidelityFX regression and the host loader and TLS tests also passed.
- The CPU ISA test exited with `0xC0000005` on its first integration run and passed on a direct rerun. The integration branch had no CPU ISA change from its base, so this is recorded as an unresolved intermittent result for that baseline. [Integration provenance](D3D12_ABI_AUDIT_261000.md#2026-12-03-isolated-integration-evidence)
