# Batch 3 / Agent 01 — GameSave / native async

Date: 2026-12-03. Branch: `audit/b3-a01-gamesave`.
Worktree: `C:/Users/QwQ/.devspace/worktrees/boxpcxs-5ead80a1`.
Base: `b169223` (descendant of audit baseline `7eb5816`).
Scope: S-14, S-15, S-16, S-17, S-20.

## Changes and evidence

| Issue | Root cause | Implementation | Verification |
|---|---|---|---|
| S-14 | Blob-by-blob mutation, unchecked short write/flush/metadata, partially visible commits | Immutable staging generation; flush staged files; one atomic `__gs_current` rename; preserve first HRESULT; reclaim unreachable generations on reopen; container delete commits by tombstone rename; per-provider cross-process lock | PASS: injected second blob write/disk-full, short write, flush, delete, metadata, manifest rename; actual manifest sharing violation; child termination before/after publication and reopen |
| S-15 | Async functions performed disk side effects before native Begin | Native Begin then Schedule/DoWork; Cancel before work releases reservation; running commit finishes as one transaction | PASS: manual work queue, duplicate Begin cannot delete/commit, cancellation before work leaves disk unchanged, retry succeeds |
| S-16 | Untyped result table, address reuse, eviction of live results, raw handle lifetime | Shared typed native provider context; operation identity plus monotonic registration generation; bounded 4096 records/contexts; native Cleanup destroys payload/handle ownership; result consumes only matching identity; opaque non-reused public handle IDs, shared ownership while work is accepted | PASS: wrong type, unstarted/consumed, short buffer retry, repeated Begin, manual dispatch, queued operation survives closing handles, >4000 unclaimed quota payloads retained at capacity, recovery after consuming |
| S-17 | Missing name/data limits and quota enforcement | SDK constants, 16 MiB single blob, 256 MiB provider quota, net transaction final bytes before staging; pending write bound; correct E_GS_HANDLE_EXPIRED value | PASS: 16 MiB and +1 byte; exact 256 MiB; +1 byte quota rejected; delete plus write reduces net allocation |
| S-20 | One shared directory; initialization failures lost | XUID/SCID namespaces; real user via native IUsers GetId; offline user preserved; scoped opt-in one-time legacy migration; checked directory/write probe | PASS: two storage XUIDs and two SCIDs with same container name; target-only migration preserves source and deleted import stays deleted; initialization with file as root fails |

SDK evidence: local GDKX 261000 headers and x64 xgameruntime.lib disassembly.
Name buffer sizes: SCID 65, container 256, display name 128, blob 65
(including NUL). Max blob 16 MiB; quota 256 MiB. E_GS_UPDATE_TOO_BIG
0x80830005, E_GS_QUOTA_EXCEEDED 0x80830006, E_GS_HANDLE_EXPIRED 0x8083000D.
IAsync slots: status 0x18, size 0x20, cancel 0x28, Begin 0x38, Schedule 0x48,
Complete 0x50, GetResult 0x58; queue create/dispatch/close 0x60/0x80/0x88.
IUsers native XUserGetId wrapper invokes 0x58.

## Removed paths and ownership

Old separate GameSave async payload/result map, clear-all eviction, raw pointer
handles, pre-Begin disk mutations, in-place multi-blob commit and shared
unscoped default save namespace are replaced. Supported local-save operations
remain implemented; no unknown-IID blanket success restored.

Storage layout: `<PC_COMPAT_GAMESAVE_DIR>/__gs_namespaces/<decimal XUID>/<encoded lowercase SCID>/<container>/__gs_current`.
Published generation directory contains blobs and metadata; an existing flat
container is readable until its first successful versioned commit. Old
unscoped containers are not implicitly copied to each user/title.
Set `PC_COMPAT_GAMESAVE_IMPORT_LEGACY=<decimal XUID>/<lowercase SCID>` to
explicitly import into exactly one namespace, without overwriting existing
containers or deleting the original. Remove the setting after migration.
Marker prevents a deleted imported container from being resurrected.

Agent 02/09 shared contract (xgr_internal.h):
- `LocalAsyncOperation::Run(size_t&)`, `GetResult(void*,size_t)`.
- `StartLocalAsyncOperation(block, identity, identityName, unique_ptr, scheduleWork=true)`.
- `GetLocalAsyncResult(block, identity, bufferSize, buffer, bufferUsed=nullptr)`.
- Native Begin owns context; no side effects before accepted Begin; Cleanup
  owns context disposal; successful packing transfers result ownership.
  Nonzero payload must be retrieved according to native XAsync lifetime.
  Zero payload releases operation immediately, keeps bounded typed status
  token for result/reuse. Failed Begin does not overwrite earlier result.
- Existing ScheduleAsyncCompletion remains for status-only compatibility.

Merge with Agent 02: retain Agent 01 shared provider/registration functions
and Agent 02 typed GameUI implementation, remove only UI-specific legacy
scan and allocation helpers from xgr_async.cpp. Agent 02 independently
implemented a native adapter; consolidate with shared helper as appropriate
and retest its result typing. Do not reintroduce UI argument scanning.
Standalone storage test is compiled separately to avoid conflict over build.ps1;
Agent 09 should register it in final serial build, without adding the fault
macro to production DLL.

## Validation

All writes and fault injection confined to unique temporary directories.
Production DLL build contains no runtime injection switch.

Passed on MSVC x64 /W4 /WX, GDKX 261000:
- xgr_sdk_abi_test: layout/exports/typed XSystem.
- test_gamesave: persistence, callbacks and polling, reopens, correct output
  buffers, manual queues, error results, capacity, quota, real manifest lock.
- xgr_smoke_test: modular XGR compatibility.
- test_gamesave_storage: compile-time-only injection, six fault cases,
  real child process termination on both sides of manifest rename, XUID/SCID
  isolation, explicit migration.
- git diff --check.

Build:
```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File xgameruntime/build.ps1 -VcVars 'C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvars64.bat'
# From repo root, in PowerShell 7:
. ./tools/ModuleBuildCommon.ps1
Initialize-BoxPcXsVsEnv -CompatRoot (Get-Location).Path -VcVars 'C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvars64.bat' | Out-Null
Set-Location xgameruntime/build
cl.exe /nologo /W4 /WX /O2 /MT /EHsc /std:c++20 /Fe:test_gamesave_storage.exe ../test_gamesave_storage.cpp /link /INCREMENTAL:NO
.\test_gamesave_storage.exe
```
Windows PowerShell 5 automatic toolchain discovery hit an existing strict-mode
Count issue in shared build tooling; PowerShell 7 + explicit vcvars resolved
it without modifying shared scripts.

## Remaining validation / constraints

- Real title and final combined branch testing: SKIP (Agent 09 owns).
- Real signed-in XUser identities: storage namespace tested using distinct
  numeric IDs, real native GetId call verified statically; live sign-in not run.
- Native GetResult on a never-started zero-initialized block was observed to
  return S_OK. The bounded metadata registry guards typed calls, not native
  external calls. A caller must obey XAsyncBlock lifetime and consume typed
  results or reuse the same block; abandoned zero-payload status tokens can
  occupy capacity until reuse/result. No live payload is evicted. Direct native
  block reuse outside this helper is not tracked by the typed registry.
- Abrupt process death tested, not physical power loss or filesystem failure
  beyond Win32 fault injection. Transactions already executing are not
  interrupted by Cancel; cancellation before work is side-effect-free.
- Full generation staging temporarily duplicates live blobs; optimize with
  evidence in a separate change if needed. Long path/component and
  case-insensitive filename edge cases need further SDK/filesystem coverage.
- Existing xgr_user.cpp mappings of XUserGetId (SDK 0x58) and XUserGetLocalId
  (SDK 0x48) appear swapped; outside Agent 01 ownership, notify integrator.
  GameSave uses explicit fake XUID or the real native slot, not mock slot.

Commits:
- 8fecd95: shared typed native provider
- 1b66c0b: generation validation and capacity
- 094858f: GameSave storage, async, quota, namespace
- e2f2230: fault, interruption and lifecycle regression tests

No changes to main or other agents' worktrees.
