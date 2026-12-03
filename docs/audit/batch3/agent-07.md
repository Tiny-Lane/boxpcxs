# Agent 07 — UMA / Arena / Storage coherency (Batch 3)

- 基准：boxpcxs main `b1692237eb15c5071db5dc96a2403845c039c9ff`，含审计基准 `7eb5816`；启动时 main clean。
- 分支：`audit/b3-a07-uma`；worktree：`C:/Users/QwQ/.devspace/worktrees/boxpcxs-1e9fbf39`。
- 范围：仅 boxpcxs，未改共享构建脚本、queue、binding、descriptor、placement、Runner 或其他仓。未启动 GPU/game 实例。
- 证据：S=当前源码/调用路径；M=历史测量（审计 §M-01/02，不是此分支实测）；V=本分支专项测试。D-01/02/03 已在基线集成，未重复清理。

## M-01 — WriteWatch / UMA 热路径（UNIT_VERIFIED，整体性能仍 OPEN）

S：`ScarlettWriteWatchJournal::SampleStripe` 原本每个 dirty reset 将 stripe.dirtyEpoch 加一，而 `AppendDirtyRanges` 仅以全局 askingSeq_ 决定是否遍历历史；无关 stripe 发布也会触发其他 stripe 的 lower_bound/页/子页扫描。

修复：复用 stripe.dirtyEpoch 存放该 stripe 已发布的全局 askingSeq_（仍单调递增，所有现有 StripeDirtyEpochSum 消费者仅作变更检测）。dirty 记录安装后再发布 stamp；AppendDirtyRanges 在原 history shared lock 内判断 stamp <= consumerLastEpoch 后直接返回，避免无关历史扫描。保留 OS dirty probe/reset、history shared lock 和所有消费者 epoch，避免把未采样的 CPU write 当 clean。

提交：
- `bddc95b` perf(uma): skip unchanged stripe history using published epochs [M-01]
- `82303cb` test(uma): verify concurrent cross-stripe journal consumers [M-01]

V PASS：真实 MEM_WRITE_WATCH，两相邻 4 KiB 页面跨 2 MiB journal stripe 边界；其他消费者先 reset 左页、再跨 stripe 查询仅见左页新 epoch；两线程并发 reset/读取右页均见正确变更；随后 clean。测试源 `d3d12_xs/test_uma_write_watch_cpu.cpp`，无 GPU。

未闭环：M-01 整体的 tblUma/slotMem/bindlessUma、WriteWatch syscall 次数及独占锁降幅仍需相同工作量测量。共享锁 fast path dirty 后独占路径重复采样仍保留；跨锁期间 OS write-watch 可能新增脏页，未用已旧的范围作为当前内容版本。未重写 TableMemo / CleanSpan / CpuReclaimEpoch 或引入第二套 cache。

## M-02 — Arena CPU mirror（IMPLEMENTED）

S：`EnsureArenaSlotAvailable` 为每个 DEFAULT GPU arena 以 MEM_RESERVE|MEM_COMMIT 同时提交整块 CPU mirror（默认 16 MiB）；空闲 slot 的 CPU commit 也一直保留。当前 CPU mirror 在初始 snapshot、部分 dword merge、staging upload 和 GPU readback 时有真实用途。

修复：
- Arena 创建只 reserve CPU VA；有效 snapshot 成功且 map node 分配成功后仅 commit 对应 64 KiB slot。失败删除 provisional node，返还 slot，不发布目录项；计数仅在成功后更新。
- 回收严格保留现有 recording/sample/readback lifetimeLease 检查，成功 MEM_DECOMMIT 后才清目录并返还 slot。失败保持原 held page；重用重新 commit 并写入完整 snapshot。GPU resource/dirty dword 逻辑、partial merge、DeferredIncomplete 保持。
- 初始及 refresh 采样比较 kind、alias VA、PFN；额外拒绝读前后 kind/alias 变更。已有 OCC mappingRevision/sampleCommitSeq 检查保持。
- SnapshotStats 增加 `arenaMirrorReservedBytes` / `arenaMirrorCommittedBytes`，分别为 CPU mirror VA 与实际成功提交的 backing；持有 mutex 读取逐 arena 计数。与 GPU resource bytes / DXGI / WS 分开，不重复计入。

提交：
- `23131bd` perf(uma): commit CPU arena mirror only for live slots [M-02]
- `a3746d6` fix(uma): validate capture identity and roll back arena commit failures [M-02]

V：扩充现有 `test_page_directory_refresh.cpp` 的 tail arena/reclaim 测试，覆盖 2 页 VA reserve/1 页 commit、3 页尾部预算、重复回收、全部回收后 commit=0、重新提交；源文件编译 PASS，GPU 执行 SKIP（09 统一调度）。已有 DeferredIncomplete、真实 PFN remap、partial readback、跨 queue oracle 仍需 09 执行。未新增故障注入覆盖 VirtualAlloc/VirtualFree 失败；同 PFN 同 alias 的 A-B-A 和 native VA reuse 仍需专项 oracle，不能用全局 mapping generation 把所有无关 remap 都视为内容变化。

M：历史 48 个 arena，默认容量 48×16 MiB=768 MiB（仅在使用默认且全容量时）；优化后 CPU mirror commit = 实际 held slots × 64 KiB。空闲 slots 可释放的字节量为 reserve - commit。此为源码/配置推导，非游戏实际内存收益。所有 GPU backing 保持，满载时无 CPU mirror commit 降幅，且 slot churn 带来的 VirtualAlloc/VirtualFree syscall 开销需 A/B 验证。

## Storage → UMA coherency（UNIT_VERIFIED：guard 失效子项）

S：`xcrdapi_decompress.cpp` 完成成功请求后发布 virtual destination/alias 或 physical mapped runs；`XcrdapiDirtyRangeTracker::DrainFromRing` 在 lostRanges 时调用额外 invalidation listener。`OnUnifiedXcrdapiOverflow` 原来只调用 UMA buffer tracker InvalidateAll；Arena 以 per-slot RO guard 清洁证明跳过采样，不消费该 tracker，故丢失外部写通知后旧 guard proof 可能仍被使用。

修复：overflow 调用既有 ScarlettReadOnlyPageGuard::DisarmAll，按 TryArmPage 同样的升序锁顺序冻结 arming；用现有 DisarmSinglePageLocked 使已 armed 页失效并恢复保护，再写 FaultLogRing wildcard。保留原 buffer tracker invalidate。正常通知复用 DisarmRange 对 streaming peers 的处理，去除重复 disarm，而保留非 peer 的 CPU alias disarm。

提交：`bba27b3` fix(uma): invalidate arena guard proofs on lost Storage notifications [M-01]

V PASS：CPU 回归使用真实 PAGE_READONLY 保护的两个 64 KiB 私有页，模拟丢失通知后的 guard bulk invalidation；两页旧 proof 均无效、无关 range 收到 wildcard、保护恢复 RW，可继续写入。此项测试直接调用 guard 失效入口，未注入真实 XCRDAPI ring overflow；physical DMA 写入、失败/取消/partial completion、untracked alias 及真实 XMem 64 KiB/2 MiB mapping 端到端仍 OPEN。未修改 XCRDAPI decode/notify 数据路径。

## 本分支验证

PASS（实际执行，MSVC，/W4 /WX /O2 /Gy /MT /EHsc /std:c++20）：
- 单独编译并链接 `test_uma_write_watch_cpu.cpp` + `memory/scarlett_write_watch_journal.cpp` + `memory/scarlett_memory_domains.cpp`；执行 `uma_ww_cpu.exe`：
  - PASS: write-watch cross-stripe history and concurrent consumers
  - PASS: lost Storage notifications invalidate arena and ring guard proofs
- 上述相同 flags，/c 分别编译 `scarlett_arena_residency.cpp`（最终修改后再编译）、`scarlett_translated_page_directory.cpp`、`scarlett_arena_transfer.cpp`、`uma_buffer_refresh_state.cpp`、`test_page_directory_refresh.cpp`。
- `git diff b169223 --check` PASS。
- 使用 `tools/ModuleBuildCommon.ps1` 的 Initialize-BoxPcXsVsEnv 导入环境，编译和测试输出置于独立 `$env:TEMP/boxpcxs-b3-a07-1e9fbf39`，未部署 DLL。

复现 CPU 测试（在该 worktree 根目录 PowerShell 7 运行）：

```powershell
$root = (Get-Location).Path
. (Join-Path $root 'tools/ModuleBuildCommon.ps1')
Initialize-BoxPcXsVsEnv -CompatRoot $root | Out-Null
$out = Join-Path $env:TEMP 'boxpcxs-b3-a07-1e9fbf39'
New-Item -ItemType Directory -Force $out | Out-Null
Push-Location $out
try {
    & cl.exe /nologo /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 `
        (Join-Path $root 'd3d12_xs/test_uma_write_watch_cpu.cpp') `
        (Join-Path $root 'd3d12_xs/memory/scarlett_write_watch_journal.cpp') `
        (Join-Path $root 'd3d12_xs/memory/scarlett_memory_domains.cpp') /Fe:uma_ww_cpu.exe
    if ($LASTEXITCODE -ne 0) { throw 'compile failed' }
    & .\uma_ww_cpu.exe
    if ($LASTEXITCODE -ne 0) { throw 'CPU regression failed' }
} finally { Pop-Location }
```

SKIP（计划明确由 09 调度）：全 D3D12 链接/suite、实际 GPU oracle、真实游戏 150s×3/300s/600s、同 workload 性能及 process commit/WS/DXGI 对照；不填写 GAME_VERIFIED/CLOSED。

## 集成接口与交接

- 03/08：现有 `core/cmdlist_telemetry.cpp` slot_memory_telemetry 已获取 `const auto sm = pageDir->SnapshotStats()`。在该行 format 末尾（换行前）追加 `arenaMirrorReservedBytes=%llu arenaMirrorCommittedBytes=%llu`，按顺序追加 `static_cast<unsigned long long>(sm.arenaMirrorReservedBytes)` / `static_cast<unsigned long long>(sm.arenaMirrorCommittedBytes)`。无需改 queue API；08 parser 可将两字段作为可选的 byte-valued gauges，不与 GPU resource bytes 相加。06 将此分类加入内存归因。为避免并行改公共 telemetry，07 不直接改该共享文件。
- 09：新 CPU 测试注册在 `d3d12_xs/build.ps1` 的 testSpecs，Exe=`d3d12_xs_uma_write_watch_cpu_test.exe`；Src=`..\\test_uma_write_watch_cpu.cpp`；Deps=`obj\\scarlett_write_watch_journal.obj`, `obj\\scarlett_memory_domains.obj`；SysLibs=@()。顺序合入 07（含本台账）；运行 CPU regression + page_directory_refresh 全量；追加实际 64 KiB/2 MiB XMem 映射与 XCRDAPI overflow/physical destination GPU oracle。分开 profile 阶段累计、wall time、dispatch/frame 计数，测 WW calls/excl locks/table scans/bindless scans/arena bytes 和 p95。
- 未改变 CPU/GPU ownership、descriptor 生命周期、binding/placement 共享接口或 runtime mock。
- 交接前 production+test HEAD `bba27b3`；文档为其后单独提交。
