# BoxPCXS D3D12 架构优化报告

> **基线：** `main@f92b3cf`（2026-12-11；实机性能以各会话的实际 DLL/Shader Pack 版本为准）。维护现役 D3D12 架构的性能瓶颈、热路径冗余收敛及可验证设计；[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) 单独维护渲染/流式正确性，[宽派发](WIDE_DISPATCH_PLAN_20261209.md) 单独维护跨仓 ABI，[系统架构审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md) 单独维护非 D3D12 跨仓边界，四份文档零重复登记。已完成事项均已移除，历史实施记录见 Git。外部参考对照严格限于 GDKX/D3D12 行为契约与独立架构设计。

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

### 3.2 A02/R128：摘要计划命中率与结构/脏写代次分离约束

- **最新实测缺口**：`play_performance_20261211_015652_130` 中 `uma_buffer_refresh` 记录 `calls = 21,207,469`、`tbl(scans=254,693, bufSrvs=1,793,790)`、`sum(fb=254,693[unres=253,809])`、**`sumPlan(hit=29,549 vs miss=1,399,988)`（97.9% 未命中）**、`tokI(hit=1,261,127 vs miss=1,669,586)`。
- **重开与收敛边界**：
  1. 针对 `unres=253,809` 导致的逐槽回退，按 pending raw、动态槽、投影失败、映射失效和未证实的描述符内容分别归因；`6ce1e2b` 后完整有效表范围已分批刷新，512 槽仅为临时批容量，禁止恢复旧的 256/512 总扫描截断。稳定表优先复用已有 `TableResourceAccessSummary`/lease，完整摘要直接消费，无证明的后缀正常扫描；以同工作量 `sumPlan` 命中率、未决原因、`udResolve`/`tblUma`/`mirrorSync` 自用耗时及尾槽 GPU byte readback 验收。
  2. `core/binding/binding_root_tables.cpp`、`core/d3d12_xs_cmdlist_translated_gfx.cpp`、`core/cmdlist/cmdlist_side_state.cpp` 与 `descriptors/descriptor_tables.cpp` 共同消费 `BufferMutationEpoch`。仅在同工作量实测证明将“稳定结构绑定代次”与“动态数据脏写/GPU 所有权代次”分离有显著 CPU 净收益时，按六项不变量实施：固化 registry token/窗口/PFN 身份、结构代次仅在登记/注销/重绑/remap 推进、绝不跳过 dirty/GPU ownership 检查、显式覆盖 `UnregisteredAtCapture` 空计划转已登记负依赖、未知/lazy 保守回退全局代次、不新增另一套全局强引用资源表，并通过交叉区间/remap/多队列 replay 的真实 GPU byte oracle。

### 3.3 UMA TLS 列表绑定缓存、提交期延迟登记快跳与多余 COM QI 收敛

`play_performance_20261211_015652_130` 实测 `listCache(invalid=0/132,279, miss=2,373,625, ins=2,373,329, evict=28,255)`、`defReg(recFail=0, mism=61,706)`，以下三项为待验证的 CPU 热路径收敛，须保留列表重放、资源所有权与代次不变量：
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
   - **源码证据**：当前 `core/d3d12_xs_cmdlist_binding.cpp::TryRecordTranslatedComputeOptimized` 的 `maybeRefreshTableUma`（`:774–800`）在摘要完整且 `!hasTextureSrvOrUav` 时仍读取 `TextureMutationEpoch()` 并调用 `IsAccessSummaryTextureSourceCurrent`，还前后读取 mirror 代次；`descriptors/descriptor_tables.cpp::IsAccessSummaryTextureSourceCurrent` 是纹理来源证明入口。
   - **设计与验收**：纯 Buffer/CBV 表的无纹理证明应只依赖完整覆盖、当前 lease/镜像内容及必要映射代次，直接复用 `verifiedDirectMirrorEpoch_` 与 `IsAccessSummaryMirrorCurrent` 的等价证明。避免任意纹理登记使纯缓冲计划失配；实际 Buffer 脏写/GPU 所有权刷新仍需执行。回归覆盖无关纹理变更不失效、同槽换成纹理必须失效、lazy 与 remap 回退，并比较 `sumSrcRej`、摘要命中率及 `tblUma` 自用时间。
3. **[P1] `BoundedRootViewListCache` 跨租约 CPU Staging 模板持久化（`rootSrvCache` 未命中率 88.3%：`127,178 hit / 959,120 miss`）**：
   - **源码证据**：`d3d12_xs/core/translated_gfx/translated_gfx_caches.cpp:210–345`、`d3d12_xs/descriptors/descriptor_raw_views.cpp:75–252`。
   - **问题与设计**：`BoundedRootViewListCache` 仅绑定单个 `(list, recordingGeneration)`，列表 `Reset` 或双列表交替录制即清空，且租约退役后需在 `Bridge::mutex_` 下重调原生 `CreateShaderResourceView`/`CreateUnorderedAccessView`。在 `ScarlettDescriptorBridge` 增设随原生资源销毁侧车自动失效的有界根视图 CPU staging 模板缓存（覆盖主堆与 `RawTwin` 双描述符），新租约仅做 `CopyDescriptorsSimple`。
4. **[P1] R140 `UnalignedRawBufferShadowPool` `48 MiB` 分配悬崖与 `OverflowDescriptorCache` 紧凑化**：
   - **源码证据**：`d3d12_xs/scarlett_descriptor_bridge.h:4381–4406, 4708–4865, 5681–5741`。
   - **问题与设计**：`UnalignedRawBufferShadowPool` 仍硬编码遗留的 `kMaxTotalBytes = 48 MiB` 上限（`:4708`），在 7.2 GB 实机负载下活跃 `ComPtr` shadow 一旦超 48 MiB，每次请求都会排他锁住全部 16 个分片尝试驱逐失败、回退无缓存 WDDM `CreateCommittedResource` 并在 `:4858` 拒绝入池缓存（`_003` 中 `postShd = 17.24s / 418,210`、`uavShadow = 6.26s`）；需以现有物理账户、fence 退休和空闲回收替代固定 48 MiB 缓存准入悬崖：活跃租约不参与无效驱逐，不在每次超水位分配时重复锁遍全部分片，优先复用已退休且匹配的 backing；过载仍受真实显存预算及分配失败路径约束。以 48 MiB 上下的相同工作量对照 `postShd`/`uavShadow`、原生资源创建次数、锁等待、峰值显存与 GPU 回读，确认无新的预算抖动。`OverflowDescriptorCache`（16.5 MiB）仅在热路径稳定后评估紧凑化。

### 3.5 A06：`Present` 同步显存维护分片节流与多账户物理记账残余

- **最新实测问题（前端菜单/切场 `5–12 FPS` 与百毫秒卡顿直接来源）**：`7c764ba` 已合入静止菜单门控、Root 冷热裁剪与零页指数退避（`play_performance_20261211_015652_130` 中 `streaming_recheck_telemetry` 锁持有仅 `83.4ms + 11.3ms / 578s`，已非瓶颈），但 **`a06_maint_pass` 在 `Present` 同步路径仍耗时 `31.90s`（`2,443` 次，单次最高阻塞 `maxUs = 398.9ms`）**，在 `479.1..512.8s` 退回菜单及进场流式期集中触发 `443` 次 `keptTrim`（驱逐 `878.8 MB`）与 `50,668` 次纹理失效，且 `srvTexMB` 在 `2,496 MB` 附近出现反复驱逐重传抖动。
- **可执行设计与物理记账残余（H04/P08/H04b）**：
  1. `MaybeRunPresentSmoothVramMaintenance`（`core/uma/uma_budget_trim.cpp`）仍在 Present 同步路径；`hwrt_real_geometry_20261211/game` 的 `a06_maint_pass` 仍为 1,419 次、16.42s、单次最大 189.355ms。复用现有维护/退休游标，将常规维护切成有界工作量与时间片（初始目标 1.5–2.0ms/Present，在下一项可中断操作前检查时间；不可中断的 driver 调用单列耗时），余量留待后续帧，真实分配失败或紧急预算压力仍保留回收路径。先消除重复扫描、同资源反复裁剪和重上传，不再建立一套独立预算/维护调度器。按相同切场和暂停菜单 A/B 验收维护 P95/P99/最大耗时、每帧扫描量、回收字节、重上传次数及驻留峰值；必要时核查历史 `479..513s` 退回菜单时 38,014 次失效。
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

#### 3.8.1 [P0] 延迟写回与等待关键路径

历史插桩暂停菜单 Held Queue 为 31.6–38.6ms/Present；整次 416.76s 会话累计 919 次等待、80.85s。精确已提交 title fence 已有原生退休 marker 快路，但 `queue_async_sync.cpp::GpuValueSyncHub::CheckValueWait`（:553–569）对未完成且具有 `publicationStatus` 的 producer 仍返回 S_FALSE。异常清理路径合并不改变这条正常提交路径。

- **设计**：在现有 producer 索引与 `QueueWritebackTimeline` 中分别保留已提交的 GPU 生产者 marker 和 CPU publication 状态；仅对已证明满足比较值、生产者原生信号已提交且消费者后续 GPU 读依赖不需要 CPU 回写的 wait 下发原生 GPU Wait。CPU 可见 Signal、CompletionAddress、读回及错误传播继续遵守 publication 顺序。未知 future producer、非单调/共享/多生产者 fence、不完整写入证明继续进入现有调度路径。禁止为优化再造一套全局队列或 fence 缓存，禁止将尚未提交的生产者变成原生 Wait 造成 `CrossQueueWriteSerializer` 环路。
- **验收**：用已有诊断区分 GPU 已提交但未完成、CPU 发布等待、未知生产者、排空和 Present 五类等待，按单位 Present/Dispatch 比较等待次数与自用耗时；静止暂停菜单优先压低 31.6–38.6ms 的等待热点，3D 同工作量比较 GPU active、帧间隔和 fence lag。保留 wait-before-signal、不可读地址、CPU publication 失败、设备移除、回退及跨队列写回测试，不能通过提前发布、减少实际工作或放宽 TDR 达标。

#### 3.8.2 [P0] Bindless UMA 活跃视图与 Dispatch 表读取

- **Bindless 范围**：`descriptors/descriptor_mirror_stores.cpp::CollectDirectBufferSrvViewsForFrame`（:3614–3664）仍在每个新 frameKey 强制 full sweep；活动位图只跳过空分片，活跃 stripe 内所有 view 及 UAV/raw-twin shadow map 仍需枚举。历史暂停菜单 Bindless UMA 13.4–14.6ms/Present。利用既有 dirty slot journal 与 heap 的活跃候选状态，在描述符写入/删除、shadow 发布、资源退役及 PFN remap 时更新区间，稳定结构复用已合并访问集；动态数据更新独立通过现有写观察/ownership 证明处理，不能因描述符不变而跳过刷新。dirty 溢出、映射不确定或 frameKey 缺失保留完整枚举。先比较活跃槽、全扫、区间去重及刷新耗时，再决定是否需要额外状态；优先复用已有表与代次，避免维护第二份全局镜像。
- **Dispatch 表**：`core/d3d12_xs_cmdlist_binding.cpp::TryRecordTranslatedComputeOptimized` 已用 `OptResolvedTableInfo::preparedAccess`/lease 记录已完成的访问类别，重复 root slot 只准备未覆盖类别；`RefreshComputeTableUmaBuffersSmart` 已优先消费完整摘要。剩余是 UserData 解析、物化、UMA/texture 刷新及 UAV alias/write range 在同一提交内复用同源访问集，避免在不同子阶段重新解码相同 token 或重建已证实的资源区间。物化修改镜像后仅重验受影响范围；未证明的后缀继续按全范围分批处理。禁止用较小窗口或经验表长度缩减实际访问。
- **验收**：固定 3D 工作量及静止菜单场景，按每次 Dispatch 的表解析/Token 读取/视图准备次数、`udResolve`、`tblUma`、`bindlessUma` 和 `mirrorSync` 分别测量；旧插桩中 `udResolve=27.90s`、`tblUma=7.08s`、`bindlessUma=11.00s`、`mirrorSync=21.80s`，只作归因基线。用 GPU readback 覆盖重复根槽不同访问类别、直接堆/租约、超过 1024 的尾槽、无重新绑定的 CPU 更新与混合读写。

#### 3.8.3 热路径过滤、范围证明与重复门控收敛
1. **[P0] 按纹理形状猜测离屏烘焙同步**：`d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp:779–904, 1883–1890, 2434–2439, 4037–4053`（`IsOffscreenTextureBakeDraw` / `FindDepthlessOffscreenBakeRtv`）与 `descriptors/descriptor_pending_commit.cpp:1107–1192, 1269–1359` 依赖 RT 尺寸/格式白名单、16:9/方形比例及表长 `<=64` 启发式决定是否同步刷出延迟纹理；需将必需同步收敛至真实有效读取槽、描述符内容代次与 backing readiness，启发式与时间预算仅控制后台预取。
2. **[P1/P2] GDKX 枚举/掩码与根常量边界**：`scarlett_compute_binding.h` 已在 `994f3d5` 升级为 64 位 `writtenMask` 逐字跟踪；保留 128 槽 title stage 对 64 槽 `stagedConstantsDirty_` 的下标守卫（`compute_recording.cpp:484–493`），并继续按本仓 GDKX 头核对 `D3D12XBOX_WAIT_FLAGS`（`cmdlist_barriers_queries.cpp:1271`、`queue_async_sync.cpp:534`）、`D3D12XBOX_EXECUTE_FLAGS`（`queue_async_sync.cpp:1512`、`queue_exec_present.cpp:2218, 4785`，两套枚举域严禁混并）及 `D3D12_BARRIER_LAYOUT` 双重转换（`cmdlist_barriers_queries.cpp:3330–3339`）。

3. **[P1] 真实顶点读取的重复几何解析。** `ray_query.rs::load_rq_triangle_vertex` 在各个受保护的顶点读取内重新取得实例、几何和基元索引，并重新创建 geometry SRV 句柄。六条真实 HWRT 样本均生成了多次相同 committed query 的索引获取。可在同一命中状态和支配范围内合并三角形地址解析。候选继续推进、命中提交或控制流合并时需重新建立证明。样本 `0683b22a46bf` 的命中选择值只可能为 0 或 8，其低三位恒为 0。结合保留的三角顶点顺序，已能证明部分动态偏移只取 0、12、24 字节。先把该来源和有限取值传给发射端，再移除重复比较。验收包括六条真实 DXIL 及候选、已提交路径的 GPU 顶点读回。

### 3.9 执行顺序与停线条件

| 优先级 | 开发方向 | 准入与交付 |
| --- | --- | --- |
| **P0（稳定与画面）** | Device Hang、跨 VA 共享纹理无通知 COW、动态 TLAS 尾槽、手机离屏 UI 与 R137 | 按[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1 单变量定位，保留原实际 Draw/Dispatch 与 GPU 像素/byte 证据。新 HWRT 实机仍有红点和挂起，避免扩大几何快照成本直至完成归因。 |
| **P0（GPU 供给）** | §3.8.1 GPU producer 与 CPU publication 分离 | 优先降低可归因的 Held Queue 等待，真实 3D 同负载 GPU 供给/帧耗时改善；保留 future producer 防死锁及 CPU 可见顺序。 |
| **P0（UI 及长尾）** | §3.4(1) 静止 UI 描述符租约跨帧复用；§3.5 A06 常规维护分片 | 静止且绑定不变的菜单每帧新租约趋近 0，`allocs/Present`、原生 CopyDescriptors 次数及 P95/P99 下降；常规维护预算与真实紧急回收分开。 |
| **P0/P1（每次 Dispatch CPU 成本）** | §3.2 摘要结构代次与数据代次、§3.8.2 Bindless 增量集合和表读取、§3.4(2–4) 纯 Buffer 快路/Root 模板/Shadow 池 | 以摘要命中率、每次扫描及分配次数、`udResolve/tblUma/bindlessUma/mirrorSync/postShd` 下降验收；不得以遗漏合法槽、全局失效或跳过脏写代替优化。 |
| **P1（剩余运行热路径）** | §3.3 原地 Reset、空代次快跳及原生对象直通；§3.7 自重叠剪枝、租约临时空间及 HWRT 子分配；§3.8.3 离屏同步证明和几何解析复用 | 优先删除重复调用/状态，GPU readback、跨队列退休、资源记账一致；原有诊断保留必要采样且正常关闭路径无新增成本。 |
| **P2（启动、编译、外围结构）** | §3.7 PSO 小分片及[系统审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md) 的编译耦合和启动优化 | 独立验证启动/编译指标，不占用帧率主线优先级；已通过预热的实机以真实 3D/菜单帧耗时为目标。 |

任一改动若引起资源身份误复用、GPU byte/像素退化、`rec_fail/close_fail > 0`、lease/Fence 提前释放或设备移除，立即停止扩大并回退隔离。所有构建、转译与预热并发合计严禁超过主机物理核心的一半（8 核）。
