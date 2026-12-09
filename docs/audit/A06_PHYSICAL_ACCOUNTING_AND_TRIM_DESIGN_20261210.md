# A06 物理记账与 Trim 时相设计及量测契约（2026-12-10）

> 关联审计：[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md) A06、[冗余清理计划](REDUNDANCY_CLEANUP_PLAN_20261209.md) NEW-MEM-2 / NEW-MEM-11 / H04/P08、[运行时改造](D3D12_RUNTIME_REWORK_20261208.md) H04b 残余。
> 本轮范围：仅限预算与维护裁剪链路设计及零行为变更量测埋点（不改现役裁剪阈值、不合并未证实池、不构建或运行 GPU 测试）。

### 重基记录（2026-12-10，至 main 35de26e）

- 主线已落地 NEW-MEM-2 单次捕获、NEW-MEM-11 传值归并与公开面收敛。本分支删除原型重复的 P4 两次读取（`QueryCardFigures` 加无参 `ComputeSmoothColdTrimPlan`），改为消费主线 `ComputeSmoothColdTrimPlan(figures)` 出参共享，并将 P4 时相读取计数由 2 更新为 1；裁剪前后观测分离不变。
- `SnapshotPhysicalAccount`、`SnapshotEventCounters`、`RecordSubHeapAlloc/Free`、`RecordStreamedHeapAlloc/Free` 与 `RecordUntaggedObject` 保持主线私有面（测试经 `ScarlettVramBudgetTestAccess` 与 `PhysicalMemoryAccountTestAccess` 访问）。A06 流式堆峰值更新移入私有 `RecordStreamedHeapAlloc` 定义，公开面仅新增观测入口 `SnapshotLedgerInstrumentation` 与非扰动读取 `PeekPoolBytes`、`PeekStreamedHeapFreeBytes`。
- 第 2.1 节的帧起点对齐、P2 所有者绑定传递、显式零覆盖三态与放置堆池所有者键控仍为待实测设计：本分支仅以计数与偏差观测（`explicitZeroKeptDivergenceChecks`、`freeScopeMismatch`）量化现状，不改变所有者预算语义与裁剪阈值，须待真实 DXGI 预算测量后另行实施。

## 1. 单次 Present 维护遍账本读取全景图（P0–P6）

生产唯一调用入口位于 `d3d12_xs/core/queue_state/queue_exec_present.cpp:1653–1681`，内层主体为 `MaybeRunPresentSmoothVramMaintenance`（`d3d12_xs/core/uma/uma_budget_trim.cpp:169–588`）。按状态变更边界（`M0–M6`）划分为七个严格有序的观测区段：

| 时相 | 代码位置 | 账本/池读取与锁行为 | 区段后状态变更（禁止跨边界合并的原因） |
| --- | --- | --- | --- |
| **P0** Present 前置 Root 扫池 | `queue_exec_present.cpp:1653–1669` | `L0.1` `budget->RefreshMemoryInfo(false)`（此时 `BeginFrame` 尚未推进帧号，按旧帧号与 50 ms 门限判定）；`L0.2` `budget->SnapshotStats()`（**`CaptureTelemetry` #1**：持 `budget->mutex_` + 33 原子 `account_->Snapshot()`）；`L0.3` 条件 `budget->IsL1UnderPressure()`（**`CaptureTelemetry` #2**）。 | **M0**：`SweepIdleUmaRootPoolsToBudget` 释放 `Bind/Card`；若释放 $\ge 4\text{ MiB}$ 则强制 `RefreshMemoryInfo(true)` 重采 DXGI。 |
| **P1** 异步上传轮询 | `uma_budget_trim.cpp:251–267` | `L1.0` `budget->BeginFrame(curFrameIndex)` 更新帧号（导致后续首次 `RefreshMemoryInfoImpl(false)` 因 `prevFrame != curFrame` 在同一 Present 内触发第二次 DXGI 驱动查询）；`L1.1` `StagingBytes()`（`PoolBytes(Upload, Pc)`）；轮询后 `L1.2` `StagingBytes()`。 | **M1**：`PollTranslatedAsyncUploads()` 回收异步纹理暂存（`Upload/Pc`）及 `Rdna2DetileCs::uavRecycler_`（`Bind/Card`）。`L1.1` 与 `L1.2` 夹持真实释放量，不可合并。 |
| **P2** 流式纹理重检与稀疏维护 | `uma_budget_trim.cpp:281–329`、`srv_backing_uma_texture.cpp:2195`、`srv_backing_uma_texture_pools.cpp:1524–1529` | **M2a**：`FlushUmaBufferSlabPoolDetachedForOwner` 持 `allocLock_` 回收稀疏 resting 块。`L2.1` `recheckBudget->QueryCardFigures(false)`（触发本帧 DXGI 驱动查询 + **`CaptureTelemetry` #3**）。**M2b**：最多 64/24 次 mip 升级（新建父堆时经 `GetPrimaryInstance()->MayGrowStreamedHeaps(0)` 额外采样，更新 `RecordSrvTextureAlloc/Free` 与 `SetKeptCacheBytes`）。`L2.2` `PlacedUmaTextureRecheckRegistry::RunForOwner` 读取全局 `GetPrimaryInstance()->SnapshotStats()`（**`CaptureTelemetry` #4**）及 `IsSrvCacheUnderPressure()`（**`CaptureTelemetry` #5**）。 | **M2a/M2b/M2c** 改变 `Geometry/Card`、`Streamed/Card`、`keptCacheBytes_`、`logicalSrvTextureBytes_` 与 `Upload/Pc`，且 `L2.2` 以全局主实例替代了当前 `owner` 预算。 |
| **P3** Kept 裁剪前观测与执行 | `uma_budget_trim.cpp:331–363`、`srv_backing_uma_texture.cpp:1501–1750` | `L3.1` `srvBacking->KeptTextureBytes()`（持 `TextureContentStore::lock_` 共享锁读当前 owner `keptBytes`）；`L3.2` `PlacedUmaTextureHeapPool::LiveHeapFreeBytes()`（持 `PlacedUmaTextureHeapPool::lock_` 共享锁汇总**全进程所有设备**空闲字节）；`L3.3` `budget->ComputeKeptCacheTrimDecision`（**`CaptureTelemetry` #6**）。 | **M3**：`TrimKeptTexturesToBudget` 拆解死 VA、裁剪 owner Kept LRU、释放空备堆 `TrimEmptySpares`、更新 `RecordSrvTextureFree`/`RecordStagingFree`/`SetKeptCacheBytes` 及 `retiredResources_`，并调用 `TrimIdleImmediateUploaders(5000)`。 |
| **P4** Kept 裁剪后 / Staging 裁剪前评估窗 | `uma_budget_trim.cpp:365–415` | **区段内零状态修改**，但连续执行：`L4.1` `QueryCardFigures(false)`（**`CaptureTelemetry` #7**）；`L4.2` `ComputeSmoothColdTrimPlan()`（**`CaptureTelemetry` #8** + `NEW-MEM-11` 同快照重复求值 + `EffectiveKeptLimitOverrideBytes()` 丢失显式 `0` 覆盖）；`L4.3` `GlobalMemoryStatusEx` + `K32GetProcessMemoryInfo`；`L4.4` `srvBacking->RetiredTextureBytes()`（持 `srvBacking->mutex_`）；`L4.5` `budget->StagingBytes()`；`L4.6` 条件 `budget->LiveInternalL1Bytes()`。 | 无区段内变更（早退门限位于 `:426`）。**P4 整体严格位于 M3 之后**，必须反映 M3 已释放的 Kept 缓存与空父堆，禁止与 P3 合并；但 P4 内部的 `L4.1`、`L4.2`、`L4.5`、`L4.6` 完全处于同一不可变读阶段。 |
| **P5** 退休资源排空与 Staging 裁剪 | `uma_budget_trim.cpp:433–558` | 满足帧/时间延迟或紧急阈值时执行 **M5a** `DrainRetiredResources()` 后读 `L5.1` `RetiredTextureBytes()`；`didTrimStaging` 时执行 **M5b**（`TrimIdleTranslatedAsyncStaging` 内部已调 `TrimIdleImmediateUploaders`，`:502` 重复再调一次；`TrimIdleCmdListStagingPools`；`TrimUnalignedRawBufferShadows`；`TrimHwRtIdleStaging`；`TrimIdleNonLocalShadows`；读 `L5.2` `LiveUmaBufferBytes()` -> `TrimUmaBuffersTo` -> 读 `L5.3` `RetiredTextureBytes()`）。 | **M5b 跨池副作用**：`TrimIdleTranslatedAsyncStaging`（`Rdna2DetileCs::uavRecycler_`）与 `TrimIdleCmdListStagingPools`（`UmaCopyStagingPool` 的 `GPU_UPLOAD` BAR slab，经 `RecordPooledGpuUploadFree` 入账 `Bind/Card`）不仅释放 `Upload/Pc`，还直接扣减 `Bind/Card`（`LiveInternalL1Bytes()`）。 |
| **P6** Staging 后 Internal-L1 扫池与尾回收 | `uma_budget_trim.cpp:560–601`、`queue_exec_present.cpp:1681` | `L6.1` `budget->LiveInternalL1Bytes()`（`PoolBytes(Bind, Card)`）决定 `tightInternalL1` 与 `trimActiveRootPool`；执行 **M6**（`SweepIdleUmaRootPoolsToBudget` + `TrimIdleInternalL1`）；随后 Present 尾部 `L6.2` `budget->TriggerReclaimIfNeeded(0ull)`（**`CaptureTelemetry` #9**）。 | 因 M5b 已改变 `Bind/Card`，`L6.1` 在 `M5a/M5b` 发生后必须保持独立重读，禁止复用 P4 的 `snap.liveInternalL1`。 |

## 2. 读时相共享设计（不混同裁剪前后、不以全局样本替代 Owner 预算）

### 2.1 时相不变量与 `BudgetPhaseReadView`

1. **帧起点单一 DXGI 采样对齐**：在 `queue_exec_present.cpp` 进入维护包络时先行调用 `budget->BeginFrame(curMaintFrame)`（`MaybeRunPresentSmoothVramMaintenance` 内保留幂等 `BeginFrame` 兼容独立测试直调）。同一推进帧内 P0 完成唯一常规 DXGI 驱动采样；P2/P3/P4/P6 的 `RefreshMemoryInfoImpl(false)` 全部命中无锁 `(prevFrame == curFrame && dt < 50 ms)` 快路，仅当 M0 实际释放 $\ge 4\text{ MiB}$ 时显式 `force=true` 重采。
2. **仅在无变更窗口内共享单一快照（闭合 `NEW-MEM-2` / `NEW-MEM-11`）**：
   - **P2 重检准入窗**：将当前 resolver 绑定的 `ScarlettVramBudget*` 显式传入 `StreamingRecheckResolverRegistry::RunForOwner` 与 `PlacedUmaTextureRecheckRegistry::RunForOwner`，共享同一次 owner `CardBudgetFigures` 判定 `allowBurstDrain`，消除 `L2.2` 对 `GetPrimaryInstance()` 的两次跨实例 `CaptureTelemetry()`。
   - **P3 裁剪前独立窗**：保留在 `M2b/M2c` 之后、`M3` 之前独立读取，但只读**当前 owner 预算账户与对应原生设备**的 `keptBytes` 与 `streamedHeapFreeBytes`，绝不与 P4 合并。
   - **P4 裁剪后评估窗**：用单次 `EvaluatePostKeptMaintenancePhase()` 捕获一份 `TelemetrySnapshot` + `CardBudgetFigures`，一次性派生 `figures`、`SmoothColdTrimPlan`、`liveStagingAtCheck = snap.liveStagingL0` 与 `liveInternalBeforeStaging = snap.liveInternalL1`，把 P4 的 `CaptureTelemetry()` 从 2 次降为 1 次、窄原子读从 2 次降为 0 次。
   - **同快照单次派生（`NEW-MEM-11`）**：在 `ComputeSmoothColdTrimPlan` 与 `ComputeDynamicBudgetThresholdsFromSnapshot` 内部构造栈上只读 `SnapshotDerivedFacts`（单次计算 `targetBytes`、`placeableLimitBytes`、`overTarget`、`localPressurePct`、`localHeadroomBytes`、`localUploadHeadroomBytes`、`nonLocalHeadroomBytes`、`l0UnderPressure`、`stagingTrimThreshold` 并按值下传），不跨 tick 缓存，保证 UMA、离散、未知预算、压线与 `barSlabBytes == 0` 输出逐位等价。
   - **P6 Staging 后独立重读**：仅当 `M5a` 与 `M5b` 均未执行时允许直接消费 P4 的 `liveInternalBeforeStaging`；一旦执行了退休排空或 Staging 裁剪，`L6.1` 必须独立重读 `LiveInternalL1Bytes()`。
3. **显式零覆盖（`PC_COMPAT_KEPT_MIPS_MB=0`）三态贯通**：
   - 以三态结构 `KeptCacheLimitOverride { bool set; UINT64 bytes; }` 替代将“未设置”与“显式设为 `0`”折叠为 `0ull` 的 `EffectiveKeptLimitOverrideBytes()`，使 `ComputeKeptCacheTrimDecision`、`ComputeSmoothColdTrimPlan` 与 `TriggerReclaimIfNeeded` 在 `PC_COMPAT_KEPT_MIPS_MB=0` 下一致给出 `keptCapBytes = 0`、`shouldTrimKept = (keptCacheBytes > 0)` 及 `plan.shouldDrainRetired = true`（现已由 `explicitZeroKeptDivergenceChecks` 计数埋点观测）。
4. **同设备跨 Owner 预算隔离**：
   - `PlacedUmaTextureHeapPool::TryCreatePlacedTexture` 接收调用方 resolver 的 `ScarlettVramBudget*`（无显式预算时才回退 `GetPrimaryInstance()`），`PlacedPoolHeap` 按 `(ID3D12Device*, PhysicalMemoryAccount*)` 归属父堆与 `warmSpares`，避免 Owner A 的纹理子分配落入记在 Owner B 账户下的父堆。
   - `LiveHeapFreeBytesFor(device, account)` 仅统计归属该 `(device, account)` 的父堆空闲容量（与 `account->PeekStreamedHeapFreeBytes()` 对齐；现已由 `freeScopeMismatch(globMB/ownMB)` 埋点实时量化偏差）。
   - 多 resolver 共享同一 `ScarlettVramBudget` 时，`account_->keptCacheBytes_` 改为按 owner 增量汇总（而非单 owner 覆盖写 `SetKeptCacheBytes(KeptBytesForOwner(this))`），而 `TrimKeptForOwner(this, ...)` 仍严格只裁剪当前 owner 的 Kept 列表。

## 3. 五维独立挂牌契约与去重前真预算测量门槛

为避免把逻辑绑定量、共享别名物理堆、BAR 上传池、碎片空闲区与驱动未归因开销混算，所有记账与遥测按以下五个正交维度分别挂牌：

| 挂牌维度 | 权威载体与现役/新增标识 | 计费边界与生命周期 |
| --- | --- | --- |
| **T1 逻辑占用量** (`LogicalOccupancy`) | `TextureContentStore` (`liveBindingCount`、`liveBytes`、`keptBytes`、`dedupBytesSaved`)、`PhysicalMemoryAccount::logicalSrvTextureBytes_`、`ScarlettVramBudget::liveLazyDeferredUmaBytes_`、`ScarlettResourceAddressRegistry` 逻辑投影宽度。 | 随标题/resolver 绑定及退休队列增减，可在底层 D3D12 COM 对象释放前下降；**严禁**计入 `TotalBytes(Card/Pc)` 或直接与 DXGI 用量相减。 |
| **T2 实际物理身份** (`PhysicalStorageId`) | `PhysicalAllocationLeaseTag`（GUID `0x2b7e41c9...`，新增单调 `physicalStorageId`、`PhysicalHeapBackingKind`、`TryGetLeaseTagInfo`）及 `ScarlettResource::AllocatePhysicalStorageId()`。子放置对象（`PlacedHeapLeaseObject`、`ScarlettAliasPoolHeap::PlacedResourceTag`、可写缓冲投影）只引用父 `physicalStorageId` + `(offset, size)`，**零独立物理计费**。 | 严格绑定原生 `ID3D12Heap` / committed `ID3D12Resource` 的 COM 生命周期（`Create*` 至最终 `Release`）。覆盖待补齐的两处未挂牌物理分配：`CreateMappedShaderTableBuffer`（`descriptor_shadow_pool.cpp:41–87` `GPU_UPLOAD`/`UPLOAD`）与 `CreateCpuUpload`（`scarlett_writable_buffer_initialization.cpp:231–251` 迁移暂存 `UPLOAD`）。 |
| **T3 驱动与宿主当前用量** (`DriverSegmentObservation`) | `IDXGIAdapter3::QueryVideoMemoryInfo` (`LOCAL` / `NON_LOCAL`)、`GlobalMemoryStatusEx`、`K32GetProcessMemoryInfo`；新增双向有符号差 `DriverVsInternalDelta`。 | 同时记录 `unattributedDriverCardBytes = sat_sub(dxgiLocalUsed, trackedCard)`（驱动开销/交换链/未挂牌/同设备外部持有）与 `demotedOrLagCardBytes = sat_sub(trackedCard, dxgiLocalUsed)`（WDDM 降级驻留或延迟提交），并把 `GPU_UPLOAD` BAR（`pooledBarUploadCardBytes` + `taggedBarUploadCardBytes`）从纯 GPU `nonBarBindCardBytes` 中拆出。 |
| **T4 空父堆容量与空闲区间** (`SubHeapCapacityAndFree`) | `PlacedUmaTextureHeapPool`（4K 16 MiB / 64K 64 MiB 父堆：`bumpOffset`、`freeSpans`、`maxContiguousFreeBytes`、`warmSpares`）、`streamedHeapTotal_/Taken_/Free`、`subHeapTotal_/Used_/Free`、稀疏 `restingPieces_`。 | 严格拆分为四态：① 活跃占用区间；② Kept/Retired/Resting 待门控区间；③ **非空父堆内碎片空闲区间**（仅可被 `<= maxContiguousFreeBytes` 的新放置复用，**不可**归还驱动）；④ **全空父堆容量**（`usedBytes == 0`，唯一可由 `TrimEmptySpares` 立即归还 WDDM/DXGI 的父堆容量）。 |
| **T5 去重前真预算实测门槛** (`TrueBudgetPreDedupGate`) | `[pc_compat][a06_budget_ledger]`、`[pc_compat][a06_maint_pass]`、`[pc_compat][alias_pool_telemetry]`、`[pc_compat][vram_budget_telemetry]`。 | **去重准入条件**：必须在真实 DXGI 预算（非无适配器回退）下同时测出：① 可写缓冲迁移新旧并存峰值与持续时间；② 全空备堆 + 非空父堆空闲碎片 + 退休宽限队列 + 各空闲 recycler 池驻留量；③ 实体峰值（`cumOwnMB`/`liveBindingCount`）对比 alias 共享物理堆（`liveHeapBytes`/`liveHostedCount`/`standaloneFallbackBytes`）；④ `drvDelta` 与 `overTargetMs`。仅当某类独立物理 ID 峰值在 `overTargetMs > 0` 期间显著超出空闲池与迁移重叠余量时，才准许对该类实施跨池去重或合并。 |

## 4. 量测指标口径（已接入零行为变更遥测）

- **账本调用与锁时间**：`[pc_compat][a06_budget_ledger]` 输出 `calls(cap, snap, read, ref, poll, skip)`、`lock(cnt, us, maxUs)`；`[pc_compat][a06_maint_pass]` 输出 `passes, wallUs, maxUs` 与按时相拆分的 `phaseReads(p1..p6)`。查询快照接口自身使用非扰动读（`countInstrumentation=false`、`Peek*`），不污染被测计数。
- **实体峰值 vs Alias 共享占用**：`peaks(ent=live/peak, cardMB, pcMB, srvLogMB, keptMB, strmHeapMB, strmFreeMB)` 对照 `[pc_compat][uma_material_telemetry]` 的 `texStore(live=hosted/bindings shr=... saveMB=...)` 与 `[pc_compat][alias_pool_telemetry]` 的 `last(ownMB, heapMB)`、`cum(ownMB, heapMB)`、`fb=cnt/MB`。
- **驱动与内部量差（含 BAR 拆分）**：`drvDelta(cardUnattrMB/pk, cardLagMB/pk, pcUnattrMB, pcLagMB)` 与 `bar(poolMB, tagMB/pk, nonBarBindMB)`。
- **压线时长**：`press(overTargetMs, overBudgetMs, looksOver/looks, reclaim, zeroKeptOvr=active/divergeChecks)`。
- **Trim 频率与释放量**：`pollTrim=cnt/MB`、`keptTrim=cnt/MB`、`retDrain=cnt/MB`、`stgTrim=cnt/MB`、`intL1Trim=cnt/MB` 及跨 owner 空闲池口径偏差 `freeScopeMismatch=cnt(globMB, ownMB)`。

## 5. 验收边界矩阵与剩余风险

| 验收维度 | 必测条件与通过判据 |
| --- | --- |
| **UMA / 离散 / BAR** | ① UMA（`isUma=true`，`nonLocal=0`，`EstimatedLocalNonSrv` 合并 `Card+Pc`）下 P4 单快照与现行推导逐项相等；② 离散无 ReBAR（`UPLOAD` L0）与离散开启 ReBAR（`D3D12_HEAP_TYPE_GPU_UPLOAD`）分别核对 `bar(poolMB, tagMB, nonBarBindMB)`、L0 压力触发的 BAR 分流上限，以及 M5b 释放 `UmaCopyStagingPool` BAR slab 后 P6 `LiveInternalL1Bytes()` 重读的准确性。 |
| **显式零 Override** | `PC_COMPAT_KEPT_MIPS_MB=0` 与 `TrimKeptTexturesToBudget(0)` / `TrimTextureCacheToTotalBudget(0)`：仅卸载死 VA 与 `activeBindings == 0` 的 Kept 纹理，零驱逐在用绑定（`RunZeroBudgetLiveTextureRetentionOracle` 保持通过）；三态修复接入后 `ComputeKeptCacheTrimDecision`、`ComputeSmoothColdTrimPlan` 与 `TriggerReclaimIfNeeded` 均不再回退至 `128..512 MiB` 默认 Kept 上限。 |
| **同设备跨 Owner** | 同一原生 `ID3D12Device*` 挂载两个 `ScarlettSrvBackingResolver`：① 共享同一 `ScarlettVramBudget` 时，任一 owner 裁剪或释放不覆盖另一 owner 的 `keptCacheBytes_` 且不误删对方纹理内容键；② 绑定独立 `ScarlettVramBudget` 时，`freeScopeMismatch == 0`，父堆创建、空闲区间统计与 `TrimEmptySpares` 严格隔离在各自 `PhysicalMemoryAccount` 内，先销毁一个 wrapper 不破坏存活 wrapper 的已放置资源与 HWRT/纹理驻留（关联 `C09` / `P08`）。 |
| **高压下继续持有 vs 回收** | `usedBytes > TargetBytes()`（`overTargetMs > 0`）持续压线下：`Class::Required`、`Class::TitleDemand`、`Class::Placeable` 在用资源及未满 `minSafeDropAgeFrames` / 仍在录制与 fence 保活期内的退休资源（关联 `R116`、`C10`、`R151`）**零提前释放**；`Class::Cache`（未引用 Kept 缓存、全空备堆）与空闲 staging/root/shadow 池按预期下降，且无进展时命中 `lastReclaimNoProgress_` 10× 冷却退避（不发生每帧空转抖动）。 |

### 剩余风险

1. **未挂牌瞬态/常驻缓冲残余（`H04b`）**：`descriptor_shadow_pool.cpp:41–87` 的常驻映射表缓冲（`t250`/`t251`）与 `scarlett_writable_buffer_initialization.cpp:231–251` 的迁移 CPU 上传缓冲尚未挂接 `PhysicalAllocationLeaseTag`，在高压下会体现为 `cardUnattrMB`（ReBAR）或 `pcUnattrMB`（L0）。
2. **迁移双倍物理峰值窗口**：`PrepareWritableBufferReplacement` 在生产者 fence 完成与 copy 切流前同时持有旧 `sources` 与新 `candidate` 原生资源；去重前须先在实机 `overTargetMs > 0` 场景确认该重叠窗口是否与纹理/HWRT 峰值同相叠加。
3. **非空父堆碎片不可直退驱动**：`PlacedUmaTextureHeapPool` 64 MiB 父堆只要仍有 1 个存活 64 KiB 放置纹理即无法整堆释放，`streamedHeapFreeBytes` 只能抵扣后续同池纹理分配，不能直接降低非纹理 `Required`/`TitleDemand` 造成的 `dxgiLocalUsage`。
4. **门禁与实机回执待补**：本轮遵守不构建、不运行 GPU 测试的约束；合入前须由主代理在半核限制下完成 `d3d12_xs` 构建、Strict 门禁、SDK ABI 校验及真实 DXGI 适配器压线回执采集。
