# BoxPCXS 全系统架构边界、冗余链路与性能优化审计报告

> 源码基线为 `boxpcxs@68b536b`、`boxpcxs-runner@3097740`、`vicebox@328c3d4`、`xbox-voxel-demo@bff964a`、`xbox-voxel-demo-runner@4bd48fe`（2026-12-11）。
> **职责边界：** 本文仅维护跨五仓全系统（宿主/CPU ISA/公共契约、XMem/XCRDAPI、FidelityFX 桥接与 `d3d12_xs` 编译耦合、`victory-shader` 与 PCSH 契约、音频栈/GDK/GameInput、构建与 Runner 诊断工具链）**尚未完成的架构调整项、冗余链路与性能优化方向**；已完成项均已移除。D3D12 内部实机渲染/流式正确性、Queue/Descriptor/UMA/HWRT 热路径性能与宽派发专项分别由 [D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md)、[D3D12 架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)、[宽派发专项](WIDE_DISPATCH_PLAN_20261209.md) 独立维护，本文与其零重复登记。

---

## 0. 对照 LARP 的全模块架构取舍

参考源码为本地 `project/参考/larp` 的 `b5120d81`，BoxPCXS 为 `68b536b`（2026-12-11）；本轮静态审计，未新增构建、性能或 GPU 测试。LARP `docs/architecture.md` 按 core、PE、loader、HLE、GPU、shader、formats、pipeline、game、tracy 和 CLI 划分 crate；BoxPCXS 按原生 Xbox DLL ABI、通用宿主、独立 Runner 与标题适配分层。保留现有 C++20 + Rust 离线转译 + Desktop D3D12 路线，以职责唯一、依赖方向与实际热点决定调整，不复制参考代码、语言或目录形状。

| BoxPCXS 模块 / 文件入口 | LARP 对应模块（相对 `crates/`） | 调整方向与约束 |
| --- | --- | --- |
| `host/{pe_image,exe_loader,static_tls,title_identity}.cpp` | `larp-pe/src/image.rs`、`larp-loader/src/{prepare,resolve,tls,threads}.rs` | 保留 PE 解析/加载副作用分离，使用 Windows loader，不改为手工 PE loader；按 §6 调整已证实的初始化时序。 |
| `cpu_isa_compat/cpu_isa_compat.cpp`、`common/system_profile_hooks.h` | `larp-loader/src/{console_insn,hooks}.rs`、`larp-hle/src/modules/xsystem.rs` | 保留 ISA 兼容与共享补丁锁；标题特例走现有 hook ABI，跳板池按 §1.1 重开。 |
| `common/`、`debug_trace.h` | `larp-core/src/{config,switch,logging}.rs`、`larp-tracy` | 公共纯算法、ABI 与可变状态分开；收敛配置和开关解析，见 §1.4。 |
| `xmem/` | `larp-hle/src/modules/xmem.rs`、`larp-gpu/src/{pager,regions}.rs` | 客体 VA/PFN、映射代次及租约由 XMem 持有，D3D12 只管理主机 backing 和 GPU 使用；禁止复制映射真相到第二个 pager。锁域及重复准备/回滚见 §2.2。 |
| `xcrdapi/` | `larp-hle/src/modules/dstorage.rs`、`dstorage/destinations.rs`、`larp-formats/src/bcpack.rs` | 保留解码、I/O、队列与写入通知边界，优先验证原生 BCPack 默认路径；不重写整个 I/O 队列。 |
| `xg_xs/`、`common/rdna2/` | `larp-hle/src/modules/xg.rs`、`larp-formats/src/texture.rs` | 现有纯布局、方程和 CPU transfer 为唯一算法层，GPU detile 是执行后端；不增设重复 formats 库。 |
| `d3d12_xs/core/device/`、`memory/`、`srv_backing/`、`uma_upload/` | `larp-gpu/src/{resource,regions,pager,hostmem,cardmem,residency,staging,texture,texheap}.rs` | 保留注册 token、native origin、PFN lease；以提交和 fence 证明迁移与所有权，统一物理账户、分片回收，见 D3D12 优化 §3.5。 |
| `d3d12_xs/descriptors/`、`view_reconcile/`、`core/binding/` | `larp-gpu/src/descriptor/{host,stage}.rs`、`descriptor/host/stripes.rs`、`tablefill.rs`、`root.rs` | 写入更新结构代次，录制复用同源摘要，提交检查动态脏写；增量活跃集、跨帧租约、根视图模板见 D3D12 优化 §3.2、§3.4、§3.8.2。不增设第二份全堆镜像。 |
| `d3d12_xs/core/cmdlist/`、`core/translated_gfx/`、`core/d3d12_xs_cmdlist_*.cpp`、`core/binding/compute_recording.cpp` | `larp-gpu/src/{list,draw,indirect,barriers,passrec}.rs` | 录制、资源依赖与不可变录制代次作为边界；复用 compute/graphics 同源访问证明，禁止重复解码与按标题纹理形状猜测同步；保留宽派发专项。 |
| `d3d12_xs/core/queue_state/`、`scarlett_command_submission.h` | `larp-gpu/src/{queue,queues,fence,framewaits,copyback}.rs`、`copyback/readbacks.rs` | 最优先分离 GPU 完成与 CPU publication，复用 QueueSubmissionPacket、producer 索引及 timeline，不新造调度器，详见 D3D12 优化 §3.8.1。 |
| `d3d12_xs/compute/`、`translated/`、`material/`、`tools/shader_cache_transcoder/` | `larp-shader/src/{gfx10,ir,structure,emit}`、`larp-gpu/src/{shader_cache,pipeline}.rs`、`larp-pipeline/src/cache.rs` | 保留解码→IR→分析→发射→PCSH→PSO 边界；静态访问合同由编译器提供；离线来源/发布、运行时 pack、原生 PSO 缓存分层，见 §4。 |
| `xbox_bvh_builder/`、`d3d12_xs/hwrt/` | `larp-gpu/src/{bvh,rt}.rs`、`larp-shader/src/bvh.rs` | 保留 ABI 薄代理→版本化 HWRT 服务→DXR，避免双 DLL 分别拥有 AS；真实几何与 scratch 见现行 D3D12 审计。 |
| `amd_fidelityfx_xbox/`、`d3d12_xs/overlay/` | `larp-gpu/src/{ffx,fsr,dlss,hdr,overlay,output_mode}.rs`、`larp-game` | FFX 拥有原生资源与控制执行，标题钩子留在 ViceBox，UI 提交意图；配置及加载顺序见 §1.4/§6.2。 |
| `audio_backend/`、`acphal/`、`chad/`、`xapu/`、`xaudio2_9/` | `larp-hle/src/modules/{audio,apu,dsp}.rs`、`larp-formats/src/xma.rs` | 保留多 DLL ABI 与共享 mixer/decoder/sink；原生 forwarding 与 Scarlett DSP 不合并为单体 HLE，定时器见 §5.3。 |
| `xgameruntime/` | `larp-hle/src/modules/{xgameruntime,xasync,xgamesave,xpackage,xstore,xuser,xgameui,xsystem}.rs` | XAsync/Queue 负责异步合同，GameSave/PLS/Package 各管理本身状态；不以通用 mock 简化 ABI。 |
| `gameinput/gameinput.cpp` | `larp-hle/src/modules/gameinput.rs`、`gameinput/{sdl,mouse,haptics,playstation}.rs` | 输入源、实体身份、读数分发、合成策略分责；先采样双身份再拆分，见 §5.1。 |
| `boxpcxs-runner/{runner,mapped,pipeline,diag,collectors,validators}/`、`vicebox/{launcher_gui,title_hooks,config}/` | `apps/larp`（仓库根）、`larp-game`、`larp-pipeline` | 保留通用控制面/标题适配/运行执行分离，统一 manifest、host warm、pack 指纹及生成来源，见 §4、§6。 |
| `xbox-voxel-demo/`、`xbox-voxel-demo-runner/` | 各 crate 合成单测、GPU 硬件测试 | 测试标题走同一 ABI/执行链；保留真实字节、像素及负载 oracle，避免标题特例和仅返回成功的测试。 |

D3D12 内部问题仍由原有审计维护，以上为模块级取舍及依赖约束，而非重复登记或逐函数覆盖声明。

## 1. 跨仓控制面、宿主加载、CPU ISA 兼容与公共 ABI 边界（Host / CPU ISA / Common / XMem DEF）

### 1.1 [P2 重开约束] CPU ISA 跳板池容量边界
- **源码证据**：`boxpcxs/cpu_isa_compat/cpu_isa_compat.cpp:223-225`（每槽 `96` 字节，`8 × 4 KiB` 页共 `336` 个跳板槽）。
- **技术约束与重开条件**：仅在实机证实高频指令点在真实标题内耗尽 `336` 槽且持续回退 VEH 时，才扩展为变长 16 字节对齐跳板页池。修改时必须保留 `±2 GiB` 近邻可达、W^X 页面权限、瞬态 RIP 冲突下的 RX 跳板复用以及 Windows 11 `KiPreprocessFault` 跨线程改码零参数 AV（`NumberParameters == 0`）重试路径。

### 1.2 [P2] Bink 间接加载的亲和度边界

`xgameruntime/xgr_system.cpp` 覆盖标题静态导入和经普通 IAT 发出的直接 `LoadLibrary` 加载。经其他 DLL 间接加载、动态解析加载器及 Bink 入口内已执行的线程操作超出这条路径。仅在受影响标题出现错误掩码时复查更早的安全加载边界，避免在 loader lock 内修改尚未绑定的导入。

### 1.3 [P2 兼容约束] XMem 历史亲和度导出

保留 `xmem.def` 中的 `@9 XMemCompatHasSystemProfileHooks`。旧 XGameRuntime 构建（见 `a806ddb^` 的 `xgr_system.cpp`）用这个名字查询 XMem 是否已安装亲和度钩子，缺少导出会再调用本模块安装器。停止支持混用旧 XGameRuntime 时再复查移除范围。`@19 XMemCompatQueryPageGuardInfoEx` 由当前 D3D12 写观察路径使用。

---

### 1.4 [P1] 配置解析与可变配置的跨 DLL 所有权

- **源码证据**：`common/pc_compat_config.h:996–1048` 的 `GetConfigStore` 是 inline 函数内静态对象，独立 DLL 可各有缓存；`amd_fidelityfx_xbox/ffx_xbox_game_hook.cpp:292–358` 另行读取 INI、FFX 环境变量并发布原子控制；`d3d12_xs/overlay/f1_control_panel.cpp:1587–1616, 2136` 通过 FFX 控制调用更新另一端，同时维护本地配置。现有回调提供跨模块同步，此处是结构性重复，不认定为现有画面故障。`PC_COMPAT_BENCHMARK_UPSCALER_OFF` 的严格单字符解析已统一至 `pc_compat_config.h::IsBenchmarkUpscalerLockedOff()`（FFX 与 overlay 均调用公共函数）；剩余结构性问题是该结果按 DLL 静态缓存，环境变量在某 DLL 首次调用后被修改时可能在 DLL 间不一致。
- **参考**：LARP `larp-core/src/switch.rs:16` 统一开关读取，`config.rs` 作为共享配置层；其单 Rust 进程结构与 Windows 多 DLL 不同。
- **设计**：复用公共纯解析及字段优先级，明确启动不可变 profile、持久用户偏好、实际可变 FFX 控制的不同所有者。FFX 保持控制及对应字段持久化，UI 以现有版本化调用提交意图并按实际结果更新；不新增配置 DLL 或全局锁，不将严格 `1` 诊断开关悄然改为宽松布尔语义。仅在回归证实漂移时扩展现有快照 ABI。
- **验收**：配置缺失/无效、env override/Auto、benchmark Off、F1 更新/保存失败、重启、独立加载；对照 UI、FFX snapshot 与实际模式；不增加正常录制/Present 热路径工作。

---

## 2. 虚拟/物理内存、DirectStorage 与归档 I/O 链路（XMem / XCRDAPI）

### 2.1 [P1] `XCRDAPI` SDK `BCPack.dll` 全局锁串行与原生默认模式的实机复验
- `BCPack.dll::BCPackDecompress` 没有实例句柄和已知重入合同，SDK 后端仍需互斥。原生后端经过 5,705 条真实归档请求的独立 SDK 逐字节对照（含 BC6H 8 条、BC7 464 条），每波最多 32 个请求。 实施入口细化为 `xcrdapi/xcrdapi_decompress.cpp` 的 SDK 后端锁及 `scarlett_bcpack_decoder.cpp` 原生解码核；默认模式与回放由 `xcrdapi/README.md` 维护。只优化同模式的真实重复初始化/锁竞争，不直接删除 SDK 后端的串行保护。默认原生模式不进入该锁；仅显式请求 SDK 的模式受串行化。
- `vicebox/runner/build/audit_followup_20261211/bcpack-warm-abba-*.log` 六次交替回放（同 472 条热文件、2 worker、41 波）逐字节全部通过。Native 累计完成 `657.94–677.86ms`、P95 `53.86–55.81ms`、吞吐 `116.28–119.80 MiB/s`；Auto `3711.47–3799.15ms`、P95 `328.77–339.79ms`、吞吐 `20.75–21.24 MiB/s`。原生平均吞吐约 5.59 倍。默认模式已切换为原生解码（环境变量未设置时全部编码均走原生解码器；`PC_COMPAT_XCRDAPI_BCPACK_SDK=1` 为全量 SDK 对照，`=2` 为遗留自动策略，仅供 A/B 回放与 SDK 缓存填充），切换依据为上述 5,705 条逐字节对照与六次 ABBA 回放；同实机流式路线在关闭磁盘缓存和占位条件下的队列延迟、CPU 负载、纹理绑定与到达时间复验须在切换后补齐，补齐前本节不关闭。保留 SDK 兼容后端，不为低频异常请求新增通用串行层。复验入口及样本见 [XCRDAPI 说明](../../xcrdapi/README.md)。

### 2.2 [P1] `XMem` `mappingLock` 锁外按需提交

- **源码与锁域。** xmem_physical.cpp::BatchCommitDemandSectionsLocked 在 mappingLock 内检查 section commit，生成并排序提交范围，并调用 EnsurePersistentView 和 CommitViewRange。若锁成本显著，可在证明 PFN 分配身份稳定后评估锁外提交，并在映射前复验 PFN 所有者及代次、目标 VA 与保护。强引用只证明 section 生命周期。继续验证批次发布、旧映射回滚以及与并发 FreePhysicalPages 的顺序。
- **验收。** 按连续与 scatter 的实际批大小分别采集 prepare、commit、map 的锁持有和等待。运行零 PFN、重复 PFN、无效尾 PFN、并发释放与重映射、MapView 失败回滚，以及 D3D12 混合所有权回读。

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

`tools/shader_cache_transcoder/crates/victory-shader/src/emit/bitcode/opt.rs` 与 `tools/shader_cache_transcoder/src/main.rs::compute_feature_mask` 已发射 UAV 写入种类，`d3d12_xs/scarlett_translated_shader_cache.h` 的 `kFeatUavWriteKinds`/Buffer/Texture 位及 `translated/translated_shader_cache.cpp::ParseShaderPsv0Counts` 消费该证明。旧 Pack、裸 DXIL 或未完整分类的记录仍依赖兼容扫描。当前候选包仅替换部分真实几何记录，不应将其当作全量生产包已切换。全量重译后验证实际 shader feature 覆盖、未分类原因、DXIL/PSO 与实际 GPU 写入/屏障，再用相同冷暖缓存测量准备耗时；保留一条兼容解析路径而非再次实现元数据扫描器。发射合同见 [PCSH 说明](../../tools/shader_cache_transcoder/README.md)。

---

### 4.2 [P1] PCSH 生成来源与三层缓存身份

- **源码证据**：`tools/shader_cache_transcoder/src/main.rs:1393–1411` 的 PCSHPK01 头记录格式版本、target flags、heap 参数、记录数及偏移，索引含输入 SHA-256/DXBC hash、stage/feature；生成器版本或源指纹未写入该头。Runner `pipeline/precompile_shaders/warm_processes.py:212–224, 381–387` 已使用 host 返回的精确 pack fingerprint 隔离 graphics warm 目录，`mapped/launch_mapped.ps1:86–105` 执行头部 ABI 检查。产物内容指纹与生成来源新鲜度是不同合同。
- **参考**：LARP `larp-shader/src/lib.rs:68–119` 分组通用/局部/辅助源，`larp-gpu/src/shader_cache.rs:45–61, 472–540` 以源指纹参与失效并测试局部改动，`larp-pipeline/src/cache.rs:12–44` 管理离线内容地址。
- **设计**：现有生成命令输出机器可读 provenance，绑定生成器二进制或可复现源码/依赖清单摘要、输入清单、目标/flags/heap/wave/validator 版本及最终 pack 内容摘要。Runner 消费同一身份，区分旧包兼容、待重译和当前产物。保持 PCSH ABI 及 runtime fingerprint；仅在真实局部重译成本明显时进一步细分失效。原生 PSO 仍按 adapter/driver/兼容层身份和实际 pipeline key 隔离（`d3d12_xs/translated/pipeline_cache_file.h:39–67, 105–119`），不弱化现有驱动缓存安全。
- **验收**：同输入配置的来源可复核；发射器、局部规则、目标、输入或 validator 变化时身份变化；旧 pack 可显式兼容但不可误标新产物，预热和实际加载保持同一内容 fingerprint。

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

### 6.1 [P2] 控制面复用 Runtime 的 Pack 合同

`boxpcxs-runner/mapped/launch_mapped.ps1::Test-PcshPackHeaderAbi`（:86 起）独立解码头用于早期拒绝，`boxpcxs/d3d12_xs/translated/translated_shader_cache.cpp:1260–1296` 实现运行时解析；`pipeline/precompile_shaders/warm_processes.py:29–41, 381–387` 已使用 host 的 pack 计划。参考 LARP CLI 与离线 pipeline/GPU cache 的边界。结合 §4.2，扩充现有 host 只读检查输出或共享协议测试向量，让 Runner 早期校验与 native parser 一致，不复制完整 PCSH parser，也不为每次启动多读一遍全文件。验收坏 magic/版本、截断索引、错误目标、空/部分产物、旧版兼容和正常 warm；保留进程边界、超时和错误传播。

### 6.2 [P1] 同配置启动性能单变量隔离与标题退出行为
- **实测边界与源码证据**：对 `boxpcxs-runner/diag/launch_diag.cpp` 与 `boxpcxs-runner/mapped/launch_mapped.ps1` 崩溃守护模式的开销评估，必须在相同 Shader Pack、`.psolib` 状态与实际工作量的 Release 条件下分别单变量测量 Win32 调试堆（`_NO_DEBUG_HEAP=1`）与 `PC_COMPAT_TRACE` 的独立影响，并验证致命 AV、栈溢出与退出事件完整捕获（`WM_CLOSE` 15 秒宽限期超时后结束子进程与映射目录清理继续独立保持验证）。
- **无调试超时退役。** `vicebox/runner/build/latest_audit_dev_20261211_161248_943/game/report.txt` 在 200 秒超时后记录 `process_stopped=no`。`diag/launch_diag.cpp` 的无调试分支在请求终止后最多等 5 秒。`mapped/launch_mapped.ps1` 随即恢复 shim，四份 DLL 仍被占用或拒绝访问。进程退出后通过现有 `-CleanupOnly` 恢复并验证原文件哈希。Runner 需在确认退出后恢复映射目录，覆盖有界结束失败和后续清理，保留 200 秒运行窗口及真实退出状态。
- **冷启动 Upscaler Off 断点**：`verify_audit_current_performance_20261211` 在 13.875 秒触发标题 `INT3` 并以 `0x80000003` 退出，设备移除原因为 `S_OK`。该地址与 12 月 9 日 `startup-allocator-new` 和 `game_control_prev_xmem_20261209` 的崩溃日志一致。同套 DLL、Shader Pack 和存档副本以 FSR Quality 重试后进入 3D。Off 的 FFX 快照显示 `rt_pool_hook=0 rt_pool_mb=0`，FSR 重试显示 `1/384`。`host/exe_loader.cpp::InitializeTitleRuntime` 只为已加载的 FFX DLL 注册标题钩子。复验两种冷启动的 DLL 加载、RT 池分配和标题分配器余量时序，再决定注册入口的调整。

### 6.3 [P2] 派生 EXE 缓存命中的内容证明

`host/exe_loader.cpp::RunPreparedExecutable` 在持有源镜像与派生镜像的读锁时验证一次完整文件。若冷缺页仍占显著启动时间，再评估如何在原子替换、篡改恢复和并行启动下复用不可变文件身份。时间戳不能代替字节证明。

---

## 7. 跨模块验收条件

**架构实施顺序（20:45 实机复核后）：** 优先推进 [D3D12 架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md) §3.8.4 统一物理区间/所有权与录制期访问计划、§3.8.1 Queue 生产端及提交边界，以及 [D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1.3 纹理共享合同；其他 D3D12 优先级与验收以各自现行文档为准，不在本文重复登记。P1 独立推进 §2.1/2.2 存储与映射锁、§1.4 配置所有权和 §4.2 产物来源，避免将离线/控制面改动与 GPU 语义改动捆绑。降低外围重构优先级，P2 按实际成本处理编译、启动与外围拆分。维持多 DLL ABI、通用 Runtime/Runner 与标题适配边界，不为追随参考项目而迁移到 Rust 单体或再造内存/调度系统。

- **正确性优先与单变量隔离：** 任何性能优化不得破坏资源代次、PFN 映射一致性、跨队列 fence 顺序或 ABI 兼容；跨模块改动须与[运行时问题](D3D12_RUNTIME_REWORK_20261208.md) §1 视觉故障修复分批独立提交与验证。
- **同条件 Release 基准：** 性能验收必须固定场景路线、Shader Pack、`.psolib` 冷热及实际 Draw/Dispatch/Indirect 工作量，在无调试器、`PC_COMPAT_TRACE=0`、`PC_COMPAT_D3D12_PHASE_PROFILE=0` 下采集 CPU/GPU P50/P95/P99、Working Set、Private Commit 与 GPU 驻留。
- **ABI 裁剪安全：** 任何导出序号或兼容函数移除前必须通过五仓全量引用扫描、SDK ABI 单测及托管/原生双模式启动回归。
- **主机资源红线：** 构建、`victory-shader` 转译与 PSO 预热并发合计最多使用物理核心的二分之一（16 物理核宿主机上限 8 核）。
