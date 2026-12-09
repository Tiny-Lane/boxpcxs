# BoxPCXS 兼容层冗余清理计划（仅保留已知问题与冗余）

> **基线：** 清理分支 `audit-fix3/arch-cleanup`，当前 HEAD `ea9b082`、源码提交 `8b8bcae`，main `c2d3bb9`。行号以核查时符号及实际生产调用链为准。
>
> **范围：** 本文件只保留尚未完成的已知问题与冗余链路。2026-12-10 实施批次已完成的描述符、UMA、队列、保活登记、PSO 工厂、哈希与测试入口等条目正文已移至 Git 历史（`48b3ba2` 之后的实施提交），不再保留。同一工作只统计一次；与本文件重复的条目以交叉引用表示，不重复展开。实施批次经主代理统一构建验证：快速门禁 15 个套件、318 个用例全部通过。
>
> 关联文档：[运行时改造](D3D12_RUNTIME_REWORK_20261208.md)、[LArp 对照历史索引](D3D12_RESOURCE_LARP_AUDIT_20261209.md)、[历史审计](REDUNDANCY_AUDIT_20261208.md)、[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)。

## 1. 已知问题（未完成与待验证残余）

| 编号 | 优先级 | 问题 | 验收边界 |
| --- | --- | --- | --- |
| R137 | P0 正确性、P1 性能 | 图形根索引动态索引路径仍无真实 GPU 用例，测试夹具无法合成所需 rootIndexedViews 元数据；计算侧宽表用例已通过纳入快速门禁 | 真实 GPU 图形动态索引路径覆盖后关闭 |
| R128 | P1 | 局部守卫已实施部分不重复登记；残余全局 `BufferMutationEpoch` 仍作缓冲刷新计划缓存准入（`uma_buffer_refresh_tables.cpp`），fallback 计数分桶与归因条目不完全对应 | 配对记录关联事件与无关事件的失效原因后才缩小失效范围；无归因证据的路径保持保守 |
| R129 | P1 | 按真实资源生产依赖缩小辅助上传栅栏等待未完成；Present 等待点未纳入 call-site 计数，测量仅覆盖 Execute 路径。重复下发已由 NEW-Q-5 消除，不在本项范围 | 双队列相交与不相交资源对照、真实 GPU 数据核对与队列间隙分别测量后定级 |
| R08/R09（残余） | P1 | 辅助函数内前置拒绝已实施；调用方仍预执行准备并重复代理查询，拒绝后转入通用复制。旧采样数字无版本日期说明 | 在固定工作量中复核现版本计数语义，拆分辅助函数内已完成部分与调用方重复工作后关闭 |
| Page Directory | P2 | 登记互斥量与测试入口降级已实施；生产堆在关闭前同址复用的注销与完整性仍无运行证明，快速缓存超过 16 槽后每次调用仍走互斥量区段映射表查找 | 以运行证据证明释放与同 VA 复用路径完整后关闭 |
| C02 / R38 | P0 | 真实 XMem reservation 销毁、同 VA 重分配与旧 recording lease 的 GPU 对照未完成 | 保留在途保活与 PFN 失效，真实 GPU 对照通过后关闭 |
| C04 / R64 | P1 | mip overlap 的非零 volume Z、array + shrink、源目标相等组合的 fixture 断言未补齐（用例本体已通过） | 每 Z 层独立标记并补实际 slice 断言，复用现有 readback fixture |
| C02/C06 / R66/R67 残余 | P1 | VirtualQuery 失败注入无接缝；`ResolveContiguousCpuRange` 失败转入 `QueryUmaRange` 的分支未覆盖。已覆盖的跨 XMem 混合所有权与分类用例不重复登记 | 补注入接缝与该分支的真实 GPU 混合所有权对照 |
| H04/P08 | P1 | 真实 DXGI 压线、`overTargetMs`、环境覆盖、BAR 与物理归属和释放无真实回执；合成子项已覆盖，不重复登记 | 真实硬件路径回执齐备后关闭 |
| C04/C06 消费者等待残余 | P1 | 上传 Signal 子项已有用例覆盖；残余为跨队列消费者等待形态（如 Direct 消费者等待 Copy 孤立值） | 真实队列延迟用例覆盖后关闭 |
| C01/C05 等运行时专项 | P0 | 室内明暗、脸部材质、深度细线、Device Hung、pipeline statistics 与 CopyMemory 顺序未完成 | 以运行时改造文档为权威来源，不在本文件重复展开 |

## 2. 冗余链路（残余与新增）

### 2.0 正确性问题（续查新增）

| 编号 | 问题 | 建议 |
| --- | --- | --- |
| NEW-RUN-1（P1，待触发证明） | 间接参数刷新的错误、无效与禁用状态均不传播，钳制派发照常录制（`translated_gfx_indirect.cpp:229,388,742`）；与 NEW-RES-3 同类但站点不同，不合并统计，不作 C01 归因 | 错误状态记录失败或进入跳过桶，与有意省略刷新的默认结果区分 |
| NEW-RUN-8（P1，待触发证明） | UAV 影子同步的局部暂存缓冲在录制后登记且分配异常被吞没，登记失败时已录制命令可能引用已释放的暂存缓冲（`descriptor_views.cpp:589-601,868`） | 录制前预留容量，失败时在录制任何命令前返回，未成功登记时以状态返回并记录失败 |

### 2.1 既有条目残余（实施受限项）

| 编号 | 残余现状 | 后续条件 |
| --- | --- | --- |
| NEW-DESC-1 残余 | 安全子集已实施（指针相同时省略第二次查找与重复标记）；已解析缓存命中后仍执行完整解析，因缓存指针按既定不变量禁止解引用，直接同步存在失效与地址重用风险 | 新增由桥层在分片互斥量内完成代次与记录复验并返回强引用的接口后，再消除命中后的重复解析 |
| NEW-DESC-2 步骤二 | 探针无缓冲拒绝已前移；是否向探针提供令牌缓冲待命中占比测量 | 统计探针中 RO 命中与 TokenCmp 第二次调用命中占比，占优时在探针内提供令牌缓冲 |
| NEW-UMA-8 | 完整哈希全零时上载准备重复全量扫描，仅限全零子路径；哈希接口无全零出参，直连存储代次在该调用方不可得 | 哈希接口增加可选全零出参（仅完整哈希时同遍给出），调用方捕获并复验直连物理跨度代次后方可省略扫描 |
| NEW-RES-7 + NEW-TEST-8 | 五类失效注入与时钟替换进入生产逐次执行路径，生产调用为 0。已核查：共享翻译单元同时链接主 DLL 与测试程序，编译期门控将破坏测试链接 | 共享翻译单元以不同对象名编译两次（正式构建不定义注入宏，测试版本定义并仅链接进消费测试），或拆为仅测试链接的独立翻译单元 |
| NEW-Q-9 | 准入比较次数与持互斥量时长计数已增设但未接入遥测快照；索引化未实施。预筛选扫描使成功路径增加一次扫描，保留价值待拒绝率实测 | 先补计数读取点并测量占比，确认量级后再合并扫描或索引化 |
| NEW-Q-8 | 探针预载方案已实施并新增失败计数；探针失败频率未测 | 以计数确认频率后决定是否补空谓词删除探针 |
| NEW-CMD-5 残余 | FNV 实现本体已唯一化并保留旧名称别名；其他文件仍有多处基值字面量使用点，`translated_rectlist.cpp` 尚有一份本地副本 | 后续清理时迁移至公共实现后删除别名 |

### 2.2 描述符续查（NEW-DESC2）

| 编号 | 问题 | 风险 |
| --- | --- | --- |
| NEW-DESC2-1（P1） | 同一 LazySrv 令牌在单次标题 VA 解析内记录查找 3 次、投影准备 2 次（`binding_root_tables.cpp:993,1060` 与 `descriptor_mirror_stores.cpp:2881,2944,2727`） | 中；使投影结果直接供后续分支使用 |
| NEW-DESC2-2（P2） | 快速复用最终校验在同一表达式内两次调用同一分片时效谓词（`descriptor_tables.cpp:3478,3480`） | 低；改为表达式前一次性惰性求值 |
| NEW-DESC2-3（P2 微小项） | `FastSnapshot::contentId` 仅赋值、无读取点（`descriptor_mirror_stores.cpp:1371,1423`） | 无；删除字段与赋值 |
| NEW-DESC2-4（P2） | 半视图探测对同一记录重复查询存储 2 次，接口已有记录输出参数却传空后另行查找（`descriptor_tables.cpp:4802,4810`） | 低；改传记录输出并删除第二次查找 |

### 2.3 队列、屏障、查询与 Present 续查（NEW-Q2）

| 编号 | 问题 | 风险 |
| --- | --- | --- |
| NEW-Q2-1（P1 性能） | 单个 Transition 屏障项共执行 7 次已验证资源缓存线性查找，其中两项判定重复取得同一完整描述且仅读取标志位（`cmdlist_barriers_queries.cpp:102,809-822`） | 在分类函数内取得一次描述供各判定共用 |
| NEW-Q2-2（P2 性能） | 查询 Resolve 路径内堆属性查询与标题逻辑范围校验各重复执行 2 次 | 消除重复时须保留非投影情形下两种坐标语义的差异校验 |
| NEW-Q2-3（P2） | 同一查询堆经历 Begin、End、Resolve 时接口获取、设备获取与计数读取各重复执行 3 次；登记列表是提交保活和空录制判断的消费者，不是死容器 | 先计数后处理；原始堆指针缓存须处理同地址新建情形。保活异常另见[问题审计](D3D12_RUNTIME_REWORK_20261208.md) |
| NEW-Q2-4（P2，正确性敏感） | 时间戳回读对同一目标在记录、提交前与完成后各执行一次捕获，含内存查询与进程内存读取 | 提交前捕获供值变化判定，完成后复核供改写检测，不得直接删除任一次复核 |
| NEW-Q2-5（P2/P3 性能） | Present 每帧重复读取持久平面资源描述，HDR 覆盖帧另重复读取两项暂存资源描述且仅使用格式字段 | 与 NEW-Q-7 的视图创建重复属不同环节，不重复计数 |
| NEW-Q2-6（P2，待测量） | 定向排空等待循环内同一判定每轮至少求值 3 次，求值期间持有中心互斥量 | 仅消除同一状态区段内的重复求值，计数口径复用 NEW-Q-9 |

### 2.4 运行时诊断续查（NEW-RUN，其余）

| 编号 | 问题 |
| --- | --- |
| NEW-RUN-2（P2，待测） | 间接参数首分块在初始刷新后以整分块范围再次刷新，首段范围被重复解析 |
| NEW-RUN-3（P2） | 剔除追踪分支未排除未界定写入范围，与同函数蒙皮分支守卫不一致 |
| NEW-RUN-4（P2） | 曝光探针仅覆盖直接图形路径，间接图形路径具备接入条件但无调用 |
| NEW-RUN-5（P3） | 曝光探针目标写入代次恒为零，无法与现行跟踪代次对齐 |
| NEW-RUN-6（P3，待确认设计意图） | 曝光探针每帧限额为一且超限静默，同帧第二次写入不可见 |
| NEW-RUN-7（P2） | 深度回写三个入口中两个入口的部分失败返回不产生遥测增量，失败总数不可比 |

### 2.5 资源、内存与 PSO 续查（NEW-MEM）

| 编号 | 问题 |
| --- | --- |
| NEW-MEM-1（A） | 显存预算三个公开快照与谓词方法无定义文件外生产读者，仅供类内与测试使用 |
| NEW-MEM-2（B） | 同一维护遍内对同一物理快照重复捕获三次（`scarlett_vram_budget.cpp:302,334,867`） |
| NEW-MEM-3（B） | `GetSnapshot` 纯转发与类型别名构成第二套快照入口，两处生产调用须同步迁移 |
| NEW-MEM-4（B） | 物理账户五个公开记账入口与对齐辅助函数仅供类内租约与测试直调 |
| NEW-MEM-5（A） | 稀疏拷贝队列两个测试故障注入进入正式构建，每次信号与卸载入队均执行读取（处理方式同 NEW-RES-7，不重复统计） |
| NEW-MEM-6（A/B） | 稀疏队列两个公开查询无生产调用方；等待入口仅经注册回调间接触发，公开声明可收敛 |
| NEW-MEM-7（A） | 管线库休眠状态查询仅供测试使用（22 处） |
| NEW-MEM-8（A） | 同一字段名在方法与遥测输出中分别对应配置分片数与已物化分片数 |
| NEW-MEM-9（B） | 管线库头文件五个公开辅助函数无定义文件外生产读者，三项仅供测试直调，阈值函数返回值无外部读者 |
| NEW-MEM-10（B） | PSO 耗时以两套账本记录，同步与异步路径入账不一致（标量总量仅统计异步路径） |
| NEW-MEM-11（B） | 单个不变预算快照内重复推导。`ComputeSmoothColdTrimPlan` 外层和 target helper 重复计算 staging threshold，离散设备还重复判断 L0 压力；`ComputeDynamicBudgetThresholdsFromSnapshot` 与子 helper 在完全相同的 `snap`/`fig` 上最多重复取得四次 upload headroom、三次 L0 压力、两次本地压力百分比（`core/uma/scarlett_vram_budget.cpp:867–895,1581–1741`）。在同一次调用内计算一次并传值，不跨 tick 缓存，不把 kept trim 前后的观测合并（另见 NEW-MEM-2）；对照 UMA、离散设备、未知预算、压线与 BAR slab 为零的原输出。 |

### 2.6 测试与诊断续查（NEW-TEST）

| 编号 | 问题 | 合并风险 |
| --- | --- | --- |
| NEW-TEST-1 | `existingDevice` 透传型设备持有实现三份；规范夹具无此透传模式 | 中：须扩展规范接口，保留既定清理顺序 |
| NEW-TEST-2 | WARP 回退创建逻辑两份实现，语义与 NEW-TEST-1 不同，分开统计 | 中：加载方式不同，独立二进制不能直接链接对方实现 |
| NEW-TEST-3 | `tests/` 内联设备创建取址代码 35 处 | 高：多数与规范实现加载方式不同，部分代码在同句柄上继续取其他导出，不宜批量替换 |
| NEW-TEST-4 | HLSL 编译样板四处实现 | 中：同翻译单元三函数可低风险互相委托，跨文件版本须保留错误输出语义 |
| NEW-TEST-5 | XMem 加载函数三份实现，候选路径与生命周期语义不同 | 高：不得改变候选路径次序，固定版本承担导出指针保活语义 |
| NEW-TEST-6 | 函数内本地守卫与等待 lambda 多文件复制 | 低至中：规范实现已存在，返回类型差异须同步修改判定表达式 |
| NEW-TEST-7 | 虚拟内存守卫三份实现并存 | 中：填充语义与按范围分配能力不同，须保留 |
| NEW-TEST-9 | 共享 fixture 中三个零调用访问器 | 低：删除不涉及生产接口 |
| NEW-TEST-10 | pass-probe 槽位常量在 Python 消费者与 C++ 测试中重复维护 | 低至中：仅补齐槽位边界断言，不合并离线校验器实现 |
| NEW-TEST-11 | BMP 头校验跨 Python、TypeScript 与 C++ 三处 | 高，不适合合并；仅统一测试向量 |
| NEW-TEST-12（低优先级） | Present CPU 测试的检查与 PQ 编码本地重复 | 低：公式为独立参照实现，共享将使相互印证失效 |

### 2.7 本轮源码续审：正确性优先

基于 `ea9b082` / 源码提交 `8b8bcae` 重新定位。以下仅保留当前仍有实际代码依据的残余；NEW-DESC-5/R143 的提前分配、NEW-Q-5 的重复相同值 Wait、旧 PSO 工厂及已归并的保活助手不恢复。相关风险来自静态调用链，实际故障归因仍须相应 oracle。

- **R116（P0，补充 §1）**：`descriptor_tables.cpp::tryFastReuseLeaseByMutationGen` 的 preScannedCmpUsable（3214）仅验证 half view、长度与 heap range；3375–3390 使用 caller token 前重新采样 stamp；3467 的 sourceStillValid 只比较该重新采样值，随后 publishLease。反例：扫描旧 token 时为 A，API 改写后为 B，快路用旧 span 匹配旧 lease，重新采 B，末尾仍是 B；其余候选条件成立时可能绕过后续 5053 的初始 stamp 复核。修复需统一初始证明的 heap/slot/长度/版本与裸写保护；缺证明或失效时禁止所有分支再信任旧 span，必要时 fresh read。不同 range 的 stamp 不能直接互换。保留延迟分配、短表/half/RAW/CBV 和真实失败传播；加入受控改写、同 VA remap、CPU 裸写及 GPU canary 读回。不要把 reuse miss 的计数当正确性证明。

- **R151（P0，Sparse Geometry 退休证明）**：`srv_backing_decode.cpp:1961–1978` SnapshotActiveConsumerFences 在无未完成 fence、设备为空和 make_shared 失败时均返回 nullptr；2011–2026 DrainMaturedRestingPiecesLocked 把空快照视为 consumerReady。上游 `scarlett_command_submission.cpp:1457–1499` SnapshotActiveQueueFences reserve 失败直接 return、push_back 失败 break；`scarlett_command_submission.h:369–393` CollectActiveTitleQueueFencePoints 也会截断集合；`uma_auxiliary_queue_wait.h:183–200` provider/collector 无完整性返回。故空集合或部分集合可能丢失真实未完成依赖。其它 copy/purge/uploadUse gate 仍存在，不能据此认定已经发生提前回收。应传播完整/空/失败状态并 fail closed；失败时保留原退休依赖或可靠的保守 drain，禁止只用更晚空快照覆盖遗漏。核对 lastSignaledValueAtomic_ 与已 Execute 但 Signal 未确认的实际 retirement point、provider 注册失败、队列销毁及设备移除。测试 reserve/provider/快照分配失败和部分收集，Direct/Compute 仍读取旧片段时禁止 free-list 复用/unpin，所有 gate 完成后立即可回收并核对 canary。不以固定时间代替 fence。

- **R149（P0 验收边界，R138/NEW-RES-3 残余）**：现有统一 bool/HRESULT 保活助手已接入多数 copy、barrier、UMA、alias 路径，不重复登记旧 void 实现。仍有 `translated_gfx_caches.cpp:1539` 在 UploadTexture 成功后 (void)RetainResource(list, rawRes)，需证明实际 uploader/recording 已有必需的强引用；若这次保活必要，必须提前取得并传播失败。Native Compute 的 `d3d12_xs_cmdlist_binding.cpp::TryRecordNativeDispatch` 完成派发后忽略 AppendDynamicTableLeaseUnique 返回值，现有 reserve 最大 root tables 是重要保护，需明确无失败交接契约。所有真实必需持有均须在录制前准备，已录制命令的资源不得因失败回滚而提前释放。加入分配失败、multi-step copy、shadow、capture、prefix/replay、跨队列 fence 的回归。

- **R142（P0 证明边界）**：`translated_gfx_caches.cpp::SyncTranslatedTableUmaTextures`（1944–2006）已消费纹理 summary 并支持 relativeSlotStart，仍以 `descriptor_tables.cpp:961–1017` IsAccessSummaryMirrorCurrent 认证；后者的 bufferSrvRecordGuards 可在 records epoch 变化时成立，普通非 PendingRaw 提前返回。纹理 view 形状合法与当前 backing/record 有效性为不同契约。必须区分不可变、已发布且在途保活的 native view 与当前 title UMA 源，核对纹理 record/lazy/deferred/VA remap/alias、resident mip 的真实失效证明。不充分时保持准确 fallback；以同 VA 重绑定、同资源不同 mip/plane、旧 lease 在途和新内容 GPU 读回验收。不把静态风险误记成已复现游戏故障。

### 2.8 本轮仍能直接清理的旧路径

| 编号 | 优先级 | 当前证据及处理边界 |
| --- | --- | --- |
| R146 | P1 | `srv_backing_decode.cpp:1284–1300,3852,3914,3981` scene3dFrameEpoch_ 在 0b91047 删除退休宽限后仅更新/重置，无实际退休读者；`srv_backing_upload.h:662`、`queue_exec_present.cpp:1773` 仍保留通知链。移除该计数、通知及独占调用，保留真正的 Present 计数、chunk idle cooldown 和 eviction。与 R152 同批。 |
| R145 | P2 | `descriptor_tables.cpp:374–383` BuildSlotBufferAccessFromSrv 的 hasUmaFallback 被丢弃，声明 scarlett_descriptor_bridge.h:4361–4367，三个现役调用。移除参数及独占实参计算，保持 SRV/projection/half/RAW 与真实 fallback。 |
| R147 | P2 | `srv_backing_uma_texture_pools.cpp:98–104` ShouldUseFullUmaTextureDigest 的 alreadyUploaded 完全无消费，四个现役调用。去掉参数及仅为它产生的工作，保持尺寸/格式/pinned 的 digest 决策。 |
| R150 | P2 | `queue_exec_present.cpp:405–446` ConsumerFencePointExtractor、TryRegisterConsumerFenceProviderIfSupported 与 __has_include 适配当前已存在的本仓接口。直接接线至 ConsumerQueueFencePoint / RegisterConsumerQueueFenceProvider；同时按 R151 处理实际注册失败，保留真实 fence provider，检查完整构建。 |
| R144 | P2 | `queue_exec_present.cpp:3100,3868` 新增 wait-call 计数在 phase profile 关闭时仍更新。只收敛确属可选 profiler 的计数，保留生产遥测和正确性诊断；比较 Release/Performance 口径，不为减少原子操作删除真实观测。 |
| R152 | P1 | `test_writable_alias_gpu.cpp:3945–3989,4214` 仍以 NotifyUmaBufferSlab3dPresent 与 6 帧/2000 ms 断言验证已废弃退休宽限；前几条断言均在 purge ack 之前，实际可由 purge gate 维持通过。用 copy fence、consumer fence、descriptor purge ack、uploadUse 四项独立阻止回收及全满足立即回收的 GPU oracle 替换，而非只删断言。保持实际 chunk idle/cooldown、映射释放断言。 |

### 2.9 剩余性能架构与资源生命周期收敛

| 编号 | 优先级 | 现役证据、实施与验收边界 |
| --- | --- | --- |
| R139（R122 续） | P1 | `uma_buffer_refresh.cpp:301–302` AppendChangedRunsInSubrange 相邻 clear 合并到已有 vector 尾元素；3798–3808 在本页处理前保存 size 并用 clearStartIdx 计算 ProjectedPageUploadHashKeyAfterClears。前页 [4092,4096) 和本页 [4096,4100) 合并后 size 不增，本页 hash 漏掉清除。修正依据为实际归一化区间与本页交集（含已有尾项扩展），保留实际 tracker clear、nativeBaseOffset、Full/Partial/None、异常保守回退、CPU/GPU ownership。测试跨页相邻/重叠、区间上限、无 baseline、后续 hash 命中和逐字节 GPU 数据。已完成的单次区间遍历不重做；该反例首先影响 hash 一致性及额外刷新，不直接归因数据损坏。 |
| R140 | P1 | `scarlett_descriptor_bridge.h:4334–4359,5635–5638,5695` SlotBufferAccessInfo 扩充完整 desc、纹理/UAV facts 并嵌入 8192×4=32768 个 OverflowDescriptorCache Entry；命中时 hitBufAccess 整结构复制。先量 sizeof/alignof、实际分配和锁内 copy/self time，再用紧凑的共享事实或按类型表示减少重复字段；复用现有 immutable summary/native view metadata，不新增每条记录的独立长期 cache/heap 分配。保留 purge、强弱寿命、ABA、lazy、raw twin。 |
| R141（R118/R135 续） | P1 | `descriptor_tables.cpp::BuildSlotBufferAccessFromUav:495–618` 先计算基础 stride/begin/span/rangeValid，后再 ComputeBufferViewByteSpan；fallback 的 ParseNativeUavViewBasic 又有解析。统一一次 canonical facts，但未知 typed format、raw/structured、零元素、乘法加法溢出、unbounded、shadow/projection、native-width clip、counter 仍由各消费者按实际策略处理。先逐项对照结果与 GPU 写回，再删等价计算。 |
| R148（R134/NEW-Q-1 残余） | P1 | 录制 lease 的内容修改已集中在 d3d12_xs_internal.h:1440–1555；queue_exec_present.cpp:2512–2542,2762–2813 合并旧多遍收集后仍为每列表建 seenLeases + LeaseScanEntry vector，再分两遍处理；cmdlist_core.cpp:1378–1384 Close 另建集合。保证录制输入唯一后去掉同一 list 重复 Hash Set，拒绝退休 backing 前不产生不可撤销登记或诊断，消费阶段可合并处理/复用 scratch。跨 list 去重、actual deferred UAV write、prefix/rollback/replay、fence 保留。 |
| R138/R149 | P1 | `cmdlist_core_internal.h:481–514` 统一保活仍全量扫描，`translated_gfx_caches.cpp:2017–2033` RetainResource 仍独立实现；N 个全异资源累计 O(N²)。在 P0 保活失败边界解决后用既有 recording owner 的小表/唯一索引，统一纯持有 append/checkpoint/rollback/transfer/detach/reset；顺序敏感的 copy/barrier/write 记录独立。Native Compute boundLeases 临时 vector 可复用固定容量 scratch，须保证无失败转交且重复 lease 仍登记本次 GPU 写。 |
| R136 残余 | P1 | Root VA cache 的无读者字段已移除，清理函数已改名 ClearCurrentThreadGraphicsRootVaStableCache；仍需验证长期 idle 的其他录制线程、设备/registry teardown、预算 trim 对旧 backing 强引用的影响。测实际物理回收及 ABA；只在活 owner 内获取强引用，不能使用可能已失效的裸 pointer AddRef。 |
| NEW-RES-10 残余（与 R151 关联） | P2 | `srv_backing_decode.cpp:2008–2026` 已在 copy fence 未完成时短路消费者查询；多个 resting piece 共享同一 ConsumerFenceSnapshot 时仍重复查询同一 fence。先保证完整快照，再考虑单次 drain 按 snapshot/fence identity/value 复用已完成结果，保留四项 gate、设备移除、锁序及真实动态检查。测 driver query 次数和 allocLock 时间，禁止跨 drain 长期缓存未完成值。 |
| R08/R09、R128、R129 | P1 | 沿用 §1 剩余任务。核心方向为共享实际访问事实、减少无效 readback 规划、收窄无关全局失效和 resource-scoped producer fence。QueueGpuWaitOnce 已消除重复值下发，不恢复该旧条目；不能因统计到 CPU Wait 就推断 GPU 空泡。用相同 workload 的 CPU self time、queue timeline、真实 upload/readback bytes 和像素/GPU 数据作验收。 |

**验收边界：** 优先 R151、R116、R149、R142、R137 的正确性，再删除无消费旧路径，最后按实测推进 R128/R129 与 cache/owner 收敛。每批源码、真实 GPU/XMem/SDK gate、具体测试回执与 DLL 指纹分别记录；Quick 通过不替代 Strict 或新专项 oracle。性能使用冻结 PCSH/PSO seed、driver、FSR、固定输入和工作量的 Release 至少三次单变量 A/B；Performance 单独测实际 scan/hash、alloc/AddRef/Release、cache miss、queue gaps、upload/readback bytes、p50/p95/p99 与显存/内存。已完成的条目从活跃报告移除；新机制必须有真实消费者，不新增并行资源管理器。

### 2.10 六路续审：确定冗余

基于 `ea9b082` 的定义、赋值或调用链。本节列出 14 项；另有 2.5 的 NEW-MEM-11 属同轮新增。B 级表示确有重复但改动需回归，不等于直接删整条路径。

| 编号 | 证据 | 清理边界 |
| --- | --- | --- |
| NEW-GFX2-1（A） | Viewport/Scissor 各有一份不可达的诊断副本。`d3d12_xs_internal.h:1818–1827` 定义 `lastViewport`、`lastScissor` 与各自 `has`；`d3d12_xs_cmdlist_graphics_state.cpp:253–260,307–314` 唯一 setter 同时写 count/数组首项，两个 reset 清零。`d3d12_xs_cmdlist_translated_gfx.cpp:4627–4641` 的 `count==0 && has` 分支不可达。 | 只删四个副本和死分支；保留 StateSet、count/数组、原生已绑定缓存。验证零项/多项录制、Reset 与诊断输出。 |
| NEW-GFX2-2（A） | `MarkCrossFormatAliasSourcesAfterGfxDraw` 的三参重载只有声明和转发；直接、间接生产调用均使用四参的已有分类（`translated_gfx_internal.h:373`、`d3d12_xs_cmdlist_translated_gfx.cpp:4248,4563`、`translated_gfx_indirect.cpp:1812`）。 | 只删三参声明/定义；不删四参和 UAV access 分类、alias 发布。 |
| NEW-GFX2-3（A） | `BuiltinProviderScratch::{zeroStrideHold,zeroStrideList,zeroStrideGen,zeroStrideDev}` 只有声明，没有写入或读取。 | 保留真实 `cachedZeroStrideResource` / `cachedZeroStrideDev` 与 `AcquireZeroStrideBuffer`，走现有 zero-stride oracle。 |
| NEW-GFX2-4（A，先检查布局） | Dispatch 统计 `threadDimensionsConverted`、`threadDimensionsMissing` 只有声明，无写或消费。 | 核查结构不跨 ABI 边界再删；不改变仍有消费方的调度统计和线程维度转换逻辑。 |
| NEW-TEX2-1（A） | `ClampedUpgradeOutcome::inPlaceUpgraded` 只有默认值，无写入或读取（`srv_backing_uma_texture.cpp:368–375`）。 | 只删输出字段，保留 sparse in-place 成功及 provenance 路径。 |
| NEW-TEX2-2（A） | 同文件 `:469–507` 的 overlap gate 已保证无增长或 `productionInvariant` 成立，成功分支处理 `!growth` 后再测试 `productionInvariant` 恒真。 | 合并为无重复判定的 `else`；保留外门、自定义回调路径和增长/收缩守卫。 |
| NEW-TEX2-3（B） | typeless + 合法 format hint 验证时已构造 neutral-gray 块但丢弃，上传时重构同一块（`srv_backing_upload.cpp:1902–1918,1974–1979`）。 | 返回并复用完整格式/块。保留 unsupported、BC 与 sRGB 语义；验 `neutral_gray_srgb_and_typeless_chroma_gpu` 和 `neutral_gray_committed_zero_and_async_burst_gpu`。 |
| NEW-TEX2-4（B） | 每 mip 预检与录制按同输入重算 footprint（`srv_backing_upload.cpp:1450–1469,1491–1504`）；私有 `UploadLocked` 首 mip/any 检查已由仅有的两个公开入口支配。 | 预检生成紧凑 plan 供后半使用；保留预检早退、错误码与 copy 顺序，不提前分配或合并命令。 |
| NEW-TEX2-5（B） | owner 快照 7 个站点只读 `liveBytes`，完整 `SnapshotStats` 聚合 12 项（`srv_backing_uma_texture.cpp:653,682,689,1689,1908,2171,2488`，纹理 content store `:405–433`）。 | 加同锁作用域的窄 getter，保留真正多字段读者和 ReleaseBinding 前后两次观测。验 `texture_content_store_owner_isolation_gpu`。 |
| NEW-MEM-12（A，XMem） | `HeapAllocRecord::{requestedSize,alignment}` 只填入聚合，无读者（`xmem/xmem_internal.h:443–452`、`xmem/xmem.cpp:301–310`）。 | 删除字段和对应聚合位置，保留 actualSize、trackedBytes、属性及原始记账。 |
| NEW-MEM-13（A） | `UmaMaterialTelemetry::{writeWatchSkipped,writeWatchDirty}` 没有写入，读者仅在 `uma_budget_trim.cpp:522–524` 把这两个恒零原子值加到有效 `bufStats`（定义在 `uma_sync_shared.h:57–68`）。 | 删除空字段和空读，保留有效计数器与日志键。 |
| NEW-DIAG2-1（A） | `readbackFrequencyHz` 只写不读；`GpuUtilizationSnapshot::gpuFrequencyHz` 只有取样赋值、零读（`scarlett_timestamp_readback.h:19,39`、同名 `.cpp:96,120`）。 | 只删两个副本和赋值；保留真实 `GetScarlettGpuTimestampProfile().gpuFrequencyHz`、回退换算与 guard。 |
| NEW-DIAG2-2（A） | `FlushAndMaybeDetach(bool)` 唯一外部调用传 `false`，`AddListSamples` 的 `FlushReport` 也恒 `false`；强制刷新分支、`DetachAllOnExit` 及仅由它写的 `PoolRegistry::shuttingDown` 尚无可达入口（`gpu_pass_profiler.h:419,626`、`cmdlist_core.cpp:481`）。 | 删 profiler 内的死分支/参数；不得删普通节流、掉栈、资源销毁或运行时其他真实关闭防护。 |
| NEW-TEST-13（B） | 并行启动与串行解析分支分别拼 effective args/Requires（`tools/ModuleBuildCommon.ps1:410–438,467–504`）。 | 生成单一 suite-plan 后分派及解析。保持默认、Quick/Strict、显式 case/group、discovery 模式，以及 GPU/XMem/SDK mandatory-skip 合同。 |

只作后续复核、不计入以上数量：`OrderedAsyncSubmitLane::DrainReason::Present` 无调用；`queue_async_sync.cpp:1844,1924` 为空桶，`queue_exec_present.cpp:5084,5092` 输出恒零。真实 Present 排空走 `FlushTitleQueueAsyncLane` → 通用 FlushQueue 桶，异步为 Worker。只有确认无外部解析文本依赖后才删空桶，不删实际排空。另有 PSO 构建结果三个耗时出参经指针写入后未见读者（`translated_pipeline_library.h:593–595`），先横跨 Runner 核实 ABI 和统计，再与 NEW-MEM-10 一起处理；`BuildComputePsoUnified` 与 `storedToLibrary` **有**离线 Runner 调用和消费（`pipeline/precompile_shaders/precompile_shaders.cpp:941,960`），注释不能代替调用证据，异步 `phaseOptions.outCompileUs` 真实消费者也保留。

本轮正确性 R116 与 Voxel Present 已迁到[运行时问题审计](D3D12_RUNTIME_REWORK_20261208.md)，不在清理表重复计数。R49、R56、旧 R37 三参 Invalidate 与重复 chunk 分类在基线已删除，不复列；NEW-DESC2-3 同名字段已有登记；NEW-DESC2-4 仅复用探针已有 `outRecord`，保留强引用、类型/代次/epoch 与 allowRevive。

## 3. 待修正文档问题（压缩清单）

四份文档已于本轮清理中删除已完成与过期表述，以下仅保留清理动作未消除、须后续处理的事项：

- **主工作树未提交文档：** `boxpcxs` 主工作树未提交的清理计划新增 R115–R122 与本分支续项重复登记，运行时审计的 C04 稀疏等待、H04a、P08、C06 开放结论基于旧快照 `81c73ba` 且与本分支已修复状态冲突。合入时不得原样进入，须以本分支清理后版本为准复核；同一纹理复查与裁剪键补丁在主侧未提交代码与本分支已提交代码中重复，合并代码时须去重。
- **集成说明文档：** `docs/D3D12_INTEGRATION.md` 不在本轮四份文档范围内，其第 315 行 NEW-5 帧与时间门槛残留、间接派发上限的保守限制表述仍待修正，与运行时文档的合同缺口结论统一。
- **提交记录瑕疵：** `640d519` 标题宣称记录 Demo 结果而实际无该内容，`e1243bc`、`d636260` 标题未宣称实际包含的工作，`a62ddc0` 的哈希去重曾被 R133 与 R134 重复统计。历史提交不改写，后续验收统计按本清单去重。
- **证据文件缺失：** 历史审计所引多份严格门禁日志与回执文件已不存在，相关结论不可复核；后续引用须重新取得回执，本文件不再保留该类失效引用。
