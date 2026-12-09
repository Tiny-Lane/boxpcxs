# BoxPCXS 兼容层冗余清理计划（仅保留已知问题与冗余）

> **基线：** 清理分支 `audit-fix3/arch-cleanup`，清理前 HEAD `0224de2`；main 为 `c2d3bb9`。行号以符号与实际生产调用链为准。
>
> **范围：** 本文件只保留尚未完成的已知问题与冗余链路。已实施条目正文、实施状态、历史回执与规范要求已移至 Git 历史（`0224de2` 及更早提交），不再保留。同一工作只统计一次；与本文件重复的条目以交叉引用表示，不重复展开。
>
> 关联文档：[运行时改造](D3D12_RUNTIME_REWORK_20261208.md)、[LARP 资源审计](D3D12_RESOURCE_LARP_AUDIT_20261209.md)、[历史审计](REDUNDANCY_AUDIT_20261208.md)。

## 1. 已知问题（未完成与待验证残余）

| 编号 | 优先级 | 问题 | 验收边界 |
| --- | --- | --- | --- |
| R116 残余 | P0 | 快速复用令牌比较站点在 stamp 变化时仅返回未命中，未在函数内重新读取；后续站点可能再次信任同一预扫描范围，该行为与小镜像物化站点的重新读取不同。`reuseOnly` 本身及扫描前采样已实施，不在本项范围 | 运行 R116 专项回归（受控同步点写入、pending RAW 物化、记录驱逐、backing 重映射、同 VA 双 canary 逐字节 GPU 读回），并区分两类站点的行为 |
| R137 | P0 正确性、P1 性能 | 图形根索引动态索引路径仍无真实 GPU 用例，测试夹具无法合成所需 rootIndexedViews 元数据；`wide_table_gpu_readback` 用例存在但本批无执行通过回执 | 真实 GPU 宽表用例覆盖 1024 槽越窗、末槽与改写可见性；补齐生产路径回执后关闭 |
| R128 | P1 | 局部守卫已实施部分不重复登记；残余全局 `BufferMutationEpoch` 仍作缓冲刷新计划缓存准入（`uma_buffer_refresh_tables.cpp`），fallback 计数分桶与归因条目不完全对应 | 配对记录关联事件与无关事件的失效原因后才缩小失效范围；无归因证据的路径保持保守 |
| R129 | P1 | 按真实资源生产依赖缩小辅助上传栅栏等待未完成；Present 等待点未纳入 call-site 计数，测量仅覆盖 Execute 路径 | 双队列相交与不相交资源对照、真实 GPU 数据核对与队列间隙分别测量后定级 |
| R08/R09（残余） | P1 | 辅助函数内前置拒绝已实施；调用方仍预执行准备并重复代理查询，拒绝后转入通用复制。旧采样数字（`412/1027` 与历史审计 `888/0`）无版本日期说明 | 在固定工作量中复核现版本计数语义，拆分辅助函数内已完成部分与调用方重复工作后关闭 |
| Page Directory | P2 | 生产堆在关闭前同址复用的注销与失效完整性无源码证明；重复登记被作成功处理 | 以运行证据证明释放与同 VA 复用路径仍完成注销后才缩小测试入口，详见冗余 NEW-RES-4、NEW-RES-9 |
| Demo Present | P1 | `uma-tex-tiled -Present` 的 `descriptor_errors=236` 两分支对照结论无日志、哈希、构建参数或运行命令记录，因果归属未证实 | 补齐同条件运行证据前不作既有问题归因；P09 以独立 Present oracle 验收，不以该模式结果关闭 |
| API-06 / WAIT-01 覆盖 | P2 | Bundle 队列拒绝的异步执行分支、WAIT-01 无效等待形式在仓库测试中无断言（实现路径存在） | 在仓库测试中启用异步提交并覆盖无效等待形式，断言与最终决定一致；详见 LARP 文档对应条目 |
| C02 / R38 | P0 | 真实 XMem reservation 销毁、同 VA 重分配与旧 recording lease 的 GPU 对照未完成 | 保留在途保活与 PFN 失效，真实 GPU 对照通过后关闭 |
| C04 / R64 | P1 | mip overlap 的非零 volume Z、array + shrink、源目标相等组合未覆盖；3D fixture 未比较 footprint 非零 Z | 每 Z 层独立标记并补实际 slice 断言，复用现有 readback fixture |
| C02/C06 / R66/R67 残余 | P1 | VirtualQuery 失败注入无接缝；`ResolveContiguousCpuRange` 失败转入 `QueryUmaRange` 的分支未覆盖。已覆盖的跨 XMem 混合所有权与分类用例不重复登记 | 补注入接缝与该分支的真实 GPU 混合所有权对照 |
| H04/P08 | P1 | 真实 DXGI 压线、`overTargetMs`、环境覆盖、BAR 与物理归属和释放无真实回执；合成子项已覆盖，不重复登记 | 真实硬件路径回执齐备后关闭 |
| C04/C06 消费者等待残余 | P1 | 上传 Signal 子项已有用例覆盖；残余为跨队列消费者等待形态（如 Direct 消费者等待 Copy 孤立值） | 真实队列延迟用例覆盖后关闭 |
| C01/C05 等运行时专项 | P0 | 室内明暗、脸部材质、深度细线、Device Hung、pipeline statistics 与 CopyMemory 顺序未完成 | 以运行时改造文档为权威来源，不在本文件重复展开 |

## 2. 冗余链路

与第 1 节去重说明：NEW-DESC-1 与 NEW-UMA-3 为同一重复点，合并统计；NEW-RES-1、NEW-RES-2、NEW-RES-3 与 NEW-CMD-10、NEW-Q-6 交叉引用同一登记机制，实施时只计一次；NEW-CMD-4、NEW-CMD-14 归入测试入口工作，不另立编号。

### 2.0 正确性优先项

- **NEW-RES-3（P0 正确性，R138 验收前置）：** `RetainTransferResourceDedup`（`core/cmdlist/cmdlist_side_state.cpp:4338-4355`）返回 `void` 且以空捕获吞没 `emplace_back` 分配异常，19 处生产调用方无法得知登记失败；同向量其余助手分别返回成功标志或 `E_OUTOFMEMORY`。改为返回状态并传播录制失败，或在 NEW-CMD-10 的统一登记入口中一并解决；验收须含分配失败注入断言。
- **NEW-RES-5（P0 正确性，待触发证明）：** `UmaTextureShardedReadCache::Lookup`（`srv_backing/srv_backing_uma_texture_pools.cpp:35-41`）先在分片互斥量内复制裸指针，返回后在互斥量外执行 `ComPtr` 赋值；驱逐侧先擦除该缓存再擦除主表，期间不持有读者引用，源码可证存在读者对已释放对象执行引用计数操作的窗口。表值改为 `ComPtr<ID3D12Resource>` 使复制在分片互斥量内完成；验收须含并发驱逐与查找压力测试。实际触发条件未证明，不预断已发生故障。
- **NEW-RES-6（P1 正确性）：** `ResolveUmaTextureByNative`（`srv_backing/srv_backing_uma_texture.cpp:3195-3228`）依次查询 TLS 512 槽、镜像与映射表三层同一事实；映射表六处写入中有两处未递增 `umaTextureMetaGeneration_`（新建绑定插入、升级擦除旧资源）。每处写入在持互斥量区段内统一递增，或评估删除 TLS 层；验收须含同地址新资源不命中旧 TLS 条目的确定性用例。
- **NEW-Q-4（P1，R138 残余）：** `PrepareBatch`（`core/queue_state/scarlett_command_submission.cpp:2493-2537`）在 `keepAliveAlreadyDeduplicated=true` 时不构建去重集，仅在原生列表集合内查重，keepAlive 逐项无条件追加。生产路径 predicated、selective UAV、mapped texture 三类 prologue 列表同时进入原生列表与 keepAlive，使 `pendingKeepAliveObjects_` 计数与唯一对象数不符并多一次引用操作。登记侧省略与原生列表重复的指针，或收紧契约并同步全部生产调用方（当前恒为真调用 2 处）。
- **NEW-CMD-8（P1，待 ABI 确认）：** Copy 的 Flags 双 vtable 入口（槽位 `0x2A8`、`0x2B0`）汇合至同一实现，`CopyTextureRegionCommon` 的 flags 为未命名参数（`core/d3d12_xs_cmdlist_copy.cpp:878`），`CopyResourceCommon` 的 flags 仅作失败记录数值参数，两入口参数值不影响行为且无枚举定义可查。本仓无法确定保留字段或实际语义；须先依据 GDKX 头文件确认，不得删除任一 vtable 入口，确认为保留后对非零值显式记录失败。
- **NEW-CMD-16（P2）：** 周期遥测同一次转储内两次读取图形跳过明细（`core/cmdlist_telemetry.cpp:1087,1091`），汇总行与明细行可能不一致。改为单次读取后由明细计算汇总，保持字段名与格式不变。

### 2.1 描述符与绑定（NEW-DESC-1 至 NEW-DESC-6）

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-DESC-1 | `syncToken` 在已解析令牌缓存命中且已见纹理未命中后，仍执行 `InspectCpuMirrorSrv`（`translated_gfx_caches.cpp:1711`）、重复 `MarkResolvedToken` 并以同参数第二次 `LookupSeenTex`（`:1744`）；两次查找之间无已见缓存写入。NEW-UMA-3 为其中第二次查找子项，合并统计 | 命中且资源非空时直接以缓存资源同步，删除重复解析、标记与查找；保留同表去重与纹理突变标志 | R132 相邻独立，P1 |
| NEW-DESC-2 | `reuseOnly` 探针以空令牌缓冲调用 fast-reuse（`descriptor_tables.cpp:3510`），TokenCmp 候选在 `:3310-3314` 因无缓冲恒拒绝，且拒绝前已付代次检查；第二次完整解析才以已分配缓冲命中同一查找 | 第一步将无缓冲拒绝前移至代次检查之前；第二步先统计探针与 TokenCmp 命中占比，占优时在探针内提供令牌缓冲 | R116 相邻，P1 |
| NEW-DESC-3 | 小镜像慢候选循环按候选重复求值与候选无关的 `recordsCurrent`（`descriptor_tables.cpp:3752`，逐令牌取分片共享互斥量），且同表达式两次调用 `guardCurrent`，第二次分片检查为紧邻的 `pendingPublicationsCurrent` 子集 | 循环内惰性缓存 `recordsCurrent` 并以记录驱逐代次复核；第二次求值改用仅代次版 | 新增独立，P1 |
| NEW-DESC-4 | 计算侧 `recordViewAccess` 以 `wantTextures \|\| wantWriters` 单标志控制 SRV 与 UAV 两类收集（`cmdlist_binding.cpp:522-524`），仅写 UAV 时全部 SRV 令牌被解析且结果无生产读者（`cacheable` 不被读取），同令牌一次派发至多解析三次 | 接口拆为 `collectSrvTextures` 与 `collectUavTextures`，保留单标志包装供测试与图形侧 | R132 相邻独立，P1 |
| NEW-DESC-5 | 预扫描可信时仍在判定来源前对溢出令牌缓冲执行分配与清零（`descriptor_tables.cpp:4947-4955`，65–384 项），可信路径从不写入仅读缓冲；分配失败还可提前返回内存不足 | 分配延迟至首次新鲜读取，与内存不足返回一并延迟；门槛逐项等价核对后实施 | R116 相邻，P1 |
| NEW-DESC-6 | `LookupBoundedRootViewCached`、`StoreBoundedRootViewCached` 与双重 `AcquireBoundedRootView` 重载均为单调用纯转发（`translated_gfx_caches.cpp:609-755`），另有重复前置声明（`cmdlist_translated_gfx.cpp:1486-1490`） | 函数体并入唯一实现，删除助手与转发重载，两个调用点不变 | R134 相邻结构项，P2 |

### 2.2 UMA 缓冲与纹理（NEW-UMA-1、NEW-UMA-2、NEW-UMA-4 至 NEW-UMA-8）

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-UMA-1 | 计算优化路径已取得摘要（`cmdlist_binding.cpp:555-561,1435-1441`）但纹理同步仍走无摘要旧重载（`:603-604`）；回退路径回调不含 lease（`compute_recording.cpp:620-622`），跳板仅以令牌路径调用 | 优化路径转发摘要；回退路径扩展回调传入摘要与 lease，统一经摘要入口 | R132 残余，P1 |
| NEW-UMA-2 | 根索引单槽准备在保留阶段已 `InspectCpuMirrorSrv`（`cmdlist_translated_gfx.cpp:2311-2317`）但结果不传递；摘要重载无相对槽参数，宽摘要单槽被判偏移不确定并回退令牌路径，同一令牌共检查三次 | 摘要入口增加相对槽参数并按实际槽消费；保留阶段结果供登记，动态同步仍执行 | R137/R132 残余，P1 |
| NEW-UMA-4 | `SummaryPlanCacheEntry` 三字段与 `SummaryDedupEntry` 四字段仅定义与写入、无读取点（`uma_buffer_refresh_tables.cpp:633-635,667-672` 对照命中判定 `:402-472`）；`TextureAccessEntry::sampleCount` 与同对象 `nativeDesc.SampleDesc.Count` 比较恒相等 | 删除七字段及恒真校验，不改变现行判定；拟用作新守卫须先按 R128 测量 | R128 相关、R132 残余，P2 |
| NEW-UMA-5 | `UmaBufferRefreshStats` 21 个公共字段从未赋值且无读者，两个生产快照调用点与格式化输出均不读取（`uma_buffer_refresh.h:154-223`、`uma_buffer_refresh_state.cpp:3938-4109`） | 删除 21 字段，删除前全仓复核，保留仍有输出或测试读者的字段 | 新增，P2 |
| NEW-UMA-6 | `RefreshTranslatedTableUmaBuffers` 摘要参数在生产 3 处与测试 19 处调用中无一传入非空摘要，摘要分支（`uma_buffer_refresh_tables.cpp:731-737`）不可达，与唯一可达入口 `RefreshScannedTableUmaBuffers` 重复 | 删除该参数、租约参数与分支，需摘要时传唯一入口 | 新增，P2，与 NEW-UMA-1 配合避免双入口转发 |
| NEW-UMA-7 | 摘要计划构建对同缓冲多条目逐次以同参数查询未投影元数据（`uma_buffer_refresh_tables.cpp:556-574`），区间合并发生于查询之后，循环内无备忘；令牌路径已有按资源备忘对照 | 循环内保存最近一次查询的原生缓冲与结果，不保留跨构建状态 | R128 相关，P2 |
| NEW-UMA-8 | 完整哈希且内容全零时，上载准备阶段仍重复全量非零扫描（`uma_upload_staging.h:335-346`）；仅该子路径成立，存在非零内容时第二次扫描通常提前返回 | 仅完整哈希证明全零且直连存储代次未变化时省略扫描并保留现有返回语义；采样模式不变 | R132 残余，P2 低优先级 |

### 2.3 队列、提交与 Present（NEW-Q-1 至 NEW-Q-10）

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-Q-1 | 准备循环对同一 `dynamicTableLeases` 遍历三遍并构建两次哈希集合（`queue_exec_present.cpp:2502-2513,2227-2235,2696-2737`），严格拒绝判定、保活登记与未解析 UAV 诊断语义次序不同 | 单遍收集三类结果并先完成拒绝判定；录制唯一性已由统一追加入口保证时去除重复集合 | R134 残余，P1 |
| NEW-Q-2 | `boundDescriptorHeaps` 在捕获、保活登记、触及堆与直接堆收集共四处遍历，每条路径命中三处且各伴线性查重（`queue_submission_packet.h:108-116`、`queue_exec_present.cpp:2650-2694`） | 准备循环内单遍完成登记与两类收集，保持首次出现次序；捕获期同理填充供提交期直接消费 | R133 残余，P1 |
| NEW-Q-3 | Ordered 与 Held 两路径先完整捕获 Packet 后才判定准入拒绝，拒绝时已捕获引用整包释放并由同步路径重新收集（`queue_async_sync.cpp:1525,1542-1575,743,766`） | 捕获前预筛选并消除 Held 双重判定，持互斥量区段保留最终判定；新增捕获后拒绝计数 | R133 残余，P1 |
| NEW-Q-4 | 见 2.0 | 见 2.0 | R138 残余，P1 |
| NEW-Q-5 | `WaitCrossQueue`（`uma_buffer_refresh_state.cpp:4493-4532`）对未完成上游 fence 的相同（fence，value）每批重复下发 `Wait`，未复用同域 `QueueGpuWaitOnce` 的高水位去重；调用点每批无条件进入（`queue_exec_present.cpp:3783-3789`） | 改经去重入口或保存已下发高水位，目标值增大时仍须下发 | R129 残余，P1 |
| NEW-Q-6 | 屏障路径以尾部 8 项窗口（`cmdlist_barriers_queries.cpp:58-71`）与侧状态标志双重依据判定已登记，与同向量全量唯一助手不一致，可重复追加 | 改用同一全量唯一入口；窗口仅保留于设备信任快路且不作唯一依据 | R138 残余，与 NEW-RES-2 交叉，P1 |
| NEW-Q-7 | HDR overlay 两源为持久对象且格式固定，`RecordComposePass` 每帧仍在两槽重新创建相同 SRV（`scarlett_present_impl.cpp:1580,1589,1650-1716`），slot 复用前已等待完成 | 按（资源强引用，格式）保存最近键，命中且 slot 安全时省略创建；释放资源时同步失效，由独立 Present oracle 验收 | P09 残余，P2 |
| NEW-Q-8 | `provablyEmpty` 探针（`queue_exec_present.cpp:2593-2603`）与保活登记（`:2239-2243`）对四组对象重复追加，仅图形与顶点暂存缺少等价空谓词的列表触发，频率无计数 | 补空谓词删除探针，或使探针结果直接作登记输入；先补探针失败计数 | R133 相邻，P2 待测 |
| NEW-Q-9 | async 准入与引用判定在互斥量内多重线性扫描（`queue_submission_packet.h:173-179`、`queue_async_sync.cpp:1909-1919,1828-1840`），同批待处理列表一次准入至多扫描两次 | 先增比较次数与持互斥量时长计数，确认量级后再消除重复全扫描，不新增并行登记结构 | 新增，P2 待测 |
| NEW-Q-10 | `queue_exec_present.cpp:2613` 的 `listValueWaits` 全文件仅一处无读者求值；`RecordedPlacedBufferReadbacks` 同批列表在准入、准备、提交后三处重复求值 | 删除无读者求值；准备期保存逐列表标记消除第三次求值，删除准入期调用前须确认记号语义等价 | 新增微小项，P2 |

### 2.4 资源寿命与设备（NEW-RES-1、NEW-RES-2、NEW-RES-4、NEW-RES-7 至 NEW-RES-10）

NEW-RES-3、NEW-RES-5、NEW-RES-6 见 2.0。

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-RES-1 | 同名 `RetainTransferResourceUnique` 的 srv_backing 版仅扫描尾部 128 项（`cross_format_alias_twins.cpp:62-84`），UMA 版全量扫描；空指针返回值相反 | 删除 srv_backing 本地版改用统一全量助手，统一空指针语义；若依赖方向不允许，将助手移至两域可引用的低层头文件 | R138 修正，与 NEW-CMD-10 同项，P1 |
| NEW-RES-2 | `transferResources` 由五套机制写入（`RetainResource`、`RetainTransferResourceUnique` 两版、`RetainTransferResourceDedup`、`RetainCopyResources` 与屏障直接追加），向量无索引，整段录制趋近二次复杂度；屏障窗口未命中且无侧状态标志时重复追加（`cmdlist_barriers_queries.cpp:58-135`） | 单一登记入口并保留顺序语义，成员资格与索引收敛于一处；`RetainClearResourceFast` 操作不同向量，保留独立 | R138 残余，与 NEW-Q-6、NEW-CMD-10 交叉，P1 |
| NEW-RES-4 | `EnsureHeapRegisteredWithPageDirectory`（`device_fast_state.cpp:1446-1476`）对同一裸堆指针依次快速缓存无锁扫描、持互斥量映射表查找、分配动态视图段、再登记并映射重复登记为成功；快速缓存上限 16 槽且满时静默放弃，并发首次登记可双双租用 | 单一持互斥量区段完成查找、分配与登记，删除前置两级查找与重复成功分支；快速缓存去留按登记超过 16 堆的查找计数决定 | Page Directory 残余，P1 |
| NEW-RES-7 | 四类仅测试使用的失效注入与时钟替换在每次登记、升级、信号、取时中被原子读取或指针读取（`srv_backing_decode.cpp:768-777,3038-3054`、`srv_backing_upload.cpp:1116-1118`、`srv_backing_uma_texture.cpp:35-37,485`），生产调用均为 0 | 以编译期门控或测试链接替换保留注入能力并将正式构建中的状态与符号排除；保留现有测试断言语义 | 测试入口同类，P2 |
| NEW-RES-8 | `GraphicsRootVaStableCache::Entry` 的 `nativeOffset` 与 `remainingBytes` 仅写入无读取，命中路径重新计算相同值；清零函数名为按设备，实际仅清当前线程全部条目（`cmdlist_translated_gfx.cpp:383-384,609-610,4252-4260`） | 删除两字段；函数更名为与线程范围一致的名称或按设备选择性清零，跨线程延迟释放以显存测量在 R136 验收中关闭 | R136 残余，P2 |
| NEW-RES-9 | `pc_compat::PurgeCpuUmaTextureAtVa` 为纯转发且源名生产调用为 0；`ScarlettTranslatedPageDirectory::Initialize` 生产调用为 0、测试 22 处，生产仅用 `ConfigureLazy`；`PageDirectoryTestAccess` 已与生产包含链隔离 | 删除转发名改用源名；`Initialize` 降级为测试可见或改测试用惰性路径后删除 | Page Directory 残余，P2 |
| NEW-RES-10 | `MaintainOnPresent` 每次呈现边界在分配互斥量内对每个静息片段评估四项在途条件并逐消费者围栏点查询驱动完成值（`srv_backing_decode.cpp:1638-2035`），三条触发路径共用全量扫描，占比无测量 | 以已缓存完成值预筛或以围栏水位未变化时省略重复扫描，不改变四项判定；先统计每次查询次数与持互斥量时长 | NEW-5 残余结构，P2 待测 |

### 2.5 PSO 与命令、测试诊断（NEW-CMD-1 至 NEW-CMD-16）

NEW-CMD-8、NEW-CMD-16 见 2.0，NEW-CMD-10 与 NEW-RES-1 至 NEW-RES-3 同项。

| 编号 | 现状证据 | 建议动作 | 关联 |
| --- | --- | --- | --- |
| NEW-CMD-1 | `translated_shader_cache` 三项转发声明与定义仅调用 `scarlett_pipeline::` 真实现；转发 `Observe` 生产与测试调用均为 0，转发 `Set` 仅测试调用 2 处，转发 `Current` 生产 2 处、测试 10 处 | 删除转发三项，调用方改用真实现全限定名，保留 provider 排空契约 | 新增，P2 |
| NEW-CMD-2 | `GraphicsPsoWaitSlice` 仅测试构造 1 处，与已有 `ScopedBucketWaitSlice` 职责与账本完全一致（`translated_pipeline_library.h:387-397`、`translated_pso_scheduler.cpp:736-752`） | 删除该类，测试断言改用内部等待切片或既有剩余预算断言 | 新增，P2 |
| NEW-CMD-3 | `QueryPrimedStaticSamplerOrderDigest` 仅测试调用 1 处；registry 摘要字段以一域字符串计算，生产摘要以另一域独立计算并供缓存键，registry 字段无生产读者（`translated_root_signature_cache.cpp:445-466,529-542`） | 删除函数、字段与累加，测试改用已有就绪与位置断言 | 新增，P2 |
| NEW-CMD-4 | `IsSlowThrottleActive` 仅测试调用 2 处，同状态已有生产遥测字段与两处生产读者；`PriorityPromote(bool)` 4 处调用全传真，假分支映射无使用点 | 测试改读遥测字段；bool 重载删除，四处改用 `PriorityPromoteAtLeast(High)` | 测试入口实例，P2 |
| NEW-CMD-5 | FNV-1a 三份实现（公共实现 `common/pc_compat_hash.h:10-39`、`scarlett_translated_shader_cache.h:1124-1138`、`pipeline_cache_file.h:19-57`）函数体相同，另有一处内联重写（`scarlett_translated_shader_cache.h:1635-1651`） | 以公共实现为唯一实现，替换须保持基值、素数、域字符串与字节顺序逐位一致，摘要进入文件身份与缓存键 | 新增，P2 |
| NEW-CMD-6 | 计算 PSO 四阶段接线在调度器内重复三份，其中两份调用方传固定存储、blob feeder 传按资格存储，去重表登记行为已分叉；`BuildComputePsoUnified` 仅 1 处生产调用，与头文件三方共用注释不符；`driverWarmOnly` 无真值使用点 | 提取单一阶段工厂，存储策略以枚举显式命名并记录理由；删除未用选项或补真实调用，注释与实际调用二选一；publish 回调保持分离 | 新增，P1 |
| NEW-CMD-7 | 图形 PSO 四阶段接线在 bridge 内重复四份（`translated_graphics_bridge.cpp:2541-2875`），已有 `MakeGraphicsReplayPhases` 仅覆盖两处主机预热调用 | 参照已有工厂参数化提取共享工厂，四处迁移，变体合并、帧预算与诊断注记差异以钩子保留 | 新增，P1 |
| NEW-CMD-9 | `ResolveSubresourceX` 本地路径两个互斥分支执行逐字相同的 Recorder 调用（`cmdlist_copy.cpp:1644-1673`） | 改为区域成功执行区域调用、否则单一 Recorder 调用的顺序结构 | 新增，P2 |
| NEW-CMD-10 | `transferResources` 去重四份实现失败语义不一致：span 版整体回滚返回错误码、单资源版吞没失败（见 NEW-RES-3）、两版同名助手空值返回值相反且一版为 128 项尾部扫描 | 声明区提供单一实现（单资源版返回状态、span 版整体回滚），迁移全部调用点，删除其余三份；`RetainClearResourceFast` 与 `RetainResource` 不纳入 | R138 子证据，与 NEW-RES-1 至 NEW-RES-3 同项，P1 |
| NEW-CMD-11 | `IsBlockCompressedUmaFormat` 重新枚举 21 个 BC 格式（`translated_gfx_caches.cpp:786-814`），与公共判别函数经家族映射逐项等价，本地函数仅 1 处调用 | 删除本地枚举改用公共函数，新增格式变体只维护公共一处 | R132 同文件相邻，P2 |
| NEW-CMD-12 | SHA256 十六进制格式化四份实现核心循环相同，仅长度与载体不同，另有一处 trace 内联循环 | 在 `scarlett_sha256.h` 增加规范实现，四处改为薄封装，保留 16 字节版哨兵语义 | 新增，P2 |
| NEW-CMD-13 | `LoadPinnedSystem32Module` 在 d3d12_xs 与 amd_fidelityfx_xbox 两二进制中逐行重复实现（`translated_runtime_helpers.h:42-70`、`ffx_xbox_runtime.cpp:640-665`），两二进制不可互相链接 | 移入 `common/` 公共头文件，ffx 构建脚本补包含路径，不引入静态导入 | 新增，P2 |
| NEW-CMD-14 | `ListScratch` 三项访问器仅供测试调用 11 处，生产经友元与行为方法访问批次状态（`translated_indirect_clamp.h:172-202`） | 二选一：改行为级回读断言后删除，或注释标注测试专用并备案；未确认替代断言前不删除 | 测试入口实例，P2 |
| NEW-CMD-15 | 测试头文件本地重定义 `CreateDefaultBuffer`（`tests/memory/p02_r09_uma_access_oracles.h:80-105`），与其余测试已用的规范实现签名与拒绝条件不同，调用 12 处且 flags 仅两种取值 | 删除本地版，调用改为规范实现并以成功码包装判定 | 新增，P2 |

## 3. 待修正文档问题（压缩清单）

四份文档已于本轮清理中删除已完成与过期表述，以下仅保留清理动作未消除、须后续处理的事项：

- **主工作树未提交文档：** `boxpcxs` 主工作树未提交的清理计划新增 R115–R122 与本分支续项重复登记，运行时审计的 C04 稀疏等待、H04a、P08、C06 开放结论基于旧快照 `81c73ba` 且与本分支已修复状态冲突。合入时不得原样进入，须以本分支清理后版本为准复核；同一纹理复查与裁剪键补丁在主侧未提交代码与本分支已提交代码中重复，合并代码时须去重。
- **集成说明文档：** `docs/D3D12_INTEGRATION.md` 不在本轮四份文档范围内，其第 315 行 NEW-5 帧与时间门槛残留、间接派发上限的保守限制表述仍待修正，与运行时文档的合同缺口结论统一。
- **提交记录瑕疵：** `640d519` 标题宣称记录 Demo 结果而实际无该内容，`e1243bc`、`d636260` 标题未宣称实际包含的工作，`a62ddc0` 的哈希去重曾被 R133 与 R134 重复统计。历史提交不改写，后续验收统计按本清单去重。
- **证据文件缺失：** 历史审计所引多份严格门禁日志与回执文件已不存在，相关结论不可复核；后续引用须重新取得回执，本文件不再保留该类失效引用。