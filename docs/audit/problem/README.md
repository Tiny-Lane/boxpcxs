# BoxPCXS 开放问题

当前核对版本为 BoxPCXS `588e460`、ViceBox `620394e`。详细静态证据、历次回归及已关闭条目见 [历史审计与专项验证](../AUDIT_CONSOLIDATED_20261206.md#verification-20261206)，现场画面和性能数据见 [实机渲染审计](../RENDERING_AUDIT_20261205.md)，内存专项见 [内存归因](../MEMORY_ATTRIBUTION_6B2078A_20261206.md)，规范见 [参考资料](../../references/README.md)。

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
| ARCH-04 · P1 | 相邻 Copy 合并和同对状态转换已实现。`588e460` 的 150 秒实机采集为零 Alias Copy，期间发生 657 次规划重试和 478 次锁内快照。仍需对照相同帧和工作量，量化 Alias 规划的 CPU 成本，并复核含多个热 Backing 的流送阶段。 [最新实测](../RENDERING_AUDIT_20261205.md#12-06-物理-tile-共享实机复测) |
| ARCH-05 · P1 | 原生 Wait 错误传递已验证。逐资源最小依赖和 REV-03 匹配工作量复测仍开放。 |
| ARCH-06 · P1 | BarrierX 的阶段和 layout 仍依赖 legacy 兼容路径。按能力迁移及状态验证仍开放。 |
| REV-03 · P1 | 使用相同场景、配置、Shader Pack 和实际绘制/计算工作量，复测提交热路径、描述符和 Alias 规划开销。REV-02/05 已验证的恢复和依赖修复归入 [历史验证](../AUDIT_CONSOLIDATED_20261206.md#verification-20261206)。 |

## 空间与验收

- SPACE-01 已压缩历史审计。逐文件比对 SHA-256 后，累计清理 9 份旧 PSO 及另外 23 个重复文件，按内容长度合计 9,286,664,130 字节。其余旧运行副本还需核对保留证据与引用。 [现场审计归档记录](../RENDERING_AUDIT_20261205.md#旧报告整理)
- `588e460` 的 XSS 720p 同档复测跑满 150 秒，第 24 帧提交的列表含 5 次旧崩溃 Shader `edc97459` 的录制。墙面和地板在不透明 GBuffer 仍缺失，玻璃透射和光照的同镜头验收待完成。30 个 3D 标记样本的中位间隔为 240.80 ms，对应 4.2 FPS。 [最新实机数据](../RENDERING_AUDIT_20261205.md#12-06-物理-tile-共享实机复测) · [公开录像对照](../RENDERING_AUDIT_20261205.md#12-06-公开监室录像对照)

## ARCH-01 实机共享条件

旧四窗口的 19.3125 MiB 线性布局是实机连通家族的子集。扩展后的实际采集含 27 个窗口和已物化的 24 MiB 缓冲区，全家族的两个线性约束互相冲突。64 KiB tiled 方案需要 1,347 个物理 tiles（84.19 MiB）。生产热迁移需要把旧代理、描述符和已录制命令的生命周期与共享资源发布同时处理。 [实机物理布局](../RENDERING_AUDIT_20261205.md#12-06-完整物理别名组超出线性-backing-的表示能力) · [已发布资源与命令列表生命周期](https://learn.microsoft.com/en-us/windows/win32/direct3d12/recording-command-lists-and-bundles#reference-counting)

## 后续优先级与验收门槛

1. 完成 ARCH-01/02 的热资源发布和动态加入，验证已录制原生命令与新旧描述符生命周期，以及向独立 sibling backing 的物理通知。
2. ARCH-03/04/07：在共享资源身份稳定后复核主堆增量同步、剩余 Alias Copy 及非对齐 Raw View。
3. ARCH-05/06/09、REV-03：最小依赖、增强屏障、内存归因与等工作量性能验证；ARCH-08/10 继续按硬件能力和 Shader Pack 验证。
4. 冷、热及 Remap 真实 GPU 回归与 GDKX ABI 通过后，再开展 XSS 720p 监室实测。保留原始错误、发布顺序和数据一致性，禁止以跳过命令或放宽校验替代修复。
