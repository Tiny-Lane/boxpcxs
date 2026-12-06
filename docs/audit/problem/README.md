# BoxPCXS 开放问题

旧轮次的逐项证据见 [12-06 静态审计](../AUDIT_CONSOLIDATED_20261206.md)，画面和运行数据见 [实机渲染审计](../RENDERING_AUDIT_20261205.md)。SDK 和 API 依据见 [参考资料](../../references/README.md)。

## 资源身份与内存

| 编号 | 当前状态 |
| --- | --- |
| ARCH-01 · P0 | `CreateUmaResource` 已启用符合条件的全冷家族分配，受现有 Backing 完整覆盖的后注册窗口可直接加入。扩容准备按实机 12 MiB、8 MiB 和 `0xB0000` 交集重建 19.3125 MiB 布局，真实 GPU 回读确认两个队列写入与 CPU 间隔同时保留，并拒绝独立 Backing 的重叠 GPU 所有权。原生提交为共享 Backing 记录逐队列 Fence。迁移预留拦住新用法，撤销后提交恢复，退休后旧列表在原生执行前被拒绝。生产者 Fence 超时在迁移入队前返回。正式路径仍需覆盖独立分配的旧缓冲区，接入原子投影及所有权切换并处理旧录制与 Remap。置入式纹理 Copy 的混合所有权及实机验证仍开放。 [投影契约](../../D3D12_INTEGRATION.md#buffer-projections) · [首次物化 GPU 回归](../../../cache/title-uma-family-20261206-135432/oracle-require.log) · [后注册窗口 GPU 回归](../../../cache/uma-hot-join-20261206-140751/oracle-join.log) · [扩容迁移 GPU 回归](../../../cache/uma-migration-admission-20261206-143530/oracle-expand.log) · [迁移隔离 GPU 回归](../../../cache/uma-migration-admission-20261206-143530/oracle-reserve.log) · [实际物理窗口](../RENDERING_AUDIT_20261205.md#12-06-分段映射与共享布局实测) |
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
| ARCH-04 · P1 | 相邻 Copy 合并和同对状态转换已实现。`634f504` 实机记录 212,387 次 Copy、206,185 组、190.77 GB 累计复制和 158.70 秒规划开销，需从物理 backing 和实际写入范围继续收敛。 |
| ARCH-05 · P1 | 原生 Wait 错误传递已验证。逐资源最小依赖和 REV-03 匹配工作量复测仍开放。 |
| ARCH-06 · P1 | BarrierX 的阶段和 layout 仍依赖 legacy 兼容路径。按能力迁移及状态验证仍开放。 |
| REV-02 | `244fcf6` 修复即时上传录制器恢复。真实 Direct、Copy 和同步 Direct 的失败恢复及完整缓冲读回通过。 |
| REV-05 | 依赖等待不再临时分配上传者或设备快照。即时、neutral-gray 和转译纹理上传在注册时发布，tile pool 按设备 COM 身份查找。原生 Wait 错误仍原样传播。提交耗时和依赖粒度分别归 REV-03 和 ARCH-05。 |

## 空间与验收

- SPACE-01 已压缩历史审计。逐文件比对 SHA-256 后，累计清理 9 份旧 PSO 及另外 23 个重复文件，按内容长度合计 9,286,664,130 字节。其余旧运行副本还需核对保留证据与引用。 [现场审计归档记录](../RENDERING_AUDIT_20261205.md#旧报告整理)
- `c519232` 的 XSS 720p 第 24 帧深度与 GBuffer 仍缺地板和部分墙体。公开监室录像确认了墙地和窗边暖光参照。`6b2078a` 复测取得 11 个 3D 标记样本，仍在 `edc97459` 录制失败后于第 24 帧之前退出。15 FPS、稳定性、玻璃和场景完整性仍未通过。 [公开录像对照](../RENDERING_AUDIT_20261205.md#12-06-公开监室录像对照) · [最新实机数据](../RENDERING_AUDIT_20261205.md#12-06-资源指针投影复测)

## ARCH-01 实机共享条件

8 MiB 目标的全部 PFN 都存活，CPU 页均已提交，完整窗口中的三个物理区段不连续。按实际逐段关系求得共享容量 `0x1350000`，四个原生偏移分别为 8 MiB 目标 `0`、12 MiB 源 `0x750000`、中间目标 `0x800000`、4 MiB 目标 `0xDB0000`。源与三个目标的交集均落在相同原生坐标，其他物理字节无碰撞。共享分配需从完整分段关系求坐标，不能直接由首 PFN 差值推导。此次采集证明失败时刻的布局，创建顺序、初始化和动态退休仍待实现及实测。 [实机分段](../RENDERING_AUDIT_20261205.md#12-06-分段映射与共享布局实测) · [求解记录](../../../vicebox/cache/wall-floor-1206-004154/audit-alias-layout-20261206-093226/layout-projection-proof.json)

XMem 分段布局快照在一组读锁内返回多个完整窗口，分别记录有效 PFN、section 位置和 CPU 提交状态。回归覆盖物理页仍存活但 CPU 尚未提交、逻辑 pool alias、重复 PFN、空洞、释放后仍保留的 OS 映射，以及 V2 活跃批次拒绝。全套 XMem 测试和 GDKX 内存 ABI 校验通过。 [布局接口](../../../xmem/xmem_region_metadata.h) · [XMem 回归](../../../cache/physical-layout-verify-20261206-093226/xmem-build-and-tests.log) · [GDKX ABI](../../../cache/physical-layout-verify-20261206-093226/xmem-sdk-abi.log)

C++ 求解器通过实测四窗的三段 PFN 布局和冲突变体。GPU 回归验证首次 Copy 物化读取共享 native 上已有的 GPU 数据，首次 Root 解析使用发布的偏移和逻辑范围，失败的绑定保留原 token 并可重试。置入式纹理回读仍分别按原生偏移写 GPU、按标题偏移发布 CPU 数据。D3D12 全量测试与 GDKX ABI 校验通过。 [布局回归](../../../cache/lazy-alias-projection-20261206-095816/writable-layout.log) · [GPU 回归](../../../cache/lazy-alias-projection-20261206-095816/projected-copy.log) · [全量验证](../../../cache/lazy-alias-projection-20261206-095816/build-and-tests.log)

`--writable-buffer-alias-family` 按实测的逻辑长度和相交偏移建立真实 XMem 分段映射，从 4 MiB 窗口经已物化的 12 MiB 写入者找到其余惰性窗口。规划得出 `0x1350000` 字节和四个原生偏移，初始化范围按原生坐标归并为两段。重复 PFN 导致投影矛盾时拒绝并保留原结果。D3D12 全量测试与 GDKX ABI 校验通过。创建入口还需预留成员、迁移已存在的 GPU 写入，并在发布前复核注册和映射。最新实机日志只有失败时的布局快照，不能据此确认四窗的首次物化顺序。 [组规划](../../../d3d12_xs/memory/scarlett_writable_buffer_family.cpp) · [定向回归](../../../cache/writable-alias-family-20261206-105804/writable-family.log) · [全量测试](../../../cache/writable-alias-family-20261206-105804/build-and-tests.log) · [ABI](../../../cache/writable-alias-family-20261206-105804/d3d12-sdk-abi.log)

`--projected-pointer-view` 通过 GPU 读回验证 eager SRV、惰性 SRV/UAV、结构化转 RAW 和相邻窗口哨兵值。测试同时核对了越界拒绝、惰性镜像保留标题身份，以及 counter 从标题偏移 0 到原生偏移 4096 的换算。D3D12 全量测试与 GDKX 261000 ABI 校验通过。游戏中的共享分配、实际画面和帧率仍待验证。 [定向回归](../../../cache/projected-pointer-views-20261206-101443/gpu-pointer-view.log) · [全量验证](../../../cache/projected-pointer-views-20261206-101443/build.log) · [ABI 校验](../../../cache/projected-pointer-views-20261206-101443/gdkx-abi.log)

XMem 物理 map、scatter 和 free 能通过队列页面映射接口和独立的 XMem 调用发生。共享分配启用前，录制和异步队列需要从每个已绑定 backing 携带对应映射租约至实际 native 提交，并处理需向旧物理身份交付的写入。 [GPU 页面映射入口](../../../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [XMem 物理操作](../../../xmem/xmem_physical.cpp) · [Microsoft 多引擎同步](https://learn.microsoft.com/en-us/windows/win32/direct3d12/user-mode-heap-synchronization)

`--cold-writable-buffer-family` 在相同四窗的散页布局上验证了 CPU 初始内容的 19.3125 MiB GPU 回读、并发首次物化、登记 Token 与原生偏移，以及上传后遇到映射变更时的整组回滚。D3D12 全量回归及 GDKX 261000 ABI 校验通过。实际创建入口和已发生 GPU 写入的家族扩展仍待接入。 [定向回归](../../../cache/cold-writable-publication-20261206-111344/cold-family-gpu.log) · [全量测试](../../../cache/cold-writable-publication-20261206-111344/build-and-tests.log) · [ABI](../../../cache/cold-writable-publication-20261206-111344/d3d12-sdk-abi.log)

XMem 已支持为直接映射的已提交物理区间保留 Section，并在同一组锁内验证映射和执行入队回调。真实散布 PFN 回归验证跨窗重叠、无关 remap 和同 Section 无关 PFN free、V2 回调中返回 busy、A-B-A 和存留 OS 视图上的已释放 PFN 拒绝入队、并发 remap 顺序与最后引用退休。XMem 全量测试和 GDKX 261000 内存 ABI 已通过。 [实现](../../../xmem/xmem_compat.cpp) · [全量验证](../../../cache/physical-layout-lease-20261206-103933/xmem-build-and-tests.log) · [ABI](../../../cache/physical-layout-lease-20261206-103933/xmem-sdk-abi.log)

`--physical-layout-submission` 通过两个真实 XMem VA 别名和桌面 Copy 队列验证原生入队。A-B-A 的旧租约在发起原生调用前被拒绝，重新获取后可提交同一闭合命令表。GPU Copy 读取提交前保存的 UPLOAD 快照，Section 引用保留至完成回调。无回调的小批次也会在 Fence 到达后由后台回收。D3D12 全量测试及 GDKX ABI 已通过。标题共享分配、录制链路传递租约和旧物理版本回写仍开放。 [GPU 回归](../../../cache/physical-layout-lease-20261206-103933/gpu-layout-submission.log) · [全量验证](../../../cache/physical-layout-lease-20261206-103933/d3d12-build-and-tests.log) · [ABI](../../../cache/physical-layout-lease-20261206-103933/d3d12-sdk-abi.log)

新增 Direct GPU 时间戳和写后快照的联合回归。旧布局会在命令与快照入队前整批拒绝。通过后，真实读回的字节可写入 Remap 前仍存活的 PFN，替换页保持原值。XMem 散页回归同时验证了跨页写入，以及末段 PFN 已释放时首段也不写。XMem、D3D12 全量回归与两套 GDKX 261000 ABI 校验通过。 [GPU 回归](../../../cache/leased-writeback-20261206-113203/layout-gpu.log) · [全量验证](../../../cache/leased-writeback-20261206-113203/build-and-tests.log) · [内存 ABI](../../../cache/leased-writeback-20261206-113203/memory-sdk-abi.log)

Live direct-bindless 堆仍须把实际描述符发布与提交租约快照置于同一同步边界。普通视图和 shadow UAV 的 counter 已纳入原生资源反查。录制需同时保留逻辑堆登记，并从实际绑定堆的稀疏记录收集主槽、RAW twin、shadow 同步源和 counter，保留至提交 Fence。带租约的提交还需在映射忙时保持 FIFO 和录制状态，避免把暂时的 `ERROR_BUSY` 当作永久队列失败。 [视图索引](../../../d3d12_xs/descriptors/descriptor_mirror_stores.cpp) · [shadow 发布](../../../d3d12_xs/descriptors/descriptor_shadow_pool.cpp)

队列已从实际保留的原生资源、封存录制段、有界描述符及其 counter、已准备的 UMA 上传收集原始布局租约。追加到已退休时间戳批次的 CPU 回调仍保留租约。家族标签验证原始登记，拒绝在同一 Backing 上后加的登记。一次回读的多个差分区间共用 XMem 物理锁，后段 PFN 已释放时首段仍保持原值。D3D12、XMem 全量、两个真实 GPU 定向及 GDKX 两套 ABI 校验均通过。 [全量回归](../../../cache/physical-publication-runs-20261206-115037/build-and-tests.log) · [GPU 提交及回读](../../../cache/physical-publication-runs-20261206-115037/layout-gpu.log) · [冷启动家族 GPU](../../../cache/physical-publication-runs-20261206-115037/cold-family-gpu.log)

`270f4df` 的 ExecuteIndirect 实测覆盖带原生偏移的参数与 count、COM 首触、同基址长短登记和相邻窗口保护。组合提交 `e2f64d1` 的真实队列回归验证了自动查找录制租约及过期批次的入队拒绝。有界 Compute 回读在 Remap 后更新旧散页 PFN，保留新映射及未变更 CPU 字节。退休 PFN 情形下整条差分未写入，发布 Fence 没有推进。D3D12、XMem 全量回归及 GDKX 261000 两套 ABI 均通过。动态家族加入仍待生产实现。 [Indirect GPU](../../../cache/integrated-indirect-20261206-120034/indirect-gpu.log) · [自动租约](../../../cache/integrated-worktrees/oracle-readback-20261206-120238/oracle-queue.log) · [旧 PFN 回写](../../../cache/integrated-worktrees/oracle-readback-20261206-120238/leased-compute-readback.log) · [退休 PFN](../../../cache/integrated-worktrees/oracle-readback-20261206-120238/leased-compute-retired.log)

定向回归覆盖同一资源上的多个投影、投影尾部、Root 缓存跨注册表复用、GPU-only IA、SRV/UAV 发布及 GPU 回读、原生偏移不同的即时和提交前 UMA 上传、失效 token 和 GPU 已写数据保留。D3D12 与内存 ABI 对照 GDKX 261000 通过。Phase 14 复现发现额外的热页在首次写入前已有故障冷却状态，夹具现使用没有旧故障记录的连续 16 页。Phase 26 的原生缓冲区夹具也显式隔离了已回收对象地址上的写入记录。保留原有断言后，D3D12 全套构建与测试通过。 [D3D12 测试](../../../d3d12_xs/test_binding_uma_coherency.cpp)

后续 D3D12 全量回归验证了同一 native 上两个 title 偏移相等的窗口仍会正确复制，GPU 哨兵值与 Copy 发布后的 title 数据都正确。普通表回归覆盖整表和逐 SRV 缓存，direct-bindless 回归覆盖全堆扫描与同帧 token 更换。两条刷新路径分别更新各自的内容窗口。 [GPU 回归](../../../cache/alias-copy-validation-20261206-073748/build-and-tests.log)

置入式纹理 Copy 回归覆盖有效的 Gen9 256 字节偏移、原生投影导致的错位、GPU 对齐源、CPU staging 和盒内逐行回读。GPU 及标题两侧的数据、行间填充和相邻窗口均逐字节核对。逻辑越界和混合所有权分别验证明确失败。D3D12 全套构建与测试、定向 GPU 回归和 GDKX ABI 均通过。 [全量构建](../../../cache/projected-texture-validation-20261206-080157/build-and-tests.log) · [Copy GPU 回归](../../../cache/projected-texture-validation-20261206-080157/projected-buffer-copy.log) · [GDKX ABI](../../../cache/projected-texture-validation-20261206-080157/gdkx-d3d12-abi.log)
