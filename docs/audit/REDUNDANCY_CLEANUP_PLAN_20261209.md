# BoxPCXS D3D12 深度冗余清理计划（仅未完成项）

> 2026-12-09；复核基线本地 main `17f62fc`，其上为前后两轮并行清理提交。上轮基线 `da235b4` → `475f143` → `17f62fc`。仅保留未完成任务；完成后直接从本文删除，不另设已完成列表。本轮第二批（R02/R30/R34/R36/R38/R40/R64/R66/R67/R71 代码与测试补充、C01 故障注入、音频 R19–R22）已写入工作区但未经构建验证：同工作树存在并发外部修改导致构建中断，验证通过前保留对应条目并标注待验证，验证完成后由主代理删除。

## 1. 当前范围

活跃待办 **10 项 D3D12**（代码已补齐，构建验证待补），音频 4 项（代码已完成，验证待补），合计 14 项；另有独立正确性问题 C01（代码已修复，故障注入代码已补，运行验证待补），不计入冗余数量。各项 ID 保持稳定。仅保留仍缺代码收口或专项验证的项目。

跨 BoxPCXS、ViceBox、BoxPCXS Runner、Xbox Voxel Demo、Demo Runner 检索 C/C++/INL 等源码与正式调用；排除 build、third_party、历史文档。读取定义、直接与间接消费者、状态读写、替代入口。当前结论为静态审计；动态分派、导出 ABI、外部消费者与错误路径仍须在执行前核对。禁止以测试专用为由直接删除正确性契约。优先消除热路径查询/原子/锁/分配和完整旧子系统，轻量测试探针迁移排后。行号随并行提交变化，按符号定位。

## 2. D3D12 未完成任务

| ID | 优先级 | 类别 | 模块 / 对象 | 具体证据与路径（相对于 BoxPCXS） | 清理方案 | 风险与必需验收 |
|---|---|---|---|---|---|---|
| R02 | P1 | 已评估保留两套，专项注入待补 | D3D12 / 两套上传器完成队列 | Copy 侧固定 16 槽、单一 fence、锁外回调；C01 已在 Copy、Detile 与 srv 上传三处修复 Execute 后 Signal 失败保活（保留占用槽与 fence 值，Shutdown 重发 Signal 排空）。合并评估确认两套在队列类型、录制锁策略、空批次与背压语义上存在实质差异，保留独立实现。 | 补 Signal 失败故障注入（满环、乱序完成、跨 uploader 不共享）验证后关闭。 | 失败 Signal 尚无注入点，满环与乱序完成未做运行验证。 |
| R30 | P1 | 迁移 | ResourcePoolLeaseToken：第二套显式 Fence 生命周期 | `memory/scarlett_resource_pool_core.h:124–167`，`AttachFence` 只有 `test_allocator_fences.cpp:967,1045` 两处写入口，生产 `IsIdle` 检查 RefCount 后仍对未设置的 fence 加锁；recorder/buffer recycler 获取时各自 ClearFence。现役提交使用 keepAlive lease 的 COM 引用退休。 | 证明所有 production consumer 均通过真实 fence-backed keepAlive（包括失败/teardown），将两项显式 Fence 测试改成队列真实延迟 fence 保活与回收，再删除 AttachFence/ClearFence/IsFenceCompleted、独占 mutex/ComPtr/值。C01 三处代码已修复，但无 Signal 失败注入证据，多队列与共享分片未经运行验证，证据仍不足，完整保留安全机制，不降低退休正确性。 | 高；多队列在途、不提前复用、设备移除、失败 signal 注入、shutdown、共享资源 lease。 |
| R34 | P1 | 入口已收口，故障注入待做 | UMA PageEpochRadix | 删除仅测试调用的 AdvanceEpoch/StampPage/StampRange，改由现役 ScopedStamp、批量及 no-alloc 写路径验证；正常并发、跨 leaf、超限及无分配回退通过。 | 不再恢复旧入口；`uma_page_epoch_radix_and_stress` 本轮通过。仅保留真实批量分配失败注入的验收（需最小测试缝）。 | 未专门制造进程内分配失败。 |
| R36 | P1 | 测试已迁移，helper 保留待等价证据 | CPU completion 地址保护：测试专用完整扫描路径 | `core/d3d12_xs_internal.h:655–720` 的 `VerifyAndReconcileCpuPageProtection` 仅在 `tests/submission/c01_c06_p03_queue_oracles.h:415` 被直接调用；生产 `FastQueryWritableCompletionQword` 与 `queue_exec_present.cpp` 已包含外部 VirtualProtect 与 RO guard reconciliation，实际 telemetry 也由现役路径写入。 | 测试已改为现役生产门控（`ValidateReadbackPublicationTarget` 与 `FastQueryWritableCompletionQword`）并通过 C06。helper 因热缓存陈旧、XMem 身份及错误码粒度不等价保留定义（已无调用方），待真实流程多范围、跨 VAD、外部保护变化对照证据齐备后删除；若届时发现生产缺失范围检查，先修复再删除。 | 高；外部保护变化、跨页写、guard stale、XMem remap、原地址缓存及错误码。 |
| R38 | P1 | 孤立包装已静态移除，原生回归待验 | Alias Pool：原手动 NotifyPoolReset 及正常 reset 语义 | 五仓无调用/导出，只移除孤立内部包装。原生产 new-range / same-range PFN remap 及层级、候选 generation、父 heap COM 保持，未重构。 | `alias_pool_gpu` 本轮通过；仍需真实同 VA reservation 重建/ABA 场景，不能从孤立入口原先未调用推断所有事件已完整覆盖。 | 合法 native heap 的不同 reservation、同 VA/PFN remap及实际末份 COM；本轮未测试。 |
| R64 | P1 | 源码已收口，新增回归已通过，专项待补 | Mip overlap Copy | 仅保留唯一生产使用的 resolver 异步入口；只有 S_OK 认定已提交，S_FALSE 改走原完整上传。本轮新增 `mip-overlap-copy` 用例通过：精确命中全球 mip [2..4)、保留粗 mip、S_FALSE 不排队。 | 精确验证原生 shrink、array/volume，以及 resolver 层强制 S_FALSE 后完整上传的旧 backing/粗细 mip 回读；Execute 后 Signal 失败注入独立处理（C01 代码已修复）。 | 原生 shrink、array/volume、强制回退与故障注入尚未完成。 |
| R40 | P1 | 死统计已静态收口，保留活查询 | Streamed texture：五个无人读计数的预算调用边界 | 已删除五个只写/抄出的 streamed placement 计数。真实 `MayGrowStreamedHeaps(0)` 仍在成功新 parent heap 有 budget 的同一点；本身有 DXGI refresh/cadence 等真实副作用，不能按死调用移除。 | 不重复删已处理字段；继续区分真实 budget poll、准入、native heap tag 与记录展示。 | `placed-tex-pool` 本轮通过；实际显存压线下 DXGI 刷新节奏、准入与独立分配验收待补。 |
| R66 | P1 | 固定模式已删，WB 真机已验 | Projected UMA 页合并 | `e951979` 已移除 includeNonGpuRanges；现有原生 GPU 用例证明写回一个 GPU-owned word 后保留未改 sibling。 | 不重复删除；剩跨 XMem、未对齐、无 baseline 与极端 ownership 组合。 | 保留 pendingGpuClears 与实际数据边界。 |
| R67 | P2 | 固定参数已删，专项覆盖待补 | UMA CPU span 分类 | `e951979` 已移除 allowReserveHoles；上一轮真实自有 WB/WC 页与 reserve/commit/RO metadata 对照通过。 | 不重复改分类；剩 MEM_MAPPED/XMem 与长 span 组合。 | 保留 MEM_FREE、VirtualQuery 失败等现有拒绝边界。 |
| R71 | P1 | 固定参数已删，专项覆盖待补 | VRAM Kept Cache | `f50f62c` 已移除包装层固定参数；CPU 预算与正常 trim 选择已经验证。 | 只补原生压力边界，保留真实强制刷新和保留策略，不重复删固定参数。 | 未制造实际系统显存压线。 |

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
| C01 | Execute 后 Signal 失败已修复，故障注入待补 | `core/uma/uma_texture_ahead.cpp` SubmitCopyBatch、`compute/rdna2_detile_cs.cpp` SubmitBatch 与 `srv_backing/srv_backing_upload.cpp` 两入口已改为保留占用槽与已分配 fence 值（不清除保活引用、不发布未发出值），Shutdown 在排空前重发 Signal；尚无 Signal 失败注入点，满环、乱序完成与设备移除未做运行验证。禁止把 Signal 失败当作 Execute 未发生。 |

此处 C01 为本清理计划局部编号；运行时审计的 C01 Device Hung 是独立实机故障，不据上传 Signal 失败源码推导故障原因。C02 已补接生产最后所有者解绑入口并通过 `alias-twin-last-owner-unlink` 用例，条目删除。

## 4. 推荐执行顺序

| 批次 | 任务 | 验收要求 |
|---|---|---|
| A | R40 | 复查 MayGrowStreamedHeaps 调用和预算刷新 cadence，保留实际准入、trim 和物理记账；未证明副作用等价前不删。 |
| B | R44、R45 | 小批次直删候选；每项核对实际读者与结构布局，binding/UMA、placement、allocator、PCSH、barrier、SDK ABI 专项并保留输出。 |
| C | R02、R30、R39 | 上传生命周期正确性优先；先处理 C01，按队列类型保留真实录制策略，GPU completion、Fence 顺序、部分成功、满环、shutdown、错误路径与 GPU bytes。 |
| D | R29、R34、R36、R38、R54 | 资源预算、页代次、alias 生命周期和外部 pass/统计契约收口；真实物理账目、PFN/ABA、RO guard、keepAlive；不能用只读 CPU shadow 代替真实回读。R48 先核对正在开发的 probe。 |
| E | R37、R33、R41 | 热路径分类及配置/诊断收口；统一真实启动配置，保留两态/三态环境契约、PSO/descriptor/GPU ownership；R41 先确认诊断采样需求。 |
| F | R73 剩余统计 | 仅迁移测试入口，优先直接使用真实 PrepareForDispatch/PrepareSubmissionUpload、Detailed query；必须保留所有边界断言。 |
| G | R66、R67、R71、R72 | 本轮固定参数/无人读状态专项；分 descriptor、UMA、PSO、placement、indirect、ABI 小批次构建；C++ 模板固定分支以维护收益为主。 |
| H | R62、R64、R73、R74 | 必须先完成真实 GPU 资源、fence、映射和 telemetry 证据核对。压力重试迁移不得削弱 allocator oracle；Signal/owner 边界优先于统一 uploader；Sparse/HWRT 统计先确认取证需求。 |

## 5. 尚需核验的结构性问题（不计入任务数）

- Descriptor Stable Binding Plan / Active Table Sharing / Token Snapshot / Mutation Stamp / CBV Fast Check：不同失效域需要各自证明。测量 lookup、hash、hit/miss、lease size 和失效组合后，才选择进一步收口。
- Page Directory::UnregisterHeap 与 FastHeapCache：直接调用集中在测试，必须核对实际 heap release、地址复用与真实 unregister 回调。
- PSO IdleTrimHook / 辅助队列 wait registry：真实生产回调仍存在，测试 unregister 负责生命周期契约；不可按测试调用数量删除。
- 通用 fixture：统一同语义的 buffer/readback/queue fixture，保留真实 GPU、XMem、独立 SDK/ABI 和失败注入证据。`bcec869` 已迁移 indirect_payload 三个局部包装至共用 helper，不重复计数。尚未完成的旧审计 S04/S05/S06/S09、D01–D09 需按当前 case/行为重新核验，验收完成后直接删除旧待办。
- `ScarlettPlacementDecision::shouldReclaimL1` 与 `placement.deferGpuLanding` 当前主要由测试读取，不能直接当写后无读字段；先检查生产真正回收和延迟落地是否已用其他权威决策，并迁移相应 oracle。不与已收口的 staging 推荐值混作同项。
- 预算与诊断字段裁剪不改变正式 ABI、已有日志结构和必要观测。对于 telemetry 仍需增强的实机缺陷，应让统计产生实际消费或仅在诊断开启时采集；不因静态未读而盲删有价值的取证链。

## 6. 音频任务（代码已完成，待验证）

以下四项代码已完成（迁移 PCM 流、删除 ClipVoice 与恒定全局接口、删参数更新接口与参数锁、删 meter 热路径），构建与运行验证待补，验证通过后删除条目。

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

本轮运行记录：快速与严格门禁的全部套件通过，仅 `d3d12_xs_binding_uma_coherency_test` 全套件运行中 `h04b-native-readback-charge` 在前序 `r09-alias-prefilter-and-bounded-cap` 之后失败（staging declined），单独及小组合运行均通过；`17f62fc` 基线同顺序可复现，为既有进程内状态交互，非本轮引入，待单独定位（该套件其余 101 例通过，门禁在其后中断，故 `writable_alias_gpu` 全套件已单独运行并通过）。
