# BoxPCXS D3D12 深度冗余清理计划（仅未完成项）

> 2026-12-09；本轮复核基线本地 main `475f143`，包含其他代理尚未提交的工作区改动。上轮基线 `da235b4` → `475f143`。仅保留未完成任务；完成后直接从本文删除，不另设已完成列表。优先 D3D12，音频待办延期。

## 1. 当前范围

活跃待办 **26 项 D3D12**，延期音频 4 项，合计 30 项；另有独立正确性问题，不计入冗余数量。各项 ID 保持稳定。仅保留仍缺代码收口或专项验证的项目。

跨 BoxPCXS、ViceBox、BoxPCXS Runner、Xbox Voxel Demo、Demo Runner 检索 C/C++/INL 等源码与正式调用；排除 build、third_party、历史文档。读取定义、直接与间接消费者、状态读写、替代入口。当前结论为静态审计；动态分派、导出 ABI、外部消费者与错误路径仍须在执行前核对。禁止以测试专用为由直接删除正确性契约。优先消除热路径查询/原子/锁/分配和完整旧子系统，轻量测试探针迁移排后。行号随并行提交变化，按符号定位。

## 2. D3D12 未完成任务

| ID | 优先级 | 类别 | 模块 / 对象 | 具体证据与路径（相对于 BoxPCXS） | 清理方案 | 风险与必需验收 |
|---|---|---|---|---|---|---|
| R02 | P1 | Copy 侧已收口，共用层待做 | D3D12 / 两套上传器完成队列 | Copy 侧已改固定 16 槽、单一 fence、锁外回调；真实 GPU 用例验证全拒绝、部分成功、无回调和精确读回。 | Detile 合并另做，先厘清 C01 的 Execute 后 Signal 失败保活。 | 未声称覆盖满环、乱序、失败 Signal 或跨 uploader 共享。 |
| R18 | P1 | 迁移 | D3D12 / Residency 测试专用运行时 override | `scarlett_vram_budget.h:300,687`、`core/uma/scarlett_vram_budget.cpp:522` 附近；SetResidencyPriorityOverride 只有 `tests/memory/p07_registry_stress_oracle.h` 中三个调用。每次 IsResidencyPriorityActive 都先读该 atomic，再走缓存环境策略。 | 使用独立测试子进程，在首次读取前分别设置真实 PC_COMPAT_D3D12_RESIDENCY_PRIORITY=0/1，验证真实启停/downlevel，迁移后删除 override 与热路径分支。 | 中；必须保留 env kill-switch 两态、真实 GPU SetResidencyPriority 与 S_FALSE/failure counters。 |
| R29 | P1 | 迁移 | Physical Budget：测试独占的 Streamed Piece 记账模式 | `d3d12_xs/memory/scarlett_physical_budget.h` 的 `RecordStreamedPieceAlloc/Free`、`hasExplicitStreamedPieceTracking_`、`streamedHeapTaken_`；唯一调用在 `test_indirect_payload.cpp` H04 mixed placed pieces。现役纹理由 `RecordSrvTextureAlloc/Free` + `TagStreamedSubHeap` 记账，生产 Snapshot 永不进入 explicitTaken 模式（零 heap 情况也可直接算零）。 | 先核对真实 placed/committed/kept 物理身份，迁移混合分配测试到实际 lease/纹理记账入口；确保精确区分 heap 已占、heap 空闲及独立 committed 后，收口为一个权威算法，删除测试独占模式。不能通过简化 min 公式掩盖真实双计或少计。 | 中高；真实 heap + committed 混合、释放后保留空闲、内容共享、eviction、预算总额和 ABI 统计。 |
| R30 | P1 | 迁移 | ResourcePoolLeaseToken：第二套显式 Fence 生命周期 | `memory/scarlett_resource_pool_core.h:124–167`，`AttachFence` 只有 `test_allocator_fences.cpp:967,1045` 两处写入口，生产 `IsIdle` 检查 RefCount 后仍对未设置的 fence 加锁；recorder/buffer recycler 获取时各自 ClearFence。现役提交使用 keepAlive lease 的 COM 引用退休。 | 证明所有 production consumer 均通过真实 fence-backed keepAlive（包括失败/teardown），将两项显式 Fence 测试改成队列真实延迟 fence 保活与回收，再删除 AttachFence/ClearFence/IsFenceCompleted、独占 mutex/ComPtr/值。证据不足时保留安全机制，不降低退休正确性。 | 高；多队列在途、不提前复用、设备移除、失败 signal、shutdown、共享资源 lease。 |
| R33 | P1 | 迁移 | In-place Heap：测试专用 ModeOverrideSlot | `scarlett_gpu_shared_memory.h:935–946` 的 `SetScarlettInPlaceHeapModeOverride`、`ClearScarlettInPlaceHeapModeOverride` 仅由 `test_page_directory_refresh.cpp` 调用，`Get...Mode` 先读 override 再读 `ReadModeFromEnvironment()`。 | 按真实环境变量将 Disabled/Auto/ForceOn 三种能力测试分组，保留硬件支持、alias 与 fallback 路径；去掉仅为测试服务的动态 override，必要时使用显式、局部配置而非全局 mutable 开关。 | 中；真实 GPU in-place heap、Address1/Address/FileMapping、WC、UAV readback、关闭与强制模式。 |
| R34 | P1 | 入口已收口，故障注入待做 | UMA PageEpochRadix | 删除仅测试调用的 AdvanceEpoch/StampPage/StampRange，改由现役 ScopedStamp、批量及 no-alloc 写路径验证；正常并发、跨 leaf、超限及无分配回退通过。 | 不再恢复旧入口；仅保留真实批量分配失败注入的验收。 | 未专门制造进程内分配失败。 |
| R36 | P1 | 迁移 | CPU completion 地址保护：测试专用完整扫描路径 | `core/d3d12_xs_internal.h:655–720` 的 `VerifyAndReconcileCpuPageProtection` 仅在 `tests/submission/c01_c06_p03_queue_oracles.h:415` 被直接调用；生产 `FastQueryWritableCompletionQword` 与 `queue_exec_present.cpp` 已包含外部 VirtualProtect 与 RO guard reconciliation，实际 telemetry 也由现役路径写入。 | 先将测试改为实际 completion write/queue 提交流程而非手工调用 full-scan；对比多个 64 KiB 范围、跨 VAD、PAGE_NOACCESS/READONLY、writable allocation、外部保护改变的行为后，移除重复扫描 helper。若生产缺失范围检查，先修复再删除。 | 高；外部保护变化、跨页写、guard stale、XMem remap、原地址缓存及错误码。 |
| R37 | P1 | 归并 | Graphics UAV 访问分类重复遍历 | `translated/graphics_resource_access.h:24–96` 的各 bool wrapper 每次都重新 ClassifyGraphicsUavAccess；`core/d3d12_xs_cmdlist_translated_gfx.cpp:3507–3666` 同一 plan 反复调用 buffer/texture/unknown helper。`HasOpaqueGraphicsUavAccess`、`HasUnknownGraphicsUavWrites`、`HasOpaqueGraphicsTextureUavAccess` 当前主要是测试调用。 | 在不可变 plan 的同一消费段一次分类，传递 GraphicsUavAccess；unknown 仍按各自 incompleteTableAccess 计算。测试直接核对分类结果/生产派生策略，删除无必要的包装。记录一次 Draw/Indirect 的分类次数再判断实际收益；不要缓存随绑定变化的 incomplete 状态。 | 中；VS/MS/PS、opaque buffer/texture、root UAV、动态/不完整表、indirect batch invalidation 与 GPU ownership。 |
| R38 | P1 | 孤立包装已静态移除，原生回归待验 | Alias Pool：原手动 NotifyPoolReset 及正常 reset 语义 | 五仓无调用/导出，只移除孤立内部包装。原生产 new-range / same-range PFN remap 及层级、候选 generation、父 heap COM 保持，未重构。 | 仍需核真实同 VA reservation 重建/ABA，不能从孤立入口原先未调用推断所有事件已完整覆盖。 | 合法 native heap 的不同 reservation、同 VA/PFN remap及实际末份 COM；本轮未测试。 |
| R39 | P1 | 归并 | Page Directory：两套 staging chunk 切分/提交循环 | `memory/scarlett_arena_transfer.cpp` 的 `RecordUploadSnapshotToCommandList` 先定义 `flushStageChunk`，随后 directoryRuns（约270–315）与 arenaSpans（约342–395）各实现相同的 8 MiB 容量切片、payload offset 连续性、flush 与 ChunkCopyOp vector。差异仅 destination resource 选择及外围 barrier。 | 抽取共享的连续 payload chunk recorder/小型状态对象，复用容量、flush、偏移和资源 lease；directory 与 arena 的 barrier、resource lookup、delta 内容及顺序保持独立。不额外构造中间完整 span 列表，保持现有 CPU snapshot prefix decommit。 | 中；8 MiB 边界、多 arena、非连续 spans、directory+arena 混合、失败分配、真实 GPU readback 与 lease。 |
| R40 | P1 | 死统计已静态收口，保留活查询 | Streamed texture：五个无人读计数的预算调用边界 | 已删除五个只写/抄出的 streamed placement 计数。真实 `MayGrowStreamedHeaps(0)` 仍在成功新 parent heap 有 budget 的同一点；本身有 DXGI refresh/cadence 等真实副作用，不能按死调用移除。 | 不重复删已处理字段；继续区分真实 budget poll、准入、native heap tag 与记录展示。 | 后续实际正常置位/复用/独立分配、telemetry 与 DXGI 刷新验收；本轮未跑。 |
| R41 | P1 | 局部收口，剩诊断用途待核 | UMA Texture Dedup：partial / queue wait / guard / invalidation | 三个无读者 plansEvaluated、subresourcesChecked、trackedTextures 已静态收口；其余 partial/guard/queue/invalidation 需要先核是否接到 opt-in 的真实诊断。 | 保现有输出、锁、sidecar、dedup 与生命周期，不重复清已删字段。 | 普通上传、部分同步、dirty mip、queue 与日志；当前不运行。 |
| R44 | P1 | 直删候选 | Descriptor Access Summary：逐 BufferEntry 重复保存 registry epoch | `core/uma/uma_access_summary.h:65` BufferAccessEntry::recordOrMappingGen 唯一写入 `descriptors/descriptor_tables.cpp:486`，无消费者。AppendSlotAccessToSummary 的 regBufEpoch 形参仅用于这次赋值，当前四处调用。TableResourceAccessSummary 另存真实 registryBufferMutationEpoch，且有 bindingToken/guards。 | 删每 entry 的 8 字节逻辑字段及仅用于此赋值的参数和调用实参；保留所有实际 epoch 捕获、regQuiescent、bindingToken、resolved backing、guard 和 flags。编译后测 sizeof(BufferAccessEntry) 与大表内存，不承诺实际结构体节省。 | 低中；P02/R09 access summary、projected buffer、same-VA remap、pending raw、wide table、root/descriptor GPU ownership。 |
| R45 | P1 | 直删候选 | UMA Table Span TLS：registryMiss 的冗余状态 | `core/uma/uma_buffer_refresh_internal.h:737` 字段；`uma_buffer_refresh_state.cpp:2283` 清零，`uma_buffer_refresh_tables.cpp:1049,1158` 写入 false/!found，未见读取。相邻 valid 字段与实际 base/token 供正常逻辑判断。 | 删除字段和三处写入，只在确认有效状态含义后调整结构体 padding。不得把 valid=0、未注册、未找到 title VA、token 失效当成可跳过上传的同一状态。 | 低；UMA memo、registry mutation、projected/non-projected、no mapping、重复 SRV table refresh。 |
| R48 | P2 | 核验后删除 | UAV ShadowEntry：无消费的 lease slot 副本 | `scarlett_descriptor_bridge.h:501` UavShadowEntry::leaseRelativeSlot；`descriptors/descriptor_tables.cpp:1326–1336` 的 pushUavShadow 唯一写入，后续真实 raw-twin candidate 使用局部 relSlotPlusOne/relativeSlot 而非字段。该字段旁有 slot probe 注释，当前正处在并行 descriptor 改动区域。 | 先向最新 probe/descriptor 负责人核对是否已有待接线消费者；若已不需要，删字段与赋值/过时注释。保留真实 relativeSlot 参数和 raw tail DWORD 合并、每 range shadow identity、published binding 及 copy-back。 | 低中；同 resource 多 slot、重叠 range、raw twin tail、counter UAV、in-flight lease；不与宽表/空 typed view 正确性修复混合。 |
| R52 | P2 | 直删候选 | Barrier coalesce profile：无人读取的合并直方图 | `core/cmdlist/cmdlist_barriers_state.h:564–566` batchSizeP95/P99/Max；`cmdlist_barriers_queries.cpp:4371–4390` 构建 histAll、逐 bucket 合并并求两次百分位。实际日志 4043–4053 只使用 rbSizeP95/P99 和 bxSizeP95/P99，真实单类 histogram 仍有效。 | 删除合并 histogram 及只供其使用的 max/percentiles，保留两套真实 Barrier API 的分布、计数与 profile 采样开关。 | 低；BarrierX/ResourceBarrier profile 输出逐字段比较、C03/P04 GPU oracle；不修改 barrier 合并算法。 |
| R54 | P1 | 直删候选 | External Pass snapshot：无读取标志及恒 false split 恢复分支 | `core/cmdlist/cmdlist_barriers_state.h:735,738` emittedPreTransition/statefulPriorSplitInFlight；`cmdlist_barriers_queries.cpp:4620–4621,4657` 仅赋值 emittedPreTransition。Acquire 检测 splitInFlight 时返回错误后才把 prior split 设 false（4635–4640）；Restore 4890–4892 仍按此字段选择 BEGIN_ONLY/NONE。 | 确认所有 snapshot 仅由 Acquire 填充且无其他聚合赋值，删无人读 flag、恒 false 字段及不可达 BEGIN_ONLY 选择；保留 split-in-flight 拒绝、savedSubresourceStates、stateBefore/stateDuring、实际 barrier 与 stateful tracker restore。 | 中；C03 external pass clobber/restore、mixed depth、Upload/Readback fixed heap、split barrier pending reject 和无额外状态转换。 |
| R62 | P1 | 可满足性简化，重试迁移待做 | DynamicTablePool | 压力回调的私有 CanSatisfyLocked 只保留已在使用的“不跨预留区”语义，实际分配的 spill 策略不变。 | 将内层测试重试的断言迁到真实 Bridge 外层压力处理，再考虑移除；不得锁内 drain。 | 现有 allocator/宽区测试覆盖本次改动，不代表完整压力重试迁移。 |
| R64 | P1 | 源码已收口，专项回归待补 | Mip overlap Copy | 仅保留唯一生产使用的 resolver 异步入口；只有 S_OK 认定已提交，S_FALSE 改走原完整上传。正常流送升级和 NeutralGray GPU 测试通过。 | 精确验证实际 overlap 命中，以及未提交 S_FALSE 时旧 backing/粗细 mip 回读；Execute 后 Signal 失败独立处理。 | 原生 shrink、array/volume 和故障注入尚未完成。 |
| R66 | P1 | 固定模式已删，WB 真机已验 | Projected UMA 页合并 | `e951979` 已移除 includeNonGpuRanges；现有原生 GPU 用例证明写回一个 GPU-owned word 后保留未改 sibling。 | 不重复删除；剩跨 XMem、未对齐、无 baseline 与极端 ownership 组合。 | 保留 pendingGpuClears 与实际数据边界。 |
| R67 | P2 | 固定参数已删，专项覆盖待补 | UMA CPU span 分类 | `e951979` 已移除 allowReserveHoles；上一轮真实自有 WB/WC 页与 reserve/commit/RO metadata 对照通过。 | 不重复改分类；剩 MEM_MAPPED/XMem 与长 span 组合。 | 保留 MEM_FREE、VirtualQuery 失败等现有拒绝边界。 |
| R71 | P1 | 固定参数已删，专项覆盖待补 | VRAM Kept Cache | `f50f62c` 已移除包装层固定参数；CPU 预算与正常 trim 选择已经验证。 | 只补原生压力边界，保留真实强制刷新和保留策略，不重复删固定参数。 | 未制造实际系统显存压线。 |
| R72 | P1 | 源码已收口，专项验收待办 | SRV Geometry Slab：静态 retire / 原生持有回归 | 无读者的旧聚合已删除并由真实生产重链验证；保留 RetireStaticPieceLocked、xmemReclaimed/mutatedRetired 以及真实 fence。 | 不重复删计数，等后续普通 geometry lease 与原生释放专项。 | 正常 content reuse、真实现有统计、最后资源引用；本轮未执行。 |
| R73 | P1 | 核验后删或按需采样 | Sparse Copy Queue：九条未输出的运行统计 | `memory/scarlett_sparse_buffer_pool.h:1285–1301,1769–1786,2423–2435`：tileMapOps、copyOpsSubmitted、copyBytesSubmitted、ownedUploadsCreated、queueGpuWaitsIssued、cpuRingStalls、deferredUnmapsQueued/Promoted、coalescedTileMapRegions 各仅写入/聚合。生产 `srv_backing_decode.cpp:1508–1511` 只消费 uploadRingBytes/deferredUnmapsPending/immediateRemapConsumerWaits；C04 测试还消费 copyBatchesSubmitted/tileUnmapOps/coalescedCopyOps。 | 针对近期 sparse publication 诊断确认哪些指标应保留并实际输出；其余删除存储、聚合与独占更新（queueGpuWaitsIssued_ 为原子）。不删 recordedOps/batchBytes 等仍影响实际控制流的数据，不删 map/unmap、flush、等待、publication、队列容量与 error handling。 | 中；C04 cross-queue sparse GPU readback、Q6 全批 publication、pending unmap/remap、coalesce、失败回滚；保留上述六个实际使用的指标。 |
| R74 | P1 | 观测冗余已静态收口，原生验证待办 | AS Slab/HWRT：无人读 snapshot 输出 | AS slab 三统计此前已收口；本批再删无人读的 asSlabCount/asStandaloneBytes/asStandaloneCount/tlasRemapCacheRebuilds 副本及后者独占计数。真实 native pool/use 数值、cache rebuild/hit/drop、owner 与 memory.blas 保持。 | 不重复删已经移除的字段，待运行验证真实 HWRT 格式、原生分配/释放和寿命。 | 正常 BLAS/TLAS、owner、记账及生命周期；本批仅静态，未构建或测试。 |
| R77 | P2 | 直删候选 | Writable Buffer Publication：未消费 observedCpuVa 诊断副本 | `memory/scarlett_writable_buffer_publication.h:93` observedCpuVa，仅 `.cpp:631` 从 curCpu 转抄。真正 curCpu 仍用于地址检查，observedToken 用于身份校验，rejectKind/Reason 有实际消费者。 | 删除该输出成员和转抄，保留实际 ActiveCpuAddress 与 VA、token、native identity、PFN、protection validation；若正在增强 rejected publication trace，先确认确需该字段并接入真实输出。 | 低；writable alias、same VA remap、readback publication invalidation、拒绝原因和真实 GPU readback。 |

### 本轮新增任务的证据边界

- R61–R77 为补漏审计：不只统计零引用符号，另检查 C++/INL 调用处的固定 bool/零/null 参数和多级字段转抄；文本扫描先产生候选，再通过五仓精确搜索和函数体复核。跨项目验证揭示 `missingInInspect` 有 Runner 消费者、`isUmaPoolBacked` 有 Compute/CBV 消费者、AsSlabPoolStats::standaloneCount/Bytes 有 HWRT 与测试消费者，均保留。模板/inline 固定参数的编译期开销可能已经消失，以减少错误模式/API 为主要收益。
- R61 旧 restage 模式与 R62 两套 descriptor 压力编排优先关注热路径；R64 的固定异步模式仍是独立待办。R69 只收口 LargeStaticSpan，不改变实际 dynamic UploadedSpan。R73/R74 的未消费统计应和当前 sparse/HWRT 正确性取证需求协调，不能在仍需该诊断的情况下删除。
- 第一轮宽字段检索因超时未完成，改用逐文件 token 交集及精确 rg 复核。参数扫描只是候选生成（不处理所有 C++ 模板/重载、回调及动态分派），发现的误判未列入表；正式清理前必须核对最新源码、完整参数列表、实际 consumer 和聚合布局。本轮仅修改文档，未构建/运行测试或提交。

- R40–R59 为静态审计新增项，未执行删除、重构或独立编译。`直删候选` 指已核对精确符号读写、当前五项目源码无现役读者，执行前仍须确认最新提交、aggregate/ABI、raw-byte/hash/序列化及实际 telemetry schema。`核验后删或按需采样` 保留真实取证价值；`迁移` 必须先让现有 oracle 检查现役生产契约。
- R40 为多层调用候选；其真实 DXGI 刷新副作用需先核对，不能只看返回字段无人读取。R41 是默认运行的未输出统计，需与正在处理的 partial texture / guard / device error 证据协调，不为清理而消除所需诊断。R42 的 globalWriteEpoch_ 仍作为真实写入序列，绝不和 aliasWriteEpoch_ 一并删。R44/R45/R46/R47/R48 均涉及正在修改的 Descriptor/UMA 文件，独立 diff 归属并按实际 generation、token、scope 验证。
- 静态扫描排除游戏资源、third_party、构建产物；含 `.inl/.inc`，避免把被内联实现调用的接口误判为零引用。显式 padding（如 DedupShard::pad0_ 的 64-byte cache-line 约束）、导出 vtable/ABI、真实回调注册和 PCSH 字节布局不列为死字段。
- 审计范围纠正：`da235b4` 已删除旧 VRAM forwarding API，R18 的 residency override 仍存在；`1d2a941` 的旧 RecordSync 已收口，R11 不重新打开。当前 R01/R02 仍有 Copy jobResults/vector completion；Detile 固定容量收口已在工作区，现有隔离 SDK 纹理 oracle 不覆盖修改后的异步回调和满环。执行前以运行审计中的对应 receipt 为准。

## 3. 独立正确性问题（不计入冗余任务）

| ID | 问题 | 证据与执行约束 |
|---|---|---|
| C01 | Execute 后 Signal 失败的资源生命周期 | `core/uma/uma_texture_ahead.cpp` SubmitCopyBatch 与 `compute/rdna2_detile_cs.cpp` SubmitBatch：ExecuteCommandLists 后 Signal 失败分支清除保活资源。先检查并行修复是否已覆盖并有失败注入证据，再统一完成队列 R01/R02；禁止把 Signal 失败当作 Execute 未发生。 |
| C02 | HDR Twin 来源解绑与缓存退休 | `CrossFormatAliasTwinRegistry::OnSourceDestroyed` 直接调用仍集中在测试，释放 cached ownership 的真实生产入口须沿 GetOrCreateTwin/sourceToTwins_/TwinLifetimeTag/OnTwinDestroyed 核对。对应 [运行时缺陷 L5](D3D12_RUNTIME_REWORK_20261208.md)：最后 title owner 的解绑待验证；保留 in-flight pin、native-only 互操作及 abandoned-list journal 清理边界。不可作为普通死函数删除。 |

此处 C01/C02 为本清理计划局部编号；运行时审计的 C01 Device Hung 是独立实机故障，不据上传 Signal 失败源码推导故障原因。

## 4. 推荐执行顺序

| 批次 | 任务 | 验收要求 |
|---|---|---|
| A | R40 | 复查 MayGrowStreamedHeaps 调用和预算刷新 cadence，保留实际准入、trim 和物理记账；未证明副作用等价前不删。 |
| B | R44、R45、R52 | 小批次直删候选；每项核对实际读者与结构布局，binding/UMA、placement、allocator、PCSH、barrier、SDK ABI 专项并保留输出。 |
| C | R02、R30、R39 | 上传生命周期正确性优先；先处理 C01，按队列类型保留真实录制策略，GPU completion、Fence 顺序、部分成功、满环、shutdown、错误路径与 GPU bytes。 |
| D | R29、R34、R36、R38、R42、R48、R54 | 资源预算、页代次、alias 生命周期和外部 pass/统计契约收口；真实物理账目、PFN/ABA、RO guard、keepAlive；不能用只读 CPU shadow 代替真实回读。R48 先核对正在开发的 probe。 |
| E | R37、R33、R18、R41 | 热路径分类及配置/诊断收口；统一真实启动配置，保留两态/三态环境契约、PSO/descriptor/GPU ownership；R41 先确认诊断采样需求。 |
| F | R48、R52、R73 小项、R77 | 仅迁移测试入口，优先直接使用真实 PrepareForDispatch/PrepareSubmissionUpload、Detailed query；必须保留所有边界断言。 |
| G | R61、R66、R67、R71、R72、R77 | 本轮固定参数/无人读状态专项；分 descriptor、UMA、PSO、placement、indirect、ABI 小批次构建；C++ 模板固定分支以维护收益为主。 |
| H | R62、R64、R69、R73、R74 | 必须先完成真实 GPU 资源、fence、映射和 telemetry 证据核对。压力重试迁移不得削弱 allocator oracle；Signal/owner 边界优先于统一 uploader；Sparse/HWRT 统计先确认取证需求。 |

## 5. 尚需核验的结构性问题（不计入任务数）

- Descriptor Stable Binding Plan / Active Table Sharing / Token Snapshot / Mutation Stamp / CBV Fast Check：不同失效域需要各自证明。测量 lookup、hash、hit/miss、lease size 和失效组合后，才选择进一步收口。
- Page Directory::UnregisterHeap 与 FastHeapCache：直接调用集中在测试，必须核对实际 heap release、地址复用与真实 unregister 回调。
- PSO IdleTrimHook / 辅助队列 wait registry：真实生产回调仍存在，测试 unregister 负责生命周期契约；不可按测试调用数量删除。
- 通用 fixture：统一同语义的 buffer/readback/queue fixture，保留真实 GPU、XMem、独立 SDK/ABI 和失败注入证据。`bcec869` 已迁移 indirect_payload 三个局部包装至共用 helper，不重复计数。尚未完成的旧审计 S04/S05/S06/S09、D01–D09 需按当前 case/行为重新核验，验收完成后直接删除旧待办。
- `ScarlettPlacementDecision::shouldReclaimL1` 与 `placement.deferGpuLanding` 当前主要由测试读取，不能直接当写后无读字段；先检查生产真正回收和延迟落地是否已用其他权威决策，并迁移相应 oracle。不与已收口的 staging 推荐值混作同项。
- 预算与诊断字段裁剪不改变正式 ABI、已有日志结构和必要观测。对于 telemetry 仍需增强的实机缺陷，应让统计产生实际消费或仅在诊断开启时采集；不因静态未读而盲删有价值的取证链。

## 6. 延期音频任务

用户要求优先 D3D12，以下仍未完成但暂不推进。

| ID | 优先级 | 类别 | 模块 / 对象 | 具体证据与路径（相对于 BoxPCXS） | 清理方案 | 风险与必需验收 |
|---|---|---|---|---|---|---|
| R19 | P1 | 迁移 | Audio / 完整 ClipVoice 旧播放支路 | `audio_backend/src/audio_mixer.cpp:124,309–425,582–657`、`include/pc_compat_audio/audio_mixer.h`；PlayClipFloat 的可见消费者是三处 audio_backend_test，PlayClipInt16 仅转发且无调用，生产 AcpHal/Chad/XApu 创建 PCM streams。 | 先把 Opus 波形、24 kHz resampling/pan、hot signal limiter 测试迁至 CreatePcmStream/PushPcmStreamFloat，再删除 ClipVoice、handle/stop/update 及 renderClipsScratch 链。保留 PCM 重采样、pan、循环语义如仍有真实契约。 | 中高；静态库 API 与外部调用核对；PCM/GDK 音频、频率、RMS、limiter、stream underrun、音频 DLL ABI。 |
| R20 | P1 | 迁移 | Audio / 恒定的全局混音增益、Mute 和 Limiter 开关 | `audio_backend/src/audio_mixer.cpp:262–306,789–817`。SetMasterGain、SetBusGain、SetMuted、SetSoftLimiterEnabled 在五个项目中无调用；masterGain=1、busGains=1、muted=false、softLimiterEnabled=true。每帧仍读取多个 atomic 与 limiter 分支。 | 确认 AudioMixBus 静态库公开契约后，收口未使用的全局调节接口和恒定状态。保留实际 VoiceParams gain/pan/pitch、软限幅和非有限数处理；不能误删外部音量控制。 | 中；Unity gain、立体声 pan、hot signal 限幅、混音叠加、实际 WASAPI 输出。 |
| R21 | P1 | 迁移 | Audio / PCM 参数写接口与每次渲染锁 | `audio_backend/src/audio_mixer.cpp:489–509,666–670`。UpdatePcmStreamParams 无调用，生产 CreatePcmStream 初始化 params 后 renderer 每个 stream 仍持 paramMutex 拷贝。 | 确认创建后没有间接写入、且外部库不承诺动态参数更新，再删 UpdatePcmStreamParams，改为不可变 stream params，去掉仅为此服务的锁。consumeMutex/producer ring 的必要同步保留。 | 中；并发创建/销毁/clear/push/render，采样率、gain、pan、pitch 与 underrun 回归。 |
| R22 | P1 | 迁移 | Audio / 测试专用混音 meter 热路径 | `audio_backend/src/audio_mixer.cpp:775–858`，GetMeterStats 唯一可见调用 `audio_backend/tests/audio_backend_test.cpp:400`；ResetMeterStats 无调用。生产每帧计算 peak/RMS 和统计、持 meter lock；shared-host ABI telemetry 是另一套实际消费者。 | 先将波形数值测试用 OfflineCaptureSink 或独立观测器验证；若仍需要 underrun/nonfinite 诊断，则引入真实启用条件而非删除必需统计。移除无人读取的默认 per-frame meter 计算，保留正式 ABI telemetry。 | 中；声音字节/频率、underrun、NaN sanitization、WASAPI 性能和共享 telemetry ABI。 |

## 7. 验收门禁

```powershell
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -Gate quick -Jobs 4
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -SkipBuild -Gate strict
& ./d3d12_xs/build.ps1 -SkipBuild -Tests d3d12_xs_texture_layout_test.exe -TestArgs @('--case','gpu_xor','--case','gpu_sdk')
```

每项关闭前：重新核对现役引用及导出；对应 CPU/GPU/SDK/ABI oracle 通过；按改动边界单独提交，保留源码 SHA、日志和实际覆盖范围于提交记录或运行审计。新结构需要实测分配、锁、CPU/GPU 时间、VRAM，不能以静态 LOC 推算 FPS。协调并行构建，不覆盖他人改动或产物；本报告不存放已完成项目。
