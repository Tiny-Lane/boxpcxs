# BoxPCXS D3D12 架构优化报告

> **基线：** `main@add5751`（2026-12-11，纳入 `7c764ba..add5751` 收敛提交及最新 578 秒无时限 Release 实机性能回执 `play_performance_20261211_015652_130`）。维护现役 D3D12 架构的性能瓶颈、热路径冗余收敛及可验证设计；[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) 单独维护渲染/流式正确性，[宽派发](WIDE_DISPATCH_PLAN_20261209.md) 单独维护跨仓 ABI，[系统架构审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md) 单独维护非 D3D12 跨仓边界，四份文档零重复登记。已完成事项均已移除，历史实施记录见 Git。外部参考对照严格限于 GDKX/D3D12 行为契约与独立架构设计。

## 1. 核心不变量与保护边界

- 保持描述符内容代次、PFN/映射代次、录制租约与提交后的 fence 可见性；不得通过删除真实生产者依赖、提前释放租约或跳过脏页检查换取表面帧率。
- 维持现有 Queue / Descriptor / UMA 分层职责：优先让下游直接消费上游已验证的计划、已解包原生对象与逐视图身份，避免跨层叠加重复全局表或二次扫描。
- 同版本真实 GPU/XMem/SDK Strict、实际 Present、同场景像素和 GPU readback 为准入条件；不同工作量或不同诊断开关的运行严禁混合计算加速比。

## 2. 基准测量与准入规范

1. **同条件留基线**：固定源码提交、DLL/XMem 身份、适配器/驱动、Shader Pack、`.psolib` 冷热、分辨率、FSR、场景路线与实际 Draw/Dispatch/Indirect 工作量；先做 A/A 确认波动，再做单变量 A/B。
2. **归因与验收分离**：子阶段耗时归因运行显式开启 `PC_COMPAT_D3D12_PHASE_PROFILE=1`（`phase_profile_enabled=0` 时子阶段 `0.00ms` 代表未采集，绝不可当作零成本依据）；最终性能验收统一使用无调试器、`PC_COMPAT_TRACE=0`、`PC_COMPAT_D3D12_PHASE_PROFILE=0` 的 Release 运行（至少三次同条件 A/B）。
3. **分位数与 GPU 供给双口径**：同时报告菜单与真实 3D 的 `dt_median` / `P95` / `P99`、最慢帧、`gpu_active_avg_ms`、`gpu_busy_pct`、Working Set、Private Commit 与显存驻留峰值。

## 3. 现役性能基线与剩余优化项

### 3.1 实测性能证据矩阵

| 证据目录与版本 | 实际结果 | 使用边界 |
| --- | --- | --- |
| `vicebox/runner/build/play_performance_20261211_015652_130`（`boxpcxs@7c764ba`，577.78s 无时限实机交互，`noDebugger=1, trace=0, phase_profile=0`，`rec_fail=0, close_fail=0, gfxSkip=0`） | 6,834 次 Present，369 个真实 3D 帧：3D `P50/P95/P99 = 1031.18 / 1690.61 / 2734.90 ms`（均值 `1064.32 ms`，`~0.9–1.0 FPS`）；366 个 GPU 时间戳样本中 `gpu_frame_avg = 1062.75 ms`，**`gpu_active_avg = 241.32 ms`、`gpu_busy_pct = 22.7%`**（77.3% 时间 GPU 等待 CPU 供给，`pres_wait_blocked=0`）；局内暂停菜单（`257.5..262.4s`）**`9.51 FPS (105.1 ms)`**，前端/加载纯菜单窗口 **`4.9–12.4 FPS`**；`fences(... maxLag=0)`，`held=391, heldRej=1,939, frame_markers=41,979`；`a06_maint_pass` 累计 **`31.90s`（单次峰值 `398.9ms`）**；Working Set 峰值 `17.14 GB`，`cardTrackedMB = 7233.9 MB`；PSO `load=3943, cold=3(84.2ms)` | `7c764ba` 之后的最新长时交互 Release 基线，完整覆盖前端菜单、3D 游玩、局内暂停菜单与退回菜单冲刷（`479..513s` 爆发 `38,014` 次纹理失效）。因 `phase_profile_enabled=0`，微秒级子阶段归因结合下述 `_003` 插桩回执。 |
| `vicebox/runner/build/verify_verify_budgetdel_20261210_002`（596.85s，`noDebugger=1, trace=0, phase_profile=0`） | 5,763 次 Present，679 个 3D 帧，`P50/P95/P99 = 702.61 / 1183.10 / 1592.29 ms`；GPU `active_avg = 262.82 ms`、`busy = 35.6%`；完整采回流式段 `planAttr` | 预算子系统删除后的固定自动脚本路线 Release 基线。 |
| `vicebox/runner/build/verify_architecture_20261210_221520_408`（`verify_final_once` 600s 纯 UI 菜单，`boxpcxs@a806ddb`） | 纯 UI 菜单 31,425 次 Present（`maxLag=0`）：每帧固定分配 12 个描述符表（共 `387,310` 次），`activeShareHits=0` | 隔离纯 2D 静止菜单 `maxLag=0` 描述符租约退役重分配现象。 |
| `vicebox/runner/build/verify_phaseprof_20261210_003`（416.76s，`phase_profile_enabled=1`） | 4,141 次 Present，303 个 3D 帧，`P50/P95/P99 = 1077.68 / 1641.24 / 2162.90 ms`；暂停菜单 `10.27–15.30 FPS`（`Held Queue = 31.6–38.6 ms/Present`、`Bindless UMA = 13.4–14.6 ms/Present`）；全程 `presentWaits held = 919 / 80.85s`、`compute = 97.78s`（`udResolve=27.90s, bindlessUma=11.00s, matDirty=7.51s, tblUma=7.08s, uavShadow=6.26s, uavRb=4.78s`）、`postShd = 17.24s / 418,210`、`umaPrologue = 29.61s`、`mirrorSync = 21.80s` | 子阶段 CPU 自用时间与队列挂起耗时归因主证据。 |

### 3.2 A02/R128：摘要计划命中率与结构/脏写代次分离约束

- **最新实测缺口**：`play_performance_20261211_015652_130` 中 `uma_buffer_refresh` 记录 `calls = 21,207,469`、`tbl(scans=254,693, bufSrvs=1,793,790)`、`sum(fb=254,693[unres=253,809])`、**`sumPlan(hit=29,549 vs miss=1,399,988)`（97.9% 未命中）**、`tokI(hit=1,261,127 vs miss=1,669,586)`。
- **重开与收敛边界**：
  1. 针对 `unres=253,809` 导致的逐槽回退，优先核查未决槽来源（pending raw / 动态槽 / 超出前缀窗口）并在已物化稳定阶段复用 `TableResourceAccessSummary`；
  2. `core/binding/binding_root_tables.cpp`、`core/d3d12_xs_cmdlist_translated_gfx.cpp`、`core/cmdlist/cmdlist_side_state.cpp` 与 `descriptors/descriptor_tables.cpp` 共同消费 `BufferMutationEpoch`。仅在同工作量实测证明将“稳定结构绑定代次”与“动态数据脏写/GPU 所有权代次”分离有显著 CPU 净收益时，按六项不变量实施：固化 registry token/窗口/PFN 身份、结构代次仅在登记/注销/重绑/remap 推进、绝不跳过 dirty/GPU ownership 检查、显式覆盖 `UnregisteredAtCapture` 空计划转已登记负依赖、未知/lazy 保守回退全局代次、不新增另一套全局强引用资源表，并通过交叉区间/remap/多队列 replay 的真实 GPU byte oracle。

### 3.3 UMA TLS 列表绑定缓存、提交期延迟登记快跳与多余 COM QI 收敛

`play_performance_20261211_015652_130` 实测 `listCache(invalid=0/132,279, miss=2,373,625, ins=2,373,329, evict=28,255)`、`defReg(recFail=0, mism=61,706)`，以下三项均为零风险纯 CPU 热路径收敛：
1. **[P1] `CmdListBindingCache` 与 `DeferredWriteDedupTls` 同列表 `Reset` 原地推进**：
   - **源码证据**：`d3d12_xs/core/uma/uma_buffer_refresh_internal.h:883–902`（`CmdListBindingCache::AcquireListSlot`）、`d3d12_xs/core/uma/uma_buffer_refresh_state.cpp:2775–2790`（`DeferredWriteDedupTls::Acquire`）。
   - **问题与设计**：同一 `ScarlettCommandList` 在 `Reset`（`recordingGeneration` 递增）后按 `nextVictim++ & 3` 轮转新槽并驱逐同线程其余活跃列表槽（`evict=28,255`）。改为优先匹配同 `(device, listKey, listIdentity)` 既有槽位原地重置并推进 `bucketGen`。
2. **[P1] 提交期 `ListDeferredRefRegistry::CollectBatchForLists` 空代次无锁快跳（`defReg mism=61,706`）**：
   - **源码证据**：`d3d12_xs/core/uma/uma_buffer_refresh_state.cpp:640–696`、`d3d12_xs/core/queue_state/queue_exec_present.cpp:3569–3595`。
   - **问题与设计**：曾在旧代次记录过延迟项的列表在 `Reset` 进入新代次后若未产生任何延迟 UMA 引用或延迟 GPU 写，提交时仍加分片锁查到旧代次桶并计入 `mism`。在 `ScarlettCommandList` 新增 `std::atomic<UINT64> deferredUmaRecordedGeneration{0}`（**仅在 `ScarlettCommandList::Reset` 清零**，以保证同一闭合列表多次 `ExecuteCommandLists` 重放仍命中原代次；所有延迟 Buffer 引用及全部 14 处 `RecordListDeferredGpu*Write*` / `ScopedDeferredGpuWriteList` 写入成功时均须置为当前 `recordingGeneration`，且严禁在 `uma_buffer_refresh_state.cpp` 内对测试合成 `const void* listKey` 做强转），`syncDeferredUma` 提交收集前按原子读不等即 O(1) 跳过。
3. **[P1] 消除 `RefreshUmaBufferRange` 数百万次冗余 `UnwrapScarlettNativeResource` COM `QueryInterface`**：
   - **源码证据**：`d3d12_xs/core/uma/uma_buffer_refresh.cpp:4669, 4814–4832`。
   - **问题与设计**：内部绑定与表扫描路径传入的均为 `ScarlettResourceAddressRegistry` 或镜像记录中已解包的原生 `ID3D12Resource*`，但每次 `listCache` 未命中仍调用 `UnwrapScarlettNativeResource`（2 次 `QueryInterface`）。新增已解包直通入口 `RefreshUnwrappedUmaBufferRange`（Debug 下断言非包装代理），保留 `RefreshUmaBufferRange` 供外部/测试调用。

### 3.4 UI 描述符租约保活、Compute 纯缓冲表摘要快跳与根视图模板缓存

1. **[P0] UI 菜单（`maxLag=0`）`DynamicTablePool` 单帧退役租约保活复用**：
   - **源码证据**：`d3d12_xs/descriptors/descriptor_tables.cpp:4233–4446`、`d3d12_xs/scarlett_descriptor_bridge.h:878`、`d3d12_xs/descriptors/descriptor_slot_pool.inl:473–529`。
   - **问题与设计**：`maxLag=0` 时（`play_performance` 前 70s UI 期 `allocs=42,431` 且 `activeShareHits=0`；`verify_final_once` 31,425 帧 `activeShareHits=0`）上一帧 `DynamicTableLease` 在下一帧录制前已退役析构（`UnlinkActiveLease`），导致 `DescriptorBindingPlanCache::PlanEntry` 每帧重走堆分配与 `CopyDescriptorsSimple`（`play_performance` 全程 `bplan hit=28,619 vs miss=1,584,598`）。在 `DynamicTablePool` 提供有界单帧保活隔离区（不构成循环引用，压力排空可立即回收），复用时必须校验 `inlineCbvDigest`/CBV GPU VA 完全一致或已证明 fence 独占完成，严禁覆写仍在途的可见描述符。
2. **[P1] Compute 纯 Buffer/CBV 表纹理摘要误拒绝（消除残留 `sumSrcRej`）**：
   - **源码证据**：`d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp:633–650`（`TryRecordTranslatedComputeOptimized::maybeRefreshTableUma`）、`d3d12_xs/descriptors/descriptor_tables.cpp:1032–1076`。
   - **问题与设计**：`add5751` 已在 Graphics `SyncTranslatedTableUmaTextures` 对 `!accessSummary->hasTextureSrvOrUav` 直接采用 `IsAccessSummaryMirrorCurrent` 短路并补齐了 `DeferredUmaTex` 重验，但 **Compute 路径 `maybeRefreshTableUma`（`:638–642`）对无纹理表仍调用 `TextureMutationEpoch()` + `IsAccessSummaryTextureSourceCurrent`**（且后者忽略 `lease->verifiedDirectMirrorEpoch_`），导致任意纹理登记或无关描述符写入使不朽计划缓存上的纯 Buffer Compute 表永久失配。将 Compute 无纹理表同步切换至校验 `verifiedDirectMirrorEpoch_` + `IsAccessSummaryMirrorCurrent` 的无纹理快路径。
3. **[P1] `BoundedRootViewListCache` 跨租约 CPU Staging 模板持久化（`rootSrvCache` 未命中率 88.3%：`127,178 hit / 959,120 miss`）**：
   - **源码证据**：`d3d12_xs/core/translated_gfx/translated_gfx_caches.cpp:210–345`、`d3d12_xs/descriptors/descriptor_raw_views.cpp:75–252`。
   - **问题与设计**：`BoundedRootViewListCache` 仅绑定单个 `(list, recordingGeneration)`，列表 `Reset` 或双列表交替录制即清空，且租约退役后需在 `Bridge::mutex_` 下重调原生 `CreateShaderResourceView`/`CreateUnorderedAccessView`。在 `ScarlettDescriptorBridge` 增设随原生资源销毁侧车自动失效的有界根视图 CPU staging 模板缓存（覆盖主堆与 `RawTwin` 双描述符），新租约仅做 `CopyDescriptorsSimple`。
4. **[P2] R140 `OverflowDescriptorCache` 紧凑化与 `UnalignedRawBufferShadowPool` `48 MiB` 硬上限解除**：
   - **源码证据**：`d3d12_xs/scarlett_descriptor_bridge.h:4381–4406, 4708–4865, 5681–5741`。
   - **问题与设计**：`UnalignedRawBufferShadowPool` 仍硬编码遗留的 `kMaxTotalBytes = 48 MiB` 上限（`:4708`），在 7.2 GB 实机负载下活跃 `ComPtr` shadow 一旦超 48 MiB，每次请求都会排他锁住全部 16 个分片尝试驱逐失败、回退无缓存 WDDM `CreateCommittedResource` 并在 `:4858` 拒绝入池缓存（`_003` 中 `postShd = 17.24s / 418,210`、`uavShadow = 6.26s`）；需移除 48 MiB 硬上限悬崖，改为按帧退役水位池化复用并接入统一 `uma_budget_trim.cpp` 空闲回收。`OverflowDescriptorCache`（16.5 MiB）待热路径稳定后评估紧凑化。

### 3.5 A06：`Present` 同步显存维护分片节流与多账户物理记账残余

- **最新实测问题（前端菜单/切场 `5–12 FPS` 与百毫秒卡顿直接来源）**：`7c764ba` 已合入静止菜单门控、Root 冷热裁剪与零页指数退避（`play_performance_20261211_015652_130` 中 `streaming_recheck_telemetry` 锁持有仅 `83.4ms + 11.3ms / 578s`，已非瓶颈），但 **`a06_maint_pass` 在 `Present` 同步路径仍耗时 `31.90s`（`2,443` 次，单次最高阻塞 `maxUs = 398.9ms`）**，在 `479.1..512.8s` 退回菜单及进场流式期集中触发 `443` 次 `keptTrim`（驱逐 `878.8 MB`）与 `50,668` 次纹理失效，且 `srvTexMB` 在 `2,496 MB` 附近出现反复驱逐重传抖动。
- **可执行设计与物理记账残余（H04/P08/H04b）**：
  1. 为 `MaybeRunPresentSmoothVramMaintenance`（`d3d12_xs/core/uma/uma_budget_trim.cpp`）增加单次 `Present` 游标分片与硬时间预算（例如常规帧单次上限 `1.5–2.0 ms`，超出部分留待后续帧渐进扫描回收，仅显存分配失败紧急路径全量排空），消除单次 `398.9 ms` 的 `Present` 同步尖峰；核查 `479..513s` 退回菜单时 `38,014` 次批量失效与 `keptTrim` 的锁竞争及重传抖动。
  2. 父堆打标与扩容/重检仍按 primary account 单例解析（`srv_backing_uma_texture_pools.cpp:945–946, 1695`）、Kept 汇总仍按单 resolver 覆写账户（`srv_backing_uma_texture.cpp:203–209`），补同设备双 resolver 对照后收敛为 `(native device, physical account)` 归属；核对 `descriptor_shadow_pool.cpp:41–87::CreateMappedShaderTableBuffer`、`scarlett_writable_buffer_initialization.cpp:231–251::CreateCpuUpload` 与 HDR10 叠加层（`scarlett_present_impl.cpp:1717–1740`）挂牌归属。

### 3.6 R136：Root VA 强引用生命周期

- `binding_root_tables.cpp:235–379`（`BindingDecisionCache`）与 `d3d12_xs_cmdlist_translated_gfx.cpp:378–485, 4323–4333`（`GraphicsRootVaStableCache`，每线程最多 64 条强引用，设备释放推进代次见 `d3d12_xs_device.cpp:248`）语义不同不强行合并；补长期空闲线程与设备析构下的强引用及时释放验证。

### 3.7 PSO 库分片降级、HWRT DEFAULT 子分配与 UAV Cross-Alias / 保活热点

1. **`.psolib > 256 MiB` 低可用物理内存单分片降级与后备解析器**：
   - **源码证据**：`d3d12_xs/translated/translated_pipeline_library.cpp:238–243`、`d3d12_xs/compute/dxbc_bitcode_parser.cpp`。
   - **问题与设计**：当单个 `.psolib` 超过 `256 MiB` 且系统当时 `ullAvailPhys < 16 GiB`（在游戏进程自身占用 `13–17+ GB` Working Set 的 32 GB 机器上极易触发）时，现行逻辑将并行 `ID3D12PipelineLibrary` 分片数直接降为 `shards = 1`，导致所有 PSO worker 串行争抢单把库锁；应改为按独立小分片文件（每分片封顶如 `64–128 MiB`，按需映射/卸载）维持多线程并发加载，而非退化为单锁大库。
2. **HWRT DEFAULT UAV 构建 Scratch / 几何净化批次子分配**：
   - **源码证据**：`d3d12_xs/hwrt/scarlett_hwrt.cpp`（原地 BLAS Refit 预构建尺寸缓存已在 `7c764ba` 完成）。
   - **问题与设计**：`play_performance_20261211_015652_130` 中 `blasBuilds=2,902, blasRefits=15,055, blasGeoms=85,971`。几何净化与构建 scratch 仍逐 build 获取 DEFAULT UAV 租约；按实际 GPU VA 依赖对同一批次互不重叠的构建合并子分配 arena 与净化阶段，以批量构建、链式构建及紧缩回读逐字节验收。
3. **[P1] UAV Cross-Alias 多绑定自重叠 `AddRef` 前置剪枝与 `leaseScan` / 保活集复用**：
   - **源码证据**：`d3d12_xs/core/device/scarlett_resource_registry.cpp:2505–2528`、`d3d12_xs/core/cmdlist/cmdlist_side_state.cpp:5453–5514`、`d3d12_xs/core/queue_state/queue_exec_present.cpp:2260–2474, 2702`、`d3d12_xs/core/queue_state/scarlett_command_submission.cpp:578–581`。
   - **实测与设计**：`play_performance` 中 `uav_rb_prof` 记录 `aliasRej(t=316 se=241,861 w=1,306,183)`——多绑定资源在 `CollectOverlappingBufferAliasesLocked` 内先对同存储自重叠条目调 `TryFillResolved` 做 `ComPtr` 原子 `AddRef/Release`，随后才在 `ResolveBufferAliasTargets` 丢弃 `241,861` 次（`se`）。传入无锁 `BufferSelfOverlapFilter`（含跨 64 KiB 桶去重栈缓冲以保持 `se` 计数精确，且保留同资源不同偏移投影子区间的合法自拷贝）在 `TryFillResolved` 前直接剪枝，并将局部 `aliases` 向量迁入 `BufferAliasScratch`、将 `queue_exec_present.cpp:2702` 每列表局部 `std::vector<LeaseScanEntry> leaseScan` 并入 `tlExecScratch` 复用。若在 `Close()` 封存只读 `SealedRecordingKeepAlive`，必须同步覆盖 `AdmitWritableBufferUses` 与消费者 fence 检查，严禁混入单次提交作用域的 `transientLeases`。

### 3.8 队列同步架构与菜单 ~10 FPS / 3D ~1 FPS（GPU 利用率 22.7%）主关键路径

`play_performance_20261211_015652_130` 与 `verify_phaseprof_20261210_003` 共同指明了当前限制菜单与 3D 帧率的**三大头号 CPU/同步瓶颈**（3D 帧耗时 `1,064 ms` 而 GPU 实际仅执行 `241 ms / 22.7%`；局内暂停菜单 `0` 3D 帧仍卡在 `9.51 FPS / 105.1 ms`）：

#### 3.8.1 [P0 头号瓶颈] `HeldQueueHub` CPU 侧扣留代替原生 GPU `ID3D12CommandQueue::Wait`（锁死 `maxLag=0`）
- **源码证据与行为契约差距**：
  1. **跨队列 Title Fence 等待被降级为 CPU 挂起**：在 `d3d12_xs/core/queue_state/queue_exec_present.cpp:1400–1461`（`CheckTitleFenceWait`）中，生产者队列在 `SignalImmediate` 时**已经向其原生 `ID3D12CommandQueue` 下发了 `Signal(nativeFence, V)`**；但当消费者队列调用 `Wait(titleFence, V)` 且此时 CPU 读到 `nativeFence->GetCompletedValue() < V`（GPU 仍在执行生产者批次）时，现行代码不是向消费者原生队列直接下发原生 GPU `ID3D12CommandQueue::Wait(nativeFence, V)`，而是返回 `S_FALSE` **把消费者队列后续所有提交与 `Present` 扣留在 CPU `HeldQueueHub` 中**！
  2. **`WriteFrameMarkerX` / `WriteValueBottomOfPipe` 用 CPU 退役 `publication` Fence 覆盖原生 GPU 生产者 Fence**：`play_performance` 全程执行 `frame_markers = 41,979` 次。在 `d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp:1228, 2488` 与 `d3d12_xs/core/queue_state/queue_async_sync.cpp:475–479, 572–583` 中，所有 UMA 标记写入一律置 `needsDeferredPublish = true`，`GpuValueSyncHub::RecordBatchWrites` 用后台 CPU retire 线程回写完成后才触发的 `publication` Fence 覆盖了已提交的原生 GPU `(producerFence, producerFenceValue)`，且 `CheckValueWait`（`:572–579`）在 `publicationStatus != nullptr` 时无条件返回 `Hold`。这迫使每次跨队列/帧尾标记同步都必须经历“GPU 跑完 -> OS 事件唤醒后台 CPU 线程 -> CPU 回写发布 -> 唤醒 `HeldQueueHub` 排空”的完整 CPU-GPU 乒乓往返，直接将 `fences(... maxLag=0)` 锁死为 `0`。
  3. **全局 `HasAnyHeld()` 过度阻塞与分段缺失**：`PresentX`（`queue_exec_present.cpp:1552`）检查全局 `HasAnyHeld()` 而非当前队列自身的 `heldOpCount` 且被动等待 `WaitForRetained`，同时录制期对受监视同步地址的 `WriteFrameMarkerX` 尚未做段切分（`prefixSplits=0`）。
- **可执行设计与防死锁硬约束（`CrossQueueWriteSerializer` / `QueueWritebackTimeline` 协同契约）**：
  - **核心防死锁红线（见 `queue_async_sync.h:94–96, 363–405` 与 `queue_async_sync.cpp:2454–2560`）**：全局 `CrossQueueWriteSerializer` 在每次原生 `ExecuteCommandLists` 提交时建立跨队列写序时间线。**严禁**对“生产者尚未向原生 `ID3D12CommandQueue` 提交 `Signal`（如 wait-before-signal 未来生产者，或生产者队列自身正被 `HeldQueueHub` 挂起）”的等待下发原生 `Queue::Wait`，否则消费者后续提交推进 `CrossQueueWriteSerializer` 写序栅栏后会反向阻塞生产者提交，形成跨队列循环死锁！
  - **安全充要条件与实现**：
    1. 在 `d3d12_xs/scarlett_fence.h`（`ScarlettFence`）原子追踪**已实际提交至原生 D3D12 队列或 CPU `Signal` 的最新值**（初始化为创建初值，在 `SignalImmediate` 原生 `queue->Signal` 成功后与 `ScarlettFence::Signal` 成功后更新，若检测到标题非单调回退 `Signal` 则同步回写当前上界）：当消费者队列执行 `Wait(fence, V)` 且当前消费者队列未被挂起时，只要 `V` **已被原生 `Signal` 提交**（因此该原生 `Signal` 必定排在消费者未来任何 `CrossQueueWriteSerializer` 步之前，无循环依赖！），立即调用消费者原生队列 `Wait(nativeFence, V)` 并返回 `S_OK`；仅当 `V` 尚未被原生 `Signal` 时才返回 `S_FALSE` 进入 `HeldQueueHub`（且一旦挂起的生产者排空发出原生 `Signal(V)`，即可立即以原生 `Queue::Wait` 释放消费者队列，无需空等生产者 GPU 执行完毕）。
    2. 将 `GpuValueSyncHub`（`queue_async_sync.h:106–111`、`queue_async_sync.cpp:474–482, 558–638`）条目拆分为**已提交原生 GPU 生产者进度 `(producerGpuFence, producerGpuFenceValue)`** 与 **CPU 可见写回进度 `(publicationFence, publicationValue, publicationStatus)`**：因为 `RecordBatchWrites` 仅在生产者批次已完成原生队列提交并打上 `producerGpuFence` 后调用，当消费者队列执行 `CheckValueWait` 且待完成槽值已满足 `ValueWaitSatisfiedByValue` 时，直接通过 `outFenceWaits` 向消费者原生队列注入 `Wait(producerGpuFence, producerGpuFenceValue)` 放行 GPU 流水线（严禁在 `publicationStatus != nullptr` 时一刀切返回 `S_FALSE`），同时将该批次的 `publication` 依赖挂载至消费者队列的 `QueueWritebackTimeline` 仅门控消费者后续对 CPU 可见的 `Signal`（`CheckSignalPublication`）与读回发布。
    3. `PresentX`（`queue_exec_present.cpp:1552`）仅检查当前呈现队列自身是否存在挂起项（而非全局 `HasAnyHeld()`）并主动推进就绪队列排空。
  - **验收条件**：`test_queue_sync` 及 C01/C06/WAIT-01 全门禁通过（完整保留 wait-before-signal 未来生产者防死锁、非单调 Fence rewind、不可读地址 `ERROR_NOACCESS` 与 CPU `CompletionAddress`/读回可见性语义）；实机暂停菜单 `held` 等待趋近 `0`、菜单帧率突破 10 FPS 瓶颈，3D 场景 `maxLag >= 1` 且 `gpu_busy_pct` 显著提升。

#### 3.8.2 [P0 热路径瓶颈] 每 `Present` 帧全量 64 分片 Bindless 堆遍历与单次 Dispatch 双重表扫描
- **源码证据与实测数据**：
  - `play_performance` 记录 `bindless(scans=9,584, bufSrvs=1,405,314)`、`cpu_mirror_telemetry: bSweep(frm=386, inc=9,198)`（3D 阶段每帧 `27.6–30.7` 次 Bindless 扫描，暂停菜单每帧 `2.66` 次，`verify_phaseprof_003` 中菜单仅 `bindlessUma` 一项即占 **`13.4–14.6 ms/Present`**）。
  - 在 `d3d12_xs/descriptors/descriptor_mirror_stores.cpp:3619–3653`（`CollectDirectBufferSrvViewsForFrame`）中，每当进入新 `Present` 帧（`prevFrame != frameKey`）即强制 `runFullSweep = true`，加锁遍历 100 万槽描述符堆的全部 **64 个 `viewStripes_` + `uavShadowSlots_` + `rawTwinShadowSlots_`**，在 16K 哈希表中重新去重并反查资源注册表，即便该帧没有任何 Bindless 缓冲区描述符发生改写！
  - 此外，`d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp:1247–1435` 在单次 Compute Dispatch 的 UserData 解析与 UMA 刷新阶段对同一绑定表重复扫描两次。
- **可执行设计与验收**：
  - 在每个描述符堆维护**增量式活跃 Bindless UMA 缓冲区集合**（仅在槽位写入/清除 Buffer SRV/UAV、资源退役或 XMem VA 重映射时增删合并区间并推进堆级变更代次）：若自上一帧以来该集合代次与对应 XMem 写观察代次未变，新 `Present` 帧直接 O(1) 复用已合并区间快照，彻底消除每帧 64 分片全堆空扫；
  - 合并单次 Dispatch 内 UserData 解析与表级 UMA 刷新的表槽扫描结果；
  - **验收条件**：`mirror_and_bindless_views` 与 P02 一致性门禁通过，静止暂停菜单 `bindlessUma` 自用耗时下降 `80%+`。

#### 3.8.3 热路径过滤、范围证明与重复门控收敛
1. **[P0] 按纹理形状猜测离屏烘焙同步**：`d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp:779–904, 1883–1890, 2434–2439, 4037–4053`（`IsOffscreenTextureBakeDraw` / `FindDepthlessOffscreenBakeRtv`）与 `descriptors/descriptor_pending_commit.cpp:1107–1192, 1269–1359` 依赖 RT 尺寸/格式白名单、16:9/方形比例及表长 `<=64` 启发式决定是否同步刷出延迟纹理；需将必需同步收敛至真实有效读取槽、描述符内容代次与 backing readiness，启发式与时间预算仅控制后台预取。
2. **[P0/P1] UMA 表扫描前缀硬上限逆向缩水**：`d3d12_xs/core/uma/uma_buffer_refresh.h:292–299`（`UmaTableScanLimit`）对 `<=512` 扫全表、`513–1024` 限 `512`、`>1024` 反而缩至 `256`（由 `core/uma/uma_buffer_refresh_tables.cpp:284, 711–765` 消费），导致表尾扩容至 1025 槽时原 `256–511` 槽从该刷新窗口消失；需核对直接堆/提交 Prologue 覆盖并改为按 shader 实际访问集或完整有效前缀覆盖。
3. **[P1/P2] GDKX 枚举/掩码与根常量边界**：`scarlett_compute_binding.h` 已在 `994f3d5` 升级为 64 位 `writtenMask` 逐字跟踪；保留 128 槽 title stage 对 64 槽 `stagedConstantsDirty_` 的下标守卫（`compute_recording.cpp:484–493`），并继续按本仓 GDKX 头核对 `D3D12XBOX_WAIT_FLAGS`（`cmdlist_barriers_queries.cpp:1271`、`queue_async_sync.cpp:534`）、`D3D12XBOX_EXECUTE_FLAGS`（`queue_async_sync.cpp:1512`、`queue_exec_present.cpp:2218, 4785`，两套枚举域严禁混并）及 `D3D12_BARRIER_LAYOUT` 双重转换（`cmdlist_barriers_queries.cpp:3330–3339`）。

### 3.9 执行顺序与停线条件

| 优先级 | 开发方向 | 准入与交付 |
| --- | --- | --- |
| **P0（视觉与流式正确性）** | 手机离屏 RT 同 VA 别名隔离、室内 HWRT 三角形真实法线/体纹理布局、跨 VA 共享纹理死锁与 `R137` | 详见[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1.1–§1.3：单变量 GPU oracle 与实机固定镜头像素验收。 |
| **P0（解锁菜单与 3D 帧率）** | `HeldQueueHub` 转原生 GPU `Queue::Wait`、增量 Bindless UMA 集合、`Present` A06 维护时间片限额、`UnalignedRawBufferShadowPool` 解除 48 MiB 悬崖 | §3.8.1、§3.8.2、§3.5、§3.4(4)：开启 `PHASE_PROFILE=1` 验证自用耗时下降后，在无插桩 Release 同路线三次 A/B 验收菜单与 3D `P50/P95/P99` 及 `gpu_busy_pct`。 |
| **P0/P1（绑定与租约热路径）** | UI `maxLag=0` 单帧租约保活、Compute 无纹理表摘要快跳、`BoundedRootView` CPU 模板缓存、离屏烘焙/表前缀范围证明 | §3.4(1–3)、§3.8.3：静止菜单每帧新租约分配趋近 `0`，`sumSrcRej` 与 `rootSrvCache miss` 大幅收敛。 |
| **P1/P2（UMA/HWRT/PSO 收敛）** | `CmdListBindingCache` 原地推进、提交空代次无锁快跳、`RefreshUnwrappedUmaBufferRange`、UAV 自重叠前置剪枝、HWRT Scratch 子分配、`.psolib` 小分片 | §3.3、§3.7、§3.5(2)：全量 Strict 门禁通过，不引入任何生命周期或跨队列退役回归。 |

任一改动若引起资源身份误复用、GPU byte/像素退化、`rec_fail/close_fail > 0`、lease/Fence 提前释放或设备移除，立即停止扩大并回退隔离。所有构建、转译与预热并发合计严禁超过主机物理核心的一半（8 核）。
