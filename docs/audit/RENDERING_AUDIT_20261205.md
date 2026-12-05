# BoxPCXS 底层渲染审计

2026-12-05。BoxPCXS 基线 `21fab55`，ViceBox 基线 `03d3f6c`。检查包含两边工作区正在进行的改动。larp 是 `project/参考/larp` 的本地源码副本，目录没有 Git 元数据。范围从游戏的渲染命令、资源和 shader 输入，到 GPU 写入、CPU 回读和最终输出。实机数字均来自历史记录，本次没有运行构建、测试或游戏。

**当前优先级**是 `RND-01`、`RND-02` 和 `RND-10`。前两项直接影响 GPU 实际读到的间接参数，第三项决定 CPU 是否读到了 GPU 生成的曝光历史。建筑独立按静态 meshlet 跟踪。已有抓帧证明部分几何在光照前已损坏，目前仍缺同一栋楼或同一辆车的逐 pass 数据。 [历史抓帧与参数记录](../OPTIMIZATION_AND_AUDIT_REPORT.md#stage-2-missing-geometry-and-shader-audit)

台账中的「源码确认」表示可以从当前分支条件、输入或返回值推出该行为。它只证明代码行为，和故障帧的关联单独列出。「待验证」表示存在实现差异、历史现象或在途变更，需采集实际数据确认。「已处理」表示当前源码已有对应机制，历史问题仍保留回归入口。

## 录制、参数与几何

| 编号 | 结论 | 影响与判定证据 |
| --- | --- | --- |
| RND-01 | **源码确认** · 首批多记录 UAV 参数刷新覆盖不足 | 初次解析按单个 `byteStride` 请求。首批起点相同且总长不超过 64 KiB 时，分批路径不会补请求余下记录。影响条件是使用需要 CPU → GPU 同步的 UAV-capable backing，且没有其它步骤已经覆盖整个范围。当前证据没有把车辆、建筑或人物定位到这种调用。核对首批 `maxCount`、实际 count、每条 record 的写入代次和转换前 GPU 字节。 [首次解析](../../d3d12_xs/core/translated_gfx/translated_gfx_indirect.cpp#L1147) · [分批条件](../../d3d12_xs/core/translated_gfx/translated_gfx_indirect.cpp#L633) · [larp 参数范围](../../../参考/larp/crates/larp-gpu/src/draw.rs#L6289) |
| RND-02 | **源码确认** · GPU 写入保护使用整资源 epoch | argument 和 count 共用 `ResolveIndirectBufferResource`。只要 UAV 原生资源 `QueryWriteEpoch != 0`，该入口便跳过 CPU 刷新。这个保护防止 submit prologue 用旧初始化覆盖 GPU 结果，也会涵盖同一资源中另一个由 CPU 更新的区间。需要同一原生资源上分别核对 GPU 写过的区间、CPU 刚写的区间和 count 的发布来源。扩大刷新可能重新覆盖 GPU 结果。 [跳过条件](../../d3d12_xs/core/translated_gfx/translated_gfx_indirect.cpp#L281) · [epoch 与区间 ownership 查询](../../d3d12_xs/scarlett_gpu_written_tracker.h#L784) |
| RND-03 | **待验证** · 静态 meshlet 剔除、Hi-Z 和输入身份 | 建筑、道路和车辆静态部分需要从实际 pass 识别生产者。larp 和 ViceBox 均已按指定 mip 实现 Hi-Z gather。需确认当前 pack 取到正确的深度 pyramid、mip、层和代次，且动态 heap slot 返回的是正确 batch、mesh header、实例变换。用同镜头下的一块应可见墙面比对剔除输入和输出。 [Hi-Z lowering](../../../vicebox/tools/shader_cache_transcoder/crates/victory-shader/src/emit/lower.rs#L11746) · [动态 slot 类型选择](../../../vicebox/tools/shader_cache_transcoder/crates/victory-shader/src/emit/lower.rs#L6817) · [larp 静态剔除记录类型](../../../参考/larp/crates/larp-gpu/src/indirect.rs#L473) |
| RND-04 | **待验证** · 人物蒙皮输出、索引和 Mesh 输出 | 历史的 3,131/3,193 是 `CS_BatchCullPreSkinnedMeshlets` 前序写入候选。末段 456/1,808 样本在进入转换前 X 已为零，样本中 X 保持、Y/Z 为 1，没有抽样到预算限流。对于非零 X 且有拉伸的对象，分别核对蒙皮位置、索引、实例矩阵、Mesh primitive 和 clip-space 位置。人物采样单独处理，静态外墙的 producer 需要从实际绘制确定。 [历史采样及限制](../OPTIMIZATION_AND_AUDIT_REPORT.md#mesh-conversion-inputs-and-outputs) · [Mesh 索引 lowering](../../../vicebox/tools/shader_cache_transcoder/crates/victory-shader/src/emit/lower.rs#L12943) |
| RND-05 | **待验证** · 曲面细分压缩、LDS 与 Wave64 | larp 对 `CS_CollectTriangles_Meshlets` 识别了 1,024 线程、8187 个有效 LDS DWORD、压缩计数和原组同步。ViceBox 有 Wave64 lowering，工作区也在用 SSA 推定 LDS 范围，无法推定的地址仍经运行时检查。确认指定程序 hash 的真实 LDS 地址、波间计数、输出三角形以及 `CalcChunkOffsets` 消费的数据。单独核对 XSS 的 terrain shader 变体。 [larp LDS 与 barrier](../../../参考/larp/crates/larp-shader/src/emit/by_hash/own_barriers.rs#L5) · [ViceBox LDS 范围修复](../../../vicebox/tools/shader_cache_transcoder/crates/victory-shader/src/emit/lower_lds.rs#L348) |
| RND-06 | **已处理** · Xbox Mesh 参数 Y/Z 协议 | larp 在 `CalcChunkOffsets` 写端把 `(X,0,0)` 改成 `(X,1,1)`，因为 larp 直接执行原记录。BoxPCXS 在转换端写 `Y=Z=1`，并保留有效 X。要定位缺地面，先看它执行到哪个参数转换路径、producer 是否已写出正确 X，再看 Mesh 输出。 [larp 写端](../../../参考/larp/crates/larp-shader/src/emit/by_hash/code.rs#L136) · [BoxPCXS 转换](../../d3d12_xs/translated/translated_indirect_shader.h#L193) |
| RND-07 | **待验证** · Shader/PSO 需求、Mesh 输出上限和阶段接口 | 旧手动 run 有 279 次 graphics no-overlay、251 次 indirect pending，最终预热完成也无法补回旧绘制。当前工作区将直接绘制 demand 失败改作录制失败，冷／热状态仍待实机。Mesh lowering 用声明的输出上限初始化；超出 32 KiB 后先尝试缩到线程数，仍超限时由 strict 模式决定是否拒绝。离线配对只处理缺 standalone 记录的 Mesh，现有扩展配对实验仍有缺人物。记录实际 PSO key、MS/PS hash、输出大小、validator 状态、配对和首次 demand。 [Gfx demand](../../d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp#L3369) · [Mesh 输出上限](../../../vicebox/tools/shader_cache_transcoder/crates/victory-shader/src/emit/lower.rs#L5451) · [离线配对](../../../vicebox/tools/shader_cache_transcoder/src/main.rs#L880) |

## 描述符、资源映射与纹理

| 编号 | 结论 | 影响与判定证据 |
| --- | --- | --- |
| RND-08 | **待验证** · Direct-bindless 描述符晚发布与 raw shadow | 绘制录制时选定 raw shadow 复制，提交前还有 placed heap 镜像。发现新 backing 时会更新 slot，并把只读 shadow 加入 dirty 队列。需要验证已录制的当次读取何时能看到新描述符，以及新 shadow 是否在这次读取前写完。尤其检查静态世界使用的 `12B` 或 4/8/12 字节偏移 view。larp 通过对齐原 view 并在 shader 加偏移，减少这类 shadow copy。 [录制端](../../d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp#L3139) · [提交端](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L2258) · [slot 更新](../../d3d12_xs/descriptors/descriptor_pending_commit.cpp#L6) · [larp raw view](../../../参考/larp/crates/larp-gpu/src/descriptor/host.rs#L2174) |
| RND-09 | **待验证** · GPU 写入后的 alias、root view、stride 与动态地址 | 当前工作区对重叠 native buffer 枚举并按交集复制，且扩大了 root/table 扫描共享。需要确定真实 producer 和 consumer 的 title VA、原生资源、子区间、t251 地址、t252 stride/format 和 mapping generation 一致。独立 native backing 与非对齐 shadow 都列入检查。复用前必须验证 CPU dirty、GPU writer、descriptor materialization 和 remap。 [在途 alias 审计](../../ARCHITECTURE.md#xmem-physical-mappings-and-uma) · [区间枚举](../../d3d12_xs/core/device/scarlett_resource_registry.cpp#L1633) · [t251 绑定](../../d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp#L1464) |
| RND-10 | **源码确认** · 默认堆直接 `Map` 未读取 GPU 曝光结果 | `Map` 在 defaults 分支忽略 `readRange` 和 `subresource`，交还 title 或 owned backing。显式 `CopyTextureRegionX` 到 placed buffer 有另一条回读链。larp 对游戏读锁识别曝光目标并挂到生产者提交后，双缓冲读前一轮已写完的值。需要确认故障场景的两张曝光目标是否经直接 `Map`，有无其它路径更新 backing，以及同代 GPU 值和 CPU 实际读值。 [Map](../../d3d12_xs/scarlett_resource_proxy.h#L742) · [显式拷贝](../../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp#L778) · [larp 曝光时序](../../../参考/larp/crates/larp-gpu/src/copyback.rs#L1) |
| RND-11 | **源码确认** · 页目录就绪信号只能证明部分状态 | `MapAndRefreshWindow` 最终返回 `firstMapped`。实际还有没准入的页、当前未映射的页和 refresh 失败。`PrepareForDispatchImpl` 的部分分支也不消费窗口返回值。应分开 shader 明确要访问的字节、推断预取范围和缺页处理状态。旧报告的故障 backlog 和 arena 接近满载是相关诊断，尚无故障对象的地址归因。 [窗口返回值](../../d3d12_xs/memory/scarlett_arena_residency.cpp#L2218) · [dispatch 准备](../../d3d12_xs/memory/scarlett_arena_residency.cpp#L3102) · [历史页目录数据](batch3/agent-11-rendering-coherency.md#remaining-evidence-led-diagnosis) |
| RND-12 | **待验证** · 流送内容、占位和实际 subresource | GPU 可见 slot 更新与 Deferred UMA 纹理创建有独立节流。上游已有 packed tail、稀疏 mip、neutral-gray、XG detile 改动。对“墙面深度正常却缺材质”核查所读层／mip、原生后端或占位、是否有延迟创建、尾部两 mip 的实际字节。larp 对 placement 和 release 发出范围代次，地址被复用后废弃旧范围。 [提交节流](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L2230) · [packed tail](../../d3d12_xs/srv_backing/srv_backing_xcrdapi_notify.h#L920) · [larp 流送代次](../../../参考/larp/crates/larp-gpu/src/streamed.rs#L22) |
| RND-13 | **待验证** · 深度 twin、格式和层／plane 身份 | 旧 run 记录 68 次 depth blit，471 次单 plane、34 次 stencil，零失败；这只证明路径接受命令。按实际 depth writer 找到 twin，检查 depth 与 stencil 各自的 plane、mip、array slice、生成代次和消费队列。已有多数组格式和显式 plane 实现。 [depth-plane 实现](../../d3d12_xs/translated/translated_depth_plane_blit.cpp#L162) · [早期通路记录](batch3/agent-09.md) |

## 同步、回读与光照

| 编号 | 结论 | 影响与判定证据 |
| --- | --- | --- |
| RND-14 | **源码确认** · 选择性回读录制失败后可继续提交 | `TryRecordSelectiveUavAfterList` 返回 false 时，所有 `deferAfterCopyToSubmit` 的回读项被删除，原提交继续。主 GPU 工作和 CPU 可见结果成为不同的成功条件。先识别哪些被删回读有实际 CPU 消费者，以及旧数据是否会被当成新数据使用。可选镜像和必须发布的数据需按消费契约判断。 [提交删除分支](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L2487) |
| RND-15 | **源码确认** · urgent 回读的有界等待结果被忽略 | 提交并附加完成条件后，调用 `EnsureLanded(250u)`，未消费 HRESULT。实际 publish 失败可被回调返回，直接入口仍可能在等待失败时继续。确认此类 caller 是否能在返回后直接读取，以及后续队列或 title 接口是否另有状态检查。将 GPU retire、回读写入 CPU backing 和 title completion cell 分开记录。 [回调传播](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L2776) · [urgent 等待](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L3079) · [等待实现](../../d3d12_xs/core/queue_state/queue_async_sync.cpp#L2770) |
| RND-16 | **源码确认** · 部分 Xbox 同步语义由更宽的 PC 操作近似 | List 同步当前使用全局 UAV barrier。`ResourceBarrierX` 扩展入口处理 legacy barriers，在成功时清空 summary，并拒绝未知 flag。GPU queue 顺序、跨队列等待和 CPU publication 都有独立路径。影响是否命中几何、影子或 HZB 取决于该 pass 用到的实际 flag、范围和访问类型。 [List 同步](../../d3d12_xs/core/d3d12_xs_cmdlist_core.cpp#L2290) · [barrier summary](../../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp#L3048) · [ABI 历史](../D3D12_ABI_AUDIT_261000.md) |
| RND-17 | **待验证** · Shadow mask program 可查到，内容仍可能错误 | 旧 V3 pack 的 Full、FullAdaptive、Half、Quarter、Eighth 五个变体漏包。当前 translator 已能从动态 heap/table 取 t251 地址，旧 Phase 25 记录五个 lookup 命中仍有光照异常。larp 为相应 shader 提供原生 RayQuery 替换，从当前光源的 heap slot 选 AS。核对实际 pack、pass PSO、descriptor、TLAS/BLAS generation、hit/miss 和 mask。 [动态地址 lowering](../../../vicebox/tools/shader_cache_transcoder/crates/victory-shader/src/emit/lower.rs#L3549) · [larp Full RayQuery](../../../参考/larp/shaders/replace/07c93bfb77fecebb.compute.hlsl#L1) · [旧五项 SHA](batch3/agent-04.md) |
| RND-18 | **待验证** · BVH 构建统计与消费对象不同 | 当前 `HasCompletedBvhBuild` 的调用点是 trace 和 telemetry，全局完成计数只反映至少一个结果完成。旧 Ambient 分支将其用于 readiness 的历史描述已过时。记录当前光源实际消费的 AS 地址、代次、实例和同队列／跨队列生产者。Raster 深度里墙面或角色不存在时，应先沿几何路径定位。 [全局完成统计](../../d3d12_xs/memory/scarlett_translated_page_directory.cpp#L1396) · [当前调用点](../../d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp#L1705) |
| RND-19 | **待验证** · Packed HDR 生产者和采样者的字节一致性 | `R32_UINT` UAV 写 packed bits，`R9G9B9E5` SRV 解释同一字。两边均实现了 relaxed-format casting 和条件性 alias/twin。对软硬件能力分支、stand-in swizzle、解码与复制验证同一子资源。关注入 tone map 的 HDR 数值和曝光历史，保留正确的整数位模式。 [格式策略](../../d3d12_xs/scarlett_resource_format_policy.h#L751) · [alias twin 创建](../../d3d12_xs/srv_backing/cross_format_alias_twins.cpp#L307) · [larp cast 约定](../../../参考/larp/crates/larp-gpu/src/formatviews.rs#L1) |
| RND-20 | **待验证** · 亮窗、墙面和最终合成的来源 | larp 有 `CS_DistanceWindowEmissivesCulling`，说明远距亮窗有独立处理入口。现场亮窗尚未关联到具体 pass。已有抓帧记录光照前出现空洞和拉伸。历史 `94e4e54` 同时改变 direct-bindless、HDR 和流送并记录楼体可见性恢复。使用同一栋楼的墙面区域，依次记录深度、GBuffer、窗户 emissive、线性 HDR 与最终色。 [larp 窗户程序](../../../参考/larp/crates/larp-shader/src/emit/by_hash/stripped_gone.rs#L28) · [抓帧记录](../OPTIMIZATION_AND_AUDIT_REPORT.md#december-5-startup-regression-and-opening-cutscene) |

## 性能、内存与观测

| 编号 | 结论 | 影响与判定证据 |
| --- | --- | --- |
| RND-21 | **待验证** · UMA 表扫描、Slot Memory、Bindless UMA | 两轮历史 workload 中三项约占累计 compute CPU 时间的 74%–76%，两轮工作量不同。当前已有共用 descriptor table scan、WriteWatch/RO Guard、submit-time prologue。按每次 dispatch 拆开 slot 扫描、区间校验、独占锁、实际上传和重试，核对新缓存命中是否仍覆盖写入和 remap。 [计量表](../OPTIMIZATION_AND_AUDIT_REPORT.md#stage-3-uma-arena-and-process-commit) · [当前扫描入口](../../d3d12_xs/core/binding/descriptor_table_scan.cpp#L182) |
| RND-22 | **待验证** · GPU residency、间接转换与 shadow copy | larp 曾记录把大 buffer 移到本地显存后，单次 BVH 蒙皮列表从 50.5 ms 降到 4.5 ms。它也按 producer 已证明的边界直接消费适用 records。BoxPCXS 仍需实测 native ExecuteIndirect 前转换、shadow 复制与队列间隔，以及顶点／实例流的本地和非本地放置。保留 Xbox Y/Z 及 per-record 限制，现有累计预算只作诊断。 [larp 驻留记录](../../../参考/larp/crates/larp-gpu/src/shadow.rs#L187) · [larp 间接消费](../../../参考/larp/crates/larp-gpu/src/draw.rs#L6311) · [BoxPCXS 参数转换](../../d3d12_xs/translated/translated_indirect_shader.h#L5) |
| RND-23 | **待验证** · CPU Private Commit、Arena mirror 与 VRAM 归因 | 旧两轮 Private Commit 在 Arena 数不变时增长约 2.0–2.25 GiB。该统计不能外推到最新工作区。现有 XMem 元数据和 InPlace 策略已接入生产，历史 A-B-A 压测验证 CPU baseline 可按 PFN 共享，独立可写 GPU backing 仍要核对状态、归属和 remap。对齐进程 Commit、WS、DXGI local/non-local、XMem section、Arena mirror 和 staging 时间线。 [历史归因](../OPTIMIZATION_AND_AUDIT_REPORT.md#account-for-the-late-commit-increase-independently) · [放置入口](../../d3d12_xs/core/d3d12_xs_device_resources.cpp#L2513) · [PFN 与生命周期证据](UNIFIED_XMEM_BACKING_REFACTOR_20261203.md) |
| RND-24 | **待验证** · PSO 冷启动、GPU 空档和异常退出 | 历史有启动期零纹理 digest 反复耗时、冷缓存 demand timeout、`0x800705B4` 以及无故障栈的 `0xC0000005`。按 runtime/pack/PSO cache、实际任务计数和启动方式固定样本。对 CPU 录制、GPU active 和提交间隔分别计时；统计区分 runner 到时退出、记录失败、device removed 与原生异常。 [12-05 启动记录](../OPTIMIZATION_AND_AUDIT_REPORT.md#december-5-startup-regression-and-opening-cutscene) · [此前异常](../OPTIMIZATION_AND_AUDIT_REPORT.md#stage-1-descriptor-pool-pressure) |
| RND-25 | **待验证** · 图形证据范围和诊断工具变动 | 临时 GBuffer pipeline 和单记录 Mesh probe 在当前工作区移除，旧 capture 仍可作为历史证据。零 skip、descriptor OOM 为零、PSO ready 或无 DRED 都无法证明 pass 有正确输出。需在正常入口关联既有工具可观察到的资源身份和 GPU 输出。全量帧率变化需关掉高开销诊断后复核。 [诊断清理记录](../OPTIMIZATION_AND_AUDIT_REPORT.md#december-5-startup-regression-and-opening-cutscene) · [图形验收局限](batch3/agent-11-rendering-coherency.md) |

## 按故障取证

| 表现 | 首个可核对的输出 | 后继判断 |
| --- | --- | --- |
| 建筑只有亮窗 | 同一帧墙面深度和 GBuffer | 深度穿透时追静态 culling → 参数 → Mesh；深度连续时追墙面材质和 mip；两者都有数据时追 emissive 与照明合成。 |
| 车辆整车或部分丢失 | 对应 PSO、静态和动态车身绘制数、首批参数与 count | 比对 GPU 生产的 visible list 及 exact span。非零 dispatch 下继续检查车身索引、位置和 alpha。 |
| 人物缺面、三角拉伸 | 蒙皮输出和实际 Mesh 读取数据 | 匹配 VA、native backing、偏移和代次，再核对输出 primitive 和 `SV_Position`。 |
| 地面缺块 | 深度、曲面细分可见三角形及 chunk offsets | 确认参数转换的 X，后验检查 TerrainTransform 使用的采样器、虚拟纹理页和 mip。 |
| 道路、室内或整画面亮度异常 | 线性 HDR、同代 CPU/GPU 曝光值、单灯 shadow mask | 曝光先比较 A/B 两个目标。同一灯光比较正确的 AS、hit/miss 和 mask。若 HDR 已错，沿 R32_UINT 写入与 RGB9E5 读取定位。 |

一次取证记录至少能把帧、队列、command list 与 recording generation、PSO/shader hash、资源身份及字节范围或 subresource 对到同一实际输出。比较性能时固定存档副本、视点、Shader Pack、缓存状态和实际 Draw/Dispatch/Indirect 工作量。分别报告 3D 帧间隔、CPU 分项、GPU active、Private Commit、WS、DXGI local/non-local。已有旧场景的数据仅用于决定哪里先查。

## 旧报告整理

- 12-03 全模块源码审计保留原件。它含有 GameSave、GameUI、CPU ISA、ABI、Page Pool 等独有发现，移到 [archive](archive/BOXPCXS_FULL_CODE_AUDIT_20261203.md)。它记录的是当时的分支和基线。
- 12-03 并行派工单和手动实测修复计划由当前台账、[Batch 3 实际结果](batch3/agent-09.md)、[优化与历史证据](../OPTIMIZATION_AND_AUDIT_REPORT.md) 接替。旧计划移到回收站，手动 run 的独有基线见下。保留各实测报告、ABI 和 XMem 历史证据。
- `manual_d181e33_1953` · 集成分支 `d181e33`，Runner `208117d`，XSS/FSR Off，手动输入。150.015 s 到时退出，末次遥测 145.62 s；37 个 3D 判定样本。间隔 avg 1292.43 ms、median 936.96 ms、p95 2668.15 ms；GPU effective active 235.83 ms。124,401 次 compute、420.82 µs/dispatch；table 172.66、resolve 78.24、slot 51.89、bindless 33.58、materialization 33.40、shadow 9.94、native 9.84 µs/dispatch。descriptor peak 73,624/262,144、OOM 0；gfxNoOv 279、indirect pending 251。10.4375 MiB InPlace、764.19 MiB arena mirror，未采样进程 Commit。历史记录没有同场景画面或逐 pass capture。
- 同一手动 run 检查了 Player 与 SettingsProfileSettings generation；拷到测试存档根后的 9 个文件 SHA-256 一致。报告没有单独复验重载。路径 `project/vicebox/runner/build/manual_d181e33_1953/` 为旧记录的产物位置，本次未找到对应产物目录。当前 Shader Pack、存档、工作区生产代码和相关构建缓存均未改动。
