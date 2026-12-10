# BoxPCXS 全系统架构边界与冗余链路审计报告

> **职责边界：** 本文维护跨五仓全系统（宿主/公共契约/Title Hooks、XMem/XCRDAPI/XG_XS、音频五模块栈/GDK/GameInput、HWRT/FidelityFX/D3D12 未归档边界、`victory-shader` 离线转译契约、Runner/Launcher/构建与诊断工具链）现存的**架构调整项与冗余链路**。D3D12 内部已建档的实机渲染正确性、Queue/Descriptor/UMA 热路径性能与宽派发专项分别由 [D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md)、[D3D12 架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)、[宽派发专项](WIDE_DISPATCH_PLAN_20261209.md) 独立维护，本文零重复登记。

---

## 1. 跨仓控制面、宿主加载与公共契约边界（Host / Common / Title Hooks / Config）

### 1.3 [P2] Bink 模块延迟加载后的亲和度处理

- [XGameRuntime 安装路径](../../xgameruntime/xgr_system.cpp) 仅在初始化时用 GetModuleHandleW 检查 Bink2Scarlett.dll。后续加载的该模块不会进入 PatchAffinityImports。
- 在确有延迟加载场景的宿主轨迹中核对 Bink 设置亲和度的调用，再确定由模块加载通知还是首次使用入口复用现有安装逻辑。验收要求先执行宿主初始化、再加载模拟 Bink，并验证应用进程亲和度掩码。

### 1.6 [P2] 遥测与通用 Win32 辅助函数重复

- [公共遥测文件接口](../../common/telemetry_file.h) 已覆盖指令列表失败和描述符侧车。仍有模块自行追加遥测，包括 [HWRT](../../d3d12_xs/hwrt/scarlett_hwrt.cpp) 与 [FidelityFX](../../amd_fidelityfx_xbox/ffx_xbox_runtime.cpp)。迁移前核对共享模式、滚动、覆盖及刷盘语义。
- [PC 兼容哈希](../../common/pc_compat_hash.h) 与 [描述符桥](../../d3d12_xs/scarlett_descriptor_bridge.h)、[UMA 同步](../../d3d12_xs/core/uma/uma_sync_shared.h) 的 SplitMix64 重复。运行时配置与 [SRW 辅助](../../common/srw_lock.h) 也有重叠。
- [Host 静态 TLS](../../host/static_tls.cpp) 与 [CPU ISA](../../cpu_isa_compat/cpu_isa_compat.cpp) 分别实现近地址跳板页分配。后者的动态站点登记上限是 4096，跳板页数组只有 8 页。需对有效跨度、W^X 生命周期、耗尽时 VEH 后备及 Shutdown 行为统一验证。

---

## 2. 虚拟/物理内存、DirectStorage 与 RDNA2 纹理布局链路（XMem / XCRDAPI / XG_XS）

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

### 2.8 [P1] XMem 私有 ABI 的 V1/V2 与跨仓结构体

- [XMem 导出](../../xmem/xmem.def) 显式固定序号。Compat 批映射仍保留 V1 与 V2，且 [共享 Scarlett 映射 ABI](../../common/scarlett_page_mapping_abi.h) 只覆盖部分契约。DirectStorage 的 [桥接定义](../../xcrdapi/xcrdapi_internal.h) 与 D3D12 的 [UMA 物理身份桥](../../d3d12_xs/memory/scarlett_mapped_identity.h) 仍各自声明多项二进制参数布局。
- 逐项核对已发布运行时、当前仓库及测试调用方。先共享签名、布局和大小断言，再决定 V1 退役方式。验收包括导出兼容和实构调用方。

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

### 3.4 [P2] HWRT 缓冲超出池额度后的复用缺口

- [HWRT 缓冲池](../../d3d12_xs/hwrt/scarlett_hwrt.cpp) 达到 kMaxInFlightBufferLeases 时先清理完成态。若仍达上限，超过限额的缓冲不进入复用池，其安全保活仍由命令列表持有。
- 用高峰负载测量此分支的次数、在途 GPU 字节、缓冲复用率和帧时，再决定是否调整池容量或复用回收点。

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

### 4.3 [P1] PCSH 自产 DXIL 重复扫描与 Atomic 类型判别

- [DXIL Bitcode 解析](../../d3d12_xs/compute/dxbc_bitcode_parser.cpp) 与 [着色器分析](../../d3d12_xs/compute/compute_shader_inspector.cpp) 仍在运行时解析 DXIL。PCSH 已验证的自产条目尚无足够的显式元数据替代扫描。Compute 计划已复用 PSV0 线程组尺寸。
- 原子操作判别需要区分 Buffer 与 Texture 资源。导出和运行时一起增加能判别资源对象的事实字段，旧 PCSH 和外部 DXIL 保留解析后备。验收用 Buffer 和 Texture 各一组真实 shader 比较屏障、结果和时间。

### 4.4 [P1] Mesh/Pixel 链接仍重复执行前端

- [链接实现](../../tools/shader_cache_transcoder/crates/victory-shader/src/emit/link.rs) 在接口分析和最终发射之间保留独立前端路径，单容器转译已复用前端结果。需为链接对共享同一解析结果，并保留依赖重生成的 IO 与 PCSH 字段。
- 对现有 Mesh/Pixel 链接夹具比对生成的索引绑定、二进制字段和 GPU 输出，再测量相同真实链接集合的转译耗时。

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

### 4.6 [P1/P2] PCSH 校验、测试宿主与半视图扫描
- **源码证据**：
  1. [运行时包读取](../../d3d12_xs/translated/translated_shader_cache.cpp) 的 `LoadDxilFromEntry` 只做部分校验。`LoadRecordFromEntry` 还校验 `kFeatHalfViews` 与 `kFeatBvhEmptyBranch` 对应的目标标志（`4u`、`8u`）。
  2. `victory-shader/src/lib.rs:11`（零引用死模块 `dxil.rs`）、`emit/mod.rs:102` 与 `emit/host.rs:1-1513`（65 KB 测试专用 D3D12 执行器无条件编入生产 Release，且 `root_signature_for:182` 未给 TLAS `t230..=t241` 设置 `DATA_STATIC`、无 >64 DWORD `RootCbv` 回退，已与 C++ 运行时根签名 ABI 漂移）、`emit/bitcode/census.rs`（`main.rs` 从不调 `census::take()`，开启 `VICTORY_SHADER_CENSUS=1` 只累积线程局部内存无输出）。
  3. `shader_cache_transcoder/src/main.rs:1727-1746` 无条件落盘运行时零消费的 `half_views.tsv`；`emit/halves.rs:21-68`（`read_only_as_halves` 无 Def-Use 索引，每个 format load 通道全表双层遍历 `Program` 全部基本块指令）。
- **可执行设计**：
  - 两个 Pack 读取入口共用条目校验，用命名常量替代 `targetFlags` 位值，建立 Rust 与 C++ 共用的 PCSH 契约向量。
  - 用 `#[cfg(test)]` 隔离测试代码，验证 `emit::host` 根签名与运行时契约一致。将 `half_views.tsv` 改为可选诊断输出，并为 `halves.rs` 建立 `Value -> Use` 索引。
- **验收条件**：
  - `LoadDxilFromEntry` 与 `LoadRecordFromEntry` 对损坏头行为一致；`cargo build --release` 不再编译 `dxil.rs` 与 D3D12 COM 测试宿主，`cargo test`（含 TLAS `DATA_STATIC` 与 >64 DWORD 根签名测试）全过。

---

## 5. 音频五模块栈、GDK 运行时与输入子系统（Audio / XGameRuntime / GameInput）

### 5.3 [P2] PLS 空间查询重复遍历整个持久化目录

- `xgameruntime/xgr_services.cpp:138-169` 的 `PlsGetSpaceInfo` 在查询卷可用空间后，递归访问目录中的文件以计算 `usedBytes`。标题可通过 PLS 路径直接写入文件，因此任何容量缓存都需要覆盖外部写入、重命名和删除。
- 先统计实际查询频率和目录条目数。确认反复扫描影响主线程后，以目录变更通知使稳定的已用字节数可复用。当通知丢失、根目录变化或首次查询时执行完整扫描，并以实测外部写入、删除和子目录改名验证准确性。

### 5.4 [P1] CHAD 单流卷积实例携带重复会话状态与多次缓冲拷贝

- **源码证据**：`chad/chad.cpp:53-134, 256-279` 为单条卷积流创建一至两个 `ChadXdspBackend` 会话；生产调用 `SubmitSingleStreamFast`。`audio_backend/include/pc_compat_audio/chad_xdsp_backend.h:114, 136-166` 仍为各实例保留流表、命令环和暂存输出。`audio_backend/src/chad_xdsp_backend.cpp:584, 1064-1107` 分配 `scratchOut`，单流提交直接写调用者提供的缓冲区。`chad/chad.cpp:94-134, 782-794` 拆分和重组立体声，诊断播放开启时还会额外整块交错复制。
- **可执行设计**：将实际单流提交收敛至持有 FFT 计划、历史缓冲和声道状态的卷积算子。由 `XDspSession` 管理会话、调用者 ABI 和命令进度。用现有 planar、纯湿声与跨块测试守住输出语义，在同一输入下比较立体声复制次数。

### 5.5 [P1] `XGameSave` 在句柄表锁内分配并拷贝待写入 Blob

- `xgameruntime/xgr_gamesave_blobs.cpp:256-283` 的 `GameSaveSubmitBlobWrite` 获取 `GameSaveState::mutex` 后调用 `op.data.assign`，单次拷贝可达 16 MiB。独立 provider 的创建、关闭和提交请求会等待这次拷贝。
- 在句柄表锁之外拷贝待提交数据，重新取得锁后校验句柄、提交状态及更新配额再发布修改。对不同 provider 并发写入同样体积的 Blob 时，分别测量 `CreateUpdate` 和 `SubmitBlobWrite` 的锁等待，并验证关闭或提交竞争期间没有发布过期修改。

### 5.6 [P1] GameInput 虚拟设备的异步读取回调

- [GameInput 代理](../../gameinput/gameinput.cpp) 全局 RegisterReadingCallback 仍转发系统提供者，虚拟设备的读取变化只通过轮询提供。
- 应按 SDK 回调分发与注销语义补覆盖，保留现有轮询及后台输入文件处理。验收包括纯虚拟环境、全局注册和设备注册、顺序、并发注销及模块卸载。

### 5.7 [P2] 音频定时器跨 DLL 重复请求与测试编码器的编译边界

- **源码证据**：`common/audio_rt_common.h:34-91` 的计数按链接模块实例化，AcpHal 会话与 XAudio2 包装实例可分别持有 1 ms 请求。`audio_backend/src/audio_sink_wasapi.cpp:176-199` 的 WASAPI 线程还管理独立请求。`common/audio_rt_common.h:135-150` 的标题线程 MMCSS 注册在成功后丢弃任务句柄。`audio_backend/src/audio_decoders.cpp:635-655` 的测试用 CELT 编码包装仍与解码器同 TU 编译。
- **可执行设计**：用显式生命周期统一同时活跃的音频定时器请求，保留各独立入口的定时器功能。核对 MMCSS 对标题线程的注册与解绑时机。将测试编码器移入测试目标，并复核生产链接的符号与 48 kHz Spatial Cadence。

---

## 6. 构建系统、启动器、Runner、PSO 离线预编译与诊断工具链

### 6.3 [P2] PSO 预热的兼容诊断入口仍需单独编译

- [Runner 预编译入口](../../../boxpcxs-runner/pipeline/precompile_shaders/Precompile-Shaders.ps1) 的普通 Pack 预热使用已部署 Host。显式适配器选择、Force、Inspect、BuildOnly 及未提供 Pack 的部分旧入口仍能构建独立的 precompile_shaders.exe，并链接运行时私有源码。
- 对齐 Host 原生入口的专用能力之后迁移这些调用方。按同一完整 Compute/Graphics Pack 测量有界窗口内存、磁盘 I/O 和缓存命中率。

---

## 7. 跨模块验收条件

- 内存热路径的性能比较固定场景、Shader Pack、配置及实际 Draw、Dispatch、Indirect 数量。分别记录 CPU、帧时、Working Set、Private Commit 与 GPU 驻留，保留数据一致性断言。
- 任何 ABI 移除均需核对实际调用方与现行导出。使用 SDK 和集成回归检查托管及原生启动、错误返回、模块生命周期和 GPU 提交次序。
- Graphics 根索引视图的真实标题动态索引回归见 [宽派发专项](WIDE_DISPATCH_PLAN_20261209.md)。Compute 绑定事务完成前继续拒绝相应特征。
- 构建、转译与 PSO 预热并发合计最多使用物理核心的一半。实机验收使用匹配的 Shader Pack 与 Compute/Graphics PSO。
