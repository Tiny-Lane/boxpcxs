# BoxPCXS 全系统架构边界、冗余链路与性能优化审计报告

> 源码基线为 `boxpcxs@f92b3cf`、`boxpcxs-runner@3097740`、`vicebox@328c3d4`、`xbox-voxel-demo@bff964a`、`xbox-voxel-demo-runner@4bd48fe`（2026-12-11）。
> **职责边界：** 本文仅维护跨五仓全系统（宿主/CPU ISA/公共契约、XMem/XCRDAPI、FidelityFX 桥接与 `d3d12_xs` 编译耦合、`victory-shader` 与 PCSH 契约、音频栈/GDK/GameInput、构建与 Runner 诊断工具链）**尚未完成的架构调整项、冗余链路与性能优化方向**；已完成项均已移除。D3D12 内部实机渲染/流式正确性、Queue/Descriptor/UMA/HWRT 热路径性能与宽派发专项分别由 [D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md)、[D3D12 架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)、[宽派发专项](WIDE_DISPATCH_PLAN_20261209.md) 独立维护，本文与其零重复登记。

---

## 1. 跨仓控制面、宿主加载、CPU ISA 兼容与公共 ABI 边界（Host / CPU ISA / Common / XMem DEF）

### 1.1 [P2 重开约束] CPU ISA 跳板池容量边界
- **源码证据**：`boxpcxs/cpu_isa_compat/cpu_isa_compat.cpp:223-225`（每槽 `96` 字节，`8 × 4 KiB` 页共 `336` 个跳板槽）。
- **技术约束与重开条件**：仅在实机证实高频指令点在真实标题内耗尽 `336` 槽且持续回退 VEH 时，才扩展为变长 16 字节对齐跳板页池。修改时必须保留 `±2 GiB` 近邻可达、W^X 页面权限、瞬态 RIP 冲突下的 RX 跳板复用以及 Windows 11 `KiPreprocessFault` 跨线程改码零参数 AV（`NumberParameters == 0`）重试路径。

### 1.2 [P2] Bink 间接加载的亲和度边界

`xgameruntime/xgr_system.cpp` 覆盖标题静态导入和经普通 IAT 发出的直接 `LoadLibrary` 加载。经其他 DLL 间接加载、动态解析加载器及 Bink 入口内已执行的线程操作超出这条路径。仅在受影响标题出现错误掩码时复查更早的安全加载边界，避免在 loader lock 内修改尚未绑定的导入。

### 1.3 [P2 兼容约束] XMem 历史亲和度导出

保留 `xmem.def` 中的 `@9 XMemCompatHasSystemProfileHooks`。旧 XGameRuntime 构建（见 `a806ddb^` 的 `xgr_system.cpp`）用这个名字查询 XMem 是否已安装亲和度钩子，缺少导出会再调用本模块安装器。停止支持混用旧 XGameRuntime 时再复查移除范围。`@19 XMemCompatQueryPageGuardInfoEx` 由当前 D3D12 写观察路径使用。

---

## 2. 虚拟/物理内存、DirectStorage 与归档 I/O 链路（XMem / XCRDAPI）

### 2.1 [P1] `XCRDAPI` SDK `BCPack.dll` 全局锁串行与无锁原生 BC6H/BC7 切换门禁
- `BCPack.dll::BCPackDecompress` 没有实例句柄和已知重入合同，SDK 后端仍需互斥。原生后端经过 5,705 条真实归档请求的独立 SDK 逐字节对照（含 BC6H 8 条、BC7 464 条），每波最多 32 个请求。
- `vicebox/runner/build/audit_followup_20261211/bcpack-warm-abba-*.log` 六次交替回放（同 472 条热文件、2 worker、41 波）逐字节全部通过。Native 累计完成 `657.94–677.86ms`、P95 `53.86–55.81ms`、吞吐 `116.28–119.80 MiB/s`；Auto `3711.47–3799.15ms`、P95 `328.77–339.79ms`、吞吐 `20.75–21.24 MiB/s`。原生平均吞吐约 5.59 倍。默认切换以同实机流式路线、关闭磁盘缓存和占位的 A/B 为准，关联归档请求、解压队列延迟、CPU 负载、纹理绑定和实际到达时间；保留 SDK 兼容后端，不为低频异常请求新增通用串行层。复验入口及样本见 [XCRDAPI 说明](../../xcrdapi/README.md)。

### 2.2 [P1] `XMem` `mappingLock` 锁外按需提交

`xmem_physical.cpp` 在排他 `mappingLock` 内仍执行 `BatchCommitDemandSectionsLocked` 与首次 `EnsurePersistentView`。固定 `pinnedSections` 生命周期后评估前移调用，保持持久映射、故障回滚和发布次序。测量实际锁等待及 VA 重映射后的回收。

### 2.3 [P1] DirectStorage 邻接小读

`xcrdapi_file.cpp::ReadFileAt` 已使用显式偏移。默认 `handles` 使用线程独立句柄，`overlapped` 共享异步句柄。评估默认模式前先采集同一归档、相同并发与冷缓存的吞吐、队列延迟及句柄开销。

`xcrdapi_decompress.cpp` 逐请求读取。现有 5,705 条与 472 条回放清单按源大小不超过 64 KiB、偏移严格相邻分别只找到 2 对与 0 对。清单未包含实机入队顺序。只有实机相同优先级、同文件且同批的邻接读显示可测收益时再引入合并，保留逐请求短读、取消、错误与完成顺序。

### 2.4 [P2] `XMem` 编译单元边界

`xmem_compat.cpp`、`xmem_state.cpp`、`xmem_physical.cpp` 与 `xmem_internal.h` 仍集中多种职责。按快池、故障处理、GPU 页映射、布局租约和元数据观察拆分时，保留现有锁序和映射代次合同。

---

## 3. `d3d12_xs` 编译依赖

### 3.1 [P2] `d3d12_xs` 描述符与 UMA 上传头文件

`scarlett_descriptor_bridge.h` 与 `uma_upload/*.h` 仍经多个模块传递包含。用 `ninja -t deps` 选择高扇出、低调用频度的实现下沉，保留已证明能内联快退的关闭路径。每次拆分对照实际重编对象、原生导出和消费测试。

---

## 4. 离线着色器转译器（`victory-shader`）与运行时 PCSH 管线契约

### 4.1 [P1] 旧 Pack 切换到含 UAV 写入证明的记录

旧 Pack 仍依赖兼容 Bitcode 扫描。全量重译后验证输出目标、着色器范围与实际场景，再用相同冷暖缓存测量 PSO 准备耗时。发射合同见 [PCSH 说明](../../tools/shader_cache_transcoder/README.md)。

---

## 5. 音频栈、GDK 运行时与输入子系统（Audio / XGameRuntime / GameInput）

### 5.1 [P2] GameInput 实体设备与合成映射的身份边界

混合回调以真实读数和统一令牌交付。若同一个实体手柄同时由原生 GameInput 与 XInput 合成映射上报，`gameinput.cpp` 保留两种设备身份。先用实体手柄加键鼠长时间记录设备、kind、时间戳和 overrun，再决定是否需要按真实物理设备去重。

### 5.2 [P2] `XGameRuntime` PLS 空间查询

`xgr_services.cpp::PlsGetSpaceInfo` 枚举目录树以反映标题绕过 PLS 直接写盘产生的变化。先采样实机调用频率与 I/O 耗时。缓存空间计数需要覆盖运行期配置切换、外部写入、重命名与删除，并保持移动文件后查询立即可见。

### 5.3 [P2] 音频定时器加载顺序

XAudio2 若在 AcpHal 加载前取得本地定时器租约，会直到该引擎释放时归还给原所有者。新租约可使用共享后端。只在实测证明重叠时间有成本时评估无错配迁移。

---

## 6. 构建系统、启动器、Runner 与遥测诊断工具链

### 6.2 [P1] 同配置启动性能单变量隔离与标题退出行为
- **实测边界与源码证据**：对 `boxpcxs-runner/diag/launch_diag.cpp` 与 `boxpcxs-runner/mapped/launch_mapped.ps1` 崩溃守护模式的开销评估，必须在相同 Shader Pack、`.psolib` 状态与实际工作量的 Release 条件下分别单变量测量 Win32 调试堆（`_NO_DEBUG_HEAP=1`）与 `PC_COMPAT_TRACE` 的独立影响，并验证致命 AV、栈溢出与退出事件完整捕获（`WM_CLOSE` 15 秒宽限期超时后结束子进程与映射目录清理继续独立保持验证）。
- **无调试超时退役。** `vicebox/runner/build/latest_audit_dev_20261211_161248_943/game/report.txt` 在 200 秒超时后记录 `process_stopped=no`。`diag/launch_diag.cpp` 的无调试分支在请求终止后最多等 5 秒。`mapped/launch_mapped.ps1` 随即恢复 shim，四份 DLL 仍被占用或拒绝访问。进程退出后通过现有 `-CleanupOnly` 恢复并验证原文件哈希。Runner 需在确认退出后恢复映射目录，覆盖有界结束失败和后续清理，保留 200 秒运行窗口及真实退出状态。
- **冷启动 Upscaler Off 断点**：`verify_audit_current_performance_20261211` 在 13.875 秒触发标题 `INT3` 并以 `0x80000003` 退出，设备移除原因为 `S_OK`。该地址与 12 月 9 日 `startup-allocator-new` 和 `game_control_prev_xmem_20261209` 的崩溃日志一致。同套 DLL、Shader Pack 和存档副本以 FSR Quality 重试后进入 3D。Off 的 FFX 快照显示 `rt_pool_hook=0 rt_pool_mb=0`，FSR 重试显示 `1/384`。`host/exe_loader.cpp::InitializeTitleRuntime` 只为已加载的 FFX DLL 注册标题钩子。复验两种冷启动的 DLL 加载、RT 池分配和标题分配器余量时序，再决定注册入口的调整。

### 6.3 [P2] 派生 EXE 缓存命中的内容证明

`host/exe_loader.cpp::RunPreparedExecutable` 在持有源镜像与派生镜像的读锁时验证一次完整文件。若冷缺页仍占显著启动时间，再评估如何在原子替换、篡改恢复和并行启动下复用不可变文件身份。时间戳不能代替字节证明。

---

## 7. 跨模块验收条件

- **正确性优先与单变量隔离：** 任何性能优化不得破坏资源代次、PFN 映射一致性、跨队列 fence 顺序或 ABI 兼容；跨模块改动须与[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1 视觉故障修复分批独立提交与验证。
- **同条件 Release 基准：** 性能验收必须固定场景路线、Shader Pack、`.psolib` 冷热及实际 Draw/Dispatch/Indirect 工作量，在无调试器、`PC_COMPAT_TRACE=0`、`PC_COMPAT_D3D12_PHASE_PROFILE=0` 下采集 CPU/GPU P50/P95/P99、Working Set、Private Commit 与 GPU 驻留。
- **ABI 裁剪安全：** 任何导出序号或兼容函数移除前必须通过五仓全量引用扫描、SDK ABI 单测及托管/原生双模式启动回归。
- **主机资源红线：** 构建、`victory-shader` 转译与 PSO 预热并发合计最多使用物理核心的二分之一（16 物理核宿主机上限 8 核）。
