# BoxPCXS D3D12 深度冗余清理计划（仅未完成项）

> 2026-12-09；复核基线本地 main `17f62fc`，其上为前后两轮并行清理提交。上轮基线 `da235b4` → `475f143` → `17f62fc`。仅保留未完成任务；完成后直接从本文删除，不另设已完成列表。本轮第二批（R02/R30/R34/R36/R38/R40/R64/R66/R67/R71 代码与测试补充、C01 故障注入、音频 R19–R22）已写入工作区但未经构建验证：同工作树存在并发外部修改导致构建中断，验证通过前保留对应条目并标注待验证，验证完成后由主代理删除。

## 1. 当前范围

活跃待办 **10 项 D3D12**（代码已补齐，构建验证待补），音频 4 项（代码已完成，验证待补），合计 14 项；另有独立正确性问题 C01（代码已修复，故障注入代码已补，运行验证待补），不计入冗余数量。各项 ID 保持稳定。仅保留仍缺代码收口或专项验证的项目。

跨 BoxPCXS、ViceBox、BoxPCXS Runner、Xbox Voxel Demo、Demo Runner 检索 C/C++/INL 等源码与正式调用；排除 build、third_party、历史文档。读取定义、直接与间接消费者、状态读写、替代入口。首批条目结论已由构建与测试验证；第二批条目代码已提交，运行验证待补。动态分派、导出 ABI、外部消费者与错误路径仍须在各条关闭前核对。禁止以测试专用为由直接删除正确性契约。优先消除热路径查询/原子/锁/分配和完整旧子系统，轻量测试探针迁移排后。行号随并行提交变化，按符号定位。

## 2. D3D12 未完成任务

下表为第二批提交后的待验证清单：证据列保留清理前审计定位，代码状态以类别列为准；运行验证通过后逐条删除。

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

### 仍有效的清理约束

- `globalWriteEpoch_` 仍作为真实写入序列，绝不和 `aliasWriteEpoch_` 一并删。
- 静态扫描排除游戏资源、third_party、构建产物；含 `.inl/.inc`，避免把被内联实现调用的接口误判为零引用。显式 padding（如 DedupShard::pad0_ 的 64-byte cache-line 约束）、导出 vtable/ABI、真实回调注册和 PCSH 字节布局不列为死字段。
- 模板/inline 固定参数的编译期开销可能已经消失，此类收口以减少错误模式与 API 面积为主要收益；删除前须核对聚合布局、序列化与 telemetry schema。

## 3. 独立正确性问题（不计入冗余任务）

| ID | 问题 | 证据与执行约束 |
|---|---|---|
| C01 | Execute 后 Signal 失败已修复，故障注入待补 | `core/uma/uma_texture_ahead.cpp` SubmitCopyBatch、`compute/rdna2_detile_cs.cpp` SubmitBatch 与 `srv_backing/srv_backing_upload.cpp` 两入口已改为保留占用槽与已分配 fence 值（不清除保活引用、不发布未发出值），Shutdown 在排空前重发 Signal；尚无 Signal 失败注入点，满环、乱序完成与设备移除未做运行验证。禁止把 Signal 失败当作 Execute 未发生。 |

此处 C01 为本清理计划局部编号；运行时审计的 C01 Device Hung 是独立实机故障，不据上传 Signal 失败源码推导故障原因。C02 已补接生产最后所有者解绑入口并通过 `alias-twin-last-owner-unlink` 用例，条目删除。

## 4. 剩余执行顺序

1. 完成第二批构建验证：快速门禁、音频构建与第 7 节定向用例；验证通过后逐条删除对应条目（含 C01 与音频四项）。
2. R38 真实 XMem reservation 销毁重建变体（当前仅模拟页表覆盖）。
3. R67 XMemCompat 分类分支与 `VirtualQuery` 失败形状（当前以普通分配与文件映射覆盖段数边界）。
4. 次要缺口：R64 恒等拷贝与 array+shrink 组合、R40 `overTargetMs` 时长累积、R71 非零环境覆写分组、R66 标题基址非页对齐与基线淘汰路径。

## 5. 尚需核验的结构性问题（不计入任务数）

- Descriptor Stable Binding Plan / Active Table Sharing / Token Snapshot / Mutation Stamp / CBV Fast Check：不同失效域需要各自证明。测量 lookup、hash、hit/miss、lease size 和失效组合后，才选择进一步收口。
- Page Directory::UnregisterHeap 与 FastHeapCache：直接调用集中在测试，必须核对实际 heap release、地址复用与真实 unregister 回调。
- PSO IdleTrimHook / 辅助队列 wait registry：真实生产回调仍存在，测试 unregister 负责生命周期契约；不可按测试调用数量删除。
- 通用 fixture：统一同语义的 buffer/readback/queue fixture，保留真实 GPU、XMem、独立 SDK/ABI 和失败注入证据。尚未完成的旧审计 S04/S05/S06/S09、D01–D09 需按当前 case/行为重新核验，验收完成后直接删除旧待办。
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

首轮运行记录：快速与严格门禁全部套件通过，仅 `h04b-native-readback-charge` 在前序 `r09-alias-prefilter-and-bounded-cap` 之后失败（staging declined），单独运行通过；`17f62fc` 基线同顺序可复现，为既有进程内状态交互。后续定位确认 r09 未释放进程级 SmallReadbackStagingPool，已在 r09 清理路径补释放调用；复跑快速门禁 296/296、Binding/UMA 全套 102/102，详见运行时审计「第二批复查发现与未闭环项」H04b 行。
