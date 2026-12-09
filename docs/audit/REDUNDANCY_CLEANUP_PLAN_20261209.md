# BoxPCXS 兼容层冗余清理与性能架构收敛计划

> **活跃台账，2026-12-10 并行复核补充。** 源码基线：现有独立工作树 `.worktrees/arch-cleanup-20261209`，分支 `audit-fix3/arch-cleanup`，HEAD `62693f7`（含 `4a7f8b7` 扫描前 stamp 采样提交）；main 为 `c2d3bb9`，检查时分支领先 48 个提交且工作树干净。23:39 已生成 DLL 和多个测试程序，但构建产物不作为本批完整 Strict、GPU 正确性或性能 A/B 回执。行号相对该快照，以符号和实际生产调用链为准。第 7 节为冗余链路补充，第 8 节为修复文档错误写入核查结果；其中对 HEAD `806df81` 的旧基线表述以本行更正为准。
>
> 历史已完成的实现、旧表格及回执保留在 Git 历史与 [历史审计](REDUNDANCY_AUDIT_20261208.md)，本文件只列尚有生产冗余、实际风险或缺少专项验收的工作。游戏渲染、设备故障与 SDK 兼容性见 [运行时审计](D3D12_RUNTIME_REWORK_20261208.md)、[LARP 资源审计](D3D12_RESOURCE_LARP_AUDIT_20261209.md)。

## 1. 当前开放任务和优先顺序

任务 ID 为历史稳定标识，续项沿用或明确承接原 ID；同一工作只实施、验收和统计一次。R132–R138 是下一批具体执行项，不应因先前 R116–R131 的局部补丁已提交而整体关闭。

| ID | 优先级 | 证据类型 | 当前待完成的目标 | 关联 |
| --- | --- | --- | --- | --- |
| R116（续） | P0 | 源码重复、正确性风险 | 已实施 reuseOnly 快路、扫描前 stamp 采样与发布前复验，信任窗口已关闭 | R130、R132 |
| R132 | P0 | 直接源码证实 | 已实施：纹理摘要有真实 Texture UMA 消费者，不完整时回退令牌路径 | R124/R125/R130 |
| R133 | P0 | 直接源码证实 | 已实施：同步直提取消 owning Packet，删除无读者 lease 向量 | R123/R131 |
| R134 | P0 | 直接源码证实 | 已实施：全部修改入口经统一 API，三处前缀查重改哈希去重 | R117/R126 |
| R137 | P0 正确性、P1 性能 | 源码重复、覆盖风险 | 已实施双扫描消除与计划+再认证；图形动态索引真实 GPU 用例仍缺，保留 | R121 |
| R135 | P1 | 直接源码证实 | 已实施：前向游标线性匹配 | R118/R125 |
| R136 | P1 | 源码重复、资源寿命风险 | 已实施：反向直接映射索引、epoch 校验、Reset 显式清理 | R127/R128 |
| R138 | P1 | 直接源码证实 | 部分实施：RetainResource/Transfer 已完整唯一，其余直接追加点保留 | R126/R133 |
| R128 | P1 | 已有测量入口、待测归因 | 收窄可证明无关的全局 epoch 失效 | R116/R132/R136 |
| R129 | P1 | 已有测量入口、待测归因 | 按真实资源生产依赖收窄辅助上传 Fence 等待 | R07/P06 |
| R08/R09（残余） | P1 | 旧实机证据、需复核现版本 | 提前拒绝无 proxy/consumer 的无效 readback 规划 | P02/P03 |
| P09-PresentSRV | P2 | 直接源码证实 | 已实施：单平面第二槽描述符复制复用 | 运行时审计 P09 |
| Page Directory / 测试专项 | P2 | 已有调用边界、待验证 | 缩窄仅测试使用的入口，保留生产退休失效和有效测试断言 | §4 |
| 2026-12-10 并行复核补充 | P0–P2 | 直接源码证实、待运行复核 | 第 7 节冗余链路按现有编号承接或新增子项；第 8 节错误写入逐项修正文档表述，不重复统计已实施工作 | §7、§8 |

**实施顺序：**

1. 先完成 R116 的真实裸写证明、R137/R121 的宽表实际访问覆盖、R134 的唯一持有与回滚，修复任何确定的 correctness 反例。未覆盖的情况保持原保守路径。
2. R132/R135/R130 一组推进：把 descriptor 已发布的稳定资源事实真正交给 Texture UMA、Alias、UAV ownership 消费；避免新增第二套 cache 或同时维持两条等价热路径。
3. R133/R138 与 R134 协调实施：确定录制持有、队列延迟持有、GPU 在途持有三层的责任；每层只保留该阶段确有必要的引用，不得跨越真实释放时点。
4. R136/R128 完善资源身份和局部失效；R129 最后依据已完整的访问范围和生产者 fence 证据收窄等待。
5. 低风险的 R08/R09、P09 与测试入口整理可在无接口冲突时独立进行。全局清理前保证源代码和回归输入冻结，不覆盖其他代理工作。

## 2. P0：正确性保护与热路径收口

### R116（续）——Descriptor 快照证明、真正的复用快路

**实施状态（本批）：** 绑定与图形两侧快路均改为 reuseOnly 仅复用尝试（miss 或校验不符才走扫描+完整解析，真实失败传播）；桥内层快照消费已补 mutation stamp 信任点采样与发布前复验，stamp 变化时 fresh read。扫描至信任点窗口已关闭：绑定与图形两侧在扫描前采样 TableMutationStamp 并传入桥内，信任点复验不一致时丢弃快照改 fresh read；step-down 至更小 requestedCount 时 stamp 范围不同而保守回退，不影响正确性。

**现役证据：** `core/d3d12_xs_cmdlist_binding.cpp:1157–1263` 在小表、完整 span、精确 shader access flags、无 texture/UAV/half/dynamic/global indexing 条件下先调用完整 `ResolveTranslatedTable`。成功会跳过外层 scan；失败或结果不符合 heap/span/limit 条件则重置输出并执行 scan 和第二次完整 resolve。该第一次调用并非严格只查询 cache，可能进入实际物化、CBV staging、lease 分配或压力回收。`core/d3d12_xs_cmdlist_translated_gfx.cpp:1671–1716` 仍在 resolve 前扫描。`descriptors/descriptor_tables.cpp:3158–3183,4718–4780` 已能直接使用 preScannedTokens 的内存，零拷贝只消除了 memcpy，不消除扫描。

**正确性风险：** `scarlett_descriptor_bridge.h::ReadMirrorMetadataVersion` 的 tuple 是镜像/失效/record/history/heap 元数据版本，不直接等同于 title 原始 descriptor bytes 的写入版本。项目 ARCHITECTURE.md 明确支持 title 直接写镜像内存，由 WriteWatch/保护页等捕获。慢路径传入的快照仍主要由外层 tuple 前后相等及内层长度/heap 范围判断接收；内层起始 mutation stamp 采样发生在外部 scan 之后。必须实证从快照生成到实际消费的完整有效性，尤其 API 写之外的裸写与同 VA backing 变化。当前为源码可证明的检查缺口/潜在风险，尚未将其归因到游戏中的材质问题。

**实施步骤：**
- 将真正的“仅尝试复用”与会产生 native view、allocation、staging、pressure drain 的完整 resolve 区分。复用已有 source/plan lookup，不再为单纯 fast-miss 新建第二次物化；不得把本来应传播的 OOM、非法绑定或其它失败无条件降级为可重试 miss。
- 为已有 snapshot 的消费建立完整、可检查的来源契约：heap identity、起始 slot、实际覆盖范围、记录/映射代次、读前及消费/发布前的有效证明；从已存在的 RO proof、WriteWatch、slot/block mutation、record/shard guards 中选择适当的现役机制，不新增与它们平行的监视体系。
- 若原始写入的证明不足、发生物化、heap/range 改变或起止证明不匹配，使用 fresh read 或现有安全回退。不能仅依赖元数据 tuple、hash 相等、当前 RO 状态或扫描长度作为旧字节未变的证明。
- 将 Graphics 的稳定、完整已证表同样接入安全的快路。真实 CBV 内容变化、shader access 不明确、动态索引、宽表、lazy/RAW、typed null、half-view、截短、raw UAV mask 及直接可见 heap 保留原有语义。
- 统一传递快照及分类结果；仅在实际需要时计算各自语义不同的 digest（R130），而不是复用不匹配范围的 hash。

**专项回归：**
- 未写入的稳定表重复 Draw/Dispatch；CPU 直接改 token（不经 descriptor write API）；API 改写；在前置 scan 与 bridge 消费之间通过受控同步点触发写入、pending RAW 物化、record eviction 或 backing remap。同 VA 新旧两资源使用不同 canary，提交并逐字节 GPU 读回。
- 比较 fast hit、fast miss、正常 slow、CBV 修改、half view、wide exact、无法读取/不完整覆盖以及 OOM/压力回收；验证错误传播、回退与真实 descriptor 内容。
- 比较每千次绑定的 scan 次数/字节、真实 cache hit、fast 尝试后完整 resolve 次数、native view creation、lease alloc/release 和 CPU self time；区分命中前成本与 payload 成本。

**关闭条件：** 稳定可证明命中不再发生不必要的完整前置 scan；常规 miss 不产生两次完整物化；真正消费者能拒绝过期 snapshot 或 fresh-read 后正确发布；上述 CPU/GPU/XMem 对照通过。只实现“先调用完整 resolve”或“省一次 memcpy”不关闭。

### R132 —— 完成 Texture Access Summary 消费端（R124/R125/R130 续）

**实施状态（本批）：** TextureAccessEntry 已补 view 类型/维度/格式/mip/array/plane/W/样本数事实并由发布路径填充，viewKnown=false 或覆盖不完整时整表回退令牌路径；Texture UMA 已有真实消费者并与令牌路径共用动态同步逻辑，摘要模式不再重复 token hash 与 Inspect/GetDesc。UNKNOWN 维度视图仍走回退，命中率待实测。

**现役证据：** `core/uma/uma_access_summary.h:78–84,142–150` 新增 `TextureAccessEntry`、`textureEntries` 和 `hasCompleteTextureAccess`；`descriptors/descriptor_tables.cpp:493–524,1615,2949` 构建和更新这些字段。全仓查找该快照只有定义/写入，没有遍历 textureEntries 的正式消费者。`core/translated_gfx/translated_gfx_caches.cpp:1816–1837` 的 summary-aware overload 仅当 `!hasTextureSrvOrUav` 且有效时提前返回；有纹理时仍走 `SyncTranslatedTableUmaTextures:1127–1808` 的 token read、`HashMirrorTokens64:1205`、Table Clean、Token Seen、Resolved Token、Seen Texture、InspectCpuMirrorSrv/GetDesc 旧路径。当前不仅保留旧解析，还为新 summary 写 vector/获取 native desc。

**缺失契约：** 当前 TextureAccessEntry 只含 slot、native resource、titleAddr 和完整 native resource desc。资源 desc 不包含实际 SRV/UAV view 的 mip、array、plane、W-slice 或读写方式；titleAddr=0 允许出现。不能把同一 resource 的不同 view 直接视作等价，不能凭该结构就宣布 texture subresource、alias twin 或 producer range 完整。

**实施步骤：**
- 扩展现有不可变 summary 的 texture 访问项，仅补实际消费者需要的已发布 view 类型/RW、native identity、实际 view 格式、mip/array/plane/W-slice 或明确 unknown、backing/record/version guard、counter/shadow 关联（适用时）。兼容 2D/array、1D、3D、MSAA、depth/stencil、typed/typeless alias、NULL/RAW/lazy/deferred；不得将不完整字段伪装为完整访问范围。
- 复用实际 lease publication 中已解析的资源和视图，将完整、有效、属于请求起点和 slot 范围的 summary 引入 Texture UMA。直接消费 native desc、view 和 identity；保留 registry/backing 核查、CPU dirty、DirectStorage、GPU-written、recency、resident mip、异步 upload、alias、实际资源状态以及必要的同步，动态事实不能被长期静态缓存替代。
- 先只对能证明完整的已物化 lease-backed texture SRV 使用新路径；其它情况继续准确回退。单索引访问必须以实际相对 slot/范围映射到 summary，不能将整表的 slot 0 当任意子表的 slot 0。
- Alias、texture barrier 与 UAV ownership 共享同一份稳定 view/backing facts，按各自语义消费。R135 共用 UAV facts；R130 统一必要扫描中生成的分类/digest；R128 使用真实关联资源代次。不能为不同消费者各新建一套持久化 token/texture cache。
- 新路径稳定后，通过全仓调用检查和实测逐步去掉已被替代的 token 解码、重复 hash、重复 GetDesc/Inspect 及只服务旧快路的缓存字段。仍有真实 direct/unresolved fallback 消费者的缓存保留；若某新增字段/缓存没有实际消费者，应删除其生产写入或暂不启用，不能留作“未来可能使用”的热路径成本。
- 优化过程中保留普通 GPU texture 上传、跨 mip 复用、原始内容变化与 native view 更新的独立验证。禁止通过关闭 texture sync、减少 mip 或降低画质换取指标。

**专项回归：** 使用真实 GPU 验证相同 token 重复绑定、同 resource 不同 mip/plane/array、非 UMA texture、partial/新增 resident mips、GPU-written texture、CPU 修改/DirectStorage、lazy/pending RAW、typed null、same-VA remap、alias twin 与 in-flight。包含新旧路径逐像素和原始字节对照、故意不完整 summary 的 fallback、根索引只访问子范围的 case。复用现有纹理一致性和 descriptor oracle，不用纯字段断言代替实际 GPU 数据。

**关闭条件：** `textureEntries` 具有真实生产读者；完整纹理表命中不再次 hash/resolve 同一稳定访问，动态同步仍执行且输出正确；移除已无实际读者的中间层；统计 summary texture hit/fallback、hash/token bytes、Inspect/GetDesc、真实上传/更新字节及帧时间。只有新增摘要字段、无纹理提前返回或记录一个计数不关闭。

### R133 —— 收口 QueueSubmissionPacket，避免同步直提反向增加开销（R123/R131 续）

**实施状态（本批）：** 同步直提已取消 owning localPacket 捕获（代次/native/touched 集合在同一准备循环内以当前列表状态汇总），删除 Packet 无读者 lease 向量与 CaptureLists 无用参数，两处 O(N²) 前缀查重改哈希去重；held/async 完整所有权语义保持不变。

**现役证据：** `core/queue_state/queue_submission_packet.h:73–138` CaptureLists 构造 generation/native/allocator/owner/heap、transient/replayable lease vectors 并持有 COM 引用。异步/held 路径已通过 Packet 进入真实提交；但是 `queue_exec_present.cpp:2429–2444` 在无 capturedPacket 的同步直提也构造 localPacket、执行完整 CaptureLists，随后 2201–2237 的 RetainRecordingObjects、2629 的调用以及后续资源收集再次遍历实际 recording 内容。Fence retirement 又建立实际在途引用。Packet 的 nativeLists、recordingGenerations、touchedMirroredHeaps 等已有正式消费者，不属于可整块删除的死代码。

**实施步骤：**
- 明确三种寿命：录制期间、排队等待/held/async 期间、native Execute 已发出直到 fence 完成期间。每种引用必须有清晰 owner 和最终释放点。
- 对同步直提，在已有队列/列表保护与有效期内使用非拥有型视图或直接复用当前准备遍历；避免仅为立即消费而建立一套额外 owning vectors、重复 AddRef/Release。可以共享逻辑，但不能把需要跨调用存活的异步 Packet 改成裸指针。
- 对 held/async，复用已捕获的不可变 list generation/native/owner/heap/lease 信息，保持 allocator Reset 搜索、in-flight owner、复用/重放、split-prefix、Bundle、提交前 generation 校验。若 Packet 持有的引用能安全转交 retirement，就转交；若不能转交，说明边界并只保留必要持有。避免按 list 反复保活同一个 immutable lease。
- 检查直接同步、ordered async、held queue、value-wait split/coalesce 各入口是否使用同一份真实预处理结果；尤其 value-wait 拆分后重新 CaptureLists 的范围是否确有需要。只对可证明等价的 immutable 数据复用，dirty/producer fence 与实际队列状态仍在提交时求值。
- 逐字段复核还剩的 packet metadata（含 `CaptureLists` 中已被 `(void)queueType` 消费的固定无用参数、仅为保活存在的 vector）。在确认无生产/诊断/ABI/测试契约消费者后清理，不能删除有 lifetime 职责的引用。R134/R138 先保证录制输入唯一，避免包层继续掩盖重复追加。
- 保存 native submit/Signal/Wait 的真实顺序与失败保护；不改变 queue type 校验、非法/未 Close list 拒绝、device removal 哨兵、allocator reuse 和 GPU-side ownership/readback 提交时序。

**专项回归：** 已有 held/ordered/queue-sync/allocator-fence/submission oracle 基础上，添加同步/异步相同工作量、多个 list 重复引用同 lease/resource、合批/拆批、Reset/Release 尝试、空 list、native generation 失配、等待与 Signal 失败后 GPU 保活。对每个场景比较 NativeList/heap/lease identity 和 fence 前后真实资源是否有效。验证旧功能，不仅测试 packet 字段是否 merge。

**关闭条件：** 同步路径不再执行一遍完整 owning capture 再完整保活；异步不可变元数据不再无理由重收集；所有寿命测试通过。对照记录 list walks、packet vector allocations、COM AddRef/Release、unique objects、prep self time 和 native submits。若仍有重复持有，必须有可审查的实际所有权理由，不能笼统以“已统一 Packet”关闭。

### R134 —— 封装全部 Recording Lease 修改入口（R117/R126 续）

**实施状态（本批）：** Native Compute 改为临时绑定列表收集后先登记本次实际写入再唯一追加；indirect 与图形侧三处直接 resize 均迁移 RollbackDynamicTableLeases；大表 hash miss 的同尺寸防御线性搜索已删除（索引由全部修改入口同步维护）；Close 一处、提交两处前缀查重均改哈希去重。

**现役证据：**
- `core/d3d12_xs_internal.h:1390–1555` 已有 AppendDynamicTableLeaseUnique、index、rollback、transfer/detach/prepare。主要 translated、Clear、bounded root view 已接线。
- `core/d3d12_xs_cmdlist_binding.cpp:2399–2413` Native Compute 仍传可修改的 vector；`core/binding/compute_recording.cpp:997` `recordingLeases.push_back(std::move(pendingTableLeases[i]))` 绕过唯一入口。调用者当前按 `nativeLeasesBefore..size` 登记 deferred writes。
- `core/d3d12_xs_cmdlist_translated_gfx.cpp:2211,3656,4359`、`core/translated_gfx/translated_gfx_indirect.cpp:1788` 四处直接 resize rollback，未通过统一索引维护。
- `d3d12_xs_internal.h:1460–1489` 64–512 项的 hash miss 仍线性探测；大于 512 项只信任 miss，而同 size 的外部 rollback/append 可让索引覆盖不完整。
- `core/d3d12_xs_cmdlist_core.cpp:1375–1385`、`core/queue_state/queue_exec_present.cpp:2513–2524,2692–2699` 三处仍按每个 lease 向前查重，最坏 O(N²)，即使输入已经全部唯一也做重复比较。N=1000 时单处最坏 499,500 次，N=5000 时 12,497,500 次。

**实施步骤：**
- 由 recording owner 提供唯一的 append/append-range、checkpoint/rollback、split/transfer、detach/reset 和只读枚举 API；迁移 Native Compute、Graphics、Indirect、Clear、Root View 及全部现役调用者。可让 Native Compute 返回本次实际绑定的 lease/use 列表，或通过明确回调登记；不让它直接修改持有 vector。
- **持有去重与访问登记必须分离。** Native Compute 当前依据新增 vector 尾部登记 GPU 写入；改为唯一持有后重复绑定可能不产生新元素，仍需按实际 dispatch、UAV prefix、reclaim/owner 代次登记真实访问与写入。不能用“是否新保活”代替“是否本次写入”。
- 保留 bounded root cache 存储的 stable index/identity；rollback 仅撤销 checkpoint 后新增、未被已录制命令消费的引用；已经录制 GPU copy/dispatch 的对象应继续保活。所有修改必须使索引与 vector 同步，不能仅依赖 size 推断内容身份。保持 prefix split、Bundle、replay、Reset 以及 allocator/fence 生命周期。
- 当生产修改入口全部封装后，删除因旁路存在而新增的同 size 防御性线性 miss 搜索，以及 Close/Submit 的三套 O(N²) 前缀查重；每个 recording 遍历唯一集合一次，跨 list 的提交层仍按需要去重。OOM 路径保持正确保活/拒绝录制，可选择明确、低频的安全回退而非静默丢引用。
- 不按 token 内容去合并不同 lease，也不强制把同一 resource 上的不同 descriptor snapshot 合并。明确 vector index 的宽度/上限和失效规则。

**专项回归：** 32/64/65/512/513/1000/5000 个 lease 的全异、全重复、混合；同 size rollback 后再 append、hash 分配失败、Native Compute 多次绑定同 lease 后 CPU reclaim/UAV 再写、Graphics/Indirect 失败恢复、root-view cache index、prefix transfer、Bundle、replay、双队列 fence 延迟。检查真实 GPU 数据和 owner lifetime，加入断言拒绝内部索引与 vector 不一致。

**关闭条件：** 全仓生产调用不再绕过统一修改入口；持有集合始终唯一、回滚无悬空引用、重复 dispatch 仍登记必要写入；三处前缀查重消失；大表常规 miss 不再线性遍历。统计 total/unique leases、AddRef/Release、hash lookup/rebuild、Close/Submit/retirement self time。只接通多数 translated 入口不关闭。

### R137 —— Root Indexed 实际覆盖证明与重复预扫描（R121 续）

**实施状态（本批，部分）：** 预扫描已删除，计划跳过范围改为仅依赖已证扫描上限，物化后一次新鲜扫描重新认证，间隙索引逐槽补备；同目的扫描由两次减为一次。新增 wide_table_gpu_readback 经生产计算派发覆盖 1024 槽越窗/末槽及描述符改写可见性。残余：图形根索引动态索引路径仍无真实 GPU 用例（fixture 无法合成 PCSH rootIndexedViews 元数据，FXC 亦无法编译 1024 项资源数组着色器），该项保留待补。

**已实施的基础：** `translated/translated_root_indexed_views.h::ComputeRootIndexedBasePrepareSkipSpan` 和 `basePrepareSkipSpan` 已将原来的“relIndex < baseTableSpan 就跳过”改为考虑消费者覆盖上限，不再直接重复立项原静态反例。新增 `test.cpp:5054–5166`、`root_indexed_base_prepare_coverage` 为 CPU 判定测试；其注释明确没有 700-slot root-indexed 真实 GPU 读回。

**仍存在的源码重复与风险：** `core/d3d12_xs_cmdlist_translated_gfx.cpp:2223–2246` 在任何 base 内索引且 mirror 开启、当前无 global pending raw 时先 ScanDescriptorTableTokens，用 baseRefreshCount 计算 skip span；resolveSpan/retain/prepare 之后 2273–2306 又扫描 base table 并分别执行 texture/buffer/alias/shadow。预扫描与实际 materialization/后续消费的 snapshot 不同，invalid pre-scan 走保守 count 也不自动证明各消费者的实际访问及保活已完成；若物化、RAW 或映射状态变化改变了实际覆盖，需明确重新认证。单槽路径还包含 retention、pending RAW materialization、direct UAV shadow 及独立 UMA sync（2150–2200），不能仅凭表宽或 buffer window 判断其它动作全部等价。

**实施步骤：**
- 将跳过单槽的决定绑定到“真正完成的准备范围”，分别定义 buffer、texture、alias、materialization、shadow、retention 的覆盖与有效版本。保留 `UmaTableScanLimit` 的 256/512 上限及未知范围回退；任何消费者不完整就继续执行该索引所需准备。
- 尽量在 resolve/publication 后生成一次共享 snapshot/summary，再准备基表和额外索引的访问集合；只有真正需要前置扫描确定范围时才保留，发生物化/裸写/代次变化时必须 fresh scan。不能为了省一次扫描使用过期的 skip span。
- 对 base 内但超过真实扫描窗口、unbounded/dynamic、direct/lease、pending/lazy、incomplete/invalid scan、无 CPU mirror 的场景，验证原有单索引行为。针对相同槽已覆盖的纯准备动作去重，但保留 shader index/heap/slot 边界检查及失败传播。
- 与 R132 共享已发布的 texture metadata，与 R116/R130 共用 snapshot 证明；不再创建专用索引扫描 cache。保持 scoped retention rollback 和已有录制 side effects 的寿命。

**专项回归：** 保留 CPU 边界测试并添加真实 GPU 宽表用例：255/256、511/512、1023/1024/1025；base span 为 700/1024/2048 的实际非零数据，选中 700 槽（base=1024 时合法）和 base 之外索引；写入各槽独立 canary，确保选中 SRV 在 CPU 更新后读到新值。覆盖 direct visible、dynamic lease、UAV counter/shadow、pending RAW/remap、失效前后不同 view 及失败 rollback；以实际 Bind/Draw/Dispatch/Readback 经过生产入口为验收，不能仅验证 helper 计算。

**关闭条件：** 实际宽表选中项 GPU 读取正确，基表与索引准备不漏任一消费者；常态有效范围不做两次同目的扫描，必要的物化后重验可解释；统计 pre/post scan、额外 slot prepare、texture/UMA/alias 调用和 self time。

## 3. P1：剩余性能路径与资源寿命

### R135 —— Published UAV 与预解析事实的线性匹配（R118/R125 续）

**实施状态（本批）：** 已改为前向游标线性匹配，槽位非单调或超 65535 时停用游标并回退重新解析。

`core/binding/cmdlist_compute_opt_state.cpp:598–612` 对每一个 PublishedUavBinding 再从头遍历 `publishedSummary->uavEntries`，最坏 O(N²)；`core/uma/uma_buffer_refresh_state.cpp:2836–2852` 已采用前向游标匹配。`uma_access_summary.h:89–102` 声明 uavEntries 按 slot 升序。

- 复用现有有序匹配方式，先核实两个 vector 在所有 materialize、plan reuse、prefix、wide table、half/RAW 分支中的实际排序、slot 宽度和重复 slot 语义。必要时在 publication 阶段保证顺序；不要在每次绑定前排序。不满足顺序契约时采用正确 fallback。
- 匹配完整 slot/resource identity 与真实 view，必要时比较 counter/版本；不得仅靠 slot 相同复用不同原生 backing 的 facts。避免 uint16 截断误匹配宽表，验证实际最大可支持范围。
- 共享已有 UAV 基础解析结果；Alias 的 unbounded writer、UMA 的 native width clip/64 MiB 上限、counter 独立写入、unknown dimension、shadow、predication 和 prefix slot limit 保持各自策略。
- 回归 typed/RAW/structured、默认 view、无效范围、counter、不同资源、slot 稀疏/重复/缺失、宽表和真实 GPU 写回；用 N=32/128/512/4096（在合法容量内）测 comparisons、Parse/GetDesc 次数和 self time。

**关闭条件：** 常规已排序、已发布路径为 O(U+B) 或等价线性复杂度；匹配不成功才实际解析，正确性 oracle 通过。不因共享函数就关闭。

### R136 —— Root VA 稳定缓存生命周期、反向查找及失效（R127 续）

**实施状态（本批）：** 新增 128 槽直接映射反向索引替代 64 项全表扫描并全字段再校验；反向查找增加 registryId 与 bufferEpoch 校验；ClearGraphicsRootVaStableCacheForDevice 已在列表 Reset 路径接线，条目靠槽位覆盖与显式清理释放。

`core/d3d12_xs_cmdlist_translated_gfx.cpp:358–409` 的 `thread_local GraphicsRootVaStableCache` 为 64 个 Entry，每项持有 `ComPtr<ID3D12Resource>`；写入见 539–559。当前无专门的 device teardown/预算 trim/registry retirement 清理调用。失效项不会因版本不匹配自动释放，只有命中槽被覆盖或 TLS 析构才放手；在多个录制线程上可能延长旧 backing 的物理寿命，属明确持有机制及待测显存影响，不将其当成已测显存泄漏。`LookupGraphicsRootVaStableBase:396–409` 为反查 base GPU VA 遍历全部 64 个 slot，调用者 2443/2486。命中前仍 TryPeekAnyMetadata 并重新计算 range/type proof。

- 优先让现有 RootVa 解析结果携带已验证的 native base/offset/remaining/identity，而非第二次以 pointer+GPU VA 全表反查。沿用现有 registry/RootVaLookupCache/BoundedRootViewCache，评估是否可直接合并稳定元数据存储。
- 缓存只保存稳定事实与受控寿命（如可安全锁定的 owner/token）；禁止从可能已释放的裸 COM pointer 直接 AddRef。需要强引用时，纳入明确的设备/资源 owner、退役/预算失效及跨线程清理契约，不能靠 TLS 线程最终退出回收。考虑 registry instance 复用和设备包装器共享原生设备。
- 保证 metadata peek、binding token、registry epoch、native identity 和 resolved view 之间的当前性；发生重映射、退休、版本变化时重新解析。不能仅凭 native VA 复用历史 resource。CBV 内容、UAV ownership、实际 UMA refresh 仍按现役调用执行。
- 回归：两个真实设备/registry（按宿主支持）、同 VA backing 更新、native identity ABA、不同 root type、unaligned、跨线程释放、长期 TLS 存活而资源退役、显存预算回收；证明 fence 前资源继续存活，fence 后失效缓存不再额外持有。用实际 GPU canary/预算 tag/COM 生命周期对照，统计 hit、ResolveAny、GetGPUVirtualAddress、反向遍历、缓存强引用数和回收字节。

**关闭条件：** 不再为取已知 base VA 扫描 TLS 全表，缓存失效/设备退出的资源寿命可审计，实际回收不受无用缓存强引用拖延；保持实际 root SRV/CBV/UAV 正确性。

### R138 —— 普通 Resource 保活去重

**实施状态（本批，部分）：** RetainResource 与 RetainTransferResourceUnique 已改为完整唯一检查；其余直接追加点（uma_buffer_refresh_tables 等）尚未全部迁移，保留为残余。RetainTransferResourceDedup 与 RetainCopyResources 已由最近16项收窄改为完整唯一检查，compute texture views 与 GBuffer/pass-probe 捕获的直接追加已迁移至该助手。

`core/translated_gfx/translated_gfx_caches.cpp:1840–1855` RetainResource 只检查最近 16 项，较早已持有的同一 resource 可重复追加；`core/d3d12_xs_cmdlist_translated_gfx.cpp` 的 root binding、indexed view、directory、attachment、index buffer，`translated_gfx_indirect.cpp:426–448,639,748` 皆有正式调用。`core/uma/uma_buffer_refresh_state.cpp:2274`、`cmdlist_barriers_queries.cpp:130` 等也直接追加 transferResources；`cmdlist_barriers_queries.cpp:930,1008` 和 gfx 事务仍使用 vector size checkpoint。Submission 末端已做 KeepAlive 去重，但重复引用在 recording 阶段仍产生。

- 逐项区分纯 lifetime retention 与有顺序、重复次数、每操作偏移、写回、barrier、GPU ownership、回滚 checkpoint 含义的数据。只去重纯保活引用。将其纳入 R134 的现有 recording owner/资源登记设施，或共用其索引原语；不新建一套重复拥有相同资源的长期 journal。
- 封装纯保活 append、range、rollback、transfer、detach/reset；保留历史 checkpoint 的语义。若某条 copy/resolve/predication 已录制，后续失败仍必须保有实际依赖。
- 使用指针身份/真正的 COM owner，不能把不同 backing/lease 合并；在途保活直至真实 fence。小集合保持轻量，大集合复用索引，不引入每个资源一次额外 heap allocation 的新热路径。
- 回归 16 项内/外重复、跨表、跨多 draw、全部不同资源、事务失败、already-recorded copy、multi-queue、Reset/Release、prefix/Bundle、OOM；核对 unique/total resource、AddRef/Release、vector peak、retirement objects、GPU 数据。与 R133 共同测提交阶段实际引用变化。

**关闭条件：** 纯保活资源在同一 recording generation 唯一登记；已无消费者的重复引用路径移除；真正有顺序的记录与所有 GPU 生命周期回归继续通过。仅扩大 recentLimit 不关闭。

### R128 —— 细粒度缓存失效（继续测量、再收窄）

现有 `scarlett_descriptor_bridge.h::ReadMirrorMetadataVersion/SnapshotMirrorEpochs`、`core/translated_gfx/translated_gfx_caches.cpp::SyncTranslatedTableUmaTextures`、`core/uma/uma_buffer_refresh_tables.cpp::TryRefreshTableUmaBuffersFromSummaryImpl` 与 R136 Root VA cache 使用全局/设备/registry/VA/record 等不同代次。当前已开始记录 fallback 原因，尚需区分真实关联变更和无关变更导致的失效。

- 利用现有 reason counters，配对记录同资源关联事件、shard/section/record generation、cache miss/rebuild、相关范围及 guard self time。先确认高频 miss 来自哪些具体全局 epoch；避免仅凭 hit rate 决定删检查。
- 与 R116/R132/R136 共用已有 record guard、VA shard、section/range epoch 和 binding token，只有相关资源版本未变且完整覆盖得到证明时才允许局部复用。保留未知裸写、完整 remap、device/heap teardown、eviction、epoch wrap、真正 producer 变化的全局保守路径。
- 对照仅创建/修改无关资源与真实关联资源重新映射、ABA、CPU 裸写、DirectStorage、GPU ownership、并发变更、历史 token 回收。验证相同输出，记录真实 miss 减少量/认证成本。

**关闭条件：** 有可复核的原因归因和同工作量对照；去除已证明无关的失效，或者有测量证据说明某失效确为必要或优化无实际价值。没有证据的路径继续保守，不把计数器接线当作性能收口。

### R129 —— 按资源范围收窄辅助上传 Fence（R07/P06 续）

`core/queue_state/queue_exec_present.cpp:1606,3025,3786–3789` 仍有 WaitPendingAsyncUploadsOnQueue、全局 UMA prologue 锁和 WaitForCrossQueueUmaBufferUploads。`uma_upload/uma_upload_recorder.h::WaitPendingAsyncUploadsOnQueue` 汇集活跃 uploader。现有按 queue/fence 去重保护应保留；R129 已有 call-site 测量，当前还没有同工作量证明哪些等待与实际访问无关。Native GPU Wait 的 CPU 调用耗时和 GPU timeline gap 必须分别测量。

- 先标识实际 producer fence/queue/domain/写入资源与范围、consumer submission/access envelope、unknown/direct bindless 及 alias 关系，记录对应 queue gap。沿用当前 SubmissionUmaPlan/Access Summary，不额外创建第二个调度器或重复 fence registry。
- 仅在完整证明当前访问与活跃 producer 无关时省去等待；相交、未知、unbounded、alias/remap、内部 detile/Copy、Page Directory、隐式 decay、readback/ownership、同队列 ordering、held/replay 都保留必要同步。
- 保持 Signal 失败已 Execute 的资源在途、补 Signal/等待失败、device removal、跨队列可见性和真实引用寿命。禁止为了减少等待而移动 GPU writes 发布点或删除合法 barrier。
- 回归真实两队列互不相交/相交资源、相同物理 backing 不同 VA、tile/unmap、内部上传、同队列、held/replay、失败 Signal 和 GPU canary；记录实际 Wait/Signal、queue busy/gaps、overlap、upload bytes、关键路径和 P95/P99。

**关闭条件：** 不相关等待有可证实的减少，真正消费者的 fence 依赖完整，真实 GPU/XMem 回归通过；若相关场景没有可安全减少的等待，记录具体证据并保留对应保守分支。仅加计数或 CPU call time 降低不关闭。

### R08/R09 —— 无效 readback 规划的剩余工作

`core/cmdlist/cmdlist_side_state.cpp` 的真实 readback 仍是生产路径；历史实机快照出现 placed readback `plRb(c=412 ok=0 noP=412)`，同时存在真实 alias copies=1027。该旧采样仅用于定位，需在本分支固定工作量中复核。

- 只在明确无 proxy、无可用 backing 或无真实 consumer 的路径做前置拒绝；共享稳定范围/身份查询，保留真实映射变化、GPU producer、CPU 写回、模板失效、已录制命令与在途对象。
- 对照无 proxy/有 proxy、alias copy、重新映射、部分范围、CPU/GPU 混合 ownership、placed readback 与 staging budget。测无效 attempt、计划/锁/查找、真实 copy/readback bytes、GPU 数据。
- 已完成的 staging helper/写回归并不重复立项。只有消除了可证实的无效工作且未改变真正读回才关闭；若现版本不再出现该分支，附源码和固定场景计数证据移出。

## 4. P2：局部冗余与边界检查

### P09-PresentSRV（运行时同一任务）

**实施状态（本批）：** 单平面且非 HDR 时第二槽改为 CopyDescriptors 从第一槽复制，两槽绑定 contract 保持；双平面/HDR/format 变化保持原创建路径。

`core/queue_state/scarlett_present_impl.cpp:1570–1581` 单平面 compose 路径对相同 source0/srv0 两次 CreateShaderResourceView，双平面则需要两个不同 view。不要直接删第二槽：先核对 shader 绑定与两槽 contract，再用安全的 descriptor copy 或 stable SRV cache；只有相同 view/resource/generation 且目标 ring slot 已安全可写时复用。保留不同 plane、HDR、format、mip、resize、显示设备切换、fallback 和 in-flight descriptor fence。测 compose 次数、native SRV create/copy 与 CPU time。因为 Voxel Demo 默认 present=0，使用独立确定性 Present GPU oracle（同像素、双/单平面、ring wrap、设备切换）和匹配 workload 评估，不将其收益计入关闭 Present 的 Demo。

### Page Directory / 测试入口

- `core/device/device_fast_state.cpp::RegisterHeapRun` 与 `memory/scarlett_arena_residency.cpp::TryBuildFastHeapBindingLockFree` 为真实生产使用；直接 UnregisterHeap 历史只见测试，但同时维护 fast cache 失效。先搜索当前全部调用、动态入口及正常 heap/owner 退休。只有证明真正释放/同 VA 复用路径仍完成注销与失效后，才将测试独占接口收口；FastHeapCache 不作为死代码删除。
- 历史 S04/S05/S06/S09、D01–D09 的测试结构仍需按现役调用复核，特别是 `test_writable_alias_gpu.cpp::RunR23UmaMemOracle` 的 map/unmap、格式与预算混合职责。复用现有 fixtures 的 device、fence、readback；逐项保留 CPU/GPU/XMem/SDK ABI、真实序列、像素与独立失败断言。确认同一契约重复才合并，不删功能不同但初始化相似的测试；保持 case ID、gate 依赖及 skip/fail 语义。
- 归并测试时先记录原 manifest/用例覆盖，运行新旧定向 gate，确保失败用例仍实际执行 production path。不能为缩短代码把真实 GPU/XMem 回归变成纯 CPU helper 测试。

### LARP 对照小项实施状态（本批）

- NEW-3（部分）：PSO 磁盘身份门槛新增 DeviceId 非零、描述非空与 effectiveDriverVersion 非零；软件/远程适配器排除未实施——本项目测试夹具与开发环境使用软件适配器且磁盘库为正式路径，排除将使既有 PSO 持久化用例失败，故保留该差异。
- NEW-7：宽高比补偿新增相对差小于 1% 时全幅的容差，并支持 PC_COMPAT_D3D12_STRETCH=1 整体退出补偿。
- NEW-8：HDR 纸面白回退值改为 150，并支持 PC_COMPAT_HDR_PAPER_WHITE（80..500 钳制）独立于系统滑块配置；探测成功时仍跟随系统 SDR 白电平。
- C04 残余：srv_backing_decode 的 TrimIdle 全重置与 EnsureOwner 设备切换路径已检查 FlushAndWaitCpu 返回值，等待失败时跳过强制修剪/空堆回收。
- NEW-5：片段退休的 6 帧/2000ms 时间宽限旧路径已删除（常量、RestingPiece 字段与三处登记参数一并移除），归还仅由 copy fence、描述符清除序号、consumer fence 与 upload 引用四项在途条件决定。
- API-06：Bundle 经队列直接提交的生产拒绝补齐回归子场景（scarlett_command_objects），断言队列依赖失败且 fence 不完成。
- PSO-05 经核查已由现行实现覆盖：WarmPipelineUsageBook 以临时文件加原子发布保存，Load 丢弃未终止尾行，无需改动。
- Demo Present 对照：uma-tex-tiled -Present 在清理分支与主线 DLL 上同为 descriptor_errors=236 失败，为既有问题，非本批引入；P09 本身仍以该模式外的独立 Present oracle 为验收条件。

## 5. 尚需保留的历史专项验证边界

这些是尚未完成的专项验证，而不是重新实施已提交的旧清理。运行时审计为正确性事实来源；核对最新回执后关闭，不重复统计源码任务。

| 范围 | 剩余验证 |
| --- | --- |
| C02 / R38 | 真实 XMem reservation 销毁、同 VA 重分配及旧 recording lease 的 GPU 对照；保留在途保活与 PFN 失效。 |
| C04 / R64 | mip overlap 的非零 volume Z、array + shrink、src/dst 相等组合；检查真实上传与完成 fence，复用现有 readback fixture，补实际 slice 断言。 |
| C02/C06 / R66/R67 | XMemCompat CPU span 分类、VirtualQuery API 失败注入及真实 GPU 混合 ownership 的未覆盖边界；此前 nominal/extremes 已通过的回归继续使用，不重新立项。 |
| H04/P08 / R40/R71 | 真实 DXGI 压线、overTargetMs、环境覆盖、BAR/各 pool/独立 committed 的物理归属与释放；已删除的无消费字段不恢复。 |
| C04/C06 | 上传首次/补发 Signal 或等待失败、环满、多队列在途、CPU completion 发布及资源退役，复用现有 uma-copy-partial-completion/resource_pool_core 和真实队列延迟用例。 |
| C01/C05、深度/材质、查询/CopyMemory | 游戏室内明暗、脸部材质、深度细线、Device Hung，以及运行时尚开放的 pipeline statistics/CopyMemory order 等独立正确性专项，按运行时审计验收，不因性能清理或单次运行正常而关闭。 |

## 6. 架构边界、实施与验收要求

### 6.1 收敛目标

沿用现有 registry/backing identity/generation → Descriptor Binding Plan + immutable ResourceAccessSummary → Recording 唯一持有及有序访问登记 → QueueSubmissionPacket/SubmissionUmaPlan → dirty query、upload、实际 resource-scoped producer fence → Native D3D12。稳定 view/backing facts 尽量解析一次；实际数据变化、CPU/GPU ownership、barrier、producer fence 和执行顺序在对应阶段计算。保持现行 PCSH/Victory ABI、原生连续 descriptor table、WriteWatch/RO proof、共享 backing、PSO 预热、Allocator Pool、Indirect Clamp 与 GPU Detile。

**禁止只把重复代码搬到共享 helper 后仍在多处执行，禁止新增一份没有正式消费者的 summary/cache/packet 元数据，禁止用另一套长期 cache 掩盖现有 cache 的生命周期问题。** 允许必要的保守 fallback 和有独立职责的保活层，但必须说明触发条件、真实消费者、寿命边界与可测成本。

### 6.2 分批实施与依赖

- 先从当前 HEAD 和工作区差异核对每项所列符号，避免覆盖并行代理改动。若该项已由新提交解决，按关闭条件检查实证，不重复实施。文档清理以真实调用链为准。
- 将正确性修复、纯等价归并、性能路径变化分别拆为可独立验证的提交。跨模块接口由主代理统一；提交时按原有 ABI、资源身份、回滚与退休契约执行。保持同一项目的既有测试和模块边界。
- 不把技术难点藏进新增 TODO、恒 false feature flag、无消费者字段、空实现或仅测试 helper；若在合法正确性条件下该优化不可行或收益不成立，保留具体反例/测量证据、说明选择并缩小任务边界；可以据实关闭无价值的优化，而非强行实现不安全的快路。
- 本机遵守 AGENTS.md：构建、shader 翻译、PSO 预热合计最多物理核心的一半，主代理统一构建，测试使用明确的冻结 DLL/依赖/输入，不启动无关并行实机任务。

### 6.3 统一验收标准

1. **源码验收：** 列出旧调用点、替代入口与正式消费端；全仓搜索验证所有调用方已迁移、无活跃等价重复执行、无未使用新增状态及旁路。复杂度优化要核对最坏分支，不能只看主路径。
2. **行为验收：** 先执行相关定向 CPU/GPU/XMem oracle，包括上述正例、边界、失败/回滚、真实 GPU 原始字节或像素；共享接口改动需检查所有调用方。测试须实际调用生产路径，保留现有 SDK/ABI、descriptor publication、资源 lifetime、device failure 等约束。
3. **集成验收：** 按现有入口 `d3d12_xs/build.ps1 -Gate strict -RequireGpu -RequireXmem -RequireSdk`，遵守并行限制及 SDK 路径；保留完整 CASE_RESULT/SUMMARY、失败/跳过/阻塞、DLL hash、源码指纹、实际加载模块和独立 SDK ABI/导入导出检查。已有旧版本的 Strict 不能直接作为新提交的回执。
4. **性能验收：** 对每批关键热路径冻结当前 main 基线与仅含对应补丁的候选，使用同 PCSH、PSO seed、环境、驱动、XSS/FSR Off、分辨率、工作量和输入；Release 与 Performance 分开，至少三次单变量 A/B。首轮先取得本次同源基线，历史 Demo（55c781b 热中位 11.136 ms、PC 1.528 ms；UMA 工作量不同）仅为排期参考。此前游戏/诊断样本与旧版本的提升不直接归因到此清理分支。真实游戏只用于必要渲染/稳定性验证。
5. **必须记录指标：** p50/p95/p99、有效工作量、CPU exclusive/inclusive self time、GPU timestamps/queue gaps、native submissions、token scan/bytes/hash、descriptor create/alloc、cache hit/miss 原因、unique/total refs、AddRef/Release、retirement、实际 dirty/upload/readback bytes、Private Commit/WS 及 DXGI local/non-local 的峰值/采样方式。不要相加嵌套/并行时间，不把 GPU Wait 的 CPU 调用耗时当 GPU 空闲时间。优先报告每千次绑定/每个固定 workload 的实际成本。必要时单独 Present oracle。
6. **关闭台账：** 每项按其明确关闭条件提交；同时记录实际代码路径变化、对应 commit、真实回执和仍保留的 fallback/风险。源码提交、编译成功、增加计数、CPU helper 通过或局部共享实现均不自动表示完整收口。未通过的条件留在活跃表，标明具体失败与下一步；完成且回执已核对的条目从本活跃报告移除，证据归历史审计/Git，不保留空表或过时“全部完成”声明。

### 6.4 合入与文件归属

清理分支最终通过相应验收后再协调合入 main，复核合并冲突尤其是 descriptor pending、streaming texture、资源寿命相关提交；以合并后的实际源码/构建/回执为准。保留当前运行时正确性审计和仍有价值的历史证据；已完成的 BCPack/应用配置迁移、旧清理回执等不再作为本活跃计划的正文。此文档更新是源码审计记录，未执行新构建、真实 GPU 测试或性能 A/B。

## 7. 2026-12-10 并行复核：冗余链路补充

本节由五路只读子代理分域核查并经主代理抽查承重证据后写入，基线为 HEAD `62693f7`，行号以符号为准。NEW-DESC-1 与 NEW-UMA-3 为同一重复点，合并统计；NEW-RES-1、NEW-RES-2、NEW-RES-3 与 NEW-CMD-10、NEW-Q-6 交叉引用同一登记机制，实施时只计一次；NEW-CMD-4、NEW-CMD-14 归入第 4 节测试入口工作，不另立编号。

### 7.0 正确性优先项

- **NEW-RES-3（P0 正确性，R138 验收前置）：** `RetainTransferResourceDedup`（`core/cmdlist/cmdlist_side_state.cpp:4338-4355`）返回 `void` 且以空捕获吞没 `emplace_back` 分配异常，19 处生产调用方无法得知登记失败；同向量其余助手分别返回成功标志或 `E_OUTOFMEMORY`。改为返回状态并传播录制失败，或在 NEW-CMD-10 的统一登记入口中一并解决；验收须含分配失败注入断言。
- **NEW-RES-5（P0 正确性，待触发证明）：** `UmaTextureShardedReadCache::Lookup`（`srv_backing/srv_backing_uma_texture_pools.cpp:35-41`）先在分片互斥量内复制裸指针，返回后在互斥量外执行 `ComPtr` 赋值；驱逐侧先擦除该缓存再擦除主表，期间不持有读者引用，源码可证存在读者对已释放对象执行引用计数操作的窗口。表值改为 `ComPtr<ID3D12Resource>` 使复制在分片互斥量内完成；验收须含并发驱逐与查找压力测试。实际触发条件未证明，不预断已发生故障。
- **NEW-RES-6（P1 正确性）：** `ResolveUmaTextureByNative`（`srv_backing/srv_backing_uma_texture.cpp:3195-3228`）依次查询 TLS 512 槽、镜像与映射表三层同一事实；映射表六处写入中有两处未递增 `umaTextureMetaGeneration_`（新建绑定插入、升级擦除旧资源）。每处写入在持互斥量区段内统一递增，或评估删除 TLS 层；验收须含同地址新资源不命中旧 TLS 条目的确定性用例。
- **NEW-Q-4（P1，R138 残余）：** `PrepareBatch`（`core/queue_state/scarlett_command_submission.cpp:2493-2537`）在 `keepAliveAlreadyDeduplicated=true` 时不构建去重集，仅在原生列表集合内查重，keepAlive 逐项无条件追加。生产路径 predicated、selective UAV、mapped texture 三类 prologue 列表同时进入原生列表与 keepAlive，使 `pendingKeepAliveObjects_` 计数与唯一对象数不符并多一次引用操作。登记侧省略与原生列表重复的指针，或收紧契约并同步全部生产调用方（当前恒为真调用 2 处）。
- **NEW-CMD-8（P1，待 ABI 确认）：** Copy 的 Flags 双 vtable 入口（槽位 `0x2A8`、`0x2B0`）汇合至同一实现，`CopyTextureRegionCommon` 的 flags 为未命名参数（`core/d3d12_xs_cmdlist_copy.cpp:878`），`CopyResourceCommon` 的 flags 仅作失败记录数值参数，两入口参数值不影响行为且无枚举定义可查。本仓无法确定保留字段或实际语义；须先依据 GDKX 头文件确认，不得删除任一 vtable 入口，确认为保留后对非零值显式记录失败。
- **NEW-CMD-16（P2）：** 周期遥测同一次转储内两次读取图形跳过明细（`core/cmdlist_telemetry.cpp:1087,1091`），汇总行与明细行可能不一致。改为单次读取后由明细计算汇总，保持字段名与格式不变。

### 7.1 描述符与绑定（NEW-DESC-1 至 NEW-DESC-6）

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-DESC-1 | `syncToken` 在已解析令牌缓存命中且已见纹理未命中后，仍执行 `InspectCpuMirrorSrv`（`translated_gfx_caches.cpp:1711`）、重复 `MarkResolvedToken` 并以同参数第二次 `LookupSeenTex`（`:1744`）；两次查找之间无已见缓存写入。NEW-UMA-3 为其中第二次查找子项，合并统计 | 命中且资源非空时直接以缓存资源同步，删除重复解析、标记与查找；保留同表去重与纹理突变标志 | R132 相邻独立，P1 |
| NEW-DESC-2 | `reuseOnly` 探针以空令牌缓冲调用 fast-reuse（`descriptor_tables.cpp:3510`），TokenCmp 候选在 `:3310-3314` 因无缓冲恒拒绝，且拒绝前已付代次检查；第二次完整解析才以已分配缓冲命中同一查找 | 第一步将无缓冲拒绝前移至代次检查之前；第二步先统计探针与 TokenCmp 命中占比，占优时在探针内提供令牌缓冲 | R116 相邻，P1 |
| NEW-DESC-3 | 小镜像慢候选循环按候选重复求值与候选无关的 `recordsCurrent`（`descriptor_tables.cpp:3752`，逐令牌取分片共享互斥量），且同表达式两次调用 `guardCurrent`，第二次分片检查为紧邻的 `pendingPublicationsCurrent` 子集 | 循环内惰性缓存 `recordsCurrent` 并以记录驱逐代次复核；第二次求值改用仅代次版 | 新增独立，P1 |
| NEW-DESC-4 | 计算侧 `recordViewAccess` 以 `wantTextures \|\| wantWriters` 单标志控制 SRV 与 UAV 两类收集（`cmdlist_binding.cpp:522-524`），仅写 UAV 时全部 SRV 令牌被解析且结果无生产读者（`cacheable` 不被读取），同令牌一次派发至多解析三次 | 接口拆为 `collectSrvTextures` 与 `collectUavTextures`，保留单标志包装供测试与图形侧 | R132 相邻独立，P1 |
| NEW-DESC-5 | 预扫描可信时仍在判定来源前对溢出令牌缓冲执行分配与清零（`descriptor_tables.cpp:4947-4955`，65–384 项），可信路径从不写入仅读缓冲；分配失败还可提前返回内存不足 | 分配延迟至首次新鲜读取，与内存不足返回一并延迟；门槛逐项等价核对后实施 | R116 相邻，P1 |
| NEW-DESC-6 | `LookupBoundedRootViewCached`、`StoreBoundedRootViewCached` 与双重 `AcquireBoundedRootView` 重载均为单调用纯转发（`translated_gfx_caches.cpp:609-755`），另有重复前置声明（`cmdlist_translated_gfx.cpp:1486-1490`） | 函数体并入唯一实现，删除助手与转发重载，两个调用点不变 | R134 相邻结构项，P2 |

### 7.2 UMA 缓冲与纹理（NEW-UMA-1、NEW-UMA-2、NEW-UMA-4 至 NEW-UMA-8）

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-UMA-1 | 计算优化路径已取得摘要（`cmdlist_binding.cpp:555-561,1435-1441`）但纹理同步仍走无摘要旧重载（`:603-604`）；回退路径回调不含 lease（`compute_recording.cpp:620-622`），跳板仅以令牌路径调用 | 优化路径转发摘要；回退路径扩展回调传入摘要与 lease，统一经摘要入口 | R132 残余，P1 |
| NEW-UMA-2 | 根索引单槽准备在保留阶段已 `InspectCpuMirrorSrv`（`cmdlist_translated_gfx.cpp:2311-2317`）但结果不传递；摘要重载无相对槽参数，宽摘要单槽被判偏移不确定并回退令牌路径，同一令牌共检查三次 | 摘要入口增加相对槽参数并按实际槽消费；保留阶段结果供登记，动态同步仍执行 | R137/R132 残余，P1 |
| NEW-UMA-4 | `SummaryPlanCacheEntry` 三字段与 `SummaryDedupEntry` 四字段仅定义与写入、无读取点（`uma_buffer_refresh_tables.cpp:633-635,667-672` 对照命中判定 `:402-472`）；`TextureAccessEntry::sampleCount` 与同对象 `nativeDesc.SampleDesc.Count` 比较恒相等 | 删除七字段及恒真校验，不改变现行判定；拟用作新守卫须先按 R128 测量 | R128 相关、R132 残余，P2 |
| NEW-UMA-5 | `UmaBufferRefreshStats` 21 个公共字段从未赋值且无读者，两个生产快照调用点与格式化输出均不读取（`uma_buffer_refresh.h:154-223`、`uma_buffer_refresh_state.cpp:3938-4109`） | 删除 21 字段，删除前全仓复核，保留仍有输出或测试读者的字段 | 新增，P2 |
| NEW-UMA-6 | `RefreshTranslatedTableUmaBuffers` 摘要参数在生产 3 处与测试 19 处调用中无一传入非空摘要，摘要分支（`uma_buffer_refresh_tables.cpp:731-737`）不可达，与唯一可达入口 `RefreshScannedTableUmaBuffers` 重复 | 删除该参数、租约参数与分支，需摘要时传唯一入口 | 新增，P2，与 NEW-UMA-1 配合避免双入口转发 |
| NEW-UMA-7 | 摘要计划构建对同缓冲多条目逐次以同参数查询未投影元数据（`uma_buffer_refresh_tables.cpp:556-574`），区间合并发生于查询之后，循环内无备忘；令牌路径已有按资源备忘对照 | 循环内保存最近一次查询的原生缓冲与结果，不保留跨构建状态 | R128 相关，P2 |
| NEW-UMA-8 | 完整哈希且内容全零时，上载准备阶段仍重复全量非零扫描（`uma_upload_staging.h:335-346`）；仅该子路径成立，存在非零内容时第二次扫描通常提前返回 | 仅完整哈希证明全零且直连存储代次未变化时省略扫描并保留现有返回语义；采样模式不变 | R132 残余，P2 低优先级 |

### 7.3 队列、提交与 Present（NEW-Q-1 至 NEW-Q-10）

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-Q-1 | 准备循环对同一 `dynamicTableLeases` 遍历三遍并构建两次哈希集合（`queue_exec_present.cpp:2502-2513,2227-2235,2696-2737`），严格拒绝判定、保活登记与未解析 UAV 诊断语义次序不同 | 单遍收集三类结果并先完成拒绝判定；录制唯一性已由 R134 入口保证时去除重复集合 | R134 残余，P1 |
| NEW-Q-2 | `boundDescriptorHeaps` 在捕获、保活登记、触及堆与直接堆收集共四处遍历，每条路径命中三处且各伴线性查重（`queue_submission_packet.h:108-116`、`queue_exec_present.cpp:2650-2694`） | 准备循环内单遍完成登记与两类收集，保持首次出现次序；捕获期同理填充供提交期直接消费 | R133 残余，P1 |
| NEW-Q-3 | Ordered 与 Held 两路径先完整捕获 Packet 后才判定准入拒绝，拒绝时已捕获引用整包释放并由同步路径重新收集（`queue_async_sync.cpp:1525,1542-1575,743,766`） | 捕获前预筛选并消除 Held 双重判定，锁内保留最终判定；新增捕获后拒绝计数 | R133 残余，P1 |
| NEW-Q-4 | 见 7.0 | 见 7.0 | R138 残余，P1 |
| NEW-Q-5 | `WaitCrossQueue`（`uma_buffer_refresh_state.cpp:4493-4532`）对未完成上游 fence 的相同（fence，value）每批重复下发 `Wait`，未复用同域 `QueueGpuWaitOnce` 的高水位去重；调用点每批无条件进入（`queue_exec_present.cpp:3783-3789`） | 改经去重入口或保存已下发高水位，目标值增大时仍须下发 | R129 残余，P1 |
| NEW-Q-6 | 屏障路径以尾部 8 项窗口（`cmdlist_barriers_queries.cpp:58-71`）与侧状态标志双重依据判定已登记，与同向量全量唯一助手不一致，可重复追加 | 改用同一全量唯一入口；窗口仅保留于设备信任快路且不作唯一依据 | R138 残余，与 NEW-RES-2 交叉，P1 |
| NEW-Q-7 | HDR overlay 两源为持久对象且格式固定，`RecordComposePass` 每帧仍在两槽重新创建相同 SRV（`scarlett_present_impl.cpp:1580,1589,1650-1716`），slot 复用前已等待完成 | 按（资源强引用，格式）保存最近键，命中且 slot 安全时省略创建；释放资源时同步失效，由独立 Present oracle 验收 | P09 残余，P2 |
| NEW-Q-8 | `provablyEmpty` 探针（`queue_exec_present.cpp:2593-2603`）与保活登记（`:2239-2243`）对四组对象重复追加，仅图形与顶点暂存缺少等价空谓词的列表触发，频率无计数 | 补空谓词删除探针，或使探针结果直接作登记输入；先补探针失败计数 | R133 相邻，P2 待测 |
| NEW-Q-9 | async 准入与引用判定在互斥量内多重线性扫描（`queue_submission_packet.h:173-179`、`queue_async_sync.cpp:1909-1919,1828-1840`），同批待处理列表一次准入至多扫描两次 | 先增比较次数与持互斥量时长计数，确认量级后再消除重复全扫描，不新增并行登记结构 | 新增，P2 待测 |
| NEW-Q-10 | `queue_exec_present.cpp:2613` 的 `listValueWaits` 全文件仅一处无读者求值；`RecordedPlacedBufferReadbacks` 同批列表在准入、准备、提交后三处重复求值 | 删除无读者求值；准备期保存逐列表标记消除第三次求值，删除准入期调用前须确认记号语义等价 | 新增微小项，P2 |

### 7.4 资源寿命与设备（NEW-RES-1、NEW-RES-2、NEW-RES-4、NEW-RES-7 至 NEW-RES-10）

NEW-RES-3、NEW-RES-5、NEW-RES-6 见 7.0。

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-RES-1 | 同名 `RetainTransferResourceUnique` 的 srv_backing 版仅扫描尾部 128 项（`cross_format_alias_twins.cpp:62-84`），UMA 版全量扫描；空指针返回值相反 | 删除 srv_backing 本地版改用统一全量助手，统一空指针语义；若依赖方向不允许，将助手移至两域可引用的低层头文件 | R138 修正，与 NEW-CMD-10 同项，P1 |
| NEW-RES-2 | `transferResources` 由五套机制写入（`RetainResource`、`RetainTransferResourceUnique` 两版、`RetainTransferResourceDedup`、`RetainCopyResources` 与屏障直接追加），向量无索引，整段录制趋近二次复杂度；屏障窗口未命中且无侧状态标志时重复追加（`cmdlist_barriers_queries.cpp:58-135`） | 单一登记入口并保留顺序语义，成员资格与索引收敛于一处；`RetainClearResourceFast` 操作不同向量，保留独立 | R138 残余，与 NEW-Q-6、NEW-CMD-10 交叉，P1 |
| NEW-RES-4 | `EnsureHeapRegisteredWithPageDirectory`（`device_fast_state.cpp:1446-1476`）对同一裸堆指针依次快速缓存无锁扫描、持互斥量映射表查找、分配动态视图段、再登记并映射重复登记为成功；快速缓存上限 16 槽且满时静默放弃，并发首次登记可双双租用 | 单一持互斥量区段完成查找、分配与登记，删除前置两级查找与重复成功分支；快速缓存去留按登记超过 16 堆的查找计数决定 | 第 4 节 Page Directory 残余，P1 |
| NEW-RES-7 | 四类仅测试使用的失效注入与时钟替换在每次登记、升级、信号、取时中被原子读取或指针读取（`srv_backing_decode.cpp:768-777,3038-3054`、`srv_backing_upload.cpp:1116-1118`、`srv_backing_uma_texture.cpp:35-37,485`），生产调用均为 0 | 以编译期门控或测试链接替换保留注入能力并将正式构建中的状态与符号排除；保留现有测试断言语义 | 第 4 节测试入口同类，P2 |
| NEW-RES-8 | `GraphicsRootVaStableCache::Entry` 的 `nativeOffset` 与 `remainingBytes` 仅写入无读取，命中路径重新计算相同值；清零函数名为按设备，实际仅清当前线程全部条目（`cmdlist_translated_gfx.cpp:383-384,609-610,4252-4260`） | 删除两字段；函数更名为与线程范围一致的名称或按设备选择性清零，跨线程延迟释放以显存测量在 R136 验收中关闭 | R136 残余，P2 |
| NEW-RES-9 | `pc_compat::PurgeCpuUmaTextureAtVa` 为纯转发且源名生产调用为 0；`ScarlettTranslatedPageDirectory::Initialize` 生产调用为 0、测试 22 处，生产仅用 `ConfigureLazy`；`PageDirectoryTestAccess` 已与生产包含链隔离 | 删除转发名改用源名；`Initialize` 降级为测试可见或改测试用惰性路径后删除 | 第 4 节残余，P2 |
| NEW-RES-10 | `MaintainOnPresent` 每次呈现边界在分配互斥量内对每个静息片段评估四项在途条件并逐消费者围栏点查询驱动完成值（`srv_backing_decode.cpp:1638-2035`），三条触发路径共用全量扫描，占比无测量 | 以已缓存完成值预筛或以围栏水位未变化时省略重复扫描，不改变四项判定；先统计每次查询次数与持互斥量时长 | NEW-5 残余结构，P2 待测 |

### 7.5 PSO 与命令、测试诊断（NEW-CMD-1 至 NEW-CMD-16）

NEW-CMD-8、NEW-CMD-16 见 7.0，NEW-CMD-10 见下表且与 NEW-RES-1 至 NEW-RES-3 同项。

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-CMD-1 | `translated_shader_cache` 三项转发声明与定义仅调用 `scarlett_pipeline::` 真实现；转发 `Observe` 生产与测试调用均为 0，转发 `Set` 仅测试调用 2 处，转发 `Current` 生产 2 处、测试 10 处 | 删除转发三项，调用方改用真实现全限定名，保留 provider 排空契约 | 新增，P2 |
| NEW-CMD-2 | `GraphicsPsoWaitSlice` 仅测试构造 1 处，与已有 `ScopedBucketWaitSlice` 职责与账本完全一致（`translated_pipeline_library.h:387-397`、`translated_pso_scheduler.cpp:736-752`） | 删除该类，测试断言改用内部等待切片或既有剩余预算断言 | 新增，P2 |
| NEW-CMD-3 | `QueryPrimedStaticSamplerOrderDigest` 仅测试调用 1 处；registry 摘要字段以一域字符串计算，生产摘要以另一域独立计算并供缓存键，registry 字段无生产读者（`translated_root_signature_cache.cpp:445-466,529-542`） | 删除函数、字段与累加，测试改用已有就绪与位置断言 | 新增，P2 |
| NEW-CMD-4 | `IsSlowThrottleActive` 仅测试调用 2 处，同状态已有生产遥测字段与两处生产读者；`PriorityPromote(bool)` 4 处调用全传真，假分支映射无使用点 | 测试改读遥测字段；bool 重载删除，四处改用 `PriorityPromoteAtLeast(High)` | 第 4 节测试入口实例，P2 |
| NEW-CMD-5 | FNV-1a 三份实现（公共实现 `common/pc_compat_hash.h:10-39`、`scarlett_translated_shader_cache.h:1124-1138`、`pipeline_cache_file.h:19-57`）函数体相同，另有一处内联重写（`scarlett_translated_shader_cache.h:1635-1651`） | 以公共实现为唯一实现，替换须保持基值、素数、域字符串与字节顺序逐位一致，摘要进入文件身份与缓存键 | 新增，P2 |
| NEW-CMD-6 | 计算 PSO 四阶段接线在调度器内重复三份，其中两份调用方传固定存储、blob feeder 传按资格存储，去重表登记行为已分叉；`BuildComputePsoUnified` 仅 1 处生产调用，与头文件三方共用注释不符；`driverWarmOnly` 无真值使用点 | 提取单一阶段工厂，存储策略以枚举显式命名并记录理由；删除未用选项或补真实调用，注释与实际调用二选一；publish 回调保持分离 | 新增，P1 |
| NEW-CMD-7 | 图形 PSO 四阶段接线在 bridge 内重复四份（`translated_graphics_bridge.cpp:2541-2875`），已有 `MakeGraphicsReplayPhases` 仅覆盖两处主机预热调用 | 参照已有工厂参数化提取共享工厂，四处迁移，变体合并、帧预算与诊断注记差异以钩子保留 | 新增，P1 |
| NEW-CMD-9 | `ResolveSubresourceX` 本地路径两个互斥分支执行逐字相同的 Recorder 调用（`cmdlist_copy.cpp:1644-1673`） | 改为区域成功执行区域调用、否则单一 Recorder 调用的顺序结构 | 新增，P2 |
| NEW-CMD-10 | `transferResources` 去重四份实现失败语义不一致：span 版整体回滚返回错误码、单资源版吞没失败（见 NEW-RES-3）、两版同名助手空值返回值相反且一版为 128 项尾部扫描 | 声明区提供单一实现（单资源版返回状态、span 版整体回滚），迁移全部调用点，删除其余三份；`RetainClearResourceFast` 与 `RetainResource` 不纳入 | R138 子证据，与 NEW-RES-1 至 NEW-RES-3 同项，P1 |
| NEW-CMD-11 | `IsBlockCompressedUmaFormat` 重新枚举 21 个 BC 格式（`translated_gfx_caches.cpp:786-814`），与公共判别函数经家族映射逐项等价，本地函数仅 1 处调用 | 删除本地枚举改用公共函数，新增格式变体只维护公共一处 | R132 同文件相邻，P2 |
| NEW-CMD-12 | SHA256 十六进制格式化四份实现核心循环相同，仅长度与载体不同，另有一处 trace 内联循环 | 在 `scarlett_sha256.h` 增加规范实现，四处改为薄封装，保留 16 字节版哨兵语义 | 新增，P2 |
| NEW-CMD-13 | `LoadPinnedSystem32Module` 在 d3d12_xs 与 amd_fidelityfx_xbox 两二进制中逐行重复实现（`translated_runtime_helpers.h:42-70`、`ffx_xbox_runtime.cpp:640-665`），两二进制不可互相链接 | 移入 `common/` 公共头文件，ffx 构建脚本补包含路径，不引入静态导入 | 新增，P2 |
| NEW-CMD-14 | `ListScratch` 三项访问器仅供测试调用 11 处，生产经友元与行为方法访问批次状态（`translated_indirect_clamp.h:172-202`） | 二选一：改行为级回读断言后删除，或注释标注测试专用并备案；未确认替代断言前不删除 | 第 4 节测试入口实例，P2 |
| NEW-CMD-15 | 测试头文件本地重定义 `CreateDefaultBuffer`（`tests/memory/p02_r09_uma_access_oracles.h:80-105`），与其余测试已用的规范实现签名与拒绝条件不同，调用 12 处且 flags 仅两种取值 | 删除本地版，调用改为规范实现并以成功码包装判定 | 新增，P2 |

## 8. 2026-12-10 并行复核：修复文档错误写入核查

本节由十二路只读子代理分文档与提交记录核查并经主代理抽查后写入。判定分类沿用核查标准：错误宣称已实施或已修复、部分实施误写为完成、代码已实施但文档描述错误、文档过期、已完成仍滞留活跃或剩余统计、内部矛盾、跨文档矛盾、跨分支冲突、重复统计、无法由源码确定须运行验证。修正原则：仅修正现行状态表述并保留缺陷发生时的历史证据，不删除历史审计记录；同一工作只保留一处权威状态，其余文档以引用代替重复结论。

### 8.1 清理文档本身

| 项 | 文档位置 | 代码事实 | 判定与修正 |
| --- | --- | --- | --- |
| 头部基线 | 第 3 行旧表述 | HEAD 已为 `62693f7`、领先 48 个提交、工作树干净 | 文档过期，已由本文件头部更正 |
| R116 新鲜读取概括 | 第 39 行称 stamp 不一致时丢弃快照改新鲜读取 | `4a7f8b7` 后小镜像物化站点确执行复验与重新读取；快速复用令牌比较站点（`descriptor_tables.cpp:3454-3486`）仅返回未命中并置信号，未在函数内重新读取，扫描前 stamp 仅参与期望计算 | 部分实施概括过大，须区分两类站点；`a686104` 时点残余窗口已由 `4a7f8b7` 关闭，旧残余表述已过期 |
| R132 消费者范围 | 第 14 行与第 61 行称 Texture UMA 已有真实消费者 | 摘要消费者仅见图形侧三处；计算侧 `cmdlist_binding.cpp:603-604` 仍走无摘要旧重载，执行散列、解析与 `GetDesc`；计算侧仅以摘要证明无纹理时省略同步 | 部分实施误写为完成，须限定图形侧并保留 NEW-UMA-1；命中率待实测 |
| R137 宽表用例回执 | 第 121 行称新增 `wide_table_gpu_readback` 并覆盖所述范围 | 用例源码与探查范围存在（`test.cpp:5238-5731`），本批 HEAD 无执行通过回执，文档头部声明构建产物不构成 GPU 回执 | 用例实现成立，通过状态无法由源码确定，须 GPU 验证 |
| R134 直接 resize 计数 | 第 99 行称 indirect 与图形侧共三处 | 图形侧三处与 indirect 一处共四处均已迁移（`cmdlist_translated_gfx.cpp:2352,3848,4561`、`translated_gfx_indirect.cpp:1788`），覆盖完整 | 代码已实施但文档计数错误，改为四处 |
| R136 全字段与校验范围 | 第 154 行称反向查找全字段再校验、代次校验与槽位覆盖释放并在 Reset 清理 | 反向查找仅比较原生对象、类型与 GPU 地址并条件比较注册表代次（`cmdlist_translated_gfx.cpp:452-463`，主代理已抽查）；反向写入仅慢路径，正向覆盖不清除旧反向槽位；Reset 清理仅当前线程（`:4252-4260` 对照 `:435` 线程局部存储）；另见 NEW-RES-8 两字段只写不读 | 部分实施误写为完成，须列明条件、失效降级与线程范围，生命周期闭环仍未满足第 163 行关闭条件 |
| R138 完整唯一与示例归属 | 第 20 行与第 167 行 | 同名助手 srv_backing 版仍为尾部 128 项（主代理已抽查 `cross_format_alias_twins.cpp:71-72`）；`uma_buffer_refresh_tables` 无录制期 `transferResources` 引用，当前残余为屏障窗口与 `scarlett_native_transfers.h` 直接追加 | 部分实施表述须限定 UMA 版指针助手；示例文件改为当前残余点，详见 NEW-RES-1、NEW-RES-2、NEW-CMD-10 |
| R128 已实施部分未拆分 | 第 21 行与第 180-183 行 | `IsAccessSummaryMirrorCurrent` 已按逐记录与逐 VA 分片判定（`descriptor_tables.cpp:986-1015`），`ReadMirrorMetadataVersion` 已排除拓扑代次，图形缓存已忽略两类无关代次；残余全局 `BufferMutationEpoch` 仍在缓冲刷新计划准入（`uma_buffer_refresh_tables.cpp:339-363,616-617`）；fallback 计数分桶与归因条目不完全对应 | 文档过期，须拆分已实施局部守卫与残余全局代次，计数分桶不得单独作归因，详见 NEW-UMA-4、NEW-UMA-7 |
| R129 Present 等待计数 | 第 22 行与第 190 行 | 调用点计数仅覆盖 Execute 两处等待（`queue_exec_present.cpp:485-491,3020,3788-3793`），Present 等待点（`:1606`）无计数且不在导出格式中 | 文档过期，测量范围须限定为 Execute 路径；等待缩小本身未宣称完成 |
| R08/R09 拆分与样本数字 | 第 23 行与第 201、203 行 | 辅助函数内无代理或无地址前置拒绝已实施（`cmdlist_side_state.cpp:2217-2281`），调用方仍预执行准备并重复代理查询（`cmdlist_copy.cpp:891,912-938`）；计数语义中无代理分桶同时覆盖无地址情形；历史审计同指标为 `c=888` 与 `aliasCopies=0`，与本节 `412/1027` 不一致且无样本版本日期 | 已完成部分仍滞留活跃表，须拆分辅助函数内已完成与调用方残余；旧数字须标注样本来源，复核须实测 |
| 第 5 节三行混写 | 第 239-242 行 | C04/C06 上传 Signal 行所列子项已有用例覆盖（`uma_copy_completion_oracle.h:152-479`，注册名 `uma-copy-partial-completion`）；H04/P08 行合成子项已有用例而真实 DXGI、BAR 子项无回执；C02/C06 行真实 GPU 混合所有权已有 `r66-xmem` 用例，真正残余为 VirtualQuery 失败接缝与特定查询分支 | 三行均须拆分已完成子项与真实残余，合成证据不得冒充真实硬件结论 |
| Page Directory 收窄状态 | 第 217 行 | 文档为条件式表述、未宣称已收窄；生产无 `UnregisterHeap` 调用，重复注册被作成功处理，生产堆在关闭前同址复用是否成立无源码证明 | 无法由源码确定须运行验证，保留条件式表述，详见 NEW-RES-4 |
| P09 条件与分支 | 第 211 行 | 条件为非 HDR overlay 而非一般 HDR（`scarlett_present_impl.cpp:1590-1602`），主调用方不传该标志，HDR10 单平面测试亦入复制路径；无格式变化单独保持创建分支；现有像素测试不能验证第二槽内容且无次数断言 | 代码已实施但文档条件错误，须改条件表述并补第二槽断言，详见 NEW-Q-7 |
| NEW-5 残留与测试措辞 | 第 227 行 | 三项旧标识已确认消失，3D 帧计数仍写入无生产读者字段（`queue_exec_present.cpp:1773`、`srv_backing_decode.cpp:3964-3966,3898`）；测试仍以 6 帧与 2000ms 为保持休眠条件，但由描述符门槛保证，不能证明宽限删除 | 部分实施误写为完成，计数写入列入清理，测试措辞改为以描述符清除与四项在途条件为据 |
| NEW-8 环境变量与测试 | 第 225 行 | 环境变量仅在非 HDR 或探测未知时作回退，HDR 且探测已知时被系统值取代（`scarlett_present.h:33-72`、`scarlett_present_impl.cpp:1637-1638`）；工具测试仍断言回退值 200 且函数已非编译期表达式，无构建条目 | 部分实施误写为完成，须改为回退配置语义并同步修正或移除该测试 |
| API-06 归属与断言 | 第 228 行 | 子场景实际位于 `test.cpp:2651-2701` 并经 `scarlett_debug_layer` 调用链执行，`scarlett_command_objects` 不执行该子场景；断言为 Signal 失败或栅栏未完成二选一 | 代码已实施但文档归属与断言描述错误 |
| Demo Present 对照 | 第 230 行 | 全仓仅该行出现 `descriptor_errors` 与 `uma-tex-tiled`；提交 `a686104` 仅改文档，无日志、哈希、构建参数或运行命令；与本文件结尾未执行新构建的声明并存 | 无法由源码确定，补齐运行证据前不得作既有问题归因结论 |

### 8.2 运行时审计 `D3D12_RUNTIME_REWORK_20261208.md`

该文档未发现“标记已修复而代码无对应实现”类情形；主要问题为第 61-111 行早期台账未随后续修复更新，与后文已修复结论并存。

- **内部矛盾（代码支持已修复结论）：** Q7、Occlusion、R3、C04、C06-TexState、C03-PredLatch、L6、P11/P14 共八项，早期行仍以未完成状态描述，后文已记已修复且代码与测试可核。须在早期行标注已被后文取代，不删除历史记录。
- **已修复误写为未完成：** H04a、HWRT Compaction；OBS-BarrierTraceRegistration 的重复注册与 cookie 保存已实施，设备销毁显式注销子项无法由源码确认。
- **范围不清：** PROBE-Small 后文已接入结论与早期行并存，但同一文件 Gbuffer 路径仍拒绝小尺寸子路径，未区分子路径。
- **测试登记存疑：** P11/P14 的 CPU 对照工具测试仍断言回退值 200、无构建登记，与 NEW-8 项同一测试，是否实际通过无法由源码确定。
- **行号过期：** 第 107-109 行引用位置大面积失效，前提已被所有者计数门槛与双包装器测试取代，仅 `d3d12_xs_device.cpp:379` 一处未过期。
- **P09 行（第 198 行）：** 仍称每次合成两次创建 SRV，所列行号失效；单平面第二槽复制已实现，须更新为当前条件，独立 Present oracle 仍为验收条件。
- **0x258 返回码：** 第 240 行将派生 PSO 的 `DXGI_ERROR_UNSUPPORTED` 同句用于偏移 `0x258`；该入口（`cmdlist_graphics_state.cpp:395-409`）对 0/1 直接返回、对大于 1 记录参数错误，返回码仅适用派生 PSO。
- **P04-WideDispatch：** 第 239 行称超限派发分段后重置组索引，本树实际为载荷钳制至 `1048576` 且普通派发无分段代码；若指独立工作树实验，正文未注明边界，判定为无法由源码确定。
- **第 3 节契约过期：** 资源访问摘要与 Packet 持有 lease 的表述仍为待接入语气，现行图形摘要消费与 Packet 不持有第二份引用的契约已形成；P02 其余残余仍未完成，仅该节表述过期。
- **第 5 节验收标准与第 6.3 节矛盾：** 未同步冻结 main 基线与仅含补丁候选、旧 Strict 时效失效及 Present oracle 例外；第 4 节旧回执不得直接作现行验收依据。
- **第 6 节参考导航：** 清单未包含正文引用的多个参考文件，相对链接在当前工作树布局下解析至不存在目录，实际文件位于项目容器参考目录。

### 8.3 历史审计 `REDUNDANCY_AUDIT_20261208.md`

- **T03 全局零残留不成立：** 第 5 行与第 232 行称 `IsTestProcess` 全局零残留，五文件子集检索为零成立，但 `menu_pso_prewarm.cpp:52` 仍有调用，全局表述须限定子集范围。
- **T03 机制已被取代：** 第 232 行所记 RAII 机制已由后续提交删除，现为启动静态值与子进程真实环境（`fd1c02e`；`translated_runtime_helpers.h:30-40`、`environment_process_fixture.h:14`）。
- **重复统计：** `ComputeDefaultKeptCapBytes` 删除在 N09 与 N12 各计一次；同一环境配置工作同记 T03 与 R31；R34 快照数字在历史审计与清理计划间不一致且无快照时点，违反本文件第 9 行同一工作只统计一次的原则。
- **行号与命名失效：** 第 6、7 节所引两个 Oracle 函数名已不存在，相关文件已拆分至 `tests/`（`test_binding_uma_coherency.cpp` 现 73 行），新旧位置在同一文档并存。
- **测试规格计数过期：** N03 所称 14 个规格已过期，现为 15 个（新增 `present_hdr_overlay`）；结构化套件 12 个计数仍成立。
- **R67 同一性失效：** 第 161、169 行 blob 同一性陈述已被后续提交改动推翻，参数清理本身仍在。
- **状态表未对齐：** R01 在第 0 节记为关闭，在第 2 节与第 10 节仍为待验收状态，汇总时可能重复计入。
- **证据缺失：** 一处“仍留在工作区”状态句已被代码完成；多份门禁日志与回执 JSON 路径已不存在，代码结论未被推翻但不可复核，证据文件清理须在引用处标注。

### 8.4 LARP 资源审计 `D3D12_RESOURCE_LARP_AUDIT_20261209.md`

该文档第 12 行声明保留缺陷发生时证据，故本节仅判定仍以现行缺陷或未来顺序表述、与现行代码状态冲突的部分，修正方式为增补现行状态标注而非删除历史证据。

- **正文缺陷描述过期：** D3D-01 至 D3D-07、RES-01 至 RES-05 及第 5 节 HWRT 压实共 13 项，代码均已有对应处理或现行路径，D3D-08 与现行代码一致。无法由源码确定两项：D3D-05 索引越界残余的桌面运行时契约、D3D-06 异步路径真实 Shader Pack 复验。
- **第 6 节修复顺序未更新：** 第 1、2 项所列工作已由运行时审计记为完成且不在清理文档开放表；第 3 项混合已完成部分与仍开放的提交顺序部分；第 4 项仅 D3D-08 仍待桌面实现，与原文并列不一致。
- **附录 D24S8：** 第 255 行仍称保持开放，与第 295 行已验证通过并存；代码与测试支持后文。
- **PSO 正文与附录矛盾：** 第 194 行称未发现新问题，未注明已被附录 PSO-01 取代；附录将 PSO-01 列入修复组与清理文档 NEW-3 部分完成（软件与远程适配器排除）范围定义不一致，集成文档 verified 表述亦与保留决定不完全一致。
- **测试断言不存在：** 异步 Bundle 拒绝在仓库测试中无启用异步提交的执行覆盖（异步默认关闭且测试强制设为 0），同步路径有覆盖；WAIT-01 无效等待形式在仓库测试中无断言，测试仍仅使用有效对齐地址与相等比较。两项已有实现路径与外部引用，仓库内验收未闭环。

### 8.5 提交记录与台账同步（`806df81..a686104` 区间）

- 提交 `640d519` 标题宣称记录 Demo 验证结果，实际仅改本文件且无该内容；Demo 对照实际记于 `a686104` 第 230 行。
- 提交 `927dcf1` 的 NEW-1 实际对全部多采样资源免建阴影且无文档定义，判定无法确认；NEW-4 两项改动未在本文件同步记录。
- 提交 `efc59c5` 仅为 `UnregisterHeap` 增加测试专用注释，接口与调用方未变更，本文件未同步记录该澄清（第 217 行仍为条件式待办）。
- 提交 `e1243bc` 实际包含 R136 的缓存清理声明与调用但标题未宣称，且该提交树中仅有声明与调用、定义在后续提交补齐。
- 提交 `d636260` 实际包含 R134 图形侧三处回滚迁移但标题未宣称。
- 提交 `a62ddc0` 的提交前缀哈希去重同一改动同时记入 R133 与 R134 实施状态，构成重复宣称，验收时只计一次。

### 8.6 跨分支与跨文档冲突

- **主工作树未提交文档（基线 `81c73ba`）：** 新增 R115–R122 与清理分支 R116 续、R134、R135、R137 等同一工作重复登记，原样合入将重复实施与统计；C04 稀疏等待、H04a、P08、C06 与 C04-DescriptorNeutralInit 开放结论与清理分支已修复状态冲突，且主侧同文件保留已修复记录自相矛盾。主侧判断基于旧快照，不得作现行结论。
- **同一补丁重复：** 主侧未提交的纹理复查与裁剪内容键代码与清理分支已提交代码为同一补丁索引；文档文字不冲突，但代码合入将重复，且清理侧集成文档未记录已实施路径。
- **NEW-5 集成文档残留：** `docs/D3D12_INTEGRATION.md:315` 仍称帧与时间门槛须全部满足，与本文件删除结论及代码四项在途条件冲突。
- **P09 状态分歧：** 运行时审计仍为未实施描述，本文件记已实施但独立 Present oracle 未闭环，详见 8.1 与 8.2。
- **C04 前缀多义：** C04 在四份文档中指代稀疏栅栏、描述符中性初始化、上传退休等待与验证集合等不同对象，运行时审计权威修复节未点名全部子项，须以完整子项名引用。
- **间接派发上限：** 集成文档将钳制上限描述为保守主机限制，运行时审计仍将超 65535 单轴列为合同缺口；钳制实现属实，是否构成合法单条宿主派发未证明，与 P04-WideDispatch 项同属合同未决。
- **已核查无矛盾范围：** `docs/ARCHITECTURE.md` 抽查的模块文件、放置策略与标题钩子 ABI 描述未发现与代码矛盾；R136、R138 总表与详细证据段状态不一致已分别记入 8.1，不在重复统计范围中另计。

本节为只读源码与文档审计记录，基线为 HEAD `62693f7`，未执行新构建、真实 GPU 测试或性能 A/B；涉及运行结论的条目均已标注须运行验证。行号以符号为准，后续实施以实施时工作树复核结果为准。
