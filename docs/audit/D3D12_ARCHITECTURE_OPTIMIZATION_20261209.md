# BoxPCXS D3D12 架构优化报告

> **基线：** `main@8429c99`（2026-12-10 续审；初始报告 `ea9b082` 可从 Git 历史查阅）。本文件统一维护未完成架构优化、量测裁决与重开条件；[清理计划](REDUNDANCY_CLEANUP_PLAN_20261209.md)管理确定冗余，[运行时问题](D3D12_RUNTIME_REWORK_20261208.md)管理正确性与覆盖缺口。本轮只读源码及既有回执，未重新构建、运行或修改源码。

## 1. 先保护什么

- 保持描述符内容代次、PFN/映射代次、录制租约与提交后的 fence 可见性；C10 延迟登记容量矩阵及 R137 图形真实动态索引仍待专项验收。
- 维持现有 Queue/Descriptor/UMA 分工；优先让每层消费上游已验证的计划和身份，避免跨层增加另一个全局缓存、重复统计或 ABI。真实生产者依赖、独立 GPU 数据 oracle 与失败路径必须保留。
- 同版本真实 GPU/XMem/SDK Strict、实际 Present、同场景像素和 readback 为准入条件。Voxel Present 历史故障已修复，不再作为现行阻塞；不同版本、无 Present 或未知源码身份的历史数字仅可作为历史资料。

## 2. 对照和实施顺序

1. **同条件留基线。** 留源码提交与 dirty diff、DLL/XMem 哈希、适配器/驱动、Shader Pack、预热冷热、分辨率、FSR、帧数、真实 Present 数、工作量和日志位置；先作同版本 A/A 检查抖动，再逐方向 A/B。冷、热分开，不把测试门禁、运行时 Demo 和游戏场景的时长混算。
2. **先验正确性，再决定是否实施。** 保持 R116/C11 已修复的契约，补 C10 容量及其他仍开放的专项验证；使用相同 Draw/Dispatch、像素、GPU readback、错误码和 fence oracle。registry/ABI/ownership 改造不捆绑提交。
3. **看分位与尾部。** 记录 CPU/GPU frame time、P50/P95/P99、最慢帧、驻留峰值、创建数、等待空隙；报告绝对时间、样本数、版本和波动。不把 native PC、跨 DLL、未知源码身份或无 Present 的时间与真正同版本配对合成提升百分比。
4. **准入。** 定向 oracle 和真实 GPU/XMem/SDK Strict 同版本通过，最终场景像素或 byte oracle 不退化，并保留未触达的失败/平台边界。独立业务场景仍需专用回执；如覆盖范围不足，只记录静态收益或待测，而非宣称关闭。

## 3. 2026-12-10 资源架构续审（main@8429c99）

### 3.1 最新裁决与实施优先级

证据来源为当前源码和 `git show 8429c99:docs/audit/REDUNDANCY_CLEANUP_PLAN_20261209.md` 原 §2.13 中的 `uma-tex-tiled`、`descriptor-churn` 两种演示阶段分析（帧哈希与基线一致）及游戏运行 `verify_20261210_widepack2`（同版本预热、约 210 秒路线；部分统计窗口约 207 秒）。最近快速门禁 323 用例来自 `3e95fdc`，完整门禁 326 用例及演示哈希回执来自 `9bae3bb`，均非本轮重跑。阶段累计耗时不可直接相加为单帧墙钟，也不可据此推算 FPS 增幅。

| 方向 | 最新证据 | 裁决 |
| --- | --- | --- |
| A02 / R128 | 计划命中 18,366、未命中 598,502（2.98%）；大量无关失效 | 最高实施优先级，先完成资源粒度依赖证明，再改变准入 |
| A06 / H04 / P08 | 维护累计墙钟 19.4 s，超目标 109,712 ms；账本锁仅 13.8 ms、快照跳过率 98.6% | P1，转向释放节奏与跨池协调；不继续扩大快照去重 |
| A01 / R140 | 演示表探查约 1.5 ms，游戏快路径 0.00 ms；描述符缓存有静态体积证据 | 不扩大 A01 决策改造；单独量测 R140 存储与锁内复制；R142/NEW-DESC-1 定向等价性验证仍开放 |
| A03 / R129 | Present 上传等待和异步排空 0.00 ms；已证明 11 次、尾部回退 2,849 次、保存间隙 1,550 次；LArp 栅栏差异的锁等待/复用等待亦为 0.00 ms | 保留已合入的保守收窄；真实跨队列消费者回归独立进行，仅在 queue wait/idle 热点出现后扩大证明 |
| A04 / A05 | 流式复查总持锁约 91 ms / 207 s，扫描全部匹配，四类持锁中位为微秒级 | 暂停扫描合并与 owner 索引；扫描成本或低匹配率明显时重开，打包尾部逐 mip 判零的 P2-Proof-B 正确性验证仍开放 |
| A07 | 预热后管线库命中 3,640、未命中 0 | 保留当前帧来源与 LRU；出现首绘冷建、provider 切换或并发 prune 的热点再评估 |
| A08 | 候选已合入；当前续审无新增调度热点实测 | 保留 GPU/XMem 背压、类内次序及主机半核限制，仅在门禁队头空槽可量化时重开 |
| A09 | HDR overlay 创建 0 次，平面描述读取 11,738 次、每 Present 两次，未观测到明显成本 | 普通 Present 保留；实际 HDR、Resize/跨屏及资源代次变化配置再评估 |

补充暂停项：NEW-LARP2-08R 演示阶段分析（60 帧，帧哈希一致）中表扫描、bindless、镜像页及提交全量/快速扫描计数均为 0，提交镜像扫描总耗时 0.14 ms；根表预扫描与提交回退扫描不重复立项，只有实际负载出现显著非零扫描成本时重开。NEW-LARP2-03 的栅栏差异沿 A03 门控。

### 3.2 A02/R128：资源粒度代次与统一身份（第一阶段）

**现役源码证据：**

- `d3d12_xs/core/uma/uma_buffer_refresh_tables.cpp:489–640`：摘要捕获代次、列表 summary 去重及跨列表 plan cache 均依赖当前全局 `BufferMutationEpoch()`；即使访问资源不变，代次不匹配也会进入重新 pin、查找、验证或构建路径。不同区段还要进行镜像代次和全局代次复核。
- `core/binding/binding_root_tables.cpp:596–784`、`core/d3d12_xs_cmdlist_translated_gfx.cpp:536–649`、`core/cmdlist/cmdlist_side_state.cpp:5700–5762,6195–6244,7080,7703,9111–9130` 亦消费 Buffer 全局代次，用途涵盖 VA 决策、图形绑定及物理 alias 快照；这些消费者的有效性条件各异，不能一律替换。
- `descriptors/descriptor_tables.cpp:1863,1878,3206–3214`：摘要捕获依赖全局代次的一致性检查，捕获时变化会清空可信代次。
- 游戏 `planAttr`：去重失效外部写入 194、本地 0、无关 12,567；计划失效本地 0、无关 15,592；列表绑定无关失效 209,855；登记表复查无关 349,702/364,285（96.0%）；重扫字节全部归因于无关失效。此为当前已量化的主要架构浪费；其他消费者的独立收益仍须分项测量。

**实施合同：**

1. 先定义统一、可验证的资源身份事实：设备/registry 实例、唯一 registration token、逻辑窗口与 native origin、访问类型、局部绑定/所有权代次以及必要的 XMem section/PFN 映射证明。捕获时固化实际依赖，保留 unregistered、unresolved、pending、lazy 等未知依赖类别。
2. 在稳定登记表读视图中生成局部证明；关联注册、注销、同址复用、重绑定、alias family 迁移、GPU 写入和 CPU 外部写入须推进相关代次。不能将资源地址或 native 指针相等当作身份相同。
3. 全局代次仍作为拓扑变化、并发 writer、未知依赖及捕获失败的保守复核和回退入口。只有依赖集合完整、局部证明仍有效，才允许跨无关全局变化复用；保持现有 mirror/lease/reset/forget 校验。
4. 先替换 UMA 摘要/plan 准入，再独立评估 Root VA、CmdList 及 alias planner 的可共享部分；不把所有消费者打包成一次 registry/ABI 重构。
5. 验收无关 Buffer 注册及写入、交叉区间、同 VA 重映射、旧 token 与未登记资源、正在进行的 XMem 批量 remap、多 queue GPU ownership、捕获与提交间修改、资源销毁后 replay。以现有 P02/R09、R137 图形索引和 mixed ownership oracle 为起点，补同工作量真实 GPU byte/像素对照。量测 plan hit/miss、各类失效、复查/重扫字节、CPU P95/P99 和分项内存峰值。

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

**改造建议（P1 设计/量测）：** 在 §3.2 身份与依赖合同建立后，考虑以不可变、按精确访问范围生成的 plan payload 共享 `CoalescedBufferSpan` 和公共资源事实；摘要键、token digest、list recording generation 等仍按入口分别维护轻量索引。先用现有缓存命中、碰撞、存活条目、vector capacity/实际字节、线程数和重建次数统计确定重叠率，再决定共享、限额或容量调整。没有证明工作集收益前保持现有容量，不另增全局强引用缓存。弱引用必须在使用前 pin；列表去重只能复用已证明录制/登记事实，不得被通用 plan 命中替代。验证跨 list replay、非零 relativeSlotStart、部分范围、pending raw、镜像版本变化、外部写入、registry/设备地址复用及不同线程的并发录制。验收指标为每线程/全进程 cache bytes、重建次数、锁和分配开销、CPU P95 与 GPU 内容一致性。

### 3.4 R140：描述符溢出缓存的紧凑表示

`d3d12_xs/scarlett_descriptor_bridge.h:4396–4421,5696–5755,6022–6025`：`OverflowDescriptorCache` 有 8,192 sets × 4 ways = 32,768 槽，Entry 内嵌完整 `SlotBufferAccessInfo`（160 B），该 Entry 静态断言为 528 B。满容量对应 Entry 数组 16.5 MiB，其中 bufAccess 字段 5 MiB；不含其他数组、native descriptor heaps、资源对象及其引用的显存/提交内存。该值为布局容量而非实测驻留值，也不代表 5 MiB 均可节省。

结构混合 Buffer 范围、纹理 `D3D12_RESOURCE_DESC`、UAV parse、counter、投影等事实；`descriptors/descriptor_tables.cpp:2198,2352,2720,3100` 中存在构造或按值承载该结构的路径。现有布局有避免重取 GetDesc 的价值，须保留已发布视图事实。优先采集各 SRV/UAV 类型比例、分配/有效槽率、Entry copy 次数、锁内 copy 自用时间及 cache-miss 成本；再以紧凑公共头部 + 类型化事实或不可变共享 payload 评估替代布局，不因结构较大而先删必要事实。共享记录必须具有可靠的记录身份、退休与生命周期管理；避免把紧凑化变成每槽额外堆分配或每次 GetDesc。保持同 VA 重绑定、raw twin、counter、typed-null、pending raw、lazy texture 及跨 queue lease 的行为。验收固定工作量的 CPU、峰值及实际缓存字节，并进行 GPU byte/像素对照。本条归属既有 R140，不重复立清理项。

### 3.5 A06：跨池内存释放协调与暂存管理

`d3d12_xs/core/uma/uma_budget_trim.cpp:326–337,407–445,456–494,554–607` 当前已在统一 maintenance 入口按阶段读取预算，并分别调用 translated async staging、immediate uploader、cmdlist staging、RAW shadow、HWRT staging 的 trim。各池有不同资源类型、floor、所有者及 fence，不能视为完全相同的实现；跨池释放顺序、压力判据消费、冷热信息和统计是进一步收敛的机会。

量测：维护累计墙钟 19.4 s，超目标 109,712 ms；轮询释放 8,201 MiB、暂存修剪 2,489 MiB，合计 10,690 MiB（约 10.44 GiB，累计释放流量而非唯一驻留量）。账本锁 13.8 ms、快照跳过率 98.6%，已排除账本重复查询作为当前重点。当前数字支持调查释放节奏和资源 churn；仍须区分真正完成退休、主动淘汰、等待以及释放后立即重建的成本。

**改造建议（P1）：** 扩展已有 maintenance，而非新增另一套预算所有者。各 pool 报告可回收的物理容量/区间、未完成 fence、资源年龄、owner、驻留域、重建成本和最小保留量。集中生成有滞回、分阶段预算和限时的回收计划；在真正变化后更新账本并重新评估压力，保留 OOM/设备丢失紧急路径。只抽取各上传器和 staging pool 中经契约比对一致的闲置队列、retire、age/floor、统计机制，不合并不同队列的 fence 时间线、copy/readback 方向、映射写入及不同 native heap 归属。物理共享/alias 只按 allocation 身份记账，区分 DXGI 驱动占用和 CPU commit；沿用 [A06 专项设计](A06_PHYSICAL_ACCOUNTING_AND_TRIM_DESIGN_20261210.md) 的观测时相。验收真实预算压力/非压力、UMA/离散/BAR、跨 owner、在途 replay、Signal 失败、设备关闭。指标包括实际释放耗时、超目标时间、回收后重分配字节、每池保留容量、GPU/CPU P95/P99、GPU 数据与 OOM/失败行为。先量测再决定通用池管理抽取范围，不做整体池合并。

### 3.6 R136：Root VA 解析层级及缓存引用边界

现役入口：`core/binding/binding_root_tables.cpp:235–379,596–784` 的全局 BindingDecisionCache 及 Compute VA 决策；`core/d3d12_xs_cmdlist_translated_gfx.cpp:378–482,536–649,4311–4323` 的 GraphicsRootVaStableCache（forward + reverse）；`core/uma/uma_buffer_refresh_internal.h:939–958` 与 `uma_buffer_refresh_tables.cpp:225–305` 的 UMA RootVaLookupCache；底层 registry 还负责实际注册解析。各层分别缓存路由决策、原生绑定结果或同步坐标，语义不同，不能把全部缓存按名称直接合并。部分身份和有效性证明可以共享。

`0e61654` 已为图形稳定缓存增加 generation 同步，`core/d3d12_xs_device.cpp:384` 设备最终释放时推进代次；结构注释明确空闲线程最多保留 64 条强引用直至下次缓存访问、清除或线程退出。对该边界仍需真实 trim/长期空闲线程测试。建议在 §3.2 完成后统一只读 VA 解析事实和局部证明，避免重复 registry 查询；必须明确哪些引用由缓存保活、哪些由 recording/submit lease 持有，不能直接将强引用改裸指针或弱引用。预算协调应有可观测的缓存保留量和释放时机，避免跨线程未同步地清 TLS。验收 Compute/Graphics/UMA 读写类型、映射/投影偏移、同 VA 重用、设备/registry 析构、空闲线程、高压 trim、closed list replay、在途 GPU fence。度量各层独立命中率、解析成本、缓存持有资源数量和实际可释放字节。归属 R136，与 R128 协同但单独验证。

### 3.7 NEW-CMD-5：剩余 Hash 辅助函数（低优先级）

续查定位 `core/queue_state/scarlett_present_impl.cpp:1078–1081`、`core/translated_gfx/translated_gfx_indirect.cpp:1299–1304`、`translated/translated_pipeline_library.cpp:616–619`、`translated/translated_pso_scheduler.cpp:1061–1064` 与 `translated/translated_rectlist.cpp:52,1253` 仍有 FNV 常量或更新逻辑。先区分逐字节 FNV-1a、逐字段混合、显式 seed 和持久化 key，再只提取等价底层 primitive，保持输入顺序、字节序、长度、seed、缓存版本和哈希输出逐位不变；以固定向量、旧新 key 比较、已有 pack/PSO cache 复用做验证。现有常量重复不是所有算法等价的证据；禁止为清理改变持久化格式或迫使重预热。此为清理计划 NEW-CMD-5 残余的设计补充，直接维护项继续由清理计划管理。

### 3.8 执行顺序与停线条件

- 第一批：R128 资源粒度依赖设计、捕获/复查/回退合同和局部失效回归，A/B 量化成功后再扩其他消费者。
- 第二批：UMA TLS 计划共享与 Root VA 生命周期，R140 表示压缩各自独立量测和提交；避免同时改变缓存容量、键、资源保活与 GPU 调度导致结果不可归因。
- 并行独立批：A06 先补释放/重建成本分项，再优化节奏，随后有证据地抽取暂存管理公共机制；禁止和 R128 资源身份 ABI 变更捆绑。
- 最后：NEW-CMD-5 等直接维护清理。暂停 A01、A03 扩大范围、A04、A05、A07、A09 普通 Present 等当前低收益方向；仅在指定压力或工作负载出现相应热点时重开。
- 任一变更如遇资源身份误复用、GPU byte/像素变化、lease/Fence 失效、设备移除、正确性回退消失或基线不匹配，停止扩大范围并恢复保守路径。仅记录源码明确重复与已有量测；未实测的共享收益、占用减少及 FPS 提升保持待验状态。
