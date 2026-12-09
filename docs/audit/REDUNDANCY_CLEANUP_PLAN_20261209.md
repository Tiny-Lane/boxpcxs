# BoxPCXS 兼容层冗余清理计划

> 2026-12-09。审计基线为本地 main `55c781b`。清理台账保留当前仍需修改或验证的工作。渲染行为、GPU 数据正确性和性能测量归运行时审计。 [运行时审计](D3D12_RUNTIME_REWORK_20261208.md) · [历史 ID 与回执](REDUNDANCY_AUDIT_20261208.md)

## 1. 可单独清理的源码

| ID | 优先级 | 源码证据 | 清理和验收 |
| --- | --- | --- | --- |
| R80 | P2 | `memory/scarlett_memory_domains.cpp:835,901,1000,1015` 写 `placement.deferGpuLanding` 和 `shouldReclaimL1`。读取局限于 `test_placement_policy.cpp:241,374,417,544`。生产 OOM 回收走 `core/device/device_fast_state.cpp:810–822`，生产 lazy 路由由 `core/d3d12_xs_device_resources.cpp` 的地址和资源 flags 决定。 | 先将测试迁到实际 lazy registration、memory domain budget 和 OOM 回收，再连同无消费的建议值及其专属计算收口。保留真实的 staged/kept、`needsInitializeContents` 和 `preferInPlace` 等生产决策。 |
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

以下为剩余 16 项可在代码中复核的重复或固定模式，另有第 1 节两项。只归并相同部分，原有 ABI、锁、失效代次、数据边界与回归继续有效。行号用于定位，后续以符号和调用链为准。

| ID | 优先级 | 类型 | 直接源码证据 | 清理和验收 |
| --- | --- | --- | --- | --- |
| R82 | P1 | 重复 proof | `core/uma/uma_buffer_refresh.cpp:1294–1316,1360–1394` 与 `1626–1648,1680–1714`：full/sub RO summary 的 title/CPU radix max、canonical/alias epoch 补查及 syncedEpoch 比较复制两套。 | 共享只读范围计算和 epoch proof；shared-lock 的 AdvanceAtomicMax/fastCleanRadixEpoch 与 exclusive revalidation 的 store、统计各自保留。验证同 VA、peer/alias、部分范围及 XMem 失效。 |
| R83 | P1 | 重复 slot 状态机 | `memory/scarlett_write_watch_journal.cpp:1651–1693,2228–2278` 两个 findOrClaimSlot：EnsureSetCommitted、匹配已存在页、选择 empty/aged Faulted、VEH disarm 门控、清理 slot 字段和 release 发布 pageAddr 同一算法；仅 exclusion 形状不同。 | 共享持锁 slot claim helper，单/双页及多 alias 传入各自 exclusion。保持 stripe 锁顺序、保护/回滚及原有原子顺序。验证 set 满、aged fault、VEH、多 alias 和 OOM。 |
| R84 | P1 | 重复子页扫描 | `descriptors/descriptor_tables.cpp:7269–7330,7488–7540`：两个 armed block 分支各自遍历 16 个 4 KiB 页，检查 rolling hash 的 retry/deferred tag、命中旧 hash 时直接 processAlignedPageSlots、缺 hash 时扫描并汇总 fail/def。 | 共享 tagged-armed scan；不改全局清除/force-dirty 的独立全扫描、visited bits、失败恢复及真实重试。保留 RO guard、failed/deferred、partial publication 回归。 |
| R85 | P1 | 重复 ring 录制前置 | `srv_backing/srv_backing_upload.cpp:1379–1412,1535–1567`：同一 NeutralGrayUploadCtx 的 UploadLocked/CopyOverlappingMipsLocked 各自 sweep、找空槽、满环找最老 fence、wait、再 sweep、EnsureRingSlotLocked、reset allocator/list。 | 共享同一 context 内的 acquire-recording-slot 过程。保留 fill/overlap 的资源与 barrier 区别；运行时 C04 的失败 Signal/teardown 修复优先，不能借归并降低保活要求。 |
| R90 | P1 | 重复创建调度 | `descriptors/descriptor_pending_commit.cpp:578–624,770–816`：effective mirror token 与 cached token 两支重复 lookup-only materialize、bake eligibility、ordinary/priority quota、QPC gate、pending bits 恢复/游标、create 计数和 eviction epoch 重查。 | 共享物化调度/预算结果；保留两类 token 的 mirrorSig/snapSeq 重验、native 发布、锁和失败 placeholder。验证 budget 边界、hit 不计 create、eviction 变化和 pending 恢复。 |
| R91 | P1 | 重复池回收 | `core/cmdlist/cmdlist_side_state.cpp:2614–2683,3041–3111`：SmallReadbackStagingPool::TrimToBytes/ReleaseForDevice 与 UmaCopyStagingPool::TrimIdle/ReleaseForDevice 逐次计算 COM 独占 slab、按 lastUsedSeq 选 victim、移出 dropped 后锁外释放，设备删除同构。 | 共享现有裁剪/按设备摘除算法；保持两个 pool、heap type、预算 tag、activeHint、真实引用与锁外析构。不得用旧 refcount 快照释放在途资源。验证 H04b/R09、multi-device、真实回读与上传。 |
| R95 | P2 | 测试独占重复分类 | `memory/scarlett_memory_domains.cpp:757–779` IsScarlettResourceGpuWriteDomain 另做 XMem decode、requested heap、effective CPU/GPU use 分类，与 DecideScarlettResourcePlacement:781–816 重复；五仓调用仅 `test_placement_policy.cpp:279,283,288`。 | 迁移原三个分类断言及相应组合至正式 decision.use，删测试独占 helper。deferGpuLanding/shouldReclaimL1 已在现版 R80，避免重复计数。保留实际 lazy landing 和 budget 策略。 |
| R98 | P1 | 重复 RAW 解码事务前段 | `descriptors/descriptor_materialization.cpp:720–823` MaterializePendingRawSlotLocked 与 `1355–1434` ResolvePendingRawToken 的 history fallback：重复 callback snapshot 后的 VA shard/epoch capture、TrackConcretePendingRawVa、callback decode、相同 unaligned shadow acquire、FinalizeDecodedPendingRawBufferSrv、相同 Xray 三段计时、BuildPendingRawEpochStamp/fast class。 | 抽取共同 decode/shadow/stamp 生成；调用者提供 fromHistory、mirror 是否 intern 及实际 heap/slot/seq。保留本地 slot sequence 校验、history 发布、guard 再检查与不同恢复路径，绝不把 native publication 提前。覆盖正常 RAW、history fallback、VA remap、shadow OOM、null retry。 |
| R99 | P1 | 重复 Lazy View 发布尾部 | `descriptors/descriptor_materialization.cpp:1608–1703,1749–1849` UpgradeMaterializedLazySlotsInRange 的 SRV 与 buffer UAV 分支：真实 view create 后，均选择 raw twin staging/direct visible、设置 shadow projection、发布 mirror token、写 stride、存 shadow、构造 NativeView/复制 native bytes/quick key、清 dirty、删 lazy entry、更新 meta/memo。 | 共享同 slot 的 metadata commit 与 NativeView 字节/quick-key 安装；保留 typed SRV/UAV、UAV counter/MarkWritten、packed HDR、各 lazy map 及已匹配的 snapshot。验证 shadow/raw twin、counter、OOM、失败 Publish、同槽重写及 GPU 数据。 |
| R100 | P1 | 重复 seqlock 快读与 epoch 判定 | `descriptors/descriptor_mirror_stores.cpp:1340–1418,1446–1515` PendingRawHistoryStore::TryLookupMaterializedState/TryFastInspectBufferSrv：重复 fastChunks 索引、ver 前后校验、相同 8 字段读取、acquire fence、packed meta/epochMode/nullBucket 的五路当前性判断、token 重建。 | 共享只读 coherent snapshot 与 epoch 校验；返回明确的 unavailable/raced/stale/valid 状态，保留前者锁内 fallback 与后者只走快路的区别、fastClass/state 约束和 TouchClockBit 时机。验证 torn snapshot、shard/global/zeroVA/null bucket、eviction 和并发更新。 |
| R101 | P1 | 重复 alias chunk 缓存发布 | `core/cmdlist/cmdlist_side_state.cpp:8436–8467,8505–8536`：部分缓存命中补查询与 full atomic fallback 两支分别 ExtractChunkLocalSpans、QueryCmdXMemSectionEpochSet、检查 mapping generation、按 extract 失败/empty/with-alias 证书发布三类 chunk。变量仅 subGen/fullGen、query base 与 spans 不同。 | 提取单 chunk certification/publication，保持 generation 变化时 break、完整覆盖边界、peer guard、查询 slice 拼接与 full fallback 的不同事务；不合并缓存身份。真实 remap、无 alias/有 alias、跨 chunk、peer pool 变化与 GPU alias copy。 |
| R102 | P1 | 重复 block CPU 来源选择 | `core/uma/uma_buffer_refresh.cpp:3442–3466,3535–3560`：GPU-owned 首次 seed baseline 与普通 block hash 扫描分别计算 4KiB span、选择 direct cpuBase、当前 64KiB cpuAliasPage 或 QueryUmaRangeStateZeroExcept；三支条件相同，仅 seed/scan 局部名不同。 | 共享 block range probe 结果，外层保留 seed-only 不上传、pendingSubHashes、真实 guarded hash/read fallback 以及 normal copy 决策。验证 streaming、unaligned span、跨页、no baseline、GPU ownership、SEH/映射失败。 |
| R106 | P1 | 重复 Root Pool 后缀截断 | `core/binding/uma_root_buffer_pool.cpp:2231–2259,2492–2524`：UAV 与纯 SRV 分离后的 suffix trim、并发邻接冲突后的 trimFront=0 分支，重复 sizeBytes、页/RO block 数量、resize、末页 hash 无效及末 block 清零；committedSpans 截断循环是同一 clip 在 trimFront=0 的特例。 | 共享后缀 metadata shrink/clip；仍保留 trimFront>0 时的 cpuBase/gpuVa/写偏移调整及整块 hash 清理。锁、并发 GPU 邻居、disjoint SRV/UAV 和真实 root span 保持。 |
| R107 | P1 | 重复 Lazy descriptor 写入前段 | `descriptors/descriptor_writes.cpp:455–490,575–610` RecordLazyShaderResourceView/RecordLazyUnorderedAccessView：同 bridge shared lock 下 FindCpu、loose mirror dest 合法性、intern→SEH token copy→计数，以及已注册 heap 的 CanMirror、view stripe、ClearPendingRawSlot、InvalidateWriteMemo、ResetNativeView、stride 更新。 | 共享 loose token 发布和注册 slot 的共同初始化，分别传 SRV/UAV intern/build 行为。保留 typed null/neutral/lazy UAV tag、counter、raw twin、后续 lazy map 与 native publish。回归 loose/registered、read-only、SEH/OOM 和实际升级。 |
| R108 | P1 | 重复 CPU→staging 准备 | `core/cmdlist/cmdlist_side_state.cpp:3414–3455,3565–3608` TryCopyUmaBufferFromCpuSource 与 TryStageUmaPlacedTextureSource：相同 ActiveCpuAddress/Bytes 范围及可读性检查、cached desktop device fallback、AcquireSlice、CopyFromScarlettUmaCpu、失败/Unmap。纹理另有 padding 清零、512B 对齐，buffer 对齐/允许 one-shot 不同。 | 共享 CPU source staged-copy 内核（区分 copyBytes/allocBytes、alignment、one-shot），保留各自 GPU ownership/projection/dst eligibility、predication、镜像、barrier、统计与 keep-alive。回归 buffer/placed texture/unaligned rows/readback fallback。 |
| R112 | P2 | 不可达 wrapper exit 分支 | `core/d3d12_xs_cmdlist_core.cpp:471–479` FlushInProcessTelemetryNow(bool isExit) 五仓唯一调用 `core/d3d12_xs_runtime.cpp:718` 传 false；该 wrapper 内 if(isExit) 的 detach 分支没有调用入口。 | 只收口现役 flush wrapper，继续以 false 调真实 Flush/FlushAndMaybeDetach；保留其它真实进程退出、显式 teardown 或安全 detach 契约。回归正常 flush、device/session release、进程退出；执行前复核导出和动态回调。 |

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

### 仍开放的 18 项

| 前置问题或条件 | 影响任务 | 可执行边界 / 解除条件 |
| --- | --- | --- |
| 运行时 C04-UploadRetire / C04-NeutralGraySignal（2 项） | R81、R85 | 已 Execute 但 Signal 失败的资源必须保持在途；二次 Signal/等待失败、owner release/device rebind、overlap 回退顺序未闭环。先建立可靠完成证明或保留资源，再统一 ring acquire 和隔离测试注入；不得先删故障 oracle。 |
| 运行时 Q7 稀疏中间页解绑及 C06 描述符发布（6 项） | R84、R90、R98、R99、R100、R107 | 同一 token/epoch、mirror/history 和 native view 发布边界需要协调。先保证按实际视图范围撤销、代次重验和在途 lease，保留 pending bit、负缓存、失败 retry 与 stale proof 拒绝；局部等价 helper 可独立实施，但改变失效/发布事务的归并必须在相应正确性契约建立后验收。 |
| 运行时 C02/C06 映射、RO guard 与写回（6 项） | R82、R83、R101、R102、R106、R108 | 核对真实映射/owner、shared/exclusive lock、VEH 与 epoch、GPU ownership 及回读一致性。纯范围计算可独立归并；涉及缓存发布、截断、重映射、保活的改动需按各自真实 GPU/XMem oracle 验收，不依靠删检查绕过问题。 |
| 运行时 H04b staging 原生寿命及记账（1 项） | R91 | 共同回收 helper 仍须保持两种 pool 的独占引用、budget tag、device key 与锁外释放；验证 BAR/预算 teardown、在途引用和真实 trim。不可把两个 pool 的所有权或记账直接合并。 |
| Placement 测试迁移（2 项） | R80、R95 | 将测试断言迁往正式 lazy registration、预算回收及 decision.use，覆盖原分类输入；去掉测试独占入口和无生产消费的推荐值。两项协调，不重复删除同一计算链。 |
| 退出路径复核（1 项） | R112 | 仅在核对正式进程退出、动态回调与其它 teardown 后，收口当前恒 false 的 FlushInProcessTelemetryNow wrapper；真实退出 detach 行为必须由其有效入口继续承担，不能删除尚需保留的退出契约。 |

这些依赖只约束对应事务。独立运行时修复现可开始。R01–R09 的架构与性能工作及历史专项验收另有入口。后续每批以最新提交、真实运行、资源寿命和原验收断言为准。
