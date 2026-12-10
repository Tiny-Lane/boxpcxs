# BoxPCXS D3D12 架构优化报告

> **基线：** `main@f257e56`（2026-12-10，预算子系统删除前代码基线）。维护现役架构的性能瓶颈、仍有价值的冗余收敛及可验证设计；[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) 单独维护正确性，[宽派发](WIDE_DISPATCH_PLAN_20261209.md) 单独维护跨仓 ABI，[系统架构审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md) 单独维护非 D3D12 的跨仓边界，本文与其零重复登记。已完成或否决的实施记录留在 Git 历史。本文按现有运行回执和源码复核重新确定开发范围，不将旧版完整路线数据当作当前版本性能。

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

证据分为不同工作负载，禁止混合计算提升率。最新完整路线为下表首项：

| 证据 | 实际结果 | 使用边界 |
| --- | --- | --- |
| `vicebox/runner/build/verify_phaseprof_20261210_003`，末次遥测 416.76 秒，`phase_profile_enabled=1`，按测试时限退出（1460） | 4141 次 Present，303 个真实 3D 帧，P50/P95/P99=1077.68/1641.24/2162.90 ms；297 个 GPU 时间戳样本，帧跨度均值 1056.35 ms，活跃区间均值 418.80 ms，busy=39.6%；暂停菜单的稳定采样窗口 10.27–15.30 FPS，较轻 3D 窗口约 1.76 FPS，复杂窗口约 0.81–0.86 FPS | 最新实机归因主证据。按 `input_timeline.json` 与 `telemetry_timeline.jsonl` 的唯一 flush 采样、实际 3D 计数增量划分。路线、场景复杂度、插桩和录制错误不同，不能与早期完整路线直接计算加速比；该轮次的 0x258 合法参数拒绝已修复（bf79e5f），不影响本表归因口径。 |
| `vicebox/runner/build/verify_20261210_widepack2/telemetry.txt`，210 秒完整路线，末次统计 207.09 秒 | 152 个 3D 帧，P50/P95/P99 = 859.30/1375.54/2969.22 ms；151 个 GPU 时间戳样本，帧跨度平均 885.92 ms、活跃区间平均 229.35 ms，busy=25.9%；全部 Present 5869 次 | 旧版本完整路线用于确定待验证热点，busy 是现有时间戳口径的活跃区间比例，非驱动全引擎利用率；不能把 GPU 区间之外的时间全部归为 CPU 自用时间。 |
| `a033732` 记录的加载阶段 A/B（现行对基线 `3ef96f8`，各 180 秒） | 现行 2128 次 Present，中位间隔 47.52 ms；双方无关失效及归因跨度为零，三种跨代次证明均未激活 | 此处为已记录的加载阶段对照结论，未重新取得独立原始 A/B 回执；不用于判定实际 3D 游玩 FPS、R128 的完整场景收益。 |
| `xbox-voxel-demo-runner/results/20261210-131041-571/report.md`、`20261210-131057-521/report.md`，Runtime `209b685`，DLL SHA256 前缀 `1f6ea37e2fdef6b6`，Performance/XSS/960x540、60 帧、无 Present | uma-tiled 原生/Box 热中位 0.464/0.888 ms；descriptor-churn 原生/Box 热中位 0.589/3.059 ms，Box 热 record/submit 平均 2.139/1.122 ms，descriptor update 1.026 ms，GPU exec 0.769 ms；各运行 exit 0、校验错误 0 | 相同演示模式内定位兼容成本；原生/Box 差距不是版本 A/B。阶段平均可能包含嵌套或等待、统计窗口不同，不可直接相加或换算为游戏 FPS。 |

**计时先决条件：** 旧完整路线的 telemetry_meta 明确 `phase_profile_enabled=0`，Compute、Exec 子阶段与部分等待的 0.00ms 是未采集计时，不能作为低成本否决证据；真实计数、独立 GPU timestamp 和 A06 自身维护计时仍按各自合同使用。重新测量必须确认开关、采样窗口及实际 3D Present；性能验收另用关闭插桩的 Release 运行，详见 §3.8。2026-12-10 两轮完整路线采集（`verify_phaseprof_20261210_002/003`）已在 `phase_profile_enabled=1` 下进入真实 3D（`_003` 共 303 帧），旧零值计时不再作为归因依据；`uma_buffer_refresh` 行在流式段因超过 768 字节调用缓冲被整体丢弃，已扩至 2048 字节，流式段 `planAttr` 待部署后复采。

当前首要开发方向为修复实机录制回归、光照闪烁与脸部纹理串用，并以相对稳定的暂停菜单为性能定位/单变量验收入口。§3.8.1 的实际增量已显示 Held Queue、Bindless UMA、UserData 和 UMA Prologue 为优先热点；复杂 3D 的 Pending Descriptor/物化、实际 GPU 执行和驻留压力并行分析。A06 预算治理已整体删除（见 §3.5），仅剩物理归属口径与未挂牌分配残余。R128 旧完整路线摘要计划命中 18,366、未命中 598,502（2.98%），其中已识别部分无关登记失效，仍须部署完整遥测后以同工作量证据验证净收益；暂缓扩大 registry 结构。不要把累计操作计数当作同等数量的多余操作。

**结构重构重开条件：** A01 描述符决策的大范围重构、A04/A05 纹理扫描/owner 索引、A07 PSO LRU、A09 Present 视图、A08 测试调度暂不扩大。A03 仅重开已量化的 Present 前 Held Queue 排空、其真实 producer 和发布关键路径，不恢复全面队列重构；Descriptor/Compute 仅优化 §3.8 中实测热点。已有证据支持暂缓：60 帧演示根表/提交镜像扫描为零、纹理复查持锁约 91 ms / 207 s 且全匹配、预热后管线库 3640 命中/0 未命中、普通 Present 的 HDR overlay 创建为零。旧游戏中未开启 phase profile 的 0.00ms 不参与低成本判定；重新开启计时后，若实际路径有显著 CPU 自用时间、锁竞争或 GPU 供给间隙，可针对真实热点重开，而非恢复此前否决的整套架构改造。A08 仅在可量化的队头空槽出现时调整。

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

### 3.5 A06：物理记账与已确认无用资源回收

预算类已整体删除：不存在卡预算、容量上限、压力判据或准入拒绝。统一 maintenance 入口（`d3d12_xs/core/uma/uma_budget_trim.cpp`）仅回收已确认无用的资源——死/未映射 VA 绑定分离、越过 fence 宽限期后排空的 retired 资源、宿主提交告急时的空闲 staging 与内部池、设备重置/分配失败时的显式 purge。Kept 缓存无容量上限，不按大小裁剪；staging 无容量触发阈值。各池有不同资源类型、所有者及 fence，不能视为完全相同的实现，不做整体池合并。

量测（2026-12-10 完整路线 `verify_phaseprof_20261210_003`，416.76 秒，`phase_profile_enabled=1`，303 个真实 3D 帧）：末次 DXGI LOCAL 7090.0 MiB/预算 6170.1 MiB，治理目标 5784.5 MiB，超目标 1305.6 MiB；累计超目标 325976 ms（约 78%）、超预算 305833 ms（约 73%）。完整报告记录峰值 7265.6 MiB，card 未归因峰值 897.4 MiB、pc 未归因 679.4 MiB。maintenance 4141 次累计墙钟 24.10 秒、单次最大 263.908 ms；pollTrim 699 次/8578.1 MiB，stgTrim 974 次/5888.1 MiB，合计约 14.13 GiB 的累计回收计数，不是唯一物理释放量、实际重分配或 PCIe 流量。菜单稳定窗口每 Present 的维护为 5.05–13.57 ms，仍可能影响尾部。该轮次后预算治理已整体删除（上限与压力回收均不存在），本段数字仅作删除前基线证据，不再作为当前运行状态；不得将累计维护耗时除以 3D 帧数作为可消除耗时。上一轮 `_002` 的设备移除另按运行时证据核查。差额归因第一步（`_003` 台账提取）：`bar(poolMB=3.5, tagMB=0.5)` 与 `cardLagMB=0` 排除 GPU_UPLOAD 段归属假说（Pc 未归因 679.4 MiB 不能由 BAR 拆分解释）；源码确定的未挂牌保留类包括交换链后缓冲与 HDR 叠加层全屏纹理（`scarlett_present_impl.cpp` 无挂牌，经 `GetBuffer` 取得），512 MiB 标记缓冲优先走保留资源分支（`srv_backing_upload.cpp:943`，零提交页），驱动未拒绝时不进入任一段 DXGI 使用量，可排除为残差来源（其 kind 日志仅写调试输出，未进遥测）；纹理预上传非池化块存在池标签与手工记账双重计费的反向偏差。Card 残差在 720p 内部分辨率下远超交换链/HDR 叠加的静态上限（合计数十 MiB 量级），剩余候选为每堆步幅/视图地址表、升频内部资源与驱动侧分配，须以隔离测量（描述符堆槽字节、升频开关阶跃）定量前，不将差额归因于任一单一来源；预算类删除后 DXGI 使用量采样同步删除，如需复测该残差须另加只读遥测查询。

**现行策略：** 不存在预算所有者、容量上限或压力判据；不新增任何池管理所有者。各 pool 仅按自身契约报告已确认无用的物理容量（含未完成 fence 与 owner）。物理共享/alias 只按 allocation 身份记账；遵守下述观测时相与所有权合同。验收 UMA/离散/BAR、跨 owner、在途 replay、Signal 失败、设备关闭与显式 purge 路径。指标包括实际释放耗时与字节、回收后重分配字节、每池保留容量、GPU/CPU P95/P99 与 GPU 数据一致性。不同队列的 fence 时间线、copy/readback 方向、映射写入及 native heap 归属保持独立，不做整体池合并。

#### 物理记账及回收合同

以 `MaybeRunPresentSmoothVramMaintenance`、`PhysicalMemoryAccount` 和 `PlacedUmaTextureHeapPool` 为现行入口（预算类已删除）。P0 Root 扫池、P1 异步上传轮询、P2 流式重检与稀疏维护、P3 Kept 裁剪前观测、P4 裁剪后/Staging 前观测、P5 退休排空与 Staging 裁剪、P6 Staging 后 Internal L1 扫池按实际资源状态变更严格分段。M0/M1/M2/M3/M5/M6 实际释放或分配后必须重新采样相关字段；仅在同一 owner、同一不变读窗口共享判据。Staging 回收还可能扣减 Bind/Card（BAR slab、detile recycler），所以 P6 不得盲目复用 P4 的读数。现有锁耗时极低，暂不扩大账本快照去重或 DXGI 采样帧时相调整。

**剩余正确性与证据边界：**

- **Owner 与物理账本：** 四处生产全局读取已迁移至 `LiveHeapFreeBytesFor(device, account)`（`fe01490`；维护入口仅传账户，解析器三处传设备与账户）；`_003` 截面 `freeScopeMismatch=0`（全局汇总 604.4 MiB 与账户值相等，单账户下口径一致）。剩余：父堆打标与扩容/重检仍按主账户（primary account）单例解析，多解析器同设备场景的作用域可能系统性偏窄；Kept 汇总仍按单个 resolver 的量写入账户。补同设备两个 resolver、共享/独立账户的分配、回收、析构对照后再确认父堆按 (native device, physical account) 归属与 Kept 按 owner 汇总；Kept 无容量上限后误裁剪风险已消除，该项仅剩归属统计口径。
- **计费维度：** 分开逻辑绑定占用、实际物理 allocation ID/原生 heap 或 committed resource、DXGI LOCAL/NON_LOCAL 与宿主 commit、父堆容量及空闲区间。子放置对象与 alias 投影引用父 ID + offset/size，不重复物理计费；待门控的 retired/resting 区间、非空父堆的碎片及全空父堆分别观测，只有全空父堆可以直接退还驱动。BAR GPU_UPLOAD 必须与普通 GPU Bind/Card、UPLOAD/Pc 区分。记录 driver-used 高于账本的未归因量和账本高于 driver-used 的延迟/降级驻留量。
- **未挂牌分配与迁移峰值（H04/P08/H04b）：** 核对 `descriptor_shadow_pool.cpp::CreateMappedShaderTableBuffer` 的 t250/t251 映射表及 `scarlett_writable_buffer_initialization.cpp::CreateCpuUpload` 的迁移暂存是否持有物理 lease tag（现有入口未见直接挂牌）。分别测可写 backing 替换前新旧并存峰值、持续时间、真实消费者与 in-flight fence，区分 alias/standalone、空池、可复用碎片和外部持有。无真实预算压力及分配身份依据前不合并 backing。
- **回收节奏与复用：** 量测每池可释放字节、实际释放/等待成本、下一次重新分配字节与间隔、空转次数、重建成本、owner 峰值和 `overTargetMs`。Kept 与 Staging 均无容量上限：前者只分离死 VA，后者仅宿主提交告急时释放空闲池。不可跨不同 fence/映射/heap 归属强行合池。按真实 allocation ID、池、owner、类别记录 release 与后续 allocate/reuse 间隔，区分 fence 宽限回收、死 VA 分离与紧急 purge；用 P95/P99、实际重分配字节与 GPU 数据一致性验收，不得以牺牲画质或跳过 fence 宽限换取通过。

使用 `[pc_compat][physical_account]` 与 `[pc_compat][a06_maint_pass]` 的 `phaseReads`、`pollTrim`、`keptTrim`、`retDrain`、`stgTrim`、`intL1Trim` 与 `freeScopeMismatch`，结合 alias_pool 与 uma_material 统计。验证 UMA、离散无/有 ReBAR、跨 owner、在途 replay、Signal 失败与显式 purge；活跃资源及在途 recording/fence 资源不得提前释放，空闲池紧急回收必须有实际回执。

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
- **Descriptor/Compute 热路径：** 最新 `_003` 末次统计 `computeDispatches=1242924`、`compute=97.78073` 秒，Compute 子阶段 `udResolve=27.90052` 秒、`bindlessUma=11.00310` 秒、`matDirty=7.51016` 秒、`tblUma=7.07825` 秒、`uavShadow=6.25902` 秒、`uavRb=4.77566` 秒、`nativeRec=2.85784` 秒。全管线 `ud_resolve_prof` 的 setup=25.57271 秒、sync=69.58094 秒（mat=68.80613 秒、pend=47.31280 秒为其中不同嵌套口径）、popOther=20.32527 秒；不可与 Compute 专属 udResolve 或彼此相加。中途 ud_xray 记录 pending decode 36.6855 秒/1904146 次、SRV materialization 13.95783 秒；`pend_dec_gap` 的 postShd=17.24139 秒/418210 次，提示需区分 shadow 准备/同步与解码自身，不能将嵌套耗时全当独立热点。`uma_refresh_prof` tblScan=18.70075 秒、hash=8.94806 秒。末次累计 tblRebuild=2223428，lease alloc/release=2471458/2462183，descriptor pool 压力排空为零，不能直接归因容量不足。沿 `descriptor_tables.cpp`、`binding_root_tables.cpp`、`d3d12_xs_cmdlist_binding.cpp`、`translated_gfx_caches.cpp` 及 pending decode/shadow 消费者定位最大 self time；区分合法动态 CBV/RAW/lazy 更新、稳定表重复解析、发布和资源准备。优先一次解析多消费者、有效绑定事实共享、稳定范围复用及减少不必要的 COM/临时分配。Pending Decode 和物化重点核对解析键/实际内容代次、shadow reuse、真实上传与保活，禁止跨 VA/record/lease 误复用。旧版缓存命中率及本轮缺失的 planAttr 不作扩大缓存依据；所有优化保留实际 GPU 工作量。
- **GPU 供给与同步：** 核对 title CPU 生产命令速度、ready-list 至 native Execute 时延、提交后 GPU start、queue 空闲及真实等待目标。只有队列时间线证实存在可消除的 gap、重复等待或低效切分时才优化 batching/提交/依赖，保留资源级 producer fence、失败水位、in-flight/replay、外部不透明命令和完整性不足时的保守回退。GPU 自身耗时显著时按真实 pass 的 shader/带宽/状态成本独立定位；不将所有未活跃区间归为兼容层 CPU，不以取消等待或强行异步提交改善表面 FPS。

### 3.8.1 暂停菜单：优先处理 Held Queue、Bindless UMA 和 Prologue

`verify_phaseprof_20261210_003/input_timeline.json` 的 pause_menu_check/recovery 与 `telemetry_timeline.jsonl` 对齐，按不同 flush 的累计计数差计算。以下三个采样区间的 3D 帧增量均为零，实际 Present 仍推进（采样边界为 runner wall elapsed；时长取 telemetry_meta elapsed_s 差）；属于暂停/恢复附近的非 3D 菜单窗口，而非整条路线平均值。

| runner wall 窗口 | 遥测时长 / Present | FPS | Compute 次数/Present | Held Queue ms/Present | Compute ms/Present | Bindless UMA / UserData ms（Compute 内） | Prologue / 原生提交 / 维护 ms |
| --- | --- | ---: | ---: | ---: | ---: | --- | --- |
| 189.64–198.83 s | 10.13 s / 104 | 10.27 | 365 | 38.59 | 35.32 | 14.63 / 9.67 | 13.12 / 6.26 / 13.57 |
| 243.67–252.23 s | 8.41 s / 113 | 13.44 | 417 | 35.95 | 28.67 | 13.97 / 5.26 | 11.49 / 7.37 / 7.91 |
| 259.91–265.72 s | 6.08 s / 93 | 15.30 | 417 | 31.56 | 26.85 | 13.40 / 4.88 | 10.01 / 6.82 / 5.05 |

三个窗口的 Held Queue 调用增量均等于 Present 增量，录制错误增量为零；Native Compute 录制自身仅约 0.47–0.60 ms/Present。15.30 FPS 窗口的 65.38 ms 平均帧间隔内，Held 等待、Compute、Prologue 等来自不同线程/嵌套阶段，禁止直接求和或将其各自全部视为可节省成本。全程 `a03_submit_metrics.presentWaits held=919/80851.56ms`，其他 Present upload=18.88ms、asyncDrain=0.17ms、writeback=1.85ms 为累计独立计时；`frame_stats_3d_wait.pres_wait=0` 统计的是另一段路径，不能覆盖 Held 等待。`async_submit.enabled=0`，Held 仍存在，故不能简单归因可选异步提交。

**P0 — Held 依赖关键路径：** `core/queue_state/queue_exec_present.cpp::PresentX`（当前 1559–1566）等待 `HeldQueueHub::WaitForRetained(self)`，其实现见 `queue_async_sync.cpp:851–993`。计时包含等待生产者、retained packet 排空、可能的原生提交/资源准备及唤醒过程，尚需区分实际原因。复用现有 held/同步诊断，在同一 queue/list/packet/sequence 上记录 first blocked wait 类型、地址/比较值或 fence/value、producer 及其真实提交和完成时间、CPU writeback 发布、依赖已满足、worker 被唤醒/实际排空、Present 返回的时间，按菜单/3D 分类输出 p50/p95/p99、等待原因和尾部样本。分别确认同队列尾必须排序、其他 queue 已持有但与当前 Present 无关、producer GPU 未完成、CPU 发布晚到、ready 后排空过慢或唤醒遗漏。`WaitForRetained` 的 500ms `cv_.wait_until` 是上限等待切片，不是已证实的固定延迟；先测 notify/progress 和 ready-to-drain，不能盲目缩短轮询间隔或跳过真实等待。若出现已 ready 的固定迟滞，优先修复事件驱动推进与现有 ownership/queue 顺序；若成本来自 drain 内 Prologue，则优化实际准备，避免重复统计 Held 收益。保留原始 wait 语义、所有权及失败 Signal、队列保活、Reset/replay、timeout、真正 future producer 依赖，禁止无条件放行 Present、强行等待全设备或将异步提交开关当作修复。

**P1 — 菜单 Compute/Bindless/Prologue：** 先按 PSO/Shader plan、root/table、descriptor range 与 producer-consumer 划分 417 次 Dispatch，确定哪些是标题真正每帧要求的工作，哪些只是兼容层重复解析、扫描、同步和准备。Bindless UMA 在菜单为约 13.4–14.6 ms/Present，重点核对稳定绑定重复 scan、实际访问范围、变更来源、dirty 页与 GPU-owned alias，复用已经验证的访问事实；真实资源更新仍按原时点执行。UserData、Bindless 与 Prologue 分批改动：比较实际访问项、有效 registry peek、refresh/hash/upload、唯一 span、重复 prologue、native command list 数与 CPU 自用时间；只有在同一录制/身份/内容代次和消费者范围证明成立时合并，禁止因处于菜单就跳过标题 Dispatch、更新或 producer fence。对相同静止菜单连续采样，固定世界状态、菜单页、分辨率、FSR、画质、PSO 预热及版本；先用 phase profile 定位，再关闭高开销诊断作至少三次同条件 A/B。验收菜单帧间隔 P50/P95/P99、Held 关键链、Bindless/UD/Prologue self time、GPU 输出及真实工作量；建议先将稳定 15 FPS 段压至 50 ms 以下再向 33.3 ms 推进，仅作目标，不作收益承诺。

### 3.8.2 实际游玩：CPU 准备成本与 GPU 工作量分别处理

同一 `_003` 运行中，74.51–79.12 s 窗口 8 个 3D 帧/4.54 s（1.76 FPS，较轻场景），269.28–294.96 s 窗口 22 个 3D 帧/25.70 s（0.86 FPS，复杂场景）。均为纯 3D 计数增量，平均每帧原生 Compute 1947/4083 次、间接图形块 813/4282 次，Compute 计时 267.35/189.40 ms，Prologue 75.26/74.17 ms，Held 134.48/101.32 ms；两窗口均平均约 1 次录制失败/帧。另一个复杂窗口 315.51–344.73 s 为 24 帧/29.64 s（0.81 FPS），Held 平均 236.11 ms/帧。不同工作量的区间仅用于定位瓶颈；不能据此宣称性能回退或由某一优化提升。全程 Exec prep=24.66922 秒（mirrorSync=21.79650 秒）、nativeDriver=17.90141 秒、umaPrologue=29.60886 秒；累计 worker completion 79.98507 秒、COM Release 5.71580 秒为后台线程计时，不能当作主线程帧耗时。

优先修复录制失败，冻结无错误基线后分别捕获轻/重场景，按 pass/queue/真实 Dispatch 与执行块数归一化 CPU、GPU 成本。针对 Pending Descriptor Decode/Shadow、UserData 和 UMA Prologue 的高成本子路径做单变量优化；同时实测 GPU 时间戳与外部 GPU trace/驻留事件，识别复杂场景实际 GPU 执行成本、驱动调度间隙与压力换入，不把 `gpu_busy_pct=39.6` 的其余时间全部归为 CPU。已预热 PSO 末次 `load=3886 miss=0`，本轮不扩大 PSO LRU；流式 owner/纹理复查没有新热点证据前维持现有实现。

### 3.8.3 热路径过滤、范围证明与重复门控（基线 main@f257e56）

原则：Guest ABI 入口负责解码、必要的外部指针/范围安全，内部已验证对象消费同一证明，Host 转换负责目标 API 的表达限制；不得把内部容量、历史工作负载特征、快路径准入或后台工作预算当成 Guest 合法性。对已由上游同一不变量保证的条件直接收敛或改为 debug assert；对可能排除合法值的条件，保留原值、以 GDKX/实际 shader 依赖及 GPU oracle 修正语义。以下是本轮现役源码证据，非新增缓存或全局校验架构。

- **P0/P1 — 双重描述符修正与原始值丢失。** `core/device/device_fast_state.cpp:153–281,305–320,1266–1288,1341–1357,1374–1406` 中 SRV/UAV 前置 Clamp 与 RTV/DSV 的模板 Clamp 回调均有真实调用；它们先获取 planned/native desc、翻译格式并修正 mip、array、plane、cube 或 3D 范围，再进入 bridge。`descriptors/descriptor_writes.cpp:285,366,502,627`、`descriptor_shadow_pool.cpp:1768,1830` 又进入 Reconcile，`view_reconcile/desc_synthesis.h:30–99,480–845` 再修正相同类别的范围。尤其 SRV cube 首面超界时前层直接置 0，其他 first/mip 越界移至尾部；`RecordLazyShaderResourceView` 保存收到的 rawCopy（502–522），实际已经过前层改写，后续 backing/materialization 无法从该记录恢复原始请求。另有前层先翻译 Format，后层诊断 requestedFormat/原格式决策只能看收到的值。将 Guest 描述符完整保存，入口只做必要的安全捕获，统一由一处转换基于真实 native/projected desc 生成结果；保留 buffer/RAW/strided typed、空描述符、跨格式 backing、lazy 及 no-bridge fallback 的独立语义。不要仅凭同名 Clamp 就删后层，也不要放宽 Host 越界访问。验收同一 descriptor 的原始字节、最终 native desc、lazy 重建、Mip/Array/Plane/LOD、cube 非零 firstFace、3D、同 VA 多视图和 GPU readback；测 desc 查询、安全复制、锁与 CPU 成本。RTV/DSV 前置 helper 是模板实参，并非死代码。
- **P0 — 按纹理形状猜测必需同步。** `core/d3d12_xs_cmdlist_translated_gfx.cpp:779–904,1883–1890,2434–2439,4037–4053` 的 IsOffscreenTextureBakeDraw/FindDepthlessOffscreenBakeRtv 使用 DSV/MRT 数、2D/array/MSAA、UNORM 格式白名单、512/4096、方形/2 次幂/16:9 和表大小 <=64 判断是否额外刷新。相同实际 shader 资源依赖仅改变 RT 尺寸/格式或表长即可进入不同刷新路径；例如 64 与 65 槽、512 与 513 像素、正方形与非正方形。后者仅按 lastBakeFlushRtv/Heap 去重，期间同一 RT/heap 新写入或首次物化失败仍可能被该门控排除；它是优化/调度启发式，不能承担 producer/consumer 正确性。继续检查 `descriptors/descriptor_pending_commit.cpp:1107–1192,1269–1359`：全堆 bake 路径按 2/6 MiB、2048 次创建与 150/250ms 限额，表范围路径按 64 槽、16 次创建和 2ms 限额；预算可控制后台吞吐，却不证明实际被读取的槽已 ready。保留通用 MaterializeDirtyForVisibleHeap 等路径并逐一核对它们是否覆盖被排除项；不得直接删除刷新造成漏上传，亦不以取消所有限额导致全堆阻塞作为方案。以真实有效槽、descriptor 内容代次、backing readiness 与 producer fence 建立必需同步；仅后台预取受启发式和预算限制，去重须覆盖新写入和未完成工作。用同一 shader/输入切换 64/65 槽、RT 格式/大小、同 RT/heap 重写及跨预算边界，比较 GPU 输出、真实 pending 与 ready、首次错误 producer 和菜单/3D 帧耗；尚未建立其与当前人脸串用的因果关系。
- **P0/P1 — UMA 访问前缀硬上限。** `core/uma/uma_buffer_refresh.h:311–318` 的 UmaTableScanLimit 对 <=512 返回实际长度，513–1024 限 512，1025 以上反而限 256。 `core/binding/descriptor_table_scan.cpp:31–95` 可遍历全表，但 digest/UMA hint 限定前缀；`core/uma/uma_buffer_refresh_tables.cpp:477,1192–1239` 的摘要和通用路径共同消费该窗口，空 hint 可直接返回。表从 1024 扩展到 1025 时，原 256–511 槽从该 refresh 路径消失；同一合法资源的实际读取不应因无关表尾扩展改变同步。先核对 root indexed per-slot 准备（translated_gfx.cpp:2441–2525）、direct heap、提交 Prologue 等是否覆盖缺口；已证明范围仅可用于优化覆盖，不可将固定窗口当访问域。用普通表与动态/间接索引、slot 255/256/511/512/1023/1024、GPU/CPU ownership 和未登记到登记的真实读写 oracle；必要时以完整稀疏访问集、分块处理或保守依赖补足，避免盲目全表哈希和缓存扩容。
- **P2 — 根常量暂存的剩余边界。** 后置 destOffset 复查与 RTV 数量重复取小已删除（上游保证与 EffectivePlanRtvCount 上限使两者恒等价）；graphics wrapper 与 `scarlett_compute_binding.h:395–413` Stage 的参数/范围校验可通过单一 checked-copy/stage 入口收敛，不能取消栈复制和数组写入前的安全检查。Compute 的 `stagedConstantsDirty_` 只有 kMaxRootTables=64，而 title stage 支持 128 槽（`scarlett_compute_binding.h:520–521,688–692`），`compute_recording.cpp:484–493` 的 dirty 下标判断当前有意义，禁止按 128 槽成功推导 64 槽数组安全；分别验证 63/64/127、offset 63/64、零写入和错误录制。
- **P1/P2 — 重复门控的剩余检查范围。** Held Queue readiness/Present 等待与 Bindless/Prologue 仍按 §3.8.1 的真实链路优化；队列 flag、Barrier layout 白名单、query 类型与 root/indirect 参数必须对照本仓对应 GDKX 版本的枚举/bitmask、实际 ABI 宽度、合法 sentinel 与 Host 可表达语义逐条复核，允许有效的保留位/组合值只在 ABI 合同成立后处理，不能将未知语义统一吞掉。优先检查 `cmdlist_barriers_queries.cpp:1271,3328–3337`、`queue_async_sync.cpp:534,1512`、`queue_exec_present.cpp:2243,4822` 中相似掩码是否确属同一域。保留不同阶段的外部写入竞态、资源身份/代次、真实依赖、地址/整数溢出、SEH 及 fence/lease；内部同状态区间的重复条件可合并而非引入额外 guard cache。

清理验收：每项记录具体上游证明及实际消费者；纯等价分支删除使用边界单测及现有 Strict 回归，语义过滤修正另需 GDKX 合法值/实际 GPU 输出，热路径优化须同工作量 A/B。性能插桩只用于归因。仅保留仍开放的事项；验证完成后移出本文，不恢复历史否决路线。

### 3.9 执行顺序与停线条件

| 优先级 | 开发方向 | 准入与交付 |
| --- | --- | --- |
| P0（性能主线） | 暂停菜单 Held Queue | §3.8.1：先证明具体等待链与 ready-to-drain，修复可消除的等待/排空；不能删真实依赖。 |
| P0（并行正确性） | 脸部纹理串用 | 光照闪烁已由派发边界屏障顺序修复并实机复验（`ca7e0d8`）；脸部按首个错误 producer、原生绑定和 GPU 数据定位（多地址反查为首要候选，须运行时证据）；其余旧画面问题转同场景回归检查，若复现再专项处理。宽派发签名布局已修复，剩实际 shader 执行专项见独立文档。0x258 合法 BOOL 回归已修复（`bf79e5f`，实机 `rec_fail=0`）。 |
| P0/P1（并行正确性/清理） | 过窄过滤、重复描述符 Clamp 与 UMA 访问域 | §3.8.3：先证实实际合法访问、同步覆盖与原始描述符保真；按项删除重复判断，不移除必要安全边界。 |
| P1 | 菜单 Bindless UMA、UserData、Prologue | §3.8.1：固定 417 次派发等真实工作，逐项减重复解析、扫描及资源准备；独立 A/B。 |
| P1 | 3D Pending Decode/Shadow、Mirror Sync、Prologue、真实 GPU 执行 | §3.8.2：先无录制错误，再按轻/重固定场景的实际工作量及关键路径定位。 |
| P1 | A06 物理记账残余 | §3.5：owner 作用域、Kept 汇总口径、未挂牌分配与迁移峰值；预算治理已删除，不恢复上限或压力回收。 |
| P2（先验证） | R128 / 列表槽驱逐 / TLS、R140、R136、Page Directory | 流式段重新取得完整 planAttr，按实际工作集、证明成本、内存与正确性决定是否继续；无净收益不扩大缓存。 |
| P3（顺带清理） | 其他已否决结构方案与低风险冗余 | 仅确认等价/无消费后清理；不恢复整套重构，不以代码行数定目标。 |

主代理优先安排独立正确性、Held Queue、绑定热路径、显存与专项验收任务，避免把所有修复绑成不可归因的大批次。0x258 正确性修复已提交并取得无录制错误基线（`bf79e5f`，`_006` 实机 `rec_fail=0 close_fail=0`），再用同一暂停菜单做性能 A/B；之后迁移已证实优化至 3D。严格门禁、真实 GPU readback 和同场景像素回归是合入条件；在当前 Shader Pack 不具备真实宽派发能力时，不把独立宽派发候选的部署状态作为普通菜单优化的阻塞。

任一变更出现资源身份误复用、GPU byte/像素退化、真实 Draw/Dispatch 缺失、lease/Fence 失效、设备移除、正确性回退消失或基线不匹配，停止扩大并修复或回退候选。严格门禁采用 GPU/XMem/SDK 要求，构建、转译、预热合计不超过主机半核。关闭诊断插桩的 Release 至少三次同条件 A/B，以菜单/真实 3D 的 P50/P95/P99、实际 GPU 工作量与资源周转裁决；不以统计口径变化、单一命中率或估算 FPS 代替验收。D3D12 审计只维护现行三份（本文、运行时问题、宽派发），跨仓非 D3D12 边界由系统架构审计单独维护且不重复登记；已完成/否决条目移出正文，保留 Git 和仍可复核的原始证据。
