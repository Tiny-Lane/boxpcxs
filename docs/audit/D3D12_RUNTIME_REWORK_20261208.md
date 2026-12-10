# D3D12 运行时与资源管理问题修复（含 LArp 对照）

> **基线：** 清理分支 `audit-fix3/arch-cleanup`，本次审计的源码快照 `ea9b082`；LArp 对照原始基线为 BoxPCXS `81c73ba`、LArp `9b3d8db`。行号以符号为准。
>
> **范围：** 本文件只保留尚未完成的运行时已知问题与合同缺口。已修复条目、历史基线数据及验收矩阵可在 Git 历史 `0224de2` 及更早提交中查阅；不计入活跃问题。LArp 对照使用行为契约与独立实现要求，不复制 GPLv3 参考源码。确定冗余见[清理计划](REDUNDANCY_CLEANUP_PLAN_20261209.md)，对照原文及修复前后证据位置见[历史索引](D3D12_RESOURCE_LARP_AUDIT_20261209.md)。

## 1. 已知运行问题

| 编号 | 优先级 | 问题与现行边界 | 待完成工作 |
| --- | --- | --- | --- |
| C01 Device Hung | P0 | 多轮实机在不同版本上复现，DRED 无 page-fault VA，下一未完成位置指向 `ExecuteIndirect` 附近间接参数；故障派发三个 DWORD 与参数原值、前序写入未作因果匹配。单轮无挂起不关闭本项 | 以具体生产者与消费者证据定位，修复后在同一路线覆盖已记录故障时刻并完成规定时限验收，零挂起、零移除与零强制超时异常 |
| C05-Indoor 室内明暗 | P0 | 固定镜头下 Off 输入在 Off 缩放前已形成两种亮度相位，曝光写入晚于同帧 Off 且在两个 RTV 间交替；第一个错误 HDR 生产者未定位 | 逐真实 Present 对齐资源、producer、Copy 与栅栏，先确定首个错误阶段再选修复 |
| 角色脸颈材质 | P0 | 新版在窗口合成前的 P0 已见规则图块，跨镜头持续且轮次图样不同；出错脸部 Draw、动态纹理索引、原生 SRV 与上传代次未对齐 | 按实际脸部 Draw 与动态索引、原生 SRV、上传代次对齐定位 |
| 餐厅细节晚出现 | P1 | 同一 DLL 两轮同镜头细节出现时机不同，几何预算计数增长但无具体模型请求、上传与首绘制时间标识 | 以原生缓冲、VA/PFN、Copy 完成与真实 Mesh 绑定区分请求时机、上传与 LOD 切换 |
| 囚服网格拉伸 | P0 | 大三角异常已出现在 G-buffer，前序有角色蒙皮写入；异常 Draw 与实际顶点输入资源、字节区间未匹配 | 按真实 native identity、GPU VA、范围重叠与提交顺序匹配异常 Draw |
| 深度细线 | P0 | 细线深度在 Direct 批次回读中已存在并持续，模板在后续帧变化；首次写入深度与模板的 Draw 未指认 | 取得能指认首次写入的逐操作数据后定位生产者 |

注：本表不引用已失效的外部相对链接，后续复验以新取得的运行证据为准。

## 2. 合同与覆盖缺口

| 编号 | 问题 | 待完成工作 |
| --- | --- | --- |
| C02 残余 | 真实同 VA reservation 销毁与重分配、旧 recording lease 的 GPU 对照未完成 | 真实 GPU 对照通过后关闭，保留在途保活与 PFN 失效 |
| 完整纹理共享写入 | 完整纹理跨 VA 内容复用与 XCRDAPI dirty 驱动的写时分离尚无独立读回验收；`RefreshCachedCoherency` 的共享资源分支未对全部绑定 VA 查询 dirty epoch（`allocatedBaseMip > 0` 时仅查询单个 `cohEntry.titleAddr`，等于 0 时在共享分支仅记录检查帧后返回），`NotifyUmaTextureCpuWrite` 以写入起点用 `lower_bound` 收集绑定，基址早于写入起点但字节区间与写入范围相交的纹理不在收集范围内；已注册的额外 XCRDAPI 监听仅记录缓冲区的 dirty 页范围，不通知纹理解析器 | 以两份内容相同的完整 BC 纹理为起点，仅修改其中一份的内部字节范围并发布正式 XCRDAPI 写入事件，从两个标题绑定分别读回修改后的内容与原内容，并覆盖基址早于写入起点的相交情形 |
| C03-CopyMemoryOrder | LArp 对照 D3D-03 的 64 MiB 上限问题已处理；`0x1F0` 仍在录制期执行 CPU 复制，队列尾写在 GPU 完成后发布，单侧 backing 与 CPU/GPU 混合范围存在旧值风险 | 按实际 backing 使用有序 GPU Copy 或可分段提交延期，并保留映射 lease 与原位置顺序；用同一范围上的录制先后顺序及跨 CPU/GPU 生产者对照验收 |
| C03-PipelineStatistics | D24S8 内部 seed 与回写可进入 Stats 区间；隔离实验保留在 `audit-fix/pipeline-stats` 分支 | 分段汇总真实统计，同时保留遮挡计数与标题锁存谓词 |
| P04-WideDispatch | 间接着色器接受 X 轴组数至 `1048576` 的载荷钳制，普通宿主 Dispatch 每轴上限 `65535`，单条合法宿主派发与组索引方案未定义；本树无分段实现 | 定义宿主拆分及组索引方案，并以宽轴用例核对两个上限；方案见 [宽派发实施方案](WIDE_DISPATCH_PLAN_20261209.md)：转码器 ABI 已合入主干，宿主直接与间接分段已接线，候选包已以现行参数再生并完成预热验证（现行生产包未替换），待宽轴端到端验证；网格分段按方案第 5 节条件触发 |
| D3D-08（P2） | 高精度 guardband 标志（值 `8`）列入已知掩码并通过校验，但未向原生列表设置状态；`SetGraphicsState258X` 的 `0`/`1` 分支不录制动作却返回成功 | 先核定标题语义与桌面是否有等价状态；有等价行为时补写原生状态，否则显式记录失败。以录制状态或错误结果断言，涉及渲染结果时再做原生像素对照 |
| C06 残余 | 外部不透明命令与 split 时点全链路覆盖未完成 | 补齐对应 GPU 用例后关闭 |
| H04b 残余 | BAR 路线、legacy 弱预算跨预算拆解的外部持有、真实高压与竞争范围未量化 | 真实硬件回执齐备后关闭，合成用例不替代 |
| Q3 | 生产者发布点将整批提交值系于同一完成点，未按已知等待目标分段发布 | 仅在证明目标被等待后以轻量标记加普通后缀核对，不全量拆批 |
| Q4 | 跨队列换队时保守等待上一队末尾，未按完整证明的范围互斥缩小 | 仅对完整证明互不相交的请求去掉等待 |
| R4（待证） | 显式跨家族 cast 列表未保留供视图解析；无当前标题实际非空列表证据 | 标题实际使用非空列表时以合法格式组合验证 |
| P13（待证） | 编码域预乘 alpha 契约未明确，当前公式在部分输入下不保持白值 | 先核标题 plane 格式与 alpha 约定，再作两组对照 |
| PROBE Gbuffer 子路径 | Pass 路径已接入小尺寸与多格式验证；Gbuffer 路径的描述仍拒绝小于 `320x180` 且深度不等于 1 的目标，范围待确认 | 确认该子路径拒绝是否为诊断需求并记录结论 |
| R32_FLOAT 曝光样本 | 当前确认样本来自 HiZ，曝光生产者仍待捕获 | 取得生产者证据后定性 |
| OBS 注销子项 | 回调重复注册与 cookie 保存已实施；设备销毁时显式注销路径未见 | 确认注销路径并补同设备两次创建的单次采样验证 |
| P11 物理 HDR 跨屏 | 输出能力与白电平实现存在，物理 HDR 跨屏未验收 | 以有能力测试机作同尺寸显示器能力切换验证 |
| GPU oracle 残余 | VirtualQuery 失败无注入接缝；`ResolveContiguousCpuRange` 失败转入 `QueryUmaRange` 的分支未覆盖；3D fixture 未比较 footprint 非零 Z，array+shrink 与恒等组合未覆盖 | 补注入接缝、该分支对照与逐 Z slice 断言 |
| P05 残余验证 | 固定功能状态在内部 pass、bundle 与 reset 交错后的恢复、重播未完成验证 | 补齐对应回归并量化原生调用与 CPU 时间 |

## 3. LArp 对照遗留与复验

C03-CopyMemoryOrder 和 D3D-08 已分别并入上表同名条目；下表仅列其余六项。行为差异、未验收分支和已复现故障不能混算。

| 编号 | 优先级 | 问题与现行边界 | 待完成工作 |
| --- | --- | --- | --- |
| D3D-05 残余 | P1 | 查询堆无效、类型不匹配、未对齐、原生溢出与暂存失败的列明路径已记录失败；起始索引不小于已记录查询堆计数的越界情形直接返回，桌面运行时对越界索引的契约无法仅由本仓库源码确定 | 核对桌面运行时契约后决定记录失败或保持忽略，并补对应断言；标题投影越界但仍在原生区间内的既有忽略预期保留 |
| D3D-06 复验 | P2 | 三类包装对象的本地私有数据与描述符堆设备查询主体已实施；异步 Compute PSO 的真实 Shader Pack 路径仍待专项复验，运行完成状态无法由源码确定 | 以真实 Shader Pack 路径复验并记录结果 |
| DESC-03 | P3，条件触发 | 着色器可见采样器堆固定 2048 个可见槽位；设备报告更大上限且标题绑定靠后槽位时创建成功但绑定必然失败，支持高位槽需同时改 Shader ABI 与混合 heap 策略 | 决定是否支持高位槽，并同步 ABI 与堆策略；无标题实际使用证据时保持条件登记 |
| API-06 覆盖 | P2 | Bundle 经队列直接提交的拒绝已实施，仓库测试覆盖同步路径；异步提交默认关闭且测试强制设为 0，异步启用分支无仓库内断言 | 在仓库测试中启用异步提交并断言拒绝结果与栅栏不完成 |
| WAIT-01 | P2 | 无效等待形式的代码处理存在，仓库测试仍仅使用有效对齐地址与相等比较；录制层与执行层对无效等待的可见结果须先核定契约（记录失败、视为满足或队列失败三选一）再统一两层 | 核定契约后统一实现，并补未知比较码、零地址、不可读与高位标志的验收断言 |
| PSO 磁盘作用域差异 | P2 | 硬件身份完整性门槛已实施；软件与远程适配器排除未实施；缓存目录已由调用方提供。存在测试夹具与开发环境使用软件适配器且磁盘库为正式路径的保留理由，关闭标准须统一 | 确定以硬件身份完整还是含软件与远程排除为关闭标准，并同步各文档表述 |

## 4. 六路复核新增问题与回执

| 编号 | 当前证据 | 修复与验收边界 |
| --- | --- | --- |
| R116（P0，静态可达，未实测） | `descriptor_tables.cpp:3286` 纯 TokenCmp 分支跳过调用方预扫前的 `initialMutStamp` 比对；`:3375–3385` 重新取的是预扫后的 stamp，`:3465–3469` 只复验这个新值。一次写入如果在两次取样之间发生、之后稳定，旧 lease 可能按新 stamp 被信任。fresh materialize `:5051–5059` 复验原始值，不能代替这条路径。 | 原始预扫起点一直带到最后复验；不匹配后以新的覆盖证据完整重扫或拒绝复用，不能只重取 stamp。用已有 live lease、精确同步点变更、pending RAW、backing 重映射、同 VA 双 canary 与异步 GPU 读回分别覆盖。 |
| C10-DeferredRegistry（P0，静态可达，未实测） | `uma_buffer_refresh_state.cpp:145–169,444,497–527,554–599` 满 1024 时无条件淘汰最旧 64；权威 refs/gpuWrites 只受 registry 强 bucket 持有，TLS/list 是 weak，`uma_buffer_refresh.cpp:4951–4969` 提交 miss 直接略过，可能丢刷新或所有权信息。另有 `lastTouchSeq` 非原子，collect 以 bucket 共享锁写、registry eviction 以另一把锁读。 | 权威非空且可重放 bucket 随 recording/list 生命周期保活，容量治理仅清无主或证明无效项；将 touch 改为同同步域或原子。验超过 1024 个仍活跃列表的首提和重放、两队列并发，逐项核对读回与 ownership。 |
| C11-QueryKeepAlive（P1，静态可达，未注入） | `cmdlist_barriers_queries.cpp:1676–1691` 的 `RetainQueryHeapDedup` 吞保活容器分配失败或 side 缺失，四处调用都在录下原生 query 后才登记。真实提交和空录制判断消费清单（`cmdlist_core.cpp:403–409`、`queue_exec_present.cpp:2555`）。不作为 C01 归因。 | 先完成保活登记或返回可见失败，再录原生 query；注入登记失败并覆盖 Begin/End/Resolve、释放标题引用与完成栅栏。保留正常去重和选择性资源跟踪。 |
| Voxel Present（P1，已归因并修复） | 同为 Release/XSS/FSR Off、60 帧/60 Present 的 `uma-tex-tiled -Present` 两份观测：`20261210-013220-413` DLL `bcd43d60…`、XMem `082f3aac…`、源码身份未知；`20261210-013234-322` DLL `7b668c4c…`、XMem `806c48f4…`、dirty `c2d3bb9`。PC exit 0、Xbox 冷热均 exit 1、descriptor_errors 236、Xbox 帧哈希 `f298f63b3891eb6c`，与 PC 样本差 147091/518400。后续模式矩阵确认缺陷与 Present 标志无关：`uma-tex-tiled` 无 Present 同样失败，`uma-tiled -Present` 通过。根因为非 UMA 的 UPLOAD 缓冲区常量缓冲区令牌（gpuVa/alignedSize 有效、titleAddr/titleSize 为零）在绑定计划键计算时被提前跳过，未进入 cbvSlotMask；计划重放复制捕获时的空槽位后又未按掩码补写该槽位，GPU 读到空常量缓冲区（首帧因捕获路径直接物化而通过，第 1 帧起常量缓冲区标签贡献为零）。 | 已在 `descriptor_tables.cpp` 修复：原生令牌与直接令牌走同一掩码/槽位键处理（标题后备条件同时要求 titleAddr 与 titleSize 非零），且计划重放补丁循环按 gpuVa/alignedSize 补写直接描述符。验收：`uma-tex-tiled -Present`、`uma-tex-tiled`、`uma-tiled -Present`、`uma-tiled` 四组合均 exit 0，帧哈希 `4b24bb11530c879e` 与既有基线一致；快速门禁 15 套件 322 用例全部通过。原始回执仍在项目下 `xbox-voxel-demo-runner/results/20261210-013220-413/report.json`、`xbox-voxel-demo-runner/results/20261210-013234-322/report.json`。 |
| R117-DebugCreate（P1，已归因并修复） | 最小复现客户例二分结论：`uma-table-cache-ro-subset-avx2` 的第一部分（CPU 哈希）、第二部分（12_0 设备创建销毁、Bridge 镜像、SimpleTableCache）与第三部分布防本身均不触发；触发点为第三部分 `ExecuteSubmissionUmaPlan` 经 `SyncBufferRangeNow` 暂存后，进程全局 PendingUmaBufferUploadHub 与 TLS 暂存环持有该测试裸设备的引用，且测试路径从未调用 `ForgetUmaBufferPrologueDevice`（生产 ScarlettDevice 拆解时调用），其后启用调试层的硬件创建返回 `0x887A0007`。已排除 VEH 处理器（失败窗口内未被调用）、保护页布防/扩大解除、blit 传递缓存与模块卸载。 | 已修复：`DirectQueueFixture` 与 `MirroredHeapFixture` 析构、`DebugGpuContext` 析构及 `RunUmaTableCacheRoSubsetAndAvx2` 结束前补调用 `ForgetUmaBufferPrologueDevice(device)`。验收：三元组（前置 + 守卫 + 哨兵）中调试层硬件创建恢复 `0x00000000`，完整套件 111 项通过。后续新增裸设备序言用例必须遵循同一清理模式。 |

## 5. 性能残余索引

以下条目的现行冗余与残余实现见清理计划，不在本文件重复展开：P01 Descriptor Binding Plan 残余、P02 UMA 增量摘要残余、P03 Submission 与退休、P06 Copy 与辅助队列重叠、P09-PresentSRV 的 HDR overlay 残余。性能结论须以同工作量对照与真实回执为准。按依赖排序的方向和指标见[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)。
