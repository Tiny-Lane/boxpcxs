# BoxPCXS 全系统架构边界、冗余链路与性能优化审计报告

> **基线：** `boxpcxs@add5751`、`boxpcxs-runner@1a17243`、`vicebox@e5299c7`、`xbox-voxel-demo@bff964a`、`xbox-voxel-demo-runner@4bd48fe`（2026-12-11，跨仓清理、ABI 收敛及 `play_performance_20261211_015652_130` 实机回执复核）。
> **职责边界：** 本文仅维护跨五仓全系统（宿主/CPU ISA/公共契约、XMem/XCRDAPI、FidelityFX 桥接与 `d3d12_xs` 编译耦合、`victory-shader` 与 PCSH 契约、音频栈/GDK/GameInput、构建与 Runner 诊断工具链）**尚未完成的架构调整项、冗余链路与性能优化方向**；已完成项均已移除。D3D12 内部实机渲染/流式正确性、Queue/Descriptor/UMA/HWRT 热路径性能与宽派发专项分别由 [D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md)、[D3D12 架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)、[宽派发专项](WIDE_DISPATCH_PLAN_20261209.md) 独立维护，本文与其零重复登记。

---

## 1. 跨仓控制面、宿主加载、CPU ISA 兼容与公共 ABI 边界（Host / CPU ISA / Common / XMem DEF）

### 1.1 [P2 重开约束] CPU ISA 跳板池容量边界
- **源码证据**：`boxpcxs/cpu_isa_compat/cpu_isa_compat.cpp:223-225`（每槽 `96` 字节，`8 × 4 KiB` 页共 `336` 个跳板槽）。
- **技术约束与重开条件**：仅在实机证实高频指令点在真实标题内耗尽 `336` 槽且持续回退 VEH 时，才扩展为变长 16 字节对齐跳板页池。修改时必须保留 `±2 GiB` 近邻可达、W^X 页面权限、瞬态 RIP 冲突下的 RX 跳板复用以及 Windows 11 `KiPreprocessFault` 跨线程改码零参数 AV（`NumberParameters == 0`）重试路径。

### 1.2 [P2] `Bink2Scarlett.dll` 延迟加载后的亲和度补丁覆盖
- **源码证据**：`boxpcxs/xgameruntime/xgr_system.cpp:520-532` 仅在单次初始化时通过 `GetModuleHandleW(L"Bink2Scarlett.dll")` 检查并执行 `PatchAffinityImports`，后续延迟加载的模块不会被拦截。
- **可执行设计与验收**：通过 `LdrRegisterDllNotification`（或受控加载通知钩子）对后续动态加载的 `Bink2Scarlett.dll` 复用 `PatchAffinityImports`；新增先宿主初始化、后动态加载模拟模块的亲和度掩码回归测试。

### 1.3 [P2] `xmem.def` 零调用历史导出 `@9` 清理与外部 Pass 查询失败输出清零
- **源码证据**：
  - 五仓全量扫描确认 `boxpcxs/xmem/xmem.def` 导出 `@9 XMemCompatHasSystemProfileHooks`（`xmem/xmem_compat.cpp`）已无任何生产或测试调用方（注：`@19 XMemCompatQueryPageGuardInfoEx` 仍由 `d3d12_xs/memory/scarlett_write_watch_journal.cpp` 动态解析调用，必须保留）。
  - `boxpcxs/common/scarlett_native_unwrap.h` 中 `TryQueryScarlettExternalPassContext` 在 `AcquirePassView` 失败返回 `false` 分支未对输出结构体执行 `out = {};` 清零（与同文件其余 `Try*` 契约不一致）。
- **可执行设计与验收**：复核五仓零引用后移除 `@9 XMemCompatHasSystemProfileHooks` 并同步 `xmem` ABI 单测；在 `TryQueryScarlettExternalPassContext` 入口或失败分支统一清零 `out`。

---

## 2. 虚拟/物理内存、DirectStorage 与归档 I/O 链路（XMem / XCRDAPI）

### 2.1 [P1] `XCRDAPI` SDK `BCPack.dll` 全局锁串行与无锁原生 BC6H/BC7 切换门禁
- **源码证据**：`boxpcxs/xcrdapi/xcrdapi_decompress.cpp:67-110, 438-443`（`BCPack.dll::BCPackDecompress` 无实例句柄且 SDK 未承诺并发重入，`TryDecodeBcPackIntoSEH` 以全局 `SRWLOCK g_sdkBcPackLock` 串行化冷缓存 BC6H/BC7 解压；无锁 clean-room BC6H/BC7 rANS 解码核位于 `scarlett_bcpack_decoder.cpp:2870-2881`，已通过 472 条真实归档请求逐字节对照）。
- **可执行设计与验收**：保持 SDK 模式下的互斥保护；在关闭 `BcPackDiskCache` 与占位回退的相同实机流式镜头下，使用 `--sdk-bcpack` 与 `--verify-native-queue` 完成真实归档全量 BC6H/BC7 逐字节一致性、多线程吞吐与队列延迟对照后，将默认后端切换至无锁原生解码核。

### 2.2 [P1] `XMem` `mappingLock` 锁外按需提交、只读虚拟区锁拆分与扁平页槽值表化
- **源码证据**：
  - `boxpcxs/xmem/xmem_physical.cpp` 在排他 `state.mappingLock` 内仍执行 `BatchCommitDemandSectionsLocked` 与首次 `EnsurePersistentView`；`xmem_internal.h` / `xmem_compat.cpp` 的只读 `state.virtualRegions` 查询仍共用 `mappingLock`。
  - `PlaceholderRegion::mappedPageViews` 存储 `ActiveMappingTable::const_iterator`，未映射 64 KiB 池页及 `VisitLogicalPoolAliasesLocked` / `VisitPhysicalRangeLocked` 仍回退 `state.activeMappings.upper_bound` 红黑树查找。
- **可执行设计与验收**：
  - 固定 `pinnedSections` 生命周期后，将 `BatchCommitDemandSections` 与首次 `EnsurePersistentView` 前移至获取排他 `mappingLock` 之前，并将 `state.virtualRegions` 拆至独立 `virtualRegionLock`（严禁将 `SectionBlock::EnsurePersistentView` 改为滑动窗口视图，以保护无锁写出指针生命周期并避免 VAD/TLB 抖动）；
  - 将 64 KiB 托管池 `mappedPageViews` 升级为内联 PFN/Section/保护标志的扁平值数组 `PoolPageSlot[]`，未映射槽 O(1) 直接判空，`xmem_test.exe` 全绿。

### 2.3 [P1] `XCRDAPI` 同归档句柄无锁偏移并发读取、邻接小读合并与链接优化对齐
- **源码证据与实机影响**：
  - 在 `play_performance_20261211_015652_130` 中，79 个 `.rpf`/`.ttpf` 归档文件保持共享打开，墙壁/场景高清贴图流式请求并发落入同一归档句柄；但 `boxpcxs/xcrdapi/xcrdapi_file.cpp` 对同一文件句柄使用互斥锁包裹 `SetFilePointerEx + ReadFile` 串行读取，使 NVMe 多队列并发退化为单文件单队列串行 I/O！
  - 此外 `xcrdapi_decompress.cpp:1012, 1031` 对同归档邻接小请求逐条发独立读取，`xcrdapi_bcpack_cache.cpp:546-553`（`EnqueueWrite`）冷缓存写盘逐块 `new uint8_t[srcSize]` 分配；`xcrdapi/build.ps1:69, 75` 与 `xg_xs/build.ps1:26, 34, 40` 未显式声明 `/Gy` 与 `/OPT:REF /OPT:ICF`。
- **可执行设计与验收**：
  - 将 `xcrdapi_file.cpp` 常规文件读取改为携带显式 64 位文件偏移的 `OVERLAPPED` `ReadFile`（无需修改文件指针、零每句柄互斥锁，多线程可对同一 `.ttpf`/`.rpf` 句柄并发下发读取；非磁盘特殊句柄保留互斥回退）；
  - 按同文件句柄、同优先级、邻接间隔 `<= 64 KiB` 且总长 `<= 4 MiB` 评估有界合并预读（保留每请求独立错误码、长度、取消与完成顺序），冷缓存写队列改用有界缓冲池，并统一补齐 `/Gy` 与 `/OPT:REF /OPT:ICF`。

### 2.4 [P2] 三套 TLS UMA 区间缓存统一（每线程 `309 KiB -> <= 96 KiB`）与 `XMem` 巨型文件拆分
- **源码证据**：
  - `d3d12_xs/uma_upload/uma_upload_memory.h:417-437`（`20 KiB`）与 `d3d12_xs/srv_backing/srv_backing_layout.h:136-156, 280-304`（`160 KiB + 129 KiB = 289 KiB`）构成每线程 `309 KiB` 重复 TLS 页区间缓存；`xmem/xmem_state.cpp` 的 `t_fastUmaMru` 仅 1 槽，在流式 Pool A / Pool B 双池交替查询间互相驱逐。
  - `xmem/xmem_compat.cpp`、`xmem_state.cpp`、`xmem_physical.cpp` 与 `xmem_internal.h` 单文件体量过大。
- **可执行设计与验收**：将 `t_fastUmaMru` 扩为 4 槽，合并 `d3d12_xs` 双套 TLS UMA 缓存为 `d3d12_xs/memory/` 单一组件（每线程 TLS `<= 96 KiB`）；按职责将 `xmem` 拆分为 `fast_pools`、`veh_faults`、`gpu_page_mappings`、`layout_lease`、`metadata_watch` 独立 TU。

---

## 3. 图形外部桥接（FidelityFX）与 `d3d12_xs` 编译架构耦合

### 3.1 [P2] FidelityFX 运行时编译单元拆分与未知格式提示防御
- **源码证据**：`50bef3d` 已抽离内联 HLSL 与共享外部 Pass 查询并移除冗余 `ffx_xbox_control`，但 `boxpcxs/amd_fidelityfx_xbox/ffx_xbox_runtime.cpp` 仍将上下文生命周期、回退/输入解包、探针落盘与 SDK 派发集中在单文件；且 `NeedsPackedHdrUnpack` 要求调用方显式填入 `FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP`，若 `description.format == UNKNOWN (0)` 而底层 `ScarlettResource::OriginalFormat()` 为 `R9G9B9E5` 时不会自动触发解包。
- **可执行设计与验收**：按上下文管理、输入解包/回退、探针诊断与派发拆分 `.cpp` 编译单元；当 `formatHint == 0` 时回退参考 `ScarlettResource::OriginalFormat()`；复验 WARP 与真实供应商 SDK 派发及退役顺序。

### 3.2 [P2] `d3d12_xs` 巨型头文件高扇出包含解耦
- **源码证据**：`boxpcxs/d3d12_xs/core/d3d12_xs_internal.h:17, 28-31` 与 `d3d12_xs/scarlett_present.h:20, 487-492`——`scarlett_present_capture.h`（109 KB 抓帧诊断实现）因 `ScarlettPresenter::CopySlot` 按值内嵌 `std::array<ScarlettPresentCapture, 3> captures` 及 `PushRecentOpTrace` 内联引用被传递包含进 80+ 个 TU（实际仅 7 个生产 `.cpp` 与 2 个测试 `.cpp` 消费）；`scarlett_descriptor_bridge.h`（316 KB）被 54 个 TU 包含；`uma_upload/*.h`（209 KB 纯 `inline`，0 个 `.cpp`）被 43~69 个 TU 包含。
- **可执行设计与验收**：拆出轻量 POD 头 `scarlett_capture_types.h`（仅含 `ScarlettCaptureFrame`、`ScarlettGbufferCaptureDsvView` 与 `ScarlettPresentCapture` 前置声明），将 `ScarlettPresenter::CopySlot::captures` 改为延迟分配的 `std::unique_ptr<std::array<ScarlettPresentCapture, 3>>` 并将 `PushRecentOpTrace` 下沉至 `d3d12_xs_cmdlist_core.cpp`，切断 `scarlett_present.h -> scarlett_present_capture.h`（同时移除 `d3d12_xs_cmdlist_graphics_state.cpp:3` 的无用包含）；后续分步下沉 `uma_upload.cpp` 与 `descriptor_bridge_internal.h`。修改抓帧实现时增量重编 `.obj` 数下降 `85%+`。

---

## 4. 离线着色器转译器（`victory-shader`）与运行时 PCSH 管线契约

### 4.1 [P1] PCSH 自产 DXIL 显式原子元数据增补与 Buffer/Texture 原子精确判别
- **源码证据**：`boxpcxs/d3d12_xs/translated/translated_shader_cache.cpp`（`DxilWriteScanner` / `ScanDxilWrites`）在加载自产 `.pcshp` 着色器时仍需运行时扫描 DXIL Bitcode 识别 UAV 写与原子操作，且 `atomic_ = true` 仅记录布尔值，未在操作码层区分 Buffer 与 Texture 原子目标。
- **可执行设计与验收**：在 PCSH 记录头与 `victory-shader` 发射端增补已验证的显式 UAV 写 / Buffer 原子 / Texture 原子位掩码，使自产 PCSH 条目省去运行时 `ScanDxilWrites` Bitcode 扫描（仅外部裸 DXIL 保留 `dxbc_bitcode_parser.cpp` 后备），以真实 Buffer/Texture 原子着色器校验屏障与 GPU 输出一致性。（注：`victory-shader` 中 `ray_query.rs` 三角形真实法线与 `resource.rs` `s_lshl1..4_add_u32` 动态视图修复统一在[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1.1–§1.2 追踪。）

### 4.2 [P2] Victory 测试宿主根签名对齐
- **源码证据**：`boxpcxs/tools/shader_cache_transcoder/crates/victory-shader/src/emit/host.rs::root_signature_for` 固定为每阶段根常量并以 `D3D12_ROOT_DESCRIPTOR_FLAG_NONE` 生成根描述符。
- **可执行设计与验收**：核对与 `d3d12_xs` 运行时共享的根参数顺序、描述符 flags 与根成本边界，使用超过根常量容量的真实着色器验证根 CBV 回退路径。

---

## 5. 音频栈、GDK 运行时与输入子系统（Audio / XGameRuntime / GameInput）

### 5.1 [P1] `GameInput` 混合提供者（原生 + 虚拟设备）读取回调合并
- **源码证据**：`boxpcxs/gameinput/gameinput.cpp:1443-1451`（`RegisterReadingCallback`）在宿主机存在原生 `IGameInput` 提供者时，对显式指定 `virtualDev_` 返回 `E_NOTIMPL`，对 `dev == nullptr` 的全局回调仅转发给原生接口而漏发虚拟手柄/键鼠映射读数（仅在 `native == nullptr` 时才走 `c6073a1` 新增的 `RegisterVirtualReadingCallback`）。
- **可执行设计与验收**：混合模式下按设备过滤与输入种类合并原生与虚拟两个提供者的读数回调，保持时间戳单调顺序，并由统一外部 `GameInputCallbackToken` 联动完成 `StopCallback` 与阻塞式 `UnregisterCallback`；覆盖双提供者并发投递、回调重入与设备释放测试。

### 5.2 [P2] `XGameRuntime` 包身份与 PLS 空间查询按需缓存
- **源码证据**：`boxpcxs/xgameruntime/xgr_title_storage.h::ReadLocalPackageId` 仍按次查询包身份，`xgr_services.cpp::PlsGetSpaceInfo` 仍遍历目录树统计字节。
- **可执行设计与验收**：先采样实机调用频率与 I/O 耗时；仅在完整覆盖运行期配置切换、外部写入、重命名与删除失效通知后，才缓存目录身份或已用空间计数。

### 5.3 [P2] `XAudio2` 1ms 定时器租约共享与标题线程 MMCSS 生命周期配对
- **源码证据**：`boxpcxs/xaudio2_9` 仍独立请求 1 ms 系统定时器（`AcpHal` 与 `WASAPI` 已在 `e5716a8` 通过共享音频后端复用租约）；标题线程调用的 `common/audio_rt_common.h::BoostAudioThreadPriorityOnce` 尚无线程退出回调配对执行 `AvRevertMmThreadCharacteristics` 释放 MMCSS 句柄。
- **可执行设计与验收**：评估 `xaudio2_9` 在保持独立加载前提下复用共享定时器租约；通过 `FlsAlloc` 析构回调（或 TLS 侧车析构器）在标题音频线程退出时自动调用 `AvRevertMmThreadCharacteristics` 归还句柄。

---

## 6. 构建系统、启动器、Runner 与遥测诊断工具链

### 6.1 [P1] `Resolve-BoxPcXsBuildJobs` 构建并发上限违背主机半物理核红线 & 性能剖析预设对齐
- **源码证据**：
  - `boxpcxs/tools/ModuleBuildCommon.ps1:87-100`（`Resolve-BoxPcXsBuildJobs`）当前按 `[Environment]::ProcessorCount - 1` 钳制并行度（在 16 物理核 / 24 逻辑线程宿主机上放行至 `23` 并发，违反仓库“构建、转译与预热并发合计最多使用物理核心二分之一（8 核）”的硬约束）。
  - `vicebox/runner-manifest.json:72` 默认设置 `"PC_COMPAT_D3D12_PHASE_PROFILE": "0"`，导致用户在开启被动性能采集脚本（如 `play_performance_20261211_015652_130/collect_performance.py`）想做性能报告剖析时，进程内 `phase_profile` / `compute_subphase` / `phase_profile_exec` 耗时全部保持 `0.00ms` 未采集状态。
- **可执行设计与验收**：
  - 在 `Resolve-BoxPcXsBuildJobs` 中查询物理核心数并将默认及最大构建并行度严格钳制至 `max(1, floor(PhysicalCores / 2))`（物理核查询不可用时按 `floor(LogicalProcessors / 3)` 或上限 `8` 保守回退）；
  - 在 `boxpcxs-runner` 被动实机入口区分“纯基准验收模式（`PHASE_PROFILE=0`）”与“子阶段性能剖析模式（`--phase-profile` 自动注入 `PC_COMPAT_D3D12_PHASE_PROFILE=1` 并在报告头显式标注插桩状态）”，避免剖析运行漏采子阶段计时。

### 6.2 [P1] 同配置启动性能单变量隔离与标题退出行为
- **实测边界与源码证据**：对 `boxpcxs-runner/diag/launch_diag.cpp` 与 `boxpcxs-runner/mapped/launch_mapped.ps1` 崩溃守护模式的开销评估，必须在相同 Shader Pack、`.psolib` 状态与实际工作量的 Release 条件下分别单变量测量 Win32 调试堆（`_NO_DEBUG_HEAP=1`）与 `PC_COMPAT_TRACE` 的独立影响，并验证致命 AV、栈溢出与退出事件完整捕获（`WM_CLOSE` 15 秒宽限期超时后结束子进程与映射目录清理继续独立保持验证）。
- **冷启动 Upscaler Off 断点**：`verify_audit_current_performance_20261211` 在 13.875 秒触发标题 `INT3` 并以 `0x80000003` 退出，设备移除原因为 `S_OK`。该地址与 12 月 9 日 `startup-allocator-new` 和 `game_control_prev_xmem_20261209` 的崩溃日志一致。同套 DLL、Shader Pack 和存档副本以 FSR Quality 重试后进入 3D。Off 的 FFX 快照显示 `rt_pool_hook=0 rt_pool_mb=0`，FSR 重试显示 `1/384`。`host/exe_loader.cpp::InitializeTitleRuntime` 只为已加载的 FFX DLL 注册标题钩子。复验两种冷启动的 DLL 加载、RT 池分配和标题分配器余量时序，再决定注册入口的调整。

### 6.3 [P1/P2] 派生 EXE 每次启动重复 SHA-256/重写与全镜像 `std::memcmp` 缺页扫描收敛
- **源码证据**：
  - `boxpcxs-runner/mapped/launch_mapped.ps1:686-696, 840-864` 每次启动对 `176.4 MiB` 主程序计算双端 SHA-256 并新建随机 `bpx-<guid>.tmp` 重写派生镜像、退出即删。
  - `boxpcxs/host/exe_loader.cpp:246-255` 与 `boxpcxs/host/pe_image.cpp:301-338`（`ValidatePreparedExecutable`）对两份 `176.4 MiB` 映射视图做整文件 `std::memcmp`（约 `352.8 MiB` 顺序映射页扫描）。
- **可执行设计与验收**：持久化复用派生镜像时必须严格绑定源镜像强身份、宿主补丁器版本、原子替换回滚、并发实例隔离及同目录 DLL 搜索等价性（严禁仅凭时间戳跳过内容完整性保证）。

### 6.4 [P2] PSO 预热独立诊断入口 `precompile_shaders.exe` 收敛
- **源码证据**：`boxpcxs-runner/pipeline/precompile_shaders/Precompile-Shaders.ps1:58-66, 118-222` 常规预热已走 `boxpcxs-host.exe` 导出，但 `-Adapter`、`-Warp`、`-Force`、`-ForceSave`、`-Inspect`、`-IncludeStaticSamplers`、`-BuildOnly` 分支仍回退单独编译直接链接 `d3d12_xs/translated/*.cpp` 私有源码的 `precompile_shaders.exe`。
- **可执行设计与验收**：在 `boxpcxs-host` 预热导出契约补齐显式适配器选择、WARP、强制重编与只读 `Inspect` 参数后，退役独立 `precompile_shaders.exe` 构建链路。

---

## 7. 跨模块验收条件

- **正确性优先与单变量隔离：** 任何性能优化不得破坏资源代次、PFN 映射一致性、跨队列 fence 顺序或 ABI 兼容；跨模块改动须与[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1 视觉故障修复分批独立提交与验证。
- **同条件 Release 基准：** 性能验收必须固定场景路线、Shader Pack、`.psolib` 冷热及实际 Draw/Dispatch/Indirect 工作量，在无调试器、`PC_COMPAT_TRACE=0`、`PC_COMPAT_D3D12_PHASE_PROFILE=0` 下采集 CPU/GPU P50/P95/P99、Working Set、Private Commit 与 GPU 驻留。
- **ABI 裁剪安全：** 任何导出序号或兼容函数移除前必须通过五仓全量引用扫描、SDK ABI 单测及托管/原生双模式启动回归。
- **主机资源红线：** 构建、`victory-shader` 转译与 PSO 预热并发合计最多使用物理核心的二分之一（16 物理核宿主机上限 8 核）。
