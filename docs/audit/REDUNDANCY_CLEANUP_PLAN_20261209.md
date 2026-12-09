# BoxPCXS D3D12 深度冗余清理计划（仅未完成项）

> 2026-12-09；审计基线本地 main `8245323`，包含仍在进行的并行工作区改动。仅保留未完成任务；完成后直接从本文删除，不另设已完成列表。优先处理 D3D12，音频待办延期。

## 1. 当前范围

活跃待办 **11 项 D3D12**，延期音频 4 项，合计 15 项；另有独立正确性问题，不计入冗余数量。各项 ID 保持稳定。仅保留仍缺代码收口或专项验证的项目。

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
| R38 | P1 | 核验后删除 | Alias Pool：孤立的手动 NotifyPoolReset 入口 | `memory/scarlett_alias_pool_heap.h:286–311` 的 `NotifyPoolReset` 跨五项目无调用；生产候选注册遇新 reservation 与 PFN remap 分别有独立 placementGen/DropObsoleteLayoutsLocked 路径。该手动入口会重新设置同范围 candidate generation。 | 核对同 VA reservation 重建、ABA remap 和真实 unmap 事件是否覆盖该职责；若实际已由两个入口完整承担，删除手动包装，并提取共用 generation/obsolete-layout 更新。缺少实际 reset 事件时先补正确性，不因零调用删除必要语义。 | 高；同地址新 reservation、PFN remap、旧 heap COM pin、Tier1/2、拒绝重复布局。 |
| R39 | P1 | 归并 | Page Directory：两套 staging chunk 切分/提交循环 | `memory/scarlett_arena_transfer.cpp` 的 `RecordUploadSnapshotToCommandList` 先定义 `flushStageChunk`，随后 directoryRuns（约270–315）与 arenaSpans（约342–395）各实现相同的 8 MiB 容量切片、payload offset 连续性、flush 与 ChunkCopyOp vector。差异仅 destination resource 选择及外围 barrier。 | 抽取共享的连续 payload chunk recorder/小型状态对象，复用容量、flush、偏移和资源 lease；directory 与 arena 的 barrier、resource lookup、delta 内容及顺序保持独立。不额外构造中间完整 span 列表，保持现有 CPU snapshot prefix decommit。 | 中；8 MiB 边界、多 arena、非连续 spans、directory+arena 混合、失败分配、真实 GPU readback 与 lease。 |
| R64 | P1 | 源码已收口，专项回归待补 | Mip overlap Copy | 仅保留唯一生产使用的 resolver 异步入口；只有 S_OK 认定已提交，S_FALSE 改走原完整上传。正常流送升级和 NeutralGray GPU 测试通过。 | 精确验证实际 overlap 命中，以及未提交 S_FALSE 时旧 backing/粗细 mip 回读；Execute 后 Signal 失败独立处理。 | 原生 shrink、array/volume 和故障注入尚未完成。 |

## 3. 独立正确性问题（不计入冗余任务）

| ID | 问题 | 证据与执行约束 |
|---|---|---|
| C01 | Execute 后 Signal 失败的资源生命周期 | `core/uma/uma_texture_ahead.cpp` SubmitCopyBatch 与 `compute/rdna2_detile_cs.cpp` SubmitBatch：ExecuteCommandLists 后 Signal 失败分支清除保活资源。先检查并行修复是否已覆盖并有失败注入证据，再统一完成队列 R01/R02；禁止把 Signal 失败当作 Execute 未发生。 |
| C02 | HDR Twin 来源解绑与缓存退休 | `CrossFormatAliasTwinRegistry::OnSourceDestroyed` 直接调用仍集中在测试，释放 cached ownership 的真实生产入口须沿 GetOrCreateTwin/sourceToTwins_/TwinLifetimeTag/OnTwinDestroyed 核对。验证 alias source teardown 与 in-flight pin；abandoned-list journal 清理和 source ownership 退休分别验收。不可作为普通死函数删除。 |

## 4. 推荐执行顺序

| 批次 | 任务 | 验收要求 |
|---|---|---|
| A | R02、R30、R39 | 上传生命周期正确性优先；按队列类型保留真实录制策略，GPU completion、Fence 顺序、部分成功、满环、shutdown、错误路径与 GPU bytes。 |
| B | R29、R34、R36、R38 | 生产资源预算、页代次与 alias 生命周期收口；真实物理账目、PFN/ABA、RO guard、keepAlive，不能用只读 CPU shadow 代替真实回读。 |
| C | R37、R33、R18 | 以实际热路径调用次数与一致的启动配置为依据；保留两态/三态环境契约和 PSO/descriptor/GPU ownership 验收。 |
| D | R48、R52、R73 小项、R77 | 仅迁移测试入口，优先直接使用真实 PrepareForDispatch/PrepareSubmissionUpload、Detailed query；必须保留所有边界断言。 |

## 5. 尚需核验的结构性问题（不计入任务数）

- Descriptor Stable Binding Plan / Active Table Sharing / Token Snapshot / Mutation Stamp / CBV Fast Check：不同失效域需要各自证明。测量 lookup、hash、hit/miss、lease size 和失效组合后，才选择进一步收口。
- Page Directory::UnregisterHeap 与 FastHeapCache：直接调用集中在测试，必须核对实际 heap release、地址复用与真实 unregister 回调。
- PSO IdleTrimHook / 辅助队列 wait registry：真实生产回调仍存在，测试 unregister 负责生命周期契约；不可按测试调用数量删除。
- 通用 fixture：统一同语义的 buffer/readback/queue fixture，保留真实 GPU、XMem、独立 SDK/ABI 和失败注入证据。尚未完成的旧审计 S04/S05/S06/S09、D01–D09 需按当前 case/行为重新核验，验收完成后直接删除旧待办。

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
