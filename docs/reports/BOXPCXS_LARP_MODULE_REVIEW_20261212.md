# BoxPCXS 与本地 LArp：跨模块正确性与冗余审查

**2026-12-12 · 静态审查 · 六个模块组 · 仅源码和既有文档**

## 结论与使用方法

车身附近的现象按**阵列状红点**记录，不能将其解释为车漆颜色。反射计算是候选之一。当前没有把某个高亮像素追到具体的材质、反射、灯光或合成写入，源码差异不足以证明原因。先把“哪个阶段第一次产生点阵”和“哪个实现确有缺陷”分开验证。

- **先保住证据与产物**：隔离按哈希筛选的转译包、禁止 Runner 按共享目录清理其他轮次文件、测试通过后再部署。三者都可能妨碍同版本比较。
- **优先查会改变输入和执行顺序的链路**：资源跨 VA 复用、Draw 刷新结果、间接线程尾组、压缩纹理副本、光追几何身份及异步队列。只在触发条件成立时才把对应项纳入画面排查。
- **再做减法**：遇到同名缓存、重复条件或不同实现，先核实所有权、版本与回退是否等价。只有不改变结果的重复工作才可直接收敛；其他项需要对照负载验证。没有本轮 FPS、画质或编译提速结论。

**阅读索引**：56 个独立编号中，17 项为确定行为，14 项为条件缺口，10 项为明确冗余，15 项为待证候选。按处置优先级为 P1 17 项、P2 31 项、P3 8 项。每个编号只计一次，既有审计的沿用项及能力差异不计。优先看产物与证据保护 S01/H01/H02、资源和录制 M01/M08/F01–F03、派发及光追 C01/C03/C06–C09、异步提交 Q01–Q03；实景判据见 §7。

### 快照与证据

| 仓库 | 本地源码基线（main） | 范围 |
| --- | --- | --- |
| BoxPCXS | `1c240016a6f1fcfa9759e69fd70600836929de3b` | 以 `build_all.ps1:35–52` 的 15 个目标为主，加共享层、工具和测试 |
| LArp | `0c006d347228ed858d27ac5c36fdd9cf6c3b8086` | 只比较指定本地副本；本地跟踪信息显示落后 407 个提交，未更新远端，不能外推到其他版本 |
| boxpcxs-runner | `b576739da230b939ee8165cdbadc8349d631d117` | 映射启动、被动测试、预热、输出与清理 |

三仓取样时工作区干净。按模块检查关键调用路径和相邻回归，**不是逐行穷举**。未构建、启动、运行回归、采集实机帧或读取个人存档。测试引用仅说明现有覆盖；下文“验证”均指建议执行的用例。没有同构实现处直接标明，不把 LArp 的限制当作规范，也不移植其实现。

**标记**：P1 优先防止错结果、证据丢失、卡住或发布错误；P2 有条件的正确性、可用性、验收或开销问题；P3 局部简化和说明修正。**确定**指源码可直接证明的行为，**条件**指需特定输入、时序或失败才出现的缺口，**候选**需确认契约、可达性或成本；**冗余**不等于已测得性能收益。优先级不表示发生概率。现有 [运行时问题](../audit/D3D12_RUNTIME_REWORK_20261208.md)（运行时）、[架构优化](../audit/D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)（架构）、[系统审计](../audit/SYSTEM_ARCHITECTURE_AUDIT_20261210.md)（系统）仍管理活跃问题；本报告只给跨仓差异、增量证据和验收边界，不另立进度台账。

**路径约定**：不带前缀的是 BoxPCXS。`D/` = `d3d12_xs/`；`T/` = `D/translated/`；`Q/` = `D/core/queue_state/`；`V/` = `tools/shader_cache_transcoder/`；`R/` = boxpcxs-runner 根。`L/` = LArp 根；`G/` = `L/crates/larp-gpu/src/`；`H/` = `L/crates/larp-hle/src/modules/`；`P/` = `G/pipeline/`。行号均对应上表基线。

### 覆盖矩阵

| 目标 / 组件 | BoxPCXS 侧检查边界 | LArp 对照 / 不等价处 | 详见 |
| --- | --- | --- | --- |
| `host` | 准备镜像、模块装载、FFX 注册 | `L/crates/larp-loader/src/lib.rs:1–20`，进程与加载模型不同 | §6 |
| `cpu_isa_compat` | 兼容池容量、回归入口 | `L/crates/larp-loader/src/console_insn.rs:1–12`，不推导同一容量 | §6 |
| `audio_backend` | 混音、共享宿主、WASAPI 降级 | `H/audio.rs:1–15` 无同构终端管理 | §6 |
| `xcrdapi` | DirectStorage、BCPack 命中及修复 | `H/dstorage/store.rs` | §6 |
| `xg_xs` | 布局、行距、尾 mip、公共转移 | `L/crates/larp-formats/src/texture.rs` | §2 |
| `xmem` | 映射、延迟释放、重复页、驻留边界 | `H/xmem.rs`、`G/hostmem.rs` | §2 |
| `d3d12_xs` | 转译与 PSO；资源、描述符与几何；Compute、Copy、HWRT；队列、Present、HUD | `G/` 的 pipeline、mips、draw、list、rt、queue、host 等 | §1–5 |
| `xbox_bvh_builder` | 导出、恢复与 D3D12 接管边界 | `G/rt.rs` 不等于独立导出 | §4 |
| `xgameruntime` | XUser、XAsync、服务接口与存档 | `H/xuser.rs`、`H/xasync.rs`、`H/xgameruntime.rs`、`H/xgamesave.rs` | §6 |
| `gameinput` | 实体与虚拟历史、后台脚本调度 | `H/gameinput.rs` 及 `gameinput/script.rs` | §6 |
| `acphal` | 队列、SHAPE 上下文及通知 | `H/audio.rs`，实现范围较窄 | §6 |
| `chad` | DSP 模式、卷积、通道 | `H/dsp.rs` | §6 |
| `xapu` | 音频包、命令和结果 | `H/apu.rs` | §6 |
| `xaudio2_9` | 系统转发、定时器租约 | 无同构 Windows DLL 租约 | §6 |
| `amd_fidelityfx_xbox` | 启动参数、控制快照、实际模式 | `G/dlss.rs`、`G/ffx.rs`，不等于相同算法 | §6 |
| `common/`、`debug_trace.h`、诊断 | RDNA2、配置、锁、环形记录及遥测消费者；未逐项审查全部头文件 | `larp-core`、`larp-formats`、日志归档 | §2、§5–6 |
| `tools/`、构建与测试、`third_party/` | 离线转译、构建目标、测试入口、依赖部署；未审计第三方二进制内部 | shader、工作区 CI；各节列相邻验证 | §1、§6 |
| `boxpcxs-runner` | 直接启动、脚本、报告、预热与会话清理 | LArp CLI、脚本及归档，不共享会话协议 | §1、§6 |

## 1. 转译、PCSH 发布与 PSO 编译

### S01 · P1 / 确定 · 诊断子集可替换完整包

`V/build_and_translate.ps1:48–66,128–151` 在手工 `-Manifest + -FilterHashes` 未给独立目标或显式指定同路径时沿用运行包路径，参见 `R/mapped/launch_mapped.ps1:385–396`。`V/src/main.rs:1095–1129,1434–1442,1640–1645` 在计数前按 `FilterHashes` 筛选；**所选子集全成功**就能走 Replace。`V/src/pack.rs:209–218` 的原子改名只保证写入完整，不保证覆盖全包。正常 `R/run.ps1:308–315` 不主动筛选；`FreshOnly` 是不完整产物的内部策略，不能保护完整子集。`G/shader_cache.rs:168–201` 按记录复用，没有同构整包事务。

**收敛与验证**：有筛选就要求独立新输出，不改全量替换。沿用 [宽派发约束](../audit/WIDE_DISPATCH_PLAN_20261209.md) 第 21 行。两条筛一条，核旧包和报告 SHA 不变；全量可替换。`V/src/pack.rs:327–346` 的显式模式测试没有覆盖选择策略。

### S02 · P2 / 确定 · 不完整产物可能返回成功

`V/README.md:54–58` 约定 partial 非零；`V/src/main.rs:1439–1442,1626–1646` 下，允许 partial、成功非空、无整文件输入失败但漏请求、翻译或配对时，新目标可能写成且返回 0。与 S01 不同，已有目标仍有 FreshOnly 保护，LArp 无同构 CLI。以实际缺项决定非零状态，验证新旧输出、完整但允许 partial 及上层脚本错误传播。

### S03 · P2 / 确定 · 同一着色器的冷编译避让记账不对称

- **未登记**。`T/translated_graphics_bridge.h:497–498` 及 `T/translated_graphics_bridge.cpp:2147–2159,3029–3033,3154–3157,3194–3209,3330–3345,3391–3393`：仅当实际启用菜单投喂（如冷库或显式强制）且发生并发冷编，避让失配才会产生影响；普通已暖默认跳过。已知 GPR 在回放规格仍为空时取 shader keys，异步第一阶段才填规格，只补整键。`T/translated_pso_scheduler.cpp:1411–1440,1634–1638,2209` 与 `T/translated_pipeline_library.h:404–407` 遇空不避让。离线桥 `:3497,3543` 顺序不同。
- **误归还**。同调度器 `:1443–1450,1514–1523,1539,1586,1594,1701–1726,1914–1918,1970–2001` 仅 cold 出队持有，但 FinishJob 也会为第一阶段命中、失败和合并跟随者扣计数。若 A、B、C 的固定状态不同而共用着色器，B 未进入 cold 也可能让 C 提前与 A 重叠。这不等于整键去重失效。`P/make.rs:317–325,2487–2490,2512–2564` 按 worker 登记与归还，也只做有限避让。

**收敛与验证**：第一阶段完成转冷时直接转交已解析 keys，按已有 countedCold 对称释放。沿 `D/test_pso_pipeline.cpp:3121–3162` 补真实 GPR、阻塞 A、B 命中或失败、C 同着色器、D 异着色器，保留紧急任务、合并和唤醒语义。收益待量。

### S04 · P2 / 确定 · 原生创建与持久化结果混用

`T/translated_graphics_bridge.cpp:2368–2379` 未看 Store 返回就标记 storedLibrary；`T/translated_pso_scheduler.cpp:2670,2841–2855,3709–3726` 的 CS 宿主只接编译时间。`T/translated_pipeline_library.cpp:1489–1510,1533–1569,1932–1966` 即时写可失败，延迟队列另有处理。`T/translated_pso_internal.h:81–106` 的 warmed 与 `R/pipeline/precompile_shaders/warm_processes.py:199–210,275–287` 的聚合都不是重开保证。`P/blobs.rs:617–622,788–791,903–929,995–996` 分离驱动和写入；`P/manifest.rs:153–165` 中登记存在也不等于重载。

仅在验收持久化时区分创建、入队、重复、不可存及写入失败，不把 S_FALSE 一概当失败，也不拒绝已可用 PSO。验即时失败、延迟写、独立进程逐键重开。[运行时第 57 行](../audit/D3D12_RUNTIME_REWORK_20261208.md#L57) 记录的增量库 **2,890/2,890 重开命中**是独立历史证据，不因本项失效，也不是本次新测试；仓内摘要不能替代原日志。

### S05 · P2 / 条件 · 菜单投喂准备异常可能漏还计数

`T/translated_graphics_bridge.cpp:3220–3232,3327–3338,3379–3403` 与 `T/translated_pso_scheduler.cpp:3888–3899,3985–4029` 先增加 queued/outstanding，后构造共享对象、回调或向量。若在提交前抛出，外层结束投喂而无发布或拒收回滚；`T/menu_pso_prewarm.cpp:238–263,280–307`、`T/menu_pso_prewarm.h:120–122` 仍有放行条件，不称永久卡住。桥 `:2147–2159` 和调度器 `:1046,1443–1450` 的 noexcept 容器分配还可能直接终止。`P/make.rs:3037–3058,4440–4453` 仅可比所有者负责清理。

把登记放在可抛准备完成后、`SubmitPhased`（调度器 `:2687–2697`）前，或作用域回滚；不要等提交返回才登记。按所有权处理插入失败。验准备异常、同步完成、并发完成与拒收后的总数守恒。

### S06 · P3 / 冗余 · 采样器和尾记录各有多套解码

`T/translated_shader_cache.cpp:892–906,1591–1604` 重复解码 40 B 静态采样器，`:958–991,1020–1047` 与 `D/view_reconcile/half_views_types.h:225–265` 重合于 v2–v4 的 8 B span、标志及半视图尾部，并有中间向量复制。`G/shader_cache.rs:324,361–375`、`P/samplers.rs:144–175` 的固定顺序不可移植。提取单记录和尾部函数，保留快速预读、版本头和错误检查，核各版正常、截断、根序及键一致。

### S07 · P2 / 候选 · 固定图形状态重复哈希

`T/translated_graphics_bridge.cpp:1372–1385,1557,2278–2283,3093–3097` 和 `T/translated_pipeline_library.cpp:1790–1804` 对非 Mesh 且不需 stream 的同一固定状态重复计算。`P/host.rs:851,879,943,1025–1026` 与 `P/blobs.rs:439–445` 组合键只供对照。仅复用不可变部分，不能合并进程指针指纹与磁盘键。测背面掩码、流式、普通路径冷暖键逐字节一致，再看成本。

### S08 · P2 / 候选 · 显式迁移源可重复准备

`T/translated_graphics_bridge.cpp:1457–1459,1489–1496,3240–3314,3364–3372` 与 `T/graphics_warm_record.h:75–76`：跨包显式 GPR_SOURCE_DIR 依 stem 合并，但记录含 hostIdentity；写回新身份后继续指定旧源，二者可能均进 prepare。`P/manifest.rs:250–277` 按键更新。迁移核验后移除显式源，以有无旧源连续重开两次，分列准备量和原生创建量。不是默认路径或重复编译实证。

### S09 · P2 / 候选 · 离线阶段计时不足以决定换语言

`V/src/main.rs:777–822,1184–1209,1255–1319,1480` 的翻译耗时不含后续链接和验证。多 PS 共用 MS 时可能重复准备已单编的阶段；`V/crates/victory-shader/src/emit/link.rs:186–265` 仍须按裁剪语义重发，`G/shader_cache.rs:168–201` 无整包同构链接。先按单次批处理分别量化翻译、链接、验证和运行时原生编译；仅有收益才保留必要中间态。**C++ 原型只在量化证明离线转译主导后考虑**，须满足 PCSH、元数据、验证器及像素等价，不并养两套实现，不因本报告重译全包。

**既有合同，不重复计项**：

- 系统 §4.2：`V/src/main.rs:1033–1058`、`V/src/pack.rs:38–71`、`T/translated_shader_cache.cpp:1336–1347` 中 PackFingerprint 仅含头、大小及索引位置。同长替换可能同目录，但 `:1108–1126` 与 `T/translated_graphics_bridge.cpp:3012–3066,3093–3097` 默认复核根与字节码。对照 `L/crates/larp-shader/src/lib.rs:68–131`、`G/shader_cache.rs:44–87,168–201`、`P/manifest.rs:7–17`。只在生成报告补工具、输入、选项、验证器、包摘要，用同长度变体核验失效，不在热路径加整包哈希。
- R137 动态根与 typed UAV：`V/crates/victory-shader/src/resource.rs:609–642` 和 `L/crates/larp-shader/src/resource.rs:608–641` 该处均只识别直接根或移位，`V/crates/victory-shader/src/resource_address.rs:107–118` 仍可能有融合动态项。`D/scarlett_translated_shader_cache.h:204–231`、`D/core/device/device_pso_creation.cpp:485–488`、`T/translated_shader_cache.cpp:1445,1761` 区分 Graphics 选择启用和 CS 拒绝。`P/host.rs:435–436,506`、`G/draw.rs:5644–5671` 的换算与容量筛选也不覆盖全部算式。先比 CS/GFX 直接、移位、融合、短表；保留 `V/crates/victory-shader/src/emit/bitcode/opt.rs:1925–1989`、`V/src/main.rs:438–446`、`T/translated_shader_cache.cpp:545–566` 的保守回扫。
- 根签名：`D/scarlett_translated_shader_cache.h:1464–1470,1546–1581,1621–1634` 已对常量前置、表偏移与直接索引分流；`D/core/d3d12_xs_exports.cpp:1320–1325,1639–1644`、`T/translated_shader_cache.cpp:1554–1629`、`T/translated_pipeline_library.cpp:1748–1751` 均参与归一化。`D/core/device/device_fast_state.cpp:94–105`、`T/translated_root_signature_cache.cpp:561–583` 有设备级释放。`P/host.rs:716,822–851,1371–1399,1435–1450,1534–1557` 的设备特定策略和静态元数据需要不可变性证明，不能照搬。

## 2. XMem、XG、纹理身份和预算

本节 `S/` = `D/srv_backing/`；`M/` = `D/memory/`。

### M01 · P1 / 条件 · 保留纹理重新取得时可能绕过跨 VA 活跃共享检查

`S/srv_backing_uma_texture.cpp:345–354,1324–1407` 预览为 kept 时跳过 live 准入，`S/srv_backing_texture_store.h:115–154,514–535` 预览和获取分两次加锁。若另一 VA 在两次之间先取走对象，后一次即使 `wasKept=false`，仍可能因复用对象等于候选而接纳。`S/srv_backing_uma_texture.h:34–45,865–872` 的同键去重包含 VA，不能串行化这两次调用。触发还要求首 mip 0、完整可哈希、非保留流式、同 owner/描述/内容、无直接物理 peer 命中、前次完整上传并已留存（同 cpp `:1648–1658,1872–1874`；store `:277–285`）。

即时 `S/srv_backing_decode.cpp:5472–5484` → 上述 cpp `:3241–3266` 和延迟 `D/core/d3d12_xs_exports.cpp:1419–1426` → `:3439–3476,3540` 均经此处。`G/mips.rs:115–125,569–578,1611–1636` 在同一临界区核查并增加用户数，但身份算法不同。以**实际取得时**的 kept 状态或已通过的通知连接、CPU 所有及迁移证明为准，否则归还临时绑定、分配独立 backing。验证双 VA 并发取得后一侧更新的隔离，以及同 VA 复用。`D/test_writable_alias_gpu.cpp:8178–8197,8596–8646,9554` 的顺序用例不能替代；与运行时 §1.3 的裁剪升级不同。

### M02 · P2 / 确定 · 原生格式提升可改变客体描述

`D/core/d3d12_xs_device_resources.cpp:5053–5062,5154–5187` 的非 display、非 typeless 纹理 CreateCommittedResource3，传 1–32 项且有异格式时，先提升为 typeless 再把 effectiveDesc 当请求；经 `:4508–4517,4995–4996` 到 `D/scarlett_resource_proxy.h:430–451,984–998,1512–1519`，GetDesc1 可能回传提升后的格式，原列表也没有透传。`G/resource.rs:2654–2681,2840–2889`、`G/formatviews.rs:44–67` 分开保存原描述和主机集合，其样本注释也未证明标题用过非空列表。

仅提升 native 描述，规范化可转列表并保留回退。沿 `D/test.cpp:3148–3150,3376–3378` 空表对照补 RGBA8_UNORM 加 sRGB 的描述回读和像素；保留 `D/scarlett_resource_format_policy.h:877–912` 的 R32/RGB9E5 特例，分设备支持与否。

### M03 · P2 / 确定 · 独立读回被计成上传逻辑字节

`M/scarlett_texture_readback.cpp:2693–2702,3101–3126,3153–3156` 的 committed READBACK 走 RecordStagingAlloc/Free(paddedBytes)；`M/scarlett_physical_budget.h:35–36,134–145,496–504` 将其计入 Upload/Pc，例中只计 256 B 而非通常 64 KiB 对齐的 committed 占用。`G/copyback/buffers.rs:126–169`、`G/hostmem.rs:179–192` 按对象跟踪 ReadBack。复用已有读回租约，保留逻辑上限，防止双计。用 `D/test_writable_alias_gpu.cpp:6586,6679–6681` 的 5×1 RGBA32F 核类别、增量、回收归零与内容。不是泄漏实证。

### M04 · P2 / 冗余 · 普通映射重复排空待解除映射

`xmem/xmem_placeholder.cpp:639–645,723–725,776–788` 的 managed、external 分支先显式 drain，再以 allowDefer=false 进入同区间强制 drain；`xmem/xmem_defer_unmap.cpp:649–654` 还收割全局完成项。`H/xmem.rs:1427–1508` 是不同的重映射等待。只保留内层强制排空，不能删批次锁外预排、锁内复核或 PFN=0 分支。验 `xmem/test.cpp:1449–1485,1563–1624` 的占位、相邻及连续/离散解除。

### M05 · P2 / 候选 · 常规 scatter 对重复页仍逐页映射

`xmem/xmem_physical.cpp:1395–1455` 逐非零页处理，`xmem/xmem_compat.cpp:425–461,2574–2590` 仅 GPU 专用路径已有精确跳过。`H/xmem.rs:1435–1445,1480–1508` 先识别再按区间处理。先量重复率，仅 section、偏移、保护、owner、提交和代次都等价时复用；不合并不同视图。`xmem/test.cpp:740–743` 不能证明普通 scatter，需另验同页、改保护、代次变化及 A/A 噪声。

### M06 · P3 / 冗余 · 双向转移重复校验线性跨度

`D/uma_upload/uma_upload_detile.h:67–76` 和 `common/rdna2/transfer.cpp:739–741,816–817,869–870,916–917` 对同一组线性参数多次 validateLinearSpan。`L/crates/larp-formats/src/texture.rs:821–866` 共用遍历。只收敛已确定相同的线性检查，保留 slice 推导、平铺、尾 mip、容量和 `xg_xs/xg_xs.cpp:800–823` ABI 检查。验双向非紧密行/层、BC、尾 mip、3D、边界和非法容量。

### M07 · P3 / 冗余 · 两处格式特判与默认返回相同

`S/srv_backing_formats.h:164–180` 两组 stand-in 特判和末尾都返回 nativeFmt；只删这两组，不动 `:183–205,332–342` 的保护逻辑。`G/formatviews.rs:44–67` 另分显式 pair 与客体声明，并非替换表。验 B4/B5、R9G9B9E5、typeless、深度和模板矩阵。

### M08 · P1 / 确定 · 原生标题缓冲区页目录槽只增不回收

`D/core/device/device_fast_state.cpp:161–173` 配置延迟页目录；`D/core/d3d12_xs_device_resources.cpp:4478–4490` 的有 VA、至少 64 KiB 的默认堆 UAV 缓冲注册未处理返回。目录物化后，`M/scarlett_translated_page_directory.cpp:350–369,605–608,1123–1126,1593–1665` 按现有槽数加 pendingArenaAllocations 限制，只追加；注销标 Invalidated，退役只清 UAV。`D/scarlett_translated_shader_cache.h:123–130`、`M/scarlett_translated_page_directory.h:108,134` 默认 4,095 槽，`M/scarlett_arena_residency.cpp:379–394,485–495` 只复用 arena 槽。长期轮换不同原生对象时，即使活跃很少，历史累计也能阻止后续注册。不是堆租约 ABA，未证画面错误。

`G/memory.rs:72–79,485–527` 清页并回收编号。复用现有 epoch，仅归还已退役、无旧消费者的非 arena 槽，先更新已发布堆的 UAV，再发布新目录，不能按时间直接复用。用小容量反复轮换并跨代回读；`D/tests/submission/retirement_and_submission_plan.cpp:462–478,646–716` 现有用例只覆盖 arena 复用与原生退役归零，缺原生槽循环。

### M09 · P3 / 候选 · 稀疏几何维护可能在未到期时扫描所有块

`S/srv_backing_uma_texture_pools.cpp:1319–1328` → `S/srv_backing_decode.cpp:721–723,1690–1696,1849–1861,3051–3056` 遍历既有几何 arena；`M/scarlett_sparse_buffer_pool.h:46–55,2739–2748,2751–2788` 在锁内逐块检查。按 16 × 256 MiB / 2 MiB，结构上限 2,048 项/次，不是实测，整块回退另计。`G/sparse.rs:494–507,530–531,560–569` 按闲置项复核时间和使用者。仅空扫占比显著才用原锁内最早到期提示，不增调度器，不跳强制、队列回收和重试。沿 `D/tests/resources/c04_sparse_cross_queue_oracles.h:768–825` 验到期前重新使用、普通及强制回收和 CPU 成本。

**沿用架构 §3.5，不重复计项**：`D/core/uma/uma_budget_trim.cpp:464–481` 常规维护无容量上限，`S/srv_backing_uma_texture.cpp:1704–1721,1872–1874,1910–1921,2218–2226` 与 `D/core/d3d12_xs_device_resources.cpp:1764–1774` 有 OOM 强清。`G/cardmem.rs:14–28`、`G/mips.rs:1685–1753,1824–1836` 分目标回收。先量 kept 峰值、局部显存压力、重传和 P95；有证据才在现有维护点回收零绑定冷项，不增第二预算、不动 live 与 fence 退役。`D/test_writable_alias_gpu.cpp:9183–9184` 证明保留 live 的意图，不是压力数据。

## 3. 图形录制、描述符和采集归属

本节及 §4：`A` = `D/core/d3d12_xs_cmdlist_translated_gfx.cpp`；`I` = `D/core/translated_gfx/translated_gfx_indirect.cpp`。

### F01 · P1 / 确定 · 部分图形入口忽略 UMA 刷新硬错误

`A:710–732,2940–2960,2983–3006,3103–3119` 的注册根 CBV/SRV/UAV、IB 缓存命中及新 IB/VB 没有传播硬 Error，部分只看 recordedGpuCopy；UAV 还可能标写。`A:4569,4610` 与 `I:1805–1812` 共用。`D/core/binding/binding_root_tables.cpp:62–82` 可后移，但 `D/core/uma/uma_buffer_refresh.cpp:4877–4885,4992–5002,4460–4464,4521–4525,4538–4544` 中无 recording 或延迟登记后直接回退仍能失败。对照`D/core/uma/uma_buffer_refresh_tables.cpp:454–468`、`I:400–414,781–789` 已拒绝 Error。`G/draw.rs:3454–3520` 有缺顶点重试及缺索引拒绝，并非同一同步模型。

只在硬错误时拒绝该 draw、成功缓存和写标记，勿把注册失败混成未命中再走 `A:737–759` 的 alias/raw。验证直接/间接路径，根三类、VB/IB 首次与命中、登记和回退同时失败，保留 deferred、已同步及 GPU 写入分支。

### F02 · P1 / 条件 · 附件 TLS 缓存不含录制对象的分配身份

`D/core/d3d12_xs_internal.h:2037–2041` 已定义 bindingIdentity，局部 recordingGeneration 从 1 开始。`D/core/translated_gfx/translated_gfx_internal.h:193–199`、`D/core/translated_gfx/translated_gfx_caches.cpp:595–612` 只核列表指针、局部代次及原生资源指针。结合 `D/core/d3d12_xs_cmdlist_core.cpp:1263,2045`，若同线程两个地址均被重用，`A:1077,1097,3153–3163,3298–3304,3327` 可读到旧描述或堆标记。`G/draw.rs:2996–3023,3033–3067,3214` 按状态重建视图，无同型 TLS。沿缓存 `:987,1206` 采用分配身份、代次和资源；验同址重建、不同尺寸/采样/堆、Reset。

### F03 · P1 / 确定 · 录制端丢弃覆盖 PSO 的保留失败

`A:4459–4462` 与 `I:1746–1749` 未检查 RetainOverlay 返回值。`D/scarlett_pipeline_binding.h:641–696,1763–1781` 强持有增长能返回 false，冷淘汰依赖所有者；但 `:969–995,1783–1807` 提交仍可能从槽位保留，不能断言实际提前释放。`P/make.rs:998,1725` 保持共享 Pending，协议不同。检查并拒绝当次失败录制；验保留失败后换绑、淘汰、ClearState 和延迟提交，不提前释放有效对象。

### F04 · P2 / 确定 · GBuffer 捕获分组未区分颜色视图

`A:3462–3500` 键包含 DSV 视图，但 RT0/1 只比资源，选择时才存格式。`D/core/d3d12_xs_cmdlist_core.cpp:1347–1349` 与 `D/scarlett_present_capture.h:777–784,808–812,919–923` 可能沿旧视图标注同一 typeless 资源上的 UNORM/sRGB 切换。`G/draw.rs:2996–3067` 是实际视图绑定而非同型采集。将视图格式纳入分组或明确混用，验同资源异格式、同格式、数组拒绝。只影响证据归属，不表示 RAW 字节错误或串层。

### F05 · P3 / 确定 · 全堆烘焙说明与实现不符

`D/scarlett_descriptor_bridge.h:2955–2965` 把全堆版默认写成 16、硬限 64、2 ms；`D/descriptors/descriptor_pending_commit.cpp:1105–1141,1229–1264` 实际上限 2,048，默认 250 ms、显式 150 ms 软预算，16/2 ms 对应 `:1266–1293` 范围版。`D/tests/descriptors/mirror_and_bindless_views.cpp:4765–4769` 已覆盖 1,100 项。LArp 无同款全堆预算。只统一说明和策略来源，不按旧注释缩预算；核全堆和范围版各自限制。

### F06 · P3 / 冗余 · 图形半视图重复验证已建立的不变量

`D/descriptors/descriptor_tables.cpp:1352–1366` 与 `D/scarlett_descriptor_bridge.h:84–87` 已保证非空时堆类型及每个 rel+1 不超过 clampedCount；前一文件 `:5025,5032,5093–5097,5111` 再验类型、无效扩容和回写同值。`G/draw.rs:7544–7575` 无相同租约。仅去重复，不删池容量、短租约、令牌校验。验 half-view-and-cross-thread-cbv-share、短堆和短租约。

### F07 · P2 / 候选 · 半视图分组可能逐根重复扫描

`T/translated_graphics_bridge.cpp:483–541,600–624` 已按活跃阶段排序，生成请求未转交；`A:2219–2264` 又逐根扫描 MS/VS+PS。`G/draw.rs:7544–7575` 的堆视图不等价。先核外部 MS、上下文与计划完全一致，再参照同桥 `:318–319` 传只读 span；验重叠表、对齐及无效槽。

### F08 · P2 / 候选 · 非均匀 2×2 mask 仍沿用烘焙值

`D/core/d3d12_xs_cmdlist_graphics_state.cpp:408–416` 接收四组 16 位掩码，`A:1119–1143` 对非均匀有效值回退。`D/tests/rendering/depth_twins_and_pso_indirect.cpp:105–126` 只验回退不泄漏。`G/draw.rs:2785–2832,2866–2898,3423`、`P/host.rs:164–172` 的分组依赖单样本、特定深度格式、三角形及可用变体，位序也未经通用验证。先用 `D/core/cmdlist_telemetry.cpp:1651–1712` 核命中，再用 2×2 像素与深度样本确定语义，不能解释为车身点阵。

**沿用架构 §3.8.3**：`A:4064–4085` 首轮烘焙只看 deferred/no-access，按 RTV、堆记忆，未以剩余 pending-raw 或完成度作证。`T/translated_graphics_bridge.h:329–350,366–381` 同 RTV 重绑未清；`D/descriptors/descriptor_mirror_stores.cpp:3854–3855` 常规录制禁 deferred create。`G/draw.rs:1349–1355,1411–1417` 按写入代次失效，`P/make.rs:328–335` 只处理 PSO 等待。提交或后台可能补齐。用真实读取范围和就绪代次验证仅 raw、新槽、NOACCESS 转可读和预算耗尽后的首 draw、再绑定像素；`D/tests/descriptors/mirror_and_bindless_views.cpp:4950–4976` 直调 helper 不能覆盖调用者。

**保留差异**：`D/core/d3d12_xs_cmdlist_core.cpp:3122–3155` 标准 DispatchMesh 保留 XYZ，X 版直发 x,1,1、拒绝非零间接参数；`G/list.rs:2452–2478` 只处理 x 的方式不是升级，二者也不同于 `I:1739–1746`。保留 `D/scarlett_attachment_binding.h:119–165,194–206` 的 typed null MRT 及命令列表根、OM 失效路径。

## 4. Compute、间接派发、Copy、Resolve 与 HWRT

本节 `B` = `D/core/d3d12_xs_cmdlist_binding.cpp`；`C` = `D/core/d3d12_xs_cmdlist_copy.cpp`；`RT` = `D/hwrt/scarlett_hwrt.cpp`。

### C01 · P1 / 条件 · 间接线程派发未保留原始 X

`B:610,857–870,1789–1794` 仅直接 thread dispatch 给 0x106 写原始 X，间接设 0。`T/translated_indirect_shader.h:194–211,233–245` 只取整得到组数，宽记录仅有基址和 XYZ；`I:1263–1276,1634–1662` 只更新偏移。`V/crates/victory-shader/src/emit/shader.rs:109–114`、`V/crates/victory-shader/src/emit/lower.rs:2666–2684` 将 0 视为整个尾组有效。仅在着色器消费 0x106、线程制、间接 X 非整组时，可能多执行尾组线程，与直接语义不符，未证明实际越界写。`G/draw.rs:4526–4536,7255–7292` 对未接管 builder 丢弃或使用原记录，非替代方案。

逐记录传原 X 或明确拒绝这类不支持的派发。验 63/64/65、两条不同 X、count 与宽段尾哨兵，不重译全包。保留 `D/tests/rendering/depth_twins_and_pso_indirect.cpp:818–826` 定义的短 count 无操作。

### C02 · P2 / 冗余 · 宽直接派发重复写整块根常量

`D/core/binding/cmdlist_compute_opt_state.cpp:1117–1128` 已设完整 userdata，`B:2360–2362,2413–2427` 第 0 段又发整块，后段仅偏移变化仍全发。`G/draw.rs:4572–4586` 每段一 DWORD。首段偏移零且状态有效才复用，后段只改偏移，保留失效逻辑；验宽转窄、切根、首末段结果和写入次数。

### C03 · P1 / 条件 · BC 空源盒的同 VA 镜像可能写多

`C:814–822,862–869,1146–1176,1247–1251` 对 NULL 源盒精确推源 mip 的路径限 1×1 texel，`D/scarlett_native_transfers.h:106–109` 的 BC1 块边长为 4。合法主拷贝已录制、同 VA twin 符合镜像条件时，例如同 BC1 的 4×4 源到 8×8 目标，零偏移可能镜像整个目标 mip，非零偏移用目标剩余范围，覆盖主拷贝没写的相邻块。`D/scarlett_native_transfers.h:297–302` 的 S_OK 只表示包装层接受，不是 GPU 成功；不是所有 Copy 都有此问题。`G/list.rs:1496–1503,1526–1538` 转发原盒并标 host_written，无这种显式 twin。

按同 BC 格式的源 mip 块域裁剪；`D/test_writable_alias_gpu.cpp:7865–7870` 只覆盖 R32_UINT。验 (0,0)/(4,0)、显式盒、边缘小 mip、相邻哨兵，其他格式别名单独确认。

### C04 · P2 / 候选 · 自拷贝和解析路径的 twin 覆盖不同

`C:278–285,1099–1107,2155–2162` 的暂存自拷贝与 resolve 成功后只标记，未见同一显式镜像步骤。`G/list.rs:1496–1538,1829–1859` 使用另一套写入跟踪。先做同 VA 双视图读回，排除按需补偿，再判断是否共用传播。`C:920,940` 的同一 dstProxy 查询可评估复用，但不省略状态复核。

### C05 · P2 / 条件 · 局部 Resolve 能退化成整面

`C:2099–2115,2130–2152` 异尺寸需要 region 时，如果取不到 List1，会落入普通全量 resolve；region 本身也绕开 `D/scarlett_native_transfers.h:332–348` 的 SameDevicePair。`G/list.rs:1829–1859` 无此全量回退，Box 按 mip 的比较更细。统一设备与区域检查，缺必要能力显式失败，不放宽合法匹配。验同尺寸、异尺寸、异设备、支持与不支持 List1。

### C06 · P1 / 条件 · 跳过几何可能改变索引或留下旧地址

`RT:3267–3292,3461–3477,3560–3580,3640–3657,3707–3715,3775–3779,3980–4022`：跳过单项后 hostGeoms 被压紧，后续几何可能重编号；全部跳过时普通路径可能返回 S_OK 而保留旧 VA，随后 TLAS 仍可使用。`G/rt.rs:2436–2440,2497–2518` 按整个 job 拒绝并撤销旧映射。

先区分合法空几何和不可构建输入。能保持原序号的合法空项可保留，否则一致拒绝，并按代次使不再有效的映射失效；**已提交使用旧对象的租约仍需保活**。验同 VA 重建、中间空项加末尾有效、全部无效及前后 TLAS 引用。

### C07 · P1 / 确定 · 普通 BLAS 批次未向后传播硬失败

`RT:3224–3234,3827,3837,3892–3895` 只在恢复路径接收单个 BLAS 硬失败；普通 `:1800–1807` 未处理批次 HRESULT，仍可继续 TLAS。`G/rt.rs:2436–2440,2497–2518,3248–3253` 另有拒绝路径。对真正硬失败使用现有 RecordFailure，阻断依赖项，不能把允许的空输入一律变成失败。验部分成功后单项失败、依赖与无关 TLAS、恢复路径和旧对象退役。

### C08 · P2 / 冗余 · 压缩标志已在掩码中

`RT:463–473,1693,3770–3776,4147–4153` 的 ALLOW_COMPACTION 已包含在 0x3F，三处传 false 或重复置原位。`G/rt.rs:2694–2703` 直接使用 flags。仅去形参和多余 OR，不删采集、记录位或冲突清理；枚举 0–63 验输出相同。

### C09 · P2 / 确定 · 空 TLAS 回退计数不能单独判反射缺失

`B:372–382` 每次重建动态 TLAS 表主动以 VA=0 取空哨兵；`:1926–1954` 静态槽未绑或解码失败后也传 0，均进入 `RT:2029–2056` 并增加 `:1624` 的 bindDummyFallback。`G/draw.rs:3774–3786`、`G/rt.rs:1265–1290` 同有空 TLAS 保底，按 shader hash 计。对固定场景分别核主动空哨兵、未绑、非零地址未命中，先利用既有证据区分，不删安全回退或加常驻探针。

**边界，不重复计项**：

- `D/core/binding/cmdlist_compute_opt_state.cpp:1327–1418` 与 `B:1181–1318` 复制半视图合同，各限每表 64、跨度 4,096；`D/view_reconcile/half_views_types.h:98–139` 和 `T/translated_shader_cache.cpp:944` 另有容量与 trailer 512 的边界。`G/draw.rs:7548–7575` 按堆与向量处理。以共同的静态校验函数核 64/65、相对 4095/4096、短租约，不能按表示范围直接放开。
- `xbox_bvh_builder/xbox_bvh_builder.cpp:50–85,129–169` 的批恢复可转交宿主，Morton 开关无动作，CPU 恢复与验证对非空参数明确未实现。`G/rt.rs:3–26` 通过几何描述重新构建，并非等价导出。`D/scarlett_list_fallback_slots.inl:89–90,97`、`D/core/d3d12_xs_cmdlist_core.cpp:3475–3488,3640–3646` 明确拒绝独立 SetPipelineState1/DispatchRays(X)；`G/passes.rs:294,576` 是原生计数包装。内联查询成功不能推断完整 ray pipeline 支持。保留 AABB 及 `RT:3788–3796` 的 CPU 索引字节校验、GPU 缺拓扑证明时拒绝 refit；`G/rt.rs:3854–3885` 的布局指纹不足以替代。

## 5. 提交、队列、Present 与帧时

本节 `E` = `Q/queue_exec_present.cpp`；`W` = `Q/queue_async_sync.cpp`；`J` = `Q/scarlett_present_impl.cpp`。

### Q01 · P1 / 条件 · 双异步时唯一工作线程可能等待自己推进的队列

`E:1472–1533,1639–1651,2072–2137`、`W:143–147,911–1044,1499–1531,1803–1819,2034–2061,2406–2433`：仅当 `ASYNC_SUBMIT=1` 与 `ASYNC_PRESENT=1` 同时启用（均默认关），前序队列停在未满足的 fence，Present 在唯一负责 ReleaseReadyQueues 的 worker 上内联执行。WaitForRetained 唤醒自己再等待；若其间只有 CPU `D/scarlett_fence.h:232–244` Signal 且无其他调用帮助排空，即使条件已满足，仍可能到 15 s 空闲或 60 s 硬限并记 dependencyFailure。`G/fence.rs:243–247` 在 CPU signal 后主动释放，但 `G/queue.rs:575–585,1186–1209` 的强行越过未满足 wait 不能照搬。

让可能留下挂起依赖的前序包在调用侧按 FIFO 排空后同步 Present，或允许 worker 暂挂该队列头而推进其他就绪工作；只在准入前检查一次不够。沿 `D/test_queue_sync.cpp:882–1120,1614` 验四种组合、无额外 API 帮助、严格顺序与超时。没有证据表明该配置用于出现点阵的现场。

### Q02 · P1 / 条件 · SDR 重建失败仍可继续提交

`D/scarlett_present.cpp:156–181,280` 首次建立 FP16 后才识别 SDR 时，第二次 PrepareSwapchain(RGBA8) 只处理成功。`J:1833–1899,1925–1949` 的失败可能已释放旧链。`G/host.rs:18070–18092` resize 失败当帧结束；`G/hdr.rs:309–325` 色彩策略不同。按第一次调用处理原 HRESULT，记录 preSubmitFailure，不再提交该帧；在 `D/tests/present/test_present_hdr_policy.cpp:78–95` 之外测 FP16→SDR 重建失败及下一帧恢复。

### Q03 · P1 / 条件 · 开关缓存插入异常可能漏解锁

`D/core/d3d12_xs_internal.h:126–168` 的 Enabled 有四个快速分支，其他名称进入字符串与 SRW 保护的 map。独占锁后 emplace 抛出时，catch 返回未缓存结果而锁未释放。`G/queues.rs:93–108` 用一次性配置，无同款锁协议。改用现有作用域锁；测试首次插入分配失败、同名与异名再次查询，保持配置语义。

### Q04 · P2 / 条件 · 首次挂起排队失败会遗留空状态引用

`W:719–764,1077–1083,1171–1187` 首个 held Signal/Wait 建状态并 AddRef 后，若 ops.push_back 失败，只记 dependencyFailure；空且不在 draining 的状态被扫描跳过。`E:1351–1364` 依赖最后引用销毁。`G/queue.rs:736–758,1851–1915` 清除等待列表并验证 fence 生命周期，不等价于异常处理。参照 `W:892–895`，仅回滚当次新建空状态，锁外归还引用，不清已有队列。沿 `D/tests/submission/retirement_and_submission_plan.cpp:10–38` 验空与非空状态失败及引用计数。

### Q05 · P2 / 冗余 · 异步 Present 资格分两次判断

`E:2072–2138` 先查不在快速分支中的 ASYNC_PRESENT、复制平面；`W:1807–1819` 再静态读取同一项并要求 ASYNC_SUBMIT（`Q/queue_state_internal.h:65–76`）。只开前者时复制后仍回退。`G/queues.rs:93–108` 的一次读取只作设计参考。统一并前置静态资格，保留锁内复核、移除和关闭。四组独立进程测语义、复制次数和等待顺序。

### Q06 · P2 / 候选 · 面板隐藏时仍做扩展采集

`E:1716–1797` 和 `D/core/uma/uma_buffer_refresh_state.cpp:4214–4312` 每次采 UMA 原子快照、锁内遍历线程缓存，另取 HDR/GBuffer 引用并写 `D/scarlett_present.h:474–478` 的面板状态，`J:390–425` 才判可见。`G/host.rs:18178–18186` 可见才记录。仅延后面板独用部分，保留场景分类、预热和差分锚点。`E:1725–1726` 与 `J:390–391` 的两次 NotifyPresent 在 `T/menu_pso_prewarm.cpp:478–491` 幂等，独立 Presenter 与绑定会话仍需覆盖。验隐藏、显示、提示横幅、切换首帧的锁时与计数，不能直接换算 FPS。

### Q07 · P3 / 冗余 · 同锁清零后检查的标记恒假

`Q/queue_async_sync.h:168,224` 非递归锁；`W:768,890,1093` 写 recheckNeeded，`W:1260–1317` 在同一把锁内先置零、未解锁就作唯一读取。`G/queue.rs:539–568` 的原子 RECHECK 跨锁读取，不等价。只去这个字段、三次赋值、清零和死分支，保留真实唤醒与回调。验并发入队、held_fence_event_wake、排空。

### Q08 · P3 / 冗余 · 两套超时心跳读取相同

`W:941–956,2078–2093` 可提共用只读 helper，保留独立进度和总时限。`W:2095–2126` 非无限 WaitForSeqLocked 的 5 s 是空闲窗口，受全局心跳推进时硬限至少 60 s，不是 5 s 墙钟。`G/framewaits.rs:124–146` 计时口径不同。验无进度、异队列持续推进和硬限。

### Q09 · P2 / 候选 · 颜色平面的几何有效不代表可用 float4 采样

`J:460–468,496–514` 只核几何并可回传原格式，`D/scarlett_present.cpp:212–223` 拒绝 DENY 或 UNKNOWN；若合法输入涵盖 UINT、视图未定的 typeless 或多平面，`J:1170–1171,1569–1574,1613–1620` 的 float4 SRV 路由可能不足。`G/host.rs:15175–15183,17983–18005` 有格式筛选，支持集不同。先核 GDKX 合法集合，再验 FLOAT/UNORM/sRGB 别名与不支持的组合；仅确定不支持时在提交前拒绝，不能抄窄名单。

**边界与既有项，不重复计项**：

- `D/scarlett_present.h:394–420`、`J:1208–1227,1442`、`D/tests/present/test_present_plane_trace.cpp:35–47,65–70` 对纯放大 scaleFilter 2–7 使用线性并报告退化，不代表实现了 SINC/Lanczos。`G/planes.rs:37,207` 也用线性；先核实际请求，再做像素对照。
- 架构 §3.8.1：`W:3177–3235` 成功发布时每个 pending 全扫 entries，最坏 O(pending × queue)。快照保留 key 和 Point，锁内按 key 找回后复核 fence、状态、值和代次，不能异步解引用旧指针。验销毁复用、失败发布和设备移除。`G/host.rs:8114–8133` 的 read_backs 生命周期不同。
- `E:3711–3713,3840` 的 hasAsyncCompletionWork 已含 hasPlacedReadbacks，只能删 profiling 重复或项；`:3860` 有独立含义。保留 `Q/scarlett_command_submission.cpp:1819–1859,2915–2942` 发布和退役次序、`D/scarlett_fence_wait.h:46–101` 唤醒复核。
- `E:1639–1669` 的 held 是本队 retained 墙钟；writeback 只计 EnsureLanded 的 10 ms 尽力推进，不含 CollectCompleted。`D/scarlett_present.cpp:263–275,431–451`、`D/scarlett_present.h:177–185` 的槽等待、DXGI 调用、严格 S_OK 接受与 `E:1909–1920` 的 SUCCEEDED 场景计数不能互换。对照 `G/host.rs:18587–18639`、`G/framewaits.rs:124–146`，各自保留单位和分母。

## 6. 平台、输入、音频、构建与 Runner

### H01 · P1 / 确定 · Runner 退出清理没有按本轮证据归属限界

`R/run.ps1:138–169` 的 play 设 Playable，未转交 KeepTrace。`R/mapped/launch_mapped.ps1:177–179,242–257,295–297,350–370` 未覆盖时 play 默认 NoDebugger、NoTrace；不同轮写入同一 play_sessions，文件只按秒区分。普通 launch 有固定报告目录。`:684–712,826–829,952–989` 的锁保护工作目录和盘符，并有同名活动进程检查，但不证明日志归属。退出先还原环境、释放锁，再判保留标志；仅 preset 启用的诊断可能被漏判，父进程本来设 1 则不受此漏判影响。随后按报告和遥测父目录、其 capture 子目录或指定 GBuffer 目录清理全部 `*.sync.bin`。仅顺序启动两轮就可能跨轮清理，不要求同标题同时运行。

`D/scarlett_sync_diagnostics.h:114–124` 与 `D/scarlett_present_capture.h:268–276` 只有启用才产生对应环和档案；关闭时没有本轮目标可清。另 `R/mapped/launch_mapped.ps1:993–1027` 的保留三份逻辑虽有目录保护、基线和重解析点排除，仍靠名字、常见文件和修改时间递归清理，不受上一段 KeepTrace 控制。`L/apps/larp/src/ziplogs.rs:350–355,573,644,669–670` 仅可比命名与归档，不是同构清理。

**最小修法**：去掉关闭诊断时的通配删除，显式诊断默认保留。临时文件只清本轮独享目录中已登记的精确路径；旧轮回收仅限能证明由 Runner 创建且已退出的目录，借用目录不递归清理。验共用父目录两轮、同秒文件、无关记录、preset-only、KeepTrace、未退出、基线及同名普通目录。未认定历史资料确由这里删除。

### H02 · P1 / 确定 · 显式部署在剩余测试和依赖校验之前

`build_all.ps1:40,42,146–188,189–218` 的 `-Deploy` 逐文件改写 bin，再运行未自测模块的独立测试（含 xcrdapi、xmem），`-SkipBuild` 也可走该顺序。后续缺文件、第三方校验或测试失败，可能留下部分更新。`:54–59,168–180` 又对局部选择无条件处理 FFX 依赖。`L/.github/workflows/ci.yml:203–221` 先工作区测试，再发布构建和上传，仅作顺序参考。

将已选择的测试及全部输出存在性、应有哈希校验前置，再发布；明确局部目标是否承诺完整运行目录，若不承诺，只部署依赖闭包。验测试失败、后项缺文件、哈希不符时旧 bin 未变，以及仅 host、全量及显式跳测。未构建或部署，不说明以往 bin 被污染。

### H03 · P2 / 确定 · 跳过构建时测试列表漂移

`build_all.ps1:45,189–202` 仅 host 与 d3d12_xs 复用模块测试入口。xgameruntime 的独立列表未包含 `xgameruntime/build.ps1:97–105` 的 test_bink_affinity.exe 及 `--preloaded`。LArp 工作区 CI 无同款独立清单。共用既有入口或单一测试定义，比较两种模式实际用例、参数与错误码。

### H04 · P1 / 条件 · 合法性按字节判断，编码后单目录名过长

`xgameruntime/xgr_gamesave_storage.cpp:387–426,529–535` 容器名校验为非空且少于 256 字节，转义后由 `xgameruntime/xgr_gamesave.cpp:245–264` 直接作为单一目录组件。合成例：29 个三字节汉字占 87 字节，转义后 261 个 ASCII 字符，超过常规 NTFS 255 字符组件上限；扩展父路径不能解决。`H/xgamesave.rs:13–21,113–123,254,592` 使用短名、精确身份及碰撞检查。保留原短名兼容，对确需支持的长名用有界物理键并核逻辑原名。仅合成测试 28/29 个汉字、混合 UTF-8、同前缀碰撞和重启枚举。

### H05 · P1 / 条件 · Blob 待提交键与 Windows 物理身份不一致

`xgameruntime/xgr_gamesave_blobs.cpp:68–109` 按精确字节去重，只在首次出现时记录顺序；`xgameruntime/xgr_gamesave_storage.cpp:730–764,806–821` 估算时折叠 ASCII 大小写，落盘仍直接映射。`xgameruntime/xgr_gamesave.cpp:203–204`、前述 blobs `:148–149` 的前缀匹配又区分大小写。在普通不区分大小写目录，合成 `a→A→a` 三次写入可能按 `a、A` 次序应用，不能同时保证独立名字和最后写入。`H/xgamesave.rs:336–341,523–536` 分开逻辑清单与编号物理文件。

先核 SDK 期望，令挂起、大小、读写、删除和枚举共用同一身份。仅合成大小写交错写删、前缀、重启和旧短名回读。`xgameruntime/xgr_gamesave_storage.cpp:863–883`、`xgameruntime/test_gamesave.cpp:766` 的用户与服务配置隔离是预期，不改 ID，不据此推断既有存档或条款状态。

### H06 · P2 / 候选 · 本地接口选择和转发身份不对称

`xgameruntime/xgameruntime.cpp:47–76,79–114,263–287` 的本地接口按 IID 两次匹配标签和构造，转发接口接收 apiId 与 IID。`H/xgameruntime.rs:98–113,214–252` 按二元组。先沿 `xgameruntime/xgr_sdk_abi_test.cpp:53,125,155–156,223` 验正常对、别名、错配、失败输出和包接口显式转发，再合并为单表，不根据 LArp 拒绝未经确认的合法别名。`xgameruntime/xgr_user.cpp:107–122`、`H/xuser.rs:120` 的本地身份和 `xgameruntime/xgr_async.cpp:90–163` 的原生转发、按代次登记均需保留；`H/xasync.rs:1–9` 的本地队列不是等价替代。

### H07 · P2 / 候选 · 混合输入历史的前后遍历不对称

`gameinput/gameinput.cpp:1367–1414,1416–1435`：设备为空、原生参考时 Next 按时间合并虚拟候选；参考一旦变成虚拟就只遍历虚拟历史，Previous 也没有同一合并规则。合成 N0→V1→N2 可能在 V1 后查询不到 N2 或无法回到 N0。`gameinput/gameinput_sdk_abi_test.cpp:135–177` 主要指定虚拟设备。`H/gameinput.rs:1352–1360,1394–1442` 简化为参考设备，不能作为规范。先确认空设备跨源契约，若应合并则共用双向选择，验同时间、旧读数、显式设备和释放；不加输入锁定开关，不用全局按键。

### H08 · P2 / 候选 · 脚本阶段不能证明当前页面

`R/passive/playtest.py:387–445,778–803,987–1067` 用窗口或 Present 推断 ui_menu 并按墙钟调度，已有可选预热门、暂停等待和特定 A 跳过；这些条件不能单独识别页面。`R/mapped/launch_mapped.ps1:889–900` 支持脚本和 live file。`H/gameinput/script.rs:12–34,133–138,274–279` 的输入或帧时钟也不是页面证据。保留后台通道，测试脚本只按已识别的目标画面或明确场景进度推进；验加载慢、预热延迟、过场及暂停恢复。不把此项解释成手柄失效。

### H09 · P2 / 确定 · BCPack 损坏条目可长期阻止重新写入

`xcrdapi/xcrdapi_bcpack_cache.cpp:428–446,488–496,529–536` 校验发现头或 CRC 不符时只记 miss，旧键仍在，写端 alreadyIndexed 会拒绝替换。`xcrdapi/xcrdapi_decompress.cpp:1121–1129,1286–1294` 只允许参考解码写入，原生路径可回退重解，不能解释为错误像素。`H/dstorage/store.rs:748–772,1144–1168` 只逐出同一位置坏记录。确认结构或 CRC 不符时，锁内复核位置未变再失效，不因暂时 I/O 失败驱逐；验另一键不变、并发替换、原生只读、SDK 重新填充和重启。

### H10 · P2 / 候选 · 只消费缓存也可能取得写权限并启动写线程

`xcrdapi/xcrdapi_bcpack_cache.cpp:625–663,792–821,903–909,925–927,956–958` 有读写打开、坏尾处理及写线程；与 H09 的写入策略分离，原生只读消费时可能做无效工作。`H/dstorage/store.rs:276–301,532–537,913–943` 另有按剩余磁盘预算控制追加。先验证只读缓存、空缓存、坏尾及混合 SDK 请求，能证明只读才复用只读打开或延后写端初始化。空间保护按现有预算决策，不照搬固定阈值，未证实际磁盘压力。

### H11 · P2 / 条件 · Auto 进入无声回退后缺少会话内恢复

`audio_backend/src/audio_sink_wasapi.cpp:417–439,498–535` 启动无端点时可在 RunningHeadlessFallback 返回成功，运行中故障则尝试三次、每次间隔 50 ms 后可能进入丢弃输出循环。`audio_backend/src/audio_shared_host.cpp:195–229,282–296` 与 `audio_backend/src/audio_backend_host.cpp:53–61` 按成功状态设置已激活并停止 Auto 升级，不保证仍有实际端点。`H/audio.rs:1–15` 不负责同一终端。仅 Auto 在端点变化或低频重试时恢复，保持显式离线和原租约。沿 `audio_backend/tests/audio_backend_test.cpp:682–696,902–926` 验先无设备再接入、较长拔插、停机竞争及离线不升级，不能把“启动成功”当成可听。

### H12 · P2 / 候选 · 实时混音回调可跨预留容量分配

`audio_backend/src/audio_mixer.cpp:177–182,211,303–319` 预留 2,048 帧和 64 个流；noexcept 回调仍会扩帧缓冲，并在共享锁中复制全部流快照。`audio_backend/src/audio_sink_wasapi.cpp:471–484` 为实际回调入口；LArp 无同构混音总线。先核真实上限及容量边界，若可越界则在非实时准备阶段准备足够空间或分块，保持流生命周期。验 64/65 流、2,048/2,049 帧、无分配及 PCM 一致性，不能推断已出现断音。

**既有合同和非对称能力，不重复计项**：

- 系统 §1.4：`common/pc_compat_config.h:326–366,643–650,732–737` 不识别的 mode 置 Off；`amd_fidelityfx_xbox/ffx_xbox_game_hook.cpp:137–217,283–309,326–345` 复用公共解析后另接受 fsr3、fsr4、on 等。同一输入可被不同模块解释不同，`D/overlay/f1_control_panel.cpp:1362–1374` 读取实时快照，并不能推出界面必然错。`G/dlss.rs:59–62`、`G/ffx.rs:365–397` 分开模式和运行库定位。统一共用别名与优先级，保留 Auto、Bypass 和锁定语义，验独立加载、覆盖、重启及实际模式。
- 系统 §1.1、§6.2–6.3：`cpu_isa_compat/cpu_isa_compat.cpp:223–225` 的 8 页/每页 4 KiB/每槽 96 B 是容量而非饱和证据。`host/exe_loader.cpp:73–78,255–289` 只对已加载 FFX 注册且验证派生镜像内容，与 `L/crates/larp-loader/src/console_insn.rs:1–12`、`L/crates/larp-loader/src/lib.rs:1–20` 不等价。先验模块到达顺序与冷热启动，不能用时间戳代替内容证明。
- 系统 §2.1、§2.3、§5.2：保留 SDK 解码调度、邻接读和 PLS 空间查询的计时条件。`xgameruntime/xgr_gamesave_storage.cpp:542–553` 的逻辑空间扫描与 `H/xgamesave.rs:551–565` 的磁盘可用量不是同一指标。`xgameruntime/xgr_gamesave_internal.h:25,32`、`xgameruntime/xgr_gamesave_blobs.cpp:65,83` 区分单 blob 和总配额，不能根据 `H/xgamesave.rs:617` 的合计限制直接判错。
- `acphal/acphal_queue.cpp:335–375` 需保留等待、断开与消息可用判断；`acphal/acphal_shape.cpp:337–374,1007–1033` 支持特定 DMA/PCM/XMA 输入，其他类型及部分参数明确拒绝。`H/audio.rs:1–15,528–543` 的较小覆盖面不能证明这些分支多余。`chad/chad.cpp:210–268` 处理多种卷积和通道，`H/dsp.rs:1–15` 未支持类型可输出静音。`xapu/xapu.cpp:1125–1141,1915–1917,1955–1970` 校验包与结果槽，`H/apu.rs:1–9,256–272,729–740` 采用提交即处理的顺序。验合法与不支持参数、脉冲响应、包样本数、队列顺序、满队列与断开；不以静音替代错误。
- 系统 §5.3：`xaudio2_9/xaudio2_9_shim.cpp:132–138,284,353–366` 本地与共享定时器按租约归还，缺系统共享上下文导出时返回未实现。LArp 无同款转发。验 AcpHal 先后加载、释放平衡和缺导出，不为形式统一迁移活跃租约。
- 系统 §6.1–6.2：`R/mapped/launch_mapped.ps1:86` 的包头早拒与 `T/translated_shader_cache.cpp:1260–1296` 完整解析职责不同，先共享测试向量。`R/diag/launch_diag.cpp:1147–1165,1323` 已有 30 s 等待，仍可能报告 process_stopped=no；`R/mapped/launch_mapped.ps1:936–964` 的 finally 仍尝试解除映射和恢复。将退出确认与启动器结束分开，未确认退出时保留可恢复状态；验正常退出、超时和再次清理。LArp 不使用这一映射协议。

## 7. 画面与性能的验收顺序

1. **锁定同一事件。** 同车、同镜头、同一套模块、驱动、PCSH 和 PSO 库，取阵列明显及减弱两态。每个样本先核严格接受的 Present、场景令牌、队列与 fence，并记录视图格式。不能将室内旧证据、窗口截图或不相干的成功配对拼成新证据。
2. **找第一处偏差。** 对齐现有 P0 与 P2、GBuffer RT0/1 和深度、合成前后原生目标、实际 PS 及输入。若只在末端出现，先排颜色空间、采样与目标选择；若合成前已出现，向前追首个异常写入、读入的材质和对应光照/历史资源。先排除 F04 的视图标注歧义；“绑定过”不等于异常像素实际消费。
3. **只有证据指向反射时才沿该路径查。** 区分屏幕空间、光线查询和其他高光贡献，检查 C06–C09 的几何索引、有效代次与非零地址解析，并核 [运行时 §1.2](../audit/D3D12_RUNTIME_REWORK_20261208.md#L20) 的三角形位置/法线、动态 TLAS 尾槽、3D UAV 与只读 swizzle、打包 HDR 清除及写入。缺对应 pass 或命中样本时不下结论，不把红点与脸颈串纹合为一个故障。
4. **验证隔离。** 先用合成最小输入复现，再在同一场景逐项改变一个变量；不要把诊断运行当帧率基线。`debug_trace.h:10–34` 有开关及采样，启用状态须一致。先做重复 A/A 确认波动，再比较 A/B 的正确性、帧时分位、冷编量及缓存重开；改善应超过噪声，不牺牲错误传播和资源寿命。优先使用已存在的采集，临时记录用后移除。

**覆盖限制**：矩阵覆盖全部构建目标和关键跨模块调用，不证明“所有问题已找完”。没有穷尽指令与着色器组合、格式 × swizzle × mip、所有写回或第三方库内部、各设备与驱动、罕见故障时序、真实存档兼容或实际音画。未跑新测试，编号不是已复现缺陷数量。
