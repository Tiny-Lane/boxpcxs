# BoxPCXS D3D12 架构优化报告

> **基线：** `main@88aeb92`（2026-12-11；最新实机运行时代码 `9741a97`，实机性能以各会话的实际 DLL/Shader Pack 版本为准）。维护现役 D3D12 架构的性能瓶颈、热路径冗余收敛及可验证设计；[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) 单独维护渲染/流式正确性，[宽派发](WIDE_DISPATCH_PLAN_20261209.md) 单独维护跨仓 ABI，[系统架构审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md) 单独维护非 D3D12 跨仓边界，四份文档零重复登记。已完成事项均已移除，历史实施记录见 Git。外部参考对照严格限于 GDKX/D3D12 行为契约与独立架构设计。

## 1. 核心不变量与保护边界

- 保持描述符内容代次、PFN/映射代次、录制租约与提交后的 fence 可见性；不得通过删除真实生产者依赖、提前释放租约或跳过脏页检查换取表面帧率。
- 维持现有 Queue / Descriptor / UMA 分层职责：优先让下游直接消费上游已验证的计划、已解包原生对象与逐视图身份，避免跨层叠加重复全局表或二次扫描。
- 同版本真实 GPU/XMem/SDK Strict、实际 Present、同场景像素和 GPU readback 为准入条件；不同工作量或不同诊断开关的运行严禁混合计算加速比。

## 2. 基准测量与准入规范

1. **同条件留基线**：固定源码提交、DLL/XMem 身份、适配器/驱动、Shader Pack、`.psolib` 冷热、分辨率、FSR、场景路线与实际 Draw/Dispatch/Indirect 工作量；先做 A/A 确认波动，再做单变量 A/B。
2. **归因与验收分离**：子阶段耗时归因运行显式开启 `PC_COMPAT_D3D12_PHASE_PROFILE=1`（`phase_profile_enabled=0` 时子阶段 `0.00ms` 代表未采集，绝不可当作零成本依据）；最终性能验收统一使用无调试器、`PC_COMPAT_TRACE=0`、`PC_COMPAT_D3D12_PHASE_PROFILE=0` 的 Release 运行（至少三次同条件 A/B）。
3. **分位数与 GPU 供给双口径**：同时报告菜单与真实 3D 的 `dt_median` / `P95` / `P99`、最慢帧、`gpu_active_avg_ms`、`gpu_busy_pct`、Working Set、Private Commit 与显存驻留峰值。GPU 非活跃区间应再区分 CPU 录制/提交、生产者等待、发布等待与标题自身工作；插桩的父子阶段、跨线程累计时间不可相加当作帧墙钟时间。
4. **架构收敛准入**：按功能/正确性、纯清理、性能三个独立边界提交。纯清理优先删除现有路径、状态、缓存与诊断分支；新增缓存或侧车先写清唯一权威来源、生命周期、失效规则以及替代的旧实现，禁止在原有路径旁永久叠加等价逻辑。稳定工作量下以每帧/每次 Dispatch 的真实扫描槽数、解析次数、分配/拷贝、COM QI、锁持有与等待时间验收；生产代码、测试及诊断的增减分别在提交差异中核对。新增检查须对应合法输入边界、真实竞态或 ABI 证据；已由上游证明的身份/范围不在同一代次重复校验。关闭诊断时避免额外锁、原子统计、全堆扫描和资源创建。单测数量、拆分文件数量和代码行数本身均不作为性能收益。

## 3. 现役性能基线与剩余优化项

### 3.1 实测性能证据矩阵

| 证据目录与版本 | 实际结果 | 使用边界 |
| --- | --- | --- |
| `vicebox/runner/build/play_performance_20261211_015652_130`（`boxpcxs@7c764ba`，577.78s 无时限实机交互，`noDebugger=1, trace=0, phase_profile=0`，`rec_fail=0, close_fail=0, gfxSkip=0`） | 6,834 次 Present，369 个真实 3D 帧：3D `P50/P95/P99 = 1031.18 / 1690.61 / 2734.90 ms`（均值 `1064.32 ms`，`~0.9–1.0 FPS`）；366 个 GPU 时间戳样本中 `gpu_frame_avg = 1062.75 ms`，**`gpu_active_avg = 241.32 ms`、`gpu_busy_pct = 22.7%`**（77.3% 的帧间隔未计入 GPU 活跃，`pres_wait_blocked=0`）；局内暂停菜单（`257.5..262.4s`）**`9.51 FPS (105.1 ms)`**，前端/加载纯菜单窗口 **`4.9–12.4 FPS`**；`fences(... maxLag=0)`，`held=391, heldRej=1,939, frame_markers=41,979`；`a06_maint_pass` 累计 **`31.90s`（单次峰值 `398.9ms`）**；Working Set 峰值 `17.14 GB`，`cardTrackedMB = 7233.9 MB`；PSO `load=3943, cold=3(84.2ms)` | `7c764ba` 之后的最新长时交互 Release 基线，完整覆盖前端菜单、3D 游玩、局内暂停菜单与退回菜单冲刷（`479..513s` 爆发 `38,014` 次纹理失效）。因 `phase_profile_enabled=0`，微秒级子阶段归因结合下述 `_003` 插桩回执。 |
| `vicebox/runner/build/verify_verify_budgetdel_20261210_002`（596.85s，`noDebugger=1, trace=0, phase_profile=0`） | 5,763 次 Present，679 个 3D 帧，`P50/P95/P99 = 702.61 / 1183.10 / 1592.29 ms`；GPU `active_avg = 262.82 ms`、`busy = 35.6%`；完整采回流式段 `planAttr` | 预算子系统删除后的固定自动脚本路线 Release 基线。 |
| `vicebox/runner/build/verify_architecture_20261210_221520_408`（`verify_final_once` 600s 纯 UI 菜单，`boxpcxs@a806ddb`） | 纯 UI 菜单 31,425 次 Present（`maxLag=0`）：每帧固定分配 12 个描述符表（共 `387,310` 次），`activeShareHits=0` | 隔离纯 2D 静止菜单 `maxLag=0` 描述符租约退役重分配现象。 |
| `vicebox/runner/build/verify_phaseprof_20261210_003`（416.76s，`phase_profile_enabled=1`） | 4,141 次 Present，303 个 3D 帧，`P50/P95/P99 = 1077.68 / 1641.24 / 2162.90 ms`；暂停菜单 `10.27–15.30 FPS`（`Held Queue = 31.6–38.6 ms/Present`、`Bindless UMA = 13.4–14.6 ms/Present`）；全程 `presentWaits held = 919 / 80.85s`、`compute = 97.78s`（`udResolve=27.90s, bindlessUma=11.00s, matDirty=7.51s, tblUma=7.08s, uavShadow=6.26s, uavRb=4.78s`）、`postShd = 17.24s / 418,210`、`umaPrologue = 29.61s`、`mirrorSync = 21.80s` | 子阶段 CPU 自用时间与队列挂起耗时归因主证据。 |
| `vicebox/runner/build/hwrt_real_geometry_20261211/game`（`fa905e0`，422.469s，无调试器，2,448 项预热全部命中） | 275 个 3D 帧，`P50/P95/P99 = 939.32 / 2104.01 / 3545.38 ms`，`gpu_active_avg = 241.65 ms`，`gpu_busy = 21.7%`，卡端追踪峰值 `7343.4 MiB`。最后累计 `gb_draws=779,286`、`nativeCs=1,001,785`、`indirectAttempts=1,100,341`。 | 仍见红点、服装异常和模型迟载，并因设备挂起退出。197 个 3D 帧处卡端追踪比上一轮 196 帧高约 `783 MiB`，两次实际工作量不同，且本轮没有 HWRT 细分记账。须同场景、同工作量复测，分别看 BLAS 快照、驱动和流式用时。 |
| `vicebox/runner/build/audit_followup_20261211/game`（`f92b3cf`，截至 633.86s，无调试器、Trace 关闭） | 484 个 3D 帧，`P50/P95/P99 = 826.33 / 1651.08 / 2819.34 ms`，GPU 活跃平均 `257.36 ms`，GPU 忙碌 `27.4%`。累计 `gb_draws=1,444,135`、`nativeCs=1,765,579`、`indirectAttempts=2,033,503`。2,448 项预热全命中，`rec_fail=1` 见运行时审计 C03。 | 同帧数 116 的采样中，新旧 P50 为 `946.07 / 1255.88 ms`，GPU 活跃为 `190.88 / 192.02 ms`，实际 Compute 与间接提交数量仍不同。红点、材质及服装需要同镜头像素验收，阶段性能需独立测量。 |
| `vicebox/runner/build/audit_uma_proof_20261211_130429_666/game`（`1736606`，1065.813s，无调试器） | 900 个真实 3D Present，`P50/P95/P99=952.57/1566.91/2469.29ms`，GPU 活跃 `434.88ms`、忙碌 `41.8%`；Held Queue `1001/227.638s`，A06 `2337/37.489s`、最大 `199.301ms`；最终 `DXGI_ERROR_DEVICE_HUNG`。 | 有新的 Release 等待墙钟统计，旧版本相应计数不可直接同比。整表未决回退仍占主导，计划缓存 miss 改善不等价于实际枚举或帧耗时改善。 |
| `vicebox/runner/build/verify_latest_200s_retry_20261211_142008_875/game`（`bf05db7` DLL，同存档种子重试，200s Runner 停止） | 85 个 3D Present，`P50/P95/P99=810.88/2654.92/4790.52ms`，GPU 活跃 `152.80ms`、忙碌 `13.5%`；Held Queue `68/26.979s`，A06 `1332/10.728s`、最大 `165.239ms`；`tbl(scans=800,bufSrvs=43301)`、`unres=1`。 | 短跑主要包含启动/UI 和早期场景，不能将低扫描次数与长跑直接计算加速比。需要进入前述重负载同镜头，统计各项每 3D 帧及每 Dispatch 开销。 |
| `vicebox/runner/build/latest_audit_dev_20261211_161248_943/game`（`9741a97` 运行时代码，同一 SM 6.9 Pack，200 秒无调试） | 51 个 3D 帧时间样本，P50/P95/P99 为 896.32 / 5133.63 / 9356.94 ms，GPU 活跃 119.13 ms、忙碌 7.8%。Held Queue 28 次、20.993 s，A06 1470 次、11.118 s、最大 137.754 ms。预热 2463 项全命中。 | 上次短跑的 GBuffer draws 为 131825，本次 46264。Compute 及间接命令数也不同。等待总量不能作为 Queue 加速证据。 |

**当前架构调整依据（20:45 短跑）**：上述最新会话的 `game/report.txt` / `telemetry.txt` 记录 19,654 次总 Present、51 个 3D 帧时间样本，3D 均值 1766.21ms、平均 0.6 FPS、中位 1.1 FPS，GPU active 119.13ms、busy 7.8%；Held Queue 平均约 750ms/次，A06 平均约 7.56ms/次，卡端追踪 5791.3 MiB。与 14:20 短跑比较，P95/P99 由 2.65/4.79s 变为 5.13/9.36s，实际工作量不同，不据此归因某次提交回退。Compute/Graphics 预热 2463/2463，运行期 PSO cold=0、Shader Pack misses=0；`d3d12-strict-r3.log` 的 350/350 通过仍未覆盖真实标题的 16KiB CopyMemory 拒绝与严重帧间断供（[运行时审计](D3D12_RUNTIME_REWORK_20261208.md) §3.1）。本轮无阶段计时及截图，历史截图仅作为视觉取证线索。下一阶段以实际资源数据流及依赖链重构为主，不再单独以缓存命中、代码行数或总 Present 数判定成功。

### 3.2 A02/R128：摘要计划命中率与结构/脏写代次分离约束

- **最新实测缺口**：`audit_followup_20261211/game/telemetry.txt` 最终 `calls=200,695,258`、`defSync=322,924`（28,973.27 MiB）、`tbl(scans=5,639,705, bufSrvs=301,399,575)`、`bindless(bufSrvs=10,833,103)`。5,637,348 次未解析 Buffer SRV 导致的回退发生在计划探测前，占表回退 99.96%。实际进入计划缓存的工作另有 79,657 命中、5,313,572 未命中（98.52%）。改动分别看整表回退、计划重建、已登记字节、实际上传和每项 CPU 自用耗时，避免把两个分母混合计算。
- 重负载对照使用 `audit_uma_proof_20261211_130429_666/game` 的 `328.51–357.66s` 与旧跑 `804.49–833.56s`。每帧 Draw、Dispatch、两类 Indirect 和 GBuffer draws 相差最多 0.82%，BLAS refit 和 TLAS 构建频率接近。墙钟 `1002→1388 ms/帧`，GPU 活跃 `409.7→416.2 ms/帧`。表内 SRV 枚举 `356099→352865/帧`，未决回退 `6682→5974/帧`，计划未命中 `3660→63/帧`，发布范围直通 `4387/帧`，Default Heap 脏复制 `24.86→38.77 MiB/帧`。新版 Held Queue 约 `200.68 ms/帧`，旧跑没有可比的 Held 墙钟采样。新版最终 900 个 3D Present 时仍有 2.854 亿次表内枚举和 479.09 万次 `unres`，已累计发布范围直通 394.92 万次。
- `244.99–266.07s` 窗口伴随解铺 `857` 次、纹理失效 `1049` 次，旧跑 `305.41–318.10s` 对应 `45` 次和 `27` 次。仅匹配绘制和派发数会混入流式阶段差异。下一次性能归因需对齐源资源、注册 token、流式事件和工作量；继续以绝对枚举数、实际复制字节和 CPU 耗时衡量剩余开销。
- **当前残余的归因变化**：最新 `9741a97` 会话 `uma_buffer_refresh` 记录 calls=1,134,103、defSync=36,074（2352.49MiB）、tbl(scans=462, bufSrvs=25,695)、bindless(scans=750, bufSrvs=99,601)、sum.fb=462（unres=0, reg=427, mir=35）、defReg.mism=55,988；descriptor_pool.totalAllocCount=257,803，cpu_mirror.tableSyncs=81,629。当前 427/462（92.4%）摘要回退来自 registry 代次，未决槽已不再占本次回退；短跑的低总工作量不能证明长场景优化收益。应优先按实际绑定依赖、注册 token/物理范围和数据代次拆分，而非再叠加整表缓存。访问计划目标及迁移边界见 §3.8.4。
- **重开与收敛边界**：
  1. **未决槽回退的实机成本。** 摘要只重查请求范围内的未决槽。镜像身份或槽位内容仍不可证实时，继续保留完整范围回退。用相同流式阶段和工作量测 sum.fb/unres、实际 SRV 枚举、复制字节与 udResolve/tblUma/mirrorSync。若未决项仍主导，按缺失视图记录、pending alias、PFN remap 及窗口证明分别定位生产端。
  2. **[P0] 结构/数据代次与范围依赖收敛。** `core/binding/binding_root_tables.cpp`、`core/d3d12_xs_cmdlist_translated_gfx.cpp`、`core/cmdlist/cmdlist_side_state.cpp` 与 `descriptors/descriptor_tables.cpp` 共同消费 `BufferMutationEpoch`。先建立范围级失效归因，并在同工作量下选择有净收益的实施范围，按六项不变量推进“稳定结构绑定代次”与“动态数据脏写/GPU 所有权代次”分离：固化 registry token/窗口/PFN 身份、结构代次仅在登记/注销/重绑/remap 推进、绝不跳过 dirty/GPU ownership 检查、显式覆盖 `UnregisteredAtCapture` 空计划转已登记负依赖、未知/lazy 保守回退全局代次、不新增另一套全局强引用资源表，并通过交叉区间/remap/多队列 replay 的真实 GPU byte oracle。
  3. **[P1] 高频统计写入聚合。** `d3d12_xs/core/uma/uma_buffer_refresh.cpp:4753–4806,4849::RefreshUmaBufferRangeImpl` 在 `skipKind`、覆盖范围命中、延迟登记成功等返回点逐次写入进程级 `g_stats.calls/listCacheHits/memoSkips`。旧基线 `calls=200,695,258`、`skip.lCache=184,902,876` 对应至少 3.856 亿次原子加法。对比 `uma_buffer_refresh_tables.cpp::RefreshTranslatedTableUmaBuffers` 已有的 `localTokenHits` 等局部聚合方式，优先在既有线程 scratch/调用批边界合并计数；`uma_buffer_refresh_state.cpp::SnapshotUmaBufferRefreshStats` 与 Overlay 保持累计统计语义，处理线程退出、错误、采样可见性。先做原计数/聚合单变量对照，保留必要错误、复制字节、fence 与 budget 实时数据，不能将诊断命中率当作缓存真实收益。

### 3.3 提交期 UMA 延迟登记空代次

`audit_followup_20261211/game` 最终 `defReg(mism=318095)`。`core/uma/uma_buffer_refresh_state.cpp::ListDeferredRefRegistry::CollectBatchForLists` 每次仍先查列表桶，再识别旧代次。应复用能覆盖当前录制全部延迟 Buffer 引用和 GPU 写入的发布证明，在提交前跳过可证为空的代次。覆盖从未登记、重置后为空、封存前缀、后缀重新登记、闭合列表多次重放及跨队列提交。按相同工作量验证锁查询与 CPU 耗时，并保留测试合成列表标识的有效性。

- `d3d12_xs/core/uma/uma_buffer_refresh_state.cpp:487–597::ListDeferredRefRegistry::GetOrCreateBucket` 已有 4 槽 TLS 桶缓存；超过回收目标时，在 registry 独占锁内分配 `evictable`、逐桶取独占锁检查、排序后最多回收 64 项。真实 live/replay 数据禁止驱逐，若大多不可回收则每个新增桶反复走扫描。将 §2.3 C10 的回收条件落实在实际 Reset/Release/前缀移交边界，优先直接发现已知空/过期桶；不另设一份权威 registry。先统计超目标次数、候选数、实际回收数、锁持有、提交时 `mism`，只在真实超过目标的场景复现后做回收索引或有界游标；不可丢弃可重放桶。正确性组合回归见[运行时审计](D3D12_RUNTIME_REWORK_20261208.md) §2.3。

### 3.4 UI 描述符租约保活与根视图模板缓存

1. **[P0] UI 菜单（`maxLag=0`）`DynamicTablePool` 单帧退役租约保活复用**：
   - **源码证据**：`d3d12_xs/descriptors/descriptor_tables.cpp:4233–4446`、`d3d12_xs/scarlett_descriptor_bridge.h:878`、`d3d12_xs/descriptors/descriptor_slot_pool.inl:473–529`。
   - **问题与设计**：`maxLag=0` 时（`play_performance` 前 70s UI 期 `allocs=42,431` 且 `activeShareHits=0`；`verify_final_once` 31,425 帧 `activeShareHits=0`）上一帧 `DynamicTableLease` 在下一帧录制前已退役析构（`UnlinkActiveLease`），导致 `DescriptorBindingPlanCache::PlanEntry` 每帧重走堆分配与 `CopyDescriptorsSimple`（`play_performance` 全程 `bplan hit=28,619 vs miss=1,584,598`）。在 `DynamicTablePool` 提供有界单帧保活隔离区（不构成循环引用，压力排空可立即回收），复用时必须校验 `inlineCbvDigest`/CBV GPU VA 完全一致或已证明 fence 独占完成，严禁覆写仍在途的可见描述符。
2. **[P1] `BoundedRootViewListCache` 跨租约 CPU Staging 模板持久化（`rootSrvCache` 未命中率 88.3%：`127,178 hit / 959,120 miss`）**：
   - **源码证据**：`d3d12_xs/core/translated_gfx/translated_gfx_caches.cpp:210–345`、`d3d12_xs/descriptors/descriptor_raw_views.cpp:75–252`。
   - **问题与设计**：`BoundedRootViewListCache` 仅绑定单个 `(list, recordingGeneration)`，列表 `Reset` 或双列表交替录制即清空，且租约退役后需在 `Bridge::mutex_` 下重调原生 `CreateShaderResourceView`/`CreateUnorderedAccessView`。在 `ScarlettDescriptorBridge` 增设随原生资源销毁侧车自动失效的有界根视图 CPU staging 模板缓存（覆盖主堆与 `RawTwin` 双描述符），新租约仅做 `CopyDescriptorsSimple`。
3. **[P1] R140 `UnalignedRawBufferShadowPool` `48 MiB` 分配悬崖与 `OverflowDescriptorCache` 紧凑化**：
   - **源码证据**：`d3d12_xs/scarlett_descriptor_bridge.h:4381–4406, 4708–4865, 5681–5741`。
   - **问题与设计**：`UnalignedRawBufferShadowPool` 仍硬编码遗留的 `kMaxTotalBytes = 48 MiB` 上限（`:4708`），在 7.2 GB 实机负载下活跃 `ComPtr` shadow 一旦超 48 MiB，每次请求都会排他锁住全部 16 个分片尝试驱逐失败、回退无缓存 WDDM `CreateCommittedResource` 并在 `:4858` 拒绝入池缓存（`_003` 中 `postShd = 17.24s / 418,210`、`uavShadow = 6.26s`）；需以现有物理账户、fence 退休和空闲回收替代固定 48 MiB 缓存准入悬崖：活跃租约不参与无效驱逐，不在每次超水位分配时重复锁遍全部分片，优先复用已退休且匹配的 backing；过载仍受真实显存预算及分配失败路径约束。以 48 MiB 上下的相同工作量对照 `postShd`/`uavShadow`、原生资源创建次数、锁等待、峰值显存与 GPU 回读，确认无新的预算抖动。`OverflowDescriptorCache`（16.5 MiB）仅在热路径稳定后评估紧凑化。

### 3.5 A06：`Present` 同步显存维护分片节流与多账户物理记账残余

- **最新实测问题（前端菜单/切场 `5–12 FPS` 与百毫秒卡顿直接来源）**：`7c764ba` 已合入静止菜单门控、Root 冷热裁剪与零页指数退避（`play_performance_20261211_015652_130` 中 `streaming_recheck_telemetry` 锁持有仅 `83.4ms + 11.3ms / 578s`，已非瓶颈），但 **`a06_maint_pass` 在 `Present` 同步路径仍耗时 `31.90s`（`2,443` 次，单次最高阻塞 `maxUs = 398.9ms`）**，在 `479.1..512.8s` 退回菜单及进场流式期集中触发 `443` 次 `keptTrim`（驱逐 `878.8 MB`）与 `50,668` 次纹理失效，且 `srvTexMB` 在 `2,496 MB` 附近出现反复驱逐重传抖动。
- **可执行设计与物理记账残余（H04/P08/H04b）**：
  1. `MaybeRunPresentSmoothVramMaintenance`（`core/uma/uma_budget_trim.cpp`）仍在 Present 同步路径；`hwrt_real_geometry_20261211/game` 的 `a06_maint_pass` 仍为 1,419 次、16.42s、单次最大 189.355ms。Root 池外的常规子步骤复用现有维护/退休游标切分工作量与时间片（初始目标 1.5–2.0ms/Present，在下一项可中断操作前检查时间；不可中断的 driver 调用单列耗时），余量留待后续帧，真实分配失败或紧急预算压力仍保留回收路径。先消除重复扫描、同资源反复裁剪和重上传，不再建立一套独立预算/维护调度器。按相同切场和暂停菜单 A/B 验收维护 P95/P99/最大耗时、每帧扫描量、回收字节、重上传次数及驻留峰值；必要时核查历史 `479..513s` 退回菜单时 38,014 次失效。
  2. 父堆打标与扩容/重检仍按 primary account 单例解析（`srv_backing_uma_texture_pools.cpp:945–946, 1695`）、Kept 汇总仍按单 resolver 覆写账户（`srv_backing_uma_texture.cpp:203–209`），补同设备双 resolver 对照后收敛为 `(native device, physical account)` 归属；核对 `descriptor_shadow_pool.cpp:41–87::CreateMappedShaderTableBuffer`、`scarlett_writable_buffer_initialization.cpp:231–251::CreateCpuUpload` 与 HDR10 叠加层（`scarlett_present_impl.cpp:1717–1740`）挂牌归属。

- **[P1] 普通维护退出帧关键路径。** 最新会话的 A06 仍为 1470 次、11.118s、最大 137.754ms，而全程仅回收 0.1MiB cold texture、91.1MiB staging、0.5MiB retired。各统计单位不同，需采样子步骤，不能将全部耗时归给回收。以现有 fence 退休、uploader 和物理账户为所有者，将普通可延后回收、已完成 fence 轮询和预取调度与 Present 的必要发布/提交分开。优先删除重复扫描，再将可独立完成的普通维护交给现有退休机制或跨帧增量批；需要录制线程、GPU 依赖或 descriptor 发布的操作保留在正确线程及顺序点，真实紧急分配失败仍允许有界升级。验收常规维护 P95/P99、超预算次数、分配阻塞、回收与重传字节、锁竞争、驻留峰值及退出排空，禁止新增第二个预算或资源所有者。
- **[P1] A06 子步骤的具体清理点（沿 §3.5 时间片统一执行）**：
  - `d3d12_xs/core/uma/uma_budget_trim.cpp:312–355` 已排序去重 `rebindTitleVas`，但每个 VA 单独调用 `descriptors/descriptor_views.cpp:1299–1394::NotifyTitleVaResourceCreated`，每次进入 `:1201–1295::NotifyRegistryVaMutated` 做别名翻译、shard 读/写锁、epoch 发布，然后逐个摘除/复查 deferred slot。对同一维护批已知完成的多个 VA/区间，按现有分片归并精确范围、重复 alias 与 slot，统一发布和 rebind；仅在同一可见性边界内合并，保留中间被消费者观察到的重绑、具体 token/PFN 复验和 OOM 保守回退。验证同一 shard 多 VA、跨 shard/别名、并发更新与旧 lease 在途；量化 `vaTopologyEpoch` 增量、锁次数、摘要失效及真实 GPU 读回。
  - `uma_texture_ahead.cpp::PollCompletedAllActive` 在 Present 的常规维护门限前轮询所有活跃 uploader。量化多 owner 下 registry、initMutex、shared_ptr 和 fence 的开销。以现有在途任务及完成 fence 确认可跳过条件，保留跨 owner 发布及回调。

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

`audit_followup_20261211/game` 在 `713.19–757.97s` 的暂停窗口完成 728 次 Present（`16.26 FPS`），3D 计数恒定。每次 Present 平均约 84 次原生直接绘制、266 次原生 Compute、338.5 次描述符分配、42 次延迟登记旧代次不匹配；`presentWaits held` 增量恰为 728，辅助 GPU Wait 增量为零。该次关闭阶段计时。暂停截图里的 `255.5ms / 27%` 匹配此前累计的 3D GPU 活跃统计，阶段耗时需直接采样。历史带阶段计时的暂停结果见 §3.1。

#### 3.8.1 [P0] 延迟写回与等待关键路径

历史插桩暂停菜单 Held Queue 为 31.6–38.6 ms/Present。416.76 秒内累计 919 次等待、80.85 秒。按当前诊断的原生完成点和 CPU 发布点重新归因，确定等待来自 GPU 执行、CPU 发布或未知生产者。

- **原生等待边界。** RecordFrameValue64 和 WriteFrameMarkerX 进入延迟分支时，原生命令列表没有对应的写值命令。即使消费者只在 GPU 上使用该值，也必须等 CPU 写入。已提交且已证明满足比较值的原生写入可使用准确的 GPU fence。未知生产者、共享或多生产者 fence，以及具有 CPU 读取或错误传播依赖的操作，仍遵守原有顺序。将尚未提交的生产者转为原生 Wait 会引入 CrossQueueWriteSerializer 等待环。
- **[P0] 从等待归因推进到生产端与提交切分。** `core/cmdlist/cmdlist_barriers_queries.cpp:1214–1257::RecordFrameValue64` 及 `:2480–2528::WriteFrameMarkerX` 在首次准备时依据 XMem、VM region 大小及可写性决定 native 或 deferred；当前 XMem 或大 region 通常进入 CPU deferred completion，`queue_async_sync.cpp::CheckValueWait` 对这类 producer 仍等待 publication。必须先按实际地址类型、原生投影条件、PFN/offset、CPU/GPU 消费与写入时序分类，测量真实 deferred producer 数量、native 完成到 publication 的间隔及 Held Queue 阻塞，独立区分缺少原生表达的地址与已有精确 backing 的地址。对于具备合法、稳定、可由 GPU 有序写入且满足 CPU 可见性的 backing，复用现有 frame writes/映射租约，按真正的 GPU 写入和精确原生 fence 构建 producer；其他类型仍按 CPU publication 合同处理，不将 GPU 执行完成伪装成已写值。沿 `queue_exec_present.cpp` 的封存前缀与 `QueueSubmissionPacket` 合并可连续执行的工作，仅在真实数据依赖、显式屏障或可见性边界切分；LARP 本地 `38636f3d` 的 `crates/larp-gpu/src/queue.rs::submit_cut` 可作为职责划分参考，保留现有实现及队列顺序。不得新增另一套调度器或无条件启用异步提交。以同一 3D 工作量、原生提交次数/列表批大小、每种等待次数与墙钟、CPU publication 延迟及 GPU byte/fence oracle 验收。
- **[P1] 正常 Present 例行扫描的次级开销。** `d3d12_xs/core/queue_state/queue_exec_present.cpp:1576–1603::PresentXImmediate` 在本队列排空后仍每次调用全局 `QueueWritebackTimeline::EnsureLanded(10u)` 与 `GpuValueSyncHub::CollectCompleted`。`queue_async_sync.cpp:3060–3102::EnsureLanded` 持 mutex 遍历所有队列、对未 landed 点查询 fence、建立临时 pending vector；`:502–507::CollectCompleted` 每次持独占 SRW 锁执行 256 项 sweep，`:632–639::IsRetired` 各项读取原生 fence。可复用已知无未发布工作/已完成的 fence 水位，在同次 sweep 中按 fence 身份合并查询并在锁外观察、锁内按 producer/version 重验。`EnsureLanded` 的等待和错误返回在 Present 现行调用处未消费，先明确它是后台促进完成还是正确性契约，不允许静默删掉必需 CPU 可见性或错误传播。历史 `audit_uma_proof` 的 writeback 总计仅 6.05ms，优先修复 P0 等待分类，证明高频查询实际成本后再收敛，避免把 Held Queue 227.64s 全归因给这一入口。
- **验收。** 使用同步事件 48 和 88 区分原生 fence 未完成与 CPU 待发布，并同既有未知生产者、排空和 Present 事件关联。采样用于确认阶段，等待墙钟使用独立计时。按同一静止菜单统计每 Present 的挂起次数与耗时，再以相同 3D 工作量比较 GPU active、帧间隔与 fence lag。验证 wait-before-signal、不可读地址、CPU 发布失败、设备移除和跨队列写回。

#### 3.8.2 [P0] Bindless UMA 活跃视图与 Dispatch 表读取

- **Bindless 范围**：`descriptors/descriptor_mirror_stores.cpp::CollectDirectBufferSrvViewsForFrame`（:3614–3664）仍在每个新 frameKey 强制 full sweep；活动位图只跳过空分片，活跃 stripe 内所有 view 及 UAV/raw-twin shadow map 仍需枚举。历史暂停菜单 Bindless UMA 13.4–14.6ms/Present。利用既有 dirty slot journal 与 heap 的活跃候选状态，在描述符写入/删除、shadow 发布、资源退役及 PFN remap 时更新区间，稳定结构复用已合并访问集；动态数据更新独立通过现有写观察/ownership 证明处理，不能因描述符不变而跳过刷新。dirty 溢出、映射不确定或 frameKey 缺失保留完整枚举。先比较活跃槽、全扫、区间去重及刷新耗时，再决定是否需要额外状态；优先复用已有表与代次，避免维护第二份全局镜像。
- **Bindless 同帧发布边界**：整堆 `lastBindlessBufferRefreshFrame_` 在录制时先推进，上传引用只登记到扫描的命令列表。后录制的列表可观察相同 frameKey 后跳过刷新，并在扫描列表提交前先执行。将完成证明绑定到实际提交，使用现有 `BoundDescriptorHeap`、`SubmissionUmaPlan` 和 `LockUmaBufferPrologueSubmission` 的跨队列 fence。验证先录 A/B、反序提交 B、放弃 A 时的 GPU 读回，再复验正常同序与脏改代次。
- **Dispatch 表**：`core/d3d12_xs_cmdlist_binding.cpp::TryRecordTranslatedComputeOptimized` 已用 `OptResolvedTableInfo::preparedAccess`/lease 记录已完成的访问类别，重复 root slot 只准备未覆盖类别；`RefreshComputeTableUmaBuffersSmart` 已优先消费完整摘要。剩余是 UserData 解析、物化、UMA/texture 刷新及 UAV alias/write range 在同一提交内复用同源访问集，避免在不同子阶段重新解码相同 token 或重建已证实的资源区间。物化修改镜像后仅重验受影响范围；未证明的后缀继续按全范围分批处理。禁止用较小窗口或经验表长度缩减实际访问。
- **[P1] 384 槽 reuse-only 快路的重复探测。** `d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp:1379–1444` 先以 `kFastResolveMaxTableCount=384`、精确只读 Buffer 访问等条件尝试 `ResolveTranslatedTable(...,reuseOnly=true)`，未命中或可见 heap/span 不匹配再进入 scan + full resolve；`descriptors/descriptor_tables.cpp::ResolveGpuTableForTranslatedOnce`/`core/binding/descriptor_table_scan.cpp` 为实际证明入口。该阈值只控制优化尝试，不是合法描述符上限。统计 reuse-only hit/miss 与完整 resolve 的重复成本、实际表长分布；将首次查询的同源 lease/缺失证明传给后续，优先避免同一录制代次重复 lookup；在完整范围证明时评估 384 阈值是否仍必要。保留真实错误传播、half/raw/dynamic/CBV snapshot 区分，384/385 和超 1024 槽 GPU 回读。
- **验收**：固定 3D 工作量及静止菜单场景，按每次 Dispatch 的表解析/Token 读取/视图准备次数、`udResolve`、`tblUma`、`bindlessUma` 和 `mirrorSync` 分别测量；旧插桩中 `udResolve=27.90s`、`tblUma=7.08s`、`bindlessUma=11.00s`、`mirrorSync=21.80s`，只作归因基线。用 GPU readback 覆盖重复根槽不同访问类别、直接堆/租约、超过 1024 的尾槽、无重新绑定的 CPU 更新与混合读写。

#### 3.8.3 热路径过滤、范围证明与重复门控收敛
1. **[P0] 按纹理形状猜测离屏烘焙同步**：`d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp:779–904, 1883–1890, 2434–2439, 4037–4053`（`IsOffscreenTextureBakeDraw` / `FindDepthlessOffscreenBakeRtv`）与 `descriptors/descriptor_pending_commit.cpp:1107–1192, 1269–1359` 依赖 RT 尺寸/格式白名单、16:9/方形比例及表长 `<=64` 启发式决定是否同步刷出延迟纹理；需将必需同步收敛至真实有效读取槽、描述符内容代次与 backing readiness，启发式与时间预算仅控制后台预取。
2. **[P1/P2] GDKX 枚举/掩码与根常量边界**：`scarlett_compute_binding.h` 已在 `994f3d5` 升级为 64 位 `writtenMask` 逐字跟踪；保留 128 槽 title stage 对 64 槽 `stagedConstantsDirty_` 的下标守卫（`compute_recording.cpp:484–493`），并继续按本仓 GDKX 头核对 `D3D12XBOX_WAIT_FLAGS`（`cmdlist_barriers_queries.cpp:1271`、`queue_async_sync.cpp:534`）、`D3D12XBOX_EXECUTE_FLAGS`（`queue_async_sync.cpp:1512`、`queue_exec_present.cpp:2218, 4785`，两套枚举域严禁混并）及 `D3D12_BARRIER_LAYOUT` 双重转换（`cmdlist_barriers_queries.cpp:3330–3339`）。

3. **[P1] 真实顶点读取的重复几何解析。** `ray_query.rs::load_rq_triangle_vertex` 在各个受保护的顶点读取内重新取得实例、几何和基元索引，并重新创建 geometry SRV 句柄。六条真实 HWRT 样本均生成了多次相同 committed query 的索引获取。可在同一命中状态和支配范围内合并三角形地址解析。候选继续推进、命中提交或控制流合并时需重新建立证明。样本 `0683b22a46bf` 的命中选择值只可能为 0 或 8，其低三位恒为 0。结合保留的三角顶点顺序，已能证明部分动态偏移只取 0、12、24 字节。先把该来源和有限取值传给发射端，再移除重复比较。验收包括六条真实 DXIL 及候选、已提交路径的 GPU 顶点读回。
4. **[P2 条件性] 动态 TLAS 全表重建与广域代次耦合。** `d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp:319–408::ResolveDynamicTlasMap` 以 viewHeap、AS generation、全局 XMem mapping 和 `BufferMutationEpoch` 共同判断当前录制缓存；任一变动重新分配 snapshot/entries/address/rawViews、两个哈希表、AS/geometry leases，并复制 map。`d3d12_xs/hwrt/scarlett_hwrt.cpp:2063–2118::SnapshotDynamicTlasBindings` 在 AS shared lock 内遍历 `liveTlasKeys_`、获取各 version 引用、锁外排序和 alias 归并。动态特性在当前实机 Pack 未默认启用（见运行时 §1.2），先解决逻辑尾槽身份合同；开启候选后按同 AS 版本/heap 独立测量重建频率，若无关 Buffer/映射更新造成大量重建，复用现有 AS 版本快照及其真实 VA/PFN 依赖，分别缓存稳定的 CPU 映射与每录制 heap 租约；禁止缓存裸指针跨 fence、取消映射代次验证或在旧租约仍在途时重写。

#### 3.8.4 [P0] 统一物理资源访问合同与录制期计划

**结构性缺口与源码入口**：XMem 负责映射及物理布局，`scarlett_resource_registry.h` / `core/device/scarlett_resource_registry.cpp` 负责已登记资源及 native projection，`core/uma/uma_buffer_refresh_tables.cpp::TryRefreshTableUmaBuffersFromSummaryImpl` 多次检查全局 BufferMutationEpoch，`core/uma/uma_buffer_refresh_state.cpp:671–732::CollectBatchForLists` 在提交阶段再查询列表桶与代次，`descriptors/descriptor_mirror_stores.cpp::CollectDirectBufferSrvViewsForFrame` 每个新 frameKey 仍重建活跃视图枚举。最新 C03 的源/目标均无 registry token、源为 XMem 的 16KiB copy 是实际覆盖缺口（运行时审计 §3.1）。这些模块对合法区间、数据来源及生命周期需共享同一份证明；不以故障次数或单次全局代次失效直接推定所有模块均存在错误。

**目标合同（复用现有实现，非新管理器）**：

| 层次与唯一职责 | 发布/消费边界 |
| --- | --- |
| XMem | 发布有序 guest VA、物理 section/PFN、区间 offset/length、映射代次与布局租约；包括无原生注册的合法区间、空洞及别名。 |
| Resource Registry / backing | 解析原生投影、逻辑窗口与 backing 生命周期，按区间区分 CPU 权威、GPU 权威、混合或未知，引用已有 GPU write ownership 与 fence 记录；没有资源 token 时仍允许表达已证实的物理区间，不隐式制造全量 native backing。 |
| Descriptor / PCSH | 发布当前槽位的 view 语义、访问范围/类别、结构代次及动态未知项；下游只读取相关区间。 |
| CommandList | 将同源访问摘要、绑定租约、实际读写区间及顺序边界随录制代次封存；空计划同样带可复验的负依赖，Reset、前缀拆分、Bundle 与闭合重放不得丢失记录。 |
| Queue / UMA / retirement | 以现有 prologue、GPU 写记录与 publication 执行动态同步、合并可兼容的区间并保活至相应 fence；在最后必要边界校验身份和未发布数据，避免每个消费者分别重做结构扫描。 |

**迁移方式**：先在已有 Registry/lease/summary 数据结构及 C03 区间解析入口形成一致的物理身份和所有权证明，按 §3.2 拆分局部结构变更与动态数据变更；以现有 TableResourceAccessSummary、OptResolvedTableInfo、SubmissionUmaPlan 和 QueueSubmissionPacket 为载体，逐步打通 Graphics、Compute、Indirect、Copy、HWRT 的共同消费路径，先选一条真实热点做端到端 A/B。未注册但完整映射、部分覆盖、重叠别名、纹理布局以及未知/动态 Shader 访问仍走正确的精确解析/保守回退。将结构活跃集增量更新和上传完成证明分离，不能按 frameKey 预先宣告 GPU 数据已就绪（§3.8.2）。已被新合同替代的重复扫描、全局失效和保活表在回归后删除。参考 LARP `38636f3d` 的 `regions.rs::OwnedIndex/OwnedFast` 区间查询以及 `copyback/readbacks.rs::Writes/copies` 按对象及区间归并；BoxPCXS 保留自身 PFN、布局租约与多 DLL ABI，不照搬数据结构。

**验收与停线**：逐步覆盖 C03 未登记/单端登记/混合区间、跨物理别名、CPU 无通知写、同 VA PFN remap、GPU 写后读取、前缀/后缀、反序提交、跨队列、闭合重放及 in-flight 资源退休的实际 GPU byte/pixel 对照。以相同流式阶段和工作量的每 Draw/Dispatch 解析次数、实际枚举槽数、重复 lock/QI/AddRef、按身份的刷新/上传/读回字节、结构失效原因、Queue 等待墙钟、P95/P99 和驻留峰值验收；合成 Strict 与真实截图/固定镜头读回同为门禁。不能只因命中率升高、全部预热或单测通过关闭问题。禁止新建平行全局 registry、普遍强制所有资源 materialize、移除未证明的同步或给正常热路径叠加新的全量验证。

### 3.9 执行顺序与停线条件

| 优先级 | 开发方向 | 准入与交付 |
| --- | --- | --- |
| **P0（稳定与画面）** | Device Hang、跨 VA 共享纹理无通知 COW、动态 TLAS 尾槽、手机离屏 UI 与 R137 | 按[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1 单变量定位，保留原实际 Draw/Dispatch 与 GPU 像素/byte 证据。新 HWRT 实机仍有红点和挂起，避免扩大几何快照成本直至完成归因。 |
| **P0（物理资源与执行数据流）** | §3.8.4 统一资源访问合同，§3.2/§3.8.2 录制期同源访问计划；先收口 C03 的未登记物理区间 | 逐步替代重复解析与广域失效，真实 byte/pixel、跨队列和闭合重放通过，以每次 Draw/Dispatch 的 CPU 成本验收。 |
| **P0（GPU 供给）** | §3.8.1 Held Queue 生产端分类、合法 native 写入及提交切分 | 以相同工作量降低可消除的等待，保留未知生产者防死锁、CPU 可见性和实际 producer 顺序。 |
| **P0/P1（UI 及长尾）** | §3.4(1) 静止 UI 描述符租约跨帧复用；§3.5 A06 普通维护退出帧关键路径 | 静止且绑定不变的菜单每帧新租约趋近 0，`allocs/Present`、原生 CopyDescriptors 次数及 P95/P99 下降；常规维护预算与真实紧急回收分开。 |
| **P0/P1（每次 Dispatch CPU 成本）** | §3.2 未决槽回退成本、结构与数据代次、统计聚合、§3.8.2 Bindless 增量集合和表读取、§3.4(2–3) Root 模板/Shadow 池 | 以摘要命中率、每次扫描及分配次数、`udResolve/tblUma/bindlessUma/mirrorSync/postShd` 下降验收；不得以遗漏合法槽、全局失效或跳过脏写代替优化。 |
| **P1（剩余运行热路径）** | §3.3 空代次快跳与桶回收；§3.5 A06 子步骤、§3.7 自重叠剪枝、租约临时空间及 HWRT 子分配；§3.8.3 离屏同步证明和几何解析复用 | 优先删除重复调用/状态，GPU readback、跨队列退休、资源记账一致；原有诊断保留必要采样且正常关闭路径无新增成本。 |
| **P2（启动、编译、外围结构）** | §3.7 PSO 小分片及[系统审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md) 的编译耦合和启动优化 | 独立验证启动/编译指标，不占用帧率主线优先级；已通过预热的实机以真实 3D/菜单帧耗时为目标。 |

任一改动若引起资源身份误复用、GPU byte/像素退化、`rec_fail/close_fail > 0`、lease/Fence 提前释放或设备移除，立即停止扩大并回退隔离。所有构建、转译与预热并发合计严禁超过主机物理核心的一半（8 核）。
