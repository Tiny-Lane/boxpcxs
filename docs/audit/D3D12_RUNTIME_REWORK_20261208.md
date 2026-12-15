# D3D12 运行时问题与正确性审计

> Shader 离线核查至 2026-12-15 的 `v41c`。实机证据按会话记录。性能设计见[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)，宽派发跨仓 ABI 见[专项设计](WIDE_DISPATCH_PLAN_20261209.md)，非 D3D12 跨仓边界见[系统架构审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md)。

## 1. 实机渲染与流式视觉故障

**输入解锁后的有效画面仍待验证。** XSX `v38b-planes` 在基础预热期间记录了第 3–5、1023–1025、8190–8192 次绘制的绑定和回读。第一道 VS 从根 SRV 第 12 字节读出布局字 `0xee4`，颜色偏移和步长均为 28 字节，三个顶点均为不透明黑色。第二道 PS 把白色顶点色乘以 `b27, space1` 第 32–47 字节的全零常量。两次写入同一中间 RTV，P3 和 P4 的 RGB 全零。第三道采样该 RTV，P5 及随后抽样的 P0、[合成后、HUD 前的 P2](../../d3d12_xs/scarlett_present.cpp) 也全黑。三组结果与提交的数据一致。此前独立回放通过的两个 PSO 不属于这三道绘制。[运行时摘要](../../d3d12_xs/core/device/device_pso_creation.cpp)取自宿主 DXIL，须通过已验证的阶段输出反查原始容器。下一步须在输入解锁后对齐 LARP 的同场景内容、绘制和帧耗时。

**XSX 冷预热仍阻塞输入。** `v38j-cold` 加载 `8b7c8501` 的 DLL，空驱动库，8 个工作线程。测试在 1,574 秒时人为结束，最后一次遥测为 3,043/3,692 项结束，其中命中 8 项，失败 1 项，641 项排队，8 项执行。输入未解锁，有效 3D 帧为零。最低可用物理内存 7,162 MiB，最低提交余量 7,229 MiB。`E_OUTOFMEMORY` 出现在进入宿主管线库查询或创建之后，阶段准备没有报错。没有记录失败的管线身份。各工作线程累计用时为阶段准备与等待 8,500.7 秒，宿主管线 3,600.1 秒。第 1,001 到 1,375 秒仅完成 75 项，平均每项占用工作线程 39.2 秒。8 路并发没有消除大型 Compute 的编译成本。

[Compute 和 Graphics](../../d3d12_xs/core/device/device_pso_creation.cpp) 在查询[驱动库](../../d3d12_xs/translated/translated_pipeline_library.cpp)前需要真实宿主字节码。驱动库文件身份含兼容层模块摘要。LARP 的历史热启动包含预存 blob 和已编译阶段，不能据此推算本实现的冷启动耗时。冷、热启动都要使用相同模块和适配器，等到最后一个任务发布、同步流创建结束及静默三秒后的有效 Present，按实际解锁时间计。

**离线与实机的验收口径。** `v41c` 对 19,061 条阶段输入逐条核对阶段、输入、生成源码和编译目标。变化项经 DXC 编译及签名校验，其余复用相同输入的已验证结果。Compute 绑定与编译 2,689/2,689，Mesh 6,685/6,685，Pixel 6,655/8,522，VS 1,162/1,165，合计 17,191/19,061（90.19%）。相对 `v38g` 新增 246 个 Pixel 和 6 个 VS，无已通过项回退。没有单独的 AS 语料。启动回放的两个真实 VS/PS 组合均通过 [ResolveNative](../../d3d12_xs/scarlett_pipeline_binding.h) 取得驱动 PSO，缓存数据分别为 3,426 和 3,554 字节。六种非法根签名仍被拒绝。阶段编译或 PSO 创建无法证明中间纹理及最终输出正确。仅清屏或仅提交 UI 的 Present 不计入 3D 帧率。

**Shader 回读。** `v41c` 的 `d3d12_xs_test` 普通进程与调试器下各通过 24/24，零跳过。代表性用例覆盖 VS/PS、Wave32/64、Compute、DispatchMesh 和 AS+MS。首次普通运行出现一次 `0xC0000005`，未留下可归因的异常栈。随后单独图形用例和完整复核均通过。调试器记录的 [UMA 受保护读取](../../d3d12_xs/uma_upload/uma_upload_memory.h) 在宽表用例内由异常处理器接管，不能据此判定先前退出原因。

**Pixel 的可见影响。** 对照 LARP 参考目录的 90,851 条图形管线创建记录，其中 84,569 条带 Pixel。按阶段、容器摘要与图形状态还原全部 2,708 条历史请求键（含 230 个 quad 变体），2,084 条带 Pixel，去重后涉及 1,314 个 Pixel。其中 969 个已通过编译，345 个在生成源码前被拒，涉及 448 条历史请求。请求在 LARP 的 `ready` 首次调用时记录，早于驱动对象可用检查，不能外推当前标题的提交次数或绘制成功率。该映射只用于离线优先级分析。345 个未过的独立 Pixel 中，175 个同时含回边和隐式采样，132 个仅含回边，25 个仅含隐式采样，13 个两者都没有。

**Pixel 阻塞分布。** 余下 1,867 个 Pixel 中，按完整指令流统计有 1,591 个带回边，1,534 个含 F080 隐式采样，1,364 个同时具备两种特征。这些特征存在重叠，不能相加或直接当作失败原因。仅当分歧前已定义四角坐标，或能证明整组走同一分支时才能取得[隐式梯度](../../d3d12_xs/compute/native_texture.cpp)。[选区与循环](../../d3d12_xs/translated/native_graphics_wave.h)仍要求守卫、跳转和退出时的 EXEC 保存相符。固定 LOD 和半波结果均不能代替缺失的四角或 Wave64 语义。

**VS 剩余三项。** 两项的描述符键随实例变化，分组结束后没有可用于整波的统一资源尺寸。另一项需要 Wave64 的最小值、最大值和按位或归约，结果参与后续 EXEC 和分支。在没有跨半波语义证明时继续拒绝。

### 1.1 手机屏幕/离屏 UI 内容无法渲染（P0）
- **实机现象与遥测证据**：`play_performance_20261211_015652_130`（`577.78s`，`rec_fail=0, close_fail=0, gfxSkip=0, rtv_mismatch=0`）反馈游戏内手机屏幕内容无法正常显示；`alias_pool_telemetry` 记录 `pl=367(rt=178, nrt=189)`、**`vaRej=31`、`late=3/2`、`fb=33/35.7MB`**，且 `translated_3d_diag` 记录 **`aliasTwinCreated=0, aliasTwinCopied=0`**。
- **源码证据与行为契约缺口**：
  1. **同 VA 离屏 RT 与采样纹理的实机验收**：镜像 SRV 在绑定时解析当前 RT，跨格式路径仍需校验原生布局并复用 GPU twin。独立 `placed-alias-late-rt-srv` 在 RTX 4070 覆盖同格式、跨格式、非零 mip 与 writer 换代。手机实机仍需确认该绘制是否经过镜像表、原生直绑堆或其他入口，并读回绑定纹理及屏幕。物理池拒绝重叠放置只说明使用了独立 backing，不能单凭池计数判断画面根因。
  2. **动态根常量索引** 需要覆盖有掩码的子索引、移位加法、未写根字与越界索引。核对 `translated_root_indexed_views.h` 的 `ConstantUnbound` 和 `TargetOutOfRange` 分支及实际绑定。
  3. **3D 透视/倾斜 `RECTLIST` 的第四顶点**：`translated_rectlist.cpp` 的四顶点分支要求三个 `W` 精确相等并满足轴对齐判定，否则退化为三角形。已知参考只覆盖共享 `W` 的屏幕矩形。用实际 Xbox VS 输出确认有不同 `W` 或旋转的矩形合同后，再确定第四点的裁剪空间与各插值属性的推导。
- **可执行设计与关闭条件**：
  - 固定手机镜头并对齐同一次 Draw 的有效 SRV、RT 写入、资源与映射代次及像素读回。重叠物理放置需要独立证明 D3D12 alias barrier 和双视图生命周期。
  - 以有界的动态索引测试覆盖根描述符、空描述符、不同维度和表重定位，验证 GPU 像素和访问范围。
  - 使用实机手机镜头核对三个 VS 输出及第四点，并读回被绑定的实际 RT。对 `0x2404` 别名池验证同址纹理从早期 SRV 演进到后建的 RT 后，实际绘制仍读到正确视图。

### 1.2 室内间接光噪点、红绿亮点与光照异常（P0）
- `ae19a04` 的 200 秒实机中，用户截图第 9813 帧仍有横跨人物和背景的规则红点。该帧对应时间线 129.91 秒，HUD 显示 3516.9 ms，GPU 3D 活跃均值 109.9 ms。同期 C03 已提交唯一一次 16 KiB 原生复制，`rec_fail=0, close_fail=0`。旧固定镜头还记录到无 `TraceRayInline` 的间接合成中，输入或输出亮度骤变。当前截图确认红点仍存在，性能时间线没有该帧的合成前 HDR、实际 SRV/UAV 绑定及读回。 [用户截图](../../../vicebox/runner/build/p0_copy_submit_20261211_231943_649/game/user-frame-9813.png) · [实机时间线](../../../vicebox/runner/build/p0_copy_submit_20261211_231943_649/game/telemetry_timeline.jsonl)
- **实机现象与已排除项**：`verify_after_input_fix/shot3d_0015..0019` 和 `verify_indoor_volume_20261211_002227_059` 复现会见室与书架的粗颗粒噪点及红绿散点；关闭 RCAS（`sharp=0:0.00`）与修正隐式 UAV 体纹理后亮点依然存在。`hwrt_real_geometry_20261211/game` 使用真实几何与动态 TLAS 的七条候选记录，实机仍反馈规则红点阵列、模型载入迟滞及衣服异常。该次最终 `blasSkip=0, csSkipped=0, rec_fail=0, close_fail=0`，录制计数不能确认着色器输入或目标像素正确。
- `audit_followup_20261211/game` 的用户截图 `Frame 18974` 对应时间线 `819.56s`、第 553 个 3D Present。可见脸颈规则暗色格纹和灯具周围不均匀光斑，用户同时观察到模型间歇拉伸和光照周期变化。短窗口 817.09–819.56 秒新增 104 次 BLAS refit 与 10 次 TLAS 构建，累计 `asyncDetileSubmitted=asyncDetileCompleted=46173`，`bindFails=0, blasSkip=0`。下一步需要匹配该帧的预蒙皮生产者、原生顶点/索引窗口、脸颈材质及目标光照资源。该运行在 `1478.734s`、第 1302 个 3D Present 结束，`device_removed_trap.txt` 记录 `DXGI_ERROR_DEVICE_HUNG`、`QueueDependency` 和标题 RVA `0x2474606`，同时有两条 NVIDIA 153。DRED 未提供可关联的命令或页故障地址。
- 固定室内镜头的旧归档 `render_rework_20261209/indoor-fixed/fixed-lighting-roi.csv` 第 110→111 帧中，墙面 GBuffer Albedo 预览亮度 `169.509→169.575`、深度 `12.033→12.033`、室外 Off 输入 `213.755→213.778`，墙面 Off 输入已经从 `43.679` 跌至 `9.156`。两帧的景深间接合成 `PS_CompositeIndirectDrawBlend_b2bfd10d_Wrapped`（`3626ec98ef9e4e37`）在 fence `40967/40996` 写入同一 HDR 目标 `0x9831d3d790`。`pass/capture_f0110.sync.bin` 和 `capture_f0111.sync.bin` 中，DepthOfField 分块派发为参数缓冲 `0x9831bb1720` 提供数据，生产者与合成分别在同批次槽 5 和 9。合成像素着色器采样三张 Texture2D 和 Buffer 资源，DXIL 中没有 `TraceRayInline`。同两帧的 `CS_IrradianceCache_Shade` 各两次间接派发，均先提交至合成使用的同一原生队列（fence `40959/40987`）；已配对的两条跨队列等待来自其他记录列表，未见该 Shade→合成提交越序。曝光在各自合成之后写入交替的 RTV，FFX bypass 记录 `pre_exp=1` 且没有曝光输入；两个 RTV 只证明曝光输出交替，缺少 GI 实际历史 SRV/UAV 的子资源、代次及内容，尚不能确认历史选错或异常首发。旧命令归档另有 checkerboard 阴影和去噪间接请求，缺少 GPU 实际组数与该墙面像素的消费证据。下一处取证是合成前 HDR 和三张实际 SRV 的身份、子资源、写入队列及已完成 fence。当前实机性能遥测没有这些绑定细节。
- **后段窗景明暗跳变，画面阶段仍未定位**：[冻结构建 `9988441` 的暖启动取证](../../../vicebox/runner/build/dot_9988441_final_visual_20261212/final-visual-verification.json)使用 XSS、FSR 锁定 Off，280.015 秒计划停止前有 173 个实际 3D Present。258.864→260.939→263.114 秒的[截图 75](../../../vicebox/runner/build/dot_9988441_final_visual_20261212/game/shot3d_0075.png)、[76](../../../vicebox/runner/build/dot_9988441_final_visual_20261212/game/shot3d_0076.png)、[77](../../../vicebox/runner/build/dot_9988441_final_visual_20261212/game/shot3d_0077.png)是同一窗框与上铺构图的离散采样，不是录像。截图中，上窗区域与塔院区域的明暗排序在中帧反转，R/G/B 三通道一致，右侧海报亮度基本稳定；单一的均匀全屏曝光不足以解释这个差异。没有与这三个成片匹配的 P0/P2 读回，HUD 编号不是原生 Present 证明，不能归因到某盏灯、可见性阶段或 LArp 的实现差异。仍需亮/暗两态分别匹配各自成功 Present 的原生队列及 P0 token，比较同镜头的阶段输入输出。[旧构建 `1f15c4c` 的 Present 11564/11565](../../../vicebox/runner/build/dot_tiled_upstream_1f15c4c_20261212/same-camera-mask-observation.json)另有 Z=0 掩码变化，但与新原图的帧和 ROI 都未对应，也不能单独证明掩码是变化的原因。
- **独立过场采样：左墙跳变在最终合成前已出现**：[冻结构建 `9988441` 的过场回执](../../../vicebox/runner/build/dot_9988441_cutscene_20261212_1055/cutscene-verification.json)按同一原生队列匹配 `PresentX 17198→17202`（场景 151→155），左墙 P0 预览编码亮度 `52.18→4.64`，P2 同向 `52.23→4.61`。匹配的 3RT 深度/模板读回中，左墙 31,620 像素的深度最大绝对差为 `1.15×10⁻⁶`，模板均为 `8`。亮帧标为 151 的 6RT 实为场景 152，不能配对；尚缺匹配的 6RT 材质和上游 FP16 读回，不能归到具体光照阶段，也不能替代后段窗景或脸颈证据。
- **合成绘制前后定向读回（待实机）**：已在实际 translated direct/indirect 绘制入口加入按完整 PS SHA 选择的 RTV 前后配对捕获，使用同一 ProbeLease、原生资源、subresource、writer-op 和退休 fence；仅在原生 RTV 与实际 OM 绑定一致且 RT 状态可证时记录。设置 `PC_COMPAT_D3D12_PASS_PROBE_GRAPHICS_SHADER=3626ec98ef9e4e37953a26c1cceb8fb5482e836dbc2386fbd7efeea4abc4f07e` 与现有 `PASS_PROBE_FRAMES`（固定镜头正常/异常相邻帧），读取 `draw_rt_before.raw` / `draw_rt_after.raw`；单帧最多 2 对，未选择时关闭。[历史采样方案](../../../vicebox/runner/build/dot_fixed_camera_1f15c4c_20261212/next-capture-plan.json)只针对较早的室内镜头，不能套用到后段窗景。按实际场景序号配置：`PASS_PROBE_FRAMES` 最多 16 项，`CAPTURE_GBUFFER_FRAME` 最多 4 项且必须递增；不能用截图序号或 HUD 编号填这两项。原生 GPU fixture 已验证同一 RTV 前后不同的精确字节，不能作为标题像素修复证据。若合成前已异常，直接追 `CS_IrradianceCache_Shade_823aad37_Wrapped`（`8d746d019f5ce5d4ad4df5b35988f7d99267595168bac336123b9645c45fa9da`）、Gather/SpatialFilter、光照探针索引及历史资源，禁止重复以升尺度器为首要候选；若前正常后异常，对照实际三张 SRV、参数 Buffer 与生产者 fence。Finish 字符截断另抓接受条款后的 UI 绘制序列/字形图集，核对顶点计数、索引窗口、viewport/scissor 和最终合成，不以正常 FINISH SETUP? 标题或未接受的页面代替复现。此前 `one_capture_20261212` 的末图停在 Legal Notices / Copyright，194 张全为 UI，3D 为零，不用于画面归因或性能验收。
- **关闭探针预留槽位（机制已验证，合成前后区分仍待实际读回）**：关闭探针现为 9 个通用槽位加 1 个预留 HDR 槽位（序号 9）。同一命令列表在录制期内已报告外部升尺度调用、且关闭时为单 RT HDR、RT0 与外部输入资源相同时，分配预留槽位；预留槽位已被先行占用时回退通用分配。序号 9 的标签仍为 `hdr_rt`，外部、计算与曝光槽位不变。复采（2026-12-12，`analysis_20261212/reddot-indoor`，370 秒完整运行）结果：探针帧 85–123 均获得序号 9 `hdr_rt saved=1`，每帧序号 9 与序号 10 `fsr_in` 的原生列表、录制代次、fence 值及统计量完全一致，预留分配机制确认生效。但序号 9 关闭复制与外部输入复制均在同一列表的合成绘制之后执行，必然读取同一合成后 HDR（两帧统计完全一致即为此），故尚未区分合成绘制本身与更早 HDR 写入；存档墙面定位仍以 fsr_in 数据为准（变化已出现在合成后、升尺度前）。本轮空配置档菜单耗时与存档不同，序号 110/111 为车辆镜头帧而非存档墙面镜头帧（两帧底中央区域亮度变化已完整出现在序号 9 中），合成着色器三张 SRV 的绑定身份仍需另行取证。
- `CS_PrescalarizeLightLoop` 在旧归档第 110、111 帧均执行了 `20×12×1` 直接派发。第 110 帧记录了 `160×90×13 R32_UINT` 光源掩码的绑定令牌 `4265` 及 Z=0 GPU 读取，第 111 帧缺少对应读取。独立 `indoor-producer` 的 97→98 和 173→174 帧中，同阶段读回的该掩码 Z=0 为全置位→约 17.5% 非零。DXIL 有显式写全一的合法分支。将掩码与墙面变化关联前，需要同阶段实际消费和其他 Z 层的读回。 同一旧 Pack 的 [场景 24/25](../../../vicebox/runner/build/dot_tiled_upstream_1f15c4c_20261212/mask-binding-matched.txt) 已证另一处具体不匹配：`TL_PS_PBR_MATERIAL_STANDARD`（`2ab1842e…e364`）在 root 1、相对槽 10 所绑定的实际 SRV 是 `Texture3D/R32_UINT`，与同队列先行计算写入的原生资源一致；历史着色器却对同一槽执行 `Texture3D<4×F32>` 的 `textureLoad.f32`，再将 lane 0 位转为整数用于掩码和 `UINT_MAX` 判断。应按同一绑定验证整数类型、加载和位模式，包括非零 Z 层。本证据只覆盖该 Pack 和已匹配的 tiled-lighting 绘制，不确认该绘制引发所有红点或开场 HUD 9010 的过曝。
- **单着色器整数对照未消除红点。** 型别修正通过原生 GPU 定向回归，仅替换 `2ab1842e…e364` 的私有 Pack 也完成标题 PSO 准备；同一货架／墙盒近镜仍有规则红点，对应旧画面的 `16×32` 红点格（`title-full-b-20261212-205254-67664/game/shot3d_0012.png`）。该帧没有实际绘制绑定回执，不能将红点与周期光照归为共同根因。
- **同镜头明暗变化：Texture3D 与 Mesh 路径尚不能判别。** 现有离散截图和单层 RAW 不能区分光照输入错误与 Mesh／可见性上游变化；原生 dispatch 不一定提供逐资源写入证明，写入计数为零不能证明没写。用同镜头两态各自成功的 PresentX、原生队列和 P0 token，比较同 ROI 的 P0→P2、GBuffer 与实际 Texture3D 绑定及所用非零 Z 层，并保留生产者、消费列表和已完成 fence；Mesh 另核实际派发和可见性输出。不同镜头和独立计数不互作对照。
- **源码证据与行为契约缺口**：
  1. **【P0 待同镜头验收】光线查询的真实三角形位置与几何法线。** 旧 Pack 的六条着色器用光线方向合成顶点。历史候选的特性位 22 从 BLAS 快照读取对象空间位置。`RecordBlasTriangles` 只使用一个 32 位字节地址窗。分段时以 36 字节三角形槽保持原始 GeometryIndex/PrimitiveIndex，第零页可同时保存几何头。原始索引随机访问超过 4 GiB 的顶点缓冲时，还需按源 SRV 窗口选择；转译元数据应显式标记快照布局与原生视图的地址合同，并用稀疏 GPU 页跨边界读回。
  2. **【P0 动态 TLAS 尾槽冲突】** `CS_TraceShadowRays_Half_8988d8a5_Wrapped` 的 bit 23 候选 DXIL 先用 `t217` 中的物理堆容量检查 24 位标题逻辑槽，再直接读 `t251[slot]` 取标题 VA。`descriptor_tables.cpp` 同时向 `t251` 发布原生租约的资源 VA，本机日志中租约从 `205087` 开始。该位置合法的逻辑尾槽可以误读同号物理租约，DXIL 与 PSO 校验均不能检测资源身份。需要分别发布直接前缀范围和逻辑尾槽身份，复用 `t217` 的紧凑原生 TLAS 租约。回归需覆盖录制后提交前的原始描述符拷贝及前缀与尾槽共用的 WriteWatch 页。现场缺少实际动态索引读回。
  3. **【P1 同 VA 的 3D UAV 与只读视图】** `ResolveScarlettSwizzleMode` 为隐式读写资源选择不同布局，`descriptor_writes.cpp` 和 `srv_backing_decode.cpp` 同址重定向未验证两种逻辑 swizzle 的坐标等价。对于同址 `32×32×32 R32_UINT`，按 `rdna2_tiling.h` 位表，`4KB_S` 的 `(0,0,8)` 读偏移 32,768 字节，正对应 `64KB_S` 的 `(16,0,0)`，而 `64KB_S` 的 `(0,0,8)` 在偏移 8,192。以这个反例覆盖非零 Z 的 GPU 读回，再用现场生产者、原始 swizzle 和共享页身份确定 `UNKNOWN` 的解释。
  4. **【P1 格式合同】无符号打包 HDR 替身的命令清除与着色器写入**：`cmdlist_barriers_queries.cpp::ClearUnorderedAccessViewFloat` 沿原生视图直接清除。分配期优化清除具有原始逻辑格式，普通 RTV/UAV 与着色器写入还需传递这一证明。RGB9E5 的最大有限值 `65408` 高于 Pixel Export 的通用 `65024` 阈值。候选七条 DXIL 的原子操作均为 `RWByteAddressBuffer`，纹理 Store 类型和数量与基线一致。需按实际逻辑视图检查量化与异常像素来源，7E3 与 6E4 分别验证有限值范围。 [RGB9E5 参考](https://github.com/microsoft/DirectXMath/blob/main/Inc/DirectXPackedVector.inl#L2526)
  5. **【P1 GPU 生成的索引拓扑】** GPU 转换的索引缺少不可变来源证明时走 BLAS 重建。先量化它在相同实际几何工作量中的 refit 转重建比例、提交耗时与 AS 内存。若确有热点，复用索引生产者的不可变区间身份及在途租约。继续覆盖索引变化、顶点移动、紧缩后更新和实际 RayQuery 命中。
  7. **【P1 BLAS 几何序号】** [`ExecuteSingleBlas`](../../d3d12_xs/hwrt/scarlett_hwrt.cpp#L3461-L3715) 跳过个别几何后紧凑提交，RayQuery 原生 `GeometryIndex` 可能不再对应原客槽；全部跳过时普通构建仍返回 `S_OK`，没有发布新 BLAS。需核准合法空槽合同，保留原序号或明确拒绝不等价构建，并验证中间槽被跳过和同 VA 重建后的查询；未证与实机亮点相关。
- **可执行设计与关闭条件**：
  - 用实际直接堆尾槽与根表重定位样例分别验证 TLAS 地址、原生描述符和实例快照对应关系，补齐缺失范围后再考虑打开动态转译默认值。
  - 从发生红点的派发关联 UAV 逻辑格式、原生视图与输出像素。按各格式的转换和量化契约覆盖清除、着色器写入及渲染目标输出，保留 `R32_UINT` 的打包位。对实机确认的同 VA 3D 读写对补可见性与字节回读。
  - 独立单测断言斜射盒体房间 BLAS 提升后的 `(p1-p0)x(p2-p0)` 等于真实墙面法线，再用固定存档和同一镜头重拍会见室与书架，核对红绿散点和间接光噪点。

### 1.3 墙壁贴图流式滞后与角色脸颈材质串用（P0）
- **实机现象与遥测证据**：`play_performance_20261211_015652_130` 反馈墙壁高清贴图加载迟缓及角色脸颈贴图串用；遥测记录 `uma_material_telemetry: asyncDetileSubmitted=81,244, asyncDetileCompleted=81,244, mipUpgradesOk=21,526, texStore(live=42,546/51,144, shr=8,598), invalidations=50,668`（后台解铺队列零积压，但跨 VA 内容共享纹理达 **`8,598` 张**）。帧率、归档 I/O 与纹理一致性分别取证。以下源码路径可阻断纹理更新，仍须同实际流式请求和绑定视图关联。
- **残余范围**。完全绕过写通知与页保护的 CPU 写入，以及不保留延迟纹理 token 的立即物化入口，仍缺少等价的共享绑定刷新触发点。不改变 PFN 的无通知写入仍须确认能否由既有观察窗口捕获。先关联实际资源写入、物理范围、绘制所用视图和相应 GPU 回读，再决定能否复用现有复查触发条件覆盖这些写入。实机验收在固定镜头回读脸颈与墙壁视图，并确认对应像素变化。
- **[P0] 纹理共享合同与架构调整。** 历史 `9741a97` 实机遥测 `texStore(live=39307/45696 shr=6389)`、`invalidations=2169`；asyncDetile 29217/29217、asyncCopy 12110/12110 均已完成。6389 是内容共享统计，不据此认定所有共享均错误或把材质异常归给解铺吞吐。跨 VA 实时内容共享已在内容键获取点增加准入证明：候选须同时满足写通知通道已连接、资源所有权为 CPU 所有且不存在未证明的迁移所有权，竞态替换后复核不合规绑定并回滚；内容登记与保留缓存合同不变，同 VA 重载与保留缓存命中豁免。可写别名套件中的未连接独立资源用例已覆盖双 VA 不共享同一 backing。仍缺不可变、CPU 可变、GPU 可写三类所有权的显式分类与流式子资源就绪状态合同，实机单变量 A/B（共享数、重复分配、显存峰值、重上传与像素）仍是关闭条件。沿 `srv_backing/srv_backing_uma_texture.cpp` 的 InsertOrReuseUmaTexture、既有 COW/复查及 `core/translated_gfx/translated_gfx_caches.cpp` 的原地刷新边界，明确不可变内容、CPU 可变、GPU 可写三类所有权，另以流式 mip readiness 标明当前有效子资源（流式可与上述类别重叠）。内容相同只是初始复用依据；共享必须同时证明布局、逻辑视图、物理区间、写入观察及在途租约。跨 VA 内容共享仅在不可变或能完整追踪后续独立写入并及时 COW 的范围内启用；无法覆盖变更通知的可变来源保留独立 backing 或用实际访问范围的版本证明，不能静默沿用旧纹理，也不全面关闭合法共享。GPU 可写资源遵循真实物理别名与 GPU ownership，不以相同内容或不同 VA 推断等价。绘制期不得直接改写其他 VA 仍引用的共享 backing。按 [架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md) §3.8.4 的统一访问合同消费物理身份及数据版本，避免另设纹理全局权威表。
- **裁剪 mip 升级后的共享绑定漏查 PFN（静态确认，GPU 证据待补）**：`CreateAndUploadNewTexture` 在裁剪态不记录直映快照（[`srv_backing_uma_texture.cpp`](../../d3d12_xs/srv_backing/srv_backing_uma_texture.cpp):1361–1371），`TryUpgradeClampedTexture` 换成完整 backing 时也未更新节点的 `sampledSourceMapping`（695–697、717–728）。若之后另一 VA 命中同内容并共享，`InsertOrReuseUmaTexture` 以该空快照（映射代次 `0`）注册共享复查（2780–2802）；`RunForOwner` 调用的复查回调只在原代次非零时核对物理页（2434–2464），持续共享且无相关写通知时直接跳过（2465–2496）。因此同 VA 仅换 PFN 可继续读取旧纹理。修复应在升级时复用稳定直映取样，与绑定令牌一并更新，不在绘制热路径补查。现有 [`shared-texture-upgrade-remap`](../../d3d12_xs/test_writable_alias_gpu.cpp) 先建立完整候选再升级另一 VA，未覆盖升级后的完整纹理先入内容索引、随后被另一 VA 共享的顺序；尚未关联实机材质。
- **关闭条件。** 冻结构建的定向帧人物被铁丝网隔开，[脸部截图 20](../../../vicebox/runner/build/dot_9988441_final_visual_20261212/game/shot3d_0020.png)和[21](../../../vicebox/runner/build/dot_9988441_final_visual_20261212/game/shot3d_0021.png)又有姿势与遮罩差异。没有同姿势 A/B、材质读回或绑定的真实视图与 mip，脸颈仍未验收。固定镜头核对脸颈、墙壁、离屏 UI 及相关 mip 的 guest VA/PFN、descriptor token/slot、实际 native backing 和 GPU 像素。覆盖同 PFN 无通知写、分段和逻辑 peer 的 PFN remap、立即物化、流式 mip 升级、GPU 写后读、跨 VA 内容共享后的单侧写及旧租约仍在途；以相同工作量做共享路径单变量 A/B，分别报告共享数、重复分配、显存峰值、重上传、实际像素和绑定错误。

### 1.4 曝光探针与多平面输出边界（P2）
- GBuffer 与曝光诊断探针仍需验证 `<320x180` 或非单层目标的过滤仅影响诊断采集。
- **P11 物理 HDR 白电平**仍需跨屏验证。`hwrt_real_geometry_20261211/game` 在 275 个 3D Present 后记录的最后一次 3D 输出为 `R8G8B8A8_UNORM` 和 `hdr=0`。在实际 HDR 显示器间移动窗口时，需要关联目标显示器、Windows SDR 白电平、交换链实际色彩空间及合成像素读回，验证切屏后的 UI 亮度和 HDR 场景参考值。`test_present_hdr_policy` 用模拟显示目标覆盖独立的模式及白电平读数，`test_present_hdr_overlay` 用 GPU 读回验证 160 nit 的 PQ 编码。


### 1.5 运行中退出、等待超时与设备挂起（P0）

- **8 字节复制拒绝与软件等待超时须分别归因**：同一 `9988441` DLL/XMem 与暖缓存的 [后段采样](../../../vicebox/runner/build/dot_9988441_late_bunk_20261212/late-bunk-verification.json)在 204.672 秒、第 56 个实际 3D Present 后提前退出，未到达首个目标采样序号。记录到 `CopyBufferRegionX` 的 8 字节请求触发 `E_INVALIDARG`；原生 Close 为 `S_OK`，包装层传播该录制错误。另记录 `WaitForRetained` 软件等待超时（15.623 秒）；侧车采样到队首比较目标 `0x695c`、观测 `0x695b`，不能据此认定这个队首操作就是退出所等待的对象。具体复制拒绝分支、等待的生产者及两者是否相关均未查实。查得的设备移除原因为 `S_OK`；[同一时间窗的 Windows 事件](../../../vicebox/runner/build/dot_9988441_late_bunk_20261212/windows-event-corroboration.json)没有佐证，并不排除驱动故障。使用同一 `9988441` 模块对的 [Sync 定向复测](../../../vicebox/runner/build/dot_9988441_sync_wait_20261212/sync-wait-verification.json)按 230.015 秒计划停止，原生 3D Present 为 108（Runner 的 110 是性能样本），无录制、Close 失败或设备故障报告。[同步环](../../../vicebox/runner/build/dot_9988441_sync_wait_20261212/game/telemetry.txt.sync.bin)保留最后 6.5 秒的 131,072 条事件，窗口内未见该超时。本次未复现，不排除窗口外事件，也不能关闭问题。关闭条件：分别确认实际复制两端的范围/身份以及等待的写入方、前序提交与内存值，取得同场景可复现证据后再修，勿把复制错误当作设备挂起或与等待读数拼成因果。
- **8 字节拒绝的同位点复见。** `9988441` 后段与 `4739159b` 暖轮的录制侧车同为 `CopyBufferRegionX` 槽 `0x78`、RVA `0xFE5483`、`E_INVALIDARG`，设备移除原因均为 `S_OK`；`args=(0,0,8)` 是目标偏移、源偏移和字节数，不是资源地址。暖轮记录晚于最后一份周期遥测。仍缺两端实际资源身份、逻辑/原生宽度、堆类型、偏移换算和映射代次，不能判断拒绝分支，也不能与其他轮的空址写、软件等待或停机归为同因。
- **开场实机空址写异常与 PSO 冷路径（待定位）**：基线使用 `164c09f` 的输入实现和封存的 `7639cf9` 渲染模块，菜单预热 `2694` 项均命中、`0` 新编译；同一进程记录 `7` 次原生 3D Present 后以 `0xC0000005` 退出，侧车记录写入地址 `0`，设备移除检查为 `S_OK`，不能与历史设备挂起等同。Runner 壁钟 `186.60–212.81 s` 内，原生 3D Present 由 `3` 增至 `5`，PSO 的 `cold`、`store` 聚合计数各增 `120`；整轮新增的 `182` 份 Graphics 配方是文件差集，不能与同窗 `120` 次逐项对应。昨日存档未证实加载。增量库独立离线重开验证 `2890/2890` 命中；使用该库的一次普通开场烟测记录 `29` 次原生 3D Present，三张连续 PNG 可辨认同一室外构图，仍见局部亮度跳变；车身表面的规则红点阵列在相邻截图明显减弱或消退，不据此判断车漆颜色或故障根因。资源竞争保护先发 `StopEvent`，启动器请求关闭后强制结束（退出码 `1223`）；未复现空址写，不等于修复。菜单仍是 `2694` 项命中、`0` 新编译，整轮通用 PSO 库另记 `9` 次 miss、`9` 次 store，不是预热编译计数，亦不足以归因卡顿或崩溃。PNG 未与原生 PresentX/队列/P0 逐帧对齐，两轮均未到达历史目标场景序号 149、151、153、155，本轮不作为室内、脸部或 FPS 验收。仍须在同配置与同负载下分别复测故障指令的数据和 PSO 等待，再以同镜头、原生帧链验证画面。
- **真实 DXGI 设备挂起仍未关闭**：[历史原生队列侧车](../../../vicebox/runner/build/audit_residual_20261211/game/device_removed_trap.txt)记录 `QueueDependency / DXGI_ERROR_DEVICE_HUNG`，同场有 NVIDIA 153 佐证；该次未启用 DRED 或同步诊断，尚不能定位具体故障列表或指令。另有只报 `GPU Loc Sig` 且设备移除原因为 `S_OK` 的标题监视退出，不能和有原生移除证明的故障合并。§1.2 暖启动到达计划时限，只说明该次未观测到这些失败。历史 `ExecuteIndirectX` 的 Compute PSO 等待超时仍须核对实际 PSO 和命令列表。
- 三次历史同类故障的 DRED 都停在 Direct 列表第 2/468 个 `ExecuteIndirect`。其中 `indoor-fixed` 与 `streaming-recheck-resume` 的同步环按原生列表及录制代次对齐，均为 `CS_BatchCullPreSkinnedMeshlets_Prev_b589f3cd_Wrapped` 的单条 Compute Dispatch，转换记录 12 字节、无计数缓冲、scratch 偏移 12。PageFault VA 为零。本轮仍需以有效 DRED 对齐，历史轨迹未记录实际三个组数。
- 在独立同配置诊断运行启用 DRED 和 `PC_COMPAT_D3D12_SYNC_DIAG=1`，用 `PC_COMPAT_D3D12_INDIRECT_COMPUTE_PROBE_SHADER=5a941e65cb1dcec7` 定向采集原始及转换后的三个组数。用 `tools/inspect_indirect_trace.py` 按 Native 列表、录制代次及操作序号关联源缓冲与前序 UAV 写入区间。XYZ 只在提交 fence 正常退役后可读，输出缺失时保留 DRED 和已记录的操作身份。同地址数据和工作量用于判断失效、越界或顺序缺口。

## 2. 描述符、纹理与物理资源合同残余

### 2.1 描述符与绑定证明
- **R142 / NEW-DESC-1：** 无写通知及立即物化视图的残余验收见 §1.3，跨 VA 分离后仍需核对同镜头的已绑定资源和像素。
- **R4：** 显式跨家族 cast 列表未保留供视图解析，待标题实际出现非空 cast 列表时以合法格式组合验证。
- **DESC-03：** 着色器可见采样器堆固定 2048 槽；仅在标题实际绑定 `>2048` 采样器槽时统一 Shader ABI 与高位槽策略。


### 2.2 纹理打包尾与混合所有权
- **GPU 布局与混合所有权回归（C04/C06、R34/R64/R66/R67）：** 补 `VirtualQuery` 失败注入接缝、`ResolveContiguousCpuRange` 失败转 `QueryUmaRange` 的真实 GPU 混合所有权对照，以及 3D 非零 Z slice / `array+shrink` 独立 GPU byte oracle。

### 2.3 VA 复用与生命周期
- **Page Directory / R38：** `RegisterHeapRun` 保留持有可见原生堆的 `DynamicTableLease`，活跃租约本身阻止同一原生对象地址复用。退役后的同址复用、placed/alias 重新登记和栈外录制所有者仍需组合回归。已有 PFN ABA 与原生资源最终所有者测试可用作两项对照。
- **C10-DeferredRegistry（残余）：** `d3d12_xs/core/uma/uma_buffer_refresh_state.cpp:487–597::ListDeferredRefRegistry::GetOrCreateBucket` 的 1024 回收目标允许持有不可丢弃录制数据的桶继续增长。回收索引与锁成本设计仅维护于[架构优化](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md) §3.3；本节验收超过 1024 个活跃列表的首次提交、双队列并发、封存前缀、后缀重新登记及闭合列表重放，确保从未提交但仍可执行的列表、在途 fence 及真实 owner 不因桶回收而丢失。
- **R138 / NEW-RES-3：** 统一保活路径需隔离顺序敏感记录，保证分配失败转交不丢失已录制资源及租约，重复租约仍登记本次 GPU 写；覆盖分配失败、重放和在途 fence。
- **M06（残余）：** GPU 跟踪器对无效/零元素/宽跨度 UAV 仍呈“无记录”而非“未知”，逐资源覆盖完整性标记建立前不得移除消费者侧被动检查。
- **XMem 切分失败后漏报邻页失效（静态确认）。** [`UnmapRangeLocked`](../../xmem/xmem_placeholder.cpp) 先撤整段旧视图，再重建请求外前/后缀（885–934）；若重建失败，[V2 回调](../../xmem/xmem_compat.cpp) 只报告请求范围（2451–2524），D3D12 不会收到实际丢失的邻页。修复须按同批最终实际状态汇总，只通知真正丢失的区间，以最终失效覆盖此前同页的成功映射通知，保留已恢复邻页。先用替身覆盖 MAP/UNMAP 的前、后缀失败、同批先成功后丢失以及完整成功对照。

## 3. 命令录制、提交与查询合同残余

### 3.1 顺序、屏障与队列契约
- **C03-CopyMemoryOrder（混合所有权残余）。** 历史真实拒绝位于标题 RVA `0x9796A0`，16 KiB 两端均无登记，源为 XMem 直接映射，目标为可写私有内存。`ae19a04` 实机 200 秒已原生提交唯一一次 16 KiB 复制，全部录制和 Close 无失败。GPU 回归覆盖非连续 section 区间、跨列表别名 CPU 发布、闭合重放和原始 VA 重映射。单端登记、部分区间分别由 CPU 与 GPU 持有，以及源/目标无法原生导入时，仍需按实际区间和生产者来源构造有序复制。优先复用既有物理布局租约、原生准备和 CPU 发布合同。 [复制实现](../../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp) · [GPU 回归](../../d3d12_xs/test_writable_alias_gpu.cpp) · [实机遥测](../../../vicebox/runner/build/p0_copy_submit_20261211_231943_649/game/telemetry.txt)
- **C03-PipelineStatistics（功能合同残余）：** 主线已具备 D24S8 内部 blit 与打开的 Pipeline Statistics 查询冲突时的 fail-closed 守卫（`cmdlist_core_internal.h::DepthTwinPipelineStatisticsConflict`）；若标题实际在合法统计区间内触发内部深度/模板同步，需按原命令顺序分段汇总真实统计并排除内部 pass。
- **C06、Q3/Q4、R129 消费者等待与 R02/R151 退休排空证明：** 覆盖不透明命令与队列销毁期间的 native Signal 失败。跨队列等待优化见[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md) §3.8.1，保留 copy、purge、upload-use 与消费者 fence 四项退休门。
- **P05（残余）：** 包装且未解包的 Bundle 向 DIRECT 父列表传递末次模板参考值和混合因子，[D3D12 合成像素回归](../../../vicebox/runner/build/dot_goal_worktree_retained_20261212/bundle-om-970aa71.zip)在无分段对照和实际分段中均读回精确值 RGBA (0, 255, 0, 255)。原生或已解包 Bundle 的状态仍不透明，缺跨段像素证明；固定功能去重的 CPU 时间尚未量化。
- **固定间接参数的延迟 UMA 上传丢失硬失败（`aae26bb9` 静态确认）。** 无谓词、无计数的普通固定间接参数由已保留的有效 DEFAULT 缓冲提供；[录制路径](../../d3d12_xs/core/translated_gfx/translated_gfx_indirect.cpp#L784-L801) 不允许刷新硬败后读取旧参数。但延期到提交时，[UMA 执行器](../../d3d12_xs/core/uma/uma_buffer_refresh.cpp#L5478-L5502) 忽略 staging 或入队失败，[提交端](../../d3d12_xs/core/queue_state/queue_exec_present.cpp#L3782-L3788) 仍发布写入记账；后续只消费已排复制，不能补采这份 CPU 数据。只在仍有效的精确必需参数区间传递真实失败；合并计划及 `requireGpuReadOnlyUpload` 不代表整段必需。验收须区分普通跳过、必需输入未就绪而不提交、已入队的成功前缀仍留 FIFO。未确认实机命中，未改代码。
- **PSO 冷队列转移的分配失败可逃出线程（静态确认）。** [调度器](../../d3d12_xs/translated/translated_pso_scheduler.cpp) 只保护 phase-1 回调（1848–1855）；转冷编时，等待者登记、任务重键、冷队列节点分配仍可能抛出（1914–1939、1202–1213）。先在冷队列节点分配失败时保持未入队状态并锁外以 `E_OUTOFMEMORY` 完结，再分别验证重键和等待者所有权；不据此解释实机退出。
- **异步 Compute PSO 发布丢失 OOM 状态（静态确认）。** [调度器](../../d3d12_xs/translated/translated_pso_scheduler.cpp) 在封装已建 PSO 时分配失败会走 `CancelInFlight(S_FALSE)`（3151–3163、3192–3197），两次异步失败可能被当成缺失，调用层转 `E_FAIL`，不同于同步分支。仅对确切分配异常保留 `E_OUTOFMEMORY`，保持原重试边界，验证首次失败后恢复与两次失败的返回值。

### 3.2 API 与查询边界
- **`D3D12ConfigureVirtualMemoryX` 与 SDK 参数合同冲突（静态确认）。** GDKX 261000 Gen9 用 32 字节可回写结构，首 DWORD `Flags=1` 请求旧版 VA 下界，次 DWORD 是 4 MiB 页表页数；[私有结构](../../d3d12_xs/d3d12_xs_abi.h#L92-L105) 则为 40 字节，前两项是 `Version`、`Flags`。[导出解析](../../d3d12_xs/core/d3d12_xs_exports.cpp#L1110-L1156) 将官方 `Flags=1` 认作私有 `Version=1`，零值分支也按已观察的标题启动单位而非 SDK 单位解释。先区分正式 SDK 与私有测试合同，用 SDK 类型验证标志、单位和 VA 输出，保留已验证的启动路径；未证与实机画面相关。
- **D3D-06** 复验实际异步 Compute PSO 包装对象的私有数据与设备查询语义。
- **PSO 磁盘作用域：** 核定 `DXGI_ADAPTER_FLAG_SOFTWARE` / `DXGI_ADAPTER_FLAG_REMOTE` 排除策略，同时保留软件测试夹具的正式磁盘库验证路径。
- **标准 Mesh 缺可信 native 回退（静态确认）。** [标准 `DispatchMesh`](../../d3d12_xs/core/d3d12_xs_cmdlist_core.cpp) 保留 XYZ，但只尝试翻译路径（3122–3135、3682–3691）；[录制](../../d3d12_xs/core/d3d12_xs_cmdlist_translated_gfx.cpp) 要求有翻译 plan（4464–4481）。只有明示证明 PSO 由 native Mesh 创建、且列表、PSO、根和绑定身份匹配时才允许 native 回退；不能把任何缺 plan 的对象放行，也不改 `DispatchMeshX`。验合法 native 与未完成翻译两种对照。
- **NV12 整平面读回被误拒（静态确认）。** [`CopyTextureRegionX` 的原生录制器](../../d3d12_xs/scarlett_native_transfers.h) 以整纹理 NV12 格式和单平面 placed footprint 比较（274–295），现有逐平面校验只接深度模板，合法色度平面会在录制前拒绝。下一步仅验同设备整平面读回：以 SDK 返回的该 subresource footprint 核对同一平面的格式、几何、行距和缓冲范围，保留合法增大行距与非零对齐偏移；不放宽反向上传或跨平面、别名、深度与 BC 路径。

## 4. 验收约束

冻结构建 `9988441` 的 [Strict 日志](../../../vicebox/runner/build/dot_goal_frozen_gate_9988441_20261212/dot-goal-frozen-release-gate-20261212/receipts/strict.log)为 360/360，失败、跳过、阻塞均为零；两次标题运行的实际 D3D12/XMem [加载回执](../../../vicebox/runner/build/dot_9988441_final_visual_20261212/active-loaded-module-receipt.json)与[后段加载回执](../../../vicebox/runner/build/dot_9988441_late_bunk_20261212/active-loaded-module-receipt.json)均和 [Strict 制品哈希](../../../vicebox/runner/build/dot_goal_frozen_gate_9988441_20261212/dot-goal-frozen-release-gate-20261212/receipts/binary-hashes.json)匹配。门禁只覆盖列举的合同，不能代替固定镜头画面和长时稳定性验收。

渲染、资源身份和队列同步改动须保留 GPU 读回、精确像素、fence 与错误路径验证。以相同源码/DLL/着色器身份 运行 CPU、GPU、XMem 和 SDK Strict 门禁（构建、转译、预热合计不超过 8 核），再复验实际触发场景；短跑到达时限、截图缺失或未报告设备错误均不足以关闭未复现的问题。物理内存归属与回收（H04/P08/H04b）在[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md) §3.5 按真实硬件回执验收。
