# BoxPCXS 开放问题

修复版 `6613576` 的 480 秒实机跨过旧 SRV 逐出时的解码规模，非 OOM 解析错误为零，动态池仍有碎片化 OOM。墙地缺口在对应机位仍可见。 [480 秒复测](../RENDERING_AUDIT_20261205.md#12-06-稳定-srv-记录的-480-秒实机回归) · [显存与进程内存](../RENDERING_AUDIT_20261205.md#12-06-显存预算及系统内存) · [启动线程](../RENDERING_AUDIT_20261205.md#12-06-启动-ui-长帧及-cpu-时间)

地形专项完成第 95 帧一个真实 PackInstances → 间接 X 和 slot86 → Mesh → 同 draw 深度与模板闭环。该 draw 的 scissor 包含右前景，三角形对该区没有覆盖。第 100 帧另一个 draw 有 X=15、slot86 高位全零和零顶点，最早可观测差异在 Pack 输入的实际实例索引。对应缺失墙地的静态对象与上游生产者仍未关联。相同机位持续复现 Local Usage 与 Private Commit 增长，四类 HWRT backing 在晚段只解释少量。 [第 95 帧闭环与最新 CPU、内存取证](../RENDERING_AUDIT_20261205.md#12-06-第-95-帧-terrain-实机生产与深度闭环)

## 资源身份与内存

| 编号 | 当前状态 |
| --- | --- |
| ARCH-01 · P0 | `CreateUmaResource` 已为全冷家族启用线性和 tiled backing。冷创建和热迁移准备共用同一个复制提交。物理堆只计费一次，跨队列测试验证两侧 GPU 写入以及 CPU 对实际上传区间的回收。Compute Alias 规划现按完整物理 tile 序列判断同一资源的不同虚拟偏移，真实 GPU 测试同时保留对独立 Shadow 写回冲突的拒绝。覆盖完整的线性后加入在生产中可用。已有原生分配参与时，tiled 规划成功后仍无法进入热迁移发布。已发布描述符、旧录制和 Remap 的换代仍开放。置入式纹理 Copy 的混合所有权仍需验证。 [投影契约](../../D3D12_INTEGRATION.md#buffer-projections) · [Tile 家族 GPU 回归](../../../cache/tiled-compute-identity-20261206/tiled-family.log) · [扩容迁移 GPU 回归](../../../cache/tiled-compute-identity-20261206/expand.log) |
| ARCH-02 · P0 | Alias 快照按写入覆盖范围查找，并在活跃映射批次转入锁内快照。直接映射租约可在原生提交时校验并保留 Section 到 Fence。有界 Compute 差分向 Remap 前仍存活的 PFN 回写，退休 PFN 会拒绝整批写入。显式和隐式绑定均保活标题堆登记，原始同步源及独立 counter 的退休均有专项回归。SM 6.6 GPU 回归验证列表关闭后发布的直接索引描述符可被读取，ABA 重映射会在原生执行前拒绝旧布局。真实 XMem 争用下，同一准备批次可按原生队列顺序重试，Fence 回收继续，GPU 回读一致且 CPU 可见性标记只发布一次。跨队列排空等待、提交前替换 shadow 后的同步，以及向独立 sibling backing 的物理通知仍需验证。 [提交契约](../../D3D12_INTEGRATION.md#buffer-projections) · [共享投影及计数器回归](../../../cache/projected-counter-retirement-20261206-131048/projected-pointer-view.log) · [直接索引入队 GPU 回归](../../../cache/direct-heap-layout-admission-20261206-132547/oracle-direct-heap.log) · [映射争用 GPU 回归](../../../cache/busy-native-admission-20261206-134545/oracle-busy-admission.log) |
| ARCH-09 · P1 | `6b2078a` 的系统暂存与 Non-local 增长在加载阶段对齐。晚段增长中 UMA L1 是已计账最大的 GPU 分项。仍需进程分配栈归因 Private Commit，并核对逐分配的适配器驻留和各暂存池份额。 [内存归因](../MEMORY_ATTRIBUTION_6B2078A_20261206.md) |

## 描述符、Shader 与 PSO

| 编号 | 当前状态 |
| --- | --- |
| ARCH-03 · P1 | `baee39c` 修复 WriteWatch 重置与发布竞态。`e5555f5` 让待升级占位与发布该占位的令牌绑定，防止直接复制新令牌时沿用旧占位。`6e642a3` 保留直接和惰性 shadow UAV 的实际 counter、普通槽和独立 RAW backing。原生 GPU 回读覆盖 WriteWatch 与后备扫描。`c519232` 实机的 25,455 次提交累计镜像 13.03 秒，游戏主堆分配来源及修复后的耗时仍待核验。 [镜像替换 GPU](../../../cache/integrated-worktrees/descriptor-6e642a3/mirror-deferred-replacement.log) · [shadow UAV GPU](../../../cache/integrated-worktrees/descriptor-6e642a3/shadow-uav-gpu.log) |
| ARCH-07 · P1 | ViceBox `620394e` 为有界 Compute 表证明 raw UAV 的 DWORD 访问范围。BoxPCXS `8dbf660` 在该证明排除末尾部分 DWORD 时，让对齐的 raw twin 与主 UAV 共享原生 backing。GPU 回归验证 typed 尾半字及 raw 原子和写入。Eager SRV 和 UAV 记录现在按原始步长去重，发布回读覆盖结构化与 RAW 视图的两种写入顺序。非 16 字节对齐起点及尾部可能被消费的视图仍走 shadow。 [发布回归](../RENDERING_AUDIT_20261205.md#12-06-映射批次与描述符步长) |
| ARCH-08 · P2 | 录制线程仍可等待首次 PSO 需求。已有严格预热验证，在线调度成本待匹配场景实测。 |
| ARCH-10 · P2 | Wave 转译仍需按适配器和对应 pack 验证。ViceBox 工作树 `8c31fdc` 的 Wave64 拆分 DPP16 新用例和 paired Wave64 GPU 回读通过。全量 384 通过、1 失败、4 跳过。WARP 的 permlane 动态读取在 lane 2 返回第 5 lane 数据，预期第 13 lane，`620394e` 基线同点复现。该提交等待全量门槛通过。195 条已知 GS 缺口和 71 条由配对覆盖的 Mesh 超限仍需核验。 [模块全量](../../../cache/integrated-worktrees/shader-8c31fdc/victory-shader.log) · [旧基线复现](../../../cache/integrated-worktrees/shader-8c31fdc/baseline-permlane.log) |

## 提交与同步

| 编号 | 当前状态 |
| --- | --- |
| ARCH-04 · P1 | 共用快照内的池候选与稳定映射查询后，五帧相近工作量窗口的 Alias 规划由 2,557.17 降到 151.65 ms／千次原生 Compute。两轮静止镜头全程 Alias Copy 为零，交互轮有 8,846 次。含多个热 Backing 的流送阶段仍需定位。 [工作量和范围](../RENDERING_AUDIT_20261205.md#12-06-监室实景工作量对照) |
| ARCH-05 · P1 | 原生 Wait 错误传递已验证。逐资源最小依赖和 REV-03 匹配工作量复测仍开放。 |
| ARCH-06 · P1 | BarrierX 的阶段和 layout 仍依赖 legacy 兼容路径。按能力迁移及状态验证仍开放。 |
| REV-03 · P1 | 已用同档、同镜头输入和相近 Draw/Dispatch 数量完成 Alias 规划复核。长帧仍存在，私有提交内存峰值上升。需继续定位有界 UAV 回读准备，以及录制和提交计时未解释的约 5 秒帧。 [工作量和范围](../RENDERING_AUDIT_20261205.md#12-06-监室实景工作量对照) |

## 空间与验收

- SPACE-01 已压缩历史审计。逐文件比对 SHA-256 后，累计清理 9 份旧 PSO 及另外 23 个重复文件，按内容长度合计 9,286,664,130 字节。其余旧运行副本还需核对保留证据与引用。 [现场审计归档记录](../RENDERING_AUDIT_20261205.md#旧报告整理)
- 420 秒交互轮扩展阶段采到 212.71 秒带 3D 标记的间隔，暂停重试后确认返回实景。地面、墙面、玻璃和光照、独立场景切换、零跳过以及稳定 5 FPS 均待验收。 [最新实机](../RENDERING_AUDIT_20261205.md#12-06-第-118-帧前景地面与描述符失败) · [监室录像对照](../RENDERING_AUDIT_20261205.md#12-06-公开监室录像对照)

## ARCH-01 实机共享条件

旧四窗口的 19.3125 MiB 线性布局是实机连通家族的子集。扩展后的实际采集含 27 个窗口和已物化的 24 MiB 缓冲区，全家族的两个线性约束互相冲突。64 KiB tiled 方案需要 1,347 个物理 tiles（84.19 MiB）。生产热迁移需要把旧代理、描述符和已录制命令的生命周期与共享资源发布同时处理。 [实机物理布局](../RENDERING_AUDIT_20261205.md#12-06-完整物理别名组超出线性-backing-的表示能力) · [已发布资源与命令列表生命周期](https://learn.microsoft.com/en-us/windows/win32/direct3d12/recording-command-lists-and-bundles#reference-counting)

## 后续优先级与验收门槛

1. 以监室不透明深度与 GBuffer 里的墙地缺口为目标，核对同一对象的可见列表、间接参数、Mesh 输出、光栅化和深度覆盖。人物、玻璃与光照分别验收。
   对缓冲 SRV 容量逐出保留真实资源、投影与代次检查。另用完整轨迹验证连续空间碎片化，区分实际退休、可重放录制引用和表共享的全局代次变更。 [SRV 首错](../../../../vicebox/runner/build/p0-srv-cause/telemetry.txt.descriptors.txt) · [碎片回放](../../../../vicebox/runner/build/p0-wall-118/descriptor-pool-replay.json)
2. 在同档 XSS 720p 实景按帧核对 Compute 录制、Alias 规划、队列提交、实际工作量和长帧。先消除秒级停顿，再验收稳定 5 FPS 和 15 FPS。
3. 使用至少覆盖 210 秒 3D 的运行验证稳定性，保留移动、镜头旋转及场景变化的输入和画面证据。专项验证、静态镜头复现和可交互场景分别记录。
4. 已可运行的 Tile Backing 继续使用。热迁移、Remap、描述符换代和其他 ARCH 项保留为开放问题，按具体故障与耗时证据安排。
