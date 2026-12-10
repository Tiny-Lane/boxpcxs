# BoxPCXS 全系统架构边界与冗余链路审计报告

> **基线（2026-12-10）：** `boxpcxs@f257e56`（含当前工作区 `scarlett_vram_budget` 删除后的未提交变更）、`boxpcxs-runner@53dc7a5`、`vicebox@a303c9c`、`xbox-voxel-demo@e1e15ca`、`xbox-voxel-demo-runner@16586af`。
> **职责边界：** 本文维护跨五仓全系统（宿主/公共契约/Title Hooks、XMem/XCRDAPI/XG_XS、音频五模块栈/GDK/GameInput、HWRT/FidelityFX/D3D12 未归档边界、`victory-shader` 离线转译契约、Runner/Launcher/构建与诊断工具链）现存的**架构调整项与冗余链路**。D3D12 内部已建档的实机渲染正确性、Queue/Descriptor/UMA 热路径性能与宽派发专项分别由 [D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md)、[D3D12 架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)、[宽派发专项](WIDE_DISPATCH_PLAN_20261209.md) 独立维护，本文零重复登记。

---

## 1. 跨仓控制面、宿主加载与公共契约边界（Host / Common / Title Hooks / Config）

### 1.1 [P0] 运行时配置三轨分裂、F1 写盘抹除 `[Launcher]` 配置与每帧 PEB 环境变量轮询
- **分类**：跨仓架构分裂 / 冗余链路 / 配置数据丢失
- **源码证据**：
  1. `vicebox/launcher_gui/Services/SettingsStore.cs:165-207`、`IniDocument.cs:60-154`：WPF 启动器以行保留方式读写 `vicebox/config/pc_compat_settings.ini`，除共享节外还将 14 个启动器专属键（`resolutionScale`、`fsrSharpness`、`vsync`、`translatedShaderPack`、`psoCacheDir`、`shaderPrewarm`、`gpuUploadHeap`、`inPlaceHeap`、`lazyTranslatedPso`、`noDebugger`、`debugLayer`、`traceLog`、`runTimeout`、`gameInputScript`）保存在同一文件的 `[Launcher]` 节，并通过 `PC_COMPAT_CONFIG_PATH` 传给运行时。
  2. `boxpcxs/common/pc_compat_config.h:658-707, 753-821, 940-957`（`SerializeConfigIni`、`SaveConfig`、`UpdateRuntimeConfig`）与 `boxpcxs/d3d12_xs/overlay/f1_control_panel.cpp:1615, 2147`：游戏内按 F1 切换任一开关并保存时，`SerializeConfigIni` 从头格式化仅含 `[Console]`、`[Upscaler]`、`[Overlay]`、`[ShaderPrewarm]` 四节的文本，`SaveConfig` 以 `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)` 整体覆写原文件，不保留任何未知节或键。
  3. `boxpcxs/d3d12_xs/overlay/f1_control_panel.cpp:1589, 1598`、`boxpcxs/amd_fidelityfx_xbox/ffx_xbox_game_hook.cpp:294-395, 596-655` 与 `ffx_xbox_runtime.cpp:566-595`：`amd_fidelityfx_xbox` 不读 `pc_compat_settings.ini`，而在 `<TitleDir>\pc_compat_upscaler.ini`（映射盘 `G:\` 对应 `vicebox/runner/work/mapped_root/pc_compat_upscaler.ini`，当前磁盘已有残留）维护第二套 `[fsr]` INI（非原子 `CREATE_ALWAYS` 覆写且漏写 `rt_pool_mb`），再调用 `SetEnvironmentVariableW(L"PC_COMPAT_UPSCALER_MODE", ...)` 篡改进程环境变量反向同步。
  4. `boxpcxs/common/pc_compat_config.h:895-938`（`GetConfigStore`、`GetRuntimeConfig`）与 `f1_control_panel.cpp:1701-1703`：头文件 `inline` 函数内定义 `static ConfigStoreState s_store` 使 `d3d12_xs`、`amd_fidelityfx_loader_xbox`、`xmem`、`xgameruntime` 各自持有独立静态缓存；且 `GetRuntimeConfig()` 在 `store.initialized == true` 命中缓存后，第 `917` 行每次调用仍无条件执行 `ApplyEnvOverrides(copy)`（触发 5 次 `GetEnvironmentVariableW` PEB 锁查表与堆分配）。紧凑 HUD 在 `DrawCompactOverlayLocked` 每帧 `PresentX` 调 `GetActiveConsoleHardwareSpecs()` 回退进入 `GetRuntimeConfig()`；同时 `LaunchSessionService.cs:147` 注入的 `PC_COMPAT_OVERLAY_ENABLED=1` 会在每次 `GetRuntimeConfig()` 读取时反过来覆盖 `UpdateRuntimeConfig` 已修改的内存状态。
  5. `boxpcxs/xmem/xmem_state.cpp:2164-2181`（`XMemState::InitWorkingSetQuotas`） vs `pc_compat_config.h:82, 300-320, 959-970`：`xmem.dll` 自建 `GetEnvironmentVariableA("PC_COMPAT_CONSOLE_PROFILE", ...)` 解析且不读 INI，仅识别 `"XSS"`/`"Lockhart"`，其余值（含启动器默认导出的 `"Auto"`、`"XboxSeriesS"`、`"6"` 或未设环境变量）一律按 **XSX**（13824 MiB）初始化配额；而 `pc_compat_config.h` 默认返回 **XSS**（8192 MiB，`L968` 异常分支又返回 `XSX`）。
  6. `boxpcxs-runner/mapped/launch_mapped.ps1:707-733`、`vicebox/launcher_gui/ViewModels/MainViewModel.cs:175-205`、`d3d12_xs/core/queue_state/scarlett_present_impl.cpp:288-302` 与 `amd_fidelityfx_xbox/ffx_xbox_control.h:178-196`：CLI `run.ps1 -Action play` 仅解析 INI 中 3 个键，忽略 `[Launcher]` 内 `vsync`、`fsrSharpness`、`gpuUploadHeap` 等 10+ 项配置；GUI `ResolutionScale` 连续滑块从未传给任何 CLI/环境变量；若 `amd_fidelityfx_loader_xbox.dll` 晚于首帧 Splash `PresentX` 加载，`initialUpscalerSynced` 在同步失败时即被永久置 `true` 导致 HUD 显示 `Off` 而底层运行 FSR3；动态缩放导出 `@8/@9/@10` 与 `FfxWriteInternalRenderResolution` 全仓无调用方。
- **风险与冗余成本**：
  - 用户在游戏内 F1 面板保存任意设置后，`pc_compat_settings.ini` 中全部 14 项启动器配置被永久抹除；保存超分设置还会抹除 `rt_pool_mb` 并在 `mapped_root` 留下跨会话污染的 `pc_compat_upscaler.ini`。
  - 默认配置（`consoleProfile=Auto`）下，`xgameruntime`/`d3d12_xs`/`GlobalMemoryStatusEx` 宣告 **XSS（8 GiB）**，而 `xmem.dll` 按 **XSX（13.5 GiB）** 分配工作集配额，产生跨模块硬件画像脑裂。
  - 默认开启 HUD 时渲染线程每帧 `PresentX` 无谓执行 6 次 Win32 PEB 锁环境变量查询，且内存态 HUD 开关修改被启动环境变量反向覆盖。
- **可执行设计**：
  1. **单一 INI 真源与未知节保留合并**：废除 `<TitleDir>\pc_compat_upscaler.ini` 与 `SetEnvironmentVariableW` 胶水同步，将 `fsrSharpness`、`hookGame`、`rtPoolOverrideMb` 并入 `pc_compat_settings.ini` 的 `[Upscaler]` 节；`pc_compat_config.h::SaveConfig` 改为读取原文件保留非受管节（如 `[Launcher]`）与注释、仅原位更新受管节键并原子替换（或将 `[Launcher]` 拆至独立的 `vicebox/config/launcher_settings.json`）。
  2. **修复 `GetRuntimeConfig` 缓存与主机画像统一**：仅在首次初始化 `store.cached`（及显式 `ReloadRuntimeConfig`）时应用一次磁盘 INI + 环境变量覆盖，稳态 `GetRuntimeConfig()` 在 `SrwSharedGuard` 下 O(1) 返回 `store.cached`（零系统调用）；`GetActiveConsoleHardwareSpecs()` 启动期一次性静态缓存；`xmem_state.cpp:2166` 直接调用 `pc_compat::GetActiveConsoleProfile()`，并将 `pc_compat_config.h:968` 异常回退统一为 `ConsoleProfile::XSS`、`launch_mapped.ps1` 遇 `Auto` 回退至 `manifest.defaults.console_profile`。
  3. **对齐 CLI/GUI 与延迟同步**：`launch_mapped.ps1` 补齐 `[Launcher]` 运行时开关解析；GUI `ResolutionScale` 改为只读联动展示 `UpscalerQuality` 对应固定缩放比；`OverlayRuntime::BuildFrameData` 仅在 `ApplyFsrXboxControl` 返回 `true` 后才锁存 `initialUpscalerSynced`，决定接通或裁撤未使用的 `@8/@9/@10` 导出。
- **验收条件**：
  - 含 `[Launcher]` 14 个键与 `rtPoolOverrideMb` 的 `pc_compat_settings.ini` 经 F1 面板保存后，非受管键值 100% 完好，`mapped_root` 下零 `pc_compat_upscaler.ini` 生成。
  - 预设 `PC_COMPAT_OVERLAY_ENABLED=1` 后调用 `UpdateRuntimeConfig` 关闭 HUD，后续 `GetRuntimeConfig().overlayEnabled == false`；稳态 `PresentX` 期间 `GetEnvironmentVariableW` 调用为 0 次/帧。
  - `PC_COMPAT_CONSOLE_PROFILE` 为未设置、`Auto`、`XboxSeriesS`、`6` 时，`xmem`、`xgameruntime`、`d3d12_xs` 判定的主机画像 100% 一致。

### 1.2 [P0] Title Hooks 提前发布竞态、无挂起 `.text` 热补丁、VEH/静态补丁互踩与未钉住模块卸载 UAF
- **分类**：架构边界需调整 / 并发与生命周期缺陷 / 双轨实现
- **源码证据**：
  1. `boxpcxs/xmem/xmem.cpp:188-250`（`EnsureTitleHooksLoadedOutsideDllMain`）：第 `206` 行在调用 `BoxPcXsLoadTitleHooksFromEnv()` 及安装任何 CPU ISA / XMem / FFX 补丁**之前**，提前执行 `g_titleHooksInitialized.store(true, std::memory_order_release)`。
  2. `boxpcxs/amd_fidelityfx_xbox/ffx_xbox_game_hook.cpp:420-432` & `vicebox/title_hooks/vicebox_ffx_hooks.cpp:186-205`：前者第 `425` 行用无锁等待的 `g_titleHooksEnvProbed.exchange(true)` 放行并发线程；后者 `IsVerifiedTitleHost` 在 `TitleModule() == nullptr`（`boxpcxs-host` 映射游戏映像前）时把 `g_ffx.verifiedHost` 永久写死为 `-1`。
  3. `boxpcxs/cpu_isa_compat/cpu_isa_compat.cpp:2989-3044, 3077-3137, 3303-3342` vs `570-800`：VEH 动态补丁持有 `g_dynPatchLock` 并调 `SuspendOtherThreadsLocked`；而静态补丁 `PatchLeafFunctionInPlace` / `PatchByteSitesInPlace` / `TryInstallSse4aInsertqSitesInModule` 及 `vicebox_ffx_hooks.cpp:381`、`vicebox_fps_hooks.cpp:357`、`vicebox_xmem_audit.cpp:218`（且无重入幂等保护）均在不挂起其他线程的情况下直接 `VirtualProtect(RWX)` + `memcpy` + 尾部填充 `0xCC`。若线程在首次触发 `xmem` 4 个入口前先命中 1 次 `MWAITX` 触发 VEH 单点补丁，后续 `PatchByteSitesInPlace:3101-3108` 整函数 948B SHA-256 校验失败，导致同函数其余 3 处 `MWAITX` 静态补丁整批放弃。
  4. `boxpcxs/common/title_hooks_abi.h:163-164, 174-204`、`xbox-voxel-demo/hook_client.h:23-37`、`d3d12_xs/memory/scarlett_memory_domains.cpp:1073-1086`、`d3d12_xs/core/d3d12_xs_device_resources.cpp:877-892`：`BoxPcXsLoadTitleHooksFromEnv` 命中 `GetModuleHandleW` 时不增加引用计数也不 Pin 模块；当 `DemoHookSession` 析构执行 `FreeLibrary` 时，`title_hooks.dll` 被提前卸载，导致 `d3d12_xs` 静态缓存的 `globals` 裸指针、`ffx_xbox` 的 `g_titleHooks` 及游戏 `.text` 内未还原的 XMem 审计 `FF 25` 跳板全部悬垂（UAF）。同时 `ReserveScarlettDisplayMemory` 每次分配无缓存重复调 `BoxPcXsLoadTitleHooksFromEnv()`；若 `xmem` 初始化时 `amd_fidelityfx_loader_xbox.dll` 尚未加载，`xmem.cpp:240` 跳过推送导致游戏启动期 `AllocRtPoolBackingPages` / `GetDefaultUpscalerMode` 钩子漏装。
  5. `title_hooks_abi.h:163` 的 `takeCpuBufferWriteback` 在全五仓 0 实现、0 调用；`scarlett_memory_domains.cpp:1077` 误用 `hooks->structSize < sizeof(BoxPcXsTitleHooksV1)` 校验中间字段 `queryStreamingPageGlobals`，与其他三处 `offsetof` 校验不一致。
- **风险与冗余成本**：
  - 多线程启动期并发进入 `XMemAlloc` 时可跳转进正在填充 `0xCC` 的半补丁 `.text` 引发跨核取指撕裂崩溃；托管模式下映射前过早查询会永久锁死 FFX/流式页钩子；客户端 `FreeLibrary` 直接触发跨 DLL UAF。
- **可执行设计**：
  1. **前置单一安装点与正确锁序**：在 `boxpcxs-host.exe` 的 `RunPreparedExecutable`（映射并绑定身份后、创建游戏主线程前，0 个游戏线程运行态）统一加载并安装全部 Title Hooks（含启动期 FFX 选择/RT 池钩子）；非托管模式下必须在全部补丁安装完毕后才发布 `g_titleHooksInitialized.store(true, release)`，并将 `g_titleHooksEnvProbed` 纳入互斥锁内置位；`vicebox_ffx_hooks.cpp:198` 在 `TitleModule() == nullptr` 时返回 `false` 而不写 `-1`。
  2. **统一补丁协议与模块钉住**：静态补丁复用 `g_dynPatchLock` + `SuspendOtherThreadsLocked` 并感知 `g_dynPatchedSites` 已打过单点补丁的期望字节以完成剩余站点幂等补丁；`BoxPcXsLoadTitleHooksFromEnv()` 内部统一 `GET_MODULE_HANDLE_EX_FLAG_PIN` 钉住模块并缓存已校验指针；`InstallTitleXMemProbes` 增加原子幂等守卫。
  3. **清理 ABI 死字段**：移除无消费者的 `takeCpuBufferWriteback`，在 `title_hooks_abi.h` 提供统一宏 `BOXPCXS_TITLE_HOOK_HAS(hooks, field)`（基于 `offsetof + sizeof`）替代手写 `structSize` 比较。
- **验收条件**：
  - 8 线程并发首调 `XMemAlloc` + 先触发 1 处 `MWAITX` VEH 后调用 `TryInstallByteSitesPatchInModule` + `TitleModule() == nullptr` 前置探测后映射游戏 + 外部 `LoadLibrary`/`FreeLibrary` 循环测试全部零撕裂、零 UAF、补丁 100% 生效。

### 1.3 [P0] `common/system_profile_hooks.h` 跨 `xmem.dll` 与 `xgameruntime.dll` 双实例 IAT 串联、托管模式漏装与卸载悬垂
- **分类**：静态多实例重复实现 / 架构边界需调整
- **源码证据**：
  1. `boxpcxs/common/system_profile_hooks.h:10-33, 176-229`：头文件内匿名命名空间定义 `g_hookedSlots`（`PatchTable<64>`）与 `g_origRegOpenKeyExW` / `g_origGlobalMemoryStatusEx`，同时被 `boxpcxs/xmem/xmem.cpp:3, 204, 598-615` 与 `boxpcxs/xgameruntime/xgr_system.cpp:5, 506-562` 包含。
  2. `xgameruntime` 仅单向检查 `xmem.dll!XMemCompatHasSystemProfileHooks()`，而 `xmem.dll` 从不检查 `xgameruntime.dll`；且 `xgr_system.cpp:513` 在 `WalkModuleImports` 完成 IAT 改写前提前 `g_hooksInstalled.exchange(true)`，第 `528` 行仅一次性检查 `Bink2Scarlett.dll`。
  3. `boxpcxs/xgameruntime/xgameruntime.cpp:205-209, 245-272`：托管模式下 `DllMain` 时 `TitleModule() == nullptr`；游戏启动后命中本地 Mock 的 `QueryApiImpl`（`Users`/`GameSave`/`Store`/`AnalyticsInfo`/`DisplayMode`/`Package`/`GameUI`/`PLS`）在第 `256-264` 行直接 `return BuildStub(...)`，完全跳过第 `266` 行 `EnsureReal() -> InstallSystemProfileHooks()`。
- **风险与冗余成本**：
  - 若 `xgameruntime` 先装 IAT Hook、`xmem` 后装，`xmem` 会串联覆写同一批 IAT 槽并将 `xgameruntime!Hooked*` 存为 `xmem::g_orig*`；每次系统调用穿两层跳板，且一旦 `xgameruntime.dll` 被 `FreeLibrary`（`iat_patch.h:55` 因槽位已被 `xmem` 覆写而拒绝还原），下次调用 `GlobalMemoryStatusEx` / `RegOpenKeyExW` 直接跳入已卸载代码页崩溃。
  - 托管模式下若游戏在首调 `xmem` 前先通过 GDK 静态库直调主模块 IAT `RegOpenKeyExW("...\OEM\ConsoleMode")` 或 `GlobalMemoryStatusEx`，将读到未伪装的 PC 主机状态。
- **可执行设计**：
  - 将主模块 `system_profile` 与亲和度 IAT Hook 收归单一权威所有者（托管模式由 `boxpcxs-host.exe` 或 `xmem.dll` 在进入游戏入口前同步安装并自钉住模块；`xgameruntime.dll` 仅在进程内未加载 `xmem.dll` 的独立单测场景下回退安装，或改为调用 `xmem.dll` 导出触发安装，并用互斥锁完成态替代提前 `exchange(true)`）。
- **验收条件**：
  - 验证“`xgameruntime` 先调用 -> `xmem` 后调用 -> `FreeLibrary(xgameruntime.dll)` -> 调用 `GlobalMemoryStatusEx`”无双层串联且不崩溃；`boxpcxs-host.exe` 托管模式下游戏入口首条指令前 `ConsoleMode` 与内存上限即已生效。

### 1.4 [P0] `page_audit_ring.h` 与 `vicebox_xmem_audit.cpp` 的 `kXMemOpBuddyFree` 跨仓枚举漂移（`8u` vs `9u`）
- **分类**：跨仓 ABI 契约断裂
- **源码证据**：
  - `boxpcxs/page_audit_ring.h:24`：`kXMemOpBuddyFree = 8u`。
  - `vicebox/title_hooks/vicebox_xmem_audit.cpp:15, 190`：未包含共享头，硬编码 `constexpr uint32_t kXMemOpBuddyFree = 9u;` 写入 `recordAuditEvent`。
  - `boxpcxs-runner/diag/launch_diag.cpp:274, 435`：按 `pc_compat::kXMemOpBuddyFree`（`8u`）格式化 `"BuddyFree"` 并执行 `0x10000ull << ord` 高阶 Buddy 块跨度命中归因。
- **风险与冗余成本**：
  - 开启 `PC_COMPAT_XMEM_AUDIT_BUDDY_FREE=1` 时，`vicebox_title_hooks.dll` 写入的所有 Buddy 释放事件在崩溃报告中均显示为 `Unknown`，且高阶 Buddy 块非首页偏移（`targetPage > e.va`）的踩踏归因 100% 漏检。
- **可执行设计**：
  - 将 `page_audit_ring.h` 迁入 `boxpcxs/common/page_audit_ring.h`，删除 `vicebox_xmem_audit.cpp:15` 的硬编码 `9u` 并直接引用 `pc_compat::kXMemOpBuddyFree`（附 `static_assert(pc_compat::kXMemOpBuddyFree == 8u)`）。
- **验收条件**：
  - 注入 `ord=2` 的 `BuddyFree` 事件后，对 `va + 0x20000` 运行 `launch_diag` 取证查询可准确命中并输出 `"BuddyFree"`。

### 1.5 [P1] `host/` 静态 TLS 节扫描条件不一致、托管 EXE 参数丢弃与双套 IAT 遍历器分叉
- **分类**：架构边界需调整 / 重复实现
- **源码证据**：
  - `boxpcxs/host/pe_image.cpp:86-88, 226-229` vs `boxpcxs/host/static_tls.cpp:238-245, 350-352`：`InspectPe` 与 `LocateDeferredTls` 认可任何含 `IMAGE_SCN_MEM_EXECUTE` 的节，但 `BindExecutableTls` 要求同时具备 `IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE` 才修补 `mov reg, gs:[58h]`，随后却无条件将 `*tls->AddressOfIndex` 清零。
  - `boxpcxs/host/main.cpp:92-97`、`exe_loader.cpp:155-205`、`title_identity.cpp:93-94`：`play-exe`（限 `argc == 3`）与 `run-prepared-exe`（限 `argc == 4`）丢弃所有附加命令行参数，`TitleCommandW/A` 硬编码仅含程序路径。
  - `boxpcxs/host/title_identity.cpp:96-150` vs `boxpcxs/common/iat_patch.h:82-127`：两套独立 IAT 遍历器——`common/iat_patch.h` 缺少 `NumberOfRvaAndSizes` 与 `SizeOfImage` RVA 越界校验，而 `title_identity.cpp:113, 150` 在 `IMPORT` 目录 `Size` 不含末尾 20B 空描述符时误判 `E_INVALIDARG`。
- **风险与冗余成本**：
  - 含 `IMAGE_SCN_MEM_EXECUTE` 但未标 `IMAGE_SCN_CNT_CODE` 的节会漏打 TLS 槽位重写补丁却被清零 `_tls_index`，导致读写宿主 slot-0 TLS 破坏内存；托管模式无法向游戏传递引擎启动参数。
- **可执行设计**：
  - `static_tls.cpp:239` 统一按 `(section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0` 扫描；为 `play-exe` / `run-prepared-exe` 增加 `--` 尾部参数透传至 `TitleCommandW/A`；将 RVA 越界校验整合至 `common/iat_patch.h` 并兼容紧凑 `IMPORT.Size`，由 `title_identity.cpp` 统一复用。
- **验收条件**：
  - `host/test_exe.cpp` 新增纯 `IMAGE_SCN_MEM_EXECUTE` 节 TLS 访问用例与 `play-exe <exe> --arg1 "a b"` 的 `GetCommandLineW/A` 用例均通过。

### 1.6 [P2] 闲置 `common/telemetry_file.h` 与 15+ 处手写遥测落盘、多份 SHA-256/哈希/锁/跳板页实现重复
- **分类**：公共基础设施重复实现 / 死代码
- **源码证据**：
  1. `boxpcxs/common/telemetry_file.h:1-129` 全仓 **0 处 `#include`**；而 `d3d12_xs` 与 `amd_fidelityfx_xbox` 在 15+ 处各自手写 `GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", ...)` + 文件追加（其中 `d3d12_xs_cmdlist_core.cpp:102-116` 路径缓冲仅 `MAX_PATH - 20u = 240` 字符）。
  2. SHA-256 重复 3 份：`d3d12_xs/scarlett_sha256.h:13-160`、`cpu_isa_compat/cpu_isa_compat.cpp:349-413`、`vicebox/title_hooks/vicebox_fps_hooks.cpp:104-193`。
  3. 哈希、锁与菜单预热环境变量重复：`common/pc_compat_hash.h` 外仍有 3 份 `SplitMix64`（`scarlett_descriptor_bridge.h:3876`、`scarlett_write_watch_journal.cpp:1008`、`uma_sync_shared.h:43`）与多处手写 FNV-1a；`common/srw_lock.h` 与 `pc_compat_config.h:416-450` 重复；`d3d12_xs/translated/menu_pso_prewarm.cpp:35-53` 在调完 `GetRuntimeConfig()` 后又重复读取解析一遍 `PC_COMPAT_D3D12_MENU_PREWARM`。
  4. 近距跳板页分配器与容量不匹配：`host/static_tls.cpp:79-112`（`AllocateNear`）与 `cpu_isa_compat.cpp:2315-2416`（`AllocateNearTrampolinePage`）重复；`cpu_isa_compat.cpp:83, 193-200` 声明 `kMaxDynPatchedSites = 4096`，但 `g_dynTrampPages` 仅 8 页（最多 `8 * 42 = 336` 个桩），超出后永久退化为每次 `#UD` 异常模拟，且 `Shutdown()` 未释放/重置跳板页。
  5. `xgameruntime/xgameruntime.cpp:184-197` 的 `xgr::Trace` 不检查 `PC_COMPAT_TRACE`，在 `-Playable`（默认 `-NoTrace`）下仍持续调用 `OutputDebugStringA`。
- **风险与冗余成本**：
  - 深层运行目录超过 240 字符时关键命令列表错误遥测静默丢弃；通用标题动态指令补丁超过 336 处时发生断崖式 `#UD` 异常性能退化；`-Playable` 模式承受非预期内核调试输出开销。
- **可执行设计**：
  - 启用并升级 `common/telemetry_file.h`（支持长路径与路径缓存）替换全部 15+ 处手写落盘；将 `scarlett_sha256.h`、`debug_trace.h`、`page_audit_ring.h` 统一归入 `common/` 合并重复 SHA-256 / `SplitMix64` / `SrwLock` / `AllocateNear`；将 `cpu_isa_compat` 动态跳板池改为按需惰性页数组以匹配 4096 站点上限；`xgr::Trace` 接入 `pc_compat::TraceEnabled()`。
- **验收条件**：
  - 全仓仅保留 1 份 SHA-256 与 1 处 `PC_COMPAT_TELEMETRY_FILE` 打开实现；>260 字符路径遥测写入、>400 站点动态跳板分配及 `PC_COMPAT_TRACE=0` 零 `OutputDebugStringA` 单测全部通过。

---

## 2. 虚拟/物理内存、DirectStorage 与 RDNA2 纹理布局链路（XMem / XCRDAPI / XG_XS）

### 2.1 [P0] RDNA2 2D/3D 纹理分配尺寸与上传解铺 Swizzle 三套平行实现漂移
- **分类**：重复实现漂移 / 架构边界需调整
- **源码证据**：
  - `boxpcxs/d3d12_xs/core/d3d12_xs_device.cpp:153-282`（`QueryScarlettTiledAllocation`）
  - `boxpcxs/d3d12_xs/uma_upload/uma_upload_layout.h:43-95`（`ResolveScarlettSwizzleMode`）
  - `boxpcxs/xg_xs/xg_xs.cpp:89-169`（`suggest`）、`boxpcxs/xg_xs/rdna2_tiling.h:340-445`、`boxpcxs/common/rdna2_layout_core.h:472-730`
- **风险与冗余成本**：
  1. **隐式 3D 纹理分配尺寸与上传解铺 Swizzle 冲突**：对 `TEXTURE3D`（`MipLevels == 1, Layout == UNKNOWN, Alignment == 0/64KB`），`QueryScarlettTiledAllocation`（`d3d12_xs_device.cpp:187-224`）隐式提升为 **64 KiB 3D Tiling**（2B 元素 `64x32x16`），而 `ResolveScarlettSwizzleMode`（`uma_upload_layout.h:69`）无条件返回 **`XG_SWIZZLE_MODE_4KB_S`**（2B 元素 `8x16x16`），导致 `GetResourceAllocationInfo` 尺寸与 UMA 上传解铺寻址失配。
  2. **`VAR_*` 编码区间误判与显式 3D Tile 几何漂移**：`d3d12_xs_device.cpp:180-183` 仅排除 `4KB_*_X (20..23)`，误将 `XG_SWIZZLE_MODE_VAR_Z..VAR_R (12..15)` 当作合法 `explicit64KiB`；第 `205-214` 行仅对 `64KB_S`/`64KB_S_X` 使用 `rdna2::tile64KiB_3D`（2B 为 `32x32x32`），将同属 64KB 3D 几何的 `64KB_S_T (17)`、`64KB_D_X (26)` 落入硬编码 `64x32x16`，且将 Thin-3D `64KB_Z_X (24)`/`64KB_R_X (27)`（`256x128x1` 2D 切片堆叠）按厚 3D 体块计算。
- **可执行设计**：
  - 在 `common/rdna2_layout_core.h` 建立唯一的 Swizzle 推导与分配尺寸计算入口（统一复用 `computeTexture2DLayout` / `computeTexture3DLayout` / `geometryMode3D`），删除 `d3d12_xs_device.cpp:153-282` 的手写 `kTileW/H/D` 与枚举区间魔法数，令 `QueryScarlettTiledAllocation`、`ResolveScarlettSwizzleMode` 与 `xg_xs` 共享同一实现。
- **验收条件**：
  - `xg_xs_test.exe` 与 `d3d12_xs_texture_layout_test.exe` 覆盖 `TEXTURE3D` 在 `UNKNOWN / 4KB_S / 64KB_S / 64KB_S_T / 64KB_D_X / 64KB_Z_X / 64KB_R_X / VAR_*` 下 `GetResourceAllocationInfo` 与 `BuildSubresourceUploadPlan` 完全一致。

### 2.2 [P0] CPU RDNA2 Tile/Detile 标量与 AVX2 引擎调用反转及 `common <-> xg_xs` 环形头文件依赖
- **分类**：冗余链路 / 目录分层倒置
- **源码证据**：
  - 标量引擎：`boxpcxs/common/rdna2_layout_core.h:1054-1788`（`transferXorSubresource` 对每纹素/BC 块跑 11-bit GF(2) 位循环）。
  - SIMD 引擎：`boxpcxs/xg_xs/rdna2_microtile_simd.h:1-785` + `rdna2_fast_transfer.h:1-722`（1,507 行 AVX2/SSE2 256B 微块核，仅被 `xg_xs/xg_xs.cpp:929-978` 调用）。
  - 实时路径全部命中标量慢路径：`boxpcxs/d3d12_xs/uma_upload/uma_upload_detile.h:139-143, 201-244` 与 `srv_backing/srv_backing_xcrdapi_notify.h:810`。
  - 环形依赖：`common/rdna2_layout_core.h:3-4` `#include "../xg_xs/..."`，`d3d12_xs` 直接 `#include "../../xg_xs/..."`，而 `xg_xs/rdna2_microtile_simd.h:12` 反向 `#include "../common/rdna2_layout_core.h"`。
- **风险与冗余成本**：
  - `d3d12_xs` 所有低于 GPU 阈值的贴图 CPU 上传、GPU Detile 回退、Packed Mip-Tail 判零及 100% 的 GPU->CPU 纹理回读重铺均损失 10x~30x SIMD 吞吐。同时 `rdna2_fast_transfer.h` 目前尚缺三项 `d3d12_xs` 边界语义：非 XOR 2D Mip-Tail 的 `d.tailBaseBytes` 偏移、`tiledCapacityBytes / tiledSliceLimitBytes / tiledSlabLimitBytes` 防越界预检及 `ExpandB4G4R4A4`。
- **可执行设计**：
  1. 将 `xg_xs` 中的纯算法与 GDK 枚举头（`xg_xs_abi.h` 基础类型、`rdna2_tiling.h`、`rdna2_xor_equations.h`、`rdna2_microtile_simd.h`、`rdna2_fast_transfer.h`）上移至 `boxpcxs/common/rdna2/`，彻底解除 `common`/`d3d12_xs` 对 `xg_xs/` 的逆向引用。
  2. 在 `rdna2_fast_transfer.h` 补齐 `d.tailBaseBytes` 与容量上限预检，令 `rdna2_layout_core.h` 的 `transferTiled2D/3D/XorSubresource` 统一优先调度 AVX2/SSE2 微块核（仅 `B4G4R4A4` 扩展与非对齐边角走最小标量尾核），删除约 600 行重复标量主循环。
- **验收条件**：
  - `xg_xs_test.exe` 与 `d3d12_xs_texture_layout_test.exe`（含 `tailBaseBytes != 0`、`B4G4R4A4`、越界截断与双向 Tile/Detile bit-exact 校验）全量通过；`common/` 与 `d3d12_xs/` 零 `../xg_xs/` 引用。

### 2.3 [P0] XMem 映射批处理代次原子性缺口、64 槽 Section Epoch 模回绕冲突与双套 Epoch 表冗余
- **分类**：架构边界需调整 / 冗余链路
- **源码证据**：
  - `boxpcxs/xmem/xmem_physical.cpp:388-410, 1065, 1360`（`ScopedBatchGenBump`） vs `boxpcxs/xmem/xmem_compat.cpp:389-461, 1777-1795, 2081-2107, 2460`（`ScopedBatchMappingGenCoalescer`、`g_compatBatchSeq`、`XMemCompatTryGetStableMappingGeneration`）；`boxpcxs/xmem/xmem_placeholder.cpp:396, 483`（覆盖/拆分时无条件 `BumpMappingGeneration()`）。
  - `boxpcxs/xmem/xmem_internal.h:452-525`、`boxpcxs/xmem/xmem_state.cpp:19-92, 670-718`：全局 64 槽 `g_sectionEpochSlots`（`(sectionSlotId - 1) & 63`）与每 `SectionBlock` 32 KiB 动态分配的 `stripeMapEpochs` 在每次 `BumpPageMapEpoch` 时双写。
- **风险与冗余成本**：
  - `XMemMapPhysicalPages[Scatter]` 持排他 `mappingLock` 批量改写数百页期间未将 `g_compatBatchSeq` 置奇，无锁读端调用 `XMemCompatTryGetStableMappingGeneration` 会将半更新中间态误判为稳定快照。
  - 游戏调用 `XMemAllocatePhysicalPages` 超过 64 次后，新老 `SectionBlock` 模 64 碰撞同一 `SectionEpochSlot`，无关物理块的分配/释放/重映射互相击穿 D3D12 描述符与 UMA 缓存令牌；每 Section 额外浪费 32 KiB `stripeMapEpochs` 双写开销。
- **可执行设计**：
  1. 合并两套批处理合并器为单一 `ScopedMappingBatchPublication`（所有持排他 `mappingLock` 的多页映射/解映射事务统一将 `g_mappingBatchSeq` 置奇冻结，退出时若发生变更仅递增 `g_xmemMappingGen` 一次并恢复偶数；内部 `MapContiguousRunLocked`/`UnmapRangeLocked` 不再私自 bump 外部代次）。
  2. 删除 `SectionBlock::stripeMapEpochs`（`QueryPageGuardInfo*` 统一读取全局槽位或 `(viewSerial, physicalFreeSerial)`）；将 64 槽取模表改为带世代号与空闲链回收的扩容静态页槽池（如 1024+ 槽），彻底消除 `>64` 物理分配后的跨块碰撞。
- **验收条件**：
  - 新增 `xmem_test.exe` 用例：分配 `>128` 个独立 `SectionBlock` 验证 `XMemCompatIsSectionRangeUnchanged` 零跨块误失效；多线程并发执行 `XMemMapPhysicalPagesScatter` 与 `XMemCompatTryGetStableMappingGeneration` 零半更新快照泄漏。

### 2.4 [P1] DirectStorage -> XMem -> D3D12 写完成通知空转全局排他锁、三重别名放大与 1 字节别名探测越界
- **分类**：冗余链路 / 正确性隐患
- **源码证据**：
  - `boxpcxs/xcrdapi/xcrdapi.cpp:289-339`：`XcrdapiRegisterWriteNotifyCallback`（`L334`）强制开启 `g_writeNotifyRingActive = true`，使所有工作线程每次完成都在 `L294` 争抢排他锁 `g_writeNotifyRingLock` 写 16,384 槽 Ring，而 `d3d12_xs/srv_backing/srv_backing_xcrdapi_notify.h:108-162` 在 `callbackConnected_ == true` 时永不消费该 Ring。
  - `boxpcxs/xcrdapi/xcrdapi_decompress.cpp:761, 786-795, 1347`、`boxpcxs/xmem/xmem_compat.cpp:2062-2069`、`boxpcxs/d3d12_xs/core/uma/uma_buffer_refresh_state.cpp:3285-3355`：`xcrdapi` 调用仅探测 1 字节的 `XMemCompatTranslateAliasAddress(va, 1u)`，并在 `finish()` 同时推送 `destination` 与 `aliasDst` 两条回调；D3D12 `OnPushWriteNotify` 再次展开别名（将 `drainedBytes_` 虚增 2 倍）并调用两次 `MarkDirectStorageDirtyRange` 逐 64KiB 页循环跨 DLL 反查（单次 4 MiB 写入放大为 **130+ 次跨 DLL 调用**）。
- **风险与冗余成本**：
  - 多核解压完成路径被无消费者的全局排他 Ring 锁串行化；跨多页混合 direct/alias 区间按首字节 `aliasDst` 连续写 `destinationSize` 存在写窜物理页风险；4 MiB 流式写入承受百余次冗余跨 DLL 查询与双倍脏页标记。
- **可执行设计**：
  - 删除 `XcrdapiRegisterWriteNotifyCallback:334` 对 `g_writeNotifyRingActive` 的置位（仅在无回调且调用 `Drain` 时按需激活 Ring）；`xcrdapi` 改用整段 `XMemCompatQueryUmaRange(dst, dstSize, &resolvedCpuVa)`（混合映射按 64KiB 页分段写入）且每次完成仅推送 **1 条**通知；D3D12 `MarkDirectStorageDirtyRange` 先做整段 `QueryUmaRange` 快路径判定，整段连续时仅执行 1 次区间级 Stamp/Disarm。
- **验收条件**：
  - `xcrdapi_test.exe` 与 D3D12 DirectStorage 脏页刷新测试通过；4 MiB 别名写入的 `drainedRanges_ == 1`、`drainedBytes_ == 4 MiB`，Push 模式下 `g_writeNotifyRingLock` 零获取。

### 2.5 [P1] `XCRDAPI` 零引用 `third_party/fast_inflate` 死依赖、`BcPackDiskCache` 每请求系统调用与 `PAGE_WRITECOMBINE` 回读风险
- **分类**：死依赖 / 冗余链路
- **源码证据**：
  - `boxpcxs/third_party/fast_inflate/fast_inflate.h`、`boxpcxs/xcrdapi/xcrdapi_decompress.cpp:5, 308-367`、`xcrdapi/build.ps1:20, 42`：全仓 **0 处调用 `fast_inflate::*`**（已统一用 `libdeflate`）。
  - `boxpcxs/xcrdapi/xcrdapi_decompress.cpp:70-82, 1130-1203, 1319-1321`、`xcrdapi_file.cpp:82-88, 203-224`、`xcrdapi_bcpack_cache.cpp:501, 530, 566-599`：只读打开的 `StorageFile` 在每次 BCPack 请求时重复调用 `GetFileInformationByHandle`；默认策略下占 ~92% 的 BC1~BC5 请求每次查磁盘缓存索引却永不写入；`TryReadHit` 与 `EnqueueWrite` 直接对 Guest `dst` 执行全量 CRC32C 回读或 `new uint8_t[dstSize]` 同步整块拷贝（若目标为 `XMemVirtualAlloc` 的 `PAGE_WRITECOMBINE` 内存将触发百倍速 Uncached 读退化）。
- **可执行设计**：
  - 移除 `xcrdapi` 对 `fast_inflate` 的包含与构建依赖并清理 `third_party/fast_inflate`；在 `StorageFile` 构造时一次性缓存文件身份元数据；无对应 codec 预烘焙条目且当前不启用写缓存时短路跳过 `TryReadHit`；校验与写缓存统一在工作线程本地 WB `rawScratch` 缓冲完成，彻底禁止从 Guest 目标 VA 回读。
- **验收条件**：
  - 移除 `fast_inflate` 后编译测试全绿；单文件万次请求仅调用 1 次 `GetFileInformationByHandle`；`PAGE_WRITECOMBINE` 目标缓冲下 `BcPackDiskCache` 读写无 WC 回读退化且 CRC 损坏时目标内存零污染。

### 2.6 [P1] GPU Detile Wave32 DXIL 与运行时 FXC `cs_5_0` 能力割裂且 `extendedPipelineState` 未预热
- **分类**：架构边界需调整 / 冗余链路
- **源码证据**：
  - `boxpcxs/d3d12_xs/compute/compute_wave32_dxil.h:1-60` vs `boxpcxs/d3d12_xs/compute/rdna2_detile_cs.cpp:850-896, 1109, 1159, 1305-1316, 1512-1535`。
- **风险与冗余成本**：
  - 预编译 SM 6.6 Wave32 DXIL 不支持 `isXor || isThin3D || inTail`，而真实 Scarlett 游戏贴图绝大多数为 `*_X` XOR 布局或含 Mip-Tail，导致后台 `Rdna2DetilePsoWarmup` 预热的 Wave32 PSO 几乎闲置，真实负载在首帧贴图上传热路径同步触发 `d3dcompiler_47.dll!D3DCompile` 编译 `cs_5_0` `extendedPipelineState`。
- **可执行设计**：
  - 将完整 XOR / Thin-3D / Mip-Tail 解铺逻辑统一离线编译为单一预编译 Wave32 DXIL（附一份预编译 SM 5.1 DXBC 兜底），合并 `pipelineState` 与 `extendedPipelineState`，由 `Rdna2DetilePsoWarmup` 一次性预热并移除运行时 `D3DCompile` 依赖。
- **验收条件**：
  - 屏蔽运行时 `D3DCompile` 后，`d3d12_xs_texture_layout_test.exe` 全模式 GPU Detile 通过且运行期零 Detile PSO 冷编译。

### 2.7 [P1] XMem 全局排他 `mappingLock` 跨大批量内核 VM 系统调用持有及 `EnsurePersistentView` 全尺寸常驻
- **分类**：架构边界需调整
- **源码证据**：
  - `boxpcxs/xmem/xmem_physical.cpp:58, 657, 1064-1275, 1359-1523`、`xmem_compat.cpp:1537-1587, 2236-2675, 2861`、`xmem_state.cpp:845-894`。
- **风险与冗余成本**：
  - `XMemMapPhysicalPagesScatter` 与 `UpdateGpuPageMappingsV2` 在排他持有进程唯一 `mappingLock` 期间串行执行数千次 `VirtualFree` / `MapViewOfFile3` 及 `BatchCommitDemandSectionsLocked`（内部还映射数 GB 整块 Section 的永久第二视图 `persistentView`），长时间阻塞 `XMemCompatQueryRegionMetadata`（实际仅依赖 `XMemVirtualAlloc/Free` 创建期不变的 `VirtualRegionRecord`）并使 D3D12 物理租约高频返回 `ERROR_BUSY`。
- **可执行设计**：
  - 将只读 `VirtualRegionRecord` 拆至独立的 `virtualRegionLock`（物理页重映射不再阻塞 `QueryRegionMetadata`）；在固定 `pinnedSections` 后将 `PreDrainDeferredUnmaps` 与按需 Section 提交移出排他 `mappingLock` 之前执行，并用有界滑动窗口视图替代数 GB 整块永久 `persistentView`。
- **验收条件**：
  - 后台持续 `XMemMapPhysicalPagesScatter` 压力下，前台 `XMemCompatQueryRegionMetadata` 零阻塞、`XMemCompatWithPhysicalLayoutLeases` `ERROR_BUSY` 率显著下降，全部内存与队列同步回归通过。

### 2.8 [P1] XMem 导出契约膨胀（48 实际导出 vs `.def` 44 项）、V1 死接口与 10+ 处跨模块手抄 C-ABI 结构体
- **分类**：死接口 / 跨模块 ABI 脆弱性
- **源码证据**：
  - `boxpcxs/xmem/xmem.def:1-46` vs `boxpcxs/xmem/xmem_physical.cpp:1958-2010`（4 个裸 `__declspec(dllexport)` 绕过 `.def`，`build/xmem_exports.txt` 实测 48 个导出）。
  - `XMemCompatQueryPageGuardInfo`（V1）与 `XMemCompatQueryPageGuardInfoBatch`（V1）在 `d3d12_xs/memory/scarlett_write_watch_journal.cpp:2535-2549, 3011, 3546` 中为不可达 `else` 死分支或可被 `BatchV2` 直接替代；`XMemCompatQueryPhysicalAliasesBatch`（`xmem_compat.cpp:1462`）硬编码 `singleQueryFastPath = false` 反使单查询退化。
  - 34 个 `XMemCompat*` 导出中 21 个无公共头文件声明，`d3d12_xs` 在 `cmdlist_side_state.cpp`、`uma_buffer_refresh_state.cpp`、`descriptor_xmem_sec_epoch.h`、`scarlett_texture_readback.cpp`、`scarlett_write_watch_journal.cpp` 等 10+ 个文件中各自手抄结构体定义与 `GetProcAddress` 加载代码。
- **可执行设计**：
  - 移除裸 `__declspec(dllexport)` 使 `xmem.def` 成为唯一导出真源；删除无用 V1 导出并为 `QueryPhysicalAliasesBatch(count==1)` 启用快路径；建立单一公共头 `boxpcxs/common/xmem_compat_abi.h`（带 `sizeof`/`offsetof` 静态断言），将 `d3d12_xs` 散落的 `GetProcAddress(xmem.dll)` 统一收口至 `scarlett_mapped_identity.h`。
- **验收条件**：
  - `dumpbin /exports xmem.dll` 与 `xmem.def` 100% 一致；`d3d12_xs` 与 `xcrdapi` 零手抄 `XMemCompat*` 结构体定义。

### 2.9 [P2] `d3d12_xs` 双套 TLS UMA 区间缓存割裂与 XMem 三大巨型文件（324 KB）职责耦合
- **分类**：重复实现 / 模块内聚性调整
- **源码证据**：
  - `boxpcxs/d3d12_xs/uma_upload/uma_upload_memory.h:417-570`（`ThreadUmaIntervalCache`，不缓存 XMem 池） vs `boxpcxs/d3d12_xs/srv_backing/srv_backing_layout.h:118-621`（`QueryUmaRangeStateFastCached`，完整代次校验 64K/4K 池 TLS 缓存）。
  - `boxpcxs/xmem/xmem_compat.cpp`（135 KB / 3,096 行）、`xmem_state.cpp`（106 KB / 2,547 行）、`xmem_physical.cpp`（83 KB / 2,012 行）与全量共享 `xmem_internal.h`（1,285 行）。
- **可执行设计**：
  - 将 `srv_backing_layout.h` 的代次校验 TLS 页/区间缓存下沉为 `d3d12_xs/memory/` 共享组件供 `uma_upload` 与 `rdna2_detile_cs` 复用，删除 `ThreadUmaIntervalCache`；按职责与锁边界将 XMem 三大巨型文件拆分为 `fast_pools`、`veh_faults`、`gpu_page_mappings`、`layout_lease`、`metadata_watch` 等独立编译单元。
- **验收条件**：
  - `d3d12_xs` 纹理/UMA 回归与 `xmem_test.exe` 全绿，贴图多 Mip 上传复用 XMem 池 TLS 缓存命中。

---

## 3. 图形外部桥接（HWRT / FidelityFX）与 D3D12 未归档结构冗余

### 3.1 [P0] `XboxBvhBuilder` / `d3d12_xs/hwrt` 裸取 `scList->desktop` 绕过待刷屏障、Postbuild 状态/录制期直写 UMA 及跨帧延迟 BLAS 悬垂几何 VA
- **分类**：跨模块状态失步 / D3D12 契约违约
- **源码证据**：
  - `boxpcxs/xbox_bvh_builder/xbox_bvh_builder.cpp:94-150`
  - `boxpcxs/d3d12_xs/hwrt/scarlett_hwrt.cpp:1012-1042`（`UnwrapXboxCmdListRawSeh` 直接取 `scList->desktop`）、`:1673-1941`（`ExecuteBatchedBuilds` / `ExecuteRehydrateBatched`）、`:2162-2175`（`OnRangeUnmapped`）、`:2672-2725`（`EmitPostbuildInfos`）、`:2892-2912`（`deferredBlasMap_`）、`:3668-3695`（`ExecuteCopy`）。
- **风险与冗余成本**：
  1. **漏刷 Pending Barrier**：HWRT 直接向 `scList->desktop` 录制内部 Sanitize/Clamp/Remap CS 与 `BuildRaytracingAccelerationStructure`，从未调用 `FlushPendingBarriersIfAny(scList)` 或 `PrepareWorkAndMarkDirty`；构树前游戏对蒙皮 VB 或实例缓冲排队的 BarrierX/UAV 屏障仍滞留在待刷队列，导致 GPU 读写竞态。
  2. **`EmitPostbuildInfos` 状态违约、漏记写所有权与录制期篡改 UMA**：第 `2686` 行 `WriteBufferImmediate` 与第 `2718` 行 `CopyBufferRegion` 未将 `resolved.resource` 转换至 `COPY_DEST`，也未调用 `GpuWrittenResourceTracker::MarkWritten`；第 `2692-2694` 行在命令列表**录制时刻**直接向游戏 UMA 地址同步写入未压缩上限 `toldSize`（早于提交/重放）。
  3. **跨帧延迟 BLAS 悬垂输入 VA**：超单帧配额推入 `deferredBlasMap_` 的 `OwnedBuildRequest` 仅保存裸 `vertexBuffer`/`indexBuffer`/`transform3x4` VA 而不快照瞬态几何数据，`OnRangeUnmapped` 仅检查 `destVa` 解映射，下一帧排空时输入环形缓冲可能已被覆写或解映射。
- **可执行设计**：
  - 废除 `UnwrapXboxCmdListRawSeh` 裸取指针，统一通过 `IScarlettExternalPassNotifier`（或内部 `ScopedInternalNativeComputePass`）在入口执行 `PrepareWorkAndMarkDirty` + `FlushPendingBarriersIfAny`、出口完整失效 Compute/Graphics 根签名与 PSO 缓存；`EmitPostbuildInfos` 目标缓冲接入 `BeginExternalPassResources(..., COPY_DEST, /*isWrite=*/true)` 并移除录制期对已有 native backing 的 UMA 同步篡改；禁止对动态/GPU 写过的几何缓冲跨命令列表延迟构树，且 `OnRangeUnmapped` 同步覆盖输入几何 VA。
- **验收条件**：
  - 开启 D3D12 Debug Layer 执行 HWRT 构树与 Postbuild Info 零状态错误；构树前排队的 Pending Barrier 100% 先于构树刷入原生列表；`GpuWrittenResourceTracker` 可观测到 Postbuild 目标写世代推进。

### 3.2 [P0] `amd_fidelityfx_xbox` `ShimFfxDestroyContext` 缺失 HeldQueue/Fence 退役租约、Packed-HDR `R32_TYPELESS` 与 `D24S8` 格式误判及 `uavScratch` 未归账 VRAM
- **分类**：跨 DLL 生命周期与格式契约漏洞
- **源码证据**：
  - `boxpcxs/amd_fidelityfx_xbox/ffx_xbox_runtime.cpp:962-974, 1005-1007, 1282-1385`（`IsCompatibleTypedFfxFormatForTypeless`、`BuildRefreshedFfxResourceFromDesc`）、`:1814`（`EnsureUavOutputScratch`）、`:1963-1977` vs `:2402-2428, 3522`（`ShimFfxDestroyContext`、`rt->ffx.Dispatch`）。
  - `boxpcxs/d3d12_xs/view_reconcile/packed_hdr_backing.h:1-40`（`CreateCommittedResourcePreferPackedHdrCast`）。
- **风险与冗余成本**：
  1. **`pcContext` 销毁与 `HeldQueue` 异步提交发生 GPU UAF**：Fallback CS 路径通过 `IScarlettExternalRecordingLifetime` 将资源挂在命令列表上，但官方 SDK 主路径 `rt->ffx.Dispatch(&ctx->pcContext, ...)` 无任何录制租约；当 `ShimFfxDestroyContext:2416` 立即调用 `rt->ffx.DestroyContext` 时，`HeldQueue` 暂扣或在途命令列表仍引用 `pcContext` 内部历史纹理/描述符堆/PSO，直接诱发 `DEVICE_REMOVED` / UAF。
  2. **Packed-HDR 与 D24S8 SRV 格式违约**：`d3d12_xs` 为 `R9G9B9E5_SHAREDEXP` 创建底层 `R32_TYPELESS`（Castable 列表 `{R32_UINT, R9G9B9E5_SHAREDEXP}`）资源，但 `IsCompatibleTypedFfxFormatForTypeless:1005` 拒绝 `R9G9B9E5_SHAREDEXP` 并回退为 `R32_FLOAT`（既违反 Castable 列表又把 RGB9E5 误读为单通道红）；第 `1370-1374` 行将 `R24G8_TYPELESS` / `D24_UNORM_S8_UINT` 谎报为桌面非法 SRV 格式 `FFX_API_SURFACE_FORMAT_R32_UINT`。
  3. **未挂牌显存分配**：`ctx->uavScratch`（4K `RGBA16F` 约 64 MiB）直接调 `nativeDevice->CreateCommittedResource`，未纳入 `PhysicalMemoryAccount`（构成 A06 DXGI Local 未归因残差来源之一）。
- **可执行设计**：
  - 为 `PcUpscaleContext` 封装实现 `IUnknown` 的 `PcContextLifetimeLease`，每次 `pcContext` 派发时通过 `IScarlettExternalRecordingLifetime::RetainExternalRecordingObject` 绑定到当前 `ScarlettCommandList`（并钉住模块），待最后一个录制/提交引用退役后再执行 `ffx.DestroyContext`；在 `R32_TYPELESS` 兼容表放行 `FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP`；为 `R24G8_TYPELESS` 深度提供合法 `R24_UNORM_X8_TYPELESS -> R32_FLOAT` 预解包通道；将 `ctx->uavScratch` 纳入 `PhysicalMemoryPool::Upscaler` 记账。
- **验收条件**：
  - `HeldQueue` 暂扣期间高频循环 `ffxCreateContext -> ffxDispatch -> ffxDestroyContext` 零 `DEVICE_REMOVED`；Packed-HDR `R9G9B9E5` 与 `D24S8` 输入在 D3D12 Debug Layer 下零格式错误；`uavScratch` 字节计入 `[physical_account]` `Upscaler` 项。

### 3.3 [P0] 工作区删除 `scarlett_vram_budget` 后 `QueryDynamicGpuUploadHeadroom` 半空桩导致独显 ≥16MiB L0 分流死路与 `uploadPathOnly` BAR 上限旁路
- **分类**：架构迁移残余回归
- **源码证据**：
  - `boxpcxs/d3d12_xs/memory/scarlett_upload_policy.h:21-38, 90-112, 144-146`（`QueryDynamicGpuUploadHeadroom`）
  - `boxpcxs/d3d12_xs/memory/scarlett_memory_domains.cpp:321-335`（`CanUseDirectGpuUploadHeap`）、`:939-964`（`DecideScarlettResourcePlacement`）
  - `boxpcxs/d3d12_xs/core/cmdlist/cmdlist_side_state.cpp:2976-2987`（`tryOneShotBar`）
  - 死符号残留：`scarlett_physical_budget.h:69-99, 224-244`（`MaintenanceReadPhase`、`ResourceBudgetClass`）、`scarlett_sparse_buffer_pool.h:109`（`ResidencyClassForCardPool`）、`srv_backing_uma_texture.cpp:1824`（`TrimTextureCacheToTotalBudget` 空壳）。
- **风险与冗余成本**：
  - `QueryDynamicGpuUploadHeadroom` 现恒留 `hasBudget = false`、`maxSingleDirectUploadBytes = 0`（单测因手工构造 `hasLiveBudget = true` 未能暴露该生产断链）。
  - `scarlett_memory_domains.cpp:939` 的 `if (!env.architecture.uma && env.hasLiveBudget)` 整体死路，连**不依赖预算压力、纯按尺寸分流**的独显 `>= 16 MiB` 高频 CPU 写缓冲（`prefersNonLocalSize`）也被锁死在独显 L1 显存；`cmdlist_side_state.cpp:2979` 的 `tryOneShotBar` 100% 死路；而 `CanUseDirectGpuUploadHeap:321` 在 `request.uploadPathOnly && !env.hasLiveBudget` 时无条件返回 `true`，绕过单块 ReBAR 尺寸上限。
- **可执行设计**：
  - 将纯硬件/尺寸策略（独显 `>= 16 MiB` 高频 CPU 写缓冲 L0 分流、静态单块 `GPU_UPLOAD` 上限与基于 `PhysicalMemoryAccount` 已挂牌 `bar*TaggedBytes` 的 BAR 安全配额）从死布尔门控 `env.hasLiveBudget` 中解耦恢复；删除无生产写入源的旧预算字段及 `MaintenanceReadPhase`、`TrimTextureCacheToTotalBudget`、`ResourceBudgetClass` 等残留死代码，并让 `test_placement_policy.cpp` 直接覆盖 `QueryDynamicGpuUploadHeadroom` 生产路径。
- **验收条件**：
  - 独显生产路径（经 `QueryDynamicGpuUploadHeadroom`）对 ≥16 MiB 高频 CPU 写缓冲正确命中 `SharedNonLocalL0`，超大 `uploadPathOnly` 请求受单块 BAR 上限保护，残留预算死符号彻底清零。

### 3.4 [P1] `ShimFfxDispatch` 外部资源双重保活/双重写标记与 HWRT `BufferLeasePool` 512 上限丢池及无门控遥测标签分配
- **分类**：冗余链路
- **源码证据**：
  - `boxpcxs/amd_fidelityfx_xbox/ffx_xbox_runtime.cpp:2839-3013, 3500-3555, 3830-3842` 与 `boxpcxs/d3d12_xs/core/d3d12_xs_cmdlist_core.cpp:795-828`：`ShimFfxDispatch` 先经 `BeginExternalPassResources` 去重保活并在 `EndExternalPassResources` 标记 `GpuWrittenResourceTracker::MarkWritten`，随后又调 `OnExternalUpscaleOutput` 无去重地向 `owner_->clearResources` 追加 `ComPtr` 并第二次执行 `MarkWritten`；而 `DispatchGenerateReactiveMask` 却漏调外部探针通知。
  - `boxpcxs/d3d12_xs/hwrt/scarlett_hwrt.cpp:17-22, 182-207, 1132, 1159, 1168-1180, 2275, 2892-2899`：`HwRtMemoryTelemetryEnabled()` 默认关闭但未门控 `HwRtBackingTelemetryTag::Attach`（每次分配执行 `new` + `SetPrivateDataInterface`）；HWRT 单帧配额允许 `256 Build + 2048 Update`（需数千个 scratch/uav 租借缓冲），但 `BufferLeasePool::TrackInFlight` 硬上限仅 `512u`，超限直接丢弃 `ComPtr` 导致每帧反复销毁重建 Placed Buffer。
- **可执行设计**：
  - `OnExternalUpscaleOutput` 收敛为纯 Pass 元数据与 PassProbe 抓帧钩子，删除重复的 `clearResources` 追加与二次 `MarkWritten`，并为 Reactive Mask 补齐探针钩子；`HwRtBackingTelemetryTag::Attach` 首行按 `HwRtMemoryTelemetryEnabled()` 短路；`BufferLeasePool` 触上限先 `SweepCompletedLocked()` 并将容量或批次 Fence 归池对齐单帧配额（如 `4096u` 或按提交批次挂靠）。
- **验收条件**：
  - 单次 `ShimFfxDispatch` 仅触发 1 次 `MarkWritten`；默认配置下 `HwRtBackingTelemetryTag` 零分配，单帧 256 Build + 1024 Update 稳态帧 `BufferLeasePool` 丢池数为 0。

### 3.5 [P1] 异步翻译 Compute PSO 创建二次 SHA-256 哈希与全局锁字节码常驻
- **分类**：冗余链路
- **源码证据**：
  - `boxpcxs/d3d12_xs/core/device/device_pso_creation.cpp:197-247, 521-545`：`TryCreateAsyncTranslatedCompute` 在第 `521` 行调 `pack.FindMatchingEntry(Stage::Compute, desc.CS, ...)` 已对 `desc.CS` 计算完整 SHA-256 并拿到 `entry->sourceSha256`；第 `540` 行构造 `AsyncComputePsoIdentity` 时调 `RetainPsoBytes`，在进程级全局 `static std::mutex` 下对同一块 `desc.CS` 再算第二遍 SHA-256 并分配 `std::vector<uint8_t>` 永久驻留原始 Xbox 字节码。
- **风险与冗余成本**：
  - 启动期创建数千个 Compute PSO 时产生双倍 SHA-256 计算、多线程全局锁争用及数十 MiB 无谓的原始字节码堆驻留。
- **可执行设计**：
  - 将 `entry->sourceSha256` 直接传入 `AsyncComputePsoIdentity` 免除二次哈希；对已绑定 `PackCache` 的翻译 Compute PSO 免除原始 Xbox 字节码永久堆拷贝（或按需/分片延迟）。
- **验收条件**：
  - `TryCreateAsyncTranslatedCompute` 每 PSO 仅执行 1 次 SHA-256 且无全局单锁争用，`d3d12_xs_pso_pipeline_test.exe` 通过。

### 3.6 [P2] `d3d12_xs` 巨型头文件高扇出包含膨胀
- **分类**：编译架构耦合
- **源码证据**：
  - `boxpcxs/d3d12_xs/core/d3d12_xs_internal.h:9, 17, 28-31` 与 `d3d12_xs/scarlett_present.h:9`：在 85 个生产 TU 中，`scarlett_descriptor_bridge.h`（317 KB）被 54 个 TU 包含；`scarlett_present_capture.h`（108 KB 调试抓帧实现，含 20+ 处函数内 `static` 状态）仅因 `scarlett_present.h:9` 一行 `#include` 被拖入 38 个 TU（实际仅 6 个文件使用）；`uma_upload/*.h`（11 个头文件共 208 KB 纯 `inline` 实现，0 个 `.cpp`）被 43~69 个 TU 包含且在未设 `LinkDllInputs` 的测试 EXE 中产生独立静态单例。
- **可执行设计**：
  - 切断 `scarlett_present.h -> scarlett_present_capture.h`（抽离轻量前置声明/值类型头，仅在 6 个抓帧消费者 `.cpp` 包含）；新增 `uma_upload/uma_upload.cpp` 下沉方法体；将 `scarlett_descriptor_bridge.h` 中仅 `descriptors/*.cpp` 使用的私有分片与内联辅助剥离至 `descriptors/descriptor_bridge_internal.h`。
- **验收条件**：
  - `scarlett_present_capture.h` 生产包含数降至 `<= 6`；修改 `uma_upload` 或描述符桥私有实现时 Ninja 增量重编 `.obj` 数下降 70% 以上，导出表与全门禁测试不变。

---

## 4. 离线着色器转译器（`victory-shader`）与运行时 PCSH 管线契约

### 4.1 [P0] `RECTLIST` GS 双端独立 DXIL 编译器：C++ 回退缺失 `SV_PrimitiveID` 必败、6 顶点 vs 4 顶点语义分裂与 `-RectGs` 全量 VS 盲目打包
- **分类**：跨仓 ABI 契约风险 / 双套编译器冗余
- **源码证据**：
  - Rust 离线端：`vicebox/tools/shader_cache_transcoder/crates/victory-shader/src/emit/rect.rs:36-243`、`src/main.rs:302-313, 774-811, 1095-1160, 1420-1453`。
  - C++ 运行时端：`boxpcxs/d3d12_xs/scarlett_translated_shader_cache.h:67-72`（`Stage` 枚举缺失 `Geometry = 2`）、`d3d12_xs/translated/translated_graphics_bridge.cpp:1398-1500`（`CanUseStandaloneRectListGs`）、`d3d12_xs/translated/translated_rectlist.cpp:173-230, 498-501, 1096-1238, 1484-1615`（1,694 行手写未校验 LLVM 3.7 bitcode 发射器）。
- **风险与冗余成本**：
  1. **`SV_PrimitiveID` 回退必败**：未传 `--rect-pairs` 时，`CanUseStandaloneRectListGs:1431` 检测到 PS `ISG1` 含 `D3D_NAME_PRIMITIVE_ID` 后拒绝离线独立 GS 并回退至 C++ `translated_rectlist.cpp:1492`；但 C++ 合成器完全未处理 `SV_PrimitiveID`，导致 `CreateGraphicsPipelineState` 签名失配直接失败。
  2. **双编译器几何与插值语义分裂**：Rust `rect.rs` 输出 **6 顶点双独立三角形**（两个三角形首顶点均为 `v0`，天然保持 `nointerpolation` 采样 `v0`，且仅对等 `w` 轴对齐矩形展开）；而 C++ `translated_rectlist.cpp` 输出 **4 顶点 `TriangleStrip` `[vc, va, vb, v3]`**（改变首顶点且对不等 `w` 直接线性加减），反过来迫使 `CanUseStandaloneRectListGs:1441` 误杀拒绝所有含 `nointerpolation` 浮点输入的离线独立 GS。
  3. **全量 VS 盲目打包膨胀**：`-RectGs` 对包内数千个 VS 无条件合成、`dxil.dll` 校验并写入 `stage=2` 记录，而实际使用 `RECTLIST` 的仅极少数屏幕空间 VS。
- **可执行设计**：
  - 在 `Stage` 枚举正式补齐 `Geometry = 2u`；统一双端为单一几何语义（6 顶点双独立三角形保持 `v0` 首顶点 + 等 `w` 轴对齐判定 + 按 PS `ISG1` 自动透传 `SV_PrimitiveID`）：要么将该完整语义收口至运行时按需合成器并废弃 `-RectGs` 全量 VS 盲目预打包（大幅缩减 `.pcshp` 条目与离线转译耗时），要么移除 `CanUseStandaloneRectListGs:1441` 对 Rust 6 顶点 GS 多余的 `nointerpolation` 拒绝门控并修复 `SV_PrimitiveID` 回退后下线另一套发射器。
- **验收条件**：
  - `RECTLIST` VS 搭配含 `SV_PrimitiveID` 或 `nointerpolation` 浮点的 PS 在有无 `--rect-pairs` 下均成功创建 PSO 且像素输出一致；`.pcshp` 不再冗余存储非 `RECTLIST` 的全量 VS `stage=2` 记录。

### 4.2 [P0] `kFeatRootIndexedViews` 硬编码封死 Graphics 900+ 行已接线链路，且 Graphics/Compute 共用拒绝掩码存在 Compute 静态 `span=0` 放行隐患
- **分类**：跨仓 ABI 契约风险 / 门控耦合缺陷
- **源码证据**：
  - `vicebox/tools/shader_cache_transcoder/src/main.rs:478-483, 567-570, 641-645, 702-726`（置 `FEAT_ROOT_INDEXED_VIEWS = 1 << 4`，并将对应表槽静态 `tableSpans` 清 `0`、置 `TABLE_ACCESS_DYNAMIC_SPAN = 0x80`）。
  - `boxpcxs/d3d12_xs/scarlett_translated_shader_cache.h:202-206`（`RootIndexedViewsOptInEnabledByEnv()` 硬编码 `return false;`）。
  - `boxpcxs/d3d12_xs/core/device/device_pso_creation.cpp:437-467, 521-526, 1175-1195`（Graphics 与 `TranslatedComputeCreationRejectMask` 共用 `EffectiveTranslatedRejectFeatureMask`）。
  - `boxpcxs/d3d12_xs/translated/translated_root_indexed_views.h:1-501`、`d3d12_xs_cmdlist_translated_gfx.cpp:2130-2520` vs `d3d12_xs_cmdlist_binding.cpp`（Graphics 已完整接线 `ResolveRootIndexedTable`，Compute 尚未接线）。
- **风险与冗余成本**：
  - 硬编码 `return false;` 使离线转译器产出的所有 `kFeatRootIndexedViews` VS/PS/MS 被直接拦截，Graphics 侧 900+ 行动态根索引重绑代码在生产运行中完全未激活；而一旦直接把该函数改为 `true` 或接环境变量，共用同一掩码的 Compute PSO 会被同时放行，在派发时因静态 `span == 0` 且无 `StageRootIndexedViewTransaction` 发生描述符表漏拷或越界。
- **可执行设计**：
  - 拆分 `EffectiveTranslatedGraphicsRejectFeatureMask` 与 `EffectiveTranslatedComputeRejectFeatureMask`：Graphics 侧接入真实环境变量门控以开展 R137 真实 GPU 动态索引验证与激活；Compute 侧保持强制拒绝 `kFeatRootIndexedViews`，直至 `d3d12_xs_cmdlist_binding.cpp` 完整接入 `StageRootIndexedViewTransaction` 并通过 GPU 读回验证。
- **验收条件**：
  - 开启 Graphics 门控时，含 `kFeatRootIndexedViews` 的 VS/PS/MS 正常编译并触发 `ResolveRootIndexedTable`，而含该特征位的 CS 仍被 Compute 掩码安全拒绝（不发生 `span=0` 静默漏绑）。

### 4.3 [P1] 运行时对自产 DXIL 重复执行 LLVM 3.7 Bitcode/PSV0 扫描及 Buffer Atomic 误触发 Texture UAV 屏障
- **分类**：冗余解析链路 / 热路径假阳性屏障
- **源码证据**：
  - `boxpcxs/d3d12_xs/translated/translated_shader_cache.cpp:39-557`（610 行 `DxilWriteScanner`）、`:559-650`（`ParseShaderPsv0Counts`）、`:1788-1793`（`PrepareComputeFromEntry` 在 `MakeTranslatedComputePlan` 刚解完 `PSV0` 后仅隔 5 行又调 `ParseComputeDxilPsv0ThreadGroupDimensions` 再解一遍 `PSV0`）。
  - `boxpcxs/d3d12_xs/compute/dxbc_bitcode_parser.cpp:16-463`（同 DLL 内第二套独立 LLVM 3.7 `BitReader` 与第 4 套 DXBC 容器遍历器）。
  - `boxpcxs/d3d12_xs/translated/resource_access.h:59-64`：因 `DxilWriteScanner` 仅扫符号名 `dx.op.atomicBinOp.*`，无法区分 Buffer UAV（含 `kFeatSlotMemory` 写 `u253` `SLOT_FAULTS` 缺页环的合成 buffer atomic）与 Texture UAV，将 `hasAtomicUavOp` 同时置入 `writes.buffer` 与 `writes.texture`。
- **风险与冗余成本**：
  - 离线 `victory-shader` 100% 已知的线程组维度、资源计数与精确 Buffer/Texture UAV 写标记在运行时被逐 bit 反汇编重扫；且所有含 Buffer Atomic（甚至仅开启缺页槽内存）并绑定混合表/直接堆的着色器均被误判 `mayWriteTextureUav = true`，在每次 Draw/Dispatch 注入虚假的纹理 UAV 屏障与同步检查。
- **可执行设计**：
  - 立即删除 `PrepareComputeFromEntry:1793` 的二次 `PSV0` 解析（直接读 `plan->cs.psv0.threadGroupDimensions`）并合并 DLL 内重复的 DXBC/Bitcode 解析器；在离线 `victory-shader` `Module::usage()` 中按句柄类型区分产出精确的 `writes_buffer_uav`（排除或单列 `u253`）与 `writes_texture_uav` 及 `numthreads` 写入 PCSH 能力位/trailer，运行时对带该标记的新包 O(1) 直读免扫 Bitcode。
- **验收条件**：
  - 仅含 Buffer Atomic / `SLOT_FAULTS` 且读取纹理 SRV 的着色器输出 `writes.buffer == true && writes.texture == false`；新版包构建 `TranslatedStagePlan` 零调用 `DxilWriteScanner`。

### 4.4 [P1] `victory-shader` 离线转译 `compute_table_spans` / `link_mesh` 重复执行 2~3 遍完整前端管线，且 `bindings_match` 漏检 PCSH v4 新增字段
- **分类**：转译器内部冗余链路 / 契约校验漏项
- **源码证据**：
  - `vicebox/tools/shader_cache_transcoder/src/main.rs:418-577, 926-1060, 1395-1419, 1513-1551`
  - `vicebox/tools/shader_cache_transcoder/crates/victory-shader/src/emit/mod.rs:599-775`、`emit/link.rs:143-164, 192-357`。
- **风险与冗余成本**：
  - `main.rs:1395` 调 `emit::translate(&c.bytes)` 跑完 `Container::parse -> zlib 解压 -> spill::build -> structure -> resource::track` 后，第 `1417` 行 `compute_table_spans` 在原始字节上把整套前端原封不动重跑第 2 遍（Mesh+PS 配对链接阶段更是重跑 3 遍），使离线全包转译前端 CPU 耗时成倍放大。
  - `emit/link.rs::bindings_match` 未校验 PCSH v4 新增的 `tlas_bindings`、`slot_memory_read_only`、`raw_uav_tail_masks`。
- **可执行设计**：
  - 将 `compute_table_spans_for_program` 迁入 `emit_program_plain` 直接复用已解析的 `native`/`p`/`st`/`res` 产出 `HostShader::table_spans`，删除 `main.rs` 的二次前端解析；`link_mesh` 复用已缓存的前端中间态与独立 PS `HostShader` 仅重跑后端 IO/lower/opt；在 `bindings_match` 补齐 PCSH v4 三个绑定字段校验。
- **验收条件**：
  - 相同输入下重构前后 `.pcshp` 输出字节 SHA-256 100% 一致，单容器仅执行 1 次前端 `structure`/`resource::track`，含 `tlas_bindings` 的 MS/PS 链接单测通过。

### 4.5 [P1] `.pcshp` 已 `MapViewOfFile` 仍拷贝 8,192 份双阶段 DXIL 堆内存与热命中临时拷贝，且三大缓存满 256 条整分片 `clear()` 抖动
- **分类**：冗余内存链路 / 缓存淘汰退化
- **源码证据**：
  - `boxpcxs/d3d12_xs/translated/translated_shader_cache.cpp:1268-1275, 1443-1529, 1657-1809`、`scarlett_translated_shader_cache.h:875-883`、`translated_pso_scheduler.cpp:2766-2777, 3596-3603`。
  - 整分片清空：`translated_graphics_bridge.cpp:2072-2189`（`GraphicsTemplateStore` 32×256）、`translated_root_signature_cache.cpp:601-605`（`RootSigInternPool`）、`:671-675`（`ComputePlanPool`）均在 `shard.entries.size() >= 256` 时直接 `shard.entries.clear()`。
- **风险与冗余成本**：
  - `.pcshp` 已全生命周期只读 `MapViewOfFile`，但 `GraphicsTemplateStore` 最多 8,192 个槽位各自持有独立的 `std::vector<uint8_t> primaryDxil/psDxil` 堆拷贝（公共 VS/PS 被重复堆拷贝 N 次，占用数十至上百 MiB Private Commit），Compute `.psolib` 热命中路径也每次堆分配 `memcpy` DXIL 后即刻释放；三大缓存触达 256 条时整分片一锅端清空，引发周期性命中率归零与重建毛刺。
- **可执行设计**：
  - `PackCache` 提供零拷贝映射切片 `BorrowDxilSliceFromEntry`（`mappedView_` 有效时直接借用只读视图 `std::span<const uint8_t>`），消除模板缓存与 `.psolib` 快路径的所有 DXIL 堆分配拷贝；将三处 `shard.entries.clear()` 改为双世代半区轮转或嵌入式 LRU 淘汰。
- **验收条件**：
  - `mappedView_` 生效时 `PrepareGraphicsTemplateFromEntries` 与 `ComputePlanPool` 命中路径对 DXIL 执行 0 次堆分配与 `memcpy`；分片跨过 256 条上限后最近访问的 128+ 条热点条目保持命中。

### 4.6 [P1/P2] 跨仓 PCSH 常量手写与校验漏项、`build_and_translate.ps1` 默认参数偏离基线、`victory-shader` 编入漂移测试宿主 `emit::host` 及 `halves` 全表扫描
- **分类**：跨仓契约维护 / 转译器结构清理
- **源码证据**：
  1. `d3d12_xs/translated/translated_shader_cache.cpp:1450-1471` vs `1486-1520`：`LoadDxilFromEntry` 手抄子集校验，漏检 `LoadRecordFromEntry` 中的 `kFeatHalfViews` 与 `kFeatBvhEmptyBranch`（裸字面量 `4u`/`8u`）头标志一致性；`vicebox/tools/shader_cache_transcoder/build_and_translate.ps1:7-16, 38-41` 默认 `RawViewsBase=0`、关闭 `HalfViews`/`AutoLinkMeshSuffix`（与生产基线 `RawViewsBase=500000` 相反）且每次无条件 `cargo build`。
  2. `victory-shader/src/lib.rs:11`（零引用死模块 `dxil.rs`）、`emit/mod.rs:102` 与 `emit/host.rs:1-1513`（65 KB 测试专用 D3D12 执行器无条件编入生产 Release，且 `root_signature_for:182` 未给 TLAS `t230..=t241` 设置 `DATA_STATIC`、无 >64 DWORD `RootCbv` 回退，已与 C++ 运行时根签名 ABI 漂移）、`emit/bitcode/census.rs`（`main.rs` 从不调 `census::take()`，开启 `VICTORY_SHADER_CENSUS=1` 只累积线程局部内存无输出）。
  3. `shader_cache_transcoder/src/main.rs:1727-1746` 无条件落盘运行时零消费的 `half_views.tsv`；`emit/halves.rs:21-68`（`read_only_as_halves` 无 Def-Use 索引，每个 format load 通道全表双层遍历 `Program` 全部基本块指令）。
- **可执行设计**：
  - 统一 `LoadRecordFromEntry`/`LoadDxilFromEntry` 校验函数并消灭 `targetFlags` 裸字面量，建立跨仓 PCSH 常量黄金向量契约单测；`build_and_translate.ps1` 对齐生产默认参数并加 `-SkipBuild`；用 `#[cfg(test)]` 门控 `emit::host`/`bvh` 模拟器/`sp3` 文本格式化并删除死模块 `dxil.rs`，对齐 `emit::host` 根签名 ABI；`half_views.tsv` 改为可选诊断输出，为 `halves.rs` 建立紧凑 `Value -> Use` 索引。
- **验收条件**：
  - `LoadDxilFromEntry` 与 `LoadRecordFromEntry` 对损坏头行为一致；`cargo build --release` 不再编译 `dxil.rs` 与 D3D12 COM 测试宿主，`cargo test`（含 TLAS `DATA_STATIC` 与 >64 DWORD 根签名测试）全过。

---

## 5. 音频五模块栈、GDK 运行时与输入子系统（Audio / XGameRuntime / GameInput）

### 5.1 [P0] `AcpHal.dll` 与 `xapu.dll` 在 `DllMain(DLL_PROCESS_DETACH)` 中的线程回收缺陷（Loader Lock 死锁与动态卸载 `detach()` UAF 崩溃）
- **分类**：生命周期与并发缺陷
- **源码证据**：
  - `boxpcxs/acphal/acphal.cpp:241-249, 259-270` -> `audio_backend/src/audio_shared_host.cpp:183-190, 243-252` -> `audio_sink_wasapi.cpp:49-70, 130-207, 580-597`：`AcpHal.dll` 在 `DllMain` 持有 Loader Lock 期间阻塞执行 `worker.join()`，而 WASAPI 工作线程退出析构调用 `FreeLibrary(winmm/avrt)` 与 `CoUninitialize()` 反向请求 Loader Lock。
  - `boxpcxs/xapu/xapu.cpp:90, 216-224, 312-338, 1570-1577`：`DllMain(DLL_PROCESS_DETACH)` 未检查 `lpvReserved != nullptr` 即无条件置 `gProcessDetaching = true`；动态 `FreeLibrary(xapu.dll)` 时 `~Session() -> ShutdownWorkers()` 在不置 `stopping = true`、不唤醒 `jobCv` 的情况下直接对 4 个活跃工作线程调用 `lane.worker.detach()`，线程继续驻留在即将被 `UnmapViewOfFile` 卸载的 `xapu.dll` 代码页与已析构的 `Session` 内存上。
- **可执行设计**：
  - `xapu.cpp` 仅在 `lpvReserved != nullptr`（进程退出）时置 `gProcessDetaching = true`；两个模块在启动后台工作线程期间自持模块引用（或 `GET_MODULE_HANDLE_EX_FLAG_PIN` 固定模块），仅在 Loader Lock 之外的显式 `Disconnect` API 中置停止位并 `join()` 工作线程，严禁在 `DllMain` 或静态析构中 `join()`、`FreeLibrary`、`CoUninitialize` 或裸 `detach()` 活跃线程。
- **验收条件**：
  - 激活 WASAPI 与 XAPU 4 线程异步 Opus 解码后，循环执行连接/断连与动态 `LoadLibraryW`/`FreeLibrary` 50 次零死锁、零 AV 崩溃。

### 5.2 [P0] `pc_compat_audio_backend.lib` (`/MT`) 三重静态链接导致跨 DLL 宿主脑裂、多路 WASAPI 流并存、句柄错位与未钉住函数表悬垂
- **分类**：静态库多实例重复实现 / 架构边界需调整
- **源码证据**：
  - `boxpcxs/audio_backend/build.ps1:26-46`、`acphal/build.ps1:47, 83`、`chad/build.ps1:31, 55`、`xapu/build.ps1:31, 55`：4.4 MB 的 `/MT` 静态库同时链接进 `AcpHal.dll`、`chad.dll`、`xapu.dll`。
  - `boxpcxs/audio_backend/src/audio_shared_host.cpp:23-28, 113-127, 220, 265, 479-499`、`acphal/acphal_internal.h:88-93`、`xapu/xapu.cpp:220-239, 588-604`、`chad/chad.cpp:297-301, 498-511`：三个 DLL 各自实例化独立的 `ProcessSharedAudioHost::LocalInstance()` 与全局 `gBoundAbiHost`（`AcpHal.dll` 还额外构造第二个 `AudioHostController::sharedHost_` 覆写 `gBoundAbiHost`）。`ResolveProcessSharedAudioHost` 用未加引用的 `GetModuleHandleW(L"AcpHal.dll")` 查找导出，失败即回退到各 DLL 私有的 `LocalInstance()`；且激活 WASAPI 时硬编码 `tapAcpShapeToMixBus = true` 无视默认关闭策略。
- **风险与冗余成本**：
  - 若 `xapu.dll` 或 `chad.dll` 先于 `AcpHal.dll` 初始化，各自拉起独立 `AudioMixBus` + `WasapiAudioSink` 线程（连同 `AcpHal`、`XAudio2_9` 最多 4 条 WASAPI 流并存）；后续 `RefreshSharedHost` 切到 `AcpHal.dll` 后，将旧 `LocalInstance()` 分配的 `tapStream` 整数句柄传给 `AcpHal.dll` 引发跨实例句柄错位，且若 `AcpHal.dll` 先卸载，缓存的裸函数表指针立即悬垂崩溃。
- **可执行设计**：
  - 将 `pc_compat_audio_backend.lib` 拆解为纯无状态编解码/DSP 算子库（按需链接对应目标，不含任何全局单例、混音器或 WASAPI 线程）；从 `chad.dll` 与 `xapu.dll` 彻底移除 `LocalInstance()` 回退混音器/WASAPI，需要共享宿主时通过 `GET_MODULE_HANDLE_EX_FLAG_PIN` 安全绑定单一宿主（`AcpHal.dll` 内部也仅保留唯一宿主实例），并由 `OffloadTapToMixBusEnabledFromEnv()` 统一控制 `tapAcpShapeToMixBus`。
- **验收条件**：
  - 乱序初始化（先 `XApuConnect`/`XDspConnect` 后加载 `AcpHal.dll`）下三模块 `GetHostIdentity()` 100% 一致，全进程 `AudioMixBus <= 1` 且无跨实例句柄串用。

### 5.3 [P0] `xgameruntime` 中 `XPackage` 全槽位 `E_NOTIMPL` 契约失配，且 `XGameSave`/`PLS` 默认落入 `%TEMP%`（Runner `$work` 临时目录）导致存档易失
- **分类**：架构契约缺口 / 数据易失隐患
- **源码证据**：
  - `boxpcxs/xgameruntime/xgameruntime.cpp:55, 107-108, 254-255`、`xgr_async.cpp:18-37`、`xgr_services.cpp:342-365`：`kIidPackage` 直接返回通用 `StubVtable()`（所有方法一律 `E_NOTIMPL`），`PC_COMPAT_PACKAGE_ID` 实际仅被 `StoreVtable` 槽 `0x208` 读取，与 `STATUS_MATRIX.md` 及 `launch_mapped.ps1:687` 声称的 `XPackage` 支持不符。
  - `boxpcxs/xgameruntime/xgr_gamesave_storage.cpp:73-90`、`xgr_services.cpp:93-113, 152` 与 `boxpcxs-runner/mapped/launch_mapped.ps1:832-833`：`XGameSave` 未设 `PC_COMPAT_GAMESAVE_DIR` 时落入 `%TEMP%\pc_compat_gamesave`，`PLS` 硬编码 `%TEMP%\pc_compat_pls`（无环境变量覆盖且每次 `PlsGetSpaceInfo` 递归全扫目录）；而 `launch_mapped.ps1` 将 `TEMP`/`TMP` 重定向至临时工作目录 `$work` 且未设 `PC_COMPAT_GAMESAVE_DIR`。
- **风险与冗余成本**：
  - 游戏调用 `XPackageIsPackagedProcess` / `GetCurrentProcessPackageIdentifier` / `FindChunkAvailability` / `GetMountPath` 全部失败返回 `E_NOTIMPL`；清理 Runner `$work` 或系统清理 `%TEMP%` 会直接抹除玩家存档与 PLS 持久化数据。
- **可执行设计**：
  - 实现 `xgr_package.cpp`（对齐 GDKX 261000 `XPackage` vtable，关联 `PC_COMPAT_PACKAGE_ID` 与映射根目录 `$substRoot`）；将非测试进程下 `XGameSave` 与 `PLS`（新增 `PC_COMPAT_PLS_DIR`）默认根目录迁至持久化路径（如 `%LOCALAPPDATA%\BoxPCXS\<PackageId>\`），并在 `runner-manifest.json` / `launch_mapped.ps1` 中显式注入持久化存档目录。
- **验收条件**：
  - `xgr_sdk_abi_test.exe` 通过真实 GDKX `XPackage.h` 基础查询与挂载路径断言；清理 Runner `$work` 临时目录后重进游戏存档与 PLS 数据完整保留。

### 5.4 [P1] 音频三协处理器（SHAPE/CHAD/XAPU）前后端重复实现、`AcpShapeBackend` 全局锁双队列串行化与 `XApuQueueBackend` 15KB 全死码
- **分类**：冗余链路 / 死代码
- **源码证据**：
  1. `boxpcxs/acphal/acphal_scarlett.cpp:308-360` + `acphal_heap.cpp:156, 277, 450` vs `audio_backend/src/acp_shape_backend.cpp:154-237, 639-768, 847-1092`：`ShapeContextManager::HandleScarlettXmaCommand` 已实现无全局锁分片 350 路 XMA2 解码，但每次 `SubmitCommand`（含高频 `0x12` consume）仍先调 `AcpShapeBackend::SubmitScarlettCommand` 抢全局 `queueMutex_`、向永不消费的 `AcpShapeBackend::msgRing_` 推消息并锁 `shapeMutex_` 篡改 `xmaContexts_[0]`；`ApuHeapManager` 还将每次分配同步双写进 `AcpShapeBackend` 的两棵 `std::map` 红黑树；`Src`/`Filt`/`Eq` 分支在 `acphal_shape.cpp:344` 已提前拦截，100% 不可达。
  2. `boxpcxs/chad/chad.cpp:53-134, 248-265` vs `audio_backend/src/chad_xdsp_backend.cpp:612`：每条卷积流（立体声 IR 每流 2 个）实例化完整 `ChadXdspBackend` 会话管理器（携带冗余锁、流哈希表、256 槽命令环与零使用的 `scratchOut`），单块音频经历最多 5 次缓冲遍历/拷贝。
  3. `boxpcxs/audio_backend/src/xapu_queue_backend.cpp:1-394`、`xapu_queue_backend.h`、`audio_types.h:262-378`：生产环境 **100% 死代码**（`xapu/xapu.cpp` 未包含该头，且其 64B `XApuResult` / `XDspStreamStatus` 与真实 GDKX 80B `xapu_abi.h` / `chad_abi.h` 布局失配）。
- **可执行设计**：
  - 删除 `xapu_queue_backend.{h,cpp}`、`AudioBackendHost` 中零使用的协处理器成员及 `audio_types.h` 中漂移的第二套 ABI 结构；移除 `ScarlettAcpHalImpl` 对 `AcpShapeBackend::SubmitScarlettCommand` 的前置全局锁调用与 `ApuHeapManager` 红黑树双写；将 `ChadXdspBackend` 精简为纯无锁单流/双声道 FFT 卷积算子并将立体声拷贝收敛至 2 次。
- **验收条件**：
  - 四个音频测试套件全过；350 路并发 `0x12` XMA consume 热路径零全局互斥锁争用；`audio_types.h` 零重复协处理器 ABI 定义。

### 5.5 [P1] `XGameSave` 全局锁跨全容器 O(N) 刷盘持有阻塞主线程，且 `XUser`/`XStore` 绕过 `XAsyncGetResultSize` 引发越界风险
- **分类**：架构并发瓶颈 / ABI 契约漏洞
- **源码证据**：
  - `boxpcxs/xgameruntime/xgr_gamesave_blobs.cpp:108-116, 282-326`、`xgr_gamesave_storage.cpp:728-856`：后台异步线程执行 `CommitUpdateToDisk` 期间全程持有进程唯一 `GameSaveState::mutex`，在锁内执行 `LockFileEx`、全目录配额扫描及容器内所有未修改旧 Blob 的全量读出重写 + 逐文件 `FlushFileBuffers`。
  - `boxpcxs/xgameruntime/xgr_user.cpp:54-74, 170-227, 274-314` 与 `xgr_services.cpp:234-340`：`XUser`/`XStore` 异步接口硬编码 `ScheduleAsyncCompletion(async)`（`resultSize = 0, trackResult = false`），`*Result` 函数忽略 `XAsyncBlock*` 状态校验；若调用方按 GDK 标准先调 `XAsyncGetResultSize`（拿到 `0`）分配缓冲再调 `UsersGetGamerPictureResult:298`，无长度入参的 `memcpy(pixels, ..., 4096)` 将直接造成 **4096 字节堆溢出**。
- **可执行设计**：
  - `GameSaveState::mutex` 仅保护内存句柄表微秒级查找与 `inFlight` 标记，磁盘事务改由 per-provider 锁 + `GameSaveDiskLock` 保护，未变更旧代 Blob 优先 `CreateHardLinkW` 写时复制（仅对新增/修改 Blob 执行写盘与 `FlushFileBuffers`）；`XUser`/`XStore` 全部迁移至类型化 `StartLocalAsyncOperation` + `GetLocalAsyncResult[Size]`。
- **验收条件**：
  - 后台异步提交含 32 MiB 旧 Blob 容器期间主线程 `CreateUpdate`/`SubmitBlobWrite` 耗时 `< 1 ms`；`XAsyncGetResultSize` 对 `XUserGetGamerPictureAsync` 准确返回 `4096`，对未完成 `XAsyncBlock` 返回 `E_PENDING`。

### 5.6 [P1] `GameInput` 与 Runner 四轨输入注入并存、采样线程同步磁盘 I/O 竞态、自动化未隔离物理外设及系统 `GameInput.dll` 强绑定
- **分类**：冗余链路 / 实时线程 I/O 与 COM 边界缺陷
- **源码证据**：
  1. 四轨并存：`gameinput.cpp:765-781`（`SCRIPT` + `SCRIPT_FILE`）、`:573-715`（`LIVE_FILE`）与 `boxpcxs-runner/diag/launch_diag.cpp:841-913, 1147-1161`（`-Keys` / `KeyPump` 向窗口发 `PostMessageW(WM_KEYDOWN)` 并同步 `Sleep(hold)`，但 `gameinput.cpp:983` 读 `GetAsyncKeyState` 根本收不到窗口消息，纯属阻塞监控循环的无效死轨）。
  2. `boxpcxs/gameinput/gameinput.cpp:601-700, 1526-1582` 与 `boxpcxs-runner/passive/playtest.py:252-258, 650-659`：`LiveInputController::Sample` 每 40ms 在游戏输入采样线程持锁同步执行 `GetFileAttributesExW` + `CreateFileW` + `ReadFile`，且第 `669-671` 行在 `ParseLiveCommandText` **之前**提前更新 `lastWriteTime_`/`lastFileSize_`（遇到 `playtest.py` 非原子 `"wb"` 截断回退半写文件时会永久吞掉单次 `SEQ` 脉冲）；同时 `playtest.py` 未关闭默认开启的物理 `XInput` 与桌面键鼠，导致测试机手柄漂移或前台按键串扰自动化状态机。
  3. `gameinput.cpp:39-58, 151-165, 1406-1445, 1615-1643`：强依赖 `System32\GameInput.dll`（缺失时即使仅用虚拟手柄也返回 `E_FAIL`）；`DllCanUnloadNow` 未统计存活虚拟 COM 对象计数；`RegisterReadingCallback(dev=nullptr)` 漏拦虚拟手柄；`RegisterDeviceCallback` 传入 `tok=nullptr` 时向回调传非法 token `0`；未加载 `d3d12_xs.dll` 时每次采样重复调 `GetModuleHandleW(L"d3d12_xs.dll")`。
- **可执行设计**：
  - 删除 `launch_diag.cpp` 的 `KeyPump` 与 `launch_mapped.ps1 -Keys` 死轨；将 `LIVE_FILE` 升级为命名共享内存无锁 SeqLock（或移出采样热路径且仅在解析成功后提交文件时间戳，移除 Python 非原子 `"wb"` 回退）；`playtest.py` 自动化运行默认注入物理输入隔离标志；支持无 `System32\GameInput.dll` 时的纯虚拟降级、补齐 `g_liveComObjects` 卸载保护、全局 `RegisterReadingCallback` 虚拟分发与 `d3d12_xs.dll` 单次有界探测。
- **验收条件**：
  - `GetCurrentReading` 热路径零磁盘 I/O 系统调用；半写文件恢复单测不丢 `SEQ` 脉冲；屏蔽系统 `GameInput.dll` 时虚拟手柄与 `DllCanUnloadNow` 计数正常工作。

### 5.7 [P2] `acphal/audio_trace.h` 兄弟模块反向引用、单进程 5 重 `timeBeginPeriod(1)` 与 `chad`/`xapu` 缺失 `/Gy /OPT:REF`
- **分类**：目录耦合 / 构建产物膨胀
- **源码证据**：
  - `chad.cpp:2`、`xapu.cpp:2`、`xaudio2_9_shim.cpp:15` 反向 `#include "../acphal/audio_trace.h"`；头文件内联静态单例 `ProcessTimerResolution1ms`（`audio_trace.h:34-86`）连同 `WasapiAudioSink` 在单进程内重复调用 5 次 `timeBeginPeriod(1)` 并在静态析构期跨 DLL 调 `winmm!timeEndPeriod`，`BoostAudioThreadPriorityOnce:139` 丢弃 `AvSetMmThreadCharacteristicsW` 句柄，`XAudio2CompatWrapper` 未配对活跃实例计数释放 1ms 定时器也未钉住自身模块。
  - `boxpcxs/chad/build.ps1:31, 39` 与 `xapu/build.ps1:31, 39` 未开启 `/Gy` 与 `/OPT:REF /OPT:ICF`，且 `audio_decoders.cpp` 混入测试用 CELT 编码器，把整套未使用的 XMA2 / Opus / FFT-IR / WASAPI 代码全部打进 `chad.dll` 与 `xapu.dll`。
- **可执行设计**：
  - 将音频公共辅助上移至 `common/audio_rt_common.h` 并复用 `debug_trace.h`；移除静态析构中的 `timeEndPeriod`，在 `XAudio2CompatWrapper` 按活跃引擎计数配对管理定时器与模块钉住；为 `chad`/`xapu` 补齐 `/Gy` + `/OPT:REF /OPT:ICF` 并将测试编码器拆入测试 TU。
- **验收条件**：
  - 零 `../acphal/` 跨模块引用；销毁全部 `IXAudio2` 实例后 1ms 定时器引用归零；`chad.dll` 与 `xapu.dll` 符号表不再包含无关编解码器符号。

---

## 6. 构建系统、启动器、Runner、PSO 离线预编译与诊断工具链

### 6.1 [P0] WPF 启动器（`vicebox/launcher_gui`）与 `boxpcxs-runner` 生命周期及 Manifest 契约分裂
- **分类**：跨仓架构分裂 / 脏环境残留
- **源码证据**：
  1. `vicebox/launcher_gui/Services/LaunchSessionService.cs:87-177, 340, 375, 411-451`：启动时调用 `launch_mapped.ps1` **未传 `-Playable`**，绕过了 `launch_mapped.ps1:232` 的必填兼容 DLL 完整性门禁；在 C# 中重复手工拼装环境变量却漏掉 `-NativeHost`、`-MenuPrewarm`、`-EnableMouseLook`；点击 `Stop` 时直接 `proc.Kill(entireProcessTree: true)` 强杀 `pwsh.exe`，跳过 `launch_mapped.ps1:855-963` 的 `finally` 还原块，仅卸载硬编码 `"G:"` 盘符而将暂存的 shim DLL 与 `bpx-*.tmp` 派生 EXE 遗留在 `vicebox/runner/work/mapped_root/`（当前磁盘已存在 `amd_fidelityfx_dx12.dll` 与 `bpx-823c1bb61aa74de2b413888567908f90.tmp` 残留）。
  2. `vicebox/launcher_gui/Services/WorkspacePaths.cs:38-46, 131-188, 240-272`：完全不读取 `vicebox/runner-manifest.json`，硬编码 `"shaders_rtx4070.pcshp"`、`"cache/translated_shaders_rtx4070"`、`"G:"` 等路径，找不到相邻仓时静默回退到 `viceBoxRoot`。
  3. `vicebox/runner-manifest.json:40-49` vs `boxpcxs-runner/mapped/launch_mapped.ps1:233-239, 561, 593, 665`：`required_playable_dlls` 仅校验 8+1 个 DLL，漏掉实际静默按 `Test-Path` 可选暂存的 `XAudio2_9.dll`、`XboxBvhBuilder.dll`、`amd_fidelityfx_loader_xbox.dll`、`amd_fidelityfx_upscaler_xbox.dll`、`amd_fidelityfx_dx12.dll`（对比 `xbox-voxel-demo-runner/runner-manifest.json` 已声明宿主与 FSR DLL）。
- **可执行设计**：
  - `WorkspacePaths.cs` 直接反序列化 `runner-manifest.json` 获取所有默认路径与 `subst_drive`；`LaunchSessionService.Start` 显式传 `-Playable`（或统一走 `run.ps1 -Action play`）并将环境变量拼装收口至 Runner，补齐 `NativeHost`/`MenuPrewarm` 选项；停止会话改为通知目标进程退出使 `launch_mapped.ps1` 正常执行 `finally`（并提供幂等启动前/停止后 `-CleanupOnly` 清扫）；补齐 `vicebox/runner-manifest.json` 的 `required_playable_dlls`。
- **验收条件**：
  - 移走 `boxpcxs/bin/XAudio2_9.dll` 或 `d3d12_xs.dll` 时 GUI 点击 Launch 立即前置报错；点击 Stop 后 `subst` 卸载且 `mapped_root` 内零 shim DLL 与 `bpx-*.tmp` 残留。

### 6.2 [P0] `vicebox/title_hooks/build.ps1` 缺失 `/showIncludes` 与 `deps = msvc`，跨仓 ABI 头文件变更静默跳过重编
- **分类**：构建依赖追踪缺陷
- **源码证据**：
  - `vicebox/title_hooks/build.ps1:37-60`：生成 `build.ninja` 时 `cflags` 未加 `/showIncludes`，`rule cxx` 未设 `deps = msvc`，未声明任何头文件依赖且每次无条件重写 `build.ninja`。
- **风险与冗余成本**：
  - 修改 `boxpcxs/common/title_hooks_abi.h`、`pc_compat_config.h` 或本地 `vicebox_hooks.h` 后运行增量 `vicebox/build_all.ps1`，Ninja 静默跳过 `.obj` 重编，产出 ABI 错位的旧 `vicebox_title_hooks.dll`。
- **可执行设计**：
  - 引入 `$compatRoot\tools\ModuleBuildCommon.ps1`，配置 `msvc_deps_prefix`、`/showIncludes`、`deps = msvc` 与 `Write-BoxPcXsNinjaFileIfChanged`。
- **验收条件**：
  - `ninja -C vicebox/title_hooks/build -t deps` 显示全部 5 个 `.obj` 头文件依赖 `(VALID)`；触碰 `title_hooks_abi.h` 后增量构建自动重编 `vicebox_title_hooks.dll`。

### 6.3 [P1] PSO 预编译/预热三套工具链重叠、`precompile_shaders.cpp` 跨仓直编 `d3d12_xs` 私有源码及 `CreateXboxDevice` 内 `ExitProcess` 死劫持
- **分类**：跨仓耦合 / 冗余工具链 / 死代码
- **源码证据**：
  1. `boxpcxs-runner/pipeline/precompile_shaders/build.ps1:58-63`、`Precompile-Shaders.ps1:47-53, 73-86, 174`、`precompile_shaders.cpp:1-1102`：跨仓直接把 `boxpcxs/d3d12_xs/translated/*.cpp` 4 个私有实现文件重编进 `precompile_shaders.exe`（迫使用户点击 GUI “预编译”时本机必须装有 `cl.exe`）；仅支持 Compute，默认跳过全部含静态采样器的 PSO（`L705, L746`），甚至 `--list-targets`（`L606`）也先创建硬件 `ID3D12Device1`。
  2. `boxpcxs-runner/pipeline/precompile_shaders/warm_processes.py:28-72, 186, 268, 384-393`、`pipeline/prewarm.ps1:30-98`、`MainViewModel.cs:20-25`：Python 重复手写一份 `PCSHPK01` FNV-1a 指纹计算；`L186` 强制剥离 `PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB`；`Precompile-Shaders.ps1:50` 在 `-NativeHost` 未指定 `-Jobs` 时误传 `--host-jobs 1` 把子进程压成单线程；输出 `PROGRESS`/`SUMMARY` 与 GUI 正则 `[done/total]` 失配。
  3. `boxpcxs/d3d12_xs/core/d3d12_xs_exports.cpp:1322-1341` vs `1607-1647` & `translated_pso_scheduler.cpp:3730-3765`、`translated_graphics_bridge.cpp:3543-3656`：`D3D12XboxCreateDevice` 内仍残留零调用方的旧版 `PC_COMPAT_D3D12_HOST_PREWARM_MANIFEST` + `ExitProcess()` 死劫持；现役 `RunHostComputePrewarm` / `RunHostGraphicsPrewarm` 一次性无上限实例化全部目标驱动 PSO 驻留内存并用 `10ms` `sleep_for` 轮询，且 `RunHostGraphicsPrewarm` 在 `compiler->Shutdown()` 后重复调用 `library->SaveIfDirty(true)`。
- **可执行设计**：
  - 删除 `d3d12_xs_exports.cpp:1322-1341` 的 `ExitProcess` 死分支；将全包目标枚举、静态采样器确定性 Priming、有界滑动窗口（编译入 `.psolib` 后立即 `Reset()` 释放驱动 PSO，条件变量唤醒替代 `10ms` 轮询）统一收口至 `boxpcxs-host.exe` + `d3d12_xs.dll` 的 `BoxPcXsPrewarm*` 导出；退役 `boxpcxs-runner` 中跨仓直编 `d3d12_xs/translated/*.cpp` 的 `precompile_shaders.cpp`；修复 `--host-jobs` 默认值、串联 Graphics `.gpr` 预热并统一进度输出协议。
- **验收条件**：
  - 无需 `cl.exe`、仅凭 `boxpcxs/bin`（`boxpcxs-host.exe` + `d3d12_xs.dll`）即可完成 CLI/GUI 的 Compute（含静态采样器）与 Graphics 预热，峰值内存随目标数有界，GUI 进度条正常推进至 100%。

### 6.4 [P1] `boxpcxs-runner` 双套不兼容 `parse_telemetry_text`、双套 Timeline JSONL 协议与 `runtime_telemetry_summary.h` 100% 过时恒零计数器
- **分类**：冗余解析器 / 失效诊断逻辑
- **源码证据**：
  - `boxpcxs-runner/passive/telemetry_analysis.py:151-266`（嵌套字典 + `{count, ms}` 拆分） vs `boxpcxs-runner/validators/validate_run.py:23-90`（点号扁平键 + 原始字符串，被 `reports/report.py` 调用）。
  - `boxpcxs-runner/runner/process.ps1:11-26, 63-64`（`process-memory.jsonl` 字节单位 + `telemetry-timeline.jsonl` 原始文本） vs `passive/playtest.py:30, 158-162, 624, 737`（`process_memory_timeline.jsonl` MiB 单位 + `telemetry_timeline.jsonl` 预解析字典）。
  - `boxpcxs-runner/diag/runtime_telemetry_summary.h:286-337, 377-399`：匹配的 7 类 `Scarlett PresentX` / `ExecuteCommandListsX` / `native Close` `OutputDebugString` 前缀在现行 `boxpcxs` 源码中 **0 处存在**，导致 `launch_diag.exe` 报告的 `RUNTIME_COUNTERS graphics` 与 `close_statuses` 恒输出全 `0` / `none`。
- **可执行设计**：
  - 将 `parse_telemetry_text` 统一收敛至 `collectors/telemetry_fields.py` 单一 AST 解析器（按需提供 10 行扁平化视图辅助函数）；统一 Active/Passive 模式的时间线 JSONL 文件名与字段单位；移除 `runtime_telemetry_summary.h` 中失效的 `GraphicsCounters` 字符串匹配与假零行，改为直接从 `PC_COMPAT_TELEMETRY_FILE` 提取真实帧与录制计数。
- **验收条件**：
  - `boxpcxs-runner` 仅存单一 `parse_telemetry_text` 实现，`tests/test_framework.py` 与 `tests/test_passive_telemetry.py` 全过，`launch_diag` 报告不再出现恒零的 `RUNTIME_COUNTERS graphics`。

### 6.5 [P1] 构建体系不一致（`d3d12_xs` 每 TU 派生 118 个 `pwsh.exe`、5 个模块未接入 Ninja 全量重编、`build_all.ps1` 测试漏标与硬编码 Insiders MSBuild）
- **分类**：构建与工具链不一致
- **源码证据**：
  1. `boxpcxs/d3d12_xs/build.ps1:255, 263-266`：118 个编译目标每个均派生 `pwsh.exe -NoProfile -File ..\..\tools\Invoke-MsvcNinjaCompile.ps1`，未采用其余 9 个 Ninja 模块零进程包装开销的 `ModuleBuildCommon.ps1` `/showIncludes` 方案。
  2. `host`、`xmem`、`xbox_bvh_builder`、`xgameruntime`、`amd_fidelityfx_xbox` 及 `boxpcxs-runner/diag/build.ps1` 未接入 Ninja：无改动重复构建时仍全量串行重编（其中 `xgameruntime` 与 `amd_fidelityfx_xbox` 不支持 `-Clean`/`-Jobs`，`xbox_bvh_builder` 在 `-SkipTests` 下仍编译测试 EXE，`xmem` 手写 `$sharedHeaders` 易漏间接依赖且内部重跑 `cpu_isa_compat\build.ps1`）。
  3. `boxpcxs/build_all.ps1:36-52, 187-218`：`xmem` 与 `amd_fidelityfx_xbox` 被误标 `SupportsVs = $false`；`TestExes` 在 `-SkipBuild` 路径漏登 `d3d12_xs` 其余 14 个测试套件、`xgameruntime` 3 个测试、`gameinput_sdk_abi_test.exe` 及 `host_pe_test.exe`。
  4. `xbox-voxel-demo/build.ps1:4, 24-29` 与 `xbox-voxel-demo-runner/build_all.ps1:9`：硬编码 `Visual Studio\18\Insiders\...\MSBuild.exe` 无 `vswhere.exe` 回退，且每次无条件调用 18 次 `dxc.exe` 覆写着色器头文件迫使 C++ 全量重编。
- **可执行设计**：
  - `d3d12_xs/build.ps1` 切换至 `ModuleBuildCommon.ps1` 原生 `/showIncludes` 并删除 `Invoke-MsvcNinjaCompile.ps1`；将上述 5 个模块与 `diag/build.ps1` 统一迁移至 Ninja 增量构建并对齐 `-Clean/-Jobs/-SkipTests/-VsInstallPath` 参数与完整测试清单；`xbox-voxel-demo` 接入 `vswhere.exe` 并为 `dxc.exe` 增加时间戳增量判断。
- **验收条件**：
  - 无源码改动二次运行 `boxpcxs/build_all.ps1 -SkipTests` 时 15 个模块全部走 Ninja `no work to do`；`-Clean` 与 `-SkipBuild` 行为完整覆盖全部模块与测试集；标准非 Insiders VS 环境可正常增量构建 `xbox-voxel-demo`。

### 6.6 [P1/P2] 通用仓混入商业游戏硬编码 RVA、8 个 C++ 埋点已删除的死脚本、7 个游离于门禁外的有效 Present 单测与脏文件/`.gitignore` 缺口
- **分类**：仓库职责越界 / 遗留死工具与未纳管测试
- **源码证据**：
  1. **商业目标 RVA 越界混入通用仓**：`boxpcxs/tools/sample_opening_view.py:45-71` 与 `boxpcxs-runner/diag/trace_roomshell_14.py:4-21, 45-138` 重复硬编码 `game_scarlett_master.exe`（Americas v1.0.2.1）的 `TimeDateStamp=0x6AF783D4`、相机矩阵 RVA（`0xA210D10`, `0xA94BBB0`）与 `roomshell_14` 资产哈希；`boxpcxs/tools/verify_pack_writeback.py:22` 硬编码 `{0x0038FD58, 0x035B7858}`；`boxpcxs-runner/diag/launch_diag.cpp:637-644` 硬编码 RAGE `Entity.ModelInfo+0x9C` 偏移解引用。
  2. **8 个离线脚本对应的 C++ 埋点已彻底删除（全仓 C++ 0 命中）**：`boxpcxs/tools/` 下的 `analyze_pack_coverage.py`、`join_pack_protection.py`、`verify_pack_writeback.py`、`analyze_static_scissors.py`、`analyze_terrain_coverage.ts`、`verify_scene_capture.ts`（含 `test_verify_scene_capture.ts`）、`replay_descriptor_pool.py` 以及 `trace_roomshell_14.py` 的 `cmd_analyze`（现役仍有 C++ 发射源的通用脚本仅 `queue_timing.py`、`inspect_pass_probe.py`、`inspect_indirect_trace.py`）。
  3. **7 个有效 C++ Present/PassProbe 单测游离于所有构建门禁之外**：`boxpcxs/tools/test_pass_probe_slots.cpp`、`test_pass_probe_rtv_mip_gpu.cpp`、`test_present_destination_rect.cpp`、`test_present_diagnostics.cpp`、`test_present_hdr_policy.cpp`、`test_present_plane_trace.cpp`、`test_present_studio_range.cpp` 未被任何 `.ps1` 编译执行；`test_memory_gdkx_abi.ps1` 与 `Test-AudioGdkxAbi.ps1` 将产物跨目录写进 `d3d12_xs/build_ninja` 与 `chad/build`。
  4. **脏文件与 `.gitignore` 缺口**：`boxpcxs` 根目录残留 `t.obj`、`t2.obj`、`test_pass_probe_slots.obj`，子目录残留 `d3d12_xs/build_r77/`、`amd_fidelityfx_xbox/build/dd_vsdevcmd18*.log`、`tools/__pycache__/`（`boxpcxs/.gitignore` 漏写 `__pycache__/` 与 `build_*/`）；`vicebox` 残留空 `.worktrees/`（`.gitignore` 漏写）、`mapped_root` 临时文件及 `vicebox/runner/build/` 下未被自动清理匹配的 20+ 个历史备份目录（含 74,000+ 个 `.gpr` 小文件）。
- **可执行设计**：
  - 从 `boxpcxs/tools/` 删除 7 个 C++ 埋点已移除的失效脚本（及对应 `.ts` 测试）；将仍需使用的游戏专属实时采样逻辑去重迁入 `vicebox/tools/diag/`，清除 `boxpcxs` 与 `boxpcxs-runner` 中所有特定游戏 PE 时间戳/RVA/结构体偏移；将 7 个有效 Present/PassProbe C++ 测试正式迁入 `d3d12_xs/tests/present/` 并挂入 `d3d12_xs/build.ps1` 的 `cpu`/`gpu` Gate；补齐 `.gitignore` 并清理上述未跟踪临时产物。
- **验收条件**：
  - `boxpcxs` 与 `boxpcxs-runner` 全仓搜索特定游戏 PE 时间戳与硬编码 RVA 0 命中；`d3d12_xs/build.ps1 -Gate cpu` 与 `-Gate gpu` 自动编译运行上述 7 个 Present/PassProbe 测试；五仓 `git status` 干净无 `__pycache__`/`*.obj`/`.worktrees` 脏项。

---

## 7. 收敛优先级与跨模块准入约束

| 批次 | 范围 | 收敛目标与准入约束 |
| --- | --- | --- |
| **P0-A（契约与防损毁）** | §1.1 配置单一真源、§1.4 `BuddyFree` 枚举、§6.1 Launcher/Runner 契约、§6.2 `title_hooks` Ninja 依赖、§5.3 `XPackage`/持久化存档目录 | 消除用户配置与存档被静默覆盖/清空及增量编译 ABI 错位风险；以跨仓 CLI/GUI 等价性单测与 `ninja -t deps` 验收。 |
| **P0-B（并发、生命周期与状态机）** | §1.2 Title Hooks 前置安装与模块钉住、§1.3 `system_profile_hooks` 单一所有者、§5.1/§5.2 音频宿主解耦与 `DllMain` 安全卸载、§3.1 HWRT 屏障/状态机接线、§3.2 FSR3 `pcContext` 退役租约与 Packed-HDR/D24S8 格式、§3.3 预算删除后的 L0/BAR 放置修复 | 按模块独立提交并运行对应并发加载/卸载压力测试、D3D12 Debug Layer、GPU Readback 及 `test_placement_policy` 生产路径断言，禁止与大面积重构捆绑。 |
| **P0-C（着色器与纹理几何真源）** | §2.1/§2.2 RDNA2 3D Swizzle 统一与 AVX2 引擎下沉、§2.3 XMem 批处理代次与 Epoch 扩容、§4.1 `RECTLIST` GS 统一、§4.2 `kFeatRootIndexedViews` Graphics/Compute 掩码解耦 | 保持 bit-exact Tile/Detile 预言机、GPU 像素读回及 R137 真实动态索引对照；在 Compute 绑定事务未完成前严禁放开 Compute 侧 `kFeatRootIndexedViews`。 |
| **P1（热路径去重与工具链收敛）** | §2.4~§2.8 存储通知/BCPack/Detile 预热/`mappingLock`/XMem ABI、§3.4~§3.5 外部保活去重与 PSO 单次哈希、§4.3~§4.5 免扫 Bitcode/转译单次前端/DXIL 零拷贝切片、§5.4~§5.6 音频单层化/`XGameSave` 细粒度锁/`GameInput` 死轨清理、§6.3~§6.6 预热收口 `boxpcxs-host`、遥测单解析器、全仓 Ninja 化与通用仓去游戏 RVA | 每项优化独立验证同工作量 CPU/内存/锁竞争收益与 GPU 数据一致性；构建、转译与预热并发数合计严格控制在主机物理核心二分之一以内（`<= 8` 核）。 |
| **P2（编译扇出与基础设施整洁）** | §1.6 `common/` 工具去重、§2.9 TLS 区间缓存合并与 XMem 拆分、§3.6 `d3d12_xs` 巨型头解耦、§4.6/§5.7/§6.6 死模块/测试纳管/脏文件清扫 | 删除前核对全五仓正常调用链，仅在功能与导出表 100% 等价且全套 Strict 回归通过后移除旧实现。 |
