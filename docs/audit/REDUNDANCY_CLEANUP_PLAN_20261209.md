# BoxPCXS 兼容层冗余清理计划

> 2026-12-09。审计基线为本地 main `55c781b`。清理台账保留当前仍需修改或验证的工作。渲染行为、GPU 数据正确性和性能测量归运行时审计。 [运行时审计](D3D12_RUNTIME_REWORK_20261208.md) · [历史 ID 与回执](REDUNDANCY_AUDIT_20261208.md)

## 1. 可单独清理的源码

| ID | 优先级 | 源码证据 | 清理和验收 |
| --- | --- | --- | --- |
| R81 | P2 | `core/uma/uma_texture_ahead.cpp`、`compute/rdna2_detile_cs.cpp`、`srv_backing/srv_backing_upload.cpp` 的 `Arm*SignalFailureForTest` 只由 `tests/submission/uma_copy_completion_oracle.h` 设置，三处生产 Signal 仍经过测试注入分支。各上传器的队列类型、录制锁、空批与背压契约有差异。 | 在验证目标隔离注入控制和全局状态，生产构建保留直接调用及真实失败处理。先补齐上传后首次/二次 signal 失败与资源退役的 oracle，再收口。各上传器保留独立 completion ring。 |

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

以下为剩余 7 项可在代码中复核的重复或固定模式，另有第 1 节一项。只归并相同部分，原有 ABI、锁、失效代次、数据边界与回归继续有效。行号用于定位，后续以符号和调用链为准。

| ID | 优先级 | 类型 | 直接源码证据 | 清理和验收 |
| --- | --- | --- | --- | --- |
| R85 | P1 | 重复 ring 录制前置 | `srv_backing/srv_backing_upload.cpp:1379–1412,1535–1567`：同一 NeutralGrayUploadCtx 的 UploadLocked/CopyOverlappingMipsLocked 各自 sweep、找空槽、满环找最老 fence、wait、再 sweep、EnsureRingSlotLocked、reset allocator/list。 | 共享同一 context 内的 acquire-recording-slot 过程。保留 fill/overlap 的资源与 barrier 区别；运行时 C04 的失败 Signal/teardown 修复优先，不能借归并降低保活要求。 |
| R90 | P1 | 重复创建调度 | `descriptors/descriptor_pending_commit.cpp:578–624,770–816`：effective mirror token 与 cached token 两支重复 lookup-only materialize、bake eligibility、ordinary/priority quota、QPC gate、pending bits 恢复/游标、create 计数和 eviction epoch 重查。 | 共享物化调度/预算结果；保留两类 token 的 mirrorSig/snapSeq 重验、native 发布、锁和失败 placeholder。验证 budget 边界、hit 不计 create、eviction 变化和 pending 恢复。 |
| R91 | P1 | 重复池回收 | `core/cmdlist/cmdlist_side_state.cpp:2614–2683,3041–3111`：SmallReadbackStagingPool::TrimToBytes/ReleaseForDevice 与 UmaCopyStagingPool::TrimIdle/ReleaseForDevice 逐次计算 COM 独占 slab、按 lastUsedSeq 选 victim、移出 dropped 后锁外释放，设备删除同构。 | 共享现有裁剪/按设备摘除算法；保持两个 pool、heap type、预算 tag、activeHint、真实引用与锁外析构。不得用旧 refcount 快照释放在途资源。验证 H04b/R09、multi-device、真实回读与上传。 |
| R98 | P1 | 重复 RAW 解码事务前段 | `descriptors/descriptor_materialization.cpp:720–823` MaterializePendingRawSlotLocked 与 `1355–1434` ResolvePendingRawToken 的 history fallback：重复 callback snapshot 后的 VA shard/epoch capture、TrackConcretePendingRawVa、callback decode、相同 unaligned shadow acquire、FinalizeDecodedPendingRawBufferSrv、相同 Xray 三段计时、BuildPendingRawEpochStamp/fast class。 | 抽取共同 decode/shadow/stamp 生成；调用者提供 fromHistory、mirror 是否 intern 及实际 heap/slot/seq。保留本地 slot sequence 校验、history 发布、guard 再检查与不同恢复路径，绝不把 native publication 提前。覆盖正常 RAW、history fallback、VA remap、shadow OOM、null retry。 |
| R99 | P1 | 重复 Lazy View 发布尾部 | `descriptors/descriptor_materialization.cpp:1608–1703,1749–1849` UpgradeMaterializedLazySlotsInRange 的 SRV 与 buffer UAV 分支：真实 view create 后，均选择 raw twin staging/direct visible、设置 shadow projection、发布 mirror token、写 stride、存 shadow、构造 NativeView/复制 native bytes/quick key、清 dirty、删 lazy entry、更新 meta/memo。 | 共享同 slot 的 metadata commit 与 NativeView 字节/quick-key 安装；保留 typed SRV/UAV、UAV counter/MarkWritten、packed HDR、各 lazy map 及已匹配的 snapshot。验证 shadow/raw twin、counter、OOM、失败 Publish、同槽重写及 GPU 数据。 |
| R100 | P1 | 重复 seqlock 快读与 epoch 判定 | `descriptors/descriptor_mirror_stores.cpp:1340–1418,1446–1515` PendingRawHistoryStore::TryLookupMaterializedState/TryFastInspectBufferSrv：重复 fastChunks 索引、ver 前后校验、相同 8 字段读取、acquire fence、packed meta/epochMode/nullBucket 的五路当前性判断、token 重建。 | 共享只读 coherent snapshot 与 epoch 校验；返回明确的 unavailable/raced/stale/valid 状态，保留前者锁内 fallback 与后者只走快路的区别、fastClass/state 约束和 TouchClockBit 时机。验证 torn snapshot、shard/global/zeroVA/null bucket、eviction 和并发更新。 |
| R107 | P1 | 重复 Lazy descriptor 写入前段 | `descriptors/descriptor_writes.cpp:455–490,575–610` RecordLazyShaderResourceView/RecordLazyUnorderedAccessView：同 bridge shared lock 下 FindCpu、loose mirror dest 合法性、intern→SEH token copy→计数，以及已注册 heap 的 CanMirror、view stripe、ClearPendingRawSlot、InvalidateWriteMemo、ResetNativeView、stride 更新。 | 共享 loose token 发布和注册 slot 的共同初始化，分别传 SRV/UAV intern/build 行为。保留 typed null/neutral/lazy UAV tag、counter、raw twin、后续 lazy map 与 native publish。回归 loose/registered、read-only、SEH/OOM 和实际升级。 |

### 2.2 优化路径自身的运行时冗余（2026-12-09 续审）

基线：本地 main `81c73ba`，检查时包含两个录制 TU 的定向渲染诊断工作区改动；下列以实际生产调用关系为依据，行号用于定位。R115–R122 是 R01–R06 与运行时 P01/P02/P03/P04 的具体执行子项，不另造并行优化体系；R122 同步引用运行时已登记的 P02-ProjectedHash，按同一任务验收。未修改实现、未运行新测试，重复工作的存在由源码支持，节省量及运行频率需固定工作量 A/B。保留真实裸写、remap、ABA、跨队列、predication、half view、counter、GPU ownership、失败恢复及 recording replay 语义。

| ID | 优先级 | 类型 | 直接源码证据与触发条件 | 清理方案与验收 |
| --- | --- | --- | --- | --- |
| R115 | P0 | 已有访问摘要未接入 Graphics | `core/d3d12_xs_cmdlist_binding.cpp:1394–1399` Compute 将 lease 的 ResourceAccessSummary 传给 maybeRefreshTableUma；`core/d3d12_xs_cmdlist_translated_gfx.cpp:1499–1501,2084–2086` 普通表及 Root Indexed 基表调用 RefreshScannedTableUmaBuffers 时未传 summary/lease，仍走 token/hint 刷新；同文件 TraceGeometryTable:1225 已消费 lease 的摘要。共同入口 `core/binding/descriptor_table_scan.cpp:182–202` 已有 TryRefreshTableUmaBuffersFromSummary。 | 接入既有 TableResourceAccessSummary 和 lease，不创建第二份摘要；只对有效、覆盖当前范围且与实际 native publication 对应的 buffer 访问复用，direct bindless、unknown、未解析及重新物化走现有 fallback。定向 GPU 读回覆盖普通 Graphics、Indexed、half view、部分范围及同 VA remap；统计 summary hit/fallback、table scan 和 CPU self time。 |
| R116 | P0 | 快路径前置全表扫描及重复读取 | `core/d3d12_xs_cmdlist_binding.cpp:1192–1220` 和 `core/d3d12_xs_cmdlist_translated_gfx.cpp::ResolveTableEx` 在 resolve 前 ScanDescriptorTableTokensInto；`core/binding/binding_root_tables.cpp:144–160` ResolveTranslatedTable 不传扫描所得 token snapshot；`descriptors/descriptor_tables.cpp:3051,4620` 在 Token Compare 候选或小表未预读时重新 ReadCpuMirrorTokenRange。该重读在相应分支发生，非每个快路径均重读；前置扫描还承担 populatedEnd/CBV 和访问范围证明。 | 复用带 heap identity、范围、版本及覆盖证明的同一快照；对于完整 shader/root span 已知的表优先尝试满足条件的 lease reuse，必要时才扫描。不得用未验证的旧 guest bytes 代替发布前重验；保留裸写、CBV 内容变化、wide exact、lazy/RAW 物化后新 snapshot、half view 和截短失败的语义。测 token bytes/read 次数、扫描耗时及每千次绑定的复用成本。 |
| R117 | P0 | 同一不可变 Lease 重复保活 | `core/d3d12_xs_cmdlist_binding.cpp:1291`、`core/d3d12_xs_cmdlist_translated_gfx.cpp:1734,1947` 命中复用的 lease 仍直接 push_back 到 dynamicTableLeases；`core/queue_state/queue_exec_present.cpp:2166–2178` PushUniqueTransientLease 只在 vector size < 32 时查重，之后直接追加；同文件 2201–2208、2466–2468、2653–2690 对记录保活、退休 backing、诊断及布局资源再次遍历。 `core/d3d12_xs_cmdlist_core.cpp:1364–1367` Close 也收集该列表所持资源。 | 同一 recording generation 按不可变 lease 身份持有一次，提交侧对同一身份全量去重，优先复用现有 KeepAlive 去重机制；不将不同快照/不同 lease 误合并。保留 leasesBefore 回滚、内部 blit 已录制资源、prefix split、Bundle、Reset、replay、跨队列及 fence 完成后的真实保活。测试同一 lease 重复绑定、超过 32 项的重复尾部、失败回滚、双队列 in-flight/重放，核对 unique refs、退休对象数及实际 GPU 数据。 |
| R118 | P1 | 已发布 UAV 基础范围重复解析 | `core/binding/cmdlist_compute_opt_state.cpp:357–411,583–589` ScanTableAliasAccessInto 遍历 PublishedUavBindings，解析 resource kind、stride、writer range 与 texture；`core/uma/uma_buffer_refresh_state.cpp:2755–2799` RecordListDeferredLeaseUavWrites 首次登记或 dedup miss 时再遍历同一 publication，GetDesc 并计算写入区间。两者目的和保守边界不同，只共享相同的基础解析。 | 在已验证的 lease publication/现有 access summary 内保存可复用的 native UAV 范围、类型与 counter 元数据，Alias/Barrier 与 GPU ownership 分别消费；保留各自完整性判定、实际 native width 裁剪、unbounded/unknown、prefix slot limit、shadow、predication 及 counter。测试 typed/structured/RAW、默认 view、空及越尾范围、counter 和真实写回；统计 GetDesc 和范围解析调用。 |
| R119 | P1 | 同一解析尝试的起始 Mutation Stamp 重算 | `descriptors/descriptor_tables.cpp:4607–4611` 小表路径先 SnapshotTableMutationStamp(index, clampedCount) 再调用 tryFastReuseLeaseByMutationGen；同文件 2902 Lambda 再取相同初始范围的 stamp。`scarlett_descriptor_bridge.h:1724–1760` 跨 block 时有多次 acquire load 和 hash。 | 统一一次解析尝试的起始观测，传给现有 fast reuse；不同 span、并发变更后的重验及最终 publication 验证必须保留。仅在两次取样不承担不同线性化职责的分支删除重复初始采样；验证 mutation race、token compare、RO proof、fallback 和 wide table。 |
| R120 | P1 | Summary 初始 mirror proof 重复 | `core/d3d12_xs_cmdlist_binding.cpp:608–614,658` maybeRefreshTableUma 判断 summary 无 texture 时先 IsAccessSummaryMirrorCurrent，若仍需 buffer 刷新则调用 RefreshScannedTableUmaBuffers；`core/uma/uma_buffer_refresh_tables.cpp:339–350` TryRefreshTableUmaBuffersFromSummary 又读取 mirror version 并调用同一检查。限定于两边同时进入的路径。 | 在一次无中间物化的访问解析中共享经过认证的初始 mirror snapshot/proof，保留末尾版本检查及发生 materialization、epoch/registry 变化时的重新认证。避免新增长期 proof cache；验无 texture + buffer、lazy/RAW、record eviction、shard invalidation、并发 remap 与真实 GPU 数据。 |
| R121 | P1 | Root Indexed 选中项与 Base Table 重叠处理 | `translated/translated_root_indexed_views.h:406–428` PrepareRootIndexedTableScoped 对 relativeIndices 逐项调用 prepareSourceView；`core/d3d12_xs_cmdlist_translated_gfx.cpp:1962–2018` 每项单独读取 token、SyncTranslatedTableUmaTextures、RefreshTranslatedTableUmaBuffers、Alias Scan，随后 2063–2092 又对 baseTableSpan 做 texture/buffer/alias 同类准备。选中项位于已完整覆盖的 base span 时，存在交叉重复；base span 外的项仍需独立覆盖。 | 在既有 scoped preparation 内形成 base range 与额外索引的去重访问集合；保留逐项索引/heap 边界检查、必要物化、retention rollback、direct/lease 的 shadow 处理及前后版本检查，不把不同代次访问合并。验 base 内、外及混合索引、重复索引、失败回滚与真实 indirect/graphics 读回。 |
| R122 | P1 | Projected GPU coverage hash 临时容器反复分配 | `core/uma/uma_buffer_refresh.cpp:398–442,3854` ProjectedPageUploadHashKeyAfterClears 每个相关 pendingGpuClears 构造 next vector、reserve、遍历 rem 并 swap，单页内可重复分配。运行时已登记 P02-ProjectedHash，复核仍存在。 | 共享该运行时任务；先验证 gpuRanges 与 pending clears 的排序/覆盖条件，必要时归一化一次，再通过有序区间减法直接生成剩余 coverage hash 或复用 scratch；保留 Full/Partial/None、native offset、clearBeginIdx、异常时保守覆盖及哈希等价。用逐字节 oracle、混合 GPU/CPU ownership、部分页及乱序/重叠清除回归，统计命中频率和 allocation/self time。 |

实施顺序：优先 R115、R116、R117，随后 R118–R121；R119/R120 可作为小范围独立补丁，但不得删去真正的并发验证。R122 与 P02-ProjectedHash 共用实现和验收。R01–R09 与 R82–R112 中仍开放的原任务保持各自范围；已合入的 R88/R89 Bloom/victim、R37/R113 UAV 分类、R109 fixture 归并以及同设备 HWRT/PSO 共享不重新立项。保留 PSO 预热、Allocator Pool、Indirect Clamp Batch、WriteWatch Journal、共享 backing 和 GPU Detile 的有效路径。

验收口径：先运行对应 GPU/XMem/CPU oracle，再按项目规则执行受影响模块构建及必要的严格门禁；性能使用固定 workload、FSR Off 的 Voxel Demo，Release 与 Performance 分开，同指纹、同输出逐项 A/B（至少三次），观察 p50/p95/p99、token scans/bytes、unique lease、实际 dirty/upload、CPU self time。历史 `55c781b` Release 热中位 11.136 ms；Performance 窗口 1500 native dispatch 的 compute 226.60 ms、UD resolve 121.52 ms、Table UMA 33.33 ms、native record 2.81 ms 为排期参考，不当作本次 `81c73ba` 实测收益。原有 R07 上传依赖与 P09-PresentSRV 继续按运行时审计，不作为新增重复 ID。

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

### 原有仍开放的 8 项及新增 8 项优化子任务

| 前置问题或条件 | 影响任务 | 可执行边界 / 解除条件 |
| --- | --- | --- |
| 运行时 C04-UploadRetire / C04-NeutralGraySignal（2 项） | R81、R85 | 已 Execute 但 Signal 失败的资源必须保持在途；二次 Signal/等待失败、owner release/device rebind、overlap 回退顺序未闭环。先建立可靠完成证明或保留资源，再统一 ring acquire 和隔离测试注入；不得先删故障 oracle。 |
| 运行时 Q7 稀疏中间页解绑及 C06 描述符发布（5 项） | R90、R98、R99、R100、R107 | 同一 token/epoch、mirror/history 和 native view 发布边界需要协调。先保证按实际视图范围撤销、代次重验和在途 lease，保留 pending bit、负缓存、失败 retry 与 stale proof 拒绝；局部等价 helper 可独立实施，但改变失效/发布事务的归并必须在相应正确性契约建立后验收。 |
| 运行时 H04b staging 原生寿命及记账（1 项） | R91 | 共同回收 helper 仍须保持两种 pool 的独占引用、budget tag、device key 与锁外释放；验证 BAR/预算 teardown、在途引用和真实 trim。不可把两个 pool 的所有权或记账直接合并。 |

新增 R115–R122 共 8 项（其中 R122 与运行时 P02-ProjectedHash 同一任务），详见 §2.2；优先协调 R115/R116/R118/R120/R121 的 descriptor publication、summary 范围与 C02/C06 失效契约，R117 与 P03 recording/fence lifetime 协调，R119 需保持起止版本证明，R122 与 C02/C06 的 GPU ownership 写回契约协调。原剩余 8 项保持以上分组，不将既有 R01–R09 总体任务重复计为新增修复。

这些依赖只约束对应事务。独立运行时修复现可开始。R01–R09 的架构与性能工作及历史专项验收另有入口。后续每批以最新提交、真实运行、资源寿命和原验收断言为准。
