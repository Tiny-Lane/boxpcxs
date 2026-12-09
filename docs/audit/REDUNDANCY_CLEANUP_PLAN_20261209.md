# BoxPCXS D3D12 深度冗余清理计划（仅未完成项）

> 2026-12-09；审计基线本地 main `8245323`，包含仍在进行的并行工作区改动。仅保留未完成任务；完成后直接从本文删除，不另设已完成列表。优先处理 D3D12，音频待办延期。

## 1. 当前范围

活跃待办 **19 项 D3D12**，延期音频 4 项，合计 23 项；另有独立正确性问题，不计入冗余数量。各项 ID 稳定，不重新编号。

跨 BoxPCXS、ViceBox、BoxPCXS Runner、Xbox Voxel Demo、Demo Runner 检索 C/C++/INL 等源码与正式调用；排除 build、third_party、历史文档。读取定义、直接与间接消费者、状态读写、替代入口。当前结论为静态审计；动态分派、导出 ABI、外部消费者与错误路径仍须在执行前核对。禁止以测试专用为由直接删除正确性契约。优先消除热路径查询/原子/锁/分配和完整旧子系统，轻量测试探针迁移排后。行号随并行提交变化，按符号定位。

## 2. D3D12 未完成任务

| ID | 优先级 | 类别 | 模块 / 对象 | 具体证据与路径（相对于 BoxPCXS） | 清理方案 | 风险与必需验收 |
|---|---|---|---|---|---|---|
| R01 | P1 | 归并 | D3D12 / CPU Copy 完成结果 | `d3d12_xs/core/uma/uma_texture_ahead.h:74–80,137–145`；`uma_texture_ahead.cpp:1390–1397,1526–1536,2462–2478`。唯一生产回调扫描 `comp.jobResults` 只判断是否存在 `S_OK`；提交前已统计 succeeded，调用者另外取得 `outJobResults`。 | 让完成对象携带 `succeededJobs`，将逐 Job HRESULT 只交给提交调用者；删除 slot 内第二份 HRESULT 数组和复制、预留。保留部分成功、失败码及实际提交结果。 | 中；真实 GPU copy/partial success、dependency reject、completion telemetry、Fence 完成后释放。 |
| R02 | P1 | 归并 | D3D12 / 两套上传器完成队列 | `uma_texture_ahead.h:131–164`、`uma_texture_ahead.cpp:1216,1408,1460,1512–1566`；`compute/rdna2_detile_cs.h` 的 `CompletedCallbacks`、`rdna2_detile_cs.cpp:1634–1700`（后者已在上一轮工作区清理）。Copy ring 固定 16，仍使用动态 vector，CompletedItem 和 BatchCompletion 又各存一个 fenceValue；Detile 已用固定数组。 | 抽取共用的固定容量完成项容器、按 fence 排序和锁外分发；每个槽位最多一个回调，仅保留一份 fenceValue。两套队列的录制锁、staging policy、device removal、shutdown 差异不强行合并。 | 中；满环、跨槽乱序、无 callback、重复 poll、并行录制、关闭和重入；保留原 PollCompleted 返回语义。 |
| R12 | P1 | 迁移 | D3D12 / Page Directory 单页 map/区间 refresh 包装 | `memory/scarlett_arena_residency.cpp:3369–3380,3406–3435`；MapPage 和 RefreshArenaPages 只有测试调用，分别套锁并转发 MapPageWithLock/RefreshArenaPagesBatch；生产 MapAndRefreshWindow 等直接使用内部实现（2240–2263 等）。 | 将能端到端迁移的测试改为 PrepareForDispatch/PrepareSubmissionUpload；仍需要精确单页操作的测试通过既有 PageDirectoryTestAccess 私有入口，去掉公用旧 API。 | 中；禁止改变 allowArenaFallback=false、空洞、跨页/PFN、RO budget、并发 map 与 builder span。 |
| R13 | P1 | 迁移 | D3D12 / Page Directory 手动回收包装 | `memory/scarlett_arena_residency.cpp:3382–3404`；UnmapArenaPage、TrimEmptyArenas 只有测试调用，内部真正回收 ReclaimArenaPageLocked/TrimEmptyArenasLocked 在生产 713、719、784 等处使用。 | 单页精准断言迁到 test access，自动回收测试改走真实 frame/pressure 路径；只收口包装，不删除内部回收。 | 中；在途 lease 阻止回收、warm spare、空 arena trim、GPU 完成后重用。 |
| R14 | P2 | 迁移 | D3D12 / LookupPageEntry 公开测试探针 | `memory/scarlett_translated_page_directory.cpp:1846–1859`、对应头文件 435；测试大量直接读 directoryShadow，生产无调用。 | 将只读探针移入 PageDirectoryTestAccess 语义，保留锁和同一 shadow 数据源，GPU oracle 继续独立验证。 | 低；迁移所有页映射断言，不能以模拟 shadow 替代实际 GPU 读回。 |
| R15 | P2 | 迁移 | D3D12 / CPU Mirror 容量探针 | `descriptors/descriptor_mirror_stores.cpp:1047`、`scarlett_descriptor_bridge.h:2497`；实际调用仅 `tests/descriptors/mirror_and_bindless_views.cpp:109,116`。 | 迁至已有 DescriptorBridgeTestAccess，复用真实 store capacity；容量边界测试保留。 | 低；CPU mirror capacity、eviction 与 ABA。 |
| R16 | P2 | 迁移 | D3D12 / DirectVisibleSlot 公开测试探针 | `descriptors/descriptor_mirror_stores.cpp:3642`、`scarlett_descriptor_bridge.h:2782`；只有 GPU/CPU 测试检查 slot 快照，没有生产消费者。 | 收口到 DescriptorBridgeTestAccess 或内部私有实现；只移除生产公开面，不删除检查真实 slot 的测试能力。 | 低中；typed-null shape、lazy UAV/SRV、counter、token generation 及真实 GPU 读回。 |
| R18 | P1 | 迁移 | D3D12 / Residency 测试专用运行时 override | `scarlett_vram_budget.h:300,687`、`core/uma/scarlett_vram_budget.cpp:522` 附近；SetResidencyPriorityOverride 只有 `tests/memory/p07_registry_stress_oracle.h` 中三个调用。每次 IsResidencyPriorityActive 都先读该 atomic，再走缓存环境策略。 | 使用独立测试子进程，在首次读取前分别设置真实 PC_COMPAT_D3D12_RESIDENCY_PRIORITY=0/1，验证真实启停/downlevel，迁移后删除 override 与热路径分支。 | 中；必须保留 env kill-switch 两态、真实 GPU SetResidencyPriority 与 S_FALSE/failure counters。 |
| R29 | P1 | 迁移 | Physical Budget：测试独占的 Streamed Piece 记账模式 | `d3d12_xs/memory/scarlett_physical_budget.h` 的 `RecordStreamedPieceAlloc/Free`、`hasExplicitStreamedPieceTracking_`、`streamedHeapTaken_`；唯一调用在 `test_indirect_payload.cpp` H04 mixed placed pieces。现役纹理由 `RecordSrvTextureAlloc/Free` + `TagStreamedSubHeap` 记账，生产 Snapshot 永不进入 explicitTaken 模式（零 heap 情况也可直接算零）。 | 先核对真实 placed/committed/kept 物理身份，迁移混合分配测试到实际 lease/纹理记账入口；确保精确区分 heap 已占、heap 空闲及独立 committed 后，收口为一个权威算法，删除测试独占模式。不能通过简化 min 公式掩盖真实双计或少计。 | 中高；真实 heap + committed 混合、释放后保留空闲、内容共享、eviction、预算总额和 ABI 统计。 |
| R30 | P1 | 迁移 | ResourcePoolLeaseToken：第二套显式 Fence 生命周期 | `memory/scarlett_resource_pool_core.h:124–167`，`AttachFence` 只有 `test_allocator_fences.cpp:967,1045` 两处写入口，生产 `IsIdle` 检查 RefCount 后仍对未设置的 fence 加锁；recorder/buffer recycler 获取时各自 ClearFence。现役提交使用 keepAlive lease 的 COM 引用退休。 | 证明所有 production consumer 均通过真实 fence-backed keepAlive（包括失败/teardown），将两项显式 Fence 测试改成队列真实延迟 fence 保活与回收，再删除 AttachFence/ClearFence/IsFenceCompleted、独占 mutex/ComPtr/值。证据不足时保留安全机制，不降低退休正确性。 | 高；多队列在途、不提前复用、设备移除、失败 signal、shutdown、共享资源 lease。 |
| R31 | P1 | 迁移 | Translated 环境配置：测试专用运行时 override | `translated/translated_runtime_helpers.h:30–70` 的 `TranslatedEnvCacheBypassOverrideStorage` 和 `ScopedTranslatedDynamicEnvConfig`；调用集中在 `test_pso_pipeline.cpp` 四处及 `test_pcsh_contract.cpp`。正常 runtime 读取 startup `PC_COMPAT_D3D12_DYNAMIC_CONFIG`，但每次查询先读原子 override。 | 测试按真实 startup 环境分组；对需要中途切换配置的测试独立进程或在创建时注入明确配置。保留 startup dynamic-config 开关及真正缓存/不缓存的行为，迁移后删除仅测试修改的原子 override。避免影响已有编译 worker 并发行为。 | 中；PSO shards、budget、Compute urgent scheduling、PCSH config、动态配置启停和并发读取。 |
| R32 | P1 | 迁移 | GPU Pass Profiler：测试开关热路径 | `core/gpu_pass_profiler.h:68–90` 的 `SetEnabledOverride`/`EnabledOverrideStorage` 仅由 `test_allocator_fences.cpp:39–43` 调用。现役 `IsEnabled` 在 startup 环境判断前读取恒定 override。 | 迁移开关两态测试至真实启动环境 `PC_COMPAT_D3D12_GPU_PASS_PROFILE`，移除生产原子覆盖值；保留 GPU 计时和实际 profiler 启用。 | 低中；profile 默认关闭、显式启用、timestamp/retirement、重复采样。 |
| R33 | P1 | 迁移 | In-place Heap：测试专用 ModeOverrideSlot | `scarlett_gpu_shared_memory.h:935–946` 的 `SetScarlettInPlaceHeapModeOverride`、`ClearScarlettInPlaceHeapModeOverride` 仅由 `test_page_directory_refresh.cpp` 调用，`Get...Mode` 先读 override 再读 `ReadModeFromEnvironment()`。 | 按真实环境变量将 Disabled/Auto/ForceOn 三种能力测试分组，保留硬件支持、alias 与 fallback 路径；去掉仅为测试服务的动态 override，必要时使用显式、局部配置而非全局 mutable 开关。 | 中；真实 GPU in-place heap、Address1/Address/FileMapping、WC、UAV readback、关闭与强制模式。 |
| R34 | P1 | 迁移 | UMA PageEpochRadix：旧单页与可分离 epoch 写接口 | `memory/scarlett_page_epochs.h:92,150,207` 的 `AdvanceEpoch`、`StampPage`、`StampRange` 只由 `test_uma_write_watch_cpu.cpp` 调用；生产 WriteWatch 使用 `ScopedStamp` + `StampPagesBatch`，范围失效使用 `StampRangeExistingLeavesOnly`/NoAlloc 等实际入口。旧 AdvanceEpoch 还能绕开 inFlightStamps 的线性化约束。 | 让测试使用 ScopedStamp 和现役批量写入，迁移跨 leaf、overflow/OOM/global fallback、large-range 边界到实际对应路径，删除重复旧接口及其独占实现；不要把需分配 leaf 和禁止分配 leaf 的语义混为一谈。 | 中高；并发 quiescent watermark、跨 leaf 4 KiB/64 KiB、overflow、OOM fail-closed、范围失效不触发全局风暴。 |
| R35 | P2 | 迁移 | WriteWatch Journal：丢失错误类别的 bool 包装 | `memory/scarlett_write_watch_journal.cpp:504–509` 的 `QueryDirtySubPages` 仅把 `QueryDirtySubPagesDetailed(..., nullptr) == QueryStatus::Ok` 转为 bool；生产 arena/UMA 全部走 Detailed。测试 24 处左右仍调用旧接口。 | 将测试统一到 Detailed 并明确比较 QueryStatus::Ok，保留 NoAccess/失败分类；删除 bool 包装，不复制查询/采样实现。 | 低；native/XMem writewatch、跨 stripe/alias、并发消费者、guard fault、PartialCopy。 |
| R36 | P1 | 迁移 | CPU completion 地址保护：测试专用完整扫描路径 | `core/d3d12_xs_internal.h:655–720` 的 `VerifyAndReconcileCpuPageProtection` 仅在 `tests/submission/c01_c06_p03_queue_oracles.h:415` 被直接调用；生产 `FastQueryWritableCompletionQword` 与 `queue_exec_present.cpp` 已包含外部 VirtualProtect 与 RO guard reconciliation，实际 telemetry 也由现役路径写入。 | 先将测试改为实际 completion write/queue 提交流程而非手工调用 full-scan；对比多个 64 KiB 范围、跨 VAD、PAGE_NOACCESS/READONLY、writable allocation、外部保护改变的行为后，移除重复扫描 helper。若生产缺失范围检查，先修复再删除。 | 高；外部保护变化、跨页写、guard stale、XMem remap、原地址缓存及错误码。 |
| R37 | P1 | 归并 | Graphics UAV 访问分类重复遍历 | `translated/graphics_resource_access.h:24–96` 的各 bool wrapper 每次都重新 ClassifyGraphicsUavAccess；`core/d3d12_xs_cmdlist_translated_gfx.cpp:3507–3666` 同一 plan 反复调用 buffer/texture/unknown helper。`HasOpaqueGraphicsUavAccess`、`HasUnknownGraphicsUavWrites`、`HasOpaqueGraphicsTextureUavAccess` 当前主要是测试调用。 | 在不可变 plan 的同一消费段一次分类，传递 GraphicsUavAccess；unknown 仍按各自 incompleteTableAccess 计算。测试直接核对分类结果/生产派生策略，删除无必要的包装。记录一次 Draw/Indirect 的分类次数再判断实际收益；不要缓存随绑定变化的 incomplete 状态。 | 中；VS/MS/PS、opaque buffer/texture、root UAV、动态/不完整表、indirect batch invalidation 与 GPU ownership。 |
| R38 | P1 | 核验后删除 | Alias Pool：孤立的手动 NotifyPoolReset 入口 | `memory/scarlett_alias_pool_heap.h:286–311` 的 `NotifyPoolReset` 跨五项目无调用；生产候选注册遇新 reservation 与 PFN remap 分别有独立 placementGen/DropObsoleteLayoutsLocked 路径。该手动入口会重新设置同范围 candidate generation。 | 核对同 VA reservation 重建、ABA remap 和真实 unmap 事件是否覆盖该职责；若实际已由两个入口完整承担，删除手动包装，并提取共用 generation/obsolete-layout 更新。缺少实际 reset 事件时先补正确性，不因零调用删除必要语义。 | 高；同地址新 reservation、PFN remap、旧 heap COM pin、Tier1/2、拒绝重复布局。 |
| R39 | P1 | 归并 | Page Directory：两套 staging chunk 切分/提交循环 | `memory/scarlett_arena_transfer.cpp` 的 `RecordUploadSnapshotToCommandList` 先定义 `flushStageChunk`，随后 directoryRuns（约270–315）与 arenaSpans（约342–395）各实现相同的 8 MiB 容量切片、payload offset 连续性、flush 与 ChunkCopyOp vector。差异仅 destination resource 选择及外围 barrier。 | 抽取共享的连续 payload chunk recorder/小型状态对象，复用容量、flush、偏移和资源 lease；directory 与 arena 的 barrier、resource lookup、delta 内容及顺序保持独立。不额外构造中间完整 span 列表，保持现有 CPU snapshot prefix decommit。 | 中；8 MiB 边界、多 arena、非连续 spans、directory+arena 混合、失败分配、真实 GPU readback 与 lease。 |

## 3. 独立正确性问题（不计入冗余任务）

| ID | 问题 | 证据与执行约束 |
|---|---|---|
| C01 | Execute 后 Signal 失败的资源生命周期 | `core/uma/uma_texture_ahead.cpp` SubmitCopyBatch 与 `compute/rdna2_detile_cs.cpp` SubmitBatch：ExecuteCommandLists 后 Signal 失败分支清除保活资源。先检查并行修复是否已覆盖并有失败注入证据，再统一完成队列 R01/R02；禁止把 Signal 失败当作 Execute 未发生。 |
| C02 | HDR Twin 来源解绑与缓存退休 | `CrossFormatAliasTwinRegistry::OnSourceDestroyed` 直接调用仍集中在测试，释放 cached ownership 的真实生产入口须沿 GetOrCreateTwin/sourceToTwins_/TwinLifetimeTag/OnTwinDestroyed 核对。验证 alias source teardown 与 in-flight pin；abandoned-list journal 清理和 source ownership 退休分别验收。不可作为普通死函数删除。 |

## 4. 推荐执行顺序

| 批次 | 任务 | 验收要求 |
|---|---|---|
| A | R01/R02、R30、R39 | 上传生命周期正确性优先；按队列类型保留真实录制策略，GPU completion、Fence 顺序、部分成功、满环、shutdown、错误路径与 GPU bytes。 |
| B | R29、R34、R36、R38 | 生产资源预算、页代次与 alias 生命周期收口；真实物理账目、PFN/ABA、RO guard、keepAlive，不能用只读 CPU shadow 代替真实回读。 |
| C | R37、R31–R33、R18 | 以实际热路径调用次数与一致的启动配置为依据；保留两态/三态环境契约和 PSO/descriptor/GPU ownership 验收。 |
| D | R12–R16、R35 | 仅迁移测试入口，优先直接使用真实 PrepareForDispatch/PrepareSubmissionUpload、Detailed query；必须保留所有边界断言。 |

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
