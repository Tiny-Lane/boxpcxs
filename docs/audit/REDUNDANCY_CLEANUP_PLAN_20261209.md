# BoxPCXS 兼容层冗余清理与性能架构收敛计划

> **活跃台账，2026-12-09 23:41 后续审。** 源码基线：现有独立工作树 `.worktrees/arch-cleanup-20261209`，分支 `audit-fix3/arch-cleanup`，HEAD `806df81`；main 为 `c2d3bb9`，检查时分支领先 29 个提交且工作树干净。23:39 已生成 DLL 和多个测试程序，但构建产物不作为本批完整 Strict、GPU 正确性或性能 A/B 回执。行号相对该快照，以符号和实际生产调用链为准。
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
