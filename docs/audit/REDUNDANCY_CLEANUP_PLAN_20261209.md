# BoxPCXS 兼容层冗余清理计划

> 2026-12-09。审计基线为本地 main `55c781b`。清理台账保留当前仍需修改或验证的工作。渲染行为、GPU 数据正确性和性能测量归运行时审计。 [运行时审计](D3D12_RUNTIME_REWORK_20261208.md) · [历史 ID 与回执](REDUNDANCY_AUDIT_20261208.md)

## 1. 可单独清理的源码

| ID | 优先级 | 源码证据 | 清理和验收 |
| --- | --- | --- | --- |

删除前复核正式调用、导出、COM vtable、动态加载和 schema。保留实际 fallback、故障注入覆盖、cache-line padding、GPU lease 与跨队列同步。

## 2. 重复工作与生命周期

| ID | 已核对的生产边界 | 下一步 |
| --- | --- | --- |
| R01–R06 | `queue_exec_present.cpp::BuildSubmissionUmaPlan` 已统一提交时的 UMA 计划；`descriptor_tables.cpp::tryFastReuseLeaseByMutationGen` 与 table/lease 分配同时在用。Release 实机快照已有 `mutGenReuse=498190`，不能用旧文档的零命中排期。 | 复用现有 UMA、Descriptor 和 Graphics access summary。先测命中前 hash、token/CBV 重读、落空和 lease 分配，再删相同代次内的重复解析。按运行时 P01/P02 验纯读、UAV、裸写、half view 和真实 remap。 |
| R07 | `uma_upload/uma_auxiliary_queue_wait.h` 按 queue/fence 记录已完成或已提交等待；共享入口继续覆盖所有活跃 uploader 的最新发布值。 | 收缩到实际 touched source 的等待前，先证明未登记的 replay 和内部 detile 使用哪个 uploader。保留已有 Wait 失败传播及 queue/fence 生命周期标签。 |
| R08 / R09 | `cmdlist_side_state.cpp` 的 readback 仍服务真实捕获；最近实机样本 placed 路径 `plRb(c=412 ok=0 noP=412)` 与真实 alias copies=1027 同时存在。 | 仅针对确定无 proxy 或没有有效 consumer 的入口做前置拒绝。分别核对物理 backing、同代次、读回模板和在途引用，保留实际 alias copy 及映射变化后的回读。 |
| Page Directory | `core/device/device_fast_state.cpp:1355` 真实注册 `RegisterHeapRun`；`memory/scarlett_arena_residency.cpp:2946,3051` 读取 `TryBuildFastHeapBindingLockFree`。直接 `UnregisterHeap` 只见测试，它会退注册与驱动 fast cache 失效。 | FastHeapCache 有正式读者。核对 heap 持有者、正常 teardown 和地址复用后再决定是否缩窄测试入口。 |
| 测试 S04/S05/S06/S09、D01–D09 | `test_writable_alias_gpu.cpp::RunR23UmaMemOracle` 仍混合 map/unmap、格式与预算；`tests/integration`、`tests/memory` 等已承接原 Binding/UMA 历史轮次；`tests/fixtures` 现有 shared device、fence 与 readback。 | 按被测契约统一同形状的初始化、文件映射和回读，逐项保留 CPU/GPU/XMem、实际序列、像素与独立 SDK/ABI 断言。优先补 WSI/写回/3D 读回的真实覆盖，合并 fixture 时保持原 case ID 与 gate。 |

### 2.1 直接证实的逻辑路径冗余（续审）

本节归并项已全部完成并移出活跃表；已完成条目的历史证据保留在 Git 历史与运行时审计中。原有 ABI、锁、失效代次、数据边界与回归继续有效。

| ID | 优先级 | 类型 | 直接源码证据 | 清理和验收 |
| --- | --- | --- | --- | --- |

### 2.2 优化路径自身的运行时冗余（2026-12-09 续审）

历史基线：本地 main `81c73ba`。R115–R122 的首轮改动已提交（`d319326`、`133ee5b`、`4ac5848`、`4957217`），但 `210f1b8` 续审发现部分条目只完成代码归并或局部去重。以下仅恢复仍有实际残余的五项；R115/R119/R120 首轮接线保留，正确性及收益仍按相应门禁核对。R115–R122 是 R01–R06 与运行时 P01/P02/P03/P04 的执行子项，R122 与 P02-ProjectedHash 共用验收。保留裸写、remap、ABA、跨队列、predication、half view、counter、GPU ownership、失败恢复和 recording replay 语义。

| ID | 优先级 | 类型 | 直接源码证据与触发条件 | 清理方案与验收 |
| --- | --- | --- | --- | --- |

首轮实现保留；继续按以下 §2.3 收敛剩余路径。已合入的 R88/R89 Bloom/victim、R37/R113 UAV 分类、R109 fixture 归并及同设备 HWRT/PSO 共享不重新立项。

验收口径：先运行对应 GPU/XMem/CPU oracle，再按项目规则执行受影响模块构建及必要的严格门禁；性能使用固定 workload、FSR Off 的 Voxel Demo，Release 与 Performance 分开，同指纹、同输出逐项 A/B（至少三次），观察 p50/p95/p99、token scans/bytes、unique lease、实际 dirty/upload、CPU self time。历史 `55c781b` Release 热中位 11.136 ms；Performance 窗口 1500 native dispatch 的 compute 226.60 ms、UD resolve 121.52 ms、Table UMA 33.33 ms、native record 2.81 ms 为排期参考，不当作本次 `81c73ba` 实测收益。原有 R07 上传依赖与 P09-PresentSRV 继续按运行时审计，不作为新增重复 ID。

### 2.3 下一阶段：性能架构收敛（2026-12-09 22:57 续审）

核查对象为现有独立工作树 `.worktrees/arch-cleanup-20261209`，分支 `audit-fix3/arch-cleanup`，源码 HEAD `210f1b8`，相对 main `c2d3bb9` 领先 23 个提交。22:52 DLL、22:53 多项测试 EXE 已生成；本节仅为源码复核，构建产物和旧门禁回执不用于宣布该批所有新问题通过。R123–R131 为现有 R01–R09、P01–P08 的细化，R126 承接 R117、R129 承接 R07；R124/R125/R130 为同一个解析架构的协作子项。不得把这些编号或重开项相加冒充独立修复数量。所有路径以实际调用和数据生命周期为准，行号相对上述快照。本节实施已完成（R123–R127、R130、R131 与 R129 的测量部分），仅 R128 与 R129 的等待收窄仍开放，见下表。

| ID | 优先级 | 类型与直接源码证据 | 实施方案与验收 |
| --- | --- | --- | --- |
| R128 | P1 | 缓存失效过宽的待测路径。 `scarlett_descriptor_bridge.h:2430–2469` MirrorMetadataVersion/MirrorEpochSnapshot；`core/translated_gfx/translated_gfx_caches.cpp:1134–1207` texture cache 使用 mirror/XCRDAPI/texture mutation/CPU reclaim/mapping epoch，`core/uma/uma_buffer_refresh_tables.cpp` 已具备 record/VA shard guard。 | 先按原因统计全局版本变更与相关资源实际变化，区分必要失效和 unrelated churn；复用现有 shard/section/range generation 及 record guards，将可证明的局部失效从全局影响中收窄。保留 device teardown、裸写未知、真实 remap、eviction、GPU producer 和 generation wrap 的保守全局入口；不盲目减少 epoch 检查。对照无关资源创建与同资源 remap、ABA、pending RAW、并发更新，报告 invalidation/miss 归因和 guard self time。 |
| R129 | P1 | 上传 Fence 过度保守（R07 续）。 `core/queue_state/queue_exec_present.cpp:3029,3790–3791` 仍调用全局 WaitPendingAsyncUploadsOnQueue 及 WaitForCrossQueueUmaBufferUploads；`uma_upload/uma_upload_recorder.h::WaitPendingAsyncUploadsOnQueue` 汇集活跃上传器。当前实际无关 GPU wait 的频次和关键路径收益待分队列测量。 | 以现有 access envelope/SubmissionUmaPlan 消费真实生产者 fence 与受影响资源/范围；仅对完整证明无依赖的 consumer 收窄等待，保留 unknown/direct bindless、alias remap、隐式 decay、internal detile、跨队列可见性、signal failure 保活和设备移除传播。先记录依赖来源和 queue gaps，再以读写不相交、交叉、同队列、held/replay 及失败回归验证，测实际 wait/overlap 和关键路径。 |

**目标架构。** 复用当前 registry/backing generation → 持久化 Binding Plan + immutable ResourceAccessSummary → recording 级唯一 lease/增量访问登记及写入顺序 → QueueSubmissionPacket/SubmissionUmaPlan → 实际 dirty 查询、upload 与 resource-scoped producer fence → Native D3D12。稳定元数据尽量只解析一次，动态内容/所有权和执行顺序按真实访问阶段更新。维持现行 PCSH/Victory ABI，不另建并行资源管理器、第二份 UMA plan 或额外长期 cache。原有 PSO 预热、Allocator Pool、Indirect Clamp、WriteWatch、共享 backing 与 GPU Detile 保留。

**实施顺序。** 已执行完毕：R121 覆盖反例、R116 snapshot 裸写证明、R126 唯一保活、R123/R131 提交输入与元数据、R124/R125/R130 解析收敛、R127 稳定身份前移均已落地；R129 本批仅完成依赖来源与耗时测量，等待收窄待摘要完整性与队列时间线数据齐备后实施；R128 待测路径仍开放。R122 已由等价 hash 对照推进完成。已有 P09-PresentSRV（`scarlett_present_impl.cpp:1570–1581` 单平面重复 SRV 写入）继续归运行时任务，不再单列 ID；R08/R09、P08 等原边界仍保留。

**性能验收。** 先确认本批和最新 main 的正确性，再冻结同源基线/候选、同 PCSH、PSO 种子、配置、分辨率和固定 workload，Release/Performance 分开，至少三次单变量 A/B，记录各项独立 self time、p50/p95/p99、queue gaps、native calls、dirty/upload/readback bytes、GPU 数据及峰值内存；不相加嵌套计时。历史 `55c781b` Demo 热中位 11.136 ms（原生 PC 1.528 ms，UMA 工作量有差异），运行时 18:41 配对样本热中位 9.818→9.496 ms 属另一批修复。8/5/3 ms 可作为后续阶段的工程目标而非当前分支收益承诺；本次未新测 A/B，后续以相同冻结 workload 的可重复结果重新排期。

## 3. 清理之后剩余的验证

- R38 同 VA 的模拟 PFN 表重建、在途保活和堆回收已经过 `alias_pool_same_va_aba_gpu`。真实 XMem reservation 销毁、同 VA 再分配和旧录制 lease 对照仍归运行时 C02。默认门禁当前覆盖 CPU、真实 GPU 和 XMem。
- R64 `mip-overlap-copy` 已验证全局 mip [2,4)、shrink、分层 array、volume 路由和 resolver 的 `S_FALSE` 整体上传。现有 `tests/fixtures/buffer_readback_fixture.h` 只比较 row/x，volume 的非零 Z、array + shrink 组合与 src/dst 相等仍需独立 canary。Execute 已发生却未确认 Signal 的跨队列回退归 C04。
- R66/R67 的固定模式参数已经删除。修订夹具后的 R66 extremes 五子例与 R67 八形状均通过真 GPU 定向回归。R66 nominal、跨两个 XMem 映射 PASS。原非对齐字断言误写 `0x01035A04`，隔离副本实读 `A1B2C3D4/BEEF3344/01025A04`。整页 GPU-owned 已用生产 dirty 通知验证同一目标 DWORD，同时保留无通知时 GPU 结果不变的反例。R67 原夹具在 WB commit 后用 `VirtualProtect` 请求 WC，Win32 返回成功但 `VirtualQuery` 仍给 `0x4`。修订夹具通过相邻 placeholder 在分配时分别得到 0x4、0x404，并从 GPU 读回；普通 WB/RO、reserve、MEM_MAPPED、MEM_FREE 与 513 段边界均通过。单独的 XMemCompat 分类和 VirtualQuery API 失败注入仍有覆盖缺口。 [运行时专项状态](D3D12_RUNTIME_REWORK_20261208.md#活跃缺陷与兼容差异未完成)
- R40/R71 多余字段和固定参数已收口。真实 DXGI 压线、`overTargetMs`、环境覆盖及独立 committed 摊账在运行时 H04/P08 验证。保留有实际准入、poll cadence 或回收行为的调用。
- 上传 Signal 失败、CPU completion 发布保护和显式 lease fence 的后续验证统一归运行时 C04/C06，复用 `uma-copy-partial-completion`、`resource_pool_core` 和真实队列延迟用例。环满、补发 Signal 失败和多队列在途分别验收。

## 4. 运行文件与应用配置归属

- BCPack 持久缓存是生产读写路径。索引 format 2、decoder 3，共 5,705 条，匹配当前 48 个归档的文件身份、包长度和修改时间。迁移后使用旧 DLL 和重新构建的 DLL 分别通过 cache-only 5,705/5,705。用真实 DStorage queue 对照默认、相对路径、显式绝对路径及禁用四种情况，只有显式绝对路径生成两个缓存文件。将同一份 `data.bin` 与 `index.bin` 迁到 ViceBox `cache/bcpack_v3`，共 557,704,320 B，迁移前后两个 SHA-256 一致。兼容层保留通用解码、校验和显式缓存路径能力。 [XCRDAPI 查找入口](../../xcrdapi/xcrdapi_decompress.cpp#L1125) · [ViceBox manifest](../../../vicebox/runner-manifest.json)
- 原兼容层 `cache/alias-epoch-validation-20261206-062146`（385 文件）与 `cache/p0-scene-20261206`（157 文件）随审计工件移到 ViceBox `runner/build`。原 BoxPCXS `cache` 无文件。构建输出 `bin`、模块 build/lib/obj 与测试输入、源码和文档仍按项目各自契约管理。
- ViceBox 的映射、被动和 GUI 启动共用 manifest 路由，启动计划的 config、PSO 与 BCPack 路径均在 ViceBox，BCPack 可被显式绝对路径覆盖。兼容层的普通运行只在传入缓存目录时持久化 PSO，无路径时仍创建并使用内存 pipeline library。通用运行设置使用调用方选择的路径。显式离线预热调用仍可由调用方选择的 Pack/manifest 决定路径。 [启动计划与回放工件](../../../vicebox/runner/build/bcpack_cache_audit_20261209)

## 5. 当前验收与后续依赖

`5d2dcd8..2056a1b` 的清理补丁已移出活跃表。本轮在 `2056a1b` 增量重建并重新执行真实 GPU、XMem 与 SDK 严格门禁，14 套共 301/301，零失败、零跳过、零阻塞。Release Voxel Demo 使用同一 PCSH，FSR Off、960×540、60 帧 × 4 dispatches，PC、BoxPCXS 冷热及 Compute/Graphics PSO 预热均通过，BoxPCXS 冷热终帧摘要均为 `042ea4ab44bdfff2`。单轮只验证本批清理的行为基线。 [严格门禁](../../../vicebox/runner/build/verify_boxpcxs_cleanup_2056a1b/strict.log) · [Demo 报告](../../../vicebox/runner/build/verify_boxpcxs_cleanup_2056a1b/voxel/20261209-165355-528/report.md)

旧版 R89 的命名空间辅助函数引用私有 `OverflowDescriptorCache` 子类型，`2056a1b` 已将定义移到 cache 内，两个调用仍位于 stripe 独占锁内。R109 的四个调用保持原 list ID、读值与 4/12 字节范围，Strict 继续覆盖原行为。

### 续审仍开放的实现与验收

原 18 项逻辑归并、R115–R122 首轮实现与续审残余（R116/R117/R118/R121/R122）以及新增 R123–R131 中的实施部分均已提交到清理分支；性能收益仍按 §2.3 性能验收口径另行 A/B，不将源码提交作为收益证明。当前仅剩 R128 与 R129 等待收窄两项开放，其中 R126 是 R117 的续修、R129 是 R07 的细化，R124/R125/R130 共享实现边界已收敛。详见 §2.2、§2.3，不重复计算独立修复数量。

| 前置问题或条件 | 影响任务 | 可执行边界 / 解除条件 |
| --- | --- | --- |
| Binding Plan 与访问摘要 | R128 | 稳定元数据与动态内容已分离，范围、counter 与代次证明已收敛；剩余按原因统计全局版本变更与实际变化，再将可证明的局部失效从全局影响中收窄。 |
| 写回与上传依赖 | R07/R129（收窄部分） | 区间遍历已优化且依赖来源与耗时已开始记录；剩余仅对完整证明无依赖的消费者收窄等待，保留跨队列真实 producer fence。 |

游戏明暗、脸部材质、深度细线与 Device Hung 仍按运行时审计专项定位；本节不以清理完成替代渲染正确性证据。

这些依赖只约束对应事务。独立运行时修复现可开始。R01–R09 的架构与性能工作及历史专项验收另有入口。后续每批以最新提交、真实运行、资源寿命和原验收断言为准。
