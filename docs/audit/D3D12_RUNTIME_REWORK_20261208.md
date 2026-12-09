# D3D12 运行时正确性与性能改造计划

- 日期：2026-12-08 22:53（项目机器 UTC+08:00）。
- 基线：BoxPCXS `1b8f3e4` / 生产改动 `3137064`，另有正在开发的 Step 2c 后续工作区差异；ViceBox `b0a1097`；本地 LARP `9b3d8db`、Foxhound `5e44415`。
- 范围：D3D12、XMem backing/资源身份、Descriptor、UMA、Barrier、队列、readback、HWRT 宿主资源、Present/FSR 的运行时集成。**暂不修改游戏 Shader 转译器、现用 PCSH 绑定 ABI、Shader Pack 或游戏内容。** 内部 GPU 辅助 pass 的调整也须独立证明正确性；涉及 ABI 变化的长期方案留待单独批准。
- 状态：本文件为实施计划，所有新增任务默认 OPEN；“已有”指现行源码已具备的基础设施，不视为新任务完成。冗余删除、测试重组、历史兼容及全量门禁的既有 ID 仍由 [冗余审计](REDUNDANCY_AUDIT_20261208.md) 维护，本文件不重复编号这些工作。
- 许可：LARP 与 Foxhound 为 GPLv3 系列许可，BoxPCXS 为 Apache-2.0。仅参考行为契约、设计和公开接口，独立实现；不直接复制参考源码。参考工程均未执行本机同场景性能测试。

## 1. 实机基线与当前阻塞

| 运行（本地时间） | 结果 | 3D 帧 / 平均 FPS | Recording / Close 失败 | Alias Copy |
|---|---|---|---|---|
| R36 Step 2，21:53 | 260 s 测试时限结束 | 230 / 1.2 | 76 / 76 | 166934 次，28859629888 B |
| R36 Step 2b，22:17 | 260 s 测试时限结束，未崩溃 | 199 / 1.1 | 0 / 0 | 79 次，36787456 B |
| R36 Step 2c，22:37 | 139.75 s，0x80000003，Device Hung | 63 / 1.1 | 0 / 0 | 0 |
| 手动运行，22:47 | Device Hung | 109 / 0.8 | 0 / 0 | 见该次 telemetry |

证据目录（项目根）：`vicebox/runner/build/verify_xss720p_fsr_r36_step2{,b,c}/`；`vicebox/runner/build/play_sessions/launcher_20261208_224405_telemetry.txt{,.dred.txt,.crash.txt,.device_fail.txt}`。Step 2c 和手动运行的 DRED 均记录 `0x887A0006(DXGI_ERROR_DEVICE_HUNG)`，但 breadcrumb/page fault unavailable，提交历史 totalSubmits=0。尚缺精确的 GPU 故障指令与资源身份；禁止直接把最新 hang 归咎于某个 Shader 或把零 recording fail 当作通过。

Step 2b GPU 回读 P0/P2 在第 181、193 帧持续近黑（最大 RGB=2，P0 平均约 0.44）；先前 Step 2 第 193 帧已近黑，随后才出现 recording fail。将黑屏、曝光/光照、UAV fail、Device Hung 分别验收。需要同一剧情/游戏状态参考，避免把合法淡入淡出误判为渲染错误。窗口截图采集为全黑，使用 GPU 原始平面为准。

Step 2b 的整体平均帧时间 889 ms，GPU frame span 894.29 ms，按命令列表时间戳累积的 active 195.18 ms、busy 指标 21.8%；Present 调用平均 0.45 ms，等待为零。该 active 不是完整 GPU critical path，不能把其余时间全部记为 CPU。CPU phase profile 未开启。

| 近似第 110–170 帧的区间差分（每 3D 帧） | Step 2 | Step 2b |
|---|---:|---:|
| 几何绘制 | 4426 | 4604 |
| Compute 录制请求 | 2925 | 5279 |
| Native Compute | 3913 | 6357 |
| Close | 256 | 581 |
| Barrier | 791 | 1652 |
| UMA refresh | 184825 | 206128 |
| Descriptor table sync | 7869 | 10739 |
| 动态 Descriptor alloc | 8732 | 11639 |
| Alias copy | 1467 | 0 |

两段画面并非完全同一镜头/工作负载，不据此断言某一模块造成回归；应使用固定帧序列、命令/资源访问量及 CPU/GPU 耗时归一化。Step 2b 全程 24709968 次 UMA refresh、23228464 次 memo skip、43702637 次 Buffer SRV 扫描、1399864 次动态描述符分配、mutGenReuse=0。首要目标是减少高频重复工作和等待，不再只追求复制字节下降。

### 2026-12-09 08:13（北京时间）：LARP 三路对照与分项验收

基线为 BoxPCXS `9938242` 工作区冻结件加首组预算清理，不是干净主线完全门禁；LARP 为 `9b3d8db`。RTX 4070 Laptop（10DE:2820）上 [合法路径控制用例](../../../vicebox/runner/build/larp_positive_20261208_2359/standard/receipt.json)实测 D32S8 深度/模板、双 DSV 隔离、普通 Compute→Fence→Direct 回读 3/3；不覆盖新的 in-list wait 拆段或 TLAS 退休问题。[D24 原生对照](../../../vicebox/runner/build/larp_positive_20261208_2359/native-d24/initial-native.log)按两边生产源中的深度转换程序在同一驱动逐一验证 65,536 个合法 R16 值：24-bit 深度 0 差异、模板 0 变动、单调性和端点一致、Debug Layer 0 警告/错误。此证据只排除该转换路径的数值差异，不是游戏画面或 Shader 转译验收。

| 方向 / ID | 本轮生产差异与本地提交 | 验收范围 |
| --- | --- | --- |
| 渲染 R2 | `e695ca2`：延迟或空 backing 的 SRV/UAV 占位保留正确视图维度，格式仍按设备能力检查 | 干净的选中测试 TU：3D UINT、2DArray、明确 Cube、普通 2D 与 2DMS 形状元数据通过。无需错误绑定或设备访问，不能据此给游戏像素结论。 |
| 队列 Q1 | `03c9712`：正常 Xbox 命令前缀在随后地址等待前封存，不再只依赖特殊 value-write | RTX 4070 上正常 upload→readback 拷贝和已满足的 wait 录制来验证原生段顺序、相邻 wait 不多切；未提交 GPU 工作。原有最多 64 段限制未改，不能外推到原生注入、打开的 query 或标题所有实际等待。 |
| 队列 Q2 | `6011d57`：32 位 wait 只掩观察值，不掩 reference；64 位旧路径不改 | [冻结重链日志](../../../vicebox/runner/build/larp_positive_20261208_2359/l3q2-build.log)：7 个 32 位和 2 个 64 位生产谓词编译期断言通过；未向驱动送任何 wait。 |
| 生命周期 L1 | `72d9909`：精确注册起点的 TLAS 绑定由 owner token 决定；不明分配仍按帧龄，旧提交继续持有版本 | 正常 BLAS/TLAS、提交 Fence、同 VA 换代与旧 slice 精确复用实测通过。6 个生产 constexpr 覆盖仍活的 owner、已换代 owner、未注册 63/64 界及边缘；未跑 64 个活跃 HWRT 游戏帧。 |
| 生命周期 L2 | `73436c6`：识别全地址页表失效标记，撤销查找/延期队列，不动独立记录/提交保活 | 正常 HWRT 工作完成后，CPU 元数据确认有限的零基址范围不改；全量标记使 active 和 deferred 为零。首次 owner 统计未开启的 fixture 失败保留；最终测试进程自行启用既有采样，父环境无需加开关。 |
| 额外驻留 L3 | `9b4bc6d`：已提交的 title 纹理分读/写用途评级，不改变 Required 记账 | [RTX 4070 正向回执](../../../vicebox/runner/build/larp_positive_20261208_2359/l3q2/receipt.json)四个合法 8×8 纹理：SRV 默认，UAV `0x90000000`，RT+UAV / DS `0xA0010000`。证明 API 接受与分类不变，未测驱逐、性能或画面。见微软 [Residency 指引](https://learn.microsoft.com/en-us/windows/win32/direct3d12/residency)。 |

**FSR Off 游戏准入 5/5；另通过一项 WDDM 驱动策略，不用它替代五项正确性。** [最终定向回执](../../../vicebox/runner/build/larp_positive_20261208_2359/final-nogame/receipt.json) DLL `711CCE3AE7988A8E52008E74B2A421898757322346FDB79F3F61B77E9E5D0654`、冻结输入 `dae3fce7…`，三个结构化用例通过，另核实实际 RTX 4070；不是干净主线 Strict，也不是游戏结果。只用该冻结 DLL 做一轮游戏画面正确性，不混入后来新发现。以前 RAW 显式空、预算冗余、数值等价的 D24 和驱动控制不计数。未改游戏 Shader 转译、PCSH 绑定或 Pack；仍以相同镜头、曝光/间接光照的原生资源链判断画面。

尚未闭环：已有 R1（Placed SRV 非语义 padding 引起多余重解码）仍只是静态候选；不给性能或游戏光照归因。

### 2026-12-09 08:22（北京时间）：FSR Off 实际游戏与后段室内定位

[实机回执](../../../vicebox/runner/build/dot_larp_off_game_20261209_0016/correctness-receipt.json)确认私有进程加载 `711CCE3A…`、XSS、FSR Off、game hook=0，SDK 与 fallback dispatch 均 0（旁路 147）。同旧基线的 Pack、路线、配置、预热、13 个存档文件和其余运行模块；280.015 秒按上限退出，161 个 3D Present（162 个帧时样本），无崩溃、设备移除、CmdList 录制或 Close 失败。脚本推进与镜头不同，不将本次作为性能 A/B 或对画面整体正确性的证明。

同一 Present 的采样链通过 `55/61/67` 三帧，`24` 缺匹配的外部输入/输出；[几何配准](../../../vicebox/runner/build/dot_larp_off_game_20261209_0016/geometry.json)在新 GPU/窗口都没找到旧基线暗场 f61 的合格同镜头。两轮现有 twin 的创建/复制/干净跳过均为 0，不归因到已有 twin 复制；原生 GI/曝光阶段未采样。

**后段室内另设待验，不能用旧 f61 冒充。** [GPU 平面回读](../../../vicebox/runner/build/dot_larp_off_game_20261209_0016/present-timeline.json) f121/133 能看到橙衣人物、双层铁床、侧窗；f145/157 出现成排条灯，f157 顶右白亮范围更大。四帧各自全屏 921,600 像素的 RGB P0/P2 完全相等，P1 全零；这组亮暗在最后平面合成前已存在。不同帧并非同一固定镜头，窗口 shot0062/63 落在开/关暂停前后、0064/66 实为暂停界面，不作闪烁结论。下一次只做 FSR Off 的后段室内回归，确认灯列/灰墙/门柱后固定视角，至少记录 12 个独立连续 3D Present、排除移动/停顿和遮挡，并尽量对上前后 HDR/曝光源数据。

仍为独立静态候选，不归入此 DLL：Q6 稀疏 Copy 在最终 fence 发布前开放消费者快路；L4 弃置未 Close List 未清理 AliasTwin 录制 journal。后续分别用真实生产发布判词的短 CPU 回归与合法 native Close/Reset 后不提交的录制回归；目前不声称它们导致本局的灯光或几何现象。

### 后续静态对照（未修改或运行，独立于室内闪亮）

| 项 | 已对照的行为差异 | 最小验证、边界 |
| --- | --- | --- |
| Q6 稀疏 Copy 发布 | `scarlett_sparse_buffer_pool.h` 交换队列时先清 pending，消费者可以不加锁拿前一 fence，随后才提交、Signal；LARP `host.rs` 将相关 fence 与 copy 批次串行发布。 | 保留现有无锁快路，但只在最后成功 signal 后开放；错误不可走旧 fence。用生产判词做短 CPU 并发控制，不发 GPU 等待，不将它归因于缺模型。 |
| R8 部分纹理合法写零 | `RefreshFullRangeUmaTextureCoherency` 的多层/多 mip partial 上传仍只筛非零；以前已发布的 CPU-owned 层写成全零会留下旧像素。LARP `texevents.rs` 复制的是就绪字节，零也是数据。 | 三层都映射可读：A 已上传红改全零、B 原绿、C 从未完成发布的零保持 neutral。只有证实已发布且仍属当前 CPU/mapping 代次的资源可重传零，保留 packed tail、不可读及 GPU 所有权保护；不能仅凭整图 dirty 判每层。 |
| Occlusion / 内置深度同步 | `cmdlist_barriers_queries.cpp` 直接开宿主查询，而 `translated_depth_plane_blit.cpp` 的内部 D24S8 同步会画全屏三角形；LARP `query::outside` 排除内部绘制。[微软查询文档](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_query_type)说明普通/二值查询由深度与模板测试通过的样本决定。 | 合法的仅内部 depth 同步夹于查询内，深度回读应更新，title 查询应为零，并加正常 title draw 的正对照；不能直接重用同一 query slot 丢掉已累计片段。未确认游戏命中。 |
| L4 弃置 List | 未 Close 的最后 Release 遗留 alias journal；正常 Reset 要先 Close。 | 只清对应 native+代次；合法 host Close→Reset 后首个新录制应重新记录 copy，不提交 GPU 工作。 |

Q6 与 R8 作为下一批独立候选；本轮 280 秒的冻结输入未包含这些改动。旧路线的 D24 数值等价也不代表查询计量行为已经验证。

## 2. 正确性任务（先于激进性能改动）

| ID / 优先级 | 修改范围与参考 | 实施和验收 |
|---|---|---|
| C01 / P0 Device Hung | `core/queue_state/queue_exec_present.cpp`、DRED、`scarlett_sync_diagnostics.h`；参考 LARP `host.rs`、`barriers.rs`、`tdr.rs` | 保留稳定基线与新 DLL 的版本/pack/driver/环境指纹；开启 DRED、提交历史和必要同步事件，捕获 Direct/Compute/Copy 的 last submitted/completed fence、native list/PSO/资源/Barrier 位置。用相同场景分步 A/B（先隔离 Step 2c 改动，避免混合变量）；获得可复现故障和具体生产者/消费者。修复后至少跑过前两次崩溃点并完成固定 260–300 s 场景，零 Device Hung/Removed、零强制超时退出异常。 |
| C02 / P0 Alias / PFN / backing | `scarlett_alias_pool_heap.h`、`scarlett_resource_proxy.h`、`core/d3d12_xs_device_resources.cpp`、`cmdlist_side_state.cpp`、WritableBufferFamily；LARP `poolheap.rs` / `regions.rs` / `shadow.rs` | 复用现有资源身份、PFN mapping lease、拓扑 generation 与 GPU 写入 tracker，明确 reservation、Xbox PFN、Host heap+offset、binding token、owner epoch 是不同概念。仅在同字节映射或已证明 discard/clear/别名切换契约时跳过复制；VA 不相交、同 heap 或同 reservation 单独不足以证明生命周期互斥。Step 2c 正在尝试将 GPU alias buffers 转入 1:1 PFN tiled family，必须验证该路线而非再新增平行 backing。验收：同 PFN 双 VA、同 VA 部分重叠、跨 pool、独立 fallback、映射重建、旧 command list 在飞行中、真实 GPU 双向写读、canary 和资源退役；零 untracked-writer，且不以删除必要 copy 达成指标。对应 R05/M01/M06。 |
| C03 / P0 Barrier 与外部 Pass | `core/cmdlist/cmdlist_barriers_queries.cpp`、`core/cmdlist/cmdlist_side_state.cpp`；LARP `barriers.rs::side`，提交 `365b248`；Foxhound `62c5d6c` | 审计 Xbox Enhanced Barrier、split、discard、UAV、Depth Twin 和 native 状态。规范化非法 sync/access 组合，SYNC_ALL 单独，SYNC_NONE 与 NO_ACCESS 配对时保留，split 语义另处理；统一内部 Pass 前后 layout/access/ownership 追踪，按真实宿主状态发射 Legacy/Enhanced Barrier，保留 ABI 与硬件 fallback。新增 Debug Layer + GPU readback 回归（RT/DS/UAV、alias、copy、split、external state clobber）；禁用无证据的全局 barrier 删除。 |
| C04 / P0 Sparse 与跨队列 | `scarlett_sparse_buffer_pool.h`、`srv_backing_decode.cpp`、`uma_auxiliary_queue_wait.h`、`queue_async_sync.cpp`；LARP `host.rs::tiles_send`（`0cf2a35`）、`queue.rs`（`6e1c82a`） | 核对待 Copy、正在飞行 Graphics/Compute、Map/Unmap 和 PFN 重用之间的 fence；当前 copy queue 批处理先 unmap 再 map 再 copy，需要证明待 copy 源/目标仍有效。使用精确 resource/range lease，按队列完成值退休；已有 HeldQueueOp 的 ComPtr fence 保活须保留，不重复添加。回归：copy producer 跨 queue、未提交 copy、即刻重映射、allocator/list Reset、queue held signal/wait。 |
| C05 / P0 黑屏与 FSR/Present | `amd_fidelityfx_xbox/ffx_xbox_runtime.cpp`、`scarlett_present.cpp`、texture/view reconciliation；LARP `fsr.rs::dispatch`、`planes.rs`、`hdr.rs`；Foxhound `ambient.rs` / `draw.rs` 的状态恢复契约 | 固定镜头按 pass 采样 HDR SceneColor、Depth、Exposure、Motion Vector、Tone Mapping、FSR 输入/输出、P0/P1/P2；记录真实格式、subresource、resource state、reset、preExposure 与 FSR timing。对照 LARP 按每个输入实际状态转换并恢复的做法，验证现有 forceCommon 是否准确，不能盲改为其他状态。做 FSR 正常/合法 bypass 对照，校验曝光历史与 reversed/infinite depth，不强行修改游戏光照或使用替代 ambient floor。Debug Layer 和像素 oracle 验收。 |
| C06 / P1 Readback / Descriptor 发布 | `queue_async_sync.cpp`、`cmdlist_side_state.cpp`、`scarlett_writable_buffer_publication`、Descriptor mirror/token；LARP `copyback/readbacks.rs`（`590f3e7`）、Foxhound `de5ac0d` | 检查 GPU completion 后写回的 generation/token/地址和 alive 状态，防止旧 hash/旧映射回写；重新核对 CPU guard 被外部 VirtualProtect/重映射改变后的失效。保证已提交 descriptor/CBV 快照不会被裸写覆盖；修正不完整 UAV 扫描的诊断覆盖，而非忽略 unscanned。针对 readback concurrent remap、CPU/GPU 双写、descriptor reuse、counter、lazy token、short span 运行 oracle。 |

## 3. 性能实施任务（现有 PCSH ABI 内）

以下排序是基于当前调用量和参考设计的初始优先级，最终按 P00 采样数据调整。

| ID / 优先级 | 现有代码及参考设计 | 实施目标与量化指标 |
|---|---|---|
| P00 / P0 基准与采样 | Runner `-Profile Performance`；`core/gpu_pass_profiler.h`；LARP `descriptor/host.rs::drawstat`、`cardzones.rs`、`submitzones.rs` | 先完成 release 与 profile 两轮固定场景采样；CPU ETW/WPA 或等价采样（录制线程、提交线程、驱动、锁/等待、内存 fault），GPU timestamp/pass 分布及覆盖率。记录每个阶段 exclusive/inclusive 时间、真正关键路径、各队列 gap、p50/p95/p99、帧数与实际工作量。避免 profiler 本身改变批次或吞吐，最终用 Release A/B。 |
| P01 / P0 持久化 Descriptor Binding Plan | `descriptors/descriptor_tables.cpp::tryFastReuseLeaseByMutationGen`、`descriptor_materialization.cpp`、`scarlett_descriptor_bridge.h`；LARP `draw.rs::table_lists/stage_lists/stand`、`descriptor/stage.rs` | 先增加 fast-reuse 失败原因计数（CBV、half view、epoch、pending raw、RO proof、range、lease 已退休），定位 mutGenReuse=0。以 heap identity + table range + mutation + resource backing generation + plan 为键共享解析结果；只更新变化 slot，分离稳定 SRV/UAV 元数据与 transient CBV；保留当前原生连续表 ABI、fence-retained lease、raw/half view 与 UAV publication。将命中前的 Token 全表读和 hash 移出热路径（必须有完整裸写捕获证明）。验收统计 alloc/release/tableSync/matDecode、fast reuse 命中与成本、descriptor bytes、GPU 完整读写结果。关联 R04/R06。 |
| P02 / P0 UMA 增量 ResourceAccess | `core/uma/uma_buffer_refresh{,_tables,_state}.cpp`、`SubmissionUmaPlan`、`CmdListBindingCache`；LARP `watch.rs::ask_once/ask_ahead`、`bufobj.rs`、`host.rs` | 不新增第二个 SubmissionUmaPlan。Descriptor/Pipeline Plan 生成只读资源访问摘要（resource identity、binding token、native/guest byte range、R/W、mapping/record generation），CommandList 仅登记新增/变化访问，提交前统一 merge、pin、dirty query/upload 与依赖。现有 per-list memo 仍需进入函数与多次 atomics；尽量在绑定入口跳过重复登记而非优化空跑函数。按区间/shard 代次失效，保留实际重映射、CPU 写、GPU producer、counter/shadow 与间接范围；不扩大未知范围的 skip。验收每帧 refresh/tableScans/actual upload、系统调用、锁和引用计数。关联 R01–R04/M06。 |
| P03 / P0 Submission/Retirement | `queue_exec_present.cpp`、`queue_async_sync.cpp`、`scarlett_command_submission.h`；LARP `list.rs::detach_parts`、`queue.rs::submit_cut`、`host.rs::execute_late/FlightTouch`（`0bc14e6`） | 扩展现有 QueueSubmissionPacket，统一拥有 immutable recording generation、native list、access summary、lease、等待/信号。避免队列准备时重复访问游戏 list、重复 vector 收集和全局锁；仅实际跨队列依赖时构建精细访问集合。立即释放 fence 完成且无需 replay 的 transient descriptor leases，与重型资源后台回收分开；对保留重播的列表维持合法寿命。仅在明确没有命令、barrier、query、同步或 deferred side effect 时跳过 empty native list（参考 `d964563`）。验收 Close/Reset/submit/CPU prepare/lock wait/retirement 和 held queue 时序。 |
| P04 / P0 Dispatch、Indirect 与 Barrier 批处理 | `core/d3d12_xs_cmdlist_binding.cpp`、`core/translated_gfx/translated_gfx_indirect.cpp`、`cmdlist_barriers_queries.cpp` | 按 PSO、root binding、resource epoch 与真实 hazard 分析当前 batch 拆分原因；分离参数变化与资源绑定变化；不要删除游戏要求的 Dispatch/Draw。优先复用已实现的 clamp batch、合并重复 barrier 及不必要的 list 切换，消除已完成且无其他依赖的 fence wait。注意现有 counters 中的 guest attempt、native chunk、clamp、UI workload 不同口径；按相同命令序列计数。 |
| P05 / P1 固定功能状态去重 | `core/d3d12_xs_cmdlist_graphics_state.cpp`；LARP `54bf91a` | 对 StencilRef、BlendFactor、Viewport、Scissor、DepthBounds 的相同状态跳过 native call；缓存 native List1 接口，明确 Reset/外部 SDK/内部 Pass clobber epoch。测量 native calls 减少、CPU time，回归状态恢复、边界输入及命令重播。与 P03 共用 native recording generation。 |
| P06 / P1 Copy/辅助队列重叠 | `uma_auxiliary_queue_wait.h`、`scarlett_sparse_buffer_pool.h`、`queue_exec_present.cpp`；LARP `0402057`、`73c684b` | 查证现有提交顺序是否已在上传后立即 Signal；仅对后续真正消费者队列等待最新依赖值。按连续物理区间合并 Copy 与 Tile maps，尽量让上传与 CPU 后续准备重叠；保留同队列 ordering、unmap 和真实跨队列读写。验收 Copy queue busy/gaps、Signal/Wait 次数、submit overlap、GPU 字节。关联 R07。 |
| P07 / P1 资源查找与热路径分配 | `scarlett_resource_registry.h`、UMA caches、descriptor pools、readback planner；LARP `9a11900`、`e81f3a0`、`fdb35be`、`3e6c00c` | 优先从 P00 排名前列的锁/查找/引用计数入手；缓存稳定范围身份、只读快速查询、TLS scratch 和区间 in-place merge；不照搬 Rust seqlock 到存在非原子 C++ data race 的实现。测量锁持有/竞争、heap alloc、AddRef/Release、PFN lookup 与 cache miss；ABA/remap 并发 oracle。 |
| P08 / P1 HWRT 与显存驻留 | `hwrt/scarlett_hwrt.cpp`、`srv_backing_uma_texture.cpp`、`scarlett_vram_budget.cpp`；LARP `cardmem.rs`、`residency.rs`、`mips.rs`、`ownedslab.rs`（`45ea36c`、`6308c71`） | 现有 AS slab/共享 scratch、kept texture 与四类预算先完成行为验证。按几何内容版本和更新标记区分真正 build/refit/reuse；避免重复 CPU decode 和 Remap，保留 TLAS 对 BLAS lease 引用及可见性。按实际工作集分层驻留，避免优先级导致 required resources 被回收。测量 GPU AS build/refit、decode、upload/detile/reclaim、physical vs logical bytes、budget 超额时间、P99。不可用降画质、关闭 RT 或空 TLAS 回退来冒充正确性或性能改善。 |

### 延后事项：Descriptor 索引 ABI

LARP `draw.rs::stage_lists` 与 `larp-shader/src/emit/shader.rs::SLOT_TABLES` 通过常驻 view slot + 32-bit 索引列表读取资源，属于较大的架构差异。完整迁移需要 PCSH/Victory lowering、Root Signature、cache fingerprint、raw/half view 等 ABI 同步，当前按用户要求延期。P01/P02 仅做现有 ABI 内优化，不把索引 ABI 迁移设为前置依赖。

## 4. 并行开发、模块边界和合入顺序

| 工作组 | 所有权 | 依赖 |
|---|---|---|
| A 正确性/诊断 | C01、C05，Runner/Present/FFX、故障采样 | 先锁定可复现基线，不修改 Shader；与 B 核对资源状态契约 |
| B 资源一致性 | C02–C04、C06，memory/proxy/registry/barriers/readback | 当前其他代理已在修改 Step 2c 后续 backing/UMA，先协调所有权；通过独立 GPU oracle 后合入 |
| C Descriptor | P01，descriptors/bridge | 与 D/E 先约定 access summary 与 invalidation；不并行修改同一个入口 |
| D UMA | P02，core/uma | 复用既有 SubmissionUmaPlan；与 C/B 约定身份/代次 |
| E Submission | P03/P04/P06，queue/recording | 等 B 契约，先制定 packet/lease 接口，与 C/D 共用 |
| F 局部热点 | P05/P07/P08 | 以 P00 确认热点，按文件划分；HWRT 生命周期与 B 协调 |
| G 验收 | P00、V01–V03、固定场景及测试门禁 | 主代理统一构建/部署；不和运行中游戏抢占 GPU/CPU |

建议顺序：保存 Step 2b 稳定基线并定位 Step 2c hang → C02–C06 逐项修复/验证 → P00 → C/D/E 共享接口设计 → P01/P02/P03 分阶段 A/B → P04–P08 按热点执行。P05 可在不与其他代理冲突时独立进行。每组单独 commit、可独立回退；不以测试重组替代正确性验证。遵守 AGENTS.md 中半物理核心构建限制、同版本预热和主代理统一部署规则。

## 5. 验收矩阵与数据产物

- 构建指纹：记录各仓库 SHA/dirty diff、DLL SHA-256、PCSH pack hash、PSO fingerprint、GPU/driver、分辨率、FSR/RT 配置及完整命令；不要仅比较文件名、产物大小或时间戳。
- 正确性：同场景 260–300 s 完整跑过转场和实际游戏段；零 device hung/removed、record/close fail、非预期 dispatch/drop、mandatory skip；准确 GPU readback、canaries、queue/fence、remap、partial write、explicit zero 和生命周期 oracle。黑屏、曝光、画面合成使用同镜头同分辨率原始资源、P0/P1/P2 比较，不把窗口采集失败当作场景黑屏。
- CPU/GPU 性能：Release 和 Performance 两种采样，分别测 warm PSO；固定输入/场景、同帧工作量，至少 3 次 A/B，报告中位数、P95/P99、GPU pass/关键路径、CPU 线程与队列等待、资源访问/分配/提交计数、峰值内存和 DXGI budget 超额时间。CPU 和 GPU 累计时间不可直接相加。
- 使用 Runner `-Profile Performance`（会设置 `PC_COMPAT_D3D12_PHASE_PROFILE=1`），GPU pass 采样使用 `PC_COMPAT_D3D12_GPU_PASS_PROFILE=1`。故障专项启用 `PC_COMPAT_D3D12_DRED=1` 和 `PC_COMPAT_D3D12_SYNC_DIAG=1`，保留诊断产物；诊断跑与 release benchmark 分开。先复核实际开关是否传入进程。
- 统一门禁沿用 `d3d12_xs/build.ps1 -Gate strict -RequireGpu -RequireXmem -RequireSdk` 的现有入口（主代理协调 SDK 路径、硬件及其他模块测试）。保存可复核 `CASE_RESULT`/`SUMMARY`、SDK ABI 与构建日志；重复运行的产物不得覆盖上一轮故障证据。
- 第一阶段目标（规划而非已测收益）：复现并消除 hang/黑屏，维持零录制失败；随后同工作量下降低 UMA refresh、动态 descriptor alloc 和 table scan，逐个验证是否带来帧时间收益；不承诺特定 FPS，不以减少调用计数、显存占用或代码行数单独判定完成。

## 6. 参考源码导航

本地项目根 `参考/larp/crates/larp-gpu/src/`：`poolheap.rs`、`barriers.rs`、`fsr.rs`、`draw.rs`、`descriptor/host.rs`、`descriptor/stage.rs`、`list.rs`、`queue.rs`、`host.rs`、`watch.rs`、`bufobj.rs`、`copyback/readbacks.rs`、`regions.rs`、`slotfree.rs`、`cardmem.rs`、`sparse.rs`。参考 commit：`365b248`、`0cf2a35`、`6e1c82a`、`590f3e7`、`d964563`、`54bf91a`、`0402057`、`0bc14e6`、`73c684b`、`9a11900`、`e81f3a0`、`fdb35be`、`3e6c00c`、`45ea36c`、`6308c71`。

本地 `参考/foxhound/crates/victory-gpu/src/`：`draw.rs`、`ambient.rs`、`host.rs`、`host/card_steps.rs`、`descriptor/host.rs`、`residency.rs`；`docs/bug-journal.md`、`docs/fork-ray-tracing.md`。参考 commit：`62c5d6c`、`de5ac0d`、`8e6b4c2`。仅参考宿主行为和正确性证据，不引入替代光照效果。

本计划完成状态由后续独立回归和实机证据更新；原冗余清理待办仍在 [REDUNDANCY_AUDIT_20261208.md](REDUNDANCY_AUDIT_20261208.md) 维护。
