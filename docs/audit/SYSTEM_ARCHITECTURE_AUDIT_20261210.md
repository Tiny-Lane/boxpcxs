# BoxPCXS 全系统架构边界、冗余链路与性能优化审计报告

> **基线：** `boxpcxs@7c764ba`、`boxpcxs-runner@d86b22d`、`vicebox@276e9b6`、`xbox-voxel-demo@bff964a`、`xbox-voxel-demo-runner@4bd48fe`（2026-12-11，跨仓清理及后续批次复核）。
> **职责边界：** 本文维护跨五仓全系统（宿主/CPU ISA/公共契约/Title Hooks、XMem/XCRDAPI/RDNA2、FidelityFX 桥接与 `d3d12_xs` 编译架构、`victory-shader` 离线转译与 PCSH 契约、音频栈/GDK/GameInput、Runner/Launcher/构建与诊断工具链）现存的**架构调整项、冗余代码/链路与性能优化方向**。D3D12 内部实机渲染正确性、Queue/Descriptor/UMA/HWRT 热路径性能与宽派发专项分别由 [D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md)、[D3D12 架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)、[宽派发专项](WIDE_DISPATCH_PLAN_20261209.md) 独立维护，本文与其零重复登记。

---

## 1. 跨仓控制面、宿主加载、CPU ISA 兼容与公共契约边界（Host / CPU ISA / Common / Title Hooks）

### 1.1 [P2 重开约束] CPU ISA 跳板池容量边界
- **源码证据**：`boxpcxs/cpu_isa_compat/cpu_isa_compat.cpp:223-225`（每槽 `96` 字节，`8 × 4 KiB` 页共 `336` 个跳板槽）。
- **技术约束与重开条件**：仅在实机证实高频指令点在真实标题内耗尽 `336` 槽且持续回退 VEH 时，才扩展为变长 16 字节对齐跳板页池。修改时必须保留 `±2 GiB` 近邻可达、W^X 页面权限、瞬态 RIP 冲突下的 RX 跳板复用以及 Windows 11 `KiPreprocessFault` 跨线程改码零参数 AV（`NumberParameters == 0`）重试路径。

### 1.2 [P2 冗余清理] Title 字节补丁描述符结构重复与 `ReserveTitleDisplayMemory` 自进程 `ReadProcessMemory`
- **源码证据**：
  - `boxpcxs/xmem/xmem.cpp:19-88` 将 `common/title_hooks_abi.h:25-50` 的 `BoxPcXsLeafReplacementSpecV1`、`BoxPcXsBytePatchSiteV1`、`BoxPcXsSse4aInsertqSiteV1` 逐项拷贝至临时 `std::vector`，以转换到 `cpu_isa_compat/cpu_isa_compat.h:24-49` 布局等价的 `LeafReplacementSpec`、`BytePatchSite`、`Sse4aInsertqSiteDescriptor`。
  - `vicebox/title_hooks/vicebox_title_hooks.cpp:32-102`（`ReserveTitleDisplayMemory`，行 `79-90`）连续 4 次调用 `ReadProcessMemory(GetCurrentProcess(), ...)` 读取同进程 PE 头与目标函数前导字节。
- **可执行设计与验收**：
  - `cpu_isa_compat.h` 直接复用/别名化 `common/title_hooks_abi.h` 的三类补丁描述符结构并接受 `std::span`，消除 `xmem.cpp` 的重复结构与 `std::vector` 临时拷贝（保留 `TryInstallByteSitesPatchInModule` 的整函数 SHA-256 校验，不混入仅做单点校验的 `BoxPcXsTitleCodePatchV1` 或 `common/iat_patch.h`）；
  - `ReserveTitleDisplayMemory` 在模块边界校验后改为 `__try / __except` 进程内直接指针读取，消除 4 次内核态往返。

### 1.3 [P2] Bink 模块延迟加载后的亲和度处理
- **源码证据**：`boxpcxs/xgameruntime/xgr_system.cpp:520-532` 仅在单次初始化时用 `GetModuleHandleW(L"Bink2Scarlett.dll")` 检查并执行 `PatchAffinityImports`，延迟加载模块不会被拦截。
- **可执行设计与验收**：通过 `LdrRegisterDllNotification`（或首次使用钩子）对后续动态加载的 `Bink2Scarlett.dll` 复用 `PatchAffinityImports`；构建先宿主初始化、后动态加载模拟 Bink 的亲和度掩码回归。

### 1.4 [P2] FidelityFX 探针日志追加写与 `SplitMix64` 哈希辅助函数收敛
- **源码证据**：
  - `boxpcxs/amd_fidelityfx_xbox/ffx_xbox_runtime.cpp:1211-1228`（`AppendPassProbeLogLine`）仍手写 `CreateFileW(FILE_APPEND_DATA)` 样板（未接入 `boxpcxs/common/telemetry_file.h` 的长路径处理；注：`:235-309` 的 `telemetry_ffx_xbox.txt` 采用 `.tmp` 原子覆盖快照语义，保持现有契约不改为追加写）。
  - `boxpcxs/common/pc_compat_hash.h:48-54` 与 `d3d12_xs/scarlett_descriptor_bridge.h:3849-3855`、`d3d12_xs/core/uma/uma_sync_shared.h:43-49` 三处重复定义 `SplitMix64`。
- **可执行设计与验收**：`AppendPassProbeLogLine` 复用 `telemetry_file.h`，三处 `SplitMix64` 统一引用 `pc_compat_hash.h::SplitMix64`。

---

## 2. 虚拟/物理内存、DirectStorage 与纹理传输链路（XMem / XCRDAPI）

### 2.1 [P1] `XCRDAPI` SDK `BCPack.dll` 全局锁串行与原生 BC6H/BC7 切换门禁
- **源码证据**：`boxpcxs/xcrdapi/xcrdapi_decompress.cpp:67-110, 438-443`（`BCPack.dll::BCPackDecompress` 无实例句柄且 SDK 未承诺并发重入，`TryDecodeBcPackIntoSEH` 以全局 `SRWLOCK g_sdkBcPackLock` 串行化所有冷缓存 BC6H/BC7 解压；实验性无锁 clean-room BC6H/BC7 rANS 解码核位于 `scarlett_bcpack_decoder.cpp:2870-2881`）。
- **可执行设计与验收**：保持 SDK 模式下的互斥保护；在关闭 `BcPackDiskCache` 与占位回退的相同实机流式场景下，使用 `--sdk-bcpack` 与 `--verify-native-queue` 完成真实归档全量 BC6H/BC7 逐字节一致性、吞吐与队列延迟对照后，再将默认后端切换至无锁原生解码核。

- **现有证据**：原生分支已通过 472 条实际归档请求（8 条 BC6H、464 条 BC7）的 SDK 逐字节对照和关闭缓存、占位回退的开场实机验证。默认切换仍需按相同镜头及冷缓存测量吞吐与队列延迟。

### 2.2 [P1] `XMem` `mappingLock` 锁内按需提交剥离、只读虚拟区锁拆分与扁平页槽值表化
- **源码证据**：
  - `boxpcxs/xmem/xmem_physical.cpp` 在排他 `state.mappingLock` 内仍执行 `BatchCommitDemandSectionsLocked` 与首次 `EnsurePersistentView`；`xmem_internal.h` / `xmem_compat.cpp` 的只读 `state.virtualRegions` 查询仍共用 `mappingLock`。
  - `PlaceholderRegion::mappedPageViews` 目前存储红黑树迭代器（`ActiveMappingTable::const_iterator`），在未映射 64 KiB 池页及 `VisitLogicalPoolAliasesLocked` / `VisitPhysicalRangeLocked` 中仍回退 `state.activeMappings.upper_bound` 红黑树查找。
- **可执行设计与验收**：
  - 在固定 `pinnedSections` 生命周期后，将 `BatchCommitDemandSections` 与首次 `EnsurePersistentView` 前移至获取排他 `mappingLock` 之前，并将 `state.virtualRegions` 拆至独立 `virtualRegionLock`（**严禁**将 64 位高地址零额外物理提交的 `SectionBlock::EnsurePersistentView` 改为滑动窗口视图，以免重引入 VAD/TLB 抖动并破坏 `XMemCompatWriteLeasedPhysicalRangeRuns` 无锁写出指针生命周期）；
  - 将 64 KiB 托管池的 `mappedPageViews` 升级为直接内联 PFN/Section/保护标志的扁平值结构 `PoolPageSlot[]`（未映射槽 O(1) 直接判空，无需回退 `std::map::upper_bound`），`xmem_test.exe` 全绿。

### 2.3 [P2] `XCRDAPI` 邻接归档小读合并、冷缓存写缓冲复用与链接优化标志对齐
- **源码证据**：
  - `boxpcxs/xcrdapi/xcrdapi_decompress.cpp:1012, 1031`、`xcrdapi_file.cpp:43` 对同归档邻接小请求逐条发独立 `ReadFile`；`xcrdapi_bcpack_cache.cpp:546-553`（`EnqueueWrite`）在冷缓存未命中写盘时逐块 `new uint8_t[srcSize]` 拷贝。
  - `boxpcxs/xcrdapi/build.ps1:69, 75` 与 `boxpcxs/xg_xs/build.ps1:26, 34, 40` 未显式声明 `/Gy` 与 `/OPT:REF /OPT:ICF`。
- **可执行设计与验收**：若实机 I/O 剖析确认同文件小读显著，按同文件句柄、同队列优先级、邻接间隔 `<= 64 KiB` 且总长 `<= 4 MiB` 实施有界合并预读（严格保留每请求独立错误码、长度、取消与完成顺序）；冷缓存写队列在确认分配热点后改用有界缓冲池；统一补齐显式 `/Gy` 与 `/OPT:REF /OPT:ICF`。

### 2.4 [P1 冗余清理] `XMem` 零调用导出裁剪与剩余 3 类跨 DLL 私有 ABI 结构体单一真源化
- **源码证据**：
  - `boxpcxs/xmem/xmem.def:12`：`@9 XMemCompatHasSystemProfileHooks`（`xmem/xmem.cpp:612`）全五仓（含测试）零调用；`d3d12_xs/memory/scarlett_write_watch_journal.cpp:1104, 1131` 仍保留已未实际调用的 `@19 XMemCompatQueryPageGuardInfoEx` 符号解析。
  - 虽 `xmem_region_metadata.h` 与 `common/xcrdapi_write_notify_abi.h` 已统一主契约，但 `XMemCompatSectionRangeEpoch`、`XMemCompatWriteRun`、`XMemCompatPageIdentityEntry` 3 个跨 DLL 二进制结构体仍私有定义在 `xmem/xmem_internal.h` / `xmem/xmem_compat.cpp`，并在 `d3d12_xs` 内被手抄重复声明 7 次（`d3d12_xs/descriptors/descriptor_xmem_sec_epoch.h:18-30`、`d3d12_xs/core/cmdlist/cmdlist_side_state.cpp:225-236`、`d3d12_xs/core/uma/uma_buffer_refresh_internal.h:179-186`、`d3d12_xs/memory/scarlett_texture_readback.h:29-36`、`d3d12_xs/memory/scarlett_texture_readback.cpp:416-437`、`d3d12_xs/core/uma/uma_buffer_refresh.cpp:4997-5005`）。
- **可执行设计与验收**：将上述 3 个结构体与函数签名正式上移至 `xmem/xmem_region_metadata.h`（附 `sizeof`/`offsetof` `static_assert`）并删除 `d3d12_xs` 全部 7 处手抄副本；清理 `scarlett_write_watch_journal.cpp` 未使用的 `GetProcAddress` 与零调用导出 `@9`，全仓构建与 SDK ABI 测试通过。

### 2.5 [P2] 三套 TLS UMA 区间缓存统一（每线程 `309 KiB -> <= 96 KiB`）与 `XMem` 巨型文件拆分
- **源码证据**：
  - `d3d12_xs/uma_upload/uma_upload_memory.h:417-437`（`20 KiB`）、`d3d12_xs/srv_backing/srv_backing_layout.h:136-156, 280-304`（`160 KiB + 129 KiB = 289 KiB`）构成每线程 `309 KiB` 重复 TLS 页区间缓存；`xmem/xmem_state.cpp:155-168` 的 `t_fastUmaMru` 仅 1 槽，在流式 Pool A / Pool B 双池交替查询间互相驱逐。
  - `xmem/xmem_compat.cpp`（3,039 行）、`xmem_state.cpp`（2,565 行）、`xmem_physical.cpp`（1,978 行）与 `xmem_internal.h`（1,273 行）高度耦合。
- **可执行设计与验收**：将 `t_fastUmaMru` 扩为 4 槽，合并 `d3d12_xs` 双套 TLS UMA 缓存为 `d3d12_xs/memory/` 单一组件（每线程 TLS `<= 96 KiB`）；按职责将 `xmem` 拆分为 `fast_pools`、`veh_faults`、`gpu_page_mappings`、`layout_lease`、`metadata_watch` 独立 TU。

---

## 3. 图形外部桥接（FidelityFX）与 `d3d12_xs` 编译架构耦合

### 3.1 [P1/P2 性能与冗余] `amd_fidelityfx_xbox` 热路径单次 QI 聚合、无锁 Jitter 查询、构建期预编译 CS、零调用导出核查与 4,127 行文件拆分
- **源码证据**：
  - `boxpcxs/amd_fidelityfx_xbox/ffx_xbox_runtime.cpp:1530-1585, 2064, 2655-2663, 2812-2867, 2937-2983, 3200-3218`、`common/scarlett_native_unwrap.h:188-258`：每次 `ShimFfxDispatch` / `DispatchGenerateReactiveMask` 对命令列表连续执行 4 次独立 COM `QueryInterface`；无状态查询 `GETJITTEROFFSET` / `GETJITTERPHASECOUNT` / `GETRENDERRESOLUTIONFROMQUALITYMODE` 在活跃上下文下仍加锁 `ctx->mutex` 并跨 DLL 转发；`kInputUnpackHlsl` 与 `kFallbackUpscaleHlsl` 仍在运行时动态加载 `d3dcompiler_47.dll` 在线编译。
  - `amd_fidelityfx_xbox/ffx_xbox_control.cpp:253-325` 与 `.def`：`@9 PcCompatFfxSetResolutionScale`、`@10 PcCompatFfxSetQualityPresetLive` 全五仓无外部调用（**注意：`@8 PcCompatFfxQueryResolutionScale` 被 `xbox-voxel-demo-runner/title_hooks/title_hooks.cpp:106` `DemoHookBegin` 强依赖，必须保留**）；`ffx_xbox_runtime.cpp` 单文件达 4,127 行。
- **可执行设计与验收**：
  - 在 `scarlett_native_unwrap.h` 提供单次私有查询 `TryQueryScarlettExternalPassContext` 一次性返回 `{nativeCmdList, notifier, resourceScope, recordingLifetime}`；纯算术 Jitter/分辨率换算查询走无锁直返；
  - 将解包与回退 CS 改为构建期预编译字节码头文件，移除运行时 `d3dcompiler_47.dll` 依赖；保留 `@8` 并核对裁剪零外部消费的 `@9/@10`；将 `ffx_xbox_runtime.cpp` 拆分为 `ffx_xbox_unpack_fallback.cpp`、`ffx_xbox_pass_probe.cpp`、`ffx_xbox_telemetry.cpp` 与核心派发 TU，`scarlett_ffx_xbox_shim_test.exe` 全绿。

### 3.2 [P2] `d3d12_xs` 巨型头文件高扇出包含膨胀
- **源码证据**：`boxpcxs/d3d12_xs/core/d3d12_xs_internal.h:9, 17, 28-31` 与 `d3d12_xs/scarlett_present.h:9, 473`——85 个生产 TU 中，`scarlett_descriptor_bridge.h`（316 KB）被 54 个 TU 包含；`scarlett_present_capture.h`（109 KB 抓帧诊断实现）因 `ScarlettSwapChain` 按值内嵌 `std::array<ScarlettPresentCapture, 3>` 被拖入 38 个 TU（实际仅 6 个文件消费）；`uma_upload/*.h`（11 个头共 209 KB 纯 `inline`，0 个 `.cpp`）被 43~69 个 TU 包含。
- **可执行设计与验收**：将 `ScarlettSwapChain::captures` 改为前置声明 + `unique_ptr`/pimpl 并将相关方法下沉至 `.cpp` 以切断 `scarlett_present.h -> scarlett_present_capture.h`；新增 `uma_upload/uma_upload.cpp` 下沉非模板实现；剥离 `descriptors/descriptor_bridge_internal.h`。修改私有实现时 Ninja 增量重编 `.obj` 数下降 `70%+`。

---

## 4. 离线着色器转译器（`victory-shader`）与运行时 PCSH 管线契约

### 4.1 [P1] PCSH 自产 DXIL 显式原子元数据增补与 Atomic Buffer/Texture 精确判别
- **源码证据**：`boxpcxs/d3d12_xs/translated/translated_shader_cache.cpp:415-552`（`DxilWriteScanner` / `ScanDxilWrites`）在加载自产 `.pcshp` 着色器时仍需运行时扫描 DXIL Bitcode 识别 UAV 写与原子操作，且 `atomic_ = true`（行 `432-433`）仅记录布尔值，未在操作码层区分 Buffer 与 Texture 原子目标。
- **可执行设计与验收**：在 PCSH 记录头与 `victory-shader` 发射端增补已验证的显式 UAV 写/Buffer 原子/Texture 原子位掩码，使自产 PCSH 条目彻底省去运行时 `ScanDxilWrites` Bitcode 扫描（仅外部未转译裸 DXIL 保留 `dxbc_bitcode_parser.cpp` 后备），以真实 Buffer/Texture 原子着色器校验屏障与 GPU 输出一致性。

### 4.2 [P1] `.pcshp` 只读映射视图零拷贝 `std::span` 切片与 `GraphicsTemplateStore`/`RootSigInternPool` 整分片 `clear()` 淘汰优化
- **源码证据**：
  - `boxpcxs/d3d12_xs/translated/translated_shader_cache.cpp:1270-1275, 1681-1684, 1754`、`scarlett_translated_shader_cache.h:875-882`：`.pcshp` 已全生命周期只读 `MapViewOfFile`（`mappedView_`），但 `PreparedGraphicsTemplate` 与 `PrepareComputeFromEntry` 仍将 DXIL 深拷贝至独立 `std::vector<uint8_t>`。
  - `boxpcxs/d3d12_xs/translated/translated_graphics_bridge.cpp:2046-2048`（`GraphicsTemplateStore`）与 `translated_root_signature_cache.cpp:532-536`（`RootSigInternPool`）在分片满 256 条时直接 `shard.entries.clear()`。
- **可执行设计与验收**：`PackCache` 提供 `BorrowDxilSliceFromEntry` 直接返回指向 `mappedView_` 的 `std::span<const uint8_t>`（绑定 `PackCache` 生命周期保活），消除模板缓存与 `.psolib` 命中路径的 DXIL 堆拷贝；将两处 `shard.entries.clear()` 改为双世代半区轮转或 Clock 近似 LRU。

### 4.3 [P2] PCSH 特征位常量命名化、`victory-shader` 测试宿主根签名对齐与 `census.rs` 生产隔离
- **源码证据**：
  - `boxpcxs/d3d12_xs/translated/translated_shader_cache.cpp:1465, 1519` 仍硬编码裸字面量 `(header_.targetFlags & 8u) == 0u`（未像 `HasHalfViews()` / `HasHwRtRayQuery()` 统一使用命名特征辅助函数）。
  - `boxpcxs/tools/shader_cache_transcoder/crates/victory-shader/src/emit/host.rs:172-186` 测试宿主 `root_signature_for` 硬编码 `D3D12_ROOT_DESCRIPTOR_FLAG_NONE`，与 C++ 运行时根签名的 `DATA_STATIC` 及 `>64 DWORD` `RootCbv` 契约漂移；`crates/victory-shader/src/emit/bitcode.rs:11, 446` 与 `crates/victory-shader/src/emit/shader.rs:1218` 仍无条件将零生产消费的 `census.rs` 编入生产 Release。
- **可执行设计与验收**：为 `targetFlags` `8u` 定义具名常量与辅助函数；对齐 `emit::host::root_signature_for` 与 C++ 运行时根签名标志契约；将 `census.rs` 置于 `#[cfg(test)]` 或显式 `census` Cargo feature 下。

---

## 5. 音频栈、GDK 运行时与输入子系统（Audio / XGameRuntime / GameInput）

### 5.1 [P1/P2] CHAD 单流算子冗余会话缓冲与 `xapu` 异步提交锁/双份 2 KiB 拷贝收敛
- **源码证据**：
  - `boxpcxs/chad/chad.cpp:54-133`、`audio_backend/include/pc_compat_audio/chad_xdsp_backend.h:114, 136, 168`、`audio_backend/src/chad_xdsp_backend.cpp:584, 603-605`：单流 `SubmitSingleStreamFast` 实例仍分配无消费的 256 槽 `CommandRecord` 环（~8 KiB）与 `scratchOut`，立体声拆分/重组路径存在多次中间整块拷贝。
  - `boxpcxs/xapu/xapu.cpp:418, 464, 1134-1183`：每提交一个异步 Opus 包需两次加锁 `session.mutex`（`TryAdmitCommand` 更新非原子 `streamCredits` 与 `ReserveResultSlot`），并将输入压缩包先拷入栈上 `uint8_t inputCopy[2048]` 再二次 `memcpy` 至 `lane.ring[tailIdx].inputCopy`。
- **可执行设计与验收**：CHAD `maxStreams_ == 1` 快速路径跳过命令环与 `scratchOut` 分配并直写调用方缓冲；`xapu` 将 `streamCredits` 改为原子配额推进并直拷验证后的输入字节至 `lane.ring` 预留槽，`chad` 与 `xapu` 测试全绿。

### 5.2 [P1] `XGameSave` 在全局锁内分配并拷贝最大 16 MiB Blob
- **源码证据**：`boxpcxs/xgameruntime/xgr_gamesave_blobs.cpp:256-283`（`GameSaveSubmitBlobWrite` 持全局 `GameSaveState::mutex` 执行最大 `16 MiB` 的 `op.data.assign`，阻塞无关 provider）。
- **可执行设计与验收**：在锁外完成 `std::vector<uint8_t>` 分配与内存拷贝，重新加锁复验句柄/提交状态/配额后 `std::move` 入队；补并发多 provider 大 Blob 锁等待与关闭竞态单测。

### 5.3 [P1] `GameInput` 虚拟设备异步读取回调补齐
- **源码证据**：`boxpcxs/gameinput/gameinput.cpp:1438-1445` 的 `RegisterReadingCallback` 对 `virtualDev_` 或无原生提供者时直接返回 `E_NOTIMPL`，虚拟设备状态变化未触发已注册回调。
- **可执行设计与验收**：在虚拟快照变化边沿按 SDK 契约分发已注册回调（覆盖全局/单设备过滤、有序注销、回调内重入注销与卸载排空）。

### 5.4 [P1/P2] `xgameruntime` `Trace()` 绕过 `PC_COMPAT_TRACE=0`、未缓存环境变量/目录探测与 PLS 递归扫盘
- **源码证据**：
  - `boxpcxs/xgameruntime/xgameruntime.cpp:177-205`：`xgr::Trace()` 未检查 `PC_COMPAT_TRACE=0` / `pc_compat::TraceEnabled()` 即格式化调用 `OutputDebugStringA`，且 `MockEnabled()` / `QuietEnabled()` 每次调用未缓存的 `GetEnvironmentVariableW`。
  - `boxpcxs/xgameruntime/xgr_package.cpp:13-32`（`ReadPackage`）与 `xgameruntime/xgr_title_storage.h:28-67`（`ReadLocalPackageId` / `ResolveTitleStorage`）在每次包查询或存储路径解析时重复读取环境变量与磁盘目录属性；`xgameruntime/xgr_services.cpp:138-178`（`PlsGetSpaceInfo`）每次调用 `recursive_directory_iterator` 全量枚举持久化目录树。
- **可执行设计与验收**：`xgr::Trace` 接入统一 `TraceEnabled()` 原子快跳并缓存环境开关；启动期一次缓存只读包身份与存储根目录；`PlsGetSpaceInfo` 结合进程内写入增减与目录变更通知失效缓存已用字节。

### 5.5 [P2] 音频 1 ms 定时器三处独立请求、MMCSS 句柄泄漏与测试专用 CELT 编码器剥离
- **源码证据**：`boxpcxs/common/audio_rt_common.h:35-97`（`inline` 头内局部静态使 `AcpHal.dll` 与 `xaudio2_9.dll` 各自调 `timeBeginPeriod(1)`）及 `audio_backend/src/audio_sink_wasapi.cpp:175-207`（第三处独立 `timeBeginPeriod(1)`）；`common/audio_rt_common.h:135-151`（`BoostAudioThreadPriorityOnce` 丢弃 `AvSetMmThreadCharacteristicsW` 返回的 `taskHandle`，线程退出未调 `AvRevertMmThreadCharacteristics`）；`audio_backend/src/audio_decoders.cpp:635-655`（`EncodeTestOpusCelt20msPacket` 生产零调用，仅单测消费）。
- **可执行设计与验收**：由 `SharedAudioHost` 统一管理活跃期单次 `timeBeginPeriod(1)` 引用计数及音频实时线程退出时的 `AvRevertMmThreadCharacteristics` 解绑；将测试专用 CELT 编码辅助移至测试代码。

---

## 6. 构建系统、启动器、Runner 与遥测诊断工具链

### 6.1 [P1] 同配置启动性能与标题退出行为
- **实测边界与源码证据**：历史 `budgetdel_002` 与 `verify_after_input_fix` 存在多个并发运行配置差异，仅用于定位启动慢路径。后续对 `boxpcxs-runner/diag/launch_diag.cpp` 与 `boxpcxs-runner/mapped/launch_mapped.ps1` 的守护模式验收，必须在相同 Shader Pack、`.psolib` 状态与实际工作量的 Release 条件下分别单变量测量启停 Win32 调试堆（`_NO_DEBUG_HEAP=1`）和 `PC_COMPAT_TRACE` 的影响，输出 `menu_prewarm`、驱动反序列化耗时与 Debug Event 总数，并验证真实致命 AV、栈溢出与退出跟踪完整保留。

- **实机退出边界**：`quit-recheck` 与 `sharpness-zero` 均成功给一个标题窗口投递 WM_CLOSE，标题在 15 秒宽限内未完成退出。守护器结束子进程后均收到退出事件并完成映射清理。自带消息窗口的 4.5 秒关闭夹具正常返回，退出机制与标题行为分别保持验证。

### 6.2 [P1/P2] 派生 EXE 每次启动重复哈希/重写与全镜像 `std::memcmp` 缺页扫描收敛
- **源码证据**：
  - `boxpcxs-runner/mapped/launch_mapped.ps1:686-696, 840-864` 每次启动对源与目标 `176.4 MiB` 主程序同步计算双端 SHA-256，并在映射目录下新建随机 `bpx-<guid>.tmp` 重写派生镜像、退出即删。
  - `boxpcxs/host/exe_loader.cpp:246-255` 与 `boxpcxs/host/pe_image.cpp:301-338`（`ValidatePreparedExecutable`）虽已采用只读 `MappedPeFile`（零堆拷贝），但仍对两份 `176.4 MiB` 映射视图执行整文件 `std::memcmp`（触发约 `352.8 MiB` 顺序映射页扫描）。
- **可执行设计与验收**：评估同目录持久化派生镜像时，必须严格绑定源镜像强身份、宿主补丁器版本、失败原子回滚、并发实例隔离及同目录 DLL 搜索等价性（严禁仅凭时间戳跳过内容完整性保证）。

### 6.3 [P2] PSO 预热独立兼容诊断入口 `precompile_shaders.exe` 收敛
- **源码证据**：`boxpcxs-runner/pipeline/precompile_shaders/Precompile-Shaders.ps1:58-66, 118-222` 普通预热已走 `boxpcxs-host.exe` 导出，但 `-Adapter`、`-Warp`、`-Force`、`-ForceSave`、`-Inspect`、`-IncludeStaticSamplers`、`-BuildOnly` 等诊断分支仍回退单独编译并直接链接 `d3d12_xs/translated/*.cpp` 私有源码的 `precompile_shaders.exe`。
- **可执行设计与验收**：在 `boxpcxs-host` 预热导出契约补齐显式适配器选择、WARP、强制重编与只读 `Inspect` 参数后，退役独立 `precompile_shaders.exe` 构建链路。

---

## 7. 跨模块验收条件

- **正确性优先与单变量隔离：** 任何性能优化不得破坏资源代次、PFN 映射一致性、跨队列 fence 顺序或 ABI 兼容；跨模块改动须与[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1 视觉故障裁决分批独立提交与回执验证。
- **同条件 Release 基准：** 实机与 Demo 性能对比必须固定场景路线、Shader Pack、`.psolib` 冷热、配置及实际 Draw/Dispatch/Indirect 工作量，且统一在无调试器（或已设 `_NO_DEBUG_HEAP=1` 的纯崩溃守护）、`PC_COMPAT_TRACE=0`、`PC_COMPAT_D3D12_PHASE_PROFILE=0` 下采集 CPU/GPU P50/P95/P99、Working Set、Private Commit 与 GPU 驻留。
- **ABI 裁剪安全：** 任何导出序号或兼容函数移除前必须通过五仓全量引用扫描、SDK ABI 单测及托管/原生双模式启动回归。
- **主机资源红线：** 构建、`victory-shader` 转译与 PSO 预热并发合计最多使用物理核心的二分之一（16 物理核机器上限 8 核）；实机运行前完成同版本 Shader Pack 校验与 Compute/Graphics PSO 预热。
