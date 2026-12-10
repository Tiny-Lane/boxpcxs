# D3D12 运行时问题与正确性审计

> 基线：`main@7c764ba`（2026-12-11，跨仓清理及后续批次复核）。仅保留仍存在的故障、合同缺口、源码证据及验收条件；各批次验证记录见对应提交。性能设计与条件性冗余见[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)，宽派发的跨仓 ABI 见[专项设计](WIDE_DISPATCH_PLAN_20261209.md)，跨仓非 D3D12 边界见[跨仓系统架构](SYSTEM_ARCHITECTURE_AUDIT_20261210.md)。LArp 对照仅采用行为契约和独立测试，参考代码为 GPLv3；原对照基线 BoxPCXS `81c73ba`、LArp `9b3d8db`，旧版对照与验收历史可由 Git 查询，不再维护独立索引。

## 1. 实机渲染故障

- **室内间接光噪点和红绿亮点（P0，待同镜头裁决）：** `verify_after_input_fix/shot3d_0015..0019` 的会见室与宿舍书架镜头有粗颗粒及红绿散点。因存档根目录解析切换导致首次启动菜单偏移了截图编号，`verify_after_input_fix/shot3d_0015` 实际与历史 `budgetdel_002/shot3d_0008`、`indoorprobe_020/shot3d_0011` 为同一会见室窗户/文件柜机位（旧运行该机位直接窗光与间接漫反射平滑、无红点阵列；同文件名 `budgetdel_002/shot3d_0015` 已推进至后续灰衣特写）。比较固定场景构图、曝光过渡阶段和捕获帧序，避免直接按文件编号配对。
  - **可对照观测：** 旧运行的 alias pool 最终布局为 `n=460 ownMB=1474.5 heapMB=505.6`。`a806ddb` 的菜单和实机重试均为 `n=462 ownMB=1473.9 heapMB=522.3`。实机重试 26 个 3D 帧累计 `aliasCopies=237`，`budgetdel_002` 679 帧为 79，`indoorprobe_020` 215 帧为 790。`aliasCopies` 统计缓冲区 UAV 别名拷贝。确认纹理重叠需要具体资源 VA/PFN 和存活区间。
  - **体纹理分配边界：** 用仅修改 `TEXTURE3D` 布局及放置查询的 DLL 做单变量复测。隐式 UAV 体纹理达到 64 KiB 时使用共享 RDNA2 模式规则。已编码 4 KiB 流式内容保留原地址公式，旧归档的精确尺寸校验继续有效。`verify_indoor_volume_20261211_002227_059` 的 Trace 关闭对照保留了 `0.50` 锐化。原 DLL 为 `n=462 heapMB=522.3`，体纹理版为 `n=462 heapMB=534.6`，两边缓冲区别名拷贝都为 0；旧版拓扑未复现。隔离版字幕捕获处于过曝过渡，未取得与原报问题相同的书架帧。
  - **剩余隔离项：** `EmitPostbuildInfos` 的 fence 后发布需按目标 VA 和生产者确认保护页拒绝归属。`hwrt_telemetry copies` 统计加速结构复制，两份旧运行也出现通用保护页丢弃。保留发布顺序和写权限检查。`RECTLIST` 的 1 ULP 共边误判已有独立像素回归，实际宿舍降噪 pass 是否命中该输入仍待采集相应顶点、PSO 和覆盖结果。最终 DLL 在 `sharpness-zero/session/verify_integrated/shot3d_0015.png` 取得近似同机位书架帧，`sharp=0:0.00` 下绿盒下方仍有可见的密集亮点。关闭 RCAS 仍能复现。截图的曝光和字幕时间不同，锐化的放大量需要匹配帧确认。
  - **关闭条件：** 固定存档、同包及相同 FSR 配置下重拍书架镜头。对比亮点和间接光颗粒，检查资源放置、`rec_fail`、`close_fail`、设备移除及退出清理。
- **角色脸颈材质（P0）：** 最新反馈仍串用纹理；此前窗口合成前 P0 已出现规则图块，跨镜头持续，轮次间图样变化。先捕获同一固定镜头正确/错误脸部 Draw 的 PSO/Shader、实际动态索引与 root constant 原始值、title heap/table 基址和精确槽、原始 token、record/lease/发布代次、Native SRV 的 resource identity/format/mip/slice/plane、VA/PFN、共享内容/COW 状态、上传来源与完成 fence，并读回绑定纹理实际 GPU 字节，逐像素关联面部输出。区分 A) 根索引或常量/表映射错位（R137）、B) descriptor 内容/record 误复用或旧 backing（R142）、C) 多 VA 内容共享和写时分离/复查、D) Detile/上传字节错误。现行 `7791f92` 已增加根索引回绕/未对齐/移位越界及缺常量拒绝路径，仍须以真实 shader/host 对照核实合法索引与暂存覆盖；上传代次快速跳过已删除块压缩跨帧分支强制摘要核对（`d15616a`）；同原生资源多标题地址反查上传仍为候选生产者，须以摘要条目地址与实际上传源不一致计数及 GPU 字节裁决后实施按地址解析修复，未取得运行时证据前不扩大改动。 R137 的计算修复须对齐 Victory 实际 32 位移位/加法、取整/对齐及范围语义，不能仅靠拒绝合法索引、将缺失常量默认为零或只观察 CPU 言称正确；先核对真实 shader 算术再改 host。按同内容不同 VA 后仅一侧写入、不同纹理相邻动态槽、重绑定/同址 PFN 换代、旧 lease 在途与新 lease 同时读回构建独立 GPU 反例。保留真实 Draw 和完整材质，关闭条件为固定路线及跨轮次正确纹理身份/字节与脸部像素一致。
- **旧画面问题的回归边界（非当前实机优先故障）：** 囚服网格拉伸、深度细线、餐厅细节延迟本轮反馈未见明显异常，先维持固定镜头/路线回归，不单独投入大范围重构。若再次出现，分别按 G-buffer 首个异常三角及蒙皮顶点写入、深度/模板首次错误生产、几何上传/请求/LOD 与预算时间线追踪；原始分析见 Git 历史。
- **曝光与输出验证：** R32_FLOAT 已捕获样本来自 HiZ；曝光生产者已指认为 Reset/Calculate 两类 1x1 FP32x4 绘制（摘要首 8 字节实测确认），逐帧标量值记录仍受探针场景归属限制，属诊断残余，不影响渲染；P13 编码域预乘 alpha 的标题 plane 格式与约定待核，部分输入公式不保持白值，须作两组对照。P11 物理 HDR 跨屏需在实际能力切换时验证输出能力和白电平。Gbuffer PROBE 子路径对小于 `320x180` 或非单层目标的限制须核对诊断合同，不改变真实渲染行为。

## 2. 描述符、纹理与物理资源

### 描述符与绑定证明

- **R137（P0 覆盖缺口）：** 真实 GPU 图形根索引动态索引路径仍缺用例，测试装置不能合成所需 `rootIndexedViews` 元数据。补真实图形动态索引，核对 GPU 数据、动态 SRV/UAV 及绑定行为。
- **R142、NEW-DESC-1：** A01 的发布租约视图等价性与纹理实时来源是两类不同合同。合同 B 捕获条件和实时来源须定向复验；LazyUav 投影失败、LazySrv 投影准备失败及延迟纹理直接返回三类回退须用投影型缓冲写地址解析、同 VA 重绑定、异值读回证明等价。保持失败回退，不将静态风险描述成已复现实机故障。
- **R4：** 显式跨家族 cast 列表未保留供视图解析，待标题实际非空列表出现时以合法格式组合验证。
- **DESC-03：** 着色器可见采样器堆固定 2048 槽；若设备报告更高上限且标题绑定高位槽，创建成功后仍可能无法绑定。仅在实际需求成立时统一 Shader ABI、混合 heap 策略和高位槽验证。

### 纹理共享、写入通知与布局

- **完整纹理跨 VA 共享写入（残余）：** 通知已按区间重叠汇集，刷新已查询请求 VA 与全部绑定 VA 且共享脏写按单绑定分离；流式复查登记仍按资源单条登记（`srv_backing_uma_texture_pools.cpp` 复查注册表索引键为资源指针），同资源多绑定登记互相覆盖，且缺少“双份相同完整 BC 纹理、仅后者内部范围写入事件、双向 GPU 读回、前置基址相交、仅脏记录无通知、共享解除后再次写入”的验收用例。以该用例裁决复查按绑定登记的必要性。
- **打包尾逐 mip 判零（A04 / P2-Proof-B，残余）：** 单尾 mip 豁免、内容哈希整块门控与解包超限假定非零已收敛为逐 mip/失败关闭；`FindFirstNonZeroCommittedBaseMip` 尾部仍以整区间扫描加回拉首尾 mip 选择基 mip，放置复查与全程刷新区间上传路径须补逐 mip 复核或改选择语义。仍缺异或整块布局下 mip 4 全零/mip 8 非零的 GPU 读回、partial mip 精确标志、坏读处置与非零 volume Z 对照。
- **GPU 布局与混合所有权回归（C04/C06、R34/R64/R66/R67）：** 补 VirtualQuery 失败注入接缝、`ResolveContiguousCpuRange` 失败转 `QueryUmaRange` 的真实 GPU 混合所有权对照，3D fixture 逐非零 Z slice 独立标记并核对 footprint、array+shrink 及源目标恒等组合。保留独立 GPU byte oracle；实际分类复用还须覆盖 Draw/Indirect 与 Demo（R37）。

### VA 复用和生命周期

- **Page Directory / R38：** 生产原生堆关闭前同址复用的注销与完整性、placed/alias 重建及对应 ABA 边界需专项运行证明；普通预留整段释放、同 VA 换 PFN 和旧录制引用提交的 C02 用例已覆盖该特定组合，不重复测试。XMem 外部占位符子范围替换已实施（托管池区仍要求整区相等）。超过 16 槽的快速缓存占用、丢弃与未命中计数已进入 `Stats` 与 slot_memory 遥测，容量/淘汰决策待真实工作集数据。
- **C10-DeferredRegistry（残余）：** 桶内向量分配失败已传播至立即同步/立即标记路径且不写去重条目；专项矩阵仍须覆盖超过 1024 个活跃列表的首提与重放、双队列并发、逐项 GPU 数据和所有权读回（`uma_buffer_refresh_state.cpp`）。
- **R138 / NEW-RES-3：** 统一保活路径需隔离顺序敏感记录，保证失败转交不丢失已录制资源及租赁，重复租赁仍登记本次 GPU 写；回归覆盖分配失败、重放和在途 fence。R136 图形 Root VA 空闲线程强引用与预算验证见架构报告。
- **M06（残余）：** 通知重叠汇集与桶分配失败传播已补齐；GPU 跟踪器对无效/零元素/宽跨度 UAV 仍呈“无记录”而非“未知”，逐资源覆盖完整性标记建立前不得去除按消费者执行的被动检查。

## 3. 命令录制、提交与查询

### 顺序及队列契约

- **C03-CopyMemoryOrder（残余）：** UMA 支撑范围已改为可见失败，纯 CPU 范围保留录制期复制；仍须按实际 backing 实现原命令位置的有序 GPU Copy（保留映射 lease 与原生资源保活），并补同范围录制先后及跨 CPU/GPU 生产者对照后方可放行 UMA 范围。
- **C03-PipelineStatistics（功能合同残余）：** 主线已存在 D24S8 内部 seed/回写与打开的 Pipeline Statistics 查询冲突时的 fail-closed 守卫（`fcc3dc5`，`cmdlist_core_internal.h::DepthTwinPipelineStatisticsConflict`；`622f8e1` 调整测试注册顺序，`depth-twin-pipeline-statistics-guard` 在 `c93eb31` 同批 Strict 门禁通过）。当前残余是合法标题统计区间与必要内部 blit 同时出现时，尚无透明、精确的统计隔离实现；守卫拒绝保护数据，不能替代标题统计功能。若标题实际触发，按原命令顺序分段汇总真实统计，排除内部 pass 且保留遮挡计数、谓词、Begin/End/Resolve、Reset、Bundle 及失败语义。以含 seed、两类回写的 GPU 统计值对照和完整套件（包含设备创建/销毁）验收，避免重新引入历史设备创建干扰。
- **C06、Q3/Q4、R129、C04/C06 消费者等待（残余）：** Detile/Copy 过滤等待已对在途孤儿返回原始 Signal 错误；仍缺外部不透明命令与 split 时点全链路、未过滤等待的孤儿覆盖、跨队列相交/不相交资源与真实消费者 GPU 数据顺序的定向预言机。保留当前完整依赖证明门和保守队列尾回退，本轮实际 Present Held 等待已成为高优先级热点，关键链及可消除开销见架构报告 §3.8.1；仍保留所有真实 producer 与失败保护，不以删除依赖或提前释放资源优化。
- **R02 / R151 消费者退休证明（P0，失败边界）：** `c93eb31` 已覆盖 `SparseCopyQueue` 普通提升和 Shutdown 的事务式快照更新及旧 fence 水位保留；`209b685` 已在 `srv_backing/srv_backing_decode.cpp::DrainMaturedRestingPiecesLocked`（2022–2035）限制仅在 `fresh.state == Complete && fresh.fences != nullptr` 时才替换未决快照（拒绝以空快照覆写未完整证明的旧快照）；已标记水位之后的未标记尾批次已由 `2884e72` 的未标记待决批次原子计数覆盖（上游 `scarlett_command_submission.cpp::TrySnapshotActiveQueueFences` 采样 `lastSignaledValueAtomic_`，行 1531）。当前残余是：1) 旧队列在退休前已注销而其余活跃队列返回**非空**完整 `fresh.fences` 时，新快照仍可能覆盖原未完整快照却未证明已注销旧队列排空；2) provider/collector 部分收集或分配失败、执行后失败 `Signal` 与恢复 marker、`queue_async_sync.cpp` 独占排空守卫同类跳过逻辑（按 C06 残余处理）仍缺端到端证明。完整性不足时必须保留已知水位及原资源，等待原提交代次的可靠覆盖 marker 或保守隔离。补真实 Direct/Compute gated read、收集/分配失败、失败 Signal 与恢复 marker、队列销毁及旧部分集合保留的 GPU 字节和回收时机断言；保持 copy/purge/upload-use 四项退休合同，不恢复时间宽限。此项为源码证明缺口，非已复现实机故障；Detile 共用的性能条件见架构报告。
- **API-06：** 异步提交启用时（`PC_COMPAT_D3D12_ASYNC_SUBMIT=1`）直接提交 Bundle 的拒绝仍缺端到端队列断言，须验证错误结果与栅栏不完成。
- **WAIT-01（残余）：** 录制期比较码/标志/地址校验矩阵已覆盖（`test_queue_sync.cpp:556–596`）；仍缺“待完成生产者存在时 `GpuValueSyncHub::CheckValueWait` 先保持、完成后复查仍不可读则依赖失败”的用例。
- **P05（残余）：** Bundle 已失效化固定功能去重缓存，内部 pass 恢复已补齐模板/混合/深度界限重播，原生调用次数已有精确计数断言；仍缺 CPU 时间量化与 Bundle 交错的端到端像素断言。

### API 与查询边界

- **D3D-06：** 用真实 Shader Pack 复验异步 Compute PSO 的包装对象本地私有数据与设备查询语义。
- **PSO 磁盘作用域：** 硬件身份完整性门已实施；软件、远程适配器排除策略（`DXGI_ADAPTER_FLAG_SOFTWARE` / `DXGI_ADAPTER_FLAG_REMOTE`）需核定，同时保留软件测试夹具/开发环境的正式磁盘库路径。
- **P04-WideDispatch：** 偏移根字 ABI、直接 X 轴分段及受限间接展开属于现行实现，间接签名已调整为 CONSTANT 后接 DISPATCH，Native Compute 已有单轴上限保护，生产包尚未切换。旧包/不支持签名安全处理、单轴超限 GPU 拒绝回归、端到端全局索引与末组、实际宽网格触发边界详见[专项设计](WIDE_DISPATCH_PLAN_20261209.md)，由该文档统一维护验证范围。

## 4. 验收约束

真实 DXGI 压力、BAR、跨 owner、物理分配归属及内存回收（H04/P08/H04b）在架构报告 A06 维护，必须按真实硬件回执验证，不以合成用例替代。渲染、资源身份和提交语义改动均保留真实 GPU readback、像素、fence 及错误路径 oracle；相同源码/DLL/Shader Pack 条件下运行适用的 CPU、GPU、XMem 和 SDK Strict 门禁。历史回执仅作定位依据，缺失的日志须重新取得。未触发条件不算实际故障，不把静态推断当作运行时归因。
