# D3D12 运行时问题与正确性审计

> 基线：`main@3ef96f8`（2026-12-10）。仅保留仍存在的故障、合同缺口、源码证据及验收条件；本轮为文档合并，没有重新执行测试。性能设计与条件性冗余见[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)，宽派发的跨仓 ABI 见[专项设计](WIDE_DISPATCH_PLAN_20261209.md)。LArp 对照仅采用行为契约和独立测试，参考代码为 GPLv3；原对照基线 BoxPCXS `81c73ba`、LArp `9b3d8db`，旧版对照与验收历史可由 Git 查询，不再维护独立索引。

## 1. 实机渲染故障

- **室内明暗（P0，C05-Indoor）：** 固定镜头下 Off 输入在 Off 缩放前已形成两种亮度相位，曝光写入晚于同帧 Off 且在两个 RTV 间交替。逐真实 Present 对齐资源、HDR producer、Copy 与栅栏，定位第一个错误阶段后修复。
- **角色脸颈材质（P0）：** 窗口合成前 P0 已出现规则图块，跨镜头持续，轮次间图样变化。按脸部 Draw、动态纹理索引、原生 SRV 与上传代次对齐，识别错误生产者或绑定，逐像素及 GPU 数据验证。
- **囚服网格拉伸（P0）：** G-buffer 已有大三角异常，前序存在角色蒙皮写入。按 native identity、GPU VA、范围重叠、顶点输入字节及提交顺序定位异常 Draw。
- **深度细线（P0）：** Direct 批次读回已有持续细线，后续帧模板变化。取得能指认首次错误深度/模板写入的逐操作数据。
- **餐厅细节晚出现（P1）：** 同 DLL 同镜头两轮的出现时机不同，几何预算计数增长。以真实 native buffer、VA/PFN、Copy 完成、模型请求和首个 Mesh 绑定时间区分上传、资源请求与 LOD 切换。
- **曝光与输出验证：** R32_FLOAT 已捕获样本来自 HiZ，仍需取得曝光生产者证据；P13 编码域预乘 alpha 的标题 plane 格式与约定待核，部分输入公式不保持白值，须作两组对照。P11 物理 HDR 跨屏需在实际能力切换时验证输出能力和白电平。Gbuffer PROBE 子路径对小于 `320x180` 或非单层目标的限制须核对诊断合同，不改变真实渲染行为。

## 2. 描述符、纹理与物理资源

### 描述符与绑定证明

- **R137（P0 覆盖缺口）：** 真实 GPU 图形根索引动态索引路径仍缺用例，测试装置不能合成所需 `rootIndexedViews` 元数据。补真实图形动态索引，核对 GPU 数据、动态 SRV/UAV 及绑定行为。
- **R142、NEW-DESC-1：** A01 的发布租约视图等价性与纹理实时来源是两类不同合同。合同 B 捕获条件和实时来源须定向复验；LazyUav 投影失败、LazySrv 投影准备失败及延迟纹理直接返回三类回退须用投影型缓冲写地址解析、同 VA 重绑定、异值读回证明等价。保持失败回退，不将静态风险描述成已复现实机故障。
- **R4：** 显式跨家族 cast 列表未保留供视图解析，待标题实际非空列表出现时以合法格式组合验证。
- **DESC-03：** 着色器可见采样器堆固定 2048 槽；若设备报告更高上限且标题绑定高位槽，创建成功后仍可能无法绑定。仅在实际需求成立时统一 Shader ABI、混合 heap 策略和高位槽验证。

### 纹理共享、写入通知与布局

- **完整纹理跨 VA 共享写入：** `RefreshCachedCoherency` 的共享资源分支未对全部绑定 VA 查询 dirty epoch：`allocatedBaseMip > 0` 仅查询 `cohEntry.titleAddr`，等于 0 时共享分支记录检查帧即返回；`NotifyUmaTextureCpuWrite` 从写入起点 `lower_bound` 收集绑定，可能遗漏基址更早但范围相交的纹理；额外 XCRDAPI 监听仅记录缓冲 dirty 页。以两份内容相同的完整 BC 纹理起步，正式发布其中一份内部范围的 XCRDAPI 写入事件，分别读回修改后的内容与原内容，覆盖前置基址相交、写时分离和共享解除。
- **打包尾逐 mip 判零（A04 / P2-Proof-B）：** `srv_backing_xcrdapi_notify.h::ScanPackedTailMipHasNonZeroBytesSeh` 和 `srv_backing_uma_texture_pools.cpp` 的上传路径按 mip 自身有效字节判零。共享 64 KiB 尾块的哈希/整块非零不得替代逐 mip 语义。补 mip 8 非零但 mip 4 全零、partial mip、非零 volume Z、坏读保护和中性灰保留 oracle；含零 mip 的资源不得误按完整无零内容进入 `TextureContentStore`。
- **GPU 布局与混合所有权回归（C04/C06、R34/R64/R66/R67）：** 补 VirtualQuery 失败注入接缝、`ResolveContiguousCpuRange` 失败转 `QueryUmaRange` 的真实 GPU 混合所有权对照，3D fixture 逐非零 Z slice 独立标记并核对 footprint、array+shrink 及源目标恒等组合。保留独立 GPU byte oracle；实际分类复用还须覆盖 Draw/Indirect 与 Demo（R37）。

### VA 复用和生命周期

- **Page Directory / R38：** 生产原生堆关闭前同址复用的注销与完整性、placed/alias 重建及对应 ABA 边界需专项运行证明；普通预留整段释放、同 VA 换 PFN 和旧录制引用提交的 C02 用例已覆盖该特定组合，不重复测试。XMem 精确地址占位符重分配返回地址无效是独立剩余路径，核定契约后补专项用例。超过 16 槽的快速缓存工作集量测见架构报告。
- **C10-DeferredRegistry：** 当前权威桶允许超过 1024 上限，登记失败回退立即同步，最终释放清理 `ForgetUmaListRefs`。专项矩阵仍须覆盖超过 1024 个活跃列表的首提与重放、双队列并发、逐项 GPU 数据和所有权读回（`uma_buffer_refresh_state.cpp`）。
- **R138 / NEW-RES-3：** 统一保活路径需隔离顺序敏感记录，保证失败转交不丢失已录制资源及租赁，重复租赁仍登记本次 GPU 写；回归覆盖分配失败、重放和在途 fence。R136 图形 Root VA 空闲线程强引用与预算验证见架构报告。
- **M06：** 去除按消费者执行的被动检查前，逐资源证明写入事件覆盖完整；未知访问范围保持保守处理。

## 3. 命令录制、提交与查询

### 顺序及队列契约

- **C03-CopyMemoryOrder：** `0x1F0` 在录制期 CPU 复制，队列尾写在 GPU 完成后发布；单侧 backing 与 CPU/GPU 混合范围存在旧值风险。按实际 backing 使用有序 GPU Copy 或分段提交延期，保留映射 lease 和原命令位置顺序；同范围录制先后及跨 CPU/GPU 生产者对照。
- **C03-PipelineStatistics（功能合同残余）：** 主线已存在 D24S8 内部 seed/回写与打开的 Pipeline Statistics 查询冲突时的 fail-closed 守卫（`fcc3dc5`，`cmdlist_core_internal.h::DepthTwinPipelineStatisticsConflict`；`622f8e1` 调整测试注册顺序，`depth-twin-pipeline-statistics-guard` 在 `c93eb31` 同批 Strict 门禁通过）。当前残余是合法标题统计区间与必要内部 blit 同时出现时，尚无透明、精确的统计隔离实现；守卫拒绝保护数据，不能替代标题统计功能。若标题实际触发，按原命令顺序分段汇总真实统计，排除内部 pass 且保留遮挡计数、谓词、Begin/End/Resolve、Reset、Bundle 及失败语义。以含 seed、两类回写的 GPU 统计值对照和完整套件（包含设备创建/销毁）验收，避免重新引入历史设备创建干扰。
- **C06、Q3/Q4、R129、C04/C06 消费者等待：** 补外部不透明命令与 split 时点全链路，以及 Direct 等待 Copy 孤立值、跨队列相交/不相交资源、真实消费者 GPU 数据顺序。保留当前完整依赖证明门和保守队列尾回退，不扩大已无可观测热点的等待优化。
- **R02 / R151 消费者退休证明（P0，失败边界）：** `c93eb31` 已覆盖 `SparseCopyQueue` 普通提升和 Shutdown 的事务式快照更新及旧 fence 水位保留；剩余跨模块证明独立核查。`srv_backing/srv_backing_decode.cpp::SnapshotActiveConsumerFences` 在 Failed/共享快照分配失败时返回无 fence 数据，`DrainMaturedRestingPiecesLocked` 以新快照替换原未完整证明的快照；上游 `scarlett_command_submission.cpp::TrySnapshotActiveQueueFences` 采样 `lastSignaledValueAtomic_`（1527），`scarlett_command_submission.h::TryCollectActiveTitleQueueFencePoints` 忽略零水位/已完成水位。须核实 Execute 已发出而 Signal 未成功、provider/collector 部分收集、旧队列注销与较晚空快照时的原始依赖覆盖。不能仅用新空快照推定旧消费者已完成；完整性不足时保留已知水位及原资源，等待原提交代次的可靠覆盖 marker 或保守隔离。补真实 Direct/Compute gated read、收集/分配失败、失败 Signal 与恢复 marker、队列销毁及旧部分集合保留的 GPU 字节和回收时机断言；保持 copy/purge/upload-use 四项退休合同，不恢复时间宽限。此项为源码证明缺口，非已复现实机故障；不重复登记已通过的 SparseCopyQueue 事务发布修复。Detile 共用的性能条件见架构报告。
- **API-06：** 异步提交启用时直接提交 Bundle 的拒绝仍缺断言，须验证错误结果与栅栏不完成。
- **WAIT-01：** 无效等待形式的录制与执行可见结果须先核定合同，再统一记录失败、视为满足或队列失败的处理；补未知比较码、零地址、不可读地址和高位标志。
- **P05：** 验证内部 pass、Bundle 与 Reset 交错后固定功能状态恢复及重播，并量化原生调用与 CPU 时间。

### API 与查询边界

- **D3D-05 / NEW-MINE2-3：** 查询起始索引不小于记录的 heap 计数时直接返回，查询堆类型组合也存在独立未校验缺口。核定桌面越界与类型组合合同，选择可见失败或保留忽略并补断言；标题投影越界但仍在原生区间内的既有忽略预期须保留。
- **D3D-08：** 高精度 guardband 标志值 8 通过已知掩码却未设置原生状态，`SetGraphicsState258X` 的 0/1 分支无录制动作却成功。核定标题语义、桌面等价能力，补原生状态或可见失败与实际录制/像素断言。
- **D3D-06：** 用真实 Shader Pack 复验异步 Compute PSO 的包装对象本地私有数据与设备查询语义。
- **OBS：** 设备销毁时回调显式注销需核查，补同设备两次创建且每事件单次采样的验证。
- **PSO 磁盘作用域：** 硬件身份完整性门已实施；软件、远程适配器排除策略需核定，同时保留软件测试夹具/开发环境的正式磁盘库路径。
- **P04-WideDispatch：** 偏移根字 ABI、直接 X 轴分段及受限间接展开属于现行实现，生产包尚未切换。旧包/不支持签名安全处理、Native Compute 单轴上限、端到端全局索引与末组、实际宽网格触发边界详见[专项设计](WIDE_DISPATCH_PLAN_20261209.md)，由该文档统一维护验证范围。

## 4. 验收约束

真实 DXGI 压力、BAR、跨 owner、物理分配归属及内存回收（H04/P08/H04b）在架构报告 A06 维护，必须按真实硬件回执验证，不以合成用例替代。渲染、资源身份和提交语义改动均保留真实 GPU readback、像素、fence 及错误路径 oracle；相同源码/DLL/Shader Pack 条件下运行适用的 CPU、GPU、XMem 和 SDK Strict 门禁。历史回执仅作定位依据，缺失的日志须重新取得。未触发条件不算实际故障，不把静态推断当作运行时归因。
