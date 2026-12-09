# BoxPCXS 冗余与待解决问题审计

- 最近复核：2026-12-09 09:21（北京时间）。BoxPCXS 活跃台账 `a993f1d`、Runner `c805b27`；门禁、Demo 与 game 以各自 DLL 指纹解读。
- 本清单追踪剩余未解决事项、Wave 3 源码收口（待 `V01`/`V02` 构建与门禁验收）及统一验收；已确认消除的早期条目及正常兼容边界保留在 Git 历史中，不重新编号未结项。
- 验收口径：Wave 1/2 已有 33 项原问题完成静态收口；Wave 3 已对 19:31 复核列出的全部 16 项源码改造/核查项（`N01–N12`、`T03`、`T16`、`E09`、`H04`）完成静态收口并标记为 `CLOSED-SOURCE`（旧符号与废弃测试文件全局搜索零残留，`d3d12_xs` 代码 `IsTestProcess` 零残留，`git diff --check` 通过）。此处关闭的仅为静态源码问题；所有行为与门禁有效性必须通过 R35 Stage 2 之后的 `V01`/`V02`/`V03` 重新构建、全量 CPU/GPU/SDK 测试与实机验收，未当作回归通过。
- 实机 Wave A+B Release/Profile 已有 320 s 报告和产物指纹；当前 HEAD 的重新构建、门禁、像素与性能验收分别保留。见 [D3D12 正确性与性能审计](D3D12_RUNTIME_REWORK_20261208.md)。
- 源码范围：D3D12、XMem/UMA、Descriptor、Backing、HWRT、PSO、XGameRuntime、测试及相关 Runner/ViceBox。普通命名死代码已进行三仓库直接引用与导出/回调核查；完整 C++ 编译链接可达性与全量 GPU 回归待 `V01`/`V02` 验证。定位以符号为准。

## 0. 本轮收口与未验收范围

### 2026-12-09 简单修复一批（源码与定向验证）

- 本批修复与验证记录见 [运行时审计](D3D12_RUNTIME_REWORK_20261208.md)「2026-12-09（北京时间）：审计简单项并行修复一批」。H15 的 `placed_heap_candidate_order_cpu` 已补运行通过证据；R06、S04–S06、S09、D01–D09、D11 均为大型工作，本批按要求暂缓，文档未为其分配剩余简单子项。完整门禁仍被其他代理测试头文件的未声明注入标识与既有 `alias_pool_same_va_aba_gpu` 失败阻塞，与本批无关。
- 后续清理（测试编译、夹具与顺序状态）：CopyArm 函数别名误用、局部类静态成员两处编译阻塞已修并重建验证（`uma-copy-partial-completion` PASS）；ABA 用例 staging 描述误带 `ALLOW_UNORDERED_ACCESS` 已清除标志，placement_policy 全套 15/15；h04b 全套顺序失败根因为 r09 未释放进程级 staging 池，已在 r09 清理路径补释放调用，Binding/UMA 全套 102/102。GPU 时长换算的乘法半部命名错误、RGB9E5 的 PSO 优先次序与 MSAA 特殊模式保留亦已同步修复，详见运行时审计「第二批复查发现与未闭环项」对应行。`r66-*`/`r67-*` 定向用例仍须显式运行。R06、S04–S06、S09、D01–D09、D11 大型重组仍暂缓。

### 2026-12-09 外派五项合入收尾

- R48 删除 UAV shadow 的未读槽位副本；真实相对槽、RAW tail 和 copy-back 不变。R73 仅删除未读的 GPU Wait 统计和两次快照；真正 QueueGpuWaitOnce 和其他计数不变，其余 R73 不因此销项。R77 仅删除未读的 CPU VA 诊断副本，地址、token、native、PFN 与拒绝逻辑不变。
- R18 移除测试专用 Residency override；两态启动、downlevel 和真实原生优先级断言保留。R52 的合并直方图只曾存在于原工作区的并行 Barrier 代码，已在该工作区移除；主分支基线本就没有此字段，不带入整块 Barrier WIP。
- [集成构建及回归](../../../vicebox/runner/build/dot_boxpcxs_handoff_merge_20261209_131644/strict.log) 279/279（14 套，0 跳过）；R18 的 0/1 集成复跑也均通过。生产 DLL `E11F2972E4319C4556AEFA6950BAA3B108717AF53054CFF628F53D54BEBCB245`。本次只合入上述已验收的范围，不纳入原工作区其他未提交改动；没有部署或启动游戏。


### 2026-12-09 第二轮六路清理

- 隔离源码 `cc5a786`，生产 DLL `AC53EB5AD9CC7619B42C564A3201299B57E6AA0B75B2810C85372ED60A89105E`；首次全量的压力事件时延用例超阈值，保留[失败原件](../../../vicebox/runner/build/dot_boxpcxs_cleanup_wave2_20261209_130057/strict-first-pressure-fail.log)，独立复跑通过；未改阈值。[构建](../../../vicebox/runner/build/dot_boxpcxs_cleanup_wave2_20261209_130057/build-first.log)、[严格门禁](../../../vicebox/runner/build/dot_boxpcxs_cleanup_wave2_20261209_130057/strict.log) 279/279（14 个套件，0 跳过）。未启动 Voxel/GTA6，也未部署。
- 关闭 R01、R12/R13/R14、R31、R42、R61、R69。R01 与 R66 的[真实 RTX 4070 GPU 读回](../../../vicebox/runner/build/dot_boxpcxs_cleanup_wave2_20261209_130057/targeted.log)分别验证 Copy 的拒绝/部分成功/无回调，以及 WB 混合所有权。页表已迁到真实锁和 test access；Translated 以独立进程验证启动配置；真实的 per-resource alias/fence、动态 geometry 与 CBV 路径保留。
- R02 只完成 Copy 固定槽及 fence 副本整理；Detile 共用和 C01 post-Execute Signal 失败仍未关闭。R62 只化简固定可满足性，实际 spill 及压力重试仍保留。预留给独立任务的 R18/R48/R52/R73 小项/R77 未改。
- 本轮代码在隔离分支完成验收；原工作区的合并未完成，不将其作为已验证版本。


本次独立清理批次已分档：已验收项从[清理计划](REDUNDANCY_CLEANUP_PLAN_20261209.md)移除；仍缺故障注入的 R34/R64 保留。Voxel 与最终严格门禁使用不同 DLL，详见[运行时验收](D3D12_RUNTIME_REWORK_20261208.md)。

- `dc08527` 后，Barrier/外部状态 `4991b88`、提交与 readback `309209f`、共享 fixture `d951cb7`、绑定/UMA 行为 TU `e1aa8a6` 已进入 main。复查时合并完成；此前的冲突状态不是当前阻塞。
- Wave A+B Release 的 `strict_gate_receipt.log` 实录 224/224，0 失败、0 跳过；两轮实机均按 320 s 时限结束，0 崩溃、0 录制/Close 失败。证据只归属 DLL SHA-256 前缀 `1A8BC0AB`；不将该门禁归到最新 HEAD。更早 Step 2c 的 Device Hung 仍是需保留的历史复现。
- 从活跃清单移除已修正的格式文档差异，以及已经被拆分提交替代的旧大文件/大函数组织待办；拆分后的构建、case 覆盖、正向 GPU oracle 仍由 V01/V02 验证。剩余跨文件职责项仅在等价输入、断言与运行结果匹配后移除。
- P0 仍是空 Alias 规划、UMA 停留在回退慢路、descriptor 快速复用无收益的实测归因；R05/M01 不能以零复制、C05 不能以单张画面、R06 不能以已存在计数器宣布关闭。

- 2026-12-09 第二次复查：S07 剩余两组过宽测试已拆成 7 组行为函数，删除组织待办，GPU 断言仍归 V02；N04 的 ViceBox hook、trampoline 与默认开关已由 `1e902b5` 删除，ABI v1 原字段保留为空，V01/V02 的产物验收仍保留。

- 2026-12-09 Wave C B2：两轮同指纹完成 320 秒，构建门禁 284/284；实机窗口截图未验收，平均帧时间回退，仍保留 V01/V02/V03 的分项验收及 H01。详见 [实机分析](D3D12_RUNTIME_REWORK_20261208.md)。
- 顺手删除 `d3d12_xs/hwrt/scarlett_hwrt.cpp` 中零调用的私有 `EnsurePositionsPool`、只由它赋值的成员和 reset，共 18 行。真实 Positions 路径、导出和 ABI 未改。全仓检索无残留，MSVC `/W4 /WX` 单个翻译单元在临时路径实编译成功；未重链或重跑 GPU，不能使用此前的 B2 门禁作为本次变更后的运行验收。

- H01 无指纹时误扫目录已从活跃项移除。Runner `c805b27` 仅含 precompile 三文件：无有效非零指纹不扫描，显式目录或精确 pack 才列记录。重跑 Python 13/13（含已填充哨兵、旧平铺路径、明确指定目录）；C++20 修改单元 MSVC `/W4 /WX /Zs` 通过，仅为语法编译。不同 pack 的实机预热行为仍是专项验收，非 H01 源码待办。

- 2026-12-09 03:03 复验：回读内部 `VerifyReadbackSubSpanStillMappedWritable` 移除从未参与判断的 `capturedAllPrivateMem` 形参及两处实参（`60e3799`）；映射代次、PFN 核对、分路径 `requireWritable` 值及仍在使用的对象字段未改。重建后严格门禁 285/285，`page_directory_refresh` 24/24，未部署 DLL。见 [回归日志](../../../vicebox/runner/build/dot_b3_matched_ab_20261209_025228/readback_cleanup_strict.log)。

- 2026-12-09 后续死代码扫描：删除 `scarlett_alias_pool_heap.h` 的 `RangesOverlapU64`，`scarlett_physical_budget.h` 中四个无调用的 Kept Cache 增减及 Streamed Heap taken/free 查询接口，`scarlett_command_submission.h` 的三个无调用队列状态访问器，以及 `translated_indirect_clamp.{h,cpp}` 的 `NeedsSourceUavSync`、`LastOpenEmittedTargetedUav` 和只写不读的 `lastOpenEmittedTargetedUav_`（保留实际 targeted/global UAV barrier 分支、同步状态和队列诊断快照）。五个源码文件净减 79 行；跨项目精确检索无外部调用，修改后精确符号检索零残留且 `git diff --check` 通过。Ninja 重新编译并链接 placement policy、indirect payload、allocator fences 三个测试，CPU/GPU/XMem 专项门禁共 42/42，0 失败、0 跳过、0 blocked。未重链、部署运行时 DLL，完整门禁及实机验收仍归 V01/V02/V03。

- 2026-12-09 深层调用链复查：删除无调用的 VRAM override 写入口和由其独占的三个恒为零的 atomic 字段及分支，保留环境变量覆盖（含显式零 kept 限额）；移除五个旧预算访问/标记接口。删除无入口的 GPU Keep-Awake Shutdown -> stopRequested 链及只写帧编号，保留 worker 的实际退出/设备移除检查。删除未使用的资源拓扑接口、Pack 文件名存储、FNV wrapper、IsScene3DActive 和 RetainTransferResource 包装；合并 TextureContentStore 的内容命中及已有绑定共用记账，保留实用索引和别名路径。三个项目的符号调用与导出边界已核查；本次三批生产代码合计净减约 352 行，不含测试增补。重编译、重链 DLL 和门禁通过，未部署及启动游戏。
- 门禁瘦身：旧严格门禁 285 项累计 case 时间 74.59 s，三个 15 s queue timeout 与一个 5 s PSO timeout 合计约 50.5 s。新增显式 `-Gate quick`，保留默认/strict 完整集合，拆分 PSO budget-bypass 与 timeout recovery。当前工作区同一轮构建后 quick 284/284（23.67 s）、strict 288/288（84.33 s），均为 14 个套件、0 fail/skip/blocked；逐项 ID 差集恰为 suspend/list reset/allocator reset/compute urgent demand 的四项真实长超时回归。未缩短生产超时。上述时间为 case 累计而非构建墙钟；日志位于 `%TEMP%/pi-bash-077dcc2e37efec9d.log` 与 `%TEMP%/pi-bash-497f73f3f46bc0ef.log`。
- Descriptor 压测再减负：`descriptor_test_access.h` 复用生产规范化与哈希，仅对目标 shard 插入，逐个校验预测 hash 与真实 intern hash 一致。CPU CRIT-1 保留全部九类保护 token、每个目标 shard 18432 次插入和 stale/reclaim/epoch 断言；GPU eager SRV 用例真实插入 16385 次即复用记录（1044324 个候选），另 512 次同 shard 插入，断言确有批量淘汰且 epoch 增量不超过 4，保留真实 GPU 回读。最后一次 test-only 修改后重编译链接专项 2/2：GPU 404.70 ms、CPU 212.06 ms，合计 616.84 ms。前述整套 quick/strict 成绩属于这次 test-only 优化之前，最终实机、独立 SDK ABI 与性能验收仍保留。

- 工作树清理：BoxPCXS `barrier-sync`、`queue-submit`、`test-coherency`、`test-fixtures` 及 ViceBox `code-hygiene` 的独立工作树与本地 `wt/*` 分支名已移除；均无未提交、未跟踪或 ignored 文件，并核对 patch、主线文件树或主线已替代的 CRIT-1 测试。原 SHA 各有本地非分支归档引用 `refs/archive/boxpcxs-worktree-cleanup/wt/<name>`。ViceBox 的独立 `gta6-alias-shaders-1206` 尚有未核清的变更，保留。未修改远端。
- 当前测试：性能/内存只看 FSR Off 的确定性 Demo，真实游戏只验画面与稳定性。已取得一组冻结 DLL 的 `uma-heavy-stress 60×4` 配对：工作量和终帧一致，热中位/P95 一升一降，无可重复的性能或显存收益。新冻结集成 DLL 的[最终 strict 门禁](../../../vicebox/runner/build/p0f_20261208_1930/strict-gate-with-xmem.log) 14 套、288/288，失败/跳过/阻塞/强制跳过均 0，Binding/UMA 98/98。四项独立硬件回归与最终门禁分别记录，详见[运行时审计 §1](D3D12_RUNTIME_REWORK_20261208.md)；不代表游戏画面正确。另有[一次 FSR Off 实际游戏收据](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/correctness-receipt.json)：280 秒无崩溃，24 帧有原始 GBuffer/Depth，84 落在暂停恢复窗口；画面正确性未闭环。

- 2026-12-09 07:35（北京时间）：`8dd12b3` 清掉无生产写入口的死 VA hint 队列、只由该写入口设置的回退 flag 和未用冷限流；保留 OOM panic、零预算扫描、ABA/token 和全范围活页核验。`47a5ff9` 统一生产 LRU 与测试游标，修正达到候选上限且已经环绕时下一批回到表头的偏移。现有 CPU 用例检验同一实现的 5000 项公平轮转和 5 项跨批环绕、删除/移动；真实 GPU retained cache、placed heap、content store、XMem 中间页补验通过，但未构造 5000 个真实 GPU 纹理。已验收 **N05、N07、N08** 从活跃表移出；**N06** 真实 resolver 的按纹理维度解绑仍保留。见[专项回执](../../../vicebox/runner/build/p1g_20261208_2325/candidate/receipt.json)和 [运行时记录](D3D12_RUNTIME_REWORK_20261208.md)。

- 2026-12-09 本轮多层可达性清理：扫描 441 个 C/C++ 文件，并跨 BoxPCXS、ViceBox、Runner、Demo 及 Demo Runner 核对符号引用。删除无读取者的 `OrderedAsyncSubmitLane` 两个统计 atomic、Descriptor 后台纹理队列代次和 HWRT `budgetFrame_`；删除 `CollectActiveTitleQueueFences`（现用模板 `CollectActiveTitleQueueFencePoints` 保留）、`HasIdleTrimHook`，以及测试 runner/fixture 无消费者状态。进一步确认 `PendingMergedExec` 的构建、积累、flush 和状态复位仅由旧测试维持，删除整条路径并将用例收口为 `indirect_write_log_and_walking_window`，保留真实 LiveBatch、Walking Window 与写入失效断言。GPU Detile 的 `BakedUploadInput` 唯一写入者为历史测试，真实 `uma_texture_ahead.cpp` 创建的 Job 仅使用 CPU 源地址；删除预烘焙分支、单请求转发包装和专属统计，保留批量上传、队列和 Fence 保活、布局及范围检查。测试转入真实批量入口，仍覆盖单请求、多请求、空源拒绝和异步 ring 恢复。本轮 19 个源码/测试文件按实际编辑净减 433 行，不计其他并行修改。最终 DLL 重新编译链接，Quick 284/284（14 套件，结构化 case 累计 20.337 s），`gpu_xor` 与 `gpu_sdk` 各 1/1，分别验证 18 组布局、5,262,601 字节、200 次生产 dispatch，SDK 地址/CPU detile/GPU readback/逆向 tiling 一致且相邻 mip 与 padding 保持；`git diff --check` 通过。Quick 日志 `%TEMP%/pi-bash-ed332262bfc94af1.log`。本轮首次测试编译遗漏后续 ring fixture 的首纹理引用，修复后门禁通过。未重跑 Strict、独立 SDK ABI 或游戏；当前仍有并行未提交变更，未混合提交或部署。

- 2026-12-09 07:44（北京时间）：将上段的 19 文件清理从已有和并行工作中剥离，[原 Quick 日志](../../../vicebox/runner/build/user_cleanup_20261208_2340/quick-original.log) 对应第一批 `2e28083`（13 文件，-110），[后续 Quick 日志](../../../vicebox/runner/build/user_cleanup_extra_20261208_2342/quick-original.log) 对应加入 Indirect/Detile 清理的工作区；新增提交 `a711517`（6 文件，-323）。两笔仅本地、原工作文件未改，索引为空。[私有产物专项复跑](../../../vicebox/runner/build/user_cleanup_extra_20261208_2342/spot-check/receipt.json) 3/3（Indirect write-log/walking window、gpu_xor、gpu_sdk），不把工作区构建当作干净提交重测，未跑游戏。另查到 `bakedJobs`、`bakedBytes` 仍只有零值声明，本次没有把额外修改混入提交。

- 清理提交收口：早期生产路径与 TextureContentStore 计数归并、对应断言已单独提交 `3e9161a`（20 文件，+78/-411）；Quick 门禁及 Descriptor 容量测试减负已单独提交 `ece0bd3`（9 文件，+98/-47）。连同 `2e28083`、`a711517`，上述清理源码与测试均已进入本地 main。并行功能修改仍留在原工作区；提交基于已验收的集成工作区改动，未将其视为独立干净树重测结果。

- 2026-12-09 后续预算冗余收口：`ee00f61` 移除平滑 trim 计划无人读取的输出，保留真实 trim/drain 决策；`7ab2d23` 移除 upload headroom 写后无读的转抄链，保留实际 local pressure、放置/回收和 Stats 计数。两批净减 67 行；[首批回执](../../../vicebox/runner/build/larp_positive_20261208_2359/standard/receipt.json)的 physical-budget-cpu 1/1，[第二批回执](../../../vicebox/runner/build/larp_positive_20261208_2359/r2/receipt.json)的 physical-budget-cpu 与 discrete_gpu_optimal_l1 2/2；第二批重编测试，没有重链 DLL。按冻结工作区证据验收，仅本地提交，不计作新的 LARP 行为差异，也不作整套门禁或性能结论。

- 2026-12-09 深层上传与预算清理：跨项目核对 `Rdna2AsyncTextureUploader` 的消费者，删除上一轮遗留的 baked/coalesced 统计和未用配置、仅供统计的 `SetUnpacedLoadingMode` 及其每批 VRAM 压力查询、无人读取的 Job 标签/拒绝原因/完成结果副本、旧 Fence 访问器和无消费者统计。每个 ring slot 仅对应一次提交，改为单回调，完成收集使用最大 16 槽固定容量数组并返回实际回收数；保留 Fence 顺序、设备移除、资源保活和 `SubmitBatch` 真正的显存背压及逐 Job HRESULT 输出。移除 VRAM 的 `SetMemoryInfoProvider`（保留 AdapterMemoryConfig 注入）、`CanPlaceInL1Peek`、`MayAllocatePool`、`TagPrimaryCommittedResource`，测试迁至实际刷新/`MayPlaceInL1`/分类器/标记入口；保留启动时缓存的 residency 环境开关及其确定性测试覆盖。九个源码/测试文件净减 153 行（不含并行改动）。DLL 重编译链接成功；原生 `gpu_xor`/`gpu_sdk` 2/2，每项 18 布局、5,262,601 字节、200 dispatch，并验证回调 Fence 顺序、ring 饱和恢复和 SDK 一致性。首次 Quick 在并行新增 `hwrt-gpu` 的 `ownersSampled` 断言失败（原日志 `%TEMP%/pi-bash-4051d7d37e2075e0.log`）；源码明确该采样由默认关闭的 `PC_COMPAT_D3D12_HWRT_MEMORY_TELEMETRY` 控制，单项复跑启用后 HWRT 与 physical-budget-cpu 2/2。使用相同已构建产物、启用该开关重跑 Quick，14 套件 285/285，0 fail/skip/blocked，累计 case 20.430 s（`%TEMP%/pi-bash-e09a6a6cfde5a9c8.log`）。默认门禁仍需并行 HWRT 负责人完善测试前置配置；未更改 HWRT 断言。未部署、未执行本轮 Strict 或游戏实测；并行修改持续进入 main，当前清理在历史记录时尚未独立提交；后续旧预算入口已由 `da235b4` 独立验收入 main，旧 Detile callback 收口仍留工作区，正常 SDK 布局回归不作为 callback 生命周期验收。

### 2026-12-09 第二轮清理：三项分开验收

| 小组 | 清理结果 | 验收 |
| --- | --- | --- |
| 间接测试公共 fixture | `bcec869`：删三个只转发既有共享 helper 的局部封装，64 次调用保持原参数，14 个 case 注册不删；仅测试，净减 18 行。 | [单补丁实机回执](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/fixture-verification/receipt.json)：RTX 4070 两个目标用例 2/2，无跳过，未跑全套。 |
| 清理计划 R17（Alias Twin WriteEpoch） | `15e9ad6`：删除只转发的声明与实现，唯一测试的 7 个读取直接走同一 tracker，同一 acquire。保留写入、未知写失效、同步和所有现用断言。 | [原 fixture](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/r17-verification/receipt.json)：`texture_state_alias_epoch` 正向通过；运行时及测试重链。 |
| 预算 SnapshotStats 的写后不读尾链 | `3a951f6`：删 15 个无人读取输出+1 个目标值转存、相关私有估算和常量；净减 115 行。现有真实 DXGI/回收/驻留门槛，真的计数和遥测格式未改。 | [CPU](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/budget-verification/budget-cpu.log) + [硬件 WDDM P08](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/budget-p08-verification/budget-hardware-p08.log)：正常小纹理用例，保持 Required 与默认/提高优先级；不等于实际驱逐、帧时间或内存收益。 |

历史 `6a79f77` 已处理原计划 R03–R10，不在这一轮重复计数；R18 真实开关仍保留。P08 独立观察入口和旧测试差异、已有编译前置单独记录而未纳入清理补丁。下一轮只读候选：`ScarlettPlacementDecision` 的复制 staging tight cap 从预算→上传策略→placement 只有写入、未见决策读取；应与实际使用的 staging trim/16–32 MiB 门槛分开验证。`shouldReclaimL1`、`deferGpuLanding` 则还有测试读取，迁移真实路径后再收口；不按死字段直接删。

### 2026-12-09 09:55（北京时间）：已验证的 D3D 生产与 fixture 小批

- 清理计划 **R43、R56、R70、R75** 独立验收：删无读者的计算 fast-pack/BVH 元数据副本、根签名寄存器副本、唯一固定参数的附着包装、PSO 冷编译输出；7 个源文件净减 31 行。保留生效中的 BVH special UD、原生根签名布局、PSO 缓存/编译、Runner inspect miss 和附着成功后的注销/失败处理。生产 DLL 重链；[定向回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/cleanup-a/cleanup-a-verification/receipt.json) 为 WARP PSO 2 个、结构 CPU 1 个、根布局 WARP 1 个；[受影响 Runner TU](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/cleanup-a/a-runner-syntax.log) 只做原源码 `/Zs /W4 /WX`，没有跑预编译或写 shader pack。
- **D02/D09 的一个子批**：`test_queue_sync.cpp` 两处原样 committed buffer 构建改用同一共享 helper，堆、标志、COMMON 初态、断言和全部测试入口均未省略；[RTX `gpu_ownership` 和 `texture_state_alias_epoch`](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/cleanup-d09/d09-verification/receipt.json) 共 2/2。生产 DLL 没变化，D02、D09 的其余职责和门禁仍开。

### 2026-12-09 10:05（北京时间）：下一批确定清理

- **R50/R78**：移除 IA staging 的三个无读者计数与间接 SRV 唯一固定形参，原分配/复用、range/heap/VA 验证和 DENY/READBACK 拒绝不变；[定向原生回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/a2-a3/a2-a3-verification/receipt.json)。不把删除计数当测得提速。
- **R49/R55/R57**：三文件净减 12 行，删恒零全局 placeholder 值、虚拟内存配置写后不读成员、UMA 私有摘要的写后不读副本；真实 shard、active config 和锁、五项公开 UMA 数值不变。[实际源码片段 CPU A/B](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/cleanup-a3/acceptance-receipt.json) 校验空/非零/溢出 shard 和两路径的完整、截断输出；[DLL 的既有 VM ABI 用例](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/a2-a3/a2-a3-verification/receipt.json)。

### 2026-12-09 10:18（北京时间）：小批 descriptor、计时和 fixture 清理

- **R46/R47**：4 文件删 12 行，只移除旧 RO 失败/延期计数副本和 OverflowMeta 未读的 retry bucket 转抄；保留 actual indices、armed count、range proof、pending stamp 与真实重试。[普通合法 raw 两路读回](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/placed-heap-accounting-r76-mirror/heap-and-mirror-verification/receipt.json)。R44 与旧 access-summary hunks 同区，未动。
- **R76**：删置位 heap 只写分类镜像，不改真实 `useSmall4k`、native alignment、pool 或 fallback；[正常置位验收](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/placed-heap-accounting-r76-mirror/heap-and-mirror-verification/receipt.json)。
- **R53 和 FrameTiming**：[正常 CPU 情况与 DLL](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/present-and-timing-diagnostics/timing-present-link-receipt.json)，不变更真正边界及 GPU activity 已公布的数值；仅测范围见上表。
- **D05/D06 子批**：三个资源形状初始化改用共享 fixture，原实际数组、标志、采样数和断言保持。[既有 CPU 用例](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/placement-size-and-fixtures-v2/placement-verification/b2-exact-placement-fixture-cpu.log)；父项仍开。
- **R29 的测试独占模式**已删除，生产实际 allocator/free 路径可直接验收；按 H04a 保留逻辑/原生归属剩余，不将 R29 完整关闭。

### 2026-12-09 10:28（北京时间）：边界与实际验证范围

此提交没有关闭任何新的计划 R 行，不并入在验的纹理/Root/SRV 裁减。两项 staging 是资源账正确性，日志储存是诊断正确性；独立 RTV 测试不是替代原纯 CPU fixture 的冗余测试。详见[运行时审计](D3D12_RUNTIME_REWORK_20261208.md)。

### 2026-12-09 10:31（北京时间）：真实绑定、纹理固定模式与清理计划收口

- **R60/R79**：删已无最终读者的 Root SRV slot3 调试字段及只为此探针额外查询的 GPU VA；保留实际 root VA/span/所有权与 UMA 生产读者。15 个现役实例的 `CreateWithOomRetry` 固定启用错误日志，移除未使用的布尔模式，不改实际 fatal 分类/回收重试。真实受影响 TU 和生产重链、[相邻 CPU 用例](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/native-lifetimes-and-cleanup/native-cleanup-verification/r60-root-va-adjacent-cpu.log)通过，不等于重做错误注入、Draw 或 OOM。
- **R63/R65**：13 个 neutral-gray 调用传空操作参数、两个 deferred specification 调用固定开启同两步，收口为原唯一行为。真实 Tile wait/Fence、mip 限制、BC 失败拒绝与身份检查不变。[RTX 实际应用 DLL 用例](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/native-lifetimes-and-cleanup/native-cleanup-verification/a5-committed-gray-normal-fixture.log)通过普通 committed BC/RG、显式零/MinLOD 与 8 项普通异步；保留 reserved/nonpow2/未覆盖维度的行为验收边界，不声称跑了较重组合。R64 独立保留。
- **R58/R59**：只删除无人读取的预算 override 布尔标记和推荐 staging cap 链；保留数值 override、BAR、headroom、有效的 16/32 MiB pressure 门槛和实际 trim。独立冻结重链 B86F5F16…，[两个既有 CPU case](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/budget-projection-cleanup/budget-cleanup-verification/receipt.json) 均通过；未触发真实显存压力、未测上传回退，不以删除建议值宣称策略变更。

### 2026-12-09 10:39（北京时间）：读区缓存、统计链与正向 fixture 收口

- **B3 / D01 子项**：三组正常 allocator 分碎片例共享相同的两条终态谓词，保留求值顺序、每组形状、lease/释放以及真实验收条件。[既有 CPU oracle](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/alias-owners-present-geometry-and-b3/alias-present-b3-verification/b3-fragmentation-postcondition-cpu.log)。不是 D01 整组关闭。
- **R51、R68**：[受影响生产重链及同输入 CPU A/B](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/a6-and-placed-capacity/a6-cpu-receipt.json)：仅删除无读者的 VA 区间排序/并集（保持真正 PFN/no-PFN/overlap、查询次数及旧报告字段）以及四个固定只读调用的死可写模式。CPU 持有两个已提交普通 RW/RO 页，VirtualQuery cache、跨边界和保护分类不变；真实写回、PFN/generation/guard 等判定保留，不称跑了数组压力、故障注入或时延 A/B。

### 2026-12-09 10:53（北京时间）：静态分模块收口与原门禁边界

- **R66/R67**：现两处完整 CPU gap 与五处允许 reserve 空段元数据的固定模式已收口。暂停前[两个真实 CPU A/B](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/pagedir-and-uma-cleanup/a7-cpu-receipt.json)核对合法 owned/mixed 等 byte runs、pending clear 与正常 WB/RO 和自有 reserve metadata；未读取未提交页，不改真实写权/状态/VirtualQuery 界限。受影响生产 TU 已编到，整产物重链未完成，暂不从计划移除。
- **R41/R71** `f50f62c`：仅三条无人读 ingest/dedup 统计及三个只调用非强制刷新/固定0的 wrapper，实际 guard/等待/invalidations/threshold/trim/force refresh 保留；无新 test 和真实 D3 结论。R41 剩余诊断未关，R71 等原真实预算 selector。
- **R72、R74-AS 局部**（同提交）：保留所有真实 geometry retire/fence/XMem/mutation、AS native lifetime 及 free list，只消除无读者的聚合/三个 AS-slab 字段。[暂停前既有实际重链](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/trace-and-reclamation-cleanup/trace-reclamation-link-receipt.json)，无真实 release case；R72 保留原生验收，R74 其他 HWRT 输出仍开。
- **B4 / D11 fixture 局部** `e3aadf5`：仅同一 CPU 用例的请求描述构造和普通 READBACK/UPLOAD heap props 复用；19 个 CHECK、5 个策略调用和 32 MiB 原分支逐字不变。此次静态核对，没有编译或执行，不关闭 D11。

### 2026-12-09 11:02（北京时间）：固定入口与无消费者观测状态

- **R38/R74**：前者只删内部未调用、未导出的手动 alias pool reset 包装；现行新 reservation、same-range PFN remap、generation 与父 heap COM 保持。后者只删无读者的三项 AS 观察副本和 TLAS rebuild 计数链；真实 remap 过程、现有 hit/drop、memory.blas 和分配统计保留。五仓无最终读者，源码 exact；没有 alias ABA、HWRT/GPU 或运行时验证，不关闭两行。
- **Budget observers** `9fcf8ab`：Present 只取 owner kept byte，不再读全进程 4K/64K 容量再丢掉其他字段；保相同 owner/shared lock、真 free 和全局报告。R40 仅已无最终读者的五个统计字段，`MayGrowStreamedHeaps(0)` 仍在正确原地/条件，实际 DXGI 刷新、阈值和准入未删。未做 A/B 或性能验收。
- **FrameTiming** `f83281a`：唯一 C++ 启动调用的 fallback 恒 true，精确保持未开启为 Diagnostic/明确1为 Clock、Get/SetLastError和构造 Disabled 入口。只审源码，不改等待与遥测，不关闭启动/实际驱动测试，也不关闭 R31/R32。
- **B5 / D06 子项** `619087a`：Packed HDR fixture 五堆、四个 2D 参数构造用同值 helper；167 个 CHECK 与九处 barrier/clear/submit 原样。未编或跑，不关闭 D06；无运行时所有权、颜色或游戏改动。

### 2026-12-09 11:10（北京时间）：三组独立静态收口

- **预算投影** `d0d8c00`：删除无人读的 `CardBudgetFigures` 帧号，以及仅用于在同一循环转算 free 的两个数组；保留原两个 relaxed 读取的次序、饱和减法、实际帧轮询和真实输出。H04a / H04b 等真实归属验证不变。
- **UMA fixture B6 / D06 子项** `524add7`：两处普通 buffer 创建点复用同值 heap/buffer 描述（四处构造），原 flags、节点掩码、COM、Map/Unmap、读回与断言不变，不关闭 D06。
- **UMA fixture B7** `0085cb6`（同一 fixture 清理组）：两个普通 READBACK 对象的 heap/buffer 描述复用同值 helper；实际 CreateCommittedResource / COPY_DEST、同步、回读与断言不变。未覆盖真实执行，不移除旧 fixture 主项。
- **GPU Pass Profiler** `87c4a5c`：调用者明确传入 list，空指针由 `BeginList` 原首条件拒绝；列表开头查询固定在第 0 槽，删除常量副本及参数，实际 `EndQuery` / Resolve、采样与启停条件保留。R32 改用实际启动环境的迁移仍未做。
- 三组只做源码、调用者与独立差异核对，没有构建、跑测、GPU 或游戏，不移除清理计划条目。

### 2026-12-09 11:11（北京时间）：观测链第二批静态清理

- **GPU timestamp/readback** `8ad46b3`：删除无人读的读回最大值和同步等待三条独占统计。保原频率/样本数/累加、通用 fence 等待统计、实际等待、发布次序、回调和失败处理。跨队列频率归属是另一个未完成问题。
- **Present** `b3def76`：删除快照内未用的 P1 宽高参数和三个无人读峰值，及仅用于 total 峰值的末尾时钟读取；保留功能性的 P1 尺寸日志、实际合成和捕获、HUD 时钟、3D 样本、真实 wait/call max 及 UI sum。P0 队列取证和 P11b 原生颜色应用状态没有改动。
- **纹理内容缓存** `90eee87`：删除未消费的 mip-copy 与 kept trim 累计字节及仅为前者计算范围的纯 helper；真实 mip-copy/trim 次数、已保留字节、容量、LRU、回收/退休、Copy 分支与日志字段不变。R64、H04a2 等实际 GPU 或物理归属不据此关闭。
- **计划与工作区边界**：R52 的合并 barrier 直方图仅在工作区未暂存的 profiler，当前 HEAD 未有该直方图，不能当作已删；R35 的 bool 包装另有 24 个测试消费，其中包含两份现有待提交测试。此轮保持用户工作区与清理计划原样。三组均无新构建、跑测、GPU 或游戏。

### 2026-12-09 11:13（北京时间）：时钟埋点与原生 buffer fixture

- **CPU/Frame timestamp** `9e62784`：删除无构造者的 QPC 计时对象与其三处私有 helper，真实 `PhaseProfileEnabled` 保留；删除 frame tracker 无读 accessor、恒空输出和始终丢弃的返回，实际有效性、copy ticks、连续序号记录及 slot 退休没变。没有修改 Present、title readback 或时钟 owner 问题。
- **B8 fixture** `0b37230`：H13 PageDir native owner、UAV-01 和并发 CBV 三个合法场景沿用真实资源创建，只复用六个同值 HeapProps/BufferDesc；原有 state、节点掩码、COM、真实同步、读回和断言不变。零节点掩码及其它 oracle 不改。H13 仍待原生验收。
- **R64**：当前五仓唯一个 overlap mip 调用固定非空 owner/异步，真正 neutral-gray 填充仍有同步路径。此次只在运行审计记录共用环 Signal 后保活/复用风险，不用固定参数移除代替生命周期修复。全组仅静态检查，未执行构建、测试、GPU 或游戏。

### 2026-12-09 11:15（北京时间）：解析器旧快照清理

- `3b6a284`：删除无人调用的 `ScarlettSrvBackingResolver::SnapshotStats` 与 21 字段副本，以及只供它读取的 CBV/UMA 纹理 5 个 relaxed 计数。直接返回原八处 HRESULT，完整保留真实 staging、LRU/退休字节、texture generation、keepalive、日志以及另一套仍有消费者的 `TextureContentStore::SnapshotStats`。源码三文件净减 78 行；未触及现有 decoder 工作区，也未改 R64 或共用 NeutralGray ring。只核对调用、正式导出及静态差异；没有构建或运行，不关闭需要验收的条目。

### 2026-12-09 11:19（北京时间）：预算投影、正向夹具与旧构建路径

- **CacheTrimDecision** `290c2b2`：只删未被接收者读取的三项输出（超过 cap、压力需求、额外 drop，保留实际计算所需局部值）；总 drop、目标 kept bytes、显式零 cap、饱和加减、真实 `goingBytes` 与 DXGI 查询策略不变。R71、H04a2 仍待相应行为验证。
- **B9 / D11** `22d81ac`：C02 正常 alias canary 的 Upload、Readback 两处同值 heap/buffer 描述复用；原生调用参数、失败返回、COM、状态、复制、同步和像素 canary 不变。负例、PFN、raw descriptor 和 D11 主项保留。
- **队列编译路径** `c50100c`：生产 queue submission 包装层在进入 `__has_include` 前已无条件引入同一份 access-summary 头，故删除旧 fallback 外壳；实际头、数据形状及提交实现不变。
- **R37 留待正规验收**：按当前可达源码，每笔成功 direct 或每个成功 indirect chunk 在收尾的 Decay、Invalidate、Mark 合计 5–10 次纯 metadata 分类；是源码调用数，不是实测。最窄回收只复用不可变 plan 分类，继续在原判断读取 `incompleteTableAccess`，不缓存跨 chunk、计划或调用。需同输入 CPU/正常提交 A/B 后才改；无测试不触发布、barrier 或资源所有权。R39 的分片/释放同样不在静态暂停下重构。

### 2026-12-09 11:32（北京时间）：恢复定向正向 CPU 与原生寿命验收

- **R37** `437b889`：两处 post-success 分类复用；每个成功 Direct 或 Indirect chunk 的该收尾链源码分类数由 5–10 降为 3，前序计算与 Indirect admission 不计，实际运行开销未测。[定向 1/1、18 个同输入状态对照](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/r37parity-build.log) 及 [生产 DLL 重链](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/full-link-receipt.json) 已核验；保留真实 Draw/Indirect 与 Demo 验收，不从计划移除此行。
- **R71** [预算 CPU 1/1](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/gate-logs/r71-budget-cpu.log)：实际 SmoothColdTrimPlan、正常预算采样及输出；未覆盖真实显存压线和实际纹理回收。**R38** [Alias CPU 1/1](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/gate-logs/r38-alias-cpu.log) 只过相邻 placement 规则，不证明原生以同 VA 重建或 ABA。
- **R66/R67** 的原两个 CPU A/B 与当前 `uma_buffer_refresh.cpp` 同一已提交内容，现生产成功重链。R66 仍缺实际 XMem/non-XMem 字节，R67 仍未验证真的 write-combine 映射。R40/R41/R72/R74 不用相关 TU 编译代替其原生回归。H13/H14 的专项已验收，证据见[运行时审计](D3D12_RUNTIME_REWORK_20261208.md)。冻结原工作区清理计划；本轮没有关掉任何 R 行。

### 2026-12-09 11:35（北京时间）：R40 的已证清理范围

- **R40 已验证的子范围**：此前无读取者的放置统计已去掉，现 [placed-tex-pool 1/1 与来源](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/r40-receipt.json) 重新确认正常 4K/64K 置位、独立正常 committed 对照、active 与 owner 报表以及最后 COM/空闲回收。确证是新编的 test exe `52EB6520…`，不是先前旧回执。真实 `MayGrowStreamedHeaps(0)`、DXGI 刷新/准入流程未删；本用例采样来自进程内 provider，不能证明实机 DXGI cadence、高压或 H04a2 混合 native 物理总量。保留实际验收边界与用户工作区清理计划，不重复清理过去已经移除的统计。

### 2026-12-09 11:39（北京时间）：实际 WB/WC 元数据分类

- **R67 固定参数清理通过所选 CPU 验收。** `e951979`、隔离生产档案基线 `2631977` 及当前工作副本的 `uma_buffer_refresh.cpp` 是同一 Git blob `9b97966b…`；[生产全链接回执](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/full-link-receipt.json)对应新对象。旧 A7 的 reserve/commit/RO 对照证据保留；本次 [普通自有私有 WB/WC 页 A/B](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/r67-wc-receipt.json) 前版明确传 true，与新版输出逐项一致：4 KiB WB `0x4` 都为 false，真实 WC `0x404` 都为 true。只用 VirtualQuery 元数据，不读写页；不把它视为带 512 段的 MEM_MAPPED/XMem 压力或真实 GPU 验收。用户原清理计划保留。
- **R72/R74 仍未完成其专门门槛。** 现有正向部分与较宽退休/跨队列用例共用选择器，本次未执行，也不据邻接编译闭项。

### 2026-12-09 11:47（北京时间）：R66 原生 GPU 混合所有权读回

- **R66 非 XMem 的正常 4 KiB 私有 WB 页已通过。** 独立、默认不选中的 `r66-projected-uma-mixed-ownership` 在实际 RTX 4070 Laptop GPU 上 1/1 通过；两次正常 Direct 提交均以实际 Fence 完成后才读回。非零 native 偏移处先写入两段不相邻的 GPU 字，再改一个 CPU gap 和其中一个 GPU 已写字；第二次生产 refresh 后，两处 CPU 改动可见，未改的 GPU 字及其所有权仍原样。两次 CPU 访问前均要求同一自有已提交页仍为 `PAGE_READWRITE`；不修改保护，沿用默认 RO Guard。
- [隔离编译和单例回执](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/r66-gate-receipt.json)使用基线 `fcb1d58`，仅叠加本回归文件 `6f24ddf…`，实际链接生产 `uma_buffer_refresh.cpp` 的 A7 blob `9b97966b…`；运行 GPU LUID 与预检一致，无 WARP、XMem、重映射或故障用例。仅验收实际混合所有权、普通 4 KiB 对齐页的这条路径；不以此关闭原计划的 XMem、整页 GPU 持有、无基线、非对齐原生边界。原综合 `projected-uma-refresh` 未执行；未启动游戏或 Demo。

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
| S04 | OPEN | `test_writable_alias_gpu.cpp` RunR23UmaMemOracle (~553 行)、RunR28P0VisualClosureOracle | 混合 texture map/unmap、explicit zero、readback、format、budget。 | Texture Map/Unmap、GPU Readback、Texture Layout、Lossless Reclaim |
| S05 | OPEN | `test_binding_uma_coherency.cpp` Phase16–21（8429、9436、9611、9802、10155、10402 附近） | CBV hash、mirror、RO Guard、TokenInspect、neutral tex、shadow 分散。 | 基础 hash、RO-guard CPU、descriptor mirror GPU、token invalidation 各自统一 fixture |
| S06 | OPEN | 同文件 Phase6B/9A/12A/27/29；Phase7A/13A/14；Phase11A/26/29 | GPU written/readback、UMA ranges/dirty pages、Root buffer 的历史相邻阶段大量重叠。 | 分组参数化；CPU/GPU ownership、XMem/non-XMem、unaligned span、replay、queue/retirement 保留独立输入。 |
| S09 | OPEN | `test_writable_alias_gpu.cpp` 的 R23–R28 历史轮次标签；UMA driver 已拆成 8 个行为 TU，原 `--bug-a` / `--phase28` 不再作为本项证据。 | 以临时修复轮次组织长期契约。 | 行为命名，历史 bug ID 留注释/commit；新测试加入所属模块。 |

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
| 1 | 验收真实性与资源正确性 | `N01`、`N03`、`N06`：**`CLOSED-SOURCE`**（待 `V01`/`V02` 验收）；`R01–R05`：`INTEGRATED`（待 `V02`/`V03`） |
| 2 | 历史兼容与死代码 | `H04`、`T03`、`T16`、`N04`、`N12`：**`CLOSED-SOURCE`**（待 `V01`/`V02`）；H01 源码与离线门禁已核验，已移出待办。 |
| 3 | 合并测试与公共 runner | `N02`、`N11`、`E09`：**`CLOSED-SOURCE`**（待 `V01`/`V02` 验收）；剩余 `OPEN`：`S04–S06`、`S09`、`D01–D09`、`D11` |
| 4 | 新资源架构与回收 | `N09`、`N10`：**`CLOSED-SOURCE`**（待 `V01`/`V02` 验收）；`R06–R09`、`M01–M06`：按 `INTEGRATED`/`OPEN`/`INVESTIGATE` 待 `V03` 实机对比 |
| 5 | 统一验收 | `V01–V03`：**部分执行，未闭环**；历史故障仍保留。已记录一次冻结 DLL 的确定性 Demo 配对，另有最终私有集成 DLL `630EE353…` 的完整 strict 回执（288/288）；实际游戏完成一次独立稳定性/抓帧检查，但不能认定光照、几何或景深正确；重复性能配对与镜头对齐的画面验收仍未完成。见 §0。 |

| ID | 优先级/状态 | 统一验收要求 |
|---|---|---|
| V01 | P0 / INTEGRATED | R35 Stage 2 后统一重建全部 DLL/测试及调用者，验证 GDKX ABI、import/export、PCSH V1 record 拒绝、V2/V3/V4 现用 pack 加载、PSO、`E09` 目标移除及 `N12` 清理后零链接缺失；确认产物指纹与验收源码一致。源码闭合不能替代构建验收。 |
| V02 | P0 / INTEGRATED | 全量 CPU/GPU/SDK 门禁验收（通过 `N02`/`N03` 统一结构化 `CASE_RESULT:`/`SUMMARY:` 校验，确认 `N01` 无 `SKIP` 冒充 `PASS`）：覆盖 Submission Plan、GPU Journal、`t01-touched-heap-policy`（0/2 heap、native prefix fallback、裸 memcpy、64ms cadence）、RO 多 alias/remap、GPU_UPLOAD fallback、sparse geometry 4-frame/200ms retire 与 2s unmap、HWRT meshlet/AS/slab、纹理 live/kept/zero budget （真实 resolver 的 1D/Cube/3D/HDR 退休、保留全范围中页探针/ABA 和 >4096 公平游标回归）、`H04` 物理/逻辑记账、`N10` 并发 provider drain、`T03` 配置缓存、host-monotonic timestamp、`E09` 合并后的 `test_uma_write_watch_cpu` 等。 |
| V03 | P1 / INTEGRATED | 性能和内存用确定性 Demo，在相同 mode/pack、driver、分辨率、FSR Off、工作量与预热条件下配对；记录 Draw/Dispatch/Indirect、CPU/GPU 阶段、DXGI local/non-local、进程 private、物理 heap 与有效 bytes，区分快照与峰值。真实游戏只验正确性，不以旧 R34 或不同进度的游戏帧、单次调用次数、源码行数推导收益。 |

删除前检查生产、测试、工具、函数指针、虚表、GetProcAddress、模板、条件编译、Runner 和 ViceBox；迁移有效断言，再删除旧接口。回归记录保留精确 GPU 字节、canary、queue/fence、remap、partial write、explicit zero、OOM/cache-only 与 alloc/free 对称性。完成某项真实验收后移除对应待办；不要保留已解决历史报告或重复 ZIP。主代理统一构建、实机与提交，勿覆盖并行工作。

## 11. 复核问题与 Wave 3 源码收口（19:22–19:54）

下表仅列 Wave 3 尚需验收的条目；已在本轮逐项验证的 `N05`、`N07`、`N08` 只保留 §0 回执。其余按 `V01`/`V02` 继续验证。

| ID | 优先级/状态 | 收口详情与待验证项 |
|---|---|---|
| N01 | P0 / CLOSED-SOURCE | `test_common_runner.h` 统一 `CaseOutcome::{Pass,Fail,Skip,Blocked}`，必选用例返回 `Skip` 自动升级为 `FAIL`（`mandatory_skip` 计数 + exit `1`），`Blocked` 恒失败；`test_binding_uma_coherency.cpp`（全部 `SKIP`/`return 0` 及部分子 oracle 静默跳过已替换为 `ReturnTestSkip`/`ReturnTestBlocked`）、`test_texture_layout.cpp`（`mixed_uma_read` / `sdk_*` / `gpu_sdk` 返回 `CaseResult::Skip` 且严格校验 `--xmem`）、`test_writable_alias_gpu.cpp` 等全部 12 个结构化套件均不再将 `SKIP` 记作 `PASS`。待 `V02` 运行验证。 |
| N02 | P1 / CLOSED-SOURCE | 新增纯 C++20 STL 轻量头文件 `boxpcxs/d3d12_xs/test_common_runner.h`（统一 `--list`/`--help`/`--case`/`--group`/`--require*`、去重选择、非法参数 exit `2`、`FAIL`/`BLOCKED`/mandatory `SKIP`/0 用例 exit `1`、机读 `CASE_LIST:`/`CASE_RESULT:`/`SUMMARY:`），全部 12 个结构化 D3D12 测试源文件已迁移接入（含 `test.cpp`、`test_binding_uma_coherency.cpp`、`test_writable_alias_gpu.cpp`、`test_texture_layout.cpp`、`test_allocator_fences.cpp`、`test_placement_policy.cpp`、`test_queue_sync.cpp`、`test_page_directory_refresh.cpp`、`test_pcsh_contract.cpp`、`test_pso_pipeline.cpp`、`test_indirect_payload.cpp`、`test_uma_write_watch_cpu.cpp`）。待 `V01`/`V02` 验证。 |
| N03 | P0 / CLOSED-SOURCE | `d3d12_xs/build.ps1` 已为全部 14 个测试 spec 标注 `Gate`/`Requires`/`OptionalDeps`/`StructuredRunner` 并新增 `-Gate <default|cpu|gpu|full|strict>`、`-RequireGpu`、`-RequireXmem`、`-RequireSdk`、`-ShowManifest`；`tools/ModuleBuildCommon.ps1` 的 `Invoke-BoxPcXsTests` 现流式解析 `CASE_RESULT:` 与 `SUMMARY:`，强制校验 `executed > 0`、`fail == 0`、`blocked == 0`、`mandatory_skip == 0`、`CASE_RESULT` 条数一致及必选依赖门禁（向后兼容其余 7 个模块 `build.ps1`）。待 `V01`/`V02` 实测。 |
| N06 | P0 / CLOSED-SOURCE | `scarlett_srv_backing.h` 与 `srv_backing_uma_texture.cpp`：将 `UmaTextureCacheNode::pinned` 改名为 `nonDowngradable` 以区分"活跃期不可降级"与"死 VA 可退休"；所有活跃纹理绑定统一进入 `umaTextureLru_` 参与 Step 1 死 VA 退休（完全 unmap 后进入 `kept`/释放，活跃引用继续保护），并在 `test_texture_layout.cpp` `pinned_policy_and_content_store_gpu` 新增 1D/Cube/3D/HDR 多 VA 共享与末次 VA 退休 GPU 回归。已通过真 GPU 资源的内容仓库生命周期与普通 resolver 的 kept 回归；保留各维度通过真实 resolver 的 unmap→扫描→退休端到端验证。 |
| N09 | P1 / CLOSED-SOURCE | `scarlett_srv_backing.h`、`srv_backing_uma_texture.cpp`、`uma_budget_trim.cpp`：`TrimKeptTexturesToBudget` 新增可选 `const CacheTrimDecision* precomputedDecision = nullptr` 参数，`uma_budget_trim.cpp`、`TrimTextureCacheToTotalBudget` 及 `InsertOrReuseUmaTexture`（且 `keptNow == 0 && freeHeapBytes == 0` 时直接跳过）均只计算一次预算决策；删除无调用的 `TextureContentStore::ComputeDefaultKeptCapBytes` 与 `kMaxKeptCapBytes`。待 `V01`/`V02` 验证。 |
| N10 | P1 / CLOSED-SOURCE | 全面加固并发 reader 生命周期：`scarlett_pipeline_binding.h` / `translated_pipeline_library.{h,cpp}` 将 `ScopedPsoLruFrame3dProvider` 改为 SRWLOCK 值存储 + 32 深 token 栈（无锁快速路径 + 析构排空并发 reader 且支持交叉 scope 正确恢复），`UnregisterIdleTrimHook` 新增 CV 排空与线程重入保护；`queue_exec_present.cpp` 为 `MirrorSyncCadenceState` 增加 `SRWLOCK` 排空并发时钟读；`srv_backing_decode.cpp` 核对 `SetUmaBufferSlabPoolClock` 等均为无状态静态函数指针 + acquire/release 原子读写，无栈悬空风险；`test_pso_pipeline.cpp` 新增 4 线程并发毒丸回归 `lru_frame3d_provider_lifetime_and_t03_config`。待 `V02` 验证。 |
| N11 | P2 / CLOSED-SOURCE | 已将 `test_writable_alias_gpu.cpp` 的 6 项 `ShouldPinUmaTextureFromEviction` 策略断言合并至 `test_texture_layout.cpp` 唯一纯 CPU 参数化用例 `pinning_policy_table`（15 行，含 `TEXTURE1D`），并删除前者重复策略断言（保留所有 live/dead/fence GPU oracle）。待 `V02` 验证。 |
| N12 | P1 / CLOSED-SOURCE | 三仓库零调用复核后删除 15 个确认死 helper（`-267`+ 行，全局 0 残留）：`TagObjectBytes`（`scarlett_physical_budget.h`，保留 3 个在用 `TagKind`）、`QpcNowSigned`/`QpcTicksToMs`（`phase_profile_clock.h`）、`AppendTelemetryLine`（`telemetry_file.h`）、`IsPhaseProfileEnvEnabled`/`ResolvePsoCacheDirEnv`（`pc_compat_config.h`）、`BeginProducerPreRoll`/`TryRecordDraw{Before,After}DepthStencil` 及独占死字段（`scarlett_present_capture.h`）、`GetMappedTexture{MapBegin,UnmapCommit}Hook`/`UpdateResourceOrProxyAliasBackingTopology`/`IsResourceOrProxyAliasedPool`（`scarlett_resource_proxy.h`）、`GetGlobalAsyncCopyQueueSubmittedCount`（`uma_upload_recorder.h`）、`ComputeDefaultKeptCapBytes`（`srv_backing_texture_store.h`）。按删除边界完整保留 `ffx_xbox_control.h` 热切换 ABI、现役 Map/Unmap hook 及 alias topology。待 `V01` 构建链接验证。 |

本文件是现行唯一冗余审计清单，不恢复旧审计 ZIP 或历史计划；后续核对源码、回归与运行证据后直接更新对应 ID 状态，避免新增重复报告。新的 D3D12 实施方案另见 [D3D12_RUNTIME_REWORK_20261208.md](D3D12_RUNTIME_REWORK_20261208.md)，不另建冗余清理清单。
