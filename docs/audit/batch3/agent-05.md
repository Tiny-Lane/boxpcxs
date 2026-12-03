# Agent 05 — Descriptor / CBV / SRV backing
Date: 2026-12-03. Branch: audit/b3-a05-descriptor. Base: b169223.
Worktree: C:/Users/QwQ/.devspace/worktrees/boxpcxs-92552586.
Scope: R-01, V-02, S-06/V-03, preserve D-05 removal. No pool capacity increase, main checkout changes, deployment or game run.

## Issue ledger

| Issue | Status | Evidence / remaining acceptance |
|---|---|---|
| R-01 | OPEN | Allocation-time evidence implemented in 2a39ac6; compilation passed. Queue/fence correlation and serial game acceptance pending. |
| V-02 | OPEN | GPU oracle and mutation/lease regression implemented in bcf2949, e02cdfc; compiled. Source-level ring lifetime defect remains; see below. |
| S-06 | IMPLEMENTED | Existing lock-protected Tag Buffer creation and strong reference handoff retained; allocation classification in b379bae; compilation passed. |
| V-03 | OPEN | Actual adapter branch, residency/commit peak and concurrent GPU validation pending. |
| D-05 | IMPLEMENTED | No restoration of obsolete parallel Tag Buffer creation path or persistent reserved bool. |

## R-01: allocation-time failure evidence
Existing wide table, HalfView and ActiveShare paths retained. DynamicTablePool records requested/capacity/freeSlots/largestFreeRun/liveLeaseCount/freeRunCount under the same mutex as failed allocation; no allocation is introduced for failure snapshot. ResolveGpuTableForTranslated logs pre-drain pressure separately from terminal failures, includes HRESULT, table/title handle, thread and pool identity. Snapshot cannot be confused with post-drain statistics. Insufficient total slots and fragmented free runs can be differentiated; missing pool allocation snapshot marks failures outside pool allocation. CPU test adds exhaustion and fragmented request assertions. See descriptor_slot_pool.inl, descriptor_tables.cpp, scarlett_descriptor_bridge.h and test_allocator_fences.cpp. Commit 2a39ac6.
Handoff Agent03: correlate sampled descriptor pressure/failure records with recording/submission IDs, queue identity and fence values; a recording-time failure may have no assigned submission fence. Do not fabricate a fence or wait for an unsubmitted lease. Existing queue telemetry and pool retirement statistics should provide context. R-01 remains OPEN until actual serial GPU/game acceptance.

## V-02: concurrency and content
New GPU readback oracle checks first and last uint of CBVs staged by four simultaneous first-touch workers, sizes 256, 16128, 16384, 16640 and 65536 bytes; then checks mutation at the same CPU address while old CBVs have been recorded but not submitted. First-touch duplicate allocation with correct contents is allowed. Separate --cbv-wrap-oracle mode adds 544 x 64KiB unique staged contents (>32MiB) before submitting old recordings. Default test does not run the known-risk wrap scenario. Existing HalfView regression now uses a genuine staged GPUVA and records title CPU address/size explicitly; it holds the original normal/half-view leases and verifies that a new CBV version does not reuse the old half-view lease. Commit bcf2949 and e02cdfc. The wrap oracle uses native root CBVs fed by the descriptor staging resolver; separate HalfView regression holds actual descriptor leases, not a combined wrap/descriptor-table GPU oracle.
Source evidence of remaining correctness defect: srv_backing_upload.cpp StageConstantBufferView uses a 32MiB physical ring and 24MiB memo window. resolveSlabForRawPos computes (rawPos/kCbvRingBytes)&(kCbvRingMaxSlabs-1), and slice offset is modulo kCbvRingBytes. No slab generation/fence pin accompanies the returned D3D12_CONSTANT_BUFFER_VIEW_DESC. The window guards memo hits, not recorded GPU readers. DynamicTableLease retains descriptor slots, not staged CBV bytes; descriptor_tables.cpp keys active CBV sharing partly by GPUVA and size. Thus a still-live or unsubmitted reference can observe overwritten data and the same VA can identify different versions. TLS cursor polling every 64 calls is also insufficient as a proof of generation stability when other threads advance the ring. Do not label V-02 fixed based on the added tests or on matching VAs.
Required follow-up: lifetime-bearing CBV snapshot through CbvRestageFn, pre-restaged slots and existing direct/dynamic descriptor lease retention; do not recycle mapped slab ranges until their CPU writers and recording/submission owners have released them. Include generation identity and budget accounting until actual release; preserve half-view and UAV shadow key semantics. Coordinate callback/recording interface with Agent04 and queue retirement with Agent03. Avoid increasing capacity or disabling valid active sharing as a substitute. Actual UAV-shadow generation/content mutation coverage and combined wrap + descriptor-table readback remain outstanding.

## S-06 / V-03: Tag Buffer
GetOrAssignTagBufId (srv_backing_decode.cpp) takes mutex_ before EnsureTagBufferLocked and returns a strong ComPtr while locked; Clear (srv_backing_uma_texture.cpp) moves tagBuffer_ under the same lock and releases outside it. Existing serialization and reference protection kept. CreateZeroVramTagBuffer now reports which allocation was actually successful (reserved, committed L0 or committed DEFAULT), each attempted HRESULT (E_PENDING = not attempted), published resource width, committed allocation size and validity, resource identity. No persistent allocation-kind bool or legacy duplicate creation path. For a reserved resource without mapped tiles, committed allocation size is logged as zero; committed allocation info is not a residency measurement. b379bae.
Agent09: capture actual first-touch and concurrent resource identities, creation/destruction intervals, process commit and DXGI residency/peaks on the test adapter. Exercise fallback on supported configurations, and verify strong-reference retention across Clear with GPU/descriptor owners. No actual instantaneous memory peak is claimed here.

## Verification
- PASS: git diff --check b169223..HEAD.
- PASS: pwsh -NoProfile -File d3d12_xs/build.ps1 -SkipTests -Jobs 4 (89 build steps, DLL, imports and exports; no deploy).
- PASS: Ninja targets d3d12_xs_allocator_fences_test.exe and d3d12_xs_binding_uma_coherency_test.exe compile/link; rebuilt binding target after e02cdfc.
- SKIP (coordination, not device unsupported): execution of both GPU-using test executables, --cbv-first-touch-oracle and --cbv-wrap-oracle; plan assigns actual GPU/game tests to Agent09 serially. No runtime PASS claimed.
- SKIP: fixed game scenario 150s x3, longer stability and actual Tag Buffer residency/peak tests.
- Source and tests commits in order: 2a39ac6, b379bae, bcf2949, e02cdfc. Docs commit follows. Agent09 should run the standalone wrap diagnostic and treat any mismatch as an open correctness blocker, not a performance-only warning. No main merge requested.
