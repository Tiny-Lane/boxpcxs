# Batch 3 — Agent 02 — GameUI typed headless mock

- Date: 2026-12-03
- Issue: S-19 (P1), **UNIT_VERIFIED**; game verification reserved for Agent 09.
- Base: `b1692237eb15c5071db5dc96a2403845c039c9ff`, descendant of audit baseline `7eb5816`.
- Branch: `audit/b3-a02-gameui`.
- Worktree: `C:/Users/QwQ/.devspace/worktrees/boxpcxs-4ee201ac`.
- Implementation/test commit: `24a5bcbb75bddfc8d583d89184d0e5d50f5f534f`.
- Main checkout was clean on entry. No other agent worktree was modified.

## Evidence and root cause

Static evidence (S-19): the previous `xgr_async.cpp` scanned the first four arguments for readable memory and a callback within TitleImageRange. This excluded valid callback-free polling, mixed up ordinary arguments and async blocks, could begin an unrelated block, and returned success when no native operation was registered. In addition the old smoke test called slot 0x20 as if it were an async Begin; GDKX defines it as MessageDialogResult.

SDK evidence: installed GDKX 261000 `xbox/include/XGameUI.h`, `XAsync.h`, `XAsyncProvider.h`; x64 `xbox/lib/x64/xgameruntime.lib` inspected with MSVC dumpbin /disasm. GameUI class GUID dfcd4649-4ff8-4043-ba07-35d607df98b0 and interface GUID eaf669df-5542-4590-99a3-8dc061f837cc appear in the SDK wrappers. IAsyncImpl1 offsets: 0x18 GetStatus, 0x20 GetResultSize, 0x38 Begin, 0x50 Complete, 0x58 GetResult. SDK public function types are checked by the production Bind template (adds COM self parameter) and independently used by the test's SDK-derived slot signatures. Offsets below were obtained from the static wrapper disassembly rather than header declaration order.

## Implemented contract

| SDK slot(s) | Operation | Headless behavior |
|---|---|---|
| 0x18/20 | MessageDialog | Native async; result is the caller's valid default button. |
| 0x28/30, 0x38/40, 0x48/50 | Invite, Profile, Achievements | Explicit status-only native completion; no external UI or service transaction. |
| 0x58/60/68 | PlayerPicker | Validate counts and min/max. Empty selection when min=0, otherwise native E_ABORT. Count=0, result consumes native empty marker. |
| 0x70/78 | ErrorDialog | Status-only native completion. |
| 0x80 | NotificationPositionHint | Validate SDK enum; explicit headless no-op. |
| 0x88/90/98 | TextEntry | Native payload: empty, NUL-terminated UTF-8 string, size/used=1. Short buffer is retryable. |
| 0xC0/C8/D0/D8 | WebAuthentication | Native completion with E_ABORT, no fabricated authentication URI; failure outputs cleared. |
| 0xE0/E8 | Private ManageSpace | Wrapper disassembly confirms argument count/register order, public result structure unavailable. Cancel via native XAsync, no output layout fabricated. |
| 0xF0/F8, 0x140/148 | MultiplayerActivityInvite, StateShare | Explicit status-only native completion. |
| 0x110–138 | Nonmodal text entry | Typed signatures; no live keyboard object, Open returns E_NOTIMPL (null handle), invalid handles return E_HANDLE. Close is void. |
| 0x150–190 | Custom UI callbacks/responses | Empty callback registration with system UI fallback is accepted; actual custom callback registration is explicitly unsupported, and absent callback handles return E_HANDLE. |
| Other non-COM slots | Unclassified | No inherited blanket S_OK. No claim of private ABI support. |

Headless decisions: modal text input returns an empty string (does not echo default text), picker does not invent players, remote authentication/storage UI is canceled. No real desktop or Xbox UI is created. These policies need game-level regression confirmation; do not replace supported modal/no-output routes with blanket errors.

`PC_COMPAT_XGR_UI_ABORT=1` rejects new modal Begin requests with E_ABORT; no native callback is owed on failed Begin. Already accepted operations remain retrievable even if the environment changes. Both GameUI IID and class view remain mocked; Package, Accessibility, mock-disabled native forwarding, and InitializeApiImplEx2 compatibility are unchanged.

Payload context is immutable static data, owned for delivery by native XAsync; no additional heap allocation, async-block address map, timer, suppression cache, or callback simulation. Native Begin must succeed before Complete. Result methods validate required output buffers, use native GetResult identities, reject wrong payload size/type before consuming, and propagate errors. The native size query has no identity argument; the three local GameUI payload types have distinct sizes. Status-only results read native status and reject a still-live data payload. Native status-only completion releases its provider state; it does not retain operation identity after cleanup. Caller must still obey the SDK's lifetime and result-consumption rules for payload-producing calls.

## Removed paths and ownership handoff

- Deleted `LooksLikeAsyncBlock`, `CompleteUiCall`, `UiTracedStub`, `FillUiSlots`, `AllocateUiVtable`, and the obsolete title image include from `xgr_async.cpp`.
- Added `xgr_gameui.cpp` with the typed dispatch and `test_gameui.cpp`. Corrected the incorrect smoke-test offsets and added the isolated XGR module source/test registration to `xgameruntime/build.ps1`.
- Agent 01 owns shared native XAsync lifecycle. This commit changes only the UI-specific code in `xgr_async.cpp` and the UI declaration in `xgr_internal.h`; no modification to the existing shared `ScheduleAsyncCompletion` implementation. Its status-only helper is reused. The UI-specific native API adapter is intentionally local because the committed base does not expose the shared native query or typed provider contract; immutable payloads need no separate ownership tracker.
- At handoff Agent 01's shared typed helper was in progress in its own worktree, not yet a committed dependency. Do not merge its dirty files. Agent 09: merge Agent 01 first, then Agent 02; retain the new shared helpers while removing the old UI scan/fill code and retaining only one `UiVtable`. Review possible consolidation of the small native query/slot adapter through the shared API once its final contract is committed. Agent 01 may remove `IsGameSaveHandle` if its remaining GameSave uses are eliminated; Agent 02 no longer calls it.
- Agent 09 owns final build registration reconciliation and real game acceptance. Do not overwrite either agent's build/test hunks.

## Verification

Command (worktree, independent build output):

```powershell
pwsh.exe -NoProfile -File xgameruntime/build.ps1 -VcVars 'C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvars64.bat'
git diff --cached --check
```

| Test | Result |
|---|---|
| MSVC /W4 /WX DLL build and link; 10 named/ordinal exports | PASS |
| xgr_sdk_abi_test | PASS |
| test_gameui (GDKX 261000 independent consumer) | PASS |
| test_gamesave persistence | PASS |
| xgr_smoke_test (including Package/Accessibility and mock-disabled native forwarding) | PASS |
| git diff --cached --check | PASS |
| Real game / GPU acceptance | SKIP — Agent 09 owns serial game tests |

GameUI tests cover both query views, typed modal Begin/Result slots, callback-free native polling, manual queue exactly-once dispatch, ordinary default-queue callback, dialog default button, repeated Begin rejection while payload is unconsumed, wrong payload result without consuming original, short-buffer retry, result consumption and block reuse, empty selection and required-selection cancellation, authentication abort, UI_ABORT no-callback contract, nonmodal invalid handles and custom response slots. No new GPU/game process launched.

Initial build using Windows PowerShell's automatic VS detection failed in the existing shared helper (StrictMode Count property). Using PowerShell 7 and explicit vcvars64.bat resolved it without shared build-script edits. First standalone test compile needed <initializer_list>; fixed and all subsequent full module test runs passed.

Remaining validation: actual title use of private/unclassified slots, real UI call sequence and policies, and final integration with Agent 01's native provider contract. S-19 remains UNIT_VERIFIED until game verification.
