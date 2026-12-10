# BoxPCXS D3D12 架构优化报告

> **基线：** `main@efae865`（2026-12-10，含十路审计修复批次；Hash 收敛、显式零三态与快速缓存计数已实施，记录见 Git 提交）。维护现役架构的性能瓶颈、仍有价值的冗余收敛及可验证设计；[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) 单独维护正确性。已完成或否决的实施记录留在 Git 历史，不维护第二份任务清单。

## 1. 先保护什么

- 保持描述符内容代次、PFN/映射代次、录制租约与提交后的 fence 可见性；C10 延迟登记容量矩阵及 R137 图形真实动态索引仍待专项验收。
- 维持现有 Queue/Descriptor/UMA 分工；优先让每层消费上游已验证的计划和身份，避免跨层增加另一个全局缓存、重复统计或 ABI。真实生产者依赖、独立 GPU 数据 oracle 与失败路径必须保留。
- 同版本真实 GPU/XMem/SDK Strict、实际 Present、同场景像素和 readback 为准入条件；不同版本、无 Present 或未知源码身份的历史数字只作定位参考。

## 2. 对照和实施顺序

1. **同条件留基线。** 留源码提交与 dirty diff、DLL/XMem 哈希、适配器/驱动、Shader Pack、预热冷热、分辨率、FSR、帧数、真实 Present 数、工作量和日志位置；先作同版本 A/A 检查抖动，再逐方向 A/B。冷、热分开，不把测试门禁、运行时 Demo 和游戏场景的时长混算。
2. **先验正确性，再决定是否实施。** 保护描述符租约及查询堆保活契约，补 C10 容量与其余仍开放的专项验证；使用相同 Draw/Dispatch、像素、GPU readback、错误码和 fence oracle。registry/ABI/ownership 改造不捆绑提交。
3. **看分位与尾部。** 记录 CPU/GPU frame time、P50/P95/P99、最慢帧、驻留峰值、创建数、等待空隙；报告绝对时间、样本数、版本和波动。不把 native PC、跨 DLL、未知源码身份或无 Present 的时间与真正同版本配对合成提升百分比。
4. **准入。** 定向 oracle 和真实 GPU/XMem/SDK Strict 同版本通过，最终场景像素或 byte oracle 不退化，并保留未触达的失败/平台边界。独立业务场景仍需专用回执；如覆盖范围不足，只记录静态收益或待测，而非宣称关闭。

## 3. 资源架构的剩余优化

### 3.1 性能依据与实施范围

现有证据来自 `verify_20261210_widepack2` 同版本预热后的约 210 秒游戏路线（部分统计窗口约 207 秒），及 `uma-tex-tiled`、`descriptor-churn` 两种演示阶段分析。原始量测说明可从 Git 提交 `8429c99` 查询。累计阶段耗时不能直接视为单帧墙钟或 FPS 提升。

当前首先解决 A02/R128：摘要计划命中 18,366、未命中 598,502（2.98%），无关资源变更导致大量复查。总未命中还包含冷启动、容量/碰撞、不同摘要身份与覆盖范围等情形；现有归因只支持对已识别的失效及复查子集定级，不能把全部 598,502 次未命中视为可消除的全局代次失效。A06 的维护累计墙钟 19.4 s、超目标 109,712 ms，重点为释放节奏与物理预算归属。UMA TLS 计划共享、R140 缓存紧凑化、R136 生命周期收敛按各自成本量测推进。

**不再扩大低收益设计的准入条件：** 当前描述符决策（演示表探查约 1.5 ms、游戏快路径 0.00 ms）、Present 上传/异步排空等待（0.00 ms）、纹理复查（持锁约 91 ms / 207 s、全匹配）、PSO LRU（预热后 3,640 命中、0 未命中）、普通 Present（HDR overlay 创建 0 次、平面描述每次两次）均不足以支持额外重构。A01/A03/A04/A05/A07/A09 仅在对应工作负载出现显著成本时重新审查；A08 仅在门禁队头空槽可量化时评估，保持主机半核与 GPU/XMem 背压约束。根表及提交镜像扫描在现有 60 帧演示中均为 0 次，提交镜像扫描总耗时 0.14 ms，亦按实测门控。这里记录的是工程准入边界而非已完成事项。

### 3.2 A02/R128：资源粒度代次与统一身份（第一、二阶段已实施）

实施状态（2026-12-10）：`SummaryPlanCache` 已改为跨代次局部证明准入（捕获完整性 + 排除未登记负依赖 + 逐条目当前登记事实 + 窗口代次复核），`SummaryDedup` 已增加锚定跨代次返回（写入代次等于捕获代次方可复用，分发省略），`SimpleTableCache` 已增加构建完整性标记与逐跨度复核证明；三项计划证明、两项去重证明与三项表证明计数进入遥测，P02 子测试 7、8、9 覆盖命中、本地变更、未登记负依赖、锚点缺失与外部写入。净收益待同版本同场景复测：基线工作树（`3ef96f8`）与现行套件墙钟不可直接归因（现行套件含新增子测试工作量）；演示 `uma-tiled`、`descriptor-churn` 与游戏加载阶段三项证明均为零激活（演示帧间无无关登记变更）。同版本 A/B 加载阶段对照（各 180 秒，现行对基线 `3ef96f8`）：现行 presents=2128、dt 中位 47.52 ms、`planAttr` 无关失效与基线同为零、重扫字节均为零、帧时间差异在运行波动内，即加载阶段证明既无收益也无可测开销；收益判定须以游戏完整游玩场景（流式加载段）的 `planAttr` 无关失效、`attrRegRepeeksTotal`、`attrUnrelatedRescanBytes` 与证明开销对照决定保留或删除证明路径。R128 后续优先实现登记级局部失效事件，减少跨代次反复遍历，不得继续堆叠证明路径。下列合同继续约束其余消费者，独立评估前不得一并替换。

**现役源码证据：**

- `d3d12_xs/core/uma/uma_buffer_refresh_tables.cpp:489–640`：摘要捕获代次、列表 summary 去重及跨列表 plan cache 均依赖当前全局 `BufferMutationEpoch()`；即使访问资源不变，代次不匹配也会进入重新 pin、查找、验证或构建路径。不同区段还要进行镜像代次和全局代次复核。
- `core/binding/binding_root_tables.cpp:596–784`、`core/d3d12_xs_cmdlist_translated_gfx.cpp:536–649`、`core/cmdlist/cmdlist_side_state.cpp:5700–5762,6195–6244,7080,7703,9111–9130` 亦消费 Buffer 全局代次，用途涵盖 VA 决策、图形绑定及物理 alias 快照；这些消费者的有效性条件各异，不能一律替换。
- `descriptors/descriptor_tables.cpp:1863,1878,3206–3214`：摘要捕获依赖全局代次的一致性检查，捕获时变化会清空可信代次。
- 游戏 `planAttr`：去重失效外部写入 194、本地 0、无关 12,567；计划失效本地 0、无关 15,592；列表绑定无关失效 209,855；登记表复查无关 349,702/364,285（96.0%）；重扫字节全部归因于无关失效。此为当前已量化的主要架构浪费；其他消费者的独立收益仍须分项测量。

**实施合同：**

1. 先定义统一、可验证的资源身份事实：设备/registry 实例、唯一 registration token、逻辑窗口与 native origin、访问类型、局部绑定/所有权代次以及必要的 XMem section/PFN 映射证明。捕获时固化实际依赖，保留 unregistered、unresolved、pending、lazy 等未知依赖类别。
2. 将**稳定绑定事实**和**动态内容/执行事实**分开认证。registry 绑定代次保护登记、注销、重绑定、逻辑窗口/native origin、alias family 和映射身份；内容写入/dirty、GPU ownership、实际 producer fence 与录制/登记代次继续由各自现役机制保护。只有改变绑定事实的事件才推进对应 binding proof，不能把每次普通 CPU/GPU 数据写入都升级为结构计划失效，也不能因结构计划命中省去实际 dirty/ownership 检查。`scarlett_resource_registry.h::RegistryId/BufferMutationEpoch` 的实例身份及奇偶 writer 协议继续保留，不用裸地址、指针相等或内容 hash 代替身份证明。
3. 明确正、负依赖与区间。`uma_buffer_refresh_tables.cpp::DoesSummaryCaptureMatchSpans`、`TryRefreshTableUmaBuffersFromSummaryImpl` 会跳过 `UnregisteredAtCapture`、非 ReadSrv、GPU-owned alias pool 等不同类别；尤其未登记时得到的空计划需要覆盖“后来被登记/物化”的负依赖。仅证实已有 span 未变不足以证明空结果或整个表计划仍完整。对 projected/alias family 需同时认证实际 native backing、绑定 token、逻辑范围、投影偏移及物理映射；对 unresolved/pending/lazy 或没有可认证负依赖的情况继续使用全局复核。避免为每个 token 新增一份永久所有权或每次命中遍历整个 registry。
4. 全局代次仍作为拓扑变化、并发 writer、未知依赖及捕获失败的保守复核和回退入口。依赖集合完整且局部证明仍有效才跨无关全局变化复用；保持 mirror/lease/reset/forget、捕获前后复验和 backing pin，发布新计划前复核同一依赖窗口。`SummaryPlanCache` 的跨列表计划命中只复用结构 span；`SummaryDedup` 的列表登记跳过还需要实际 recording generation、list generation/外部写入、deferred registry 仍有效的独立证明，不能以局部 binding 代次代替。非零 relativeSlotStart 当前不使用这两类 slot-0 缓存，维持范围键隔离。
5. UMA 摘要/plan 准入与锚定去重已替换；Root VA、CmdList 及 alias planner 的可共享部分仍独立评估，不打包成一次 registry/ABI 重构。优先利用现有 registry 的局部身份、绑定 token、稳定读视图和失效设施；先实现小范围可回退的方案，不同时引入另一套全局资源表。
6. 验收无关 Buffer 注册及写入、实际相关内容写入但绑定不变、交叉区间、同 VA 重映射、旧 token、未登记到已登记（含空计划）、lazy 首次物化、alias family 改变、正在进行的 XMem 批量 remap、多 queue GPU ownership、捕获与提交间修改、资源销毁后 replay、登记失败后的同步回退。以现有 P02/R09、R137 图形索引和 mixed ownership oracle 为起点，补同工作量真实 GPU byte/像素对照。量测 plan hit/miss（区分冷/冲突/已归因失效）、实际消除的 registry 查询、复查/重扫字节、新 proof 的检查和写入更新成本、CPU P95/P99 与分项内存峰值；以净成本及正确性决定是否扩展。

### 3.3 UMA TLS 缓存分层与计划共享（新续审，独立于 R128 的表示层机会）

源码 `d3d12_xs/core/uma/uma_buffer_refresh_internal.h:767–972` 每个已分配的 `ThreadLocalScratch` 含以下固定槽位：

| 缓存 | 计算 | 槽位 |
| --- | --- | ---: |
| SimpleTableCache | 512 sets × 4 ways | 2,048 |
| TokenInspectCache | 512 × 2 | 1,024 |
| CmdListBindingCache | 4 lists × 256 | 1,024 |
| SummaryPlanCache | 256 × 2 | 512 |
| SummaryDedup | 4 lists × 64 | 256 |
| RootVaLookupCache | 64 | 64 |
| 合计 | 六类固定槽位，不包含 scratch arrays 和 vector 动态分配 | 4,928 |

`SimpleTableCacheEntry` 与 `SummaryPlanCacheEntry` 各有 `vector<CoalescedBufferSpan>`；`TokenInspectCacheEntry`、`CmdListBindingCache::Entry` 与 `RootVaLookupCache::Entry` 重复保存部分 native resource、title VA、binding token、offset/length 及 registry 代次。现役摘要与通用表路径分别在 `uma_buffer_refresh_tables.cpp:626–641,895–939` 和 `:1178–1196,1644–1685` 读取/写入缓存计划。槽位数是源码静态容量，不能视为有效条目数、分配字节数或实测浪费量。

**观测现状（2026-12-10 实测）：** TokenInspect 命中/未命中/回填、CmdListBinding 未命中/插入/槽驱逐与六类缓存占用、span 元素与容量、存活线程数均已进入遥测。演示场景六类缓存近乎未用（`tokI=0`、占用为零）；游戏加载截面 `listCache(miss=2127 ins=2127 evict=2123)`（2129 次调用），即 4 列表槽在多列表交替录制下持续轮换驱逐，列表绑定缓存的实际命中窗口极小，容量/共享决策须以完整场景该计数与重建次数为准。

**改造建议（P1 设计/量测）：** 在 §3.2 身份与依赖合同建立后，考虑以不可变、按精确访问范围生成的 plan payload 共享 `CoalescedBufferSpan` 和公共资源事实；摘要键、token digest、list recording generation 等仍按入口分别维护轻量索引。先用现有缓存命中、碰撞、存活条目、vector capacity/实际字节、线程数和重建次数统计确定重叠率，再决定共享、限额或容量调整。没有证明工作集收益前保持现有容量，不另增全局强引用缓存。弱引用必须在使用前 pin；列表去重只能复用已证明录制/登记事实，不得被通用 plan 命中替代。验证跨 list replay、非零 relativeSlotStart、部分范围、pending raw、镜像版本变化、外部写入、registry/设备地址复用及不同线程的并发录制。验收指标为每线程/全进程 cache bytes、重建次数、锁和分配开销、CPU P95 与 GPU 内容一致性。

### 3.4 R140：描述符溢出缓存的紧凑表示

`d3d12_xs/scarlett_descriptor_bridge.h:4396–4421,5696–5755,6022–6025`：`OverflowDescriptorCache` 有 8,192 sets × 4 ways = 32,768 槽，Entry 内嵌完整 `SlotBufferAccessInfo`（160 B），该 Entry 静态断言为 528 B。满容量对应 Entry 数组 16.5 MiB，其中 bufAccess 字段 5 MiB；不含其他数组、native descriptor heaps、资源对象及其引用的显存/提交内存。该值为布局容量而非实测驻留值，也不代表 5 MiB 均可节省。

结构混合 Buffer 范围、纹理 `D3D12_RESOURCE_DESC`、UAV parse、counter、投影等事实；`descriptors/descriptor_tables.cpp:2198,2352,2720,3100` 中存在构造或按值承载该结构的路径。现有布局有避免重取 GetDesc 的价值，须保留已发布视图事实。优先采集各 SRV/UAV 类型比例、分配/有效槽率、Entry copy 次数、锁内 copy 自用时间及 cache-miss 成本；再以紧凑公共头部 + 类型化事实或不可变共享 payload 评估替代布局，不因结构较大而先删必要事实。共享记录必须具有可靠的记录身份、退休与生命周期管理；避免把紧凑化变成每槽额外堆分配或每次 GetDesc。保持同 VA 重绑定、raw twin、counter、typed-null、pending raw、lazy texture 及跨 queue lease 的行为。验收固定工作量的 CPU、峰值及实际缓存字节，并进行 GPU byte/像素对照。本条归属既有 R140，不重复立清理项。

### 3.5 A06：跨池内存释放协调与暂存管理

`d3d12_xs/core/uma/uma_budget_trim.cpp:326–337,407–445,456–494,554–607` 当前已在统一 maintenance 入口按阶段读取预算，并分别调用 translated async staging、immediate uploader、cmdlist staging、RAW shadow、HWRT staging 的 trim。各池有不同资源类型、floor、所有者及 fence，不能视为完全相同的实现；跨池释放顺序、压力判据消费、冷热信息和统计是进一步收敛的机会。

量测：维护累计墙钟 19.4 s，超目标 109,712 ms；轮询释放 8,201 MiB、暂存修剪 2,489 MiB，合计 10,690 MiB（约 10.44 GiB，累计释放流量而非唯一驻留量）。账本锁 13.8 ms、快照跳过率 98.6%，已排除账本重复查询作为当前重点。当前数字支持调查释放节奏和资源 churn；仍须区分真正完成退休、主动淘汰、等待以及释放后立即重建的成本。

**改造建议（P1）：** 扩展已有 maintenance，而非新增另一套预算所有者。各 pool 报告可回收的物理容量/区间、未完成 fence、资源年龄、owner、驻留域、重建成本和最小保留量。集中生成有滞回、分阶段预算和限时的回收计划；在真正变化后更新账本并重新评估压力，保留 OOM/设备丢失紧急路径。只抽取各上传器和 staging pool 中经契约比对一致的闲置队列、retire、age/floor、统计机制，不合并不同队列的 fence 时间线、copy/readback 方向、映射写入及不同 native heap 归属。物理共享/alias 只按 allocation 身份记账，区分 DXGI 驱动占用和 CPU commit；遵守下述观测时相与所有权合同。验收真实预算压力/非压力、UMA/离散/BAR、跨 owner、在途 replay、Signal 失败、设备关闭。指标包括实际释放耗时、超目标时间、回收后重分配字节、每池保留容量、GPU/CPU P95/P99、GPU 数据与 OOM/失败行为。先量测再决定通用池管理抽取范围，不做整体池合并。

#### 物理记账及回收合同

以 `MaybeRunPresentSmoothVramMaintenance`、`ScarlettVramBudget`、`PhysicalMemoryAccount` 和 `PlacedUmaTextureHeapPool` 为现行入口。P0 Root 扫池、P1 异步上传轮询、P2 流式重检与稀疏维护、P3 Kept 裁剪前观测、P4 裁剪后/Staging 前观测、P5 退休排空与 Staging 裁剪、P6 Staging 后 Internal L1 扫池按实际资源状态变更严格分段。M0/M1/M2/M3/M5/M6 实际释放或分配后必须重新采样相关字段；仅在同一 owner、同一不变读窗口共享判据。Staging 回收还可能扣减 Bind/Card（BAR slab、detile recycler），所以 P6 不得盲目复用 P4 的读数。现有锁耗时极低，暂不扩大账本快照去重或 DXGI 采样帧时相调整。

**剩余正确性与证据边界：**

- **Owner 与物理账本：** `uma_budget_trim.cpp:413`、`srv_backing_uma_texture.cpp:1706,1760,2512` 的 `LiveHeapFreeBytes()` 是全进程父堆空闲汇总；`srv_backing_uma_texture_pools.cpp:945,996,1697` 仍使用 `GetPrimaryInstance()`，`srv_backing_uma_texture.cpp:215` 用单 owner 的 Kept 量覆盖账户。补同设备两个 resolver、共享/独立预算的分配、裁剪、析构对照；确认父堆按 (native device, physical account) 归属，Kept 按 owner 汇总，禁止相互误裁剪。优先利用 `freeScopeMismatch` 与 owner/全局容量差观测，确证后调整绑定和父堆隔离。
- **计费维度：** 分开逻辑绑定占用、实际物理 allocation ID/原生 heap 或 committed resource、DXGI LOCAL/NON_LOCAL 与宿主 commit、父堆容量及空闲区间。子放置对象与 alias 投影引用父 ID + offset/size，不重复物理计费；待门控的 retired/resting 区间、非空父堆的碎片及全空父堆分别观测，只有全空父堆可以直接退还驱动。BAR GPU_UPLOAD 必须与普通 GPU Bind/Card、UPLOAD/Pc 区分。记录 driver-used 高于账本的未归因量和账本高于 driver-used 的延迟/降级驻留量。
- **未挂牌分配与迁移峰值（H04/P08/H04b）：** 核对 `descriptor_shadow_pool.cpp::CreateMappedShaderTableBuffer` 的 t250/t251 映射表及 `scarlett_writable_buffer_initialization.cpp::CreateCpuUpload` 的迁移暂存是否持有物理 lease tag（现有入口未见直接挂牌）。分别测可写 backing 替换前新旧并存峰值、持续时间、真实消费者与 in-flight fence，区分 alias/standalone、空池、可复用碎片和外部持有。无真实预算压力及分配身份依据前不合并 backing。
- **回收节奏与复用：** 量测每池可释放字节、实际释放/等待成本、下一次重新分配字节与间隔、空转次数、重建成本、owner 峰值和 `overTargetMs`。当前 Kept 裁剪与后续 Staging 裁剪均可触发 Immediate uploader trim；先证明同一轮重复评估及相同 idle floor 的合同，再收敛释放协调。不可跨不同 fence/映射/heap 归属强行合池。

使用 `[pc_compat][a06_budget_ledger]` 的 `calls`、`lock`、`drvDelta`、`bar`、`press`，`[pc_compat][a06_maint_pass]` 的 `phaseReads`、`pollTrim`、`keptTrim`、`retDrain`、`stgTrim`、`intL1Trim` 与 `freeScopeMismatch`，结合 alias_pool、uma_material 和 vram_budget 遥测。验证 UMA、离散无/有 ReBAR、显式零与默认、跨 owner、legacy 弱预算拆解外部持有、真实 DXGI 高压和无压力；Required/TitleDemand/Placeable 活跃资源及在途 recording/fence 资源不得提前释放，空闲池回收及无进展退避必须有实际回执。

### 3.6 R136：Root VA 解析层级及缓存引用边界

现役入口：`core/binding/binding_root_tables.cpp:235–379,596–784` 的全局 BindingDecisionCache 及 Compute VA 决策；`core/d3d12_xs_cmdlist_translated_gfx.cpp:378–482,536–649,4311–4323` 的 GraphicsRootVaStableCache（forward + reverse）；`core/uma/uma_buffer_refresh_internal.h:939–958` 与 `uma_buffer_refresh_tables.cpp:225–305` 的 UMA RootVaLookupCache；底层 registry 还负责实际注册解析。各层分别缓存路由决策、原生绑定结果或同步坐标，语义不同，不能把全部缓存按名称直接合并。部分身份和有效性证明可以共享。

`0e61654` 已为图形稳定缓存增加 generation 同步，`core/d3d12_xs_device.cpp:384` 设备最终释放时推进代次；结构注释明确空闲线程最多保留 64 条强引用直至下次缓存访问、清除或线程退出。对该边界仍需真实 trim/长期空闲线程测试。建议在 §3.2 完成后统一只读 VA 解析事实和局部证明，避免重复 registry 查询；必须明确哪些引用由缓存保活、哪些由 recording/submit lease 持有，不能直接将强引用改裸指针或弱引用。预算协调应有可观测的缓存保留量和释放时机，避免跨线程未同步地清 TLS。验收 Compute/Graphics/UMA 读写类型、映射/投影偏移、同 VA 重用、设备/registry 析构、空闲线程、高压 trim、closed list replay、在途 GPU fence。度量各层独立命中率、解析成本、缓存持有资源数量和实际可释放字节。归属 R136，与 R128 协同但单独验证。

### 3.7 其他有条件的性能与代码收敛

- **UMA / Copy / Detile（R02、R08/R09、R62）：** 调用方仍预执行准备、重复代理查询后才由辅助函数拒绝并转入通用复制；placed readback 和 alias 空查询按现版本固定工作量复查。对真正相同的 Detile 暂存管理、已证明无消费者的查询以及实际 spill/压力重试，只在重复调用、字节与 CPU 代价可量化后收敛；不同所有权、Copy/Readback 和 GPU 同步语义保持独立。
- **Page Directory：** 快速缓存占用/峰值/丢弃/未命中计数已进入 `Stats` 与遥测（`fastHeap`/`fastHeapDrop`/`heapFastMiss`）；取得真实工作集与锁内耗时后再改容量/索引，正确性复验见运行时问题。
- **描述符探针（NEW-DESC-2 / R06）：** 统计探针尝试、只读命中及令牌第二次命中；仅在同工作量命中占比、绝对次数与耗时成立时共享令牌缓冲。常驻槽位加索引列表 ABI 仅在热点成立且与 Victory 同步时独立评估。
- **队列与查询（NEW-Q-8/9、NEW-Q2-2/4/6、R148）：** 五类异步准入计数与持锁时间用于评估预筛选扫描；拒绝率低于约 1% 可调查去除重复扫描，耗时占比达约 5% 且比较数随深度增长时评估索引。探针失败率低于约 1% 保留；达到约 10% 且单通道占优时再考虑前移空谓词。查询 Resolve 回读的堆属性/逻辑范围校验各重复两次，仅在相同坐标语义下共享；时间戳原生回读三段捕获需先区分原生/主机目标比例及拒绝决定性，保留不同阶段证明。排空循环多次求值只可合并同一状态区段，复用 NEW-Q-9 统计；命令列表关闭路径的冷集合在录制输入唯一且前缀回滚不受影响时复用暂存。真实提交/跨列表去重和 fence 合同见运行时问题。
- **Present（NEW-Q2-5 / NEW-Q-7）：** 持久平面每帧描述读取与 HDR overlay 视图创建是不同环节，只有真实 HDR、Resize、跨屏、RTV/SRV 格式和资源代次等复验及可量化成本成立时改造；不增加普通 Present 的额外缓存。
- **流式纹理扫描重开边界：** 仅在实际成本成立时重新核对 CPU VA/PFN、各 mip/slice 仿射 cpuDelta、覆盖域、seed/折叠算法、SEH 及稳定映射代次。不同 sparse/full digest、逐 mip 解铺判零、上传字节域不可合并；一旦捕获失败或映射改变，必须保守回退。单一 mip/slice 反推 base VA、冻结 mapping generation 下跨阶段快照复用的证明不能省略。打包尾逐 mip 语义的独立正确性验证见运行时问题。
- **测试辅助代码（NEW-TEST-3/4/5/10/11）：** 内联设备取址、HLSL 编译、XMem 加载的样板只有在模块句柄、错误文本、缓存和保活语义等价时复用；维持候选路径优先级与导出指针寿命。pass-probe Python/C++ 的槽位常量补边界断言；BMP 头校验和独立 GPU/CPU 预言机仅共享测试向量，不强行共用被测函数。新增裸设备序言 fixture 必须在结束前 `ForgetUmaBufferPrologueDevice(device)`。

### 3.9 执行顺序与停线条件

- 第一批：R128 资源粒度依赖设计、捕获/复查/回退合同和局部失效回归，A/B 量化成功后再扩其他消费者。
- 第二批：UMA TLS 计划共享与 Root VA 生命周期，R140 表示压缩各自独立量测和提交；避免同时改变缓存容量、键、资源保活与 GPU 调度导致结果不可归因。
- 并行独立批：A06 先补释放/重建成本分项，再优化节奏，随后有证据地抽取暂存管理公共机制；禁止和 R128 资源身份 ABI 变更捆绑。
- 最后：只实施已证明等价的直接冗余清理；低收益路径遵守 §3.1 的重开条件。
- 任一变更如遇资源身份误复用、GPU byte/像素变化、lease/Fence 失效、设备移除、正确性回退消失或基线不匹配，停止扩大范围并恢复保守路径。仅记录源码明确重复与已有量测；未实测的共享收益、占用减少及 FPS 提升保持待验状态。
