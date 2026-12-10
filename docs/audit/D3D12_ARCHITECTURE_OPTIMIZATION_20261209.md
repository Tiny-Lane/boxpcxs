# BoxPCXS D3D12 架构优化报告

> **基线：** `main@a033732`（2026-12-10）。维护现役架构的性能瓶颈、仍有价值的冗余收敛及可验证设计；[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) 单独维护正确性，[宽派发](WIDE_DISPATCH_PLAN_20261209.md) 单独维护跨仓 ABI。已完成或否决的实施记录留在 Git 历史。本文按现有运行回执和源码复核重新确定开发范围，不将旧版完整路线数据当作当前版本性能。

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

证据分为三个独立工作负载，禁止混合计算提升率：

| 证据 | 实际结果 | 使用边界 |
| --- | --- | --- |
| `vicebox/runner/build/verify_20261210_widepack2/telemetry.txt`，210 秒完整路线，末次统计 207.09 秒 | 152 个 3D 帧，P50/P95/P99 = 859.30/1375.54/2969.22 ms；151 个 GPU 时间戳样本，帧跨度平均 885.92 ms、活跃区间平均 229.35 ms，busy=25.9%；全部 Present 5869 次 | 旧版本完整路线用于确定待验证热点，busy 是现有时间戳口径的活跃区间比例，非驱动全引擎利用率；不能把 GPU 区间之外的时间全部归为 CPU 自用时间。 |
| `a033732` 记录的加载阶段 A/B（现行对基线 `3ef96f8`，各 180 秒） | 现行 2128 次 Present，中位间隔 47.52 ms；双方无关失效及归因跨度为零，三种跨代次证明均未激活 | 此处为已记录的加载阶段对照结论，未重新取得独立原始 A/B 回执；不用于判定实际 3D 游玩 FPS、R128 的完整场景收益。 |
| `xbox-voxel-demo-runner/results/20261210-131041-571/report.md`、`20261210-131057-521/report.md`，Runtime `209b685`，DLL SHA256 前缀 `1f6ea37e2fdef6b6`，Performance/XSS/960x540、60 帧、无 Present | uma-tiled 原生/Box 热中位 0.464/0.888 ms；descriptor-churn 原生/Box 热中位 0.589/3.059 ms，Box 热 record/submit 平均 2.139/1.122 ms，descriptor update 1.026 ms，GPU exec 0.769 ms；各运行 exit 0、校验错误 0 | 相同演示模式内定位兼容成本；原生/Box 差距不是版本 A/B。阶段平均可能包含嵌套或等待、统计窗口不同，不可直接相加或换算为游戏 FPS。 |

**计时先决条件：** 旧完整路线的 telemetry_meta 明确 `phase_profile_enabled=0`，Compute、Exec 子阶段与部分等待的 0.00ms 是未采集计时，不能作为低成本否决证据；真实计数、独立 GPU timestamp 和 A06 自身维护计时仍按各自合同使用。重新测量必须确认开关、采样窗口及实际 3D Present；性能验收另用关闭插桩的 Release 运行，详见 §3.8。2026-12-10 两轮完整路线采集（`verify_phaseprof_20261210_002/003`）已在 `phase_profile_enabled=1` 下进入真实 3D（`_003` 共 303 帧），旧零值计时不再作为归因依据；`uma_buffer_refresh` 行在流式段因超过 768 字节调用缓冲被整体丢弃，已扩至 2048 字节，流式段 `planAttr` 待部署后复采。

当前优先进行完整 3D 热路径归因与 A06 资源周转调查，两者并行于实机正确性修复（见运行时审计）及 Wide Dispatch 部署阻塞修复。旧完整路线的真实计数包括 919,342 次 Descriptor Lease 分配、813,593 次表重建、8,958,130 次 UMA Buffer 刷新调用、582,825 次 Compute 实际录制；这些是累计活动量而非同等数量的多余操作。R128 摘要计划命中 18,366、未命中 598,502（2.98%），无关登记变化对部分失效有已知影响，但总未命中含冷启动、容量/碰撞、摘要身份与覆盖范围差异。优先测出各路径 CPU self time、实际数据流量和 GPU 等待来源，再确定改造；R128 保留现有实现并暂停扩大 registry 结构，A06 优先验证和优化回收节奏。

**结构重构重开条件：** A01 描述符决策、A03 等待收窄、A04/A05 纹理扫描/owner 索引、A07 PSO LRU、A09 Present 视图、A08 测试调度暂不扩大。已有证据支持暂缓：60 帧演示根表/提交镜像扫描为零、纹理复查持锁约 91 ms / 207 s 且全匹配、预热后管线库 3640 命中/0 未命中、普通 Present 的 HDR overlay 创建为零。旧游戏中未开启 phase profile 的 0.00ms 不参与低成本判定；重新开启计时后，若实际路径有显著 CPU 自用时间、锁竞争或 GPU 供给间隙，可针对真实热点重开，而非恢复此前否决的整套架构改造。A08 仅在可量化的队头空槽出现时调整。

### 3.2 A02/R128：局部失效证明的净收益验证

现行 `SummaryPlanCache`、`SummaryDedup`（锚定捕获/登记代次）和 `SimpleTableCache` 支持有条件的跨代次局部证明；P02 子测试 7、8、9 覆盖无关变化、本地变更、未登记负依赖、锚点缺失与外部写入。现阶段主要残余是逐条复查的净收益与真正局部失效设计的必要性。§3.1 的加载 A/B 和演示三种证明均未激活，故保留当前经过定向回归的实现，暂缓登记级局部事件、额外反向索引及其他消费者扩展。完整流式游玩场景先统计 eligible/disqualified/fail/hit、复查次数、实际 CPU 成本和省去的分发/重建。若净收益成立，再利用现有注册事件与 token 缩小失效，减少跨代次逐条遍历；若收益微弱或检查更贵，则收敛/删除该分支及独占状态，恢复简单保守路径。现有设计合同仅作下一阶段准入约束。流式段 `planAttr` 首轮采集因遥测行超过调用缓冲被丢弃（已扩容修复），修复部署后复采再裁决保留或删除证明路径。

**现役源码证据：**

- `d3d12_xs/core/uma/uma_buffer_refresh_tables.cpp::TryRefreshTableUmaBuffersFromSummaryImpl` 及 SimpleTableCache 通用表路径：全局偶数代次仍提供捕获/写窗口的复核；跨代次候选需实际依赖事实复查，未证明仍走重新 pin、查找、验证或构建。评估应区分同代次命中、跨代次证明命中及证明失败后的全部工作。
- `core/binding/binding_root_tables.cpp:596–784`、`core/d3d12_xs_cmdlist_translated_gfx.cpp:536–649`、`core/cmdlist/cmdlist_side_state.cpp:5700–5762,6195–6244,7080,7703,9111–9130` 亦消费 Buffer 全局代次，用途涵盖 VA 决策、图形绑定及物理 alias 快照；这些消费者的有效性条件各异，不能一律替换。
- `descriptors/descriptor_tables.cpp:1863,1878,3206–3214`：摘要捕获依赖全局代次的一致性检查，捕获时变化会清空可信代次。
- 旧完整路线 `planAttr`：去重失效外部写入 194、本地 0、无关 12,567；计划失效本地 0、无关 15,592；列表绑定无关失效 209,855；登记表复查无关 349,702/364,285（96.0%）。`attrPlanRescanBytes`/`attrUnrelatedRescanBytes` 的 3,292,093,286,812 B 为归因 span 长度累计（`uma_buffer_refresh_tables.cpp` 中 `spanBytes += sp.end - sp.begin`），包括重复访问的逻辑范围，不是实际读取、哈希、拷贝或 PCIe 流量。将其与真正读取字节、上传/回读、复查 self time 分开采集；不能用逻辑范围推算带宽或提速。

**实施合同：**

1. 先定义统一、可验证的资源身份事实：设备/registry 实例、唯一 registration token、逻辑窗口与 native origin、访问类型、局部绑定/所有权代次以及必要的 XMem section/PFN 映射证明。捕获时固化实际依赖，保留 unregistered、unresolved、pending、lazy 等未知依赖类别。
2. 将**稳定绑定事实**和**动态内容/执行事实**分开认证。registry 绑定代次保护登记、注销、重绑定、逻辑窗口/native origin、alias family 和映射身份；内容写入/dirty、GPU ownership、实际 producer fence 与录制/登记代次继续由各自现役机制保护。只有改变绑定事实的事件才推进对应 binding proof，不能把每次普通 CPU/GPU 数据写入都升级为结构计划失效，也不能因结构计划命中省去实际 dirty/ownership 检查。`scarlett_resource_registry.h::RegistryId/BufferMutationEpoch` 的实例身份及奇偶 writer 协议继续保留，不用裸地址、指针相等或内容 hash 代替身份证明。
3. 明确正、负依赖与区间。`uma_buffer_refresh_tables.cpp::DoesSummaryCaptureMatchSpans`、`TryRefreshTableUmaBuffersFromSummaryImpl` 会跳过 `UnregisteredAtCapture`、非 ReadSrv、GPU-owned alias pool 等不同类别；尤其未登记时得到的空计划需要覆盖“后来被登记/物化”的负依赖。仅证实已有 span 未变不足以证明空结果或整个表计划仍完整。对 projected/alias family 需同时认证实际 native backing、绑定 token、逻辑范围、投影偏移及物理映射；对 unresolved/pending/lazy 或没有可认证负依赖的情况继续使用全局复核。避免为每个 token 新增一份永久所有权或每次命中遍历整个 registry。
4. 全局代次仍作为拓扑变化、并发 writer、未知依赖及捕获失败的保守复核和回退入口。依赖集合完整且局部证明仍有效才跨无关全局变化复用；保持 mirror/lease/reset/forget、捕获前后复验和 backing pin，发布新计划前复核同一依赖窗口。`SummaryPlanCache` 的跨列表计划命中只复用结构 span；`SummaryDedup` 的列表登记跳过还需要实际 recording generation、list generation/外部写入、deferred registry 仍有效的独立证明，不能以局部 binding 代次代替。非零 relativeSlotStart 当前不使用这两类 slot-0 缓存，维持范围键隔离。
5. UMA 摘要/plan 准入与锚定去重已替换；Root VA、CmdList 及 alias planner 的可共享部分仍独立评估，不打包成一次 registry/ABI 重构。优先利用现有 registry 的局部身份、绑定 token、稳定读视图和失效设施；先实现小范围可回退的方案，不同时引入另一套全局资源表。
6. 验收无关 Buffer 注册及写入、实际相关内容写入但绑定不变、交叉区间、同 VA 重映射、旧 token、未登记到已登记（含空计划）、lazy 首次物化、alias family 改变、正在进行的 XMem 批量 remap、多 queue GPU ownership、捕获与提交间修改、资源销毁后 replay、登记失败后的同步回退。以现有 P02/R09、R137 图形索引和 mixed ownership oracle 为起点，补同工作量真实 GPU byte/像素对照。量测 plan hit/miss（区分冷/冲突/已归因失效）、实际消除的 registry 查询、复查/重扫字节、新 proof 的检查和写入更新成本、CPU P95/P99 与分项内存峰值；以净成本及正确性决定是否扩展。

### 3.3 UMA TLS 缓存工作集与列表槽驱逐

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

**观测与剩余问题：** 游戏加载截面 `listCache(miss=2127 ins=2127 evict=2123)`，报告另记 2129 次调用，表明缓存重建及槽替换频繁。`uma_buffer_refresh.cpp::RefreshUmaBufferRange` 的资源条目 miss/insert 与 `uma_buffer_refresh_internal.h::CmdListBindingCache::AcquireListSlot` 的整个列表槽 evict 属不同层级；槽键包含 device、listKey、listIdentity、bucketGen，Reset/Forget 会重置，4 槽当前为轮转 victim。不能将所有驱逐归因于同时存活的列表数，也不能仅凭总调用数计算精确的列表槽命中率。`uma_buffer_refresh_state.cpp` 的 tlsOcc 只采集输出线程，threads 为全进程已登记存活数；演示占用为零不能推断其他录制线程无缓存。先在录制线程安全发布低频聚合样本，区分列表槽命中/冷 miss/容量驱逐/录制代次/Reset-Forget、资源条目命中/冲突/外部写入，并记录真实可复用的并发工作集和复用距离。证据表明容量不足时才进行独立 4/8/16 槽（或紧凑按录制生命周期分配）的单变量 A/B，比较重建成本、全进程内存与 GPU 数据。不要因加载期间顺序新建/Reset 的一次性列表扩大容量。源码恒等式 `miss−evict = M_entry − A_S + Σ_t min(4, A_t)`（`M_entry` 为条目级冷 miss、`A_S` 为摘要路径获取未命中、`t` 为活跃录制线程）代入该截面差值 4，与顺序一次性元组或 Reset 代次主导、每段录制仅触及极少条目相容，与条目冲突、全局代次原地重置、多资源常驻复用单独主导不相容；三个总数不能区分容量不足、代次变化与冷启动一次性元组，区分须新增元组历史分类计数（从未见过/仅代次变化/曾被逐出后返回），或以 4→16 槽 A/B 的 Δmiss 裁决，evict 下降本身不构成容量证据。

**改造建议（P1 设计/量测）：** 在 §3.2 身份与依赖合同建立后，考虑以不可变、按精确访问范围生成的 plan payload 共享 `CoalescedBufferSpan` 和公共资源事实；摘要键、token digest、list recording generation 等仍按入口分别维护轻量索引。先用现有缓存命中、碰撞、存活条目、vector capacity/实际字节、线程数和重建次数统计确定重叠率，再决定共享、限额或容量调整。没有证明工作集收益前保持现有容量，不另增全局强引用缓存。弱引用必须在使用前 pin；列表去重只能复用已证明录制/登记事实，不得被通用 plan 命中替代。验证跨 list replay、非零 relativeSlotStart、部分范围、pending raw、镜像版本变化、外部写入、registry/设备地址复用及不同线程的并发录制。验收指标为每线程/全进程 cache bytes、重建次数、锁和分配开销、CPU P95 与 GPU 内容一致性。

### 3.4 R140：描述符溢出缓存的紧凑表示

`d3d12_xs/scarlett_descriptor_bridge.h:4396–4421,5696–5755,6022–6025`：`OverflowDescriptorCache` 有 8,192 sets × 4 ways = 32,768 槽，Entry 内嵌完整 `SlotBufferAccessInfo`（160 B），该 Entry 静态断言为 528 B。满容量对应 Entry 数组 16.5 MiB，其中 bufAccess 字段 5 MiB；不含其他数组、native descriptor heaps、资源对象及其引用的显存/提交内存。该值为布局容量而非实测驻留值，也不代表 5 MiB 均可节省。

结构混合 Buffer 范围、纹理 `D3D12_RESOURCE_DESC`、UAV parse、counter、投影等事实；`descriptors/descriptor_tables.cpp:2198,2352,2720,3100` 中存在构造或按值承载该结构的路径。现有布局有避免重取 GetDesc 的价值，须保留已发布视图事实。优先采集各 SRV/UAV 类型比例、分配/有效槽率、Entry copy 次数、锁内 copy 自用时间及 cache-miss 成本；再以紧凑公共头部 + 类型化事实或不可变共享 payload 评估替代布局，不因结构较大而先删必要事实。共享记录必须具有可靠的记录身份、退休与生命周期管理；避免把紧凑化变成每槽额外堆分配或每次 GetDesc。保持同 VA 重绑定、raw twin、counter、typed-null、pending raw、lazy texture 及跨 queue lease 的行为。验收固定工作量的 CPU、峰值及实际缓存字节，并进行 GPU byte/像素对照。本条归属既有 R140，不重复立清理项。

### 3.5 A06：跨池内存释放协调与暂存管理

`d3d12_xs/core/uma/uma_budget_trim.cpp:326–337,407–445,456–494,554–607` 当前已在统一 maintenance 入口按阶段读取预算，并分别调用 translated async staging、immediate uploader、cmdlist staging、RAW shadow、HWRT staging 的 trim。各池有不同资源类型、floor、所有者及 fence，不能视为完全相同的实现；跨池释放顺序、压力判据消费、冷热信息和统计是进一步收敛的机会。

量测（2026-12-10 完整路线 `verify_phaseprof_20261210_003`，417 秒，`phase_profile_enabled=1`，303 个真实 3D 帧）：DXGI LOCAL 峰值 7265.6 MiB/预算 7180.0 MiB，稳态 7052.2/6212.2 MiB，实际使用持续高于预算约 840 MiB；超目标 325976 ms（78%）、超预算 305833 ms（73%）；card 未归因峰值 897.4 MiB、pc 未归因 679.4 MiB；reclaim 66 次；maintenance 4141 次累计墙钟 24.10 秒、单次最大 263.9 ms。上一轮（`_002`）163 秒时在 QueueDependency 操作设备移除终止，时点峰值 7012.3/7180.0 MiB。当前首要问题是归因缺口（驱动占用高于账本），其次才是回收节奏；不得以提高预算掩盖缺口，也不得将累计维护耗时除以 3D 帧数当作每帧可消除开销。

**改造建议（P1）：** 扩展已有 maintenance，而非新增另一套预算所有者。各 pool 报告可回收的物理容量/区间、未完成 fence、资源年龄、owner、驻留域、重建成本和最小保留量。集中生成有滞回、分阶段预算和限时的回收计划；在真正变化后更新账本并重新评估压力，保留 OOM/设备丢失紧急路径。只抽取各上传器和 staging pool 中经契约比对一致的闲置队列、retire、age/floor、统计机制，不合并不同队列的 fence 时间线、copy/readback 方向、映射写入及不同 native heap 归属。物理共享/alias 只按 allocation 身份记账，区分 DXGI 驱动占用和 CPU commit；遵守下述观测时相与所有权合同。验收真实预算压力/非压力、UMA/离散/BAR、跨 owner、在途 replay、Signal 失败、设备关闭。指标包括实际释放耗时、超目标时间、回收后重分配字节、每池保留容量、GPU/CPU P95/P99、GPU 数据与 OOM/失败行为。先量测再决定通用池管理抽取范围，不做整体池合并。

#### 物理记账及回收合同

以 `MaybeRunPresentSmoothVramMaintenance`、`ScarlettVramBudget`、`PhysicalMemoryAccount` 和 `PlacedUmaTextureHeapPool` 为现行入口。P0 Root 扫池、P1 异步上传轮询、P2 流式重检与稀疏维护、P3 Kept 裁剪前观测、P4 裁剪后/Staging 前观测、P5 退休排空与 Staging 裁剪、P6 Staging 后 Internal L1 扫池按实际资源状态变更严格分段。M0/M1/M2/M3/M5/M6 实际释放或分配后必须重新采样相关字段；仅在同一 owner、同一不变读窗口共享判据。Staging 回收还可能扣减 Bind/Card（BAR slab、detile recycler），所以 P6 不得盲目复用 P4 的读数。现有锁耗时极低，暂不扩大账本快照去重或 DXGI 采样帧时相调整。

**剩余正确性与证据边界：**

- **Owner 与物理账本：** 四处生产全局读取已迁移至 `LiveHeapFreeBytesFor(device, account)`（`fe01490`；维护入口仅传账户，解析器三处传设备与账户）；`_003` 截面 `freeScopeMismatch=0`（全局汇总 604.4 MiB 与账户值相等，单账户下口径一致）。剩余：`srv_backing_uma_texture_pools.cpp:945,996,1697` 仍以 `GetPrimaryInstance()` 决定父堆打标与扩容/重检门控，`srv_backing_uma_texture.cpp:215` 仍用单 owner 的 Kept 量覆盖账户总量；打标来源与 Kept 汇总口径修正前，多解析器同设备场景的作用域值可能系统性偏低（方向为多裁剪，属安全侧）。补同设备两个 resolver、共享/独立预算的分配、裁剪、析构对照后再确认父堆按 (native device, physical account) 归属与 Kept 按 owner 汇总，禁止相互误裁剪。
- **计费维度：** 分开逻辑绑定占用、实际物理 allocation ID/原生 heap 或 committed resource、DXGI LOCAL/NON_LOCAL 与宿主 commit、父堆容量及空闲区间。子放置对象与 alias 投影引用父 ID + offset/size，不重复物理计费；待门控的 retired/resting 区间、非空父堆的碎片及全空父堆分别观测，只有全空父堆可以直接退还驱动。BAR GPU_UPLOAD 必须与普通 GPU Bind/Card、UPLOAD/Pc 区分。记录 driver-used 高于账本的未归因量和账本高于 driver-used 的延迟/降级驻留量。
- **未挂牌分配与迁移峰值（H04/P08/H04b）：** 核对 `descriptor_shadow_pool.cpp::CreateMappedShaderTableBuffer` 的 t250/t251 映射表及 `scarlett_writable_buffer_initialization.cpp::CreateCpuUpload` 的迁移暂存是否持有物理 lease tag（现有入口未见直接挂牌）。分别测可写 backing 替换前新旧并存峰值、持续时间、真实消费者与 in-flight fence，区分 alias/standalone、空池、可复用碎片和外部持有。无真实预算压力及分配身份依据前不合并 backing。
- **回收节奏与复用：** 量测每池可释放字节、实际释放/等待成本、下一次重新分配字节与间隔、空转次数、重建成本、owner 峰值和 `overTargetMs`。当前 Kept 裁剪与后续 Staging 裁剪均可触发 Immediate uploader trim；先证明同一轮重复评估及相同 idle floor 的合同，再收敛释放协调。不可跨不同 fence/映射/heap 归属强行合池。 优先复用现有 budget/maintenance 机制，按真实 allocation ID、池、owner、类别记录 release 与后续 allocate/reuse 间隔，区分正常 fence 回收与压力驱逐；先验证 scoped free bytes 的生产使用，再在同一批次只改变一个回收触发/节奏（含无进展退避、非紧急工作预算和紧急路径），用 P95/P99、过目标/过预算时长和真实重分配字节共同验收。不得以抬高预算、无限保留 staging、恢复固定退休宽限或牺牲画质换取通过。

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

### 3.8 CPU/GPU 热路径与关键路径归因（优先）

当前完整路线存在大量录制和低 GPU 活跃区间比例，CPU/驱动供给、资源准备、GPU 队列依赖、标题自身 CPU 工作、OS/驻留换入等均为待区分原因。先建立实际 3D 帧和提交段的因果链，不以总调用量或低 GPU busy 直接归因。

- **完整场景复测：** 使用可进入真实 3D 的同路线、同输入/镜头、同分辨率/FSR、同驱动与 PSO seed，固定 Shader Pack/DLL/XMem 身份。至少覆盖稳定室内/角色、流式迁移/餐厅及压力区间；分别统计加载、UI 和实际 3D，记录场景完成量、真实帧数及工作量。若运行仍停在加载阶段，该样本仅用于加载分析，优先处理进入 3D 的复现条件，不能关闭性能任务。保留原始日志、命令、构建身份及错误信息。
- **归因运行：** 开启 `PC_COMPAT_D3D12_PHASE_PROFILE=1` 并核对 telemetry_meta；先复用现有 phase_profile、compute_subphase、tbl_uma_prof、uav_rb_prof、phase_profile_exec/detail、retire、a06 与 GPU 时间戳，按同一帧/queue/submit/fence 关联 CPU 录制、提交、资源刷新、等待、驱动调用、GPU 开始/结束与 residency/trim。必要时用现有 GPU profiler、Windows CPU/线程与 GPU 队列跟踪补缺。分别统计 wall、self、锁等待、线程占用、队列空洞和真实 GPU 执行，避免跨线程/嵌套阶段重复计时。未启用的或无样本计时标为未采集，不填 0 成本。诊断配置用于归因；关闭插桩的 Release 同条件至少三次 A/B，用实际 3D P50/P95/P99、工作量和 GPU 输出裁决。
- **Descriptor/Compute 热路径：** 旧游戏累计 813593 次 tblRebuild、919342 次 lease alloc、1,285,058 次 SRV staging、582825 次实际 Compute 录制，需按原因拆分；最新 descriptor-churn 演示热 record 2.139 ms，descriptor update 1.026 ms，相比 PC 0.226/0.176 ms，Compute udResolve、真实物化及资源更新仍是值得归因的路径。沿 `descriptor_tables.cpp`、`binding_root_tables.cpp`、`d3d12_xs_cmdlist_binding.cpp`、`translated_gfx_caches.cpp` 至实际录制，区分合法动态 CBV/RAW/lazy 更新、稳定表重复解析、真实 lease 新建/释放、镜像写入/物化和缓存冲突；只删除已证明等价的工作。优先一次解析多消费者、共享上游已验证事实、稳定范围的复用及减少不必要的 COM/临时分配；不改变真实 Draw/Dispatch 工作量，不以高命中率或关掉检查作为收益。完整路线实测（`_003`，417 秒）：`computeDispatches=1242924`、`compute=97.78` 秒，其中 `udResolve=27.90` 秒为最大子阶段（`ud_resolve_prof` 的 `sync.mat=12089.72ms/386879` 次调用、`setup=4.76` 秒、`popOther=3.20` 秒），`bindlessUma=11.00` 秒、`matDirty=7.51` 秒、`tblUma=7.08` 秒次之；上一轮（`_002`，163 秒窗口）`execLists=12371` 次共 32.83 秒，`prep=21.08` 秒中 `mirrorSync=20.12` 秒为提交主导项，`umaPrologue=8.54` 秒、`nativeDriver=2.90` 秒，同轮 GPU busy=19.4%、`srvWrite=863049` 次/3.82 秒。下一批热路径对象按此排序：提交准备 `mirrorSync`、UserData 解析 `sync.mat`、`umaPrologue`；须先在源码确认工作量构成与等价性再改动，不得以缓存扩张代替消除确定性重复工作。
- **GPU 供给与同步：** 核对 title CPU 生产命令速度、ready-list 至 native Execute 时延、提交后 GPU start、queue 空闲及真实等待目标。只有队列时间线证实存在可消除的 gap、重复等待或低效切分时才优化 batching/提交/依赖，保留资源级 producer fence、失败水位、in-flight/replay、外部不透明命令和完整性不足时的保守回退。GPU 自身耗时显著时按真实 pass 的 shader/带宽/状态成本独立定位；不将所有未活跃区间归为兼容层 CPU，不以取消等待或强行异步提交改善表面 FPS。

### 3.9 执行顺序与停线条件

| 优先级 | 开发方向 | 准入与交付 |
| --- | --- | --- |
| P0 | 实机渲染正确性及跨仓宽派发 | 运行时审计中的室内明暗、角色材质、蒙皮拉伸、深度细线按首个错误 producer/实际绑定逐项定位；宽派发专项先修命令签名/记录布局并通过真实 shader GPU 回读。保留退休、所有权和资源身份专项。 |
| P0 | 完整 3D 性能归因 | §3.8：进入真实游玩场景、核对采样开关、建立 CPU/GPU 关键路径，冻结版本和 A/B 基线。量测任务与正确性开发并行，不能以加载结果替代。 |
| P1 | A06 显存治理 | §3.5：生产 scope、释放与重建归因、回收滞回/限时预算；先解决有证据的压力与长尾，再提取共用机制。 |
| P1 | Descriptor/Compute 实际热路径 | §3.8：按 self time、复用失败原因、真实物化和 lease 代价选择最昂贵的站点；先减工作量而非扩大缓存层数。 |
| P1（先验证） | 列表槽驱逐 / R128 | §3.2–3.3：真实工作集和局部证明净收益；暂停扩大 R128 registry，列表容量变化单变量验证，二者不捆绑。 |
| P2（条件触发） | TLS plan 共享、R140、R136、Page Directory | 已有计数基础上取得全进程内存和热点成本，确定收益后独立实施；无证据保留现有结构，生命周期正确性仍优先验证。 |
| P3（顺带清理） | 低成本 Helper、测试重复、其余否决方向 | 仅处理确认无消费或等价冗余；按 §3.1 实测成本重开，不为代码行数或形式统一新建长期机制。 |

开发资源可按正确性约 35%、CPU/GPU 热路径约 30%、显存/流式治理约 25%、其余清理和验证约 10% 分配（建议比例，非实测收益）。主代理协调各路真实运行、构建和文件所有权；每组改动单独验收、提交与合入，不在多个实验之间共用未验证的 ABI/cache 状态。继续使用现有三份文档维护开放问题、设计和验收条件，完成项移出正文并由 Git/原始回执保留证据。

任一变更出现资源身份误复用、GPU byte/像素变化、lease/Fence 失效、设备移除、正确性回退消失或基线不匹配，停止扩大并修复或回退该候选。严格门禁采用 GPU/XMem/SDK 要求，构建、转译、预热合计不超过主机半核。无显著净收益的候选不继续叠加证明/缓存/开关；撤回独占路径与无消费插桩，并以相同工作量验证回退。以真实 3D 的帧时间、GPU 输出、资源周转与 CPU/GPU 供给为目标，不以新增/删除行数、单一命中率或估算 FPS 作为完成标准。
