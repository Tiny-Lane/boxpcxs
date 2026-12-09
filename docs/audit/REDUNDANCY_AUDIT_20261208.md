# BoxPCXS 冗余与待解决问题审计

- 最近复核：2026-12-08 22:54（项目机器 UTC+08:00），HEAD `1b8f3e4`，生产改动 `3137064`，文档 `dba4007`；工作区另有其他代理正在处理的 Step 2c 后续差异。本轮复核仅修改文档。19:54 的 Wave 3 源码冻结是历史检查点。
- 本清单追踪剩余未解决事项、Wave 3 源码收口（待 `V01`/`V02` 构建与门禁验收）及统一验收；已确认消除的早期条目及正常兼容边界保留在 Git 历史中，不重新编号未结项。
- 验收口径：Wave 1/2 已有 33 项原问题完成静态收口；Wave 3 已对 19:31 复核列出的全部 16 项源码改造/核查项（`N01–N12`、`T03`、`T16`、`E09`、`H04`）完成静态收口并标记为 `CLOSED-SOURCE`（旧符号与废弃测试文件全局搜索零残留，`d3d12_xs` 代码 `IsTestProcess` 零残留，`git diff --check` 通过）。此处关闭的仅为静态源码问题；所有行为与门禁有效性必须通过 R35 Stage 2 之后的 `V01`/`V02`/`V03` 重新构建、全量 CPU/GPU/SDK 测试与实机验收，未当作回归通过。
- 当前部署 `d3d12_xs.dll` 已更新到 22:33（6,797,824 字节），多项测试 exe 更新到 22:33–22:34；生产清理与测试改造已分别进入 `3137064` / `1b8f3e4`。已有 R36 Step 1/2/2b/2c 实机与 22:47 手动运行证据，但不能据构建时间断定全部工作区差异均已部署。最新两次出现 `DXGI_ERROR_DEVICE_HUNG`，完整验收未通过。具体复核见下一节；新的 D3D12 正确性/性能方案见 [D3D12_RUNTIME_REWORK_20261208.md](D3D12_RUNTIME_REWORK_20261208.md)。
- 源码范围：D3D12、XMem/UMA、Descriptor、Backing、HWRT、PSO、XGameRuntime、测试及相关 Runner/ViceBox。普通命名死代码已进行三仓库直接引用与导出/回调核查；完整 C++ 编译链接可达性与全量 GPU 回归待 `V01`/`V02` 验证。定位以符号为准。

## 0. 22:54 复核结论：尚未全部完成

以下覆盖本文件现存 54 个编号（包括 10 个重复职责矩阵项）。按现有状态与本次源码、产物和日志复核分类，不将同一任务在多个小节重复计数。

| 范围 | 数量 | 当前结论 / 证据 |
|---|---:|---|
| `N01–N12`、`T03`、`T16`、`E09`、`H04` | 16 | 源码收口已提交；抽查旧测试分叉、孤立探针、pinned 字段及死 helper 无现役引用，合并 case 仍存在。保留 `CLOSED-SOURCE`，全量当前构建及门禁 receipt 待归档。N04 标明的 ViceBox CLWB hook 仍需独立确认是否有消费者。 |
| `R01–R05`、`R07`、`M01–M05` | 11 | 已接入生产代码；R36 实机只提供部分验证，不能升级为 CLOSED。R05/M01 仍有 Step 2c 后续一致性调整与设备挂起回归；R01/R03/R04 热路径重复调用仍高。 |
| `R06`、`H02`、`S01`、`S03–S09` | 10 | OPEN；源文件/旧说明仍在。R06 的现有 generation fast reuse 未产生运行命中；其后续方案对应新计划 P01/P02。 |
| `H01` | 1 | MIGRATE；运行时迁移 helper 和 Runner 平铺/active 回退仍有调用者，先迁移再移除。 |
| `R08`、`R09`、`M06` | 3 | INVESTIGATE；需要所有权/消费者证明和实测，不能直接删。 |
| `D01–D09`、`D11` | 10 | 跨文件职责合并仍待完成；不把已有统一 case registry 等同于 fixture/测试 TU 去重。 |
| `V01–V03` | 3 | V01 部分构建已有证据；V02 完整可复核门禁结果待归档；V03 已有实机与计数对比但未满足稳定性、固定场景和阶段性能采样要求。 |

**具体尚存证据：**

- H01：`translated_graphics_bridge.cpp:1520/1539/1566` 的 `PromoteLegacyGraphicsWarmFile`、`WritePackMigrationMarker`、`WritePackActivePointerOnce` 仍有调用；`boxpcxs-runner/pipeline/precompile_shaders/precompile_shaders.cpp:989` 仍使用平铺目录；同目录 `warm_processes.py` 与 `test_warm_processes.py:172–189` 仍保留兼容回退。不要直接删除有消费者的兼容入口。
- H02：`translated_shader_cache.cpp:734–736` 仅接受 PCSH V2–V4 record，而 `vicebox/tools/shader_cache_transcoder/README.md:154` 仍写 runtime 支持 v1 record；这是文档待同步，不要求修改 Shader 转译器。
- R06：Step 2b `totalAllocCount=1399864`、`tableSyncs=1298140`、`mutGenReuse=0`；UMA refresh=24709968。R09：`plRb(c=1214 ok=0 noP=1214)`，旧空查询尚有热路径工作量。
- S01/S03/S04/S07/S08/S09：`test_binding_uma_coherency.cpp` 仍约 19594 行，`TestPhase30R14UmaCoherencyFixes`、`TestBugBComputePsoFailClosedAndIndirectGpuOracle`、`TestBugDDepthTwinsAndCrossQueueGpuOracles` 仍为大函数；`RunR23UmaMemOracle`、`RunR28P0VisualClosureOracle`、`CheckPageDirectoryCorePipeline`、`CheckNeutralGrayGpuParity`、`TestAllocatorFencesAndDescriptorsSuite` 均仍存在。S05/S06/D01–D09/D11 继续按下文迁移具体 fixture 与独立断言，不能只改 case 名称。
- E09：`test_fault_backlog.cpp` 已从 git 和 build target 移除，三项 case 已在 `test_uma_write_watch_cpu.cpp:1539–1549`。本地 build_ninja 还残留 12-02 的旧 `d3d12_xs_fault_backlog_test.exe`，属无 target 的历史产物；待主代理清理构建目录时移除，避免误删当前运行/验收产物。
- V01/V02：`1b8f3e4` 提交标题记载 gate 221/221，但提交消息不含完整逐项 receipt；本轮读取了现有 build manifest（14 test specs）、case 源码、DLL/import/export/test exe 时间戳。部分 exe 仍为 20:27–20:57 构建，且当前源码持续修改。未主动重跑全量构建或门禁（由主代理协调）；要求保存对应源码/产物指纹的 `CASE_RESULT/SUMMARY` 和 SDK ABI 结果，不能据提交标题判定当前全部通过。
- V03：Step 2b 260 秒无崩溃、record/close fail=0、aliasCopies=79（35.08 MiB），但平均 1.1 FPS，GPU 平面第 181/193 帧近黑；Step 2c 139.75 秒后设备挂起，22:47 手动运行亦 `DXGI_ERROR_DEVICE_HUNG`，两次 DRED breadcrumb/page fault unavailable。证据见 `vicebox/runner/build/verify_xss720p_fsr_r36_step2{,b,c}/` 与 `play_sessions/launcher_20261208_224405_telemetry.txt.dred.txt`。当前不得宣布全部验收完成。

后文保留 19:54 时的源码收口与既有 ID，凡“待 R35 Stage 2 后”均指尚需当前版本的完整验证，R36 已有部分实测不等于 V01–V03 全部完成。新性能/正确性工作详见 [D3D12 改造方案](D3D12_RUNTIME_REWORK_20261208.md)，关联旧 ID 而不复制冗余待办。

- 2026-12-09 后续死代码扫描：删除 `scarlett_alias_pool_heap.h` 的 `RangesOverlapU64`，`scarlett_physical_budget.h` 中四个无调用的 Kept Cache 增减及 Streamed Heap taken/free 查询接口，`scarlett_command_submission.h` 的三个无调用队列状态访问器，以及 `translated_indirect_clamp.{h,cpp}` 的 `NeedsSourceUavSync`、`LastOpenEmittedTargetedUav` 和只写不读的 `lastOpenEmittedTargetedUav_`（保留实际 targeted/global UAV barrier 分支、同步状态和队列诊断快照）。五个源码文件净减 79 行；跨项目精确检索无外部调用，修改后精确符号检索零残留且 `git diff --check` 通过。Ninja 重新编译并链接 placement policy、indirect payload、allocator fences 三个测试，CPU/GPU/XMem 专项门禁共 42/42，0 失败、0 跳过、0 blocked。未重链、部署运行时 DLL，完整门禁及实机验收仍归 V01/V02/V03。

- 2026-12-09 深层调用链复查：删除无调用的 VRAM override 写入口和由其独占的三个恒为零的 atomic 字段及分支，保留环境变量覆盖（含显式零 kept 限额）；移除五个旧预算访问/标记接口。删除无入口的 GPU Keep-Awake Shutdown -> stopRequested 链及只写帧编号，保留 worker 的实际退出/设备移除检查。删除未使用的资源拓扑接口、Pack 文件名存储、FNV wrapper、IsScene3DActive 和 RetainTransferResource 包装；合并 TextureContentStore 的内容命中及已有绑定共用记账，保留实用索引和别名路径。三个项目的符号调用与导出边界已核查；本次三批生产代码合计净减约 352 行，不含测试增补。重编译、重链 DLL 和门禁通过，未部署及启动游戏。

- 门禁瘦身：旧严格门禁 285 项累计 case 时间 74.59 s，三个 15 s queue timeout 与一个 5 s PSO timeout 合计约 50.5 s。新增显式 `-Gate quick`，保留默认/strict 完整集合，拆分 PSO budget-bypass 与 timeout recovery。当前工作区同一轮构建后 quick 284/284（23.67 s）、strict 288/288（84.33 s），均为 14 个套件、0 fail/skip/blocked；逐项 ID 差集恰为 suspend/list reset/allocator reset/compute urgent demand 的四项真实长超时回归。未缩短生产超时。上述时间为 case 累计而非构建墙钟；日志位于 `%TEMP%/pi-bash-077dcc2e37efec9d.log` 与 `%TEMP%/pi-bash-497f73f3f46bc0ef.log`。

- Descriptor 压测再减负：`descriptor_test_access.h` 复用生产规范化与哈希，仅对目标 shard 插入，逐个校验预测 hash 与真实 intern hash 一致。CPU CRIT-1 保留全部九类保护 token、每个目标 shard 18432 次插入和 stale/reclaim/epoch 断言；GPU eager SRV 用例真实插入 16385 次即复用记录（1044324 个候选），另 512 次同 shard 插入，断言确有批量淘汰且 epoch 增量不超过 4，保留真实 GPU 回读。最后一次 test-only 修改后重编译链接专项 2/2：GPU 404.70 ms、CPU 212.06 ms，合计 616.84 ms。前述整套 quick/strict 成绩属于这次 test-only 优化之前，最终实机、独立 SDK ABI 与性能验收仍保留。

- 2026-12-09 本轮多层可达性清理：扫描 441 个 C/C++ 文件，并跨 BoxPCXS、ViceBox、Runner、Demo 及 Demo Runner 核对符号引用。删除无读取者的 `OrderedAsyncSubmitLane` 两个统计 atomic、Descriptor 后台纹理队列代次和 HWRT `budgetFrame_`；删除 `CollectActiveTitleQueueFences`（现用模板 `CollectActiveTitleQueueFencePoints` 保留）、`HasIdleTrimHook`，以及测试 runner/fixture 无消费者状态。进一步确认 `PendingMergedExec` 的构建、积累、flush 和状态复位仅由旧测试维持，删除整条路径并将用例收口为 `indirect_write_log_and_walking_window`，保留真实 LiveBatch、Walking Window 与写入失效断言。GPU Detile 的 `BakedUploadInput` 唯一写入者为历史测试，真实 `uma_texture_ahead.cpp` 创建的 Job 仅使用 CPU 源地址；删除预烘焙分支、单请求转发包装和专属统计，保留批量上传、队列和 Fence 保活、布局及范围检查。测试转入真实批量入口，仍覆盖单请求、多请求、空源拒绝和异步 ring 恢复。本轮 19 个源码/测试文件按实际编辑净减 433 行，不计其他并行修改。最终 DLL 重新编译链接，Quick 284/284（14 套件，结构化 case 累计 20.337 s），`gpu_xor` 与 `gpu_sdk` 各 1/1，分别验证 18 组布局、5,262,601 字节、200 次生产 dispatch，SDK 地址/CPU detile/GPU readback/逆向 tiling 一致且相邻 mip 与 padding 保持；`git diff --check` 通过。Quick 日志 `%TEMP%/pi-bash-ed332262bfc94af1.log`。本轮首次测试编译遗漏后续 ring fixture 的首纹理引用，修复后门禁通过。未重跑 Strict、独立 SDK ABI 或游戏；当前仍有并行未提交变更，未混合提交或部署。

- 2026-12-09 07:44（北京时间）：将上段的 19 文件清理从已有和并行工作中剥离，[原 Quick 日志](../../../vicebox/runner/build/user_cleanup_20261208_2340/quick-original.log) 对应第一批 `2e28083`（13 文件，-110），[后续 Quick 日志](../../../vicebox/runner/build/user_cleanup_extra_20261208_2342/quick-original.log) 对应加入 Indirect/Detile 清理的工作区；新增提交 `a711517`（6 文件，-323）。两笔仅本地、原工作文件未改，索引为空。[私有产物专项复跑](../../../vicebox/runner/build/user_cleanup_extra_20261208_2342/spot-check/receipt.json) 3/3（Indirect write-log/walking window、gpu_xor、gpu_sdk），不把工作区构建当作干净提交重测，未跑游戏。另查到 `bakedJobs`、`bakedBytes` 仍只有零值声明，本次没有把额外修改混入提交。

- 清理提交收口：早期生产路径与 TextureContentStore 计数归并、对应断言已单独提交 `3e9161a`（20 文件，+78/-411）；Quick 门禁及 Descriptor 容量测试减负已单独提交 `ece0bd3`（9 文件，+98/-47）。连同 `2e28083`、`a711517`，上述清理源码与测试均已进入本地 main。并行功能修改仍留在原工作区；提交基于已验收的集成工作区改动，未将其视为独立干净树重测结果。

- 2026-12-09 后续预算冗余收口：`ee00f61` 移除平滑 trim 计划无人读取的输出，保留真实 trim/drain 决策；`7ab2d23` 移除 upload headroom 写后无读的转抄链，保留实际 local pressure、放置/回收和 Stats 计数。两批净减 67 行；[首批回执](../../../vicebox/runner/build/larp_positive_20261208_2359/standard/receipt.json)的 physical-budget-cpu 1/1，[第二批回执](../../../vicebox/runner/build/larp_positive_20261208_2359/r2/receipt.json)的 physical-budget-cpu 与 discrete_gpu_optimal_l1 2/2；第二批重编测试，没有重链 DLL。按冻结工作区证据验收，仅本地提交，不计作新的 LARP 行为差异，也不作整套门禁或性能结论。

### 2026-12-09 第二轮清理：三项分开验收

| 小组 | 清理结果 | 验收 |
| --- | --- | --- |
| 间接测试公共 fixture | `bcec869`：删三个只转发既有共享 helper 的局部封装，64 次调用保持原参数，14 个 case 注册不删；仅测试，净减 18 行。 | [单补丁实机回执](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/fixture-verification/receipt.json)：RTX 4070 两个目标用例 2/2，无跳过，未跑全套。 |
| 清理计划 R17（Alias Twin WriteEpoch） | `15e9ad6`：删除只转发的声明与实现，唯一测试的 7 个读取直接走同一 tracker，同一 acquire。保留写入、未知写失效、同步和所有现用断言。 | [原 fixture](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/r17-verification/receipt.json)：`texture_state_alias_epoch` 正向通过；运行时及测试重链。 |
| 预算 SnapshotStats 的写后不读尾链 | `3a951f6`：删 15 个无人读取输出+1 个目标值转存、相关私有估算和常量；净减 115 行。现有真实 DXGI/回收/驻留门槛，真的计数和遥测格式未改。 | [CPU](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/budget-verification/budget-cpu.log) + [硬件 WDDM P08](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/budget-p08-verification/budget-hardware-p08.log)：正常小纹理用例，保持 Required 与默认/提高优先级；不等于实际驱逐、帧时间或内存收益。 |

历史 `6a79f77` 已处理原计划 R03–R10，不在这一轮重复计数；R18 真实开关仍保留。P08 独立观察入口和旧测试差异、已有编译前置单独记录而未纳入清理补丁。下一轮只读候选：`ScarlettPlacementDecision` 的复制 staging tight cap 从预算→上传策略→placement 只有写入、未见决策读取；应与实际使用的 staging trim/16–32 MiB 门槛分开验证。`shouldReclaimL1`、`deferGpuLanding` 则还有测试读取，迁移真实路径后再收口；不按死字段直接删。

## 1. 状态与优先级

| 状态 | 含义 |
|---|---|
| CLOSED-SOURCE | 已完成源码删除、迁移或隔离并静态核对通过；**尚待 `V01`/`V02` 重新构建与全量回归验收** |
| INTEGRATED | 已接入新链路，待行为/性能验收 |
| OPEN | 已有直接源码证据，剩余问题明确 |
| MIGRATE | 需迁移有效调用者、测试或工具后删除 |
| INVESTIGATE | 已定位风险或重叠，需进一步证明后处理 |

P0：正确性、验收失真和高频路径；P1：维护/资源/中高频开销；P2：组织与冷路径。保留 ABI、真实硬件 fallback、独立 GPU oracle 和必要同步，不为减少行数而删除契约。

## 2. 生产热路径冗余与新架构收口

### 3.1 已接线但需要验证的高收益工作

R34（300 秒）基线：UMA refresh 27,653,879 次、延迟登记 memo 27,600,475 次、Buffer SRV 扫描 50,017,556 次、materialization history hit 64,234,797 次、tableSync 1,311,628 次、dynamic lease alloc 1,448,237 次、aliasCopies=0、aliasPlanRetries=534、aliasPlanSnapshots=211，平均 1.1 FPS。memo 是延迟登记，不是已省去整个解析链路。R26 的 mirrorSync 9.46 s、UMA prologue 4.55 s、user data 4.31 s、materialization 3.82 s 和 alias planning 1.43 s 为累计阶段时间，可能互相包含，不可相加换算 FPS。

| ID | 优先级/状态 | 位置与当前实现 | 收口要求 |
|---|---|---|---|
| R01 | P0 / INTEGRATED | `core/queue_state/queue_exec_present.cpp`、`core/uma/uma_buffer_refresh.cpp`：统一 SubmissionUmaPlan，替换两次 Deferred Refs 收集。 | 一次收集、派生 wait ranges、合并上传；等待后验证实际映射变化，不重复完整收集 |
| R02 | P0 / INTEGRATED | `uma_buffer_refresh_state.cpp`：统一 GPU Write Journal；移除 lease 二次独立发布。 | Root、Table、Bindless、Counter、Shadow、Alias 的范围全部入同一 journal，不能漏掉合法写入；同一批次合并发布一次 |
| R03 | P0 / INTEGRATED | `uma_buffer_refresh_internal.h`、`RefreshUmaBufferRange`：CmdListBindingCache。 | 按 list identity/recording generation、binding token、访问区间及 remap/Forget 代次复用；检查热路径解包、shared_ptr 和锁数量 |
| R04 | P0 / INTEGRATED | `descriptor_tables.cpp`、`descriptor_mirror_stores.cpp`、`queue_exec_present.cpp`：touched-heap 同步 + `DrainHeapDirectWorkLocked`。 | 只同步提交引用的 heap；同一工作项不重复 drain；后台纹理创建独立；保留必要裸写扫描；回归验证已移除的测试进程分叉 |
| R05 | P0 / INTEGRATED | `cmdlist_side_state.cpp`：AliasPoolGpuOwned fast-skip、shadow overlap check。 | 无独立 Backing 时跳过空规划；保留真实 alias copy、shadow 冲突及映射代次验证 |
| R06 | P1 / OPEN | `descriptor_tables.cpp`：仍需大量动态描述符 lease、内容 key 和 table 扫描。 | 引入可验证的 table mutation generation 快速复用；长期评估常驻 descriptor slot + index list ABI（Victory 同步修改，不把现有 PCSH pack 直接称为已完成的新 ABI） |
| R07 | P1 / INTEGRATED | `uma_upload/uma_auxiliary_queue_wait.h`、SparseCopyQueue、纹理 ahead/upload/detile：统一辅助队列等待。 | 检查是否还有重复 Signal/Wait、每个 queue 的 fence 去重及跨队列依赖；GPU readback 验收 |
| R08 | P1 / INVESTIGATE | 多个 Backing、shadow、root pool、staging、recycler 的内存所有权。 | 按物理分配身份和真实 consumer 建立统计，消除已证实重复 backing；不同布局、可写投影、fence 生命周期仍是独立分配的合理理由 |
| R09 | P1 / INVESTIGATE | R34 `plRb(c=888 ok=0 noP=888)`、`aliasCopies=0`；旧 placed readback/alias 空查询仍可能进入。 | 检查已知 GPU-owned 和无 proxy 的 fast-skip 覆盖；以真实调用计数及消费者证明为依据，不删除整个 readback/alias 机制 |

### 3.2 显存相关的重复分配/回收

R34 末次 DXGI Local 6197.9 MiB / budget 6732 MiB，Non-local 1773.2 MiB；SRV Texture 2517.4 MiB，UMA L1 1306.2 MiB，Internal L1 309.8 MiB，GPU upload pools 524.5 MiB，placed texture heap 2084 MiB。各口径有重叠，不可直接求和。旧 reserved tile heap 1796 MiB，映射 1657.8 MiB。新架构不能直接用这些旧分类判定实测收益。

| ID | 优先级/状态 | 问题及目标 | 验收要求 |
|---|---|---|---|
| M01 | P0 / INTEGRATED | `memory/scarlett_alias_pool_heap.h`：提高 PFN alias 共用 heap 覆盖，避免 Late Placement/Remap 产生重复 layout。 | 物理独占 bytes、旧布局 fence 退休、Tier1/2 分类、独立 backing fallback 统计 |
| M02 | P0 / INTEGRATED | `srv_backing_texture_store.h`、`srv_backing_uma_texture.cpp`：内容摘要共享、kept cache、Mip overlap GPU copy。 | 内容身份包括格式/尺寸/layout/Mip/代次；GPU 写入的内容不能当不可变纹理共享；hash/读入成本和 cache hit 单独统计 |
| M03 | P0 / INTEGRATED | `scarlett_sparse_buffer_pool.h`、`srv_backing_decode.cpp`：稀疏 Geometry 替代 176 个满载旧 slab。 | 稀疏虚拟容量与物理 commit 分离；实际映射、有效字节、reclaim 和 upload ring；保留 transient ring 及硬件 fallback |
| M04 | P1 / INTEGRATED | `hwrt/scarlett_hwrt.cpp`：AS slab、共享 scratch/TLAS/position backing。 | AS alignment、地址稳定、TLAS pin、GPU 使用后释放；区分 packed BLAS 与真实 sparse positions |
| M05 | P1 / INTEGRATED | `scarlett_physical_budget.h`、`scarlett_vram_budget.cpp`：四类物理预算管理。 | 以实际分配 Lease 记账，统一 trim 决策；避免旧类别双计，见 H04/N09 |
| M06 | P1 / INVESTIGATE | 参考 LArp 的明确 CPU/GPU 所有权、Graphics Heap 事件驱动上传、按实际消费者分类 readback、精确 Root SRV span。 | 仅对写入事件覆盖已证明完整的资源去掉被动检查；不降低纹理质量、不强制丢弃活跃资源、不截断未知访问范围 |

LArp 参考：`../参考/larp/crates/larp-gpu/src/{poolheap,mips,pieces,sparse,cardmem,shadow,heapfeed}.rs`。poolheap 源码记录 530 个资源从 1072 MiB 降为 387 MiB；仅为参考项目证据，不直接套算 BoxPCXS 收益。LArp GPLv3、BoxPCXS Apache-2.0，应独立实现设计思想，不直接复制参考实现。

## 3. 尚存历史兼容与旧适配层

| ID | 优先级/状态 | 确切位置、证据 | 建议及删除前条件 |
|---|---|---|---|
| H01 | P1 / MIGRATE | `translated/translated_graphics_bridge.cpp:1529–1618, 3334–3459, 3534–3551`，`PromoteLegacyGraphicsWarmFile`、`WritePackMigrationMarker`、`WritePackActivePointerOnce`、legacyDirectory/fromLegacy/legacyRemaining。静态盘点证实磁盘 `warm_graphics_v1` 已无平铺 `.gpr`（`flat_gpr=0`，12 个 `pack_<16hex>` 子目录 + `.active` 指针），但 `boxpcxs-runner/pipeline/precompile_shaders/precompile_shaders.cpp:989` 仍硬编码平铺路径，`warm_processes.py:220–256` 与 `test_warm_processes.py:145–197` 仍读取 `.active` 与平铺回退。 | 留待 Wave 3：先将 `precompile_shaders.cpp:989` 迁至 `pack_<fp>` 并将平铺迁移移入离线工具，再删除运行时 `PromoteLegacyGraphicsWarmFile`/`WritePackMigrationMarker`/`fromLegacy` 扫描；在 `warm_processes.py` 与测试去掉 `.active` 回退前暂保留 `WritePackActivePointerOnce` 与当前 `warm_graphics_v1/pack_<fp>` 目录。 |
| H02 | P2 / OPEN | V1 record 解析已删除；`translated_shader_cache.cpp:734–785` 只接受 V2–V4；但 `../vicebox/tools/shader_cache_transcoder/README.md:154` 仍称 runtime 支持 V1。旧审计记录现有 36,809 条 pack records 无 V1。 | 同步转译器文档并在 V01 校验现用 pack；保持 `PCSHPK01` header version 1 与 V2–V4 record。 |
| H04 | P1 / CLOSED-SOURCE | `scarlett_physical_budget.h`、`scarlett_vram_budget.{h,cpp}`、`srv_backing_uma_texture.cpp`、`test_indirect_payload.cpp`：已明确并文档化双口径零双计契约（`TagStreamedSubHeap` 为物理 placed-texture `ID3D12Heap` COM lease -> `streamedHeapTotal_`；`RecordSrvTextureAlloc/Free` 为逻辑唯一常驻 SRV 字节 -> `Pool::Streamed/Card`，由 `PhysicalMemoryAccount::Snapshot()` 自动扣减对齐无双计），`SetVramBudget` 同步 `SetKeptCacheBytes`，并新增纯 CPU 回归用例 `physical_budget_streamed_accounting_cpu` 覆盖隐式/显式 piece 记账、committed 溢出、对称释放与 kept 截断。 | 待 R35 Stage 2 后执行 `V01`/`V02` 重新构建与全量预算/释放对称回归验收。 生产 placed 与 standalone 混算仍开放，见 [H04a/H04b](D3D12_RUNTIME_REWORK_20261208.md)；本行关闭的只是原记账契约与显式测试。 |

## 4. 剩余测试专用生产路径

| ID | 优先级/状态 | 证据及剩余处理 |
|---|---|---|
| T03 | P1 / CLOSED-SOURCE | `translated/translated_runtime_helpers.h`、`scarlett_translated_shader_cache.h`（3处）、`translated_root_signature_cache.cpp`（1处）、`translated_pipeline_library.cpp`（6处）、`translated_pso_scheduler.cpp`（8处）：已消除 `d3d12_xs/**` 全部剩余 18 处 `IsTestProcess()` 配置缓存绕过（全局 `d3d12_xs` 代码 `IsTestProcess` = 0），统一为启动参数 `PC_COMPAT_D3D12_DYNAMIC_CONFIG=1` 与显式 RAII `ScopedTranslatedDynamicEnvConfig`，并在 `test_pcsh_contract.cpp` / `test_pso_pipeline.cpp` 新增默认缓存与覆盖回归。待 `V01`/`V02` 构建与运行验收。 |
| T16 | P1 / CLOSED-SOURCE | 经核查 `xgameruntime/xgr_gamesave_storage.cpp`：`StorageTestHook` 严格受 `#ifdef XGR_GAMESAVE_STORAGE_TEST` 编译期隔离于匿名命名空间，`xgameruntime/build.ps1` 构建生产 `xgameruntime.dll` 从不开启该宏，`xgameruntime.def` 零测试导出；全部 5 个故障注入点（`Write`/`Flush`/`Rename`/`Delete`/`Published`）均由 `test_gamesave_storage.cpp` 实测覆盖（含短写、满盘与子进程崩溃恢复）。零死代码且零公开 ABI 暴露，按原样保留。 |

## 5. 测试入口剩余事项

12 个统一结构化 D3D12 测试入口已完成共享 runner（`N02`）与构建门禁（`N03`）改造，`test_fault_backlog.cpp` 已合并删除（`E09`）；均待 `V01`/`V02` 构建与全量门禁验收。

| ID | 优先级/状态 | 收口详情与待验证项 |
|---|---|---|
| E09 | P2 / CLOSED-SOURCE | 已将 `test_fault_backlog.cpp` 的全部 3 个 CPU 内存契约用例（`fault_backlog`、`arena_refresh_mask`、`physical_readback_range`，保留 30/30 边界断言）并入 `test_uma_write_watch_cpu.cpp`（共 10 个命名用例，采用 `test_common_runner.h`），删除源文件 `test_fault_backlog.cpp` 并从 `d3d12_xs/build.ps1` 移除独立 target。待 `V01`/`V02` 重新构建与回归验收。 |

## 6. 职责过宽与历史轮次测试重组

下列是审计时的函数/区段规模，行数是近似；应按行为分组，不追求固定文件大小。

| ID | 状态 | 位置 | 问题 / 收口状态 | 拆分归属 |
|---|---|---|---|---|
| S01 | OPEN | `test_binding_uma_coherency.cpp:15054–17862`，TestPhase30R14UmaCoherencyFixes，约 2812 行 | Part A–N 含 GPU write、RO guard、UAV clamp、generation、RootPool、bindless、retirement、500k descriptor allocator、view counts、纹理。 | UMA Journal / WriteWatch / Root Binding / Descriptor Allocator & Mirror / Resource Retirement / Texture Backing |
| S03 | OPEN | `test_binding_uma_coherency.cpp` TestBugDDepthTwinsAndCrossQueueGpuOracles (~834 行)、TestBugBComputePsoFailClosedAndIndirectGpuOracle (~646 行) | 历史 bug 名称包含多个独立 contract。 | Depth Format/Twin & Queue Integration；PSO Fail-Closed 与 Indirect GPU Producer/Consumer |
| S04 | OPEN | `test_writable_alias_gpu.cpp` RunR23UmaMemOracle (~553 行)、RunR28P0VisualClosureOracle | 混合 texture map/unmap、explicit zero、readback、format、budget。 | Texture Map/Unmap、GPU Readback、Texture Layout、Lossless Reclaim |
| S05 | OPEN | `test_binding_uma_coherency.cpp` Phase16–21（8429、9436、9611、9802、10155、10402 附近） | CBV hash、mirror、RO Guard、TokenInspect、neutral tex、shadow 分散。 | 基础 hash、RO-guard CPU、descriptor mirror GPU、token invalidation 各自统一 fixture |
| S06 | OPEN | 同文件 Phase6B/9A/12A/27/29；Phase7A/13A/14；Phase11A/26/29 | GPU written/readback、UMA ranges/dirty pages、Root buffer 的历史相邻阶段大量重叠。 | 分组参数化；CPU/GPU ownership、XMem/non-XMem、unaligned span、replay、queue/retirement 保留独立输入。 |
| S07 | OPEN | 已将多个 main 拆为命名 case，但仍有过宽函数 | `test_page_directory_refresh.cpp:1667` CheckPageDirectoryCorePipeline 约 2105 行；`test_texture_layout.cpp:1617` CheckNeutralGrayGpuParity 约 1220 行，另有 CheckUnalignedRawShadowGpuParity 744 行；`test_allocator_fences.cpp:256` TestAllocatorFencesAndDescriptorsSuite 约 717 行。 | 按独立正确性约束继续拆分并复用 fixture；不能只把旧 main 搬到大函数便判定完成。 |
| S08 | OPEN | `test_binding_uma_coherency.cpp` 约 1.9 万行（含新增 registry） | 绑定、UMA、Shadow、PSO、indirect、view、root、lifetime 同文件；链接 DLL inputs 维持大量内部依赖。 | 按功能拆 TU/测试 target；仅跨模块 integration 用例链接完整 DLL inputs。 |
| S09 | OPEN | `test_writable_alias_gpu.cpp` R23–R28；`test_binding_uma_coherency.cpp` PhaseB、--bug-a、--phase28 参数 | 以临时修复轮次组织长期契约。 | 行为命名，历史 bug ID 留注释/commit；新测试追加到实际所属模块。 |

## 7. 跨文件重复职责矩阵

以下属于重叠而非已证明完全相同。合并公共初始化、刺激、断言工具；不同边界参数、不同 API 层和独立 GPU oracle 必须保留。

| ID | 主要归属 | 目前分散位置 | 合并原则 |
|---|---|---|---|
| D01 | Descriptor Allocator | `test_allocator_fences.cpp:195–544`、Binding UMA Phase30 Part K `16268–16420` | 同一 allocator 的空间隔离/碎片/合并参数化；65k high utilization 与 500k/294912、pressure drain 和 post-drain best fit 是不同边界，全部保留。 |
| D02 | GPU Ownership | `test_indirect_payload.cpp:313–339`、QueueSync TestGpuOwnership、UMA Phase6B/9A/27/29/30 | Tracker 纯 contract 集中，GPU 实际读写与 migration 各为 integration。 |
| D03 | Root Binding | IndirectPayload Phase15（short-tail CBV）、Recording CPU、Binding UMA Phase11A/26/29 | 对齐、逻辑 span、token、root lookup、SRV/UAV split 的公共 case 表；保留实际 GPU readback 和 IA 投影测试。 |
| D04 | WriteWatch / RO Guard | `test_uma_write_watch_cpu.cpp`、Binding UMA Phase10/12/14/16–21/30、PageDirectory Phase15 | 基础 dirty tracking/Fault/RO epoch 独立 CPU 测试；真实 heap/arena、XMem remap 和 guard breakout 是集成 case，不能一并删除。 |
| D05 | GPU Readback | Writable Alias、Binding UMA、Page Directory、Queue Sync | 统一 readback fixture、range compare、fence wait、canaries；区分显式 copy、selective UAV、placed texture、cross-queue publication、leased remap。 |
| D06 | HDR / Texture Format | TextureLayout CheckHdrAliasTwin、`view_reconcile/test_packed_hdr_srv.cpp`、Binding UMA BugD | 统一格式 fixture；layout/tiling 独立、view cast contract 独立，真实 twin GPU copy/bytes 保留。 |
| D07 | Texture Content Store | `test_allocator_fences.cpp:546–611`、Writable Alias RunR25LosslessKeptCacheOracle、TextureLayout | 把 owner 隔离、kept promote/reuse、dead VA、live texture 保留归到 Texture Backing；物理 allocator fence 留 submission。 |
| D08 | PSO / PCSH / Root Signature | `test_pcsh_contract.cpp:462,532`、`test_pso_pipeline.cpp:152,231,977`、Binding UMA BugB | PCSH wire format/metadata/ABI 归 contract；pipeline cache/worker/fingerprint 归 PSO；绑定/执行 fail-closed 归 GPU integration。 |
| D09 | Queue/Fence | `test.cpp:587–1099,1262+`、Allocator Fences、Queue Sync、Writable Alias、PageDirectory | CPU fence contract、真实 delayed producer、cross-queue readback、allocator reset、recorded replay 分组；复用 device/queue fixtures，不删除不同公开 ABI 的验收。 |
| D11 | HWRT / Sparse / Placement | `test_placement_policy.cpp`、Writable Alias 中已拆分的 budget/sparse/AS/HWRT oracle | 纯 placement decision、物理 budget、稀疏 GPU 回读、真实 BLAS/TLAS 分离；不把不同资源类型当重复测试。 |

## 8. 删除边界

必须保留实际 GDKX ABI（含 deprecated vtable slot、导出和调用约定）、Legacy/Enhanced Barrier 合同、Tier/ReBAR/UMA/GPU_UPLOAD 硬件差异、真实独立 backing copy、shadow/twin、fence/lease、未跟踪写入扫描、remap/epoch 验证、现用 PCSH V2–V4 record 和 pack header v1。各不同 backend、GPU readback、canary、失败注入和 teardown Clear 保留。普通 Win32 与 XMem 共用 TestUmaMemo 参数化是合理覆盖，不是重复执行问题。只删除历史内部冗余。

## 9. 建议测试组织与执行方式

目标结构（分组而非强制每个目录一个 exe；保持 build tool 的正确依赖）：

```text
d3d12_xs/tests/
  abi/           GDKX ABI、exports、SDK oracle
  memory/        XMem bridge、WriteWatch、ownership、UMA ranges
  descriptors/   Mirror、CBV、Slot allocator、token/binding
  resources/     Alias、Sparse Geometry、Texture layout/backing、physical budget
  submission/    Queue、Fence、Readback、Retirement、allocator
  shader/        PCSH、Root Signature、PSO
  hwrt/          BLAS、TLAS、BVH、AS/Scratch/Positions
  rendering/     Draw、Compute、Indirect、HDR、Depth
  integration/   真实跨模块 GPU scenarios
  stress/        并发、OOM、长时间压力、perf benchmark
  fixtures/      device、queue、allocator、buffer、shader、readback、guard、clock/provider
```

统一 case registry 与 manifest：唯一稳定 case ID、suite、CPU/GPU/SDK 依赖、timeout、是否 mandatory、skip reason、返回状态。解析参数后才初始化 fixture；同一 case 在一次指定 suite 运行中只执行一次。CPU Unit 快速全跑，GPU Integration 在规定硬件上完整验收，SDK oracle 使用匹配 SDK，Stress/Performance 独立。禁止把完整 suite 作为单 case 的隐式前置；把确需共享的状态准备抽出成为 fixture，而非调用另一个完整 oracle。

## 10. 剩余工作与统一验收门禁

| 顺序 | 任务 | 范围与当前状态 |
|---|---|---|
| 1 | 验收真实性与资源正确性 | `N01`、`N03`、`N06/N07`：**`CLOSED-SOURCE`**（待 `V01`/`V02` 验收）；`R01–R05`：`INTEGRATED`（待 `V02`/`V03`） |
| 2 | 历史兼容与死代码 | `H04`、`T03`、`T16`、`N04`、`N05`、`N12`：**`CLOSED-SOURCE`**（待 `V01`/`V02` 验收）；剩余 `OPEN/MIGRATE`：`H01`、`H02`（ViceBox README 文档同步） |
| 3 | 合并测试与公共 runner | `N02`、`N11`、`E09`：**`CLOSED-SOURCE`**（待 `V01`/`V02` 验收）；剩余 `OPEN`：`S01`、`S03–S09`、`D01–D09`、`D11` |
| 4 | 新资源架构与回收 | `N08`、`N09`、`N10`：**`CLOSED-SOURCE`**（待 `V01`/`V02` 验收）；`R06–R09`、`M01–M06`：按 `INTEGRATED`/`OPEN`/`INVESTIGATE` 待 `V03` 实机对比 |
| 5 | 统一验收 | `V01–V03`：**部分执行，未闭环**（22:33 已有新版构建；当前完整门禁 receipt 待归档；Step 2c/手动运行 Device Hung 与缺少固定场景性能采样是实机阻塞，见 §0） |

| ID | 优先级/状态 | 统一验收要求 |
|---|---|---|
| V01 | P0 / INTEGRATED | R35 Stage 2 后统一重建全部 DLL/测试及调用者，验证 GDKX ABI、import/export、PCSH V1 record 拒绝、V2/V3/V4 现用 pack 加载、PSO、`E09` 目标移除及 `N12` 清理后零链接缺失；确认产物指纹与验收源码一致。源码闭合不能替代构建验收。 |
| V02 | P0 / INTEGRATED | 全量 CPU/GPU/SDK 门禁验收（通过 `N02`/`N03` 统一结构化 `CASE_RESULT:`/`SUMMARY:` 校验，确认 `N01` 无 `SKIP` 冒充 `PASS`）：覆盖 Submission Plan、GPU Journal、`t01-touched-heap-policy`（0/2 heap、native prefix fallback、裸 memcpy、64ms cadence）、RO 多 alias/remap、GPU_UPLOAD fallback、sparse geometry 4-frame/200ms retire 与 2s unmap、HWRT meshlet/AS/slab、纹理 live/kept/zero budget 与 `N06`/`N07`/`N08`（1D/Cube/3D/HDR 退休、全范围中页探针/ABA、>4096 公平游标）、`H04` 物理/逻辑记账、`N10` 并发 provider drain、`T03` 配置缓存、host-monotonic timestamp、`E09` 合并后的 `test_uma_write_watch_cpu` 等。 |
| V03 | P1 / INTEGRATED | 同场景、相同 shader pack/driver/FSR/分辨率对比 R34；记录实际 Draw/Dispatch/Indirect 工作量、CPU/GPU 阶段、DXGI local/non-local、Private Commit、物理 heap bytes 与有效 bytes。按工作量归一化，分别验证 R01–R05 与 M01–M05 的实际减少量；不以源码行数或单次调用次数推导收益。 |

删除前检查生产、测试、工具、函数指针、虚表、GetProcAddress、模板、条件编译、Runner 和 ViceBox；迁移有效断言，再删除旧接口。回归记录保留精确 GPU 字节、canary、queue/fence、remap、partial write、explicit zero、OOM/cache-only 与 alloc/free 对称性。完成某项真实验收后移除对应待办；不要保留已解决历史报告或重复 ZIP。主代理统一构建、实机与提交，勿覆盖并行工作。

## 11. 复核问题与 Wave 3 源码收口（19:22–19:54）

以下 `N01–N12` 均已于 Wave 3 完成源码修复并静态冻结，**全部待 R35 Stage 2 后由 `V01`/`V02` 重新构建与全量门禁测试验收**：

| ID | 优先级/状态 | 收口详情与待验证项 |
|---|---|---|
| N01 | P0 / CLOSED-SOURCE | `test_common_runner.h` 统一 `CaseOutcome::{Pass,Fail,Skip,Blocked}`，必选用例返回 `Skip` 自动升级为 `FAIL`（`mandatory_skip` 计数 + exit `1`），`Blocked` 恒失败；`test_binding_uma_coherency.cpp`（全部 `SKIP`/`return 0` 及部分子 oracle 静默跳过已替换为 `ReturnTestSkip`/`ReturnTestBlocked`）、`test_texture_layout.cpp`（`mixed_uma_read` / `sdk_*` / `gpu_sdk` 返回 `CaseResult::Skip` 且严格校验 `--xmem`）、`test_writable_alias_gpu.cpp` 等全部 12 个结构化套件均不再将 `SKIP` 记作 `PASS`。待 `V02` 运行验证。 |
| N02 | P1 / CLOSED-SOURCE | 新增纯 C++20 STL 轻量头文件 `boxpcxs/d3d12_xs/test_common_runner.h`（统一 `--list`/`--help`/`--case`/`--group`/`--require*`、去重选择、非法参数 exit `2`、`FAIL`/`BLOCKED`/mandatory `SKIP`/0 用例 exit `1`、机读 `CASE_LIST:`/`CASE_RESULT:`/`SUMMARY:`），全部 12 个结构化 D3D12 测试源文件已迁移接入（含 `test.cpp`、`test_binding_uma_coherency.cpp`、`test_writable_alias_gpu.cpp`、`test_texture_layout.cpp`、`test_allocator_fences.cpp`、`test_placement_policy.cpp`、`test_queue_sync.cpp`、`test_page_directory_refresh.cpp`、`test_pcsh_contract.cpp`、`test_pso_pipeline.cpp`、`test_indirect_payload.cpp`、`test_uma_write_watch_cpu.cpp`）。待 `V01`/`V02` 验证。 |
| N03 | P0 / CLOSED-SOURCE | `d3d12_xs/build.ps1` 已为全部 14 个测试 spec 标注 `Gate`/`Requires`/`OptionalDeps`/`StructuredRunner` 并新增 `-Gate <default|cpu|gpu|full|strict>`、`-RequireGpu`、`-RequireXmem`、`-RequireSdk`、`-ShowManifest`；`tools/ModuleBuildCommon.ps1` 的 `Invoke-BoxPcXsTests` 现流式解析 `CASE_RESULT:` 与 `SUMMARY:`，强制校验 `executed > 0`、`fail == 0`、`blocked == 0`、`mandatory_skip == 0`、`CASE_RESULT` 条数一致及必选依赖门禁（向后兼容其余 7 个模块 `build.ps1`）。待 `V01`/`V02` 实测。 |
| N04 | P1 / CLOSED-SOURCE | 已核对零外部消费并删除孤立探针：`core/d3d12_xs_cmdlist_graphics_state.cpp` 移除 `INDIRECT_MESH_PROBE_STATIC_OPS`/`captureStaticScissors`/`CaptureTitleScissorSet` 调用；`scarlett_descriptor_bridge.h`、`descriptor_shadow_pool.cpp`、`descriptor_tables.cpp` 移除 `INDIRECT_MESH_PROBE_GPU_DIR` 与 `RawSrvPublicationProbeEnabled` / `PublishedRawSrvBinding` / `captureRawSrv` 热路径分支（`-139` 行）；`docs/D3D12_INTEGRATION.md` 删除已废弃的 `TERRAIN_PACK_*` / `PACK_CLWB_*` / `GPU_DIR` 段落（保留现役 GBuffer capture、`sync_diag` 与通用 `INDIRECT_MESH_PROBE`）。注：`scarlett_sync_diagnostics.h:41` 保留 `CaptureTitleScissorSet = 80` 枚举编号以维持离线读取器 ID 稳定（零发送端）；`vicebox/title_hooks/vicebox_pack_clwb.*` 留待 Stage 2 后清理。待 `V01`/`V02` 验证。 |
| N05 | P1 / CLOSED-SOURCE | 已从 `scarlett_srv_backing.h` 与 `srv_backing_uma_texture.cpp` 删除无读取者的 `kMaxPinnedUmaTextureBytes`、`pinnedUmaTextureBytes_`、`maxPinnedUmaTextureBytes_`（全局 0 残留）。待 `V01` 构建验证。 |
| N06 | P0 / CLOSED-SOURCE | `scarlett_srv_backing.h` 与 `srv_backing_uma_texture.cpp`：将 `UmaTextureCacheNode::pinned` 改名为 `nonDowngradable` 以区分"活跃期不可降级"与"死 VA 可退休"；所有活跃纹理绑定统一进入 `umaTextureLru_` 参与 Step 1 死 VA 退休（完全 unmap 后进入 `kept`/释放，活跃引用继续保护），并在 `test_texture_layout.cpp` `pinned_policy_and_content_store_gpu` 新增 1D/Cube/3D/HDR 多 VA 共享与末次 VA 退休 GPU 回归。待 `V02` 验证。 |
| N07 | P0 / CLOSED-SOURCE | `scarlett_srv_backing.h`、`srv_backing_texture_store.h`、`srv_backing_uma_texture.cpp`：新增单调 `bindingToken`（插入及原地 mip 升级递增）、全范围页提交探针 `ProbeFullSpanHasCommittedBytes`（逐页检查 XMem 4K/64K 或 Win32 VAD，中间页仍提交时绝不误删）以及锁内二次校验 `MatchesDeadVaDetachIdentity`（复核 token + `resource*` + `hosted*` + XMem `mappingGen`）；`test_texture_layout.cpp` 新增 `dead_va_probe_aba_cursor` 与 XMem 三页中页存活回归。待 `V02` 验证。 |
| N08 | P1 / CLOSED-SOURCE | `scarlett_srv_backing.h`、`srv_backing_texture_store.h`、`srv_backing_uma_texture.cpp`：新增 `NotifyUmaTextureVaUnmapped` 优先提示队列（Phase 1A）与迭代器安全环绕游标 `deadVaSweepCursor_` / `IncrementalListSweepCursor`（Phase 1B，所有删除/LRU splice 自动推进游标），消除 4096 队尾冷项饿死后方死绑定的风险；`dead_va_probe_aba_cursor` 覆盖 5000 绑定公平推进与 splice 安全回归。待 `V02` 验证。 |
| N09 | P1 / CLOSED-SOURCE | `scarlett_srv_backing.h`、`srv_backing_uma_texture.cpp`、`uma_budget_trim.cpp`：`TrimKeptTexturesToBudget` 新增可选 `const CacheTrimDecision* precomputedDecision = nullptr` 参数，`uma_budget_trim.cpp`、`TrimTextureCacheToTotalBudget` 及 `InsertOrReuseUmaTexture`（且 `keptNow == 0 && freeHeapBytes == 0` 时直接跳过）均只计算一次预算决策；删除无调用的 `TextureContentStore::ComputeDefaultKeptCapBytes` 与 `kMaxKeptCapBytes`。待 `V01`/`V02` 验证。 |
| N10 | P1 / CLOSED-SOURCE | 全面加固并发 reader 生命周期：`scarlett_pipeline_binding.h` / `translated_pipeline_library.{h,cpp}` 将 `ScopedPsoLruFrame3dProvider` 改为 SRWLOCK 值存储 + 32 深 token 栈（无锁快速路径 + 析构排空并发 reader 且支持交叉 scope 正确恢复），`UnregisterIdleTrimHook` 新增 CV 排空与线程重入保护；`queue_exec_present.cpp` 为 `MirrorSyncCadenceState` 增加 `SRWLOCK` 排空并发时钟读；`srv_backing_decode.cpp` 核对 `SetUmaBufferSlabPoolClock` 等均为无状态静态函数指针 + acquire/release 原子读写，无栈悬空风险；`test_pso_pipeline.cpp` 新增 4 线程并发毒丸回归 `lru_frame3d_provider_lifetime_and_t03_config`。待 `V02` 验证。 |
| N11 | P2 / CLOSED-SOURCE | 已将 `test_writable_alias_gpu.cpp` 的 6 项 `ShouldPinUmaTextureFromEviction` 策略断言合并至 `test_texture_layout.cpp` 唯一纯 CPU 参数化用例 `pinning_policy_table`（15 行，含 `TEXTURE1D`），并删除前者重复策略断言（保留所有 live/dead/fence GPU oracle）。待 `V02` 验证。 |
| N12 | P1 / CLOSED-SOURCE | 三仓库零调用复核后删除 15 个确认死 helper（`-267`+ 行，全局 0 残留）：`TagObjectBytes`（`scarlett_physical_budget.h`，保留 3 个在用 `TagKind`）、`QpcNowSigned`/`QpcTicksToMs`（`phase_profile_clock.h`）、`AppendTelemetryLine`（`telemetry_file.h`）、`IsPhaseProfileEnvEnabled`/`ResolvePsoCacheDirEnv`（`pc_compat_config.h`）、`BeginProducerPreRoll`/`TryRecordDraw{Before,After}DepthStencil` 及独占死字段（`scarlett_present_capture.h`）、`GetMappedTexture{MapBegin,UnmapCommit}Hook`/`UpdateResourceOrProxyAliasBackingTopology`/`IsResourceOrProxyAliasedPool`（`scarlett_resource_proxy.h`）、`GetGlobalAsyncCopyQueueSubmittedCount`（`uma_upload_recorder.h`）、`ComputeDefaultKeptCapBytes`（`srv_backing_texture_store.h`）。按删除边界完整保留 `ffx_xbox_control.h` 热切换 ABI、现役 Map/Unmap hook 及 alias topology。待 `V01` 构建链接验证。 |

本文件是现行唯一冗余审计清单，不恢复旧审计 ZIP 或历史计划；后续核对源码、回归与运行证据后直接更新对应 ID 状态，避免新增重复报告。新的 D3D12 实施方案另见 [D3D12_RUNTIME_REWORK_20261208.md](D3D12_RUNTIME_REWORK_20261208.md)，不另建冗余清理清单。
