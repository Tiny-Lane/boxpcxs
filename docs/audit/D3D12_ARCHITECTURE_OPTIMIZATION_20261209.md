# BoxPCXS D3D12 架构优化报告

> **基线：** `main@7c764ba`（2026-12-11，预算子系统删除与跨仓清理后复核）。维护现役架构的性能瓶颈、仍有价值的冗余收敛及可验证设计；[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) 单独维护正确性，[宽派发](WIDE_DISPATCH_PLAN_20261209.md) 单独维护跨仓 ABI，[系统架构审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md) 单独维护非 D3D12 的跨仓边界，本文与其零重复登记。已完成或否决的实施记录留在 Git 历史。本文按现有运行回执和源码复核重新确定开发范围，不将旧版完整路线数据当作当前版本性能。

## 1. 先保护什么

- 保持描述符内容代次、PFN/映射代次、录制租约与提交后的 fence 可见性；C10 延迟登记容量矩阵及 R137 图形真实动态索引仍待专项验收。
- 维持现有 Queue/Descriptor/UMA 分工；优先让每层消费上游已验证的计划和身份，避免跨层增加另一个全局缓存、重复统计或 ABI。真实生产者依赖、独立 GPU 数据 oracle 与失败路径必须保留。
- 同版本真实 GPU/XMem/SDK Strict、实际 Present、同场景像素和 readback 为准入条件；不同版本、无 Present 或未知源码身份的历史数字只作定位参考。

## 2. 对照和实施顺序

1. **同条件留基线。** 留源码提交与 dirty diff、DLL/XMem 哈希、适配器/驱动、Shader Pack、预热冷热、分辨率、FSR、帧数、真实 Present 数、工作量和日志位置；先作同版本 A/A 检查抖动，再逐方向 A/B。冷、热分开，不把测试门禁、运行时 Demo 和游戏场景的时长混算。
2. **先验正确性，再决定是否实施。** 保护描述符租约及查询堆保活契约，补 C10 容量与其余仍开放的专项验证；使用相同 Draw/Dispatch、像素、GPU readback、错误码和 fence oracle。registry/ABI/ownership 改造不捆绑提交。
3. **看分位与尾部。** 记录 CPU/GPU frame time、P50/P95/P99、最慢帧、驻留峰值、创建数、等待空隙；报告绝对时间、样本数、版本和波动。不把 native PC、跨 DLL、未知源码身份或无 Present 的时间与真正同版本配对合成提升百分比。
4. **准入。** 定向 oracle 和真实 GPU/XMem/SDK Strict 同版本通过，最终场景像素或 byte oracle 不退化，并保留未触达的失败/平台边界。独立业务场景仍需专用回执；如覆盖范围不足，只记录静态收益或待测，而非宣称关闭。

## 3. 资源架构的剩余优化

### 3.1 性能依据与实施范围

证据分为不同工作负载，禁止混合计算提升率。最新完整路线为下表首项：

| 证据 | 实际结果 | 使用边界 |
| --- | --- | --- |
| `vicebox/runner/build/verify_verify_budgetdel_20261210_002`，末次遥测 596.85 秒，无调试器、`trace_enabled=0`、`phase_profile_enabled=0`，`rec_fail=0, close_fail=0` | 5763 次 Present，679 个真实 3D 帧，P50/P95/P99=702.61/1183.10/1592.29 ms（均值 736.75 ms）；675 个 GPU 时间戳样本，帧跨度均值 738.98 ms，活跃区间均值 262.82 ms，busy=35.6%；完整捕获流式段 `planAttr`、`descriptor_pool_telemetry`、`a06_maint_pass` 与 `hwrt_telemetry` | 预算子系统删除后的最新 Release 全路线计数、分位帧时与缓存命中率主基线。因 `phase_profile_enabled=0`，子阶段耗时（`0.00ms`）为未采集，子阶段时间占比仍结合下述 `_003` 插桩回执定位。 |
| `vicebox/runner/build/verify_architecture_20261210_221520_408`（`session/verify_final_once` 600 秒纯 UI 菜单 + `session/verify_after_input_fix` 158 秒实机，`boxpcxs@a806ddb`） | 纯 UI 菜单 31425 次 Present（`maxLag=0`）：`a06_maint_pass` 累计 53.16 秒、`reservedStreamRechecks=208,626`、`descriptor_pool` 分配 387,310 次且 `activeShareHits=0`；`verify_after_input_fix` 在旧版调试守护与 `trace_enabled=1` 同时启用时记录到 `.psolib` 缓存加载耗 233.70 秒（`menu_prewarm=52.69s` vs Release `5.06s`） | `verify_final_once` 用于隔离纯 2D UI 菜单维护节流与描述符复用缺陷；`verify_after_input_fix` 涉及多个观测变量，不能和 Release 基线混算帧率，也不能仅凭两次运行拆分调试堆与 Trace 的影响。 |
| `vicebox/runner/build/verify_phaseprof_20261210_003`，末次遥测 416.76 秒，`phase_profile_enabled=1`，按测试时限退出（1460） | 4141 次 Present，303 个真实 3D 帧，P50/P95/P99=1077.68/1641.24/2162.90 ms；297 个 GPU 时间戳样本，帧跨度均值 1056.35 ms，活跃区间均值 418.80 ms，busy=39.6%；暂停菜单的稳定采样窗口 10.27–15.30 FPS，较轻 3D 窗口约 1.76 FPS，复杂窗口约 0.81–0.86 FPS | 子阶段自用时间（`phase_profile=1`）归因主证据。按 `input_timeline.json` 与 `telemetry_timeline.jsonl` 的唯一 flush 采样、实际 3D 计数增量划分；不能与无插桩 Release 运行直接计算加速比。 |
| `xbox-voxel-demo-runner/results/20261210-131041-571/report.md`、`20261210-131057-521/report.md`，Runtime `209b685`，DLL SHA256 前缀 `1f6ea37e2fdef6b6`，Performance/XSS/960x540、60 帧、无 Present | uma-tiled 原生/Box 热中位 0.464/0.888 ms；descriptor-churn 原生/Box 热中位 0.589/3.059 ms，Box 热 record/submit 平均 2.139/1.122 ms，descriptor update 1.026 ms，GPU exec 0.769 ms；各运行 exit 0、校验错误 0 | 相同演示模式内定位兼容成本；原生/Box 差距不是版本 A/B。阶段平均可能包含嵌套或等待、统计窗口不同，不可直接相加或换算为游戏 FPS。 |

**计时先决条件：** `telemetry_meta` 中 `phase_profile_enabled=0` 的运行，其 Compute、Exec 子阶段与部分等待的 `0.00ms` 是未采集计时，不能作为低成本否决证据；真实计数、独立 GPU timestamp 和 `a06_maint_pass` 自身计时仍按各自合同使用。归因运行开启 `PC_COMPAT_D3D12_PHASE_PROFILE=1`；性能验收必须使用无调试器、`trace_enabled=0`、`phase_profile_enabled=0` 的 Release 运行。流式段完整 `planAttr` 已在 `verify_verify_budgetdel_20261210_002`（679 帧）完整采回，据此指导 §3.2、§3.3 与 §3.6 的边界收敛。

当前首要开发方向为：裁决室内间接光噪点及角色脸部纹理串用（见运行时审计 §1）。不要把累计操作计数当作同等数量的多余操作。

**结构重构重开条件：** A01 描述符决策的大范围重构、A04/A05 纹理扫描/owner 索引、A07 PSO LRU、A09 Present 视图、A08 测试调度暂不扩大。A03 仅重开已量化的 Present 前 Held Queue 排空、其真实 producer 和发布关键路径，不恢复全面队列重构；Descriptor/Compute 仅优化 §3.8 中实测热点。已有证据支持暂缓：60 帧演示根表/提交镜像扫描为零、纹理复查持锁约 91 ms / 207 s 且全匹配、预热后管线库 3640 命中/0 未命中、普通 Present 的 HDR overlay 创建为零。旧游戏中未开启 phase profile 的 0.00ms 不参与低成本判定；重新开启计时后，若实际路径有显著 CPU 自用时间、锁竞争或 GPU 供给间隙，可针对真实热点重开，而非恢复此前否决的整套架构改造。A08 仅在可量化的队头空槽出现时调整。

### 3.2 A02/R128：摘要代次和验证条件

以现行 `sum`、`sumPlan`、`listCache`、`defReg` 和 `tokI` 采样同路线。比较稳定代次的实际摘要命中、逐槽回退和合并区间写入，控制 Draw/Dispatch/Indirect 数量。历史低命中缓存中的向量逻辑跨度总和不可换算为实际内存流量。确知纹理、显式 NULL 与维度未决的 raw token 继续采用不同证明路径。跨代次验证保留真实 GPU 字节和 ABA 断言。

**后续局部代次重开准入约束（保留）：**
- `core/binding/binding_root_tables.cpp:596–784`、`core/d3d12_xs_cmdlist_translated_gfx.cpp:536–649`、`core/cmdlist/cmdlist_side_state.cpp:5618–5680,6113–6162,6998,7621,9040–9059` 与 `descriptors/descriptor_tables.cpp:1856,1871,3214–3222` 各自消费 `BufferMutationEpoch` 的一致性窗口。未来仅在同工作量测量证明“稳定结构绑定代次”与“动态数据脏写/GPU 所有权代次”分离具有明确 CPU 净收益时，才按以下六项不变量重开：1) 固化 registry 实例、唯一 token、逻辑窗口/native origin 与 XMem PFN 映射身份；2) 结构绑定代次仅在登记/注销/重绑定/remap 时推进，绝不跳过 dirty/GPU ownership 检查；3) 显式覆盖 `UnregisteredAtCapture` 空计划转已登记的负依赖；4) 未知/pending/lazy 依赖保守回退全局代次；5) 不新增另一套全局强引用资源表；6) 覆盖交叉区间、同 VA 重映射、lazy 首次物化、多队列 ownership 与 replay 的真实 GPU byte oracle。

### 3.3 UMA TLS 列表绑定缓存、提交期延迟登记快跳与多余 COM QI 收敛

同路线优先复核列表推进、提交期旧代次桶快跳与已解包资源直通。
1. **[P1] `CmdListBindingCache` 同列表 `Reset` 原地推进与无关结构代次失效（`listCache miss=6.80M, evict=54,965`、`lb=0/237,131`）：**
   - **源码证据：** `d3d12_xs/core/uma/uma_buffer_refresh_internal.h`（`CmdListBindingCache::AcquireListSlot`）、`d3d12_xs/scarlett_resource_registry.h:403–406`、`d3d12_xs/core/device/scarlett_resource_registry.cpp:222,233,251`。
   - **问题与设计：** `AcquireListSlot` 在同一 `ScarlettCommandList` 经 `Reset`（`recordingGeneration` 递增）后按 `lists[nextVictim++ & 3]` 轮转分配新槽并驱逐其余活跃列表槽（`evict=54,965`）；同时 `ScarlettResourceAddressRegistry` 任意 Buffer 登记/注销/重绑定都会推进全局 `BufferMutationEpoch`，导致 `CmdListBindingCache` 中 `bindingToken != 0` 的无关条目整批失效（`lb=0/237,131`）。在 `AcquireListSlot` 中优先原地复用同 `(device, listKey, listIdentity)` 槽位更新 `bucketGen`；全局 `BufferMutationEpoch` 分离仅在 §3.2 六项准入不变量满足且实测有净收益时推进。
2. **[P1] 提交期 `ListDeferredRefRegistry::CollectBatchForLists` 旧代次空桶快跳（`defReg mism=122,366`）：**
   - **源码证据：** `d3d12_xs/core/uma/uma_buffer_refresh_state.cpp:640–696`。
   - **问题与设计：** `defReg mism` 发生在 `ExecuteCommandLists` 提交期 `CollectBatchForLists`：曾在旧代次 `G_old` 记录过延迟项的 `ScarlettCommandList` 在 `Reset` 进入 `G_new` 后若本代次未记录任何延迟引用或延迟 GPU 写，提交时仍加分片锁与桶锁查找残留的 `G_old` 桶并因 `bucket->listGeneration != req.listGeneration` 计入 `122,366` 次 `mism`。在 `ScarlettCommandList` 维护本录制代次标记（`Reset` 清零，**登记延迟 UMA 引用及所有 `RecordListDeferredGpu*Write*` 路径均须置位**）；提交收集前若该标记为 `false` 直接跳过分片锁查询，严禁遗漏仅含延迟 GPU UAV 写的列表。
3. **[P1] 消除 `RefreshUmaBufferRange` 1,360 万次冗余 `UnwrapScarlettNativeResource` COM `QueryInterface`：**
   - **源码证据：** `d3d12_xs/core/uma/uma_buffer_refresh.cpp:4669,4814–4832`、`common/scarlett_native_unwrap.h:136–204`。
   - **问题与设计：** 生产调用方传入 `RefreshUmaBufferRange` 的资源指针均来自 `ScarlettResourceAddressRegistry` / 镜像快照的已解包原生 `ID3D12Resource*`，但每次 `CmdListBindingCache` 未命中（`6,797,372` 次）仍无条件调 `UnwrapScarlettNativeResource`（内部触发 2 次 `QueryInterface` + `AddRef/Release`，累计约 `1,360` 万次虚调用）。拆分内部已解包直通入口 `RefreshUnwrappedUmaBufferRange`（Debug 下断言非包装对象），保留外部 `RefreshUmaBufferRange` 的解包兼容单测。
   - **验收条件：** P02、C10（含 >1024 活跃列表与双队列并发 replay）及全门禁通过，`evict`、`defReg mism` 与 `Unwrap` 虚调用显著收敛。

### 3.4 UI 描述符租约、纹理摘要与根视图缓存

1. **[P0 性能热点] UI 菜单（`maxLag=0`）`DescriptorBindingPlanCache::PlanEntry` 已退役单帧租约保活复用：**
   - **源码证据：** `d3d12_xs/descriptors/descriptor_tables.cpp:4234–4446`、`d3d12_xs/scarlett_descriptor_bridge.h:878`、`d3d12_xs/descriptors/descriptor_slot_pool.inl:473–529`。
   - **风险与成本：** `verify_final_once` 纯 UI 菜单 31,425 帧中每帧固定分配 12 个描述符表（共 `387,310` 次分配），`activeShareHits=0`。因为 UI 帧 GPU 瞬间执行完毕（`maxLag=0`），上一帧 `DynamicTableLease` 在下一帧录制前已随批次退役析构（`ReleaseLeaseSlice -> UnlinkActiveLease`），`PlanEntry` 虽匹配所有代次仍被迫每帧重走堆分配与 `CopyDescriptorsSimple`。
   - **可执行设计与验收：** 在 `DynamicTablePool` 内提供有界单帧保活隔离区（不与持有池引用的 `DynamicTableLease` 构成循环引用，保活期间槽位维持 `kAllocated` 不退回 `freeRuns_`）；因 `descriptor_tables.cpp:4395–4414` 命中时会向可见堆 `dstVis` 原地覆写内联 CBV，保活租约复用必须严格要求 `inlineCbvDigest`/CBV GPU VA 完全不可变或已证明 fence 独占完成，严禁在 `maxLag` 切换时改写仍在途的可见描述符。验收要求静止 UI 菜单稳定后每帧描述符新分配趋近 `0`，压力排空路径仍可立即回收全部保活块。
2. **[P1 性能修复] 纹理 UMA 摘要三级失配（`sumSrcRej=2,374,108`、`sumFb=266,544`、`revalFb=952,484`、死分支 `vaChk=0`）：**
   - **源码证据：** `d3d12_xs/core/translated_gfx/translated_gfx_caches.cpp:1349–1365,1909–1936,2004,2059–2088`、`d3d12_xs/descriptors/descriptor_tables.cpp:1034–1078,1998–2015`、`d3d12_xs/descriptors/descriptor_mirror_stores.cpp:2917–2965,4050–4083`。
   - **问题与设计：**
     - 纯 Buffer/CBV 表在 `SyncTranslatedTableUmaTextures` 中先调 `IsAccessSummaryTextureSourceCurrent`（当 `TextureMutationEpoch` 推进或 `lease->HasDeferredUmaTex()` 为真时在 `:1045` 直接返回 `false`）计入 `2,374,108` 次 `sumSrcRej` 后才落入 `nonTexHit`：对 `!accessSummary->hasDynamicOrUnresolvedSlot && !accessSummary->hasTextureSrvOrUav` 且 `IsAccessSummaryMirrorCurrent(lease, *accessSummary)` 成立的表直接 O(1) 返回；
     - `descriptor_tables.cpp:2003` 仅在 `liveViewAddressMapped_ != nullptr` 时才采集视图地址，且 `ComputeResourceViewTitleVa`（`descriptor_mirror_stores.cpp:4050–4083`）对所有纹理维度恒返回 `0`，导致 `TextureAccessEntry::titleAddr` 恒为 `0`、触发 `266,544` 次 `sumFb` 并使多 VA 上传源核查 `vaChk=0` 失效：改为在**创建视图时按视图自身绑定的 Guest/代理 `ScarlettResource::TitleAddress()`**（及 `rec->deferredUmaTex.titleAddr`）持久化每视图独立的 `titleAddr`（严禁通过 `ResolveByNative(nativeRes)` 反查，否则在同原生资源多标题 VA 共享时会选错别名并使 `vaChk` 退化为恒真自比）；
     - `TryRevalidateCpuMirrorSrvResource`（`descriptor_mirror_stores.cpp:2946–2964`）仅覆盖 `kCpuMirrorKindSrv` 与 `kCpuMirrorKindLazySrv` 而漏掉流式主流 `kCpuMirrorKindDeferredUmaTex`，导致 `952,484` 次 `revalFb`：补齐 `DeferredUmaTex` 原生资源与映射代次一致性快检。
3. **[P1 性能修复] `BoundedRootViewListCache`（`rootSrvCache` 未命中率 86.7%：`254,716 / 1,656,325`）退役后 CPU staging 模板持久化：**
   - **源码证据：** `d3d12_xs/core/translated_gfx/translated_gfx_caches.cpp:210–345`、`d3d12_xs/descriptors/descriptor_raw_views.cpp:75–252`。
   - **问题与设计：** 现行 `BoundedRootViewListCache` 为仅跟踪单一 `(list, recordingGeneration)` 的 `thread_local` 256 槽缓存（列表 `Reset` 或同线程交替录制双列表即清空），而设备级 `ActiveShareTables::rootSets`（4,096 路）仅索引尚未退役的活跃单槽 `DynamicTableLease`（租约退役 `UnlinkActiveLease` 或非对齐 shadow `:225` 后即需在 `Bridge::mutex_` 下重调原生 `CreateShaderResourceView`/`CreateUnorderedAccessView`）。在 `ScarlettDescriptorBridge` 增设跨租约持久化的有界根视图 CPU staging 模板缓存（覆盖 SRV 与 UAV 及主堆/`RawTwin` 双描述符，随原生资源销毁侧车自动失效），新租约仅执行 `CopyDescriptorsSimple`。
4. **[P2 内存布局] R140 `OverflowDescriptorCache` 紧凑表示（保留）：**
   - `d3d12_xs/scarlett_descriptor_bridge.h:4381–4406,5681–5741`（32,768 槽 × 528 B = 16.5 MiB 静态容量，内嵌 168 B `SlotBufferAccessInfo`，在 `descriptor_tables.cpp:2191,2456,2718,2972,3108` 按值拷贝）。待上述 P0/P1 收敛后按实际有效槽率与拷贝耗时评估公共头部 + 类型化载荷紧凑化，保持 raw twin、counter、typed-null、pending raw、lazy texture 与跨队列租约语义。

### 3.5 A06：物理记账、维护节流与缓冲池残余治理

预算类已整体删除：不存在卡预算、容量上限、压力判据或准入拒绝。统一 maintenance 入口（`d3d12_xs/core/uma/uma_budget_trim.cpp`）仅回收已确认无用的资源——死/未映射 VA 绑定分离、越过 fence 宽限期后排空的 retired 资源、宿主提交告急时的空闲 staging 与内部池、设备重置/分配失败时的显式 purge。各池有不同资源类型、所有者及 fence，不做整体池合并。

同路线验收门槛为 UI 菜单维护 CPU 与流式空页重检下降 80%、流式阶段暂存分配及 P95 Present 无退化、根池冷热分开计数。查阅 `a06_maint_pass`、`uR(ev)` 和实际物理记账，控制采样窗口的 3D 帧数与流式工作量。零页退避必须在映射或数据写入后重新检查，紧急分配失败允许立即回收已经退休的资源。

#### 物理记账及回收合同（保留）

以 `MaybeRunPresentSmoothVramMaintenance`、`PhysicalMemoryAccount` 和 `PlacedUmaTextureHeapPool` 为现行入口。P0 Root 扫池、P1 异步上传轮询、P2 流式重检与稀疏维护、P3 Kept 死 VA 分离、P4/P5 退休排空与紧急 Staging 裁剪、P6 Internal L1 扫池按实际资源状态变更分段；实际释放或分配后重新采样同一 owner 字段。

- **Owner、计费维度与未挂牌分配残余（H04/P08/H04b）：** 父堆打标与扩容/重检仍按 primary account 单例解析（`srv_backing_uma_texture_pools.cpp:945–946,1695`）、Kept 汇总仍按单 resolver 覆写账户（`srv_backing_uma_texture.cpp:203–209`），补同设备双 resolver 对照后收敛为 `(native device, physical account)` 归属。分开逻辑绑定占用、物理 allocation ID、DXGI LOCAL/NON_LOCAL 与宿主 commit（BAR `GPU_UPLOAD` 已由 `LiveTrackedBarUploadBytes` 独立记账）；子放置对象引用父 ID + offset/size 不重复计费，仅全空父堆退还驱动。核对 `descriptor_shadow_pool.cpp:41–87::CreateMappedShaderTableBuffer`（步幅表 `t255/t252` 与视图地址表 `t251`）、`scarlett_writable_buffer_initialization.cpp:231–251::CreateCpuUpload` 与 HDR10 叠加层（`scarlett_present_impl.cpp:1717–1740`）的挂牌归属及可写 backing 迁移并存峰值。

### 3.6 R136：Root VA 强引用生命周期

- **R136 其余层级引用边界（保留）：**
   - `binding_root_tables.cpp:235–379`（`BindingDecisionCache`）与 `d3d12_xs_cmdlist_translated_gfx.cpp:378–485,4323–4333`（`GraphicsRootVaStableCache`，每活跃空闲线程最多保留 64 条强引用直至下次访问/清除/线程退出析构，设备释放推进代次见 `d3d12_xs_device.cpp:248::BumpGraphicsRootVaStableCacheGeneration`）分别缓存路由决策与原生绑定结果，语义不同不强行按名合并；补长期空闲线程与设备析构下的强引用释放验证，不直接将强引用改裸指针。

### 3.7 PSO 回退、HWRT 子分配与 UAV Cross-Alias / 保活热点

1. **PSO 原生解析和诊断日志。** 裸 DXIL 及未匹配 Pack 的条目调用唯一的 `d3d12_xs/compute/dxbc_bitcode_parser.cpp`。只在剖析证明确有后备解析器堆分配热点时优化该扫描器。记录同工作量下的 `LoadPipeline` 分片、缓存阶段和长尾，并复核错误/采样诊断路径中未受 `TraceEnabled()` 门控的零星 `OutputDebugStringA`。
2. **HWRT DEFAULT UAV 分配与调度。** 几何净化和构建 scratch 仍按 build 获取 DEFAULT UAV 租约。若采用批次子分配，按实际 GPU VA 标明几何输入、分区、更新源和外部 postbuild 写入的前后依赖，再合并独立净化阶段；原地 Refit 复用 `HostAsEntry` 预构建尺寸时须补缓存字段并校验几何数量/格式/步幅形状等价。以 DXR Tier 1.1 的批量独立构建、前一 build 结果作为下一 build 输入、原地 Refit 与紧缩回读逐字节验收。
3. **[P1 性能热点] UAV Cross-Alias 多绑定自重叠 `AddRef` 剪枝与录制保活集封存复用：**
   - **源码证据：** `d3d12_xs/core/device/scarlett_resource_registry.cpp:2506–2516`、`d3d12_xs/core/cmdlist/cmdlist_side_state.cpp:5492–5511,8680–8727`、`d3d12_xs/core/queue_state/queue_exec_present.cpp:2378–2416,2699,3077`、`d3d12_xs/core/queue_state/scarlett_command_submission.cpp:565–568`。
   - **实测依据与设计：** `uav_rb_prof` 记录 `aliasRej(t=79 se=446,291 w=3,793,126)`——单绑定资源已通过 `excluded = source` 零引用快跳，但多绑定（`hasOtherBindings == true`）及 XMem 物理别名查询在 `CollectOverlappingBufferAliasesLocked` 中先对全部重叠条目调 `TryFillResolved` 做 `ComPtr` 原子 `AddRef/Release`，随后才在 `ResolveBufferAliasTargets` 因同存储自重叠丢弃 `446,291` 次（`se`）：将该同存储自写排除前移至 `TryFillResolved` 之前。同时将提交预备循环内每列表局部 `std::vector<LeaseScanEntry> leaseScan`（`queue_exec_present.cpp:2699`）并入 `tlExecScratch` 线程局部复用（`transientLeases` 已在 `tlExecScratch` 内复用）；若在 `Close()` 将只读录制对象封存为不可变 `SealedRecordingKeepAlive`（`shared_ptr` 跨 replay/退役共享，省去锁外 `PrepareBatch` `4.76M` 次逐元素去重与 `AddRef`），必须同步覆盖 `AdmitWritableBufferUses` 可写缓冲准入扫描与消费者 fence 等待检查，且严禁将单次提交作用域的 `transientLeases` 或 prologue 上传混入列表封存集。
4. **其余有条件收敛项（保留）：**
   - UMA / Copy / Detile 重复代理查询、`Page Directory`（`fastHeap=1/1 heapFastMiss=2`，当前非热点，维持容量）、描述符探针（NEW-DESC-2 / R06）、查询 Resolve 重复 `ScarlettResource` 范围校验（NEW-Q2-4/6，重复堆属性查询已消除）、普通 Present（`hdrOverlay=0`，不增额外缓存）与流式纹理扫描继续仅在实测耗时成立时按等价合同收敛。

### 3.8 CPU/GPU 热路径与关键路径归因（优先）

当前完整路线存在大量录制和低 GPU 活跃区间比例，CPU/驱动供给、资源准备、GPU 队列依赖、标题自身 CPU 工作、OS/驻留换入等均为待区分原因。先建立实际 3D 帧和提交段的因果链，不以总调用量或低 GPU busy 直接归因。

- **完整场景复测：** 使用可进入真实 3D 的同路线、同输入/镜头、同分辨率/FSR、同驱动与 PSO seed，固定 Shader Pack/DLL/XMem 身份。至少覆盖稳定室内/角色、流式迁移/餐厅及压力区间；分别统计加载、UI 和实际 3D，记录场景完成量、真实帧数及工作量。若运行仍停在加载阶段，该样本仅用于加载分析，优先处理进入 3D 的复现条件，不能关闭性能任务。保留原始日志、命令、构建身份及错误信息。
- **归因运行：** 开启 `PC_COMPAT_D3D12_PHASE_PROFILE=1` 并核对 telemetry_meta；先复用现有 phase_profile、compute_subphase、tbl_uma_prof、uav_rb_prof、phase_profile_exec/detail、retire、a06 与 GPU 时间戳，按同一帧/queue/submit/fence 关联 CPU 录制、提交、资源刷新、等待、驱动调用、GPU 开始/结束与 residency/trim。必要时用现有 GPU profiler、Windows CPU/线程与 GPU 队列跟踪补缺。分别统计 wall、self、锁等待、线程占用、队列空洞和真实 GPU 执行，避免跨线程/嵌套阶段重复计时。未启用的或无样本计时标为未采集，不填 0 成本。诊断配置用于归因；关闭插桩的 Release 同条件至少三次 A/B，用实际 3D P50/P95/P99、工作量和 GPU 输出裁决。
- **Descriptor/Compute 热路径：** 最新 `_003` 末次统计 `computeDispatches=1242924`、`compute=97.78073` 秒，Compute 子阶段 `udResolve=27.90052` 秒、`bindlessUma=11.00310` 秒、`matDirty=7.51016` 秒、`tblUma=7.07825` 秒、`uavShadow=6.25902` 秒、`uavRb=4.77566` 秒、`nativeRec=2.85784` 秒。全管线 `ud_resolve_prof` 的 setup=25.57271 秒、sync=69.58094 秒（mat=68.80613 秒、pend=47.31280 秒为其中不同嵌套口径）、popOther=20.32527 秒；不可与 Compute 专属 udResolve 或彼此相加。中途 ud_xray 记录 pending decode 36.6855 秒/1904146 次、SRV materialization 13.95783 秒；`pend_dec_gap` 的 postShd=17.24139 秒/418210 次，提示需区分 shadow 准备/同步与解码自身，不能将嵌套耗时全当独立热点。`uma_refresh_prof` tblScan=18.70075 秒、hash=8.94806 秒。末次累计 tblRebuild=2223428，lease alloc/release=2471458/2462183，descriptor pool 压力排空为零，不能直接归因容量不足。沿 `descriptor_tables.cpp`、`binding_root_tables.cpp`、`d3d12_xs_cmdlist_binding.cpp`、`translated_gfx_caches.cpp` 及 pending decode/shadow 消费者定位最大 self time；区分合法动态 CBV/RAW/lazy 更新、稳定表重复解析、发布和资源准备。优先一次解析多消费者、有效绑定事实共享、稳定范围复用及减少不必要的 COM/临时分配。Pending Decode 和物化重点核对解析键/实际内容代次、shadow reuse、真实上传与保活，禁止跨 VA/record/lease 误复用。旧版缓存命中率及本轮缺失的 planAttr 不作扩大缓存依据；所有优化保留实际 GPU 工作量。
- **GPU 供给与同步：** 核对 title CPU 生产命令速度、ready-list 至 native Execute 时延、提交后 GPU start、queue 空闲及真实等待目标。只有队列时间线证实存在可消除的 gap、重复等待或低效切分时才优化 batching/提交/依赖，保留资源级 producer fence、失败水位、in-flight/replay、外部不透明命令和完整性不足时的保守回退。GPU 自身耗时显著时按真实 pass 的 shader/带宽/状态成本独立定位；不将所有未活跃区间归为兼容层 CPU，不以取消等待或强行异步提交改善表面 FPS。

### 3.8.1 暂停菜单：优先处理 Held Queue、Bindless UMA 和 Prologue

`verify_phaseprof_20261210_003/input_timeline.json` 的 pause_menu_check/recovery 与 `telemetry_timeline.jsonl` 对齐，按不同 flush 的累计计数差计算。以下三个采样区间的 3D 帧增量均为零，实际 Present 仍推进（采样边界为 runner wall elapsed；时长取 telemetry_meta elapsed_s 差）；属于暂停/恢复附近的非 3D 菜单窗口，而非整条路线平均值。

| runner wall 窗口 | 遥测时长 / Present | FPS | Compute 次数/Present | Held Queue ms/Present | Compute ms/Present | Bindless UMA / UserData ms（Compute 内） | Prologue / 原生提交 / 维护 ms |
| --- | --- | ---: | ---: | ---: | ---: | --- | --- |
| 189.64–198.83 s | 10.13 s / 104 | 10.27 | 365 | 38.59 | 35.32 | 14.63 / 9.67 | 13.12 / 6.26 / 13.57 |
| 243.67–252.23 s | 8.41 s / 113 | 13.44 | 417 | 35.95 | 28.67 | 13.97 / 5.26 | 11.49 / 7.37 / 7.91 |
| 259.91–265.72 s | 6.08 s / 93 | 15.30 | 417 | 31.56 | 26.85 | 13.40 / 4.88 | 10.01 / 6.82 / 5.05 |

三个窗口的 Held Queue 调用增量均等于 Present 增量，录制错误增量为零；Native Compute 录制自身仅约 0.47–0.60 ms/Present。15.30 FPS 窗口的 65.38 ms 平均帧间隔内，Held 等待、Compute、Prologue 等来自不同线程/嵌套阶段，禁止直接求和或将其各自全部视为可节省成本。全程 `a03_submit_metrics.presentWaits held=919/80851.56ms`，其他 Present upload=18.88ms、asyncDrain=0.17ms、writeback=1.85ms 为累计独立计时；`frame_stats_3d_wait.pres_wait=0` 统计的是另一段路径，不能覆盖 Held 等待。`async_submit.enabled=0`，Held 仍存在，故不能简单归因可选异步提交。

**P0 — Held 依赖关键路径：** `core/queue_state/queue_exec_present.cpp::PresentX`（当前 1552–1565）等待 `HeldQueueHub::WaitForRetained(self)`，其实现见 `queue_async_sync.cpp:851–971`。计时包含等待生产者、retained packet 排空、可能的原生提交/资源准备及唤醒过程，尚需区分实际原因。复用现有 held/同步诊断，在同一 queue/list/packet/sequence 上记录 first blocked wait 类型、地址/比较值或 fence/value、producer 及其真实提交和完成时间、CPU writeback 发布、依赖已满足、worker 被唤醒/实际排空、Present 返回的时间，按菜单/3D 分类输出 p50/p95/p99、等待原因和尾部样本。分别确认同队列尾必须排序、其他 queue 已持有但与当前 Present 无关、producer GPU 未完成、CPU 发布晚到、ready 后排空过慢或唤醒遗漏。`WaitForRetained` 的 500ms `cv_.wait_until` 是上限等待切片，不是已证实的固定延迟；先测 notify/progress 和 ready-to-drain，不能盲目缩短轮询间隔或跳过真实等待。若出现已 ready 的固定迟滞，优先修复事件驱动推进与现有 ownership/queue 顺序；若成本来自 drain 内 Prologue，则优化实际准备，避免重复统计 Held 收益。保留原始 wait 语义、所有权及失败 Signal、队列保活、Reset/replay、timeout、真正 future producer 依赖，禁止无条件放行 Present、强行等待全设备或将异步提交开关当作修复。

**P1 — 菜单 Compute/Bindless/Prologue：** 先按 PSO/Shader plan、root/table、descriptor range 与 producer-consumer 划分 417 次 Dispatch，确定哪些是标题真正每帧要求的工作，哪些只是兼容层重复解析、扫描、同步和准备。Bindless UMA 在菜单为约 13.4–14.6 ms/Present，重点核对稳定绑定重复 scan、实际访问范围、变更来源、dirty 页与 GPU-owned alias，复用已经验证的访问事实；真实资源更新仍按原时点执行。UserData、Bindless 与 Prologue 分批改动：比较实际访问项、有效 registry peek、refresh/hash/upload、唯一 span、重复 prologue、native command list 数与 CPU 自用时间；只有在同一录制/身份/内容代次和消费者范围证明成立时合并，禁止因处于菜单就跳过标题 Dispatch、更新或 producer fence。对相同静止菜单连续采样，固定世界状态、菜单页、分辨率、FSR、画质、PSO 预热及版本；先用 phase profile 定位，再关闭高开销诊断作至少三次同条件 A/B。验收菜单帧间隔 P50/P95/P99、Held 关键链、Bindless/UD/Prologue self time、GPU 输出及真实工作量；建议先将稳定 15 FPS 段压至 50 ms 以下再向 33.3 ms 推进，仅作目标，不作收益承诺。

### 3.8.2 实际游玩：CPU 准备成本与 GPU 工作量分别处理

同一 `_003` 运行中，74.51–79.12 s 窗口 8 个 3D 帧/4.54 s（1.76 FPS，较轻场景），269.28–294.96 s 窗口 22 个 3D 帧/25.70 s（0.86 FPS，复杂场景）。均为纯 3D 计数增量，平均每帧原生 Compute 1947/4083 次、间接图形块 813/4282 次，Compute 计时 267.35/189.40 ms，Prologue 75.26/74.17 ms，Held 134.48/101.32 ms；两窗口均平均约 1 次录制失败/帧。另一个复杂窗口 315.51–344.73 s 为 24 帧/29.64 s（0.81 FPS），Held 平均 236.11 ms/帧。不同工作量的区间仅用于定位瓶颈；不能据此宣称性能回退或由某一优化提升。全程 Exec prep=24.66922 秒（mirrorSync=21.79650 秒）、nativeDriver=17.90141 秒、umaPrologue=29.60886 秒；累计 worker completion 79.98507 秒、COM Release 5.71580 秒为后台线程计时，不能当作主线程帧耗时。

优先修复录制失败，冻结无错误基线后分别捕获轻/重场景，按 pass/queue/真实 Dispatch 与执行块数归一化 CPU、GPU 成本。针对 Pending Descriptor Decode/Shadow、UserData 和 UMA Prologue 的高成本子路径做单变量优化；同时实测 GPU 时间戳与外部 GPU trace/驻留事件，识别复杂场景实际 GPU 执行成本、驱动调度间隙与压力换入，不把 `gpu_busy_pct=39.6` 的其余时间全部归为 CPU。已预热 PSO 末次 `load=3886 miss=0`，本轮不扩大 PSO LRU；流式 owner/纹理复查没有新热点证据前维持现有实现。

### 3.8.3 热路径过滤、范围证明与重复门控

原则：Guest ABI 入口负责解码、必要的外部指针/范围安全，内部已验证对象消费同一证明，Host 转换负责目标 API 的表达限制；不得把内部容量、历史工作负载特征、快路径准入或后台工作预算当成 Guest 合法性。对已由上游同一不变量保证的条件直接收敛或改为 debug assert；对可能排除合法值的条件，保留原值、以 GDKX/实际 shader 依赖及 GPU oracle 修正语义。以下是本轮现役源码证据，非新增缓存或全局校验架构。

- **P0/P1 — 双重描述符修正与原始值丢失。** `core/device/device_fast_state.cpp:153–281,305–320,1266–1288,1341–1357,1374–1406` 中 SRV/UAV 前置 Clamp 与 RTV/DSV 的模板 Clamp 回调均有真实调用；它们先获取 planned/native desc、翻译格式并修正 mip、array、plane、cube 或 3D 范围，再进入 bridge。`descriptors/descriptor_writes.cpp:285,366,502,627`、`descriptor_shadow_pool.cpp:1768,1830` 又进入 Reconcile，`view_reconcile/desc_synthesis.h:30–99,480–845` 再修正相同类别的范围。尤其 SRV cube 首面超界时前层直接置 0，其他 first/mip 越界移至尾部；`RecordLazyShaderResourceView` 保存收到的 rawCopy（502–522），实际已经过前层改写，后续 backing/materialization 无法从该记录恢复原始请求。另有前层先翻译 Format，后层诊断 requestedFormat/原格式决策只能看收到的值。将 Guest 描述符完整保存，入口只做必要的安全捕获，统一由一处转换基于真实 native/projected desc 生成结果；保留 buffer/RAW/strided typed、空描述符、跨格式 backing、lazy 及 no-bridge fallback 的独立语义。不要仅凭同名 Clamp 就删后层，也不要放宽 Host 越界访问。验收同一 descriptor 的原始字节、最终 native desc、lazy 重建、Mip/Array/Plane/LOD、cube 非零 firstFace、3D、同 VA 多视图和 GPU readback；测 desc 查询、安全复制、锁与 CPU 成本。RTV/DSV 前置 helper 是模板实参，并非死代码。
- **P0 — 按纹理形状猜测必需同步。** `core/d3d12_xs_cmdlist_translated_gfx.cpp:779–904,1883–1890,2434–2439,4037–4053` 的 IsOffscreenTextureBakeDraw/FindDepthlessOffscreenBakeRtv 使用 DSV/MRT 数、2D/array/MSAA、UNORM 格式白名单、512/4096、方形/2 次幂/16:9 和表大小 <=64 判断是否额外刷新。相同实际 shader 资源依赖仅改变 RT 尺寸/格式或表长即可进入不同刷新路径；例如 64 与 65 槽、512 与 513 像素、正方形与非正方形。后者仅按 lastBakeFlushRtv/Heap 去重，期间同一 RT/heap 新写入或首次物化失败仍可能被该门控排除；它是优化/调度启发式，不能承担 producer/consumer 正确性。继续检查 `descriptors/descriptor_pending_commit.cpp:1107–1192,1269–1359`：全堆 bake 路径按 2/6 MiB、2048 次创建与 150/250ms 限额，表范围路径按 64 槽、16 次创建和 2ms 限额；预算可控制后台吞吐，却不证明实际被读取的槽已 ready。保留通用 MaterializeDirtyForVisibleHeap 等路径并逐一核对它们是否覆盖被排除项；不得直接删除刷新造成漏上传，亦不以取消所有限额导致全堆阻塞作为方案。以真实有效槽、descriptor 内容代次、backing readiness 与 producer fence 建立必需同步；仅后台预取受启发式和预算限制，去重须覆盖新写入和未完成工作。用同一 shader/输入切换 64/65 槽、RT 格式/大小、同 RT/heap 重写及跨预算边界，比较 GPU 输出、真实 pending 与 ready、首次错误 producer 和菜单/3D 帧耗；尚未建立其与当前人脸串用的因果关系。
- **P0/P1 — UMA 访问前缀硬上限。** `core/uma/uma_buffer_refresh.h:311–318` 的 UmaTableScanLimit 对 <=512 返回实际长度，513–1024 限 512，1025 以上反而限 256。 `core/binding/descriptor_table_scan.cpp:31–95` 可遍历全表，但 digest/UMA hint 限定前缀；`core/uma/uma_buffer_refresh_tables.cpp:477,1192–1239` 的摘要和通用路径共同消费该窗口，空 hint 可直接返回。表从 1024 扩展到 1025 时，原 256–511 槽从该 refresh 路径消失；同一合法资源的实际读取不应因无关表尾扩展改变同步。先核对 root indexed per-slot 准备（translated_gfx.cpp:2441–2525）、direct heap、提交 Prologue 等是否覆盖缺口；已证明范围仅可用于优化覆盖，不可将固定窗口当访问域。用普通表与动态/间接索引、slot 255/256/511/512/1023/1024、GPU/CPU ownership 和未登记到登记的真实读写 oracle；必要时以完整稀疏访问集、分块处理或保守依赖补足，避免盲目全表哈希和缓存扩容。
- **P2 — 根常量暂存的剩余边界。** 后置 destOffset 复查与 RTV 数量重复取小已删除（上游保证与 EffectivePlanRtvCount 上限使两者恒等价）；graphics wrapper 与 `scarlett_compute_binding.h:395–413` Stage 的参数/范围校验可通过单一 checked-copy/stage 入口收敛，不能取消栈复制和数组写入前的安全检查。Compute 的 `stagedConstantsDirty_` 只有 kMaxRootTables=64，而 title stage 支持 128 槽（`scarlett_compute_binding.h:520–521,688–692`），`compute_recording.cpp:484–493` 的 dirty 下标判断当前有意义，禁止按 128 槽成功推导 64 槽数组安全；分别验证 63/64/127、offset 63/64、零写入和错误录制。
- **P1/P2 — 重复门控的剩余检查范围。** Held Queue readiness/Present 等待与 Bindless/Prologue 仍按 §3.8.1 的真实链路优化；队列 flag、Barrier layout 白名单、query 类型与 root/indirect 参数必须对照本仓对应 GDKX 版本的枚举/bitmask、实际 ABI 宽度、合法 sentinel 与 Host 可表达语义逐条复核，允许有效的保留位/组合值只在 ABI 合同成立后处理，不能将未知语义统一吞掉。优先检查 `cmdlist_barriers_queries.cpp:1271` 与 `queue_async_sync.cpp:534`（`D3D12XBOX_WAIT_FLAGS` 域）、`queue_async_sync.cpp:1512` 与 `queue_exec_present.cpp:2218,4785`（`D3D12XBOX_EXECUTE_FLAGS` 域，两套掩码分属不同 GDKX 枚举域，严禁混并）以及 `cmdlist_barriers_queries.cpp:3330–3339`（`D3D12_BARRIER_LAYOUT` 双重转换）。保留不同阶段的外部写入竞态、资源身份/代次、真实依赖、地址/整数溢出、SEH 及 fence/lease；内部同状态区间的重复条件可合并而非引入额外 guard cache。

清理验收：每项记录具体上游证明及实际消费者；纯等价分支删除使用边界单测及现有 Strict 回归，语义过滤修正另需 GDKX 合法值/实际 GPU 输出，热路径优化须同工作量 A/B。性能插桩只用于归因。仅保留仍开放的事项；验证完成后移出本文，不恢复历史否决路线。

### 3.9 执行顺序与停线条件

| 优先级 | 开发方向 | 准入与交付 |
| --- | --- | --- |
| P0（正确性阻断） | 室内间接光噪点/红绿亮点与脸部纹理串用 | 详见[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1：隐式 UAV `TEXTURE3D` 64 KiB 布局/放置修正（`4b91019`）已合入，继续按固定存档/同镜头单变量核验剩余隔离项；脸部按首个错误 producer 与 GPU 字节核验。 |
| P0/P1（门控与过滤语义） | 双重描述符 Clamp、按纹理形状猜测同步与 UMA 前缀硬上限 | §3.8.3：保真原始 Guest 描述符，按真实内容代次/producer fence 建立同步，补齐 >512/1024 槽访问域。 |
| P1 | 暂停菜单生产者等待、UI 单帧租约保活、HWRT DEFAULT Arena、纹理摘要、根视图模板与 UAV 别名保活 | §3.4、§3.7、§3.8.1–§3.8.2：保留真实 producer fence 与失败回退。同工作量 Release 三次 A/B 验收 P50/P95/P99。 |
| P1/P2 | UMA 列表原地推进、提交期旧代次桶快跳、解包直通、A06 物理记账、R140/R136 | §3.3、§3.5、§3.6：核实多 resolver 归属及空闲线程强引用边界。 |

主代理优先完成室内噪点同镜头单变量复验，随后在无录制错误（`rec_fail=0, close_fail=0`）、无调试器、`trace_enabled=0` 的固定菜单与 3D 路线上按单变量批次推进上述 P0/P1 优化，避免将跨层修改捆绑成不可归因的大提交。

任一变更出现资源身份误复用、GPU byte/像素退化、真实 Draw/Dispatch 缺失、lease/Fence 失效、设备移除、正确性回退消失或基线不匹配，停止扩大并修复或回退候选。严格门禁采用 GPU/XMem/SDK 要求，构建、转译、预热合计不超过主机半核。关闭诊断插桩的 Release 至少三次同条件 A/B，以菜单/真实 3D 的 P50/P95/P99、实际 GPU 工作量与资源周转裁决；不以统计口径变化、单一命中率或估算 FPS 代替验收。D3D12 审计只维护现行三份（本文、运行时问题、宽派发），跨仓非 D3D12 边界由系统架构审计单独维护且不重复登记；已完成/否决条目移出正文，保留 Git 和仍可复核的原始证据。
