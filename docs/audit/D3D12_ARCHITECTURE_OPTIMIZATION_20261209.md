# BoxPCXS D3D12 架构优化报告

> 源码核查至 `main@aae26bb9`（含延迟发布原因分类、登记代次归因计数、A06 子步骤计时、跨 VA 纹理共享准入证明、关闭探针预留 HDR 槽位、Held 离线归因修正、support 组件 Deploy 开关补齐、Texture3D UAV 显式状态保持、部分刷新仅上传已验证驻留 mip、guest 计算线程组与描述符重绑定批处理、打包 HDR 别名解析与计算 PSO 延迟提升）。实机性能以各会话的实际 DLL 和 Shader Pack 版本为准。渲染和流式正确性见[运行时问题](D3D12_RUNTIME_REWORK_20261208.md)，跨仓 ABI 见[宽派发](WIDE_DISPATCH_PLAN_20261209.md)，非 D3D12 跨仓边界见[系统架构审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md)。

## 1. 核心不变量与保护边界

- 保持描述符内容代次、PFN/映射代次、录制租约与提交后的 fence 可见性；不得通过删除真实生产者依赖、提前释放租约或跳过脏页检查换取表面帧率。
- 维持现有 Queue / Descriptor / UMA 分层职责：优先让下游直接消费上游已验证的计划、已解包原生对象与逐视图身份，避免跨层叠加重复全局表或二次扫描。
- 同版本真实 GPU/XMem/SDK Strict、实际 Present、同场景像素和 GPU readback 为准入条件；不同工作量或不同诊断开关的运行严禁混合计算加速比。

## 2. 基准测量与准入规范

1. **同条件留基线**：固定源码提交、DLL/XMem 身份、适配器/驱动、Shader Pack、`.psolib` 冷热、分辨率、FSR、场景路线与实际 Draw/Dispatch/Indirect 工作量；先做 A/A 确认波动，再做单变量 A/B。
2. **归因与验收分离**：子阶段耗时归因运行显式开启 `PC_COMPAT_D3D12_PHASE_PROFILE=1`（`phase_profile_enabled=0` 时子阶段 `0.00ms` 代表未采集，绝不可当作零成本依据）；最终性能验收统一使用无调试器、`PC_COMPAT_TRACE=0`、`PC_COMPAT_D3D12_PHASE_PROFILE=0` 的 Release 运行（至少三次同条件 A/B）。
3. **分位数与 GPU 供给双口径**：同时报告菜单与真实 3D 的 `dt_median` / `P95` / `P99`、最慢帧、`gpu_active_avg_ms`、`gpu_busy_pct`、Working Set、Private Commit 与显存驻留峰值。GPU 非活跃区间应再区分 CPU 录制/提交、生产者等待、发布等待与标题自身工作；插桩的父子阶段、跨线程累计时间不可相加当作帧墙钟时间。
4. **架构收敛准入**：按功能/正确性、纯清理、性能三个独立边界提交。纯清理优先删除现有路径、状态、缓存与诊断分支；新增缓存或侧车先写清唯一权威来源、生命周期、失效规则以及替代的旧实现，禁止在原有路径旁永久叠加等价逻辑。稳定工作量下以每帧/每次 Dispatch 的真实扫描槽数、解析次数、分配/拷贝、COM QI、锁持有与等待时间验收；生产代码、测试及诊断的增减分别在提交差异中核对。新增检查须对应合法输入边界、真实竞态或 ABI 证据；已由上游证明的身份/范围不在同一代次重复校验。关闭诊断时避免额外锁、原子统计、全堆扫描和资源创建。单测数量、拆分文件数量和代码行数本身均不作为性能收益。
5. **bin 部署完整性**：`bin/` 是运行器暂存 support DLL 的唯一来源（默认清单 `runtime.default_runtime_bin`）；单独构建任一组件后必须执行部署（组件 `build.ps1 -Deploy` 或 `build_all.ps1 -Deploy`，后者按规格表复制全部产物）。2026-12-12 实机定位：`bin/xmem.dll` 停留在 12-10 旧构建（1025536 字节）时，标题在菜单至场景加载转换阶段确定性中断（标题 RVA `+0x2473E88`，3D 呈现为 0），单变量替换为当前构建（520192 字节）后消失，同配置对照运行确认。责任变更候选按时间顺序为 `bc2a695`（物理占位符子范围替换，问题构建文件时间早于该提交约 1 分钟，是否包含其工作区变更未定）、`a806ddb`（映射代次发布与节区代次重构）、`c7b0bad`（64 KiB 空闲槽去合并）；体积减半无法由已提交源码差异解释，确切责任提交未做逐点构建确认。现行 `d3d12_xs` 必须与含 `ae19a04` 的 xmem 配套（以 `GetProcAddress` 取得 `XMemCompatOpenLeasedPhysicalView`，缺失时导入复制路径返回 `ERROR_PROC_NOT_FOUND`），二者部署必须同步；部署后以单独替换 xmem.dll 的加载对照测试为准入条件。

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
| `vicebox/runner/build/core_architecture_20261211_215435_170/game`（`92ddbf4`，同 SM 6.9 Pack，200.016 秒无调试） | 70 个 3D 帧时间样本，P50/P95/P99 为 899.22/3456.41/6455.46 ms，GPU 活跃 120.13 ms、忙碌 9.5%。Held 49 次、31.717 s，A06 1385 次、10.894 s、最大 98.143 ms。 | 2463 项 PSO 全命中。3D GBuffer draws 60830，前次为 46264，累计 Dispatch 和 Indirect 同样不同。前端等量窗口的单项结果见 §3.4。 |
| `vicebox/runner/build/p0_copy_submit_20261211_231943_649/game`（`ae19a04`，同 SM 6.9 Pack，200.000 秒无调试） | 98 个 3D 帧时间样本，P50/P95/P99 为 1192.01/3069.09/3659.43 ms。GPU 活跃平均 204.55 ms、忙碌 15.3%。Held 79 次、50.510 s。 | 2463 项 PSO 全命中，录制和 Close 失败均为零，唯一一次 `CopyMemoryToMemoryX` 原生提交 16 KiB。3D GBuffer draws 199786。用户截图复现红点，同帧性能见 §3.8.1 和运行时审计 §1.2。 |

### 3.2 A02/R128：摘要计划命中率与结构/脏写代次分离约束

- **最新实测缺口**：`audit_followup_20261211/game/telemetry.txt` 最终 `calls=200,695,258`、`defSync=322,924`（28,973.27 MiB）、`tbl(scans=5,639,705, bufSrvs=301,399,575)`、`bindless(bufSrvs=10,833,103)`。5,637,348 次未解析 Buffer SRV 导致的回退发生在计划探测前，占表回退 99.96%。实际进入计划缓存的工作另有 79,657 命中、5,313,572 未命中（98.52%）。改动分别看整表回退、计划重建、已登记字节、实际上传和每项 CPU 自用耗时，避免把两个分母混合计算。
- 重负载对照使用 `audit_uma_proof_20261211_130429_666/game` 的 `328.51–357.66s` 与旧跑 `804.49–833.56s`。每帧 Draw、Dispatch、两类 Indirect 和 GBuffer draws 相差最多 0.82%，BLAS refit 和 TLAS 构建频率接近。墙钟 `1002→1388 ms/帧`，GPU 活跃 `409.7→416.2 ms/帧`。表内 SRV 枚举 `356099→352865/帧`，未决回退 `6682→5974/帧`，计划未命中 `3660→63/帧`，发布范围直通 `4387/帧`，Default Heap 脏复制 `24.86→38.77 MiB/帧`。新版 Held Queue 约 `200.68 ms/帧`，旧跑没有可比的 Held 墙钟采样。新版最终 900 个 3D Present 时仍有 2.854 亿次表内枚举和 479.09 万次 `unres`，已累计发布范围直通 394.92 万次。
- `244.99–266.07s` 窗口伴随解铺 `857` 次、纹理失效 `1049` 次，旧跑 `305.41–318.10s` 对应 `45` 次和 `27` 次。仅匹配绘制和派发数会混入流式阶段差异。下一次性能归因需对齐源资源、注册 token、流式事件和工作量；继续以绝对枚举数、实际复制字节和 CPU 耗时衡量剩余开销。
- **当前残余的归因变化**：最新 `9741a97` 会话 `uma_buffer_refresh` 记录 calls=1,134,103、defSync=36,074（2352.49MiB）、tbl(scans=462, bufSrvs=25,695)、bindless(scans=750, bufSrvs=99,601)、sum.fb=462（unres=0, reg=427, mir=35）、defReg.mism=55,988；descriptor_pool.totalAllocCount=257,803，cpu_mirror.tableSyncs=81,629。当前 427/462（92.4%）摘要回退来自 registry 代次，未决槽已不再占本次回退；短跑的低总工作量不能证明长场景优化收益。应优先按实际绑定依赖、注册 token/物理范围和数据代次拆分，而非再叠加整表缓存。访问计划目标及迁移边界见 §3.8.4。
- **登记代次归因字段（已输出，待相同条件采集分布）**：`bindlessAttr(regMis/rel/unrel/unk)` 与 `summaryAttr(rel/unrel/unk)` 已输出至 `uma_buffer_refresh` 遥测段，运行器控制台与 JSON 报告均呈现。验收以 `regMis == rel+unrel+unk` 守恒校验一致性；分布须以 `6eff252` 后二进制在相同工作量下采集，并以遥测时间线相邻快照差值限定 3D 窗口。归因仅在延迟登记模式、堆状态存在且新旧印记仅登记代次不同时激活，`regMis=0` 不表示无代次不匹配。`summaryAttr` 无独立分母字段，但其分类总数与 `sumPlan.miss` 逐快照完全相等（210 秒运行中两者均为 10936），故覆盖分母应为 `sumPlan.miss`；`sum.fb` 明细中的 `reg`（305）是摘要层登记代次回退计数，事件总体不同，不得作分母；同批同时存在未知与相关证据时仅计未知，相关数偏低，优先级重排须在取得真实分布后另行决定。210 秒运行实测分布（109 个 3D 帧）：bindlessAttr rel=215（25.53%）、unrel=0、unk=627（74.47%），首个 3D 窗口 rel=73/314（23.25%）、后续窗口 rel=142/528（26.89%），两窗口 unrel 均为 0；summaryAttr rel=0、unrel=6515（59.57%）、unk=4421（40.43%）。bindless 的 unknown 占主导且 unrelated 为零，须先解释 unknown 成因（旧计划引用为空、旧引用令牌为 0、重建后印记复验不一致）再决定范围级复用，不得将 unknown 直接归为无关；summary 的 rel 全程为零，与 unknown 优先规则下相关证据被掩盖或确实不存在无法从聚合计数区分，须待逐条证据计数改造后再判断。
- **重开与收敛边界**：
  1. **未决槽回退的实机成本。** 摘要只重查请求范围内的未决槽。镜像身份或槽位内容仍不可证实时，继续保留完整范围回退。用相同流式阶段和工作量测 sum.fb/unres、实际 SRV 枚举、复制字节与 udResolve/tblUma/mirrorSync。若未决项仍主导，按缺失视图记录、pending alias、PFN remap 及窗口证明分别定位生产端。
  2. **[P0] 结构/数据代次与范围依赖收敛。** `core/binding/binding_root_tables.cpp`、`core/d3d12_xs_cmdlist_translated_gfx.cpp`、`core/cmdlist/cmdlist_side_state.cpp` 与 `descriptors/descriptor_tables.cpp` 共同消费 `BufferMutationEpoch`。先建立范围级失效归因，并在同工作量下选择有净收益的实施范围，按六项不变量推进“稳定结构绑定代次”与“动态数据脏写/GPU 所有权代次”分离：固化 registry token/窗口/PFN 身份、结构代次仅在登记/注销/重绑/remap 推进、绝不跳过 dirty/GPU ownership 检查、显式覆盖 `UnregisteredAtCapture` 空计划转已登记负依赖、未知/lazy 保守回退全局代次、不新增另一套全局强引用资源表，并通过交叉区间/remap/多队列 replay 的真实 GPU byte oracle。

### 3.3 提交期 UMA 延迟登记空代次

`audit_followup_20261211/game` 最终 `defReg(mism=318095)`。`core/uma/uma_buffer_refresh_state.cpp::ListDeferredRefRegistry::CollectBatchForLists` 每次仍先查列表桶，再识别旧代次。应复用能覆盖当前录制全部延迟 Buffer 引用和 GPU 写入的发布证明，在提交前跳过可证为空的代次。覆盖从未登记、重置后为空、封存前缀、后缀重新登记、闭合列表多次重放及跨队列提交。按相同工作量验证锁查询与 CPU 耗时，并保留测试合成列表标识的有效性。

- `d3d12_xs/core/uma/uma_buffer_refresh_state.cpp:487–597::ListDeferredRefRegistry::GetOrCreateBucket` 已有 4 槽 TLS 桶缓存；超过回收目标时，在 registry 独占锁内分配 `evictable`、逐桶取独占锁检查、排序后最多回收 64 项。真实 live/replay 数据禁止驱逐，若大多不可回收则每个新增桶反复走扫描。将 §2.3 C10 的回收条件落实在实际 Reset/Release/前缀移交边界，优先直接发现已知空/过期桶；不另设一份权威 registry。先统计超目标次数、候选数、实际回收数、锁持有、提交时 `mism`，只在真实超过目标的场景复现后做回收索引或有界游标；不可丢弃可重放桶。正确性组合回归见[运行时审计](D3D12_RUNTIME_REWORK_20261208.md) §2.3。

### 3.4 UI 描述符租约保活与根视图模板缓存

1. **[P0] 静止 UI 的跨帧复用覆盖率。** 历史 maxLag=0 菜单 31,425 帧的 activeShareHits 为零。用相同停留场景测已物化只读表的命中率、每 Present 分配和复制、P95/P99、压力前后占用。按 CBV、可写、延迟物化和只读表分类。两个短跑各取 36–55 秒前端菜单，原生 Draw/Compute 为 7.998/1.000 次每 Present。两轮均分配 8.998 表每 Present，activeShareHits 增量为 0，窗口吞吐 344.11 → 308.36 FPS。当前尚缺按失败原因拆分的工作量证明。若 CBV 表仍占主导，先核实快照 GPU VA 和字节内容能否持久复用，确保退役前原生槽仍有效。
2. **[P1] `BoundedRootViewListCache` 跨租约 CPU Staging 模板持久化（`rootSrvCache` 未命中率 88.3%：`127,178 hit / 959,120 miss`）**：
   - **源码证据**：`d3d12_xs/core/translated_gfx/translated_gfx_caches.cpp:210–345`、`d3d12_xs/descriptors/descriptor_raw_views.cpp:75–252`。
   - **问题与设计**：`BoundedRootViewListCache` 仅绑定单个 `(list, recordingGeneration)`，列表 `Reset` 或双列表交替录制即清空，且租约退役后需在 `Bridge::mutex_` 下重调原生 `CreateShaderResourceView`/`CreateUnorderedAccessView`。在 `ScarlettDescriptorBridge` 增设随原生资源销毁侧车自动失效的有界根视图 CPU staging 模板缓存（覆盖主堆与 `RawTwin` 双描述符），新租约仅做 `CopyDescriptorsSimple`。
3. **[P1 条件性] `OverflowDescriptorCache` 紧凑化**：`OverflowDescriptorCache`（16.5 MiB，`scarlett_descriptor_bridge.h`）仅在热路径稳定后评估紧凑化；其条目布局由编译期断言锁定，改动须同步改断言并以计划缓存并存时的双份 staging 堆占用重新核对。`UnalignedRawBufferShadowPool` 的固定 48 MiB 总量准入已删除，现行约束为单条上限、每分片条目上限、placed 堆胞上限、空闲 committed 池上限与真实分配失败；超过原阈值工作量下 `postShd`/`uavStaging`、原生创建次数与峰值显存的实机对照仍须补齐后才关闭本项性能结论。

### 3.5 A06：`Present` 同步显存维护分片节流与多账户物理记账残余

- **最新实测问题（前端菜单/切场 `5–12 FPS` 与百毫秒卡顿直接来源）**：`7c764ba` 已合入静止菜单门控、Root 冷热裁剪与零页指数退避（`play_performance_20261211_015652_130` 中 `streaming_recheck_telemetry` 锁持有仅 `83.4ms + 11.3ms / 578s`，已非瓶颈），但 **`a06_maint_pass` 在 `Present` 同步路径仍耗时 `31.90s`（`2,443` 次，单次最高阻塞 `maxUs = 398.9ms`）**，在 `479.1..512.8s` 退回菜单及进场流式期集中触发 `443` 次 `keptTrim`（驱逐 `878.8 MB`）与 `50,668` 次纹理失效，且 `srvTexMB` 在 `2,496 MB` 附近出现反复驱逐重传抖动。
- **可执行设计与物理记账残余（H04/P08/H04b）**：
  1. `MaybeRunPresentSmoothVramMaintenance`（`core/uma/uma_budget_trim.cpp`）仍在 Present 同步路径；`hwrt_real_geometry_20261211/game` 的 `a06_maint_pass` 仍为 1,419 次、16.42s、单次最大 189.355ms。Root 池外的常规子步骤复用现有维护/退休游标切分工作量与时间片（初始目标 1.5–2.0ms/Present，在下一项可中断操作前检查时间；不可中断的 driver 调用单列耗时），余量留待后续帧，真实分配失败或紧急预算压力仍保留回收路径。先消除重复扫描、同资源反复裁剪和重上传，不再建立一套独立预算/维护调度器。按相同切场和暂停菜单 A/B 验收维护 P95/P99/最大耗时、每帧扫描量、回收字节、重上传次数及驻留峰值；必要时核查历史 `479..513s` 退回菜单时 38,014 次失效。
  2. 父堆打标与扩容/重检仍按 primary account 单例解析（`srv_backing_uma_texture_pools.cpp:945–946, 1695`）、Kept 汇总仍按单 resolver 覆写账户（`srv_backing_uma_texture.cpp:203–209`），补同设备双 resolver 对照后收敛为 `(native device, physical account)` 归属；核对 `descriptor_shadow_pool.cpp:41–87::CreateMappedShaderTableBuffer`、`scarlett_writable_buffer_initialization.cpp:231–251::CreateCpuUpload` 与 HDR10 叠加层（`scarlett_present_impl.cpp:1717–1740`）挂牌归属。

- **[P1] 普通维护退出帧关键路径。** 最新会话的 A06 仍为 1470 次、11.118s、最大 137.754ms，而全程仅回收 0.1MiB cold texture、91.1MiB staging、0.5MiB retired。各统计单位不同，不能将全部耗时归给回收。子步骤计时已由 `a06_maint_pass stepsUs` 输出（每步总量/最大值字符串，另有 `candSingle` 与 `probeSingle` 单项最大值），993.40ms 峰值所在运行（`ae19a04`）尚无此字段，须以新版本重新采集后按时间线区间差值归因。以现有 fence 退休、uploader 和物理账户为所有者，将其余可延后回收、已完成 fence 轮询和预取调度与 Present 的必要发布及提交分开。用原 A06 统计和独立回调耗时量化异步 staging 回收的帧预算及锁竞争。优先删除重复扫描，再将可独立完成的普通维护交给现有退休机制或跨帧增量批；需要录制线程、GPU 依赖或 descriptor 发布的操作保留在正确线程及顺序点，真实紧急分配失败仍允许有界升级。验收常规维护 P95/P99、超预算次数、分配阻塞、回收与重传字节、锁竞争、驻留峰值及退出排空，禁止新增第二个预算或资源所有者。
- **子步骤对账口径**：墙钟增量约等于 `root+slab+recheck+placed+rebind+slabPurge+kept+cbv+retDrain` 加未计时区间（包含 `DrainPendingRebindVas` 调用与步间间隙）；`poll` 发生在维护门控之前、`idleTrim` 在线程池回调内计时，均不在 Present 墙钟内。`deadVa` 计时位于 `kept` 区段内部，是其子集，求和时不得重复计入。`candSingle` 为普通复检与放置复检共用的单一最大值，不能单独区分来源，须结合 `recheck` 与 `placed` 增量。各步最大值跨维护遍次累计，单一步骤最大值增量与区间墙钟增量同量级且总量占主导时才可归因为末峰来源。210 秒运行中的峰值对账（时间线快照索引 55–56，第 66–68 个 3D 帧，区间仅 2 次通过）：`rebind` 总量增量 425492 µs 占区间墙钟增量 459513 µs 的 92.60%，其新最大值 360855 µs 占单次通过峰值 374635 µs 的 96.32%，指定步骤对账残差仅 21 µs。`rebind`（按 VA 逐个通知）确认为单次峰值主导步骤，`slab` 为累计总量最大项（5.13 s/14.60 s）；`candSingle` 单项最大 18048 µs、`probeSingle` 8271 µs，不是本次峰值来源。
- **[P1] A06 子步骤的具体清理点（沿 §3.5 时间片统一执行）**：
  - `MaybeRunPresentSmoothVramMaintenance` 对同一维护批已完成的 `rebindTitleVas` 使用 `NotifyTitleVaResourcesCreated`，合并 pending content ID 与精确 VA 点集，一次扫描 Overflow/BindingPlan 缓存，保留单地址/区间 API 的独立发布语义和逐槽 token 复验；点集不扩张为包围区间，内容集合分配失败保守清空缓存。`direct-bindless-mid-cl-materialization` 已覆盖跨 shard 两点重绑、中间无关地址和真实 GPU 读回。仍需同场景复测 360.855ms 的重绑峰值；每点 `NotifyRegistryVaMutated` 的别名翻译、shard 锁、epoch 发布尚未合并，后续以同 shard 多 VA、并发更新和旧 lease 在途回归为门禁，量化重绑次数及剩余耗时。
  - `uma_texture_ahead.cpp::PollTranslatedAsyncUploads` 在 Present 的常规维护门限前轮询所有活跃 uploader。量化多 owner 下 registry、initMutex、shared_ptr 和 fence 的开销。以现有在途任务及完成 fence 确认可跳过条件，保留跨 owner 发布及回调。

### 3.6 R136：Root VA 强引用生命周期

- `binding_root_tables.cpp:235–379`（`BindingDecisionCache`）与 `d3d12_xs_cmdlist_translated_gfx.cpp:378–485, 4323–4333`（`GraphicsRootVaStableCache`，每线程最多 64 条强引用，设备释放推进代次见 `d3d12_xs_device.cpp:248`）语义不同不强行合并；补长期空闲线程与设备析构下的强引用及时释放验证。

### 3.7 PSO 库加载、HWRT DEFAULT 子分配与 UAV Cross-Alias / 保活热点

1. **`.psolib` 单库实例回退的冷热加载成本**：
   - **源码证据**：`translated_pipeline_library.cpp::ResolveConfiguredLibraryShardCount` 在自动模式下对小于 4 MiB、达到 768 MiB，或达到 256 MiB 且可用物理内存低于 16 GiB（含查询失败）的库回退到单实例。按名称散列的 128 个锁桶与 `TryLoad` 的共享库读锁仍存在；回退减少的是可供并行加载的原生库实例，不能据此认定所有 worker 在应用层串行。单实例内的驱动竞争须实测。
   - **重开条件**：用现有 `PC_COMPAT_D3D12_PSOLIB_SHARDS` 在内存充足时比较 `1` 与 `2`，固定同一可执行文件、Pack、库快照和重放清单，各用独立进程恢复相同起点。分别测同工作量加载墙钟、cache 命中/重编译与峰值提交；热库比较不要混入冷编译。仅当差异超过 A/A 波动且确认为原生库加载瓶颈，再考虑独立小分片文件。普通非 stream Graphics 中，[构造库键](../../d3d12_xs/translated/translated_graphics_bridge.cpp#L1548)与[描述符指纹](../../d3d12_xs/translated/translated_pipeline_library.cpp#L1786)对同一 `desc` 重算 `HashGraphicsFixedState(desc, false)`；stream 路径不据此类推。先分离固定状态、字节码与其余准备开销，再分别验证同进程指纹和磁盘键在优化前后保持不变。`pso_pipeline_telemetry.stageUs.prep` 汇总 Compute/Graphics，不能证明哈希主导或据此承诺帧率收益。
   - **Compute 路径的临时计时分配（待实测）**：[构建 phases](../../d3d12_xs/translated/translated_pso_scheduler.cpp) 在创建 `compileAndStore` 时先分配 `compileUsStorage`，仅检查和缓存命中也会分配；该值只传给同步的原生创建函数，然后立即复制给发布方已有的记录或日志。候选只把这份临时值改为栈变量，保留跨阶段使用的 `nativeCompileUs`、缓存键与失败语义。按相同目标清单分别测命中、仅检查与冷编译，对照实际调用和分配数量、既有计时与 A/A 波动；无稳定可复现收益不保留。
2. **HWRT 几何净化和跨批次 Scratch 成本。** 几何净化仍逐 build 获取 DEFAULT UAV 租约并转换状态。测量 BLAS 同一批次实际 scratch 桶内区间利用率、净化租约、原生分配和屏障次数。净化子分配须保留每次构建的真实输入区间及 GPU 写入顺序，以链式构建、更新和紧缩读回验收。

### 3.8 局内暂停与真实 3D 的提交、绑定及 GPU 供给

[历史局内暂停时间线](../../../vicebox/runner/build/audit_followup_20261211/game/telemetry_timeline.jsonl) 的 `713.19–757.97s` 窗口中，3D 计数保持 493，但增加 728 次 Present（`16.26 FPS`）。每次 Present 平均约 84 次原生直接绘制、266 次原生 Compute、338.5 次描述符分配及 42 次延迟登记旧代次不匹配。该窗口关闭阶段计时；两端累计 3D GPU 活跃均为 `255.52ms / 27.4%`，不能拿来估算暂停本身的 GPU 开销。静止前端菜单与局内暂停的工作量不同，不可互作基线。历史插桩仅支持优先核查暂停期间的 Held 和 Bindless UMA（§3.1），不能与该窗口直接作性能对比。

**下一次复测**：同一套 Release 可执行文件、DLL/XMem、Pack 和已预热库，用同一存档、镜头和输入顺序覆盖正常游玩、局内暂停、恢复游玩。运行器复用现有场景的 `pause_menu_check`（`passive/playtest.py --scenario <场景> --enable-pause-check --wait-compute-prewarm`）；无法自动到达同一暂停点时先补齐存档或输入，不用前端代替。先在无调试器、Trace/阶段计时/同步诊断全关下做 A/A，每个暂停窗口至少 15 秒、跨至少三个遥测区间且 3D 计数不变；游玩窗口至少 30 个真实 3D 帧，并核对每帧原生 Draw、Compute、两类 Indirect 与流式事件。之后仅加 `--phase-profile` 重跑同一路线，对照相邻快照增量：暂停按每 Present、游玩按每真实 3D 帧统计 `a03_submit_metrics.presentWaits.held`、`compute_subphase`（`udResolve/tblUma/bindlessUma/matDirty`）、`phase_profile_exec.mirrorSync`、描述符分配和 A06 子步骤。Held 生产者须在需要时另开短程同步诊断。性能变更只以不插桩的同工作量 Release A/B 验收，改善必须超过 A/A 波动；分位数使用窗口内逐帧样本，无逐帧样本只报告窗口均值，不能用累计分位数作差。

#### 3.8.1 [P0] 延迟写回与等待关键路径

历史插桩暂停菜单 Held Queue 为 31.6–38.6 ms/Present。416.76 秒内累计 919 次等待、80.85 秒。按当前诊断的原生完成点和 CPU 发布点重新归因，确定等待来自 GPU 执行、CPU 发布或未知生产者。

最新用户截图的第 9813 帧与 `.jsonl` 中 129.91 秒的采样一致，GPU 活跃均值为 109.89 ms。第 9812→9813 帧采样之间，`presentWaits.held` 由 `37/23207.54ms` 增至 `38/25589.45ms`。`PresentXImmediate` 将 `WaitForRetained` 的墙钟时间记入此项，该次增量为 2381.91 ms。此轮关闭同步事件捕获，未记录这次保留的生产者类型。 [Present 计时](../../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [实机时间线](../../../vicebox/runner/build/p0_copy_submit_20261211_231943_649/game/telemetry_timeline.jsonl)

- **归因链现状与采集程序。** 延迟原因已在记录点按七类原因分类并保存，遥测以 `deferred_values` 分列输出，同步诊断事件 89 按发布 fence 与发布值记录生产者类别，离线工具按同一键拼接至事件 88 与事件 48 样本；同一批次多原因时显式输出 `mixed(原因=计数)` 而非末项覆盖，并汇总 `Publication producers`。采集须在启动前设置 `PC_COMPAT_D3D12_SYNC_DIAG=1` 与非空 `PC_COMPAT_TELEMETRY_FILE`，短程运行并在目标等待后尽快结束（实时环仅保留最后 131072 条）。显式启用同步诊断时运行器启动清理不再删除 `*.sync.bin`。归档文件 `capture_fNNNN.sync.bin` 在 Present 后仅保留特定间接采样事件，事件 88、89 不进入归档；不得用 HUD 总帧号（如 9813）替代三维场景序号。
- **归因链残余缺口。** BVH 完成标记写入只进入延迟完成写入列表，不经帧值记录接口，无原因、无遥测计数且无事件 89，针对该地址的等待只能得到内存读检查样本；提交未附加完成时整批不生成事件 89 且失败状态被永久置位，后续批次同样无归因。两项均须先以同步捕获确认该类等待在真实工作量中的占比，再决定是否把完成标记登记入同一记录路径或分离诊断发射与同步索引正确性；在证据确认前不改变等待合同。事件 88 受 100ms 节流且仅报告首个延迟阻塞半区，短时等待可能无样本。
- **210 秒实机归因结果（`verify_analysis_main2`，109 个 3D 帧）**：Held 共 233 次、累计 58533.99 ms（平均 251.22 ms/次），但 `deferred_values` 全程为 0/0/0/0/0/0/0，保留窗口内事件 88 与事件 89 均为空，全部 185 个阻塞样本为事件 48 标题信号等待（173 个来自同一队列）。按工具阶段规则，97.30% 样本时刻原生 GPU 标记未完成，2.70%（5 个样本，同一发布栅栏）CPU 发布滞后 1–2 个单位；样本受 100 ms 节流与同目标重复采样影响，不得按样本比例折算墙钟构成，严格可归因的 CPU/GPU 墙钟时长均为 0 ms。即本次运行的 Held 墙钟不来自延迟帧值 CPU 发布，第 9813 帧 2381.91 ms 增量的同类归因仍须由该帧自身样本确认；同步环保留最后 131072 条（按记录数覆盖 6.22%），后续捕获应在目标等待出现后尽快结束运行。后续机制核查（lane09，IDA 逆向二十路）确认该等待路径为我方 Signal 边界的 CPU 发布水位门控：标题在该边界仅需异步 GPU 时间线标记，门控改造的安全性待分前沿阻塞时长计数与诊断性跳过实验验证后方可实施。
- **原生等待边界。** `RecordFrameValue` 的 CPU 发布分支在原生列表执行完成后写入标记。依赖该字节的 GPU 消费者必须等 CPU 发布。已提交且已证明满足比较值的原生写入可使用准确的 GPU fence。未知生产者、共享或多生产者 fence，以及具有 CPU 读取或错误传播依赖的操作，仍遵守原有顺序。将尚未提交的生产者转为原生 Wait 会引入 CrossQueueWriteSerializer 等待环。
- **[P0] 剩余 CPU 发布生产者。** `RecordFrameValue` 以实际可写窗口导入私有标记地址，DWORD/QWORD 共用原生复制和录制保活。XMem、受保护的地址和有独立 backing 的区间仍由 CPU 发布。`QueueSubmissionPacket` 保留先前 CPU 写与后续原生消费者的批次边界，已证明的原生依赖使用 GPU fence。继续按地址类型和实际重叠记录剩余 Held Queue 墙钟，核查 XMem 标记是否具备可保活的物理视图、写入通知及消费者可见性。未知生产者继续走现有等待路径。以同一 3D 工作量、原生批次大小、CPU 发布延迟和真实 GPU/fence 回归验收。 [标记录制](../../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp) · [提交包](../../d3d12_xs/core/queue_state/queue_submission_packet.h)
- **[P0] 提交完成与录制生命周期边界。** `ExecuteCommandListsImmediateImpl` 的紧急 readback（例如 BVH size query）现先登记真实提交/发布 fence、完成资源保活移交并释放录制锁和临时引用，再执行原有 250ms CPU 发布等待；真实 GPU gate 回归 `urgent-readback-releases-recording-lock` 验证阻塞期间录制锁可获取、退休标记已登记、最终写回字节正确。仍保留错误传播，单纯超时不伪造发布完成。此项只解除录制锁耦合，未消除标题自身等待。Held/ordered packet 当前仍引用 title list 与 allocator，Reset 须先排空对应录制；下一步将已 Close 的录制代次独立保活、由提交包消费不可变快照，在真实 GPU 退休后回收 allocator/descriptor lease。按同一 GPU gate 分别验证 Reset、反序提交、重放、映射代次变化、待发布失败及设备移除，不能以绕开 fence 或无条件异步启用替代正确性证明。结合 210 秒的 58.534s Held 增量和输入调用栈定位 title Signal/Present 的剩余阻塞。
- **[P1] 正常 Present 例行扫描的次级开销。** [PresentXImmediate 的 writeback 计时](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L1655)只包住 `QueueWritebackTimeline::EnsureLanded(10u)`，不含下一行 `GpuValueSyncHub::CollectCompleted`。前者持 mutex 检查队列、按已落地水位跳过并为未完成点建立临时 pending 列表；后者持独占 SRW 锁扫至多 256 项，已复用连续同 fence 的完成值。现有 writeback 汇总不能归因给 sweep，Held Queue 计时也不是两者之和。先分别量化查询次数、锁占用与帧内自用时间；仅在同工作量证明确有净成本时，再评估合并非连续同 fence 查询或锁外观察、锁内按 producer/version 重验。保留 CPU 可见性、设备移除与失败发布的处理。
- **验收。** 使用同步事件 48 和 88 区分原生 fence 未完成与 CPU 待发布，以事件 89 按发布点拼接生产者类别（同一批次混合原因显式标注），并以遥测 `deferred_values` 七元组作总量交叉核对；再同既有未知生产者、排空和 Present 事件关联。采样用于确认阶段，等待墙钟使用独立计时。按同一静止菜单统计每 Present 的挂起次数与耗时，再以相同 3D 工作量比较 GPU active、帧间隔与 fence lag。验证 wait-before-signal、不可读地址、CPU 发布失败、设备移除和跨队列写回。

#### 3.8.2 [P0] Bindless UMA 活跃视图与 Dispatch 表读取

- **Bindless 剩余结构重建。** `92ddbf4` 引入每份录制独立的 UMA 依赖，旧的 frameKey 就绪捷径会遗漏反序提交。当前可见堆跨录制共享不可变范围计划，提交时检查当前字节和所有权。以约第 24–48 个 3D Present 对比，`92ddbf4 → a983e13 → ae19a04` 的每帧候选量为 `350899 → 252461 → 114185`，每帧扫描为 `99.35 → 70.96 → 32.29`。当前窗口每帧约 265 次原生直接绘制、2153 次 Compute、2167 次 Indirect，三轮实际工作量不同。继续按堆结构变动、Buffer 登记变动和引用失效辨别重建次数，再缩小需要重新验证的实际范围。 [三轮对比数据](../../../vicebox/runner/build/p0_copy_submit_20261211_231943_649/bindless-comparison.json)
- **Dispatch 表**：`core/d3d12_xs_cmdlist_binding.cpp::TryRecordTranslatedComputeOptimized` 已用 `OptResolvedTableInfo::preparedAccess`/lease 记录已完成的访问类别，重复 root slot 只准备未覆盖类别；`RefreshComputeTableUmaBuffersSmart` 已优先消费完整摘要。剩余是 UserData 解析、物化、UMA/texture 刷新及 UAV alias/write range 在同一提交内复用同源访问集，避免在不同子阶段重新解码相同 token 或重建已证实的资源区间。物化修改镜像后仅重验受影响范围；未证明的后缀继续按全范围分批处理。禁止用较小窗口或经验表长度缩减实际访问。
- **[P1] 384 槽 reuse-only 快路的重复探测。** `d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp:1379–1444` 先以 `kFastResolveMaxTableCount=384`、精确只读 Buffer 访问等条件尝试 `ResolveTranslatedTable(...,reuseOnly=true)`，未命中或可见 heap/span 不匹配再进入 scan + full resolve；`descriptors/descriptor_tables.cpp::ResolveGpuTableForTranslatedOnce`/`core/binding/descriptor_table_scan.cpp` 为实际证明入口。该阈值只控制优化尝试，不是合法描述符上限。统计 reuse-only hit/miss 与完整 resolve 的重复成本、实际表长分布；将首次查询的同源 lease/缺失证明传给后续，优先避免同一录制代次重复 lookup；在完整范围证明时评估 384 阈值是否仍必要。保留真实错误传播、half/raw/dynamic/CBV snapshot 区分，384/385 和超 1024 槽 GPU 回读。
- **验收**：固定 3D 工作量及静止菜单场景，按每次 Dispatch 的表解析/Token 读取/视图准备次数、`udResolve`、`tblUma`、`bindlessUma` 和 `mirrorSync` 分别测量；旧插桩中 `udResolve=27.90s`、`tblUma=7.08s`、`bindlessUma=11.00s`、`mirrorSync=21.80s`，只作归因基线。用 GPU readback 覆盖重复根槽不同访问类别、直接堆/租约、超过 1024 的尾槽、无重新绑定的 CPU 更新与混合读写。

#### 3.8.3 热路径过滤、范围证明与重复门控收敛
1. **[P0] 按纹理形状猜测离屏烘焙同步**：`d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp:779–904, 1883–1890, 2434–2439, 4037–4053`（`IsOffscreenTextureBakeDraw` / `FindDepthlessOffscreenBakeRtv`）与 `descriptors/descriptor_pending_commit.cpp:1107–1192, 1269–1359` 依赖 RT 尺寸/格式白名单、16:9/方形比例及表长 `<=64` 启发式决定是否同步刷出延迟纹理；需将必需同步收敛至真实有效读取槽、描述符内容代次与 backing readiness，启发式与时间预算仅控制后台预取。
2. **[P1/P2] GDKX 枚举/掩码与根常量边界**：`scarlett_compute_binding.h` 已在 `994f3d5` 升级为 64 位 `writtenMask` 逐字跟踪；保留 128 槽 title stage 对 64 槽 `stagedConstantsDirty_` 的下标守卫（`compute_recording.cpp:484–493`），并继续按本仓 GDKX 头核对 `D3D12XBOX_WAIT_FLAGS`（`cmdlist_barriers_queries.cpp:1271`、`queue_async_sync.cpp:534`）、`D3D12XBOX_EXECUTE_FLAGS`（`queue_async_sync.cpp:1512`、`queue_exec_present.cpp:2218, 4785`，两套枚举域严禁混并）及 `D3D12_BARRIER_LAYOUT` 双重转换（`cmdlist_barriers_queries.cpp:3330–3339`）。

3. **[P1] 真实顶点读取的重复几何解析。** `ray_query.rs::load_rq_triangle_vertex` 在各个受保护的顶点读取内重新取得实例、几何和基元索引，并重新创建 geometry SRV 句柄。六条真实 HWRT 样本均生成了多次相同 committed query 的索引获取。可在同一命中状态和支配范围内合并三角形地址解析。候选继续推进、命中提交或控制流合并时需重新建立证明。样本 `0683b22a46bf` 的命中选择值只可能为 0 或 8，其低三位恒为 0。结合保留的三角顶点顺序，已能证明部分动态偏移只取 0、12、24 字节。先把该来源和有限取值传给发射端，再移除重复比较。验收包括六条真实 DXIL 及候选、已提交路径的 GPU 顶点读回。
4. **[P2 条件性] 动态 TLAS 全表重建与广域代次耦合。** `d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp:319–408::ResolveDynamicTlasMap` 以 viewHeap、AS generation、全局 XMem mapping 和 `BufferMutationEpoch` 共同判断当前录制缓存；任一变动重新分配 snapshot/entries/address/rawViews、两个哈希表、AS/geometry leases，并复制 map。`d3d12_xs/hwrt/scarlett_hwrt.cpp:2063–2118::SnapshotDynamicTlasBindings` 在 AS shared lock 内遍历 `liveTlasKeys_`、获取各 version 引用、锁外排序和 alias 归并。动态特性在当前实机 Pack 未默认启用（见运行时 §1.2），先解决逻辑尾槽身份合同；开启候选后按同 AS 版本/heap 独立测量重建频率，若无关 Buffer/映射更新造成大量重建，复用现有 AS 版本快照及其真实 VA/PFN 依赖，分别缓存稳定的 CPU 映射与每录制 heap 租约；禁止缓存裸指针跨 fence、取消映射代次验证或在旧租约仍在途时重写。

#### 3.8.4 [P0] 统一物理资源访问合同与录制期计划

**结构性缺口与源码入口**：XMem 发布物理布局，`scarlett_resource_registry.h` 记录原生投影和登记身份。`TryRefreshTableUmaBuffersFromSummaryImpl` 仍使用全局 BufferMutationEpoch 判断表摘要是否需要重新验证。`CollectDirectBufferSrvViews` 只在可见堆结构或绑定范围证明改变时重建共享计划。Buffer 登记变化仍可令同堆的无关范围重新验证。现有 `BuildSubmissionUmaPlan` 保留各录制的引用，并在录制锁外统一合并共享计划及普通访问区间。后续以实际范围依赖缩小登记变更的影响，覆盖当前 C03 混合所有权残余（[运行时审计](D3D12_RUNTIME_REWORK_20261208.md) §3.1）。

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
| **P0/P1（UI 及长尾）** | §3.4(1) 静止 UI 跨帧复用覆盖率；§3.5 A06 普通维护退出帧关键路径 | 静止且绑定不变的菜单每帧新租约趋近 0，`allocs/Present`、原生 CopyDescriptors 次数及 P95/P99 下降；常规维护预算与真实紧急回收分开。 |
| **P0/P1（每次 Dispatch CPU 成本）** | §3.2 未决槽回退成本、结构与数据代次、§3.8.2 Bindless 增量集合和表读取、§3.4(2–3) Root 模板/Shadow 池 | 以摘要命中率、每次扫描及分配次数、`udResolve/tblUma/bindlessUma/mirrorSync/postShd` 下降验收；不得以遗漏合法槽、全局失效或跳过脏写代替优化。 |
| **P1（剩余运行热路径）** | §3.3 空代次快跳与桶回收；§3.5 A06 子步骤及 HWRT 子分配；§3.8.3 离屏同步证明和几何解析复用 | 优先删除重复调用/状态，GPU readback、跨队列退休、资源记账一致；原有诊断保留必要采样且正常关闭路径无新增成本。 |
| **P2（启动、编译、外围结构）** | §3.7 PSO 库加载归因及[系统审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md) 的编译耦合和启动优化 | 独立验证启动/编译指标，不占用帧率主线优先级；已通过预热的实机以真实 3D/菜单帧耗时为目标。 |

任一改动若引起资源身份误复用、GPU byte/像素退化、`rec_fail/close_fail > 0`、lease/Fence 提前释放或设备移除，立即停止扩大并回退隔离。所有构建、转译与预热并发合计严禁超过主机物理核心的一半（8 核）。
