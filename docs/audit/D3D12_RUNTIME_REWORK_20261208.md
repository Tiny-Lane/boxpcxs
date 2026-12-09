# D3D12 运行时正确性与性能改造计划

- 初版：2026-12-08 22:53（项目机器 UTC+08:00）。
- 初版基线：BoxPCXS `1b8f3e4` / 生产改动 `3137064`，另有正在开发的 Step 2c 后续工作区差异；ViceBox `b0a1097`；本地 LARP `9b3d8db`、Foxhound `5e44415`。
- 范围：D3D12、XMem backing/资源身份、Descriptor、UMA、Barrier、队列、readback、HWRT 宿主资源、Present/FSR 的运行时集成。**暂不修改游戏 Shader 转译器、现用 PCSH 绑定 ABI、Shader Pack 或游戏内容。** 内部 GPU 辅助 pass 的调整也须独立证明正确性；涉及 ABI 变化的长期方案留待单独批准。
- 状态：本文件为实施计划，所有新增任务默认 OPEN；“已有”指现行源码已具备的基础设施，不视为新任务完成。冗余删除、测试重组、历史兼容及全量门禁的既有 ID 仍由 [冗余审计](REDUNDANCY_AUDIT_20261208.md) 维护，本文件不重复编号这些工作。
- 许可：LARP 与 Foxhound 为 GPLv3 系列许可，BoxPCXS 为 Apache-2.0。仅参考行为契约、设计和公开接口，独立实现；不直接复制参考源码。参考工程均未执行本机同场景性能测试。

**当前验收分工（2026-12-09）**：性能和内存以确定性 Voxel Demo 衡量；真实游戏只验画面和运行正确性。两者均显式 FSR Off。历史性能基线与最近游戏运行结果见 §1 当前基线。


## 1. 当前基线与阻塞

### 2026-12-09 第二轮候选实机启动

候选 `d3d12_xs.dll`（`D735EC0E`）搭配两版 XMem 均在菜单预热时、约 20–21 秒内触发同一游戏断点（`0x80000003`，RVA `0x2219650`），3D 帧为 0。仅换回上一版 D3D12（`E32E4830`）即可通过预热并进入开场，370.015 秒按时结束，共 180 个 3D 帧。三组使用相同 Shader Pack 与同源存档和 PSO 快照。第二轮候选的实机渲染正确性与性能验收受启动回归阻塞。 [交叉对照与原始报告](D3D12_RESOURCE_LARP_AUDIT_20261209.md#第二轮候选实机启动回归)

### RGB9E5 启动修复与显示复验

- **启动修复已确认。** 相同的 1920×1080 RGB9E5 RT/UAV 查询，`D735EC0E` 返回宿主 FP16 足迹 17,694,720 字节，Scarlett 打包足迹为 8,388,608 字节。实机记录证明游戏池消费了返回值。修复 DLL `EF55EB5D` 根据标题格式提供足迹，119.2 秒进入开场，于 370.016 秒正常到时，共 200 个 3D 帧，录制失败与 Close 失败均为 0，未观察到设备移除。本轮启用曝光、几何和原生读回诊断，工作量与旧对照不同，帧时中位 1,026.89 ms 仅为该诊断运行的观测。 [旧 DLL ABI 复现](../../../vicebox/runner/build/larp_runtime_followup_20261209/packed-hdr-old-abi.log) · [修复后 ABI](../../../vicebox/runner/build/larp_runtime_followup_20261209/packed-hdr-fixed-abi.log) · [实机报告](../../../vicebox/runner/build/larp_runtime_followup_20261209/fixed-display/game/playtest_report.json)
- **显示仍存在明暗失稳。** 场景 174/175/176 囚服区域的 Off 输入预览，旧 D3D12 分别为 37.74/3.04/39.09，新版为 2.88/36.82/2.80。候选窗口区域基本稳定。相同的明暗分叉在 Off 输出和原生 Present 第 0 平面也可见。16 份已退休 `PS_CalculateExposure` RGBA32F 读回逐字节一致，两个 RTV 轮换写入 `(0.022097085, -5.5, -5.5, 0)`。175 号场景的 Off 回读 fence 42451，曝光写入 42453。证据将该帧分叉定位到 Off 输入已生成时，具体 HDR 生产者仍未定位。 [旧新实机对照](../../../vicebox/runner/build/larp_runtime_followup_20261209/fixed-display/paired-off-input-174-176.png) · [曝光与阶段记录](../../../vicebox/runner/build/larp_runtime_followup_20261209/fixed-display/display-capture-summary.json)
- **区分过场近白帧、黑边和几何。** 旧、新版的近白帧已分别出现在原生第 0 平面，采集帧序号分别为 21 与 25。该组样本无法比较白帧持续时间。新版 Present 第 2 平面的 640 宽预览左右各有 9 列黑边，匹配居中宽高比补偿。按实际横向缩放重采样第 0 平面后，174/175/176 的内部 RGB 平均绝对误差为 1.46/1.55/1.44。窗区斜线已在新版 Off 输入 173/174/176 出现，旧对照 97/99 同位置亦有。早期的有效 albedo 快照中未采到历史大三角拉伸，动态 mesh 索引仍缺回读。 [近白帧统计](../../../vicebox/runner/build/larp_runtime_followup_20261209/fixed-display/near-white-native-plane.json) · [几何绑定 112](../../../vicebox/runner/build/larp_runtime_followup_20261209/fixed-display/bindings-0112.txt) · [窗口比例原生像素回归](../../../vicebox/runner/build/larp_runtime_followup_20261209/strict-verified.log)
- **D24 UAV 色彩 twin 的 barrier 接口错配已修。** 显式统计 oracle 首次提交报告 Debug Layer ID 1350。depth/stencil 的 colour twin 创建于 Enhanced UAV layout，第一条 legacy 转换直接使用 UAV 状态。修复让这类 colour twin 以 legacy UAV 状态创建。普通 packed HDR twin 保留其创建路径。相同 oracle 的原生回写深度通过，Debug Layer 错误归零，仍测得内部回写混入统计。图形路径 IA/CS 为 3/64，pack 路径为 0/128，夹两次标题 draw 的路径为 9/64。Pipeline Statistics 保持开放，需保证跨列表 Resolve 与 predication 的语义。 [修复前 oracle](../../../vicebox/runner/build/larp_runtime_followup_20261209/pipeline-statistics-oracle.log) · [修复后 oracle](../../../vicebox/runner/build/larp_runtime_followup_20261209/pipeline-statistics-after-twin.log) · [严格门禁](../../../vicebox/runner/build/larp_runtime_followup_20261209/strict-depth-twin.log)
- **CopyMemory 顺序仍开放。** 独立草案验证入口覆盖纯 CPU 延期和双 native backing，但复核确认单侧 backing 与 CPU/GPU 混合字节范围存在旧值风险。主线保留原行为，草案留在 ViceBox 供后续补齐。 [隔离草案](../../../vicebox/runner/build/larp_runtime_followup_20261209/c03-copy-order-draft.patch)

窗区细线在新版场景 174/176 与旧 D3D12 场景 97/99 的 640×360 Off 输入上，对应 ROI 中各有 283/284 个暗像素逐像素重合。旧版 Present 7541、token 15079 的 Direct fence 39613/39616 已退休 D24S8 回读先于 HDR/Off 采样。线心 D24 深度中位 0.242339，两侧为 0，模板线心 0 或 8，两侧为 7。相邻 7542 在线区和两侧均为深度 0、模板 7。现存记录把异常界定到 fence 39613 或更早的深度/模板生产，欠缺能指认首次写入 Draw 的逐操作数据。 [有线帧原生深度与模板](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/game_control_prev_d3d12_20261209/pass/capture_f0097.txt) · [相邻帧](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/game_control_prev_d3d12_20261209/pass/capture_f0098.txt)

叠加 D24 legacy 初始化修复的 DLL `7BCC1F5E` 用同一 Shader Pack、存档及 PSO 种子再次实机验证。Compute 1,034/1,034、Graphics 1,323/1,323 完成，123.18 秒进 3D，370.015 秒按时结束。201 个 3D 帧的录制和 Close 错误为 0，未观察到设备移除。实机执行 370 次 depth blit、1,504 次 single-plane 和 185 次 stencil 回写，depth twin 失败为 0。3D Present 帧时中位数 937.42 ms，P95 2,547.69 ms。 [运行报告](../../../vicebox/runner/build/larp_runtime_followup_20261209/depth-twin-display/game/playtest_report.json) · [实际窗口截图](../../../vicebox/runner/build/larp_runtime_followup_20261209/depth-twin-display/game/shot3d_0097.png)

该轮仍复现两种显示问题。174/175/176 的囚服区域 Off 输入均值为 46.92/4.76/5.47，窗口均值为 121.50/120.16/120.16。175 已变暗但没有细线，176 的细线在 Direct fence 43700 的三份原生 D24 回读中均已存在，线心深度中位 0.24206866。43703 的线心模板从 0 变为 8，深度不变。实际出现细线的深度快照来自同 fence 批次的 list ID 191/g157、95/g103、137/g130。该轮遗漏了 Runner 的 trace 保留参数，默认退出清理删除了逐操作归档。后续定向运行显式启用 `PC_COMPAT_KEEP_TRACE=1`。 [有效深度回读](../../../vicebox/runner/build/larp_runtime_followup_20261209/depth-twin-display/depth-line-174-176.txt) · [Off 与曝光记录](../../../vicebox/runner/build/larp_runtime_followup_20261209/depth-twin-display/display-capture-summary.json) · [Runner 清理规则](../../../boxpcxs-runner/mapped/launch_mapped.ps1#L897)

### 角色材质与餐厅资源调度

- **角色脸颈材质。** 同一开场过场的旧 D3D12 对照中，橙衣角色的皮肤正常。新版 `7BCC1F5E` 的 `display-trace-retained` 从已捕获的 3D 序号 37 起，在窗口合成之前的 P0 就能看到规则图块。相同花纹跨室外和室内镜头持续。另一轮同 DLL 的相同过场中，异常图块图样不同。三轮运行使用相同 Shader Pack 和新 XMem。当前异常广角截图落在约 44–62 个 3D Present 的区间。现有逐 Draw 归档未覆盖出错的脸部，仍需将实际脸部 Draw、动态纹理索引、native SRV 和上传代次对齐。 [旧新 P0 对照](../../../vicebox/runner/build/larp_runtime_followup_20261209/face-p0-runtime-comparison.png) · [异常脸部窗口截图](../../../vicebox/runner/build/larp_runtime_followup_20261209/display-trace-retained/game/shot3d_0025.png)
- **餐厅细节晚出现。** 同一 DLL 的两轮开场在相同窗边构图分别显示细化的栏杆、窗格及植物，或只显示白灰粗块。异常轮在附近第 44–62 个 3D Present 中，几何预算 `card.geo` 从 968 MiB 增至 1100 MiB，已计数绘制跳过为 0，总体异步 copy/detile 待完成量在取样中最多 1。该计数没有标识具体模型或它的请求、上传、首绘制时间。按进入 3D 重对齐到相近尾构图，旧、新轮分别为 79.003 和 81.249 秒。需要用原生缓冲、VA/PFN、Copy 完成和真实 Mesh 绑定分辨请求时机、上传和 LOD 切换。 [细节缺失](../../../vicebox/runner/build/larp_runtime_followup_20261209/display-trace-retained/game/shot3d_0023.png) · [同 DLL 同机位细节出现](../../../vicebox/runner/build/larp_runtime_followup_20261209/depth-twin-display/game/shot3d_0032.png) · [资源时序](../../../vicebox/runner/build/larp_runtime_followup_20261209/display-trace-retained/game/telemetry_timeline.jsonl)
- **已修 deferred 纹理调度。** 带 L0 位图的恢复扫描原先只保留 `startWord >> 6`，丢失组内起点，低位持续补脏可消耗每次预算。现在从组内精确 word 起步，低位在回绕后才扫描。`deferred-texture-schedule-resume` 检验小预算下高位仍能推进，覆盖 deferred 和 no-access promotion。 [实现](../../d3d12_xs/descriptors/descriptor_pending_commit.cpp) · [Strict 318/318](../../../vicebox/runner/build/larp_runtime_followup_20261209/strict-resource-retry.log)
- **已修 CPU 镜像的旧 SRV 发布。** CPU 镜像 token 签名在 backing VA remap 时可保持不变。原路径解析 PendingRaw 后丢弃 `resolveStamp`，资源构建时若 remap，可在签名不变时把旧 SRV 写入原生槽。现保存解析 guard，在同一槽锁内核对后发布，guard 失效恢复待处理位。GPU 用例 `mirrored-deferred-texture-remap-guard` 保持失效期间原生槽的保护，核对重试后读到新纹理。 [镜像发布](../../d3d12_xs/descriptors/descriptor_pending_commit.cpp) · [专项 GPU 回归](../../../vicebox/runner/build/larp_runtime_followup_20261209/strict-resource-retry.log)

- 历史故障基线：R36 Step 2c 与手动运行出现 DXGI_ERROR_DEVICE_HUNG，DRED 未取得 breadcrumb/page fault。Step 2b 录制/关闭失败为 0，但近黑画面、曝光/光照、UAV fail 与 Device Hung 须分别验收，不得以零录制失败判定通过。
- 确定性 Demo 基线（FSR Off，uma-heavy-stress，960×540，60 帧 × 4 dispatches）：原生 PC 中位/P95 为 1.425/2.729 ms；BoxPCXS 冷启动 9.937/13.188 ms、热运行 10.187/13.777 ms；冷热终帧逐像素一致。仅为历史基线，不作收益结论。
- 最近游戏运行（verify_auditbatch_gameverify，Release，210 秒）：按时限结束（timeout_ok），无崩溃与设备移除，107 个 3D 帧，Compute/Graphics 预热 1034/1034 与 1319/1319，录制/关闭失败均为 0。室内闪烁与 Device Hung 仍未定位，不以本次运行关闭。
- 非关键兼容覆盖待核：GDKX ResolveSubresourceRegion（0x378）仍为明确不支持；Present 合成固定线性滤波，与 LARP 相同，非互为像素 oracle。只在查实标题需要时做合法子区域/滤镜图案验证。


### 2026-12-09 当前源码与确定性基线

- 审计快照为干净的 BoxPCXS `55c781b`。原始 Quick 296/296、Strict 300/300，均零失败、零跳过，后者显式要求 GPU、XMem 和 SDK。Demo 使用本地构建 D3D12 DLL `e9c3d192fe2b492e0702d0728ce2175cf1f9850f55d8ad916398e1e5df1dbc0c`，区别于上方游戏样本部署的 `b4faa44e…`。本轮未启动真实游戏。
- Voxel Demo 使用 RTX 4070 Laptop GPU，驱动 `32.0.16.2140`，XSS、FSR Off、960×540、`uma-heavy-stress`、60 帧 × 4 dispatches，计时 54 帧，`present=0`。PCSH SHA-256 为 `311ca46a90f88cce2f56e04dc9d53dce79b8ce4f885d8706f7bc5e08db7337b8`。每轮 Compute 1/1、Graphics 2/2 预热成功。Runner `c805b272d691` 为当时的在用工作树，报告标记 dirty。 [Release 明细](../../../xbox-voxel-demo-runner/results/audit_boxpcxs_55c781b_20261209/Release/20261209-145441-216/report.md) · [Performance 明细](../../../xbox-voxel-demo-runner/results/audit_boxpcxs_55c781b_20261209/Performance/20261209-145432-267/report.md)

| 运行 | 帧时中位/P95/P99（ms） | 录制/提交均值（ms） | Private Commit 采样峰值（MiB） |
| --- | ---: | ---: | ---: |
| Release PC | 1.528 / 3.032 / 3.079 | 0.913 / 0.846 | 93.1 |
| Release BoxPCXS 冷 | 10.727 / 14.172 / 14.335 | 7.916 / 3.234 | 512.2 |
| Release BoxPCXS 热 | 11.136 / 14.598 / 15.975 | 8.331 / 3.294 | 429.2 |
| Performance PC | 1.881 / 3.673 / 3.856 | 1.303 / 0.816 | 148.2 |
| Performance BoxPCXS 冷 | 11.151 / 15.146 / 15.792 | 8.538 / 3.208 | 514.0 |
| Performance BoxPCXS 热 | 11.217 / 14.467 / 15.807 | 8.397 / 3.280 | 421.4 |

每个 profile 的三路结构化验证全部通过，十类错误计数为零。标题侧 19,260 Draw、4,440 cluster dispatch、1,920 indirect 命令、380 lists、104,624 descriptor copies 一致，BoxPCXS 冷热各含 26 次 CPU UMA texture update、15,096 次 CPU UMA buffer update，原生 PC 两项为零。BoxPCXS 冷热终帧 518,400 像素完全一致；PC 与 BoxPCXS 各有 3,921 像素不同，其中仅 1 像素差值大于 10。PC 组做正确性和负载参照，两个 profile 各一轮，暂无候选 A/B 收益。两组记录均关闭 Present，不能覆盖 DXGI 合成、HDR、输出迁移或游戏室内灯光。 [对照报告](../../../xbox-voxel-demo-runner/results/audit_boxpcxs_55c781b_20261209/Release/20261209-145441-216/report.json)

### 活跃缺陷与兼容差异（未完成）

LARP 参考 `9b3d8db`。实机已见 Device Hung 和室内两相亮度，源码问题按各自触发条件与验收入口记录。C01–C06 是上层任务，下面的具体缺陷与同 ID 的工作包交叉引用。

表一为已追到触发条件的源码对照，并无相应游戏归因；表二显式标证据。小实验先用已有正向 CPU/真实 D3D12 oracle；性能与内存只用 FSR Off 例程，游戏只在确需画面/稳定性时进入。

| ID / 排查优先级 | 触发、代码与预期症状 | 最小独立验收 |
| --- | --- | --- |
| Q7 / P0 稀疏解绑与视图代次 | `RetireUnmappedRanges` 按 piece 的完整跨度相交退休；`descriptor_views.cpp::PurgeUnmappedNativeViews` 按首地址建立索引，再只探 `viewVa,1`。首地址仍可读而中间页撤销时，旧视图可能保留，`uma_budget_trim.cpp` 仍确认 purge 序列。LARP `pieces.rs::released/meeting` 按实际来源区间相交淘汰整个 piece，并推动关联宿主范围换代。 | 多页视图只撤中页，确认整个承载 piece 的旧 binding token/generation 在 CPU 侧失效；相邻不相交视图保持；新映射能正确再绑定，在途对象仍由 fence 保活。不提交已经撤页的视图。区别于只撤首地址的原 N1 用例。 |
| Occlusion / P1 内置深度同步 | `VTableBegin/EndQueryX` 直接挂原生 occlusion，D24S8 孪生深度同步的 `translated_depth_plane_blit.cpp` 在同录制中用 depth ALWAYS 画全屏三角形，会成为潜在查询样本。LARP `host.rs` 以 `query::outside` 给内部深度操作分段；[微软查询契约](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_query_type)区分普通计数与二值查询。先前 280 s 的查询 begin/end 各 4131、深度 blit 292 仅说明两类功能出现，不能证明同一查询内重叠；D24 数值等价也不验证计量。 | 合法 Begin→仅内部深度同步→End/Resolve，读回深度正确而 title 计数为 0；正常 title draw 的正对照 >0，并覆盖普通及二值。保持所有已累计的查询段，不用同一 slot 直接重开。 |
| H04a / P1 剩余混合纹理物理归属 | 64 MiB 父堆 + 40 MiB placed + 80 MiB 独立 committed 的两层问题须分开：预算决策错把 24 MiB 实际 free 算成 0 已单独修复，本行只保留总物理量、独立 committed 归类及 native 退役。总量估算仍有逻辑 120 MiB 而非理想 144 MiB 的例子，未以本次测试证明游戏差额。 | 以独立 committed 真原生 L0/Card/native lease 修正总口径，保留同一 `LiveSrvTextureBytes` 逻辑账，最后原生引用对称释放；不能把已验证的回收决策当作总量或驱逐验证。 |
| H04b / 余下的 staging 口径 | 普通 one-shot UPLOAD、PageDir 正常未入池的 UPLOAD/READBACK、普通 SmallReadback 现在已分别实机核对。老工件没有逐笔从账到资源的证据。 | 剩余在 BAR 路线、legacy weak budget 跨 budget teardown 的外部持有、和真实高压/竞争情况下的 scope；不得以普通小资源的 PASS 当已覆盖或证明触发现有画面。 |

**次级源码差异；Q3、Q4 与 HWRT Compaction 列为独立优化候选，不计确定缺陷。**

| ID | 确切范围与验证边界 |
| --- | --- |
| Q3 生产端发布点 | Box `WriteFrameMarkerX`/64 位入口只登记，`RecordBatchWrites` 将已提交值都系在整批 `completionFence/writebackPoint`；LARP `list.rs/host.rs` 在已知等待目标处结束该 producer part 并单独发布。不与 Q1 的消费者分段或 Q5 的宽度顺序混同；仅在证明目标被等待后用轻量 marker + 普通 suffix 核对，不全量拆批，不声明本次卡顿收益。 |
| Q4 跨队列保守等待 | `queue_async_sync.cpp` 的 last-writer hand-off 在换原生队列时等上一队末尾；LARP `host.rs` 可依据范围和 layout 选择。只能为完整证明互不相交的请求去掉等待；普通双队列独立 Copy 正确读回，重叠和未知范围仍保守。合入 P03/P06，不重复计数；不把原生 Compute=0 当作没有 guest Compute。 |
| R3 窗口宽高比 | `scarlett_present.cpp`/`scarlett_present_impl.cpp` 的满幅合成/传统 HWND Stretch 缺等比目标矩形；LARP `planes.rs`（`c0b9918`）按物理客户区居中。16:9 图在 1920×1200 为 1920×1080、上下各 60 px；加 16:9/宽屏/显式子矩形对照。按 [DXGI_SCALING 文档](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ne-dxgi1_2-dxgi_scaling) 单换枚举在 legacy HWND 不足。未查实本局出现。 |
| R4 显式跨家族 cast list | `CreateCommittedResource3` 对应 `0x3F8` 只用列表决定是否升同族 typeless，未保留该列表给视图解析；LARP `resource.rs` 保存并传实际允许格式。[微软格式列表](https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#format-list-casting)允许能力支持的合法同字节宽度解释。正例 RGBA8_UNORM→R16G16_UINT：原始 `01/02/03/04` 应读 `0x0201/0x0403`；以明确能力或合法回退验证。无当前标题实际非空列表的证据。 |
| HWRT Compaction / P2 | `scarlett_hwrt.cpp` 合法 COMPACT 实际已发，但按源 AS 容量分配目标 slab，未以已完成 compacted size 缩小占用；LARP `rt.rs::compacted_size` 有已就绪尺寸门控，缺值回退。优先用普通小 BLAS 录制合法构建/读取已完成 size 后，对照内容和 slab byte lease；不靠猜测尺寸或篡改地址。当前仅内存机会，不是缺 ray trace。 |

**新增独立台账**。以下各行尚待修复或尚有正向验证未完成；“源码”不是已复现游戏故障，“待证”不计作确定缺陷。

| ID / 证据 | 触发与影响 | 最小独立验收 |
| --- | --- | --- |
| C01 / 实机 | 旧 `711CCE3A…` 室内在 326.578 s 报应用 `DEVICE_HUNG`（DRED 未开）；新 `24A3C47A…` 的 DRED 轮无应用 trap，但时限退出异常且 Windows 单独证实 141。不能用 Present6712/7449 或最后队列进度指认为故障指令，不把 Windows 证据与旧 trap 等同。 | 保留既有原始工件；以后有明确诊断窗口时创建设备前开启 DRED，同路线/pack/FSR Off 观察自然复现，不人为制造挂起、不把时限内没发生当作修复。 |
| C05-Indoor / 实机 | 旧固定视角真 Present6701–6711 灯芯按奇偶明灭；新原生 ordinal184/187 的灯光差异已见于 P0，最终合成不是两帧差异的首次产生阶段。原生 GI/曝光与 Off bypass 之间仍未定位。同场设备移除是独立事件。 | 同镜头逐真实 Present 采相邻明暗、真实 A/B 资源、producer/Copy/fence 及 Off 前后和 P0/P1/P2；先定首个错误阶段，再选修复。详见上文静止灯光事件。 |
| C04-NeutralGraySignal / 源码 | `srv_backing_upload.cpp` 的 NeutralGray 填充与重叠 mip Copy 共用同一 ring。两条都先提交 Execute 后发 `Signal`；当前失败分支已把槽与源/目标引用标为在途。剩余问题在补发 Signal、确认完成与安全交接，见 C04-UploadRetire。 | 区分未提交、已提交有完成点、已提交未确认完成；同时覆盖 owner Release、析构、设备重绑及 idle。现 `ResetLocked` 可等待尝试但未成功的 marker 后仍释放，idle 在首次未发布成功 marker 时也可提前返回。需要同一 queue/fence/代次的已排入并实际完成标记；超时、设备移除或未知值不当完成。允许恢复验证时先做独立状态机，再做正常填充、overlap、退役及像素读回，不制造原生 Signal 错误。 |
| C06-TexState / 源码 | `MappedTextureReadbackHub` 对普通 UAV-only、原生 UAV 状态未衰减的 DEFAULT 纹理固定发 COMMON↔COPY_SOURCE；LARP `copyback.rs` 取真实 layout。旧 1×1 统计无法证明这是当前曝光。 | CPU planner 核对真实 UAV 前后态，未跟踪与 split 延后；修后只提交合法的状态转换和小纹理回读，再查正常 UAV 使用。 |
| C03-PredLatch / 源码 | `VTableResolveQueryDataX` 为了 CPU 镜像临时清谓词再按原地址重设；同一槽后来改写后能重新取得新值，但 [D3D12 谓词](https://learn.microsoft.com/en-us/windows/win32/direct3d12/predication)应保持游戏显式设置时锁存值。旧游戏遥测 `pred(set=0)`。 | 两次正常结束的 query 在同一合法槽写不同结果；只由 title 显式设一次 predicate，另验内部镜像不改变后续正常图块及 readback。 |
| L6-OffDescriptors / 源码 | `ffx_xbox_runtime.cpp` 的 FSR Off 宿主双线性每 context 64 组可见 SRV/UAV，按取模重复写，未按实际 fence 选择；CPU 锁不保护 GPU 在途，[D3D12 descriptor 表](https://learn.microsoft.com/en-us/windows/win32/direct3d12/advanced-use-of-descriptor-tables) 要求保持。总旁路 178 次不证明同 context 的旧项还在途，更不直接解释两相。 | 先用生产分配器元数据断言在途 slot 不覆写；改后用正常合适输入回读，不能在原生 GPU 提交故意非法覆写。 |
| P11-OutputRefresh / 源码 | 相同尺寸/格式的窗口移至另一显示器或系统 HDR 变更，`DetermineDesiredSwapchainColorSpace` / output support 缓存依赖 swapchain 重建/resize 刷新。SDR 缓存还可能使 FP16 提前降为 8-bit。 | 未来用有能力测试机同窗口同尺寸、已控制的显示器能力切换，预期不 resize 也更新 HDR 选择；这次未更改用户 Windows 设置。 |
| P14-HdrWhite / 源码 | HDR10 手动合成 SDR UI 的 `kSdrWhiteNits` 固定 200；[Microsoft 的 reference white](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range#match-your-apps-reference-white-to-the-os-sdr-reference-white-level)允许跟随系统或应用提供用户值，LARP `hdr.rs/planes.rs` 有独立配置。差的是 UI 的绝对亮度，不是 HDR color-space 缓存或 Studio levels。 | 外部合规测试 fixture 分别注入两种已知 SDR 白参考，黑 HDR 底的白 SDR 覆盖应输出相应 PQ 值；不改用户现实屏幕/设置。 |
| OBS-BarrierTraceRegistration / 源码 | `d3d12_xs_exports.cpp` 在包装设备/原生接口分流前，每次在 `PC_COMPAT_D3D12_TRACE_BARRIER_ORIGIN` 且 InfoQueue1 可用时注册回调，成功 cookie 未保留。[同适配器可复用原生设备](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-d3d12createdevice)，[多个 InfoQueue 回调依次执行](https://devblogs.microsoft.com/directx/d3d12-debug-layer-message-callback/)。重复注册可使同一消息多占采样额度，不是 barrier 执行错误。 | 按原生设备身份绑定注册与回收，覆盖两条返回路径，不以进程 once 或只比 LUID 代替所有权。以后用同设备两次正常创建和受控 InfoQueue 应用消息验单次采样；不影响其他注册。 |
| PROBE-Small / 诊断缺口 | 专项 pass probe 过滤小于 320×180、非 depth 多层/3D，未纳入部分 D24、原生 RGB9E5/R32_UINT。加 pass hash 无法读 1×1 曝光与 3D GI，不把缺采当 0。普通非数组颜色 RTV mip0/1 的 GPU 像素验收已单列，不扩张到这些形状。 | 共享已存在的小 footprint/合法深度 plane 读法，单次定向事件序号、资源代次、格式 metadata 和实际数值齐才报告；不扩展全量扫描。 |
| P13-EncodedAlpha / 待证 | 对编码域预乘的 SDR 上层，当前先解码预乘 RGB 再合成；白底+半透明白色在某些输入契约应仍是白，实际公式约 220/255。GDK Present 标志未明确 alpha 域，目前不足以判标题的实际约定。 | 先核 title plane 1 格式/alpha，再用已声明编码预乘与线性预乘两对照；不计为本局实证或把 HDR 负值条目重复计数。 |

**诊断边界（不计新增问题）**：旧室内每 12 帧的原生采样只有一相；新版已有构图匹配的两种 P0 亮度，但采集序号 184/187 不相邻，不代表标题原生 A/B 或 GI/曝光已捕获。用实际写入资源和已完成的 Copy fence 归因，不以汇总曝光形状补缺。历史 B3 DRED 正向对照只证明当时另一版 DLL 能取得采样，当前工作区已无该原始报告。R8 的已验 demand 刷新已转出；早先同帧裸 CPU store 后的 descriptor cache-only 仍读红，不等于送了真实 dirty 再失效；仅保留待核其正式合同。


### 源码复核与待闭环验证

| ID / 优先级 | 当前源码证据 | 验收边界 |
| --- | --- | --- |
| C09-HwrtOwner / P1 | `core/d3d12_xs_device.cpp:379` 在单个 wrapper 最后 Release 时拆 device fast state；`core/device/device_fast_state.cpp:786–796` 按原生设备地址清理。D3D12 同适配器返回同一设备；`hwrt/scarlett_hwrt.cpp:1406–1415,2322–2332` 匹配原生设备即清 `asMap_`，未检查还存活的 wrapper。后续合法 TLAS 绑定走 `ResolveTlas:1774–1804` 的空 TLAS fallback，已提交 list 的引用不能恢复新录制查找。 | 两个 wrapper 共享同一原生设备，先释放一个，另一个相同 TLAS 仍正确命中。最后持有者退出后再回收；保持在途队列/AS 引用。关联 P08，先测此行为再决定共享 session 的归属。 |
| C04-UploadRetire / P0 | `srv_backing_upload.cpp:1144–1151` 的等待函数忽略 event 等待结果；`ResetLocked` 二次 Signal 仍失败时释放槽。Copy/Detile 首次 Signal 保活已通过 `uma-copy-partial-completion`，注入没有覆盖第二次失败。mip overlap `TryUpgradeClampedTexture` 将 post-Execute 失败与未排队 `S_FALSE` 都导向全量上传，需区分仍会写新纹理的队列工作。 | 保留已在途但未确认的资源，使用可控状态机核对第二次 Signal 失败、timeout、设备移除和全量回退队列间的顺序，分别验证 NeutralGray 与 mip overlap。 |
| GPU oracle R66/R67 / 验收 | 默认与 all 选择排除四个 case。R66 nominal 和跨 XMem 直接 PASS；非对齐 oracle 的错误字面量经隔离副本验证为 `01025A04`，此外 `uma_buffer_refresh.cpp:3667–3687` 明确要求整页 GPU-owned 的 projected buffer 有真实 dirty 事件。R67 的普通 WB 与 RO 分段已跑通；原 fixture 用 `VirtualProtect` 将已 commit 的 WB 转 WC，实查仍为 `PAGE_READWRITE`。 | 修订后显式运行 R66 extremes 和 R67，两个用例 PASS。前者覆盖五个形状，包括无通知保留 GPU 内容、真实 dirty 通知只取回一个 DWORD。后者验证相邻 placeholder 的真实 `0x4/0x404` 和其余七种形状；XMemCompat 分类及 VirtualQuery API 失败注入留作独立边界。 |
| GPU oracle R64 / 验收 | `mip-overlap-copy` 已实际通过 shrink、array、volume 入口和 resolver `S_FALSE` 回退。可共用的 `tests/fixtures/buffer_readback_fixture.h` 对 3D 仍只遍历 row/x，未比较 footprint 的非零 Z，不能以用例输出替代该覆盖。 | 每个 Z 层独立标记，补 array+shrink 和恒等两条。继续保留粗层像素、非重叠区 canary 及源/目标退役。 |

### 本轮修复验收

- Q5 的 32/64 位 deferred writes 共用带宽度的录制序列。提交退休先执行 GPU 读回回调，再按序发布写入，最后更新 CPU 可见性 fence。`ordered_mixed_deferred_writes` 与 `descriptor_pressure_drain_retirement` 通过，覆盖两种覆盖顺序、同步/异步和回调失败。完成线程创建失败的分支仅做了源码复核。
- CPU completion 的 TLS 快查先验证地址严格小于区间末端，再检查完整 8 字节。外部 `VirtualProtect`、remap 和 RO guard 实际流程 `c06-concurrent-remap-and-virtual-protect` 通过。XMem COMMIT 页的底层读写权限和完成线程同 TLS 缓存的交叉场景仍归 C06。
- 修订后的完整 Strict 为 301/301，四个 R66/R67 定向用例加 C06 为 5/5。补充跑 60 帧 FSR Off Demo，省略磁盘 PSO 目录和配置路径，结构化十类错误为零，终帧摘要与基线一致，运行目录未生成 PSO/config 文件。此次样本用于功能与落点验证。 [严格门禁](../../../vicebox/runner/build/boxpcxs_audit_finish_20261209/strict.log) · [定向回归](../../../vicebox/runner/build/boxpcxs_audit_finish_20261209/targeted.log) · [无盘运行](../../../vicebox/runner/build/boxpcxs_audit_finish_20261209/memory-only/host/result.json)

#### 2026-12-09 渲染收尾回归

完整 Strict **305/305**，GPU、XMem 和 SDK 均为必需，零失败、跳过或阻塞。D3D12 DLL 的静态导入仍为 USER32 与 KERNEL32。独立 FFX shim、原生 Pass Probe 和 11 个解析器测试通过。 [Strict](../../../vicebox/runner/build/render_rework_20261209/strict-verified.log) · [FFX](../../../vicebox/runner/build/render_rework_20261209/candidate-ffx.log) · [原生采集](../../../vicebox/runner/build/render_rework_20261209/test_pass_probe_rtv_mip_gpu.log)

| 状态 | 已修行为与独立验证 |
| --- | --- |
| 已修 Q7 | 描述符及录制表保留真实稀疏后备区间和退休标记。中页撤销后拒绝旧录制重放，在途由原 fence 保活。`q7-sparse-backing-middle-page-unmap` 覆盖真实 XMem 映射、相邻视图和重绑。 |
| 已修 C03 | CPU 查询镜像使用独立原生 Resolve，两个 Discard 入口保留原锁存谓词。谓词切换结束可追加的间接参数准备批次。`projected-query` 和 `predicated_indirect_clamp_gpu` 验证后续原生命令与新旧谓词。 |
| 已修 Occlusion | 活动遮挡查询期间通过 compute 打包与整 plane 复制回写 D24，保留 stencil。两次真实全屏标题绘制夹在回写两侧仍给出普通/二值 512/1。仅内部回写给出 0/0。Pipeline statistics 的内部工作计量单独待查。 |
| 已修 C04 | NeutralGray、mip overlap、Copy Ahead 与 Detile 的退役等待真实尾 fence。补发失败、未完成及超时保留 GPU 所用对象。已确认提交的 overlap 不触发可能竞争的全量写入。`uma-copy-partial-completion` 与 `mip-overlap-copy` 通过。 |
| 已修 C06 | 按已确认纹理状态录制和恢复回读，提交后消费读回版本。Timestamp 提交保留状态衰减所需的列表组边界。显式 UAV、3D 与延后重试的 GPU 用例通过；外部不透明命令和 split 时间点的全链路覆盖仍有空间。 |
| 已修 C09 / PSO | 同原生设备共享 HWRT 与 PSO 编译/预热状态，最后包装器退出才清理。两个实际包装器间的 TLAS/BLAS 与 PSO 回归通过，菜单测试覆盖旧通知和并发 Arm/Disarm。 |
| 已修 L6 | FSR Off shader-visible descriptor pair 随录制与每次队列提交保活。66 次 GPU 派发含直写、scratch、context 先销毁与闭合列表重放。raw 客户端保留资源到完成，配对描述符至 context 销毁。 |
| 已修 P11/P14、F1 HDR10、Studio G22 | 输出能力/白电平 CPU 对照通过。原生 D3D12 像素回归覆盖 F1 线性光域 PQ 混合和 Studio RGB 两层独立展开。物理 HDR 跨屏仍未验收。HDR10 可见 F1 增加一次复制和一次合成，4K 临时资源约 95 MiB，随 fence 退休。 |
| 已接入 PROBE-Small | 原生测试逐字节验证 1×1、RGB9E5、D24/S8、R32_UINT 数组层和 3D 切片，真实游戏按提交与 fence 归因。当前已确认的 R32_FLOAT 小 UAV 样本来自 HiZ，曝光生产者仍待捕获。 |

确定性 Release Voxel Demo 使用同一 PCSH Pack，XSS/FSR Off，960×540，60 帧 × 4 dispatches。PC、冷、热三个运行全部通过，19,260 Draw、4,440 cluster dispatch、1,920 indirect 均一致。BoxPCXS 冷热帧时中位数为 9.769/9.605 ms，P95 为 13.277/13.319 ms。各自终帧 518,400 像素一致，PC 对照的差异仍为 3,921 像素，其中 1 像素误差超过 10。单轮样本用于功能回归，不将帧时差归因给某项补丁。 [Demo 报告](../../../vicebox/runner/build/render_rework_20261209/deterministic-demo/20261209-183001-203/report.md)

### 2026-12-09 清理复验后启动的正确性修复

#### 冻结基线的连续实机帧与 DRED

- 基线使用 BoxPCXS `96845d8`，XSS、FSR Off、原有 Shader Pack 和私有运行目录。Compute 1,034/1,034 和 Graphics 1,322/1,322 均命中缓存，菜单门禁在 84.3 秒放行。配置、DLL 和 Shader Pack 的指纹见基线清单。 [启动清单](../../../vicebox/runner/build/render_rework_20261209/baseline-manifest.json) · [预热与报告](../../../vicebox/runner/build/render_rework_20261209/baseline-runner.log)
- 固定构图的真实 Present 7433–7436（场景序号 110–113）复现室内暗、亮、暗、亮。640×360 预览按左侧室内墙采样，P0 亮度均值依次为 **18.919、71.145、15.998、68.923**，同一画面窗外参考区域为 209.961、208.711、211.431、210.362。P1 对应区域 RGB 为零，P2 均值与 P0 相同。 [连续帧与 fence 记录](../../../vicebox/runner/build/render_rework_20261209/baseline-pass/capture_f0110.txt) · [区域统计](../../../vicebox/runner/build/render_rework_20261209/baseline-roi.csv)
- 同一室内墙在场景 110/111 的 Off 输入为 8.377/59.167，输出为 8.372/59.168。两帧的输入资源相同（`0x8207127cb0`，subresource 0），同一 Direct 队列分别在 fence 39578、39607 提交对应读回并确认完成。场景 112 的两次外部派发有不同提交标记，按 frame token 匹配后只比较属于本帧的读回。场景 111→112 的同区域 G-buffer 颜色基本稳定，两个亮度相位最迟在 Off 缩放输入处已经形成。后续以候选版选择按状态可安全回读的小型 UAV 和 HDR producer，区分暗部光照、曝光和复用资源的写入顺序。 [场景 110](../../../vicebox/runner/build/render_rework_20261209/baseline-pass/pass_probe_f0110.txt) · [场景 111](../../../vicebox/runner/build/render_rework_20261209/baseline-pass/pass_probe_f0111.txt) · [场景 112](../../../vicebox/runner/build/render_rework_20261209/baseline-pass/pass_probe_f0112.txt) · [阶段对照图](../../../vicebox/runner/build/render_rework_20261209/baseline-stage-contact.png)
- 本轮同时复现 `DXGI_ERROR_DEVICE_HUNG`。应用首次报错时已提交 7,439 次 Present、116 个 3D 帧。DRED 标记 Direct 队列 `0x800147F520` 上列表 `0x82499002B0` 尚未完成，`lastVal=1896` 对应附近的 `ExecuteIndirect`。提交史匹配该列表的录制代次 152、提交 24907 和 fence 39759。DRED 无 page-fault VA，Windows 同一故障周期记 LiveKernelEvent 141。下一轮保留同步二进制 trace，继续按列表代次及资源事件匹配到具体间接参数和生产者。 [设备报错](../../../vicebox/runner/build/render_rework_20261209/baseline-game/telemetry.txt.device_fail.txt) · [DRED](../../../vicebox/runner/build/render_rework_20261209/baseline-game/telemetry.txt.dred.txt) · [Windows 事件](../../../vicebox/runner/build/render_rework_20261209/baseline-windows-events.txt)

#### 同 Shader Pack 的候选游戏复验

- 候选 D3D12 DLL `D20B91D8…`、FFX loader `7DB5472D…` 使用相同 Shader Pack、XSS 和 FSR Off，Compute/Graphics 独立完成预热。370.016 秒结束，`timeout_ok`，计时 118 个 3D 帧，321,695 次 G-buffer draw，录制与关闭失败各 0，未报应用设备移除。冻结版为 116 个 3D 帧和 272,302 次 G-buffer draw，镜头与输入执行时间有差异。本轮无挂起是一次复验结果，C01 继续开放。 [候选指纹](../../../vicebox/runner/build/render_rework_20261209/candidate-fingerprint.json) · [候选报告](../../../vicebox/runner/build/render_rework_20261209/candidate-game/playtest_report.json) · [候选同步环](../../../vicebox/runner/build/render_rework_20261209/candidate-game/telemetry.txt.sync.bin)
- 候选在场景 111–113（真实 Present 7535–7537）仍复现同镜头室内暗、亮、暗。右侧墙/柜的 640×360 预览区域 `(478,128)–(610,227)`，Off 输入 9.89/30.60/9.82，Off 输出 9.91/30.70/9.84，P0 和 P2 区域均值均为 39.23/68.49/32.28。三帧外部输入输出均通过按提交标记和 fence 的严格配对。计算 probe 保存 16 个原始小纹理或 3D 切片，14 个通过同 Present、同队列配对。其余两个来自另一条队列，保留提交身份以查生产依赖。C05 下一步定位先于 Off 的 HDR 列表及其真实读入资源。 [候选场景 111](../../../vicebox/runner/build/render_rework_20261209/candidate-pass/pass_probe_f0111.txt) · [候选场景 112](../../../vicebox/runner/build/render_rework_20261209/candidate-pass/pass_probe_f0112.txt) · [候选场景 113](../../../vicebox/runner/build/render_rework_20261209/candidate-pass/pass_probe_f0113.txt)

#### 最终候选的固定镜头跟踪

- 最终候选 `CC1C45AC…` 以独立配置、存档和 PSO 路径运行。固定脚本在进入 3D 后只发送 CLEAR，不移动相机。1,034 个 Compute 和 1,324 个 Graphics 目标已预热。运行保留了 97/98、110/111 的四份未截断 G-buffer 同步归档。 [运行清单](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/runner-manifest.json) · [硬件报告](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/game/playtest_report.json)
- **C05 室内光照分叉**。真实 Present 7727/7728 窗框对齐到 0.6 像素以内。对同一 Albedo 和 D24 原生资源，左墙预览均值 169.509/169.575 和 12.033/12.033，Off 输入由 43.679 跳至 9.156，窗外由 213.755 至 213.778。Off 输出保持两相，P0/P2 对应像素一致。归档中的 `PS_CalculateExposure` 写入晚于同帧的 Off，并交替写两个曝光 RTV。已匹配的 1×1 FP16 UAV 来自 `CS_AutofocusSceneDepthScanFinalReduction`。历史曝光由此前 RTV 写入及实际消费决定，该证据仍待拼合。 [同镜头阶段图](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/fixed-lighting-stages.png) · [像素统计](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/fixed-lighting-roi.csv) · [GPU 提交关系](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/lighting-producer-join.txt)
- **囚服网格拉伸**。相邻帧 7704/7705 可见大三角从角色模型伸出，异常已出现在 G-buffer。另一次复现 Present 7714 的三次已退休快照，在同一 1280×720 区域各有 6,955 个橙色像素，对应原始深度有效。最早捕获异常的 Direct 提交为 fence 40563（原生列表录制代次 83，批次索引 13）。Present 7727/7728 在同区域均为 0，仍有独立的灯光明暗变化。可确认前序有角色蒙皮写入，仍需按实际顶点输入的资源和字节区间与异常 Draw 匹配。 [G-buffer 对照](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/geometry-gbuffer-contacts.png) · [原始像素统计](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/geometry-gbuffer-roi.csv) · [原生提交](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/pass/capture_f0097.txt)
- **C01 再次复现**。应用在 177 个 3D 帧、7,794 次 Present 后报告 `DEVICE_HUNG`。新旧 DRED 下一未完成位置均为本列表 468 次 `ExecuteIndirect` 的第 2 条，附近 12 个命令类型顺序一致。新同步环唯一匹配录制代次 209 和 Direct fence 42924，实际 shader 为 `meshlet_culling:CS_BatchCullPreSkinnedMeshlets_Prev_b589f3cd_Wrapped`（SHA 前缀 `c7ce1dcb651e945a`）。真实签名执行 1 条 12 字节 Dispatch 记录，读取 clamp scratch 偏移 0xC，来自原参数缓冲偏移 0x1A45960，追加到同一 clamp 批次。该进程较早 5 个同样的 shader、签名、scratch 偏移和追加方式已完成，其源字节区间不同。两个 DRED 均无 fault VA。参数原值与前序实际写入仍需因果匹配。 [固定镜头 DRED](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/game/telemetry.txt.dred.txt) · [原生同步环](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/game/telemetry.txt.sync.bin)
- **C01 旁路审查发现的独立 Dispatch 合约缺口**。`translated_indirect_shader.h` 接受 65,536 到 1,048,576 的 X 轴组数，普通宿主 Dispatch 的 SDK 合约每轴上限为 65,535。现有宽轴回归覆盖的是 payload 转换，保留宽轴工作量还需定义宿主拆分及组索引方案。已定位的故障 shader 只使用 `GroupId.x`，其 dynamic view 的有效读取范围还取决于 metadata 偏移与视图长度。本次故障参数的三个 DWORD 未回读，两个上限待以实际数据核对。 [间接参数转换](../../d3d12_xs/translated/translated_indirect_shader.h#L175) · [故障 shader DXIL](../../../vicebox/runner/build/render_rework_20261209/indoor-fixed/c01-cull-second.dump.txt)
- **定向产物**。`PC_COMPAT_D3D12_PASS_PROBE_EXPOSURE=1` 配合现有 Pass Probe 选帧采集 `PS_CalculateExposure` 的实际 1×1 RTV 和原生 writer 标识，GPU 夹具验证非零 mip、原始浮点值及错哈希拒绝。`PC_COMPAT_D3D12_CAPTURE_GEOMETRY_BINDINGS=1` 配合 G-buffer 选帧，关联已发布几何 SRV 与已知蒙皮写入范围，按真实 native identity、GPU VA、范围重叠和提交顺序判定，标记 GPU 动态索引的覆盖缺口。该绑定诊断只增加选中帧的 CPU trace。新版 Strict 仍为 305/305。 [Strict](../../../vicebox/runner/build/render_rework_20261209/producer-strict.log) · [几何解析器自测](../../../vicebox/runner/build/render_rework_20261209/probe-geometry-parser.log)

同一次 Release Demo 配对补测使用冻结 DLL `DB6DE4F2…` 和最终 DLL `CC1C45AC…`，Shader Pack 和实际工作量一致，所有结构化校验通过且四个 BoxPCXS 终帧摘要相同。冻结→最终冷跑中位/P95 为 9.434/12.300→9.493/12.481 ms，热跑为 9.818/13.058→9.496/12.338 ms。采样 Private Commit 冷跑 512.2→517.1 MiB，热跑 433.4→424.6 MiB。以上为单轮成对样本。 [冻结 Demo 报告](../../../vicebox/runner/build/render_rework_20261209/matched-demo/baseline/20261209-184124-158/report.md) · [最终 Demo 报告](../../../vicebox/runner/build/render_rework_20261209/matched-demo/final/20261209-184131-886/report.md)

- C08 `ResolveSubresourceX`。同一 Scarlett vtable 用例在 `2056a1b` 旧 DLL 上证实异族 host 格式使 `Close` 返回 `S_OK`，录制没有完成 resolve。现用 `RecordFailure` 锁存并在 `Close` 返回 `DXGI_ERROR_UNSUPPORTED`，失败 list 不提交。同族 4× MSAA resolve 提交并逐像素读回，定向用例通过且 Debug Layer 零错误。RGB9E5 格式代换与 GDKX `ResolveSubresourceRegion` 仍按各自契约独立验收。 [旧 DLL 对照](../../../vicebox/runner/build/verify_boxpcxs_cleanup_2056a1b/c08-pre-fix-control.log) · [修复后定向验收](../../../vicebox/runner/build/verify_boxpcxs_cleanup_2056a1b/c08-targeted.log) · [修复后严格门禁](../../../vicebox/runner/build/verify_boxpcxs_cleanup_2056a1b/c08-strict.log)

## 2. 正确性任务（先于激进性能改动）

| ID / 优先级 | 修改范围与参考 | 实施和验收 |
|---|---|---|
| C01 / P0 Device Hung | `core/queue_state/queue_exec_present.cpp`、DRED、`scarlett_sync_diagnostics.h`；参考 LARP `host.rs`、`barriers.rs`、`tdr.rs` | 保留稳定基线与新 DLL 的版本/pack/driver/环境指纹；开启 DRED、提交历史和必要同步事件，捕获 Direct/Compute/Copy 的 last submitted/completed fence、native list/PSO/资源/Barrier 位置。用相同场景分步 A/B（先隔离 Step 2c 改动，避免混合变量）；获得可复现故障和具体生产者/消费者。修复后在同一路线跑过 326.578 s 的已记录故障点，完成至少 360 s 的故障验收，零 Device Hung/Removed、零强制超时退出异常。 |
| C02 / P0 Alias / PFN / backing | `scarlett_alias_pool_heap.h`、`scarlett_resource_proxy.h`、`core/d3d12_xs_device_resources.cpp`、`cmdlist_side_state.cpp`、WritableBufferFamily；LARP `poolheap.rs` / `regions.rs` / `shadow.rs` | 复用现有资源身份、PFN mapping lease、拓扑 generation 与 GPU 写入 tracker，明确 reservation、Xbox PFN、Host heap+offset、binding token、owner epoch 是不同概念。仅在同字节映射或已证明 discard/clear/别名切换契约时跳过复制；VA 不相交、同 heap 或同 reservation 单独不足以证明生命周期互斥。当前 Step 2c GPU alias buffer 已接到 1:1 PFN tiled family；保留现有实现并验收真实同 VA reservation 重建和在途 lease。验收：同 PFN 双 VA、同 VA 部分重叠、跨 pool、独立 fallback、映射重建、旧 command list 在飞行中、真实 GPU 双向写读、canary 和资源退役；零 untracked-writer，且不以删除必要 copy 达成指标。对应 R05/M01/M06。 |
| C03 / P0 Barrier 与外部 Pass | `core/cmdlist/cmdlist_barriers_queries.cpp`、`core/cmdlist/cmdlist_side_state.cpp`；LARP `barriers.rs::side`，提交 `365b248`；Foxhound `62c5d6c` | 审计 Xbox Enhanced Barrier、split、discard、UAV、Depth Twin 和 native 状态。规范化非法 sync/access 组合，SYNC_ALL 单独，SYNC_NONE 与 NO_ACCESS 配对时保留，split 语义另处理；统一内部 Pass 前后 layout/access/ownership 追踪，按真实宿主状态发射 Legacy/Enhanced Barrier，保留 ABI 与硬件 fallback。新增 Debug Layer + GPU readback 回归（RT/DS/UAV、alias、copy、split、external state clobber）；禁用无证据的全局 barrier 删除。 |
| C04 / P0 Sparse 与跨队列 | `scarlett_sparse_buffer_pool.h`、`srv_backing_decode.cpp`、`uma_auxiliary_queue_wait.h`、`queue_async_sync.cpp`；LARP `host.rs::tiles_send`（`0cf2a35`）、`queue.rs`（`6e1c82a`） | 核对待 Copy、正在飞行 Graphics/Compute、Map/Unmap 和 PFN 重用之间的 fence；当前 copy queue 批处理先 unmap 再 map 再 copy，需要证明待 copy 源/目标仍有效。使用精确 resource/range lease，按队列完成值退休；已有 HeldQueueOp 的 ComPtr fence 保活须保留，不重复添加。回归：copy producer 跨 queue、未提交 copy、即刻重映射、allocator/list Reset、queue held signal/wait。 |
| C05 / P0 黑屏、景深与合成（FSR Off） | `scarlett_present.cpp`、texture/view reconciliation、现有 pass probe；LARP `dof.rs`、`passrec.rs`、`planes.rs`、`hdr.rs` | 固定暂停前镜头，逐 pass 采样原始 depth/stencil 与 twin、HDR/曝光、autofocus 和景深 composite、tone mapping、P0/P1/P2；记录格式、subresource、写入归属与状态。验证外部 pass 状态恢复与 reversed/infinite depth，不关闭景深掩盖失效，不以替代 ambient floor 修图；游戏全程 FSR Off，不做 SDK/Bypass A/B。 |
| C06 / P1 Readback / Descriptor 发布 | `queue_async_sync.cpp`、`cmdlist_side_state.cpp`、`scarlett_writable_buffer_publication`、Descriptor mirror/token；LARP `copyback/readbacks.rs`（`590f3e7`）、Foxhound `de5ac0d` | 检查 GPU completion 后写回的 generation/token/地址和 alive 状态，防止旧 hash/旧映射回写；重新核对 CPU guard 被外部 VirtualProtect/重映射改变后的失效。保证已提交 descriptor/CBV 快照不会被裸写覆盖；修正不完整 UAV 扫描的诊断覆盖，而非忽略 unscanned。针对 readback concurrent remap、CPU/GPU 双写、descriptor reuse、counter、lazy token、short span 运行 oracle。 |

## 3. 性能实施任务（现有 PCSH ABI 内）

以下排序是基于当前调用量和参考设计的初始优先级，最终按 P00 采样数据调整。

| ID / 优先级 | 现有代码及参考设计 | 实施目标与量化指标 |
|---|---|---|
| P00 / P0 基准与采样 | Runner `-Profile Performance`；`core/gpu_pass_profiler.h`；LARP `descriptor/host.rs::drawstat`、`cardzones.rs`、`submitzones.rs` | 先完成 release 与 profile 两轮固定场景采样；CPU ETW/WPA 或等价采样（录制线程、提交线程、驱动、锁/等待、内存 fault），GPU timestamp/pass 分布及覆盖率。记录每个阶段 exclusive/inclusive 时间、真正关键路径、各队列 gap、p50/p95/p99、帧数与实际工作量。避免 profiler 本身改变批次或吞吐，最终用 Release A/B。 |
| P01 / P0 持久化 Descriptor Binding Plan | `descriptors/descriptor_tables.cpp::tryFastReuseLeaseByMutationGen`、`descriptor_materialization.cpp`、`scarlett_descriptor_bridge.h`；LARP `draw.rs::table_lists/stage_lists/stand`、`descriptor/stage.rs` | 已有 fast-reuse 失败原因计数（CBV、half view、epoch、pending raw、RO proof、range、lease 已退休等）；先用现有计数按同场景每千次绑定归一，配对 CPU self time。最近游戏已有 mutGenReuse=498190，按剩余 miss 与命中前成本排期。以 heap identity + table range + mutation + resource backing generation + plan 为键共享解析结果；只更新变化 slot，分离稳定 SRV/UAV 元数据与 transient CBV；保留当前原生连续表 ABI、fence-retained lease、raw/half view 与 UAV publication。将命中前的 Token 全表读和 hash 移出热路径（必须有完整裸写捕获证明）。验收统计 alloc/release/tableSync/matDecode、fast reuse 命中与成本、descriptor bytes、GPU 完整读写结果。关联 R04/R06。 |
| P02 / P0 UMA 增量 ResourceAccess | `core/uma/uma_buffer_refresh{,_tables,_state}.cpp`、`SubmissionUmaPlan`、`CmdListBindingCache`；LARP `watch.rs::ask_once/ask_ahead`、`bufobj.rs`、`host.rs` | 不新增第二个 SubmissionUmaPlan。基于已接入的 Descriptor/Pipeline Plan 只读资源访问摘要；当前工作区扩展仍需逐组验收，使用已加的 fallback 分桶验证慢路，再增量化摘要更新（resource identity、binding token、native/guest byte range、R/W、mapping/record generation），CommandList 仅登记新增/变化访问，提交前统一 merge、pin、dirty query/upload 与依赖。现有 per-list memo 仍需进入函数与多次 atomics；尽量在绑定入口跳过重复登记而非优化空跑函数。按区间/shard 代次失效，保留实际重映射、CPU 写、GPU producer、counter/shadow 与间接范围；不扩大未知范围的 skip。验收每帧 refresh/tableScans/actual upload、系统调用、锁和引用计数。关联 R01–R04/M06。 |
| P03 / P0 Submission/Retirement | `queue_exec_present.cpp`、`queue_async_sync.cpp`、`scarlett_command_submission.h`；LARP `list.rs::detach_parts`、`queue.rs::submit_cut`、`host.rs::execute_late/FlightTouch`（`0bc14e6`） | 扩展现有 QueueSubmissionPacket，统一拥有 immutable recording generation、native list、access summary、lease、等待/信号。避免队列准备时重复访问游戏 list、重复 vector 收集和全局锁；仅实际跨队列依赖时构建精细访问集合。立即释放 fence 完成且无需 replay 的 transient descriptor leases，与重型资源后台回收分开；对保留重播的列表维持合法寿命。仅在明确没有命令、barrier、query、同步或 deferred side effect 时跳过 empty native list（参考 `d964563`）。验收 Close/Reset/submit/CPU prepare/lock wait/retirement 和 held queue 时序。 |
| P04 / P0 Dispatch、Indirect 与 Barrier 批处理 | `core/d3d12_xs_cmdlist_binding.cpp`、`core/translated_gfx/translated_gfx_indirect.cpp`、`cmdlist_barriers_queries.cpp` | 按 PSO、root binding、resource epoch 与真实 hazard 分析当前 batch 拆分原因；分离参数变化与资源绑定变化；不要删除游戏要求的 Dispatch/Draw。优先复用已实现的 clamp batch、合并重复 barrier 及不必要的 list 切换，消除已完成且无其他依赖的 fence wait。注意现有 counters 中的 guest attempt、native chunk、clamp、UI workload 不同口径；按相同命令序列计数。 |
| P05 / P1 固定功能状态去重 | `core/d3d12_xs_cmdlist_graphics_state.cpp`；LARP `54bf91a` | 生产五类状态已用 native list + recording generation 去重，DepthBounds 已走 AcquireDesktopList1，external unwrap 强制失效。剩余验证覆盖 FSR/内部 pass、bundle 与 reset 交错后的状态恢复、命令重播，并量化 native call 与 CPU self time。 |
| P06 / P1 Copy/辅助队列重叠 | `uma_auxiliary_queue_wait.h`、`scarlett_sparse_buffer_pool.h`、`queue_exec_present.cpp`；LARP `0402057`、`73c684b` | 查证现有提交顺序是否已在上传后立即 Signal；仅对后续真正消费者队列等待最新依赖值。按连续物理区间合并 Copy 与 Tile maps，尽量让上传与 CPU 后续准备重叠；保留同队列 ordering、unmap 和真实跨队列读写。验收 Copy queue busy/gaps、Signal/Wait 次数、submit overlap、GPU 字节。关联 R07。 |
| P07 / P1 资源查找与热路径分配 | `scarlett_resource_registry.h`、UMA caches、descriptor pools、readback planner；LARP `9a11900`、`e81f3a0`、`fdb35be`、`3e6c00c` | 优先从 P00 排名前列的锁/查找/引用计数入手；缓存稳定范围身份、只读快速查询、TLS scratch 和区间 in-place merge；不照搬 Rust seqlock 到存在非原子 C++ data race 的实现。测量锁持有/竞争、heap alloc、AddRef/Release、PFN lookup 与 cache miss；ABA/remap 并发 oracle。 |
| P08 / P1 HWRT 与显存驻留 | `hwrt/scarlett_hwrt.cpp`、`srv_backing_uma_texture.cpp`、`scarlett_vram_budget.cpp`；LARP `cardmem.rs`、`residency.rs`、`mips.rs`、`ownedslab.rs`（`45ea36c`、`6308c71`） | 现有 AS slab/共享 scratch、kept texture 与四类预算先完成行为验证。按几何内容版本和更新标记区分真正 build/refit/reuse；避免重复 CPU decode 和 Remap，保留 TLAS 对 BLAS lease 引用及可见性。按实际工作集分层驻留，避免优先级导致 required resources 被回收。测量 GPU AS build/refit、decode、upload/detile/reclaim、physical vs logical bytes、budget 超额时间、P99。不可用降画质、关闭 RT 或空 TLAS 回退来冒充正确性或性能改善。 |


### 本轮测到的优先级

| 先查 | 可复核证据与后续测量 |
| --- | --- |
| P01/P02 录制与绑定 | Performance 热进程的相同遥测区间累计 1,500 个 native Compute dispatch（1,404 直接尝试 + 96 indirect chunk），compute 226.60 ms，user-data resolve 121.52 ms、Table UMA 33.33 ms、原生 Dispatch 录制 2.81 ms。5,227 次 Table UMA 调用、3,841 次表扫、4,891 个 descriptor lease 分配；该次 pool 峰值 2,152/524,288。优先追 `core/d3d12_xs_cmdlist_binding.cpp` 的 UD 准备、`descriptor_table_scan.cpp` 与 `descriptor_tables.cpp` 的代次复用。累计阶段时间有嵌套和并行，不能相加或当作单帧关键路径。 [Performance 热进程遥测](../../../xbox-voxel-demo-runner/results/audit_boxpcxs_55c781b_20261209/Performance/20261209-145432-267/xbox-warm/telemetry.txt) |
| P03/P06 提交与上传 | 同一热快照 `execLists=22`，prep=13.18 ms（含 mirrorSync 9.91 ms），nativeDriver=8.36 ms，`umaPrologue=3.73 ms`。可见 native queue wait 样本 11 次、0 次阻塞，禁止从这一个采样窗口推成多队列无依赖。继续分开记录前序依赖、对应消费者、平台 fence 小段、真实上传字节和 frame critical path。 |
| P02-ProjectedHash | `core/uma/uma_buffer_refresh.cpp:398–442,3845–3856` 对一个 projected 4 KiB 页先构造 `rem`，每个已回收区间重新构造、reserve 并交换一个 `next` vector。真实输入范围已排序且不相交。先计该分支占比和每页有效区间数，再用一次区间遍历计算剩余 coverage hash；逐 byte 与 baseline、pending-clears 顺序、Full/Partial/None 键及失败后保守覆盖对照。 |
| P09-PresentSRV | `core/queue_state/scarlett_present_impl.cpp:1334–1370` 每次合成生成两次 `CreateShaderResourceView`，一平面路径还把同一个 SRV 写两遍。此前游戏日志 4,685 个 compose2 对应至少 9,370 次 SRV 写入，当前 Demo 关闭 Present 因而此路径耗时尚无可用测量。以同槽 fence 和 resource identity/metadata/代次缓存，先测稳定换帧资源命中率；保留相同像素和在途 shader-visible 内容。 [既有游戏遥测](../../../vicebox/runner/build/verify_auditbatch_gameverify/telemetry.txt) |
| P08 内存压力及 HWRT | 同一份游戏 Release 快照 DXGI Local 6496.0/6218.0 MiB、Non-local 936.1 MiB，`overMs=76657/39813`；descriptor pool `resOom=0` 且峰值 112,931/294,912。当前基线应先追真实 Budget、混合纹理物理归属、HWRT slab 和已完成尺寸；没有证据支持把 descriptor 堆总容量作为本轮优先扩容项。DXGI 用量、进程 Private Commit、内部账和 placed 逻辑容量分别记录。 |

### 延后事项：Descriptor 索引 ABI

LARP `draw.rs::stage_lists` 与 `larp-shader/src/emit/shader.rs::SLOT_TABLES` 通过常驻 view slot + 32-bit 索引列表读取资源，属于较大的架构差异。完整迁移需要 PCSH/Victory lowering、Root Signature、cache fingerprint、raw/half view 等 ABI 同步，当前按用户要求延期。P01/P02 仅做现有 ABI 内优化，不把索引 ABI 迁移设为前置依赖。

## 4. 并行开发、模块边界和合入顺序

| 工作组 | 所有权 | 依赖 |
|---|---|---|
| A 正确性/诊断 | C01、C05，Runner/Present/FFX、故障采样 | 先锁定可复现基线，不修改 Shader；与 B 核对资源状态契约 |
| B 资源一致性 | C02–C04、C06，memory/proxy/registry/barriers/readback | 对齐当前 backing/UMA 所有权，逐组通过独立 GPU oracle 后合入 |
| C Descriptor | P01，descriptors/bridge | 与 D/E 先约定 access summary 与 invalidation；不并行修改同一个入口 |
| D UMA | P02，core/uma | 复用既有 SubmissionUmaPlan；与 C/B 约定身份/代次 |
| E Submission | P03/P04/P06，queue/recording | 等 B 契约，先制定 packet/lease 接口，与 C/D 共用 |
| F 局部热点 | P05/P07/P08 | 以 P00 确认热点，按文件划分；HWRT 生命周期与 B 协调 |
| G 验收 | P00、V01–V03、固定场景及测试门禁 | 主代理统一构建/部署；不和运行中游戏抢占 GPU/CPU |

建议顺序：保存 Step 2b 稳定基线并定位 Step 2c hang → C02–C06 逐项修复/验证 → P00 → C/D/E 共享接口设计 → P01/P02/P03 分阶段 A/B → P04–P08 按热点执行。P05 可在不与其他代理冲突时独立进行。每组单独 commit、可独立回退；不以测试重组替代正确性验证。遵守 AGENTS.md 中半物理核心构建限制、同版本预热和主代理统一部署规则。

### 2026-12-09 并行修复与验收

本轮重读本文件和 [D3D 与资源管理专项审计](D3D12_RESOURCE_LARP_AUDIT_20261209.md)，在隔离工作树独立修复后统一构建。源码和定向用例使用真实 Scarlett 入口或原生 D3D12 回读。LARP 用于核对行为契约。旧表格里的 OPEN 保留当时的复现证据，实施状态以本节为准。

| 项目 | 修复与验收证据 |
| --- | --- |
| C04-SparseFence、RES-01、RES-02、RES-05 | CPU 等待传递实际超时，已发出而尚未完成的命令、绑定和物理 lease 继续保活。解绑失败保留原映射。静态片段按完整页范围回滚或移除索引，登记时预留退休容量，并从录制前的暂存 Copy 接续持有范围到真实 fence。`c04-sparse-cross-queue-and-p08` 与 `sparse-geometry-gpu` 覆盖真实门控、补发 Signal、闭队列解绑、跨页撤销及暂存未提交时的退役。 [稀疏队列](../../d3d12_xs/memory/scarlett_sparse_buffer_pool.h) · [静态片段](../../d3d12_xs/srv_backing/srv_backing_decode.cpp) |
| C04-DescriptorNeutralInit | 八个 DEFAULT 占位纹理和上传依赖按同一队列的实际完成点发布。失败可以回退 CPU 路径，仍由 bridge 持有在途批。两个 `neutral_descriptor_init_*` 用例检查通知失败、门控超时、补发 Signal 及 18 个子资源的像素。 [上传与完成判定](../../d3d12_xs/descriptors/descriptor_neutral_upload.h) · [专项回归](../../../vicebox/runner/build/larp_targeted_repairs_20261209/candidate-d-neutral-upload.log) |
| C03-CopyDrop、D3D-01、D3D-02 | 标准与 Flags 四个入口统一锁存录制错误。中转按原生格式的实际 plane 数验证子资源，整个目标 mip 空间必须能覆盖。Debug Layer 用例验证缺失子资源返回 `E_INVALIDARG`、不支持的格式返回 `DXGI_ERROR_UNSUPPORTED`，以及不同初值的合法跨格式逐 mip 回读和区域 canary。 [录制路径](../../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp) · [专项回归](../../../vicebox/runner/build/larp_targeted_repairs_20261209/candidate-d-copy-and-com.log) |
| C03-CopyMemoryOverlap、C03-CopyMemoryPartial、D3D-03 | 普通私有内存全区间校验后执行 `memmove`。非仿射或别名映射在写入前快照完整源并复核映射代次。测试覆盖跨 64 KiB 双向重叠、同一物理内存的双虚址、不可访问尾部、恢复访问权限及 64 MiB + 1 的精确字节。测试覆盖稳定映射和权限，执行中的并发重映射 lease 与提交顺序另见下表。 [复制范围](../../d3d12_xs/core/cmdlist/cmdlist_side_state.cpp) · [专项回归](../../../vicebox/runner/build/larp_targeted_repairs_20261209/candidate-d-uma-descriptors.log) |
| C06-UavClearOwnership、D3D-04；D3D-05 | UAV Clear 按实际 view、投影和 rect 清除，并按提交发布范围所有权。GPU 回读验证两个重叠 rect、RAW shadow 局部回写及邻接 canary。Query 对不可用堆、命令列表不接受的 query 类型、未对齐、原生容量溢出及暂存失败锁存错误；标题投影越界但仍在原生区间内时保护相邻投影。 [Clear 与 Query](../../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp) · [GPU 回归](../../d3d12_xs/tests/descriptors/mirror_and_bindless_views.cpp) |
| C06-LazyPrivateData、C06-ParentDevice、C06-DescriptorMirrorLifetime、D3D-06 | 私有数据、COM 引用与名称随逻辑对象保留。父设备身份由子对象持有，宿主互操作使用已有的原生 unwrap IID。合成镜像随堆和录制租约退役。测试覆盖 CPU-only/visible 堆、两个设备封装、提前释放调用方设备引用、懒纹理物化及原生 backing 共享时的私有数据隔离。异步 Compute PSO 的真实 Shader Pack 路径仍待专项复验。 [私有数据实现](../../d3d12_xs/scarlett_object_private_data.h) · [专项回归](../../../vicebox/runner/build/larp_targeted_repairs_20261209/candidate-d-copy-and-com.log) |
| C06-DescriptorRawRangeCopy | 单范围与多范围统一解析已注册镜像 token，处理未初始化源和已发布槽被裸写替换。多范围先验证全部来源，末段不合法时保持目标原值。真实原生 GPU 直接从已发布堆精确读回，无需额外镜像扫描。 [来源解析](../../d3d12_xs/descriptors/descriptor_shadow_pool.cpp) · [专项回归](../../../vicebox/runner/build/larp_targeted_repairs_20261209/candidate-d-uma-descriptors.log) |
| H04a-PhysicalTotal、RES-03、RES-04 | 独立 committed 和 placed 父堆分开计账。64 MiB 堆与独立 80 MiB 合计 144 MiB，堆内仍有 24 MiB 可复用，逻辑 SRV 账保持 120 MiB。重复释放无绑定纹理不扣其他绑定的计数，上传缓存只有成功发布节点才入 staging 账。 [显存账](../../d3d12_xs/memory/scarlett_physical_budget.h) · [上传缓存](../../d3d12_xs/srv_backing/srv_backing_upload.cpp) |
| P08-HwrtCompactAllocation | 源录制已退休且最终 fence 完成后使用原生 compacted size 分配 BLAS/TLAS。可重放或可原地更新的 BLAS 保留保守容量。RTX 4070 Laptop GPU 的专项独立 DXR 查询验证同一 2,048 三角形 BLAS 的 lease 从 149,248 B 减至 73,984 B，并验证 TLAS 解码与 BLAS 地址重映射。 [尺寸发布](../../d3d12_xs/hwrt/scarlett_hwrt.cpp) · [DXR 回读](../../../vicebox/runner/build/larp_targeted_repairs_20261209/candidate-dxr-final.log) |

| 仍开放 | 代码或实测边界 |
| --- | --- |
| C03-CopyMemoryOrder | 0x1F0 仍在录制期执行 CPU copy。现有队列尾写在 GPU 完成后发布，且 UMA 可能在录制阶段已将数据暂存。要保留原位置的 GPU producer/consumer 顺序，需要按实际 backing 做有序 GPU Copy 或可分段的提交延期，并保留映射 lease。 [Copy 入口](../../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp) · [队列发布](../../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [LARP 实现](../../../参考/larp/crates/larp-gpu/src/host.rs#L13330) |
| C03-PipelineStatistics | D24S8 的内部 seed/回写可落在 Stats/Stats1 区间。隔离实验以 `DXGI_ERROR_UNSUPPORTED` 拒绝原本可提交的组合，保留在 `audit-fix/pipeline-stats`。后续须分段汇总真实统计，同时保留遮挡计数和标题锁存谓词。 [查询与清除入口](../../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp) · [LARP 遮挡边界](../../../参考/larp/crates/larp-gpu/src/host.rs#L12314) |
| P04-WideDispatch | 当前 PCSH 直接使用宿主 `GroupId`。超 65,535 的单轴派发分段后从零重置组索引，LARP 的分段依赖额外的 group-base 槽。本轮保留现行契约，零组实验留在独立工作树。 [间接参数转换](../../d3d12_xs/translated/translated_indirect_shader.h) · [LARP 分段](../../../参考/larp/crates/larp-gpu/src/draw.rs#L6972) |
| D3D-07、D3D-08 | GDKX 261000 编译断言确认 0x1B8 是派生 PSO 创建，0x258 是 `SetPixelShaderDepthForceZOrderX(BOOL)`，重置标志 `FORCE_HIGH_PRECISION_GUARDBAND` 为 8。已校正派生 PSO 的错误注释，运行时仍返回明确的 `DXGI_ERROR_UNSUPPORTED`。两项 Xbox 图形状态仍待桌面等价实现和原生像素对照。 [SDK ABI 断言](../../d3d12_xs/test_sdk_abi.cpp) · [编译结果](../../../vicebox/runner/build/larp_targeted_repairs_20261209/candidate-d-sdk-abi.log) |
| C01、C05-Indoor | WARP 与物理 GPU 定向回读证明本节的局部行为。固定镜头的室内两相亮度和 Device Hung 延用原工件，待取得故障派发三个 DWORD 或第一个错误 HDR producer 的消费者证据。 |

**统一验收。** 已用提交 `10c7986` 叠加工作区原有三处 D3D12 诊断源码构建，`d3d12_xs.dll` SHA-256 为 `e32e4830487507a6aba7502d8f56a5da099844a216160c15e9f71fb6b760172a`。Strict 启用 GPU、XMem、SDK 后 **314/314**，无失败、跳过或阻塞。真实稀疏与 DXR 另跑 **3/3**。GDKX 261000 独立编译断言和 FFX shim 回归均通过。D3D12 的三项静态导入命中现行允许列表。首轮的 BC1 plane 越界和集成夹具缺少父设备 vtable 均已纠正并通过原断言。 [严格门禁](../../../vicebox/runner/build/larp_targeted_repairs_20261209/final-workspace-strict.log) · [稀疏和 DXR](../../../vicebox/runner/build/larp_targeted_repairs_20261209/final-sparse-dxr.log) · [FFX](../../../vicebox/runner/build/larp_targeted_repairs_20261209/final-ffx.log)

**确定性 Demo。** Release、XSS、FSR Off、960×540、`uma-heavy-stress`，60 帧 × 4 个 Dispatch。PC、冷启动和热启动的十类结构化检查均通过，候选冷、热与历史对照的对应末帧 BMP 哈希相同。随后交替进行三组 D3D12 DLL A/B，基线为冻结的 `cc1c45ac…`，候选为 `e32e4830…`。其余二进制和 Shader Pack 逐哈希一致，Compute 与 Graphics 预热均完成。六轮的冷、热合计 12 次运行全部通过，最终 518,400 像素逐字节一致。每次包括 19,260 Draw、4,440 cluster dispatch、1,920 indirect 命令、361 个列表、104,624 次描述符复制、26 次 CPU UMA 纹理更新和 15,096 次 CPU UMA 缓冲更新。 [PC/冷热对照](../../../vicebox/runner/build/larp_targeted_repairs_20261209/deterministic-demo/20261209-200213-468/report.json) · [六轮 A/B 原始报告](../../../vicebox/runner/build/larp_targeted_repairs_20261209/timing-ab)

| 三轮中位数 | 冻结基线 | 修复后 |
| --- | ---: | ---: |
| 冷启动帧时 P50 / P95 / P99（ms） | 9.542 / 12.573 / 13.123 | 9.453 / 12.831 / 13.232 |
| 热运行帧时 P50 / P95 / P99（ms） | 9.332 / 12.647 / 13.199 | 9.510 / 13.070 / 13.292 |
| 热运行 CPU 录制 / 提交均值（ms） | 6.793 / 2.987 | 6.850 / 3.094 |
| 热运行 GPU 执行均值（ms） | 1.177 | 1.169 |
| 冷 / 热进程 Private Commit 采样峰值（MiB） | 509.63 / 427.74 | 513.93 / 427.14 |

热运行 P95 的配对差为 +0.540、+0.579、−0.743 ms。结果用于记录本批运行时改动的整体开销与波动，未将差异归因给单项补丁。此 Demo 关闭 Present，本轮也未启动真实游戏或部署到日常运行目录。

## 5. 验收矩阵与数据产物

- 构建指纹：记录各仓库 SHA/dirty diff、DLL SHA-256、PCSH pack hash、PSO fingerprint、GPU/driver、分辨率、FSR/RT 配置及完整命令；不要仅比较文件名、产物大小或时间戳。
- 正确性：同场景完整跑过转场和实际游戏段，故障复跑时覆盖对应复现时刻；零 device hung/removed、record/close fail、非预期 dispatch/drop、mandatory skip；准确 GPU readback、canaries、queue/fence、remap、partial write、explicit zero 和生命周期 oracle。黑屏、曝光、画面合成使用同镜头同分辨率原始资源、P0/P1/P2 比较，不把窗口采集失败当作场景黑屏。
- CPU/GPU 性能及内存：只用确定性 Demo；Release 与 Performance 分开，在相同 DLL/pack 来源、driver、输入、分辨率、工作量、FSR Off 和 PSO 条件下，做单变量至少 3 次 A/B；报告帧时中位数、P95/P99、CPU/GPU 分段、等待、进程内存与 DXGI local/non-local 的采样窗口，并说明快照还是高水位。CPU 与 GPU 累计不相加，游戏日志不替代 Demo 对照。
- 使用 Runner `-Profile Performance`（会设置 `PC_COMPAT_D3D12_PHASE_PROFILE=1`），GPU pass 采样使用 `PC_COMPAT_D3D12_GPU_PASS_PROFILE=1`。故障专项启用 `PC_COMPAT_D3D12_DRED=1` 和 `PC_COMPAT_D3D12_SYNC_DIAG=1`，保留诊断产物；诊断跑与 release benchmark 分开。先复核实际开关是否传入进程。
- 统一门禁沿用 `d3d12_xs/build.ps1 -Gate strict -RequireGpu -RequireXmem -RequireSdk` 的现有入口（主代理协调 SDK 路径、硬件及其他模块测试）。保存可复核 `CASE_RESULT`/`SUMMARY`、SDK ABI 与构建日志；重复运行的产物不得覆盖上一轮故障证据。
- 第一阶段目标（规划而非已测收益）：复现并消除 hang/黑屏，维持零录制失败；随后同工作量下降低 UMA refresh、动态 descriptor alloc 和 table scan，逐个验证是否带来帧时间收益；不承诺特定 FPS，不以减少调用计数、显存占用或代码行数单独判定完成。

## 6. 参考源码导航

本地项目根 `参考/larp/crates/larp-gpu/src/`：`poolheap.rs`、`barriers.rs`、`fsr.rs`、`draw.rs`、`descriptor/host.rs`、`descriptor/stage.rs`、`list.rs`、`queue.rs`、`host.rs`、`watch.rs`、`bufobj.rs`、`copyback/readbacks.rs`、`regions.rs`、`slotfree.rs`、`cardmem.rs`、`sparse.rs`。参考 commit：`365b248`、`0cf2a35`、`6e1c82a`、`590f3e7`、`d964563`、`54bf91a`、`0402057`、`0bc14e6`、`73c684b`、`9a11900`、`e81f3a0`、`fdb35be`、`3e6c00c`、`45ea36c`、`6308c71`。

本地 `参考/foxhound/crates/victory-gpu/src/`：`draw.rs`、`ambient.rs`、`host.rs`、`host/card_steps.rs`、`descriptor/host.rs`、`residency.rs`；`docs/bug-journal.md`、`docs/fork-ray-tracing.md`。参考 commit：`62c5d6c`、`de5ac0d`、`8e6b4c2`。仅参考宿主行为和正确性证据，不引入替代光照效果。

使用现行清理计划维护冗余。历史审计保留旧 ID 和验证记录。 [冗余清理计划](REDUNDANCY_CLEANUP_PLAN_20261209.md) · [历史审计](REDUNDANCY_AUDIT_20261208.md)
