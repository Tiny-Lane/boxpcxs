# BoxPCXS 静态审计与历史验证记录（2026-12-06）

本报告保留早期静态审计、逐轮复核、模块覆盖台账及后续专项验证的历史证据。早期基线为 BoxPCXS `8cc39b7`、ViceBox `9eee53c`，后续各节以所记录的版本和工作区为准。源码行号属于各轮审计时点；合并后的旧文件引用已改为本报告内的章节链接。

**当前状态以 [开放问题清单](problem/README.md) 为准。** 本报告保留历史判定，不再作为现行任务清单；早期「开放」「关闭」「构建中」等字样仅描述对应轮次。

导航：[原始问题台账](#archive-readme) · [资源与内存](#archive-resource-identity-and-memory) · [描述符与管线](#archive-descriptors-and-pipelines) · [提交与同步](#archive-submission-and-synchronization) · [空间巡检](#archive-space-and-stale-files-20261206) · [模块链路图谱](#archive-chain-map-20261206) · [上午架构验证](#verification-20261206) · [实机渲染审计](RENDERING_AUDIT_20261205.md) · [内存归因](MEMORY_ATTRIBUTION_6B2078A_20261206.md)。



<a id="archive-readme"></a>
<!-- 历史原文件：problem\README.md -->

# 架构与性能问题台账

审计日期：2026-12-06。基线 BoxPCXS `8cc39b7`（其后 `e6ca4a1` bit21 放行、`a72912a` ARCH-04 批量、`4c09209` 诊断、`d7c824f` 计数器、`8cc39b7` 等待错误保持均已提交），ViceBox `9eee53c`（bit21 转译，运行时先行 9 秒）；GDKX 261000、LARP 本地参考。仅静态检查源码及 API/硬件规范与主代理构建日志，本台账不产生新的性能实测结论。引用行号对应审计时版本，后续使用函数名定位。问题编号稳定，独立于文档文件名。复核链见 [未提交变更复核](#archive-review-of-uncommitted-changes-20261206)、[ViceBox 复核](#archive-review-of-vicebox-changes-20261206)、[第十二轮关闭结论](#archive-review-of-pending-changes-r12-20261206)；目录清点见 [空间巡检](#archive-space-and-stale-files-20261206)。

## 开放问题

| ID | 优先级 | 问题 | 状态 | 详见 |
| --- | --- | --- | --- | --- |
| ARCH-01 | P0 | 同一客体物理内存产生独立可写 GPU backing | 结构性缺口；录制拒绝分支已确认 | [资源身份](#arch-01-p0-统一物理资源身份) |
| ARCH-02 | P0 | Alias 规划依赖全局 mapping/registry epoch | 同代快照已通过回归和实机调用验证；局部缓存失效仍开放 | [资源身份](#arch-02-p0-局部代次与并发一致性) |
| ARCH-03 | P1 | 无 WriteWatch 时每次提交全量扫描描述符 | 已确认条件路径 | [描述符](#arch-03-p1-描述符全堆扫描) |
| ARCH-04 | P1 | Compute 后重复 Alias Copy 与资源状态恢复 | 已确认条件路径 | [提交同步](#arch-04-p1-alias-copy-与屏障开销) |
| ARCH-05 | P1 | 上传队列依赖过宽及 Wait 错误被丢弃 | 错误传播已在未提交变更中实现；per-resource 粒度与 REV-01 至 REV-08 残留仍开放 | [提交同步](#arch-05-p1-上传依赖与错误传播) · [复核 REV-01–08](#archive-review-of-uncommitted-changes-20261206) |
| ARCH-06 | P1 | BarrierX 降级为 legacy ordering，阶段/layout 粒度受限 | 已确认；需能力分支及状态迁移 | [提交同步](#arch-06-p1-enhanced-barrier-语义) |
| ARCH-07 | P1 | 非对齐 Raw SRV/UAV 使用 Range Shadow | 已确认；ABI 迁移候选 | [描述符](#arch-07-p1-raw-view-偏移与-shadow) |
| ARCH-08 | P2 | PSO Demand 可阻塞录制线程 | 已确认等待路径 | [描述符](#arch-08-p2-pso-demand-阻塞) |
| ARCH-09 | P1 | GPU 热数据放置、镜像和 staging 预算的优化空间 | 现有能力策略应保留；性能归因待测 | [资源身份](#arch-09-p1-显存放置与预算) |
| ARCH-10 | P2 | Wave 目标与 shader/PSO ABI 的硬件适配边界 | 已有多种 lowering；跨硬件验收项 | [描述符](#arch-10-p2-wave-与硬件能力) |
| SPACE-01 | P2 | 多轮实测目录重复保留，约 21.8 GB 未清理 | 已确认；新包与验收运行使总量持续增长；等待主代理迁移证据后清理 | [空间巡检](#archive-space-and-stale-files-20261206) · [第七轮](#archive-review-of-pending-changes-r7-20261206) · [第十九轮](#archive-review-of-pending-changes-r19-20261206) |
| REV-01、04、06、07（主体）、08 | P1/P2 | 返回码覆写、身份核验混同、锁内回调、pending-raw 计数器、测试绝对计数 | 已关闭（`8cc39b7`、`d7c824f`，构建全测试通过；REV-01 更正见第十二轮） | [未提交变更复核](#archive-review-of-uncommitted-changes-20261206) · [第十二轮关闭结论](#archive-review-of-pending-changes-r12-20261206) |
| REV-02 | P1 | immediate 槽位失败恢复 | 已关闭（`244fcf6`：direct/copy ring 与 sync 三路径注入、保留计数断言，texture_layout 测试通过） |
| REV-03、05 | P1 | 提交热路径开销、快照失败粘性污染 | 仍开放（REV-05 注册表快照子路径已随 `244fcf6` 消除，其余快照站点与粘性语义不变；REV-03 实景计时待同版本长时运行） |
| VC-01–04 | P0–P2 | bit21 已知位放行、证明范围、消费端、字面量完备性 | 已关闭（`e6ca4a1` 03:17:25 先行，ViceBox `9eee53c` 03:17:34 在后；契约测试通过；README 范围已收窄） | [ViceBox 复核](#archive-review-of-vicebox-changes-20261206) · [第十二轮关闭结论](#archive-review-of-pending-changes-r12-20261206) |
| ARCH-04 分项 | P1 | 相邻 alias copy 合并与同对分组转换 | 分项已关闭（`a72912a`，Phase26 扩展通过）；根因见 ARCH-01 | [第四轮](#archive-review-of-pending-changes-r4-20261206) · [第五轮](#archive-review-of-pending-changes-r5-20261206) · [第十二轮](#archive-review-of-pending-changes-r12-20261206) |

P0：可能阻断正确录制或破坏一致性；P1：重要架构/性能或同步风险；P2：后续优化和兼容性。已确认表示能从源码证明路径存在；条件路径需其前提成立；风险和收益需要独立验证，禁止将静态复杂度当作实测 FPS。

## 改动顺序与依赖

1. ARCH-01/02：物理资源身份、局部代次、映射/退休契约。短期诊断和有限重试与长期统一 backing 分开。
2. ARCH-07：先迁移普通 raw buffer 的统一 view 偏移与 ABI；ARCH-04 随资源身份收敛，剩余必要 copy 合批。
3. ARCH-03：可靠脏页日志、增量发布和 descriptor fence 生命周期。
4. ARCH-05/06：共用资源依赖图；先完善错误传播，再按主机能力选择 barrier 后端，避免无关等待。
5. ARCH-09：统一放置/回收预算及 copy/readback 成本；ARCH-08/10：PSO 调度及 shader capability profiles。

## 与现行渲染审计关联

[RENDERING_AUDIT_20261205.md](RENDERING_AUDIT_20261205.md) 是画面及历史验收证据的来源。本台账只管理本轮架构问题，不重写其已解决项、不把现场现象重新归因为尚未验证的架构缺口。

| 现行审计 | 对应问题 |
| --- | --- |
| RND-08、09（raw SRV/UAV）、RND-12（延迟纹理） | ARCH-01、03、07 |
| RND-14、15、16、28（同步、回读、提交生命周期） | ARCH-02、04、05、06 |
| RND-21、22、23（提交、驻留、内存） | ARCH-03、04、05、09 |
| RND-07、24（PSO、Mesh）、RND-05（Wave/LDS） | ARCH-08、10 |
| RND-03、04、10、13、17–20、25–27 | 保留原有渲染正确性调查入口；不能仅凭本台账给出根因或宣布修复。 |

## 台账维护

修复必须记录提交 SHA、静态复核、适用 adapter/capability、对应回归与实测证据。状态变更后从本目录移至 `../solve/` 或更新明确的开放状态，保留原编号与互链；仅做日志细化、限流、fallback 或扩大重试次数不能关闭结构性问题。

本轮审计过程中检测到其他工作正在修改 Alias 规划、录制失败处理、测试和已有审计文档；本台账保留已提交基线观察，避免覆盖在途改动。后续读当前 HEAD/工作区重新判定状态。

全部外部资料见 [docs/references](../references/README.md)。


<a id="archive-resource-identity-and-memory"></a>
<!-- 历史原文件：problem\RESOURCE_IDENTITY_AND_MEMORY.md -->

# 资源身份、Alias 与内存架构

基线：BoxPCXS `6630621` / `0f6fa0c`。范围、状态和优先级见 [台账](#archive-readme)。

## ARCH-01 P0 统一物理资源身份

**状态：源码确认，根因架构尚需迁移。**

### 源码证据

- [PrepareComputeUavCrossAliasCopies](../../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp#L4050)：从 writer view 的可能写区间、registry 与 XMem 物理交集生成独立 backing 的传播计划；同一 native resource 的不同 shadow 回写重叠、不同 backing 的 writer 重叠或同一目标有不同来源时，返回 DXGI_ERROR_UNSUPPORTED。
- [ComputeUavCrossAlias 调用点](../../d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp#L1737)：未枚举的潜在 Buffer UAV 写入与可写 alias 目标冲突时同样拒绝；失败记录为录制错误。
- [PropagateSelectiveComputeUavCrossAliases](../../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp#L4228)：Dispatch 后复制到其它独立 backing，逐个转换状态与恢复。
- [XMemCompatQueryPhysicalAliases](../../xmem/xmem_compat.cpp#L1071)：现有物理范围查询可作为资源身份建立的基础。
- [资源创建](../../d3d12_xs/core/d3d12_xs_device_resources.cpp) 与 [地址注册](../../d3d12_xs/core/device/scarlett_resource_registry.cpp) 是 canonical identity 接入点。

### 原因与影响

Xbox 多个 VA 或 view 可指向相同物理字节，host 独立 Resource 却各有独立内容。Dispatch 内跨别名读取、原子和写入顺序不能通过事后整段 copy 重建；视图覆盖范围也不等于实际写入范围。当前拒绝歧义是正确的防护，但底层模型缺少等价表达。即使互不重叠，也会增加 allocation、复制、barrier 和生命周期管理。

### 目标设计

- 从 live physical span / section identity + mapping generation 建立 canonical GPU backing；guest VA、view offset、format、权限和生命周期作为投影，而不是决定 backing 身份。
- 优先支持相同活跃物理范围、兼容描述、offset=0 的普通 DEFAULT UAV buffer。再扩展部分重叠 buffer（统一 allocation 与 view offset）、raw/structured/typed view；纹理、AS、跨格式、稀疏资源独立设计兼容和继承规则。
- 同一 backing 上的重叠 view 维持客体合法的访问语义；禁止依靠 alias barrier 合并独立资源字节。若某些主机 view 表达不等价，保留受控 shadow 或显式拒绝，不能静默成功。
- 物理 remap 生成新版本，旧 GPU resource、descriptor、page-directory entry 按队列 fence 退休。避免在原生指令已录制后更换其 backing。
- 原有 CPU mirror/PFN、VA 注册 token、XMem 上传/回读、deferred materialization、t251/t252 等数据通路都必须经过统一身份契约，避免只修一个 Dispatch 入口。

参考：MS-01/02/03/06；GDK-01/02；[资料目录](../references/README.md)。

### 验收

同一物理范围 A/B 的 UAV 写入、SRV 读取、Copy、跨队列与同 Dispatch 合法依赖均正确；双 writer 非重叠字节、真实重叠 view、原子及不同 VA offset 的语义与客体一致；remap 时旧提交仍有效，新提交引用新 backing；明确未支持类型。比较 native resource 数、alias copy 次数/字节与 GPU 时间，禁止通过删除写入或绕过失败获得性能提升。

## ARCH-02 P0 局部代次与并发一致性

**状态：同代快照已通过源码回归和实机调用验证。局部缓存失效与退休契约仍开放。**

`df59f58` 在全局代次持续变化时改用一次 registry 读视图和 XMem 批量快照，实机累计 643 次回退，没有再记录代次重试耗尽。快路径缓存仍以全局代次索引，局部失效、录制至提交期间的 backing 版本和退休仍需 ARCH-01 收敛。 [验证记录](RENDERING_AUDIT_20261205.md#12-06-并发流送下的-alias-快照)

### 源码证据

- [BufferAliasScratch::Capture](../../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp#L2702)：物理查询失败、输出代次不符、容量变化均可能使采集失败。
- [CollectBufferAliasTargets](../../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp#L3077)：在 registry 查询、别名交集、排序/合并后检查全局 epoch。
- [PrepareComputeUavCrossAliasCopies](../../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp#L4073)：缓存基于 BufferMutationEpoch 与 MappingGeneration；最终全局 epoch 不同返回 E_FAIL（基线约 4211 行）。
- [XMemCompatQueryPhysicalAliases](../../xmem/xmem_compat.cpp#L1071)：共享 mapping/physical lock 下枚举活跃 physical view，再排序与合并；即使实际目标无关，全局映射更新也可使调用观察过期。

### 原因与影响

流送线程映射新地形时，会增加全局代次；另一录制线程对无关人物 buffer 的规划也可能失败。全局代次造成假冲突、缓存失效和锁/枚举重复。单纯扩大重试只会把压力移到热路径。

### 修复方向

短期区分 ERROR_RETRY、真实 query 错误、OOM、映射丢失和明确 unsupported；有界重试只针对可恢复竞争，重试前不能留下已提交的副作用。长期采用 per-physical-span 或 per-resource generation、range subscription、不可变 alias snapshot；全局 epoch 只用于粗筛，变化后复核相关映射和注册 token。建立 snapshot → planning → recording → fence retention 的一致生命周期。对 overlapping alias 无序访问仍依 ARCH-01 处理。

### 验收

并发映射/解除无关区间时，稳定资源的录制不因无关 epoch 被拒绝；相关 remap 被检测；旧资源/注册代次保活至 fence；不增加全局锁覆盖 GPU/CPU 等待；记录重试次数、重试时长、物理查询数与缓存失效率。

## ARCH-09 P1 显存放置与预算

**状态：优化与归因事项。现有 placement 框架已经按能力选择路径，本轮未证明默认放置整体错误。**

### 源码证据与对照

- [scarlett_memory_domains.cpp](../../d3d12_xs/memory/scarlett_memory_domains.cpp#L770)：UMA、WB/WC、GPU_UPLOAD、DEFAULT L1、staging/readback 与压力策略已存在。
- [GPU_UPLOAD 策略](../../d3d12_xs/memory/scarlett_upload_policy.h)、[VRAM 预算](../../d3d12_xs/scarlett_vram_budget.h)、[Arena residency](../../d3d12_xs/memory/scarlett_arena_residency.cpp)。
- LARP-02 的 shadow.rs 使用 local VRAM 放置大型热数据、CPU staging dirty range、GPU 侧比较与选择性回读。其固定阈值与额外 before twin 不是本项目通用最优策略。
- MS-10、NV-03、AMD-01：独显 CPU system memory 的 GPU 随机读取及 CPU 读取 GPU_UPLOAD 都可能因 PCIe 增加成本。

### 设计与验收

保持现有 feature query 与统一 placement 入口；按 GPU 热读/写频率、CPU 可读性、更新频率和实际 budget 分类，而非仅按尺寸/品牌。GPU-only/热 UAV 优先 DEFAULT L1；CPU 单向写入的动态资源在支持与预算合适时 GPU_UPLOAD；CPU 双向逻辑应使用 WB staging 与按需 READBACK；UMA 根据 CacheCoherentUMA 与访问模式选择。合并 PFN/物理资源镜像；分别核算 canonical、shadow、staging、readback、临时峰值及在途 fence-retained bytes。对 CPU private commit、working set、DXGI local/nonlocal budget 分开归因。后续用相同工作负载检查 residency、PCIe 读写和 GPU/CPU 时间；不能以历史显存数值推断当前版本的泄漏。

参考：[GPU 厂商指南](../references/GPU_VENDOR_GUIDES.md)、[GDKX/LARP](../references/GDKX_AND_LARP.md)。


<a id="archive-descriptors-and-pipelines"></a>
<!-- 历史原文件：problem\DESCRIPTORS_AND_PIPELINES.md -->

# 描述符、Shader 与 PSO 问题

基线 BoxPCXS `6630621` / `0f6fa0c`，ViceBox `2d4f673`。见 [台账](#archive-readme)。

## ARCH-03 P1 描述符全堆扫描

**状态：源码确认条件路径。**

[Execute 提交入口](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L2294) 每次同步 placed mirrored heap；[SyncPlacedMirroredHeaps](../../d3d12_xs/descriptors/descriptor_tables.cpp#L3282) 遍历可见 heap，刷新 title CBV、VA rebind dirty slot、pending raw 与 deferred textures。[无 WriteWatch 分支](../../d3d12_xs/descriptors/descriptor_tables.cpp#L3663) 令 scanSlots=directSlots，全量读取或计算 rolling page hash；AVX2 与签名缓存减少逐 slot materialization，但扫描复杂度仍与 heap 容量和提交次数相关。

假设 100 万 slot、32 B/token、每帧 200 次提交且每次走全扫描，理论读取量 6.4 GB/frame；30 FPS 时 192 GB/s。这仅是上界式工作量示例，未测量真实 heap 容量、缓存命中、访问字节或帧率。

### 修复方向

在 XMem/descriptor mirror 建立可靠的脏页或写入日志，覆盖 raw memcpy、重绑定、streaming/remap、dirty journal reset、API 更新与多个 VA 写同一物理页。仅对修改的页和受影响 slot 做签名/实体化；对确实不可追踪内存保留保守扫描。不能通过按帧限速跳过 GPU 即将使用的 buffer/descriptor；deferred texture budget 与必需描述符发布分离。结合 heap binding identity、slot generation、fence lease 与主机 binding tier 保证在途 descriptor 不被非法覆写。注意 GPU_UPLOAD/WC CPU 读取风险，应在 CPU shadow 中读比较数据。

验收：CPU memcpy 改 descriptor 后下一次消费看到新值；未写页面不反复扫描；跨页、部分 slot、多线程、remap、raw/typed、sampler、heap switch、GPU 在途生命周期正确。采集扫描/脏页/写入/创建/重绑次数、锁等待和每次提交 CPU 时间。优化不扩大 stale/placeholder 可见性问题。

参考 MS-07/08/09/14、NV-02/03。

## ARCH-07 P1 Raw View 偏移与 Shadow

**状态：源码确认；迁移涉及 Runtime 与 Victory Shader Pack ABI。**

[descriptor_raw_views.cpp](../../d3d12_xs/descriptors/descriptor_raw_views.cpp#L290) 与 [descriptor_shadow_pool.cpp](../../d3d12_xs/descriptors/descriptor_shadow_pool.cpp) 存在针对非 16 字节对齐 raw view 的 range shadow 路径；[direct_bindless_shadow_sync.h](../../d3d12_xs/core/translated_gfx/direct_bindless_shadow_sync.h#L464) 同步只读 shadow；[uav_shadow_copy.h](../../d3d12_xs/core/binding/uav_shadow_copy.h#L99) 记录 source/shadow CopyBufferRegion。当前 view 可能在录制后、提交时 late materialization，更换 backing 会使旧录制 copy 与新描述符不匹配。

LARP-01 的 raw_window 参考设计：以原始 buffer 为 backing，host raw view 从 16 B 边界开始，保留 0/4/8/12 B shift，shader 的 byte offset 加上 shift 并报告正确的客体逻辑长度。相对于 shadow，减少分配、copy、回写和版本协调。

### 修复方向

统一 guest byte range 与 host view metadata；对应 t251/t252、slot shift table、直接 heap、动态 descriptor table、root descriptor、raw/structured lowering、GetDimensions、bounds、原子与写操作逐一核对。增加 ABI 版本，拒绝旧 PCSH 与新 Runtime 错配。只在能够保留所有访问语义的路径消除 shadow；typed 格式、纹理、AS 等不能简单套用。由 ARCH-01 确保相同物理字节使用同一 backing。

验收：0/4/8/12 字节偏移、首尾边界、越界、structured stride、原子、多 view 重叠、动态索引、延迟 materialization 与 remap；GPU 读回、实际 shader 结果和资源地址一致。对照 shadow bytes、copy count 与 shader metadata 开销，验证旧 pack 拒绝行为。

参考 GDKX/LARP 对照 LARP-01；MS-01、MS-08、NV-02。

## ARCH-08 P2 PSO Demand 阻塞

**状态：源码确认等待机制，实际耗时随命中情况变化。**

[translated_pso_scheduler.cpp:1791](../../d3d12_xs/translated/translated_pso_scheduler.cpp#L1791) 及 [2848–2867](../../d3d12_xs/translated/translated_pso_scheduler.cpp#L2848) 存在 demand job 等待与 condition_variable::wait_for()。异步 worker 本身保留，冷 miss 仍可能让录制线程串行等待。已有 [pipeline library](../../d3d12_xs/translated/translated_pipeline_library.cpp) 及 [shader cache](../../d3d12_xs/scarlett_translated_shader_cache.h)。

建议提前发现并聚合 PSO 需求、去重编译 job、优先实际需要的 pipeline；规范化完整 PSO key（避免 padding、pointer 或不相关字段干扰）。PCSH key 覆盖源程序、转译器、wave/feature、绑定 ABI；native PSO library 另含 adapter/driver/runtime/root/完整 PSO state。Pending/Ready/Failed/Unsupported 明确区分。若要延迟录制/提交，必须保持命令顺序和快照；不能未编译就省略 Draw/Dispatch、伪造成功或无限阻塞。保持现有预热、持久缓存、受控资源预算与错误传播。

验收：冷启动、热启动、多个线程同时请求同一 PSO、不同状态 key、driver/adapter 切换、无效缓存、编译失败；无丢绘制；统计 compile/wait/miss 时间与关键线程停顿。

参考 MS-12/13。与现行审计 RND-07/24 对照。

## ARCH-10 P2 Wave 与硬件能力

**状态：现有多种 lowering 已实现；跨硬件正确性与性能是后续验收，非一项已证明的新增缺陷。**

ViceBox 的 `tools/shader_cache_transcoder/crates/victory-shader/src/emit/lower.rs:1230–1458` 在目标最大 Wave32 的条件下选择配对、LDS 交换或适用半波执行，并控制 WaveSize；`emit/fold.rs`、`emit/idiom.rs` 是优化/证明入口。已有修复包括 Gather border、Wave64 lane mask。NVIDIA RTX 通常为 Wave32，AMD RDNA 在能力允许时可用 Wave64 或 Wave32；Xbox shader 原始 Wave 语义必须保持。

使用实际 WaveOps、WaveLaneCountMin/Max、Shader Model、Mesh/DXR、typed atomic、binding tier 与 pack ABI 构建 Host capability profile；不能仅按厂商选择。Wave64→Wave32 只在严格保持 EXEC/VCC、ballot、lane mask、跨半波数据流、分支/barrier、LDS 与原子语义时执行；原生 Wave64 在适用 AMD 目标上优先考虑。跨半波通过 LDS 交换可能增加资源占用，只有测量才能判断最优。保留现有已验证 lowering，避免再造转译器。

验收：RTX、AMD RDNA 与支持的 UMA 目标的 capability 检查；动态 lane、上下半波、分歧、跨波 LDS、同步、Mesh 与真实 shader 输入输出；不同 pack 不能错配；比较 VGPR/LDS/occupancy、GPU 时间及 shader correctness，禁止任意修改 workgroup 或原始 shader 行为。

参考 MS-11、AMD-01、NV-04。


<a id="archive-submission-and-synchronization"></a>
<!-- 历史原文件：problem\SUBMISSION_AND_SYNCHRONIZATION.md -->

# 命令提交、队列与同步问题

基线：BoxPCXS `6630621` / `0f6fa0c`。见 [台账](#archive-readme)。

## ARCH-04 P1 Alias Copy 与屏障开销

**状态：源码确认条件路径。**

[PropagateSelectiveComputeUavCrossAliases](../../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp#L4228) 对 copies 循环：必要时给源 UAV barrier，准备 COPY_SOURCE/COPY_DEST transition，PreSync，CopyBufferRegion，再恢复状态并标记目标 GPU written range。[调用处](../../d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp#L1966) 在 Compute 之后。多个 alias 目标可产生多轮 transition/restore；可能写入的整段 view 也可能比实际 dirty range 大。

短期在不影响可见性、copy 方向和相互依赖的条件下，合并相邻范围与同 source/destination transition；避免多个 copy 间反复恢复同一资源。必要时按 producer/consumer 建立延迟更新，不能把同 Dispatch 依赖推迟到提交阶段。长期通过 ARCH-01 消除普通 alias 的 copy，通过 ARCH-07 消除普通 raw view shadow copy。

验收：对有真实 GPU 写入的 alias 读取、部分范围和多个目标覆盖一致性；提交前后的资源状态与 queue class 合法；统计每帧 barrier、copy 次数/字节、GPU 等待，不能仅凭减少 API 次数认定性能收益。

参考 MS-01/03/06、NV-01、AMD-01。

## ARCH-05 P1 上传依赖与错误传播

**状态：源码确认。2026-12-06 补充：工作区未提交变更已实现 Wait 错误逐级传播、显式目标等待的 `S_FALSE` 区分、`QueueGpuWaitForResource` 调用点错误处理与原始指针同步缓存删除，方向与首要修复项一致；detile 返回码覆写、immediate 槽位恢复、每次提交全量等待的开销、身份核验失败放行、快照分配失败的粘性污染等问题见 [复核 REV-01–08](#archive-review-of-uncommitted-changes-20261206)。按资源粒度等待未实现，本条目不关闭。**

- [WaitPendingAsyncUploadsOnQueue](../../d3d12_xs/uma_upload/uma_upload_recorder.h#L330)：先等待 tile pool 最新进度，再遍历活动 uploader，并调用其 SyncPendingImmediateUploadsOnQueue。
- [SyncPendingImmediateUploadsOnQueue](../../d3d12_xs/uma_upload/uma_upload_recorder.h#L364)：获取 latestDirect/latestCopy fence，确认同一 device 与不同 queue 后，等待尚未完成的 latest fence；部分 Queue::Wait HRESULT 直接丢弃。
- [提交入口](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L2338)：有按 queue/uploader epoch 去重的缓存，但等待仍以 uploader 全局进度为粒度；另有约 1319 行的等待调用。

全局 latest fence 是保守正确性路径，但消费资源 A 的图形列表可能必须等待无关资源 B 的上传。GPU queue wait 与 CPU 阻塞不同；主要风险是扩大 GPU 串行依赖、降低 Copy 与 Graphics/Compute 的重叠能力。忽略 Wait 失败则可能继续提交未建立真实依赖的列表。

### 修复方向

- 首先传播 tile wait / uploader wait 的 HRESULT，明确失败状态、取消提交与 guest fence 行为；保留跨设备校验和同队列快速路径。
- 对 canonical backing、texture subresource、tile mapping 等记录 producer queue + fence value + range/version；提交时按实际读取/写入集合计算各队列的最小必要等待，同一 timeline 取必要值的最大值。
- 动态 bindless 访问范围未知时保守等待其可能访问集合，禁止假设不存在依赖。资源/描述符 late materialization 后复核依赖集合。
- 消费队列等待成功后才更新 cache；避免以可重用 raw pointer 作为永久 queue identity。

验收：复制队列先上传 A 后上传独立 B，Graphics 消费 A 可只等待 A 的完成值；访问 B 时保持正确同步；同资源跨队列写后读、写后写正确；注入 wait 失败时阻止成功发布；队列销毁重建、tile map 和异步上传同时存在时不错误命中等待缓存。比较 timeline overlap 与真实等待范围。

参考 MS-06、NV-04、AMD-01。

## ARCH-06 P1 Enhanced Barrier 语义

**状态：源码确认。原审计口头表述修正见下。**

- [CheckFeatureSupport](../../d3d12_xs/core/d3d12_xs_device.cpp#L2003) 将 title EnhancedBarriersSupported 强制为 FALSE。
- [BarrierX](../../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp#L2147) 明确采用 legacy state model；约 2489–2580 行将部分 Buffer barrier 转成 targeted/global UAV barrier，并使用 fallback ordering，精确 Sync/Access 信息未转发到原生 Enhanced API。纹理路径存在 layout → legacy state 转换。
- GDK-01/02/03：本机 GDKX 261000 gen9 d3d12_xs.h 的相应结构与 Xbox cache/decompression action。不能只根据结构字段判断 Xbox 支持的全部语义。

**规范边界：** PC 的 D3D12_BUFFER_BARRIER Offset 必须为 0，Size 必须为 UINT64_MAX 或 buffer 大小（MS-04/05）。因此此前提及的 Offset/Size 粒度应改为：在客体依赖跟踪中保留并核对该范围，实际发出的 PC Buffer Barrier 按整个资源约束；不能承诺原生子范围 barrier。主要优化空间是执行阶段、access scope、纹理 subresource/layout、合批及 split ordering。

### 修复方向

内部统一 Guest sync/access/layout/subresource/alias/backing 状态；legacy 与 enhanced 后端按能力映射。host 查询 OPTIONS12、CommandList7 及运行时能力；与旧路径交接遵循规范，不直接混用不兼容的状态。处理 texture discard、split、COMMON promotion/decay、copy queue、UAV ordering、alias activation。需要保守化的客体语义记录原因，涉及多个物理 backing 的 barrier 通过统一 identity 解析全部实际资源。

验收：独立 subresource 并行、UAV→SRV、Copy→Compute→Graphics、跨队列、alias、split、discard 与 legacy fallback 的合法路径得到正确内容；Debug Layer/GPU-based validation 无新增错误；支持与不支持 Enhanced Barriers 的 adapter 均正确；记录全局 barrier 数、精确阶段数、transition 冗余与 GPU 等待成本。

参考 MS-03/04/05/06、NV-01、AMD-01、GDK-01/02。


<a id="archive-space-and-stale-files-20261206"></a>
<!-- 历史原文件：problem\SPACE_AND_STALE_FILES_20261206.md -->

# 空间与残留文件巡检（2026-12-06）

方法：静态清点各工程根目录、构建目录与缓存目录的文件数与容量，并以 `git ls-files` 与 `git check-ignore` 核对纳入版本控制情况。本轮仅记录，不删除任何文件。以下目录均为 gitignore 覆盖且无跟踪文件，不污染仓库，仅占用本机磁盘。主要问题是多轮实测目录重复保留完整运行副本。

## 清点结果

| 路径 | 文件数 | 容量 | 性质 |
| --- | ---: | ---: | --- |
| `vicebox/cache` | 14,469 | 14,403 MB | 三轮带日期审计运行目录：`wave32-audit-20261205` 9,407 MB、`wall-floor-1206-004154` 3,291 MB、`render-fix-20261205-235416` 1,705 MB |
| `vicebox/runner/build` | 19,028 | 5,489 MB | 十二个以上带日期运行目录，每目录约 109–2,334 个文件 |
| `vicebox/runner/work` | 119 | 123 MB | 运行工作目录 |
| `boxpcxs/cache/bcpack_v3` | 2 | 526 MB | 着色器包缓存，2026-12-05 生成，属现行运行数据，保留 |
| 各模块 `build/` 与 `d3d12_xs/build_ninja` | — | 合计约数百 MB 至数 GB | 增量构建产物，多模块各一份，属常规保留，无需清理运行依据除外 |
| `boxpcxs-runner` 下 `__pycache__` | 5 目录 | 忽略不计 | Python 字节码残留，可随任意时刻清理 |

## 具体问题

1. `vicebox/runner/build` 内多个日期目录容量完全相同（122.9 MB 共四处，128.9 MB 共两处，243.5 MB 共两处），表明每轮运行复制了完整的存档副本与 PSO 目录，且历史轮次未删除。是否为逐字节相同副本未经哈希核对，本轮仅按容量与文件数判定为重复保留候选。
2. `vicebox/cache` 三个日期目录被 `RENDERING_AUDIT_20261205.md` 以相对链接引用为实测证据。直接删除将使现行审计链接失效。清理前须先把仍被引用的证据迁移至保留目录并更新链接，或生成证据清单后删除原始运行副本。同类问题在巡检期间出现后已恢复：`docs/audit/HISTORICAL_AUDITS_20261203-05.zip` 曾被删除，而 `RENDERING_AUDIT_20261205.md` 仍有七处以相对链接引用该文件；本轮复验证实该文件已恢复存在且工作区无删除差异，本子项关闭。
3. 两处缓存根内存在嵌套的 `cache` 子目录（每轮运行各一份 PSO 与着色器缓存），与 `boxpcxs/cache/bcpack_v3` 的现行包并存。旧轮次包是否仍可由现行转译器生成未经核对，按过期 PSO 与着色器文件候选记录，删除前须核对现行审计引用的包摘要。
4. `boxpcxs/docs/audit/problem/` 与 `boxpcxs/docs/references/` 为未跟踪目录，属在途审计与参考文档而非残留，等待主代理提交后转为跟踪文件，不得按残留清理。
5. 未发现工程根目录的 temp 命名的残留目录；`参考` 目录为本地官方参考副本，不在本轮清理范围。

## 建议清理顺序（由主代理执行，审计不删除）

1. 先对 `vicebox/runner/build` 各日期目录做哈希清单比对，确认逐字节重复后仅保留被现行审计引用的轮次，其余整目录删除，预计可释放约 5 GB。
2. `vicebox/cache` 迁移证据后删除已裁定结束的轮次运行副本，但保留证据文件与摘要，预计可释放约 10 GB 量级。
3. 清除 `__pycache__` 五处。
4. 各模块 `build/` 目录为增量构建所需，不建议清理；磁盘受限时删除旧构建目录前，先由主代理确认对应源文件清单。

## 与其他条目关系

本文件对应台账 SPACE-01。清理完成由主代理在台账登记删除目录与释放容量后关闭。


<a id="archive-review-of-uncommitted-changes-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_UNCOMMITTED_CHANGES_20261206.md -->

# 未提交变更静态复核（2026-12-06）

基线：BoxPCXS HEAD `190eecf`，工作区未提交变更 17 个源文件与测试文件。复核范围为该组变更的完整差异。方法：逐文件静态审查差异与调用关系，对照 [台账](#archive-readme) ARCH-05 与微软 D3D12 文档。未构建、未运行。复核期间主代理将其中计数器判定分项提交为 `e320f46`，内容与复核时工作区一致，行号以函数名为准。

## 变更方向正确的部分

以下结论由源码直接确认，不再重复列为问题：

1. 等待错误传播链基本贯通：`WaitPendingAsyncUploadsOnQueue`、`SyncPendingImmediateUploadsOnQueue`、中性灰上传的 `QueueGpuWaitLatest`、两种纹理上传器的 `QueueGpuWait`、tile pool 的 `QueueGpuWaitLatest`/`QueueGpuWaitForResource` 以及辅助等待回调签名均由 `void` 改为 `HRESULT` 并逐级返回；`ExecuteCommandListsImmediate` 与 `PresentXImmediate` 在等待失败时记录队列依赖失败且不执行提交，符合 ARCH-05 首要修复方向。微软文档确认 `ID3D12CommandQueue::Wait` 返回 `HRESULT` 并立即返回，等待在 GPU 侧排队执行，因此传播该返回值是建立真实依赖的必要条件。
2. `EnsureCrossQueueOrderingBeforeSubmit` 对显式目标值的等待正确区分 `FAILED` 与非 `S_OK` 的 `S_FALSE`，避免把未就绪状态当作已建立依赖。
3. 结构化 UAV 计数器判定由“`StructureByteStride != 0` 即视为可能有计数器”改为依据镜像记录的 `counter`/`counterLazyHandle`。`InspectCpuMirrorUav`（`descriptor_mirror_stores.cpp:2195-2211`）在无记录时保守置真，镜像键生成包含计数器身份（`descriptor_mirror_stores.cpp:1658`），新增回归覆盖无计数器与有计数器两种创建。精确判定与 D3D12 计数器仅由创建参数决定的语义一致。
4. `ExecuteCommandListsImmediate` 删除 8 槽原始指针键控的上传同步缓存。该缓存以队列裸指针为永久身份且无销毁失效，在队列销毁重建后可能误命中，删除是正确的。代价见 REV-03。
5. `RegisterAuxiliaryQueueWait` 改为返回旧值，测试可恢复原回调，接口更完整。

## REV-01 Detile 依赖等待返回码

位置：`d3d12_xs/compute/rdna2_detile_cs.cpp`，`SubmitBatch`，约 1980–2034 行。

复核：槽位搜索循环及逐资源等待循环已经结束，设置 `result = hr` 后的 `break` 直接退出 `for (;;)`。因此该路径保留了原始 HRESULT。已将 `E_UNEXPECTED` 检查移入无空闲槽的分支，明确它只报告无法取得退役 fence 的情况。

回归：在实际 Detile ring 入口注入辅助等待失败，检查原始 HRESULT、依赖失败标志、零返回 fence 及执行计数无增量。之后用原有饱和与恢复序列验证槽位仍可提交。用例已加入，待统一运行。

## REV-02 等待失败后的槽位重用

位置：`d3d12_xs/uma_upload/uma_upload_recorder.h`，`ExecuteImmediateLocked` 内 `submitOnRing` 约 778–783 行与同步路径约 849–856 行。

复核：依赖等待位于成功 `Close()` 之后、`ExecuteCommandLists` 之前。选槽时旧命令已经退役或该槽从未提交。等待失败后，分配器没有本次在途工作，列表也已结束录制，下次按原顺序重置分配器与列表符合 API 契约。[CommandAllocator::Reset](https://learn.microsoft.com/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset) · [GraphicsCommandList::Reset](https://learn.microsoft.com/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-reset)

处理：保留已有槽位重用。只有已经提交而 `Signal` 失败时才需要保活 staging 和目标资源。现有上传拒绝用例覆盖适配器选中的 immediate 路径，新增 Detile 用例覆盖其独立 ring。立即上传的 Copy ring、Direct ring 和同步路径各自单独强制命中的覆盖仍待补充。

## REV-03 P1 提交热路径新增每次执行的全量等待与互斥量开销，旧缓存删除后无替代快路径

位置：`d3d12_xs/core/queue_state/queue_exec_present.cpp`，`ExecuteCommandListsImmediate` 约 2346–2362 行、`PresentXImmediate` 约 1318–1327 行。

原因：旧代码在单 uploader 且上传代次未变化时依据 8 槽缓存略去等待。新代码每次 `ExecuteCommandListsImmediate` 只要当前结果成功即取 `publicationSubmitMutex` 并调用 `WaitPendingAsyncUploadsOnQueue`，后者依次执行 tile pool 等待、注册表快照（互斥量与逐项 `weak_ptr::lock()`）、两种 translated 上传器的槽位快照与逐项 fence 检查。删除旧缓存对正确性为必要（REV 方向正确部分第 4 条），但未提供替代的低开销判定。

影响：按现行审计遥测（210 秒约 3 万次提交），每次提交新增的 CPU 工作未经测量。静态无法判定回退幅度；`asyncWaitTicks` 分项已改为每次提交计量，上层可在复测中直接读取。需要主代理以分项计时实测确认，不得以 API 次数减少推断收益。

状态：等待受控实测。先测量相同场景与提交数量下的 `asyncWaitTicks`、提交 CPU 时长和帧时间，再决定是否引入新的等待缓存。按资源与 fence 精确最小化等待仍归 ARCH-05。

## REV-04 P2 身份核验失败与已证实异设备使用同一放行结果

位置：`uma_upload_recorder.h` `SyncPendingImmediateUploadsOnQueue`；`rdna2_detile_cs.cpp` 与 `uma_texture_ahead.cpp` 的 `QueueGpuWait`；`uma_reserved_tile_pool.h` `QueueGpuWaitForFence`；`srv_backing_upload.cpp` `NeutralGrayUploadCtx::QueueGpuWaitIfPending`。

原因：已证实为不同设备时不等待其他设备的 uploader 或 fence 属按设备过滤，语义正确。但同一放行结果也用于身份无法核验的情形：`SyncPendingImmediateUploadsOnQueue` 中 `consumerDevice.As()` 或 `device_.As()` 失败返回 `S_OK`；两种 `QueueGpuWait` 在显式目标为 0 且身份不符时返回 `S_FALSE`，而 `TranslatedWaitPendingOnQueue` 仅以 `FAILED` 判定，`S_FALSE` 被当作已处理；`QueueGpuWaitForFence` 身份不符返回 `S_OK`。

影响：当前生产路径“一设备一上下文”的前提下风险低；但“无法证明无依赖”与“已证实无依赖”不可区分，后续若引入多设备或身份解析变化将静默放行。

修复：等待链统一使用 `CheckFenceDeviceIdentity`。实际身份相同返回 `S_OK`，已证实异设备返回 `S_FALSE`，查询错误保留原始 HRESULT。面向全局上传器的扫描跳过已证实异设备，translated 上传器指定 fence 时拒绝异设备。Tile 状态查找也传播持有待完成工作时遇到的身份查询错误。多设备与 QI 故障回归仍待补充。

## REV-05 P2 快照分配失败经粘性队列失败状态永久化

位置：`uma_upload_recorder.h` `WaitPendingAsyncUploadsOnQueue` 第 352 行的 `E_OUTOFMEMORY`；`core/queue_state/queue_async_sync.cpp` `RecordQueueDependencyFailure` 407–417 行。

原因：溢出数组分配失败返回 `E_OUTOFMEMORY`。提交入口保留首个失败，当前实现没有队列上的失败重置点。

处理：保留失败状态。`ExecuteCommandLists` 的调用者不接收 HRESULT。即使下一次快照成功，之前丢弃的批次仍未执行。后续允许 `Signal` 会让依赖 guest fence 的调用方误认被丢弃的工作已完成。若增加恢复能力，需要先保证原批次按顺序重试，或通过有返回值的接口明确交付失败状态。[ExecuteCommandLists](https://learn.microsoft.com/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-executecommandlists) · [Signal](https://learn.microsoft.com/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-signal)

## REV-06 P2 publicationSubmitMutex 内分发完成回调，接口未声明不可重入约束

位置：`queue_exec_present.cpp` 2349 行与 1320 行取得 `LockSubmission` 后调用等待；等待内部 `TranslatedWaitPendingOnQueue` 调用 `PollCompleted()` 并分发完成回调（`uma_texture_ahead.cpp:2619-2624`）。

原路径的两个完成回调仅更新遥测计数。`CompletionCallback` 仍允许其他调用方传入回调。如果回调在持有 `publicationSubmitMutex` 时再次提交到同一队列，会在同一线程尝试获取该锁。

修复：移除上传依赖等待中的 `PollCompleted()`。完成回调由现有成功上传路径和 Present 维护中的轮询分发，依赖等待持有发布锁时只登记 GPU 等待。

## REV-07 P2 计数器判定的 pending-raw 分支仍为旧策略，覆盖不完整

位置：`d3d12_xs/core/binding/compute_recording.cpp:91-96`。

原因：pending-raw 解析成功分支仍以 `StructureByteStride != 0` 设置 `mayHaveCounter`，与镜像记录分支的精确判定不一致。该策略偏保守（结果完整性仍为假），不引入正确性风险，仅使该分支继续产生不必要的扫描不完整与探查失败。此外 `d3d12_xs_cmdlist_binding.cpp:1182` 的既有调用方未传 `mayHaveCounter`，其 `MarkUavWritten` 仅标记主资源，计数器写入标记为既有行为，本轮未改变，建议主代理一并确认其归属。

## REV-08 P2 测试覆盖缺口

位置：`d3d12_xs/test_texture_layout.cpp` 新增拒绝用例与 `test_binding_uma_coherency.cpp` 计数器用例。

1. 拒绝用例已改为比较故障注入前后的 `buffersUploaded`，并保留原有字节回读。
2. 已加入 Detile 返回码与槽位复用回归，待统一运行。仍待验证立即上传各后端单独命中、每次提交的依赖检查耗时、异设备与身份查询失败区分，以及快照分配失败。
3. `RegisterAuxiliaryQueueWait` 在测试中交换全局回调并恢复；生产注册点 `srv_backing_upload.cpp:1466` 忽略返回值，接口变化无兼容问题。测试与生产注册并发的时序无静态证据，按测试串行执行假设记录。

## 与既有条目关系

- ARCH-05：本组变更实现了错误传播与旧缓存删除，两个核心分项有明确进展；REV-01 至 REV-08 为变更引入或未覆盖的残留，不关闭 ARCH-05。 per-resource 粒度等待仍未实现。
- ARCH-01/02：计数器精确判定减少错误的不完整扫描，方向正确；统一物理身份与局部代次仍开放。
- 其余 ARCH 条目未受本组变更影响，状态不变。


<a id="archive-review-of-vicebox-changes-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_VICEBOX_CHANGES_20261206.md -->

# ViceBox 未提交变更复核与台账状态复验（2026-12-06 第二轮）

基线：ViceBox HEAD `2d4f673` 加工作区未提交变更 15 个文件；BoxPCXS HEAD `8bc9657`。方法为静态审查，未构建、未运行。

## VC-01 P0 PCSH feature bit21 与现行运行时已知特征掩码不一致，新包将被拒绝加载

位置：ViceBox `tools/shader_cache_transcoder/src/main.rs` 新增 `FEAT_SLOT_MEMORY_READ_ONLY = 1 << 21` 与 `compute_feature_mask` 置位；BoxPCXS `d3d12_xs/scarlett_translated_shader_cache.h:123-159` 的特征位定义止于 bit20，`kKnownPcshFeatures` 不含 bit21；`d3d12_xs/translated/translated_shader_cache.cpp:1464` 对一切记录无条件校验 `(featureMask & ~kKnownPcshFeatures) != 0` 即拒绝。

原因：转译器新增 bit21 后，凡只读 slot-memory compute 着色器生成的 PCSH 记录均带 bit21，现行运行时加载校验直接判为未知特征而拒绝。用新转译器重建的包与现行 DLL 组合将出现该类着色器整体缺失，严重程度高于此前各轮的局部转译缺口。

修复方向（顺序不可交换）：先在 BoxPCXS 侧于 `scarlett_translated_shader_cache.h` 增加 bit21 常量并纳入 `kKnownPcshFeatures`，同时在 `test_pcsh_contract.cpp` 增加含 bit21 记录的加载用例；语义消费端未实现前仅作已知位放行。之后 ViceBox 变更方可提交并重建包。旧包配新运行时不受影响，无需回退。

## VC-02 P1 只读证明覆盖范围与文档表述不一致

位置：ViceBox `crates/victory-shader/src/emit/lower.rs` `memory_parts`（3667–3739 行，`writes_slot_memory` 仅在 3726 行 `store` 分支置位）、`compute_feature_mask` 与 README bit21 说明。

已静态核对的完备部分：页面目录路径上全部访问均经 `memory_parts(store)` 单一入口——`memory_flat` 读为假（3908 行）、写为真（3930 行）、原子为真（3957 行）；`root_memory` 调用方在读路径传假（1908、6896 行）、在存储或原子路径传 `store || atomic.is_some()`（12295 行）；4094 行的按四字步进读取传假且只发 `rawBufferLoad`。`memory_parts` 在 emit 目录内仅由 `memory()` 调用，无绕过入口。新增测试覆盖 flat 读、写、原子三种情形，方向正确。

未覆盖的范围：bit21 只证明“经页面目录无存储与原子”。经表 UAV、根 UAV、直接堆绑定写入指向题面页后备资源的路径不在证明内。README 称 bit21 “certifies read-only access to title pages”，表述范围大于证明范围。未来运行时消费端若据 bit21 将题面页整体置只读，上述其他绑定写入将命中只读页而产生错误。文档字段注释（`emit/mod.rs`）的限定表述准确，应以此为准并修正 README。

## VC-03 P2 bit21 在运行时无消费端，当前为无效果认证位

在 BoxPCXS 全仓检索 `SLOT_MEMORY_READ_ONLY` 与 bit21 特征消费，结果为零（仅无关的 imgui 常量）。现行运行时从不依据该位调整页面权限，因此该变更在效果上尚不成立，只能与 VC-01 的放行、以及页面只读打开策略一并实现后才发生作用。本条与上一轮 REV-03 并列：功能未生效前不应以该位支撑任何性能或正确性结论。`feat_counts` 数组扩至 22 且特征名清单同步补 1 项，已核对为 22 项，一致。

## VC-04 P2 结构字面量补齐的静态完备性无法确认

新增字段后 diff 更新了约 20 处 `HostShader` 字面量位置，含简写与全写两种形式，与同名 `hw_rt_ray_query` 形式的计数不一致，静态计数不能证明全部字面量已补齐。该类遗漏将由编译器直接报错，主代理提交前构建即可确认，审计不以静态计数关闭本项。测试缺口：`root_memory` 存储路径（12295 行）无对应 bit21 用例，建议随 VC-01 的契约测试一并补齐读、写、原子与根视图存储四种情形。

## REV-01–08 状态复验（对 BoxPCXS `8bc9657`）

`8bc9657` 与上一轮复核的工作区差异逐文件行数一致，为原样提交，本轮逐项确认均仍存在，无新增修复：

| 条目 | 状态 | 复验依据 |
| --- | --- | --- |
| REV-01 | 仍存在 | `rdna2_detile_cs.cpp:2023` 覆写行未变 |
| REV-02 | 仍存在 | `uma_upload_recorder.h:782` 等待失败直接返回，无登记恢复 |
| REV-03 | 仍存在 | `queue_exec_present.cpp:1321`、`2355` 每提交无条件等待，快路径缺失 |
| REV-04 | 仍存在 | 两种 `QueueGpuWait` 的 `S_FALSE` 与身份不符返回 `S_OK` 未改 |
| REV-05 | 仍存在 | `uma_upload_recorder.h:352` 返回 `E_OUTOFMEMORY`，粘性失败无重置点 |
| REV-06 | 仍存在 | `queue_exec_present.cpp:1320`、`2349` 锁内等待与回调分发未改 |
| REV-07 | 仍存在 | `compute_recording.cpp:95` pending-raw 分支仍按步长判定 |
| REV-08 | 仍存在 | `test_texture_layout.cpp:3679` 仍断言绝对计数 `== 3u` |

## ARCH-01–10 状态复验

自台账基线 `6630621` 至 `8bc9657`，相关模块提交仅 `2c26d1d`、`df59f58`（ARCH-02 同代快照）与 `e320f46`（计数器判定）、`8bc9657`（ARCH-05 错误传播）。`descriptor_tables.cpp`、`cmdlist_barriers_queries.cpp`、`translated_pso_scheduler.cpp` 无新提交，ARCH-03、ARCH-06、ARCH-08 状态不变；ARCH-01、ARCH-04、ARCH-07、ARCH-09、ARCH-10 无结构性变化，状态不变。`8bc9657` 同步在 `docs/ARCHITECTURE.md` 记录了提交前依赖解析规则，与实现一致。

## 复验后的工作区变化（同日紧随）

本轮写入后检测到主代理已在 BoxPCXS 工作区追加未提交变更：`scarlett_translated_shader_cache.h` 新增 bit21 常量并纳入 `kKnownPcshFeatures`（约 145、161 行），`test_pcsh_contract.cpp` 增加 14 行，直接对应 VC-01 的放行与契约测试方向；`scarlett_fence_wait.h` 新增 `CheckFenceDeviceIdentity`，将身份查询失败与已证实身份不同区分为失败码与 `S_FALSE`，直接对应 REV-04，`rdna2_detile_cs.cpp` 与 `uma_upload_recorder.h` 有配套小改。但 REV-01 的覆写行在新差异中仍存在（`rdna2_detile_cs.cpp:1935`）。以上均未提交，台账暂不关闭 VC-01 与 REV-04，待主代理提交后逐项复验。

## 最终指标状态

截至本轮，仓库证据中无新的实测记录表明指标达成：现行渲染审计最近一轮为中位帧间隔 781.62 ms、墙面与地板深度缺失。XSS 720p 15 fps、稳定运行、序章第二幕渲染完整三项均未达成。审计台账继续开放，直至主代理提供同版本、同存档、同相机路径的实测证据并完成静态复核。


<a id="archive-review-of-arch03-pending-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_ARCH03_PENDING_20261206.md -->

# ARCH-03 待提交变更审计（描述符 WriteWatch 路径，2026-12-06）

对象：工作区未提交变更 3 文件（`descriptor_tables.cpp` +42、`descriptor_mirror_stores.cpp` +11/-4、`scarlett_descriptor_bridge.h` +5/-1）。HEAD `8cc39b7`。本轮为快照审计，主代理编辑可能仍在进行。

## 已核对正确的部分

1. 新增 `VisitResetDescriptorPages`（`descriptor_tables.cpp:22` 起）：单次全量重置（`QueryWriteWatchFn` 第六参 TRUE，与既有 typedef `scarlett_descriptor_bridge.h:602-603` 一致），容量按覆盖页数一次分配（小缓冲 1024 页、大缓冲 nothrow 新分配），并校验返回计数、粒度 4096、页对齐与区间。`from/to` 偏移推导（含非对齐首部页）经代数核对正确。
2. `SyncDirectMirroredSamplerRange` 的 token 不可读判定改为标记不完整（`descriptor_mirror_stores.cpp:364` 一带）：不可读时不再当作无 token 的干净状态，方向保守，与“脏位已被内核消耗后需恢复”的注释意图一致。

## P1 未接线中间态：新辅助与状态均无调用方

静态检索结果（快照时点）：

- `VisitResetDescriptorPages`：仅定义，零调用方。
- `mirrorWatchMutex_`、`mirrorWatchNeedsRescan_`（`scarlett_descriptor_bridge.h:1797-1798`）：仅声明，零使用。
- `SyncDirectMirroredSamplerRange` 新增 `outComplete` 参数：全部 5 个调用点仍为三参形式（`descriptor_tables.cpp:2468、5222、5307、5378、5411`），完整性报告无人接收；恢复重扫的调用方一侧未接线。

影响：若以此快照提交，将引入未生效代码（死辅助、死字段、死参数），与 ARCH-03“可靠脏页日志、增量发布”的目标无实际进展；且 token 不可读语义变更已对现有调用方生效（干净快捷路径被抑制，增加重扫），该副作用已在无恢复路径的情况下发生。主代理须在提交前完成接线（重置访问实际替换现有查询循环、完整性传出至重扫决策）或撤除未接线部分，并补充对应回归（跨页脏页、尾页、不可读 token、分配失败）。

## 状态

ARCH-03 保持开放。本项不另设编号，待主代理完成接线并提交后复验；若提交时仍为未接线中间态，按死代码记录升级。

## 接线进展补记（同日紧随，主代理继续编辑中）

快照后主代理已完成主体接线，上述“零调用方”结论随之更新：

- `VisitResetDescriptorPages` 已由观察路径调用（`descriptor_tables.cpp:3599`），在 `mirrorWatchMutex_` 下按脏页范围调用 `syncWatchSlots`；访问失败、token 不可读或预算内未处理时返回不完整，先完整重扫（3604–3608 行，`maxFallbackPrefixSlots != 0` 时），再以 `mirrorWatchNeedsRescan_` 记录待重扫状态（3609 行）。重扫标志置位时短路跳过重置查询（3598 行），脏位不丢失。
- `mirrorWatchMutex_` 与 `mirrorWatchNeedsRescan_` 已有真实使用（3538–3609 行）。
- 仍未接线：`SyncDirectMirroredSamplerRange` 的 `outComplete` 无调用方传入，采样器路径的完整性恢复未与上述标志联动；token 不可读的保守语义变更已对其现有调用方生效。

待主代理提交后以构建与回归结果复验本节；ARCH-03 的增量发布目标尚未达成（回退全量重扫仍在路径中），保持开放。


<a id="archive-review-of-pending-changes-r3-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R3_20261206.md -->

# 待提交变更第三轮复核（2026-12-06）

基线：BoxPCXS HEAD `8bc9657`，工作区未提交变更 15 个文件；ViceBox HEAD `2d4f673`，bit21 变更新轮未提交。主代理在复核期间持续编辑工作区，本文件结论对应复核时快照，行号以函数名为准。未构建、未运行。所有条目在提交前不关闭。

## REV-01 未关闭：守卫移位后形成重试自旋，新测试与实现矛盾

位置：`d3d12_xs/compute/rdna2_detile_cs.cpp` `SubmitBatch`（新守卫约 1935 行、`WaitForFence` 1812–1814 行）；`d3d12_xs/test_texture_layout.cpp` 新增 detile 依赖用例（约 408–418 行）。

原覆写已去除：旧循环尾部的 `if (!waitTarget) result = E_UNEXPECTED` 已删除，守卫移入“无空闲槽”分支。但空闲槽路径的依赖等待失败只退出槽位搜索循环，`waitTarget` 仍为 0，随后 `WaitForFence(0, …)` 按 1814 行立即返回 `S_OK`，外层循环重新尝试整批：重复 `allocator->Reset()` 与列表 `Reset()`、重复录制、重复等待，直至 250 ms 预算耗尽后返回 `E_PENDING`。每次重试重复 `jobsSubmitted_` 累加，且在已 `Close()` 未执行的列表上重置分配器（与 REV-02 同一恢复问题）。

后果：新增测试断言 `dependencyHr == DXGI_ERROR_INVALID_CALL`，在本流程下静态不可达（最终为 `E_PENDING`），测试必然失败或需改期望；生产路径在持久性依赖失败时每批自旋约 250 ms 并重复录制。原始错误码仍被 `outDependencyWaitFailed` 标志保留，上层分类不受影响，但返回码失真与自旋代价为新引入问题。

修复方向：依赖等待失败直接退出外层循环并保留原始 `result`，仅槽位获取竞争时允许有界重试；测试期望与该语义一致。

## REV-04 进展：全部站点已转换为共享身份核验，待提交后关闭

`scarlett_fence_wait.h` 新增 `CheckFenceDeviceIdentity`：指针相等为 `S_OK`，身份不同为 `S_FALSE`，查询失败原样传播。已转换的站点：`rdna2_detile_cs.cpp` `QueueGpuWait`、`uma_upload_recorder.h` `SyncPendingImmediateUploadsOnQueue`、`uma_texture_ahead.cpp` `QueueGpuWait`（旧 `IsSameD3D12Device` 已删除）、`uma_reserved_tile_pool.h` 的 `FindDeviceStateByIdentity` 与 `QueueGpuWaitForFence`（旧 `IsSameDeviceIdentity` 已删除）、`srv_backing_upload.cpp` 中性灰 `QueueGpuWaitIfPending`（旧的指针身份字段一并去除）。最新等待形式对 `S_FALSE` 的放行属按设备过滤的既有语义，与显式目标等待的严格判定已区分，符合 REV-04 修复方向。提交后以现有测试与新增用例通过为关闭条件。

附注：`FindDeviceStateByIdentity` 改为仅对 fence 未完成（`target > completedFenceCache`）的设备状态做身份核验，并对快照分配失败返回 `E_OUTOFMEMORY`。无待处理 fence 时跳过核验不影响正确性；快照失败经 `QueueGpuWaitLatest` 传播后进入队列依赖失败状态，与 REV-05 的粘性污染问题同类，见 REV-05 本轮状态。

## REV-06 进展：等待路径已移除回调轮询，待提交后关闭

`uma_texture_ahead.cpp` `TranslatedWaitPendingOnQueue` 删除锁内的 `PollCompleted()` 调用并加注释，回调改由锁外的 `PollTranslatedAsyncUploads` 分发。等待路径内其余调用（tile pool、中性灰、immediate uploader）均无用户回调。符合 REV-06 方向。

## REV-07 进展：pending-raw 分支已精确化，待提交后关闭其主体

`compute_recording.cpp` 的 pending-raw 分支改用 `result.counter`，无计数器时再以 `resolvedMirrorToken` 调用 `InspectCpuMirrorUav` 纳入惰性计数器；令牌无效或无记录时 `InspectCpuMirrorUav` 默认置真，保持保守。与镜像记录分支策略一致。残留：`d3d12_xs_cmdlist_binding.cpp:1182` 的既有调用方仍未核查计数器写入标记，属既有行为单列，不阻塞本项主体关闭。

## REV-08 部分进展

绝对计数断言已改为相对增量（`uploadsBeforeReject`），该子项修复。detile 依赖新用例与 REV-01 实现矛盾，见上。全局辅助回调注入模式仍为既有做法，不再单列。

## VC-01/VC-02 进展：运行时放行与分类消费已在工作区实现，未提交

`scarlett_translated_shader_cache.h` 新增 `kFeatSlotMemoryReadOnly = 1 << 21` 并纳入 `kKnownPcshFeatures`，加载校验放行；`test_pcsh_contract.cpp` 新增 bit21 分类用例；`compute_resource_access.h` 与 `resource_access.h` 实现分类消费：只读证明要求 CS 特征掩码同时含 bit2 与 bit21，成立时不再把 slot-memory 本身计为未知写入，但全局屏障序仍保留 `slotMemory` 项，未解析反射仍走不透明分类。表 UAV 写入在用例中仍计 `mayWriteBufferUav`，与 VC-02 的证明范围基本一致。

未关闭原因：变更未提交；ViceBox bit21 变更仍未提交，提交顺序须保持“运行时先行”；VC-02 的证明范围表述（README）未同步收窄，消费端对表绑定枚举完备性的既有假设未新增验证。

## 诊断新增（低风险，记录）

`cmdlist_barriers_queries.cpp`、`d3d12_xs_cmdlist_core.cpp`、`scarlett_sync_diagnostics.h` 新增 `RecordValue64`（73）与 `CommandListFailure`（74）两类环形诊断：在记录已被拒绝时保留尝试发布的地址与原始错误，供后续等待关联。`sync_diag::Note` 在环未激活时于 `scarlett_sync_diagnostics.h:217` 直接返回，热路径成本为一次空指针判断；环激活时每次写时间戳多一次原子递增与写项，属光学测量配置下的既有模式。结论：无新增功能风险，仅记录。

## SPACE-01 与最终指标

复测容量无变化：`vicebox/cache` 14,403.1 MB、`vicebox/runner/build` 5,489.2 MB，清理未执行。两仓 HEAD 无新的实测提交，最终指标（XSS 720p 至少 15 fps、稳定运行、序章第二幕渲染完整）仍无达标证据，台账继续开放。


<a id="archive-review-of-pending-changes-r4-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R4_20261206.md -->

# 待提交变更第四轮复核（2026-12-06）

基线：BoxPCXS HEAD `8bc9657`、ViceBox HEAD `2d4f673`，两仓仍无新增提交；BoxPCXS 工作区 17 个文件、ViceBox 15 个文件未提交。本轮只记录状态变化与新增审查，未重复前三轮结论。

## REV-01 状态确认：与第三轮一致，未修复

`rdna2_detile_cs.cpp` 差异与第三轮快照相同：旧覆写已去除，守卫位于无空闲槽分支（约 1935 行），空闲槽依赖失败仍进入整批重试直至预算耗尽返回 `E_PENDING`；`test_texture_layout.cpp:417` 仍断言 `dependencyHr == DXGI_ERROR_INVALID_CALL`，与实现矛盾。本项继续开放，修复方向见第三轮文件，不再重复论证。

## ARCH-04 进展审查：相邻 copy 合并与同对分组（待提交）

位置：`d3d12_xs/core/cmdlist/cmdlist_side_state.cpp` `BuildComputeUavAliasPlan`（合并约 4310 行起）与 `PropagateSelectiveComputeUavCrossAliases`（分组约 4473 行起）；`test_binding_uma_coherency.cpp` Phase26 扩展。

静态核对结论：
1. 合并条件要求同一 source、同一 destination、源目偏移差一致、且目标区间相邻或重叠（`dstBegin <= previousEnd`），不跨越无关写者字节；等差保证合并后区间内每个目标字节的来源映射不变。无间隙合并的正确性成立。
2. 分组执行将同一有序对的连续 copy 置于一组转换与恢复之间，copy 顺序不变，不跨越其他 backing 的读写；逐 copy 的 `MarkWritten` 已改为分组后按原区间逐项发布，字节覆盖不变。
3. 需主代理确认的语义差：`NotifyIndirectClampBarrierOrWrite` 由逐 copy 改为逐组调用。若该接口按调用次数更新间接钳制状态，分组后次数减少；静态无法确认其契约，记录为待确认项，不判为缺陷。
4. 新增 Phase26 用例覆盖“父写相邻两字、兄弟写间隙字”情形并断言前缀合并字节数为 8 且全量回读一致，覆盖方向正确。诊断计数拆分为规划与执行两段并新增字节与组数，分项与格式化参数已核对一致。

本项为 ARCH-04 短期方向（合并相邻范围与同对转换）的实现，待提交后以测试运行结果关闭该分项；ARCH-04 的根因（独立 backing）仍由 ARCH-01 承载，不关闭。

## VC-04 以构建证据关闭静态疑虑（待提交后正式关闭）

主代理运行日志 `vicebox/cache/wall-floor-1206-004154/slot-memory-read-only-1206/shader-feature-test.log`（12-06 03:06）显示 `victory-shader` 与 `pc_compat_shader_transcoder` 均完成 release 编译，新增特征测试 `feature_mask_slot_memory_read_only_distinguishes_page_writes ... ok`。编译通过证明全部结构字面量已补齐该字段，VC-04 的静态完备性疑虑以编译器证据关闭；待 ViceBox 提交后在台账正式关闭。`root_memory` 存储路径仍无 bit21 用例，建议主代理补齐后随提交一并关闭。

## VC-01 现场状态：整包转译进行中，运行时放行未提交

同目录 `translation.log` 记录以新转译器全量翻译进度至 20000/25985 后，`pc_compat_shader_transcoder` 进程在复核时仍在运行，`pack` 目录尚无完整产物。风险顺序不变：该包包含 bit21 记录，只能与已含 bit21 已知位放行的新运行时 DLL 配对（当前 BoxPCXS 放行仍在工作区，未提交）。主代理须先提交 BoxPCXS 放行与契约测试，再以新 DLL 验证新包，顺序不可交换。VC-01 与 VC-02 继续开放。

## SPACE-01 与最终指标（复测）

复测容量与上一轮完全一致：`vicebox/cache` 14,403.1 MB、`vicebox/runner/build` 5,489.2 MB，清理未执行。`vicebox/cache` 最新实测文件仍为 02:55 的 alias-snapshot-fix-1206 一轮，无新帧率或渲染完整性证据。最终指标继续未达成，台账保持开放。


<a id="archive-review-of-pending-changes-r5-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R5_20261206.md -->

# 待提交变更第五轮复核（2026-12-06）

基线不变：BoxPCXS `8bc9657`、ViceBox `2d4f673`，两仓均无新增提交；工作区仍为 BoxPCXS 17 文件、ViceBox 15 文件。本轮只处理第四轮遗留的待确认项与状态确认。

## ARCH-04 分组语义待确认项关闭（静态）

问题：`PropagateSelectiveComputeUavCrossAliases` 分组后 `NotifyIndirectClampBarrierOrWrite(destination)` 由逐 copy 改为逐组调用，语义是否变化。

核对：该接口定义于 `d3d12_xs/core/d3d12_xs_internal.h:1320-1340`。目标非空时仅做两件事：置 `hasUnrestoredDefaultWrite = true`（幂等标志），以及 `InvalidateLiveBatchResource(targetResource)` 将目标资源槽位失效（以资源为键，重复调用结果相同）。计次路径仅在目标为空时递增 `indirectClampBarrierEpoch`，本调用点传目标非空，不走该路径。逐组与逐 copy 的最终状态一致，且失效发生在传播录制期间、后续间接录制之前。结论：分组调用语义安全，第四轮该待确认项关闭。ARCH-04 分项待主代理提交后以测试运行结果关闭。

## REV-01 状态确认（无变化）

`rdna2_detile_cs.cpp:1935` 守卫位置与 `test_texture_layout.cpp:417` 的 `DXGI_ERROR_INVALID_CALL` 断言均与第三、四轮快照相同，矛盾继续存在。另记录既有证据边界：`descriptor-counter-upload-wait-build-test.log`（12-06 03:01）显示已提交批次（`8bc9657` 与 `e320f46`）的模块测试全部通过，该日志早于待提交的 detile 新用例与重试语义，不能用于证明待提交版本。REV-01 继续开放。

## VC-01 现场状态：整包转译未落盘

复核时 `pc_compat_shader_transcoder` 进程仍存活，`translation.log` 仍止于 20000/25985 进度行，`pack` 目录未见完整产物。审计不干预进程。关闭条件不变：须待转译进程正常退出且产物完整落盘，并以已提交的运行时放行版本配对验证（先运行时、后新包）。VC-01、VC-02 继续开放。

## SPACE-01 与最终指标（复测）

容量无变化：`vicebox/cache` 14,403.1 MB、`vicebox/runner/build` 5,489.2 MB。最新实测证据仍止于 02:55 的 alias-snapshot-fix-1206 一轮，无新帧率、稳定性或序章第二幕完整性证据。最终指标继续未达成，台账保持开放，直至同版本实测证据出现并经静态复核。


<a id="archive-review-of-pending-changes-r7-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R7_20261206.md -->

# 待提交变更第七轮复核（2026-12-06）

基线不变：BoxPCXS `8bc9657`、ViceBox `2d4f673`，两仓仍无新增提交。本轮记录整包转译落盘后的台账影响。

## VC-01：含 bit21 的新包已落盘，配对约束由理论变为现场风险

证据：`vicebox/cache/wall-floor-1206-004154/slot-memory-read-only-1206/pack/summary.txt`（03:12:31 落盘）：包 1097.25 MiB、条目 36809、翻译成功 25719、失败 195（既有 GS 缺口）、校验失败 71（既有 Mesh 超限且已配对覆盖）；特征计数 bit2 SLOT_MEMORY/FAULTS 共 104 条，其中 bit21 SLOT_MEMORY_READ_ONLY 共 52 条。转译进程已正常退出。

影响：52 条 bit21 记录若与当前已提交运行时（`8bc9657`，已知特征掩码不含 bit21）配对，按 `translated_shader_cache.cpp:1464` 将被拒绝加载。BoxPCXS 放行与分类消费仍在工作区未提交，ViceBox bit21 变更亦未提交。约束不变且紧迫性上升：须先提交 BoxPCXS 放行，再以新运行时验证该包；在此之前该包不得与已提交 DLL 组合用于验收。VC-01、VC-02 继续开放。

## REV-01 状态确认（无变化）

`rdna2_detile_cs.cpp:1935` 与 `test_texture_layout.cpp:417` 与前三轮一致，矛盾继续存在。继续开放。

## SPACE-01 复测：总量随新包增长，清理仍未执行

`vicebox/cache` 由 14,403.1 MB 增至 15,501.3 MB，增量约 1098 MB 即上述新包（`wall-floor-1206-004154` 由 3290.9 MB 增至 4389.2 MB）；`vicebox/runner/build` 5,489.2 MB 不变。该包为当前世代候选产物，在完成配对验证前保留；验证通过后，上一世代包（render-fix 与 wave32 目录内）即成可清理候选。SPACE-01 继续开放，清理总量由 19.9 GB 增至约 21.0 GB。

## 最终指标

无新实测证据（最新实测文件仍为 02:55 一轮）。XSS 720p 15 fps、稳定运行、序章第二幕渲染完整继续未达成，台账保持开放。


<a id="archive-review-of-pending-changes-r12-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R12_20261206.md -->

# 待提交变更第十二轮复核：REV-01 更正与构建结论（2026-12-06）

基线不变：BoxPCXS `8bc9657`、ViceBox `2d4f673`，两仓仍无新增提交。本轮构建已完成，结论如下，其中 REV-01 一项更正第三至六轮的错误判断。

## REV-01 更正：重试自旋判断错误，该项已在待提交变更中实质修复

第三至六轮记录称依赖等待失败后进入整批重试直至 `E_PENDING`。复核代码作用域后确认该判断错误：`rdna2_detile_cs.cpp` 中槽位搜索 `for` 循环在第 1928 行已闭合，失败分支的 `break`（约 1944、1956、1971、1976、1989 行）均位于 `else` 块内，其封闭循环为外层获取循环本身，失败即退出并保留 `result = hr` 与 `outDependencyWaitFailed` 标志，无重试、无覆写。移位后的守卫（1935 行）只作用于无空闲槽且 `waitTarget == 0` 的防御分支。

运行证据：`slot-memory-read-only-1206/runtime-build-test.log`（构建完成，03:15–03:16）显示 `test_texture_layout.cpp:417` 的依赖期望 `DXGI_ERROR_INVALID_CALL` 通过（全文无 CHECK 失败行），且拒绝后两次成功提交与回调计数断言（419–434 行）通过；该日志同时证明已关闭未执行列表在下一次 `allocator->Reset()` 加列表 `Reset()` 后可恢复（rdna2 路径）。原 REV-01 的根因（循环尾部 `E_UNEXPECTED` 覆写）已由待提交变更去除。

结论：REV-01 在待提交变更中已实质修复；待主代理提交后正式关闭。第三至六轮关于重试自旋与测试必然失败的表述作废，以本文件为准。

## 构建结论（工作区版本）

`runtime-build-test.log` 末尾：`ALL TESTS PASSED`、`All selected module tests passed during build`、`boxpcxs build_all complete`。覆盖范围含 pcsh-contract（含 bit21 分类新断言）、texture-layout（含 REV-01 新用例）、binding-uma-coherency（含 Phase26 扩展）与 queue-sync 等全部模块测试。该结论针对工作区未提交代码，不改变“提交后关闭”的规则。

## 其余状态

VC-01：运行时放行与分类消费已由上述构建验证（工作区），ViceBox bit21 与新包仍未提交，配对顺序约束不变，待两仓提交后复验关闭。REV-02：rdna2 槽位恢复已由运行证据支持，immediate ring 路径仍无对应注入证据，继续开放。REV-03、REV-05 未动。容量不变（`vicebox/cache` 15,501.3 MB、`vicebox/runner/build` 5,489.2 MB）。无新实测证据，最终指标继续未达成。

## 提交后关闭结论（同日紧随，03:17 两仓提交）

两仓提交已落盘，工作区除审计目录外干净。BoxPCXS 五个提交（03:17:25）：`e6ca4a1` bit21 放行与分类、`a72912a` ARCH-04 批量、`4c09209` 诊断、`d7c824f` REV-07、`8cc39b7` REV-01/04/06；ViceBox `9eee53c`（03:17:34）bit21 转译，运行时在先、转译在后，顺序合规。构建日志（`All selected module tests passed`）对象即该工作区代码，提交内容与受测代码一致。逐项关闭：

- REV-01 关闭（`8cc39b7`，测试通过）。
- REV-04 关闭（`8cc39b7`，六站点转换，构建通过）。
- REV-06 关闭（`8cc39b7`，等待路径移除 PollCompleted，回调移至锁外分发）。
- REV-07 主体关闭（`d7c824f`）；残留观察：`d3d12_xs_cmdlist_binding.cpp:1182` 调用方对计数器写入的标记未在本轮核查，并入 ARCH-02 扫描完备性跟踪，不再单列。
- REV-08 关闭（相对计数断言与 detile 依赖用例，构建通过）。
- VC-01 关闭（`e6ca4a1` 先行放行，`9eee53c` 转译在后，pack 差分仅掩码，契约测试通过）。
- VC-02 关闭：已提交 README 表述收窄为“经题面页目录无存储与原子，经其他 UAV 绑定（含题面页后备）仍可写”，与证明及消费端范围一致。
- VC-03 关闭（消费端已实现：`compute_resource_access.h` 分类消费）。
- VC-04 关闭（编译与特征测试通过且已提交）。
- ARCH-04 分项（相邻合并与同对分组）关闭（`a72912a`，Phase26 扩展测试通过）；ARCH-04 根因仍属 ARCH-01，保持开放。

保持开放：REV-02（immediate ring 恢复无注入证据）、REV-03、REV-05、ARCH-01/02/03/06/07/08/09/10、SPACE-01。最终指标仍无新实测证据。


<a id="archive-review-of-pending-changes-r13-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R13_20261206.md -->

# 第十三轮复核：bit21 包运行时配对与 REV-02 证据边界（2026-12-06）

基线：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，两仓干净（仅审计目录未跟踪）。

## bit21 包与新运行时配对证据

新证据目录 `vicebox/cache/wall-floor-1206-004154/slot-memory-acceptance-1206/`（03:18）目前仅含 `graphics-preflight/`：55 个 rekey 批次、共 2193 条目标全部 `cached`、全部批次 `HOST_END hr=0`，无非缓存结果。该证据证明新包与新运行时在图形 PSO 重键路径上配对可用；但 52 条 bit21 记录均为 compute 记录，compute 预热或实景同版本运行证据不在该目录内。VC-01 已关闭不依赖此证据（契约测试已通过），本目录证据不改变其关闭状态，仅记录配对范围：图形路径已证，compute 路径待同目录后续产物或实景报告。

## REV-02 证据边界收窄（仍开放）

`test_texture_layout.cpp:3642` 在拒绝用例前注册了异步 immediate uploader，故 `UploadBufferNow` 拒绝用例实际进入 `ExecuteImmediateLocked` 的异步路径，且其后上传成功断言在构建中通过。这使 REV-02 的 ring 恢复疑虑收窄：至少所走子路径的槽位恢复成立。但断言未区分 copy ring、direct ring 与同步回退子路径（`ThreadPreferImmediateCopyQueue` 环境开关决定走法，静态无法确认测试运行时取值），且未断言失败后 staging 保留计数。REV-02 保持开放，关闭条件为分路径注入（copy ring、direct ring、同步各一行失败注入 + 后续上传成功 + 保留计数不变断言）。

## REV-03 与最终指标

无新的提交分项计时或实景证据：`asyncWaitTicks` 的实测归因仍待同版本实测报告。最新实测仍为 02:55 一轮，最终指标继续未达成。

## SPACE-01 复测（增长）

`vicebox/cache` 15,501.7 MB（验收目录新增）；`vicebox/runner/build` 由 5,489.2 MB 增至 6,013.7 MB（新增运行目录约 524 MB）。未清理总量约 21.5 GB，继续开放。


<a id="archive-review-of-pending-changes-r14-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R14_20261206.md -->

# 第十四轮复核：验收运行目录 staging 与证据缺口（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交，两仓干净。

## slot-memory-acceptance-1206 运行目录核查

`vicebox/runner/build/slot-memory-acceptance-1206/`（03:16）含 staged 运行时（`rt/`，含新 `d3d12_xs.dll`）与 PSO 库（`pso/pipeline_library_1c39756b5ee74e41.psolib` 496.99 MB）及 `warm_graphics_v1/pack_3053dd12e25702fb`（pack 指纹与 `pack-delta.json` 的 `3053dd12e25702fb` 一致）。目录内无 playtest、telemetry 或 report 文件，即截至本轮该组合（新运行时 + bit21 包）尚无实景运行输出落盘。compute 预热证据亦不在验收目录内（仅 graphics-preflight）。最终指标跟踪状态不变：无同版本 15 fps、稳定运行、序章第二幕完整证据。

## REV-02 分路径注入复核（HEAD）

在已提交 `test_texture_layout.cpp` 中检索 `ThreadPreferImmediateCopyQueue`、copy ring 与 direct ring 的失败注入，未见分路径用例；现存注入为 detile `SubmitBatch`（410 行）与异步注册 `UploadBufferNow`（3642、3684 行）两处，无子路径区分与保留计数断言。REV-02 保持开放，关闭条件见第十三轮。

## REV-03 与空间

无新的提交分项计时实测产物。容量：`vicebox/cache` 15,501.7 MB、`vicebox/runner/build` 6,013.7 MB，未清理总量约 21.5 GB，SPACE-01 保持开放。


<a id="archive-review-of-pending-changes-r15-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R15_20261206.md -->

# 第十五轮复核：验收产物盘点与剩余条目状态（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交，两仓干净。自 03:18 后无新证据文件。

## 验收产物盘点

`slot-memory-acceptance-1206` 组合当前落盘内容：图形预热重键结果 55 批次共 2193 条全部 cached（第十三轮已核）；`pso/warm_graphics_v1/pack_3053dd12e25702fb/` 下 GPR 记录 1354 个（03:18 生成）。仍缺：compute 预热产物、实景 playtest/telemetry/report 均无新增。最终指标（XSS 720p 至少 15 fps、稳定运行、序章第二幕完整）继续无同版本证据，保持未达成判定。

## REV-02 / REV-03

HEAD 测试中等待失败注入仍仅三处（detile 410 行、队列等待观测 3541 行、异步注册上传 3684 行），无 copy/direct ring 分路径注入与保留计数断言，REV-02 保持开放。无新的提交分项计时（asyncWaitTicks）实测产物，REV-03 保持开放。

## SPACE-01

容量不变：`vicebox/cache` 15,501.7 MB、`vicebox/runner/build` 6,013.7 MB，未清理总量约 21.5 GB，保持开放。


<a id="archive-review-of-pending-changes-r16-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R16_20261206.md -->

# 第十六轮复核：ARCH 条目抽查与状态确认（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交；自 03:18 后无新证据文件。本轮对开放 ARCH 条目做静态 spot-check，均无变化：

- ARCH-03：自台账基线 `6630621` 以来，`descriptor_tables.cpp`、`translated_pso_scheduler.cpp`、`descriptor_raw_views.cpp` 无提交；`cmdlist_barriers_queries.cpp` 仅 `4c09209` 诊断增补（第十二轮已核）。无 WriteWatch 增量发布实现，全堆扫描条件路径不变。
- ARCH-02：`cmdlist_side_state.cpp` 仍以 `CaptureMappingGeneration` 全局代次做别名快照采集（2711 行起 `BufferAliasScratch::Capture`），`df59f58` 同代快照逻辑不变，未见 per-resource 局部代次实现。状态与台账一致：快照已提交、局部失效与退休契约仍开放。
- ARCH-06、ARCH-08：`cmdlist_barriers_queries.cpp` 的 BarrierX 与 `translated_pso_scheduler.cpp` 无语义变更提交，状态不变。
- REV-02、REV-03、REV-05：无新注入、计时或修复产物，保持开放（关闭条件见第十三轮与复核文件）。

容量复测：`vicebox/cache` 15,501.7 MB、`vicebox/runner/build` 6,014.3 MB，未清理总量约 21.5 GB，SPACE-01 开放。最终指标继续无新证据，保持未达成判定。


<a id="archive-review-of-pending-changes-r17-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R17_20261206.md -->

# 第十七轮复核：图形验证批次进展（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交。

## graphics-preflight verify 批次

验收目录新增 `verify-*` 复核批次：复核时已落盘 40 批、1600 条目标全部 `cached`、全部批次 `HOST_END hr=0`，与先前 rekey 的 2193 条目标同源（复核仍在推进，最新文件 03:21:56）。该证据加强图形路径配对结论，不改变 VC-01 关闭状态；compute 预热与实景输出仍无新增，最终指标跟踪状态不变。

## 其余状态

REV-02 无分路径 ring 注入新增产物，REV-03 无提交计时新证据，保持开放。容量：`vicebox/cache` 15,501.9 MB、`vicebox/runner/build` 6,014.3 MB，SPACE-01 保持开放。


<a id="archive-review-of-pending-changes-r18-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R18_20261206.md -->

# 第十八轮复核：compute 预热配对证据补齐（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交。

## bit21 包与已提交运行时配对（预热层面已证）

新证据 `slot-memory-acceptance-1206/preflight.json` 与 `compute-preflight.log`（03:22）：pack 指纹 `3053dd12e25702fb`、pack SHA 与 `pack-delta.json` 一致；compute inspect 2763/2763 cached、missing=0、failed=0；graphics WarmGfx total=2195、valid=2195、missing_in_pack=0。含 52 条 bit21 记录的包在已提交运行时下完成 compute 与图形预热检查。verify 批次最终计数以落盘文件为准（重键 2193 条、验证批次已同步推进至 2160 序号段）。

边界：预热检查不等于实景运行；验收目录仍无 playtest/telemetry 产物，最终指标跟踪不变。

## 其余状态

REV-02：HEAD 测试注入仍为 detile（410 行）与异步注册上传（3684 行）两处，无分路径 ring 注入新增，保持开放。REV-03：无同版本提交分项计时产物，保持开放。容量：`vicebox/cache` 15,502.0 MB、`vicebox/runner/build` 6,014.3 MB，SPACE-01 保持开放。


<a id="archive-review-of-pending-changes-r19-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R19_20261206.md -->

# 第十九轮复核：bit21 组合短时运行证据（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交。03:22:47–03:22:55 在验收目录产生一次约 10 秒运行（`telemetry.txt`，`elapsed_s=10.06`），输入记录 `acceptance-inputs.json` 绑定 revision `8cc39b7`、pack 指纹 `3053dd12e25702fb`、runtime SHA 与 preflight 一致。

## 证据内容与边界

1. 包加载：`translated_pack_telemetry loaded=1 entries=36809 rejFeat=0 misses=0`，`find(featRej=0)`。含 52 条 bit21 记录的包在已提交运行时下完成加载与查找，无特征拒绝。此项补齐第十八轮的预热层面证据至运行时加载层面。
2. 运行性质：`presents=1055 presents3d=0 frames_3d=0`，全部为菜单/界面呈现（1920x1080 compose），未进入 3D 场景。`frame_stats_all fps_median=279.1` 为界面呈现间隔，非 3D 帧率，不得用于最终指标判定。`report.txt` 与 playtest stdout 为空，无场景验收结论。
3. 错误计数：`execLists failed=0 close_fail=0 rec_fail=0 csFailed=0 gfxSkip=0`，本轮次无录制或提交失败。

## REV-03 首个计时数据点（菜单级）

`phase_profile_exec`：3165 次 Execute 累计 `uploadSync=24.28ms`（约 7.7 µs/次），`mirrorSync=1473.66ms` 仍为准备阶段主导，`prep=1523.85ms`。该数据来自菜单阶段，工作量（552 次 compute、1053 次图形绘制尝试）远小于实景场景，不能外推为实景开销结论；仅证明无上传同步时每提交成本在该相位可测且量级小。REV-03 保持开放，关闭仍需实景阶段同口径分项对比。

## SPACE-01

容量：`vicebox/cache` 15,559.3 MB、`vicebox/runner/build` 6,257.9 MB（验收运行产物增加），未清理总量约 21.8 GB，保持开放。

最终指标：仍无同版本 3D 实景证据，XSS 720p 至少 15 fps、稳定运行、序章第二幕完整均未达成。


<a id="archive-review-of-pending-changes-r20-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R20_20261206.md -->

# 第二十轮复核：60 秒验收运行与 REV-03 菜单相位计时（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交。验收目录新增约 60 秒运行遥测（`telemetry.txt`，`elapsed_s=60.43`，`input_timeline.json` 显示 ui_menu/ui_confirm 阶段 A 键输入）。

## 运行证据

- 包与运行时配对再次确认：`entries=36809 rejFeat=0 misses=0 csFailed=0`，`execLists failed=0 close_fail=0 rec_fail=0`，`csCreated=2682`（较第十九轮 979 上升，compute 预热在运行中推进）。
- 仍未进入 3D：`presents3d=0 frames_3d=0 scene3d_presented=0`，8880 次呈现全部为菜单 compose。`fps_median=352.2` 为界面间隔，非 3D 帧率。输入时间线停留在菜单确认阶段，该轮次不能作为序章第二幕或 15 fps 证据。

## REV-03 计时数据点（二）

`phase_profile_exec`：26640 次 Execute 中 `uploadSync=207.40ms`，约 7.8 µs/次，与第十九轮菜单相位约 7.7 µs/次一致；`mirrorSync=2932.89ms` 仍为准备阶段主导，`lockWait=2.92ms`（`publicationSubmitMutex` 累计等待）。两次菜单相位数据一致表明无上传同步等待的每提交开销在菜单相位量级稳定，但实景 3D 相位（高频提交、流送上传密集）仍无数据，REV-03 保持开放，关闭条件为实景同口径对比。

## SPACE-01

容量：`vicebox/cache` 15,567.3 MB、`vicebox/runner/build` 6,257.9 MB，未清理总量约 21.8 GB，保持开放。最终指标继续未达成。


<a id="archive-review-of-pending-changes-r21-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R21_20261206.md -->

# 第二十一轮复核：90 秒验收运行进入 3D 后崩溃（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交。03:22 运行持续至约 96 秒后退出，遥测与 `playtest_report.json`（03:24:24 分析）落盘。

## 运行结果

- 进入 3D：`scene3d_presented=17`，`frame_stats_3d frames=18`，中位间隔 102.05 ms（fps_median 9.8），p95 994.8 ms；`3d_cutscene` 段中位 203 ms。样本仅 18 帧且含场景切换（首个 3D 帧在 wall 69.29 s），不构成 15 fps 证据。
- 崩溃退出：`exit_status=crashed`，退出码 2147483651（0x80000003），崩溃栈显示 `SYNC_TIMEOUT site=WaitForRetained elapsed=5310ms`，设备移除原因为 0。与既往渲染审计记录的同类 `WaitForRetained` 超时退出签名一致，属复现性稳定性问题，归 ARCH-02 生命周期/退休方向跟踪。
- 录制失败：`close_fail=7 rec_fail=7`，全部为 `ComputeUavCrossAlias` 拒绝（untracked-writer 5 次、shadow-overlap 2 次，hr=0x887A0004），与 ARCH-01 已知结构性缺口一致。
- 无画面捕获：`captures.total=0`，本轮次无序章第二幕完整性画面证据。

## REV-03 数据点（三）

全程 27485 次 Execute 中 `uploadSync=220.77ms`（约 8.0 µs/次），含短暂 3D 段；`mirrorSync=9098.24ms`、`execUmaPrologue` 段内 1620.53 ms 仍为准备阶段主导。结论与前两轮一致：等待传播本身开销小，主导开销为描述符镜像与 UMA prologue（ARCH-03/04）。REV-03 保持开放（需与修复后实景同口径对照），本轮次崩溃使实景长时数据仍缺失。

最终指标：XSS 720p 15 fps、稳定运行、序章第二幕完整三项继续未达成。


<a id="archive-review-of-pending-changes-r22-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R22_20261206.md -->

# 第二十二轮复核：90 秒运行时间线的补充归因（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交。03:22 验收运行的 `playtest-stdout.log` 与 `report.txt` 已完整落盘（第十九至二十一轮基于遥测与报告 JSON 分析，本轮补时间线与分项归因）。

## 时间线确认

`playtest-stdout.log`：计算预热在 35.2 s 达到 2682/2682，菜单输入自 37.2 s 起每 5 s 一次 A 键，69.3 s 进入 `3d_cutscene`（首帧 gb_draws=3），84.4 s 时已呈现 18 个 3D 帧后进程崩溃退出（95063 ms）。与第二十一轮崩溃结论一致：该轮次为“菜单长时 + 3D 短暂进入后崩溃”，无序章第二幕完整性证据（captures=0）。

## 分项归因补充

- 别名规划主导 compute 入口：`uav_rb_prof alias=11831.64ms`，其中 `aliasPlanMs=11779.84`、`aliasPlanRetries=53`、`aliasPlanSnapshots=27`；compute 总计 18670.79 ms 中别名规划占约 63%，`udResolve=4927.94ms` 次之。执行侧 `aliasCopyBytes=9446362408`（约 9.4 GB）、`aliasCopies=10739`。该归因支持 ARCH-01/02 仍为主要结构性开销来源，与台账判定一致，不改变状态。
- REV-03：全程 `uploadSync=220.77ms`，在含 3D 段的混合相位下仍为小项；主导项为 `mirrorSync` 与 `execUmaPrologue`（ARCH-03/04 方向）。REV-02 分路径注入仍无新增证据。两项保持开放。

## SPACE-01

容量与第二十一轮一致：`vicebox/cache` 15,591.7 MB、`vicebox/runner/build` 6,137.2 MB，未清理总量约 21.7 GB，保持开放。最终指标继续未达成。


<a id="archive-review-of-pending-changes-r23-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R23_20261206.md -->

# 第二十三轮复核：无新增产物轮次（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，两仓干净（仅审计目录未跟踪）。自 03:24 后无新提交、无新实景或计时产物。

复验结果：REV-02 的 HEAD 测试注入仍为三处既有站点（410、3541、3684 行），无 copy/direct ring 分路径注入新增；REV-03 无新的同版本计时产物；最终指标证据仍止于第二十一、二十二轮的 90 秒崩溃轮次。

容量不变：`vicebox/cache` 15,591.7 MB、`vicebox/runner/build` 6,137.2 MB，SPACE-01 保持开放。本轮仅作轮询记录，不关闭任何条目；待主代理新提交与长时实景证据出现后继续复验。


<a id="archive-review-of-pending-changes-r24-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R24_20261206.md -->

# 第二十四轮复核：WaitForRetained 超时崩溃的静态对应（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交。自 03:24 后无新实测产物。本轮将第二十一轮崩溃证据与源码路径对应。

## 崩溃签名与代码路径对应

证据：`telemetry.txt.crash.txt` 中 `SYNC_TIMEOUT site=WaitForRetained elapsed=5310ms`，参数 `a3=0x90417FE68 a4=0x23BE a5=0x23BD`；退出码 0x80000003；帧序列含游戏线程（0x23CFxxx 段）。

源码对应：`HeldQueueHub::WaitForRetained`（`queue_async_sync.cpp:829-946`）以 5 秒无进展空闲窗口与 60 秒硬上限等待保留操作，超时路径在 908–941 行记录 `RecordSyncTimeout("WaitForRetained", …)` 并返回 `HRESULT_FROM_WIN32(ERROR_TIMEOUT)`。崩溃参数解读：a4/a5 为前部保留操作的等待参考值/当前值（0x23BE=9150 对 0x23BD=9149），即前部操作等待题面内存值 9150 而当前为 9149；a3 为等待解析地址。等待在无进展 5 秒后超时，与 elapsed=5310ms（窗口加轮询切片）一致。

传播路径：`PresentX` 在 `queue_exec_present.cpp:1198-1199` 与 `SuspendX` 在 1586–1587 行将 `WaitForRetained` 失败 HRESULT 直接返回给游戏；1196 行注释称超时保留待生产者后续释放，但实现为硬失败返回。游戏在呈现/挂起接口收到失败后进入断点/看门狗路径，与崩溃帧序列一致（静态对应，不单独断言游戏侧处理为根因）。

## 审计结论

该崩溃签名跨轮次复现（渲染审计既往记录与本轮一致），静态归属 ARCH-02 的保留/退休生命周期方向：保留操作等待其生产者后续写入的内存值，而生产者提交可能被同一等待阻塞，形成自阻塞模式；空闲超时将其放大为游戏可见失败。关闭条件：主代理给出该自阻塞模式的静态修复（例如等待期间不阻断生产者提交、或超时后保留操作继续由生产者释放且不向游戏返回失败），并以长时实景不再出现 `SYNC_TIMEOUT WaitForRetained` 为验证。ARCH-02 保持开放，本项不另设新编号。

## 其余状态

无新提交、无新实测产物；REV-02/03/05 与 SPACE-01 状态不变（容量以最近复测为准）。


<a id="archive-review-of-pending-changes-r25-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R25_20261206.md -->

# 第二十五轮复核：保留队列生产与释放路径静态追踪（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交，自 03:24 后无新实测产物。本轮追踪第二十四轮崩溃签名的生产侧静态路径。

## HeldQueueHub 路径核对

- 入队：`TryEnqueueIfQueueHeldOrDraining`（`queue_async_sync.cpp:657` 起）将操作追加至每队列 deque，`totalHeldOps_` 累加；队列已有保留时新操作追加于队尾（689 行），即同队列操作严格保序。
- 释放：`ReleaseReadyQueues`（948 行起）与排空工作线程按队首等待条件判定；`NoteProgress`（652–655 行）每次进展递增 `progressEpoch_`，`WaitForRetained` 据此与工作活动快照（关闭数、执行数、派发数、退休批次数等，852–865 行）扩展空闲窗口（5 秒窗口、60 秒硬上限，843–846 行）。
- 崩溃参数对应：超时记录的进度增量 a1=27 说明等待期间曾有进展，扩展后仍在 5 秒无进展窗口到期（elapsed=5310ms）；前部操作等待参考值 9150 而当前内存值 9149（a4/a5）。

## 结论边界

静态可证：释放判定为队首保序，等待值为内存当前值加 1，前部操作之后的生产者若位于同一队列后续操作中，则排空无法越过前部操作自解，等待只能靠超时收场；超时后 `PresentX`/`SuspendX` 返回失败 HRESULT（第二十四轮已核）。静态不可证：9150 的具体生产者（同队列后续提交、跨队列发布或 GPU 时间戳写入）无运行时地址归属记录可查，需主代理在诊断中补生产者队列与序号字段后才能定性。

## 其余状态

REV-02 分路径注入、REV-03 实景长时计时仍无新产物；SPACE-01 容量以最近复测为准（`vicebox/cache` 15,591.7 MB、`vicebox/runner/build` 6,137.2 MB）。最终指标继续未达成。


<a id="archive-review-of-pending-changes-r26-20261206"></a>
<!-- 历史原文件：problem\REVIEW_OF_PENDING_CHANGES_R26_20261206.md -->

# 第二十六轮复核：保留操作生产者入队路径追踪（2026-12-06）

基线不变：BoxPCXS `8cc39b7`、ViceBox `9eee53c`，无新增提交，自 03:24 后无新实测产物。本轮追踪第二十五轮崩溃等待值的生产者静态来源。

## 生产者入队路径

- 内存等待型保留操作由 `HeldQueueHub::TryEnqueueExecBatch`（`queue_async_sync.cpp:718`）构造：批次内合并仅当后续列表无记录值等待（745 行），wait 边界在批次内保留；首列表的 `RecordedCmdListValueWaits` 赋给 `op.waits`（755–756 行），并以 `sync_diag::Hold` 记录等待地址与参考值（757–761 行）。
- 同步 fence 操作（Signal/Wait）经 `DispatchSynchronousFenceOp`（`queue_exec_present.cpp:1076` 起）入队，无内存 waits。
- 排空侧超时路径 `DrainForcedWait`（1315–1335 行）记录 `RecordQueueDependencyFailure(ERROR_TIMEOUT)`；等待侧 `WaitForRetained` 超时返回 `ERROR_TIMEOUT`（941 行），`PresentX`/`SuspendX` 将其直接返回游戏（第二十四轮已核）。

## 结论边界

静态可证：批次内等待边界被保留（716–717 行注释与 745 行条件），但跨批次/跨线程的入队顺序不在该保护内——若消费者批次先于生产者批次入队，前部消费者等待的生产者位于同队列后续操作中，排空保序下无法自解，只能经空闲窗口超时收场，与崩溃签名（等待值=当前值+1、进度冻结）一致。静态不可证：崩溃轮次中 9150 的实际生产者批次位置，需以 `sync_diag::Hold` 环形记录与超时记录交叉定位，主代理诊断侧补生产者队列/序号字段后可定性。ARCH-02 保持开放，关闭条件见第二十四轮。

## 其余状态

无新提交与实景产物；REV-02/03/05、SPACE-01 状态不变（容量以第二十三轮复测为准）。


<a id="archive-chain-map-20261206"></a>
<!-- 历史原文件：CHAIN_MAP_20261206.md -->

# 全模块完整链路梳理（2026-12-06）

基线：BoxPCXS `8cc39b7`（描述符三文件工作区在途变更见 §6 注记）、ViceBox `9eee53c`。方法：以 `docs/ARCHITECTURE.md` 与 `docs/D3D12_INTEGRATION.md` 为基线，逐模块核对入口导出、源文件清单与关键函数；未逐行审计的模块仅记入口与边界事实。问题编号见 `problem/` 台账，本文件只登记经代码确认的链路与已关闭/开放状态。

## 1. 总体拓扑

`boxpcxs-host.exe`（`host/main.cpp`）分四种模式：`play-module`（显式模块契约 `BoxPcXsTitleMainV1`）、`play-exe`/`prepare-exe`+`run-prepared-exe`（可重定位原生镜像绑定与派生镜像所有权）、`inspect`、`warm`/`warm-gfx`（无标题镜像的预热进程，经导出 `BoxPcXsPrewarmComputeV1`/`BoxPcXsPrewarmGraphicsV1` 调用）。标题上下文经 `BoxPcXsGetTitleModuleV1`/`BoxPcXsGetTitlePathV1` 发布；标题 hook DLL 经版本化 `BoxPcXsGetTitleHooksV1` 在首次合格 XMem 入口（锁外）加载。顶层 `build_all.ps1` 先建 host 与地基库再建依赖 DLL 并暂存 `bin/`；Runner 与 ViceBox 为独立伴随工程。D3D12 shim 动态加载原生图形与编译库，构建审计静态导入白名单（`d3d12_xs/build.ps1`）。

## 2. Host 与地基（host/、common/、cpu_isa_compat/）

链：`exe_loader.cpp` 映射并绑定 PE（重定位、展开元数据、静态 TLS）→ `pe_image.cpp` 校验镜像完整性与来源保留 → `static_tls.cpp` 将标题固定槽静态 TLS 调整为 Windows 分配槽，标题线程使用 PE 栈预留并在 CRT 入口前延迟进程附加、经 host TLS 转发线程生命周期事件 → `title_identity.cpp` 使标题本地身份查询解析到源镜像。`common/` 为头文件地基：`runtime_context.h`（标题上下文）、`title_hooks_abi.h`（hook ABI）、`rdna2_layout_core.h`（tiled 字节布局核心，XG 与 D3D12 共用）、`scarlett_page_mapping_abi.h`（物理映射 ABI）、`win32_file_path.h`（长路径统一入口）、`compute_warm_manifest.h`（预热清单，单清单至多 40 个小写 SHA-256）。`cpu_isa_compat` 提供 Scarlett CPU 指令兼容层（源码 `cpu_isa_compat.cpp`，含 `test.cpp` 回归）。

## 3. XMem（xmem/）

导出（`xmem.def`）：`XMemAlloc`、`XMemAllocDefault`、`XMemAllocatePhysicalPages`、`XMemFree*`、`XMemGetWorkingSetStatistics`、`XMemIsToolsMemAvailable`、`XMemMapPhysicalPages(Scatter)`、`XMemTransferMemory` 等。职责：客体 VA 映射、后备 section、物理页身份（PFN 共享）、写入监视状态；`xmem_physical.cpp`、`xmem_virtual.cpp`、`xmem_state.cpp`、`xmem_placeholder.cpp`（保留区）、`xmem_defer_unmap.cpp`（延迟解除映射）、`xmem_audit.cpp`。区域元数据在 `xmem_region_metadata.h`；物理别名按字节范围与 mapping generation 枚举（`XMemCompatQueryPhysicalAliases`，évidences 见台账 ARCH-02）。WriteWatch 脏页证据供上层 UMA 刷新消费。

## 4. 存储与纹理布局（xcrdapi/、xg_xs/）

XCRDAPI 导出 `DStorageGetFactory`、`XcrdapiRegisterWriteNotifyCallback`、`XcrdapiDrainCompletedWriteRanges`。链：`xcrdapi_factory.cpp` 建厂 → `xcrdapi_file.cpp`/`xcrdapi_queue.cpp` 取文件与请求 → `xcrdapi_decompress.cpp` 解压（`scarlett_bcpack_decoder.cpp` + AVX2 实现 `scarlett_bcpack_avx2.cpp`，缓存于 `xcrdapi_bcpack_cache.cpp`，现行缓存 `boxpcxs/cache/bcpack_v3`）→ 写通知经 `xcrdapi_write_notify.h` 回调上层（区段范围索引定位待通知别名）。XG 导出 `XGCreateTextureComputer`、`XGSuggestSwizzleMode`；布局实现 `xg_xs.cpp` 与 `rdna2_tiling.h`、`rdna2_xor_equations.h`、`rdna2_microtile_simd.h`、`rdna2_fast_transfer.h`（微瓦片/XOR 布局公式）。

## 5. D3D12 设备与资源创建（d3d12_xs/，导出见 `d3d12_xs.def`）

导出：`D3D12XboxCreateDevice`、根签名系列、`D3D12ConfigureVirtualMemoryX`、预热两个入口、`BoxPcXsHwRtQueryApiV1`。子目录构成：`core/device`（设备与 PSO 创建）、`core/cmdlist`（命令列表状态与屏障基座）、`core/binding`（描述符表扫描与计算绑定）、`core/uma`（UMA 刷新）、`core/queue_state`（提交队列、保留队列、写回时间线）、`core/translated_gfx`（图形间接转换）。设备创建链：Xbox 设备入口 → 桌面设备供给与能力查询（`CheckFeatureSupport`，含 EnhancedBarriers 报告策略，台账 ARCH-06）→ 资源创建按内存域策略选放置（§14）→ 注册表登记 VA token（`scarlett_resource_registry.h` 与 `core/device/scarlett_resource_registry.cpp`）。资源身份当前为每 VA/view 独立 backing + 别名传播计划/拒绝分支（ARCH-01）。

## 6. 描述符桥（descriptors/、scarlett_descriptor_bridge.h）

链：标题 heap 描述符（CPU 镜像 token 或原生描述符）→ `descriptor_pending_commit.cpp` 提交镜像 staged/visible 槽 → 可见桌面堆物化（`CopyDescriptorsSimple` 或直接创建视图）；`descriptor_mirror_stores.cpp` 维护镜像记录存储（token 身份含计数器资源/惰性计数器句柄）；非 16 字节对齐 raw view 走 range shadow（`descriptor_shadow_pool.cpp`，台账 ARCH-07/RND-08）；惰性（lazy）视图在提交时物化（`descriptor_materialization.cpp`）。表扫描 `descriptor_table_scan.cpp` 供计算/图形共用（span、签名与代次复用）。直接绑定（bindless）镜像同步：`core/translated_gfx/direct_bindless_shadow_sync.h` 在原生 copy 录制成功后标记已同步。采样器堆有独立镜像路径 `SyncDirectMirroredSamplerRange`。

注记（在途变更，审计见 `problem/REVIEW_OF_ARCH03_PENDING_20261206.md`）：观察路径改为单次全量重置查询（新辅助 `VisitResetDescriptorPages`），失败时全量重扫并置 `mirrorWatchNeedsRescan_`，`mirrorWatchMutex_` 串行化同堆观察；采样器侧 `outComplete` 完整性传出未接线。ARCH-03 保持开放。

## 7. UMA 刷新与上传（core/uma/、uma_upload/、srv_backing/、compute/）

刷新链：注册 token + 映射身份 + 脏页证据 + GPU 写入所有权 → `uma_buffer_refresh.cpp` 判定刷新范围 → `uma_buffer_refresh_state.cpp` 录制有序 prologue（补拷贝在消费工作之前）→ 上传执行器：`ScarlettUmaUploader`（`uma_upload_recorder.h`，immediateDirect/copy ring 与同步路径）、tile pool（`srv_backing/uma_reserved_tile_pool.h`，UpdateTileMappings 的 copy 队列 fence）、中性灰上传池（`srv_backing/srv_backing_upload.cpp`）、纹理 ahead 上传器（`core/uma/uma_texture_ahead.cpp`，copy 队列）、RDNA2 detile 上传器（`compute/rdna2_detile_cs.cpp/.cpp`，detile CS）。跨队列依赖经各上传器 `QueueGpuWait*` 以 fence 等待建立，失败逐级传播至队列粘性失败状态（`8bc9657` 已提交；粒度仍为上传器级，REV-02/03/05 开放项见台账）。GPU→标题回读在落盘时复验 backing 身份（`uma_buffer_refresh.cpp`）。

## 8. 计算录制（core/binding/、core/cmdlist/）

链：`cmdlist_compute_opt_state.cpp` 扫描表访问集（ writers、bounds、计数器覆盖，`d7c824f` 后 pending-raw 分支按实际计数器判定）→ `PrepareComputeUavCrossAliasCopies`（`cmdlist_side_state.cpp`）以同代快照（registry 读视图 + XMem 批量物理交集，`df59f58`）生成别名传播计划，歧义重叠在录制前拒绝（ARCH-01）→ `compute_recording.cpp` 解析 UAV token 资源并录制 shadow copy → root VA 查表缓存（`binding_root_tables.cpp`，按注册代次精确地址）→ 派发经翻译根绑定 → 派发后 `PropagateSelectiveComputeUavCrossAliases` 按计划复制并恢复状态（`a72912a` 后相邻范围合并、同源同目标分组转换）。只读 slot-memory 分类消费 bit21（`translated/compute_resource_access.h`、`resource_access.h`，`e6ca4a1`）。

## 9. 图形与间接绘制（core/translated_gfx/、translated/）

链：图形状态录制（`d3d12_xs_cmdlist_translated_gfx.cpp`）→ overlay/附件状态解析 → 直接绘制或 Mesh 路径经 demand PSO（冷缺失可使录制线程等待，ARCH-08）→ `translated_gfx_indirect.cpp` 解析 argument/count 缓冲、刷新引用范围、按需转换 Scarlett 记录（Y/Z 协议在转换端写 1）后发原生 ExecuteIndirect；计数缓冲复用同一刷新与保护证明（RND-01/02 已修复项）；间接钳制 live-batch 模型经 `NotifyIndirectClampBarrierOrWrite`（`d3d12_xs_internal.h:1320`）在写入/屏障时按资源失效槽位。深度/模板多平面与跨格式别名孪生在 `view_reconcile/` 与 `srv_backing/cross_format_alias_twins.cpp`。HDR 打包格式转换策略在 `scarlett_resource_format_policy.h`。

## 10. 提交、队列与完成（core/queue_state/）

链：`ExecuteCommandListsImmediate`（`queue_exec_present.cpp`）：描述符镜像同步 → UMA prologue → 上传依赖等待（tile/中性灰/translated/immediate，失败记录队列依赖失败且不提交）→ 原生 Execute → title fence 发布（写回时间线 `QueueWritebackTimeline` 与 publicationSubmitMutex 串行化）。跨队列写后读/写后写经原生 fence + CPU 发布点分离（`queue_async_sync.cpp` 的 `GpuValueSyncHub`/`HeldQueueHub`）；保留操作由 `HeldQueueHub` 按队列保序排空，`WaitForRetained` 空闲窗口 5 秒、硬上限 60 秒，超时返回 `ERROR_TIMEOUT` 并由 PresentX/SuspendX 直接返回游戏（崩溃签名对应关系见第十二、二十六轮复核，ARCH-02）。队列依赖失败为粘性首失败（`RecordQueueDependencyFailure`，`queue_async_sync.cpp:407`），后续 Signal 返回该失败。资源退休经工作线程按 fence 计数回收（comRelease 等计数）。

## 11. 呈现与捕获（scarlett_present*.h、core/queue_state/scarlett_present_impl.cpp）

链：PresentX 将标题平面翻译为桌面呈现（COMMON 状态平面，compose 模式实测为主）→ 帧计时以 present_x 源报告（`frame_stats_3d` 仅统计 3D 帧）→ 可选同步环与捕获（`scarlett_present_capture.h`）按帧号、队列与 token 关联 GBuffer 回读与最终色。FSR Xbox 遥测在 `amd_fidelityfx_xbox` 侧（§16），呈现侧 `dispatch_bypass_ok` 计数。

## 12. Shader Pack 与 PSO（translated/、scarlett_translated_shader_cache.h、ViceBox 转译器）

离线链（ViceBox `tools/shader_cache_transcoder`）：`scan_file` 扫描 DXBC 容器（SHA-256 去重）→ `scarlett_native` 解析（DXBC/FSSM/merged ES-GS）→ `victory-shader` lowering（wave/LDS/mesh/rt/直接堆分类、slot-memory 只读证明 `writes_slot_memory` 单一入口 `memory_parts`）→ `emit` 生成 DXIL 与 HostShader 元数据 → `compute_feature_mask`（bit0–21，bit21 为 CS 只读证明）→ `encode_pcsh_record` 写 PCSHPK01 包与索引（`summary.txt`/`failures.tsv`）。包差分已核（36809 条载荷相等、仅 52 条 compute 掩码差，`9eee53c`）。

运行时链：`translated_shader_cache.cpp` 索引定位 → 记录校验（目标标志、视图堆上限、已知特征掩码含 bit21、`featureMask` 与索引一致）→ 按需计划（`translated_pipeline_library.cpp`、`scarlett_compute_translation.cpp`）→ `translated_pso_scheduler.cpp` demand/预热编译落库（`.psolib` 与 `.gpr` 图形记录）→ 发布入命令列表。预热与需求共用 Prepare/TryLoad/CompileAndStore/Publish；host 以 `warm`/`warm-gfx` 离线复检（清单上限 40 条 SHA-256）。已关闭约束：运行时先行（`e6ca4a1` 03:17:25）后转译（`9eee53c` 03:17:34）。

## 13. BVH / HWRT（hwrt/、xbox_bvh_builder/）

`xbox_bvh_builder.def` 导出 Xbox BVH 构建全集（Ctor、PrebuildInfo、BuildSingle/Batched2、CopyAs、Rehydrate 各变体、CpuValidate）；shim 转发至版本化运行时 HWRT 服务（`BoxPcXsHwRtQueryApiV1`），RayQuery 提升在转译器 `lower.rs` 的 BVH 回路提升（feature bit20）与运行时 `hwrt/scarlett_hwrt.cpp` AS 生命周期。全局完成计数仅供 trace/telemetry（RND-18 记录）。

## 14. 内存域与放置（memory/、scarlett_memory_domains、scarlett_vram_budget.h）

链：`scarlett_memory_domains.cpp` 按能力选域（UMA、WB/WC、GPU_UPLOAD、DEFAULT L1、staging/readback）与压力策略 → InPlace 导入与 arena 镜像（`scarlett_arena_residency.cpp`、`scarlett_arena_transfer.cpp`）→ 页目录与原始 VA 访问（`scarlett_translated_page_directory.cpp`，槽位内存 t254/故障 u253）→ VRAM 预算（`scarlett_vram_budget.h`，local/non-local 核算）。GPU 热数据放置与预算归因未决项见 ARCH-09；页目录写窗口权限路径已修复（RND-11）。

## 15. 音频链（acphal/、chad/、xapu/、xaudio2_9/、audio_backend/）

AcpHal 导出 `AcpHalCreate`/`AcpHalAllocateShapeContexts`/`Apu*` 堆映射族与 `PcCompatAudioGetSharedHost`；CHAD 导出 XDsp 命令族；XAPU 导出命令入队/结果族；XAudio2_9 为转发 shim（导出别名至 Shim_* 实现）。共享后端 `audio_backend`：`audio_shared_host.cpp` ABI 入口 → `AudioBackendHost`（`audio_backend_host.cpp`）→ `AudioMixBus::CreatePcmStream`（`audio_mixer.cpp`）→ 形状后端 `acp_shape_backend.cpp` 向 mix bus 建 PCM 流。解码器在 `third_party`（opus/libdeflate/fast_inflate），不展开。

## 16. GDK 运行时与输入（xgameruntime/、gameinput/）

XGameRuntime 导出 `InitializeApiImpl*`/`QueryApiImpl` 与 XSystem/XUser/XGameSave/XGameUI 面（`xgr_*.cpp`）：游戏存档经 provider 根统一绝对长路径（`xgr_gamesave_storage.cpp`，历史修复已实测）、异步完成经 `xgr_async.cpp`。GameInput 导出 `GameInputCreate` 及 COM 类工厂，SDK ABI 与行为由 `gameinput_sdk_abi_test.cpp` 覆盖。

## 17. FidelityFX Xbox（amd_fidelityfx_xbox/）

双 DLL：loader（`ffxConfigure/CreateContext/DestroyContext/Dispatch/Query` + PcCompat 控制扩展）与 upscaler 转发器。链：标题 ffx 调用 → `ffx_xbox_runtime.cpp` 会话与资源集 → `ffx_xbox_game_hook.cpp` 标题 hook 集成 → 桌面 FidelityFX 运行时（mode=off 时 bypass 计数；实测呈现 1280x720→1920x1080、depth_fmt=19）。本轮次遥测见第十九轮记录。

## 18. Runner 与 ViceBox 外部工具链

BoxPCXS Runner（独立仓）：manifest 驱动启动（`pipeline/manifest.ps1`）、映射包 staging（`launch_mapped` 系列）、离线 PSO 预热（`pipeline/prewarm.ps1`、`precompile_shaders/`）、被动运行与遥测解析（`passive/telemetry_analysis.py`，含 prologue 分项）、诊断环（`diag/`）、校验器（`validators/`）。ViceBox（独立仓）：`title_hooks/`（经版本化 ABI 被 host 在首次 XMem 入口加载）、`launcher_gui/`（设置与场景：`config/scenarios/`）、`runner/`（构建与工作目录）、`tools/shader_cache_transcoder/`（§12 离线链）、`cache/`（实测产物目录，SPACE-01 对象）。

## 横切面

- 同步诊断：`scarlett_sync_diagnostics.h` 环形记录（Hold/RetainedTimeout/RecordValue64/CommandListFailure 等 kind），未激活时直接返回；崩溃记录器输出 CRASH/SYNC_TIMEOUT 帧序列。
- 遥测：phase_profile 分项（closes/compute/exec 子项）、uav_rb_prof（aliasPlan/Record 分项，`a72912a` 后）、arena 刷新与内存域计数。
- 已知缺口索引：ARCH-01 别名独立 backing、ARCH-02 局部代次与退休、ARCH-03 描述符增量发布、ARCH-05 按资源粒度等待、ARCH-06 Enhanced Barrier、ARCH-07 raw 视图偏移 ABI、ARCH-08 PSO demand 阻塞、ARCH-09 放置预算、ARCH-10 Wave 跨硬件验收、REV-02 ring 子路径、REV-03 实景计时、REV-05 粘性快照失败、SPACE-01 目录清理。

### ADDENDUM_ARCH03_WIRING_20261206

ARCH-03 在途变更接线完成（工作区，未提交）：采样器路径已同构接线（descriptor_tables.cpp:5207-5219，VisitResetDescriptorPages 逐页以 pageComplete 回调，失败回退全范围并置 mirrorWatchNeedsRescan_）；SyncDirectMirroredSamplerRange 的 outComplete 已有调用方（5213、5217 行）。新增回归 TestMirroredHeapWriteWatchRecovery（test_binding_uma_coherency.cpp，+165 行）：以 FailAfterReset/ProtectAfterReset/PauseAfterReset 注入模拟重置后失败、页保护与并发第二同步，断言保护期间同步数为 0、恢复后为 1 且已发布。结论：第二十七轮记录的未接线中间态已消除；ARCH-03 待提交与构建验证后复验关闭。
### ADDENDUM_RECORDER_20261206

uma_upload_recorder.h 在途变更复核（工作区，未提交）：1) 注册表改为不可变快照发布（shared_ptr<const UploaderList>），提交路径仅加载快照逐项 lock，无互斥量、无分配；原 snapshotFailed 的 E_OUTOFMEMORY 返回路径在此注册表上消除（REV-05 子路径关闭条件待提交后复验；中性灰池与 translated 槽位快照仍有同类分配失败传播）。注册时分配失败则该 uploader 回退同步上传（安全方向）。2) RecordImmediateUpload 统一 ring 与同步路径的录制：Reset 失败或 Close 失败时丢弃记录器（D3D12 对 Close 失败的列表永久拒绝 Reset，丢弃正确）；ring 路径的 SweepCompletedRingSlots 弃值改为 sweepOrFail 传播。3) 依赖等待失败路径未变：Close 后等待失败仍返回错误且不登记槽位 fenceValue/staging，该子路径恢复语义仍未两立（REV-02 保持开放）。
### ADDENDUM_ARCH03_BUILD_20261206

ARCH-03 工作区构建未通过（03:36）：audit-fixes-build-20261206-033624.log 记录 descriptor_tables.obj 编译失败（error C2187，行 34），ninja 以退出码 2 停止。复核时磁盘上第 34 行为干净 ASCII 的 std::array<PVOID, 1024u> small{};（逐字节已核），失败疑为编辑中途状态，但构建结论以主代理重新构建落盘为准。在构建通过前 ARCH-03 不关闭。
### ADDENDUM_HELD_QUEUE_CHAIN_20261206

保留队列完整链路核对（queue_async_sync.cpp）：入队 TryEnqueueExecBatch（718 行起）批次合并仅当后续列表无记录等待（745 行），op.waits 取首列表等待（755-756 行），追加至队尾（689 行）；排空仅处理队首（1223 行 front），Exec 就绪判定为全部 waits 经 GpuValueSyncHub::TryResolveWait（1235-1241 行：先观测生产者完成再采样内存 581 行、混合 QWORD 保守拒判 595 行、跨队列补 fence 等待 611-616 行；ValueWaitSatisfiedByValue 368-384 行比较枚举与掩码核对无误）。未就绪且未过期则停泊（1274 行），仅由 blocker fence 或 recheckNeeded 唤醒。由此可由构造证明：消费者批次先于生产者批次入队同一队列时，队首消费者等待的生产者永居队后、永不执行，只能经空闲窗口超时（WaitForRetained 941 行）或 DrainForcedWait 依赖失败（1335 行）收场。单线程程序序提交不会出现该乱序（生产者批次必先入队）；多线程并发提交时入队锁序决定次序。崩溃轮次 9150 等待值的实际生产者归属仍无记录，不在此断言；修复方向：入队时检测等待生产者是否在同队列后序操作中，或排空允许在生产者就绪后越序执行并保持 fence 顺序。ARCH-02 保持开放。
### ADDENDUM_GAP_DIAG_AND_BUILD_20261206

AliasTableScanGap 诊断增补（工作区，未提交）：ScanTableAliasAccessInto 新增可选 gap 输出（首因保留），覆盖 mirror-scan-unavailable、unknown-token-kind、uav-resource-unresolved、uav-counter、non-token-slot、table-bytes-unreadable 与兜底 unrecognized-table-token；compact UAV 列表的相对槽位按顺序以 memcmp 前进匹配重建，重复描述符保留相异槽位。核对结论：access.complete/cacheable 语义与增补前一致（非 token 判定抽为 hasTokenBytes、前缀计数等价），本增补为纯诊断，不改变扫描结果，支持 ARCH-02 untracked-writer 归因。

ARCH-03 构建状态更新：audit-fixes-build-20261206-033812.log（03:38:12）记录 descriptor_tables.obj 再次以 error C2187（34 行）失败、ninja 退出码 2 停止，与 03:36 首次失败同位同误；磁盘上 34 行现为干净 ASCII std::array<PVOID, 1024u> small{};（逐字节已核），根因未定（疑编辑中间态），不作归因断言。第三次尝试（033858）复核时进行中。构建通过前 ARCH-03 不关闭。
### ADDENDUM_BUILD3_20261206

第三次构建（033858）更新：descriptor_tables.cpp 已通过编译（构建推进至 12/51 后停止），新失败点为 d3d12_xs_cmdlist_binding.cpp:1800 error C2660——LogComputeBufferAliasFailure 调用传入 9 个实参（含新增 coverage 字符串）而函数不接受该参数个数，ninja 以退出码 2 停止。gap 诊断的日志调用与函数签名当前不一致，须由主代理补齐签名或调用。此为编译期确定的不一致，非运行时问题断言。
### ADDENDUM_C2660_FIX_20261206

C2660 更正：LogComputeBufferAliasFailure 声明（d3d12_xs_internal.h:890-893）与定义（d3d12_xs_cmdlist_core.cpp:567-570）现均含 coverageDetails 第 9 参，与调用点一致，上一附录的参数个数不一致已在工作区消除。尚无该状态的构建落盘结论，待重新构建复验。
### ADDENDUM_PRODUCER_SPACE_20261206

9150 生产者归属（主代理台账与日志交叉证据）：等待参考值 9150 即 0x23BE。主代理 problem/README.md:9 记录 edc97459 蒙皮动态写入的别名拒绝直接导致 0x23BE 标记缺失；同轮 close_fail 日志含该 cs 的 untracked-writer 拒绝（hr=0x887A0004）。据此，崩溃等待的未满足原因是生产者派发在录制期被拒绝、标记从未写入，而非入队乱序（乱序机制为构造上可能但本轮次无证据）。ARCH-02 退休等待超时为果，ARCH-01 别名拒绝为因，两个条目保持开放指向同一修复面。

SPACE-01 进展：主代理已压缩历史审计并移除两份相同旧 PSO（其 problem/README.md:33 与渲染审计旧报告整理节）。复测：vicebox/cache 14,636.9 MB（原 15,591.7）、runner/build 4,660.9 MB（原 6,137.2），合计未清理量降至约 19.3 GB。剩余旧运行副本仍需逐项核对保留证据后清理，SPACE-01 保持开放。
### ADDENDUM_REV02_CLOSE_20261206

REV-02 关闭（244fcf6）：test_texture_layout 新增分路径失败注入并通过（audit-upload-recovery-20261206-034224.log：增量构建 3 步后 texture_layout 测试全 PASS，含 immediate Direct and Copy rings preserve retention after a failed wait）。断言覆盖：direct ring 与 copy ring 各自注入 DXGI_ERROR_INVALID_CALL 后 nextSlot 未推进、list 保留、maxSubmittedFence 未变、保留槽位与 heldBytes 不变、后续上传成功且 fence 推进；未注册 sync uploader 同路径注入通过。失败后槽位状态契约（Close 后返回错误且不登记新 fence/staging，Reset/Close 失败丢弃记录器）已由本提交实现。REV-05 仅注册表快照子路径随本提交消除分配失败传播，其余快照站点与粘性失败语义不变，保持开放。
### GOAL_UPDATE_AND_GETWRITEWATCH_20261206

目标更新（用户指令）：每轮审计必须包含三项既有工作，不得因无新提交而跳过——(1) 阅读现有代码并完整追踪至少一条链路；(2) 对照 GDKX ABI（本地镜像 d3d12_xs_abi.h、xmem/xcrdapi/xg_xs 的 .def 与 ABI 头、参考资料 references/）核查接口语义；(3) 对照微软 D3D12/Win32 官方文档核查 API 参数与返回值语义。仅记录可由代码与文档确定的结论，无确定结论时不写入。

GetWriteWatch 交叉核对（微软文档：learn.microsoft.com GetWriteWatch，返回 UINT，0 为成功，dwFlags=WRITE_WATCH_FLAG_RESET 时重置该区域写跟踪状态，粒度由出参给出）：桥接适配器 BindlessWriteWatchAdapter::QueryWriteWatchCallback（queue_exec_present.cpp:298 起）Win32 模式正确映射（reset?WRITE_WATCH_FLAG_RESET:0，rc!=0 失败，粒度透传含 0 时回退 4096），重置前先以无重置探测在无脏页时避免调用，探测后真实查询仍返回其间新写脏页，无丢失窗口；XMem 模式粒度固定 4096 与 helper 校验一致。多段模式按剩余容量逐段查询，helper 现以覆盖全区域页数容量调用，不会触发截断丢失。核对结论：适配器与官方语义一致，未发现确定缺陷；ARCH-03 增量发布方向（单次全量重置）与官方重置语义相符。
### COVERAGE_LEDGER_20261206

覆盖台账（与磁盘清单同步生成，未跟踪文件去重）：深度=逐行追踪链路并经交叉核对；链路级=入口与主流程已核、内部未逐行；清单级=仅文件与入口盘点。未达深度级的模块逐项列为后续队列，不作完整审计声明。

### boxpcxs/acphal — 9 files, 4845 lines
- acphal\acphal.cpp (411)
- acphal\acphal_abi.h (497)
- acphal\acphal_heap.cpp (567)
- acphal\acphal_internal.h (386)
- acphal\acphal_queue.cpp (463)
- acphal\acphal_scarlett.cpp (467)
- acphal\acphal_shape.cpp (1096)
- acphal\audio_trace.h (344)
- acphal\test.cpp (614)

### boxpcxs/amd_fidelityfx_xbox — 9 files, 6411 lines
- amd_fidelityfx_xbox\ffx_xbox_abi.h (141)
- amd_fidelityfx_xbox\ffx_xbox_control.cpp (346)
- amd_fidelityfx_xbox\ffx_xbox_control.h (311)
- amd_fidelityfx_xbox\ffx_xbox_game_hook.cpp (675)
- amd_fidelityfx_xbox\ffx_xbox_game_hook.h (85)
- amd_fidelityfx_xbox\ffx_xbox_runtime.cpp (3012)
- amd_fidelityfx_xbox\ffx_xbox_runtime.h (31)
- amd_fidelityfx_xbox\scarlett_ffx_xbox_shim_test.cpp (1639)
- amd_fidelityfx_xbox\upscaler_forwarder.cpp (171)

### boxpcxs/audio_backend — 23 files, 10847 lines
- audio_backend\include\pc_compat_audio\acp_shape_backend.h (177)
- audio_backend\include\pc_compat_audio\audio_backend.h (76)
- audio_backend\include\pc_compat_audio\audio_decoders.h (218)
- audio_backend\include\pc_compat_audio\audio_mixer.h (141)
- audio_backend\include\pc_compat_audio\audio_ring_buffer.h (174)
- audio_backend\include\pc_compat_audio\audio_shared_host.h (199)
- audio_backend\include\pc_compat_audio\audio_sink.h (131)
- audio_backend\include\pc_compat_audio\audio_types.h (379)
- audio_backend\include\pc_compat_audio\chad_xdsp_backend.h (179)
- audio_backend\include\pc_compat_audio\xapu_queue_backend.h (87)
- audio_backend\src\acp_shape_backend.cpp (1126)
- audio_backend\src\audio_backend_host.cpp (133)
- audio_backend\src\audio_decoders.cpp (693)
- audio_backend\src\audio_mixer.cpp (861)
- audio_backend\src\audio_shared_host.cpp (529)
- audio_backend\src\audio_sink_offline.cpp (184)
- audio_backend\src\audio_sink_wasapi.cpp (642)
- audio_backend\src\chad_xdsp_backend.cpp (1302)
- audio_backend\src\codec_internal.h (80)
- audio_backend\src\fftir_decoder.cpp (204)
- audio_backend\src\xapu_queue_backend.cpp (399)
- audio_backend\src\xma2_decoder_vendor.cpp (1730)
- audio_backend\tests\audio_backend_test.cpp (1203)

### boxpcxs/chad — 3 files, 1870 lines
- chad\chad.cpp (858)
- chad\chad_abi.h (143)
- chad\test.cpp (869)

### boxpcxs/common — 17 files, 4589 lines
- common\compute_warm_manifest.h (56)
- common\iat_patch.h (129)
- common\inline_flat_map.h (173)
- common\pc_compat_config.h (1053)
- common\pc_compat_hash.h (79)
- common\phase_profile_clock.h (139)
- common\rdna2_layout_core.h (1806)
- common\recording_pointer_set.h (84)
- common\reserve_for_append.h (29)
- common\runtime_context.h (126)
- common\scarlett_native_unwrap.h (194)
- common\scarlett_page_mapping_abi.h (45)
- common\srw_lock.h (46)
- common\system_profile_hooks.h (230)
- common\telemetry_file.h (170)
- common\title_hooks_abi.h (200)
- common\win32_file_path.h (30)

### boxpcxs/cpu_isa_compat — 3 files, 4493 lines
- cpu_isa_compat\cpu_isa_compat.cpp (3520)
- cpu_isa_compat\cpu_isa_compat.h (168)
- cpu_isa_compat\test.cpp (805)

### boxpcxs/d3d12_xs — 224 files, 235499 lines
- d3d12_xs\compute\compute_internal.h (51)
- d3d12_xs\compute\compute_root_signature.cpp (701)
- d3d12_xs\compute\compute_shader_inspector.cpp (82)
- d3d12_xs\compute\compute_wave32_dxil.h (439)
- d3d12_xs\compute\dxbc_bitcode_parser.cpp (465)
- d3d12_xs\compute\rdna2_detile_cs.cpp (2091)
- d3d12_xs\compute\rdna2_detile_cs.h (350)
- d3d12_xs\core\binding\binding_internal.h (129)
- d3d12_xs\core\binding\binding_root_tables.cpp (1108)
- d3d12_xs\core\binding\cmdlist_binding_internal.h (310)
- d3d12_xs\core\binding\cmdlist_compute_opt_state.cpp (1527)
- d3d12_xs\core\binding\compute_pso_demand.h (11)
- d3d12_xs\core\binding\compute_recording.cpp (1197)
- d3d12_xs\core\binding\descriptor_table_scan.cpp (234)
- d3d12_xs\core\binding\descriptor_table_scan.h (98)
- d3d12_xs\core\binding\pre_resolved_binding.h (211)
- d3d12_xs\core\binding\root_buffer_range.h (38)
- d3d12_xs\core\binding\translated_ia.cpp (268)
- d3d12_xs\core\binding\translated_ia.h (21)
- d3d12_xs\core\binding\uav_shadow_copy.h (203)
- d3d12_xs\core\binding\uma_root_buffer_pool.cpp (3014)
- d3d12_xs\core\binding\vertex_upload.cpp (221)
- d3d12_xs\core\cmdlist\cmdlist_barriers_queries.cpp (3122)
- d3d12_xs\core\cmdlist\cmdlist_core_internal.h (522)
- d3d12_xs\core\cmdlist\cmdlist_side_state.cpp (4762)
- d3d12_xs\core\cmdlist\cmdlist_texture_states.cpp (298)
- d3d12_xs\core\cmdlist\cmdlist_texture_states.h (81)
- d3d12_xs\core\device\device_fast_state.cpp (1276)
- d3d12_xs\core\device\device_internal.h (312)
- d3d12_xs\core\device\device_pso_creation.cpp (2183)
- d3d12_xs\core\device\device_resource_pools_cleanup.h (13)
- d3d12_xs\core\device\scarlett_resource_registry.cpp (2005)
- d3d12_xs\core\queue_state\gpu_keep_awake.cpp (583)
- d3d12_xs\core\queue_state\gpu_keep_awake.h (17)
- d3d12_xs\core\queue_state\queue_async_sync.cpp (2900)
- d3d12_xs\core\queue_state\queue_async_sync.h (417)
- d3d12_xs\core\queue_state\queue_diagnostics.cpp (704)
- d3d12_xs\core\queue_state\queue_execution_metrics.h (59)
- d3d12_xs\core\queue_state\queue_exec_present.cpp (4060)
- d3d12_xs\core\queue_state\queue_recorded_sync.h (55)
- d3d12_xs\core\queue_state\queue_state_internal.h (131)
- d3d12_xs\core\queue_state\queue_submission_packet.h (103)
- d3d12_xs\core\queue_state\queue_value_index.h (71)
- d3d12_xs\core\queue_state\scarlett_command_submission.cpp (2468)
- d3d12_xs\core\queue_state\scarlett_present_impl.cpp (1675)
- d3d12_xs\core\queue_state\scarlett_timestamp_readback.cpp (971)
- d3d12_xs\core\translated_gfx\direct_bindless_shadow_sync.h (616)
- d3d12_xs\core\translated_gfx\translated_gfx_caches.cpp (2302)
- d3d12_xs\core\translated_gfx\translated_gfx_indirect.cpp (1534)
- d3d12_xs\core\translated_gfx\translated_gfx_internal.h (389)
- d3d12_xs\core\uma\scarlett_vram_budget.cpp (1130)
- d3d12_xs\core\uma\uma_budget_trim.cpp (467)
- d3d12_xs\core\uma\uma_budget_trim.h (30)
- d3d12_xs\core\uma\uma_buffer_refresh.cpp (3962)
- d3d12_xs\core\uma\uma_buffer_refresh.h (389)
- d3d12_xs\core\uma\uma_buffer_refresh_internal.h (736)
- d3d12_xs\core\uma\uma_buffer_refresh_state.cpp (2954)
- d3d12_xs\core\uma\uma_buffer_refresh_tables.cpp (994)
- d3d12_xs\core\uma\uma_native_root_cbv.h (207)
- d3d12_xs\core\uma\uma_sync_shared.h (42)
- d3d12_xs\core\uma\uma_texture_ahead.cpp (2666)
- d3d12_xs\core\uma\uma_texture_ahead.h (194)
- d3d12_xs\core\cmdlist_telemetry.cpp (1636)
- d3d12_xs\core\cmdlist_telemetry.h (93)
- d3d12_xs\core\d3d12_xs_cmdlist_binding.cpp (2858)
- d3d12_xs\core\d3d12_xs_cmdlist_copy.cpp (1551)
- d3d12_xs\core\d3d12_xs_cmdlist_core.cpp (3011)
- d3d12_xs\core\d3d12_xs_cmdlist_graphics_state.cpp (409)
- d3d12_xs\core\d3d12_xs_cmdlist_ia.cpp (228)
- d3d12_xs\core\d3d12_xs_cmdlist_translated_gfx.cpp (3892)
- d3d12_xs\core\d3d12_xs_device.cpp (2396)
- d3d12_xs\core\d3d12_xs_device_descriptor_io.cpp (205)
- d3d12_xs\core\d3d12_xs_device_residency.cpp (93)
- d3d12_xs\core\d3d12_xs_device_resources.cpp (3198)
- d3d12_xs\core\d3d12_xs_exports.cpp (1769)
- d3d12_xs\core\d3d12_xs_internal.h (2333)
- d3d12_xs\core\d3d12_xs_queue_state.cpp (478)
- d3d12_xs\core\d3d12_xs_runtime.cpp (1328)
- d3d12_xs\core\dred_dump_common.h (513)
- d3d12_xs\core\gpu_pass_profiler.h (625)
- d3d12_xs\descriptors\descriptor_cbv_lifetime.cpp (135)
- d3d12_xs\descriptors\descriptor_heaps.cpp (573)
- d3d12_xs\descriptors\descriptor_materialization.cpp (3091)
- d3d12_xs\descriptors\descriptor_mirror_stores.cpp (2949)
- d3d12_xs\descriptors\descriptor_pending_commit.cpp (1255)
- d3d12_xs\descriptors\descriptor_raw_views.cpp (405)
- d3d12_xs\descriptors\descriptor_seh.h (129)
- d3d12_xs\descriptors\descriptor_shadow_pool.cpp (2900)
- d3d12_xs\descriptors\descriptor_tables.cpp (5453)
- d3d12_xs\descriptors\descriptor_views.cpp (2029)
- d3d12_xs\descriptors\descriptor_writes.cpp (965)
- d3d12_xs\descriptors\dirty_slot_tracker.h (34)
- d3d12_xs\descriptors\synthetic_descriptor.h (13)
- d3d12_xs\hwrt\scarlett_hwrt.cpp (3018)
- d3d12_xs\hwrt\scarlett_hwrt.h (152)
- d3d12_xs\material\material_stream_parser.cpp (234)
- d3d12_xs\material\scarlett_stream_parser.h (38)
- d3d12_xs\memory\resource_alias_manager.h (841)
- d3d12_xs\memory\scarlett_arena_refresh_mask.h (29)
- d3d12_xs\memory\scarlett_arena_residency.cpp (3484)
- d3d12_xs\memory\scarlett_arena_transfer.cpp (1234)
- d3d12_xs\memory\scarlett_backing_budget.h (138)
- d3d12_xs\memory\scarlett_fault_backlog.h (75)
- d3d12_xs\memory\scarlett_mapped_identity.h (332)
- d3d12_xs\memory\scarlett_memory_domains.cpp (1360)
- d3d12_xs\memory\scarlett_memory_domains.h (339)
- d3d12_xs\memory\scarlett_page_directory_internal.h (1035)
- d3d12_xs\memory\scarlett_page_epochs.h (613)
- d3d12_xs\memory\scarlett_readback_ranges.h (42)
- d3d12_xs\memory\scarlett_resource_pool_core.h (1092)
- d3d12_xs\memory\scarlett_texture_readback.cpp (1648)
- d3d12_xs\memory\scarlett_texture_readback.h (160)
- d3d12_xs\memory\scarlett_translated_page_directory.cpp (1979)
- d3d12_xs\memory\scarlett_translated_page_directory.h (455)
- d3d12_xs\memory\scarlett_upload_policy.h (281)
- d3d12_xs\memory\scarlett_write_watch_journal.cpp (3998)
- d3d12_xs\memory\scarlett_write_watch_journal.h (549)
- d3d12_xs\overlay\f1_control_panel.cpp (2270)
- d3d12_xs\overlay\f1_control_panel.h (222)
- d3d12_xs\srv_backing\cross_format_alias_twins.cpp (877)
- d3d12_xs\srv_backing\srv_backing_decode.cpp (3693)
- d3d12_xs\srv_backing\srv_backing_formats.h (760)
- d3d12_xs\srv_backing\srv_backing_layout.h (606)
- d3d12_xs\srv_backing\srv_backing_reclaim_pool.h (207)
- d3d12_xs\srv_backing\srv_backing_resident_mips.h (101)
- d3d12_xs\srv_backing\srv_backing_uma_texture.cpp (2907)
- d3d12_xs\srv_backing\srv_backing_uma_texture.h (1057)
- d3d12_xs\srv_backing\srv_backing_uma_texture_pools.cpp (1620)
- d3d12_xs\srv_backing\srv_backing_upload.cpp (1812)
- d3d12_xs\srv_backing\srv_backing_upload.h (887)
- d3d12_xs\srv_backing\srv_backing_xcrdapi_notify.h (974)
- d3d12_xs\srv_backing\uma_reserved_tile_pool.h (1651)
- d3d12_xs\translated\compute_dispatch_geometry.h (22)
- d3d12_xs\translated\compute_resource_access.h (107)
- d3d12_xs\translated\graphics_resource_access.h (98)
- d3d12_xs\translated\graphics_warm_record.h (143)
- d3d12_xs\translated\pipeline_cache_file.h (145)
- d3d12_xs\translated\resource_access.h (84)
- d3d12_xs\translated\translated_depth_plane_blit.cpp (867)
- d3d12_xs\translated\translated_depth_plane_blit.h (121)
- d3d12_xs\translated\translated_graphics_bridge.cpp (3527)
- d3d12_xs\translated\translated_graphics_bridge.h (614)
- d3d12_xs\translated\translated_indirect_clamp.cpp (1800)
- d3d12_xs\translated\translated_indirect_clamp.h (547)
- d3d12_xs\translated\translated_indirect_shader.h (322)
- d3d12_xs\translated\translated_pipeline_library.cpp (1617)
- d3d12_xs\translated\translated_pipeline_library.h (669)
- d3d12_xs\translated\translated_pso_internal.h (68)
- d3d12_xs\translated\translated_pso_scheduler.cpp (3691)
- d3d12_xs\translated\translated_rectlist.cpp (1703)
- d3d12_xs\translated\translated_rectlist.h (230)
- d3d12_xs\translated\translated_root_indexed_views.h (440)
- d3d12_xs\translated\translated_root_signature_cache.cpp (849)
- d3d12_xs\translated\translated_root_signature_cache.h (184)
- d3d12_xs\translated\translated_runtime_helpers.h (610)
- d3d12_xs\translated\translated_shader_cache.cpp (2156)
- d3d12_xs\uma_upload\uma_payload_digest.h (172)
- d3d12_xs\uma_upload\uma_subresource_transfer.h (110)
- d3d12_xs\uma_upload\uma_texture_transfer_plan.h (541)
- d3d12_xs\uma_upload\uma_upload_detile.h (299)
- d3d12_xs\uma_upload\uma_upload_layout.h (403)
- d3d12_xs\uma_upload\uma_upload_memory.h (707)
- d3d12_xs\uma_upload\uma_upload_recorder.h (846)
- d3d12_xs\uma_upload\uma_upload_staging.h (330)
- d3d12_xs\uma_upload\uma_upload_uploader.h (389)
- d3d12_xs\view_reconcile\common.h (120)
- d3d12_xs\view_reconcile\desc_synthesis.h (867)
- d3d12_xs\view_reconcile\dsv.h (107)
- d3d12_xs\view_reconcile\format_tables.h (198)
- d3d12_xs\view_reconcile\half_views.h (210)
- d3d12_xs\view_reconcile\half_views_types.h (263)
- d3d12_xs\view_reconcile\packed_hdr.h (129)
- d3d12_xs\view_reconcile\packed_hdr_backing.h (59)
- d3d12_xs\view_reconcile\rtv.h (191)
- d3d12_xs\view_reconcile\srv.h (479)
- d3d12_xs\view_reconcile\test_packed_hdr_srv.cpp (886)
- d3d12_xs\view_reconcile\uav.h (546)
- d3d12_xs\d3d12_xs_abi.h (294)
- d3d12_xs\scarlett_attachment_binding.h (242)
- d3d12_xs\scarlett_command_allocator.h (792)
- d3d12_xs\scarlett_command_recording.h (99)
- d3d12_xs\scarlett_command_stream.h (192)
- d3d12_xs\scarlett_command_submission.h (449)
- d3d12_xs\scarlett_compute_binding.h (689)
- d3d12_xs\scarlett_compute_translation.cpp (178)
- d3d12_xs\scarlett_compute_translation.h (100)
- d3d12_xs\scarlett_descriptor_bridge.h (5263)
- d3d12_xs\scarlett_fallback_sampler_heap.h (76)
- d3d12_xs\scarlett_fence.h (396)
- d3d12_xs\scarlett_fence_wait.h (139)
- d3d12_xs\scarlett_frame_timing.h (314)
- d3d12_xs\scarlett_gpu_shared_memory.h (1812)
- d3d12_xs\scarlett_gpu_written_tracker.h (1339)
- d3d12_xs\scarlett_native_transfers.h (607)
- d3d12_xs\scarlett_pipeline_binding.h (1335)
- d3d12_xs\scarlett_present.cpp (361)
- d3d12_xs\scarlett_present.h (403)
- d3d12_xs\scarlett_present_capture.h (925)
- d3d12_xs\scarlett_render_binding.h (217)
- d3d12_xs\scarlett_resource_bridge.h (796)
- d3d12_xs\scarlett_resource_format_policy.h (1442)
- d3d12_xs\scarlett_resource_proxy.h (1234)
- d3d12_xs\scarlett_resource_registry.h (615)
- d3d12_xs\scarlett_sha256.h (145)
- d3d12_xs\scarlett_srv_backing.h (666)
- d3d12_xs\scarlett_sync_diagnostics.h (237)
- d3d12_xs\scarlett_timestamp_readback.h (218)
- d3d12_xs\scarlett_translated_shader_cache.h (2038)
- d3d12_xs\scarlett_vertex_binding.h (368)
- d3d12_xs\scarlett_vram_budget.h (345)
- d3d12_xs\test.cpp (3458)
- d3d12_xs\test_allocator_fences.cpp (1005)
- d3d12_xs\test_binding_uma_coherency.cpp (10523)
- d3d12_xs\test_fault_backlog.cpp (112)
- d3d12_xs\test_indirect_payload.cpp (1627)
- d3d12_xs\test_page_directory_refresh.cpp (4021)
- d3d12_xs\test_pcsh_contract.cpp (1222)
- d3d12_xs\test_placement_policy.cpp (1217)
- d3d12_xs\test_pso_pipeline.cpp (3149)
- d3d12_xs\test_queue_sync.cpp (797)
- d3d12_xs\test_recording_cpu.cpp (650)
- d3d12_xs\test_sdk_abi.cpp (257)
- d3d12_xs\test_texture_layout.cpp (3915)
- d3d12_xs\test_uma_write_watch_cpu.cpp (1268)

### boxpcxs/gameinput — 3 files, 2022 lines
- gameinput\gameinput.cpp (1565)
- gameinput\gameinput_sdk_abi_test.cpp (116)
- gameinput\gameinput_test.cpp (341)

### boxpcxs/host — 14 files, 1827 lines
- host\exe_loader.cpp (259)
- host\exe_loader.h (26)
- host\host_status.h (16)
- host\main.cpp (112)
- host\pe_image.cpp (361)
- host\pe_image.h (88)
- host\static_tls.cpp (386)
- host\static_tls.h (13)
- host\test_context.cpp (70)
- host\test_exe.cpp (155)
- host\test_module.cpp (45)
- host\test_pe.cpp (135)
- host\title_identity.cpp (153)
- host\title_identity.h (8)

### boxpcxs/xapu — 3 files, 3410 lines
- xapu\test.cpp (1231)
- xapu\xapu.cpp (1959)
- xapu\xapu_abi.h (220)

### boxpcxs/xaudio2_9 — 2 files, 723 lines
- xaudio2_9\test.cpp (336)
- xaudio2_9\xaudio2_9_shim.cpp (387)

### boxpcxs/xbox_bvh_builder — 2 files, 383 lines
- xbox_bvh_builder\test.cpp (203)
- xbox_bvh_builder\xbox_bvh_builder.cpp (180)

### boxpcxs/xcrdapi — 15 files, 13215 lines
- xcrdapi\dstorage_xs_abi.h (426)
- xcrdapi\scarlett_bcpack_avx2.cpp (1013)
- xcrdapi\scarlett_bcpack_decoder.cpp (2910)
- xcrdapi\scarlett_bcpack_decoder.h (76)
- xcrdapi\scarlett_bcpack_tables.h (1678)
- xcrdapi\test.cpp (924)
- xcrdapi\xcrdapi.cpp (382)
- xcrdapi\xcrdapi_bcpack_cache.cpp (1163)
- xcrdapi\xcrdapi_bcpack_cache.h (79)
- xcrdapi\xcrdapi_decompress.cpp (2201)
- xcrdapi\xcrdapi_factory.cpp (594)
- xcrdapi\xcrdapi_file.cpp (451)
- xcrdapi\xcrdapi_internal.h (574)
- xcrdapi\xcrdapi_queue.cpp (699)
- xcrdapi\xcrdapi_write_notify.h (45)

### boxpcxs/xg_xs — 7 files, 5709 lines
- xg_xs\rdna2_fast_transfer.h (722)
- xg_xs\rdna2_microtile_simd.h (785)
- xg_xs\rdna2_tiling.h (454)
- xg_xs\rdna2_xor_equations.h (200)
- xg_xs\test.cpp (2220)
- xg_xs\xg_xs.cpp (1076)
- xg_xs\xg_xs_abi.h (252)

### boxpcxs/xgameruntime — 16 files, 6681 lines
- xgameruntime\test_gamesave.cpp (823)
- xgameruntime\test_gamesave_storage.cpp (195)
- xgameruntime\test_gameui.cpp (199)
- xgameruntime\xgameruntime.cpp (322)
- xgameruntime\xgr_async.cpp (537)
- xgameruntime\xgr_gamesave.cpp (353)
- xgameruntime\xgr_gamesave_blobs.cpp (333)
- xgameruntime\xgr_gamesave_internal.h (251)
- xgameruntime\xgr_gamesave_storage.cpp (962)
- xgameruntime\xgr_gameui.cpp (333)
- xgameruntime\xgr_internal.h (131)
- xgameruntime\xgr_sdk_abi_test.cpp (194)
- xgameruntime\xgr_services.cpp (476)
- xgameruntime\xgr_smoke_test.cpp (554)
- xgameruntime\xgr_system.cpp (617)
- xgameruntime\xgr_user.cpp (401)

### boxpcxs/xmem — 13 files, 14014 lines
- xmem\test.cpp (2038)
- xmem\xmem.cpp (622)
- xmem\xmem_audit.cpp (177)
- xmem\xmem_compat.cpp (2652)
- xmem\xmem_defer_unmap.cpp (726)
- xmem\xmem_defer_unmap.h (168)
- xmem\xmem_internal.h (1280)
- xmem\xmem_physical.cpp (1995)
- xmem\xmem_placeholder.cpp (1016)
- xmem\xmem_region_metadata.h (148)
- xmem\xmem_state.cpp (2456)
- xmem\xmem_virtual.cpp (675)
- xmem\xmem_write_watch.h (61)

### boxpcxs/third_party（vendored，仅计数）— 22 files

### vicebox/tools/shader_cache_transcoder — 59 rs files, 74981 lines
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\benches\guard_runs.rs (48)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\bitcode\census.rs (174)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\bitcode\opt.rs (3546)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\bitcode.rs (1332)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\container.rs (633)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\cube_array.rs (632)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\cube_lod_tests.rs (295)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\diff_tests.rs (1330)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\direct_heap_tests.rs (894)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\float64.rs (324)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\fold.rs (280)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\gather_tests.rs (113)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\halves.rs (148)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\host.rs (1512)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\idiom.rs (331)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\intersect.rs (704)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\intersect_tests.rs (815)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\lane_analysis.rs (400)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\link.rs (372)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\lower.rs (14288)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\lower_integer.rs (435)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\lower_lds.rs (1228)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\mod.rs (4622)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\own_bits.rs (914)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\permlane_tests.rs (554)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\probe_tests.rs (80)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\ray_query.rs (8077)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\rect.rs (491)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\round16.rs (133)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\sampler.rs (230)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\shader.rs (1351)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\size_tests.rs (422)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\threading.rs (218)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\trips.rs (449)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\validator.rs (221)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\valu_tests.rs (2889)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\view_address_tests.rs (754)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\visual_correctness_tests.rs (813)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\waterfall_tests.rs (450)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\water_tile_slots.rs (164)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\wave.rs (1388)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\emit\wave64_tests.rs (1751)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\gfx10\fields.rs (830)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\gfx10\mod.rs (522)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\gfx10\opcodes.rs (1333)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\gfx10\sp3.rs (930)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\bvh.rs (714)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\dxbc.rs (183)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\dxil.rs (211)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\io.rs (919)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\ir.rs (2330)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\lib.rs (38)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\native.rs (1272)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\resource.rs (3607)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\resource_address.rs (748)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\resource_moves.rs (173)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\spill.rs (380)
- vicebox/tools/shader_cache_transcoder\crates\victory-shader\src\structure.rs (1909)
- vicebox/tools/shader_cache_transcoder\src\main.rs (3077)

### 覆盖深度台账（2026-12-06）

深度级（逐行追踪并交叉核对）：queue_exec_present 提交/呈现等待链、queue_async_sync 的 WaitForRetained 与 HeldQueueHub 入队/排空、uma_upload_recorder 等待与注册表、rdna2 detile SubmitBatch/QueueGpuWait、uma_texture_ahead QueueGpuWait/SubmitCopyBatch 路径、tile pool 与中性灰等待、descriptor_mirror_stores 的 Inspect/计数器、compute_recording 的 token 解析、descriptor_tables 新观察重置路径、转译器 slot-memory 只读证明路径（memory_parts 全部调用方）。

链路级（入口导出与主流程已核，内部未逐行）：host 加载链（模式与合同）、xmem 别名快照路径（838-1022 已读，其余仅函数大纲）、d3d12 设备创建与 PSO 创建入口、cmdlist 屏障入口与分类、core/uma 刷新主链、srv_backing 物化侧、translated 分类消费、arena/页目录（以架构文档为基线）、hwrt 导出面、xcrdapi 解压链入口、xg_xs 布局入口、xgameruntime 服务面（存档长路径有实测修复证据）、gameinput 入口、fidelityfx 会话与遥测、audio_backend 共享主机入口、runner/vicebox 非转译器工具入口。

清单级（仅文件与导出盘点，未读内部）：cpu_isa_compat 实现内部、acphal/chad/xapu/xaudio2_9 内部、xcrdapi 解码器内部、xg_xs 公式内部、xgameruntime 各服务内部、gameinput 内部、fidelityfx 运行时内部、xbox_bvh_builder 转发内部、host loader 内部（PE/TLS 细节）、d3d12 内存域策略内部、translated PSO 调度器内部、转译器 lower.rs 其余路径、launcher_gui 与 title_hooks 内部、runner passive/validators 内部、third_party 全部。

后续队列（按最终指标关联度）：ARCH-03 构建通过后全量回归复验；xmem 物理/虚拟内部逐行；queue_async_sync 保留生产者归属诊断字段；d3d12 设备创建与资源注册内部；转译器 wave/LDS 路径；音频与运行时服务的失败传播。未完成项保持开放，不作完整审计声明。
### ADDENDUM_MULTIVA_ARCH03_COMMIT_20261206

多 VA 别名规划（22e74b8，已提交）：CollectBufferMetadataByNative 枚举同一 native 的全部注册项，ComputeAliasSnapshot 按绑定逐一生成 XMem 查询（writerBindings/bindings/spans 同序对应，UINT32 溢出有守卫）；多绑定时禁用按源自排除以收集同 native 目标，同偏移跳过、异偏移以 same-native-offset-conflict 拒绝（DXGI_ERROR_UNSUPPORTED）；单绑定缓存仅当 hasOtherNativeBindings 为假时使用。方向与 ARCH-01/02 一致：消除较新私有 Map 注册遮蔽原始标题 VA 的漏检。ARCH-01 统一 backing 与 ARCH-02 局部代次仍开放，本项不关闭。

ARCH-03 提交与构建证据：baee39c 已提交描述符接线与 TestMirroredHeapWriteWatchRecovery；audit-fixes-build-20261206-034433.log（03:47 完成）All selected module tests passed，含 WriteWatch recovery 与 serialized dirty publication 通过。主代理台账仍记无页写入跟踪堆需扫描、耗时收益待核验，故 ARCH-03 保持开放待其验证结论，不在本表关闭。
### ADDENDUM_TYPEDNULL_20261206

d077e7b 与 062d342 复核（已提交）：前者删除 BufferAliasReadView 的 latest-only TryPeekByNativeMetadata 仅有方法，统一经 CollectBufferMetadataByNative 多绑定路径，测试同步更新；后者区分有效 typed null UAV 与未解析记录：InspectCpuMirrorUav 新增 TypedNull 结果（eager 记录、desc.ViewDimension 非 UNKNOWN、无 lazy/counter/shadow 时），ResolveComputeUavTokenResource 对 TypedNull 返回 true 且 outIsNull，扫描据此排除 writer 覆盖但不置 complete=false；pending-raw 的 isNull 与 resource/counter 并存时拒绝。CreateUnorderedAccessView 守卫 (!resource && (!desc||counter) → E_INVALIDARG) 与微软文档一致：null pResource 须有有效 pDesc 定义类型（读零写丢弃），指定 counter 时 pResource 与 pDesc 均不得为 null。结论：新提交与官方语义相符，未发现确定缺陷；ARCH-02 扫描完备性中的 null-writer 假阴性已消除，ARCH-01/02 保持开放（统一 backing 与局部代次未实现）。
### ADDENDUM_ARCH03_BUILD_XMEM_20261206

ARCH-03 构建证据（040322）：audit-fixes-build-20261206-040322.log 全部模块测试通过（WriteWatch recovery、ALL TESTS PASSED），对象为提交前工作区（03:44-03:47 构建，03:49 提交 baee39c/22e74b8/634f504 同内容）。主代理台账仍记无页写入跟踪堆扫描与耗时收益待核验，ARCH-03 保持开放，不在本表关闭。

XMem 映射/释放链核对（xmem_physical.cpp）：XMemFreePhysicalPages 两遍校验（先全量验证 PFN 存在再逐页清除，重复 PFN 前置拒绝），映射事务以 SrwSharedLock(mappingLock)+UniqueLock(physicalLock) 串行（901-905 行），失败不部分生效；XMemMapPhysicalPages 先在锁外预排空重叠延迟解除（1036-1046，以 64KiB 最大页跨度保守估界），映射锁内先全量验证 PFN 并固定 section 共享引用后再安装视图，失败有回滚日志（1142-1171 行）。Scatter 与 UnmapContiguousPagesLocked 内部未逐行，列入覆盖队列后续。未发现确定缺陷。
### ADDENDUM_XMEM_SCATTER_20261206

XMem scatter 链核对（xmem_physical.cpp:1279-1518）：锁外预排空以 64KiB 最大跨度逐 VA 估界（1304-1341，分配失败即停并继续主流程）；映射锁内先全量验证 PFN（1372-1411，重复 PFN 允许以支持别名，1360 行注释），固定 section 共享引用后逐页独立视图安装（1476-1499，注释给出并发部分解除依据），失败回滚已安装页（1433-1446、1460、1496 行），结束时 Flush 代次并收尾空延迟区（1505-1506 行）。MapContiguousRunLocked 与 UnmapScatterZeroRunLocked 内部未逐行，保留在覆盖队列。04:08 更新的 telemetry/report 文件与 03:24 轮次同一 pid/elapsed，为既有产物再分析，非新运行证据。
### ADDENDUM_XMEM_MAPCHAIN_20261206

XMem 连续映射链核对（xmem_physical.cpp:11-269）：MapContiguousRunLocked 先校验运行大小溢出与 64K 对齐（22-46 行），demand-commit 视图经 AreSectionPagesCommitted/CommitViewRange/RegisterDemandCommitViewLocked 收尾（48-72 行）；占位路径先 PreparePlaceholderSlotInRegionLocked 切出精确槽位再 MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)（121-135 行），失败重新合并段（139-141 行）；映射成功后才记录映射、递增 epoch 并发布快速池位（174-176 行注释的顺序）。微软文档交叉核对：MEM_REPLACE_PLACEHOLDER 要求 BaseAddress 与 ViewSize 与占位精确一致、Offset 页对齐——代码以精确槽位准备与页大小倍数的 slotSize 满足；入口 64K 对齐检查严于文档（该标志下文档豁免 64K 对齐），属保守方向。外部占位路径失败回滚 VirtualFree（267 行起）。未发现确定缺陷；UnmapContiguousPagesLocked 内部保留在覆盖队列。
### ADDENDUM_XMEM_UNMAP_20261206

XMem 解除映射链核对（xmem_placeholder.cpp:881-960、xmem_defer_unmap.cpp:297）：UnmapContiguousPagesLocked 按现有映射裁剪 takePages，pgSize 为 0 或乘法溢出、地址加法溢出均先行拒绝（910-925、939-945 行），逐段 UnmapRangeLocked（coalesce+allowDefer）；占位恢复仅在 mapping.placeholderBacked 且 API 可用时走 UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER)（defer_unmap 297 行、placeholder 344/405 行）。微软文档交叉核对：MEM_PRESERVE_PLACEHOLDER 仅用于 MapViewOfFile3 REPLACED 占位的回退且 BaseAddress 须为映射返回基址，代码以 placeholderBacked 门控并传映射基址，一致。UnmapScatterZeroRunLocked 与 deferUnmap 工作线程内部保留在覆盖队列。未发现确定缺陷。
### ADDENDUM_CHECKFEATURE_20261206

CheckFeatureSupport 链核对（d3d12_xs_device.cpp:1944-2058）：D3D12_OPTIONS 在 Scarlett 64 字节布局下于索引 11 插入控制台 DWORD 后移位上层字段（1974-1986 行，desktop 60 字节 static_assert）；OPTIONS12 强制 EnhancedBarriersSupported=FALSE（2003 行），微软文档确认该字段为可选支持指示、应用须先查询后使用 Barrier API，报告不支持与 Agility SDK 1.6 之前恒 FALSE 的取值一致，属诚实报告；SHADER_MODEL 回退仅在 E_INVALIDARG 时按不高于请求值的候选降序重试（2016-2041 行），成功才回写；FORMAT_SUPPORT/MULTISAMPLE/FORMAT_INFO 经 DepthStencil 格式翻译后查询并还原原格式（1960-1969 行）。未发现确定缺陷。ARCH-06 仍开放：报告不支持不等于实现增强屏障语义，legacy 降级路径不变。
### ADDENDUM_XMEM_UNMAP_INTERNALS_20261206

XMem 解除内部链核对（xmem_placeholder.cpp:962-1014、xmem_defer_unmap.cpp:294-320）：UnmapScatterZeroRunLocked 以首地址页大小为基准合并连续 PFN=0 且地址连续、页大小相同的运行，maxPossiblePages 由剩余地址空间界定防溢出（985-1002 行），pgSize 为 0 或溢出先行拒绝；ExecuteOsUnmap 按 placeholderBacked 选择 UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) 或 UnmapViewOfFile（297-304 行），与上一轮微软文档语义一致；item.section 在 defer 锁外重置（319 行）。一处确定观察：OS 解除失败时仅限量 trace 后仍按完成批计账（305-317、322 行起），不重试、不保留跟踪，属失败即泄漏 OS 视图的窄路径（正常入队地址下失败概率低），记录为低严重度已知行为，不另立条目。GDK 导出面 XMemMapPhysicalPagesScatter 在 xmem.def 内，与实现签名一致。
### ADDENDUM_DEVICE_CREATE_20261206

设备创建链核对（d3d12_xs_exports.cpp:1165-1358）：CreateXboxDevice 先置空输出（1174 行）后 ValidateAndNormalizeCreateParams 校验参数；调试层启用受 PC_COMPAT_D3D12_DEBUG 显式关闭覆盖（1189-1214 行），桌面设备由 CreateBestDesktopDevice 协商（1227 行，内部未逐行）；Scarlett 版本且 IID 为 ID3D12Device11 时构造资源注册表、描述符桥、SRV backing、UMA 上传器与 VRAM 预算（1257 行起，OOM 逐项返回），静态采样器预热在 host-warm 路径失败即退出进程（1285-1293 行），普通路径仅记录结果。本地 ABI 声明 ppvDevice 为 _COM_Outptr_ 非可选（d3d12_xs_abi.h:288-292），实现对空指针返回 E_POINTER 与该声明一致；微软桌面 D3D12CreateDevice 的空输出探测语义（S_FALSE）属桌面 ABI，两者不混同。未发现确定缺陷；多包装同一桌面设备时的注册表分裂风险未验证（无双创建证据），不立条目。
### ADDENDUM_BUILD_PASS_PCSH_20261206

构建通过证据（041258）：audit-fixes-build-20261206-041258.log 为增量构建（7 步：side_state、cmdlist_binding、binding 测试重编链接）后运行测试，ALL TESTS PASSED（Xbox ABI and host entry verified with 0 leaks）。C2660 签名修正后的工作区可编译且 binding 套件通过；此前 034433 全量构建亦通过。ARCH-03 仍保持开放，待主代理核算耗时收益（其台账待验证项），非构建问题。

PCSH 编码双边核对（转译器 main.rs:600-694 与运行时 ParsePcshRecord）：记录头固定 108 字节（magic、版本、阶段、targetFlags、viewHeapLimit、rawViewsBase、计数族、SHA-256、DXBC hash、featureMask 末位 104 偏移），debug_assert 锁定；版本选择 v4（TLAS 绑定）/v3（half_views）/基线，TLAS 槽断言 230..=241 且与 root_srvs 双向对应、至多 12 项；trailer 尺寸公式与版本对应。运行时按 targetFlags 与包头一致性、已知特征掩码（含 bit21）与索引 featureMask 相等逐项拒绝。未发现确定缺陷。
### ADDENDUM_DEVICE_CREATE_CHAIN_20261206

CreateBestDesktopDevice 链核对（d3d12_xs_exports.cpp:760-919）：显式适配器直接走特征阶梯（12_0→11_1→11_0，桌面 ID3D12Device）并以 IsSoftwareAdapter 标注 WARP（842-849 行）；枚举路径经 Factory6 高性能偏好枚举、跳过软件适配器（GetDesc1 失败时不跳过），无硬件时 EnumWarpAdapter 回退，最后默认适配器创建兜底（861-918 行）。微软文档交叉核对：EnumAdapterByGpuPreference 为 IDXGIFactory6 方法、EnumWarpAdapter 为 Factory 其一方法，调用形态正确。确定观察（低严重度）：默认适配器兜底成功时 outIsWarp 无条件置 false（914-916 行），若默认适配器实际为软件适配器则 IsWarpFallback 误报；显式适配器路径无此问题。不另立条目，记为已知小疵。
### ADDENDUM_WAVE_DECISION_20261206

转译器 Wave 决策链核对（victory-shader emit/lower.rs:1330-1463）：native wave64 且 host_max_wave==32 时，跨半波指令（v_mbcnt、v_readlane/writelane、ds_(b)permute、mask 作数据、lane-constant mask、has_live_wide）与 LDS 共享条件决定降至 WaveSize(32) 与否；降级需满足无跨越且（group≤32 或 LDS≤0），或经 all_lane_blocks/lds_meetings 证明 LDS 访问可加组屏障，且交换/波基 scratch 计入后 LDS 总量 ≤8192 DWORD（1396 行，D3D12 32KiB 组共享上限）；wave_size 仅在 console_lanes 或单波且有 LDS 时发出（1461-1463 行）。|= 运算符优先级的父子条件（1341 行 console_lanes || one_wave && lds>0）与 1461 行同式，Rust 中 && 高于 ||，语义一致。未发现确定缺陷；跨半波 lowering 的逐指令证明（host_wave_op/exchange）未在本轮逐行展开，保留在覆盖队列。
### ADDENDUM_ALIAS_WINDOW_20261206

4cf5a4a 别名查询范围限定复核（已提交）：AliasWriteWindow 为同源全部 writer 区间的并集（GetAliasWriteWindow，含 UINT64_MAX 哨兵整窗），Capture 与乐观 Collect 两条路径均按窗口与绑定宽度的交集查询且偏移回加一致（ResolveBufferAliasTargets 3152-3155 行 collect 以 window.begin 平移）；BindingsForWriter 仅含已入队绑定，SpansForBinding 索引与查询顺序对齐；多绑定时 excluded 置空以收集同 native 目标，hasOtherBindings 以收集时全量绑定数判定保守保留。缓存写入与 noAlias 标记均新增 coversAllBindings 门控（窗口覆盖全部绑定宽度时才成立），窄观察不再抑制后续更宽 writer。未发现确定缺陷；ARCH-01/02 保持开放（统一 backing 与局部代次未实现）。
### ADDENDUM_WAVE_OPS_20261206

转译器 host_wave_op/join_halves 核对（victory-shader emit/lower.rs:2176-2295）：前缀求和 inclusive 时结果加自身值（2199-2200 行），与 WaveActivePrefixSum 包含语义一致；非求和前缀直接报错（2205 行）；Or/And/Xor 走 waveActiveBit，Min/Max/Add 走 waveActiveOp（参数码与符号性成对）；join_halves 对 Add/Or/And/Xor 用普通二元运算，Min/Max 用 binary.f32/i32 码（2250-2259 行注释码表），全部经 dxil.dll 校验门（构建日志 Validator DLL）与 wave64 测试套件（03:47 构建通过）。未发现确定缺陷；paired_shape 后半（2296 行起）与 exchange 路径未逐行，保留在覆盖队列。04:18 更新的遥测/报告文件为 03:24 轮次同一 pid/elapsed 的再分析，非新运行。
### ADDENDUM_PAIRED_PREFIX_20261206

paired_shape 后半核对（lower.rs:2296-2317）：前缀路径 mine=lo 前缀、theirs=hi 前缀、below=lo 全量，upper 结果 theirs+below（2304-2307 行），inclusive 与 exclusive 两种语义均成立（host_wave_op 前缀仅接受 AddU/AddF，2205 行拒绝其余）；归约路径两半各自全波归约后 join_halves，结果双份返回（2310-2313 行）。half_sum/half_tree（2349 行起）：非满波、非全 lane 运行拒绝，2 的幂伙伴 lane 蝶形累加，partial 时以 ballot 首 lane 语义凑 +0（2392-2418 行）。未发现确定缺陷；paired/exchange 其余分支保留在覆盖队列。轮询：无新提交（062d342/9eee53c），无新实测产物。
### ADDENDUM_EXCHANGE_HALVES_20261206

跨半波 LDS 交换核对（lower.rs:4908-4963）：无 exchange 配置或小线程组返回 (mine, 0)；half-wave 本地执行按 console_lane≥32 选择各自半边（4921-4924 行）；配对路径按 console_lane>>5 写入自身半槽、组屏障后读两半、再次组屏障后返回（4934-4944 行，二次屏障保证下一次写入前全部读取完成）；exchange_pair 以 console_thread>>6 索引每 console wave 两槽（4956-4960 行），与分配 2*ceil(group/64)（1403 行）一致。未发现确定缺陷；meeting_mode 与 barrier 模式的逐值核对未展开，保留在覆盖队列。
### ADDENDUM_MEETING_MODE_20261206

meeting_mode 核对（lane_analysis.rs:287-289）：默认 1|8（组等待+共享内存 fence），VICTORY_GROUP_SYNC=0 时 8（仅 fence）；DXIL barrier 操作模式由 dxil.dll 校验门覆盖（整包翻译 validate=true）。lds_meetings 含已文档化近似（304 行）：同一区域内两半写同一 LDS dword 被假定不发生；该假定违反时两宿主波无屏障写同一 dword 为竞态，与控制台 lane 序确定性结果不一致。属代码自认的 shortcut，非新发现缺陷，记录于此以备跨波用例出现时定位；ARCH-10 保持开放。
### ADDENDUM_HOST_MAIN_20261206

host 入口链核对（host/main.cpp:82-112）：wmain 按 play-module/inspect/play-exe/prepare-exe/run-prepared-exe/warm/warm-gfx 分发，异常收敛返回 1，未知模式打印用法返回 2；RunModule 要求 .dll 扩展、经 TitleMapping::Load 后校验 TitleImageRange 基址与模块句柄一致才解析 BoxPcXsTitleMainV1（24-33 行），模块进程级常驻不卸载（34-36 行）；WarmPipelines 要求无标题进程、pack/manifest 绝对路径且为普通文件，LoadLibraryExW 以 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 仅从 exe 目录加载 d3d12_xs.dll（57-59 行）。微软文档交叉核对：DLL_LOAD_DIR 要求完全限定路径且将 DLL 所在目录置于依赖搜索首位，DEFAULT_DIRS 为推荐安全集、标准搜索路径不搜，代码传绝对路径与注释一致。TitleMapping::Load 与 exe_loader 内部未逐行，保留在覆盖队列。未发现确定缺陷。
### ADDENDUM_TITLEMAPPING_LOAD_20261206

TitleMapping::Load 链核对（host/exe_loader.cpp:49-79）：单次加载守卫（mappedPath 非空返回 nullptr）、absolute 路径解析后以 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|DEFAULT_DIRS 加载（54-55 行，与上一节微软文档语义一致），成功后原子发布 module；Query 先原子读、回退 GetModuleHandleW 全路径（60-65 行）；QueryPath 缓冲不足时截断并以 capacity+ERROR_INSUFFICIENT_BUFFER 返回（70-74 行），充足时含结尾零复制并清错误（76-78 行）。PreparedFile 析构对 ACCESS_DENIED/SHARING_VIOLATION 短暂重试删除（23-35 行），Quote 对尾随反斜杠翻倍（41-46 行）符合命令行引用规则。未发现确定缺陷；LaunchExecutable/RunPreparedExecutable 内部保留在覆盖队列。
### ADDENDUM_HOST_LAUNCH_20261206

LaunchExecutable/RunPreparedExecutable 链核对（exe_loader.cpp:97-239）：PrepareExecutableFile 以 CREATE_NEW 独占创建派生镜像（113 行，从不覆盖），预定尺寸后按计划补丁与原文交替流式写入，任一步失败由 PreparedFile 析构回滚删除（111、150 行所有权转移）；LaunchExecutable 以 QPC+pid+attempt 唯一临时名 beside 源文件（163-173 行），检查与 CREATE_NEW 竞争时失败不覆盖，CreateProcessW 命令行经 Quote 转义且工作目录为源目录（183-189 行），无限等待并传播子进程退出码（194-198 行）；RunPreparedExecutable 加载前以只读映射逐字节验证派生镜像确为原镜像的准备结果（210-214 行），入口页经 VirtualQuery 核对 AllocationBase/提交状态/可执行保护（221-227 行）后绑定 TLS 与身份导入（228-231 行）。未发现确定缺陷；240 行后线程启动段未逐行，保留在覆盖队列。
### ADDENDUM_TITLE_THREAD_20261206

标题线程启动核对（exe_loader.cpp:239-258）：CreateThread 以 STACK_SIZE_PARAM_IS_A_RESERVATION 与 PE stackReserve 创建线程（244-250 行），线程内先 AttachExecutableTls 再调用标题入口（246-249 行），TitleStart 栈对象在 WaitForSingleObject Join 后才失效（252 行前不返回，正常路径无生命周期问题）。一处确定观察（低严重度、窄路径）：WaitForSingleObject 非 WAIT_OBJECT_0 时直接返回而不 Join（252-253 行），此时线程若仍在运行则继续读取已失效栈帧上的 TitleStart；该失败模式在无限等待下仅 WAIT_FAILED 可达（句柄已判非空），实际可达性极低，记录备查，不另立条目。
### ADDENDUM_STATIC_TLS_20261206

BindExecutableTls 链核对（static_tls.cpp:202-356）：扫描可执行节中的固定槽 TLS 加载模式，reg==4（栈寄存器）确定性拒绝（256 行），跨页站点经 VirtualQuery 缓存复核，全部站点 rel32 可达性在发布任何补丁前预检（299-307 行）；桩区填充后设可执行只读并刷新指令缓存（308-317 行）；按连续页跨度成对 VirtualProtect 补丁（call rel32+4 字节 NOP）后恢复原保护并刷新（320-347 行）；TLS 索引最后清零（351 行）。一处确定观察（低严重度）：跨度中途失败（如 ReplaceBytes 失败）直接返回、不回滚已补丁跨度且该跨度页保护停留在 PAGE_READWRITE；因绑定失败即终止启动（入口不执行），实际影响限于退出前镜像状态，不构成运行时错误。AttachExecutableTls 回调数组逐项 Within 与可执行页校验（365-372 行）。未发现其他确定缺陷。
### ADDENDUM_TLS_ATTACH_20261206

AttachExecutableTls/NotifyTitle 核对（static_tls.cpp:173-386）：回调数组逐项 Within 与可执行页校验后以 first 替换空表头（365-372 行）；callbacks 先发布、attached 原子发布在后（376、381 行），第二重 attached/module 双守卫覆盖发布窗口（374 行）；HostTlsNotice 仅 attached 时转发线程通知、进程分离 exchange 单次（184-193 行），回调内无分配与锁，NotifyTitle 按 count 逐项以 first/数组元素调用（175-178 行）。未发现确定缺陷。
### ADDENDUM_DEVICE_TAIL_20261206

设备创建尾段核对（d3d12_xs_exports.cpp:1359-1468）：VA 变异回调直达描述符桥、CBV restage 与延迟纹理物化回调均在 backing 为空时失败返回，物化成功但无资源时返回 S_FALSE 而非伪造成功（1414-1416 行）；bindless 过滤依次核查整资源已写、注册表 peek 与已知跳过集（1430-1444 行）；activePassShared 分配失败被吞为空指针（1451-1452 行），后续诊断输出以三元判空（1468 行），生命周期状态仍完整构造。未发现确定缺陷。
### ADDENDUM_DEVICE_TAIL2_20261206

设备创建收尾核对（d3d12_xs_exports.cpp:1476-1553）：ScarlettDevice 以 nothrow new 构造（引用计数初值 1），空指针返回 E_OUTOFMEMORY；驱逐与回收回调的 ctx 为 view 持有的 lifecycleState 裸指针，回调宿主（srvBacking/vramBudget）同属该 view，生命周期一致无悬空；输出指针于全部构造完成后一次性发布（1550 行）。未发现确定缺陷。设备创建链至此覆盖：参数校验→桌面协商→注册表/桥/预算构造→回调接线→对象发布。
### ADDENDUM_CREATE_PARAMS_20261206

创建参数校验核对（d3d12_xs_exports.cpp:662-758）：空参数填文档默认值；Version 超上限拒绝、0 归一为 SDK 版本；哨兵尺寸先归一再做范围与对齐校验（环形队列下限/上限/64KiB 对齐、scratch 上限与对齐、DXR 栈指针与覆盖尺寸互斥、放大着色器缓冲上限与对齐）；输出仅成功时赋值，失败保持零值。未发现确定缺陷。
### ADDENDUM_DEFER_WORKER_20261206

DeferredUnmapQueue 工作循环核对（xmem_defer_unmap.cpp:228-320）：PopNextQueuedLocked 在锁内按 FIFO 取项并标记 inFlight、移交 section 共享引用（233-244 行）；WorkLoop 以 SRW 条件变量睡眠等待（267-269 行，睡眠期间释放锁），唤醒后 shutdown 检查在持锁状态下返回（270-274 行）；ExecuteOsUnmap 在锁外执行 OS 解除并重置 section 引用（294-320 行，上一附录已核占位语义）。入队侧 workerScheduledOrRunning_ 调度守卫与关机排空路径未逐行，保留在覆盖队列。未发现确定缺陷。
### ADDENDUM_DEFER_ENQUEUE_20261206

DeferredUnmapQueue 入队侧核对（xmem_defer_unmap.cpp:101-202）：地址溢出、单项超上限与累计字节背压均在持锁下判定（110-132 行，减法在先行单项检查后安全）；pendingByVa_ 前驱/后继双向重叠检查维护两两不交不变量（143-154 行），fifoOrder_ 入队失败回滚 pending 项（176-179 行）；worker 调度仅首次提交、睡眠时以条件变量唤醒（192-202 行），SleepConditionVariableSRW 与标志位同锁交接无丢失唤醒窗口。TryEnqueue 返回 false 由调用方同步解除兜底。未发现确定缺陷。
### ADDENDUM_DEFER_SHUTDOWN_20261206

DeferredUnmapQueue 关机路径核对（xmem_defer_unmap.cpp:578-625、xmem_state.cpp:2198-2202）：Shutdown 在锁内置 shuttingDown_ 并摘取 tpWork，释放锁后 WakeAll 并以 WaitForThreadpoolWorkCallbacks(TRUE) 等待在飞回调返回再 CloseThreadpoolWork，随后持锁一次性摘取全部 pending 并清零计数/边界，锁外同步 ExecuteOsUnmap 剩余项（595-623 行），无遗留 OS 视图；XMemState::Shutdown 先停 defer worker 再取 mapping/physical 锁（2199-2202 行），顺序避免与工作线程的锁序反转。关机调用方上下文未逐行，保留在覆盖队列。未发现确定缺陷。
### ADDENDUM_XMEM_SHUTDOWN_CALLER_20261206

XMem 关机调用方核对（xmem.cpp:606-622）：DLL_PROCESS_DETACH 且 lpReserved==nullptr（真实进程退出而非库卸载终止）时依次 RemoveTransientSplitVeh、cpu_isa::Shutdown、system_profile::Remove、ShutdownAndDestroyState（xmem_state.cpp:2261-2267，Shutdown 后 delete 且置空）；DeferredUnmapQueue 析构亦调 Shutdown（xmem_defer_unmap.cpp:34-36），tpWork 已摘取后二次调用为空操作路径。工作线程回调在 ExecuteOsUnmap 内仅行 kernelbase 解除映射与引用释放（上一附录已核），未见 loader 锁获取点。未发现确定缺陷。
### ADDENDUM_DEVICE_TAIL3_20261206

设备创建尾段与预热入口核对（d3d12_xs_exports.cpp:1556-1671）：Compat IID 路径以 nothrow 构造 XboxDeviceProxy 后发布（1564-1568 行），其余 IID 直通桌面 QueryInterface 且失败时输出置空（1571-1575 行）；RunHostPrewarm 空清单拒绝、运行时不可用状态返回、包未加载返回 E_FAIL、静态采样器预热失败上传播，预热完成后先清缓存再释放设备最后返回（1623-1628 行）；DllMain 附加时仅记录模块并 DisableThreadLibraryCalls（1585-1592 行），无重初始化；SerializeVersionedRootSignature 输出先置空（含不可用路径 1650-1655 行），空参直通桌面实现、非空先经 HasValidRootSignaturePointers 校验（1659-1670 行）。未发现确定缺陷。
### ADDENDUM_SUM64_20261206

paired_sum64 核对（float64.rs:88-112、60-84）：双半掩码双精度构建后逐半 waveActiveOp.f64 求和、双精度相加再 splitDouble，high 选择 dword 后双 lane 同值返回；sums64 以 (lo,hi,mask,块) 为键缓存，Value 为 SSA 标识无别名风险；非 paired 的 sum64 在 exchange 配置下要求全 lane 运行否则拒绝（67-70 行），双字分别交换后重组相加。未发现确定缺陷。
### ADDENDUM_HALF_TREE_TAIL_20261206

half_tree 收尾核对（lower.rs:2426-2445）：蝶形步进以 first_of 取伙伴部分和并经 add_halves 按 f16 舍入累加（2427-2428 行）；最终打包保留 lane0 高半（x 的 lane0 高位与 sum 低位 OR，2430-2433 行），join_half_sums 同式（2438-2444 行），与函数注释“高半为 lane0、无 v_add_f16 写高半”一致；counted 部分组门控中 limit==0 表示全运行（2471-2473 行）。未发现确定缺陷。
### ADDENDUM_DEVICE_QI_20261206

ScarlettDevice 接口查询核对（d3d12_xs_device.cpp:329-399）：空输出返回 E_POINTER 且先置空；原生解包 IID 返回桌面设备并 AddRef；IUnknown/ID3D12Object/Device..Device11 均返回同一指针并 AddRef（单实现同一性），其余 IID 返回 E_NOINTERFACE 且保持空输出。Release 归零时先排空异步提交通道、注销取证登记、清惰性 PSO 注册表、销毁快速状态，再逐项注销回调（VRAM 回收、纹理驱逐、VA 变异、描述符四回调）与清空注册表，后续成员随对象析构。未发现确定缺陷。
### ADDENDUM_RESOURCE_FLAGS_20261206

资源标志清理缺口（确定，低严重度）：SanitizeScarlettResourceDescBase（d3d12_xs_device.cpp:433-440）对 ALLOW_DEPTH_STENCIL 资源剥离 ALLOW_RENDER_TARGET 与 ALLOW_UNORDERED_ACCESS，并对非 DS 资源剥离 DENY_SHADER_RESOURCE，与微软 D3D12_RESOURCE_FLAGS 文档的互斥约束一致；但未剥离 ALLOW_SIMULTANEOUS_ACCESS，而文档明示 DS 不可与该标志共用，TranslateScarlettResourceFlagsToDesktop（scarlett_resource_format_policy.h:64-72）亦原样透传该位。有效标题输入在 Xbox API 下同样禁止该组合，故实际影响限于非法输入落到桌面驱动校验失败，记为清理完整性缺口，不另立条目。Release 尾段（405 行 delete self 前逐项注销回调与清空注册表）核对无误。
### ADDENDUM_ALLOCINFO_20261206

分配信息查询链核对（d3d12_xs_device.cpp:446-557）：Sanitize 后按格式支持逐标志复核（DS 需 Support1_DEPTH_STENCIL 且不支持时同剥 DENY_SHADER_RESOURCE，RT 需 Support1_RENDER_TARGET，UAV 需 typed UAV 与 typed store 两位，467-490 行）；GetResourceAllocationInfo 返回 UINT64_MAX 时依次清 Alignment、SampleCount 归一为 1、Flags 全清重试（494-505 行）；tiled 分配在 Texture2D+小资源对齐时以 Scarlett 精确页数替换（517-529 行），其余取尺寸与对齐的 max 并按有效对齐上取整（530-543 行，对齐为 2 的幂与 D3D12 规范一致）。未发现确定缺陷。
### ADDENDUM_ALLOCINFO_TAIL_20261206

多描述符分配信息核对（d3d12_xs_device.cpp:554-613）：单项 UINT64_MAX 时保留结果并限量 trace（554-561 行）；GetScarlettAllocationInfo 输出先置空语义、空设备/空描述符数组返回失败填充（MAX/0 与 details 全 MAX），DESC1 的 SamplerFeedbackMipRegion 非空直接失败（596-597 行），逐项累加时以有效对齐计算 pad 并在加法前双重溢出守卫（604-608 行，短路求值保证被减项不下溢），details 按 {offset, alignment, size} 填充（610 行）。未发现确定缺陷。
### ADDENDUM_DRAINRANGE_20261206

DrainRange 核对（xmem_defer_unmap.cpp:378-465）：区间枚举自 upper_bound(start) 前驱起按 entry.viewSize 判重叠（393-399 行），选中项持锁标记 inFlight 并移交 section，锁外 ExecuteOsUnmap 后 CompleteInFlightBatch（403-459 行）；小数组溢出转堆时分配失败不丢项——未执行项保持非在飞并置 hasMoreToDrain 重试，已迁移项计入 stolenCount 执行（413-441 行）；仅在飞重叠时以 drainCv 无限等待并由完成路径唤醒（446-452 行）；入口保存并恢复 LastError（382、464 行）。未发现确定缺陷。
### ADDENDUM_DRAINMATCH_SPACE_20261206

DrainMatchingSections 核对（xmem_defer_unmap.cpp:467-558）：与 DrainRange 同构窃取（持锁标记在飞、移交 section、锁外执行、完成批计账），非整段模式按 entry 的 pfnStart/pfnEnd 与 freed PFN 区间相交过滤（492-494 行），OOM 时已迁移项计入执行集、未执行项留待下一轮（509-534 行），仅在飞匹配时 drainCv 等待（539-544 行）。未发现确定缺陷。

SPACE-01 进展复测：vicebox/cache 15,033.4 MiB（原 15,591.7）、runner/build 5,611.1 MiB（原 6,137.2），合计减少约 1,085 MiB，未清理总量约 20.6 GiB。ARCH-03 构建 043245 复核时进行中（17/66，descriptor_tables.cpp 已过编译步），结论待落盘。
### ADDENDUM_COMPLETE_BATCH_20261206

CompleteInFlightBatch 核对（xmem_defer_unmap.cpp:338-376）：完成后按 VA 从 pendingByVa_ 摘除并累计字节/计数，reap 记录分配失败仅 best-effort（注释声明 DrainAll/Shutdown 对账，343-351 行），计数饱和 subtraction 防下溢（357-362 行），空时清 fifoOrder_ 并更新边界，drain 等待者在解锁后统一唤醒（365-375 行）。同 VA 在完成前不可再入队（入队重叠检查），无覆盖丢失窗口。ARCH-03 构建 043245 复核时进行中（47/66，descriptor_tables 已过编译步），结论待落盘。
### ADDENDUM_ARCH03_BUILDFAIL_20261206

ARCH-03 工作区构建失败（确定证据）：audit-fixes-build-20261206-043245.log 中 d3d12_xs_binding_uma_coherency_test.exe 退出码 1，失败为 PHASE14 Part 3A disjoint non-gap-merge mismatch 与 PHASE19 Part A pass 1 mismatch（汇总行 PHASE14=1 PHASE19=1，其余分项 0）。该构建对象为含描述符观察接线的工作区；040322 构建（04:04）曾全过，差异窗口为其后的接线编辑。根因未定（时间关联非因果断言），ARCH-03 在失败修复并重新构建通过前保持开放，SPACE-01 同期进展：cache 12,697.6 MiB、runner/build 3,509.5 MiB（较上轮合计减少约 4,436 MiB），未清理总量约 16.2 GiB。
### ADDENDUM_PHASE_RECHECK_20261206

PHASE14/19 复核通过（工作区）：lease-binding-recheck-20261206-043632.log 显示 binding/UMA 测试全 PASS（含 PHASE14 non-gap-merge 与 PHASE19 TokenInspectCache、PHASE26-MULTI），无 FAIL 行；此前 043245 构建的同名两项已修复。工作区在复核期间继续变更（descriptor_tables 差异收窄至 +55 行、binding_internal 与 opt_state 诊断再修订），且无全量 build_all 落盘结论；ARCH-03 保持开放，待提交与全量构建通过后复验。
### ADDENDUM_DEVICE_VTABLE_20261206

ScarlettDevice 虚表构造核对（d3d12_xs_device.cpp:2295-2394）：139 槽静态表（0x458 字节）首段为标准 Device 方法序，Xbox 扩展槽按偏移显式赋值（0x160–0x450），未实现槽经 scarlett_device_fallback_slots.inl 统一填 RejectScarlettDeviceSlot 明确拒绝而非空指针，静态初始化末尾逐项非空校验、空槽即 terminate（2383-2385 行）。未发现确定缺陷。
### ADDENDUM_FALLBACK_SLOTS_20261206

回退槽清单核对（scarlett_device_fallback_slots.inl，共 62 项至 0x448）：全部偏移位于 139 槽表界内（末槽 0x450），与显式实现重叠的 0x258 由宏空槽守卫跳过、显式实现优先（2378-2380 行宏定义）；静态初始化逐项非空校验（2383-2385 行）与 SDK ABI 测试共同保证无空槽进入运行。未发现确定缺陷。
### ADDENDUM_REJECT_SLOTS_20261206

回退拒绝桩核对（d3d12_xs_device.cpp:2190-2293）：RejectScarlettDeviceSlot 折叠清零 void** 输出参数，HRESULT 返回 E_NOTIMPL（self 为空 E_POINTER），非 void 返回零值；专用拒绝逐项整定输出结构（SerializePipeline 按已校验字节数 memset、EnumerateMetaCommands 清计数、PrebuildInfo 清结构、DriverMatchingIdentifier 返回 UNSUPPORTED_TYPE、BackgroundProcessingMode 清 furtherMeasurements）；ScarlettGetCopyableFootprints1 对采样器反馈区域返回 UINT64_MAX 总字节并拒绝，其余去尾转发普通 DESC。未发现确定缺陷。
### ADDENDUM_FORWARD_BUILD_20261206

ScarlettForward 转发核对（d3d12_xs_internal.h:2127-2143）：Call 对 ID3D12Resource* 参数经 ScarlettResource::Unwrap 解包后在桌面设备上调用原方法，其余参数原样透传；Write 路径按方法类型分 specializing（CBV 快照 SEH 读取与零空 CBV 语义 2154-2160 行、CopyDescriptors 计时与限量失败 trace）。未发现确定缺陷。

构建证据更新：audit-fixes-build-20261206-043919.log（04:40 完成）ALL TESTS PASSED，对象为含 ARCH-03 接线、gap 诊断与 recorder 工作区最终修订的树；ARCH-03 仍未提交，主代理待验证项未变，本表不据此关闭。
### ADDENDUM_LEASE_UAV_20261206

b5e1c79 发布租约 UAV 跟踪复核（已提交）：ScanTableAliasAccessInto 新增 lease 路径——HasPublishedUavBindings 时仅扫 SRV 侧，UAV writer 覆盖由 lease 的 PublishedUavBindings 提供（binding.counter 非空即 mayHaveCounter，1018 行结构体），完整性以 FirstUnresolvedUavSlot>=tableCount 判定（550-553 行），未解析槽记 lease-uav-unresolved；appendUavWrite 抽取保持原 writerBounds/溢出守卫/纹理收集语义。CollectAndSyncOptUavShadows 改 HRESULT 返回，OOM 与不支持（可写纹理 shadow 同步）分别返回 E_OUTOFMEMORY/DXGI_ERROR_UNSUPPORTED，调用方按失败处理。3275875 仅在别名失败日志补 native layout（诊断）。未发现确定缺陷；ARCH-01/02 保持开放。04:41 新验收目录 audit-lease-uav 图形 verify 复核时进行中（37 批、1480 条全部 cached、hr=0）。
### ADDENDUM_VERIFY_SPACE2_20261206

lease-UAV 验收 verify 进展：graphics-preflight verify 已落盘 54 批、2160 条结果全部 cached 且 HOST_END hr=0 无例外（目标总数 2193，尾批进行中）。该证据为图形预热层，与上轮记录口径一致，不改变最终指标状态。

SPACE-01 复测：vicebox/cache 12,698.0 MiB、runner/build 4,034.7 MiB（较上轮 3,509.5 MiB 增加约 525 MiB 为新验收 staging），合计约 16.3 GiB。清理仍在执行中（旧副本持续移除与新验收产物持续产生并行），SPACE-01 保持开放。
### ADDENDUM_LEASE_PREFLIGHT_20261206

lease-UAV 验收预热完成（04:42）：preflight.json 记录 runtime_sha256=3D5363AA...（较 slot-memory 轮 B3C4C474... 已更新至含 lease-UAV 变更的运行时）、pack 指纹不变；compute inspect 2763/2763 cached、missing=0、failed=0，graphics WarmGfx 2195/2195 valid、missing_in_pack=0；verify 55 批 2195 条全部 cached 且 hr=0。预热层配对证据补齐至 b5e1c79 运行时；实景 playtest 仍无新增产物，最终指标状态不变。

---

<a id="verification-20261206"></a>

# 12-06 上午架构专项验证

以下为从现行问题清单归并的阶段性验证证据（BoxPCXS 至 `e85db41`）。各段保留各自当时的验收范围；当前剩余问题以 [开放问题清单](problem/README.md) 为准。专项 GPU 回归不等于游戏实机验收。

## 已完成的上传与依赖修复

| 编号 | 验证结果 |
| --- | --- |
| REV-02 | `244fcf6` 修复即时上传录制器恢复。真实 Direct、Copy 和同步 Direct 的失败恢复及完整缓冲读回通过。 |
| REV-05 | 依赖等待不再临时分配上传者或设备快照。即时、neutral-gray 和转译纹理上传在注册时发布，tile pool 按设备 COM 身份查找。原生 Wait 错误仍原样传播。提交耗时和依赖粒度分别归 REV-03 和 ARCH-05。 |

## 共享缓冲区、映射与回读验证

8 MiB 目标的全部 PFN 都存活，CPU 页均已提交，完整窗口中的三个物理区段不连续。按实际逐段关系求得共享容量 `0x1350000`，四个原生偏移分别为 8 MiB 目标 `0`、12 MiB 源 `0x750000`、中间目标 `0x800000`、4 MiB 目标 `0xDB0000`。源与三个目标的交集均落在相同原生坐标，其他物理字节无碰撞。共享分配需从完整分段关系求坐标，不能直接由首 PFN 差值推导。此次采集证明失败时刻的布局，创建顺序、初始化和动态退休仍待实现及实测。 [实机分段](RENDERING_AUDIT_20261205.md#12-06-分段映射与共享布局实测) · [求解记录](../../../vicebox/cache/wall-floor-1206-004154/audit-alias-layout-20261206-093226/layout-projection-proof.json)

XMem 分段布局快照在一组读锁内返回多个完整窗口，分别记录有效 PFN、section 位置和 CPU 提交状态。回归覆盖物理页仍存活但 CPU 尚未提交、逻辑 pool alias、重复 PFN、空洞、释放后仍保留的 OS 映射，以及 V2 活跃批次拒绝。全套 XMem 测试和 GDKX 内存 ABI 校验通过。 [布局接口](../../xmem/xmem_region_metadata.h) · [XMem 回归](../../cache/physical-layout-verify-20261206-093226/xmem-build-and-tests.log) · [GDKX ABI](../../cache/physical-layout-verify-20261206-093226/xmem-sdk-abi.log)

C++ 求解器通过实测四窗的三段 PFN 布局和冲突变体。GPU 回归验证首次 Copy 物化读取共享 native 上已有的 GPU 数据，首次 Root 解析使用发布的偏移和逻辑范围，失败的绑定保留原 token 并可重试。置入式纹理回读仍分别按原生偏移写 GPU、按标题偏移发布 CPU 数据。D3D12 全量测试与 GDKX ABI 校验通过。 [布局回归](../../cache/lazy-alias-projection-20261206-095816/writable-layout.log) · [GPU 回归](../../cache/lazy-alias-projection-20261206-095816/projected-copy.log) · [全量验证](../../cache/lazy-alias-projection-20261206-095816/build-and-tests.log)

`--writable-buffer-alias-family` 按实测的逻辑长度和相交偏移建立真实 XMem 分段映射，从 4 MiB 窗口经已物化的 12 MiB 写入者找到其余惰性窗口。规划得出 `0x1350000` 字节和四个原生偏移，初始化范围按原生坐标归并为两段。重复 PFN 导致投影矛盾时拒绝并保留原结果。D3D12 全量测试与 GDKX ABI 校验通过。创建入口还需预留成员、迁移已存在的 GPU 写入，并在发布前复核注册和映射。最新实机日志只有失败时的布局快照，不能据此确认四窗的首次物化顺序。 [组规划](../../d3d12_xs/memory/scarlett_writable_buffer_family.cpp) · [定向回归](../../cache/writable-alias-family-20261206-105804/writable-family.log) · [全量测试](../../cache/writable-alias-family-20261206-105804/build-and-tests.log) · [ABI](../../cache/writable-alias-family-20261206-105804/d3d12-sdk-abi.log)

`--projected-pointer-view` 通过 GPU 读回验证 eager SRV、惰性 SRV/UAV、结构化转 RAW 和相邻窗口哨兵值。测试同时核对了越界拒绝、惰性镜像保留标题身份，以及 counter 从标题偏移 0 到原生偏移 4096 的换算。D3D12 全量测试与 GDKX 261000 ABI 校验通过。游戏中的共享分配、实际画面和帧率仍待验证。 [定向回归](../../cache/projected-pointer-views-20261206-101443/gpu-pointer-view.log) · [全量验证](../../cache/projected-pointer-views-20261206-101443/build.log) · [ABI 校验](../../cache/projected-pointer-views-20261206-101443/gdkx-abi.log)

XMem 物理 map、scatter 和 free 能通过队列页面映射接口和独立的 XMem 调用发生。共享分配启用前，录制和异步队列需要从每个已绑定 backing 携带对应映射租约至实际 native 提交，并处理需向旧物理身份交付的写入。 [GPU 页面映射入口](../../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [XMem 物理操作](../../xmem/xmem_physical.cpp) · [Microsoft 多引擎同步](https://learn.microsoft.com/en-us/windows/win32/direct3d12/user-mode-heap-synchronization)

`--cold-writable-buffer-family` 在相同四窗的散页布局上验证了 CPU 初始内容的 19.3125 MiB GPU 回读、并发首次物化、登记 Token 与原生偏移，以及上传后遇到映射变更时的整组回滚。D3D12 全量回归及 GDKX 261000 ABI 校验通过。实际创建入口和已发生 GPU 写入的家族扩展仍待接入。 [定向回归](../../cache/cold-writable-publication-20261206-111344/cold-family-gpu.log) · [全量测试](../../cache/cold-writable-publication-20261206-111344/build-and-tests.log) · [ABI](../../cache/cold-writable-publication-20261206-111344/d3d12-sdk-abi.log)

XMem 已支持为直接映射的已提交物理区间保留 Section，并在同一组锁内验证映射和执行入队回调。真实散布 PFN 回归验证跨窗重叠、无关 remap 和同 Section 无关 PFN free、V2 回调中返回 busy、A-B-A 和存留 OS 视图上的已释放 PFN 拒绝入队、并发 remap 顺序与最后引用退休。XMem 全量测试和 GDKX 261000 内存 ABI 已通过。 [实现](../../xmem/xmem_compat.cpp) · [全量验证](../../cache/physical-layout-lease-20261206-103933/xmem-build-and-tests.log) · [ABI](../../cache/physical-layout-lease-20261206-103933/xmem-sdk-abi.log)

`--physical-layout-submission` 通过两个真实 XMem VA 别名和桌面 Copy 队列验证原生入队。A-B-A 的旧租约在发起原生调用前被拒绝，重新获取后可提交同一闭合命令表。GPU Copy 读取提交前保存的 UPLOAD 快照，Section 引用保留至完成回调。无回调的小批次也会在 Fence 到达后由后台回收。D3D12 全量测试及 GDKX ABI 已通过。标题共享分配、录制链路传递租约和旧物理版本回写仍开放。 [GPU 回归](../../cache/physical-layout-lease-20261206-103933/gpu-layout-submission.log) · [全量验证](../../cache/physical-layout-lease-20261206-103933/d3d12-build-and-tests.log) · [ABI](../../cache/physical-layout-lease-20261206-103933/d3d12-sdk-abi.log)

新增 Direct GPU 时间戳和写后快照的联合回归。旧布局会在命令与快照入队前整批拒绝。通过后，真实读回的字节可写入 Remap 前仍存活的 PFN，替换页保持原值。XMem 散页回归同时验证了跨页写入，以及末段 PFN 已释放时首段也不写。XMem、D3D12 全量回归与两套 GDKX 261000 ABI 校验通过。 [GPU 回归](../../cache/leased-writeback-20261206-113203/layout-gpu.log) · [全量验证](../../cache/leased-writeback-20261206-113203/build-and-tests.log) · [内存 ABI](../../cache/leased-writeback-20261206-113203/memory-sdk-abi.log)

Live direct-bindless 堆仍须把实际描述符发布与提交租约快照置于同一同步边界。普通视图和 shadow UAV 的 counter 已纳入原生资源反查。录制需同时保留逻辑堆登记，并从实际绑定堆的稀疏记录收集主槽、RAW twin、shadow 同步源和 counter，保留至提交 Fence。带租约的提交还需在映射忙时保持 FIFO 和录制状态，避免把暂时的 `ERROR_BUSY` 当作永久队列失败。 [视图索引](../../d3d12_xs/descriptors/descriptor_mirror_stores.cpp) · [shadow 发布](../../d3d12_xs/descriptors/descriptor_shadow_pool.cpp)

队列已从实际保留的原生资源、封存录制段、有界描述符及其 counter、已准备的 UMA 上传收集原始布局租约。追加到已退休时间戳批次的 CPU 回调仍保留租约。家族标签验证原始登记，拒绝在同一 Backing 上后加的登记。一次回读的多个差分区间共用 XMem 物理锁，后段 PFN 已释放时首段仍保持原值。D3D12、XMem 全量、两个真实 GPU 定向及 GDKX 两套 ABI 校验均通过。 [全量回归](../../cache/physical-publication-runs-20261206-115037/build-and-tests.log) · [GPU 提交及回读](../../cache/physical-publication-runs-20261206-115037/layout-gpu.log) · [冷启动家族 GPU](../../cache/physical-publication-runs-20261206-115037/cold-family-gpu.log)

`270f4df` 的 ExecuteIndirect 实测覆盖带原生偏移的参数与 count、COM 首触、同基址长短登记和相邻窗口保护。组合提交 `e2f64d1` 的真实队列回归验证了自动查找录制租约及过期批次的入队拒绝。有界 Compute 回读在 Remap 后更新旧散页 PFN，保留新映射及未变更 CPU 字节。退休 PFN 情形下整条差分未写入，发布 Fence 没有推进。D3D12、XMem 全量回归及 GDKX 261000 两套 ABI 均通过。动态家族加入仍待生产实现。 [Indirect GPU](../../cache/integrated-indirect-20261206-120034/indirect-gpu.log) · [自动租约](../../cache/integrated-worktrees/oracle-readback-20261206-120238/oracle-queue.log) · [旧 PFN 回写](../../cache/integrated-worktrees/oracle-readback-20261206-120238/leased-compute-readback.log) · [退休 PFN](../../cache/integrated-worktrees/oracle-readback-20261206-120238/leased-compute-retired.log)

定向回归覆盖同一资源上的多个投影、投影尾部、Root 缓存跨注册表复用、GPU-only IA、SRV/UAV 发布及 GPU 回读、原生偏移不同的即时和提交前 UMA 上传、失效 token 和 GPU 已写数据保留。D3D12 与内存 ABI 对照 GDKX 261000 通过。Phase 14 复现发现额外的热页在首次写入前已有故障冷却状态，夹具现使用没有旧故障记录的连续 16 页。Phase 26 的原生缓冲区夹具也显式隔离了已回收对象地址上的写入记录。保留原有断言后，D3D12 全套构建与测试通过。 [D3D12 测试](../../d3d12_xs/test_binding_uma_coherency.cpp)

后续 D3D12 全量回归验证了同一 native 上两个 title 偏移相等的窗口仍会正确复制，GPU 哨兵值与 Copy 发布后的 title 数据都正确。普通表回归覆盖整表和逐 SRV 缓存，direct-bindless 回归覆盖全堆扫描与同帧 token 更换。两条刷新路径分别更新各自的内容窗口。 [GPU 回归](../../cache/alias-copy-validation-20261206-073748/build-and-tests.log)

置入式纹理 Copy 回归覆盖有效的 Gen9 256 字节偏移、原生投影导致的错位、GPU 对齐源、CPU staging 和盒内逐行回读。GPU 及标题两侧的数据、行间填充和相邻窗口均逐字节核对。逻辑越界和混合所有权分别验证明确失败。D3D12 全套构建与测试、定向 GPU 回归和 GDKX ABI 均通过。 [全量构建](../../cache/projected-texture-validation-20261206-080157/build-and-tests.log) · [Copy GPU 回归](../../cache/projected-texture-validation-20261206-080157/projected-buffer-copy.log) · [GDKX ABI](../../cache/projected-texture-validation-20261206-080157/gdkx-d3d12-abi.log)
